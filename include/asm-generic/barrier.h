/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Generic barrier definitions.
 *
 * It should be possible to use these on really simple architectures,
 * but it serves more as a starting point for new ports.
 *
 * Copyright (C) 2007 Red Hat, Inc. All Rights Reserved.
 * Written by David Howells (dhowells@redhat.com)
 */
#ifndef __ASM_GENERIC_BARRIER_H
#define __ASM_GENERIC_BARRIER_H

#ifndef __ASSEMBLER__

#include <linux/compiler.h>
#include <linux/kcsan-checks.h>
#include <vdso/time64.h>
#include <asm/rwonce.h>

#ifndef nop
#define nop()	asm volatile ("nop")
#endif

/*
 * Architectures that want generic instrumentation can define __ prefixed
 * variants of all barriers.
 */

#ifdef __mb
#define mb()	do { kcsan_mb(); __mb(); } while (0)
#endif

#ifdef __rmb
#define rmb()	do { kcsan_rmb(); __rmb(); } while (0)
#endif

#ifdef __wmb
#define wmb()	do { kcsan_wmb(); __wmb(); } while (0)
#endif

#ifdef __dma_mb
#define dma_mb()	do { kcsan_mb(); __dma_mb(); } while (0)
#endif

#ifdef __dma_rmb
#define dma_rmb()	do { kcsan_rmb(); __dma_rmb(); } while (0)
#endif

#ifdef __dma_wmb
#define dma_wmb()	do { kcsan_wmb(); __dma_wmb(); } while (0)
#endif

/*
 * Force strict CPU ordering. And yes, this is required on UP too when we're
 * talking to devices.
 *
 * Fall back to compiler barriers if nothing better is provided.
 */

#ifndef mb
#define mb()	barrier()
#endif

#ifndef rmb
#define rmb()	mb()
#endif

#ifndef wmb
#define wmb()	mb()
#endif

#ifndef dma_mb
#define dma_mb()	mb()
#endif

#ifndef dma_rmb
#define dma_rmb()	rmb()
#endif

#ifndef dma_wmb
#define dma_wmb()	wmb()
#endif

#ifndef __smp_mb
#define __smp_mb()	mb()
#endif

#ifndef __smp_rmb
#define __smp_rmb()	rmb()
#endif

#ifndef __smp_wmb
#define __smp_wmb()	wmb()
#endif

#ifdef CONFIG_SMP

#ifndef smp_mb
#define smp_mb()	do { kcsan_mb(); __smp_mb(); } while (0)
#endif

#ifndef smp_rmb
#define smp_rmb()	do { kcsan_rmb(); __smp_rmb(); } while (0)
#endif

#ifndef smp_wmb
#define smp_wmb()	do { kcsan_wmb(); __smp_wmb(); } while (0)
#endif

#else	/* !CONFIG_SMP */

#ifndef smp_mb
#define smp_mb()	barrier()
#endif

#ifndef smp_rmb
#define smp_rmb()	barrier()
#endif

#ifndef smp_wmb
#define smp_wmb()	barrier()
#endif

#endif	/* CONFIG_SMP */

#ifndef __smp_store_mb
#define __smp_store_mb(var, value)  do { WRITE_ONCE(var, value); __smp_mb(); } while (0)
#endif

#ifndef __smp_mb__before_atomic
#define __smp_mb__before_atomic()	__smp_mb()
#endif

#ifndef __smp_mb__after_atomic
#define __smp_mb__after_atomic()	__smp_mb()
#endif

#ifndef __smp_store_release
#define __smp_store_release(p, v)					\
do {									\
	compiletime_assert_atomic_type(*p);				\
	__smp_mb();							\
	WRITE_ONCE(*p, v);						\
} while (0)
#endif

#ifndef __smp_load_acquire
#define __smp_load_acquire(p)						\
({									\
	__unqual_scalar_typeof(*p) ___p1 = READ_ONCE(*p);		\
	compiletime_assert_atomic_type(*p);				\
	__smp_mb();							\
	(typeof(*p))___p1;						\
})
#endif

#ifdef CONFIG_SMP

#ifndef smp_store_mb
#define smp_store_mb(var, value)  do { kcsan_mb(); __smp_store_mb(var, value); } while (0)
#endif

