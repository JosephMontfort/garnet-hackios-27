/* Part of the loader (included by loader.c, not compiled alone): the kernel's memory: the firmware's map and the block chosen from it. */
/* ------------------------------------------------------------------------ */
/* Running the kernel                                                       */

static efi_gop *GOP;
/* The display handed to the kernel: the firmware's, or one we set up ourselves (QEMU). base 0 = none. */
static struct {
	uint64_t base;
	uint32_t width, height, stride;
} SCREEN;
static uint64_t win_base, win_size; /* XNU's physical memory window, claimed once */
static uint64_t resident_rd_size;   /* root image kept at win_base + RESIDENT_RD_OFFSET, 0 if none */
static uint64_t download_ramdisk_patch; /* "oem ramdisk patch": where the next download goes in it */
#define RAMDISK_CRC_CHUNK (256ULL << 20)
static char last_result[64] = "idle";

/* "getvar result": what the last command that runs the kernel came to, WHAT A (decimal) B (hex), at most 63 letters */
static void
set_result(const char *what, uint64_t a, uint64_t b)
{
	format_into(last_result, sizeof(last_result), "%s %d %x", what, a, b);
}

/* Every range of the firmware's memory map of 1 MB or more, and the total of each type. */
static void
print_memory_map(void)
{
	static uint8_t map_buf[65536];
	uint64_t map_size = sizeof(map_buf), map_key, desc_size, totals[16];
	uint32_t desc_ver;

	if (EFI_ERROR(BS->get_memory_map(&map_size, map_buf, &map_key, &desc_size, &desc_ver))) {
		print("GetMemoryMap failed\n");
		return;
	}
	memset(totals, 0, sizeof(totals));
	print("memory map (type 7 = free, 1/2 = loader, 3/4 = boot services, 5/6 = runtime, 0 = reserved):\n");
	for (uint64_t off = 0; off < map_size; off += desc_size) {
		efi_memory_descriptor *d = (efi_memory_descriptor *)(map_buf + off);

		if (d->type < 16) {
			totals[d->type] += d->pages << 12;
		}
		if (d->pages >= 256) {
			print("  %x - %x  type %d  %d MB\n", d->phys_start, d->phys_start + (d->pages << 12), (uint64_t)d->type,
			    d->pages >> 8);
		}
	}
	for (int t = 0; t < 16; t++) {
		if (totals[t] != 0) {
			print("  total of type %d: %d MB\n", (uint64_t)t, totals[t] >> 20);
		}
	}
}

#define LOW_DMA_SIZE        0x8000000ULL    /* 128 MB: the sound (64 KiB), the Wi-Fi chip's firmware, its memory and rings, the driver's buffers (124 MB from 4 MB on; 60 ran out before the first receive buffers: run wifi22) */
static uint64_t low_dma;

#define MEM_BANK_MAX        8
#define MEM_BANK_FIRST_MIN  0x10000000ULL   /* 256 MiB: kernel + ramdisk + DT + boot_args + ARM_VM_EXCLUDED_RESERVE */
#define MEM_BANK_LAST_MIN   0x01000000ULL   /* 16 MiB: holds PANIC_LOG_RESERVE cleanly in real DRAM */
struct mem_bank_desc { uint64_t lo, hi; };
struct mem_bank_plan {
	uint64_t span_base, span_size, usable_bytes;
	int is_12gb;
	unsigned nbanks, nholes;
	struct mem_bank_desc banks[MEM_BANK_MAX];
	struct mem_bank_desc holes[MEM_BANK_MAX];
};
static struct mem_bank_plan active_bank_plan;
static int active_multibank;

static int
mem_bank_cmdline_present(const char *cmd, const char *key)
{
	size_t klen = 0;
	while (key[klen] != 0) klen++;
	if (cmd == 0) return 0;
	for (const char *p = cmd; *p != 0; p++) {
		if (p != cmd && p[-1] != ' ') continue;
		size_t i = 0;
		while (i < klen && p[i] == key[i]) i++;
		if (i == klen && p[i] == '=') {
			return 1;
		}
	}
	return 0;
}

