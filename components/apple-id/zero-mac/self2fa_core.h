/*
 * Pure-C RFC 3174 SHA-1 and on-device Apple ID self-2FA code generator.
 *
 * Formula (matches native iOS soft-ADI self-2FA):
 *   input (76 bytes) = otp16[0..15] || mid60[0..59]
 *   digest[20]       = SHA-1(input)  (RFC 3174, 2 x 64-byte blocks, BE64 bitlen = 608)
 *   v                = ((uint64_t)h[0] << 32) | (uint64_t)h[1]
 *   code             = (uint32_t)(v % 1000000ULL)  // 0..999999
 *   counter          = (uint32_t)(unix_sec / 30ULL)
 *   ttl              = (uint32_t)(30ULL - (unix_sec % 30ULL))
 *
 * Shared between components/apple-id/zero-mac/hakios_anisetted.mm (device)
 * and workbench/self2fa_test.c (host unit test).
 */
#ifndef HAKIOS_SELF2FA_CORE_H
#define HAKIOS_SELF2FA_CORE_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#define HAKIOS_SELF2FA_OTP_LEN 16u
#define HAKIOS_SELF2FA_MID_LEN 60u
#define HAKIOS_SELF2FA_INPUT_LEN (HAKIOS_SELF2FA_OTP_LEN + HAKIOS_SELF2FA_MID_LEN)

struct hakios_self2fa_result {
	uint32_t code;     /* 0 .. 999999 */
	uint32_t counter;  /* floor(unix_sec / 30) */
	uint32_t ttl;      /* 1 .. 30 seconds remaining */
};

static inline uint32_t
hakios_sha1_rotl32(uint32_t x, unsigned n)
{
	return (x << n) | (x >> (32u - n));
}

static inline void
hakios_sha1_compress(uint32_t h[5], const uint8_t block[64])
{
	uint32_t w[80];
	for (int i = 0; i < 16; i++) {
		int o = i * 4;
		w[i] = ((uint32_t)block[o] << 24) | ((uint32_t)block[o + 1] << 16) |
		    ((uint32_t)block[o + 2] << 8) | (uint32_t)block[o + 3];
	}
	for (int i = 16; i < 80; i++) {
		w[i] = hakios_sha1_rotl32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
	}

	uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
	for (int i = 0; i < 80; i++) {
		uint32_t f, k;
		if (i < 20) {
			f = (b & c) | ((~b) & d);
			k = 0x5a827999u;
		} else if (i < 40) {
			f = b ^ c ^ d;
			k = 0x6ed9eba1u;
		} else if (i < 60) {
			f = (b & c) | (b & d) | (c & d);
			k = 0x8f1bbcdcu;
		} else {
			f = b ^ c ^ d;
			k = 0xca62c1d6u;
		}
		uint32_t tmp = hakios_sha1_rotl32(a, 5) + f + e + k + w[i];
		e = d;
		d = c;
		c = hakios_sha1_rotl32(b, 30);
		b = a;
		a = tmp;
	}
	h[0] += a;
	h[1] += b;
	h[2] += c;
	h[3] += d;
	h[4] += e;
}

static inline void
hakios_sha1_words(const uint8_t *data, size_t len, uint32_t h_out[5])
{
	uint32_t h[5] = { 0x67452301u, 0xefcdab89u, 0x98badcfeu, 0x10325476u, 0xc3d2e1f0u };
	uint8_t tail[128];
	size_t full = len & ~63u;
	size_t rem = len - full;
	uint64_t bitlen = (uint64_t)len * 8ULL;

	for (size_t off = 0; off < full; off += 64) {
		hakios_sha1_compress(h, data + off);
	}
	memset(tail, 0, sizeof(tail));
	if (rem > 0) {
		memcpy(tail, data + full, rem);
	}
	tail[rem] = 0x80u;
	size_t total = (rem < 56) ? 64 : 128;
	for (int i = 0; i < 8; i++) {
		tail[total - 1 - (size_t)i] = (uint8_t)(bitlen >> (i * 8));
	}
	hakios_sha1_compress(h, tail);
	if (total == 128) {
		hakios_sha1_compress(h, tail + 64);
	}
	memcpy(h_out, h, sizeof(h));
}

static inline void
hakios_sha1(const uint8_t *data, size_t len, uint8_t digest_out[20])
{
	uint32_t h[5];
	hakios_sha1_words(data, len, h);
	for (int i = 0; i < 5; i++) {
		digest_out[i * 4 + 0] = (uint8_t)((h[i] >> 24) & 0xffu);
		digest_out[i * 4 + 1] = (uint8_t)((h[i] >> 16) & 0xffu);
		digest_out[i * 4 + 2] = (uint8_t)((h[i] >> 8) & 0xffu);
		digest_out[i * 4 + 3] = (uint8_t)(h[i] & 0xffu);
	}
}

static inline void
hakios_self2fa_compute(const uint8_t otp16[HAKIOS_SELF2FA_OTP_LEN],
    const uint8_t mid60[HAKIOS_SELF2FA_MID_LEN], uint64_t unix_sec,
    struct hakios_self2fa_result *out)
{
	uint8_t msg[HAKIOS_SELF2FA_INPUT_LEN];
	uint32_t h[5];
	uint64_t v;

	memcpy(msg, otp16, HAKIOS_SELF2FA_OTP_LEN);
	memcpy(msg + HAKIOS_SELF2FA_OTP_LEN, mid60, HAKIOS_SELF2FA_MID_LEN);
	hakios_sha1_words(msg, sizeof(msg), h);
	v = ((uint64_t)h[0] << 32) | (uint64_t)h[1];

	out->code = (uint32_t)(v % 1000000ULL);
	out->counter = (uint32_t)(unix_sec / 30ULL);
	out->ttl = (uint32_t)(30ULL - (unix_sec % 30ULL));
}

/* Format JSON payload for GET 127.0.0.1:6969/login_code. */
static inline int
hakios_self2fa_format_json(const struct hakios_self2fa_result *res, char *buf, size_t cap)
{
	if (res == NULL || buf == NULL || cap == 0) {
		return -1;
	}
	int n = snprintf(buf, cap,
	    "{\"code\":%u,\"counter\":%u,\"ttl\":%u,\"adi_platform\":\"iphone\"}",
	    res->code, res->counter, res->ttl);
	return (n > 0 && (size_t)n < cap) ? n : -1;
}

enum hakios_anisette_route {
	HAKIOS_ROUTE_UNKNOWN = 0,
	HAKIOS_ROUTE_LOGIN_CODE,
	HAKIOS_ROUTE_AUTO_ENROLL,
	HAKIOS_ROUTE_HEALTH,
};

/* Parse HTTP/1.x request line for loopback hakios-anisetted routes. */
static inline enum hakios_anisette_route
hakios_anisette_parse_route(const char *http_req)
{
	if (http_req == NULL) {
		return HAKIOS_ROUTE_UNKNOWN;
	}
	if (strncmp(http_req, "GET /login_code ", 16) == 0 ||
	    strncmp(http_req, "GET /login_code?", 16) == 0) {
		return HAKIOS_ROUTE_LOGIN_CODE;
	}
	if (strncmp(http_req, "POST /v1/fairplay/auto_enroll ", 30) == 0) {
		return HAKIOS_ROUTE_AUTO_ENROLL;
	}
	if (strncmp(http_req, "GET /health ", 12) == 0) {
		return HAKIOS_ROUTE_HEALTH;
	}
	return HAKIOS_ROUTE_UNKNOWN;
}

#endif /* HAKIOS_SELF2FA_CORE_H */
