// SPDX-License-Identifier: GPL-2.0
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <sys/ioctl.h>
#include <linux/userfaultfd.h>
#include <linux/fs.h>
#include <sys/syscall.h>
#include <unistd.h>
#include "kselftest.h"
#include "vm_util.h"

#define PMD_SIZE_FILE_PATH "/sys/kernel/mm/transparent_hugepage/hpage_pmd_size"
#define SMAP_FILE_PATH "/proc/self/smaps"
#define STATUS_FILE_PATH "/proc/self/status"
#define MAX_LINE_LENGTH 500
#define PAGEMAP_PATH "/proc/self/pagemap"
#define KPAGEFLAGS_PATH "/proc/kpageflags"
#define MAX_NR_ORDERS 20

unsigned int __page_size;
unsigned int __page_shift;
uint64_t __pmd_psize = -1ull;
uint64_t __pmd_pshift = -1ull;

uint64_t pagemap_get_entry(int fd, char *start)
{
	const unsigned long pfn = (unsigned long)start / getpagesize();
	uint64_t entry;
	int ret;

	ret = pread(fd, &entry, sizeof(entry), pfn * sizeof(entry));
	if (ret != sizeof(entry))
		ksft_exit_fail_msg("reading pagemap failed\n");
	return entry;
}

static int __pagemap_scan_get_categories(int fd, char *start, struct page_region *r)
{
	struct pm_scan_arg arg;

	arg.start = (uintptr_t)start;
	arg.end = (uintptr_t)(start + psize());
	arg.vec = (uintptr_t)r;
	arg.vec_len = 1;
	arg.flags = 0;
	arg.size = sizeof(struct pm_scan_arg);
	arg.max_pages = 0;
	arg.category_inverted = 0;
	arg.category_mask = 0;
	arg.category_anyof_mask = PAGE_IS_WPALLOWED | PAGE_IS_WRITTEN | PAGE_IS_FILE |
				  PAGE_IS_PRESENT | PAGE_IS_SWAPPED | PAGE_IS_PFNZERO |
				  PAGE_IS_HUGE | PAGE_IS_SOFT_DIRTY;
	arg.return_mask = arg.category_anyof_mask;

	return ioctl(fd, PAGEMAP_SCAN, &arg);
}

static uint64_t pagemap_scan_get_categories(int fd, char *start)
{
	struct page_region r;
	int ret;

	ret = __pagemap_scan_get_categories(fd, start, &r);
	if (ret < 0)
		ksft_exit_fail_msg("PAGEMAP_SCAN failed: %s\n", strerror(errno));
	if (ret == 0)
		return 0;
	return r.categories;
}

/* `start` is any valid address. */
static bool pagemap_scan_supported(int fd, char *start)
{
	static int supported = -1;
	int ret;

	if (supported != -1)
		return supported;

	/* Provide an invalid address in order to trigger EFAULT. */
	ret = __pagemap_scan_get_categories(fd, start, (struct page_region *) ~0UL);
	if (ret == 0)
		ksft_exit_fail_msg("PAGEMAP_SCAN succeeded unexpectedly\n");

	supported = errno == EFAULT;

	return supported;
}

static bool page_entry_is(int fd, char *start, char *desc,
			  uint64_t pagemap_flags, uint64_t pagescan_flags)
{
	bool m = pagemap_get_entry(fd, start) & pagemap_flags;

	if (pagemap_scan_supported(fd, start)) {
		bool s = pagemap_scan_get_categories(fd, start) & pagescan_flags;

		if (m == s)
			return m;

		ksft_exit_fail_msg(
			"read and ioctl return unmatched results for %s: %d %d", desc, m, s);
	}
	return m;
}

bool pagemap_is_softdirty(int fd, char *start)
{
	return page_entry_is(fd, start, "soft-dirty",
				PM_SOFT_DIRTY, PAGE_IS_SOFT_DIRTY);
}

bool pagemap_is_swapped(int fd, char *start)
{
	return page_entry_is(fd, start, "swap", PM_SWAP, PAGE_IS_SWAPPED);
}

bool pagemap_is_populated(int fd, char *start)
{
	return page_entry_is(fd, start, "populated",
				PM_PRESENT | PM_SWAP,
				PAGE_IS_PRESENT | PAGE_IS_SWAPPED);
}

bool pagemap_is_huge_zero(int fd, char *start)
{
	const uint64_t expected = PAGE_IS_PRESENT | PAGE_IS_PFNZERO | PAGE_IS_HUGE;
	uint64_t categories;

	if (!pagemap_scan_supported(fd, start))
		return false;

	categories = pagemap_scan_get_categories(fd, start);
	return (categories & expected) == expected;
}

