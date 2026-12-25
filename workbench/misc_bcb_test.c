/* Host unit test for arch/arm64/boot/src/misc_bcb.c */
#include <assert.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define EFIAPI
#define EFI_ERROR(s) ((s) != 0)
typedef uint64_t efi_status;
typedef void *efi_handle;
typedef uint16_t char16;
typedef struct { uint32_t d1; uint16_t d2, d3; uint8_t d4[8]; } efi_guid;

#define EFI_PARTITION_INFO_GUID { 0x8cf2f62c, 0xbc9b, 0x4821, { 0x80, 0x8d, 0xec, 0x9e, 0xc4, 0x21, 0xa1, 0xa0 } }
#define EFI_BLOCK_IO_GUID       { 0x964e5b21, 0x6459, 0x11d2, { 0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b } }
#define ByProtocol 2

typedef struct {
	uint32_t media_id;
	uint8_t removable, present, logical, read_only, write_caching;
	uint8_t pad[3];
	uint32_t block_size;
	uint32_t io_align;
	uint64_t last_block;
} efi_block_media;

typedef struct efi_block_io {
	uint64_t revision;
	efi_block_media *media;
	void *reset;
	efi_status (*read_blocks)(struct efi_block_io *self, uint32_t media_id, uint64_t lba, uint64_t size, void *buf);
	efi_status (*write_blocks)(struct efi_block_io *self, uint32_t media_id, uint64_t lba, uint64_t size, void *buf);
	efi_status (*flush_blocks)(struct efi_block_io *self);
} efi_block_io;

typedef struct {
	uint32_t revision;
	uint32_t type;
	uint8_t system;
	uint8_t reserved[7];
	efi_guid type_guid, unique_guid;
	uint64_t start_lba, end_lba, attributes;
	char16 name[36];
} efi_partition_info;

typedef struct {
	efi_status (*locate_handle_buffer)(int search_type, const efi_guid *proto, void *key,
	    uint64_t *count, efi_handle **buf);
	efi_status (*handle_protocol)(efi_handle handle, const efi_guid *proto, void **iface);
	efi_status (*free_pool)(void *buf);
} mock_bs_t;

static mock_bs_t mock_bs;
static mock_bs_t *BS = &mock_bs;

static char last_log[4096];
static size_t last_log_len;

static void
print(const char *fmt, ...)
{
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(last_log + last_log_len, sizeof(last_log) - last_log_len, fmt, ap);
	va_end(ap);
	if (n > 0) {
		size_t room = sizeof(last_log) - last_log_len - 1;
		last_log_len += (size_t)n < room ? (size_t)n : room;
	}
}

static void
reset_log(void)
{
	last_log[0] = 0;
	last_log_len = 0;
}

#include "../arch/arm64/boot/src/misc_bcb.c"

static const efi_guid k_part_guid = EFI_PARTITION_INFO_GUID;
static const efi_guid k_blk_guid = EFI_BLOCK_IO_GUID;

struct fake_part {
	efi_partition_info info;
	efi_block_io bio;
	efi_block_media media;
};

static uint8_t disk[8192];
static int read_calls, write_calls, flush_calls;
static int corrupt_readback;
static struct fake_part parts[4];
static unsigned part_count;

static void
set_name(efi_partition_info *info, const char *name)
{
	size_t i = 0;
	memset(info->name, 0, sizeof(info->name));
	for (; name[i] && i < 35; i++) {
		info->name[i] = (char16)name[i];
	}
}

static efi_status
fake_read(efi_block_io *self, uint32_t media_id, uint64_t lba, uint64_t size, void *buf)
{
	(void)self;
	(void)media_id;
	read_calls++;
	if (lba != 0 || size != 4096) {
		return 1;
	}
	memcpy(buf, disk, size);
	if (corrupt_readback && read_calls >= 2) {
		((uint8_t *)buf)[1200] ^= 0xff;
	}
	return 0;
}

static efi_status
fake_write(efi_block_io *self, uint32_t media_id, uint64_t lba, uint64_t size, void *buf)
{
	(void)self;
	(void)media_id;
	write_calls++;
	if (lba != 0 || size != 4096) {
		return 1;
	}
	memcpy(disk, buf, size);
	return 0;
}

static efi_status
fake_flush(efi_block_io *self)
{
	(void)self;
	flush_calls++;
	return 0;
}

static efi_status
fake_locate(int search_type, const efi_guid *proto, void *key, uint64_t *count, efi_handle **buf)
{
	efi_handle *h;
	(void)search_type;
	(void)key;
	if (memcmp(proto, &k_part_guid, sizeof(k_part_guid)) != 0) {
		return 1;
	}
	h = calloc(part_count ? part_count : 1, sizeof(*h));
	for (unsigned i = 0; i < part_count; i++) {
		h[i] = &parts[i];
	}
	*count = part_count;
	*buf = h;
	return 0;
}

static efi_status
fake_handle_proto(efi_handle handle, const efi_guid *proto, void **iface)
{
	struct fake_part *p = (struct fake_part *)handle;
	if (memcmp(proto, &k_part_guid, sizeof(k_part_guid)) == 0) {
		*iface = &p->info;
		return 0;
	}
	if (memcmp(proto, &k_blk_guid, sizeof(k_blk_guid)) == 0) {
		*iface = &p->bio;
		return 0;
	}
	return 1;
}

static efi_status
fake_free_pool(void *buf)
{
	free(buf);
	return 0;
}

