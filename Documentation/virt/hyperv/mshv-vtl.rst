.. SPDX-License-Identifier: GPL-2.0

MSHV VTL userspace interface
============================

The MSHV VTL driver allows a userspace VMM running in VTL2 to manage
and run a lower VTL.

The ioctls described below operate on a VTL file descriptor returned
by ``MSHV_CREATE_VTL``.

MSHV_GET_VTL_STATS
------------------

Return a snapshot of transition counts and timing for one Linux CPU.

Set the ``cpu`` field in ``struct mshv_vtl_stats`` and set ``flags`` to
zero before calling the ioctl. All other fields are output; ``pad`` and
``reserved`` are returned as zero. Possible CPUs are accepted even when
offline. Statistics are shared across VTL file descriptors and accumulate
for the lifetime of the loaded driver.

Userspace can check for this ioctl by calling ``MSHV_CHECK_EXTENSION``
with ``MSHV_CAP_VTL_STATS`` on ``/dev/mshv``. It returns 1 when the ioctl
is supported.

.. kernel-doc:: include/uapi/linux/mshv.h
   :identifiers: mshv_vtl_stats

Accounting
~~~~~~~~~~

Each switch from VTL2 to the lower VTL increments ``to_lower_vtl_count``,
and each switch back to VTL2 increments ``to_vtl2_count``. Every switch in
an in-kernel re-entry loop is counted separately. Work or cancellation before a switch does not
add a transition.

All timestamps and durations use CLOCK_MONOTONIC nanoseconds.

* Lower-VTL intervals run from a switch to the lower VTL to the next
  switch back to VTL2.
* VTL2 intervals run from a switch back to VTL2 to the next switch to
  the lower VTL.
* Totals and maxima include completed intervals only.
* The initial VTL2 interval before the first switch is not measured.

The statistics work without tracing. They measure elapsed time,
including switch overhead and descheduling, not exclusive CPU
execution time. Only switches made through this driver's x86-64 Hyper-V
return path are measured. Intervals are not split by target VTL.

There is no reset, histogram, or transition-history buffer. Accounting
adds two clock reads and short per-CPU critical sections to each switch.

Current interval
~~~~~~~~~~~~~~~~

The ``state`` field reports the last observed software state:

* UNKNOWN: No switch has been recorded. Do not calculate an interval age.
* VTL2: Use ``snapshot_ns - last_to_vtl2_ns``.
* LOWER_VTL: Use ``snapshot_ns - last_to_lower_vtl_ns``.

Counts, durations, and transition timestamps are zero before the first
switch. The state does not prove that the CPU is currently executing in
that VTL. An offline CPU retains its last recorded statistics.

Errors
~~~~~~

* ``EINVAL``: The CPU number is outside the possible CPU set, or
  ``flags`` is not zero.
* ``EFAULT``: The userspace buffer could not be accessed.

Reading another CPU's statistics does not send an IPI to that CPU.
Readers retry if an update overlaps the snapshot; they do not hold a lock
that blocks the transition path.

Example
~~~~~~~

Using an existing VTL file descriptor::

    struct mshv_vtl_stats stats = { .cpu = 0 };

    if (ioctl(vtl_fd, MSHV_GET_VTL_STATS, &stats) == -1) {
        perror("MSHV_GET_VTL_STATS");
        return -1;
    }

    printf("cpu=%u state=%u\n"
           "to_lower_vtl_count=%llu to_vtl2_count=%llu\n"
           "last_to_lower_vtl_ns=%llu last_to_vtl2_ns=%llu\n"
           "lower_vtl_total_ns=%llu lower_vtl_max_ns=%llu\n"
           "vtl2_total_ns=%llu vtl2_max_ns=%llu\n"
           "snapshot_ns=%llu\n",
           stats.cpu, stats.state,
           (unsigned long long)stats.to_lower_vtl_count,
           (unsigned long long)stats.to_vtl2_count,
           (unsigned long long)stats.last_to_lower_vtl_ns,
           (unsigned long long)stats.last_to_vtl2_ns,
           (unsigned long long)stats.lower_vtl_total_ns,
           (unsigned long long)stats.lower_vtl_max_ns,
           (unsigned long long)stats.vtl2_total_ns,
           (unsigned long long)stats.vtl2_max_ns,
           (unsigned long long)stats.snapshot_ns);
