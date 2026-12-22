// SPDX-License-Identifier: GPL-2.0-only
/*
 * kallsyms.c: in-kernel printing of symbolic oopses and stack traces.
 *
 * Rewritten and vastly simplified by Rusty Russell for in-kernel
 * module loader:
 *   Copyright 2002 Rusty Russell <rusty@rustcorp.com.au> IBM Corporation
 *
 * ChangeLog:
 *
 * (25/Aug/2004) Paulo Marques <pmarques@grupopie.com>
 *      Changed the compression method from stem compression to "table lookup"
 *      compression (see scripts/kallsyms.c for a more complete description)
 */
#include <linux/kallsyms.h>
#include <linux/init.h>
#include <linux/seq_file.h>
#include <linux/fs.h>
#include <linux/kdb.h>
#include <linux/err.h>
#include <linux/proc_fs.h>
#include <linux/sched.h>	/* for cond_resched */
#include <linux/ctype.h>
#include <linux/slab.h>
#include <linux/filter.h>
#include <linux/ftrace.h>
#include <linux/kprobes.h>
#include <linux/build_bug.h>
#include <linux/compiler.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/bsearch.h>
#include <linux/btf_ids.h>
#include <linux/uaccess.h>
#include <linux/cleanup.h>

#include <kunit/visibility.h>

#include "kallsyms_internal.h"

/*
 * Expand a compressed symbol data into the resulting uncompressed string,
 * if uncompressed string is too long (>= maxlen), it will be truncated,
 * given the offset to where the symbol is in the compressed stream.
 */
static unsigned int kallsyms_expand_symbol(unsigned int off,
					   char *result, size_t maxlen)
{
	int len, skipped_first = 0;
	const char *tptr;
	const u8 *data;

	/* Get the compressed symbol length from the first symbol byte. */
	data = &kallsyms_names[off];
	len = *data;
	data++;
	off++;

	/* If MSB is 1, it is a "big" symbol, so needs an additional byte. */
	if ((len & 0x80) != 0) {
		len = (len & 0x7F) | (*data << 7);
		data++;
		off++;
	}

	/*
	 * Update the offset to return the offset for the next symbol on
	 * the compressed stream.
	 */
	off += len;

	/*
	 * For every byte on the compressed symbol data, copy the table
	 * entry for that byte.
	 */
	while (len) {
		tptr = &kallsyms_token_table[kallsyms_token_index[*data]];
		data++;
		len--;

		while (*tptr) {
			if (skipped_first) {
				if (maxlen <= 1)
					goto tail;
				*result = *tptr;
				result++;
				maxlen--;
			} else
				skipped_first = 1;
			tptr++;
		}
	}

tail:
	if (maxlen)
		*result = '\0';

	/* Return to offset to the next symbol. */
	return off;
}

/*
 * Get symbol type information. This is encoded as a single char at the
 * beginning of the symbol name.
 */
static char kallsyms_get_symbol_type(unsigned int off)
{
	/*
	 * Get just the first code, look it up in the token table,
	 * and return the first char from this token. If MSB of length
	 * is 1, it is a "big" symbol, so needs an additional byte.
	 */
	if (kallsyms_names[off] & 0x80)
		off++;
	return kallsyms_token_table[kallsyms_token_index[kallsyms_names[off + 1]]];
}


/*
 * Find the offset on the compressed stream given and index in the
 * kallsyms array.
 */
static unsigned int get_symbol_offset(unsigned long pos)
{
	const u8 *name;
	int i, len;

	/*
	 * Use the closest marker we have. We have markers every 256 positions,
	 * so that should be close enough.
	 */
	name = &kallsyms_names[kallsyms_markers[pos >> 8]];

	/*
	 * Sequentially scan all the symbols up to the point we're searching
	 * for. Every symbol is stored in a [<len>][<len> bytes of data] format,
	 * so we just need to add the len to the current pointer for every
	 * symbol we wish to skip.
	 */
	for (i = 0; i < (pos & 0xFF); i++) {
		len = *name;

		/*
		 * If MSB is 1, it is a "big" symbol, so we need to look into
		 * the next byte (and skip it, too).
		 */
		if ((len & 0x80) != 0)
			len = ((len & 0x7F) | (name[1] << 7)) + 1;

		name = name + len + 1;
	}

	return name - kallsyms_names;
}

unsigned long kallsyms_sym_address(int idx)
{
	/* non-relocatable 32-bit kernels just embed the value directly */
	if (!IS_ENABLED(CONFIG_64BIT) && !IS_ENABLED(CONFIG_RELOCATABLE))
		return (u32)kallsyms_offsets[idx];
	return (unsigned long)offset_to_ptr(kallsyms_offsets + idx);
}

static unsigned int get_symbol_seq(int index)
{
	unsigned int i, seq = 0;

	for (i = 0; i < 3; i++)
		seq = (seq << 8) | kallsyms_seqs_of_names[3 * index + i];

	return seq;
}

