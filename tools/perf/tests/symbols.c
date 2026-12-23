// SPDX-License-Identifier: GPL-2.0
#include <linux/compiler.h>
#include <linux/string.h>
#include <sys/mman.h>
#include <elf.h>
#include <inttypes.h>
#include <limits.h>
#include <stdlib.h>
#include <unistd.h>
#include "debug.h"
#include "dso.h"
#include "env.h"
#include "machine.h"
#include "thread.h"
#include "symbol.h"
#include "map.h"
#include "util.h"
#include "tests.h"

struct test_info {
	struct machine *machine;
	struct thread *thread;
};

static int init_test_info(struct test_info *ti)
{
	ti->machine = machine__new_host();
	if (!ti->machine) {
		pr_debug("machine__new_host() failed!\n");
		return TEST_FAIL;
	}

	/* Create a dummy thread */
	ti->thread = machine__findnew_thread(ti->machine, 100, 100);
	if (!ti->thread) {
		pr_debug("machine__findnew_thread() failed!\n");
		return TEST_FAIL;
	}

	return TEST_OK;
}

static void exit_test_info(struct test_info *ti)
{
	thread__put(ti->thread);
	machine__delete(ti->machine);
}

struct dso_map {
	struct dso *dso;
	struct map *map;
};

static int find_map_cb(struct map *map, void *d)
{
	struct dso_map *data = d;

	if (map__dso(map) != data->dso)
		return 0;
	data->map = map;
	return 1;
}

static struct map *find_module_map(struct machine *machine, struct dso *dso)
{
	struct dso_map data = { .dso = dso };

	machine__for_each_kernel_map(machine, find_map_cb, &data);

	return data.map;
}

static void get_test_dso_filename(char *filename, size_t max_sz)
{
	if (dso_to_test)
		strlcpy(filename, dso_to_test, max_sz);
	else
		perf_exe(filename, max_sz);
}

static int create_map(struct test_info *ti, char *filename, struct map **map_p)
{
	struct dso *dso = machine__findnew_dso(ti->machine, filename);

	/*
	 * If 'filename' matches a current kernel module, must use a kernel
	 * map. Find the one that already exists.
	 */
	if (dso && dso__kernel(dso) != DSO_SPACE__USER) {
		*map_p = find_module_map(ti->machine, dso);
		dso__put(dso);
		if (!*map_p) {
			pr_debug("Failed to find map for current kernel module %s",
				 filename);
			return TEST_FAIL;
		}
		map__get(*map_p);
		return TEST_OK;
	}

	dso__put(dso);

	/* Create a dummy map at 0x100000 */
	*map_p = map__new(ti->machine, 0x100000, 0xffffffff, 0, &dso_id_empty,
			  PROT_EXEC, /*flags=*/0, filename, ti->thread);
	if (!*map_p) {
		pr_debug("Failed to create map!");
		return TEST_FAIL;
	}

	return TEST_OK;
}

struct test_dso_args {
	struct symbol *last_sym;
	int ret;
};

static int test_dso_cb(struct symbol *sym, void *data)
{
	struct test_dso_args *args = data;
	struct symbol *last_sym = args->last_sym;

	if (symbol__type(sym) != STT_FUNC && symbol__type(sym) != STT_GNU_IFUNC)
		return 0;

	/* Check for overlapping function symbols */
	if (last_sym && sym->start < last_sym->end) {
		pr_debug("Overlapping symbols:\n");
		symbol__fprintf(last_sym, stderr);
		symbol__fprintf(sym, stderr);
		args->ret = TEST_FAIL;
	}
	/* Check for zero-length function symbol */
	if (sym->start == sym->end) {
		pr_debug("Zero-length symbol:\n");
		symbol__fprintf(sym, stderr);
		args->ret = TEST_FAIL;
	}
	args->last_sym = sym;
	return 0;
}

