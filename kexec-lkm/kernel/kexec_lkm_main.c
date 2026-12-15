// SPDX-License-Identifier: GPL-2.0-only
/*
 * kexec-lkm: kexec as a loadable module for GKI 6.6 arm64 kernels running
 * at EL1 under a hypervisor (Qualcomm Gunyah), where CONFIG_KEXEC is off.
 *
 * Design (see docs/plan.md):
 *  - The next system only ever gets a "sandbox": large contiguous blocks
 *    taken from buddy with alloc_contig_range().  Free buddy pages are
 *    provably owned by HLOS, unlike memory lent to other VMs/TZ.
 *  - Userspace writes kernel/initrd/DTB to their final physical addresses
 *    inside the sandbox, so no relocation pass is needed.
 *  - Exec: kernel_restart_prepare/device_shutdown, syscore_shutdown,
 *    machine_shutdown (regular PSCI CPU_OFF of the secondaries), clean the
 *    sandbox to PoC, enter a stub through a private identity map, turn the
 *    MMU off and branch to the image with x0 = DTB.
 *
 * Non-exported symbols are resolved through kallsyms_lookup_name, itself
 * found with a kprobe.  Calls through those pointers are __nocfi.
 */
#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/miscdevice.h>
#include <linux/fs.h>
#include <linux/uaccess.h>
#include <linux/mutex.h>
#include <linux/gfp.h>
#include <linux/mm.h>
#include <linux/kprobes.h>
#include <linux/cpu.h>
#include <linux/cpumask.h>
#include <linux/sched.h>
#include <linux/reboot.h>
#include <linux/sizes.h>
#include <linux/cma.h>
#include <linux/sort.h>
#include <linux/slab.h>
#include <linux/io.h>
#include <linux/delay.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/nvmem-consumer.h>
#include <linux/mmzone.h>
#include <linux/hugetlb.h>
#include <linux/page-flags.h>
#include <linux/sched/signal.h>
#include <linux/ioport.h>
#include <linux/libfdt.h>
#include <linux/bits.h>
#include <linux/vmalloc.h>
#include <linux/spinlock.h>
#include <linux/of_address.h>
#include <asm/sysreg.h>
#include <asm/memory.h>
#include <asm/barrier.h>
#include <asm/pgtable-hwdef.h>

#include "kexec_lkm_uapi.h"

#ifndef __nocfi
#define __nocfi __attribute__((__no_sanitize__("kcfi")))
#endif

#define SANDBOX_ALIGN	SZ_2M

/* 6.6: MAX_ORDER is the largest buddy order itself (4 MiB with 4K pages). */
#define RUN_ORDER	MAX_ORDER
#define RUN_BLOCK_PAGES	(1UL << RUN_ORDER)
#define RUN_BLOCK_SIZE	((u64)RUN_BLOCK_PAGES << PAGE_SHIFT)
#define RUN_MAX_BLOCKS	1024		/* 4 GiB with 4 MiB blocks */

extern const char kexec_lkm_stub_start[];
extern const char kexec_lkm_stub_end[];

/* ---------------------------------------------------------------------- */
/* Symbol resolution                                                      */

typedef unsigned long (*kln_fn)(const char *name);
typedef void (*void_fn)(void);
typedef int (*int_fn)(void);
typedef unsigned int (*lock_sleep_fn)(void);
typedef void (*unlock_sleep_fn)(unsigned int flags);
typedef void (*restart_prepare_fn)(char *cmd);

static struct {
	kln_fn kallsyms_lookup_name;
	restart_prepare_fn kernel_restart_prepare;
	void_fn device_shutdown;
	void_fn syscore_shutdown;
	void_fn machine_shutdown;
	int_fn freeze_processes;
	void_fn thaw_processes;
	lock_sleep_fn lock_system_sleep;
	bool *events_check_enabled;
	unlock_sleep_fn unlock_system_sleep;
	void (*drain_all_pages)(struct zone *zone);
	int (*walk_system_ram_range)(unsigned long start_pfn, unsigned long nr_pages, void *arg,
				     int (*func)(unsigned long, unsigned long, void *));
	int (*fdt_node_offset_by_prop_value)(const void *fdt, int startoffset,
					     const char *propname, const void *propval, int proplen);
	int (*fdt_address_cells)(const void *fdt, int nodeoffset);
	int (*fdt_size_cells)(const void *fdt, int nodeoffset);
	int (*fdt_setprop)(void *fdt, int nodeoffset, const char *name, const void *val, int len);
	int (*fdt_check_header)(const void *fdt);
	int (*fdt_path_offset)(const void *fdt, const char *path);	/* optional: probe list */
	int (*page_is_ram)(unsigned long pfn);	/* not exported to modules on GKI */
	/* Optional, proven pages (full_mem_proven): */
	struct list_head *vmap_area_list;
	spinlock_t *vmap_area_lock;
	unsigned long kimg_start, kimg_end;	/* _stext, __init_begin */
} sym;

static unsigned long kprobe_lookup(const char *name)
{
	struct kprobe kp = { .symbol_name = name };
	unsigned long addr;

	if (register_kprobe(&kp) < 0)
		return 0;
	addr = (unsigned long)kp.addr;
	unregister_kprobe(&kp);
	return addr;
}

static __nocfi unsigned long lookup(const char *name)
{
	return sym.kallsyms_lookup_name(name);
}

static int resolve_symbols(void)
{
	sym.kallsyms_lookup_name = (kln_fn)kprobe_lookup("kallsyms_lookup_name");
	if (!sym.kallsyms_lookup_name) {
		pr_err("cannot find kallsyms_lookup_name\n");
		return -ENOENT;
	}
#define RESOLVE(field, name) do { \
		sym.field = (typeof(sym.field))lookup(name); \
		if (!sym.field) { pr_err("missing symbol %s\n", name); return -ENOENT; } \
	} while (0)
	RESOLVE(kernel_restart_prepare, "kernel_restart_prepare");
	RESOLVE(device_shutdown, "device_shutdown");
	RESOLVE(syscore_shutdown, "syscore_shutdown");
	RESOLVE(machine_shutdown, "machine_shutdown");
	RESOLVE(freeze_processes, "freeze_processes");
	RESOLVE(thaw_processes, "thaw_processes");
	RESOLVE(lock_system_sleep, "lock_system_sleep");
	RESOLVE(unlock_system_sleep, "unlock_system_sleep");
	RESOLVE(events_check_enabled, "events_check_enabled");
	RESOLVE(drain_all_pages, "drain_all_pages");
	RESOLVE(walk_system_ram_range, "walk_system_ram_range");
	RESOLVE(fdt_node_offset_by_prop_value, "fdt_node_offset_by_prop_value");
	RESOLVE(fdt_address_cells, "fdt_address_cells");
	RESOLVE(fdt_size_cells, "fdt_size_cells");
	RESOLVE(fdt_setprop, "fdt_setprop");
	RESOLVE(fdt_check_header, "fdt_check_header");
	RESOLVE(page_is_ram, "page_is_ram");
#undef RESOLVE
	sym.fdt_path_offset = (typeof(sym.fdt_path_offset))lookup("fdt_path_offset");
	sym.vmap_area_list = (struct list_head *)lookup("vmap_area_list");
	sym.vmap_area_lock = (spinlock_t *)lookup("vmap_area_lock");
	sym.kimg_start = lookup("_stext");
	sym.kimg_end = lookup("__init_begin");
	if (!sym.vmap_area_list || !sym.vmap_area_lock)
		pr_info("vmap_area_list/lock not found; vmalloc pages stay out of /memory\n");
	return 0;
}

static __nocfi void call_kernel_restart_prepare(void)
{
	sym.kernel_restart_prepare("kexec reboot");
}

static __nocfi void call_drain_all_pages(void)
{
	sym.drain_all_pages(NULL);
}

static __nocfi void call_void(void_fn fn)
{
	fn();
}

static __nocfi int call_int(int_fn fn)
{
	return fn();
}

static __nocfi unsigned int call_lock_system_sleep(void)
{
	return sym.lock_system_sleep();
}

static __nocfi void call_unlock_system_sleep(unsigned int flags)
{
	sym.unlock_system_sleep(flags);
}

/* ---------------------------------------------------------------------- */
/* Sandbox state                                                          */

static DEFINE_MUTEX(state_lock);
static struct kexec_lkm_chunk chunks[KEXEC_LKM_MAX_CHUNKS];
/* NULL: buddy (contig range or a run of MAX_ORDER blocks); else its CMA area. */
static struct cma *chunk_cma[KEXEC_LKM_MAX_CHUNKS];
/* Buddy chunks built from MAX_ORDER blocks are freed block by block. */
static bool chunk_run[KEXEC_LKM_MAX_CHUNKS];
static unsigned int nr_chunks;
static u64 boot_entry, boot_dtb;

/* Sort chunks by address, keeping chunk_cma[] paired. */
static void sort_chunks(void)
{
	unsigned int i, j;

	for (i = 1; i < nr_chunks; i++)
		for (j = i; j && chunks[j - 1].phys > chunks[j].phys; j--) {
			swap(chunks[j - 1], chunks[j]);
			swap(chunk_cma[j - 1], chunk_cma[j]);
			swap(chunk_run[j - 1], chunk_run[j]);
		}
}

static void sandbox_free(void)
{
	unsigned int i;

	for (i = 0; i < nr_chunks; i++) {
		unsigned long nr = chunks[i].size >> PAGE_SHIFT;

		if (chunk_cma[i]) {
			cma_release(chunk_cma[i], phys_to_page(chunks[i].phys), nr);
		} else if (chunk_run[i]) {
			unsigned long pfn;

			for (pfn = PHYS_PFN(chunks[i].phys); pfn < PHYS_PFN(chunks[i].phys) + nr;
			     pfn += RUN_BLOCK_PAGES)
				__free_pages(pfn_to_page(pfn), RUN_ORDER);
		} else {
			free_contig_range(PHYS_PFN(chunks[i].phys), nr);
		}
		chunk_cma[i] = NULL;
		chunk_run[i] = false;
	}
	nr_chunks = 0;
	boot_entry = boot_dtb = 0;
}

/* CMA fallback: free pages in a CMA area are HLOS-owned just like buddy's. */
#define MAX_CMA_AREAS_SEEN 16
static struct cma *cma_areas_seen[MAX_CMA_AREAS_SEEN];
static unsigned int nr_cma_seen;

static int collect_cma(struct cma *cma, void *data)
{
	if (nr_cma_seen < MAX_CMA_AREAS_SEEN)
		cma_areas_seen[nr_cma_seen++] = cma;
	return 0;
}

static struct page *take_cma_block(unsigned long nr, struct cma **from)
{
	unsigned int i;

