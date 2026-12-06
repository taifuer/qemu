.. SPDX-License-Identifier: GPL-2.0-or-later

RAM multifd iovec coalescing
============================

Scope
-----

The uncompressed RAM multifd network path already sends directly from guest
RAM and receives directly into the destination RAM mapping. This optimization
reduces the number of local I/O descriptors for adjacent pages. It adds no
payload buffer or copy, and requires no migration capability or parameter.

Both the running-guest iterative phase and the final stopped-guest RAM transfer
within pre-copy migration use this path. RAM multifd operates on guest RAM and
its dirty-page offsets independently of the driver mappings in
:doc:`vfio-shmem`. VFIO device-state multifd currently carries only final
``STOP_COPY`` data; its buffer-ownership optimizations are described in
:doc:`vfio-shmem-cleanup`. The `optimization overview`_ shows these paths.

Compressed RAM, mapped-RAM file migration, the main channel and VFIO payloads
retain their existing descriptor paths. Socket zero-copy retains its existing
configuration and completion rules.

.. _optimization overview: https://github.com/taifuer/qemu/blob/feature/vfio-migration-shmem/docs/devel/migration/optimization-overview.md

Transformation
--------------

``multifd_ram_iov()`` in ``migration/multifd-iov.h`` takes the RAM mapping,
validated host-endian page offsets, page count and page size. It walks offsets
in their existing order. A page extends the previous descriptor only when its
address equals that descriptor's end; otherwise it starts a new descriptor.
The caller provides room for one descriptor per page, so the helper allocates
no memory and returns at most the original page count.

For example, offsets expressed in pages as ``0, 1, 4, 5, 6, 2`` become three
descriptors: two pages starting at 0, three starting at 4, and one starting at
2. Payload bytes appear in precisely the original order. Holes, reverse order
and repeated offsets do not cause sorting or page removal.

Zero-page detection runs before the source builds these descriptors. Its
partitioning can change the order of normal-page offsets; the helper preserves
that resulting order. Zero-page offsets remain in the packet header and do
not become payload descriptors.

Integration and correctness
---------------------------

``multifd_send_prepare_iovs()`` in ``migration/multifd-nocomp.c`` keeps the
existing per-page construction for mapped RAM. For network transmission, it
builds coalesced descriptors after any packet-header descriptor. Thus a header
is never merged into guest RAM, even if their addresses happen to be adjacent.
With ``zero-copy-send``, the existing separate copied header write is retained
and only the RAM payload descriptors are coalesced.

``multifd_nocomp_recv()`` retains its per-page receive-bitmap updates. It builds
the same runs from the decoded normal-page offsets and passes the returned
descriptor count to ``qio_channel_readv_all()``. The mapping supplied by the
existing receive path remains the destination, including when that path uses
a COLO cache.

The packet format, offset entries, byte order, normal/zero page counts and
payload length are unchanged. The 512 KiB batch limit, channel dispatch, dirty
logging and SYNC barriers are unchanged. Each invocation starts a new vector;
runs never span packet batches or RAMBlocks. Existing QIO handling retains
responsibility for partial I/O, errors and cancellation. Buffer ownership and
zero-copy completion timing are unchanged.

Descriptor counts and observation
---------------------------------

For one batch of 128 contiguous, nonzero 4 KiB pages, the descriptor counts
are deterministic:

.. list-table:: Descriptors for a 512 KiB contiguous RAM payload
   :header-rows: 1

   * - Path
     - Previous count
     - Coalesced count
   * - Source, header included
     - 129
     - 2
   * - Source, separate zero-copy header
     - 128 payload descriptors
     - 1 payload descriptor
   * - Destination payload
     - 128
     - 1

The separate zero-copy header write is present in both versions. Scattered
pages can retain the original descriptor count. An all-zero batch has no
normal-page payload to coalesce.

These counts describe the transformation, not a measured throughput gain.
Normal socket ``writev`` already accepts multiple descriptors in one operation.
The TLS channel iterates over descriptors when calling its crypto interface,
but it also uses corking. Fewer descriptors therefore do not imply the same
reduction in socket calls or TLS records. The expected benefit is less vector
processing and fewer artificial page boundaries in the I/O interface; its
effect depends on page adjacency, TLS use and the current migration bottleneck.

The helper adds no hot-path logging. Inspect vector counts with profiling or
targeted instrumentation when measuring the optimization. Shared-VFIO session
counters describe a different payload path and do not measure these RAM runs.

Validation
----------

Build and run the focused unit target from the source directory::

    ninja -C build tests/unit/test-multifd-iov
    build/tests/unit/test-multifd-iov --tap

The test directly calls the production helper. Its independent byte-stream
oracle concatenates pages from the original offsets. Cases cover empty and
single-page inputs, contiguous/scattered/mixed/reversed/repeated offsets,
512 KiB batches, 64 KiB pages, and an adjacent header that stays separate.
QIO buffer transfers exercise descriptor slices crossing page and run
boundaries, host/network offset conversion, untouched destination holes, a
following stream tag, and a real short read followed by EOF inside a run.
The separate-header case tests vector layout; it does not enable kernel
``MSG_ZEROCOPY``.

These 13 focused cases are included in the fork acceptance runner. The central
software coverage matrix and reproduction commands are in :doc:`vfio-shmem`.

Full migration acceptance should exercise the actual sender and receiver with
TCP and TLS, multiple channels, dense nonzero RAM and mixed zero/nonzero RAM.
Verify destination contents and successful migration, then cover cancellation,
disconnect and a subsequent migration. Existing compressed and mapped-RAM
tests provide regression coverage for the paths retained by the change.

For performance comparisons, use the same guest workload, memory placement,
channel count, bandwidth limit and transport. Compare uncoalesced and coalesced
builds, recording descriptors per packet, effective RAM bytes per second,
source/destination CPU time, total migration time, downtime and guest
workload latency. Include both dense first-round traffic and sparse dirty-page
rounds. Report actual measurements separately from the descriptor-count
assertions above.
