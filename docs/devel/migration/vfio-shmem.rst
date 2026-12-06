.. SPDX-License-Identifier: GPL-2.0-or-later

VFIO shared-buffer migration
============================

The AMD GIM driver owns host RAM used for device migration. QEMU maps that RAM
through a separate buffer fd and borrows ranges instead of transferring payload
through migration-data-fd ``read()`` and ``write()``. The experimental version 1
private ABI and optional multi-lease extension are defined in
``hw/vfio/gim-mig-shmem.h``; they are separate from the upstream VFIO UAPI.

Migration paths and phases
--------------------------

The pre-copy algorithm includes a running-guest iterative phase and a final
stopped-guest phase. ``STOP_COPY`` below is the VFIO device state used in that
final phase. The three data paths have different scopes:

.. list-table:: Data paths within pre-copy migration
   :header-rows: 1
   :widths: 24 25 25 26

   * - Path
     - Data
     - Iterative phase
     - Final phase
   * - VFIO main channel
     - Opaque device state
     - Used when the device supports pre-copy
     - Used when device-state multifd is disabled
   * - VFIO device-state multifd
     - Opaque device state and device configuration
     - Device state continues on the main channel
     - Parallel transfer in ``STOP_COPY``
   * - RAM multifd
     - Guest system RAM
     - Parallel RAM transfer
     - Parallel remaining-RAM transfer

Shared mappings and leases form the driver/QEMU foundation. QEMU's async
main-channel send, directed receive and borrowed multifd payloads use it to
avoid staging copies. :doc:`vfio-shmem-cleanup` covers the accompanying buffer
ownership and allocation optimizations, including a multifd receive-copy
reduction that also applies with sharing disabled. :doc:`multifd-iov` describes
the independent RAM descriptor optimization. The `optimization overview`_
shows these relationships and data paths.

.. _optimization overview: https://github.com/taifuer/qemu/blob/feature/vfio-migration-shmem/docs/devel/migration/optimization-overview.md

Configuration
-------------

The ``vfio-pci`` property ``x-migration-shared-buffer`` accepts ``off``,
``auto`` and ``on``. Its default is ``off``.

* ``off`` retains the existing read/write transport.
* ``auto`` probes a newly created migration data fd before consuming any bytes.
  An unsupported QUERY selects read/write. Older AMD GIM returns EINVAL for
  unknown commands; that response is accepted only when the original host PCI
  vendor ID is 0x1002. Guest vendor overrides do not affect this decision.
* ``on`` requires successful shared-buffer negotiation. An unsupported driver
  or incompatible configuration fails migration setup.

Set ``x-migration-multifd-transfer=off`` on both hosts to send device state on
the main channel; RAM multifd can remain enabled independently. To send device
state over multifd, enable the ``multifd`` migration capability and set the
device property to ``on`` or its normal ``auto`` setting. The existing multifd
device-state requirements still apply: compression must be ``none``, mapped RAM
must be disabled, and the migration ``send-switchover-start`` property must
remain enabled. QEMU does not override these settings.

Shared device-state multifd additionally requires ``GIM_MIG_SHMEM_CAP_MULTI``
and a valid ``QUERY_MULTI`` response from the local driver. An unsupported
capability selects read/write in shared ``auto`` mode and fails setup in shared
``on`` mode. Negotiation selects multi-lease mode when the migration data fd is
first created, including creation for pre-copy. The main-channel pre-copy phase
uses that same session sequentially; stop-copy can then use multiple leases
without switching the driver's active transport mode.

Source and destination can independently use shared buffers or read/write,
provided their device-state multifd settings agree. The compatibility behavior
for older multifd senders is described below. Both drivers still need ordinary
VFIO migration support for compatible GPUs and device configurations.

Shared-buffer ABI and lifetime
------------------------------

All private ioctls operate on the vendor migration data fd, rather than the
VFIO device fd. The two repositories keep their ABI headers byte-identical.