unsigned long pagemap_get_pfn(int fd, char *start)
{
	uint64_t entry = pagemap_get_entry(fd, start);

	/* If present (63th bit), PFN is at bit 0 -- 54. */
	if (entry & PM_PRESENT)
		return entry & 0x007fffffffffffffull;
	return -1ul;
}

void clear_softdirty(void)
{
	int ret;
	const char *ctrl = "4";
	int fd = open("/proc/self/clear_refs", O_WRONLY);

	if (fd < 0)
		ksft_exit_fail_msg("opening clear_refs failed\n");
	ret = write(fd, ctrl, strlen(ctrl));
	close(fd);
	if (ret != (signed int)strlen(ctrl))
		ksft_exit_fail_msg("writing clear_refs failed\n");
}

bool check_for_pattern(FILE *fp, const char *pattern, char *buf, size_t len)
{
	while (fgets(buf, len, fp)) {
		if (!strncmp(buf, pattern, strlen(pattern)))
			return true;
	}
	return false;
}

uint64_t pmd_psize(void)
{
	int fd;
	char buf[20];
	ssize_t num_read;

	if (__pmd_psize != -1ull)
		return __pmd_psize;

	fd = open(PMD_SIZE_FILE_PATH, O_RDONLY);
	if (fd == -1) {
		__pmd_psize = 0;
		return 0;
	}

	num_read = read(fd, buf, 19);
	if (num_read < 1) {
		__pmd_psize = 0;
		close(fd);
		return 0;
	}
	buf[num_read] = '\0';
	close(fd);

	__pmd_psize = strtoul(buf, NULL, 10);

	return __pmd_psize;
}

uint64_t pmd_pshift(void)
{
	if (__pmd_pshift != -1ull)
		return __pmd_pshift;

	if (__pmd_psize == -1ull)
		__pmd_psize = pmd_psize();

	__pmd_pshift = size_to_shift(__pmd_psize);

	return __pmd_pshift;
}

unsigned long rss_anon(void)
{
	unsigned long rss_anon = 0;
	FILE *fp;
	char buffer[MAX_LINE_LENGTH];

	fp = fopen(STATUS_FILE_PATH, "r");
	if (!fp)
		ksft_exit_fail_msg("%s: Failed to open file %s\n", __func__, STATUS_FILE_PATH);

	if (!check_for_pattern(fp, "RssAnon:", buffer, sizeof(buffer)))
		goto err_out;

	if (sscanf(buffer, "RssAnon:%10lu kB", &rss_anon) != 1)
		ksft_exit_fail_msg("Reading status error\n");

err_out:
	fclose(fp);
	return rss_anon;
}

static int vaddr_pageflags_get(char *vaddr, int pagemap_fd, int kpageflags_fd,
		uint64_t *flags)
{
	unsigned long pfn;

	pfn = pagemap_get_pfn(pagemap_fd, vaddr);

	/* non-present PFN */
	if (pfn == -1UL)
		return 1;

	if (pageflags_get(pfn, kpageflags_fd, flags))
		return -1;

	return 0;
}

/*
 * gather_folio_orders - scan through [vaddr_start, len) and record
 * folio orders
 *
 * @vaddr_start: start vaddr
 * @len: range length
 * @pagemap_fd: file descriptor to /proc/<pid>/pagemap
 * @kpageflags_fd: file descriptor to /proc/kpageflags
 * @orders: output folio order array
 * @nr_orders: folio order array size
 *
 * gather_folio_orders() scan through [vaddr_start, len) and check
 * all folios within the range and record their orders. All order-0 pages will
 * be recorded. Non-present vaddr is skipped.
 *
 * Return: 0 - no error, -1 - unhandled cases
 */