	for (i = 0; i < nr_cma_seen; i++) {
		struct page *page = cma_alloc(cma_areas_seen[i], nr, ilog2(nr), true);

		if (page) {
			*from = cma_areas_seen[i];
			return page;
		}
	}
	return NULL;
}

/*
 * Find and take one free-able aligned block of @nr pages.  alloc_contig_pages()
 * gives no reason when it fails, so walk the zones ourselves and keep a
 * tally of alloc_contig_range() errors for the log.
 */
static unsigned long tried, skipped, err_busy, err_other;

static bool skip_large;
module_param(skip_large, bool, 0644);
MODULE_PARM_DESC(skip_large, "skip ranges holding large folios (useful only when memory is fragmented)");

static bool range_candidate(struct zone *zone, unsigned long pfn, unsigned long nr)
{
	unsigned long i;

	for (i = pfn; i < pfn + nr; i++) {
		struct page *page;

		/*
		 * GKI 6.1 上 pfn_to_online_page() 被 TRIM_UNUSED_KSYMS 裁剪了
		 * __ksymtab 条目（函数体仍在 kallsyms 里可见 T，但模块解析
		 * 符号时找不到导出条目，加载会报 Unknown symbol (err -2)）。
		 *
		 * 改为 pfn_valid() + pfn_to_page()：
		 *   - pfn_valid 在 6.1 是 mmzone.h 内联，编译期展开，
		 *     内部访问 mem_section（已 EXPORT_SYMBOL）；
		 *   - pfn_to_page 在 arm64 上是 VMEMMAP_START + pfn，
		 *     vmemmap 是宏，无运行时符号依赖。
		 *
		 * 语义等价性：Android 启动时物理内存 section 全部 online，
		 * pfn_to_online_page 的 online 检查是冗余的；内存空洞
		 * 由 pfn_valid 内的 valid_section 过滤掉。
		 */
		if (!pfn_valid(i))
			return false;
		page = pfn_to_page(i);

		if (page_zone(page) != zone || PageReserved(page) || PageHuge(page))
			return false;
		/*
		 * Migrating a large folio needs a free block of the same order as
		 * its target; a fragmented phone with mTHP=always often has none
		 * (alloc_contig_range then fails with -ENOMEM).  With skip_large
		 * only ranges of free and order-0 pages are tried.
		 */
		if (skip_large && PageCompound(page))
			return false;
	}
	return true;
}

static struct page *take_block(unsigned long nr)
{
	int z;

	/* first_online_pgdat/next_zone are not exported; this kernel is UMA. */
	for (z = 0; z < MAX_NR_ZONES; z++) {
		struct zone *zone = &NODE_DATA(0)->node_zones[z];
		unsigned long pfn = ALIGN(zone->zone_start_pfn, nr);
		unsigned long end = zone_end_pfn(zone);

		if (!populated_zone(zone))
			continue;
		for (; pfn + nr <= end; pfn += nr) {
			int ret;

			if (!range_candidate(zone, pfn, nr)) {
				skipped++;
				continue;
			}
			tried++;
			ret = alloc_contig_range(pfn, pfn + nr, MIGRATE_MOVABLE,
						 GFP_KERNEL | __GFP_NOWARN);
			if (!ret)
				return pfn_to_page(pfn);
			if (tried <= 6 || (ret != -EBUSY && err_other < 3))
				pr_info("alloc_contig_range(%#lx, +%#lx) = %d, migratetype %lu\n",
					pfn, nr, ret,
					get_pfnblock_flags_mask(pfn_to_page(pfn), pfn, MIGRATETYPE_MASK));
			if (ret == -EBUSY)
				err_busy++;
			else
				err_other++;
			if (fatal_signal_pending(current))
				return NULL;
			cond_resched();
		}
	}
	return NULL;
}

/*
 * Primary strategy: take plain MAX_ORDER blocks from buddy, sort them and
 * keep the longest physically contiguous runs.  On this kernel
 * alloc_contig_range() returns -EBUSY even for wholly free blocks, while
 * high-order buddy allocations of free memory just work.
 */

static int pfn_cmp(const void *a, const void *b)
{
	unsigned long x = *(const unsigned long *)a, y = *(const unsigned long *)b;

	return x < y ? -1 : x > y;
}

static unsigned int run_min_mb = 16;
module_param(run_min_mb, uint, 0644);
MODULE_PARM_DESC(run_min_mb, "smallest buddy run kept as a chunk; smaller runs would use up the chunk slots the large CMA blocks need");

static u64 sandbox_alloc_runs(u64 total, u64 max_chunk)
{
	unsigned long *pfns, n = 0, want, i;
	u64 got = 0;

	if (max_chunk < RUN_BLOCK_SIZE)
		return 0;
	want = min_t(unsigned long, RUN_MAX_BLOCKS, 2 * (total / RUN_BLOCK_SIZE) + 64);
	pfns = kvmalloc_array(want, sizeof(*pfns), GFP_KERNEL);
	if (!pfns)
		return 0;
	while (n < want) {
		struct page *page = alloc_pages(GFP_KERNEL | __GFP_NOWARN | __GFP_NORETRY |
						__GFP_NOMEMALLOC, RUN_ORDER);
		if (!page)
			break;
		pfns[n++] = page_to_pfn(page);
		if (!(n & 63))
			cond_resched();
	}
	sort(pfns, n, sizeof(*pfns), pfn_cmp, NULL);

	/* Repeatedly take the longest run (capped at max_chunk) until done. */
	/* Leave half the chunk slots for the block/CMA pass. */
	while (got < total && nr_chunks < KEXEC_LKM_MAX_CHUNKS / 2) {
		unsigned long best = 0, best_len = 0, start = 0, len;
		unsigned long cap = min_t(u64, max_chunk, total - got) / RUN_BLOCK_SIZE;

		if (!cap)
			break;
		for (i = 0; i < n; i++) {
			if (!pfns[i]) {
				len = 0;
				continue;
			}
			if (i && pfns[i - 1] && pfns[i - 1] + RUN_BLOCK_PAGES == pfns[i] &&
			    i - start < cap)
				len = i - start + 1;
			else
				start = i, len = 1;
			if (len > best_len)
				best = start, best_len = len;
		}
		if (!best_len || best_len * RUN_BLOCK_SIZE < (u64)run_min_mb << 20)
			break;
		chunks[nr_chunks].phys = PFN_PHYS(pfns[best]);
		chunks[nr_chunks].size = best_len * RUN_BLOCK_SIZE;
		chunk_cma[nr_chunks] = NULL;
		chunk_run[nr_chunks] = true;
		nr_chunks++;
		got += best_len * RUN_BLOCK_SIZE;
		for (i = best; i < best + best_len; i++)
			pfns[i] = 0;	/* pfn 0 is never RAM here */
	}
	for (i = 0; i < n; i++)
		if (pfns[i])
			__free_pages(pfn_to_page(pfns[i]), RUN_ORDER);
	kvfree(pfns);
	pr_info("buddy runs: took %lu blocks of %llu MiB, kept %llu MiB in %u chunk(s)\n",
		n, RUN_BLOCK_SIZE >> 20, got >> 20, nr_chunks);
	return got;
}

static bool use_cma = true;
module_param(use_cma, bool, 0644);
MODULE_PARM_DESC(use_cma, "fall back to cma_alloc() when buddy has no free-able block");

static int sandbox_alloc(u64 total, u64 max_chunk)
{
	u64 got = 0, size;
	unsigned int i;

	if (nr_chunks)
		return -EBUSY;
	if (!total || total & (SANDBOX_ALIGN - 1))
		return -EINVAL;
	if (max_chunk < SANDBOX_ALIGN || !is_power_of_2(max_chunk) || max_chunk > SZ_1G)
		return -EINVAL;

	tried = skipped = err_busy = err_other = 0;
	nr_cma_seen = 0;
	cma_for_each_area(collect_cma, NULL);
	got = sandbox_alloc_runs(total, max_chunk);
	size = max_chunk;
	while (got < total && nr_chunks < KEXEC_LKM_MAX_CHUNKS && size >= SANDBOX_ALIGN) {
		struct page *page;

		if (size > total - got) {
			size >>= 1;
			continue;
		}
		page = take_block(size >> PAGE_SHIFT);
		chunk_cma[nr_chunks] = NULL;
		chunk_run[nr_chunks] = false;
		if (!page && use_cma)
			page = take_cma_block(size >> PAGE_SHIFT, &chunk_cma[nr_chunks]);
		if (!page) {
			pr_info("no %llu MiB block (tried %lu skipped %lu busy %lu other %lu)\n",
				size >> 20, tried, skipped, err_busy, err_other);
			if (fatal_signal_pending(current))
				break;
			size >>= 1;
			continue;
		}
		chunks[nr_chunks].phys = page_to_phys(page);
		chunks[nr_chunks].size = size;
		nr_chunks++;
		got += size;
	}
	if (!got)
		return -ENOMEM;

	sort_chunks();
	for (i = 0; i < nr_chunks; i++)
		pr_info("chunk %u: %#llx +%llu MiB (%s)\n", i, chunks[i].phys,
			chunks[i].size >> 20,
			chunk_cma[i] ? cma_get_name(chunk_cma[i]) : "buddy");
	pr_info("sandbox: %u chunk(s), %llu MiB of %llu MiB requested\n",
		nr_chunks, got >> 20, total >> 20);
	return 0;
}

/* Whole range [phys, phys+len) inside one chunk? */
static bool in_sandbox(u64 phys, u64 len)
{
	unsigned int i;

	if (!len || phys + len < phys)
		return false;
	for (i = 0; i < nr_chunks; i++)
		if (phys >= chunks[i].phys &&
		    phys + len <= chunks[i].phys + chunks[i].size)
			return true;
	return false;
}

static int sandbox_copy(struct kexec_lkm_segment *seg, bool to_sandbox)
{
	void *va;
	unsigned long left;

	if (!in_sandbox(seg->phys, seg->len))
		return -ERANGE;
	va = phys_to_virt(seg->phys);
	if (to_sandbox)
		left = copy_from_user(va, u64_to_user_ptr(seg->buf), seg->len);
	else
		left = copy_to_user(u64_to_user_ptr(seg->buf), va, seg->len);
	return left ? -EFAULT : 0;
}

/* ---------------------------------------------------------------------- */
/* IMEM breadcrumbs                                                       */

static void __iomem *imem;
static u64 crumb_seq;

/* Steps of kexec_lkm_exec(); the payload writes 100+. */
enum {
	CRUMB_EXEC = 1, CRUMB_FROZEN, CRUMB_DEV_DOWN, CRUMB_SYSCORE_DOWN,
	CRUMB_CPUS_DOWN, CRUMB_WDT, CRUMB_CPUS_STUCK, CRUMB_FLUSHED, CRUMB_JUMP,
};

