#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""ttimechart.py - interactive perf timechart written using textual.

Reads a perf.data file, typically created with 'perf timechart record', or
records events in live mode, and displays per-CPU and per-task timelines in
the terminal. Scheduler (sched:sched_switch, sched:sched_wakeup), power
(power:cpu_idle, power:cpu_frequency) and I/O syscall (perf timechart record
-I) tracepoints are understood. Unlike 'perf timechart', which writes an SVG
file, the timeline can be zoomed, panned and queried interactively.

Usage:
    perf timechart record [-I] -- <workload>
    perf timechart --tui
    perf timechart --live [-I] [--window <seconds>] [-- <workload>]
or:
    perf script ttimechart [-i perf.data]
    perf script ttimechart -- --live [-I] [--window <seconds>] [-- <workload>]
"""
from __future__ import annotations

from abc import ABC, abstractmethod
import argparse
import array
import bisect
from collections import defaultdict, deque
from dataclasses import dataclass, replace
import fcntl
import math
import os
import queue
import select
import shlex
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import termios
import threading
from time import monotonic, monotonic_ns
from typing import (Any, Callable, Deque, Dict, List, Mapping, NoReturn, Optional, Sequence, Set,
                    Tuple, Union)

import perf
from rich.segment import Segment
from rich.style import Style
from textual import events, on, work
from textual.app import App, ComposeResult
from textual.binding import Binding
from textual.color import Color
from textual.geometry import Size
from textual.message import Message
from textual.reactive import reactive
from textual.scroll_view import ScrollView
from textual.strip import Strip
from textual.widgets import DataTable, Footer, Header, Static, TabbedContent, TabPane
from textual.widgets.data_table import CellDoesNotExist, RowDoesNotExist

# Task states, SLEEPING and UNKNOWN aren't drawn.
STATE_UNKNOWN = -1
STATE_SLEEPING = 0
STATE_RUNNING = 1
STATE_WAITING = 2
STATE_BLOCKED = 3
NUM_STATES = 4
STATE_NAMES = {
    STATE_UNKNOWN: "unknown",
    STATE_SLEEPING: "sleeping",
    STATE_RUNNING: "running",
    STATE_WAITING: "runnable (waiting for a CPU)",
    STATE_BLOCKED: "blocked (uninterruptible)",
}

# I/O types, matching builtin-timechart.c.
IOTYPE_READ = 0
IOTYPE_WRITE = 1
IOTYPE_SYNC = 2
IOTYPE_TX = 3
IOTYPE_RX = 4
IOTYPE_POLL = 5
NUM_IOTYPES = 6
IOTYPE_NAMES = ["read", "write", "sync", "tx", "rx", "poll"]

IO_SYSCALLS = {
    "read": IOTYPE_READ, "pread64": IOTYPE_READ, "readv": IOTYPE_READ,
    "preadv": IOTYPE_READ,
    "write": IOTYPE_WRITE, "pwrite64": IOTYPE_WRITE, "writev": IOTYPE_WRITE,
    "pwritev": IOTYPE_WRITE,
    "sync": IOTYPE_SYNC, "sync_file_range": IOTYPE_SYNC, "fsync": IOTYPE_SYNC,
    "msync": IOTYPE_SYNC,
    "recvfrom": IOTYPE_RX, "recvmmsg": IOTYPE_RX, "recvmsg": IOTYPE_RX,
    "sendto": IOTYPE_TX, "sendmsg": IOTYPE_TX, "sendmmsg": IOTYPE_TX,
    "epoll_pwait": IOTYPE_POLL, "epoll_wait": IOTYPE_POLL, "poll": IOTYPE_POLL,
    "ppoll": IOTYPE_POLL, "pselect6": IOTYPE_POLL, "select": IOTYPE_POLL,
}

# Trace flags for interrupt context in the common_flags tracepoint field.
TRACE_FLAG_HARDIRQ = 0x08
TRACE_FLAG_SOFTIRQ = 0x10
# Value of state in power:cpu_idle when leaving idle.
PWR_EVENT_EXIT = 0xffffffff
# Width of the row label column.
LABEL_WIDTH = 28
# Characters for drawing fractional bars.
BARS = " ▁▂▃▄▅▆▇█"
NSEC_PER_SEC = 1_000_000_000

# Default seconds of history kept and shown in live mode.
LIVE_WINDOW = 10.0
# Bounds on the seconds between refreshes of the live display. Within them
# the time is adapted to the measured cost of a refresh, which reflects the
# machine's speed and load, so that refreshing takes about
# LIVE_REFRESH_FRACTION of the time and the rest is left for processing events.
LIVE_MIN_REFRESH = 0.1
LIVE_MAX_REFRESH = 2.0
LIVE_REFRESH_FRACTION = 0.2
# If processing events falls behind, refreshes are slowed by up to this factor.
LIVE_MAX_BACKOFF = 8.0
# Bounds on the seconds between asking perf record to read its buffers.
LIVE_MIN_FLUSH = 0.05
LIVE_MAX_FLUSH = 1.0
# Size requested for the pipe of recorded data, to absorb bursts of events.
LIVE_PIPE_SIZE = 1 << 20


def fmt_duration(nsecs: float) -> str:
    """Format a duration in nanoseconds with an appropriate unit."""
    if nsecs >= NSEC_PER_SEC:
        return f"{nsecs / NSEC_PER_SEC:.3f}s"
    if nsecs >= 1_000_000:
        return f"{nsecs / 1_000_000:.3f}ms"
    if nsecs >= 1_000:
        return f"{nsecs / 1_000:.3f}us"
    return f"{nsecs:.0f}ns"


def escape(text: str) -> str:
    """Escape text, such as a task name, for use in textual markup.

    rich.markup.escape doesn't escape tags like "[1]", the name given to tasks
    with an unknown command, but textual fails to parse them.
    """
    return text.replace("[", "\\[")


def make_fixed_length_string(s: str, length: int, pad_char: str = ' ') -> str:
    """Truncate or right pad s so that it is length characters long."""
    return s[:length] if len(s) > length else s.ljust(length, pad_char)


def bar_char(frac: float) -> str:
    """A block character whose height represents frac, in the range [0, 1]."""
    if frac <= 0:
        return BARS[0]
    return BARS[max(1, min(8, round(frac * 8)))]


class SegmentList:
    """A time ordered list of non-overlapping [start, end) segments.

    Each segment has a small integer key, used for computing coverage, and
    arbitrary associated data.
    """
    def __init__(self) -> None:
        self.starts: List[int] = []
        self.ends: List[int] = []
        self.keys: List[int] = []
        self.data: List[Any] = []

    def __len__(self) -> int:
        return len(self.starts)

    def add(self, start: int, end: int, key: int, data: Any = None,
            merge: bool = True) -> int:
        """Append a segment, segments must be added in time order.

        A segment continuing the last one with the same key and data extends
        it when merge is true, such as when live mode closes a still open
        state, see TimechartData.checkpoint(). Returns the duration added.
        """
        if end <= start:
            return 0
        if self.ends and start <= self.ends[-1]:
            if merge and start == self.ends[-1] and key == self.keys[-1] and data == self.data[-1]:
                self.ends[-1] = end
                return end - start
            # Clip overlaps caused by inconsistent data.
            start = self.ends[-1]
            if end <= start:
                return 0
        self.starts.append(start)
        self.ends.append(end)
        self.keys.append(key)
        self.data.append(data)
        return end - start

    def find(self, time: float) -> int:
        """Index of the segment containing time or -1."""
        i = bisect.bisect_right(self.starts, time) - 1
        if i >= 0 and time < self.ends[i]:
            return i
        return -1

    def num_ending_by(self, time: float) -> int:
        """Number of segments ending at or before time, which are the first ones."""
        return bisect.bisect_right(self.ends, time)

    def prune(self, time: int) -> None:
        """Remove segments ending at or before time and clip any straddling time."""
        num = self.num_ending_by(time)
        if num:
            del self.starts[:num]
            del self.ends[:num]
            del self.keys[:num]
            del self.data[:num]
        if self.starts and self.starts[0] < time:
            self.starts[0] = time

    def last_before(self, time: float) -> int:
        """Index of the last segment starting at or before time or -1."""
        return bisect.bisect_right(self.starts, time) - 1

    def next_change(self, time: float) -> Optional[int]:
        """The first segment start or end after time."""
        candidates = []
        i = bisect.bisect_right(self.starts, time)
        if i < len(self.starts):
            candidates.append(self.starts[i])
        i = bisect.bisect_right(self.ends, time)
        if i < len(self.ends):
            candidates.append(self.ends[i])
        return min(candidates) if candidates else None

    def prev_change(self, time: float) -> Optional[int]:
        """The last segment start or end before time."""
        candidates = []
        i = bisect.bisect_left(self.starts, time) - 1
        if i >= 0:
            candidates.append(self.starts[i])
        i = bisect.bisect_left(self.ends, time) - 1
        if i >= 0:
            candidates.append(self.ends[i])
        return max(candidates) if candidates else None

    def coverage(self, t0: float, dt: float, width: int, nkeys: int,
                 weight_fn=None) -> List[List[float]]:
        """Time covered by each key in each of width columns of size dt.

        If weight_fn is given then, rather than the time covered, the time
        covered multiplied by weight_fn(data) is accumulated.
        """
        cols = [[0.0] * nkeys for _ in range(width)]
        t1 = t0 + dt * width
        i = bisect.bisect_right(self.ends, t0)
        num = len(self.starts)
        while i < num and self.starts[i] < t1:
            start = max(self.starts[i], t0)
            end = min(self.ends[i], t1)
            key = self.keys[i]
            weight = weight_fn(self.data[i]) if weight_fn else 1.0
            x0 = min(int((start - t0) / dt), width - 1)
            x1 = min(int((end - t0) / dt), width - 1)
            if x0 == x1:
                cols[x0][key] += (end - start) * weight
            else:
                cols[x0][key] += (t0 + (x0 + 1) * dt - start) * weight
                for x in range(x0 + 1, x1):
                    cols[x][key] += dt * weight
                cols[x1][key] += (end - (t0 + x1 * dt)) * weight
            i += 1
        return cols


class Task:
    """Scheduling and I/O history of a single thread."""
    def __init__(self, tid: int, comm: str) -> None:
        self.tid = tid
        self.comm = comm
        self.comms: List[str] = [comm]
        self.state = STATE_UNKNOWN
        self.since = 0
        self.cpu = -1
        # Segments with a state key and the CPU as data.
        self.segs = SegmentList()
        # Segments with an I/O type key and (fd, ret) as data.
        self.io = SegmentList()
        self.io_pending: Optional[Tuple[int, int, int]] = None
        # Wakeups of this task as (time, waker tid) pairs.
        self.wakeups: List[Tuple[int, int]] = []
        # Times when this task was switched out.
        self.switch_times: List[int] = []
        self.totals = [0] * NUM_STATES
        self.io_bytes = 0

    @property
    def switches(self) -> int:
        """Number of context switches out of this task in the kept history."""
        return len(self.switch_times)

    def name(self) -> str:
        """Name for the task used in labels."""
        return f"{self.comm} ({self.tid})"

    def set_comm(self, comm: Optional[str]) -> None:
        """Update the task's command name."""
        if not comm or comm == self.comm:
            return
        if self.comms == [f"[{self.tid}]"]:
            self.comms = [comm]
        elif comm not in self.comms:
            self.comms.append(comm)
        self.comm = comm

    def change_state(self, time: int, state: int, cpu: int = -1) -> None:
        """Record the current state as a segment and switch to a new state."""
        if self.state in (STATE_RUNNING, STATE_WAITING, STATE_BLOCKED) and time > self.since:
            self.totals[self.state] += self.segs.add(self.since, time, self.state, self.cpu)
        self.state = state
        self.since = max(self.since, time)
        if cpu >= 0:
            self.cpu = cpu

    def passes_filter(self, filters: Sequence[str]) -> bool:
        """Does the task match one of the process filters (pid or name)?"""
        if not filters:
            return True
        return any(f == str(self.tid) or f in self.comms for f in filters)

    def prune(self, time: int) -> None:
        """Discard history ending at or before time, removing it from the totals."""
        segs = self.segs
        num = segs.num_ending_by(time)
        for i in range(num):
            self.totals[segs.keys[i]] -= segs.ends[i] - segs.starts[i]
        if num < len(segs.starts) and segs.starts[num] < time:
            self.totals[segs.keys[num]] -= time - segs.starts[num]
        segs.prune(time)
        io = self.io
        for i in range(io.num_ending_by(time)):
            ret = io.data[i][1]
            if ret > 0 and io.keys[i] in (IOTYPE_READ, IOTYPE_WRITE, IOTYPE_TX, IOTYPE_RX):
                self.io_bytes -= ret
        io.prune(time)
        if self.io_pending and self.io_pending[0] < time:
            self.io_pending = (time, self.io_pending[1], self.io_pending[2])
        del self.wakeups[:bisect.bisect_right(self.wakeups, (time, sys.maxsize))]
        del self.switch_times[:bisect.bisect_right(self.switch_times, time)]
        if self.since < time:
            self.since = time

    def is_empty(self) -> bool:
        """Is there no history or pending state, so the task can be forgotten?"""
        return (not self.segs and not self.io and not self.wakeups and
                not self.switch_times and self.io_pending is None and
                self.state in (STATE_SLEEPING, STATE_UNKNOWN))


