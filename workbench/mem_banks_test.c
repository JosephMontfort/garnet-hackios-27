#include <assert.h>
#include <stdint.h>
#include <stdio.h>

#define BASE_ALIGN         0x02000000ULL
#define PAGE_SIZE_MAX      0x4000ULL
#define MAX_MEM_SIZE       0x1F0000000ULL
#define MEM_BANK_MAX       8
#define MEM_BANK_FIRST_MIN 0x10000000ULL
#define MEM_BANK_LAST_MIN  0x01000000ULL

struct mem_bank_desc { uint64_t lo, hi; };
struct mem_bank_plan {
	uint64_t span_base, span_size, usable_bytes;
	int is_12gb;
	unsigned nbanks, nholes;
	struct mem_bank_desc banks[MEM_BANK_MAX];
	struct mem_bank_desc holes[MEM_BANK_MAX];
};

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

/* Exact copy of arch/arm64/boot/src/window.c:mem_bank_plan_build() */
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
			continue;
		}
		if (hi > max_hi) max_hi = hi;
		if (lo < pay_hi && hi > pay_lo) {
			uint64_t below = pay_lo > lo ? pay_lo - lo : 0;
			uint64_t above = hi > pay_hi ? hi - pay_hi : 0;
			if (below > above) hi = pay_lo;
			else lo = pay_hi;
		}
		lo = (lo + PAGE_SIZE_MAX - 1) & ~(PAGE_SIZE_MAX - 1);
		hi &= ~(PAGE_SIZE_MAX - 1);
		if (hi > lo) {
			tmp[n].lo = lo;
			tmp[n].hi = hi;
			n++;
		}
	}
	plan->is_12gb = (max_hi > 0x980000000ULL);
	for (unsigned i = 0; i < n; i++) {
		for (unsigned j = i + 1; j < n; j++) {
			if (tmp[j].lo < tmp[i].lo) {
				struct mem_bank_desc t = tmp[i];
				tmp[i] = tmp[j];
				tmp[j] = t;
			}
		}
	}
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
overlaps(uint64_t a0, uint64_t a1, uint64_t b0, uint64_t b1)
{
	return a0 < b1 && b0 < a1;
}

static uint64_t
holes_sum(const struct mem_bank_plan *p)
{
	uint64_t s = 0;
	for (unsigned i = 0; i < p->nholes; i++) {
		s += p->holes[i].hi - p->holes[i].lo;
	}
	return s;
}