static void crumb(u32 step, u64 arg0, u64 arg1)
{
	void __iomem *c;

	if (!imem)
		return;
	c = imem + KEXEC_LKM_CRUMB_OFF;
	writeq_relaxed(arg0, c + offsetof(struct kexec_lkm_crumb, arg0));
	writeq_relaxed(arg1, c + offsetof(struct kexec_lkm_crumb, arg1));
	writeq_relaxed(++crumb_seq, c + offsetof(struct kexec_lkm_crumb, seq));
	writel_relaxed(step, c + offsetof(struct kexec_lkm_crumb, step));
	writel_relaxed(KEXEC_LKM_CRUMB_MAGIC, c + offsetof(struct kexec_lkm_crumb, magic));
	dsb(sy);
}

/* ---------------------------------------------------------------------- */
/* PMIC restart reason                                                    */

static int reboot_reason(u32 *val)
{
	struct device_node *np = of_find_compatible_node(NULL, NULL, "qcom,reboot-reason");
	struct nvmem_cell *cell;
	size_t len;
	u8 *buf;
	int ret = 0;

	if (!np)
		return -ENODEV;
	cell = of_nvmem_cell_get(np, "restart_reason");
	of_node_put(np);
	if (IS_ERR(cell))
		return PTR_ERR(cell);
	if (*val != ~0u) {
		u8 v = *val;

		ret = nvmem_cell_write(cell, &v, 1);
		ret = ret < 0 ? ret : 0;
	}
	if (!ret) {
		buf = nvmem_cell_read(cell, &len);
		if (IS_ERR(buf)) {
			ret = PTR_ERR(buf);
		} else {
			*val = len ? buf[0] : 0;
			kfree(buf);
		}
	}
	nvmem_cell_put(cell);
	return ret;
}

/* ---------------------------------------------------------------------- */
/* Exec                                                                   */

static void dcache_civac(unsigned long start, unsigned long end)
{
	u64 ctr = read_sysreg(ctr_el0);
	unsigned long line = 4UL << ((ctr >> 16) & 0xf);

	for (start &= ~(line - 1); start < end; start += line)
		asm volatile("dc civac, %0" : : "r"(start) : "memory");
	dsb(sy);
}

/*
 * Identity map the 1 GiB containing @phys with one block entry.  The walk
 * starts at level 1 when T0SZ is 25..33 and at level 0 when 16..24 (4K
 * granule).  @tables points at two zeroed pages.
 */
static int build_idmap(u64 *tables, u64 tables_phys, u64 phys, u64 *ttbr)
{
	u64 tcr = read_sysreg(tcr_el1);
	unsigned int t0sz = tcr & 0x3f;
	unsigned int va_bits = 64 - t0sz;
	u64 block = (phys & ~(u64)(SZ_1G - 1)) | PMD_TYPE_SECT | PMD_SECT_AF |
		    PMD_SECT_S | PMD_ATTRINDX(MT_NORMAL);

	if (((tcr >> 14) & 3) != 0) {	/* TG0 must be 4K */
		pr_err("TCR_EL1.TG0 is not 4K (tcr=%llx)\n", tcr);
		return -EINVAL;
	}
	if (t0sz < 16 || t0sz > 33 || phys >= BIT_ULL(va_bits)) {
		pr_err("cannot identity map %llx with T0SZ=%u\n", phys, t0sz);
		return -EINVAL;
	}
	if (t0sz >= 25) {
		tables[(phys >> 30) & ((1ULL << (va_bits - 30)) - 1)] = block;
	} else {
		u64 *l1 = tables + PTRS_PER_PTE;

		tables[(phys >> 39) & ((1ULL << (va_bits - 39)) - 1)] =
			(tables_phys + PAGE_SIZE) | PMD_TYPE_TABLE;
		l1[(phys >> 30) & 0x1ff] = block;
	}
	*ttbr = tables_phys;
	return 0;
}

/*
 * Gunyah watchdog via SMCCC vendor-hyp fast calls (as Linux gunyah_wdt.c).
 * On warsaw only a watchdog bite keeps DDR across the reset, so arming it
 * right before the jump guarantees the pstore console survives whatever
 * happens next (a hang in the stub, the next image spinning, ...).
 */
#define GH_WDT_CONTROL	0x86000005
#define GH_WDT_PING	0x86000007
#define GH_WDT_SET_TIME	0x86000008

static u64 gh_smc(u64 fn, u64 a1, u64 a2)
{
	register u64 x0 asm("x0") = fn;
	register u64 x1 asm("x1") = a1;
	register u64 x2 asm("x2") = a2;
	register u64 x3 asm("x3") = 0;

	asm volatile("smc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3) : :
		     "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12",
		     "x13", "x14", "x15", "x16", "x17", "memory");
	return x0;
}

static unsigned int wdt_bite_ms;
module_param(wdt_bite_ms, uint, 0644);
MODULE_PARM_DESC(wdt_bite_ms, "before the jump: arm the Gunyah watchdog with this bite time; 0 = disable it");

static int exec_reason = -1;
module_param(exec_reason, int, 0644);

/*
 * Some platform device on this phone stays bound to a driver whose module is
 * gone: device_shutdown() -> platform_shutdown() then faults reading
 * drv->shutdown (level 3 translation fault in module space), Android panics
 * and gh-watchdog resets.  That was the end of every exec that ran
 * device_shutdown().  Probe each platform driver before shutting down and
 * unbind the stale ones (fix=true) or just report them (fix=false).
 */
static int check_platform_dev(struct device *dev, void *data)
{
	bool fix = *(bool *)data;
	struct device_driver *drv = READ_ONCE(dev->driver);
	struct platform_driver *pdrv;
	void *shutdown;

	if (!drv)
		return 0;
	pdrv = to_platform_driver(drv);
	if (!copy_from_kernel_nofault(&shutdown, &pdrv->shutdown, sizeof(shutdown)))
		return 0;
	pr_emerg("stale driver %px on platform device %s%s\n", drv, dev_name(dev),
		 fix ? ", unbinding for shutdown" : "");
	if (fix)
		WRITE_ONCE(dev->driver, NULL);
	return 0;
}

static void check_platform_drivers(bool fix)
{
	bus_for_each_dev(&platform_bus_type, NULL, &fix, check_platform_dev);
}

static bool keep_scm = true;
module_param(keep_scm, bool, 0644);
MODULE_PARM_DESC(keep_scm, "skip qcom_scm's shutdown hook: it disables download mode (a reset then wipes DDR, so no ramoops) and halts the SPMI PMIC arbiter");

/*
 * qcom_scm_shutdown() (msm qcom_scm.c) disables SDI, halts the SPMI PMIC
 * arbiter and sets download mode to NODUMP "to allow normal restart".  The
 * next OS still needs the PMIC, and with download mode left as Android set it
 * (minidump) a crash or watchdog reset goes through XBL's ramdump path, which
 * keeps DDR and with it the next OS's ramoops console.  Drop the hook from
 * qcom_scm_driver before device_shutdown().
 */
static void skip_scm_shutdown(bool dry)
{
	unsigned long hook = lookup("qcom_scm_shutdown");
	unsigned long *drv = (unsigned long *)lookup("qcom_scm_driver");

	if (!keep_scm)
		return;
	if (!hook || !drv) {
		pr_emerg("qcom_scm shutdown hook not found (%lx %px)\n", hook, drv);
		return;
	}
	/* struct platform_driver: probe, remove, remove_new, shutdown, ... */
	for (int i = 0; i < 6; i++) {
		if (drv[i] == hook) {
			if (!dry)
				WRITE_ONCE(drv[i], 0);
			pr_emerg("qcom_scm shutdown hook %s (word %d)\n", dry ? "found" : "dropped", i);
			return;
		}
	}
	pr_emerg("qcom_scm shutdown hook not in qcom_scm_driver\n");
}
MODULE_PARM_DESC(exec_reason, "PMIC restart reason to set when exec starts (2 = bootloader), -1 = leave");

/*
 * Bring-up A/B: keep named platform drivers out of device_shutdown() so their
 * hardware (e.g. the display and its regulator votes) stays as Android left it
 * running, the way the bootloader hands it over on a cold boot.
 */
static char *keep_drivers;
module_param(keep_drivers, charp, 0644);
MODULE_PARM_DESC(keep_drivers, "comma-separated platform driver names whose shutdown hook is skipped");

static bool keep_driver_listed(const char *name)
{
	const char *p = keep_drivers;
	size_t n = strlen(name);

	while (p && *p) {
		const char *e = strchrnul(p, ',');
		if ((size_t)(e - p) == n && !strncmp(p, name, n))
			return true;
		p = *e ? e + 1 : e;
	}
	return false;
}

static int keep_driver_dev(struct device *dev, void *data)
{
	bool dry = *(bool *)data;
	struct device_driver *drv = READ_ONCE(dev->driver);
	struct platform_driver *pdrv;
	const char *namep;
	char name[48];
	void *shutdown;

	/* A stale driver (module gone) faults on any read: probe every field. */
	if (!drv || copy_from_kernel_nofault(&namep, &drv->name, sizeof(namep)) || !namep ||
	    copy_from_kernel_nofault(name, namep, sizeof(name) - 1))
		return 0;
	name[sizeof(name) - 1] = 0;
	if (!keep_driver_listed(name))
		return 0;
	pdrv = to_platform_driver(drv);
	if (copy_from_kernel_nofault(&shutdown, &pdrv->shutdown, sizeof(shutdown)) || !shutdown)
		return 0;
	pr_emerg("keep_drivers: %s shutdown hook of %s (%s)\n", dry ? "would drop" : "dropping",
		 name, dev_name(dev));
	if (!dry)
		WRITE_ONCE(pdrv->shutdown, NULL);
	return 0;
}

static void skip_kept_shutdowns(bool dry)
{
	if (keep_drivers && *keep_drivers)
		bus_for_each_dev(&platform_bus_type, NULL, &dry, keep_driver_dev);
}

/* ---------------------------------------------------------------------- */
/* /memory: hand over every page this HLOS provably owns                   */

/*
 * Not all of System RAM is ours to give.  On Gunyah, pages assigned to TZ or
 * lent to other VMs (secure
 * heaps, mem-buf, TZ log DMA buffers, GPU secure pools, guest memory pinned by
 * a VMM) vanish from HLOS stage 2 and the next kernel's first clear_page on
 * them is a fatal SEA.  The secure_buffer tag (page_private 0xEEEEEEEE) does
 * not cover all of those paths, so do not look for "bad" pages at all: take a
 * page only when its state proves the CPU itself was using it as ordinary
 * memory.  The scan walks 2 MiB blocks so a block wholly in the sandbox is
 * taken without looking at its pages; anything else is judged page by page.
 */
