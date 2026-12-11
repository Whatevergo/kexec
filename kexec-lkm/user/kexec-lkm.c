// SPDX-License-Identifier: GPL-2.0-only
/*
 * kexec-lkm userspace loader for /dev/kexec_lkm.
 *
 *   kexec-lkm info
 *   kexec-lkm free
 *   kexec-lkm memscan
 *   kexec-lkm crumb | reason [N] | imem
 *   kexec-lkm load --kernel Image [--initrd cpio] [--dtb fdt] [--append s | --cmdline s]
 *                  [--mem MiB] [--max-chunk MiB] [--dump-dtb out]
 *     (--mem defaults to what the kernel, initrd and DTB need)
 *   kexec-lkm exec [--flags N]
 *
 * The DTB defaults to /sys/firmware/fdt (what the bootloader handed Linux).
 * /memory is rewritten to the sandbox here; at exec the module rewrites it
 * again to everything the next system can safely take.  /chosen gets
 * bootargs, initrd, fresh kaslr-seed and rng-seed.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>
#include <libfdt.h>

#include "../kernel/kexec_lkm_uapi.h"

#define SZ_4K	0x1000ULL
#define SZ_2M	0x200000ULL
#define ALIGN_UP(x, a)	(((x) + (a) - 1) & ~((uint64_t)(a) - 1))

static int devfd = -1;

static void die(const char *fmt, ...) __attribute__((noreturn, format(printf, 1, 2)));
static void die(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	fputs("kexec-lkm: ", stderr);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
	exit(1);
}

static void open_dev(void)
{
	devfd = open(KEXEC_LKM_DEV, O_RDWR | O_CLOEXEC);
	if (devfd < 0)
		die("open %s: %s (module loaded?)", KEXEC_LKM_DEV, strerror(errno));
}

static void *read_file(const char *path, size_t *len)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	size_t cap = 1 << 20, n = 0;
	char *buf;
	ssize_t r;

	if (fd < 0)
		die("open %s: %s", path, strerror(errno));
	buf = malloc(cap);
	/* sysfs files report size 0, so read until EOF. */
	for (;;) {
		if (n == cap && !(buf = realloc(buf, cap *= 2)))
			die("out of memory");
		r = read(fd, buf + n, cap - n);
		if (r < 0)
			die("read %s: %s", path, strerror(errno));
		if (!r)
			break;
		n += r;
	}
	close(fd);
	*len = n;
	return buf;
}

static void get_info(struct kexec_lkm_info *info)
{
	if (ioctl(devfd, KEXEC_LKM_IOC_INFO, info))
		die("INFO: %s", strerror(errno));
}

static void print_info(void)
{
	struct kexec_lkm_info info;
	uint64_t total = 0;

	get_info(&info);
	for (unsigned i = 0; i < info.nr_chunks; i++) {
		printf("chunk %2u: %#014" PRIx64 "-%#014" PRIx64 " (%" PRIu64 " MiB)\n", i,
		       (uint64_t)info.chunks[i].phys,
		       (uint64_t)(info.chunks[i].phys + info.chunks[i].size),
		       (uint64_t)(info.chunks[i].size >> 20));
		total += info.chunks[i].size;
	}
	printf("total %" PRIu64 " MiB in %u chunk(s); entry=%#" PRIx64 " dtb=%#" PRIx64 "\n",
	       total >> 20, info.nr_chunks, (uint64_t)info.entry, (uint64_t)info.dtb);
}

/* ---------------------------------------------------------------------- */
/* Placement: a bump cursor per chunk.                                    */

static struct kexec_lkm_info sb;
static uint64_t cursor[KEXEC_LKM_MAX_CHUNKS];

/* First fit over @cur; 0 when nothing fits (no chunk starts at 0). */
static uint64_t place_in(uint64_t *cur, uint64_t len, uint64_t align, uint64_t offset)
{
	for (unsigned i = 0; i < sb.nr_chunks; i++) {
		uint64_t end = sb.chunks[i].phys + sb.chunks[i].size;
		uint64_t at = ALIGN_UP(cur[i], align) + offset;

		if (at >= cur[i] && at + len <= end) {
			cur[i] = at + len;
			return at;
		}
	}
	return 0;
}