static int test_dso(struct dso *dso)
{
	struct test_dso_args args = {
		.last_sym = NULL,
		.ret = TEST_OK,
	};

	/* dso__fprintf() prints all the symbols */
	if (verbose > 1)
		dso__fprintf(dso, stderr);

	dso__for_each_symbol(dso, test_dso_cb, &args);

	return args.ret;
}

static int subdivided_dso_cb(struct dso *dso, struct machine *machine __maybe_unused, void *d)
{
	struct dso *text_dso = d;

	if (dso != text_dso && strstarts(dso__short_name(dso), dso__short_name(text_dso)))
		if (test_dso(dso) != TEST_OK)
			return -1;

	return 0;
}

static int process_subdivided_dso(struct machine *machine, struct dso *dso)
{
	int ret;

	ret = machine__for_each_dso(machine, subdivided_dso_cb, dso);

	return ret < 0 ? TEST_FAIL : TEST_OK;
}

static int test_file(struct test_info *ti, char *filename)
{
	struct map *map = NULL;
	int ret, nr;
	struct dso *dso;

	pr_debug("Testing %s\n", filename);

	ret = create_map(ti, filename, &map);
	if (ret != TEST_OK)
		return ret;

	dso = map__dso(map);
	nr = dso__load(dso, map);
	if (nr < 0) {
		pr_debug("dso__load() failed!\n");
		ret = TEST_FAIL;
		goto out_put;
	}

	if (nr == 0) {
		pr_debug("DSO has no symbols!\n");
		ret = TEST_SKIP;
		goto out_put;
	}

	ret = test_dso(dso);

	/* Module dso is split into many dsos by section */
	if (ret == TEST_OK && dso__kernel(dso) != DSO_SPACE__USER)
		ret = process_subdivided_dso(ti->machine, dso);
out_put:
	map__put(map);

	return ret;
}

