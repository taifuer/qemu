.. SPDX-License-Identifier: GPL-2.0-or-later

Experimental AMD shared migration buffers
========================================

This fork supports the version 1 private AMD GIM shared-buffer ABI and its
optional multi-lease extension, defined in ``hw/vfio/gim-mig-shmem.h``. The driver
owns host RAM used for device migration. QEMU maps a separate buffer fd and
borrows contiguous ranges instead of copying payloads through the migration
data fd. Both the main migration channel and VFIO device-state multifd can use
these mappings. The VFIO device state machine and the opaque device byte stream
remain unchanged.

Configuration
-------------

The ``vfio-pci`` property ``x-migration-shared-buffer`` accepts ``off``, ``auto``
and ``on``. Its default is ``off``.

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

Ownership and failure handling
------------------------------

The data fd owns the transfer session. QUERY discovers the ABI version,
direction, generation, buffer size and maximum transfer. QUERY_MULTI adds the
maximum outstanding lease count when multi-lease mode is selected. GET_BUFFER
exports a close-on-exec fd. QEMU maps it read-only on the source and read/write
on the destination, then activates the selected mode with SET_MODE. Failure
after successful capability discovery aborts setup instead of switching
transports in an uncertain session state.

If negotiation fails after the device state ioctl creates a data fd, QEMU
closes that session and restores the requested recovery state. A failed recovery
uses the existing device reset path while preserving the original error.

The backend retains a private duplicate of the data fd. Each asynchronous lease
holds a reference to the backend and its mapping. Closing the owner marks the
session aborted before dropping its reference; later callbacks cannot issue
RELEASE or COMMIT on a closed or reused caller fd. The last reference closes
the retained data fd and releases the mapping and buffer fd.

Main-channel transport
----------------------

The main-channel path uses one range at a time. PEEK borrows a source range
after the driver's GPU DMA completes. QEMU writes the existing frame header,
queues the mapped payload with ``qemu_put_buffer_async(..., false)``, and flushes
the stream before RELEASE. This removes payload staging copies; it does not
enable socket zero-copy.

On the destination, RESERVE supplies a contiguous writable range.
``qemu_file_read_into()`` consumes any already buffered prefix and receives the
rest directly through QIOChannel, including its TLS implementation. COMMIT is
issued only after the whole reserved range has arrived. A migration frame can
span multiple reservations, including a ring wrap. The driver retains the
committed bytes until parsing and GPU restore have completed.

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
stop-copy. The same source session spans both phases.

The ``vfio_migration_shmem_setup``, ``vfio_migration_shmem_reuse`` and
``vfio_migration_shmem_recover`` trace events identify initial negotiation,
saving-state transitions that retain the same session, and setup rollback.

Multifd transport
----------------

Source ownership and scheduling
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

Each VFIO save worker acquires spans in device-stream order. A queued packet
contains two borrowed iovecs: the existing 12-byte VFIO packet header and the
mapped payload. ``multifd_queue_device_state_iov()`` copies only the iovec
descriptors and device identifier. The outer multifd header and packet lengths
retain their existing format. Small device configuration packets retain the
buffered path.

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
existing VFIO packet flags on every data and configuration packet. QEMU v11.1.4
receivers ignore this additional flag and continue using their existing buffered
path. A new receiver checks that the flag is consistent throughout a device's
stop-copy stream.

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

The ordered flag also declares a synchronization guarantee. The sender holds
the global multifd dispatch mutex while posting a SYNC barrier and waiting for
all channel acknowledgements. This makes each barrier a consistent cut across
the channels. Releasing the mutex immediately after posting is insufficient:
a later device job could otherwise pass one channel's pending SYNC while an
earlier packet is blocked behind another channel's SYNC. Direct receivers use
index waits only for senders declaring this guarantee.

Cancellation and cleanup
~~~~~~~~~~~~~~~~~~~~~~~~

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
The generic RAM send and SYNC call sites retain their original locking rules:
some run while holding the RAM bitmap mutex, so this change does not release
and reacquire BQL inside those calls. Cancellation responsiveness while an
unrelated RAM completion holds those existing locks remains subject to the
original RAM migration behavior.

The paused-peer smoke test enables ``pause-before-switchover`` on its cancel
attempt and records that cancellation starts in ``active`` or
``pre-switchover``. It disables the capability before retrying. This fixes the
phase exercised by that test; final RAM-drain cancellation remains a separate
locking concern.