static void
reset_disk(const char *cmd)
{
	for (size_t i = 0; i < sizeof(disk); i++) {
		disk[i] = (uint8_t)(0x5au ^ (i & 0xffu));
	}
	memset(disk, 0, 864);
	if (cmd != NULL) {
		memcpy(disk, cmd, strlen(cmd));
		memcpy(disk + 64, "recovery\n--prompt_and_wipe_data\n", 32);
		memcpy(disk + 832, "1/2", 3);
	}
	read_calls = write_calls = flush_calls = corrupt_readback = 0;
	reset_log();
}

static void
setup_one_part(const char *name, uint32_t bs, uint64_t last_block)
{
	memset(parts, 0, sizeof(parts));
	part_count = 1;
	parts[0].info.type = 2;
	set_name(&parts[0].info, name);
	parts[0].media.present = 1;
	parts[0].media.read_only = 0;
	parts[0].media.block_size = bs;
	parts[0].media.last_block = last_block;
	parts[0].bio.media = &parts[0].media;
	parts[0].bio.read_blocks = fake_read;
	parts[0].bio.write_blocks = fake_write;
	parts[0].bio.flush_blocks = fake_flush;
}

int
main(void)
{
	uint8_t orig[8192];

	mock_bs.locate_handle_buffer = fake_locate;
	mock_bs.handle_protocol = fake_handle_proto;
	mock_bs.free_pool = fake_free_pool;

	/* 1. boot-recovery on 4 KiB block size: clears 0..863, preserves 864..4095. */
	setup_one_part("misc", 4096, 1023);
	reset_disk("boot-recovery");
	memcpy(orig, disk, sizeof(disk));
	assert(misc_clear_bcb() == MISC_BCB_CLEARED);
	assert(read_calls == 2 && write_calls == 1 && flush_calls == 1);
	for (size_t i = 0; i < 864; i++) {
		assert(disk[i] == 0);
	}
	assert(memcmp(disk + 864, orig + 864, 4096 - 864) == 0);
	assert(memcmp(disk + 4096, orig + 4096, 4096) == 0);
	assert(strstr(last_log, "misc_bcb: v1 cleared boot-recovery (864 B, readback ok)") != NULL);

	/* 2. Idempotent second call: 0 writes. */
	read_calls = write_calls = flush_calls = 0;
	reset_log();
	assert(misc_clear_bcb() == MISC_BCB_NOOP);
	assert(read_calls == 1 && write_calls == 0 && flush_calls == 0);
	assert(strstr(last_log, "misc_bcb: v1 no boot-recovery (0 writes)") != NULL);

	/* 3. boot-recovery\n on exact 4096 B with 512 B blocks. */
	setup_one_part("misc", 512, 7);
	reset_disk("boot-recovery\n");
	memcpy(orig, disk, sizeof(disk));
	assert(misc_clear_bcb() == MISC_BCB_CLEARED);
	assert(read_calls == 2 && write_calls == 1 && flush_calls == 1);
	for (size_t i = 0; i < 864; i++) {
		assert(disk[i] == 0);
	}
	assert(memcmp(disk + 864, orig + 864, 4096 - 864) == 0);

	/* 4. Non-recovery commands: 0 writes. */
	setup_one_part("misc", 4096, 1023);
	reset_disk("boot-fastboot");
	assert(misc_clear_bcb() == MISC_BCB_NOOP);
	assert(write_calls == 0 && flush_calls == 0);

	reset_disk("boot-recovery-custom");
	assert(misc_clear_bcb() == MISC_BCB_NOOP);
	assert(write_calls == 0 && flush_calls == 0);

	reset_disk("bootonce-bootloader");
	assert(misc_clear_bcb() == MISC_BCB_NOOP);
	assert(write_calls == 0 && flush_calls == 0);

	/* 5. Readback mismatch fails loudly. */
	setup_one_part("misc", 4096, 1023);
	reset_disk("boot-recovery");
	corrupt_readback = 1;
	assert(misc_clear_bcb() == MISC_BCB_ERR_VERIFY);
	assert(strstr(last_log, "ERROR readback mismatch") != NULL);

	/* 6. Undersized (< 4096 B): 0 writes. */
	setup_one_part("misc", 512, 6);
	reset_disk("boot-recovery");
	assert(misc_clear_bcb() == MISC_BCB_ERR_PARAM);
	assert(write_calls == 0 && flush_calls == 0);

	/* 7. Unsupported block size: 0 writes. */
	setup_one_part("misc", 1024, 100);
	reset_disk("boot-recovery");
	assert(misc_clear_bcb() == MISC_BCB_ERR_PARAM);
	assert(write_calls == 0 && flush_calls == 0);

	/* 8. Missing flush_blocks: 0 writes. */
	setup_one_part("misc", 4096, 1023);
	parts[0].bio.flush_blocks = NULL;
	reset_disk("boot-recovery");
	assert(misc_clear_bcb() == MISC_BCB_ERR_PARAM);
	assert(write_calls == 0 && flush_calls == 0);

	/* 9. Prefix-only partition name ("misc2"): 0 writes. */
	setup_one_part("misc2", 4096, 1023);
	reset_disk("boot-recovery");
	assert(misc_clear_bcb() == MISC_BCB_ERR_PART);
	assert(write_calls == 0 && flush_calls == 0);

	/* 10. Duplicate "misc" partitions: abort with 0 writes. */
	setup_one_part("misc", 4096, 1023);
	parts[1] = parts[0];
	part_count = 2;
	reset_disk("boot-recovery");
	assert(misc_clear_bcb() == MISC_BCB_ERR_PART);
	assert(write_calls == 0 && flush_calls == 0);
	assert(strstr(last_log, "multiple misc partitions") != NULL);

	printf("misc_bcb_test: ALL 10 TESTS PASSED\n");
	return 0;
}