int gather_folio_orders(char *vaddr_start, size_t len,
		int pagemap_fd, int kpageflags_fd, int orders[], int nr_orders)
{
	uint64_t page_flags = 0;
	int cur_order = -1;
	char *vaddr;

	if (pagemap_fd == -1 || kpageflags_fd == -1)
		return -1;
	if (!orders)
		return -1;
	if (nr_orders <= 0)
		return -1;

	for (vaddr = vaddr_start; vaddr < vaddr_start + len;) {
		char *next_folio_vaddr;
		int status;

		status = vaddr_pageflags_get(vaddr, pagemap_fd, kpageflags_fd,
				&page_flags);
		if (status < 0)
			return -1;

		/* skip non present vaddr */
		if (status == 1) {
			vaddr += psize();
			continue;
		}

		/* all order-0 pages with possible false postive (non folio) */
		if (!(page_flags & (KPF_COMPOUND_HEAD | KPF_COMPOUND_TAIL))) {
			orders[0]++;
			vaddr += psize();
			continue;
		}

		/* skip non thp compound pages */
		if (!(page_flags & KPF_THP)) {
			vaddr += psize();
			continue;
		}

		/* vpn points to part of a THP at this point */
		if (page_flags & KPF_COMPOUND_HEAD)
			cur_order = 1;
		else {
			vaddr += psize();
			continue;
		}

		next_folio_vaddr = vaddr + (1UL << (cur_order + pshift()));

		if (next_folio_vaddr >= vaddr_start + len)
			break;

		while ((status = vaddr_pageflags_get(next_folio_vaddr,
						     pagemap_fd, kpageflags_fd,
						     &page_flags)) >= 0) {
			/*
			 * non present vaddr, next compound head page, or
			 * order-0 page
			 */
			if (status == 1 ||
			    (page_flags & KPF_COMPOUND_HEAD) ||
			    !(page_flags & (KPF_COMPOUND_HEAD | KPF_COMPOUND_TAIL))) {
				if (cur_order < nr_orders) {
					orders[cur_order]++;
					cur_order = -1;
					vaddr = next_folio_vaddr;
				}
				break;
			}

			cur_order++;
			next_folio_vaddr = vaddr + (1UL << (cur_order + pshift()));
		}

		if (status < 0)
			return status;
	}
	if (cur_order > 0 && cur_order < nr_orders)
		orders[cur_order]++;
	return 0;
}

char *__get_smap_entry(void *addr, const char *pattern, char *buf, size_t len)
{
	int ret;
	FILE *fp;
	char *entry = NULL;
	char addr_pattern[MAX_LINE_LENGTH];

	ret = snprintf(addr_pattern, MAX_LINE_LENGTH, "%08lx-",
		       (unsigned long) addr);
	if (ret >= MAX_LINE_LENGTH)
		ksft_exit_fail_msg("%s: Pattern is too long\n", __func__);

	fp = fopen(SMAP_FILE_PATH, "r");
	if (!fp)
		ksft_exit_fail_msg("%s: Failed to open file %s\n", __func__, SMAP_FILE_PATH);

	if (!check_for_pattern(fp, addr_pattern, buf, len))
		goto err_out;

	/* Fetch the pattern in the same block */
	if (!check_for_pattern(fp, pattern, buf, len))
		goto err_out;

	/* Trim trailing newline */
	entry = strchr(buf, '\n');
	if (entry)
		*entry = '\0';

	entry = buf + strlen(pattern);

err_out:
	fclose(fp);
	return entry;
}

bool smaps_has_anon_huge_pages(void *addr)
{
	char buf[MAX_LINE_LENGTH];
	unsigned long anon_huge_kb;
	char *entry, *end;

	entry = __get_smap_entry(addr, "AnonHugePages:", buf, sizeof(buf));
	if (!entry)
		ksft_exit_fail_msg("could not find AnonHugePages\n");

	anon_huge_kb = strtoul(entry, &end, 10);
	if (end == entry)
		ksft_exit_fail_msg("could not parse AnonHugePages\n");

	return anon_huge_kb != 0;
}

static bool check_large_folios(void *addr, size_t len, int nr_hpages,
		uint64_t hpage_size)
{
	int order = 0, pagesize = getpagesize();
	unsigned int nr_pages = hpage_size / pagesize;
	int orders[MAX_NR_ORDERS], status;
	int pagemap_fd, kpageflags_fd;
	bool ret = false;

	if (!nr_pages)
		ksft_exit_fail_msg("invalid hugepage size\n");

	order = 31 - __builtin_clz(nr_pages);
	if (!order || order >= MAX_NR_ORDERS)
		ksft_exit_fail_msg("invalid order\n");

	memset(orders, 0, sizeof(int) * MAX_NR_ORDERS);
	pagemap_fd = open(PAGEMAP_PATH, O_RDONLY);
	if (pagemap_fd == -1)
		ksft_exit_fail_msg("read pagemap fail\n");

	kpageflags_fd = open(KPAGEFLAGS_PATH, O_RDONLY);
	if (kpageflags_fd == -1) {
		close(pagemap_fd);
		ksft_exit_fail_msg("read kpageflags fail\n");
	}

	status = gather_folio_orders(addr, len, pagemap_fd,
			kpageflags_fd, orders, MAX_NR_ORDERS);
	if (status)
		goto out;

	if (orders[order] == nr_hpages)
		ret = true;

out:
	close(pagemap_fd);
	close(kpageflags_fd);
	return ret;
}

enum check_type {
	CHECK_TYPE_ANON,
	CHECK_TYPE_FILE,
};

static bool __check_type(void *addr, size_t len, uint64_t page_size,
		enum check_type type)
{
	bool ret = false;
	int pagemap_fd;
	char *start = addr;
	char *end = start + len;
	uint64_t categories;

	pagemap_fd = open(PAGEMAP_PATH, O_RDONLY);
	if (pagemap_fd < 0)
		ksft_exit_fail_perror("open pagemap");