static int kallsyms_lookup_names(const char *name,
				 unsigned int *start,
				 unsigned int *end)
{
	int ret;
	int low, mid, high;
	unsigned int seq, off;
	char namebuf[KSYM_NAME_LEN];

	low = 0;
	high = kallsyms_num_syms - 1;

	while (low <= high) {
		mid = low + (high - low) / 2;
		seq = get_symbol_seq(mid);
		off = get_symbol_offset(seq);
		kallsyms_expand_symbol(off, namebuf, ARRAY_SIZE(namebuf));
		ret = strcmp(name, namebuf);
		if (ret > 0)
			low = mid + 1;
		else if (ret < 0)
			high = mid - 1;
		else
			break;
	}

	if (low > high)
		return -ESRCH;

	low = mid;
	while (low) {
		seq = get_symbol_seq(low - 1);
		off = get_symbol_offset(seq);
		kallsyms_expand_symbol(off, namebuf, ARRAY_SIZE(namebuf));
		if (strcmp(name, namebuf))
			break;
		low--;
	}
	*start = low;

	if (end) {
		high = mid;
		while (high < kallsyms_num_syms - 1) {
			seq = get_symbol_seq(high + 1);
			off = get_symbol_offset(seq);
			kallsyms_expand_symbol(off, namebuf, ARRAY_SIZE(namebuf));
			if (strcmp(name, namebuf))
				break;
			high++;
		}
		*end = high;
	}

	return 0;
}

/* Lookup the address for this symbol. Returns 0 if not found. */
unsigned long kallsyms_lookup_name(const char *name)
{
	int ret;
	unsigned int i;

	/* Skip the search for empty string. */
	if (!*name)
		return 0;

	ret = kallsyms_lookup_names(name, &i, NULL);
	if (!ret)
		return kallsyms_sym_address(get_symbol_seq(i));

	return module_kallsyms_lookup_name(name);
}

/*
 * Iterate over all symbols in vmlinux.  For symbols from modules use
 * module_kallsyms_on_each_symbol instead.
 */
int kallsyms_on_each_symbol(int (*fn)(void *, const char *, unsigned long),
			    void *data)
{
	char namebuf[KSYM_NAME_LEN];
	unsigned long i;
	unsigned int off;
	int ret;

	for (i = 0, off = 0; i < kallsyms_num_syms; i++) {
		off = kallsyms_expand_symbol(off, namebuf, ARRAY_SIZE(namebuf));
		ret = fn(data, namebuf, kallsyms_sym_address(i));
		if (ret != 0)
			return ret;
		cond_resched();
	}
	return 0;
}

int kallsyms_on_each_match_symbol(int (*fn)(void *, unsigned long),
				  const char *name, void *data)
{
	int ret;
	unsigned int i, start, end;

	ret = kallsyms_lookup_names(name, &start, &end);
	if (ret)
		return 0;

	for (i = start; !ret && i <= end; i++) {
		ret = fn(data, kallsyms_sym_address(get_symbol_seq(i)));
		cond_resched();
	}

	return ret;
}

static unsigned long get_symbol_pos(unsigned long addr,
				    unsigned long *symbolsize,
				    unsigned long *offset)
{
	unsigned long symbol_start = 0, symbol_end = 0;
	unsigned long i, low, high, mid;

	/* Do a binary search on the sorted kallsyms_offsets array. */
	low = 0;
	high = kallsyms_num_syms;

	while (high - low > 1) {
		mid = low + (high - low) / 2;
		if (kallsyms_sym_address(mid) <= addr)
			low = mid;
		else
			high = mid;
	}

	/*
	 * Search for the first aliased symbol. Aliased
	 * symbols are symbols with the same address.
	 */
	while (low && kallsyms_sym_address(low-1) == kallsyms_sym_address(low))
		--low;

	symbol_start = kallsyms_sym_address(low);

	/* Search for next non-aliased symbol. */
	for (i = low + 1; i < kallsyms_num_syms; i++) {
		if (kallsyms_sym_address(i) > symbol_start) {
			symbol_end = kallsyms_sym_address(i);
			break;
		}
	}

	/* If we found no next symbol, we use the end of the section. */
	if (!symbol_end) {
		if (is_kernel_inittext(addr))
			symbol_end = (unsigned long)_einittext;
		else if (IS_ENABLED(CONFIG_KALLSYMS_ALL))
			symbol_end = (unsigned long)_end;
		else
			symbol_end = (unsigned long)_etext;
	}

	if (symbolsize)
		*symbolsize = symbol_end - symbol_start;
	if (offset)
		*offset = addr - symbol_start;

	return low;
}

/*
 * Lookup an address but don't bother to find any names.
 */
int kallsyms_lookup_size_offset(unsigned long addr, unsigned long *symbolsize,
				unsigned long *offset)
{
	char namebuf[KSYM_NAME_LEN];

	if (is_ksym_addr(addr)) {
		get_symbol_pos(addr, symbolsize, offset);
		return 1;
	}
	return !!module_address_lookup(addr, symbolsize, offset, NULL, NULL, namebuf) ||
	       !!bpf_address_lookup(addr, symbolsize, offset, namebuf);
}

static int kallsyms_lookup_buildid(unsigned long addr,
			unsigned long *symbolsize,
			unsigned long *offset, char **modname,
			const unsigned char **modbuildid, char *namebuf)
{
	int ret;

	/*
	 * kallsyms_lookus() returns pointer to namebuf on success and
	 * NULL on error. But some callers ignore the return value.
	 * Instead they expect @namebuf filled either with valid
	 * or empty string.
	 */
	namebuf[0] = 0;
	/*
	 * Initialize the module-related return values. They are not set
	 * when the symbol is in vmlinux or it is a bpf address.
	 */
	if (modname)
		*modname = NULL;
	if (modbuildid)
		*modbuildid = NULL;

	if (is_ksym_addr(addr)) {
		unsigned long pos;

		pos = get_symbol_pos(addr, symbolsize, offset);
		/* Grab name */
		kallsyms_expand_symbol(get_symbol_offset(pos),
				       namebuf, KSYM_NAME_LEN);

		return strlen(namebuf);
	}

	/* See if it's in a module or a BPF JITed image. */
	ret = module_address_lookup(addr, symbolsize, offset,
				    modname, modbuildid, namebuf);
	if (!ret)
		ret = bpf_address_lookup(addr, symbolsize, offset, namebuf);

	if (!ret)
		ret = ftrace_mod_address_lookup(addr, symbolsize, offset,
						modname, modbuildid, namebuf);

	return ret;
}