#ifndef smp_mb__before_atomic
#define smp_mb__before_atomic()	do { kcsan_mb(); __smp_mb__before_atomic(); } while (0)
#endif

#ifndef smp_mb__after_atomic
#define smp_mb__after_atomic()	do { kcsan_mb(); __smp_mb__after_atomic(); } while (0)
#endif

#ifndef smp_store_release
#define smp_store_release(p, v) do { kcsan_release(); __smp_store_release(p, v); } while (0)
#endif

#ifndef smp_load_acquire
#define smp_load_acquire(p) __smp_load_acquire(p)
#endif

#else	/* !CONFIG_SMP */

#ifndef smp_store_mb
#define smp_store_mb(var, value)  do { WRITE_ONCE(var, value); barrier(); } while (0)
#endif

#ifndef smp_mb__before_atomic
#define smp_mb__before_atomic()	barrier()
#endif

#ifndef smp_mb__after_atomic
#define smp_mb__after_atomic()	barrier()
#endif

#ifndef smp_store_release
#define smp_store_release(p, v)						\
do {									\
	barrier();							\
	WRITE_ONCE(*p, v);						\
} while (0)
#endif

#ifndef smp_load_acquire
#define smp_load_acquire(p)						\
({									\
	__unqual_scalar_typeof(*p) ___p1 = READ_ONCE(*p);		\
	barrier();							\
	(typeof(*p))___p1;						\
})
#endif

#endif	/* CONFIG_SMP */

/* Barriers for virtual machine guests when talking to an SMP host */
#define virt_mb() do { kcsan_mb(); __smp_mb(); } while (0)
#define virt_rmb() do { kcsan_rmb(); __smp_rmb(); } while (0)
#define virt_wmb() do { kcsan_wmb(); __smp_wmb(); } while (0)
#define virt_store_mb(var, value) do { kcsan_mb(); __smp_store_mb(var, value); } while (0)
#define virt_mb__before_atomic() do { kcsan_mb(); __smp_mb__before_atomic(); } while (0)
#define virt_mb__after_atomic()	do { kcsan_mb(); __smp_mb__after_atomic(); } while (0)
#define virt_store_release(p, v) do { kcsan_release(); __smp_store_release(p, v); } while (0)
#define virt_load_acquire(p) __smp_load_acquire(p)

/**
 * smp_acquire__after_ctrl_dep() - Provide ACQUIRE ordering after a control dependency
 *
 * A control dependency provides a LOAD->STORE order, the additional RMB
 * provides LOAD->LOAD order, together they provide LOAD->{LOAD,STORE} order,
 * aka. (load)-ACQUIRE.
 *
 * Architectures that do not do load speculation can have this be barrier().
 */
#ifndef smp_acquire__after_ctrl_dep
#define smp_acquire__after_ctrl_dep()		smp_rmb()
#endif

/**
 * smp_cond_load_relaxed() - (Spin) wait for cond with no ordering guarantees
 * @ptr: pointer to the variable to wait on
 * @cond_expr: boolean expression to wait for
 *
 * Equivalent to using READ_ONCE() on the condition variable.
 *
 * Due to C lacking lambda expressions we load the value of *ptr into a
 * pre-named variable @VAL to be used in @cond.
 */
#ifndef smp_cond_load_relaxed
#define smp_cond_load_relaxed(ptr, cond_expr) ({		\
	typeof(ptr) __PTR = (ptr);				\
	__unqual_scalar_typeof(*ptr) VAL;			\
	for (;;) {						\
		VAL = READ_ONCE(*__PTR);			\
		if (cond_expr)					\
			break;					\
		cpu_relax();					\
	}							\
	(typeof(*ptr))VAL;					\
})
#endif

/**
 * smp_cond_load_acquire() - (Spin) wait for cond with ACQUIRE ordering
 * @ptr: pointer to the variable to wait on
 * @cond_expr: boolean expression to wait for
 *
 * Equivalent to using smp_load_acquire() on the condition variable but employs
 * the control dependency of the wait to reduce the barrier on many platforms.
 */