	for (; start < end; start += page_size) {
		categories = pagemap_scan_get_categories(pagemap_fd, start);
		if ((categories & PAGE_IS_PRESENT) != PAGE_IS_PRESENT)
			continue;

		if ((type == CHECK_TYPE_FILE) != !!(categories & PAGE_IS_FILE))
			goto out;
	}

	ret = true;

out:
	close(pagemap_fd);
	return ret;
}

static bool __check_huge(void *addr, size_t len, int nr_hpages,
		uint64_t hpage_size)
{
	bool ret = false;
	int pagemap_fd;
	int nr_pmd_mappings = 0;
	uint64_t pmd_pagesize;
	uint64_t categories;
	char *start = addr;
	char *end = start + len;

	pmd_pagesize = pmd_psize();
	if (!pmd_pagesize)
		ksft_exit_fail_msg("reading PMD pagesize failed\n");

	pagemap_fd = open(PAGEMAP_PATH, O_RDONLY);
	if (pagemap_fd < 0)
		ksft_exit_fail_perror("open pagemap");

	if (hpage_size != pmd_pagesize) {
		ret = check_large_folios(addr, len, nr_hpages, hpage_size);
		goto out;
	}

	for (; start < end; start += hpage_size) {
		categories = pagemap_scan_get_categories(pagemap_fd, start);
		if (categories & PAGE_IS_HUGE)
			nr_pmd_mappings++;
	}

	if (nr_pmd_mappings != nr_hpages)
		goto out;

	ret = true;

out:
	close(pagemap_fd);
	return ret;
}

bool check_huge_anon(void *addr, size_t len, int nr_hpages, uint64_t hpage_size)
{
	const uint64_t scan_mapping_size = (nr_hpages > 0) ? hpage_size : psize();

	if (!__check_huge(addr, len, nr_hpages, hpage_size))
		return false;

	return __check_type(addr, len, scan_mapping_size, CHECK_TYPE_ANON);
}

bool check_huge_file(void *addr, size_t len, int nr_hpages, uint64_t hpage_size)
{
	const uint64_t scan_mapping_size = (nr_hpages > 0) ? hpage_size : psize();

	if (!__check_huge(addr, len, nr_hpages, hpage_size))
		return false;

	return __check_type(addr, len, scan_mapping_size, CHECK_TYPE_FILE);
}

int64_t allocate_transhuge(void *ptr, int pagemap_fd)
{
	uint64_t ent[2];
	const uint64_t hpage_size = pmd_psize();
	const uint64_t hpage_shift = pmd_pshift();

	if (!hpage_size || !hpage_shift)
		return -1;

	/* drop pmd */
	if (mmap(ptr, hpage_size, PROT_READ | PROT_WRITE,
		 MAP_FIXED | MAP_ANONYMOUS |
		 MAP_NORESERVE | MAP_PRIVATE, -1, 0) != ptr)
		ksft_exit_fail_msg("mmap transhuge\n");

	if (madvise(ptr, hpage_size, MADV_HUGEPAGE))
		ksft_exit_fail_msg("MADV_HUGEPAGE\n");

	/* allocate transparent huge page */
	*(volatile void **)ptr = ptr;

	if (pread(pagemap_fd, ent, sizeof(ent),
		  (uintptr_t)ptr >> (pshift() - 3)) != sizeof(ent))
		ksft_exit_fail_msg("read pagemap\n");

	if (PAGEMAP_PRESENT(ent[0]) && PAGEMAP_PRESENT(ent[1]) &&
	    PAGEMAP_PFN(ent[0]) + 1 == PAGEMAP_PFN(ent[1]) &&
	    !(PAGEMAP_PFN(ent[0]) & ((1 << (hpage_shift - pshift())) - 1)))
		return PAGEMAP_PFN(ent[0]);

	return -1;
}

int pageflags_get(unsigned long pfn, int kpageflags_fd, uint64_t *flags)
{
	size_t count;

	count = pread(kpageflags_fd, flags, sizeof(*flags),
		      pfn * sizeof(*flags));

	if (count != sizeof(*flags))
		return -1;

	return 0;
}