/*
 * Lookup an address
 * - modname is set to NULL if it's in the kernel.
 * - We guarantee that the returned name is valid until we reschedule even if.
 *   It resides in a module.
 * - We also guarantee that modname will be valid until rescheduled.
 */
const char *kallsyms_lookup(unsigned long addr,
			    unsigned long *symbolsize,
			    unsigned long *offset,
			    char **modname, char *namebuf)
{
	int ret = kallsyms_lookup_buildid(addr, symbolsize, offset, modname,
					  NULL, namebuf);

	if (!ret)
		return NULL;

	return namebuf;
}

int lookup_symbol_name(unsigned long addr, char *symname)
{
	symname[0] = '\0';
	symname[KSYM_NAME_LEN - 1] = '\0';

	if (is_ksym_addr(addr)) {
		unsigned long pos;

		pos = get_symbol_pos(addr, NULL, NULL);
		/* Grab name */
		kallsyms_expand_symbol(get_symbol_offset(pos),
				       symname, KSYM_NAME_LEN);
		return 0;
	}
	/* See if it's in a module. */
	return lookup_module_symbol_name(addr, symname);
}

#ifdef CONFIG_STACKTRACE_BUILD_ID

static int append_buildid(char *buffer,  const char *modname,
			  const unsigned char *buildid)
{
	if (!modname)
		return 0;

	if (!buildid) {
		pr_warn_once("Undefined buildid for the module %s\n", modname);
		return 0;
	}

	/* build ID should match length of sprintf */
#ifdef CONFIG_MODULES
	static_assert(sizeof(typeof_member(struct module, build_id)) == 20);
#endif

	return sprintf(buffer, " %20phN", buildid);
}

#else /* CONFIG_STACKTRACE_BUILD_ID */

static int append_buildid(char *buffer,   const char *modname,
			  const unsigned char *buildid)
{
	return 0;
}

#endif /* CONFIG_STACKTRACE_BUILD_ID */

#include <linux/mod_lineinfo.h>

bool kallsyms_lookup_lineinfo(unsigned long addr, unsigned long sym_start,
			      const char **file, unsigned int *line)
{
	unsigned long raw_offset, raw_min;
	unsigned int offset, min_offset = 0;
	struct lineinfo_table tbl;

	if (!IS_ENABLED(CONFIG_KALLSYMS_LINEINFO) ||
	    !lineinfo_num_entries || !lineinfo_num_blocks)
		return false;

	/* Compute offset from _text */
	if (addr < (unsigned long)_text)
		return false;

	/*
	 * Round-trip through unsigned int rather than comparing against
	 * UINT_MAX: unsigned long is already 32 bits on 32-bit targets, so
	 * that comparison would be dead code there.
	 */
	raw_offset = addr - (unsigned long)_text;
	offset = raw_offset;
	if (offset != raw_offset)
		return false;

	/*
	 * The search returns the closest entry at or below the offset, so a
	 * symbol without line entries of its own (assembly without debug
	 * info, or anything past the _etext cap like .init.text) would
	 * inherit the last entry of whatever precedes it.  Bound the result
	 * to entries at or above the resolved symbol's start.
	 */
	if (sym_start > (unsigned long)_text) {
		raw_min = sym_start - (unsigned long)_text;

		if (raw_min <= raw_offset)
			min_offset = raw_min;
	}

	tbl.blk_addrs	= lineinfo_block_addrs;
	tbl.blk_offsets	= lineinfo_block_offsets;
	tbl.data	= lineinfo_data;
	tbl.data_size	= lineinfo_data_size;
	tbl.file_offsets = lineinfo_file_offsets;
	tbl.filenames	= lineinfo_filenames;
	tbl.num_entries	= lineinfo_num_entries;
	tbl.num_blocks	= lineinfo_num_blocks;
	tbl.num_files	= lineinfo_num_files;
	tbl.filenames_size = lineinfo_filenames_size;

	return lineinfo_search(&tbl, offset, min_offset, file, line);
}