.. list-table:: Shared-buffer operations
   :header-rows: 1

   * - Operation
     - Contract
   * - ``QUERY`` / ``QUERY_MULTI``
     - Discover version, signature, direction, generation, mapped size,
       maximum transfer and optional multi-lease limit.
   * - ``GET_BUFFER`` / ``SET_MODE``
     - Export the buffer fd and activate single-lease or multi-lease shared
       mode before consuming stream bytes.
   * - ``PEEK`` / ``RESERVE``
     - Borrow one contiguous source/read or destination/write span, bounded
       by the requested maximum length.
   * - ``RELEASE`` / ``COMMIT``
     - Echo the generation, token, offset and whole span length. Partial
       acknowledgement is unsupported.

The data fd owns the transfer session. GET_BUFFER exports a close-on-exec fd;
QEMU maps it read-only on the source and read/write on the destination, then
activates the negotiated mode. Generation/token checks identify the session and
range. A full multi-lease queue returns EAGAIN. Failure after successful
capability discovery aborts setup instead of switching transports after partial
initialization.

If negotiation fails after the device state ioctl creates a data fd, QEMU
closes that session and restores the requested recovery state. A failed recovery
uses the existing device reset path while preserving the original error.

The backend retains a private duplicate of the data fd. Each asynchronous lease
holds a reference to the backend and its mapping. Closing the owner marks the
session aborted before dropping its reference; later callbacks cannot issue
RELEASE or COMMIT on a closed or reused caller fd. The last reference closes
the retained data fd and releases the mapping and buffer fd.

Main-channel VFIO data
----------------------

This path carries iterative device pre-copy and, when device-state multifd is
disabled, final device data. The source data fd and shared session can span
both phases; reaching temporary pre-copy exhaustion does not close them.

The main-channel path uses one range at a time. PEEK borrows a source range
that the driver has published; GPU payload in that range is available only
after its DMA completes. QEMU writes the existing frame header,
queues the mapped payload with ``qemu_put_buffer_async(..., false)``, and
flushes the stream before RELEASE. This sequence is specific to the shared
source path. Legacy source reads use their reusable buffer and
``qemu_put_buffer()``.

On the destination, RESERVE supplies a contiguous writable range.
``qemu_file_read_into()`` consumes any already buffered prefix and receives the
rest directly through QIOChannel, including its TLS implementation. COMMIT is
issued only after the whole reserved range has arrived. A migration frame can
span multiple reservations, including a ring wrap. The driver retains the
committed bytes until parsing and GPU restore have completed. The legacy
destination uses ``qemu_file_get_to_fd()``, which writes directly from the
QEMUFile buffer to the data fd. Its QEMU code has no additional payload staging
memcpy; sharing removes the data-fd transfer and directs new QIO reads into the
mapped ring. TLS and socket handling retain their existing buffer semantics.

An interrupted or failed payload transfer leaves its range unacknowledged.
Cleanup never releases partially transmitted data or commits partially received
data. Once shared mode is active, errors abort that migration rather than
falling back to read/write.

PEEK and RESERVE are nonblocking. EAGAIN waits use bounded poll intervals;
incoming migration yields its coroutine while waiting. Each retry checks the
QEMUFile error state so migration stream shutdown interrupts a waiting sender.
The source releases BQL during a blocking driver wait and during the complete
header/async/flush sequence, allowing QMP cancellation to shut down the stream.
It reacquires BQL and rechecks the stream error before acknowledging the range.
ENOMSG represents temporary pre-copy exhaustion; final EOF is valid only in
stop-copy, after outstanding leases have completed.

The ``vfio_migration_shmem_setup``, ``vfio_migration_shmem_reuse`` and
``vfio_migration_shmem_recover`` trace events identify initial negotiation,
saving-state transitions that retain the same session, and setup rollback.

VFIO device-state multifd
-------------------------

The VFIO multifd save worker starts in the final stopped-guest phase and moves
the device into ``STOP_COPY``. Iterative device pre-copy remains on the main
channel even when the session has already negotiated multi-lease shared mode.