bool is_backed_by_folio(char *vaddr, int order, int pagemap_fd,
			int kpageflags_fd)
{
	const uint64_t folio_head_flags = KPF_THP | KPF_COMPOUND_HEAD;
	const uint64_t folio_tail_flags = KPF_THP | KPF_COMPOUND_TAIL;
	const unsigned long nr_pages = 1UL << order;
	unsigned long pfn_head;
	uint64_t pfn_flags;
	unsigned long pfn;
	unsigned long i;

	pfn = pagemap_get_pfn(pagemap_fd, vaddr);

	/* non present page */
	if (pfn == -1UL)
		return false;

	if (pageflags_get(pfn, kpageflags_fd, &pfn_flags))
		goto fail;

	/* check for order-0 pages */
	if (!order) {
		if (pfn_flags & (folio_head_flags | folio_tail_flags))
			return false;
		return true;
	}

	/* non THP folio */
	if (!(pfn_flags & KPF_THP))
		return false;

	pfn_head = pfn & ~(nr_pages - 1);

	if (pageflags_get(pfn_head, kpageflags_fd, &pfn_flags))
		goto fail;

	/* head PFN has no compound_head flag set */
	if ((pfn_flags & folio_head_flags) != folio_head_flags)
		return false;

	/* check all tail PFN flags */
	for (i = 1; i < nr_pages; i++) {
		if (pageflags_get(pfn_head + i, kpageflags_fd, &pfn_flags))
			goto fail;
		if ((pfn_flags & folio_tail_flags) != folio_tail_flags)
			return false;
	}

	/*
	 * check the PFN after this folio, but if its flags cannot be obtained,
	 * assume this folio has the expected order
	 */
	if (pageflags_get(pfn_head + nr_pages, kpageflags_fd, &pfn_flags))
		return true;

	/* If we find another tail page, then the folio is larger. */
	return (pfn_flags & folio_tail_flags) != folio_tail_flags;
fail:
	ksft_exit_fail_msg("Failed to get folio info\n");
}

/**
 * is_range_backed_by_order() - check that a range is backed by @order folios
 * @start: start of the range, a multiple of the folio size
 * @len: length of the range in bytes, a multiple of the folio size
 * @order: the folio order to check for
 * @pagemap_fd: open /proc/<pid>/pagemap of the range's owner
 * @kpageflags_fd: open /proc/kpageflags
 *
 * Every folio-sized, folio-aligned part of the range must map one folio of
 * @order, head to tail, with the head at the start of the part.  A part
 * backed by several smaller folios fails, and so does a folio mapped off
 * its natural alignment.
 *
 * Returns: true if the whole range is backed that way, false otherwise.
 */
bool is_range_backed_by_order(char *start, size_t len, int order,
			      int pagemap_fd, int kpageflags_fd)
{
	const unsigned long nr_pages = 1UL << order;
	const size_t folio_size = nr_pages * psize();
	char *vaddr;

	if ((uintptr_t)start % folio_size || len % folio_size)
		return false;

	for (vaddr = start; vaddr < start + len; vaddr += folio_size) {
		const unsigned long pfn = pagemap_get_pfn(pagemap_fd, vaddr);
		unsigned long i;

		/* Not present, or a tail page */
		if (pfn == -1UL || pfn % nr_pages)
			return false;

		for (i = 1; i < nr_pages; i++) {
			char *page = vaddr + i * psize();

			if (pagemap_get_pfn(pagemap_fd, page) != pfn + i)
				return false;
		}

		if (!is_backed_by_folio(vaddr, order, pagemap_fd, kpageflags_fd))
			return false;
	}

	return true;
}

#define TRACEFS_ROOT "/sys/kernel/tracing"

/*
 * Returns -1 without tracefs or the subsystem.  The events are system-wide:
 * whoever switches them on has to switch them off again, on every exit path.
 */
int tracing_events_open(const char *subsys)
{
	char path[256];

	snprintf(path, sizeof(path), TRACEFS_ROOT "/events/%s/enable",
		 subsys);
	return open(path, O_WRONLY);
}

int tracing_events_enable(int fd, bool enable)
{
	if (pwrite(fd, enable ? "1" : "0", 1, 0) != 1)
		return -1;
	return 0;
}

/* Drop what the trace buffer holds so far */
int tracing_clear_trace(void)
{
	int fd = open(TRACEFS_ROOT "/trace", O_WRONLY | O_TRUNC);

	if (fd < 0)
		return -1;
	close(fd);
	return 0;
}

FILE *tracing_open_trace(void)
{
	return fopen(TRACEFS_ROOT "/trace", "r");
}

/* If `ioctls' non-NULL, the allowed ioctls will be returned into the var */
int uffd_register_with_ioctls(int uffd, void *addr, uint64_t len,
			      bool miss, bool wp, bool minor, uint64_t *ioctls)
{
	struct uffdio_register uffdio_register = { 0 };
	uint64_t mode = 0;
	int ret = 0;

	if (miss)
		mode |= UFFDIO_REGISTER_MODE_MISSING;
	if (wp)
		mode |= UFFDIO_REGISTER_MODE_WP;
	if (minor)
		mode |= UFFDIO_REGISTER_MODE_MINOR;

	uffdio_register.range.start = (unsigned long)addr;
	uffdio_register.range.len = len;
	uffdio_register.mode = mode;

	if (ioctl(uffd, UFFDIO_REGISTER, &uffdio_register) == -1)
		ret = -errno;
	else if (ioctls)
		*ioctls = uffdio_register.ioctls;

	return ret;
}