class Cpu:
    """Activity on a single CPU."""
    def __init__(self, cpu: int) -> None:
        self.cpu = cpu
        self.cur_tid = -1
        self.since = 0
        # Busy segments, key 1, with the running tid as data.
        self.run = SegmentList()
        # Idle state segments, key 1, with the C-state as data.
        self.cstate = SegmentList()
        self.cstate_cur: Optional[Tuple[int, int]] = None
        # Frequency segments, key 1, with the frequency in kHz as data.
        self.pstate = SegmentList()
        self.pstate_cur: Optional[Tuple[int, int]] = None

    def prune(self, time: int) -> None:
        """Discard history ending at or before time."""
        self.run.prune(time)
        self.cstate.prune(time)
        self.pstate.prune(time)
        self.since = max(self.since, time)
        if self.cstate_cur and self.cstate_cur[0] < time:
            self.cstate_cur = (time, self.cstate_cur[1])
        if self.pstate_cur and self.pstate_cur[0] < time:
            self.pstate_cur = (time, self.pstate_cur[1])


class LoadCancelled(Exception):
    """Raised from the sample callback to stop processing events early."""


class TimechartData:
    """Builds per-task and per-CPU timelines from perf events.

    The data may be displayed while it is loaded in another thread, lock must
    be held when modifying it or when reading it from another thread.
    """
    # Number of samples between checks for cancellation and progress.
    PROGRESS_INTERVAL = 1000
    # Minimum and maximum time between calls to the progress callback.
    PROGRESS_SECONDS = 1.0
    PROGRESS_MAX_SECONDS = 10.0
    # Updating the views costs more as more data is loaded, so the time between
    # progress calls grows as this fraction of the time spent loading. This
    # bounds the fraction of the load time spent updating the views.
    PROGRESS_FRACTION = 0.25

    def __init__(self) -> None:
        self.tasks: Dict[int, Task] = {}
        self.cpus: Dict[int, Cpu] = {}
        self.first_time = 0
        self.last_time = 0
        self.min_freq = 0
        self.max_freq = 0
        self.max_cstate = 0
        self.sched_events = 0
        self.power_events = 0
        self.io_events = 0
        self.nr_samples = 0
        self.unhandled: Dict[str, int] = defaultdict(int)
        self.session: Optional[perf.session] = None
        # Evsel name and event handler, keyed by sample ID.
        self._handlers: Dict[int, Tuple[str, Optional[Callable[[int, perf.sample_event],
                                                               None]]]] = {}
        self.lock = threading.Lock()
        # Set, possibly from another thread, to stop processing events.
        self.cancelled = False
        # Called periodically, see PROGRESS_FRACTION, while processing events.
        self.progress: Optional[Callable[[], None]] = None
        self.start_progress = monotonic()
        self.last_progress = self.start_progress
        # History before this time has been discarded, see prune().
        self.pruned_to = 0
        # Recording was paused until this time, see mark_gap().
        self.resumed_at = 0
        # Times when recording resumed after pauses; open states before each
        # gap are closed once an event at or after it is processed, see mark_gap().
        self.gaps: Deque[int] = deque()
        # Process and thread IDs whose I/O events should be ignored.
        self.ignore_pids: Set[int] = set()

    def has_events(self) -> bool:
        """Were any events that can be displayed processed?"""
        return bool(self.sched_events or self.power_events or self.io_events)

    def start_time(self) -> int:
        """Start of the history that is kept."""
        return max(self.first_time, self.pruned_to)

    def state_start(self) -> int:
        """Start of the recorded history in which a state was first seen."""
        return max(self.start_time(), self.resumed_at)

    def mark_gap(self, time: int) -> None:
        """Note that recording, paused for a while, resumes at time, the lock must be held.

        Events weren't recorded while paused, so the states at the pause aren't
        known to have continued. They are closed before the first event after
        time is processed, the events are processed in time order.
        """
        if not self.gaps or time > self.gaps[-1]:
            self.gaps.append(time)

    def _close_gap(self, resumed_at: int) -> None:
        """Close open states at the last event before the gap, see mark_gap()."""
        end = self.last_time
        for task in self.tasks.values():
            task.change_state(end, STATE_UNKNOWN)
            task.io_pending = None
        for c in self.cpus.values():
            if c.cur_tid > 0:
                c.run.add(c.since, end, 1, c.cur_tid)
            c.cur_tid = -1
            if c.cstate_cur:
                c.cstate.add(c.cstate_cur[0], end, 1, c.cstate_cur[1])
                c.cstate_cur = None
            if c.pstate_cur:
                c.pstate.add(c.pstate_cur[0], end, 1, c.pstate_cur[1])
                c.pstate_cur = None
        self.resumed_at = resumed_at

    def prune(self, time: int) -> None:
        """Discard history ending at or before time, the lock must be held.

        Live mode uses this to bound the memory used to the displayed window.
        Tasks left without history are forgotten, if they run again they are
        recreated.
        """
        if time <= self.pruned_to:
            return
        self.pruned_to = time
        for c in self.cpus.values():
            c.prune(time)
        for tid, task in list(self.tasks.items()):
            task.prune(time)
            if task.is_empty():
                del self.tasks[tid]

    def session_comm(self, tid: int) -> Optional[str]:
        """Current command name of tid in the session, ignoring unset ':tid' placeholders."""
        if not self.session:
            return None
        try:
            thread = self.session.find_thread(tid)
            comm = thread.comm() if thread else None
        except (OSError, ValueError, KeyError, RuntimeError, TypeError, AttributeError):
            return None
        return None if not comm or comm == f":{tid}" else comm

    def task(self, tid: int, comm: Optional[str] = None) -> Task:
        """Find or create a task."""
        task = self.tasks.get(tid)
        if not comm:
            comm = self.session_comm(tid)
        if task is None:
            task = Task(tid, comm or f"[{tid}]")
            self.tasks[tid] = task
        else:
            task.set_comm(comm)
        return task

    def cpu(self, cpu: int) -> Cpu:
        """Find or create a CPU."""
        c = self.cpus.get(cpu)
        if c is None:
            c = Cpu(cpu)
            self.cpus[cpu] = c
        return c

    def sched_switch(self, time: int, cpu: int, prev_tid: int, prev_comm: Optional[str],
                     prev_state: int, next_tid: int, next_comm: Optional[str]) -> None:
        """Process a sched:sched_switch event."""
        self.sched_events += 1
        c = self.cpu(cpu)
        if c.cur_tid == -1 and prev_tid != 0:
            # Assume the task was running from the start of the trace.
            c.cur_tid = prev_tid
            c.since = self.state_start()
        if c.cur_tid > 0:
            c.run.add(c.since, time, 1, c.cur_tid)
            if c.cur_tid != prev_tid:
                # The switch away from the task that was running was lost.
                old = self.tasks.get(c.cur_tid)
                if old and old.state == STATE_RUNNING and old.cpu == cpu:
                    old.change_state(time, STATE_UNKNOWN)
        c.cur_tid = next_tid
        c.since = time

        if prev_tid != 0:
            prev = self.task(prev_tid, prev_comm)
            if prev.state == STATE_UNKNOWN:
                prev.state = STATE_RUNNING
                # Not before history already recorded, such as when the task's
                # switch out and back in were lost.
                prev.since = max(prev.since, self.state_start())
                prev.cpu = cpu
            # Ignore bits like TASK_REPORT_MAX used to report preemption.
            state = prev_state & 0xff
            if state == 0:
                new_state = STATE_WAITING
            elif state & 2:
                new_state = STATE_BLOCKED
            else:
                new_state = STATE_SLEEPING
            prev.change_state(time, new_state)
            if prev.switch_times and time < prev.switch_times[-1]:
                bisect.insort(prev.switch_times, time)
            else:
                prev.switch_times.append(time)

        if next_tid != 0:
            nxt = self.task(next_tid, next_comm)
            nxt.change_state(time, STATE_RUNNING, cpu)

    def sched_wakeup(self, time: int, wakee: int, comm: Optional[str], waker: int) -> None:
        """Process a sched:sched_wakeup or sched:sched_wakeup_new event."""
        self.sched_events += 1
        if wakee == 0:
            return
        task = self.task(wakee, comm)
        if task.wakeups and time < task.wakeups[-1][0]:
            bisect.insort(task.wakeups, (time, waker))
        else:
            task.wakeups.append((time, waker))
        if task.state in (STATE_UNKNOWN, STATE_SLEEPING, STATE_BLOCKED):
            task.change_state(time, STATE_WAITING)

    def cstate_start(self, time: int, cpu: int, state: int) -> None:
        """Enter an idle state."""
        self.power_events += 1
        c = self.cpu(cpu)
        if c.cstate_cur:
            c.cstate.add(c.cstate_cur[0], time, 1, c.cstate_cur[1])
        c.cstate_cur = (time, state)
        self.max_cstate = max(self.max_cstate, state)

    def cstate_end(self, time: int, cpu: int) -> None:
        """Leave an idle state."""
        self.power_events += 1
        c = self.cpu(cpu)
        if c.cstate_cur:
            c.cstate.add(c.cstate_cur[0], time, 1, c.cstate_cur[1])
            c.cstate_cur = None

    def pstate_change(self, time: int, cpu: int, freq: int) -> None:
        """Change of CPU frequency, freq is in kHz."""
        if freq <= 0 or freq > 8000000:
            return
        self.power_events += 1
        c = self.cpu(cpu)
        if c.pstate_cur:
            c.pstate.add(c.pstate_cur[0], time, 1, c.pstate_cur[1])
        c.pstate_cur = (time, freq)
        self.max_freq = max(self.max_freq, freq)
        self.min_freq = freq if not self.min_freq else min(self.min_freq, freq)

    def io_enter(self, time: int, tid: int, iotype: int, fd: int, pid: int = 0) -> None:
        """Entry to an I/O syscall."""
        if tid in self.ignore_pids or (pid and pid in self.ignore_pids):
            return
        self.io_events += 1
        self.task(tid).io_pending = (time, iotype, fd)

    def io_exit(self, time: int, tid: int, iotype: int, ret: int, pid: int = 0) -> None:
        """Exit from an I/O syscall."""
        if tid in self.ignore_pids or (pid and pid in self.ignore_pids):
            return
        self.io_events += 1
        task = self.task(tid)
        pending = task.io_pending
        task.io_pending = None
        if not pending or pending[1] != iotype:
            return
        start = max(pending[0], task.io.ends[-1] if task.io.ends else 0)
        if task.io.add(start, max(time, start + 1), iotype, (pending[2], ret),
                       merge=False) > 0:
            if ret > 0 and iotype in (IOTYPE_READ, IOTYPE_WRITE, IOTYPE_TX, IOTYPE_RX):
                task.io_bytes += ret

    def _on_sched_switch(self, time: int, sample: perf.sample_event) -> None:
        self.sched_switch(time, sample.sample_cpu, sample.prev_pid,
                          getattr(sample, "prev_comm", None), sample.prev_state,
                          sample.next_pid, getattr(sample, "next_comm", None))

    def _on_sched_wakeup(self, time: int, sample: perf.sample_event) -> None:
        waker = getattr(sample, "common_pid", sample.sample_tid)
        flags = getattr(sample, "common_flags", 0)
        if flags & (TRACE_FLAG_HARDIRQ | TRACE_FLAG_SOFTIRQ):
            waker = -1
        self.sched_wakeup(time, sample.pid, getattr(sample, "comm", None), waker)

    def _cstate(self, time: int, cpu: int, state: int) -> None:
        if (state & 0xffffffff) == PWR_EVENT_EXIT:
            self.cstate_end(time, cpu)
        else:
            self.cstate_start(time, cpu, state)

    def _on_cpu_idle(self, time: int, sample: perf.sample_event) -> None:
        self._cstate(time, sample.cpu_id, sample.state)

    def _on_power_start(self, time: int, sample: perf.sample_event) -> None:
        self._cstate(time, sample.cpu_id, sample.value)

    def _on_power_end(self, time: int, sample: perf.sample_event) -> None:
        self.cstate_end(time, sample.sample_cpu)

    def _on_cpu_frequency(self, time: int, sample: perf.sample_event) -> None:
        self.pstate_change(time, sample.cpu_id, sample.state)

    def _on_power_frequency(self, time: int, sample: perf.sample_event) -> None:
        self.pstate_change(time, sample.cpu_id, sample.value)

    def _handler_for(self, name: str) -> Optional[Callable[[int, perf.sample_event], None]]:
        """Find the handler for events with the given evsel name."""
        handlers: Dict[str, Callable[[int, perf.sample_event], None]] = {
            "sched:sched_switch": self._on_sched_switch,
            "sched:sched_wakeup": self._on_sched_wakeup,
            "sched:sched_wakeup_new": self._on_sched_wakeup,
            "power:cpu_idle": self._on_cpu_idle,
            "power:power_start": self._on_power_start,
            "power:power_end": self._on_power_end,
            "power:cpu_frequency": self._on_cpu_frequency,
            "power:power_frequency": self._on_power_frequency,
        }
        if name in handlers:
            return handlers[name]
        if name.startswith("syscalls:sys_enter_") and name[19:] in IO_SYSCALLS:
            iotype = IO_SYSCALLS[name[19:]]
            return lambda time, sample: self.io_enter(time, sample.sample_tid, iotype,
                                                      getattr(sample, "fd", -1),
                                                      getattr(sample, "sample_pid", 0))
        if name.startswith("syscalls:sys_exit_") and name[18:] in IO_SYSCALLS:
            iotype = IO_SYSCALLS[name[18:]]
            return lambda time, sample: self.io_exit(time, sample.sample_tid, iotype,
                                                     sample.ret,
                                                     getattr(sample, "sample_pid", 0))
        return None

    def process_event(self, sample: perf.sample_event) -> None:
        """Callback from perf.session for each sample."""
        if self.cancelled:
            raise LoadCancelled()
        with self.lock:
            if not self._process_event(sample):
                return
            samples = self.nr_samples
        if samples % self.PROGRESS_INTERVAL == 0:
            now = monotonic()
            interval = min(max(self.PROGRESS_SECONDS,
                               (now - self.start_progress) * self.PROGRESS_FRACTION),
                           self.PROGRESS_MAX_SECONDS)
            if now - self.last_progress >= interval:
                with self.lock:
                    self.update_comms()
                if self.progress:
                    # Must not hold the lock as the callback may read the data.
                    self.progress()
                # Time from when the callback, that may block, returns.
                self.last_progress = monotonic()

    def _process_event(self, sample: perf.sample_event) -> bool:
        """Update the data from a sample, the lock must be held."""
        # Computing the evsel name and matching it is relatively expensive,
        # so cache the result by sample ID. Each ID belongs to a single evsel.
        sample_id = sample.sample_id
        cached = self._handlers.get(sample_id)
        if cached is None:
            name = str(sample.evsel)
            if name.startswith("evsel(") and name.endswith(")"):
                name = name[6:-1]
            cached = (name, self._handler_for(name))
            self._handlers[sample_id] = cached
        name, handler = cached
        if self.ignore_pids and name.startswith("syscalls:"):
            tid = sample.sample_tid
            pid = getattr(sample, "sample_pid", 0)
            if tid in self.ignore_pids or (pid and pid in self.ignore_pids):
                return False

        self.nr_samples += 1
        time = sample.sample_time
        if self.gaps and time >= self.gaps[0]:
            resumed_at = self.gaps.popleft()
            while self.gaps and time >= self.gaps[0]:
                resumed_at = self.gaps.popleft()
            self._close_gap(resumed_at)
        if not self.first_time or time < self.first_time:
            self.first_time = time
        self.last_time = max(self.last_time, time)

        if handler is None:
            self.unhandled[name] += 1
            return True
        try:
            handler(time, sample)
        except AttributeError:
            self.unhandled[name] += 1
        return True

    def update_comms(self) -> None:
        """Refresh task command names from the session, the lock must be held."""
        if not self.session:
            return
        for tid, task in self.tasks.items():
            task.set_comm(self.session_comm(tid))

    def checkpoint(self) -> None:
        """Extend open task, CPU, idle and frequency states to last_time.

        Live mode calls this before displaying and pruning so that states that
        haven't changed recently are shown up to the latest event, rather than
        only once they end. The lock must be held.
        """
        end = self.last_time
        if not end:
            return
        for task in self.tasks.values():
            if task.state in (STATE_RUNNING, STATE_WAITING, STATE_BLOCKED) and end > task.since:
                task.totals[task.state] += task.segs.add(task.since, end, task.state, task.cpu)
                task.since = end
        for c in self.cpus.values():
            if c.cur_tid > 0 and end > c.since:
                c.run.add(c.since, end, 1, c.cur_tid)
                c.since = end
            if c.cstate_cur and end > c.cstate_cur[0]:
                c.cstate.add(c.cstate_cur[0], end, 1, c.cstate_cur[1])
                c.cstate_cur = (end, c.cstate_cur[1])
            if c.pstate_cur and end > c.pstate_cur[0]:
                c.pstate.add(c.pstate_cur[0], end, 1, c.pstate_cur[1])
                c.pstate_cur = (end, c.pstate_cur[1])

    def finish(self) -> None:
        """Close open segments at the end of the trace."""
        with self.lock:
            self.update_comms()
            end = self.last_time
            for task in self.tasks.values():
                task.change_state(end, STATE_UNKNOWN)
            for c in self.cpus.values():
                if c.cur_tid > 0:
                    c.run.add(c.since, end, 1, c.cur_tid)
                if c.cstate_cur:
                    c.cstate.add(c.cstate_cur[0], end, 1, c.cstate_cur[1])
                    c.cstate_cur = None
                if c.pstate_cur:
                    c.pstate.add(c.pstate_cur[0], end, 1, c.pstate_cur[1])
                    c.pstate_cur = None

    def fmt_time(self, time: float) -> str:
        """Format an absolute timestamp relative to the trace start."""
        return f"{(time - self.first_time) / NSEC_PER_SEC:.6f}s"

    def task_name(self, tid: int) -> str:
        """Name of a task, or a description for special tids."""
        if tid == 0:
            return "idle"
        if tid < 0:
            return "interrupt"
        task = self.tasks.get(tid)
        return task.name() if task else f"[{tid}]"

    def sched_tasks(self, filters: Sequence[str]) -> List[Task]:
        """Tasks with scheduling history passing the filters, sorted by tid."""
        return sorted((t for t in self.tasks.values()
                       if len(t.segs) and t.passes_filter(filters)),
                      key=lambda t: t.tid)

    def io_tasks(self, filters: Sequence[str]) -> List[Task]:
        """Tasks with I/O passing the filters, most I/O first."""
        return sorted((t for t in self.tasks.values()
                       if len(t.io) and t.passes_filter(filters)),
                      key=lambda t: -len(t.io))

    def dump(self, power_only: bool, tasks_only: bool, filters: Sequence[str],
             io_only: bool = False) -> None:
        """Print a plain text summary, for use without a terminal UI."""
        duration = self.last_time - self.first_time
        span = max(duration, 1)
        tasks = [] if io_only else self.sched_tasks(filters)
        io_tasks = self.io_tasks(filters)
        print(f"Duration: {fmt_duration(duration)}, CPUs: {len(self.cpus)}, "
              f"tasks: {len(tasks) or len(io_tasks)}, sched events: {self.sched_events}, "
              f"power events: {self.power_events}, I/O events: {self.io_events}")
        if not tasks_only and not io_only:
            for c in sorted(self.cpus.values(), key=lambda c: c.cpu):
                busy = sum(e - s for s, e in zip(c.run.starts, c.run.ends))
                print(f"CPU {c.cpu}: busy {busy * 100 / span:.1f}%, "
                      f"{len(c.run)} runs, {len(c.cstate)} idle periods, "
                      f"{len(c.pstate)} frequency periods")
        if power_only:
            return
        if not io_only:
            print(f"{'Task':<24} {'TID':>8} {'Running':>12} {'Waiting':>12} {'Blocked':>12} "
                  f"{'Switches':>9} {'Wakeups':>8}")
            for task in sorted(tasks, key=lambda t: -t.totals[STATE_RUNNING]):
                print(f"{task.comm[:24]:<24} {task.tid:>8} "
                      f"{fmt_duration(task.totals[STATE_RUNNING]):>12} "
                      f"{fmt_duration(task.totals[STATE_WAITING]):>12} "
                      f"{fmt_duration(task.totals[STATE_BLOCKED]):>12} "
                      f"{task.switches:>9} {len(task.wakeups):>8}")
        for task in io_tasks:
            print(f"I/O {task.name()}: {len(task.io)} syscalls, {task.io_bytes} bytes")