Session statistics
------------------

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

``shared_bytes`` counts payload completed through the shared path;
``compat_bytes`` counts successfully committed legacy replay payload.
``copied_bytes`` counts the replay memcpy even when its subsequent COMMIT fails.
These counters exclude packet headers and device configuration. A shared path
can still copy a QEMUFile prefetched prefix or use TLS internal buffers.

Lease statistics distinguish successful, abandoned and failed completions and
record peak occupancy. Driver EAGAIN, the QEMU lease limit and temporary pre-copy
exhaustion have separate counters. Poll statistics distinguish timeouts,
interruptions, errors and cancellation. Condition waits are classified as
send-window, send-drain, recv-ready, recv-window or recv-order.

Wait times sum thread waits, including reacquisition of their condition lock;
concurrent waits can overlap. An abandoned lease is an operation outcome, not a
VM cancellation counter. ``complete_statistics`` means all expected trace
records were collected; use QMP migration status to determine the VM outcome.
Abrupt process death can leave partial statistics, reported explicitly by the
parser. ``--require-complete`` rejects such input.

Validation
----------

``tests/unit/test-vfio-migration-shmem`` tests the production backend with real
memfd mappings and a small injected ioctl provider. It covers map permissions,
ring wraps, whole-range acknowledgement, abort cleanup, unsupported probing,
invalid generations and ranges, mapping failures, and temporary/final empty
states. ``tests/unit/test-qemu-file`` exercises direct reception and stream
boundary preservation.

``tests/unit/test-multifd-device-state`` exercises production device submission,
packet construction and completion with a small dispatch provider and actual
QIOChannel short writes. It checks borrowed payload addresses, partial failure,
rejected ownership, teardown, early completion, legacy copies and cancellation
of concurrent submitters. The receive helper tests exercise bounded rings,
ordered admission, overlapping final spans, compatibility replay, aborts and
configuration boundaries arriving before or after invalid waiting packets.
The SYNC progress models distinguish an inconsistent barrier schedule from
consistent dispatch cuts; they complement execution tests of the real channels.

The software test run on the QEMU v11.1.4 base passed all 122 C cases:

.. list-table:: Software regression results
   :header-rows: 1

   * - Test
     - Passed cases
   * - Shared-buffer backend
     - 24
   * - Multifd device-state sender
     - 8
   * - RAM multifd iovec coalescing
     - 13
   * - Multifd receiver and progress models
     - 24
   * - Shared transport integration simulation
     - 8
   * - QEMUFile
     - 20
   * - Existing VMState tests
     - 25

Seven Python report tests also passed, covering interleaved sessions, exact
64-bit counters, CSV units, incomplete records and malformed input.

The allocation and receive-path cleanup is described in
:doc:`vfio-shmem-cleanup`. The independent RAM network optimization is described
in :doc:`multifd-iov`. Both documents record the implementation contracts and
focused regression coverage.

The receiver progress models include the older inconsistent-SYNC counterexample
and 17,920 consistent-cut schedules. A full ``qemu-system-x86_64`` build with
``-Werror`` also completed successfully.

The main-channel ``file:`` check restored a 2 MiB source RAM pattern
byte-for-byte into a destination whose corresponding RAM was initially zero.
The source reached ``completed`` and the destination retained the source's
stopped ``prelaunch`` state.

The existing migration qtest suite could not run in that environment because
creating an AF_UNIX stream listener returned EPERM. The file-transport check
used a stopped source and QMP over stdio. It exercises the actual VM migration
stream and RAM restoration. A separate AF_INET loopback check, described below,
exercises real multifd with a running guest and QMP over stdio. GPU DMA, firmware
recovery and GPU live-migration performance remain hardware validation items.

Shared transport integration simulation
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

``tests/unit/test-vfio-migration-shmem-integration`` links the production shared
backend, device-state submission/packet/completion code and ordered receiver
helper. An independent ioctl provider uses real memfd pages with separate
driver and userspace mappings, absolute byte counters and a GLib lease queue.
It substitutes the GPU/driver and multifd channel scheduler. QIOChannel sends
and receives real socket data in writes of at most 113 bytes and reads of at
most 97 bytes.

Eight cases cover two/four channels, deterministic out-of-order completion,
ring wrap and multi-span receive, transient retry, legacy replay, cancellation,
partial-write failure, submission rejection and successful fresh-session retry.
They verify borrowed source addresses, mapped destination addresses, bounded
outstanding ranges, retained mappings until late completion, exact payload
bytes and SHA-256. Deadlines bound all thread progress checks.