static uint64_t place(uint64_t len, uint64_t align, uint64_t offset, const char *what)
{
	uint64_t at = place_in(cursor, len, align, offset);

	if (!at)
		die("no room in the sandbox for %s (%" PRIu64 " bytes)", what, len);
	return at;
}

static void write_phys(uint64_t phys, const void *buf, uint64_t len, const char *what)
{
	struct kexec_lkm_segment seg = { .buf = (uintptr_t)buf, .len = len, .phys = phys };
	void *check = malloc(len);

	if (ioctl(devfd, KEXEC_LKM_IOC_WRITE, &seg))
		die("WRITE %s at %#" PRIx64 ": %s", what, phys, strerror(errno));
	seg.buf = (uintptr_t)check;
	if (!check || ioctl(devfd, KEXEC_LKM_IOC_READ, &seg) || memcmp(check, buf, len))
		die("read-back of %s failed", what);
	free(check);
	printf("%-7s %#014" PRIx64 "-%#014" PRIx64 " (%" PRIu64 " bytes)\n",
	       what, phys, phys + len, len);
}

/* ---------------------------------------------------------------------- */
/* DTB                                                                    */

static void fdt_ok(int r, const char *what)
{
	if (r < 0)
		die("fdt %s: %s", what, fdt_strerror(r));
}

static void put_cells(fdt32_t *out, int cells, uint64_t v)
{
	if (cells == 2)
		out[0] = cpu_to_fdt32(v >> 32), out[1] = cpu_to_fdt32((uint32_t)v);
	else
		out[0] = cpu_to_fdt32((uint32_t)v);
}

static void dtb_set_memory(void *fdt)
{
	int ac = fdt_address_cells(fdt, 0), sc = fdt_size_cells(fdt, 0);
	fdt32_t reg[KEXEC_LKM_MAX_CHUNKS * 4];
	int node, first = -1, n = 0;

	if (ac < 1 || ac > 2 || sc < 1 || sc > 2)
		die("unsupported root #address-cells/#size-cells %d/%d", ac, sc);
	/* Keep the first device_type="memory" node, delete any others. */
	for (node = fdt_node_offset_by_prop_value(fdt, -1, "device_type", "memory", 7);
	     node >= 0;) {
		if (first < 0) {
			first = node;
			node = fdt_node_offset_by_prop_value(fdt, node, "device_type", "memory", 7);
		} else {
			fdt_ok(fdt_del_node(fdt, node), "del memory");
			node = fdt_node_offset_by_prop_value(fdt, first, "device_type", "memory", 7);
		}
	}
	if (first < 0) {
		fdt_ok(first = fdt_add_subnode(fdt, 0, "memory"), "add memory");
		fdt_ok(fdt_setprop_string(fdt, first, "device_type", "memory"), "device_type");
	}
	for (unsigned i = 0; i < sb.nr_chunks; i++) {
		put_cells(reg + n, ac, sb.chunks[i].phys);
		n += ac;
		put_cells(reg + n, sc, sb.chunks[i].size);
		n += sc;
	}
	fdt_ok(fdt_setprop(fdt, first, "reg", reg, n * sizeof(fdt32_t)), "memory reg");
	fdt_delprop(fdt, first, "linux,usable-memory");
}

static uint64_t get_cells(const fdt32_t *p, int cells)
{
	return cells == 2 ? ((uint64_t)fdt32_to_cpu(p[0]) << 32) | fdt32_to_cpu(p[1])
			  : fdt32_to_cpu(p[0]);
}

/*
 * The next system only owns the sandbox.  Dynamic reserved-memory nodes (no
 * "reg") were placed by Linux at boot and would be re-placed by the next
 * kernel inside the sandbox -- several hundred MiB on this phone -- and a
 * reusable (CMA) node may even cover the chunk we were given.  Disable both.
 */