static int test_symbols_sorted_insert(void)
	__context_unsafe(/* single-threaded white-box test */)
{
	struct dso *dso = dso__new("/tmp/perf_test_sorted_insert");
	struct symbols *symbols;
	int ret = TEST_FAIL;

	if (!dso)
		return TEST_FAIL;

	symbols = dso__symbols(dso);

	/*
	 * Insert 100 odd-indexed symbols in ascending order via
	 * symbols__insert(), then insert 5 even-indexed symbols out of order via
	 * dso__insert_symbol() and verify they land in the secondary sorted run.
	 */
	for (unsigned int i = 0; i < 100; i++) {
		char name[32];
		u64 addr = (u64)(i * 2 + 1) * 0x100;
		struct symbol *sym;

		snprintf(name, sizeof(name), "sym_%u", i * 2 + 1);
		sym = symbol__new(addr, 0x40, STB_GLOBAL, STT_FUNC, name);
		if (!sym || symbols__insert(symbols, sym))
			goto out;
	}
	if (symbols->sorted_cnt != 100 || symbols->cnt != 100) {
		pr_debug("Expected sorted_cnt=100, cnt=100 after ordered inserts\n");
		goto out;
	}

	for (unsigned int i = 0; i < 5; i++) {
		char name[32];
		u64 addr = (u64)(i * 20) * 0x100;
		struct symbol *sym;

		snprintf(name, sizeof(name), "ins_%u", i * 20);
		sym = symbol__new(addr, 0x40, STB_GLOBAL, STT_FUNC, name);
		if (!sym || dso__insert_symbol(dso, sym))
			goto out;
		if (symbols->sorted_cnt + symbols->sorted_tail_cnt != symbols->cnt) {
			pr_debug("dso__insert_symbol did not preserve sorted runs!\n");
			goto out;
		}
	}

	/*
	 * Now append 95 remaining even-indexed symbols in descending order via
	 * symbols__insert() to exercise the unsorted append + sort-on-lookup path.
	 */
	for (unsigned int i = 99; i > 0; i--) {
		char name[32];
		u64 addr;
		struct symbol *sym;

		if ((i * 2) % 20 == 0 && (i * 2) < 100)
			continue;
		addr = (u64)(i * 2) * 0x100;
		snprintf(name, sizeof(name), "ins_%u", i * 2);
		sym = symbol__new(addr, 0x40, STB_GLOBAL, STT_FUNC, name);
		if (!sym || symbols__insert(symbols, sym))
			goto out;
	}
	if (symbols->sorted_cnt + symbols->sorted_tail_cnt >= symbols->cnt ||
	    symbols->cnt != 200) {
		pr_debug("Unexpected sorted_cnt=%u sorted_tail_cnt=%u cnt=%u before lookup\n",
			 symbols->sorted_cnt, symbols->sorted_tail_cnt, symbols->cnt);
		goto out;
	}

	for (unsigned int i = 0; i < 200; i++) {
		u64 addr = (u64)i * 0x100 + 0x10;
		struct symbol *sym = dso__find_symbol(dso, addr);

		if (!sym || sym->start != (u64)i * 0x100) {
			pr_debug("Lookup failed at idx %u (addr=%#" PRIx64 ")\n", i, addr);
			goto out;
		}
	}

	/*
	 * Insert dynamic symbols into the unmerged secondary sorted run and
	 * verify lookups match merged-array semantics in all prefix/tail
	 * overlap and equal-start cases:
	 * - [0x0, 0x40) in prefix + [0x20, 0x30) in tail: 0x24 -> inner,
	 *   0x34 -> NULL (closer tail start shadows outer prefix symbol).
	 * - [0x100, 0x140) in prefix + [0x80, 0x180) in tail: 0x150 -> NULL
	 *   (closer prefix start shadows outer tail symbol).
	 * - [0x200, 0x240) in prefix + [0x200, 0x260) in tail: 0x250 -> alias
	 *   (equal-start group spans prefix and tail).
	 */
	{
		struct symbol *inner = symbol__new(0x20, 0x10, STB_GLOBAL, STT_FUNC,
						   "inner_tail_sym");
		struct symbol *outer = symbol__new(0x80, 0x100, STB_GLOBAL, STT_FUNC,
						   "outer_tail_sym");
		struct symbol *alias = symbol__new(0x200, 0x60, STB_GLOBAL, STT_FUNC,
						   "longer_tail_alias");

		if (!inner || dso__insert_symbol(dso, inner)) {
			symbol__delete(outer);
			symbol__delete(alias);
			goto out;
		}
		if (!outer || dso__insert_symbol(dso, outer)) {
			symbol__delete(alias);
			goto out;
		}
		if (!alias || dso__insert_symbol(dso, alias))
			goto out;
		if (symbols->sorted_tail_cnt == 0 || symbols->sorted_cnt >= symbols->cnt) {
			pr_debug("Expected unmerged secondary sorted run!\n");
			goto out;
		}
		if (dso__find_symbol(dso, 0x24) != inner ||
		    dso__find_symbol(dso, 0x34) != NULL ||
		    dso__find_symbol(dso, 0x150) != NULL ||
		    dso__find_symbol(dso, 0x250) != alias) {
			pr_debug("Unmerged tail lookup mismatch!\n");
			goto out;
		}
		symbols__sort_read_lock(symbols);
		up_read(&symbols->lock);
		if (dso__find_symbol(dso, 0x24) != inner ||
		    dso__find_symbol(dso, 0x34) != NULL ||
		    dso__find_symbol(dso, 0x150) != NULL ||
		    dso__find_symbol(dso, 0x250) != alias) {
			pr_debug("Merged lookup mismatch!\n");
			goto out;
		}
	}

	ret = TEST_OK;
out:
	dso__put(dso);
	return ret;
}