/* Look up a kernel symbol and return it in a text buffer. */
static int __sprint_symbol(char *buffer, unsigned long address,
			   int symbol_offset, int add_offset, int add_buildid,
			   int add_lineinfo)
{
	char *modname;
	const unsigned char *buildid;
	unsigned long offset, size, sym_start;
	int len;

	/* Prevent module removal until modname and modbuildid are printed */
	guard(rcu)();

	address += symbol_offset;
	len = kallsyms_lookup_buildid(address, &size, &offset, &modname, &buildid,
				       buffer);
	if (!len)
		return sprintf(buffer, "0x%lx", address - symbol_offset);

	sym_start = address - offset;
	offset -= symbol_offset;

	if (add_offset)
		len += sprintf(buffer + len, "+%#lx/%#lx", offset, size);

	if (modname) {
		len += sprintf(buffer + len, " [%s", modname);
		if (add_buildid)
			len += append_buildid(buffer + len, modname, buildid);
		len += sprintf(buffer + len, "]");
	}

	/*
	 * Annotate every caller that already prints an offset, which covers
	 * %pS and %pSb as well as the %pB backtrace forms: arm64's
	 * dump_backtrace_entry() prints frames with %pSb and the generic
	 * stack_trace_print() uses %pS, so restricting this to the backtrace
	 * entry points would leave both unannotated.
	 *
	 * sprint_symbol_no_offset() is the one variant left bare.  It backs
	 * lowercase %ps, and existing format strings tack a literal "()"
	 * onto that to denote a call ("foo() replaced with bar()"), which
	 * "foo (file:line)()" would render unreadable.
	 */
	if (add_lineinfo && IS_ENABLED(CONFIG_KALLSYMS_LINEINFO)) {
		const char *li_file;
		unsigned int li_line;
		bool found = false;

		if (!modname) {
			found = kallsyms_lookup_lineinfo(address, sym_start,
							 &li_file, &li_line);
		} else if (IS_ENABLED(CONFIG_KALLSYMS_LINEINFO_MODULES)) {
			struct module *mod = __module_address(address);

			if (mod)
				found = module_lookup_lineinfo(mod, address,
							       sym_start,
							       &li_file,
							       &li_line);
		}

		if (found)
			len += scnprintf(buffer + len, KSYM_SYMBOL_LEN - len,
					 " (%s:%u)", li_file, li_line);
	}

	return len;
}

/**
 * sprint_symbol - Look up a kernel symbol and return it in a text buffer
 * @buffer: buffer to be stored
 * @address: address to lookup
 *
 * This function looks up a kernel symbol with @address and stores its name,
 * offset, size and module name to @buffer if possible. If no symbol was found,
 * just saves its @address as is.
 *
 * This function returns the number of bytes stored in @buffer.
 */
int sprint_symbol(char *buffer, unsigned long address)
{
	return __sprint_symbol(buffer, address, 0, 1, 0, 1);
}
EXPORT_SYMBOL_GPL(sprint_symbol);

/**
 * sprint_symbol_build_id - Look up a kernel symbol and return it in a text buffer
 * @buffer: buffer to be stored
 * @address: address to lookup
 *
 * This function looks up a kernel symbol with @address and stores its name,
 * offset, size, module name and module build ID to @buffer if possible. If no
 * symbol was found, just saves its @address as is.
 *
 * This function returns the number of bytes stored in @buffer.
 */
int sprint_symbol_build_id(char *buffer, unsigned long address)
{
	return __sprint_symbol(buffer, address, 0, 1, 1, 1);
}
EXPORT_SYMBOL_GPL(sprint_symbol_build_id);

/**
 * sprint_symbol_no_offset - Look up a kernel symbol and return it in a text buffer
 * @buffer: buffer to be stored
 * @address: address to lookup
 *
 * This function looks up a kernel symbol with @address and stores its name
 * and module name to @buffer if possible. If no symbol was found, just saves
 * its @address as is.
 *
 * This function returns the number of bytes stored in @buffer.
 */
int sprint_symbol_no_offset(char *buffer, unsigned long address)
{
	return __sprint_symbol(buffer, address, 0, 0, 0, 0);
}
EXPORT_SYMBOL_GPL(sprint_symbol_no_offset);

/**
 * sprint_backtrace - Look up a backtrace symbol and return it in a text buffer
 * @buffer: buffer to be stored
 * @address: address to lookup
 *
 * This function is for stack backtrace and does the same thing as
 * sprint_symbol() but with modified/decreased @address. If there is a
 * tail-call to the function marked "noreturn", gcc optimized out code after
 * the call so that the stack-saved return address could point outside of the
 * caller. This function ensures that kallsyms will find the original caller
 * by decreasing @address.
 *
 * This function returns the number of bytes stored in @buffer.
 */
int sprint_backtrace(char *buffer, unsigned long address)
{
	return __sprint_symbol(buffer, address, -1, 1, 0, 1);
}
EXPORT_SYMBOL_IF_KUNIT(sprint_backtrace);

/**
 * sprint_backtrace_build_id - Look up a backtrace symbol and return it in a text buffer
 * @buffer: buffer to be stored
 * @address: address to lookup
 *
 * This function is for stack backtrace and does the same thing as
 * sprint_symbol() but with modified/decreased @address. If there is a
 * tail-call to the function marked "noreturn", gcc optimized out code after
 * the call so that the stack-saved return address could point outside of the
 * caller. This function ensures that kallsyms will find the original caller
 * by decreasing @address. This function also appends the module build ID to
 * the @buffer if @address is within a kernel module.
 *
 * This function returns the number of bytes stored in @buffer.
 */
int sprint_backtrace_build_id(char *buffer, unsigned long address)
{
	return __sprint_symbol(buffer, address, -1, 1, 1, 1);
}
EXPORT_SYMBOL_IF_KUNIT(sprint_backtrace_build_id);

/* To avoid using get_symbol_offset for every symbol, we carry prefix along. */
struct kallsym_iter {
	loff_t pos;
	loff_t pos_mod_end;
	loff_t pos_ftrace_mod_end;
	loff_t pos_bpf_end;
	unsigned long value;
	unsigned int nameoff; /* If iterating in core kernel symbols. */
	char type;
	char name[KSYM_NAME_LEN];
	char module_name[MODULE_NAME_LEN];
	int exported;
	int show_value;
	struct bpf_kallsym_cursor bpf_cursor;
};

static int get_ksymbol_mod(struct kallsym_iter *iter)
{
	int ret = module_get_kallsym(iter->pos - kallsyms_num_syms,
				     &iter->value, &iter->type,
				     iter->name, iter->module_name,
				     &iter->exported);
	if (ret < 0) {
		iter->pos_mod_end = iter->pos;
		return 0;
	}

	return 1;
}

