.. SPDX-License-Identifier: GPL-2.0

====================
Linux NVMe multipath
====================

This document describes NVMe multipath and its path selection policies supported
by the Linux NVMe host driver.


Introduction
============

The NVMe multipath feature in Linux integrates namespaces with the same
identifier into a single block device. Using multipath enhances the reliability
and stability of I/O access while improving bandwidth performance. When a user
sends I/O to this merged block device, the multipath mechanism selects one of
the underlying block devices (paths) according to the configured policy.
Different policies result in different path selections.


Policies
========

All policies follow the ANA (Asymmetric Namespace Access) mechanism, meaning
that when an optimized path is available, it will be chosen over a non-optimized
one. The NVMe multipath policies currently include numa(default),
round-robin and queue-depth.

To set the desired policy, use one of the following methods:

  1. Set the global default policy (e.g., round-robin), which is applied to
     every subsystem when it is created, using either the sysfs module
     parameter::

	echo -n "round-robin" > /sys/module/nvme_core/parameters/iopolicy

     or the kernel command line parameter "nvme_core.iopolicy=round-robin".
     Subsystems that already exist keep their current policy.

  2. Change the policy of a single subsystem at runtime::

	echo -n "queue-depth" > /sys/class/nvme-subsystem/nvme-subsys0/iopolicy

     The per-subsystem "iopolicy" attribute shows the policy currently in
     effect. Writing a supported policy name to it takes effect immediately
     for that subsystem only: the currently selected path of each namespace
     is dropped, so that subsequent I/O is dispatched according to the new
     policy, and the change is reported in the kernel log.

The list of policies supported by the kernel can be read from the read-only
"iopolicies" attribute::

	cat /sys/class/nvme-subsystem/nvme-subsys0/iopolicies

Discovery subsystems have no I/O paths and report "none" for both attributes;
writing to their "iopolicy" attribute is not supported.

The state of a path can be monitored regardless of the configured policy
through the read-only "path_state" attribute of the path device
(/sys/block/nvmeXcYnZ/path_state): "enabled" if the path is usable for I/O,
or "ctrl-down", "ana-pending" or "ns-not-ready" if the path is disabled
because its controller is not live, an ANA state change is pending, or the
namespace is not ready.


NUMA
----

The NUMA policy selects the path closest to the NUMA node of the current CPU for
I/O distribution. This policy maintains the nearest paths to each NUMA node
based on network interface connections.

Each path shows the NUMA nodes for which it is the currently selected path in
the read-only "numa_nodes" attribute (/sys/block/nvmeXcYnZ/numa_nodes), e.g.
"0-1,3". It returns empty while the subsystem's iopolicy is not "numa".

When to use the NUMA policy:
  1. Multi-core Systems: Optimizes memory access in multi-core and
     multi-processor systems, especially under NUMA architecture.
  2. High Affinity Workloads: Binds I/O processing to the CPU to reduce
     communication and data transfer delays across nodes.


Round-Robin
-----------

The round-robin policy distributes I/O requests evenly across all paths to
enhance throughput and resource utilization. Each I/O operation is sent to the
next path in sequence.

When to use the round-robin policy:
  1. Balanced Workloads: Effective for balanced and predictable workloads with
     similar I/O size and type.
  2. Homogeneous Path Performance: Utilizes all paths efficiently when
     performance characteristics (e.g., latency, bandwidth) are similar.


Queue-Depth
-----------

The queue-depth policy manages I/O requests based on the current queue depth
of each path, selecting the path with the least number of in-flight I/Os.

Each path shows the number of I/Os currently in flight on its controller in
the read-only "queue_depth" attribute (/sys/block/nvmeXcYnZ/queue_depth). It
returns empty while the subsystem's iopolicy is not "queue-depth".

When to use the queue-depth policy:
  1. High load with small I/Os: Effectively balances load across paths when
     the load is high, and I/O operations consist of small, relatively
     fixed-sized requests.