static int test_symbols_equal_start_aliases(void)
{
	struct dso *dso = dso__new("/tmp/perf_test_equal_start_aliases");
	struct map *map = NULL;
	struct symbols *symbols;
	struct symbol *sized_sym, *zero_alias, *last_sized, *last_short, *found;
	int ret = TEST_FAIL;

	if (!dso)
		return TEST_FAIL;

	map = map__new2(0, dso);
	if (!map)
		goto out;

	symbols = dso__symbols(dso);
	sized_sym = symbol__new(0x1000, 0x40, STB_GLOBAL, STT_FUNC, "sized_sym");
	zero_alias = symbol__new(0x1000, 0, STB_GLOBAL, STT_FUNC, "zero_alias");
	last_sized = symbol__new(0x2000, 0x80, STB_GLOBAL, STT_FUNC, "last_sized");
	if (!sized_sym || !zero_alias || !last_sized) {
		symbol__delete(sized_sym);
		symbol__delete(zero_alias);
		symbol__delete(last_sized);
		goto out;
	}

	if (symbols__insert(symbols, sized_sym)) {
		symbol__delete(zero_alias);
		symbol__delete(last_sized);
		goto out;
	}
	if (symbols__insert(symbols, zero_alias)) {
		symbol__delete(last_sized);
		goto out;
	}
	if (symbols__insert(symbols, last_sized))
		goto out;

	/*
	 * With 3 entries [0x1000..0x1040, 0x1000..0x1000, 0x2000..0x2080], a
	 * lookup at 0x1020 must rewind past the trailing zero-length alias at
	 * 0x1000 and find sized_sym.
	 */
	found = dso__find_symbol(dso, 0x1020);
	if (found != sized_sym) {
		pr_debug("Expected sized_sym at 0x1020, got %s\n",
			 found ? found->name : "NULL");
		goto out;
	}

	/*
	 * symbols__fixup_end() must not inflate zero_alias to 0x2000 when
	 * sized_sym already provides a non-zero size at 0x1000.
	 */
	symbols__fixup_end(symbols, /*is_kallsyms=*/false);
	if (zero_alias->end != 0x1000) {
		pr_debug("zero_alias inflated to %#" PRIx64 "\n", zero_alias->end);
		goto out;
	}
	symbols__fixup_duplicate(symbols);
	found = dso__find_symbol(dso, 0x1020);
	if (found != sized_sym || found->end != 0x1040) {
		pr_debug("After dedup expected sized_sym [0x1000, 0x1040), got %s\n",
			 found ? found->name : "NULL");
		goto out;
	}

	/*
	 * Append a shorter alias at the final start address 0x2000 (as when
	 * symbol_conf.allow_aliases is set) and verify map__fixup_end() uses
	 * the maximum end across the equal-start group.
	 */
	last_short = symbol__new(0x2000, 0x10, STB_WEAK, STT_FUNC, "last_short");
	if (!last_short || symbols__insert(symbols, last_short))
		goto out;

	map__fixup_end(map);
	if (map__end(map) != 0x2080) {
		pr_debug("Expected map end 0x2080, got %#" PRIx64 "\n", map__end(map));
		goto out;
	}

	ret = TEST_OK;
out:
	map__put(map);
	dso__put(dso);
	return ret;
}

static int test__symbols(struct test_suite *test __maybe_unused, int subtest __maybe_unused)
{
	char filename[PATH_MAX];
	struct test_info ti;
	int ret;

	ret = test_symbols_sorted_insert();
	if (ret != TEST_OK)
		return ret;

	ret = test_symbols_equal_start_aliases();
	if (ret != TEST_OK)
		return ret;

	ret = init_test_info(&ti);
	if (ret != TEST_OK)
		return ret;

	get_test_dso_filename(filename, sizeof(filename));

	ret = test_file(&ti, filename);

	exit_test_info(&ti);

	return ret;
}

struct kallsyms_sym {
	u64 start;
	u8 binding;
	const char *name;
};

/*
 * kallsyms from an x86 host where nf_tables was loaded in the page right
 * after the last symbol of dca, plus a kernel symbol followed closely by a
 * module, weak/global alias pairs at the same address in both orderings, and a
 * module far away from the others.
 */
