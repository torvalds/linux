// SPDX-License-Identifier: GPL-2.0
/*
 * Functions for resolve_btfids --fmodret_scan, which tags the functions that
 * return errors as fmod_ret targets. prog_tests/fmodret_retval.c has the tags
 * which it expects. A part of bpf_testmod.c.
 */

#include <linux/jbd2.h>

/* bpf_testmod_test_write() calls it and returns what it gets */
static noinline int bpf_testmod_retval_called(size_t len)
{
	if (len == 7)
		return -EFAULT;
	return len ? 0 : -EINVAL;
}

static __used noinline long bpf_testmod_retval_long(int value)
{
	if (value < 0)
		return -EINVAL;
	return value > 8 ? -EFAULT : value;
}

/* An ssize_t has errors, a size_t has none */
static __used noinline ssize_t bpf_testmod_retval_ssize_t(int value)
{
	if (value < 0)
		return -ENOMEM;
	return value > 8 ? -EFAULT : value;
}

static __used noinline size_t bpf_testmod_retval_size_t(struct file *file, int value)
{
	return value ? -EFAULT : -ERANGE;
}

/* Nor has another unsigned type, unless it goes to user space as that of mmap() does */
static __used noinline u32 bpf_testmod_retval_unsigned(int value)
{
	if (value < 0)
		return -EACCES;
	return value > 8 ? -EFAULT : value;
}

static __used noinline unsigned long bpf_testmod_retval_syscall_ulong(int value)
{
	return value ? -EINVAL : -ENOMEM;
}

static __used noinline long __bpf_testmod_sys_retval(int value)
{
	return bpf_testmod_retval_syscall_ulong(value);
}

/* 0xffffffea is not an error in 64 bits */
static __used noinline s64 bpf_testmod_retval_zero_extended(int value)
{
	return value ? (u32)-EINVAL : 0;
}

/* -1 may be "less" or "none": it counts only next to another error */
static __used noinline int bpf_testmod_retval_minus_one(int value)
{
	return value ? -1 : 0;
}

static __used noinline int bpf_testmod_retval_eperm(int value)
{
	if (value < 0)
		return -EPERM;
	return value > 8 ? -ENOENT : value;
}

/* Errors which tell the caller that something goes on are not listed */
static __used noinline int bpf_testmod_retval_denied(int a, int b, int c, int d)
{
	if (a > 1)
		return -EMSGSIZE;
	if (a)
		return -ENOSPC;
	if (b)
		return -EAGAIN;
	if (c)
		return -EINPROGRESS;
	return d ? -ERESTARTSYS : -EIOCBQUEUED;
}

/* Nor are those which tell it that there is a signal, or an object */
static __used noinline int bpf_testmod_retval_eintr_eexist(int a, int b)
{
	if (a)
		return -EINTR;
	return b ? -EEXIST : -ENOSPC;
}

/* As crypto_enqueue_request(): next to -EINPROGRESS, -EBUSY is "queued on the backlog" */
static __used noinline int bpf_testmod_retval_backlog(int free, int may_backlog)
{
	if (free)
		return -EINPROGRESS;
	return may_backlog ? -EBUSY : -ENOSPC;
}

/* A caller which gets -EBUSY relies on the unlock */
static __used noinline int bpf_testmod_retval_effect(struct mutex *lock, int value)
{
	if (value < 0)
		return -ERANGE;
	mutex_unlock(lock);
	return value > 8 ? -EBUSY : value;
}

/* The errors are set before the unlock. The pointer moves to another register */
static __used noinline int bpf_testmod_retval_effect_late(int value, struct mutex *lock)
{
	int err = 0;

	if (value < 0)
		return -ERANGE;
	if (value == 1)
		err = -EBUSY;
	else if (value == 2)
		err = -ENOSPC;
	mutex_unlock(lock);
	return err;
}

/* The lock is in the third argument register: a sockptr_t takes two */
static __used noinline int bpf_testmod_retval_effect_two_regs(sockptr_t ptr, struct mutex *lock,
							      int value)
{
	if (value < 0)
		return -ERANGE;
	mutex_unlock(lock);
	return value > 8 ? -EBUSY : value;
}

/* The callee can fail, the pointer is loaded, a path goes around the unlock */
static __used noinline __no_sanitize_thread
int bpf_testmod_retval_no_effect(struct mutex *lock, struct mutex **other, int value)
{
	if (!mutex_trylock(lock))
		return -EBUSY;
	mutex_unlock(*other);
	if (value < 0)
		return -ERANGE;
	if (value & 1)
		mutex_unlock(lock);
	return mutex_is_locked(lock) ? -ENOSPC : 0;
}

/* A caller which gets -EBUSY may rely on the store */
static __used noinline int bpf_testmod_retval_store(int *len, int value)
{
	if (value < 0)
		return -ERANGE;
	*len = 0;
	return value > 8 ? -EBUSY : value;
}

struct retval_obj {
	const struct retval_ops *ops;
	volatile int value;	/* READ_ONCE() is not a plain load on arm64 with LTO */
};

