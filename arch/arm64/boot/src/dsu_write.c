/* Part of the loader (included by loader.c, not compiled alone): DSU extent writer (system_gsi patch & userdata_gsi log). */
static uint8_t dsu_check[8u << 20] __attribute__((aligned(4096)));

static int
dsu_write_extents(efi_block_io *data, const struct dsu_ext *exts, unsigned nexts, uint64_t total_bytes,
    uint64_t offset, const uint8_t *src, uint64_t n, const char *label, int quiet)
{
	uint64_t bs = data->media->block_size, image_at = 0;

	if (bs == 0 || offset % bs || n % bs || offset > total_bytes || n > total_bytes - offset) {
		if (!quiet) {
			print("dsu: %s at %x of %d bytes: not whole blocks inside image\n", label, offset, n);
		}
		return 0;
	}
	if (!hc_list_is_uefis()) {
		if (!quiet) {
			hc_print_state("dsu write skipped");
			print("dsu: %s: NOT WRITTEN: UEFI's transfer list is not the one in the controller\n", label);
		}
		return 0;
	}
	for (unsigned x = 0; x < nexts && image_at < offset + n; x++) {
		uint64_t len = exts[x].count * 512, start = exts[x].sector * 512;
		uint64_t from = offset > image_at ? offset : image_at;
		uint64_t to = offset + n < image_at + len ? offset + n : image_at + len;

		if (from < to && ((start + (from - image_at)) % bs || (start + (to - image_at)) % bs)) {
			print("dsu: %s: extent %d (sector %x, %d sectors) is not in whole blocks: nothing written\n",
			    label, (uint64_t)x, exts[x].sector, exts[x].count);
			return 0;
		}
		image_at += len;
	}
	image_at = 0;
	for (unsigned x = 0; x < nexts && n > 0; x++) {
		uint64_t len = exts[x].count * 512, start = exts[x].sector * 512;

		if (offset >= image_at + len) {
			image_at += len;
			continue;
		}
		while (n > 0 && offset < image_at + len) {
			uint64_t at = start + (offset - image_at);
			uint64_t piece = image_at + len - offset;

			if (piece > n) {
				piece = n;
			}
			if (piece > sizeof(dsu_check)) {
				piece = sizeof(dsu_check);
			}
			wdt_pet();
			if (at % bs || EFI_ERROR(data->write_blocks(data, data->media->media_id, at / bs, piece, (void *)src)) ||
			    EFI_ERROR(data->flush_blocks(data)) ||
			    EFI_ERROR(data->read_blocks(data, data->media->media_id, at / bs, piece, dsu_check)) ||
			    memcmp(dsu_check, src, piece) != 0) {
				print("dsu: %s: writing %d bytes at sector %x failed or did not read back\n",
				    label, piece, at / 512);
				return 0;
			}
			src += piece;
			offset += piece;
			n -= piece;
		}
		image_at += len;
	}
	return n == 0;
}

static int
dsu_write(efi_block_io *data, uint64_t offset, const uint8_t *src, uint64_t n)
{
	return dsu_write_extents(data, dsu_extent, dsu_extents, dsu_bytes, offset, src, n, "patch", 0);
}

static int dsu_log_probed;

static int
dsu_write_log_fallback(const char *buf, uint64_t len)
{
	efi_block_io *tmp = NULL;
	uint64_t bs, aligned;

	if (dsu_log_disabled || !hc_list_is_uefis()) {
		return 0;
	}
	if (dsu_log_extents == 0 && !dsu_log_probed) {
		dsu_log_probed = 1;
		dsu_find(&tmp);
	}
	if (dsu_data_bio == NULL || dsu_log_extents == 0) {
		return 0;
	}
	bs = dsu_data_bio->media->block_size;
	if (bs == 0) {
		return 0;
	}
	aligned = (len + bs - 1) / bs * bs;
	if (aligned > dsu_log_cap()) {
		aligned = dsu_log_cap() - (dsu_log_cap() % bs);
	}
	if (aligned == 0) {
		return 0;
	}
	return dsu_write_extents(dsu_data_bio, dsu_log_extent, dsu_log_extents, dsu_log_bytes,
	    0, (const uint8_t *)buf, aligned, "dsu-log", 1);
}