#ifndef smp_cond_load_acquire
#define smp_cond_load_acquire(ptr, cond_expr) ({		\
	__unqual_scalar_typeof(*ptr) _val;			\
	_val = smp_cond_load_relaxed(ptr, cond_expr);		\
	smp_acquire__after_ctrl_dep();				\
	(typeof(*ptr))_val;					\
})
#endif

/*
 * Number of times we iterate in the loop before doing the time check.
 */
#ifndef SMP_TIMEOUT_POLL_COUNT
#ifdef CPU_POLL_RELAX_WAITS
#define SMP_TIMEOUT_POLL_COUNT	1 /* Wait mode. No need to poll. */
#else
/*
 * Assume that cpu_poll_relax() provides a small blip in the pipeline.
 * Combine a reasonable number of cpu_poll_relax() instances before
 * doing anything substantial like a time-check.
 * Note that this assumes that the rest of the loop (largely evaluation
 * of the loop condition is relatively cheap.)
 */
#define SMP_TIMEOUT_POLL_COUNT		200
#endif
#endif

/*
 * cpu_poll_relax() stitches up two kinds of primitives: ones that provide
 * a momentary blip in the pipeline (ex. cpu_relax() on x86), or ones that
 * support waiting for @ptr value to change, coupled with a precise (or not)
 * timeout.
 *
 * We keep both together because the objective is to minimize expensive
 * operations while polling on @ptr waiting for it to change. Either
 * version allows for that.
 * The arguments (@ptr, @val, @timeout_ns) are only needed for waiting
 * implementations.
 *
 * Note that platforms with a suitable cpu_poll_relax() implementation are
 * expected to define ARCH_HAS_CPU_RELAX.
 */
#ifndef cpu_poll_relax
#define cpu_poll_relax(ptr, val, timeout_ns)	cpu_relax()
#endif

#ifndef smp_cond_load_relaxed_timeout
#define __smp_cond_load_relaxed_timeout(ptr, cond_expr,			\
				      time_expr_ns, timeout_ns,		\
				      timed_out)			\
({									\
	typeof(ptr) __PTR = (ptr);					\
	__unqual_scalar_typeof(*(ptr)) VAL;				\
	u32 __scl_count = 0, __scl_spin = SMP_TIMEOUT_POLL_COUNT;	\
	u64 __scl_timeout = NSEC_PER_USEC, __scl_time_end = 0;		\
	s64 __scl_time_now;						\
									\
	for (;;) {							\
		VAL = READ_ONCE(*__PTR);				\
		if (cond_expr || timed_out)				\
			break;						\
		cpu_poll_relax(__PTR, VAL, (u64)__scl_timeout);		\
		if (++__scl_count < __scl_spin)				\
			continue;					\
		__scl_time_now = (s64)(time_expr_ns);			\
		if (unlikely(__scl_time_end == 0)) {			\
			__scl_timeout = (timeout_ns);			\
			__scl_time_end = __scl_time_now + __scl_timeout;\
		}							\
		if (__scl_time_now <= 0 ||				\
		    __scl_time_end <= __scl_time_now) {			\
			timed_out = true;				\
			continue;					\
		}							\
		__scl_count = 0;					\
		__scl_timeout = __scl_time_end - __scl_time_now;	\
	}								\
	(typeof(*(ptr)))VAL;						\
})

/**
 * smp_cond_load_relaxed_timeout() - (Spin) wait for cond with no ordering
 * until a timeout expires.
 * @ptr: pointer to the variable to wait on.
 * @cond_expr: boolean expression to wait for.
 * @time_expr_ns: expression that evaluates to monotonic time (in ns) or,
 *  on failure, returns zero or a negative value.
 * @timeout_ns: timeout value in ns. A timeout value of zero is treated
 *  as the minimum wait so we evaluate cond_expr at least once.
 * Both of the above are expected to be compatible with s64; the signed
 * value is used to handle the failure case in @time_expr_ns.
 *
 * Equivalent to using READ_ONCE() on the condition variable.
 *
 * Callers that expect to wait for prolonged durations might want
 * to take into account the availability of ARCH_HAS_CPU_RELAX.
 *
 * Note that @ptr is expected to point to a memory address. Using this
 * interface with MMIO will be slower (since SMP_TIMEOUT_POLL_COUNT is
 * tuned for memory) and might also break in interesting architecture
 * dependent ways.
 */
