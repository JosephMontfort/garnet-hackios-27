/*
 * Host unit test for components/apple-id/zero-mac/self2fa_core.h:
 *   - Official RFC 3174 SHA-1 test vectors
 *   - 76-byte (otp16 || mid60) self-2FA code calculation, determinism, range, and TTL math
 *   - Loopback HTTP endpoint routing & JSON response formatting
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../components/apple-id/zero-mac/self2fa_core.h"

static void
hex_of(const uint8_t *buf, size_t len, char *out)
{
	static const char hexd[] = "0123456789abcdef";
	for (size_t i = 0; i < len; i++) {
		out[i * 2] = hexd[(buf[i] >> 4) & 0xfu];
		out[i * 2 + 1] = hexd[buf[i] & 0xfu];
	}
	out[len * 2] = '\0';
}

static void
test_rfc3174_sha1_vectors(void)
{
	uint8_t digest[20];
	char hex[41];

	/* Vector 1: "" */
	hakios_sha1((const uint8_t *)"", 0, digest);
	hex_of(digest, 20, hex);
	assert(strcmp(hex, "da39a3ee5e6b4b0d3255bfef95601890afd80709") == 0);

	/* Vector 2: "abc" (RFC 3174 Test 1) */
	hakios_sha1((const uint8_t *)"abc", 3, digest);
	hex_of(digest, 20, hex);
	assert(strcmp(hex, "a9993e364706816aba3e25717850c26c9cd0d89d") == 0);

	/* Vector 3: 56 bytes (RFC 3174 Test 2, 2-block boundary) */
	const char *v3 = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
	hakios_sha1((const uint8_t *)v3, strlen(v3), digest);
	hex_of(digest, 20, hex);
	assert(strcmp(hex, "84983e441c3bd26ebaae4aa1f95129e5e54670f1") == 0);
}

static void
test_self2fa_code_and_ttl(void)
{
	uint8_t otp16[16];
	uint8_t mid60[60];
	for (int i = 0; i < 16; i++) {
		otp16[i] = (uint8_t)(0x10 + i);
	}
	for (int i = 0; i < 60; i++) {
		mid60[i] = (uint8_t)(0x40 + i);
	}

	/* Verify exact v = ((h0 << 32) | h1) % 1000000 calculation against raw SHA-1. */
	uint8_t msg[76];
	memcpy(msg, otp16, 16);
	memcpy(msg + 16, mid60, 60);
	uint8_t raw[20];
	hakios_sha1(msg, sizeof(msg), raw);
	uint32_t h0 = ((uint32_t)raw[0] << 24) | ((uint32_t)raw[1] << 16) |
	    ((uint32_t)raw[2] << 8) | (uint32_t)raw[3];
	uint32_t h1 = ((uint32_t)raw[4] << 24) | ((uint32_t)raw[5] << 16) |
	    ((uint32_t)raw[6] << 8) | (uint32_t)raw[7];
	uint32_t expected_code = (uint32_t)((((uint64_t)h0 << 32) | (uint64_t)h1) % 1000000ULL);

	struct hakios_self2fa_result r0, r1;
	hakios_self2fa_compute(otp16, mid60, 1798600020ULL, &r0); /* 1798600020 % 30 == 0 */
	assert(r0.code == expected_code);
	assert(r0.code < 1000000u);
	assert(r0.counter == (uint32_t)(1798600020ULL / 30ULL));
	assert(r0.ttl == 30u);

	hakios_self2fa_compute(otp16, mid60, 1798600049ULL, &r1); /* 1798600049 % 30 == 29 */
	assert(r1.code == expected_code);
	assert(r1.counter == r0.counter);
	assert(r1.ttl == 1u);

	char json[160];
	int n = hakios_self2fa_format_json(&r0, json, sizeof(json));
	assert(n > 0);
	assert(strstr(json, "\"adi_platform\":\"iphone\"") != NULL);
	assert(strstr(json, "\"ttl\":30") != NULL);
}

static void
test_http_route_parser(void)
{
	assert(hakios_anisette_parse_route("GET /login_code HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n") ==
	    HAKIOS_ROUTE_LOGIN_CODE);
	assert(hakios_anisette_parse_route("GET /login_code?t=1 HTTP/1.1\r\n") ==
	    HAKIOS_ROUTE_LOGIN_CODE);
	assert(hakios_anisette_parse_route("POST /v1/fairplay/auto_enroll HTTP/1.1\r\n") ==
	    HAKIOS_ROUTE_AUTO_ENROLL);
	assert(hakios_anisette_parse_route("GET /health HTTP/1.1\r\n") ==
	    HAKIOS_ROUTE_HEALTH);
	assert(hakios_anisette_parse_route("DELETE /login_code HTTP/1.1\r\n") ==
	    HAKIOS_ROUTE_UNKNOWN);
	assert(hakios_anisette_parse_route("GET /etc/passwd HTTP/1.1\r\n") ==
	    HAKIOS_ROUTE_UNKNOWN);
}

int
main(void)
{
	test_rfc3174_sha1_vectors();
	test_self2fa_code_and_ttl();
	test_http_route_parser();
	printf("self2fa_test: PASS\n");
	return 0;
}
