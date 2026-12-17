.. SPDX-License-Identifier: GPL-2.0

===========================
FUSE Extent Map Passthrough
===========================

Introduction
============

An extent map is a kind of passthrough backing (see fuse-passthrough.rst) that
maps ranges of a FUSE file directly onto ranges of one or more DAX devices.  I/O
on such a file is performed by the kernel through the iomap/DAX infrastructure:
it reaches the device without a round trip to the FUSE server; a memory mapping
of the file refers to the device memory itself.

Files backed by an extent map are called extent-mapped DAX inodes below.  Note
that virtiofs uses the same ``FUSE_ATTR_DAX`` attribute flag for per inode
virtiofs DAX, which is an entirely different mechanism; extent maps are only
available on a plain ``/dev/fuse`` connection.

Setting up an extent map
========================

The kernel needs ``CONFIG_FUSE_PASSTHROUGH``, ``CONFIG_FS_DAX`` and
``CONFIG_DEV_DAX_FSDEV``.

  1. In the ``FUSE_INIT`` request the kernel offers ``FUSE_PASSTHROUGH_V2`` and
     ``FUSE_HAS_INODE_DAX``.  Extent maps require both: if the server is offered
     only one of the two, the feature is not available and must not be used.  To
     enable, the server replies with ``FUSE_PASSTHROUGH_V2`` and a non-zero
     ``max_stack_depth``.
  2. The server opens a DAX device (an fsdev character device) and registers it
     with the ``FUSE_DEV_IOC_BACKING_CREATE`` ioctl, supplying the backing ID
     to associate with it.  This requires ``CAP_SYS_RAWIO``.  A backing ID of
     zero is reserved.
  3. The server builds an extent map with the ``FUSE_NOTIFY_BACKING_MAP``
     notification.  ``fuse_notify_backing_map_out`` carries the backing ID of
     the map itself and ``FUSE_BACKING_MAP_CREATE``, and is followed by an
     array of ``struct fuse_extent``, each pointing at a range of an already
     registered DAX device backing.
  4. The server reports ``FUSE_ATTR_DAX`` in ``fuse_attr::flags`` for the
     inode.
  5. Every ``FUSE_OPEN`` or ``FUSE_CREATE`` reply for that inode sets
     ``FOPEN_PASSTHROUGH`` and the ``backing_id_64`` of the extent map.

Steps 2 and 3 can be done at any time before the open that references the map.
A map is owned by its backing ID rather than by an inode, so several inodes may
share one map.  It is released with ``FUSE_NOTIFY_BACKING_REMOVE``; the kernel
holds a reference for as long as a file referring to it is open.

Whether an inode is DAX is decided when the inode is instantiated and is fixed
for its lifetime.  A server that reports ``FUSE_ATTR_DAX`` inconsistently for
the same inode is simply ignored; the new value only takes effect once the
inode has been evicted and looked up again.

Extent map layout
=================

* ``offset``, ``length`` and ``addr`` of every extent must be page aligned and
  ``length`` must be non-zero.
* Extents must not overlap.  They need not be sorted or contiguous: the kernel
  sorts them by file offset, and an offset not covered by any extent is an I/O
  error.
* A map is uniform if its extents start at file offset zero and are contiguous
  and all of the same length.  A uniform map is resolved in O(1); any other map
  needs a binary search.
* ``FUSE_BACKING_MAP_CYCLIC`` makes a uniform map repeat after its last extent.
  This is how a striped layout over several devices is described with a small
  number of extents.
* A map can hold at most ``FUSE_MAX_EXTENTS`` (1365) extents, which is what
  fits into a single notification.

Supported operations
====================

* ``read(2)``, ``write(2)`` and their positional and vectored variants, served
  by ``dax_iomap_rw()``.
* ``mmap(2)``, served by the DAX fault path, including PMD sized faults.
* ``splice(2)``, which uses the generic copying helpers on top of the above.
* ``O_DIRECT``, which is accepted and makes no difference, since no I/O on an
  extent-mapped DAX inode is ever cached.

Operations that are not supported
=================================

The size of an extent-mapped DAX inode cannot change.  Extents can neither be
added to nor removed from an extent map, and tearing down the DAX entries of
the inode would need ``dax_break_layout()``, which is not wired up yet, to
avoid dropping entries that are still pinned by in-flight DMA.  Consequently:

* ``truncate(2)`` and ``ftruncate(2)`` fail with ``EINVAL``.
* ``open(2)`` with ``O_TRUNC`` fails with ``EINVAL``.
* ``fallocate(2)`` fails with ``EOPNOTSUPP``.
* A write past the end of the file is clamped to the file size, and fails with
  ``ENOSPC`` if that leaves nothing to write.
* ``copy_file_range(2)`` with an extent-mapped destination uses the generic copy
  mechanism, therefore clamps the size.
* A server reporting a size that differs from the cached one, in a reply to
  ``FUSE_LOOKUP``, ``FUSE_GETATTR`` or ``FUSE_SETATTR``, is violating the
  protocol and the inode is marked bad.

An extent map is also immutable once created: a ``FUSE_NOTIFY_BACKING_MAP``
without ``FUSE_BACKING_MAP_CREATE``, i.e. one that would extend an existing
map, is rejected with ``EINVAL``.

Further limitations:

* An extent-mapped DAX inode has no page cache.  ``FUSE_NOTIFY_STORE`` on such
  an inode is rejected with ``EIO`` and ``FUSE_NOTIFY_RETRIEVE`` returns no
  data.
* ``FOPEN_PASSTHROUGH`` and a matching backing are mandatory on every open of a
  DAX inode.  An open without it, or one naming a backing that is not an extent
  map on a DAX device, fails with ``EIO``.
* ``fsync(2)`` and ``fdatasync(2)`` are accepted but currently do nothing:
  neither are CPU caches flushed for the mapped range, nor is metadata synced
  to the server.

Error handling
==============

An I/O on a file offset that the extent map does not cover fails with ``EIO``.

If the DAX device reports a memory failure, the backing is flagged and the
inode is marked bad on the next I/O through it, which then fails with ``EIO``,
as does everything after it.