static int
mem_bank_cmdline_val(const char *cmd, const char *key)
{
	size_t klen = 0;
	while (key[klen] != 0) klen++;
	if (cmd == 0) return 0;
	for (const char *p = cmd; *p != 0; p++) {
		if (p != cmd && p[-1] != ' ') continue;
		size_t i = 0;
		while (i < klen && p[i] == key[i]) i++;
		if (i == klen && p[i] == '=' && p[i + 1] >= '0' && p[i + 1] <= '9') {
			return p[i + 1] - '0';
		}
	}
	return 0;
}

static int
mem_bank_cmdline_on(const char *cmd, const char *key)
{
	return mem_bank_cmdline_val(cmd, key) >= 1;
}

static void
mem_bank_plan_build(const struct mem_bank_desc *raw, unsigned nraw, uint64_t pay_lo, uint64_t pay_hi,
    struct mem_bank_plan *plan)
{
	struct mem_bank_desc tmp[MEM_BANK_MAX];
	struct mem_bank_desc merged[MEM_BANK_MAX];
	unsigned n = 0, nm = 0;
	uint64_t max_hi = 0;

	plan->span_base = 0;
	plan->span_size = 0;
	plan->usable_bytes = 0;
	plan->is_12gb = 0;
	plan->nbanks = 0;
	plan->nholes = 0;
	for (unsigned i = 0; i < nraw && n < MEM_BANK_MAX; i++) {
		uint64_t lo = raw[i].lo, hi = raw[i].hi;
		if (lo < 0x100000000ULL) {
			continue; /* never mix <4 GiB TZ/HYP/modem carveouts into XNU's high-RAM span */
		}
		if (hi > max_hi) max_hi = hi;
		if (lo < pay_hi && hi > pay_lo) {
			uint64_t below = pay_lo > lo ? pay_lo - lo : 0;
			uint64_t above = hi > pay_hi ? hi - pay_hi : 0;
			if (below > above) hi = pay_lo;
			else lo = pay_hi;
		}
		/* Round strictly inward to 16 KiB pages so interior banks never touch a hole byte. */
		lo = (lo + PAGE_SIZE_MAX - 1) & ~(PAGE_SIZE_MAX - 1);
		hi &= ~(PAGE_SIZE_MAX - 1);
		if (hi > lo) {
			tmp[n].lo = lo;
			tmp[n].hi = hi;
			n++;
		}
	}
	plan->is_12gb = (max_hi > 0x980000000ULL);
	/* sort ascending by base */
	for (unsigned i = 0; i < n; i++) {
		for (unsigned j = i + 1; j < n; j++) {
			if (tmp[j].lo < tmp[i].lo) {
				struct mem_bank_desc t = tmp[i];
				tmp[i] = tmp[j];
				tmp[j] = t;
			}
		}
	}
	/* coalesce touching ranges */
	for (unsigned i = 0; i < n; i++) {
		if (nm > 0 && tmp[i].lo <= merged[nm - 1].hi) {
			if (tmp[i].hi > merged[nm - 1].hi) {
				merged[nm - 1].hi = tmp[i].hi;
			}
		} else {
			merged[nm++] = tmp[i];
		}
	}
	if (nm == 0) return;