/*
 * ftrace_mod_get_kallsym() may also get symbols for pages allocated for ftrace
 * purposes. In that case "__builtin__ftrace" is used as a module name, even
 * though "__builtin__ftrace" is not a module.
 */
static int get_ksymbol_ftrace_mod(struct kallsym_iter *iter)
{
	int ret = ftrace_mod_get_kallsym(iter->pos - iter->pos_mod_end,
					 &iter->value, &iter->type,
					 iter->name, iter->module_name,
					 &iter->exported);
	if (ret < 0) {
		iter->pos_ftrace_mod_end = iter->pos;
		return 0;
	}

	return 1;
}

static int get_ksymbol_bpf(struct kallsym_iter *iter)
{
	bool first = iter->pos == iter->pos_ftrace_mod_end;
	int ret;

	strscpy(iter->module_name, "bpf", MODULE_NAME_LEN);
	iter->exported = 0;
	ret = bpf_get_kallsym(&iter->bpf_cursor, iter->pos, first,
			      &iter->value, &iter->type, iter->name);
	if (ret < 0) {
		iter->pos_bpf_end = iter->pos;
		return 0;
	}
	return 1;
}

/*
 * This uses "__builtin__kprobes" as a module name for symbols for pages
 * allocated for kprobes' purposes, even though "__builtin__kprobes" is not a
 * module.
 */
static int get_ksymbol_kprobe(struct kallsym_iter *iter)
{
	strscpy(iter->module_name, "__builtin__kprobes", MODULE_NAME_LEN);
	iter->exported = 0;
	return kprobe_get_kallsym(iter->pos - iter->pos_bpf_end,
				  &iter->value, &iter->type,
				  iter->name) < 0 ? 0 : 1;
}

/* Returns space to next name. */
static unsigned long get_ksymbol_core(struct kallsym_iter *iter)
{
	unsigned off = iter->nameoff;

	iter->module_name[0] = '\0';
	iter->value = kallsyms_sym_address(iter->pos);

	iter->type = kallsyms_get_symbol_type(off);

	off = kallsyms_expand_symbol(off, iter->name, ARRAY_SIZE(iter->name));

	return off - iter->nameoff;
}

static void reset_iter(struct kallsym_iter *iter, loff_t new_pos)
{
	iter->name[0] = '\0';
	iter->nameoff = get_symbol_offset(new_pos);
	iter->pos = new_pos;
	bpf_kallsym_cursor_reset(&iter->bpf_cursor);
	if (new_pos == 0) {
		iter->pos_mod_end = 0;
		iter->pos_ftrace_mod_end = 0;
		iter->pos_bpf_end = 0;
	}
}

/*
 * The end position (last + 1) of each additional kallsyms section is recorded
 * in iter->pos_..._end as each section is added, and so can be used to
 * determine which get_ksymbol_...() function to call next.
 */
static int update_iter_mod(struct kallsym_iter *iter, loff_t pos)
{
	iter->pos = pos;

	if ((!iter->pos_mod_end || iter->pos_mod_end > pos) &&
	    get_ksymbol_mod(iter))
		return 1;

	if ((!iter->pos_ftrace_mod_end || iter->pos_ftrace_mod_end > pos) &&
	    get_ksymbol_ftrace_mod(iter))
		return 1;

	if ((!iter->pos_bpf_end || iter->pos_bpf_end > pos) &&
	    get_ksymbol_bpf(iter))
		return 1;

	return get_ksymbol_kprobe(iter);
}

/* Returns false if pos at or past end of file. */
static int update_iter(struct kallsym_iter *iter, loff_t pos)
{
	/* Module symbols can be accessed randomly. */
	if (pos >= kallsyms_num_syms)
		return update_iter_mod(iter, pos);

	/* If we're not on the desired position, reset to new position. */
	if (pos != iter->pos)
		reset_iter(iter, pos);

	iter->nameoff += get_ksymbol_core(iter);
	iter->pos++;

	return 1;
}

static void *s_next(struct seq_file *m, void *p, loff_t *pos)
{
	(*pos)++;

	if (!update_iter(m->private, *pos))
		return NULL;
	return p;
}

static void *s_start(struct seq_file *m, loff_t *pos)
{
	if (!update_iter(m->private, *pos))
		return NULL;
	return m->private;
}

static void s_stop(struct seq_file *m, void *p)
{
}

static int s_show(struct seq_file *m, void *p)
{
	void *value;
	struct kallsym_iter *iter = m->private;

	/* Some debugging symbols have no name.  Ignore them. */
	if (!iter->name[0])
		return 0;

	value = iter->show_value ? (void *)iter->value : NULL;

	if (iter->module_name[0]) {
		char type;

		/*
		 * Label it "global" if it is exported,
		 * "local" if not exported.
		 */
		type = iter->exported ? toupper(iter->type) :
					tolower(iter->type);
		seq_printf(m, "%px %c %s\t[%s]\n", value,
			   type, iter->name, iter->module_name);
	} else
		seq_printf(m, "%px %c %s\n", value,
			   iter->type, iter->name);
	return 0;
}

static const struct seq_operations kallsyms_op = {
	.start = s_start,
	.next = s_next,
	.stop = s_stop,
	.show = s_show
};

#ifdef CONFIG_BPF_SYSCALL

struct bpf_iter__ksym {
	__bpf_md_ptr(struct bpf_iter_meta *, meta);
	__bpf_md_ptr(struct kallsym_iter *, ksym);
};

