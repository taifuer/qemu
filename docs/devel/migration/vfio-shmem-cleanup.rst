.. SPDX-License-Identifier: GPL-2.0-or-later

QEMU buffer ownership and control
=================================

QEMU complements the driver-owned mappings in :doc:`vfio-shmem` with direct
payload I/O, receive-buffer ownership, deferred allocation and bounded job
metadata. These mechanisms operate at different points in the transfer and
have distinct benefits. The `optimization overview`_ shows their relationship
to the shared-buffer foundation and the independent :doc:`multifd-iov` RAM
optimization.

.. _optimization overview: https://github.com/taifuer/qemu/blob/feature/vfio-migration-shmem/docs/devel/migration/optimization-overview.md

.. list-table:: QEMU mechanisms and scope
   :header-rows: 1
   :widths: 29 28 43

   * - Mechanism
     - Phase and path
     - Effect
   * - Borrowed send / directed receive
     - Shared VFIO main channel in iterative and final transfer; shared VFIO
       multifd in final transfer
     - Avoid payload staging by using leased driver mappings; detailed in
       :doc:`vfio-shmem`
   * - Owned receive buffer
     - Buffered VFIO multifd final transfer, including unmarked senders and
       destinations with sharing disabled
     - Receive data directly into its final QEMU reorder buffer
   * - Lazy legacy source buffer
     - Legacy main-channel iterative and final transfer
     - Allocate the reusable buffer only when a legacy read needs it
   * - Inline device identifier
     - Device-state multifd final transfer
     - Remove one ID heap allocation/free per admitted packet
   * - Retired receive metadata
     - VFIO multifd final transfer
     - Keep hash entries only until their completed prefix can be retired
   * - Combined receive preparation
     - Marked device-state multifd data
     - Check readiness, shared mode and metadata-window space under one lock

Receive buffer ownership
------------------------

The multifd core delivers a device payload through
``qemu_loadvm_load_state_buffer_channel()``. The dispatcher selects the device
channel callback. For a device that only implements
``SaveVMHandlers.load_state_buffer``, the generic fallback still receives a
complete buffer before calling it. VFIO has one channel callback, so there is
one authoritative decode and admission path.

``vfio_multifd_load_state_buffer_channel()`` first reads and validates the
12-byte VFIO packet header. For buffered reception it allocates the reorder
entry's ``lb->data`` and reads the payload directly into it. Compared with the
original generic whole-packet receive followed by VFIO's ``g_memdup2()``, this
removes one payload memcpy and its temporary receive allocation. It applies
with ``x-migration-shared-buffer=off`` as well as to compatibility traffic.

An unmarked sender's complete payload is received before any index wait; the
loader then replays packets in order. When the destination uses a shared ring,
that replay still copies from ``lb->data`` into RESERVE spans before COMMIT.
A marked sender with a shared destination can instead receive directly into
those spans. CONFIG retains complete reception and its normal deserialization
and load gates. These choices preserve the older sender's synchronization
semantics.

Legacy source multifd submission retains its admitted ``g_memdup2()`` payload
copy. Removing the destination's redundant buffer copy does not change the
source's packet-buffer ownership. Shared sources use the separate borrowed-iov
submission API and keep their leases until completion.

Main-channel buffer use
-----------------------

``vfio_save_setup()`` establishes ``data_buffer_size`` for reads, leases and
iteration accounting. ``vfio_save_block()`` allocates ``migration->data_buffer``
only on its first legacy main-channel read. The returned bytes are initialized
by ``read()`` before transmission, so this allocation uses ``g_try_malloc()``.
It is reused across later legacy iterations and freed and cleared by save
cleanup. An allocation failure returns ``-ENOMEM`` through the save callback.

This also covers ``auto`` fallback and sessions whose data fd is first created
in ``STOP_COPY``. Shared-only sessions need no such buffer; legacy final-phase
multifd workers already own their separate packet buffers. The maximum legacy
main-channel buffer remains 1 MiB per VF, bounded further by the queried device
stop-copy size.

