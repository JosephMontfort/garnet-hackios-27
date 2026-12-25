/* Part of the loader (included by loader.c, not compiled alone): clear AOSP "boot-recovery" BCB in misc. */
/*
 * Option A recovery-partition dual-boot safety fix:
 *
 * Android's `svc power reboot recovery` writes "boot-recovery" into the slot-independent
 * `misc` partition (AOSP bootloader_message). On Garnet, ABL does not clear `misc` on
 * reboot, Power hold, or `fastboot set_active`. Without clearing it here, booting
 * loader.efi from recovery_a traps the device in iOS indefinitely.
 *
 * Policy:
 *   - Exact GPT partition name match: "misc" (abort with 0 writes if missing or >1 match).
 *   - Block size must be 4096 or 512, partition size >= 4096 B, read/write/flush present.
 *   - Read-modify-write ONLY the first 4096 bytes.
 *   - ONLY write if bytes 0..12 match "boot-recovery" followed by NUL or ASCII whitespace.
 *   - Zero ONLY bytes 0..863 (command[32] + status[32] + recovery[768] + stage[32]).
 *     Preserve bytes 864..4095 bit-for-bit.
 *   - Flush, read back, and memcmp all 4096 bytes to verify.
 *
 * Called early in efi_main() (before parse_payload/dualboot_menu/run_kernel) so even an
 * early hang, panic, or hard power-off returns to Android, and again before every
 * reset_system() path (harmless no-op if already cleared). Because it runs before
 * parse_payload(), cmdline flags like misc_clear=0 cannot bypass early trap protection.
 */
#define MISC_BCB_WINDOW    4096u
#define MISC_BCB_CLEAR_LEN 864u
#define MISC_BCB_MARKER    "misc_bcb: v1"

enum {
	MISC_BCB_ERR_VERIFY = -4,
	MISC_BCB_ERR_IO     = -3,
	MISC_BCB_ERR_PARAM  = -2,
	MISC_BCB_ERR_PART   = -1,
	MISC_BCB_NOOP       = 0,
	MISC_BCB_CLEARED    = 1,
};

static uint8_t misc_bcb_read_buf[MISC_BCB_WINDOW] __attribute__((aligned(4096)));
static uint8_t misc_bcb_write_buf[MISC_BCB_WINDOW] __attribute__((aligned(4096)));
static uint8_t misc_bcb_verify_buf[MISC_BCB_WINDOW] __attribute__((aligned(4096)));
static int misc_bcb_busy;

static int
misc_is_boot_recovery(const uint8_t *buf)
{
	static const char cmd[] = "boot-recovery";
	unsigned len = (unsigned)(sizeof(cmd) - 1);

	for (unsigned i = 0; i < len; i++) {
		if (buf[i] != (uint8_t)cmd[i]) {
			return 0;
		}
	}
	uint8_t end = buf[len];
	return end == 0 || end == '\n' || end == '\r' || end == ' ' || end == '\t';
}

static efi_block_io *
misc_find_partition(void)
{
	static const efi_guid part_guid = EFI_PARTITION_INFO_GUID;
	static const efi_guid blk_guid = EFI_BLOCK_IO_GUID;
	static const char16 want[] = u"misc";
	efi_handle *handles = NULL;
	uint64_t count = 0;
	efi_block_io *found = NULL;
	unsigned matches = 0;

	if (BS == NULL || BS->locate_handle_buffer == NULL || BS->handle_protocol == NULL || BS->free_pool == NULL) {
		return NULL;
	}
	if (EFI_ERROR(BS->locate_handle_buffer(ByProtocol, &part_guid, NULL, &count, &handles))) {
		print(MISC_BCB_MARKER " skip (no partition info)\n");
		return NULL;
	}
	for (uint64_t i = 0; i < count; i++) {
		efi_partition_info *info = NULL;
		efi_block_io *bio = NULL;
		int match = 1;

		if (EFI_ERROR(BS->handle_protocol(handles[i], &part_guid, (void **)&info)) || info == NULL ||
		    info->type != 2) {
			continue;
		}
		for (unsigned k = 0; k < sizeof(want) / sizeof(want[0]); k++) {
			if (info->name[k] != want[k]) {
				match = 0;
				break;
			}
		}
		if (!match) {
			continue;
		}
		matches++;
		if (matches > 1) {
			print(MISC_BCB_MARKER " abort (multiple misc partitions, 0 writes)\n");
			BS->free_pool(handles);
			return NULL;
		}
		if (!EFI_ERROR(BS->handle_protocol(handles[i], &blk_guid, (void **)&bio))) {
			found = bio;
		}
	}
	BS->free_pool(handles);
	if (matches == 0 || found == NULL) {
		print(MISC_BCB_MARKER " skip (no misc partition, 0 writes)\n");
		return NULL;
	}
	return found;
}