static int ksym_prog_seq_show(struct seq_file *m, bool in_stop)
{
	struct bpf_iter__ksym ctx;
	struct bpf_iter_meta meta;
	struct bpf_prog *prog;

	meta.seq = m;
	prog = bpf_iter_get_info(&meta, in_stop);
	if (!prog)
		return 0;

	ctx.meta = &meta;
	ctx.ksym = m ? m->private : NULL;
	return bpf_iter_run_prog(prog, &ctx);
}

static int bpf_iter_ksym_seq_show(struct seq_file *m, void *p)
{
	return ksym_prog_seq_show(m, false);
}

static void bpf_iter_ksym_seq_stop(struct seq_file *m, void *p)
{
	if (!p)
		(void) ksym_prog_seq_show(m, true);
	else
		s_stop(m, p);
}

static const struct seq_operations bpf_iter_ksym_ops = {
	.start = s_start,
	.next = s_next,
	.stop = bpf_iter_ksym_seq_stop,
	.show = bpf_iter_ksym_seq_show,
};

static int bpf_iter_ksym_init(void *priv_data, struct bpf_iter_aux_info *aux)
{
	struct kallsym_iter *iter = priv_data;

	reset_iter(iter, 0);

	/* cache here as in kallsyms_open() case; use current process
	 * credentials to tell BPF iterators if values should be shown.
	 */
	iter->show_value = kallsyms_show_value(current_cred());

	return 0;
}

DEFINE_BPF_ITER_FUNC(ksym, struct bpf_iter_meta *meta, struct kallsym_iter *ksym)

static const struct bpf_iter_seq_info ksym_iter_seq_info = {
	.seq_ops		= &bpf_iter_ksym_ops,
	.init_seq_private	= bpf_iter_ksym_init,
	.fini_seq_private	= NULL,
	.seq_priv_size		= sizeof(struct kallsym_iter),
};

static struct bpf_iter_reg ksym_iter_reg_info = {
	.target                 = "ksym",
	.feature		= BPF_ITER_RESCHED,
	.ctx_arg_info_size	= 1,
	.ctx_arg_info		= {
		{ offsetof(struct bpf_iter__ksym, ksym),
		  PTR_TO_BTF_ID_OR_NULL },
	},
	.seq_info		= &ksym_iter_seq_info,
};

BTF_ID_LIST_SINGLE(btf_ksym_iter_id, struct, kallsym_iter)

static int __init bpf_ksym_iter_register(void)
{
	ksym_iter_reg_info.ctx_arg_info[0].btf_id = *btf_ksym_iter_id;
	return bpf_iter_reg_target(&ksym_iter_reg_info);
}

late_initcall(bpf_ksym_iter_register);

#endif /* CONFIG_BPF_SYSCALL */

static int kallsyms_open(struct inode *inode, struct file *file)
{
	/*
	 * We keep iterator in m->private, since normal case is to
	 * s_start from where we left off, so we avoid doing
	 * using get_symbol_offset for every symbol.
	 */
	struct kallsym_iter *iter;
	iter = __seq_open_private(file, &kallsyms_op, sizeof(*iter));
	if (!iter)
		return -ENOMEM;
	reset_iter(iter, 0);

	/*
	 * Instead of checking this on every s_show() call, cache
	 * the result here at open time.
	 */
	iter->show_value = kallsyms_show_value(file->f_cred);
	return 0;
}

#ifdef	CONFIG_KGDB_KDB
const char *kdb_walk_kallsyms(loff_t *pos)
{
	static struct kallsym_iter kdb_walk_kallsyms_iter;
	if (*pos == 0) {
		memset(&kdb_walk_kallsyms_iter, 0,
		       sizeof(kdb_walk_kallsyms_iter));
		reset_iter(&kdb_walk_kallsyms_iter, 0);
	}
	while (1) {
		if (!update_iter(&kdb_walk_kallsyms_iter, *pos))
			return NULL;
		++*pos;
		/* Some debugging symbols have no name.  Ignore them. */
		if (kdb_walk_kallsyms_iter.name[0])
			return kdb_walk_kallsyms_iter.name;
	}
}
#endif	/* CONFIG_KGDB_KDB */

struct kallsyms_sym_match {
	unsigned long addr;
	unsigned long size;
	char name[KSYM_NAME_LEN];
	char modname[MODULE_NAME_LEN];
};

static long kallsyms_copy_str_from_user(char *dst, size_t size, u64 usrc)
{
	long len = strncpy_from_user(dst, u64_to_user_ptr(usrc), size);

	if (len < 0)
		return len;
	if (len == 0)
		return -EINVAL;
	if (len == size)
		return -ENOENT;
	return len;
}

static int kallsyms_copy_struct_from_user(void *kdst, size_t ksize,
					  size_t min_size, const void __user *usrc, u64 usize)
{
	if (usize > PAGE_SIZE)
		return -E2BIG;
	if (usize < min_size)
		return -EINVAL;
	return copy_struct_from_user(kdst, ksize, usrc, usize);
}

static int kallsyms_copy_query_from_user(void *karg, size_t ksize,
					 size_t min_size, const void __user *uarg)
{
	u64 usize;

	if (copy_from_user(&usize, uarg, sizeof(usize)))
		return -EFAULT;
	return kallsyms_copy_struct_from_user(karg, ksize, min_size, uarg, usize);
}