static const struct kallsyms_sym kallsyms_syms[] = {
	{ 0xffffffff81000000, STB_GLOBAL, "_stext" },
	{ 0xffffffff81000500, STB_WEAK, "weak_alias_symbol" },
	{ 0xffffffff81000500, STB_GLOBAL, "global_target_symbol" },
	{ 0xffffffff81000800, STB_GLOBAL, "global_first_symbol" },
	{ 0xffffffff81000800, STB_WEAK, "weak_second_symbol" },
	{ 0xffffffff81000ff0, STB_GLOBAL, "last_kernel_symbol" },
	{ 0xffffffff81001000, STB_GLOBAL, "near_module_symbol\t[near]" },
	{ 0xffffffffc0c4aa40, STB_GLOBAL, "dca_exit\t[dca]" },
	{ 0xffffffffc0c4aa50, STB_GLOBAL, "dca_sysfs_exit\t[dca]" },
	{ 0xffffffffc0c4b000, STB_GLOBAL, "__nft_trace_packet\t[nf_tables]" },
	{ 0xffffffffc0c4b0b0, STB_GLOBAL, "nft_do_chain\t[nf_tables]" },
	{ 0xffffffffc0c4b4e0, STB_GLOBAL, "nf_tables_core_module_exit\t[nf_tables]" },
	{ 0xffffffffc2000000, STB_GLOBAL, "far_module_symbol\t[far]" },
};

static int check_symbol(struct dso *dso, u64 addr, const char *name, u64 end)
{
	struct symbol *sym = dso__find_symbol_nocache(dso, addr);

	if (!sym || strcmp(sym->name, name)) {
		pr_debug("%#" PRIx64 ": expected %s, got %s\n", addr, name,
			 sym ? sym->name : "no symbol");
		return TEST_FAIL;
	}
	if (sym->end != end) {
		pr_debug("%s: expected end %#" PRIx64 ", got %#" PRIx64 "\n",
			 name, end, sym->end);
		return TEST_FAIL;
	}
	return TEST_OK;
}

static int test__kallsyms_fixup_end(struct test_suite *test __maybe_unused,
				    int subtest __maybe_unused)
{
	struct dso *dso = dso__new("[kernel.kallsyms]");
	int ret = TEST_FAIL;

	if (!dso)
		return TEST_FAIL;

	for (unsigned int i = 0; i < ARRAY_SIZE(kallsyms_syms); i++) {
		struct symbol *sym = symbol__new(kallsyms_syms[i].start, 0,
						 kallsyms_syms[i].binding, STT_FUNC,
						 kallsyms_syms[i].name);

		if (!sym)
			goto out;
		symbols__insert(dso__symbols(dso), sym);
	}

	symbols__fixup_end(dso__symbols(dso), true);
	symbols__fixup_duplicate(dso__symbols(dso));

	ret = TEST_OK;
	/* Same-address weak/global alias pairs resolve to the global symbol in both orders. */
	if (check_symbol(dso, 0xffffffff81000510, "global_target_symbol",
			 0xffffffff81000800))
		ret = TEST_FAIL;
	if (check_symbol(dso, 0xffffffff81000810, "global_first_symbol",
			 0xffffffff81000ff0))
		ret = TEST_FAIL;
	/* The next symbol is too close for the end of the page. */
	if (check_symbol(dso, 0xffffffff81000ff8, "last_kernel_symbol",
			 0xffffffff81001000))
		ret = TEST_FAIL;
	if (check_symbol(dso, 0xffffffffc0c4aa58, "dca_sysfs_exit\t[dca]",
			 0xffffffffc0c4b000))
		ret = TEST_FAIL;
	if (check_symbol(dso, 0xffffffffc0c4b280, "nft_do_chain\t[nf_tables]",
			 0xffffffffc0c4b4e0))
		ret = TEST_FAIL;

	/* Far from the next module, the end of the page is still used. */
	if (check_symbol(dso, 0xffffffffc0c4b4f0,
			 "nf_tables_core_module_exit\t[nf_tables]",
			 0xffffffffc0c4d000))
		ret = TEST_FAIL;
	if (check_symbol(dso, 0xffffffff81001008, "near_module_symbol\t[near]",
			 0xffffffff81002000))
		ret = TEST_FAIL;
out:
	dso__put(dso);
	return ret;
}