static void dtb_fix_reserved(void *fdt)
{
	int rsv = fdt_path_offset(fdt, "/reserved-memory"), node, ac, sc, len;
	unsigned dyn = 0, ovl = 0;

	if (rsv < 0)
		return;
	ac = fdt_address_cells(fdt, rsv);
	sc = fdt_size_cells(fdt, rsv);
	fdt_for_each_subnode(node, fdt, rsv) {
		const fdt32_t *reg = fdt_getprop(fdt, node, "reg", &len);
		const char *st = fdt_getprop(fdt, node, "status", NULL);
		bool disable = false;

		if (st && strcmp(st, "okay") && strcmp(st, "ok"))
			continue;
		if (!reg) {
			disable = true;
			dyn++;
		} else {
			for (int off = 0; off + (ac + sc) * 4 <= len; off += (ac + sc) * 4) {
				uint64_t base = get_cells(reg + off / 4, ac);
				uint64_t size = get_cells(reg + off / 4 + ac, sc);

				for (unsigned i = 0; i < sb.nr_chunks; i++)
					if (base < sb.chunks[i].phys + sb.chunks[i].size &&
					    sb.chunks[i].phys < base + size) {
						printf("reserved %s overlaps chunk %u, disabled\n",
						       fdt_get_name(fdt, node, NULL), i);
						disable = true;
					}
			}
			ovl += disable;
		}
		if (disable)
			fdt_ok(fdt_setprop_string(fdt, node, "status", "disabled"), "status");
	}
	printf("reserved-memory: disabled %u dynamic, %u overlapping node(s)\n", dyn, ovl);
}

static void dtb_set_chosen(void *fdt, const char *bootargs, uint64_t initrd, uint64_t initrd_len)
{
	int chosen = fdt_path_offset(fdt, "/chosen");
	uint8_t seed[64];
	uint64_t kaslr;

	if (chosen < 0)
		fdt_ok(chosen = fdt_add_subnode(fdt, 0, "chosen"), "add chosen");
	fdt_ok(fdt_setprop_string(fdt, chosen, "bootargs", bootargs), "bootargs");
	fdt_delprop(fdt, chosen, "linux,initrd-start");
	fdt_delprop(fdt, chosen, "linux,initrd-end");
	if (initrd_len) {
		fdt_ok(fdt_setprop_u64(fdt, chosen, "linux,initrd-start", initrd), "initrd-start");
		fdt_ok(fdt_setprop_u64(fdt, chosen, "linux,initrd-end", initrd + initrd_len),
		       "initrd-end");
	}
	if (getrandom(seed, sizeof(seed), 0) != sizeof(seed) ||
	    getrandom(&kaslr, sizeof(kaslr), 0) != sizeof(kaslr))
		die("getrandom: %s", strerror(errno));
	fdt_ok(fdt_setprop_u64(fdt, chosen, "kaslr-seed", kaslr), "kaslr-seed");
	fdt_ok(fdt_setprop(fdt, chosen, "rng-seed", seed, sizeof(seed)), "rng-seed");
	fdt_delprop(fdt, chosen, "linux,usable-memory-range");
	fdt_delprop(fdt, chosen, "linux,elfcorehdr");
}

/* ---------------------------------------------------------------------- */

struct arm64_image_header {
	uint32_t code0, code1;
	uint64_t text_offset;
	uint64_t image_size;
	uint64_t flags;
	uint64_t res2, res3, res4;
	uint32_t magic;
	uint32_t res5;
};