Only the shared main-channel source uses the async enqueue/flush/RELEASE
sequence. The legacy source uses ``read()`` followed by ``qemu_put_buffer()``.
On the legacy destination, ``qemu_file_get_to_fd()`` already calls ``write()``
directly on the available QEMUFile buffer. There is no second QEMU payload
staging memcpy in that path. Shared directed receive replaces the data-fd
transfer with reads into mapped ranges, while preserving any QEMUFile
prefetched prefix and normal TLS behavior.

Device identifier ownership
---------------------------

``MultiFDDeviceState_t`` embeds the same 256-byte ID field used by
``MultiFDPacketDeviceState_t``. Submission copies a bounded, terminated ID into
the admitted job; packet preparation copies the inline field into the wire
header. Send-data initialization and clearing zero the field, including bytes
following the terminator. Caller mutation after admission cannot change the
queued ID. Names longer than 255 bytes keep the existing truncation and NUL.

The array replaces the per-packet ID allocation and free. On a 64-bit host it
adds 248 inline bytes compared with the former pointer. Those bytes belong to
the existing bounded send-data slots. Payload iovecs, leases and packet contexts
retain their separate ownership; the change introduces no payload pool or lock.

Receive metadata ownership
--------------------------

The original ``GArray`` grew with the highest historical packet index. The
current hash table retains only entries not yet retired from the contiguous
completed prefix. An already completed suffix remains present while an earlier
packet is missing. Payload and per-entry metadata overhead both contribute to
the queued-memory budget. Direct shared reception also uses an index window,
described in :doc:`vfio-shmem`, to bound entries whose COMMIT has completed but
whose QEMU completion notification is pending. These changes limit metadata
lifetime while preserving packet ordering and the device byte stream.

Receive preparation and lifetime
--------------------------------

``vfio_multifd_recv_prepare()`` waits for setup and, when sharing is active,
metadata-window space under one receive lock. It returns whether the caller
should use direct reception. A ready destination without a shared backend
selects buffered reception without applying a ring window. This replaces three
uncontended receive-lock acquisitions with one.

Preparation precedes metadata allocation. The outer adapter checks duplicate
indices, mode consistency, the final CONFIG boundary and the byte budget.
``vfio_multifd_recv_read()`` rechecks cancellation, final index and admission
order because they can change after preparation. CONFIG and abort wake waiting
packets; successful preparation does not reserve a future right to consume data.
The legacy loader still uses ``has_shared()`` to select its replay path.

Each shared span holds a backend reference until completion or abandonment.
A source releases only after network consumption; a destination commits only
a completely received span. Accepted callbacks drain before their context is
freed, and final backend release owns unmapping and fd closure. Source callback
counts remain distinct from backend lease counts because a callback can still
access its context after finishing its lease. Receiver admission and completed
metadata prefixes likewise remain distinct.

The consistent SYNC cut, bounded metadata window and non-interleaving multi-span
admission are specified in :doc:`vfio-shmem`. Condition waits retain their
ready/window/order attribution. Main-channel polling, coroutine waits and
flush granularity retain their existing contracts.

Validation and observation
--------------------------

Focused checks execute production code:

* ``test-multifd-device-state`` checks IDs of length 0, 3, 255 and 300, caller
  mutation, full-field wire bytes, borrowed/copy ownership, short writes,
  rejection and cancellation.
* ``test-vfio-multifd-recv`` checks unshared preparation and CONFIG/cancel races
  between preparation and read, along with ordering, window, compatibility and
  progress cases.
* ``test-vfio-migration-shmem-integration`` connects backend, submission and
  receive components over socket QIO with mapped simulated rings. Its scheduler
  and driver remain test providers.

The central coverage matrix and acceptance commands are in :doc:`vfio-shmem`.
Full VM TCP/TLS tests cover the common transport. The legacy source allocation
inside a physical VFIO device's save callback remains part of device acceptance.

The owned receive buffer removes one payload copy on the buffered multifd
receive path; lazy allocation and inline IDs reduce allocation work. Measure
those effects with allocation/copy profiles, CPU time and transfer throughput.
Shared-backend counters describe lease completion and compatibility replay;
they do not count the eliminated generic receive memcpy or every network/TLS
copy. Descriptor-count reductions for RAM have their own measurements in
:doc:`multifd-iov`.