Cell = Tuple[str, Style]


class ThemeColors:
    """Colors and Rich styles derived from the active Textual theme."""
    def __init__(self, theme_variables: Mapping[str, str]) -> None:
        self.running = theme_variables["primary"]
        self.waiting = theme_variables["error"]
        self.blocked = theme_variables["warning"]
        self.idle_light = theme_variables["secondary-lighten-2"]
        self.idle_dark = theme_variables["secondary-darken-2"]
        self.freq_low = theme_variables["success"]
        self.freq_high = theme_variables["error"]
        self.io = [
            theme_variables["success"],
            theme_variables["error"],
            theme_variables["warning"],
            theme_variables["accent"],
            theme_variables["primary"],
            theme_variables["secondary-lighten-2"],
        ]
        run_color = Color.parse(self.running).rich_color
        wait_color = Color.parse(self.waiting).rich_color
        block_color = Color.parse(self.blocked).rich_color
        self.run_style = Style(color=run_color)
        self.wait_style = Style(color=run_color, bgcolor=wait_color)
        self.block_style = Style(color=run_color, bgcolor=block_color)
        low = Color.parse(self.freq_low)
        high = Color.parse(self.freq_high)
        self.freq_styles = [Style(color=low.blend(high, x / 8).rich_color) for x in range(9)]
        light = Color.parse(self.idle_light)
        dark = Color.parse(self.idle_dark)
        self.idle_styles = [Style(color=light.blend(dark, x / 8).rich_color) for x in range(9)]
        self.io_styles = [Style(color=Color.parse(c).rich_color) for c in self.io]
        self.io_err_styles = [Style(color=Color.parse(c).rich_color, underline=True)
                              for c in self.io]
        accent = Color.parse(theme_variables["accent"]).rich_color
        accent_muted = Color.parse(theme_variables["accent-muted"]).rich_color
        self.selected_style = Style(color=accent, bgcolor=accent_muted, bold=True)


class Row(ABC):
    """A row within a timeline view."""
    def __init__(self, label: str) -> None:
        self._label = label

    def label(self) -> str:
        """Label shown to the left of the row."""
        return self._label

    @abstractmethod
    def segments(self) -> SegmentList:
        """Segments used for navigating between changes."""

    @abstractmethod
    def cells(self, t0: float, dt: float, width: int, colors: ThemeColors) -> List[Cell]:
        """Cells for the columns starting at time t0 and dt wide."""

    @abstractmethod
    def describe(self, time: float, t0: float, t1: float) -> str:
        """Rich markup describing the row at time within the window [t0, t1)."""


class TaskRow(Row):
    """Row showing the running, waiting and blocked states of a task.

    The height of the bar shows the fraction of the time running, the
    background shows waiting for a CPU or being blocked.
    """
    def __init__(self, data: TimechartData, task: Task) -> None:
        super().__init__(task.name())
        self.data = data
        self.task = task

    def label(self) -> str:
        return self.task.name()

    def segments(self) -> SegmentList:
        return self.task.segs

    def cells(self, t0: float, dt: float, width: int, colors: ThemeColors) -> List[Cell]:
        result = []
        for col in self.task.segs.coverage(t0, dt, width, NUM_STATES):
            run = col[STATE_RUNNING] / dt
            wait = col[STATE_WAITING]
            block = col[STATE_BLOCKED]
            if wait > 0 and wait >= block:
                style = colors.wait_style
            elif block > 0:
                style = colors.block_style
            else:
                style = colors.run_style
            result.append((bar_char(run), style))
        return result

    def describe(self, time: float, t0: float, t1: float) -> str:
        task = self.task
        i = task.segs.find(time)
        if i >= 0:
            state = task.segs.keys[i]
            desc = STATE_NAMES[state]
            if state == STATE_RUNNING:
                desc += f" on CPU {task.segs.data[i]}"
            elif state == STATE_WAITING and task.segs.data[i] >= 0:
                desc += f", last ran on CPU {task.segs.data[i]}"
            start = task.segs.starts[i]
            end = task.segs.ends[i]
            desc += (f" from {self.data.fmt_time(start)} for "
                     f"{fmt_duration(end - start)}")
        else:
            desc = "sleeping or not traced"
        window = task.segs.coverage(t0, max(t1 - t0, 1), 1, NUM_STATES)[0]
        span = max(t1 - t0, 1)
        lines = [
            f"[b]{escape(task.name())}[/b]: {desc}",
            f"In view: running {window[STATE_RUNNING] * 100 / span:.1f}%, "
            f"waiting {window[STATE_WAITING] * 100 / span:.1f}%, "
            f"blocked {window[STATE_BLOCKED] * 100 / span:.1f}%",
            f"Total: running {fmt_duration(task.totals[STATE_RUNNING])}, "
            f"waiting {fmt_duration(task.totals[STATE_WAITING])}, "
            f"blocked {fmt_duration(task.totals[STATE_BLOCKED])}, "
            f"{task.switches} switches, {len(task.wakeups)} wakeups",
        ]
        idx = bisect.bisect_right(task.wakeups, (time, sys.maxsize)) - 1
        if idx >= 0:
            wake_time, waker = task.wakeups[idx]
            lines.append(f"Last woken at {self.data.fmt_time(wake_time)} by "
                         f"{escape(self.data.task_name(waker))} (press 'w' to go to waker)")
        if len(task.comms) > 1:
            lines.append(f"Names: {escape(', '.join(task.comms))}")
        return "\n".join(lines)


class CpuRow(Row):
    """Row showing how busy a CPU is, colored by frequency if known."""
    def __init__(self, data: TimechartData, cpu: Cpu) -> None:
        super().__init__(f"CPU {cpu.cpu}")
        self.data = data
        self.cpu = cpu

    def segments(self) -> SegmentList:
        return self.cpu.run

    def cells(self, t0: float, dt: float, width: int, colors: ThemeColors) -> List[Cell]:
        busy = self.cpu.run.coverage(t0, dt, width, 2)
        freqs: Optional[List[List[float]]] = None
        weighted: Optional[List[List[float]]] = None
        if len(self.cpu.pstate) and self.data.max_freq > self.data.min_freq:
            freqs = self.cpu.pstate.coverage(t0, dt, width, 2)
            weighted = self.cpu.pstate.coverage(t0, dt, width, 2, weight_fn=float)
        result = []
        for x in range(width):
            style = colors.run_style
            if freqs and weighted and freqs[x][1] > 0:
                freq = weighted[x][1] / freqs[x][1]
                frac = (freq - self.data.min_freq) / (self.data.max_freq - self.data.min_freq)
                style = colors.freq_styles[max(0, min(8, round(frac * 8)))]
            result.append((bar_char(busy[x][1] / dt), style))
        return result

    def describe(self, time: float, t0: float, t1: float) -> str:
        c = self.cpu
        i = c.run.find(time)
        if i >= 0:
            desc = (f"running {escape(self.data.task_name(c.run.data[i]))} from "
                    f"{self.data.fmt_time(c.run.starts[i])} for "
                    f"{fmt_duration(c.run.ends[i] - c.run.starts[i])}")
        else:
            desc = "idle"
        i = c.cstate.find(time)
        if i >= 0:
            desc += f", C-state C{c.cstate.data[i]}"
        i = c.pstate.find(time)
        if i >= 0:
            desc += f", {c.pstate.data[i] / 1000:.0f} MHz"
        span = max(t1 - t0, 1)
        window = c.run.coverage(t0, span, 1, 2)[0]
        return "\n".join([
            f"[b]CPU {c.cpu}[/b]: {desc}",
            f"In view: busy {window[1] * 100 / span:.1f}%",
            "Bar height is the fraction of time busy" +
            (", color is the frequency from low to high"
             if len(c.pstate) else ""),
        ])


