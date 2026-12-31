/*
 * Host unit tests for Garnet's upgraded /dev/hakios_fp FairPlay pager core
 * (drivers/board/hakios_fairplay_core.h — ABI v1, squaring-fold + 3-block AES-128-ECB).
 *
 * Build & run:
 *   cc -O2 -Wall -Wextra -Werror -fsanitize=address,undefined \
 *       -I drivers/board workbench/fairplay_pager_test.c -o /tmp/fp_test && /tmp/fp_test
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hakios_fairplay_core.h"

static void
encrypt_cbc_128(const uint8_t key[16], const uint8_t iv[16],
    const uint8_t *pt, uint8_t *ct, size_t len)
{
	uint8_t rk[HAKIOS_FP_AES128_RK_BYTES];
	uint8_t chain[16], blk[16];
	hakios_fp_aes128_expand_key(key, rk);
	memcpy(chain, iv, 16);
	for (size_t off = 0; off < len; off += 16) {
		for (int i = 0; i < 16; i++) {
			blk[i] = (uint8_t)(pt[off + (size_t)i] ^ chain[i]);
		}
		hakios_fp_aes128_encrypt_block_rk(rk, blk, ct + off);
		memcpy(chain, ct + off, 16);
	}
	hakios_fp_secure_zero(rk, sizeof(rk));
}

static void
test_uapi_layout(void)
{
	assert(sizeof(struct hakios_fp_reg_req) == 96u);
	assert(sizeof(struct hakios_fp_unreg_req) == 32u);
	assert(sizeof(struct hakios_fp_stats) == 80u);
	assert(sizeof(HakiosFpPageRecord) == 32u);
	assert(sizeof(HakiosFpPageSnapshot) == 224u);
}

static void
test_aes_nist_vector(void)
{
	/* FIPS-197 Appendix B test vector */
	const uint8_t key[16] = {
		0x2b, 0x7e, 0x15, 0x16, 0x28, 0xae, 0xd2, 0xa6,
		0xab, 0xf7, 0x15, 0x88, 0x09, 0xcf, 0x4f, 0x3c
	};
	const uint8_t pt[16] = {
		0x32, 0x43, 0xf6, 0xa8, 0x88, 0x5a, 0x30, 0x8d,
		0x31, 0x31, 0x98, 0xa2, 0xe0, 0x37, 0x07, 0x34
	};
	const uint8_t expected[16] = {
		0x39, 0x25, 0x84, 0x1d, 0x02, 0xdc, 0x09, 0xfb,
		0xdc, 0x11, 0x85, 0x97, 0x19, 0x6a, 0x0b, 0x32
	};
	uint8_t rk[HAKIOS_FP_AES128_RK_BYTES], ct[16], dec[16];
	hakios_fp_aes128_expand_key(key, rk);
	hakios_fp_aes128_encrypt_block_rk(rk, pt, ct);
	assert(memcmp(ct, expected, 16) == 0);
	hakios_fp_aes128_decrypt_block_rk(rk, ct, dec);
	assert(memcmp(dec, pt, 16) == 0);
}

