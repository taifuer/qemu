Migration features
==================

Migration has plenty of features to support different use cases.

This fork's `migration optimization overview
<https://github.com/taifuer/qemu/blob/feature/vfio-migration-shmem/docs/devel/migration/optimization-overview.md>`_
compares the original and current VFIO and RAM paths with Mermaid diagrams.

The `final RAM drain cancellation analysis
<https://github.com/taifuer/qemu/blob/feature/vfio-migration-shmem/docs/devel/migration/ram-final-drain-cancel.md>`_
documents lock dependencies, the fix and controlled recovery tests.

.. toctree::
   :maxdepth: 2

   postcopy
   dirty-limit
   multifd-iov
   vfio
   vfio-shmem
   vfio-shmem-cleanup
   virtio
   mapped-ram
   CPR
   qpl-compression
   uadk-compression
   qatzip-compression
   xbzrle
