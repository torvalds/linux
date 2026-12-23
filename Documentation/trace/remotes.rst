.. SPDX-License-Identifier: GPL-2.0

===============
Tracing Remotes
===============

:Author: Vincent Donnefort <vdonnefort@google.com>

Overview
========
Firmware and hypervisors are black boxes to the kernel. Having a way to see what
they are doing can be useful to debug both. This is where remote tracing buffers
come in. A remote tracing buffer is a ring buffer executed by the firmware or
hypervisor into memory that is memory mapped to the host kernel. This is similar
to how user space memory maps the kernel ring buffer but in this case the kernel
is acting like user space and the firmware or hypervisor is the "kernel" side.
With a trace remote ring buffer, the firmware and hypervisor can record events
for which the host kernel can see and expose to user space.

Register a remote
=================
A remote must provide a set of callbacks `struct trace_remote_callbacks` whose
description can be found below. Those callbacks allow Tracefs to enable and
disable tracing and events, to load and unload a tracing buffer (a set of
ring-buffers) and to swap a reader page with the head page, which enables
consuming reading.

.. kernel-doc:: include/linux/trace_remote.h

Once registered, an instance will appear for this remote in the Tracefs
directory **remotes/**. The files within this directory allow configuring
and reading the remote buffer (see `The File System` below).

The File System
===============
A remote tracing instance is represented by a directory in Tracefs under
**remotes/**. The layout and files within it are very similar to standard ftrace
instances. Inside the remote directory, the following files and directories are
available:

  tracing_on
	This file allows enabling or disabling the remote tracing.

  buffer_size_kb
	This file displays and allows changing the size of the per-CPU ring
	buffers used by the remote. It also shows if the buffer is **loaded** or
	**unloaded**. To change the size, the remote buffers must be unloaded
	first. Remote buffers are automatically unloaded when **tracing_on** is
	off, no one is reading the buffer (either by accessing **trace_pipe** or
	when **dmesg** is on) and no events remain in the buffer.

  trace
	Display the human-readable content of the remote buffers. Reading this
	file is non-consuming. Writing to this file clears the ring buffers.

  trace_pipe
	Similar to **trace** but reading it consumes the events from the ring
	buffers (consuming read). It blocks if there are no new events.

  dmesg
	When enabled, all events from the remote are redirected to the kernel
	dmesg. This is similar to the **tp_printk** option for in-kernel events.
	It counts as a reader of the remote buffers and prevents unloading.

  dump_on_panic
	When enabled, the remote tracing buffer is dumped to the console when a
	kernel panic occurs.

  poll_ms
	Modifies the polling interval for the trace_remote.

  per_cpu/
	This directory contains subdirectories for each possible CPU (e.g.,
	**cpu0/**, **cpu1/** ...)

  per_cpu/cpuX/trace
	This is similar to the **trace** file, but it will only display the data
	specific for the CPU. If written to, it only clears the specific CPU
	buffer.

  per_cpu/cpuX/trace_pipe
	This is similar to the **trace_pipe** file, and is a consuming read, but
	it will only display (and consume) the data specific to the CPU.

  events/
	This directory contains remote events that can be enabled or disabled.

  events/enable
	Allows enabling or disabling all the remote events.


Declare a remote event
======================
Macros are provided to ease the declaration of remote events, in a similar
fashion to in-kernel events. A declaration must provide an ID, a description of
the event arguments and how to print the event:

.. code-block:: c

	REMOTE_EVENT(foo, EVENT_FOO_ID,
		RE_STRUCT(
			re_field(u64, bar)
		),
		RE_PRINTK("bar=%lld", __entry->bar)
	);

Then those events must be declared in a C file with the following:

.. code-block:: c

	#define REMOTE_EVENT_INCLUDE_FILE foo_events.h
	#include <trace/define_remote_events.h>

This will provide a `struct remote_event remote_event_foo` that can be given to
`trace_remote_register`.

Registered events appear in the remote directory under **events/**.

Simple ring-buffer
==================
A simple implementation for a ring-buffer writer can be found in
kernel/trace/simple_ring_buffer.c.

.. kernel-doc:: include/linux/simple_ring_buffer.h
