/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __PERF_DSOS
#define __PERF_DSOS

#include <stdbool.h>
#include <stdio.h>
#include <linux/list.h>
#include <linux/rbtree.h>
#include "rwsem.h"

struct build_id;
struct dso;
struct dso_id;
struct kmod_path;
struct machine;

/*
 * Collection of DSOs as an array for iteration speed, but sorted for O(n)
 * lookup.
 */
struct dsos {
	struct rw_semaphore lock;
	struct dso **dsos __pt_guarded_by(&lock) __guarded_by(&lock);
	unsigned int cnt __guarded_by(&lock);
	unsigned int allocated __guarded_by(&lock);
	bool sorted __guarded_by(&lock);
};

void dsos__init(struct dsos *dsos);
void dsos__exit(struct dsos *dsos);

int __dsos__add(struct dsos *dsos, struct dso *dso) __must_hold(&dsos->lock);
int dsos__add(struct dsos *dsos, struct dso *dso);
struct dso *__dsos__find(struct dsos *dsos, const char *name, bool cmp_short, bool write_locked)
	__must_hold_shared(&dsos->lock);
struct dso *dsos__find(struct dsos *dsos, const char *name, bool cmp_short);

struct dso *dsos__findnew_id(struct dsos *dsos, const char *name, const struct dso_id *id);
struct dso *dsos__findnew_id_build_id(struct dsos *dsos, const char *name,
				      const struct dso_id *id, struct build_id *bid);
void dsos__set_dso_build_id(struct dsos *dsos, struct dso *dso, const struct build_id *bid);
 
bool dsos__read_build_ids(struct dsos *dsos, bool with_hits);

size_t dsos__fprintf_buildid(struct dsos *dsos, FILE *fp,
			       bool (skip)(struct dso *dso, int parm), int parm);
size_t dsos__fprintf(struct dsos *dsos, FILE *fp);

int dsos__hit_all(struct dsos *dsos);

struct dso *dsos__findnew_module_dso(struct dsos *dsos, struct machine *machine,
				     struct kmod_path *m, const char *filename);

struct dso *dsos__find_kernel_dso(struct dsos *dsos);

int dsos__for_each_dso(struct dsos *dsos, int (*cb)(struct dso *dso, void *data), void *data);

#endif /* __PERF_DSOS */