struct retval_ops {
	int (*open)(struct retval_obj *obj);
	int (*reset)(struct retval_obj *obj);
	int (*stop)(struct retval_obj *obj);
	int (*update)(struct retval_obj *obj);
};

/* Their callers decide which errors are left. __LINE__ keeps GCC from merging them */
#define RETVAL_CALLEE(name)							\
static __used noinline __no_sanitize_thread					\
int bpf_testmod_retval_##name(struct retval_obj *obj)				\
{										\
	int value = obj->value;							\
										\
	if (value < 0)								\
		return -ERANGE;							\
	return value > __LINE__ ? -ENOENT : value;				\
}

RETVAL_CALLEE(checked)
RETVAL_CALLEE(ignored)
RETVAL_CALLEE(wrapper_ignored)
RETVAL_CALLEE(spilled)
RETVAL_CALLEE(no_caller)	/* Any indirect call with its prototype may go to it */
RETVAL_CALLEE(retried)
RETVAL_CALLEE(warn)
RETVAL_CALLEE(warn_on)
RETVAL_CALLEE(compared)
RETVAL_CALLEE(deny_callee)
RETVAL_CALLEE(open)
RETVAL_CALLEE(embedded)
RETVAL_CALLEE(stop)
RETVAL_CALLEE(free)
RETVAL_CALLEE(freeze)
RETVAL_CALLEE(delete)
RETVAL_CALLEE(caller_name)
RETVAL_CALLEE(wrapper_name)
RETVAL_CALLEE(wrapper_u32)
RETVAL_CALLEE(user_visible)
RETVAL_CALLEE(cond_warn)
RETVAL_CALLEE(trans_returned)
RETVAL_CALLEE(trans_handled)
RETVAL_CALLEE(trans_callback)

static __used const struct retval_ops bpf_testmod_retval_ops = {
	.open = bpf_testmod_retval_open,
	.reset = bpf_testmod_retval_embedded,
	.stop = bpf_testmod_retval_stop,
	.update = bpf_testmod_retval_trans_callback,
};

/* Its result is ignored. That does not count for a callee which is in a table */
static __used noinline __no_sanitize_undefined
int bpf_testmod_retval_wrapper(struct retval_obj *obj)
{
	int err = bpf_testmod_retval_wrapper_ignored(obj) ?: bpf_testmod_retval_open(obj);

	if (err)
		return err;
	obj->value = bpf_testmod_retval_spilled(obj);
	return obj->value;
}

/* GCC may spill obj->ops around a check of KASAN or KCSAN, and the scan does not follow that */
static __used noinline __no_sanitize_address __no_sanitize_thread
int bpf_testmod_retval_caller(struct retval_obj *obj)
{
	int err = bpf_testmod_retval_checked(obj) ? -EIO : obj->ops->open(obj);

	if (err)
		return err;
	obj->ops->stop(obj);
	bpf_testmod_retval_ignored(obj);
	bpf_testmod_retval_wrapper(obj);
	WARN_ON(bpf_testmod_retval_warn_on(obj));
	WARN(bpf_testmod_retval_warn(obj), "failed\n");
	while (bpf_testmod_retval_retried(obj))
		cpu_relax();
	err = bpf_testmod_retval_compared(obj);
	/* This is not a status errno, so it stays in the tag */
	if (err == -ERANGE)
		obj->value = 0;
	return err == -ENOENT ? 0 : err;
}

/* It has a copy of the table, so the offset of a call is not that in the table */
struct retval_dev {
	long regs[8];
	struct retval_ops ops;
};

static __used noinline __no_sanitize_address __no_sanitize_thread
void bpf_testmod_retval_dev_caller(struct retval_dev *dev, struct retval_obj *obj)
{
	dev->ops.reset(obj);
}

/* It takes a request of user space */
static __used noinline int bpf_testmod_retval_handler(struct file *file, struct retval_obj *obj)
{
	WRITE_ONCE(obj->value, bpf_testmod_retval_free(obj));
	return bpf_testmod_retval_warn_on(obj) ?: bpf_testmod_retval_delete(obj) ?:
	       bpf_testmod_retval_user_visible(obj);
}

/* It goes on after an error. That does not count for one which the handler returns */
static __used noinline void bpf_testmod_retval_cleanup(struct retval_obj *obj)
{
	WRITE_ONCE(obj->value, bpf_testmod_retval_caller_name(obj));
	WRITE_ONCE(obj->value, bpf_testmod_retval_user_visible(obj));
}

/* The name or the type of a wrapper counts for its callees, with the same exception */
static __used noinline int bpf_testmod_retval_unregister(struct retval_obj *obj)
{
	return bpf_testmod_retval_wrapper_name(obj) ?: bpf_testmod_retval_user_visible(obj);
}

static __used noinline u32 bpf_testmod_retval_get_u32(struct retval_obj *obj)
{
	return bpf_testmod_retval_wrapper_u32(obj);
}