static int kallsyms_copy_sym_from_user(struct kallsyms_query_sym *ksym, u64 usym, u64 usym_len)
{
	size_t min_size = offsetofend(struct kallsyms_query_sym, sym_module_len);
	int err = kallsyms_copy_struct_from_user(ksym, sizeof(*ksym), min_size,
						 u64_to_user_ptr(usym), usym_len);
	if (err)
		return err;
	if (!!ksym->sym_name != !!ksym->sym_name_len ||
	    !!ksym->sym_module != !!ksym->sym_module_len)
		return -EINVAL;
	return 0;
}

static int kallsyms_copy_str_to_user(u64 ubuf, u64 *ulen, const char *str)
{
	u64 buf_len = *ulen;
	size_t len;

	if (!ubuf)
		return 0;

	len = strlen(str) + 1;
	*ulen = len;
	if (buf_len < len)
		return -ENAMETOOLONG;
	return copy_to_user(u64_to_user_ptr(ubuf), str, len) ? -EFAULT : 0;
}

/*
 * Both strings are always tried and *ksym is always copied back (so
 * -ENAMETOOLONG returns the required sizes); the first error is preserved.
 */
static int kallsyms_copy_sym_to_user(u64 usym, u64 usym_len,
				     struct kallsyms_query_sym *ksym,
				     const struct kallsyms_sym_match *m)
{
	size_t copy_sz = min_t(size_t, usym_len, sizeof(*ksym));
	int err, ret;

	ksym->sym_addr = m->addr;
	ksym->sym_size = m->size;

	ret = kallsyms_copy_str_to_user(ksym->sym_name, &ksym->sym_name_len, m->name);
	err = kallsyms_copy_str_to_user(ksym->sym_module, &ksym->sym_module_len, m->modname);
	ret = ret ?: err;

	if (copy_to_user(u64_to_user_ptr(usym), ksym, copy_sz))
		ret = ret ?: -EFAULT;

	return ret;
}

/* pos = (sec << 32) | idx. Sections start at 1, so pos 0 means start. */
enum kallsyms_query_sec {
	KSYM_SEC_VMLINUX = 1,
	KSYM_SEC_MODULE,
	KSYM_SEC_FTRACE,
	KSYM_SEC_BPF,
	KSYM_SEC_KPROBE,
	KSYM_SEC_MAX,
};

static int kallsyms_query_name_vmlinux(unsigned int *idx,
				       const struct kallsyms_name_query *q,
				       struct kallsyms_sym_match *m)
{
	unsigned int high = kallsyms_num_syms;
	unsigned int low = *idx;
	unsigned int seq;

	/* pos + 1 usually points at the next match, so try it first. */
	if (low > 0 && low < high) {
		int cmp;

		seq = get_symbol_seq(low);
		kallsyms_expand_symbol(get_symbol_offset(seq), m->name, KSYM_NAME_LEN);
		cmp = strncmp(m->name, q->name, q->cmp_len);
		if (!cmp)
			goto found;
		if (cmp > 0)
			return -ENOENT;
		low++;
	}

	while (low < high) {
		unsigned int mid = low + (high - low) / 2;

		seq = get_symbol_seq(mid);
		kallsyms_expand_symbol(get_symbol_offset(seq), m->name, KSYM_NAME_LEN);
		if (strncmp(m->name, q->name, q->cmp_len) < 0)
			low = mid + 1;
		else
			high = mid;
	}
	if (low >= kallsyms_num_syms)
		return -ENOENT;

	seq = get_symbol_seq(low);
	kallsyms_expand_symbol(get_symbol_offset(seq), m->name, KSYM_NAME_LEN);
	if (strncmp(m->name, q->name, q->cmp_len))
		return -ENOENT;

found:
	m->addr = kallsyms_sym_address(seq);
	m->modname[0] = '\0';
	*idx = low;
	return 0;
}

static int kallsyms_query_name_other(unsigned int sec, unsigned int *idx,
				     const struct kallsyms_name_query *q,
				     struct kallsyms_sym_match *m)
{
	int exported;
	char type;
	int err;

	if (sec == KSYM_SEC_BPF) {
		strscpy(m->modname, "bpf", MODULE_NAME_LEN);
		return bpf_kallsyms_query_name(idx, q, &m->addr, m->name);
	}
	if (sec == KSYM_SEC_KPROBE)
		strscpy(m->modname, "__builtin__kprobes", MODULE_NAME_LEN);

	do {
		if (sec == KSYM_SEC_KPROBE)
			err = kprobe_get_kallsym(*idx, &m->addr, &type, m->name);
		else
			err = ftrace_mod_get_kallsym(*idx, &m->addr, &type, m->name,
						     m->modname, &exported);
		if (!err && !strncmp(m->name, q->name, q->cmp_len))
			return 0;
		(*idx)++;
		cond_resched();
	} while (!err);

	return -ENOENT;
}

/* Find the first match at or after *@pos, and set *@pos to its position. */
static int kallsyms_query_name(const struct kallsyms_name_query *q,
			       unsigned int first_sec, unsigned int end_sec,
			       struct kallsyms_sym_match *m, u64 *pos)
{
	unsigned int sec = *pos >> 32;
	unsigned int idx = (u32)*pos;
	unsigned long size;
	unsigned long offset;
	int err;

	if (sec < first_sec) {
		sec = first_sec;
		idx = 0;
	}

	for (; sec < end_sec; sec++, idx = 0) {
		if (sec == KSYM_SEC_VMLINUX)
			err = kallsyms_query_name_vmlinux(&idx, q, m);
		else if (sec == KSYM_SEC_MODULE)
			err = module_kallsyms_query_name(&idx, q, &m->addr, m->name, m->modname);
		else
			err = kallsyms_query_name_other(sec, &idx, q, m);
		if (!err) {
			/* A lookup that lands inside another symbol gives no size */
			m->size = 0;
			if (kallsyms_lookup_size_offset(m->addr, &size, &offset) && !offset)
				m->size = size;
			*pos = ((u64)sec << 32) | idx;
			return 0;
		}
	}
	return -ENOENT;
}