int uffd_register(int uffd, void *addr, uint64_t len,
		  bool miss, bool wp, bool minor)
{
	return uffd_register_with_ioctls(uffd, addr, len,
					 miss, wp, minor, NULL);
}

int uffd_unregister(int uffd, void *addr, uint64_t len)
{
	struct uffdio_range range = { .start = (uintptr_t)addr, .len = len };
	int ret = 0;

	if (ioctl(uffd, UFFDIO_UNREGISTER, &range) == -1)
		ret = -errno;

	return ret;
}

static bool check_vmflag(void *addr, const char *flag)
{
	char buffer[MAX_LINE_LENGTH];
	const char *flags;
	size_t flaglen;

	flags = __get_smap_entry(addr, "VmFlags:", buffer, sizeof(buffer));
	if (!flags)
		ksft_exit_fail_msg("%s: No VmFlags for %p\n", __func__, addr);

	while (true) {
		flags += strspn(flags, " ");

		flaglen = strcspn(flags, " ");
		if (!flaglen)
			return false;

		if (flaglen == strlen(flag) && !memcmp(flags, flag, flaglen))
			return true;

		flags += flaglen;
	}
}

bool check_vmflag_io(void *addr)
{
	return check_vmflag(addr, "io");
}

bool check_vmflag_pfnmap(void *addr)
{
	return check_vmflag(addr, "pf");
}

bool check_vmflag_guard(void *addr)
{
	return check_vmflag(addr, "gu");
}

bool softdirty_supported(void)
{
	char *addr;
	bool supported = false;
	const size_t pagesize = getpagesize();

	/* New mappings are expected to be marked with VM_SOFTDIRTY (sd). */
	addr = mmap(0, pagesize, PROT_READ | PROT_WRITE,
		    MAP_ANONYMOUS | MAP_PRIVATE, 0, 0);
	if (addr == MAP_FAILED)
		ksft_exit_fail_msg("mmap failed\n");

	supported = check_vmflag(addr, "sd");
	munmap(addr, pagesize);
	return supported;
}

/*
 * Open an fd at /proc/$pid/maps and configure procmap_out ready for
 * PROCMAP_QUERY query. Returns 0 on success, or an error code otherwise.
 */
int open_procmap(pid_t pid, struct procmap_fd *procmap_out)
{
	char path[256];
	int ret = 0;

	memset(procmap_out, '\0', sizeof(*procmap_out));
	sprintf(path, "/proc/%d/maps", pid);
	procmap_out->query.size = sizeof(procmap_out->query);
	procmap_out->fd = open(path, O_RDONLY);
	if (procmap_out->fd < 0)
		ret = -errno;

	return ret;
}

/* Perform PROCMAP_QUERY. Returns 0 on success, or an error code otherwise. */
int query_procmap(struct procmap_fd *procmap)
{
	int ret = 0;

	if (ioctl(procmap->fd, PROCMAP_QUERY, &procmap->query) == -1)
		ret = -errno;

	return ret;
}

/*
 * Try to find the VMA at specified address, returns true if found, false if not
 * found, and the test is failed if any other error occurs.
 *
 * On success, procmap->query is populated with the results.
 */
bool find_vma_procmap(struct procmap_fd *procmap, void *address)
{
	int err;

	procmap->query.query_flags = 0;
	procmap->query.query_addr = (unsigned long)address;
	err = query_procmap(procmap);
	if (!err)
		return true;

	if (err != -ENOENT)
		ksft_exit_fail_msg("%s: Error %d on ioctl(PROCMAP_QUERY)\n",
				   __func__, err);
	return false;
}

/*
 * Close fd used by PROCMAP_QUERY mechanism. Returns 0 on success, or an error
 * code otherwise.
 */
int close_procmap(struct procmap_fd *procmap)
{
	return close(procmap->fd);
}

int write_sysfs(const char *file_path, unsigned long val)
{
	FILE *f = fopen(file_path, "w");

	if (!f) {
		fprintf(stderr, "f %s\n", file_path);
		perror("fopen");
		return 1;
	}
	if (fprintf(f, "%lu", val) < 0) {
		perror("fprintf");
		fclose(f);
		return 1;
	}
	fclose(f);

	return 0;
}

int read_sysfs(const char *file_path, unsigned long *val)
{
	FILE *f = fopen(file_path, "r");

	if (!f) {
		fprintf(stderr, "f %s\n", file_path);
		perror("fopen");
		return 1;
	}
	if (fscanf(f, "%lu", val) != 1) {
		perror("fscanf");
		fclose(f);
		return 1;
	}
	fclose(f);

	return 0;
}