int
main(void)
{
	struct mem_bank_plan p;

	/* Test 1: EXACT live 8 GB Garnet UEFI mem_map: (from 234718 boot log + <4GiB noise). */
	struct mem_bank_desc garnet8[] = {
		{ 0x8bc00000ULL,  0x9a200000ULL },   /* <4GiB modem carveout: excluded */
		{ 0x8c0000000ULL, 0x980000000ULL },  /* 3,072 MiB primary */
		{ 0x800000000ULL, 0x830000000ULL },  /*   768 MiB (stops at HYP Reserved 0x830000000) */
		{ 0x8ba100000ULL, 0x8bbf00000ULL },  /*    30 MiB (kept with 16K interior rounding!) */
		{ 0x840000000ULL, 0x8b9b00000ULL },  /* 1,947 MiB (kept in full!) */
	};
	mem_bank_plan_build(garnet8, 5, 0xF0000000ULL, 0xF4000000ULL, &p);
	assert(p.is_12gb == 0);
	assert(p.span_base == 0x800000000ULL);
	assert(p.span_size == 0x180000000ULL);        /* 6.0 GiB <= 7.75 GiB MAX_MEM_SIZE */
	assert((p.span_base & (BASE_ALIGN - 1)) == 0);
	assert((p.span_size & (BASE_ALIGN - 1)) == 0);
	assert(p.nbanks == 4);
	assert(p.nholes == 3);
	assert((p.usable_bytes >> 20) == 5817);       /* 768 + 1947 + 30 + 3072 MiB */
	assert(p.usable_bytes + holes_sum(&p) == p.span_size);

	/* Verify ZERO overlap with ALL 8 GB reserved/hardware holes. */
	struct mem_bank_desc gaps8[] = {
		{ 0x830000000ULL, 0x840000000ULL },   /* HYP Reserved + 4 MiB HW hole */
		{ 0x8b9b00000ULL, 0x8ba100000ULL },   /* 6 MiB HW hole */
		{ 0x8bbf00000ULL, 0x8c0000000ULL },   /* 65 MiB HW hole */
	};
	for (unsigned i = 0; i < p.nbanks; i++) {
		assert((p.banks[i].lo & (PAGE_SIZE_MAX - 1)) == 0);
		assert((p.banks[i].hi & (PAGE_SIZE_MAX - 1)) == 0);
		assert(p.banks[i].lo >= 0x100000000ULL);
		for (unsigned g = 0; g < 3; g++) {
			assert(!overlaps(p.banks[i].lo, p.banks[i].hi, gaps8[g].lo, gaps8[g].hi));
		}
	}
	printf("garnet_8gb_multibank         ok (usable=%llu MiB, banks=%u, holes=%u, span=%llx..%llx)\n",
	    (unsigned long long)(p.usable_bytes >> 20), p.nbanks, p.nholes,
	    (unsigned long long)p.span_base, (unsigned long long)(p.span_base + p.span_size));

	/* Test 2: EXACT live 12 GB Garnet UEFI mem_map: (from garnet-ios27-dualboot-log-20261225-012140.txt). */
	struct mem_bank_desc garnet12[] = {
		{ 0x800000000ULL, 0x830000000ULL },  /*   768 MiB (HYP Reserved at 0x830000000) */
		{ 0x840000000ULL, 0x8b7b00000ULL },  /* 1,915 MiB */
		{ 0x8b8100000ULL, 0x8b9f00000ULL },  /*    30 MiB */
		{ 0x8c0000000ULL, 0xa80000000ULL },  /* 7,168 MiB -> clamped inside MAX_MEM_SIZE! */
	};
	mem_bank_plan_build(garnet12, 4, 0xF0000000ULL, 0xF4000000ULL, &p);
	assert(p.is_12gb == 1);
	assert(p.span_base == 0x840000000ULL);        /* skips bank 0 to maximize usable RAM in 7.75 GiB! */
	assert(p.span_size == MAX_MEM_SIZE);          /* 0x1F0000000 = 7,936 MiB span */
	assert(p.nbanks == 3);
	assert(p.nholes == 2);
	assert((p.usable_bytes >> 20) == 7833);       /* 1915 + 30 + 5888 MiB */
	assert(p.usable_bytes + holes_sum(&p) == p.span_size);
	struct mem_bank_desc gaps12[] = {
		{ 0x83fa00000ULL, 0x840000000ULL },
		{ 0x8b7b00000ULL, 0x8b8100000ULL },
		{ 0x8b9f00000ULL, 0x8c0000000ULL },
	};
	for (unsigned i = 0; i < p.nbanks; i++) {
		assert((p.banks[i].lo & (PAGE_SIZE_MAX - 1)) == 0);
		assert((p.banks[i].hi & (PAGE_SIZE_MAX - 1)) == 0);
		for (unsigned g = 0; g < 3; g++) {
			assert(!overlaps(p.banks[i].lo, p.banks[i].hi, gaps12[g].lo, gaps12[g].hi));
		}
	}
	printf("garnet_12gb_autodetect       ok (usable=%llu MiB, banks=%u, holes=%u, span=%llx..%llx)\n",
	    (unsigned long long)(p.usable_bytes >> 20), p.nbanks, p.nholes,
	    (unsigned long long)p.span_base, (unsigned long long)(p.span_base + p.span_size));

	/* Test 3: payload overlap inside high bank stays excluded. */
	struct mem_bank_desc pay[] = { { 0x8c0000000ULL, 0x940000000ULL } };
	mem_bank_plan_build(pay, 1, 0x8d0000000ULL, 0x8d4000000ULL, &p);
	assert(p.nbanks == 1 && !overlaps(p.banks[0].lo, p.banks[0].hi, 0x8d0000000ULL, 0x8d4000000ULL));
	printf("payload_exclusion            ok\n");

	/* Test 4: unaligned boundary rounds strictly inward to 16 KiB (never into hole). */
	struct mem_bank_desc unalign[] = {
		{ 0x800000000ULL, 0x820001234ULL },
		{ 0x840002000ULL, 0x880000000ULL },
	};
	mem_bank_plan_build(unalign, 2, 0xF0000000ULL, 0xF4000000ULL, &p);
	assert(p.nbanks == 2);
	assert(p.banks[0].hi == 0x820000000ULL);
	assert(p.banks[1].lo == 0x840004000ULL);
	assert(p.holes[0].lo == 0x820000000ULL && p.holes[0].hi == 0x840004000ULL);
	printf("inward_16k_rounding          ok\n");

	/* Test 5: tiny first bank (<256 MiB) is skipped safely. */
	struct mem_bank_desc tiny[] = {
		{ 0x800000000ULL, 0x808000000ULL },  /* 128 MiB < MEM_BANK_FIRST_MIN */
		{ 0x8c0000000ULL, 0x980000000ULL },  /* 3,072 MiB */
	};
	mem_bank_plan_build(tiny, 2, 0xF0000000ULL, 0xF4000000ULL, &p);
	assert(p.nbanks == 1 && p.span_base == 0x8c0000000ULL);
	printf("tiny_first_bank_skip         ok\n");

	/* Test 6: boot-arg mode parser & auto-detect when mem_banks= is omitted. */
	assert(mem_bank_cmdline_present("adsp=1 mem_banks=0", "mem_banks") == 1);
	assert(mem_bank_cmdline_present("adsp=1 bt=2", "mem_banks") == 0);
	assert(mem_bank_cmdline_present("xmem_banks=2", "mem_banks") == 0);
	assert(mem_bank_cmdline_val("adsp=1 mem_banks=0", "mem_banks") == 0);
	assert(mem_bank_cmdline_val("adsp=1 mem_banks=1", "mem_banks") == 1);
	assert(mem_bank_cmdline_val("mem_banks=2 modem=1", "mem_banks") == 2);
	assert(mem_bank_cmdline_val("adsp=1 mem_full=1", "mem_full") == 1);
	assert(mem_bank_cmdline_val("xmem_banks=2", "mem_banks") == 0);
	printf("cmdline_mode_parser          ok\n");
	return 0;
}