	/* Choose the contiguous bank subset maximizing usable bytes within MAX_MEM_SIZE
	 * (32 MiB-aligned span_base/span_end, >=256 MiB first bank, >=16 MiB last bank). */
	uint64_t best_usable = 0, best_base = 0, best_end = 0;
	for (unsigned s = 0; s < nm; s++) {
		uint64_t base = (merged[s].lo + BASE_ALIGN - 1) & ~(BASE_ALIGN - 1);
		if (merged[s].hi <= base || merged[s].hi - base < MEM_BANK_FIRST_MIN) {
			continue;
		}
		uint64_t cap = base + MAX_MEM_SIZE;
		uint64_t usable = 0;
		for (unsigned e = s; e < nm; e++) {
			uint64_t blo = merged[e].lo < base ? base : merged[e].lo;
			uint64_t bhi = merged[e].hi;
			if (blo >= cap) break;
			if (bhi > cap) bhi = cap;
			if (bhi <= blo) break;
			if (e == s && bhi - blo < MEM_BANK_FIRST_MIN) break;
			uint64_t end_aligned = bhi & ~(BASE_ALIGN - 1);
			if (end_aligned > blo && (end_aligned - blo) >= MEM_BANK_LAST_MIN) {
				uint64_t usable_here = usable + (end_aligned - blo);
				if (usable_here > best_usable) {
					best_usable = usable_here;
					best_base = base;
					best_end = end_aligned;
				}
			}
			usable += bhi - blo;
			if (merged[e].hi > cap) break;
		}
	}
	if (best_end <= best_base || best_usable == 0) return;

	plan->span_base = best_base;
	plan->span_size = best_end - best_base;
	for (unsigned i = 0; i < nm; i++) {
		uint64_t lo = merged[i].lo, hi = merged[i].hi;
		if (hi <= best_base || lo >= best_end) continue;
		if (lo < best_base) lo = best_base;
		if (hi > best_end) hi = best_end;
		lo = (lo + PAGE_SIZE_MAX - 1) & ~(PAGE_SIZE_MAX - 1);
		hi &= ~(PAGE_SIZE_MAX - 1);
		if (hi <= lo) continue;
		plan->banks[plan->nbanks].lo = lo;
		plan->banks[plan->nbanks].hi = hi;
		plan->usable_bytes += hi - lo;
		plan->nbanks++;
		if (plan->nbanks == MEM_BANK_MAX) break;
	}
	for (unsigned i = 0; i + 1 < plan->nbanks && plan->nholes < MEM_BANK_MAX; i++) {
		if (plan->banks[i].hi < plan->banks[i + 1].lo) {
			plan->holes[plan->nholes].lo = plan->banks[i].hi;
			plan->holes[plan->nholes].hi = plan->banks[i + 1].lo;
			plan->nholes++;
		}
	}
}