void *sys_mremap(void *old_address, unsigned long old_size,
		 unsigned long new_size, int flags, void *new_address)
{
	return (void *)syscall(__NR_mremap, (unsigned long)old_address,
			       old_size, new_size, flags,
			       (unsigned long)new_address);
}

bool detect_huge_zeropage(void)
{
	int fd = open("/sys/kernel/mm/transparent_hugepage/use_zero_page",
		      O_RDONLY);
	bool enabled = 0;
	char buf[15];
	int ret;

	if (fd < 0)
		return 0;

	ret = pread(fd, buf, sizeof(buf), 0);
	if (ret > 0 && ret < sizeof(buf)) {
		buf[ret] = 0;

		if (strtoul(buf, NULL, 10) == 1)
			enabled = 1;
	}

	close(fd);
	return enabled;
}

long ksm_get_self_zero_pages(void)
{
	int proc_self_ksm_stat_fd;
	char buf[200];
	char *substr_ksm_zero;
	size_t value_pos;
	ssize_t read_size;

	proc_self_ksm_stat_fd = open("/proc/self/ksm_stat", O_RDONLY);
	if (proc_self_ksm_stat_fd < 0)
		return -errno;

	read_size = pread(proc_self_ksm_stat_fd, buf, sizeof(buf) - 1, 0);
	close(proc_self_ksm_stat_fd);
	if (read_size < 0)
		return -errno;
	if (!read_size)
		return -EIO;

	buf[read_size] = 0;

	substr_ksm_zero = strstr(buf, "ksm_zero_pages");
	if (!substr_ksm_zero)
		return 0;

	value_pos = strcspn(substr_ksm_zero, "0123456789");
	return strtol(substr_ksm_zero + value_pos, NULL, 10);
}

long ksm_get_self_merging_pages(void)
{
	int proc_self_ksm_merging_pages_fd;
	char buf[10];
	ssize_t ret;

	proc_self_ksm_merging_pages_fd = open("/proc/self/ksm_merging_pages",
						O_RDONLY);
	if (proc_self_ksm_merging_pages_fd < 0)
		return -errno;

	ret = pread(proc_self_ksm_merging_pages_fd, buf, sizeof(buf) - 1, 0);
	close(proc_self_ksm_merging_pages_fd);
	if (ret < 0)
		return -errno;
	if (!ret)
		return -EIO;
	buf[ret] = 0;

	return strtol(buf, NULL, 10);
}

long ksm_get_full_scans(void)
{
	int ksm_full_scans_fd;
	char buf[10];
	ssize_t ret;

	ksm_full_scans_fd = open("/sys/kernel/mm/ksm/full_scans", O_RDONLY);
	if (ksm_full_scans_fd < 0)
		return -errno;

	ret = pread(ksm_full_scans_fd, buf, sizeof(buf) - 1, 0);
	close(ksm_full_scans_fd);
	if (ret < 0)
		return -errno;
	if (!ret)
		return -EIO;
	buf[ret] = 0;

	return strtol(buf, NULL, 10);
}

int ksm_use_zero_pages(void)
{
	int ksm_use_zero_pages_fd;
	ssize_t ret;

	ksm_use_zero_pages_fd = open("/sys/kernel/mm/ksm/use_zero_pages", O_RDWR);
	if (ksm_use_zero_pages_fd < 0)
		return -errno;

	ret = write(ksm_use_zero_pages_fd, "1", 1);
	close(ksm_use_zero_pages_fd);
	if (ret < 0)
		return -errno;
	return ret == 1 ? 0 : -EIO;
}

int ksm_get_smart_scan(void)
{
	int smart_scan_fd;
	char buf;
	ssize_t ret;

	smart_scan_fd = open("/sys/kernel/mm/ksm/smart_scan", O_RDONLY);
	if (smart_scan_fd < 0)
		return -errno;

	ret = pread(smart_scan_fd, &buf, 1, 0);
	close(smart_scan_fd);
	if (ret < 0)
		return -errno;
	if (ret != 1)
		return -EIO;

	return buf == '1';
}

int ksm_set_smart_scan(bool enable)
{
	int smart_scan_fd;
	ssize_t ret;

	smart_scan_fd = open("/sys/kernel/mm/ksm/smart_scan", O_WRONLY);
	if (smart_scan_fd < 0)
		return -errno;

	ret = write(smart_scan_fd, enable ? "1" : "0", 1);
	close(smart_scan_fd);
	if (ret < 0)
		return -errno;
	return ret == 1 ? 0 : -EIO;
}

int ksm_wait_full_scans(long nr)
{
	long start_scans, end_scans;

	start_scans = ksm_get_full_scans();
	if (start_scans < 0)
		return start_scans;
	do {
		end_scans = ksm_get_full_scans();
		if (end_scans < 0)
			return end_scans;
	} while (end_scans < start_scans + nr);

	return 0;
}