#define DSU_STREAM_STAGE_SIZE   (256u * 1024u)
#define DSU_STREAM_NUL_GUARD    64u

static uint8_t dsu_stream_blk[4096] __attribute__((aligned(4096)));
static uint8_t dsu_stream_zero[4096] __attribute__((aligned(4096)));
static uint8_t dsu_stream_stage[DSU_STREAM_STAGE_SIZE] __attribute__((aligned(4096)));
static uint64_t dsu_stream_pos;
static uint64_t dsu_stream_cap;
static int dsu_stream_active;
static uint32_t dsu_synced_head;
static uint32_t dsu_synced_ring_at;

static int
dsu_stream_was_active(void)
{
	return dsu_stream_active;
}

static void
dsu_stream_append(const uint8_t *src, uint64_t len)
{
	uint64_t bs;

	if (dsu_log_disabled || !dsu_stream_active || len == 0 || dsu_data_bio == NULL || dsu_log_extents == 0 || !hc_list_is_uefis()) {
		return;
	}
	bs = dsu_data_bio->media->block_size;
	if (bs == 0 || bs > sizeof(dsu_stream_blk)) {
		return;
	}
	if (dsu_stream_pos >= dsu_stream_cap) {
		return;
	}
	if (len > dsu_stream_cap - dsu_stream_pos) {
		len = dsu_stream_cap - dsu_stream_pos;
	}
	while (len > 0) {
		uint64_t blk_off = dsu_stream_pos % bs;
		uint64_t blk_start = dsu_stream_pos - blk_off;
		uint64_t take = DSU_STREAM_STAGE_SIZE - blk_off;
		uint64_t total, aligned;

		if (take > len) {
			take = len;
		}
		if (blk_off > 0) {
			memcpy(dsu_stream_stage, dsu_stream_blk, blk_off);
		}
		memcpy(dsu_stream_stage + blk_off, src, take);
		total = blk_off + take;
		aligned = (total + bs - 1) / bs * bs;
		if (aligned > total) {
			memset(dsu_stream_stage + total, 0, aligned - total);
		}
		if (!dsu_write_extents(dsu_data_bio, dsu_log_extent, dsu_log_extents, dsu_log_bytes,
		    blk_start, dsu_stream_stage, aligned, "dsu-stream", 1)) {
			return;
		}
		dsu_stream_pos += take;
		src += take;
		len -= take;

		uint64_t new_off = dsu_stream_pos % bs;
		if (new_off > 0) {
			memcpy(dsu_stream_blk, dsu_stream_stage + aligned - bs, bs);
		} else {
			memset(dsu_stream_blk, 0, bs);
		}
		/* Keep >= DSU_STREAM_NUL_GUARD trailing NUL bytes so read-log stops cleanly at EOF. */
		if (len == 0 && (new_off == 0 || bs - new_off < DSU_STREAM_NUL_GUARD)) {
			uint64_t z_at = (dsu_stream_pos + bs - 1) / bs * bs;
			if (z_at + bs <= dsu_log_cap()) {
				dsu_write_extents(dsu_data_bio, dsu_log_extent, dsu_log_extents, dsu_log_bytes,
				    z_at, dsu_stream_zero, bs, "dsu-stream-nul", 1);
			}
		}
	}
}