#define FM_BLOCK	SZ_2M
#define FM_BLOCK_PAGES	(FM_BLOCK >> PAGE_SHIFT)
#define FM_MAX_RANGES	16384
/* AuxiliaryOS MEM_MAP_MAX (4096) is shared with reserved/MMIO entries. */
#define FM_DTB_RANGES	3000

/*
 * /memory is written at page precision: every maximal run of safe pages of
 * at least full_mem_min_pages pages.  Shorter runs cost a range each for
 * little memory (on warsaw: runs >= 64 pages are ~1500 ranges and lose
 * ~0.5 GiB against taking every single page, which needs ~17000).
 */
static unsigned int full_mem_min_pages = 64;
module_param(full_mem_min_pages, uint, 0644);
MODULE_PARM_DESC(full_mem_min_pages, "shortest run of safe pages put in /memory");

struct fm_range {
	u64 start, end;
};

struct fm_scan {
	struct kexec_lkm_memscan st;
	struct fm_range *r;
	unsigned int n, cap;
	unsigned long buddy_left;	/* tail pages of a free buddy block */
	unsigned long next_pfn;		/* continuity of buddy_left */
	unsigned long run_start, run_end;	/* open run of safe pages [start, end) */
	/* Proven pages, one bitmap per kind over System RAM PFNs [pv_base, +pv_n). */
	unsigned long *pv[3];
	unsigned long pv_base, pv_n;
	unsigned long *smmu;	/* pages a live SMMU context can reach: never handed over */
	/* Probe list (probe_list=1): unproven pages for the next system to probe. */
	struct fm_probe_ent *pl;
	unsigned int pl_n, pl_cap, pl_order;
	u64 pl_bytes, pl_dropped;
	unsigned int sub;	/* FM_SUB_* of the last FM_OTHER/FM_PINNED page */
};

/*
 * Beyond the page states above, three kinds of memory are proven to be this
 * HLOS's own and touched by the CPU only, so they are dead the moment we jump
 * (only the sandbox, the stub page and its page tables live on, and those are
 * plain alloc_page()s, none of these kinds):
 *  - vmalloc: VM_ALLOC areas (VMAP kernel stacks, modules, percpu chunks,
 *    vmalloc buffers).  vmap()/dma_alloc_coherent()/ioremap areas are not
 *    VM_ALLOC and stay out: their pages may be a device's or another VM's.
 *  - the struct page array (vmemmap), translated with AT S1E1R;
 *  - the kernel image's text and rodata, [_stext, __init_begin).  Not
 *    data/bss: a driver may keep a static buffer a device still writes to.
 * Devices left running across the jump (display, DSPs) only DMA into
 * buffers they were given (dma-buf, dma_alloc_coherent, carveouts), none of
 * which is one of these.  Bit mask: 1 vmalloc, 2 memmap, 4 kernel image.
 */
static unsigned int full_mem_proven = 7;
module_param(full_mem_proven, uint, 0644);
MODULE_PARM_DESC(full_mem_proven, "also hand over 1 vmalloc, 2 memmap, 4 kernel image pages");

enum { FM_PV_VMALLOC, FM_PV_MEMMAP, FM_PV_KIMAGE, FM_PV_KINDS };

/*
 * The next system keeps this HLOS's SMMU contexts (AuxiliaryOS
 * arm_smmu.handoff=1 preserves the apps-smmu stream mappings and context
 * banks), so devices still running across the jump (DSPs, IPA, ...) go on
 * DMAing through our page tables.  Every page those tables reach, and the
 * table pages themselves (overwriting them would send DMA anywhere), stay
 * out of /memory and the probe list, whatever state the page is in: a freed
 * page can still be mapped (lazy IOVA flush).  Only apps-smmu is walked:
 * kgsl-smmu sits behind the GPU's power domain, which is off by now, and the
 * stopped GPU does no DMA.
 */
static unsigned int full_mem_smmu = 1;
module_param(full_mem_smmu, uint, 0644);
MODULE_PARM_DESC(full_mem_smmu, "keep out every page a live apps-smmu context can reach");

#define FM_SMMU_MAX	4
static struct { void __iomem *base; resource_size_t size; phys_addr_t phys; } fm_smmus[FM_SMMU_MAX];
static unsigned int fm_nsmmu;

/*
 * GIC ITS tables (device, collection, ... and the command queue) stay out
 * too: the next system disables and reprograms the ITS, and on the way the
 * ITS writes its cached entries back (seen on warsaw: the collection table
 * page changed under the reclaim pattern).  The ITTs cannot be found (their
 * pointers sit in device table entries of IMPLEMENTATION DEFINED format);
 * they are read on translation and only written by MAPTI commands.
 */
#define FM_ITS_MAX	4
static void __iomem *fm_its[FM_ITS_MAX];
static unsigned int fm_nits;

enum fm_class { FM_BUDDY, FM_LRU, FM_SLAB, FM_TABLE, FM_PROVEN, FM_PINNED, FM_OTHER };

/*
 * Probe list: with probe_list=1, exec also hands the next system every
 * page it kept out (other and pinned), as runs of one kind, in a buffer of
 * ours whose physical address goes in /chosen "kexec-lkm,probe-list" (u64)
 * with the entry count in "kexec-lkm,probe-count" (u32).  The next system
 * probes them (AuxiliaryOS fmprobe=): a page lent to another VM aborts
 * recoverably, a page a device still writes changes under a pattern.  The
 * kinds are in the uapi header (KEXEC_LKM_PROBE_*), probe_classes selects
 * them as a bit mask of 1 << kind.  Reserved is left out by default: a TZ
 * (xPU) protected page there would take an SError, not a recoverable abort.
 */
static unsigned int probe_list;
module_param(probe_list, uint, 0644);
MODULE_PARM_DESC(probe_list, "also pass the unproven pages for the next system to probe");
static unsigned int probe_classes = 0x3ff & ~BIT(KEXEC_LKM_PROBE_RESERVED) & ~BIT(KEXEC_LKM_PROBE_INVALID);
module_param(probe_classes, uint, 0644);
MODULE_PARM_DESC(probe_classes, "probe_list: kinds to pass, 1 << KEXEC_LKM_PROBE_*");

/* Pages never to list: the stub, its page tables, the list itself. */
static struct { unsigned long start, end; } fm_excl[3];

/* Proven kind of @pfn (and count it), or -1. */
static int fm_proven(struct fm_scan *sc, unsigned long pfn)
{
	unsigned long i = pfn - sc->pv_base;
	int k;

	if (i >= sc->pv_n || (sc->smmu && test_bit(i, sc->smmu)))
		return -1;
	for (k = 0; k < FM_PV_KINDS; k++)
		if (sc->pv[k] && test_bit(i, sc->pv[k]))
			break;
	switch (k) {
	case FM_PV_VMALLOC:	sc->st.proven_vmalloc += PAGE_SIZE; return k;
	case FM_PV_MEMMAP:	sc->st.proven_memmap += PAGE_SIZE; return k;
	case FM_PV_KIMAGE:	sc->st.proven_kimage += PAGE_SIZE; return k;
	}
	return -1;
}

static enum fm_class fm_classify(struct fm_scan *sc, unsigned long pfn)
{
	struct page *page;
	struct folio *folio;

	if (sc->buddy_left && sc->next_pfn == pfn) {
		sc->buddy_left--;
		return FM_BUDDY;
	}
	sc->buddy_left = 0;
	if (!pfn_valid(pfn)) {
		sc->sub = KEXEC_LKM_PROBE_INVALID;
		sc->st.other_invalid += PAGE_SIZE;
		return FM_OTHER;
	}
	page = pfn_to_page(pfn);
	if (PageBuddy(page)) {
		unsigned long order = page_private(page);

		if (order <= MAX_ORDER)
			sc->buddy_left = (1UL << order) - 1;
		return FM_BUDDY;
	}
	if (PageReserved(page)) {
		if (fm_proven(sc, pfn) >= 0)
			return FM_PROVEN;
		sc->sub = KEXEC_LKM_PROBE_RESERVED;
		sc->st.other_reserved += PAGE_SIZE;
		return FM_OTHER;
	}
	folio = page_folio(page);
	if (folio_test_slab(folio))
		return FM_SLAB;
	if (PageTable(page))
		return FM_TABLE;
	if (folio_test_lru(folio)) {
		if (folio_test_unevictable(folio) || folio_test_mlocked(folio) ||
		    folio_maybe_dma_pinned(folio)) {
			sc->sub = KEXEC_LKM_PROBE_PINNED;
			return FM_PINNED;
		}
		return FM_LRU;
	}
	if (fm_proven(sc, pfn) >= 0)
		return FM_PROVEN;
	/* Unproven: split for the statistics only. */
	if (folio_test_large(folio)) {	/* tail pages read refcount 0 */
		sc->sub = KEXEC_LKM_PROBE_COMPOUND;
		sc->st.other_compound += PAGE_SIZE;
	} else if (!page_ref_count(page)) {
		sc->sub = KEXEC_LKM_PROBE_REF0;
		sc->st.other_ref0 += PAGE_SIZE;
	} else if (page_has_type(page)) {
		sc->sub = KEXEC_LKM_PROBE_TYPED;
		sc->st.other_typed += PAGE_SIZE;
	} else if (folio_test_anon(folio)) {
		sc->sub = KEXEC_LKM_PROBE_ANON;
		sc->st.other_anon += PAGE_SIZE;
	} else if (folio->mapping) {
		sc->sub = KEXEC_LKM_PROBE_FILE;
		sc->st.other_file += PAGE_SIZE;
	} else {
		sc->sub = KEXEC_LKM_PROBE_KERNEL;
		sc->st.other_kernel += PAGE_SIZE;
	}
	return FM_OTHER;
}

static void fm_add(struct fm_scan *sc, u64 start, u64 end)
{
	if (sc->n && sc->r[sc->n - 1].end == start)
		sc->r[sc->n - 1].end = end;
	else if (sc->n < sc->cap)
		sc->r[sc->n++] = (struct fm_range){ start, end };
}

static void fm_pl_add(struct fm_scan *sc, unsigned long pfn, unsigned long n, unsigned int kind);

static void fm_run_close(struct fm_scan *sc)
{
	unsigned long n = sc->run_end - sc->run_start;
	unsigned int b = n < 4 ? 0 : n < 16 ? 1 : n < 64 ? 2 : n < 512 ? 3 : 4;

	if (n) {
		sc->st.fine_runs[b]++;
		sc->st.fine_bytes[b] += (u64)n << PAGE_SHIFT;
		if (n >= full_mem_min_pages) {
			fm_add(sc, PFN_PHYS(sc->run_start), PFN_PHYS(sc->run_end));
			sc->st.usable += (u64)n << PAGE_SHIFT;
		} else if (sc->pl && (probe_classes & BIT(KEXEC_LKM_PROBE_SAFE))) {
			/* too short for /memory: the next system folds it in with the probed pages */
			fm_pl_add(sc, sc->run_start, n, KEXEC_LKM_PROBE_SAFE);
		}
	}
	sc->run_start = sc->run_end = 0;
}