static int
misc_clear_bcb_on_bio(efi_block_io *bio)
{
	efi_block_media *m;
	uint64_t bs, min_blocks;
	efi_status st;

	if (bio == NULL || bio->media == NULL || bio->read_blocks == NULL ||
	    bio->write_blocks == NULL || bio->flush_blocks == NULL) {
		print(MISC_BCB_MARKER " abort (missing BlockIo ops, 0 writes)\n");
		return MISC_BCB_ERR_PARAM;
	}
	m = bio->media;
	if (!m->present || m->read_only) {
		print(MISC_BCB_MARKER " abort (misc not present or read-only, 0 writes)\n");
		return MISC_BCB_ERR_PARAM;
	}
	bs = m->block_size;
	if (bs != 4096u && bs != 512u) {
		print(MISC_BCB_MARKER " abort (unsupported block size %d, 0 writes)\n", bs);
		return MISC_BCB_ERR_PARAM;
	}
	min_blocks = MISC_BCB_WINDOW / bs;
	if (m->last_block < min_blocks - 1u) {
		print(MISC_BCB_MARKER " abort (misc smaller than 4096 B, 0 writes)\n");
		return MISC_BCB_ERR_PARAM;
	}

	st = bio->read_blocks(bio, m->media_id, 0, MISC_BCB_WINDOW, misc_bcb_read_buf);
	if (EFI_ERROR(st)) {
		print(MISC_BCB_MARKER " error reading misc (%x, 0 writes)\n", st);
		return MISC_BCB_ERR_IO;
	}
	if (!misc_is_boot_recovery(misc_bcb_read_buf)) {
		print(MISC_BCB_MARKER " no boot-recovery (0 writes)\n");
		return MISC_BCB_NOOP;
	}

	memcpy(misc_bcb_write_buf, misc_bcb_read_buf, MISC_BCB_WINDOW);
	memset(misc_bcb_write_buf, 0, MISC_BCB_CLEAR_LEN);

	st = bio->write_blocks(bio, m->media_id, 0, MISC_BCB_WINDOW, misc_bcb_write_buf);
	if (EFI_ERROR(st)) {
		print(MISC_BCB_MARKER " ERROR writing misc (%x)\n", st);
		return MISC_BCB_ERR_IO;
	}
	st = bio->flush_blocks(bio);
	if (EFI_ERROR(st)) {
		print(MISC_BCB_MARKER " ERROR flushing misc (%x)\n", st);
		return MISC_BCB_ERR_IO;
	}
	st = bio->read_blocks(bio, m->media_id, 0, MISC_BCB_WINDOW, misc_bcb_verify_buf);
	if (EFI_ERROR(st)) {
		print(MISC_BCB_MARKER " ERROR reading back misc (%x)\n", st);
		return MISC_BCB_ERR_IO;
	}
	if (memcmp(misc_bcb_verify_buf, misc_bcb_write_buf, MISC_BCB_WINDOW) != 0) {
		print(MISC_BCB_MARKER " ERROR readback mismatch\n");
		return MISC_BCB_ERR_VERIFY;
	}
	print(MISC_BCB_MARKER " cleared boot-recovery (864 B, readback ok)\n");
	return MISC_BCB_CLEARED;
}

static int
misc_clear_bcb(void)
{
	efi_block_io *bio;
	int rc;

	if (misc_bcb_busy) {
		return MISC_BCB_NOOP;
	}
	misc_bcb_busy = 1;
	bio = misc_find_partition();
	if (bio == NULL) {
		misc_bcb_busy = 0;
		return MISC_BCB_ERR_PART;
	}
	rc = misc_clear_bcb_on_bio(bio);
	misc_bcb_busy = 0;
	return rc;
}