#ifdef HAVE_LIBELF_SUPPORT
static int write_test_elf(int fd)
{
	static const char shstrtab[] = "\0.shstrtab\0.text\0.strtab\0.symtab\0.dynsym";
	static const char strtab[] = "\0zfun\0efun\0after_fun";
	struct {
		Elf64_Ehdr ehdr;
		Elf64_Shdr shdrs[6];
		char shstr[sizeof(shstrtab)];
		char str[sizeof(strtab)];
		Elf64_Sym symtab[3];
		Elf64_Sym dynsym[2];
		u8 text[0x60];
	} img;

	memset(&img, 0, sizeof(img));
	memcpy(img.ehdr.e_ident, ELFMAG, SELFMAG);
	img.ehdr.e_ident[EI_CLASS] = ELFCLASS64;
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
	img.ehdr.e_ident[EI_DATA] = ELFDATA2MSB;
#else
	img.ehdr.e_ident[EI_DATA] = ELFDATA2LSB;
#endif
	img.ehdr.e_ident[EI_VERSION] = EV_CURRENT;
	img.ehdr.e_type = ET_DYN;
	img.ehdr.e_machine = EM_X86_64;
	img.ehdr.e_version = EV_CURRENT;
	img.ehdr.e_shoff = offsetof(typeof(img), shdrs);
	img.ehdr.e_ehsize = sizeof(Elf64_Ehdr);
	img.ehdr.e_shentsize = sizeof(Elf64_Shdr);
	img.ehdr.e_shnum = ARRAY_SIZE(img.shdrs);
	img.ehdr.e_shstrndx = 1;

	memcpy(img.shstr, shstrtab, sizeof(shstrtab));
	memcpy(img.str, strtab, sizeof(strtab));

	/* Section 1: .shstrtab */
	img.shdrs[1].sh_name = 1;
	img.shdrs[1].sh_type = SHT_STRTAB;
	img.shdrs[1].sh_offset = offsetof(typeof(img), shstr);
	img.shdrs[1].sh_size = sizeof(shstrtab);

	/* Section 2: .text */
	img.shdrs[2].sh_name = 11;
	img.shdrs[2].sh_type = SHT_PROGBITS;
	img.shdrs[2].sh_flags = SHF_ALLOC | SHF_EXECINSTR;
	img.shdrs[2].sh_addr = 0x1000;
	img.shdrs[2].sh_offset = offsetof(typeof(img), text);
	img.shdrs[2].sh_size = sizeof(img.text);

	/* Section 3: .strtab */
	img.shdrs[3].sh_name = 17;
	img.shdrs[3].sh_type = SHT_STRTAB;
	img.shdrs[3].sh_flags = SHF_ALLOC;
	img.shdrs[3].sh_offset = offsetof(typeof(img), str);
	img.shdrs[3].sh_size = sizeof(strtab);

	/*
	 * Section 4: .symtab with zero-size zfun at 0x1010 and after_fun at
	 * 0x1040, but without efun (simulating objcopy --strip-symbol=efun or
	 * .gnu_debugdata minidebuginfo where exported symbols live only in
	 * .dynsym).
	 */
	img.shdrs[4].sh_name = 25;
	img.shdrs[4].sh_type = SHT_SYMTAB;
	img.shdrs[4].sh_offset = offsetof(typeof(img), symtab);
	img.shdrs[4].sh_size = sizeof(img.symtab);
	img.shdrs[4].sh_link = 3;
	img.shdrs[4].sh_info = 2;
	img.shdrs[4].sh_entsize = sizeof(Elf64_Sym);

	img.symtab[1].st_name = 1; /* zfun */
	img.symtab[1].st_info = ELF64_ST_INFO(STB_LOCAL, STT_FUNC);
	img.symtab[1].st_shndx = 2;
	img.symtab[1].st_value = 0x1010;
	img.symtab[1].st_size = 0;

	img.symtab[2].st_name = 11; /* after_fun */
	img.symtab[2].st_info = ELF64_ST_INFO(STB_GLOBAL, STT_FUNC);
	img.symtab[2].st_shndx = 2;
	img.symtab[2].st_value = 0x1040;
	img.symtab[2].st_size = 0x10;

	/* Section 5: .dynsym with efun at 0x1020..0x1030 */
	img.shdrs[5].sh_name = 33;
	img.shdrs[5].sh_type = SHT_DYNSYM;
	img.shdrs[5].sh_flags = SHF_ALLOC;
	img.shdrs[5].sh_offset = offsetof(typeof(img), dynsym);
	img.shdrs[5].sh_size = sizeof(img.dynsym);
	img.shdrs[5].sh_link = 3;
	img.shdrs[5].sh_info = 1;
	img.shdrs[5].sh_entsize = sizeof(Elf64_Sym);

	img.dynsym[1].st_name = 6; /* efun */
	img.dynsym[1].st_info = ELF64_ST_INFO(STB_GLOBAL, STT_FUNC);
	img.dynsym[1].st_shndx = 2;
	img.dynsym[1].st_value = 0x1020;
	img.dynsym[1].st_size = 0x10;

	return write(fd, &img, sizeof(img)) == (ssize_t)sizeof(img) ? 0 : -1;
}