/* Safe pages [pfn, pfn + n): extend the open run or start a new one. */
static void fm_safe(struct fm_scan *sc, unsigned long pfn, unsigned long n)
{
	if (!sc->run_end || pfn != sc->run_end) {
		fm_run_close(sc);
		sc->run_start = pfn;
	}
	sc->run_end = pfn + n;
}

/* Append @n pages of @kind at @pfn to the probe list, merging with the last run. */
static void fm_pl_add(struct fm_scan *sc, unsigned long pfn, unsigned long n, unsigned int kind)
{
	struct fm_probe_ent *e = sc->pl_n ? &sc->pl[sc->pl_n - 1] : NULL;

	sc->pl_bytes += (u64)n << PAGE_SHIFT;
	if (e && e->kind == kind && e->pages + n <= U32_MAX &&
	    e->addr + ((u64)e->pages << PAGE_SHIFT) == PFN_PHYS(pfn)) {
		e->pages += n;
		return;
	}
	if (sc->pl_n == sc->pl_cap) {
		sc->pl_dropped += (u64)n << PAGE_SHIFT;
		return;
	}
	sc->pl[sc->pl_n++] = (struct fm_probe_ent){ .addr = PFN_PHYS(pfn), .pages = n, .kind = kind };
}

/* A kept-out page: add it to the probe list (sc->sub says which kind). */
static void fm_cand(struct fm_scan *sc, unsigned long pfn)
{
	unsigned int i;

	if (!sc->pl || !(probe_classes & BIT(sc->sub)))
		return;
	for (i = 0; i < ARRAY_SIZE(fm_excl); i++)
		if (pfn >= fm_excl[i].start && pfn < fm_excl[i].end)
			return;
	fm_pl_add(sc, pfn, 1, sc->sub);
}

static bool fm_smmu_reachable(struct fm_scan *sc, unsigned long pfn)
{
	unsigned long i = pfn - sc->pv_base;

	return sc->smmu && i < sc->pv_n && test_bit(i, sc->smmu);
}

static int fm_walk(unsigned long start_pfn, unsigned long nr_pages, void *arg)
{
	struct fm_scan *sc = arg;
	unsigned long end_pfn = start_pfn + nr_pages, pfn, blk;

	sc->st.ram += (u64)nr_pages << PAGE_SHIFT;
	for (blk = ALIGN_DOWN(start_pfn, FM_BLOCK_PAGES); blk < end_pfn; blk += FM_BLOCK_PAGES) {
		unsigned long first = max(blk, start_pfn);
		unsigned long last = min(blk + FM_BLOCK_PAGES, end_pfn);

		/* The sandbox holds the next kernel: ours, so safe, whatever it looks like. */
		if (first == blk && last == blk + FM_BLOCK_PAGES &&
		    in_sandbox(PFN_PHYS(blk), FM_BLOCK)) {
			/* ours whatever it looks like, but a device must not reach it */
			for (pfn = blk; pfn < blk + FM_BLOCK_PAGES; pfn++)
				if (fm_smmu_reachable(sc, pfn))
					sc->st.smmu_sandbox += PAGE_SIZE;
			fm_safe(sc, blk, FM_BLOCK_PAGES);
			sc->buddy_left = 0;
			continue;
		}
		for (pfn = first; pfn < last; pfn++) {
			enum fm_class c = fm_classify(sc, pfn);

			sc->next_pfn = pfn + 1;
			if (fm_smmu_reachable(sc, pfn)) {
				sc->st.smmu_kept += PAGE_SIZE;
				fm_run_close(sc);
				continue;
			}
			switch (c) {
			case FM_BUDDY:	sc->st.page_buddy += PAGE_SIZE; break;
			case FM_LRU:	sc->st.page_lru += PAGE_SIZE; break;
			case FM_SLAB:	sc->st.page_slab += PAGE_SIZE; break;
			case FM_TABLE:	sc->st.page_table += PAGE_SIZE; break;
			case FM_PROVEN:	break;	/* counted by kind in fm_proven() */
			case FM_PINNED:	sc->st.page_pinned += PAGE_SIZE; fm_run_close(sc); fm_cand(sc, pfn); continue;
			default:	sc->st.page_other += PAGE_SIZE; fm_run_close(sc); fm_cand(sc, pfn); continue;
			}
			fm_safe(sc, pfn, 1);
		}
		if (!(blk & 0x3ffff) && !irqs_disabled())
			cond_resched();
	}
	return 0;
}

static int fm_cmp_size_desc(const void *a, const void *b)
{
	const struct fm_range *x = a, *y = b;
	u64 sx = x->end - x->start, sy = y->end - y->start;

	return sx < sy ? 1 : sx > sy ? -1 : 0;
}

static int fm_cmp_addr(const void *a, const void *b)
{
	const struct fm_range *x = a, *y = b;

	return x->start < y->start ? -1 : x->start > y->start ? 1 : 0;
}

/* Sandbox chunks must survive the cap: the next kernel, initrd and DTB live there. */
static bool fm_has_chunk(const struct fm_range *r)
{
	unsigned int i;

	for (i = 0; i < nr_chunks; i++)
		if (chunks[i].phys < r->end && chunks[i].phys + chunks[i].size > r->start)
			return true;
	return false;
}

static int fm_span(unsigned long start_pfn, unsigned long nr_pages, void *arg)
{
	unsigned long *lim = arg;

	lim[0] = min(lim[0], start_pfn);
	lim[1] = max(lim[1], start_pfn + nr_pages);
	return 0;
}

static void fm_smmu_unmap(void);

static void fm_pv_free(struct fm_scan *sc)
{
	int k;

	for (k = 0; k < FM_PV_KINDS; k++) {
		kvfree(sc->pv[k]);
		sc->pv[k] = NULL;
	}
	kvfree(sc->smmu);
	sc->smmu = NULL;
	fm_smmu_unmap();
	sc->pv_n = 0;
}

static int fm_smmu_map(void);

/*
 * Bitmaps over System RAM PFNs: the proven kinds enabled in full_mem_proven
 * (failure only disables them) and the SMMU-reachable pages (failure is an
 * error with full_mem_smmu set: without it nothing is known to be safe).
 */
static __nocfi int fm_pv_alloc(struct fm_scan *sc)
{
	unsigned long lim[2] = { ULONG_MAX, 0 };
	int k;

	sym.walk_system_ram_range(0, PHYS_PFN(1ULL << 40), lim, fm_span);
	if (lim[1] <= lim[0])
		return -ENOENT;
	sc->pv_base = lim[0];
	sc->pv_n = lim[1] - lim[0];
	if (full_mem_smmu) {
		sc->smmu = kvzalloc(BITS_TO_LONGS(sc->pv_n) * sizeof(long), GFP_KERNEL);
		if (!sc->smmu || fm_smmu_map()) {
			pr_err("full-mem: cannot prepare the SMMU walk\n");
			fm_pv_free(sc);
			return -ENOMEM;
		}
	}
	if (!full_mem_proven)
		return 0;
	for (k = 0; k < FM_PV_KINDS; k++) {
		if (!(full_mem_proven & BIT(k)))
			continue;
		sc->pv[k] = kvzalloc(BITS_TO_LONGS(sc->pv_n) * sizeof(long), GFP_KERNEL);
		if (!sc->pv[k]) {
			pr_err("full-mem: no memory for the proven-page bitmaps\n");
			for (k = 0; k < FM_PV_KINDS; k++) {
				kvfree(sc->pv[k]);
				sc->pv[k] = NULL;
			}
			return 0;
		}
	}
	return 0;
}

static void fm_pv_mark(struct fm_scan *sc, int k, unsigned long pfn)
{
	unsigned long i = pfn - sc->pv_base;

	if (i < sc->pv_n)
		__set_bit(i, sc->pv[k]);
}

/* Stage-1 translation of a kernel VA by the MMU itself (works for vmemmap's block maps). */
static unsigned long kva_to_pfn(unsigned long va)
{
	unsigned long flags;
	u64 par;

	local_irq_save(flags);
	asm volatile("at s1e1r, %0" : : "r"(va));
	isb();
	par = read_sysreg_par();
	local_irq_restore(flags);
	if (par & SYS_PAR_EL1_F)
		return ULONG_MAX;
	return PHYS_PFN(par & GENMASK_ULL(47, PAGE_SHIFT));
}

static int fm_mark_memmap(unsigned long start_pfn, unsigned long nr_pages, void *arg)
{
	struct fm_scan *sc = arg;
	unsigned long va = (unsigned long)pfn_to_page(start_pfn) & PAGE_MASK;
	unsigned long end = (unsigned long)(pfn_to_page(start_pfn + nr_pages - 1) + 1);

	for (; va < end; va += PAGE_SIZE)
		fm_pv_mark(sc, FM_PV_MEMMAP, kva_to_pfn(va));
	return 0;
}

#define FM_VM_EXCLUDE	(VM_IOREMAP | VM_MAP | VM_DMA_COHERENT | VM_UNINITIALIZED | VM_MAP_PUT_PAGES)

static void fm_mark_vmalloc(struct fm_scan *sc)
{
	struct vmap_area *va;

	spin_lock(sym.vmap_area_lock);
	list_for_each_entry(va, sym.vmap_area_list, list) {
		struct vm_struct *vm = va->vm;	/* NULL for vm_map_ram areas */
		unsigned long addr, end;
		unsigned int i;

		if (!vm || !(vm->flags & VM_ALLOC) || (vm->flags & FM_VM_EXCLUDE))
			continue;
		if (vm->pages) {
			for (i = 0; i < vm->nr_pages; i++)
				if (vm->pages[i])
					fm_pv_mark(sc, FM_PV_VMALLOC, page_to_pfn(vm->pages[i]));
			continue;
		}
		/* percpu chunks map their pages themselves, no pages array */
		end = (unsigned long)vm->addr + get_vm_area_size(vm);
		for (addr = (unsigned long)vm->addr; addr < end; addr += PAGE_SIZE) {
			struct page *page = vmalloc_to_page((void *)addr);

			if (page)
				fm_pv_mark(sc, FM_PV_VMALLOC, page_to_pfn(page));
		}
	}
	spin_unlock(sym.vmap_area_lock);
}

