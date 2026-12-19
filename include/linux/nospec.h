// SPDX-License-Identifier: GPL-2.0
// Copyright(c) 2018 Linus Torvalds. All rights reserved.
// Copyright(c) 2018 Alexei Starovoitov. All rights reserved.
// Copyright(c) 2018 Intel Corporation. All rights reserved.

#ifndef _LINUX_NOSPEC_H
#define _LINUX_NOSPEC_H

#include <linux/compiler.h>
#include <asm/barrier.h>

struct task_struct;

#ifndef barrier_nospec
# define barrier_nospec() do { } while (0)
#endif

/**
 * array_index_mask_nospec() - generate a ~0 mask when index < size, 0 otherwise
 * @index: array element index
 * @size: number of elements in array
 *
 * When @index is out of bounds (@index >= @size), the sign bit will be
 * set.  Extend the sign bit to all bits and invert, giving a result of
 * zero for an out of bounds index, or ~0 if within bounds [0, @size).
 */
#ifndef array_index_mask_nospec
static inline unsigned long array_index_mask_nospec(unsigned long index,
						    unsigned long size)
{
	unsigned long mask;

	/*
	 * Always calculate and emit the mask even if the compiler
	 * thinks the mask is not needed. The compiler does not take
	 * into account the value of @index under speculation.
	 */
	OPTIMIZER_HIDE_VAR(index);
	mask = ~(long)(index | (size - 1UL - index)) >> (BITS_PER_LONG - 1);

	/* Knowing it's 0 or ~0, the compiler could turn uses into branches */
	OPTIMIZER_HIDE_VAR(mask);
	return mask;
}
#endif

/*
 * array_index_nospec - sanitize an array index after a bounds check
 *
 * For a code sequence like:
 *
 *     if (index < size) {
 *         index = array_index_nospec(index, size);
 *         val = array[index];
 *     }
 *
 * ...if the CPU speculates past the bounds check then
 * array_index_nospec() will clamp the index within the range of [0,
 * size).
 */
#define array_index_nospec(index, size)					\
({									\
	typeof(index) _i = (index);					\
	typeof(size) _s = (size);					\
	unsigned long _mask = array_index_mask_nospec(_i, _s);		\
									\
	BUILD_BUG_ON(sizeof(_i) > sizeof(long));			\
	BUILD_BUG_ON(sizeof(_s) > sizeof(long));			\
									\
	(typeof(_i)) (_i & _mask);					\
})

#define __nospec_ulong(x)	((__force unsigned long)(x))

/*
 * ternary_nospec - 'cond ? a : b' as a data dependency
 *
 * Unlike '?:', both @a and @b are always evaluated, and which one is
 * returned does not depend on a branch the CPU could mispredict.
 *
 * @cond is tested for non-zero. It has to be a value, not a test the
 * compiler can turn back into a branch: if it has seen the same test
 * before (e.g. an earlier 'if'), it may fold @cond to a constant. Use
 * ternary_nospec_eq() for equality tests.
 *
 * Architectures can provide __ternary_nospec() as a test and conditional
 * move.
 */
#ifndef __ternary_nospec
static __always_inline unsigned long __ternary_nospec(unsigned long cond,
		unsigned long a, unsigned long b)
{
	/* ~0 if cond == 0, 0 otherwise */
	unsigned long mask = array_index_mask_nospec(cond, 1);

	return (a & ~mask) | (b & mask);
}
#endif

#define ternary_nospec(cond, a, b) ({					\
	BUILD_BUG_ON(sizeof(cond) > sizeof(long));			\
	BUILD_BUG_ON(sizeof(a) > sizeof(long));				\
	BUILD_BUG_ON(sizeof(b) > sizeof(long));				\
	(__force typeof((cond) ? (a) : (b)))				\
		__ternary_nospec(__nospec_ulong(cond),			\
				 __nospec_ulong(a), __nospec_ulong(b)); })

/*
 * ternary_nospec_eq - '(x == y) ? eq : ne' as a data dependency
 *
 * @x and @y are anything '==' accepts, and are compared the same way. The
 * main use is checking an object's type before treating it as such, e.g.:
 *
 *	return ternary_nospec_eq(file->f_op, &socket_file_ops,
 *				 file->private_data, NULL);
 *
 * The caller then tests the returned value, never 'x == y' itself. If that
 * test is mispredicted, the code that runs speculatively sees NULL rather
 * than an object of some other type. An earlier 'x == y' test would also
 * let the compiler use one for the other, losing the dependency.
 *
 * The generic version subtracts and uses __ternary_nospec(). Architectures
 * can provide __ternary_nospec_eq() as a compare and conditional move,
 * which needs no register for the difference.
 */
#ifndef __ternary_nospec_eq
static __always_inline unsigned long __ternary_nospec_eq(unsigned long x,
		unsigned long y, unsigned long eq, unsigned long ne)
{
	return __ternary_nospec(x - y, ne, eq);
}
#endif

/* @v converted to the type 'x == y' compares in, then to unsigned long */
#define __nospec_eq_arg(x, y, v) \
	__nospec_ulong((__force typeof(1 ? (x) : (y)))(v))

#define ternary_nospec_eq(x, y, eq, ne) ({				\
	(void)sizeof((x) == (y));					\
	BUILD_BUG_ON(sizeof(1 ? (x) : (y)) > sizeof(long));		\
	BUILD_BUG_ON(sizeof(eq) > sizeof(long));			\
	BUILD_BUG_ON(sizeof(ne) > sizeof(long));			\
	(__force typeof(1 ? (eq) : (ne)))				\
		__ternary_nospec_eq(__nospec_eq_arg(x, y, x),		\
				    __nospec_eq_arg(x, y, y),		\
				    __nospec_ulong(eq), __nospec_ulong(ne)); })

/* Speculation control prctl */
int arch_prctl_spec_ctrl_get(struct task_struct *task, unsigned long which);
int arch_prctl_spec_ctrl_set(struct task_struct *task, unsigned long which,
			     unsigned long ctrl);
/* Speculation control for seccomp enforced mitigation */
void arch_seccomp_spec_mitigate(struct task_struct *task);

#endif /* _LINUX_NOSPEC_H */