Source ownership and scheduling
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

Each VFIO save worker acquires spans in device-stream order. A queued packet
contains two borrowed iovecs: the existing 12-byte VFIO packet header and the
mapped payload. ``multifd_queue_device_state_iov()`` copies only the iovec
descriptors and device identifier. The outer multifd header and packet lengths
retain their existing format. Device configuration packets retain the buffered
path.

Successful queue admission transfers the borrowed references to multifd. The
completion callback runs exactly once after ``qio_channel_writev_full_all()``
has consumed all payload bytes, or with an error when the job is abandoned.
A rejected submission leaves ownership with the caller. Callbacks run without
dispatch locks and do not submit another job. Device packets continue to mask
``QIO_CHANNEL_WRITE_FLAG_ZERO_COPY`` even when RAM uses socket zero-copy; TLS
uses its ordinary QIOChannel implementation.

A VF has at most the smaller of the driver lease limit and multifd channel
count awaiting network completion. At most one request per producer waits for
dispatch, and a FIFO admission queue prevents a fast VF from repeatedly
overtaking waiting VFs. Network jobs are bounded by the channel count; large
payloads remain in the preallocated driver rings. Legacy copied packets allocate
their copy only after admission, preserving the existing allocation bound.

Network completions can arrive out of order. Each callback releases its own
generation/token descriptor; the driver reclaims only the completed contiguous
prefix. The source waits for every device-data callback and checks RELEASE
errors before queueing the final configuration packet.

Destination ordering and compatibility
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

New shared senders set ``VFIO_DEVICE_STATE_ORDERED_ADMISSION`` (bit 1) in the
existing VFIO packet flags on every data and configuration packet. Unmodified
QEMU v11.1.4 receivers ignore this flag and use their existing buffered path.
A new receiver checks that the flag is consistent throughout a device's
stop-copy stream. Unknown flags, duplicate indices, zero-length data packets
and inconsistent final CONFIG boundaries are rejected.

For marked data packets, a destination with a shared multi-lease backend admits
RESERVE requests in packet-index order and reads payloads directly into mapped
ranges. A packet that wraps the ring or exceeds available contiguous space is
split into spans. It retains admission until its last span has been reserved,
so different packets cannot interleave in the device stream. The last spans of
different packets can fill concurrently. COMMIT follows complete reception of
each span, and the driver publishes only a completed contiguous prefix.

Before allocating a packet entry, the receiver bounds its index by a window of
``max_leases`` beyond the completed metadata prefix. This remains bounded even
if a thread is preempted between COMMIT and its QEMU completion notification.
Queued payload and per-entry metadata both count against the configured byte
budget. The configuration index supplies the final data boundary and wakes
invalid packets waiting for readiness, admission or window space.

For unmarked senders, the receiver first buffers each complete packet, then
replays packets in order through the existing loader. A shared destination uses
RESERVE, memcpy and COMMIT during this replay. This compatibility path preserves
correctness with older senders and retains a payload copy on the destination.
The configuration packet is always received completely before waiting for its
normal configuration-load gates.

Buffered payloads are read directly into the VFIO reorder entry's owned buffer.
That avoids the former generic receive-buffer-to-VFIO-buffer copy even for an
unmarked source or a destination with sharing disabled; see
:doc:`vfio-shmem-cleanup`. Legacy source submission still makes its admitted
payload copy. These behaviors are independent of direct shared-ring reception.

The ordered flag also declares a synchronization guarantee. The sender holds
the global multifd dispatch mutex while posting a SYNC barrier and waiting for
all channel acknowledgements. This makes each barrier a consistent cut across
the channels. Releasing the mutex immediately after posting is insufficient:
a later device job could otherwise pass one channel's pending SYNC while an
earlier packet is blocked behind another channel's SYNC. Direct receivers use
index waits only for senders declaring this guarantee.

Correctness and cancellation
----------------------------