static int
choose_window(const struct payload_info *pi)
{
	static uint8_t map_buf[65536];
	uint64_t map_size = sizeof(map_buf), map_key, desc_size;
	uint32_t desc_ver;
	uint64_t best_base = 0, best_size = 0;
	uint64_t pay_lo = PAYLOAD_BASE, pay_hi = PAYLOAD_BASE + PAYLOAD_MAX_SIZE;
	struct mem_bank_desc raw_banks[MEM_BANK_MAX];
	unsigned nraw_banks = 0;
	int mb_present = mem_bank_cmdline_present(pi->cmdline, "mem_banks");
	int mb_mode = mem_bank_cmdline_val(pi->cmdline, "mem_banks");
	int mem_full_on = mem_bank_cmdline_on(pi->cmdline, "mem_full");
	/* Auto-detect 8 GB / 12 GB multi-bank RAM when mem_banks= is omitted; mem_banks=0 opts out. */
	int want_multibank = mem_full_on || (mb_present ? (mb_mode >= 2) : 1);
	int probe_banks = mb_present && (mb_mode == 1) && !want_multibank;

	if (win_size != 0) {
		return 1;
	}
	if (EFI_ERROR(BS->get_memory_map(&map_size, map_buf, &map_key, &desc_size, &desc_ver))) {
		print("GetMemoryMap failed\n");
		return 0;
	}
	for (uint64_t off = 0; off < map_size; off += desc_size) {
		efi_memory_descriptor *d = (efi_memory_descriptor *)(map_buf + off);
		if (d->type != EfiConventionalMemory) {
			continue;
		}
		uint64_t lo = d->phys_start, hi = d->phys_start + (d->pages << 12);
		if (hi > lo && (hi - lo) >= (16ULL << 20)) {
			print("mem_map: %x..%x (%x MiB)\n", lo, hi, (hi - lo) >> 20);
			if (lo >= 0x100000000ULL && nraw_banks < MEM_BANK_MAX) {
				raw_banks[nraw_banks].lo = lo;
				raw_banks[nraw_banks].hi = hi;
				nraw_banks++;
			}
		}
		/* the payload sits in RAM that UEFI may consider free: stay clear of it */
		if (lo < pay_hi && hi > pay_lo) {
			/* (the larger of what is left below it and above it; either may be nothing, and neither sum wraps) */
			uint64_t below = pay_lo > lo ? pay_lo - lo : 0, above = hi > pay_hi ? hi - pay_hi : 0;

			if (below > above) {           /* (the same: above it, as before) */
				hi = pay_lo;
			} else {
				lo = pay_hi;
			}
		}
		lo = (lo + BASE_ALIGN - 1) & ~(BASE_ALIGN - 1);
		hi &= ~(BASE_ALIGN - 1);
		if (hi > lo && hi - lo > best_size) {
			best_base = lo;
			best_size = hi - lo;
		}
	}
	print("largest free block %x size %x\n", best_base, best_size);
	if (want_multibank && pi->forced_base == 0) {
		struct mem_bank_plan plan;
		mem_bank_plan_build(raw_banks, nraw_banks, pay_lo, pay_hi, &plan);
		print("mem_banks: mode=full variant=%s span=%x..%x usable=%x MiB banks=%x holes=%x\n",
		    plan.is_12gb ? "12GB-capped" : "8GB",
		    plan.span_base, plan.span_base + plan.span_size, plan.usable_bytes >> 20,
		    (uint64_t)plan.nbanks, (uint64_t)plan.nholes);
		for (unsigned i = 0; i < plan.nholes; i++) {
			print("mem_banks: hole %x: %x..%x (%x MiB)\n", (uint64_t)i,
			    plan.holes[i].lo, plan.holes[i].hi, (plan.holes[i].hi - plan.holes[i].lo) >> 20);
		}
		if (plan.nbanks >= 2 && plan.span_size > best_size &&
		    plan.banks[0].hi - plan.banks[0].lo >= MEM_BANK_FIRST_MIN &&
		    plan.banks[plan.nbanks - 1].hi - plan.banks[plan.nbanks - 1].lo >= MEM_BANK_LAST_MIN) {
			unsigned claimed = 0;
			int all_ok = 1;
			for (unsigned i = 0; i < plan.nbanks; i++) {
				uint64_t b = plan.banks[i].lo, sz = plan.banks[i].hi - b;
				uint64_t addr = b;
				efi_status cs = BS->allocate_pages(AllocateAddress, EfiLoaderData, sz >> 12, &addr);
				print("mem_banks: claim bank %x: %x..%x (%x MiB) status %x\n",
				    (uint64_t)i, b, b + sz, sz >> 20, cs);
				if (EFI_ERROR(cs)) {
					all_ok = 0;
					break;
				}
				claimed++;
			}
			if (all_ok) {
				active_bank_plan = plan;
				active_multibank = 1;
				win_base = plan.span_base;
				win_size = plan.span_size;
				print("mem_banks: ACTIVE span=%x size=%x usable=%x MiB (%x holes excluded)\n",
				    win_base, win_size, plan.usable_bytes >> 20, (uint64_t)plan.nholes);
				goto claimed_ok;
			}
			print("mem_banks: claim failed; freeing %x bank(s) and falling back to single bank\n",
			    (uint64_t)claimed);
			for (unsigned i = 0; i < claimed; i++) {
				uint64_t b = plan.banks[i].lo, sz = plan.banks[i].hi - b;
				BS->free_pages(b, sz >> 12);
			}
		} else {
			print("mem_banks: fallback to single bank (nbanks=%x span=%x best=%x)\n",
			    (uint64_t)plan.nbanks, plan.span_size, best_size);
		}
	}
	if (probe_banks) {
		struct mem_bank_plan plan;
		mem_bank_plan_build(raw_banks, nraw_banks, pay_lo, pay_hi, &plan);
		print("mem_banks: plan variant=%s span=%x..%x usable=%x MiB banks=%x holes=%x\n",
		    plan.is_12gb ? "12GB-capped" : "8GB",
		    plan.span_base, plan.span_base + plan.span_size, plan.usable_bytes >> 20,
		    (uint64_t)plan.nbanks, (uint64_t)plan.nholes);
		for (unsigned i = 0; i < plan.nholes; i++) {
			print("mem_banks: hole %x: %x..%x (%x MiB)\n", (uint64_t)i,
			    plan.holes[i].lo, plan.holes[i].hi, (plan.holes[i].hi - plan.holes[i].lo) >> 20);
		}
		/* Probe-verify secondary banks are claimable by UEFI and release immediately. */
		for (unsigned i = 0; i < plan.nbanks; i++) {
			uint64_t b = plan.banks[i].lo, sz = plan.banks[i].hi - b;
			if (b == best_base && sz == best_size) continue;
			uint64_t addr = b;
			efi_status ps = BS->allocate_pages(AllocateAddress, EfiLoaderData, sz >> 12, &addr);
			print("mem_banks: probe bank %x: %x..%x (%x MiB) status %x\n", (uint64_t)i, b, b + sz, sz >> 20, ps);
			if (!EFI_ERROR(ps)) {
				BS->free_pages(addr, sz >> 12);
			}
		}
	}
	if (pi->forced_base != 0 && (pi->forced_base & (BASE_ALIGN - 1)) != 0) {
		/* (the kernel maps its memory in blocks of that size from its base: a base between two is none it can take) */
		print("physbase %x is not a multiple of %x: not taken\n", pi->forced_base, (uint64_t)BASE_ALIGN);
	} else if (pi->forced_base != 0) {
		best_base = pi->forced_base;
		best_size = MAX_MEM_SIZE;
	}
	if (best_size > MAX_MEM_SIZE) {
		best_size = MAX_MEM_SIZE;
	}
	if (best_size == 0) {
		/* (said here: what a firmware answers to a claim of no pages at address 0 is its own affair) */
		print("no free range of 32 MB in the firmware's memory map: the kernel has nowhere to run (\"oem memmap\" shows the map)\n");
		return 0;
	}
	/* UEFI stays alive while the kernel runs, so the kernel must own all of its window. */
	uint64_t claim = best_base;
	efi_status s = BS->allocate_pages(AllocateAddress, EfiLoaderData, best_size >> 12, &claim);
	print("phys window %x size %x, claim status %x\n", best_base, best_size, s);
	if (EFI_ERROR(s)) {
		return 0;
	}
	win_base = best_base;
	win_size = best_size;
	active_multibank = 0;
claimed_ok:
	/*
	 * Memory below 4 GB for devices that take only 32-bit addresses (the audio DSP's buffers): every
	 * page of the kernel's window is above. Once, kept for the kernel (UEFI stays alive), and handed to
	 * it as boot-arg lowdma=<address> (LOW_DMA_SIZE bytes).
	 */
	if (low_dma == 0) {
		uint64_t at = 0xFFFFFFFFULL;
		if (EFI_ERROR(BS->allocate_pages(AllocateMaxAddress, EfiLoaderData, LOW_DMA_SIZE >> 12, &at))) {
			at = 0;
		}
		if (at != 0 && at < pay_hi && at + LOW_DMA_SIZE > pay_lo) {
			/* (over the payload, which UEFI may count as free: the devices would write into the next run's) */
			BS->free_pages(at, LOW_DMA_SIZE >> 12);
			at = pay_lo - 1;
			if (pay_lo <= LOW_DMA_SIZE ||
			    EFI_ERROR(BS->allocate_pages(AllocateMaxAddress, EfiLoaderData, LOW_DMA_SIZE >> 12, &at))) {
				at = 0;
			}
		}
		low_dma = at;
		print("low DMA memory %x\n", low_dma);
	}
	return 1;
}