static int fm_smmu_map(void)
{
	struct device_node *np;
	struct resource res;

	if (fm_nsmmu)
		return 0;
	for_each_compatible_node(np, NULL, "qcom,qsmmu-v500") {
		if (!of_device_is_available(np) || of_address_to_resource(np, 0, &res))
			continue;
		if (strstr(np->name, "kgsl"))
			continue;
		if (fm_nsmmu == FM_SMMU_MAX) {
			of_node_put(np);
			break;
		}
		fm_smmus[fm_nsmmu].base = ioremap(res.start, resource_size(&res));
		if (!fm_smmus[fm_nsmmu].base) {
			of_node_put(np);
			fm_smmu_unmap();
			return -ENOMEM;
		}
		fm_smmus[fm_nsmmu].size = resource_size(&res);
		fm_smmus[fm_nsmmu].phys = res.start;
		fm_nsmmu++;
	}
	if (!fm_nsmmu) {
		pr_err("full-mem: no apps-smmu found\n");
		return -ENODEV;
	}
	for_each_compatible_node(np, NULL, "arm,gic-v3-its") {
		if (!of_device_is_available(np) || of_address_to_resource(np, 0, &res))
			continue;
		if (fm_nits == FM_ITS_MAX) {
			of_node_put(np);
			break;
		}
		fm_its[fm_nits] = ioremap(res.start, SZ_64K);
		if (!fm_its[fm_nits]) {
			of_node_put(np);
			fm_smmu_unmap();
			return -ENOMEM;
		}
		fm_nits++;
	}
	return 0;
}

static void fm_smmu_unmap(void)
{
	while (fm_nits) {
		fm_nits--;
		iounmap(fm_its[fm_nits]);
		fm_its[fm_nits] = NULL;
	}
	while (fm_nsmmu) {
		fm_nsmmu--;
		iounmap(fm_smmus[fm_nsmmu].base);
		fm_smmus[fm_nsmmu].base = NULL;
	}
}

static __nocfi int call_page_is_ram(unsigned long pfn)
{
	return sym.page_is_ram(pfn);
}

static void fm_smmu_mark(struct fm_scan *sc, unsigned long pfn, unsigned long n)
{
	unsigned long i = pfn - sc->pv_base;

	if (i >= sc->pv_n)
		return;
	bitmap_set(sc->smmu, i, min(n, sc->pv_n - i));
}

#define FM_LPAE_OA	GENMASK_ULL(47, 12)

/* One LPAE (4K granule) table at @level, covering addresses whose bits below
 * @lvl_shift..., @entries entries; table pages and leaf outputs are marked. */
static void fm_smmu_walk(struct fm_scan *sc, u64 table, int level, unsigned int entries)
{
	unsigned long pfn = PHYS_PFN(table);
	const u64 *t;
	unsigned int i;

	fm_smmu_mark(sc, pfn, 1);
	sc->st.smmu_tables++;
	if (!pfn_valid(pfn) || !call_page_is_ram(pfn)) {
		sc->st.smmu_unreadable++;	/* not in the linear map: its outputs stay unknown */
		return;
	}
	t = (const u64 *)phys_to_virt(table & PAGE_MASK) + ((table & ~PAGE_MASK) / 8);
	for (i = 0; i < entries; i++) {
		u64 d = READ_ONCE(t[i]);
		unsigned int shift = 39 - 9 * level;

		if (!(d & 1))
			continue;
		if (level < 3 && (d & 2)) {
			fm_smmu_walk(sc, d & FM_LPAE_OA, level + 1, 512);
			continue;
		}
		if (level == 3 && !(d & 2))
			continue;	/* reserved encoding */
		if (level == 0)
			continue;	/* no level 0 blocks with 4K */
		fm_smmu_mark(sc, PHYS_PFN(d & FM_LPAE_OA & ~((1ULL << shift) - 1)), 1UL << (shift - PAGE_SHIFT));
	}
}

/* Walk one TTBR: @va_bits of input address, 4K granule only. */
static void fm_smmu_ttbr(struct fm_scan *sc, u64 ttbr, unsigned int va_bits)
{
	int level = va_bits > 39 ? 0 : va_bits > 30 ? 1 : va_bits > 21 ? 2 : 3;
	unsigned int shift = 39 - 9 * level;
	unsigned int entries = 1U << min(9U, va_bits - shift);

	if (!(ttbr & FM_LPAE_OA) && !(ttbr & GENMASK_ULL(11, 4)))
		return;
	fm_smmu_walk(sc, ttbr & GENMASK_ULL(47, 4), level, entries);
}

#define GITS_CTLR	0x0
#define GITS_CBASER	0x80
#define GITS_BASER(n)	(0x100 + 8 * (n))
#define GITS_ADDR	GENMASK_ULL(47, 12)

static void fm_its_mark(struct fm_scan *sc, u64 phys, u64 bytes)
{
	unsigned long before = sc->smmu ? bitmap_weight(sc->smmu, sc->pv_n) : 0;

	fm_smmu_mark(sc, PHYS_PFN(phys), PHYS_PFN(PAGE_ALIGN(bytes)));
	sc->st.its_bytes += (u64)(bitmap_weight(sc->smmu, sc->pv_n) - before) << PAGE_SHIFT;
}

static void fm_its_scan_one(struct fm_scan *sc, void __iomem *base)
{
	u64 cbaser = readq_relaxed(base + GITS_CBASER);
	unsigned int n;

	if (cbaser & BIT_ULL(63))
		fm_its_mark(sc, cbaser & GITS_ADDR, ((cbaser & 0xff) + 1) * SZ_4K);
	for (n = 0; n < 8; n++) {
		u64 baser = readq_relaxed(base + GITS_BASER(n));
		static const unsigned long psz_tab[4] = { SZ_4K, SZ_16K, SZ_64K, SZ_64K };
		unsigned long psz = psz_tab[(baser >> 8) & 3];
		u64 table = baser & GITS_ADDR & ~((u64)psz - 1);
		u64 bytes = ((baser & 0xff) + 1) * psz;

		if (!(baser & BIT_ULL(63)) || !((baser >> 56) & 7))
			continue;
		fm_its_mark(sc, table, bytes);
		sc->st.its_tables++;
		if (baser & BIT_ULL(62)) {	/* indirect: level 2 pages hang off 8-byte entries */
			unsigned long pfn = PHYS_PFN(table);
			const u64 *l1;
			u64 i;

			if (!pfn_valid(pfn) || !call_page_is_ram(pfn)) {
				sc->st.smmu_unreadable++;
				continue;
			}
			l1 = phys_to_virt(table);
			for (i = 0; i < bytes / 8; i++) {
				u64 e = READ_ONCE(l1[i]);

				if (e & BIT_ULL(63))
					fm_its_mark(sc, e & GENMASK_ULL(51, 12) & ~((u64)psz - 1), psz);
			}
		}
	}
}

#define SMMU_GR0_IDR0	0x20
#define SMMU_GR0_IDR1	0x24
#define SMMU_GR0_SMR(n)	(0x800 + 4 * (n))
#define SMMU_GR0_S2CR(n)	(0xc00 + 4 * (n))
#define SMMU_GR1_CBA2R(n)	(0x800 + 4 * (n))
#define SMMU_CB_SCTLR	0x0
#define SMMU_CB_TTBR0	0x20
#define SMMU_CB_TTBR1	0x28
#define SMMU_CB_TCR	0x30

static void fm_smmu_scan_one(struct fm_scan *sc, void __iomem *base, resource_size_t size)
{
	u32 idr0 = readl_relaxed(base + SMMU_GR0_IDR0);
	u32 idr1 = readl_relaxed(base + SMMU_GR0_IDR1);
	unsigned long pgsz = idr1 & BIT(31) ? SZ_64K : SZ_4K;
	unsigned int npage = 1U << (((idr1 >> 28) & 7) + 1);
	unsigned int ncb = idr1 & 0xff, nsmr = idr0 & 0xff, n;

	/* A stream in bypass reaches every page through our stage-2. */
	for (n = 0; n < nsmr; n++) {
		u32 smr = readl_relaxed(base + SMMU_GR0_SMR(n));
		u32 s2cr = readl_relaxed(base + SMMU_GR0_S2CR(n));

		if ((smr & BIT(31)) && ((s2cr >> 16) & 3) == 1) {
			sc->st.smmu_bypass++;
			pr_emerg("full-mem: SMMU stream %#x mask %#x in bypass\n", smr & 0xffff, (smr >> 16) & 0x7fff);
		}
	}
	for (n = 0; n < ncb; n++) {
		void __iomem *cb = base + (unsigned long)(npage + n) * pgsz;
		u32 sctlr, tcr, cba2r;
		bool va64;

		if ((unsigned long)(npage + n + 1) * pgsz > size)
			break;
		sctlr = readl_relaxed(cb + SMMU_CB_SCTLR);
		if (!(sctlr & 1))
			continue;	/* translation off: faults or bypasses per S2CR */
		sc->st.smmu_cbs++;
		tcr = readl_relaxed(cb + SMMU_CB_TCR);
		cba2r = readl_relaxed(base + pgsz + SMMU_GR1_CBA2R(n));
		va64 = cba2r & 1;
		if (va64) {
			/* AArch64: TG0 0 = 4K, TG1 2 = 4K */
			if (!(tcr & BIT(7))) {
				if (((tcr >> 14) & 3) == 0)
					fm_smmu_ttbr(sc, readq_relaxed(cb + SMMU_CB_TTBR0), 64 - (tcr & 0x3f));
				else
					sc->st.smmu_unreadable++;
			}
			if (!(tcr & BIT(23))) {
				if (((tcr >> 30) & 3) == 2)
					fm_smmu_ttbr(sc, readq_relaxed(cb + SMMU_CB_TTBR1), 64 - ((tcr >> 16) & 0x3f));
				else
					sc->st.smmu_unreadable++;
			}
		} else {
			/* AArch32 LPAE: 4K granule, T0SZ/T1SZ are 3 bits */
			if (!(tcr & BIT(7)))
				fm_smmu_ttbr(sc, readq_relaxed(cb + SMMU_CB_TTBR0), 32 - (tcr & 7));
			if (!(tcr & BIT(23)))
				fm_smmu_ttbr(sc, readq_relaxed(cb + SMMU_CB_TTBR1), 32 - ((tcr >> 16) & 7));
		}
	}
}

/* Fill the proven-page bitmaps from the current state (right before the scan). */
static __nocfi void fm_pv_mark_all(struct fm_scan *sc)
{
	unsigned long va;
	int k;

	for (k = 0; k < FM_PV_KINDS; k++)
		if (sc->pv[k])
			bitmap_zero(sc->pv[k], sc->pv_n);
	if (sc->smmu) {
		unsigned int i;

		bitmap_zero(sc->smmu, sc->pv_n);
		for (i = 0; i < fm_nsmmu; i++)
			fm_smmu_scan_one(sc, fm_smmus[i].base, fm_smmus[i].size);
		for (i = 0; i < fm_nits; i++)
			fm_its_scan_one(sc, fm_its[i]);
		/* tables shared between contexts are walked more than once: count the union */
		sc->st.smmu_reach = (u64)bitmap_weight(sc->smmu, sc->pv_n) << PAGE_SHIFT;
	}
	if (sc->pv[FM_PV_VMALLOC] && sym.vmap_area_list && sym.vmap_area_lock)
		fm_mark_vmalloc(sc);
	if (sc->pv[FM_PV_MEMMAP])
		sym.walk_system_ram_range(0, PHYS_PFN(1ULL << 40), sc, fm_mark_memmap);
	if (sc->pv[FM_PV_KIMAGE] && sym.kimg_start && sym.kimg_end > sym.kimg_start)
		for (va = sym.kimg_start & PAGE_MASK; va < sym.kimg_end; va += PAGE_SIZE)
			fm_pv_mark(sc, FM_PV_KIMAGE, PHYS_PFN(va - kimage_voffset));
}