static void
test_registry_and_page_decrypt(void)
{
	HakiosFpRegistry reg;
	assert(hakios_fp_registry_init(&reg, NULL, NULL) == HAKIOS_FP_OK);

	uint8_t work16[16];
	for (int i = 0; i < 16; i++) {
		work16[i] = (uint8_t)(0x10 + i);
	}

	HakiosFpPageRecord recs[2];
	for (int p = 0; p < 2; p++) {
		for (int i = 0; i < 16; i++) {
			recs[p].wrapped16[i] = (uint8_t)(0x40 + p * 16 + i);
			recs[p].page_iv[i]   = (uint8_t)(0x80 + p * 16 + i);
		}
	}

	struct hakios_fp_reg_req req;
	memset(&req, 0, sizeof(req));
	req.magic = HAKIOS_FP_ABI_MAGIC;
	req.version = HAKIOS_FP_ABI_VERSION;
	req.flags = HAKIOS_FP_FLAG_REPLACE;
	req.dev = 0x01000005u;
	req.ino = 424242ULL;
	req.file_size = 65536ULL;
	req.slice_offset = 0ULL;
	req.cpu_type = HAKIOS_FP_CPU_TYPE_ARM64;
	req.cpu_subtype = 0x80000002u;
	req.cryptoff = 16384u;
	req.cryptsize = 8192u;
	req.page_count = 2u;
	memcpy(req.work16, work16, 16u);
	req.records_user_addr = (uint64_t)(uintptr_t)recs;
	req.records_bytes = sizeof(recs);

	uint64_t handle = 0;
	assert(hakios_fp_registry_register_req(&reg, &req, recs, &handle) == HAKIOS_FP_OK);
	assert(handle != 0);

	/* Idempotent re-register must keep the exact same handle */
	uint64_t handle2 = 0;
	assert(hakios_fp_registry_register_req(&reg, &req, recs, &handle2) == HAKIOS_FP_OK);
	assert(handle2 == handle);

	/* Lookup by dev/ino/size/cpu must return the same handle */
	uint64_t looked = hakios_fp_registry_lookup_handle(
	    &reg, (int32_t)req.dev, 0, req.ino, req.file_size,
	    req.cpu_type, req.cpu_subtype);
	assert(looked == handle);

	/* Encrypt page 1 (file offset = 16384 + 4096 = 20480) with derived FairPlay page key */
	uint8_t pt[HAKIOS_FP_PAGE_SIZE], ct[HAKIOS_FP_PAGE_SIZE], out[HAKIOS_FP_PAGE_SIZE];
	for (size_t i = 0; i < sizeof(pt); i++) {
		pt[i] = (uint8_t)((i * 37u + 11u) & 0xffu);
	}
	uint8_t page_key[16];
	assert(hakios_fp_derive_page_key(recs[1].wrapped16, 20480ULL, work16, page_key) == HAKIOS_FP_OK);
	encrypt_cbc_128(page_key, recs[1].page_iv, pt, ct, sizeof(pt));

	/* 2-phase snapshot + lock-free decrypt (disjoint and in-place) */
	assert(hakios_fp_pager_decrypt_handle(&reg, handle, ct, out, 20480ULL) == 0);
	assert(memcmp(out, pt, sizeof(pt)) == 0);

	memcpy(out, ct, sizeof(ct));
	assert(hakios_fp_pager_decrypt_handle(&reg, handle, out, out, 20480ULL) == 0);
	assert(memcmp(out, pt, sizeof(pt)) == 0);

	/* Unencrypted header page (< cryptoff) passes through verbatim */
	assert(hakios_fp_pager_decrypt_handle(&reg, handle, pt, out, 4096ULL) == 0);
	assert(memcmp(out, pt, sizeof(pt)) == 0);

	/* Out-of-bounds offset fails closed */
	assert(hakios_fp_pager_decrypt_handle(&reg, handle, ct, out, 32768ULL) != 0);

	/* Unregister invalidates handle cleanly */
	struct hakios_fp_unreg_req ureq;
	memset(&ureq, 0, sizeof(ureq));
	ureq.magic = HAKIOS_FP_ABI_MAGIC;
	ureq.version = HAKIOS_FP_ABI_VERSION;
	ureq.dev = req.dev;
	ureq.ino = req.ino;
	ureq.cpu_type = 0u;
	uint32_t removed = 0;
	assert(hakios_fp_registry_unregister_req(&reg, &ureq, &removed) == HAKIOS_FP_OK);
	assert(removed == 1u);
	assert(hakios_fp_pager_decrypt_handle(&reg, handle, ct, out, 20480ULL) != 0);

	hakios_fp_registry_destroy(&reg);
}

int
main(void)
{
	test_uapi_layout();
	test_aes_nist_vector();
	test_registry_and_page_decrypt();
	printf("fairplay_pager_test: ALL PASS (ABI v1, AES-128, squaring-fold 3-block ECB, 2-phase registry)\n");
	return 0;
}
