/* SPDX-License-Identifier: GPL-2.0-only WITH Linux-syscall-note */
/*
 * kexec-lkm userspace ABI.
 *
 * The module hands out a "sandbox": large physically contiguous blocks taken
 * from the buddy allocator, i.e. memory that the running HLOS provably owns
 * (on Gunyah, pages lent to other VMs are never free in buddy).  Userspace
 * copies the next kernel, initramfs and DTB straight to their final physical
 * addresses inside the sandbox, so no relocation pass is needed at exec time.
 * The sandbox only has to hold those: at exec the module describes it plus
 * every other page the next system can safely take in /memory.
 */
#ifndef KEXEC_LKM_UAPI_H
#define KEXEC_LKM_UAPI_H

#include <linux/types.h>
#include <linux/ioctl.h>

#define KEXEC_LKM_DEV		"/dev/kexec_lkm"
#define KEXEC_LKM_MAX_CHUNKS	32

struct kexec_lkm_chunk {
	__u64 phys;
	__u64 size;
};

struct kexec_lkm_alloc {
	__u64 total;		/* in: bytes wanted (2 MiB multiple) */
	__u64 max_chunk;	/* in: largest block to try (power of two, >= 2 MiB) */
};

struct kexec_lkm_info {
	__u32 nr_chunks;
	__u32 flags;		/* reserved */
	__u64 entry;		/* 0 if not set */
	__u64 dtb;
	struct kexec_lkm_chunk chunks[KEXEC_LKM_MAX_CHUNKS];
};

/* Copy between userspace and a physical range that lies inside one chunk. */
struct kexec_lkm_segment {
	__u64 buf;
	__u64 len;
	__u64 phys;
};

struct kexec_lkm_boot {
	__u64 entry;		/* physical entry point (Image load address) */
	__u64 dtb;		/* physical DTB address, passed in x0 */
};

/* Exec flags */
/*
 * Reboot notifiers are off by default: on warsaw one of them is mtdoops, which
 * writes the kernel log to the "oops" partition.  Opt in with this flag.
 */
#define KEXEC_LKM_F_NOTIFIERS		(1u << 0) /* kernel_restart_prepare() instead of device_shutdown() */
#define KEXEC_LKM_F_NO_DEV_SHUTDOWN	(1u << 1) /* skip device shutdown entirely (debug) */
/*
 * /memory always describes the sandbox plus every run of System RAM pages
 * this HLOS provably owns at the moment of the jump (free in buddy, on an
 * LRU, slab or page tables, proven CPU-only kernel memory), at page precision
 * (runs of at least the full_mem_min_pages module parameter), minus whatever a
 * live SMMU context or the GIC ITS can still reach.  Driver/DMA allocations,
 * secure heaps, pages lent to other VMs, reserved and no-map memory stay out
 * (probe_list=1 passes them on for the next system to probe and reclaim).
 * Bit 2 used to select this (KEXEC_LKM_F_FULL_MEM) over a sandbox-only
 * /memory; that mode is gone and the bit is ignored.
 */

#define KEXEC_LKM_IOC_ALLOC		_IOW('K', 1, struct kexec_lkm_alloc)
#define KEXEC_LKM_IOC_FREE		_IO('K', 2)
#define KEXEC_LKM_IOC_INFO		_IOR('K', 3, struct kexec_lkm_info)
#define KEXEC_LKM_IOC_WRITE		_IOW('K', 4, struct kexec_lkm_segment)
#define KEXEC_LKM_IOC_READ		_IOW('K', 5, struct kexec_lkm_segment)
#define KEXEC_LKM_IOC_SET_BOOT		_IOW('K', 6, struct kexec_lkm_boot)
#define KEXEC_LKM_IOC_EXEC		_IOW('K', 7, __u32)
/* 8 (HOTPLUG_TEST), 10 (CRUMB), 13 (PROBE_PREP): retired test ioctls. */

/*
 * Shared IMEM (on-chip SRAM, survives every kind of reset on warsaw, unlike
 * DDR).  IMEM_READ copies the whole 4 KiB into a user buffer.
 */
#define KEXEC_LKM_IMEM_BASE	0x14680000ULL
#define KEXEC_LKM_IMEM_SIZE	0x1000
#define KEXEC_LKM_IOC_IMEM_READ	_IOW('K', 9, __u64)