/* Scan into @sc (caller provides sc->r / sc->cap); then keep the largest FM_DTB_RANGES. */
static __nocfi void fm_scan(struct fm_scan *sc)
{
	unsigned int i, keep = 0;

	memset(&sc->st, 0, sizeof(sc->st));
	sc->n = 0;
	sc->buddy_left = 0;
	sc->next_pfn = 0;
	sc->run_start = sc->run_end = 0;
	sc->pl_n = 0;
	sc->pl_bytes = sc->pl_dropped = 0;
	if (sc->pv_n)
		fm_pv_mark_all(sc);
	sym.walk_system_ram_range(0, PHYS_PFN(1ULL << 40), sc, fm_walk);	/* every System RAM resource */
	fm_run_close(sc);
	sc->st.ranges = sc->n;
	sc->st.probe_entries = sc->pl_n;
	sc->st.probe_bytes = sc->pl_bytes;
	sc->st.probe_dropped = sc->pl_dropped;
	if (sc->n > FM_DTB_RANGES) {
		/* Ranges holding the sandbox first, then by size. */
		for (i = 0; i < sc->n; i++)
			if (fm_has_chunk(&sc->r[i]))
				swap(sc->r[i], sc->r[keep++]);
		sort(sc->r + keep, sc->n - keep, sizeof(*sc->r), fm_cmp_size_desc, NULL);
		sc->n = FM_DTB_RANGES;
	}
	sort(sc->r, sc->n, sizeof(*sc->r), fm_cmp_addr, NULL);
	for (i = 0; i < sc->n; i++)
		sc->st.kept += sc->r[i].end - sc->r[i].start;
	sc->st.kept_ranges = sc->n;
}

static __nocfi int fm_write_dtb(struct fm_scan *sc)
{
	void *fdt = phys_to_virt(boot_dtb);
	fdt64_t *reg;
	int node, ret;
	unsigned int i;

	if (sym.fdt_check_header(fdt))
		return -EINVAL;
	if (sym.fdt_address_cells(fdt, 0) != 2 || sym.fdt_size_cells(fdt, 0) != 2)
		return -EOPNOTSUPP;
	node = sym.fdt_node_offset_by_prop_value(fdt, -1, "device_type", "memory", 7);
	if (node < 0)
		return -ENOENT;
	/* Reuse the scan array: fdt64 pairs fit over the ranges in place. */
	reg = (fdt64_t *)sc->r;
	for (i = 0; i < sc->n; i++) {
		u64 start = sc->r[i].start, size = sc->r[i].end - sc->r[i].start;

		reg[2 * i] = cpu_to_fdt64(start);
		reg[2 * i + 1] = cpu_to_fdt64(size);
	}
	ret = sym.fdt_setprop(fdt, node, "reg", reg, sc->n * 2 * sizeof(fdt64_t));
	if (ret)
		return -ENOSPC;
	if (sc->pl && sc->pl_n && sym.fdt_path_offset) {
		fdt64_t phys = cpu_to_fdt64(virt_to_phys(sc->pl));
		fdt32_t count = cpu_to_fdt32(sc->pl_n);

		node = sym.fdt_path_offset(fdt, "/chosen");
		if (node < 0 ||
		    sym.fdt_setprop(fdt, node, "kexec-lkm,probe-list", &phys, sizeof(phys)) ||
		    sym.fdt_setprop(fdt, node, "kexec-lkm,probe-count", &count, sizeof(count)))
			pr_emerg("full-mem: cannot write the probe list to /chosen\n");
	}
	return 0;
}

/* Physically contiguous (the next system reads it by address), largest that fits. */
static void fm_pl_alloc(struct fm_scan *sc)
{
	unsigned int order;
	struct page *p = NULL;

	if (!probe_list)
		return;
	for (order = 9; order >= 4 && !p; order--)
		p = alloc_pages(GFP_KERNEL | __GFP_NOWARN | __GFP_ZERO, order);
	if (!p) {
		pr_err("full-mem: no memory for the probe list\n");
		return;
	}
	order++;
	sc->pl = page_address(p);
	sc->pl_order = order;
	sc->pl_cap = (PAGE_SIZE << order) / sizeof(*sc->pl);
	fm_excl[2].start = page_to_pfn(p);
	fm_excl[2].end = page_to_pfn(p) + (1UL << order);
}

static void fm_pl_free(struct fm_scan *sc)
{
	if (sc->pl)
		free_pages((unsigned long)sc->pl, sc->pl_order);
	sc->pl = NULL;
	fm_excl[2].start = fm_excl[2].end = 0;
}

static void fm_print(const struct kexec_lkm_memscan *st, const char *what)
{
	pr_emerg("full-mem %s: proven vmalloc %llu memmap %llu kimage %llu MiB\n", what,
		 st->proven_vmalloc >> 20, st->proven_memmap >> 20, st->proven_kimage >> 20);
	pr_emerg("full-mem %s: GIC ITS %u tables, %llu KiB kept out\n", what,
		 st->its_tables, st->its_bytes >> 10);
	pr_emerg("full-mem %s: SMMU %u contexts, %u tables (%u unreadable), %u bypass streams; reach %llu MiB, kept out %llu MiB, in sandbox %llu KiB\n",
		 what, st->smmu_cbs, st->smmu_tables, st->smmu_unreadable, st->smmu_bypass,
		 st->smmu_reach >> 20, st->smmu_kept >> 20, st->smmu_sandbox >> 10);
	if (st->probe_entries || st->probe_bytes)
		pr_emerg("full-mem %s: probe list %u entries, %llu MiB (dropped %llu MiB)\n", what,
			 st->probe_entries, st->probe_bytes >> 20, st->probe_dropped >> 20);
	pr_emerg("full-mem %s: RAM %llu MiB; buddy %llu lru %llu slab %llu pgtable %llu, kept out: pinned %llu other %llu MiB; usable %llu MiB in %u ranges, described %llu MiB in %u\n",
		 what, st->ram >> 20, st->page_buddy >> 20, st->page_lru >> 20,
		 st->page_slab >> 20, st->page_table >> 20, st->page_pinned >> 20,
		 st->page_other >> 20, st->usable >> 20, st->ranges, st->kept >> 20,
		 st->kept_ranges);
}

static int fm_memscan(struct kexec_lkm_memscan *out)
{
	struct fm_scan sc = { .cap = FM_MAX_RANGES };
	int ret;

	sc.r = kvmalloc_array(sc.cap, sizeof(*sc.r), GFP_KERNEL);
	if (!sc.r)
		return -ENOMEM;
	ret = fm_pv_alloc(&sc);
	if (ret)
		pr_err("full-mem dry run: bitmaps/SMMU unavailable (%d), results not safe\n", ret);
	fm_pl_alloc(&sc);
	call_drain_all_pages();
	fm_scan(&sc);
	fm_print(&sc.st, "dry run");
	*out = sc.st;
	fm_pl_free(&sc);
	fm_pv_free(&sc);
	kvfree(sc.r);
	return 0;
}