static int test__elf_symtab_dynsym_fixup_end(struct test_suite *test __maybe_unused,
					     int subtest __maybe_unused)
{
	char tmpfile[] = "/tmp/perf-test-symtab-dynsym-XXXXXX";
	struct test_info ti;
	struct map *map = NULL;
	struct dso *dso;
	u64 text_offs;
	int fd, ret;

	fd = mkstemp(tmpfile);
	if (fd < 0)
		return TEST_FAIL;

	if (write_test_elf(fd)) {
		close(fd);
		unlink(tmpfile);
		return TEST_FAIL;
	}
	close(fd);

	ret = init_test_info(&ti);
	if (ret != TEST_OK) {
		unlink(tmpfile);
		return ret;
	}

	ret = create_map(&ti, tmpfile, &map);
	if (ret != TEST_OK)
		goto out_exit;

	dso = map__dso(map);
	if (dso__load(dso, map) <= 0) {
		ret = TEST_FAIL;
		goto out_put;
	}

	/* Verify no overlapping or zero-length symbols exist. */
	ret = test_dso(dso);
	text_offs = 0x1000 - dso__text_offset(dso);
	if (check_symbol(dso, text_offs + 0x14, "zfun", text_offs + 0x20))
		ret = TEST_FAIL;
	if (check_symbol(dso, text_offs + 0x24, "efun", text_offs + 0x30))
		ret = TEST_FAIL;
	if (check_symbol(dso, text_offs + 0x44, "after_fun", text_offs + 0x50))
		ret = TEST_FAIL;

out_put:
	map__put(map);
out_exit:
	exit_test_info(&ti);
	unlink(tmpfile);
	return ret;
}
#else
static int test__elf_symtab_dynsym_fixup_end(struct test_suite *test __maybe_unused,
					     int subtest __maybe_unused)
{
	return TEST_SKIP;
}
#endif

static struct test_case tests__symbols[] = {
	TEST_CASE("Symbols", symbols),
	TEST_CASE("Kallsyms symbol ends", kallsyms_fixup_end),
	TEST_CASE("ELF zero-size symbol end across .symtab and .dynsym",
		  elf_symtab_dynsym_fixup_end),
	{ .name = NULL, }
};

struct test_suite suite__symbols = {
	.desc = "Symbols",
	.test_cases = tests__symbols,
};