static void cmd_load(int argc, char **argv)
{
	static const struct option opts[] = {
		{ "kernel", required_argument, 0, 'k' },
		{ "initrd", required_argument, 0, 'i' },
		{ "dtb", required_argument, 0, 'd' },
		{ "append", required_argument, 0, 'a' },
		{ "cmdline", required_argument, 0, 'c' },
		{ "mem", required_argument, 0, 'm' },
		{ "max-chunk", required_argument, 0, 'x' },
		{ "dump-dtb", required_argument, 0, 'D' },
		{ 0 }
	};
	const char *kpath = NULL, *ipath = NULL, *dpath = "/sys/firmware/fdt";
	const char *append = NULL, *cmdline = NULL, *dump = NULL;
	uint64_t mem = 0, max_chunk = 64;	/* mem 0: just what the segments need */
	size_t klen, ilen = 0, dlen;
	void *kbuf, *ibuf = NULL, *dbuf, *fdt;
	struct kexec_lkm_alloc a;
	struct kexec_lkm_boot boot;
	const struct arm64_image_header *h;
	uint64_t kaddr, ksize, iaddr = 0, daddr, fdt_size;
	char *bootargs;
	int c;

	while ((c = getopt_long(argc, argv, "", opts, NULL)) != -1) {
		switch (c) {
		case 'k': kpath = optarg; break;
		case 'i': ipath = optarg; break;
		case 'd': dpath = optarg; break;
		case 'a': append = optarg; break;
		case 'c': cmdline = optarg; break;
		case 'm': mem = strtoull(optarg, NULL, 0); break;
		case 'x': max_chunk = strtoull(optarg, NULL, 0); break;
		case 'D': dump = optarg; break;
		default: exit(2);
		}
	}
	if (!kpath)
		die("load: --kernel is required");

	kbuf = read_file(kpath, &klen);
	if (klen < sizeof(*h))
		die("%s: too small", kpath);
	h = kbuf;
	if (h->magic != 0x644d5241)
		die("%s: no arm64 Image header (magic %#x)", kpath, h->magic);
	if (!(h->flags & (1 << 3)) && h->text_offset)
		die("%s: legacy placement (flags bit 3 clear, text_offset %#" PRIx64 ") unsupported",
		    kpath, h->text_offset);
	ksize = h->image_size ? h->image_size : ALIGN_UP(klen, SZ_2M) + SZ_2M;
	if (ksize < klen)
		die("%s: image_size %#" PRIx64 " < file size %#zx", kpath, ksize, klen);
	if (ipath)
		ibuf = read_file(ipath, &ilen);
	dbuf = read_file(dpath, &dlen);
	if (fdt_check_header(dbuf))
		die("%s: not a DTB", dpath);

	/*
	 * The sandbox only holds the segments (the rest of RAM goes to the next
	 * system through /memory at exec): kernel + text_offset rounded to 2 MiB,
	 * the 2 MiB slack, initrd, and one 2 MiB-aligned DTB slot.  On a busy
	 * phone the chunks come back split; when the segments do not fit them,
	 * ask again for twice as much (up to 512 MiB), unless --mem was given.
	 */
	{
		bool fixed = mem != 0;
		uint64_t need = ALIGN_UP(h->text_offset + ksize, SZ_2M) + SZ_2M +
				ALIGN_UP(ilen, SZ_2M) + SZ_2M;

		if (!fixed)
			mem = ALIGN_UP(need, SZ_2M) >> 20;
		for (;;) {
			uint64_t trial[KEXEC_LKM_MAX_CHUNKS];
			bool fits;

			/* Fresh sandbox. */
			ioctl(devfd, KEXEC_LKM_IOC_FREE);
			a.total = mem << 20;
			a.max_chunk = max_chunk << 20;
			if (ioctl(devfd, KEXEC_LKM_IOC_ALLOC, &a))
				die("ALLOC %" PRIu64 " MiB: %s", mem, strerror(errno));
			get_info(&sb);
			for (unsigned i = 0; i < sb.nr_chunks; i++)
				cursor[i] = trial[i] = sb.chunks[i].phys;
			/* the placements below, in order (the DTB is at most 2 MiB) */
			fits = place_in(trial, ksize, SZ_2M, h->text_offset) &&
			       place_in(trial, SZ_2M, SZ_2M, 0) &&
			       (!ilen || place_in(trial, ilen, SZ_4K, 0)) &&
			       place_in(trial, SZ_2M, SZ_2M, 0);
			if (fits || fixed || mem >= 512)
				break;
			printf("sandbox of %" PRIu64 " MiB in %u chunk(s) does not fit the segments, retrying\n",
			       mem, sb.nr_chunks);
			mem = mem * 2 > 512 ? 512 : mem * 2;
		}
	}
	print_info();

	/* Kernel: 2 MiB aligned base + text_offset, with room for image_size. */
	kaddr = place(ksize, SZ_2M, h->text_offset, "kernel");
	/* Leave the next 2 MiB alone: early boot of some kernels spills past image_size. */
	place(SZ_2M, SZ_2M, 0, "kernel slack");
	if (ilen)
		iaddr = place(ilen, SZ_4K, 0, "initrd");

	/* Bootargs: explicit, or the DTB's own plus --append. */
	{
		int chosen = fdt_path_offset(dbuf, "/chosen");
		const char *orig = chosen >= 0 ? fdt_getprop(dbuf, chosen, "bootargs", NULL) : NULL;

		if (cmdline)
			bootargs = strdup(cmdline);
		else if (asprintf(&bootargs, "%s%s%s", orig ? orig : "", append && orig ? " " : "",
				  append ? append : "") < 0)
			die("asprintf");
	}

	fdt_size = fdt_totalsize(dbuf) + 0x20000;
	fdt = calloc(1, fdt_size);
	fdt_ok(fdt_open_into(dbuf, fdt, fdt_size), "open_into");
	dtb_set_memory(fdt);
	dtb_fix_reserved(fdt);
	dtb_set_chosen(fdt, bootargs, iaddr, ilen);
	fdt_ok(fdt_pack(fdt), "pack");
	/*
	 * Free space for exec: the module rewrites /memory in place with up
	 * to 3000 (addr, size) pairs and adds the probe list to /chosen.
	 */
	{
		uint32_t packed = fdt_totalsize(fdt);
		void *grown = calloc(1, packed + 0x20000);

		if (!grown)
			die("out of memory");
		fdt_ok(fdt_open_into(fdt, grown, packed + 0x20000), "grow");
		free(fdt);
		fdt = grown;
	}
	if (fdt_totalsize(fdt) > SZ_2M)
		die("DTB too large (%u bytes)", fdt_totalsize(fdt));
	daddr = place(fdt_totalsize(fdt), SZ_2M, 0, "dtb");

	if (dump) {
		FILE *f = fopen(dump, "wb");

		if (!f || fwrite(fdt, fdt_totalsize(fdt), 1, f) != 1 || fclose(f))
			die("write %s: %s", dump, strerror(errno));
	}

	write_phys(kaddr, kbuf, klen, "kernel");
	if (ilen)
		write_phys(iaddr, ibuf, ilen, "initrd");
	write_phys(daddr, fdt, fdt_totalsize(fdt), "dtb");

	boot.entry = kaddr;
	boot.dtb = daddr;
	if (ioctl(devfd, KEXEC_LKM_IOC_SET_BOOT, &boot))
		die("SET_BOOT: %s", strerror(errno));
	printf("bootargs: %s\n", bootargs);
	printf("loaded: entry=%#" PRIx64 " dtb=%#" PRIx64 "\n", kaddr, daddr);
}