This executes the userspace components together. Global multifd SYNC, VMState,
kernel session/kref lifetime, GPU DMA and WC memory behavior have separate
execution or hardware checks. Set ``QEMU_VFIO_TEST_TRACE`` to an absolute log
path to capture actual production session events from this test; this option
requires the log trace backend.

Multifd execution matrix
~~~~~~~~~~~~~~~~~~~~~~~

``tests/migration-shmem-smoke.py`` passed five TCG configurations: one TCP
multifd channel, four channels, four channels with TLS PSK, four channels with
zlib, and four channels with TLS PSK plus zstd. A small x86 BIOS continuously
increments a RAM counter while a
deterministic 16 MiB RAM region is migrated. The test checks byte-for-byte
equality and SHA-256 after migration and confirms that the destination counter
continues advancing.

The cancellation case suspends the destination process while migration is
active, cancels at the source, and verifies that the source guest remains
active. It then migrates that same source process to a new destination and
repeats the payload and running-counter checks. A second failure case kills the
destination during migration, checks source recovery, then migrates the same
source process successfully again. Five outcomes per configuration produced
25 passing outcomes, including 15 complete 16 MiB payload comparisons.

This exercises the common multifd transport, synchronization, cancellation and
repeated-migration paths. The guest has no VFIO device. Compression cases cover
RAM multifd; VFIO device-state multifd still requires compression ``none``.

Run the regression against the built binary with:

.. code-block:: shell

   python3 tests/migration-shmem-smoke.py \
       --qemu build/qemu-system-x86_64 \
       --work-dir /tmp/qemu-multifd-smoke

The script enables the ``multifd`` capability and defaults to two channels.
Use ``--channels 4``, ``--tls`` and ``--compression none|zlib|zstd`` to select
the matrix variants. TLS credentials are generated locally for each test run.
``send-switchover-start`` retains its normal default of ``true``. It creates
its own BIOS and independent source/destination RAM backing files, and closes
all QEMU processes when each case finishes.

Fork software acceptance
~~~~~~~~~~~~~~~~~~~~~~~~

The fork's ``.github/workflows/vfio-shmem.yml`` runs only when the repository is
``taifuer/qemu``. It uses a read-only token and checks out the companion ABI from
a fixed commit of ``taifuer/MxGPU-Virtualization``. It does not write to either
repository. The inherited mirror workflow that automatically closed pull
requests is removed from this branch.

The workflow compiles with ``-Werror``, checks 32/64-bit ABI layout and byte
identity, runs the seven C test programs, the report parser tests and real trace
report conversion, and executes the five TCG configurations. Seven existing
migration qtests additionally cover URI/channel addressing, cancellation, zlib,
zstd and matching/mismatched TLS PSK. The runner requests the full qtest registry
and rejects empty or entirely skipped test selections. Logs and JSON/CSV results
are retained for 14 days; RAM files and TLS credentials are excluded.

After configuring with GnuTLS, zstd and the log trace backend, run:

.. code-block:: shell

   python3 scripts/ci/check-vfio-shmem-abi.py \
       --peer-header ../MxGPU-Virtualization/gim/inc/gim_mig_shmem.h
   python3 scripts/ci/run-vfio-shmem-tests.py \
       --build-dir build --output-dir build/vfio-shmem-results --qtest

Omit ``--qtest`` where AF_UNIX listeners are unavailable. All other checks use
socket pairs, AF_INET or stdio and were executed locally. The hosted workflow
provides the AF_UNIX environment needed by the existing qtest framework.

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

   Before migration, verify the corresponding destination range is zero by
   reading 2 MiB at offset 2 MiB in its shared RAM backing file. QMP intentionally
   rejects guest-memory access while the destination is in ``inmigrate``.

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

   Compare ``source-before.bin`` and ``target-after.bin`` byte-for-byte, then
   issue ``quit`` on both QMP connections and reap both QEMU processes.

Hardware validation requires matching AMD GIM patches, supported GPUs and the
kernel/firmware environment needed by the original driver. Compare the original
transport, source-only sharing, destination-only sharing and both ends; test
pre-copy, stop-copy, cancellation and repeated migration before measuring CPU
time, payload throughput and downtime. The software tests do not exercise GPU
DMA, firmware recovery or physical-device removal.