class CStateRow(Row):
    """Row showing the idle states of a CPU."""
    def __init__(self, data: TimechartData, cpu: Cpu) -> None:
        super().__init__(f"  CPU {cpu.cpu} idle")
        self.data = data
        self.cpu = cpu

    def segments(self) -> SegmentList:
        return self.cpu.cstate

    def cells(self, t0: float, dt: float, width: int, colors: ThemeColors) -> List[Cell]:
        cov = self.cpu.cstate.coverage(t0, dt, width, 2)
        depth = self.cpu.cstate.coverage(t0, dt, width, 2, weight_fn=float)
        max_cstate = max(self.data.max_cstate, 1)
        result = []
        for x in range(width):
            frac = cov[x][1] / dt
            style = colors.idle_styles[0]
            if cov[x][1] > 0:
                avg = depth[x][1] / cov[x][1]
                style = colors.idle_styles[max(0, min(8, round(avg * 8 / max_cstate)))]
            result.append((bar_char(frac), style))
        return result

    def describe(self, time: float, t0: float, t1: float) -> str:
        c = self.cpu
        i = c.cstate.find(time)
        if i >= 0:
            desc = (f"C{c.cstate.data[i]} from {self.data.fmt_time(c.cstate.starts[i])} for "
                    f"{fmt_duration(c.cstate.ends[i] - c.cstate.starts[i])}")
        else:
            desc = "not idle"
        span = max(t1 - t0, 1)
        window = c.cstate.coverage(t0, span, 1, 2)[0]
        return "\n".join([
            f"[b]CPU {c.cpu} idle state[/b]: {desc}",
            f"In view: idle {window[1] * 100 / span:.1f}%",
            "Bar height is the fraction of time idle, darker colors are deeper C-states",
        ])


class FreqRow(Row):
    """Row showing the frequency of a CPU."""
    def __init__(self, data: TimechartData, cpu: Cpu) -> None:
        super().__init__(f"  CPU {cpu.cpu} freq")
        self.data = data
        self.cpu = cpu

    def segments(self) -> SegmentList:
        return self.cpu.pstate

    def cells(self, t0: float, dt: float, width: int, colors: ThemeColors) -> List[Cell]:
        cov = self.cpu.pstate.coverage(t0, dt, width, 2)
        weighted = self.cpu.pstate.coverage(t0, dt, width, 2, weight_fn=float)
        max_freq = max(self.data.max_freq, 1)
        min_freq = self.data.min_freq
        result = []
        for x in range(width):
            if cov[x][1] <= 0:
                result.append((" ", colors.freq_styles[0]))
                continue
            freq = weighted[x][1] / cov[x][1]
            frac = (freq - min_freq) / (max_freq - min_freq) if max_freq > min_freq else 1.0
            result.append((bar_char(max(freq / max_freq, 1 / 8)),
                           colors.freq_styles[max(0, min(8, round(frac * 8)))]))
        return result

    def describe(self, time: float, t0: float, t1: float) -> str:
        c = self.cpu
        i = c.pstate.find(time)
        if i >= 0:
            desc = (f"{c.pstate.data[i] / 1000:.0f} MHz from "
                    f"{self.data.fmt_time(c.pstate.starts[i])} for "
                    f"{fmt_duration(c.pstate.ends[i] - c.pstate.starts[i])}")
        else:
            desc = "unknown"
        return "\n".join([
            f"[b]CPU {c.cpu} frequency[/b]: {desc}",
            f"Range: {self.data.min_freq / 1000:.0f} - {self.data.max_freq / 1000:.0f} MHz",
            "Bar height is the frequency relative to the maximum",
        ])


class IoRow(Row):
    """Row showing the I/O syscalls of a task."""
    def __init__(self, data: TimechartData, task: Task) -> None:
        super().__init__(task.name())
        self.data = data
        self.task = task

    def label(self) -> str:
        return self.task.name()

    def segments(self) -> SegmentList:
        return self.task.io

    def cells(self, t0: float, dt: float, width: int, colors: ThemeColors) -> List[Cell]:
        errs = self.task.io.coverage(t0, dt, width, NUM_IOTYPES,
                                     weight_fn=lambda d: 1.0 if d[1] < 0 else 0.0)
        result = []
        for x, col in enumerate(self.task.io.coverage(t0, dt, width, NUM_IOTYPES)):
            total = sum(col)
            if total <= 0:
                result.append((" ", colors.io_styles[0]))
                continue
            iotype = col.index(max(col))
            styles = colors.io_err_styles if sum(errs[x]) > 0 else colors.io_styles
            result.append((bar_char(max(total / dt, 1 / 8)), styles[iotype]))
        return result

    def describe(self, time: float, t0: float, t1: float) -> str:
        task = self.task
        i = task.io.find(time)
        if i < 0:
            i = task.io.last_before(time)
            prefix = "last I/O"
        else:
            prefix = "in"
        if i >= 0:
            fd, ret = task.io.data[i]
            result = f"returned {ret}" if ret >= 0 else f"failed with error {-ret}"
            desc = (f"{prefix} {IOTYPE_NAMES[task.io.keys[i]]} fd={fd} at "
                    f"{self.data.fmt_time(task.io.starts[i])} for "
                    f"{fmt_duration(task.io.ends[i] - task.io.starts[i])}, {result}")
        else:
            desc = "no I/O"
        span = max(t1 - t0, 1)
        window = task.io.coverage(t0, span, 1, NUM_IOTYPES)[0]
        in_view = ", ".join(f"{IOTYPE_NAMES[t]} {window[t] * 100 / span:.1f}%"
                            for t in range(NUM_IOTYPES) if window[t] > 0)
        return "\n".join([
            f"[b]{escape(task.name())}[/b]: {desc}",
            f"In view: {in_view or 'no I/O'}",
            f"Total: {len(task.io)} I/O syscalls, {task.io_bytes} bytes",
        ])


@dataclass(frozen=True)
class TimeWindow:
    """The visible time range and the cursor, shared between views.

    Immutable so that it can be a reactive value, the methods return new windows.
    """
    first: int
    last: int
    start: float
    end: float
    cursor: float

    @staticmethod
    def whole(first: int, last: int) -> "TimeWindow":
        """A window showing the whole trace with the cursor at the start."""
        last = max(last, first + 1)
        return TimeWindow(first, last, first, last, first)

    def span(self) -> float:
        """Length of the visible time range."""
        return self.end - self.start

    def reset(self) -> "TimeWindow":
        """Show the whole trace."""
        return replace(self, start=self.first, end=self.last)

    def with_range(self, start: float, span: float) -> "TimeWindow":
        """Set the visible range clamped to the trace."""
        span = min(max(span, 100.0), self.last - self.first)
        start = min(max(start, self.first), self.last - span)
        return replace(self, start=start, end=start + span)

    def zoom(self, factor: float) -> "TimeWindow":
        """Zoom by factor keeping the cursor at the same position."""
        cursor = self.cursor
        if not self.start <= cursor <= self.end:
            cursor = (self.start + self.end) / 2
        rel = (cursor - self.start) / self.span()
        span = self.span() * factor
        return replace(self, cursor=cursor).with_range(cursor - rel * span, span)

    def pan(self, frac: float) -> "TimeWindow":
        """Pan the view by the fraction of the visible span."""
        delta = self.span() * frac
        win = self.with_range(self.start + delta, self.span())
        return replace(win, cursor=min(max(self.cursor + delta, win.start), win.end))

    def with_cursor(self, time: float) -> "TimeWindow":
        """Move the cursor, scrolling to keep it visible."""
        win = replace(self, cursor=min(max(time, self.first), self.last))
        if win.cursor < win.start:
            return win.with_range(win.cursor, win.span())
        if win.cursor >= win.end:
            return win.with_range(win.cursor - win.span() * 0.9, win.span())
        return win

    def extend(self, first: int, last: int) -> "TimeWindow":
        """Change the bounds of the trace as more of it is loaded.

        If the whole trace was visible then it still is, otherwise the visible
        range is kept.
        """
        last = max(last, first + 1)
        whole = self.start == self.first and self.end == self.last
        win = replace(self, first=first, last=last, cursor=min(max(self.cursor, first), last))
        return win.reset() if whole else win.with_range(self.start, self.span())


class TimelineView(ScrollView):
    """A scrollable view of rows against a time axis.

    Line 0 is a time ruler that stays at the top, the other lines are rows.
    """
    BINDINGS = [
        Binding("up,k", "row_up", "Up", show=False),
        Binding("down,j", "row_down", "Down", show=False),
        Binding("left,h", "cursor_left", "Cursor ←", key_display="←"),
        Binding("right,l", "cursor_right", "Cursor →", key_display="→"),
        Binding("shift+left,H", "pan_left", "Pan left", show=False),
        Binding("shift+right,L", "pan_right", "Pan right", show=False),
        Binding("plus,equals_sign", "zoom_in", "Zoom in", key_display="+"),
        Binding("minus", "zoom_out", "Zoom out", key_display="-"),
        Binding("0,escape", "zoom_reset", "Reset zoom", key_display="0"),
        Binding("n", "next_change", "Next change"),
        Binding("p", "prev_change", "Prev change"),
        Binding("pageup", "page_up", "Page up", show=False),
        Binding("pagedown", "page_down", "Page down", show=False),
    ]

    DEFAULT_CSS = """
    TimelineView {
        width: 100%;
        height: 1fr;
    }
    """

    class SelectionChanged(Message):
        """Posted when the selected row changes."""

    # Bound to TimechartApp.window, changing it repaints the view.
    window: reactive[TimeWindow] = reactive(TimeWindow.whole(0, 1))
    # Index of the selected row.
    selected: reactive[int] = reactive(0)

    def __init__(self, data: TimechartData, rows: List[Row], *pos_args, **kwargs) -> None:
        super().__init__(*pos_args, **kwargs)
        self.can_focus = True
        self.data = data
        self.rows = rows
        self.virtual_size = Size(0, 0)
        self.cache: Dict[int, List[Cell]] = {}
        self.cache_key: Tuple[float, float, int, Optional[ThemeColors]] = (0.0, 0.0, 0, None)
        self.label_style = Style()
        self.ruler_style = Style(dim=True)
        self.cursor_style = Style(reverse=True)

    def selected_row(self) -> Optional[Row]:
        """The selected row, if any."""
        if 0 <= self.selected < len(self.rows):
            return self.rows[self.selected]
        return None

    def timeline_width(self) -> int:
        """Number of columns used for the timeline."""
        return max(self.scrollable_content_region.width - LABEL_WIDTH, 1)

    def update_size(self) -> None:
        """Update the virtual size after rows change or the widget resizes."""
        self.virtual_size = Size(self.scrollable_content_region.width, len(self.rows) + 1)

    def on_mount(self) -> None:
        """Size the view when mounted."""
        self.update_size()

    def on_resize(self) -> None:
        """Size the view when resized."""
        self.update_size()
        self.refresh()

    def set_rows(self, rows: List[Row]) -> None:
        """Replace the rows, after sorting or as more data is loaded.

        The selected row is kept, if it moves watch_selected scrolls to it.
        """
        selected = self.selected_row()
        self.rows = rows
        self.cache.clear()
        self.update_size()
        self.selected = rows.index(selected) if selected in rows else 0
        self.refresh()

    def validate_selected(self, idx: int) -> int:
        """Keep the selection within the rows."""
        return max(0, min(idx, len(self.rows) - 1))

    def watch_selected(self) -> None:
        """Keep the selection visible and tell the app."""
        self.scroll_to_selected()
        self.post_message(self.SelectionChanged())

    def scroll_to_selected(self) -> None:
        """Scroll so that the selected row is visible below the ruler."""
        _, scroll_y = self.scroll_offset
        visible = max(self.scrollable_content_region.height - 1, 1)
        if self.selected < scroll_y:
            self.scroll_to(y=self.selected, animate=False)
        elif self.selected >= scroll_y + visible:
            self.scroll_to(y=self.selected - visible + 1, animate=False)

    def set_window(self, window: TimeWindow, *, follow: bool = False,
                   move_cursor: bool = False) -> None:
        """Change the window shared by all views, owned by the app."""
        app = self.app
        if isinstance(app, TimechartApp):
            app.user_window(window, follow=follow, move_cursor=move_cursor)

    def ruler(self, width: int) -> Strip:
        """The time axis, labeled in seconds relative to the trace start."""
        win = self.window
        dt = win.span() / width
        tick = 14
        decimals = max(0, min(9, 1 - math.floor(math.log10(max(dt * tick, 1) / NSEC_PER_SEC))))
        chars = [" "] * width
        x = 0
        while x < width:
            label = f"|{(win.start + x * dt - self.data.first_time) / NSEC_PER_SEC:.{decimals}f}"
            if x + len(label) > width:
                break
            chars[x:x + len(label)] = list(label)
            x += max(tick, len(label) + 2)
        segments = [Segment(make_fixed_length_string("Time (s)", LABEL_WIDTH), self.ruler_style)]
        cursor_x = self.cursor_column(width)
        if 0 <= cursor_x < width:
            segments.append(Segment("".join(chars[:cursor_x]), self.ruler_style))
            segments.append(Segment("▼"))
            segments.append(Segment("".join(chars[cursor_x + 1:]), self.ruler_style))
        else:
            segments.append(Segment("".join(chars), self.ruler_style))
        return Strip(segments)

    def cursor_column(self, width: int) -> int:
        """Column of the cursor or -1 if not visible."""
        win = self.window
        if not win.start <= win.cursor < win.end:
            return -1
        return min(int((win.cursor - win.start) * width / win.span()), width - 1)

    def render_line(self, y: int) -> Strip:
        """Render the ruler or a row."""
        width = self.timeline_width()
        if y == 0:
            return self.ruler(width)
        _, scroll_y = self.scroll_offset
        idx = scroll_y + y - 1
        if idx >= len(self.rows):
            return Strip.blank(self.scrollable_content_region.width)

        colors = self.app.theme_colors if isinstance(self.app, TimechartApp) else \
            ThemeColors(self.app.theme_variables)
        win = self.window
        key = (win.start, win.end, width, colors)
        if key != self.cache_key:
            self.cache.clear()
            self.cache_key = key
        row = self.rows[idx]
        with self.data.lock:
            cells = self.cache.get(idx)
            if cells is None:
                cells = row.cells(win.start, win.span() / width, width, colors)
                self.cache[idx] = cells
            label = row.label()

        label_style = colors.selected_style if idx == self.selected else self.label_style
        segments = [Segment(make_fixed_length_string(label, LABEL_WIDTH - 1) + " ",
                            label_style)]
        cursor_x = self.cursor_column(width)
        # Merge runs of cells with the same style into one segment.
        text = ""
        style: Optional[Style] = None
        for x, (char, cell_style) in enumerate(cells):
            if x == cursor_x:
                cell_style = cell_style + self.cursor_style
            if cell_style is not style and text:
                segments.append(Segment(text, style))
                text = ""
            text += char
            style = cell_style
        if text:
            segments.append(Segment(text, style))
        return Strip(segments)

    def column_time(self, x: int) -> float:
        """Time at the center of the column containing screen offset x."""
        width = self.timeline_width()
        return self.window.start + (x - LABEL_WIDTH + 0.5) * self.window.span() / width

    def on_click(self, click: events.Click) -> None:
        """Select the clicked row and move the cursor to the clicked time."""
        if click.x >= LABEL_WIDTH:
            self.set_window(self.window.with_cursor(self.column_time(click.x)), move_cursor=True)
        if click.y > 0:
            _, scroll_y = self.scroll_offset
            self.selected = scroll_y + click.y - 1

    def action_row_up(self) -> None:
        """Select the previous row."""
        self.selected -= 1

    def action_row_down(self) -> None:
        """Select the next row."""
        self.selected += 1

    def action_page_up(self) -> None:
        """Select a row a page up."""
        self.selected -= max(self.scrollable_content_region.height - 2, 1)

    def action_page_down(self) -> None:
        """Select a row a page down."""
        self.selected += max(self.scrollable_content_region.height - 2, 1)

    def action_cursor_left(self) -> None:
        """Move the cursor one column left."""
        win = self.window
        self.set_window(win.with_cursor(win.cursor - win.span() / self.timeline_width()),
                        move_cursor=True)

    def action_cursor_right(self) -> None:
        """Move the cursor one column right."""
        win = self.window
        self.set_window(win.with_cursor(win.cursor + win.span() / self.timeline_width()),
                        move_cursor=True)

    def action_pan_left(self) -> None:
        """Pan a quarter of the view left."""
        self.set_window(self.window.pan(-0.25))

    def action_pan_right(self) -> None:
        """Pan a quarter of the view right."""
        self.set_window(self.window.pan(0.25))

    def action_zoom_in(self) -> None:
        """Halve the visible time range around the cursor."""
        self.set_window(self.window.zoom(0.5))

    def action_zoom_out(self) -> None:
        """Double the visible time range around the cursor."""
        self.set_window(self.window.zoom(2))

    def action_zoom_reset(self) -> None:
        """Show the whole trace."""
        self.set_window(self.window.reset(), follow=True)

    def action_next_change(self) -> None:
        """Move the cursor to the next change in the selected row."""
        row = self.selected_row()
        if row:
            # Skip changes within the cursor's column.
            win = self.window
            with self.data.lock:
                time = row.segments().next_change(
                    win.cursor + win.span() / self.timeline_width() / 2)
            if time is not None:
                self.set_window(win.with_cursor(time), move_cursor=True)

    def action_prev_change(self) -> None:
        """Move the cursor to the previous change in the selected row."""
        row = self.selected_row()
        if row:
            win = self.window
            with self.data.lock:
                time = row.segments().prev_change(
                    win.cursor - win.span() / self.timeline_width() / 2)
            if time is not None:
                self.set_window(win.with_cursor(time), move_cursor=True)