/* Breadcrumb record in IMEM: survives the reset, read back with IMEM_READ. */
#define KEXEC_LKM_CRUMB_OFF	0x780
#define KEXEC_LKM_CRUMB_MAGIC	0x4d4c584b	/* "KXLM" */
struct kexec_lkm_crumb {
	__u32 magic;
	__u32 step;
	__u64 arg0;
	__u64 arg1;
	__u64 seq;
};

/*
 * PMIC restart reason (the "restart_reason" nvmem cell of the qcom,reboot-reason
 * node, what "reboot bootloader" writes).  in: new value, or ~0 to only read;
 * out: value read back.  0x02 = bootloader (fastboot), 0 = normal.
 */
#define KEXEC_LKM_IOC_REBOOT_REASON	_IOWR('K', 11, __u32)

/* Dry run of the exec-time /memory scan, on the live system (approximate). */
struct kexec_lkm_memscan {
	__u64 ram;		/* System RAM bytes scanned */
	__u64 page_buddy, page_lru, page_slab, page_table;	/* bytes per safe class */
	__u64 page_pinned;	/* LRU but pinned/mlocked/unevictable: kept out */
	__u64 page_other;	/* anything else: kept out */
	__u64 usable;		/* bytes in safe runs long enough for /memory (+ sandbox) */
	__u64 kept;		/* bytes actually described after the range cap */
	__u32 ranges;		/* ranges before the cap */
	__u32 kept_ranges;	/* ranges after the cap */
	/*
	 * Maximal runs of safe pages (what /memory is made of, runs shorter than
	 * full_mem_min_pages left out): count and bytes by run length in pages,
	 * [1,4) [4,16) [16,64) [64,512) [512,...).
	 */
	__u32 fine_runs[5];
	__u32 pad;
	__u64 fine_bytes[5];
	/*
	 * page_other split by what the page looks like: !pfn_valid, Reserved,
	 * refcount 0 off the buddy lists, other page types (zsmalloc, offline,
	 * guard), non-LRU compound, file-mapped non-LRU, anon non-LRU, and plain
	 * kernel allocations (refcount > 0, no mapping).
	 */
	__u64 other_invalid, other_reserved, other_ref0, other_typed;
	__u64 other_compound, other_file, other_anon, other_kernel;
	/*
	 * Pages that would be "other" but are proven CPU-only HLOS memory and so
	 * handed over (full_mem_proven): vmalloc (VM_ALLOC areas: kernel stacks,
	 * modules, percpu chunks, vmalloc buffers), the struct page array, and
	 * the kernel image's text and rodata.  Counted in the safe classes, not
	 * in page_other.
	 */
	__u64 proven_vmalloc, proven_memmap, proven_kimage;
	/* probe_list=1: entries and bytes listed for the next system, and dropped (list full). */
	__u32 probe_entries, pad2;
	__u64 probe_bytes, probe_dropped;
	/*
	 * full_mem_smmu: live apps-smmu contexts walked, table pages, tables or
	 * contexts that could not be walked (outside the linear map, not 4K), and
	 * streams in bypass; pages they reach, of those kept out of the scan, and
	 * reachable pages inside the sandbox (which is handed over regardless).
	 */
	__u32 smmu_cbs, smmu_tables, smmu_unreadable, smmu_bypass;
	__u64 smmu_reach, smmu_kept, smmu_sandbox;
	/* GIC ITS tables (BASERn, indirect level 2 pages, command queue) kept out with them */
	__u32 its_tables, pad3;
	__u64 its_bytes;
};

/* Kinds of kept-out page in the probe list (struct fm_probe_ent.kind). */
#define KEXEC_LKM_PROBE_INVALID		0
#define KEXEC_LKM_PROBE_RESERVED	1
#define KEXEC_LKM_PROBE_REF0		2
#define KEXEC_LKM_PROBE_TYPED		3
#define KEXEC_LKM_PROBE_COMPOUND	4
#define KEXEC_LKM_PROBE_FILE		5
#define KEXEC_LKM_PROBE_ANON		6
#define KEXEC_LKM_PROBE_KERNEL		7
#define KEXEC_LKM_PROBE_PINNED		8
/* Safe pages in runs too short for /memory (full_mem_min_pages): no probe needed. */
#define KEXEC_LKM_PROBE_SAFE		9

/* One run of probe-list pages, little endian, 16 bytes. */
struct fm_probe_ent {
	__u64 addr;
	__u32 pages;
	__u32 kind;
};
#define KEXEC_LKM_IOC_MEMSCAN		_IOR('K', 12, struct kexec_lkm_memscan)

#endif