int ksm_start(void)
{
	int ksm_fd;
	ssize_t ret;

	ksm_fd = open("/sys/kernel/mm/ksm/run", O_RDWR);
	if (ksm_fd < 0)
		return -errno;

	ret = write(ksm_fd, "1", 1);
	close(ksm_fd);
	if (ret < 0)
		return -errno;
	if (ret != 1)
		return -EIO;

	/* Wait for two full scans such that any possible merging happened. */
	return ksm_wait_full_scans(2);
}

int ksm_stop(void)
{
	int ksm_fd;
	ssize_t ret;

	ksm_fd = open("/sys/kernel/mm/ksm/run", O_RDWR);
	if (ksm_fd < 0)
		return -errno;

	ret = write(ksm_fd, "2", 1);
	close(ksm_fd);
	if (ret < 0)
		return -errno;
	return ret == 1 ? 0 : -EIO;
}

int ksm_pause(void)
{
	int ksm_fd;
	ssize_t ret;

	ksm_fd = open("/sys/kernel/mm/ksm/run", O_RDWR);
	if (ksm_fd < 0)
		return -errno;

	ret = write(ksm_fd, "0", 1);
	close(ksm_fd);
	if (ret < 0)
		return -errno;
	return ret == 1 ? 0 : -EIO;
}

int get_hardware_corrupted_size(unsigned long *val)
{
	unsigned long size;
	char *line = NULL;
	size_t linelen = 0;
	FILE *f = fopen("/proc/meminfo", "r");
	int ret = -1;

	if (!f)
		return ret;

	while (getline(&line, &linelen, f) > 0) {
		if (sscanf(line, "HardwareCorrupted: %12lu kB", &size) == 1) {
			*val = size;
			ret = 0;
			break;
		}
	}

	free(line);
	fclose(f);
	return ret;
}

int unpoison_memory(unsigned long pfn)
{
	int unpoison_fd, len;
	char buf[32];
	ssize_t ret;

	unpoison_fd = open("/sys/kernel/debug/hwpoison/unpoison-pfn", O_WRONLY);
	if (unpoison_fd < 0)
		return -errno;

	len = sprintf(buf, "0x%lx\n", pfn);
	ret = write(unpoison_fd, buf, len);
	close(unpoison_fd);

	return ret > 0 ? 0 : -errno;
}

static unsigned long shmall, shmmax;

void __shm_limits_restore(void)
{
	int ret;

	if (shmmax) {
		ret = write_num("/proc/sys/kernel/shmmax", shmmax);
		if (ret < 0)
			ksft_exit_fail_msg("Failed to restore shmmax: %s\n",
					   strerror(-ret));
	}
	if (shmall) {
		ret = write_num("/proc/sys/kernel/shmall", shmall);
		if (ret < 0)
			ksft_exit_fail_msg("Failed to restore shmall: %s\n",
					   strerror(-ret));
	}
}

void shm_limits_prepare(unsigned long length)
{
	unsigned long nr = length / psize();
	unsigned long val;
	int ret;

	ret = read_num("/proc/sys/kernel/shmmax", &val);
	if (ret < 0)
		ksft_exit_fail_msg("Failed to read /proc/sys/kernel/shmmax: %s\n",
				   strerror(-ret));

	if (val < length) {
		ret = write_num("/proc/sys/kernel/shmmax", length);
		if (ret < 0)
			ksft_exit_fail_msg("Failed to write %lu to /proc/sys/kernel/shmmax: %s\n",
					   length, strerror(-ret));
		shmmax = val;
	}

	ret = read_num("/proc/sys/kernel/shmall", &val);
	if (ret < 0)
		ksft_exit_fail_msg("Failed to read /proc/sys/kernel/shmall: %s\n",
				   strerror(-ret));
	if (val < nr) {
		ret = write_num("/proc/sys/kernel/shmall", nr);
		if (ret < 0)
			ksft_exit_fail_msg("Failed to write %lu to /proc/sys/kernel/shmall: %s\n",
					   nr, strerror(-ret));
		shmall = val;
	}
}

bool proc_mem_force_write_allowed(void)
{
	static int allowed = -1;
	const size_t pagesize = getpagesize();
	char data = 1;
	char *mem;
	int fd;

	if (allowed >= 0)
		return allowed;

	mem = mmap(NULL, pagesize, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (mem == MAP_FAILED)
		return false;

	fd = open("/proc/self/mem", O_RDWR);
	if (fd < 0) {
		munmap(mem, pagesize);
		return false;
	}

	allowed = lseek(fd, (off_t)(uintptr_t)mem, SEEK_SET) != (off_t)-1 &&
		  write(fd, &data, 1) == 1;

	close(fd);
	munmap(mem, pagesize);
	return allowed;
}