class TimechartApp(App):
    """A Textual application to display a timechart."""
    TITLE = "perf timechart"

    BINDINGS = [
        Binding("s", "sort", "Sort tasks", tooltip="Cycle task sort order"),
        Binding("w", "goto_waker", "Go to waker",
                tooltip="Select the task that last woke the selected task"),
        Binding("space", "toggle_pause", "Pause/resume", key_display="space",
                tooltip="Pause or resume live recording"),
        Binding(key="^q", action="quit", description="Quit", tooltip="Quit the app"),
    ]

    CSS = """
    TabbedContent, TabbedContent > ContentSwitcher, TabPane {
        height: 1fr;
    }
    TabPane {
        padding: 0;
    }
    .legend {
        height: 1;
        padding: 0 1;
    }
    #details {
        height: 8;
        border: round $primary;
        padding: 0 1;
    }
    """

    SORT_ORDERS = ["run time", "tid", "name", "first run"]

    # The visible time range and cursor, bound to each TimelineView's window.
    window: reactive[TimeWindow] = reactive(TimeWindow.whole(0, 1), init=False)
    # Index into SORT_ORDERS for the tasks view.
    sort_order: reactive[int] = reactive(0, init=False)

    def __init__(self, input_name: str, power_only: bool, tasks_only: bool,
                 filters: Sequence[str], data: Optional[TimechartData] = None,
                 live: Optional[LiveRecorder] = None, window: float = LIVE_WINDOW,
                 io_only: bool = False) -> None:
        """Create the app, if data isn't given it is loaded from input_name.

        While the data is loading the views show what has been read so far. In
        live mode the data is read from the started recorder and only the last
        window seconds of it are kept.
        """
        super().__init__()
        self.input_name = input_name
        self.sub_title = input_name
        self.power_only = power_only
        self.tasks_only = tasks_only
        self.io_only = io_only
        self.filters = filters
        # The data being displayed, possibly still being loaded.
        self.data = data if data else TimechartData()
        self.loaded = data is not None
        # The data being loaded in a background thread.
        self.loading: Optional[TimechartData] = None
        self.tasks: List[Task] = []
        self.io_tasks: List[Task] = []
        # Rows keyed by type and CPU or tid. They are reused as the data loads
        # so that the views can keep the selected row.
        self.row_cache: Dict[Tuple[str, int], Row] = {}
        self.io_tab_shown = True
        # Does the summary table need updating before it is next shown?
        self.summary_stale = True
        self.theme_colors = ThemeColors(self.theme_variables)
        # Live mode state.
        self.live = live
        self.live_window = int(window * NSEC_PER_SEC)
        # Is perf record still running?
        self.recording = live is not None
        # CLOCK_MONOTONIC time when paused, or 0.
        self.paused_at = 0
        # CLOCK_MONOTONIC time when recording finished, or 0.
        self.finished_at = 0
        # Does the view follow the latest events? Zooming or panning stops it.
        self.following = True
        self.follow_cursor = True
        # Seconds between refreshes, adapted to their cost, see tune_refresh().
        self.refresh_interval = LIVE_MIN_REFRESH
        self.refresh_cost = 0.0
        self.backoff = 1.0
        self.refreshed_samples = -1
        if live:
            self.data.first_time = live.origin
            self.data.ignore_pids.add(os.getpid())
            proc = getattr(live, "proc", None)
            if proc:
                self.data.ignore_pids.add(proc.pid)

    def cached_row(self, cls: Callable[[TimechartData, Any], Row], num: int, obj: Any) -> Row:
        """Find or create the row of type cls for the CPU or task obj numbered num."""
        key = (getattr(cls, "__name__", ""), num)
        row = self.row_cache.get(key)
        if row is None:
            row = cls(self.data, obj)
            self.row_cache[key] = row
        return row

    def cpu_rows(self) -> List[Row]:
        """Rows for the CPUs tab, the data's lock must be held."""
        rows: List[Row] = []
        for cpu in sorted(self.data.cpus.values(), key=lambda c: c.cpu):
            if len(cpu.run) or len(cpu.cstate) or len(cpu.pstate):
                rows.append(self.cached_row(CpuRow, cpu.cpu, cpu))
            if len(cpu.cstate):
                rows.append(self.cached_row(CStateRow, cpu.cpu, cpu))
            if len(cpu.pstate):
                rows.append(self.cached_row(FreqRow, cpu.cpu, cpu))
        return rows

    def task_rows(self) -> List[Row]:
        """Rows for the tasks tab in the current sort order, the data's lock must be held."""
        order = self.SORT_ORDERS[self.sort_order]
        if order == "run time":
            tasks = sorted(self.tasks, key=lambda t: -t.totals[STATE_RUNNING])
        elif order == "name":
            tasks = sorted(self.tasks, key=lambda t: (t.comm, t.tid))
        elif order == "first run":
            tasks = sorted(self.tasks, key=lambda t: t.segs.starts[0])
        else:
            tasks = self.tasks
        return [self.cached_row(TaskRow, t.tid, t) for t in tasks]

    def compose(self) -> ComposeResult:
        """Composes the user interface of the application."""
        yield Header()
        with TabbedContent():
            if not self.tasks_only and not self.io_only:
                with TabPane("CPUs", id="cpus"):
                    yield Static(id="cpus_legend", classes="legend")
                    yield TimelineView(self.data, [],
                                       id="cpus_view").data_bind(TimechartApp.window)
            if not self.power_only:
                if not self.io_only:
                    with TabPane("Tasks", id="tasks"):
                        yield Static(id="tasks_legend", classes="legend")
                        yield TimelineView(self.data, [],
                                           id="tasks_view").data_bind(TimechartApp.window)
                # Hidden until there are tasks doing I/O, unless in I/O-only mode.
                with TabPane("I/O", id="io"):
                    yield Static(id="io_legend", classes="legend")
                    yield TimelineView(self.data, [],
                                       id="io_view").data_bind(TimechartApp.window)
                with TabPane("Summary", id="summary"):
                    yield DataTable(id="summary_table", cursor_type="row")
        yield Static(id="details")
        yield Footer()

    def on_mount(self) -> None:
        """Show the data, loading it in the background if it wasn't given."""
        self.theme_changed_signal.subscribe(self, self.on_theme_changed)
        self.update_legends()
        self.update_views()
        view = self.active_view()
        if view:
            view.focus()
        if self.loaded:
            self.finish_loading()
        elif self.live:
            self.update_live_status()
            self.loading = self.data
            self.record_events()
            self.set_timer(self.refresh_interval, self.live_refresh)
        else:
            self.sub_title = f"Loading {self.input_name}"
            self.loading = self.data
            self.load_events()

    def on_theme_changed(self, _theme: Any) -> None:
        """Update colors, legends and timeline views when the theme changes."""
        self.theme_colors = ThemeColors(self.theme_variables)
        self.update_legends()
        for view in self.query(TimelineView):
            view.refresh()

    def update_legends(self) -> None:
        """Update the legend strings using the active theme's colors."""
        c = self.theme_colors
        with self.data.lock:
            cpus_legend = self.cpu_legend()
        for static in self.query("#cpus_legend").results(Static):
            static.update(cpus_legend)
        tasks_legend = (f"[{c.running}]█[/] running   "
                        f"[on {c.waiting}] [/] runnable   "
                        f"[on {c.blocked}] [/] blocked   "
                        "(bar height is the fraction of time running)")
        for static in self.query("#tasks_legend").results(Static):
            static.update(tasks_legend)
        io_legend = ("   ".join(f"[{c.io[t]}]█[/] {IOTYPE_NAMES[t]}"
                                for t in range(NUM_IOTYPES)) +
                     "   (underline is an error)")
        for static in self.query("#io_legend").results(Static):
            static.update(io_legend)

    @work(thread=True, exclusive=True)
    def load_events(self) -> None:
        """Read the perf.data file in a thread so the UI stays responsive."""
        data = self.loading or self.data
        self.loading = data

        def progress() -> None:
            try:
                # Blocks until the UI has shown the data read so far.
                self.call_from_thread(self.update_progress, data)
            except RuntimeError:
                # The app is no longer running.
                data.cancelled = True

        data.progress = progress
        data.start_progress = data.last_progress = monotonic()
        try:
            read_events(data, self.input_name)
        except LoadCancelled:
            return
        except (OSError, ValueError, RuntimeError) as e:
            self.call_from_thread(self.exit, None, 1,
                                  f"Error processing {self.input_name}: {e}")
            return
        finally:
            data.progress = None
            self.loading = None
        if data.cancelled:
            return
        if not data.has_events():
            self.call_from_thread(self.exit, None, 1,
                                  f"Error: no scheduler, power or I/O events found in "
                                  f"{self.input_name}.\n"
                                  "Record them with 'perf timechart record'.")
            return
        self.call_from_thread(self.data_loaded)

    @work(thread=True, exclusive=True)
    def record_events(self) -> None:
        """Process events from perf record as they arrive, until it exits.

        Unlike loading a file, the views are refreshed by live_refresh() on a
        timer, as events may arrive slowly.
        """
        data = self.loading or self.data
        live = self.live
        assert live
        self.loading = data
        error = None
        try:
            read_events(data, live.data_fd)
        except LoadCancelled:
            return
        except (OSError, ValueError, RuntimeError) as e:
            error = f"Error processing the recorded events: {e}"
        finally:
            self.loading = None
            live.stop()
        if data.cancelled:
            return
        if error or not data.has_events():
            details = live.error_text()
            if not data.has_events() and details:
                msg = f"Error: perf record failed:\n{details}"
            else:
                msg = error or "Error: no scheduler, power or I/O events were recorded."
                if details:
                    msg = f"{msg}\n{details}"
            try:
                self.call_from_thread(self.exit, None, 1, msg)
            except RuntimeError:
                pass
            return
        try:
            self.call_from_thread(self.recording_finished)
        except RuntimeError:
            # The app is no longer running.
            pass

    def recording_finished(self) -> None:
        """Called on the UI thread when perf record exits, such as when the workload ends."""
        # Keep showing the window at the end of recording, or when paused,
        # which is after the history already discarded.
        self.finished_at = self.paused_at or monotonic_ns()
        self.data.finish()
        self.recording = False
        self.paused_at = 0
        self.loaded = True
        with self.data.lock:
            # Discard history from events flushed when perf record exited.
            self.live_prune()
        self.refresh_bindings()
        self.update_views()
        self.update_live_status()

    def live_bounds(self) -> Tuple[int, int]:
        """The time range kept and shown in live mode, the last window of the recording.

        Until a window of time has been recorded the range is the first window,
        so the timeline fills from the left, after that it moves with time.
        """
        assert self.live
        if self.paused_at:
            now = self.paused_at
        elif self.recording:
            now = monotonic_ns()
        else:
            now = self.finished_at
        last = max(now, self.live.origin + self.live_window)
        return max(self.live.origin, last - self.live_window), last

    def live_prune(self) -> None:
        """Discard history before the live window, the data's lock must be held.

        Open states are only extended up to the last event, see checkpoint(),
        so the last event isn't pruned. Otherwise, when events haven't been
        seen for a window, open states extended to last_time would be lost.
        """
        if self.data.last_time > 0:
            self.data.prune(min(self.live_bounds()[0], self.data.last_time - 1))
            self.prune_rows()

    def live_refresh(self) -> None:
        """Show newly recorded events and discard those no longer in the window."""
        start = monotonic()
        refresh = False
        with self.data.lock:
            # When paused, once the buffered events are shown there's nothing new.
            if not self.paused_at or self.data.nr_samples != self.refreshed_samples:
                self.refreshed_samples = self.data.nr_samples
                self.data.checkpoint()
                if self.recording and not self.paused_at:
                    self.live_prune()
                refresh = True
        if refresh:
            self.update_views()
            self.update_live_status()
        # Measure the cost of the refresh including drawing the screen.
        self.call_after_refresh(self.live_refreshed, start)

    def live_refreshed(self, start: float) -> None:
        """Schedule the next refresh after the screen is drawn."""
        if not self.recording:
            return
        self.tune_refresh(monotonic() - start)
        self.set_timer(self.refresh_interval, self.live_refresh)

    def tune_refresh(self, cost: float) -> None:
        """Adapt the time between refreshes, and flushes, to the machine and its load.

        The cost of a refresh grows with the number of events shown, the
        speed of the machine and how loaded it is, including by processing
        events in the other thread. The time between refreshes is chosen so
        that refreshing takes about LIVE_REFRESH_FRACTION of the time. If data
        builds up in the pipe then processing events is falling behind, so
        refreshes are slowed further to give it more time.
        """
        assert self.live
        self.refresh_cost = cost if not self.refresh_cost else \
            0.7 * self.refresh_cost + 0.3 * cost
        if self.live.backlog() > 0.25:
            self.backoff = min(self.backoff * 1.5, LIVE_MAX_BACKOFF)
        else:
            self.backoff = max(self.backoff / 1.25, 1.0)
        interval = self.refresh_cost / LIVE_REFRESH_FRACTION * self.backoff
        self.refresh_interval = min(max(interval, LIVE_MIN_REFRESH), LIVE_MAX_REFRESH)
        # Events are only processed once a later flush shows that the
        # earlier ones have all been read, so flush twice per refresh.
        self.live.flush_interval = min(max(self.refresh_interval / 2, LIVE_MIN_FLUSH),
                                       LIVE_MAX_FLUSH)

    def prune_rows(self) -> None:
        """Forget the rows of tasks that the data forgot, the data's lock must be held."""
        tasks = self.data.tasks
        self.row_cache = {key: row for key, row in self.row_cache.items()
                          if not isinstance(row, (TaskRow, IoRow)) or
                          tasks.get(row.task.tid) is row.task}

    def update_live_status(self) -> None:
        """Describe the state of live recording in the sub-title."""
        if self.paused_at:
            state = "❚❚ Paused (space to resume)"
        elif not self.recording:
            state = "Finished"
        elif self.following and self.follow_cursor:
            state = "● Live"
        else:
            state = "● Live (not following, press 0 to follow)"
        data = self.data
        with data.lock:
            nr_samples = data.nr_samples
            nr_cpus = len(data.cpus)
        nr_tasks = len(self.tasks) or len(self.io_tasks)
        self.sub_title = (f"{state}: {nr_samples:,} events, {nr_cpus} CPUs, "
                          f"{nr_tasks} tasks, refreshing every "
                          f"{self.refresh_interval * 1000:.0f}ms")

    def check_action(self, action: str, parameters: Tuple[object, ...]) -> Optional[bool]:
        """Only show pausing while live recording."""
        if action == "toggle_pause":
            return self.recording
        return True

    def action_toggle_pause(self) -> None:
        """Pause or resume live recording, resuming shows the latest events again."""
        if not self.live or not self.recording:
            return
        if self.paused_at:
            self.paused_at = 0
            self.following = True
            self.follow_cursor = True
            with self.data.lock:
                # Events after this are recorded once perf record is enabled.
                self.data.mark_gap(monotonic_ns())
        else:
            self.paused_at = monotonic_ns()
        self.live.set_paused(bool(self.paused_at))
        self.update_views()
        self.update_live_status()

    def user_window(self, window: TimeWindow, *, follow: bool = False,
                    move_cursor: bool = False) -> None:
        """Change the window for the user.

        In live mode, zooming or panning so that the whole window isn't shown
        stops the view and cursor following the latest events, and moving the
        cursor stops the cursor following until zoom is reset with '0'.
        """
        if self.live:
            whole = window.start == window.first and window.end == window.last
            was_following = self.following and self.follow_cursor
            if not whole:
                self.follow_cursor = False
            elif follow:
                self.follow_cursor = True
            elif move_cursor or window.cursor != self.window.cursor:
                self.follow_cursor = False
            elif not self.following:
                self.follow_cursor = True
            self.following = whole
            if self.follow_cursor and not was_following:
                with self.data.lock:
                    last = self.data.last_time
                if last:
                    window = replace(window, cursor=min(max(last, window.first),
                                                        window.last))
            if (self.following and self.follow_cursor) != was_following:
                self.update_live_status()
        self.window = window

    def data_loaded(self) -> None:
        """Called on the UI thread when loading completes."""
        self.loaded = True
        self.finish_loading()

    def update_progress(self, data: TimechartData) -> None:
        """Show how much of the file has been processed and the data so far."""
        self.sub_title = (f"Loading {self.input_name}: {data.nr_samples:,} samples, "
                          f"{fmt_duration(data.last_time - data.first_time)} of trace")
        self.update_views()

    def finish_loading(self) -> None:
        """Show all of the data and a summary of it."""
        self.update_views()
        views = self.query("#cpus_view")
        if views and not views.first(TimelineView).rows:
            self.query_one(TabbedContent).hide_tab("cpus")
        task_views = self.query("#tasks_view")
        if task_views and not task_views.first(TimelineView).rows and self.io_tasks:
            self.query_one(TabbedContent).hide_tab("tasks")
        nr_tasks = len(self.tasks) or len(self.io_tasks)
        self.sub_title = (f"{self.input_name}: "
                          f"{fmt_duration(self.data.last_time - self.data.first_time)}, "
                          f"{len(self.data.cpus)} CPUs, {nr_tasks} tasks")

    def cancel_loading(self) -> None:
        """Stop a background load, the worker notices at the next progress interval.

        In live mode stop perf record, the worker then sees the end of the data.
        """
        loading = self.loading
        if loading is not None:
            loading.cancelled = True
        if self.live:
            self.live.stop()

    async def action_quit(self) -> None:
        """Quit, stopping any background load."""
        self.cancel_loading()
        await super().action_quit()

    def on_unmount(self) -> None:
        """Stop any background load when the app exits."""
        self.cancel_loading()

    def cpu_legend(self) -> str:
        """Legend for the CPUs tab, saying which power events are missing.

        The data's lock must be held.
        """
        c = self.theme_colors
        data = self.data
        has_pstate = any(len(cpu.pstate) for cpu in data.cpus.values())
        has_cstate = any(len(cpu.cstate) for cpu in data.cpus.values())
        parts = [f"[{c.running}]█[/] busy"]
        if has_pstate and data.max_freq > data.min_freq:
            parts.append(f"[{c.freq_low}]█[/]→[{c.freq_high}]█[/] frequency")
        elif has_pstate:
            parts.append(f"frequency constant at {data.max_freq / 1000:.0f} MHz")
        if has_cstate:
            parts.append(f"[{c.idle_light}]█[/]→[{c.idle_dark}]█[/] idle state")
        missing = []
        if not has_pstate:
            missing.append("power:cpu_frequency")
        if not has_cstate:
            missing.append("power:cpu_idle")
        if missing:
            parts.append(f"[dim](no {' or '.join(missing)} events)[/dim]")
        return "   ".join(parts)

    def update_views(self) -> None:
        """Update the views from the data, which may still be loading."""
        data = self.data
        with data.lock:
            first, last = data.first_time, data.last_time
            self.tasks = [] if self.io_only else data.sched_tasks(self.filters)
            self.io_tasks = data.io_tasks(self.filters)
            all_rows = {
                "cpus_view": [] if self.tasks_only or self.io_only else self.cpu_rows(),
                "tasks_view": [] if self.power_only or self.io_only else self.task_rows(),
                "io_view": [self.cached_row(IoRow, t.tid, t) for t in self.io_tasks],
            }
            legend = self.cpu_legend()
        for view_id, rows in all_rows.items():
            for view in self.query(f"#{view_id}").results(TimelineView):
                view.set_rows(rows)
        for static in self.query("#cpus_legend").results(Static):
            static.update(legend)
        show_io = bool(self.io_tasks) or self.io_only
        if self.query("#io") and show_io != self.io_tab_shown:
            self.io_tab_shown = show_io
            tabbed = self.query_one(TabbedContent)
            if self.io_tab_shown:
                tabbed.show_tab("io")
            else:
                tabbed.hide_tab("io")
        if self.live:
            live_first, live_last = self.live_bounds()
            win = self.window.extend(live_first, live_last)
            if self.following:
                win = win.reset()
            if self.follow_cursor and last:
                win = replace(win, cursor=min(max(last, live_first), live_last))
            self.window = win
        elif first or last:
            self.window = self.window.extend(first, last)
        self.summary_stale = True
        tabs = self.query(TabbedContent)
        if tabs and tabs.first(TabbedContent).active == "summary":
            self.update_summary()
        self.update_details()

    def update_summary(self) -> None:
        """Fill in the summary table keeping the selected task."""
        tables = self.query("#summary_table")
        if not tables:
            return
        self.summary_stale = False
        table = tables.first(DataTable)
        if not table.columns:
            table.add_columns("Task", "TID", "Running", "Waiting", "Blocked",
                              "Switches", "Wakeups", "I/O bytes")
        selected = None
        if table.row_count:
            try:
                selected = table.coordinate_to_cell_key(table.cursor_coordinate).row_key
            except CellDoesNotExist:
                pass
        summary_tasks = self.tasks if self.tasks else self.io_tasks
        with self.data.lock:
            rows = [(task.comm, task.tid,
                     fmt_duration(task.totals[STATE_RUNNING]),
                     fmt_duration(task.totals[STATE_WAITING]),
                     fmt_duration(task.totals[STATE_BLOCKED]),
                     task.switches, len(task.wakeups), task.io_bytes)
                    for task in sorted(summary_tasks,
                                       key=lambda t: (-t.totals[STATE_RUNNING], -t.io_bytes))]
        table.clear()
        for row in rows:
            table.add_row(*row, key=str(row[1]))
        if selected is not None:
            try:
                table.move_cursor(row=table.get_row_index(selected), animate=False)
            except RowDoesNotExist:
                pass

    def active_view(self) -> Optional[TimelineView]:
        """The timeline view in the active tab, if any."""
        tabs = self.query(TabbedContent)
        if not tabs:
            return None
        active = tabs.first(TabbedContent).active
        views = self.query(f"#{active}_view") if active else None
        return views.first(TimelineView) if views else None

    def watch_window(self) -> None:
        """The bound views repaint themselves, update the details."""
        self.update_details()

    @on(TimelineView.SelectionChanged)
    def on_selection_changed(self) -> None:
        """Describe the newly selected row."""
        self.update_details()

    def update_details(self) -> None:
        """Describe the selected row at the cursor."""
        details = self.query("#details")
        if not details:
            return
        win = self.window
        text = (f"Cursor [b]{self.data.fmt_time(win.cursor)}[/b]   "
                f"View {self.data.fmt_time(win.start)} - {self.data.fmt_time(win.end)} "
                f"({fmt_duration(win.span())})\n")
        view = self.active_view()
        row = view.selected_row() if view else None
        if row:
            with self.data.lock:
                text += row.describe(win.cursor, win.start, win.end)
        elif view is None:
            tab = "I/O" if self.io_only or (not self.tasks and self.io_tasks) else "Tasks"
            text += f"Select a task and press enter to show it in the {tab} timeline"
        details.first(Static).update(text)

    @on(TabbedContent.TabActivated)
    def on_tab_activated(self) -> None:
        """Focus the view in the newly active tab."""
        view = self.active_view()
        if view:
            view.focus()
        else:
            if self.summary_stale:
                self.update_summary()
            tables = self.query("#summary_table")
            if tables:
                tables.first(DataTable).focus()
        self.update_details()

    @on(DataTable.RowSelected)
    def on_row_selected(self, event: DataTable.RowSelected) -> None:
        """Show the selected summary task in the tasks timeline."""
        if event.row_key.value is not None:
            self.goto_task(int(event.row_key.value), None)

    def goto_task(self, tid: int, time: Optional[float]) -> None:
        """Select the task in the tasks or I/O view, optionally moving the cursor."""
        for tab_id, view_id in (("tasks", "#tasks_view"), ("io", "#io_view")):
            views = self.query(view_id)
            if not views:
                continue
            view = views.first(TimelineView)
            for idx, row in enumerate(view.rows):
                if isinstance(row, (TaskRow, IoRow)) and row.task.tid == tid:
                    self.query_one(TabbedContent).active = tab_id
                    if time is not None:
                        self.user_window(self.window.with_cursor(time), move_cursor=True)
                    view.selected = idx
                    view.focus()
                    return
        view_name = "I/O" if self.io_only else "tasks"
        self.notify(f"Task {tid} isn't shown in the {view_name} view", severity="warning")

    def action_sort(self) -> None:
        """Cycle the sort order of the tasks view."""
        self.sort_order = (self.sort_order + 1) % len(self.SORT_ORDERS)

    def watch_sort_order(self) -> None:
        """Re-sort the tasks view."""
        views = self.query("#tasks_view")
        if not views:
            return
        with self.data.lock:
            rows = self.task_rows()
        views.first(TimelineView).set_rows(rows)
        self.notify(f"Tasks sorted by {self.SORT_ORDERS[self.sort_order]}")
        self.update_details()

    def action_goto_waker(self) -> None:
        """Select the task that woke the selected task before the cursor."""
        view = self.active_view()
        row = view.selected_row() if view else None
        if not isinstance(row, (TaskRow, IoRow)):
            return
        with self.data.lock:
            wakeups = row.task.wakeups
            idx = bisect.bisect_right(wakeups, (self.window.cursor, sys.maxsize)) - 1
            wake_time, waker = wakeups[idx] if idx >= 0 else (0, 0)
        if idx < 0:
            self.notify("No wakeup before the cursor", severity="warning")
            return
        if waker <= 0:
            self.notify(f"Woken by {self.data.task_name(waker)} at "
                        f"{self.data.fmt_time(wake_time)}")
            return
        self.goto_task(waker, wake_time)


