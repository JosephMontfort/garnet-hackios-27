/* Part of the loader (included by loader.c, not compiled alone): where the DSU image lies in userdata: Android's lp_metadata, read. */
/* (the DSU image's place on the storage: see "oem dsu" below) */
static efi_status dsu_read(efi_block_io *data, uint64_t offset, uint64_t n, uint8_t *dest);
#define DSU_MAX_EXTENTS     4096
#define DSU_LOG_MAX_EXTENTS 4096	/* a userdata_gsi of some GB is in many pieces */
#define LP_GEOMETRY_MAGIC   0x616c4467u
#define LP_HEADER_MAGIC     0x414c5030u

struct dsu_ext {
	uint64_t sector, count;         /* in userdata, 512-byte sectors */
};

static struct dsu_ext dsu_extent[DSU_MAX_EXTENTS];
static unsigned dsu_extents;
static uint64_t dsu_bytes;

static struct dsu_ext dsu_log_extent[DSU_LOG_MAX_EXTENTS];
static unsigned dsu_log_extents;
static uint64_t dsu_log_bytes;
/*
 * userdata_gsi is two things: the log in its first DSU_LOG_AREA bytes, and, when the module made it large enough,
 * the rest as "dsudata", where Darwin's /private/var is kept between boots (init/var_store.c). The 8 MB one of an
 * older install is all log, as before.
 */
#define DSU_LOG_AREA        (64ULL << 20)
static uint64_t
dsu_data_bytes(void)
{
	return dsu_log_bytes >= 2 * DSU_LOG_AREA ? (dsu_log_bytes - DSU_LOG_AREA) & ~4095ULL : 0;
}
/* how far the log may be written */
static uint64_t
dsu_log_cap(void)
{
	return dsu_data_bytes() != 0 ? DSU_LOG_AREA : dsu_log_bytes;
}

/*
 * A 64-bit number of the metadata, a byte at a time: an extent is 24 bytes packed, so its sector (at 12)
 * lies on a 4-byte boundary only, and an unaligned load is no load to make (it faults in Device memory).
 */
static uint64_t
dsu_u64(const uint8_t *p)
{
	uint64_t v = 0;

	for (int i = 7; i >= 0; i--) {
		v = v << 8 | p[i];
	}
	return v;
}

static int
dsu_parse_part(const uint8_t *t, uint32_t po, uint32_t pn, uint32_t ps, uint32_t eo, uint32_t en, uint32_t es,
    uint64_t userdata_sectors, const char *want, struct dsu_ext *out_ext, unsigned max_ext, unsigned *out_n,
    uint64_t *out_bytes)
{
	uint32_t want_len = 0;

	while (want[want_len] != 0) {
		want_len++;
	}
	for (uint32_t i = 0; i < pn; i++) {
		const uint8_t *e = t + po + (uint64_t)i * ps;
		uint32_t first, n;
		uint64_t bytes = 0;
		unsigned k = 0;

		while (k <= want_len && e[k] == (uint8_t)want[k]) {
			k++;
		}
		if (k != want_len + 1) {
			continue;
		}
		first = *(const uint32_t *)(e + 40);
		n = *(const uint32_t *)(e + 44);
		if (n == 0 || n > max_ext || (uint64_t)first + n > en) {
			return 0;
		}
		for (uint32_t x = 0; x < n; x++) {
			const uint8_t *ex = t + eo + (uint64_t)(first + x) * es;
			uint64_t count = dsu_u64(ex), sector = dsu_u64(ex + 12);

			if (*(const uint32_t *)(ex + 8) != 0 /* linear */ || count > userdata_sectors || sector > userdata_sectors - count) {
				return 0;
			}
		}
		for (uint32_t x = 0; x < n; x++) {
			const uint8_t *ex = t + eo + (uint64_t)(first + x) * es;

			out_ext[x].sector = dsu_u64(ex + 12);
			out_ext[x].count = dsu_u64(ex);
			bytes += out_ext[x].count * 512;
		}
		*out_n = n;
		*out_bytes = bytes;
		return 1;
	}
	return 0;
}

/* The extents of system_gsi (and optional userdata_gsi for persistent logs) from one lp_metadata; 0 = none. */
static int
dsu_parse(const uint8_t *p, uint64_t room, uint64_t userdata_sectors)
{
	const uint8_t *h = p + 4096;
	uint32_t header_size, tables_size, po, pn, ps, eo, en, es;
	const uint8_t *t;

	if (room < 4096 + 256 || *(const uint32_t *)h != LP_HEADER_MAGIC) {
		return 0;
	}
	header_size = *(const uint32_t *)(h + 8);
	tables_size = *(const uint32_t *)(h + 44);
	if (header_size < 128 || header_size > 256 || tables_size > room - 4096 - header_size) {
		return 0;
	}
	t = h + header_size;
	po = *(const uint32_t *)(h + 80), pn = *(const uint32_t *)(h + 84), ps = *(const uint32_t *)(h + 88);
	eo = *(const uint32_t *)(h + 92), en = *(const uint32_t *)(h + 96), es = *(const uint32_t *)(h + 100);
	if (ps < 52 || es < 24 || (uint64_t)po + (uint64_t)pn * ps > tables_size || (uint64_t)eo + (uint64_t)en * es > tables_size) {
		return 0;
	}
	if (!dsu_parse_part(t, po, pn, ps, eo, en, es, userdata_sectors, "system_gsi",
	    dsu_extent, DSU_MAX_EXTENTS, &dsu_extents, &dsu_bytes)) {
		return 0;
	}
	if (!dsu_parse_part(t, po, pn, ps, eo, en, es, userdata_sectors, "userdata_gsi",
	    dsu_log_extent, DSU_LOG_MAX_EXTENTS, &dsu_log_extents, &dsu_log_bytes)) {
		dsu_log_extents = 0;
		dsu_log_bytes = 0;
	}
	return 1;
}