/* Its caller, __fput(), is not in the module */
static noinline int bpf_testmod_retval_release(struct inode *inode, struct file *file)
{
	return file->private_data ? 0 : -ENODEV;
}

static __used noinline int bpf_testmod_retval_trans_request(struct file *file, fl_owner_t id)
{
	return file == id ? 0 : -ENODEV;
}

static __used const struct file_operations bpf_testmod_retval_fops = {
	.flush = bpf_testmod_retval_trans_request,
	.release = bpf_testmod_retval_release,
};

/* Only an error gets to the WARN() */
static __used noinline void bpf_testmod_retval_warn_on_error(struct retval_obj *obj)
{
	int err = bpf_testmod_retval_cond_warn(obj);

	WARN_ON(err && READ_ONCE(obj->value));
	WRITE_ONCE(obj->value, err);
}

/* A success gets to it too */
static __used noinline void bpf_testmod_retval_warn_unrelated(struct retval_obj *obj)
{
	int err = bpf_testmod_retval_freeze(obj);

	WARN_ON(READ_ONCE(obj->value));
	WRITE_ONCE(obj->value, err);
}

/* It runs in a transaction. The file makes it a request too, which does not keep the tags */
static __used noinline int bpf_testmod_retval_trans(handle_t *handle, struct file *file,
						    struct retval_obj *obj)
{
	if (!handle)
		return -EINVAL;
	WRITE_ONCE(obj->value, bpf_testmod_retval_trans_handled(obj));
	return bpf_testmod_retval_trans_returned(obj);
}

/* Nor does an entry in a table */
static noinline int bpf_testmod_retval_writepages(struct address_space *mapping,
						  struct writeback_control *wbc)
{
	return mapping->host ? 0 : -ENOSPC;
}

static __used const struct address_space_operations bpf_testmod_retval_aops = {
	.writepages = bpf_testmod_retval_writepages,
};

/* In a transaction, a callee which is in a table keeps its tag only if it takes a request */
static __used noinline __no_sanitize_address __no_sanitize_thread
int bpf_testmod_retval_trans_ops(handle_t *handle, struct file *file, struct retval_obj *obj)
{
	return obj->ops->update(obj) ?: bpf_testmod_retval_trans_request(file, handle);
}

/* The pruning for an ignored result stops at a table. It must not hide the callback above */
static __used noinline void bpf_testmod_retval_trans_caller(struct file *file)
{
	bpf_testmod_retval_trans_ops(journal_current_handle(), file, file->private_data);
}

/* PTR_ERR() of the ERR_PTR() of an inlined helper */
static __always_inline int *bpf_testmod_retval_slot(int *buf, int idx)
{
	if (idx < 0)
		return ERR_PTR(-EINVAL);
	return idx > 8 ? ERR_PTR(-EFAULT) : &buf[idx];
}

static __used noinline int bpf_testmod_retval_err_ptr(int *buf, int idx)
{
	int *slot = bpf_testmod_retval_slot(buf, idx);

	if (IS_ERR(slot))
		return PTR_ERR(slot);
	*slot = 1;
	return 0;
}

/* GCC for x86-64: neg, sbb, and */
static __used noinline int bpf_testmod_retval_no_branch(unsigned long left)
{
	return left ? -EFAULT : 0;
}

/* ERR_PTR() is an error, NULL is not */
static __used noinline void *bpf_testmod_retval_pointer(int value)
{
	return value ? ERR_PTR(-EINVAL) : NULL;
}

static __used noinline int bpf_testmod_retval_argument(int value)
{
	return bpf_testmod_retval_minus_one(value ? -EINVAL : -ENOMEM) + 1;
}

/* ftrace has no nop to patch at its entry */
static __used noinline notrace int bpf_testmod_retval_notrace(int value)
{
	return value ? -EINVAL : -ENOMEM;
}

/* A BPF trampoline does not take it */
static __used noinline int bpf_testmod_retval_variadic(int value, ...)
{
	return value ? -EINVAL : -ENOMEM;
}

/* Gone before a program can attach */
static __used noinline __init int bpf_testmod_retval_init(int value)
{
	return value ? -EINVAL : -ENOMEM;
}

/* It is in the fmodret_deny.list of resolve_btfids */
static __used noinline int bpf_testmod_retval_deny_list(struct retval_obj *obj, int value)
{
	if (value)
		return -EINVAL;
	return bpf_testmod_retval_deny_callee(obj) ?: bpf_testmod_retval_open(obj);
}

/* A helper is known by the typedef which BPF_CALL_x() gives it */
typedef int (*btf_bpf_testmod_retval_helper)(int value);

static __used noinline int bpf_testmod_retval_helper(int value)
{
	BTF_TYPE_EMIT(btf_bpf_testmod_retval_helper);
	return value ? -EINVAL : -ENOSPC;
}

/* vmlinux has a do_epoll_create() of this type, which returns errors */
static __used noinline int do_epoll_create(int flags)
{
	return 0;
}