class PerfPipeTracker:
    """Tracks record boundaries and unflushed rounds in a perf pipe stream.

    perf.session buffers each round of sample and task events in ordered_events
    until a subsequent PERF_RECORD_FINISHED_ROUND advances and flushes the
    queue. Tracking record boundaries allows LiveRecorder to inject a synthetic
    PERF_RECORD_FINISHED_ROUND when perf record goes idle or pauses.
    """
    PERF_MAGIC = 0x32454c4946524550
    USER_TYPE_START = 64
    HEADER_TRACING_DATA = 66
    FINISHED_ROUND = 68
    AUXTRACE = 71
    COMPRESSED = (81, 83)
    FINISHED_ROUND_EVENT = struct.pack("=IHH", FINISHED_ROUND, 0, 8)

    def __init__(self) -> None:
        self.valid = True
        self.in_file_hdr = True
        self.skip = 0
        self.head = bytearray()
        self.queued = False
        self.unflushed_round = False
        self.rounds = 0

    def feed(self, buf: bytes) -> None:
        """Advance past buf in the pipe stream."""
        if not self.valid:
            return
        view = memoryview(buf)
        pos = 0
        end = len(view)
        while pos < end:
            if self.skip:
                step = min(self.skip, end - pos)
                self.skip -= step
                pos += step
                continue
            need = 16 if self.in_file_hdr else 8
            if len(self.head) < need:
                take = min(need - len(self.head), end - pos)
                self.head += view[pos:pos + take]
                pos += take
                if len(self.head) < need:
                    return
            if self.in_file_hdr:
                magic, hdr_size = struct.unpack_from("=QQ", self.head)
                self.head.clear()
                if magic != self.PERF_MAGIC or hdr_size < 16:
                    self.valid = False
                    return
                self.in_file_hdr = False
                self.skip = hdr_size - 16
                continue
            ev_type, _, ev_size = struct.unpack_from("=IHH", self.head)
            if ev_size < 8:
                self.valid = False
                return
            extra_hdr = 0
            if ev_type == self.HEADER_TRACING_DATA:
                extra_hdr = 12
            elif ev_type == self.AUXTRACE:
                extra_hdr = 16
            if extra_hdr and len(self.head) < extra_hdr:
                if ev_size < extra_hdr:
                    self.valid = False
                    return
                take = min(extra_hdr - len(self.head), end - pos)
                self.head += view[pos:pos + take]
                pos += take
                if len(self.head) < extra_hdr:
                    return
            consumed = len(self.head)
            extra = 0
            if ev_type == self.HEADER_TRACING_DATA:
                (extra,) = struct.unpack_from("=I", self.head, 8)
            elif ev_type == self.AUXTRACE:
                (extra,) = struct.unpack_from("=Q", self.head, 8)
            elif ev_type < self.USER_TYPE_START or ev_type in self.COMPRESSED:
                self.queued = True
            elif ev_type == self.FINISHED_ROUND:
                self.rounds += 1
                self.unflushed_round = self.queued
                self.queued = False
            self.head.clear()
            self.skip = ev_size - consumed + extra

    def at_boundary(self) -> bool:
        """Is the stream at a record boundary where an event may be inserted?"""
        return self.valid and not self.in_file_hdr and self.skip == 0 and not self.head


