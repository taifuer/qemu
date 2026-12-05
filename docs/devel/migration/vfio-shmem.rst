.. SPDX-License-Identifier: GPL-2.0-or-later

Experimental AMD shared migration buffers
========================================

This fork supports the version 1 private AMD GIM shared-buffer ABI defined in
``hw/vfio/gim-mig-shmem.h``. The driver owns host RAM used for device migration.
QEMU maps a separate buffer fd and borrows contiguous ranges instead of copying
the payload through the migration data fd. The VFIO device state machine and
the opaque migration byte stream remain unchanged.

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

For this implementation set ``x-migration-multifd-transfer=off`` for the VFIO
device on both source and destination. RAM multifd can remain enabled. Shared
``on`` rejects enabled VFIO device-state multifd; shared ``auto`` retains its
existing device-state transport when VFIO multifd is enabled. QEMU does not
silently override an explicitly enabled multifd setting.

Source and destination can independently use shared buffers or read/write,
provided the device-state multifd settings agree. Both drivers still need to
support ordinary VFIO migration for compatible GPUs and device configurations.

Ownership and failure handling
------------------------------

The data fd owns the transfer session. QUERY discovers the ABI version,
direction, generation, buffer size and maximum transfer. GET_BUFFER exports a
close-on-exec fd. QEMU maps it read-only on the source and read/write on the
destination, then activates shared mode with SET_MODE. Failure after successful
ABI discovery aborts setup instead of switching transports in an uncertain
session state.

If negotiation fails after the device state ioctl creates a data fd, QEMU
closes that session and restores the requested recovery state. A failed recovery
uses the existing device reset path while preserving the original error.

At most one range is outstanding per device. PEEK borrows a source range after
the driver's GPU DMA completes. QEMU writes the existing frame header, queues
the mapped payload with ``qemu_put_buffer_async(..., false)``, and flushes the
stream before RELEASE. Network zero-copy is not enabled by this transport.

On the destination, RESERVE supplies a contiguous writable range.
``qemu_file_read_into()`` consumes any already buffered prefix and receives the
rest directly through QIOChannel, including its TLS implementation. COMMIT is
issued only after the whole reserved range has arrived. A migration frame can
span multiple reservations, including a ring wrap. The driver retains the
committed bytes until parsing and GPU restore have completed.

An interrupted or failed payload transfer leaves its range unacknowledged.
Cleanup closes the data fd to terminate the driver session, then unmaps and
closes the buffer fd. Cleanup never releases partially transmitted data or
commits partially received data. Once shared mode is active, errors abort that
migration rather than falling back to read/write.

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

Validation
----------

``tests/unit/test-vfio-migration-shmem`` tests the production backend with real
memfd mappings and a small injected ioctl provider. It covers map permissions,
ring wraps, whole-range acknowledgement, abort cleanup, unsupported probing,
invalid generations and ranges, mapping failures, and temporary/final empty
states. ``tests/unit/test-qemu-file`` exercises direct reception and stream
boundary preservation.

The software validation run for this implementation on QEMU v11.1.4 passed:

* All 11 shared-buffer backend test cases.
* All 20 QEMUFile test cases.
* All 25 existing VMState test cases.
* A full ``qemu-system-x86_64`` build with ``-Werror`` enabled.
* A TCG migration through the ``file:`` transport: a 2 MiB source RAM pattern
  was restored byte-for-byte into a destination whose corresponding RAM was
  initially zero. The source reached ``completed`` and the destination retained
  the source's stopped ``prelaunch`` state.

The existing migration qtest suite could not run in that environment because
creating an AF_UNIX stream listener returned EPERM. The file-transport check
used a stopped source and QMP over stdio. It exercises the actual VM migration
stream and RAM restoration; GPU DMA and live migration over a network remain
hardware validation items.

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