static void
dsu_stream_begin(void)
{
	static const char hdr[] = "\n== KERNEL LOG (live) ==\n";
	efi_block_io *tmp = NULL;
	uint64_t bs;

	dsu_stream_active = 0;
	dsu_stream_pos = 0;
	dsu_stream_cap = 0;
	dsu_synced_head = 0;
	dsu_synced_ring_at = 0;
	if (dsu_log_disabled || !hc_list_is_uefis()) {
		return;
	}
	if (dsu_log_extents == 0 && !dsu_log_probed) {
		dsu_log_probed = 1;
		dsu_find(&tmp);
	}
	if (dsu_data_bio == NULL || dsu_log_extents == 0) {
		return;
	}
	bs = dsu_data_bio->media->block_size;
	if (bs == 0 || bs > sizeof(dsu_stream_blk) || dsu_log_cap() <= bs) {
		return;
	}
	dsu_stream_cap = dsu_log_cap() - bs;
	memset(dsu_stream_blk, 0, sizeof(dsu_stream_blk));
	dsu_stream_active = 1;
	if (log_len > 0) {
		dsu_stream_append((const uint8_t *)log_buf, log_len);
	}
	dsu_stream_append((const uint8_t *)hdr, sizeof(hdr) - 1);
}

static void
dsu_stream_sync(const struct kernel_live *live, uint64_t slide)
{
	const char *log;
	uint32_t len, ring_at;
	int wrapped;

	if (dsu_log_disabled || !dsu_stream_active || live == NULL || !kernel_log_believable(live) || !hc_list_is_uefis()) {
		return;
	}
	log = (const char *)(live->log + slide);
	flush_dcache(live->log_len + slide, live->log_len + slide + 4);
	flush_dcache(live->log_ring_at + slide, live->log_ring_at + slide + 4);
	flush_dcache(live->log_wrapped + slide, live->log_wrapped + slide + 1);
	len = *(volatile uint32_t *)(live->log_len + slide);
	ring_at = *(volatile uint32_t *)(live->log_ring_at + slide);
	wrapped = *(volatile uint8_t *)(live->log_wrapped + slide);

	if (len > live->log_head + live->log_ring || (live->log_ring != 0 && ring_at >= live->log_ring)) {
		return;
	}
	if (dsu_synced_head < live->log_head) {
		uint32_t avail = (wrapped || len > live->log_head) ? (uint32_t)live->log_head : len;
		if (avail > dsu_synced_head) {
			uint32_t n = avail - dsu_synced_head;
			flush_dcache((uint64_t)(uintptr_t)(log + dsu_synced_head),
			    (uint64_t)(uintptr_t)(log + avail));
			dsu_stream_append((const uint8_t *)(log + dsu_synced_head), n);
			dsu_synced_head = avail;
		}
	}
	if (dsu_synced_head == live->log_head && live->log_ring > 0) {
		uint32_t cur_at = wrapped ? ring_at : (len > live->log_head ? len - (uint32_t)live->log_head : 0);
		if (cur_at > dsu_synced_ring_at) {
			uint32_t n = cur_at - dsu_synced_ring_at;
			flush_dcache((uint64_t)(uintptr_t)(log + live->log_head + dsu_synced_ring_at),
			    (uint64_t)(uintptr_t)(log + live->log_head + cur_at));
			dsu_stream_append((const uint8_t *)(log + live->log_head + dsu_synced_ring_at), n);
			dsu_synced_ring_at = cur_at;
		} else if (cur_at < dsu_synced_ring_at) {
			uint32_t tail_n = (uint32_t)live->log_ring - dsu_synced_ring_at;
			if (tail_n > 0) {
				flush_dcache((uint64_t)(uintptr_t)(log + live->log_head + dsu_synced_ring_at),
				    (uint64_t)(uintptr_t)(log + live->log_head + live->log_ring));
				dsu_stream_append((const uint8_t *)(log + live->log_head + dsu_synced_ring_at), tail_n);
			}
			if (cur_at > 0) {
				flush_dcache((uint64_t)(uintptr_t)(log + live->log_head),
				    (uint64_t)(uintptr_t)(log + live->log_head + cur_at));
				dsu_stream_append((const uint8_t *)(log + live->log_head), cur_at);
			}
			dsu_synced_ring_at = cur_at;
		}
	}
}