class LiveRecorder:
    """Runs 'perf record' writing events to a pipe for live display.

    perf record is controlled through its --control file descriptors. It only
    reads its ring buffers when a watermark is reached, so a periodic 'ping'
    makes it read them, bounding the delay before events are displayed.
    'disable' and 'enable' pause and resume recording. Timestamps use
    CLOCK_MONOTONIC so that they can be compared with the current time.
    """
    def __init__(self, perf_exe: str, power_only: bool, tasks_only: bool,
                 workload: Sequence[str], output: Optional[str],
                 io_only: bool = False) -> None:
        self.perf_exe = perf_exe
        self.power_only = power_only
        self.tasks_only = tasks_only
        self.io_only = io_only
        self.workload = list(workload)
        self.output = output
        self.proc: Optional[subprocess.Popen] = None
        # perf record's stderr, and the workload's output, to explain errors.
        self.stderr = tempfile.TemporaryFile()
        self.ctl_fd = -1
        self.ack_fd = -1
        self.wake_r = -1
        self.wake_w = -1
        # Read end of the pipe that the recorded data is processed from.
        self.data_fd = -1
        # Read end of the pipe from the pump thread.
        self.tee_r = -1
        # CLOCK_MONOTONIC time in nanoseconds when recording started.
        self.origin = 0
        # Seconds between flushes of perf record's buffers, tuned by the app.
        self.flush_interval = LIVE_MIN_REFRESH / 2
        self.paused = False
        # Commands to send from the control thread, see control_loop().
        self.commands: queue.Queue[str] = queue.Queue()
        self.stopping = threading.Event()
        self.fd_lock = threading.Lock()
        # Serializes stop() calls from different threads.
        self.stop_lock = threading.Lock()
        self.round_lock = threading.Lock()
        self.tracker = PerfPipeTracker()
        # Round number to flush once src is drained, -1 when paused, or None.
        self.flush_round_target: Optional[int] = None
        self.flush_seq = 0
        self.saved_comm: Optional[str] = None
        self.control_thread: Optional[threading.Thread] = None
        self.pump_thread: Optional[threading.Thread] = None

    def close_control_fds(self) -> None:
        """Close the control and acknowledgment pipe file descriptors."""
        if (self.control_thread and self.control_thread is not threading.current_thread() and
                self.control_thread.is_alive()):
            return
        with self.fd_lock:
            ctl_fd, self.ctl_fd = self.ctl_fd, -1
            ack_fd, self.ack_fd = self.ack_fd, -1
            for fd in (ctl_fd, ack_fd):
                if fd >= 0:
                    try:
                        os.close(fd)
                    except OSError:
                        pass

    def wake_pump(self) -> None:
        """Wake the pump thread from select()."""
        with self.fd_lock:
            if self.wake_w >= 0:
                try:
                    os.write(self.wake_w, b"\x00")
                except OSError:
                    pass

    def drain_wake(self) -> None:
        """Discard wakeup bytes read by the pump thread."""
        while True:
            try:
                if not os.read(self.wake_r, 64):
                    break
            except OSError:
                break

    def close_wake_fds(self) -> None:
        """Close the pump wakeup pipe file descriptors."""
        if self.pump_thread and self.pump_thread.is_alive():
            return
        with self.fd_lock:
            wake_r, self.wake_r = self.wake_r, -1
            wake_w, self.wake_w = self.wake_w, -1
            for fd in (wake_r, wake_w):
                if fd >= 0:
                    try:
                        os.close(fd)
                    except OSError:
                        pass

    def set_own_comm(self) -> Optional[str]:
        """Set a distinct comm on all threads in this process for tracepoint filtering."""
        comm = f"ttimechart:{os.getpid() & 0xffff:x}"
        try:
            with open("/proc/self/comm", encoding="utf-8") as fp:
                self.saved_comm = fp.read().rstrip("\n")
            for tid in os.listdir("/proc/self/task"):
                try:
                    with open(f"/proc/self/task/{tid}/comm", "w", encoding="utf-8") as fp:
                        fp.write(comm)
                except OSError:
                    pass
            with open("/proc/self/comm", encoding="utf-8") as fp:
                if fp.read().rstrip("\n") == comm:
                    return comm
        except OSError:
            pass
        return None

    def restore_own_comm(self) -> None:
        """Restore the process comm changed by set_own_comm()."""
        if self.saved_comm is None:
            return
        saved, self.saved_comm = self.saved_comm, None
        try:
            with open("/proc/self/comm", "w", encoding="utf-8") as fp:
                fp.write(saved)
        except OSError:
            pass

    def events(self) -> List[str]:
        """Tracepoints to record, those that the kernel lacks are skipped."""
        if self.io_only:
            names = [f"syscalls:sys_{direction}_{sc}"
                     for sc in IO_SYSCALLS
                     for direction in ("enter", "exit")]
        else:
            names = []
            if not self.power_only:
                names += ["sched:sched_switch", "sched:sched_wakeup", "sched:sched_wakeup_new"]
            if not self.tasks_only:
                names += ["power:cpu_idle", "power:cpu_frequency"]
        present = [n for n in names if perf.tracepoint(*n.split(":")) >= 0]
        # If none are found tracefs may not be readable, let perf record
        # report the problem.
        return present or names

    def start(self) -> None:
        """Start perf record, the data is then read from data_fd."""
        output = open(self.output, "wb") if self.output else None
        # perf record's ends of the control pipes, closed once it is started.
        child_fds: List[int] = []
        try:
            ctl_r, self.ctl_fd = os.pipe()
            child_fds.append(ctl_r)
            self.ack_fd, ack_w = os.pipe()
            child_fds.append(ack_w)
            self.wake_r, self.wake_w = os.pipe()
            os.set_blocking(self.wake_r, False)
            os.set_blocking(self.wake_w, False)
            ev_names = self.events()
            if any(name.startswith("syscalls:") for name in ev_names):
                own_comm = self.set_own_comm()
                # common_pid is a thread ID; matching comm excludes all threads
                # of this process, and $$ excludes the perf record process that
                # replaces sh via exec. Pass self_filt as a positional argument
                # so the shell preserves the quotes around own_comm.
                self_filt = (f'comm != "{own_comm}"' if own_comm else
                             f"common_pid != {os.getpid()}")
                ev_args = " ".join(
                    f'-e {shlex.quote(name)} --filter "$filt"'
                    if name.startswith("syscalls:") else f"-e {shlex.quote(name)}"
                    for name in ev_names
                )
                script = ('perf_exe=$1; ctl=$2; filt="$3 && common_pid != $$"; shift 3; '
                          'exec "$perf_exe" record -q -o - -R -c 1 -k mono '
                          f'--synth=task --control "$ctl" {ev_args} -a "$@"')
                cmd = ["/bin/sh", "-c", script, "sh", self.perf_exe,
                       f"fd:{ctl_r},{ack_w}", self_filt]
                if self.workload:
                    cmd += ["--", *self.workload]
            else:
                # Quiet so that only errors are written to stderr, see error_text().
                cmd = [self.perf_exe, "record", "-q", "-o", "-", "-R", "-c", "1", "-k", "mono",
                       "--synth=task", "--control", f"fd:{ctl_r},{ack_w}"]
                for name in ev_names:
                    cmd += ["-e", name]
                # Record system wide, as timechart__record() does. Switches into a
                # task and idle states aren't seen by events following tasks. With
                # a workload, recording stops when it exits, otherwise when stopped.
                cmd.append("-a")
                if self.workload:
                    cmd += ["--", *self.workload]
            self.origin = monotonic_ns()
            # A new session so that signals for the terminal aren't received.
            self.proc = subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                         stderr=self.stderr, pass_fds=(ctl_r, ack_w),
                                         start_new_session=True)
            assert self.proc.stdout
            proc_fd = self.proc.stdout.fileno()
            self.grow_pipe(proc_fd)
            self.tee_r, tee_w = os.pipe()
            self.pump_thread = threading.Thread(target=self.pump,
                                                args=(proc_fd, tee_w, output),
                                                daemon=True)
            try:
                self.pump_thread.start()
            except BaseException:
                self.pump_thread = None
                os.close(tee_w)
                raise
            # Closed by the pump thread.
            output = None
            self.data_fd = self.tee_r
            self.grow_pipe(self.data_fd)
            self.control_thread = threading.Thread(target=self.control_loop, daemon=True)
            try:
                self.control_thread.start()
            except BaseException:
                self.control_thread = None
                raise
        except BaseException:
            self.stop()
            if output:
                output.close()
            raise
        finally:
            for fd in child_fds:
                os.close(fd)

    @staticmethod
    def grow_pipe(fd: int) -> None:
        """Make the pipe bigger, if allowed, to absorb bursts of events."""
        try:
            fcntl.fcntl(fd, fcntl.F_SETPIPE_SZ, LIVE_PIPE_SIZE)
        except OSError:
            pass

    def write_pump(self, dst: int, data: bytes) -> bool:
        """Write data to dst until complete, stopped, or dst is closed."""
        view = memoryview(data)
        while not self.stopping.is_set() and view:
            try:
                view = view[os.write(dst, view):]
            except BlockingIOError:
                select.select([self.wake_r], [dst], [], 0.1)
                self.drain_wake()
            except OSError:
                return False
        return not self.stopping.is_set()

    def pump(self, src: int, dst: int, output: Any) -> None:
        """Forward events from src to dst, saving to output and flushing idle rounds.

        perf.session buffers a round of events in ordered_events until the next
        PERF_RECORD_FINISHED_ROUND, while perf record only writes one when a
        pass reads new bytes. Once control_loop() confirms a pass read nothing,
        a synthetic PERF_RECORD_FINISHED_ROUND is written at the record boundary
        so buffered events are delivered promptly when paused or idle. When
        stopping, src is still drained to EOF so perf record doesn't block
        writing before terminating its workload.
        """
        os.set_blocking(src, False)
        os.set_blocking(dst, False)
        tracker = self.tracker
        forwarding = True
        eof = False
        try:
            while not eof:
                read_fds = [src] if self.stopping.is_set() else [src, self.wake_r]
                try:
                    select.select(read_fds, [], [])
                except OSError:
                    break
                if not self.stopping.is_set():
                    self.drain_wake()
                with self.round_lock:
                    seq = self.flush_seq
                    target = self.flush_round_target
                while True:
                    try:
                        buf = os.read(src, 1 << 16)
                    except BlockingIOError:
                        break
                    except OSError:
                        eof = True
                        break
                    if not buf:
                        eof = True
                        break
                    if output:
                        output.write(buf)
                    with self.round_lock:
                        tracker.feed(buf)
                    if forwarding and not self.stopping.is_set():
                        # Keep draining src if dst is no longer read.
                        forwarding = self.write_pump(dst, buf)
                if eof or not forwarding or self.stopping.is_set():
                    continue
                flush = False
                if target is not None:
                    with self.round_lock:
                        if self.flush_round_target is not None:
                            if not tracker.valid:
                                if self.flush_seq == seq:
                                    self.flush_round_target = None
                            elif tracker.at_boundary():
                                if (tracker.unflushed_round and
                                        (target < 0 or tracker.rounds == target)):
                                    tracker.unflushed_round = False
                                    flush = True
                                if self.flush_seq == seq:
                                    self.flush_round_target = None
                if flush:
                    forwarding = self.write_pump(dst, PerfPipeTracker.FINISHED_ROUND_EVENT)
        finally:
            if output:
                output.close()
            os.close(dst)

    def send(self, cmd: str) -> bool:
        """Send a command to perf record and wait for its acknowledgment."""
        try:
            os.write(self.ctl_fd, f"{cmd}\n".encode())
            # The acknowledgment is "ack\n" followed by a NUL, which may be
            # read before or with the next acknowledgment.
            ack = b""
            while b"\n" not in ack:
                # perf record may be slow to respond if it is blocked writing
                # data, so wait until it exits or recording is stopped.
                if self.stopping.is_set() or (self.proc and self.proc.poll() is not None):
                    return False
                ready, _, _ = select.select([self.ack_fd], [], [], 0.5)
                if ready:
                    buf = os.read(self.ack_fd, 16)
                    if not buf:
                        return False
                    ack += buf
        except (OSError, ValueError):
            return False
        return True

    def control_loop(self) -> None:
        """Send queued commands, otherwise pings that flush perf record's buffers."""
        try:
            while not self.stopping.is_set():
                try:
                    cmd = self.commands.get(timeout=self.flush_interval)
                except queue.Empty:
                    if self.paused:
                        continue
                    cmd = "ping"
                if not cmd or self.stopping.is_set():
                    break
                prev_rounds = -1
                if cmd == "ping" and not self.paused:
                    with self.round_lock:
                        if self.tracker.unflushed_round:
                            prev_rounds = self.tracker.rounds
                if not self.send(cmd):
                    break
                if cmd == "disable":
                    # A following ping waits until perf record finishes draining
                    # the disabled buffers before flushing the final round.
                    if not self.stopping.is_set() and self.send("ping"):
                        with self.round_lock:
                            self.flush_round_target = -1
                            self.flush_seq += 1
                        self.wake_pump()
                elif cmd == "enable":
                    with self.round_lock:
                        self.flush_round_target = None
                        self.flush_seq += 1
                elif prev_rounds >= 0 and not self.stopping.is_set() and self.send("ping"):
                    with self.round_lock:
                        if self.flush_round_target is None:
                            self.flush_round_target = prev_rounds
                            self.flush_seq += 1
                    self.wake_pump()
        finally:
            self.close_control_fds()

    def set_paused(self, paused: bool) -> None:
        """Pause or resume recording."""
        self.paused = paused
        self.commands.put("disable" if paused else "enable")

    def backlog(self) -> float:
        """The fraction of the data pipe filled with data waiting to be processed."""
        with self.fd_lock:
            fd = self.data_fd
            if fd < 0:
                return 0.0
            try:
                pending = array.array("i", [0])
                fcntl.ioctl(fd, termios.FIONREAD, pending)
                size = fcntl.fcntl(fd, fcntl.F_GETPIPE_SZ)
            except (OSError, ValueError):
                return 0.0
        return pending[0] / max(size, 1)

    def stop(self) -> None:
        """Stop recording, perf record then writes any remaining data and exits.

        Called from both the UI thread and the thread processing the events,
        so they don't both signal, reap and close perf record's pipes at once.
        """
        self.stopping.set()
        self.commands.put("")
        self.wake_pump()
        with self.stop_lock:
            self._stop()

    def _stop(self) -> None:
        """Stop perf record and the threads, stop_lock must be held."""
        proc = self.proc
        if proc is not None and proc.poll() is None:
            try:
                try:
                    proc.send_signal(signal.SIGINT)
                except OSError:
                    pass
                proc.wait(timeout=2)
            except subprocess.TimeoutExpired:
                # Kill the whole session so a workload isn't left running.
                try:
                    os.killpg(proc.pid, signal.SIGKILL)
                except OSError:
                    pass
                try:
                    proc.kill()
                except OSError:
                    pass
                proc.wait()
        if self.pump_thread and self.pump_thread is not threading.current_thread():
            self.pump_thread.join(timeout=1)
        if self.control_thread and self.control_thread is not threading.current_thread():
            self.control_thread.join(timeout=1)
        self.close_control_fds()
        self.close_wake_fds()
        self.close_data_fds()
        self.restore_own_comm()

    def close_data_fds(self) -> None:
        """Close the read ends of the data pipes, stop_lock must be held.

        perf.data() duplicates the file descriptor it reads from, so they
        aren't needed once processing has started. Closing them means writes
        to them fail, rather than block, once they are no longer read.
        """
        with self.fd_lock:
            self.data_fd = -1
            tee_r, self.tee_r = self.tee_r, -1
            if tee_r >= 0:
                try:
                    os.close(tee_r)
                except OSError:
                    pass
        # Unless the pump thread is still reading from it.
        if self.proc and self.proc.stdout and not (self.pump_thread and
                                                   self.pump_thread.is_alive()):
            self.proc.stdout.close()

    def error_text(self) -> str:
        """The last lines written to stderr by perf record, to explain failures.

        Usage text that follows an error in the options is dropped.
        """
        self.stderr.seek(0)
        lines = self.stderr.read().decode(errors="replace").strip().splitlines()
        for i, line in enumerate(lines):
            if line.strip().startswith("Usage: perf record"):
                lines = lines[:i]
                break
        return "\n".join(line for line in lines[-10:] if line.strip())