#define smp_cond_load_relaxed_timeout(ptr, cond_expr,			\
				      time_expr_ns, timeout_ns)		\
({									\
	s64 __scl_timeout_ns = (s64)(timeout_ns);			\
	__unqual_scalar_typeof(*(ptr)) _val;				\
	bool __maybe_unused __scl_timed_out = false;			\
									\
	if (unlikely(__scl_timeout_ns < 0))				\
		_val = READ_ONCE(*(ptr));				\
	else								\
		_val = __smp_cond_load_relaxed_timeout(ptr, cond_expr,	\
						      time_expr_ns,	\
						      __scl_timeout_ns, \
						      __scl_timed_out); \
	(typeof(*(ptr)))_val;						\
})
#endif

/**
 * smp_cond_load_acquire_timeout() - (Spin) wait for cond with ACQUIRE ordering
 * until a timeout expires.
 * @ptr: pointer to the variable to wait on.
 * @cond_expr: boolean expression to wait for.
 * @time_expr_ns: monotonic expression that evaluates to time in ns or,
 *  on failure, returns zero or a negative value.
 * @timeout_ns: timeout value in ns. A timeout value of zero is treated
 *  as the minimum wait so we evaluate cond_expr at least once.
 * (Both of the above are assumed to be compatible with s64.)
 *
 * Equivalent to using smp_cond_load_acquire() on the condition variable with
 * a timeout.
 */
#ifndef smp_cond_load_acquire_timeout
#define smp_cond_load_acquire_timeout(ptr, cond_expr,			\
				      time_expr_ns, timeout_ns)		\
({									\
	typeof(ptr) __PTRA = (ptr);					\
	s64 __scl_timeout_ns = (s64)(timeout_ns);			\
	__unqual_scalar_typeof(*(ptr)) _val;				\
	bool __scl_timed_out = false;					\
									\
	if (unlikely(__scl_timeout_ns < 0))				\
		__scl_timed_out = true;					\
	else								\
		_val= __smp_cond_load_relaxed_timeout(__PTRA,		\
						      cond_expr,	\
						      time_expr_ns,	\
						      __scl_timeout_ns,	\
						     __scl_timed_out);	\
									\
	/*								\
	 * We return after a timeout or, having waited on the control	\
	 * dependency. In the first case, the control-dependency might	\
	 * not be present so we provide full ACQUIRE ordering.		\
	 *								\
	 * In the second case, cond_expr provides a control-dependency	\
	 * on VAL, which orders any subsequent STOREs after the LOAD,	\
	 * taking care of the LOAD->STORE ordering.			\
	 *								\
	 * Provide the remaining LOAD->LOAD ordering.			\
	 */								\
	if (unlikely(__scl_timed_out))					\
		_val = smp_load_acquire(__PTRA);				\
	else								\
		smp_acquire__after_ctrl_dep();				\
									\
	(typeof(*(ptr)))_val;						\
})
#endif

/*
 * pmem_wmb() ensures that all stores for which the modification
 * are written to persistent storage by preceding instructions have
 * updated persistent storage before any data  access or data transfer
 * caused by subsequent instructions is initiated.
 */
#ifndef pmem_wmb
#define pmem_wmb()	wmb()
#endif

/*
 * ioremap_wc() maps I/O memory as memory with write-combining attributes. For
 * this kind of memory accesses, the CPU may wait for prior accesses to be
 * merged with subsequent ones. In some situation, such wait is bad for the
 * performance. io_stop_wc() can be used to prevent the merging of
 * write-combining memory accesses before this macro with those after it.
 */
#ifndef io_stop_wc
#define io_stop_wc() do { } while (0)
#endif

/*
 * Architectures that guarantee an implicit smp_mb() in switch_mm()
 * can override smp_mb__after_switch_mm.
 */
#ifndef smp_mb__after_switch_mm
# define smp_mb__after_switch_mm()	smp_mb()
#endif

#endif /* !__ASSEMBLER__ */
#endif /* __ASM_GENERIC_BARRIER_H */