struct kallsyms_query_bufs {
	char query_name[KSYM_NAME_LEN];
	char query_module[MODULE_NAME_LEN];
	struct kallsyms_sym_match m;
};

static int do_kallsyms_query_by_name(struct kallsyms_query_by_name __user *uarg)
{
	unsigned int first_sec = KSYM_SEC_VMLINUX;
	unsigned int end_sec = KSYM_SEC_MAX;
	struct kallsyms_query_by_name karg;
	struct kallsyms_name_query q = {};
	struct kallsyms_query_sym ksym;
	long len;
	int err;

	err = kallsyms_copy_query_from_user(&karg, sizeof(karg),
					    offsetofend(struct kallsyms_query_by_name, sym_len),
					    uarg);
	if (err)
		return err;

	if (karg.query_flags & ~KALLSYMS_QUERY_NAME_PREFIX)
		return -EINVAL;

	err = kallsyms_copy_sym_from_user(&ksym, karg.sym, karg.sym_len);
	if (err)
		return err;

	struct kallsyms_query_bufs *bufs __free(kfree) = kmalloc_obj(*bufs);
	if (!bufs)
		return -ENOMEM;

	len = kallsyms_copy_str_from_user(bufs->query_name, sizeof(bufs->query_name),
					  karg.query_name);
	if (len < 0)
		return len;

	q.name = bufs->query_name;
	q.cmp_len = len;
	if (!(karg.query_flags & KALLSYMS_QUERY_NAME_PREFIX))
		q.cmp_len++;

	if (karg.query_module) {
		len = kallsyms_copy_str_from_user(bufs->query_module, sizeof(bufs->query_module),
						  karg.query_module);
		if (len < 0)
			return len;
		if (!strcmp(bufs->query_module, "vmlinux")) {
			end_sec = KSYM_SEC_VMLINUX + 1;
		} else {
			first_sec = KSYM_SEC_MODULE;
			end_sec = KSYM_SEC_MODULE + 1;
			q.modname = bufs->query_module;
		}
	}

	err = kallsyms_query_name(&q, first_sec, end_sec, &bufs->m, &karg.pos);
	if (err)
		return err;

	if (copy_to_user(&uarg->pos, &karg.pos, sizeof(karg.pos)))
		return -EFAULT;
	return kallsyms_copy_sym_to_user(karg.sym, karg.sym_len, &ksym, &bufs->m);
}

/*
 * Look up symbol from addr. Copy the module name under RCU, and hide BPF JIT
 * symbols as /proc/kallsyms hides them.
 */
static int kallsyms_query_addr(unsigned long addr, struct kallsyms_sym_match *m)
{
	unsigned long offset;
	char *modname;

	guard(rcu)();
	if (!kallsyms_lookup_buildid(addr, &m->size, &offset, &modname, NULL, m->name))
		return -ENOENT;

	/* Outside vmlinux, only BPF JIT symbols have no module name. */
	if (!modname && !is_ksym_addr(addr)) {
		if (!bpf_jit_kallsyms_enabled())
			return -ENOENT;
		modname = "bpf";
	}

	m->addr = addr - offset;
	strscpy(m->modname, modname ?: "", MODULE_NAME_LEN);
	return 0;
}

static int do_kallsyms_query_by_addr(struct kallsyms_query_by_addr __user *uarg)
{
	struct kallsyms_query_by_addr karg;
	struct kallsyms_query_sym ksym;
	struct kallsyms_sym_match m;
	int err;

	err = kallsyms_copy_query_from_user(&karg, sizeof(karg),
					    offsetofend(struct kallsyms_query_by_addr, sym_len),
					    uarg);
	if (err)
		return err;

	if (karg.query_flags)
		return -EINVAL;

	err = kallsyms_copy_sym_from_user(&ksym, karg.sym, karg.sym_len);
	if (err)
		return err;

	if (karg.query_addr > ULONG_MAX)
		return -ENOENT;

	err = kallsyms_query_addr(karg.query_addr, &m);
	if (err)
		return err;

	return kallsyms_copy_sym_to_user(karg.sym, karg.sym_len, &ksym, &m);
}

static long kallsyms_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct seq_file *m = file->private_data;
	struct kallsym_iter *iter = m->private;
	void __user *uarg = (void __user *)arg;

	switch (cmd) {
	case KALLSYMS_QUERY_BY_NAME:
		return iter->show_value ? do_kallsyms_query_by_name(uarg) : -EPERM;
	case KALLSYMS_QUERY_BY_ADDR:
		return iter->show_value ? do_kallsyms_query_by_addr(uarg) : -EPERM;
	default:
		return -ENOIOCTLCMD;
	}
}

static const struct file_operations kallsyms_fops = {
	.open		= kallsyms_open,
	.read_iter	= seq_read_iter,
	.splice_read	= copy_splice_read,
	.llseek		= seq_lseek,
	.release	= seq_release_private,
	.unlocked_ioctl	= kallsyms_ioctl,
	.compat_ioctl	= compat_ptr_ioctl,
};

static int __init kallsyms_init(void)
{
	proc_create_fops("kallsyms", 0444, NULL, &kallsyms_fops);
	return 0;
}
device_initcall(kallsyms_init);