static void cmd_exec(int argc, char **argv)
{
	uint32_t flags = 0;

	if (argc > 2 && !strcmp(argv[1], "--flags"))
		flags = strtoul(argv[2], NULL, 0);
	sync();
	printf("exec flags=%#x\n", flags);
	fflush(stdout);
	if (ioctl(devfd, KEXEC_LKM_IOC_EXEC, &flags))
		die("EXEC: %s", strerror(errno));
	die("EXEC returned");
}

int main(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: %s info|free|memscan|crumb|reason [N]|imem|load ...|exec [--flags N]\n", argv[0]);
		return 2;
	}
	open_dev();
	if (!strcmp(argv[1], "info")) {
		print_info();
	} else if (!strcmp(argv[1], "free")) {
		if (ioctl(devfd, KEXEC_LKM_IOC_FREE))
			die("FREE: %s", strerror(errno));
	} else if (!strcmp(argv[1], "crumb")) {
		/* The IMEM breadcrumb: the last exec step reached before a reset. */
		static uint8_t buf[KEXEC_LKM_IMEM_SIZE];
		uint64_t p = (uintptr_t)buf;
		struct kexec_lkm_crumb c;

		if (ioctl(devfd, KEXEC_LKM_IOC_IMEM_READ, &p))
			die("IMEM_READ: %s", strerror(errno));
		memcpy(&c, buf + KEXEC_LKM_CRUMB_OFF, sizeof(c));
		printf("crumb: magic=%#x%s step=%u arg0=%#" PRIx64 " arg1=%#" PRIx64 " seq=%" PRIu64 "\n",
		       c.magic, c.magic == KEXEC_LKM_CRUMB_MAGIC ? " (KXLM)" : " (none)", c.step,
		       (uint64_t)c.arg0, (uint64_t)c.arg1, (uint64_t)c.seq);
	} else if (!strcmp(argv[1], "reason")) {
		/* "reason" reads the PMIC restart reason, "reason N" sets it. */
		uint32_t v = argc > 2 ? strtoul(argv[2], NULL, 0) : ~0u;

		if (ioctl(devfd, KEXEC_LKM_IOC_REBOOT_REASON, &v))
			die("REBOOT_REASON: %s", strerror(errno));
		printf("restart_reason=%#x\n", v);
	} else if (!strcmp(argv[1], "imem")) {
		static uint8_t buf[KEXEC_LKM_IMEM_SIZE];
		uint64_t p = (uintptr_t)buf;

		if (ioctl(devfd, KEXEC_LKM_IOC_IMEM_READ, &p))
			die("IMEM_READ: %s", strerror(errno));
		fwrite(buf, 1, sizeof(buf), stdout);
	} else if (!strcmp(argv[1], "memscan")) {
		struct kexec_lkm_memscan m;

		if (ioctl(devfd, KEXEC_LKM_IOC_MEMSCAN, &m))
			die("MEMSCAN: %s", strerror(errno));
		printf("RAM %llu MiB: buddy %llu, lru %llu, slab %llu, pgtable %llu MiB;"
		       " kept out: pinned %llu, other %llu MiB\n",
		       (unsigned long long)m.ram >> 20, (unsigned long long)m.page_buddy >> 20,
		       (unsigned long long)m.page_lru >> 20, (unsigned long long)m.page_slab >> 20,
		       (unsigned long long)m.page_table >> 20, (unsigned long long)m.page_pinned >> 20,
		       (unsigned long long)m.page_other >> 20);
		printf("usable %llu MiB in %u range(s); after the cap %llu MiB in %u\n",
		       (unsigned long long)m.usable >> 20, m.ranges,
		       (unsigned long long)m.kept >> 20, m.kept_ranges);
		{
			static const char *const name[5] = { "1-3", "4-15", "16-63", "64-511", ">=512" };
			unsigned long long r = 0, b = 0;

			for (int i = 4; i >= 0; i--) {
				r += m.fine_runs[i];
				b += m.fine_bytes[i];
				printf("safe runs of %s pages: %u (%llu MiB); keeping >= this: %llu ranges, %llu MiB\n",
				       name[i], m.fine_runs[i], (unsigned long long)m.fine_bytes[i] >> 20, r, b >> 20);
			}
		}
		printf("other: invalid %llu, reserved %llu, ref0 %llu, typed %llu, compound %llu, file %llu, anon %llu, kernel %llu MiB\n",
		       (unsigned long long)m.other_invalid >> 20, (unsigned long long)m.other_reserved >> 20,
		       (unsigned long long)m.other_ref0 >> 20, (unsigned long long)m.other_typed >> 20,
		       (unsigned long long)m.other_compound >> 20, (unsigned long long)m.other_file >> 20,
		       (unsigned long long)m.other_anon >> 20, (unsigned long long)m.other_kernel >> 20);
		printf("proven (handed over): vmalloc %llu, memmap %llu, kernel image %llu MiB\n",
		       (unsigned long long)m.proven_vmalloc >> 20, (unsigned long long)m.proven_memmap >> 20,
		       (unsigned long long)m.proven_kimage >> 20);
		printf("SMMU: %u contexts, %u tables (%u unreadable), %u bypass streams; reach %llu MiB, kept out %llu MiB, in sandbox %llu KiB\n",
		       m.smmu_cbs, m.smmu_tables, m.smmu_unreadable, m.smmu_bypass,
		       (unsigned long long)m.smmu_reach >> 20, (unsigned long long)m.smmu_kept >> 20,
		       (unsigned long long)m.smmu_sandbox >> 10);
		printf("GIC ITS: %u tables, %llu KiB kept out\n", m.its_tables, (unsigned long long)m.its_bytes >> 10);
		if (m.probe_entries)
			printf("probe list: %u entries, %llu MiB (dropped %llu MiB)\n", m.probe_entries,
			       (unsigned long long)m.probe_bytes >> 20, (unsigned long long)m.probe_dropped >> 20);
	} else if (!strcmp(argv[1], "load")) {
		cmd_load(argc - 1, argv + 1);
	} else if (!strcmp(argv[1], "exec")) {
		cmd_exec(argc - 1, argv + 1);
	} else {
		die("unknown command %s", argv[1]);
	}
	return 0;
}
