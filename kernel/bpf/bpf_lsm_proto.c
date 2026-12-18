// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright 2025 Google LLC.
 */

#include <linux/fs.h>
#include <linux/xattr.h>
#include <linux/ipc.h>
#include <linux/bpf_lsm.h>

/*
 * Strong definition of the mmap_file() BPF LSM hook. The __nullable suffix on
 * the struct file pointer parameter name marks it as PTR_MAYBE_NULL. This
 * explicitly enforces that BPF LSM programs check for NULL before attempting to
 * dereference it.
 */
noinline int bpf_lsm_mmap_file(struct file *file__nullable, unsigned long reqprot,
			       unsigned long prot, unsigned long flags)
{
	return 0;
}

/*
 * Strong definition of the inode_init_security() BPF LSM hook. Both the
 * qstr and the xattr array are NULL for some callers, so the __nullable
 * suffix marks it as PTR_MAYBE_NULL. BPF LSM programs have to check before
 * dereferencing them or handing them to bpf_inode_init_xattr().
 */
noinline int bpf_lsm_inode_init_security(struct inode *inode, struct inode *dir,
					 const struct qstr *qstr__nullable,
					 struct xattr *xattrs__nullable,
					 int *xattr_count)
{
	return -EOPNOTSUPP;
}

/* perm is NULL for IPC_INFO, SHM_INFO, SEM_INFO and MSG_INFO */
noinline int bpf_lsm_shm_shmctl(struct kern_ipc_perm *perm__nullable, int cmd)
{
	return 0;
}

noinline int bpf_lsm_sem_semctl(struct kern_ipc_perm *perm__nullable, int cmd)
{
	return 0;
}

noinline int bpf_lsm_msg_queue_msgctl(struct kern_ipc_perm *perm__nullable,
				      int cmd)
{
	return 0;
}

noinline int bpf_lsm_task_kill(struct task_struct *p,
			       struct kernel_siginfo *info__nullable, int sig,
			       const struct cred *cred__nullable)
{
	return 0;
}

noinline int bpf_lsm_quotactl(int cmds, int type, int id,
			      const struct super_block *sb__nullable)
{
	return 0;
}

noinline int bpf_lsm_settime(const struct timespec64 *ts__nullable,
			     const struct timezone *tz__nullable)
{
	return 0;
}

noinline int bpf_lsm_inode_init_security_anon(struct inode *inode,
					      const struct qstr *name,
					      const struct inode *context_inode__nullable)
{
	return 0;
}

noinline int bpf_lsm_inode_set_acl(const struct mnt_idmap *idmap,
				   struct dentry *dentry, const char *acl_name,
				   struct posix_acl *kacl__nullable)
{
	return 0;
}

noinline void bpf_lsm_inode_post_set_acl(struct dentry *dentry, const char *acl_name,
					 struct posix_acl *kacl__nullable)
{
}

noinline int bpf_lsm_secid_to_secctx(u32 secid, struct lsm_context *cp__nullable)
{
	return -EOPNOTSUPP;
}

noinline int bpf_lsm_bpf_map_create(struct bpf_map *map, union bpf_attr *attr,
				    struct bpf_token *token__nullable, bool kernel)
{
	return 0;
}

noinline int bpf_lsm_bpf_prog_load(struct bpf_prog *prog, union bpf_attr *attr,
				   struct bpf_token *token__nullable, bool kernel)
{
	return 0;
}

#ifdef CONFIG_SECURITY_NETWORK
noinline int bpf_lsm_socket_getpeersec_dgram(struct socket *sock__nullable,
					     struct sk_buff *skb__nullable,
					     u32 *secid)
{
	return -ENOPROTOOPT;
}
#endif

#ifdef CONFIG_SECURITY_NETWORK_XFRM
noinline int bpf_lsm_xfrm_policy_clone_security(struct xfrm_sec_ctx *old_ctx__nullable,
						struct xfrm_sec_ctx **new_ctx)
{
	return 0;
}

noinline void bpf_lsm_xfrm_policy_free_security(struct xfrm_sec_ctx *ctx__nullable)
{
}

noinline int bpf_lsm_xfrm_policy_delete_security(struct xfrm_sec_ctx *ctx__nullable)
{
	return 0;
}

noinline int bpf_lsm_xfrm_policy_lookup(struct xfrm_sec_ctx *ctx__nullable,
					u32 fl_secid)
{
	return 0;
}

noinline int bpf_lsm_xfrm_state_alloc_acquire(struct xfrm_state *x,
					      struct xfrm_sec_ctx *polsec__nullable,
					      u32 secid)
{
	return 0;
}
#endif