static int __nocfi kexec_lkm_exec(u32 flags)
{
	struct page *stub_page, *pt_pages;
	size_t stub_len = kexec_lkm_stub_end - kexec_lkm_stub_start;
	u64 stub_phys, ttbr, tcr;
	unsigned int i, sleep_flags;
	struct fm_scan fm = {};
	int ret;

	if (!nr_chunks || !boot_entry || !boot_dtb)
		return -ENOEXEC;
	if (!in_sandbox(boot_entry, 64) || !in_sandbox(boot_dtb, 64))
		return -ERANGE;
	if (stub_len > PAGE_SIZE)
		return -E2BIG;
	fm.cap = FM_MAX_RANGES;
	fm.r = kvmalloc_array(fm.cap, sizeof(*fm.r), GFP_KERNEL);
	if (!fm.r)
		return -ENOMEM;
	ret = fm_pv_alloc(&fm);
	if (ret) {
		kvfree(fm.r);
		return ret;
	}
	fm_pl_alloc(&fm);
	stub_page = alloc_page(GFP_KERNEL);
	pt_pages = alloc_pages(GFP_KERNEL | __GFP_ZERO, 1);
	if (!stub_page || !pt_pages) {
		ret = -ENOMEM;
		goto fail;
	}
	memcpy(page_address(stub_page), kexec_lkm_stub_start, stub_len);
	stub_phys = page_to_phys(stub_page);
	fm_excl[0].start = page_to_pfn(stub_page);
	fm_excl[0].end = fm_excl[0].start + 1;
	fm_excl[1].start = page_to_pfn(pt_pages);
	fm_excl[1].end = fm_excl[1].start + 2;
	ret = build_idmap(page_address(pt_pages), page_to_phys(pt_pages), stub_phys, &ttbr);
	if (ret)
		goto fail;

	pr_emerg("exec: entry=%llx dtb=%llx stub=%llx ttbr0=%llx flags=%x\n",
		 boot_entry, boot_dtb, stub_phys, ttbr, flags);
	crumb(CRUMB_EXEC, boot_entry, boot_dtb);


	/* Run the rest on CPU0, which machine_shutdown() keeps (reboot_cpu). */
	ret = set_cpus_allowed_ptr(current, cpumask_of(0));
	if (ret) {
		pr_err("cannot migrate to CPU0: %d\n", ret);
		goto fail;
	}

	/*
	 * Userspace keeps running while devices shut down; once UFS is off, init
	 * faulting in an erofs page gets SIGBUS and the kernel panics ("Attempted
	 * to kill init", seen on the first P2 run).  Freeze it first.
	 */
	sleep_flags = call_lock_system_sleep();	/* as the suspend path does (not exported) */
	for (i = 0; i < 50; i++) {
		/*
		 * Android's suspend daemon keeps wakeup_count armed, so any wakeup
		 * event aborts the freezer within milliseconds.  Disarm it (it is
		 * re-armed by the next write to /sys/power/wakeup_count).
		 */
		*sym.events_check_enabled = false;
		ret = call_int(sym.freeze_processes);
		pr_emerg("freeze_processes: %d (try %u)\n", ret, i + 1);
		if (!ret)
			break;
		/* freeze_processes() thaws by itself on failure. */
		msleep(100);
	}
	crumb(CRUMB_FROZEN, ret, i);
	if (ret) {
		call_unlock_system_sleep(sleep_flags);
		goto fail;
	}
	if (exec_reason >= 0) {
		/* Before device_shutdown(): the SPMI controller goes away with it. */
		u32 v = exec_reason;
		int r = reboot_reason(&v);

		pr_emerg("restart reason set to %#x: %d\n", v, r);
	}

	/* ---- point of no return ---- */
	skip_scm_shutdown(false);
	skip_kept_shutdowns(false);
	check_platform_drivers(true);
	if (!(flags & KEXEC_LKM_F_NO_DEV_SHUTDOWN)) {
		if (flags & KEXEC_LKM_F_NOTIFIERS) {
			call_kernel_restart_prepare();
		} else {
			system_state = SYSTEM_RESTART;
			call_void(sym.device_shutdown);
		}
	}
	pr_emerg("devices shut down\n");
	crumb(CRUMB_DEV_DOWN, 0, 0);
	call_drain_all_pages();	/* per-CPU free lists back to buddy while CPUs are up */
	call_void(sym.syscore_shutdown);
	pr_emerg("syscore shut down\n");
	crumb(CRUMB_SYSCORE_DOWN, 0, 0);
	call_void(sym.machine_shutdown);
	pr_emerg("machine_shutdown done, %u CPU(s) online\n", num_online_cpus());
	crumb(CRUMB_CPUS_DOWN, num_online_cpus(), raw_smp_processor_id());

	{
		u64 r0, r1 = 0, r2 = 0;

		r0 = gh_smc(GH_WDT_CONTROL, 2, 0);		/* disable */
		if (wdt_bite_ms) {
			/* As xper5's diagnostic timer: bark 2 s before the bite, then pet once. */
			r1 = gh_smc(GH_WDT_SET_TIME,
				    wdt_bite_ms > 4000 ? wdt_bite_ms - 2000 : wdt_bite_ms / 2,
				    wdt_bite_ms);
			r2 = gh_smc(GH_WDT_CONTROL, 3, 0);	/* enable */
			gh_smc(GH_WDT_PING, 0, 0);
		}
		pr_emerg("gunyah wdt: %s (bite %u ms), smc ret %lld/%lld/%lld\n",
			 wdt_bite_ms ? "armed" : "disabled", wdt_bite_ms,
			 (s64)r0, (s64)r1, (s64)r2);
		crumb(CRUMB_WDT, r0, wdt_bite_ms ? r2 : 0);
	}
	if (num_online_cpus() != 1 || raw_smp_processor_id() != 0) {
		/*
		 * Not safe to jump.  Do not emergency_restart(): a normal reset
		 * wipes pstore on warsaw.  Spin and let the watchdog bite.
		 */
		pr_emerg("secondary CPUs still online (%u) or not on CPU0 (%d), waiting for the watchdog\n",
			 num_online_cpus(), raw_smp_processor_id());
		crumb(CRUMB_CPUS_STUCK, num_online_cpus(), raw_smp_processor_id());
		local_irq_disable();
		for (;;)
			cpu_relax();
	}
	/* One CPU left, nothing else allocates: the page states are final. */
	fm_scan(&fm);
	ret = fm_write_dtb(&fm);
	fm_print(&fm.st, ret ? "FAILED, sandbox only" : "/memory");
	if (ret)	/* past the point of no return: the loader's sandbox /memory stays */
		pr_emerg("full-mem: DTB update failed (%d), the next system gets the sandbox only\n", ret);
	pr_emerg("bye\n");
	local_irq_disable();
	asm volatile("msr daifset, #0xf" : : : "memory");

	/* Nothing dirty may remain for the sandbox once caches go off. */
	for (i = 0; i < nr_chunks; i++) {
		unsigned long va = (unsigned long)phys_to_virt(chunks[i].phys);

		dcache_civac(va, va + chunks[i].size);
	}
	dcache_civac((unsigned long)page_address(stub_page),
		     (unsigned long)page_address(stub_page) + PAGE_SIZE);
	dcache_civac((unsigned long)page_address(pt_pages),
		     (unsigned long)page_address(pt_pages) + 2 * PAGE_SIZE);
	if (fm.pl)
		dcache_civac((unsigned long)fm.pl, (unsigned long)fm.pl + (PAGE_SIZE << fm.pl_order));
	asm volatile("ic iallu" : : : "memory");
	dsb(sy);
	isb();
	crumb(CRUMB_FLUSHED, 0, 0);

	tcr = read_sysreg(tcr_el1);
	if (tcr & TCR_EPD0_MASK) {
		write_sysreg(tcr & ~TCR_EPD0_MASK, tcr_el1);
		isb();
	}
	write_sysreg(ttbr, ttbr0_el1);
	isb();
	asm volatile("dsb nshst; tlbi vmalle1; dsb nsh; isb" : : : "memory");
	crumb(CRUMB_JUMP, stub_phys, boot_entry);

	{
		register u64 x0 asm("x0") = boot_entry;
		register u64 x1 asm("x1") = boot_dtb;

		asm volatile("br %2" : : "r"(x0), "r"(x1), "r"(stub_phys) : "memory");
	}
	unreachable();

fail:
	fm_pl_free(&fm);
	fm_pv_free(&fm);
	kvfree(fm.r);
	if (stub_page)
		__free_page(stub_page);
	if (pt_pages)
		__free_pages(pt_pages, 1);
	return ret;
}

/* ---------------------------------------------------------------------- */
/* Device                                                                 */

static long kexec_lkm_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	void __user *uarg = (void __user *)arg;
	long ret;

	if (!capable(CAP_SYS_BOOT))
		return -EPERM;

	mutex_lock(&state_lock);
	switch (cmd) {
	case KEXEC_LKM_IOC_ALLOC: {
		struct kexec_lkm_alloc a;

		ret = copy_from_user(&a, uarg, sizeof(a)) ? -EFAULT :
		      sandbox_alloc(a.total, a.max_chunk);
		break;
	}
	case KEXEC_LKM_IOC_FREE:
		sandbox_free();
		ret = 0;
		break;
	case KEXEC_LKM_IOC_INFO: {
		struct kexec_lkm_info info = {
			.nr_chunks = nr_chunks,
			.entry = boot_entry,
			.dtb = boot_dtb,
		};

		memcpy(info.chunks, chunks, sizeof(chunks[0]) * nr_chunks);
		ret = copy_to_user(uarg, &info, sizeof(info)) ? -EFAULT : 0;
		break;
	}
	case KEXEC_LKM_IOC_WRITE:
	case KEXEC_LKM_IOC_READ: {
		struct kexec_lkm_segment seg;

		ret = copy_from_user(&seg, uarg, sizeof(seg)) ? -EFAULT :
		      sandbox_copy(&seg, cmd == KEXEC_LKM_IOC_WRITE);
		break;
	}
	case KEXEC_LKM_IOC_SET_BOOT: {
		struct kexec_lkm_boot b;

		if (copy_from_user(&b, uarg, sizeof(b))) {
			ret = -EFAULT;
		} else if (!in_sandbox(b.entry, 64) || !in_sandbox(b.dtb, 64) ||
			   (b.entry & (SZ_4K - 1)) || (b.dtb & 7)) {
			ret = -ERANGE;
		} else {
			boot_entry = b.entry;
			boot_dtb = b.dtb;
			ret = 0;
		}
		break;
	}
	case KEXEC_LKM_IOC_EXEC: {
		u32 flags;

		ret = get_user(flags, (u32 __user *)uarg) ? -EFAULT : kexec_lkm_exec(flags);
		break;
	}
	case KEXEC_LKM_IOC_MEMSCAN: {
		struct kexec_lkm_memscan st;

		ret = fm_memscan(&st);
		if (!ret && copy_to_user(uarg, &st, sizeof(st)))
			ret = -EFAULT;
		break;
	}
	case KEXEC_LKM_IOC_IMEM_READ: {
		u64 ubuf;
		void __iomem *imem;
		u8 *tmp;

		if (get_user(ubuf, (u64 __user *)uarg)) {
			ret = -EFAULT;
			break;
		}
		imem = ioremap(KEXEC_LKM_IMEM_BASE, KEXEC_LKM_IMEM_SIZE);
		tmp = kmalloc(KEXEC_LKM_IMEM_SIZE, GFP_KERNEL);
		if (!imem || !tmp) {
			ret = -ENOMEM;
		} else {
			memcpy_fromio(tmp, imem, KEXEC_LKM_IMEM_SIZE);
			ret = copy_to_user(u64_to_user_ptr(ubuf), tmp, KEXEC_LKM_IMEM_SIZE) ?
			      -EFAULT : 0;
		}
		kfree(tmp);
		if (imem)
			iounmap(imem);
		break;
	}
	case KEXEC_LKM_IOC_REBOOT_REASON: {
		u32 v;

		if (get_user(v, (u32 __user *)uarg)) {
			ret = -EFAULT;
			break;
		}
		ret = reboot_reason(&v);
		pr_info("reboot reason -> %#x (%ld)\n", v, ret);
		if (!ret && put_user(v, (u32 __user *)uarg))
			ret = -EFAULT;
		break;
	}
	default:
		ret = -ENOTTY;
	}
	mutex_unlock(&state_lock);
	return ret;
}

static const struct file_operations kexec_lkm_fops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = kexec_lkm_ioctl,
	.compat_ioctl = kexec_lkm_ioctl,
};

static struct miscdevice kexec_lkm_dev = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "kexec_lkm",
	.fops = &kexec_lkm_fops,
	.mode = 0600,
};

static int __init kexec_lkm_init(void)
{
	int ret = resolve_symbols();

	if (ret)
		return ret;
	skip_scm_shutdown(true);
	skip_kept_shutdowns(true);
	check_platform_drivers(false);
	imem = ioremap(KEXEC_LKM_IMEM_BASE, KEXEC_LKM_IMEM_SIZE);
	ret = misc_register(&kexec_lkm_dev);
	if (ret && imem)
		iounmap(imem);
	if (!ret)
		pr_info("ready, stub %zu bytes, tcr_el1=%llx\n",
			(size_t)(kexec_lkm_stub_end - kexec_lkm_stub_start),
			read_sysreg(tcr_el1));
	return ret;
}

static void __exit kexec_lkm_exit(void)
{
	misc_deregister(&kexec_lkm_dev);
	if (imem)
		iounmap(imem);
	mutex_lock(&state_lock);
	sandbox_free();
	mutex_unlock(&state_lock);
}

module_init(kexec_lkm_init);
module_exit(kexec_lkm_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("kexec as a loadable module (sandboxed, Gunyah EL1)");