An abort shuts down established multifd channels and wakes dispatch and device
waiters before waiting for workers to finish. Sender threads complete abandoned
borrowed jobs on their exit paths, rather than deferring completion until final
channel destruction. Each provider drains its accepted jobs before destroying
its callback context. Receivers release main/channel synchronization waiters
and shut down channels before waking device admission waiters. Backend
references keep mappings alive during these steps.

The device-worker join releases BQL while waiting so QMP cancellation can run.
Receive cleanup also releases BQL across termination and receive-thread joins:
a receiver may be waiting for a device-load lock whose owner needs BQL.
Generic RAM send and SYNC retain their bitmap and dispatch locking. A separate
`final RAM drain fix`_ releases BQL around ordinary streaming pre-copy completion
so QMP cancellation can interrupt blocked sends. Its lock analysis, upstream
comparison and fault-injection tests are documented independently.

.. _final RAM drain fix: https://github.com/taifuer/qemu/blob/feature/vfio-migration-shmem/docs/devel/migration/ram-final-drain-cancel.md

Observability
-------------

The backend records payload bytes, lease occupancy, driver retries and actual
waits per device, direction and session generation. Counters use the existing
backend lock; monotonic clock reads occur only when entering a driver poll or
condition wait. Session summary events are emitted when the last backend
reference is released, after all borrowed mappings have been returned.

Enable the log trace backend on each QEMU process with:

.. code-block:: shell

   -trace 'enable=vfio_migration_shmem_*,file=/tmp/vfio-source.log'

Use a different log file for each source or destination process. Convert one or
more process logs to JSON or CSV with:

.. code-block:: shell

   python3 scripts/vfio-shmem-report.py \
       /tmp/vfio-source.log /tmp/vfio-target.log \
       --require-complete --output /tmp/vfio-summary.json
   python3 scripts/vfio-shmem-report.py \
       /tmp/vfio-source.log /tmp/vfio-target.log \
       --format csv --output /tmp/vfio-summary.csv

``shared_bytes`` counts successfully released or committed payload outside
compatibility replay; ``compat_bytes`` counts successfully committed legacy
replay payload.
``copied_bytes`` counts the replay memcpy even when its subsequent COMMIT fails.
These counters exclude QEMU packet headers and device configuration. A shared
path can still copy a QEMUFile prefetched prefix or use TLS internal buffers.
A successful COMMIT submits a complete span; contiguous-prefix publication and
GPU restore can follow later. These are backend path counters, rather than a
count of every copy in QEMU or the network.

Lease statistics distinguish successful, abandoned and failed completions and
record peak occupancy. Driver EAGAIN, the QEMU lease limit and temporary
pre-copy exhaustion have separate counters. Poll statistics distinguish timeouts,
interruptions, errors and cancellation. Condition waits are classified as
send-window, send-drain, recv-ready, recv-window or recv-order.

Wait times sum thread waits, including reacquisition of their condition lock;
concurrent waits can overlap. An abandoned lease is an operation outcome, not a
VM cancellation counter. ``complete_statistics`` means all expected trace
records were collected; use QMP migration status to determine the VM outcome.
Abrupt process death can leave partial statistics, reported explicitly by the
parser. ``--require-complete`` rejects such input.

Validation and reproduction
---------------------------

Validation is separated by the production layers exercised. The recorded
v11.1.4-based software baseline passed the full x86_64 build with ``-Werror``,
122 C cases and seven Python report-parser cases:

.. list-table:: Focused regression coverage
   :header-rows: 1
   :widths: 37 9 54

   * - Test program
     - Cases
     - Production behavior exercised
   * - ``test-vfio-migration-shmem``
     - 24
     - ABI probing, map permissions, generations/ranges, whole-span completion,
       lease lifetime, wraps, aborts and temporary/final empty states
   * - ``test-multifd-device-state``
     - 8
     - Borrowed submission, packet and ID construction, short writes,
       completion/rejection ownership, legacy copies and concurrent cancellation
   * - ``test-multifd-iov``
     - 13
     - RAM descriptor construction, unchanged payload order, headers, partial
       vector consumption and short-read/EOF boundaries
   * - ``test-vfio-multifd-recv``
     - 24
     - Ordered multi-span admission, window bounds, parallel final spans,
       legacy replay, cancellation and early/late CONFIG boundaries
   * - ``test-vfio-migration-shmem-integration``
     - 8
     - Shared backend, device submission and ordered receive over real QIO
       sockets with a simulated driver and channel dispatcher
   * - ``test-qemu-file``
     - 20
     - Directed receive, buffered prefixes, descriptors and stream boundaries
   * - ``test-vmstate``
     - 25
     - Existing VMState serialization regression coverage

