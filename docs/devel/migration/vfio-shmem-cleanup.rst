.. SPDX-License-Identifier: GPL-2.0-or-later

Shared migration implementation cleanup
=======================================

This change simplifies the implementation introduced by the shared-buffer
transport. It addresses duplicate receive entry points, an unused source
buffer, per-packet identifier allocation, and repeated receive preparation.
It preserves the private driver ABI and both migration wire formats.

Receive dispatch
----------------

The multifd core receives each device payload through
``qemu_loadvm_load_state_buffer_channel()``. That dispatcher first selects a
device's channel callback. For a device that only implements
``SaveVMHandlers.load_state_buffer``, it receives a complete buffer and invokes
that callback instead.

The earlier ``qemu_loadvm_load_state_buffer()`` dispatcher had no remaining
callers. VFIO also registered both callback forms, although the channel form
always took precedence. This change removes the unused dispatcher and the
shadowed ``vfio_multifd_load_state_buffer()`` implementation, their declarations,
and the VFIO buffer callback registration. The generic buffered callback and
the channel dispatcher's fallback remain available to other devices.

Compatibility with an older sender remains inside VFIO's channel callback.
Packets without ``VFIO_DEVICE_STATE_ORDERED_ADMISSION`` are received completely
before an index wait, and the loader replays them in order. A shared destination
still copies that buffered payload into its ring. Configuration packets also
retain their complete-buffer path and existing load gates.

Legacy source buffer allocation
-------------------------------

``vfio_save_setup()`` previously allocated ``migration->data_buffer`` before
the migration data fd was created and before shared-mode negotiation. A shared
transfer never used this buffer. A legacy multifd stop-copy worker also has its
own packet buffer.

Setup still establishes ``data_buffer_size``, which bounds reads, shared leases
and migration iteration accounting. Allocation moves to the first legacy
main-channel read in ``vfio_save_block()``. That read fills the buffer before
any returned bytes are sent, so the allocation does not require zero-filling.
The buffer remains reusable through later legacy iterations and is freed by
the existing save cleanup.

If ``auto`` selects the legacy transport, its first main-channel read allocates
the buffer normally. An allocation failure returns ``-ENOMEM`` through the
save callback. This also covers sessions that first create their data fd in
STOP_COPY. Shared-only sessions and legacy sessions that only use the multifd
worker no longer allocate this extra buffer.

Device identifier ownership
---------------------------

``MultiFDDeviceState_t`` now embeds the same 256-byte identifier field used by
``MultiFDPacketDeviceState_t``. Submission copies a bounded, terminated ID into
the admitted job. Packet preparation copies the complete inline field into the
wire header. Existing send-data initialization and clearing zero the field,
including bytes following the terminator.

This removes the per-packet ``g_strdup()`` and matching free. The sender still
owns its identifier independently of the submitting caller. Names longer than
255 bytes retain the previous wire truncation and terminating-NUL behavior.
Payload iovecs, borrowed leases, completion callbacks and the rejection
ownership contract are unchanged.

Receive preparation
-------------------

The marked-packet path previously called ``wait_ready()``, ``has_shared()`` and
``wait_window()`` separately. ``vfio_multifd_recv_prepare()`` now performs those
checks under one receive lock. It waits for setup and, when sharing is active,
for the metadata window. It returns whether the caller should use direct
reception. A ready destination without a shared backend returns buffered mode
without applying a nonexistent ring window.

Preparation still precedes metadata allocation. The outer VFIO adapter checks
duplicate indices, mode consistency, the final configuration boundary and its
byte budget. ``vfio_multifd_recv_read()`` independently rechecks cancellation,
the final index and admission order, since those can change after preparation.
An earlier successful preparation does not grant permission to read after an
abort or an invalidating CONFIG packet.

The existing ``has_shared()`` helper remains for the legacy loader. Condition
waits still release the receive lock and retain their ready/window/order trace
attribution. Source polling, coroutine waits and flush granularity remain
unchanged by this cleanup.

Lifetime and ordering
---------------------

Shared spans continue to hold backend references until their completion or
abandonment. A source releases a borrowed span only after network consumption;
a destination commits it only after complete reception. A failed transfer
drains accepted callbacks before freeing their context, and final backend
release still owns unmapping and fd closure.

The source's pending-callback count remains distinct from the backend's live
lease count: a callback still accesses its context after finishing its lease.
On reception, admission and completed-metadata indices also remain distinct.
The SYNC dispatch cut, bounded metadata window, non-interleaving multi-span
admission and old-sender buffering are retained.

Structural effects
------------------

These are consequences of the code changes, not measured GPU performance:

.. list-table:: Allocation and control-flow changes
   :header-rows: 1
   :widths: 36 32 32

   * - Item
     - Before
     - After
   * - Unused/shadowed receive functions
     - Two implementations retained
     - Both removed
   * - Legacy main-channel source staging
     - Allocated for every save setup, up to 1 MiB per VF
     - Allocated only on the first legacy main-channel read
   * - Device ID heap allocations per admitted packet
     - One allocation and one free
     - No ID allocation or free
   * - Send-data ID storage
     - One pointer plus an allocated string
     - A 256-byte inline array; 248 additional inline bytes on a 64-bit host
   * - Uncontended marked-packet preparation
     - Three receive-lock acquisitions
     - One receive-lock acquisition

The inline storage belongs to the existing bounded send-data slots. The change
does not introduce a per-packet payload allocation, lease pool or new lock.
Lease and VFIO packet-context allocations remain separate so their ownership
and late-callback handling stay explicit.

Validation
----------

The existing regression targets cover the modified contracts:

* ``test-multifd-device-state`` includes IDs of length 0, 3, 255 and 300, caller
  mutation after admission, full-field wire comparison, completion ownership,
  short writes, rejection and cancellation.
* ``test-vfio-multifd-recv`` covers unshared preparation and cancellation or
  CONFIG invalidation between prepare and read. Existing ordered, window,
  multi-span, compatibility, cancellation and progress cases use the combined
  preparation API.
* ``test-vfio-migration-shmem-integration`` uses the combined API with actual
  socket QIO, mapped rings, forced reordering, compatibility replay, failure and
  a subsequent fresh session. Its dispatcher and driver remain test providers.
* The backend, QEMUFile and VMState suites, the full x86_64 build, and the TCG
  transport checks cover the surrounding lifetime and migration interfaces.

The resulting x86_64 build passed with ``-Werror``. All 8 sender, 24 receiver,
8 shared-integration, 24 backend, 20 QEMUFile and 25 VMState cases passed.
The software fixtures do not instantiate a physical VFIO device, so the lazy
legacy allocation's device-save callback path also requires real-device
acceptance. The optimization changes allocation timing, while retaining the
same legacy ``read()`` buffer size, framing and cleanup ownership.

The transport smoke test fixes its paused-peer cancellation attempt before
switchover using the existing ``pause-before-switchover`` capability, records
the observed phase, and disables the capability for retry. A first zlib run
timed out at QMP cancellation; seven targeted reruns and a full matrix rerun
passed before this test adjustment. Source inspection identified an existing
final-RAM-drain path that can hold BQL while network progress is blocked.
The initial timeout had no thread-stack capture, so its cause remains
unconfirmed. The fixture change makes the intended cancellation phase
explicit; it does not change the production final-RAM locking behavior.