def main() -> None:
    """Parse arguments, read the perf.data file and run the app."""
    parser = argparse.ArgumentParser(
        description="Interactive timechart of CPU, task and I/O activity.")
    parser.add_argument("-i", "--input", help="input perf.data file, default perf.data")
    parser.add_argument("-P", "--power-only", action="store_true",
                        help="only show CPU power information")
    parser.add_argument("-T", "--tasks-only", action="store_true",
                        help="only show task information")
    parser.add_argument("-I", "--io-only", action="store_true",
                        help="only record or show I/O information")
    parser.add_argument("-p", "--process", action="append", default=[],
                        help="only show processes with the given name or PID, may be repeated")
    parser.add_argument("--dump", action="store_true",
                        help="print a text summary rather than running the interactive UI")
    parser.add_argument("--live", action="store_true",
                        help="record events with perf record and show them as they happen")
    parser.add_argument("--window", type=float,
                        help=f"seconds of recent events kept and shown in live mode, "
                        f"default {LIVE_WINDOW:g}")
    parser.add_argument("-o", "--output",
                        help="in live mode, also save the recorded events to this file")
    parser.add_argument("--perf", help="perf executable used to record in live mode")
    parser.add_argument("workload", nargs=argparse.REMAINDER,
                        help="in live mode, a command to run, recording the whole system "
                        "until it exits")
    args = parser.parse_args()
    workload = args.workload[1:] if args.workload[:1] == ["--"] else args.workload

    def error(msg: str) -> NoReturn:
        print(f"Error: {msg}", file=sys.stderr)
        sys.exit(1)

    if args.power_only and args.tasks_only:
        error("-P and -T options cannot be used at the same time.")
    if args.io_only and (args.power_only or args.tasks_only):
        error("-I cannot be used with -P or -T.")

    if args.live:
        if args.input or args.dump:
            error("--live can't be used with -i or --dump.")
        window = LIVE_WINDOW if args.window is None else args.window
        if not math.isfinite(window * NSEC_PER_SEC) or window <= 0:
            error("--window must be a positive number of seconds.")
        perf_exe = args.perf or shutil.which("perf") or "perf"
        recorder = LiveRecorder(perf_exe, args.power_only, args.tasks_only, workload,
                                args.output, io_only=args.io_only)
        try:
            recorder.start()
        except OSError as e:
            error(f"failed to start '{perf_exe} record': {e}")
        try:
            app = TimechartApp("live", args.power_only, args.tasks_only, args.process,
                               live=recorder, window=window, io_only=args.io_only)
            app.run()
        finally:
            recorder.stop()
        sys.exit(app.return_code or 0)

    if args.window is not None or args.output or workload:
        error("--window, -o and a workload require --live.")
    input_name = args.input or "perf.data"
    if input_name == "-":
        if not args.dump:
            # The interactive UI reads the keyboard from stdin.
            error("reading perf.data from stdin requires --dump.")
    elif not os.path.exists(input_name):
        error(f"{input_name} not found. (try 'perf timechart record' first)")

    if args.dump:
        data = load_data(input_name)
        data.dump(args.power_only, args.tasks_only, args.process, io_only=args.io_only)
        return

    # The app starts immediately and loads the data in the background.
    app = TimechartApp(input_name, args.power_only, args.tasks_only, args.process,
                       io_only=args.io_only)
    app.run()
    sys.exit(app.return_code or 0)


def read_events(data: TimechartData, source: Union[str, int]) -> None:
    """Process the events in the named file, or pipe file descriptor, into data.

    Raises on errors.
    """
    if data.cancelled:
        raise LoadCancelled()
    try:
        pdata = perf.data(source) if isinstance(source, str) else perf.data(fd=source)
        data.session = perf.session(pdata, sample=data.process_event)
        data.session.process_events()
        data.finish()
    finally:
        # Break the reference cycle between the session and the callback.
        data.session = None


def load_data(input_name: str) -> TimechartData:
    """Read the perf.data file exiting on errors or if there's nothing to show."""
    if input_name != "-" and not os.path.exists(input_name):
        print(f"Error: {input_name} not found. (try 'perf timechart record' first)",
              file=sys.stderr)
        sys.exit(1)

    data = TimechartData()
    try:
        read_events(data, input_name)
    except (OSError, ValueError, RuntimeError) as e:
        print(f"Error processing {input_name}: {e}", file=sys.stderr)
        sys.exit(1)
    except KeyboardInterrupt:
        data.finish()

    if not data.has_events():
        print(f"Error: no scheduler, power or I/O events found in {input_name}.\n"
              "Record them with 'perf timechart record'.", file=sys.stderr)
        sys.exit(1)
    return data


if __name__ == "__main__":
    main()