The receiver suite also checks the inconsistent-SYNC counterexample and 17,920
consistent-cut schedules. Those finite progress models complement execution
of the transport; they do not execute the global dispatch state machine.
Report-parser cases cover interleaved sessions, exact 64-bit counters, CSV
units, incomplete records and malformed input.

Userspace shared-transport integration
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

The integration test's independent ioctl provider uses real memfd pages with
separate driver/userspace mappings, absolute byte counters and a GLib lease
queue. Real socket QIO writes are limited to 113 bytes and reads to 97 bytes.
Two/four-channel cases force out-of-order completion, ring wraps and multi-span
receive; they inject transient retries, legacy replay, cancellation, partial
write failure and rejected submission, followed by fresh-session retries.

Checks cover borrowed/mapped addresses, bounded outstanding ranges, mappings
retained through late completion, exact payload bytes and SHA-256. Deadlines
bound thread progress. The production shared backend, submission and receive
helper run together; the channel scheduler and driver are test providers.
Global multifd SYNC and VMState use the VM tests below. Kernel session/kref
lifetime, DMA and WC memory behavior require the hardware tests.

Set ``QEMU_VFIO_TEST_TRACE`` to an absolute log path to capture the integration
test's production session events. This requires the log trace backend and can
be combined with the report commands in the observability section.

Full VM transport coverage
~~~~~~~~~~~~~~~~~~~~~~~~~~

``tests/migration-shmem-smoke.py`` runs a small x86 BIOS that continuously
increments a RAM counter while a deterministic 16 MiB region is migrated.
Each successful transfer checks byte equality, SHA-256 and a destination
counter that continues advancing. The tested matrix is TCP with one or four
channels, four channels with TLS PSK, four with zlib, and four with TLS PSK
plus zstd.

Each profile covers normal completion, paused-peer cancellation and retry,
and peer disconnect and retry from the same source process. These produced
25 passing outcomes and 15 complete payload comparisons in the recorded
baseline. The cancellation attempt enables ``pause-before-switchover``, checks
that cancellation starts in ``active`` or ``pre-switchover``, and disables the
capability before retrying. A separate ``--final-drain-only`` mode continues
beyond that pause, confirms final RAM entry through trace, then cancels with
the peer still frozen. See `final RAM drain fix`_ for the seven-profile matrix
and source-resume/retry checks.

These VMs contain no VFIO device. They exercise actual RAM migration and the
common multifd transport, SYNC and recovery paths. Compression profiles test
RAM; VFIO device-state multifd requires compression ``none``. The independent
stopped-VM file check below covers the main VM stream and RAM restoration.

Run a smoke profile with:

.. code-block:: shell

   python3 tests/migration-shmem-smoke.py \
       --qemu build/qemu-system-x86_64 \
       --work-dir /tmp/qemu-multifd-smoke

The script defaults to two channels; select ``--channels 4``, ``--tls`` and
``--compression none|zlib|zstd`` as required. It creates its BIOS, local TLS
credentials and distinct RAM backing files, uses QMP over stdio, retains the
normal ``send-switchover-start=true`` setting, and closes all QEMU processes.

Automated acceptance
~~~~~~~~~~~~~~~~~~~~

After configuring with GnuTLS, zstd and the log trace backend, run:

.. code-block:: shell

   python3 scripts/ci/check-vfio-shmem-abi.py \
       --peer-header ../MxGPU-Virtualization/gim/inc/gim_mig_shmem.h
   python3 scripts/ci/run-vfio-shmem-tests.py \
       --build-dir build --output-dir build/vfio-shmem-results --qtest

The ABI checker validates 32/64-bit layout and header identity. The acceptance
runner executes the seven C test programs, parser tests, complete production
trace conversion and the five TCG profiles. Seven existing migration qtests
cover URI/channel addressing, cancellation, zlib, zstd and matching/mismatched
TLS PSK. It requests the full qtest registry and rejects empty or entirely
skipped selections.

The fork workflow ``.github/workflows/vfio-shmem.yml`` runs only in
``taifuer/qemu``, uses a read-only token and checks the companion ABI at a fixed
``taifuer/MxGPU-Virtualization`` commit. It writes to neither repository. Logs
and JSON/CSV artifacts are retained for 14 days; RAM files and TLS credentials
are excluded. This branch also removes the inherited mirror workflow that
automatically closed pull requests.

Existing migration qtests need AF_UNIX listeners. Where those return EPERM,
omit ``--qtest``; the remaining checks use socket pairs, AF_INET or stdio.
The hosted workflow supplies the AF_UNIX environment for the qtest selections.

Main-channel file check
~~~~~~~~~~~~~~~~~~~~~~~

The file-transport check can be reproduced with the following QMP sequence:

1. Start matching 64 MiB ``pc`` VMs with ``-accel tcg -S -qmp stdio`` and no
   display, serial or HMP frontend. Give each VM its own
   ``memory-backend-file`` with ``id=ram,size=64M,share=on`` and select it with
   ``-machine pc,memory-backend=ram``. Use distinct, newly initialized source
   and destination backing files. Load a 2 MiB nonzero pattern on the source
   at physical address ``0x200000`` using
   ``-device loader,file=/tmp/source.bin,addr=0x200000,force-raw=on``; load an
   equally sized zero file on the destination. Add ``-incoming defer`` only
   on the destination. Neither VM executes guest instructions.

2. Issue ``qmp_capabilities`` on both stdio connections. On the source, save
   the test range and compare it with the pattern file:

   .. code-block:: json

      {"execute":"qmp_capabilities"}
      {"execute":"pmemsave","arguments":{"val":2097152,"size":2097152,"filename":"/tmp/source-before.bin"}}

   Before migration, verify the destination range is zero by reading 2 MiB at
   offset 2 MiB in its shared RAM backing file. QMP rejects guest-memory access
   while the destination is in ``inmigrate``.

3. Start the source migration and poll ``query-migrate`` until its status is
   ``completed`` before starting the destination load:

   .. code-block:: json

      {"execute":"migrate","arguments":{"uri":"file:/tmp/vfio-state.bin"}}
      {"execute":"query-migrate"}

4. On the destination, start loading the completed file and poll
   ``query-status`` until it leaves ``inmigrate``. Then save the restored range:

   .. code-block:: json

      {"execute":"migrate-incoming","arguments":{"uri":"file:/tmp/vfio-state.bin"}}
      {"execute":"query-status"}
      {"execute":"pmemsave","arguments":{"val":2097152,"size":2097152,"filename":"/tmp/target-after.bin"}}

   The destination retains the stopped source's ``prelaunch`` state. Compare
   ``source-before.bin`` and ``target-after.bin`` byte-for-byte, then issue
   ``quit`` on both QMP connections and reap both QEMU processes.

Hardware acceptance and performance
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

Hardware validation requires matching AMD GIM patches, supported GPUs and the
kernel/firmware environment needed by the original driver. Compare the original
transport, source-only sharing, destination-only sharing and both ends; test
iterative pre-copy and final stop-copy through the supported main/multifd
combinations, cancellation and repeated migration before measuring CPU time,
payload throughput and downtime. Include GPU DMA/cache coherency, firmware
recovery, reset and physical-device removal. Keep these results separate from
the userspace simulations and RAM-only VM transport checks.
