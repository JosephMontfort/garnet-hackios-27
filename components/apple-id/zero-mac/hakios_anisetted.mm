// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 GIT-LINCC & contributors
// Upstream: https://github.com/GIT-LINCC/nx789j-hakios-ios26
// Notice: Keep this header and license intact; if porting or re-implementing
// this module's design, please credit the upstream repository in your README.

/*
 * redwood_anisetted.mm -- NX789J native on-device loopback Anisette HTTP daemon.
 *
 * Uses clean-room MIT apple-auth (C++20 ADI provisioning/OTP) + MbedTLS crypto,
 * zero proprietary Apple binaries, zero CPU emulation, zero external PC/server.
 *
 * Design & Safety Guarantees:
 *   - Binds STRICTLY to 127.0.0.1:<port> (default 6969, INADDR_LOOPBACK only).
 *   - ZERO boot-time network I/O: provisions lazily on the first GET / request,
 *     persists encrypted ADI state under /private/var/hakios_sapd/adi/ (0600,
 *     atomic tmp+fsync+rename), and serves all subsequent OTPs offline (<0.2 ms).
 *   - Resilient multi-IPv4 TLS client (reads active SCDynamicStore IPv4 DNS +
 *     router first, supplements with getaddrinfo/public DNS, non-blocking 3s
 *     per-IP connect skips blackholed carrier edge IPs automatically, verifies
 *     certificates via iOS Security.framework built-in Apple Root CA trust).
 *   - Provisions with Mac OS X 26.6 identity (required by Apple Nov 2026 GSA
 *     edge/ADI policy), intentionally OMITS raw X-MMe-Client-Info / X-Mme-Device-Id
 *     from GET / JSON so generic iOS callers (AppStore/appstored/setup.icloud.com)
 *     preserve their authentic native iPhone OS 26.6.2 headers, and exposes
 *     dedicated internal metadata keys (X-Redwood-GSA-Client-Info /
 *     X-Redwood-GSA-Device-Id) consumed exclusively by akd for
 *     https://gsa.apple.com/grandslam/... requests (prevents GsService2 ec=-22410/-80044).
 */
#import <Foundation/Foundation.h>
#include <Security/Security.h>
#include <objc/message.h>
#include <apple_auth/core.hpp>
#include <apple_auth/store_core.hpp>
#include "redwood_fp_enroll.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "redwood_anisette_util.h"
#ifdef __APPLE__
#include <sys/event.h>
#endif

extern char **environ;

#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#define RW_ANI_DEFAULT_PORT      6969u
#define RW_ANI_DEFAULT_STATE_DIR "/private/var/hakios_sapd/adi"
#define RW_ANI_PLATFORM_PATH     "/private/var/hakios_sapd/adi_platform.txt"
#define RW_ANI_PROFILE_NAME      "adi.pb"
#define RW_ANI_STORE_PROF_NAME   "adi.pb"
#define RW_ANI_PROV_USER_AGENT   "akd/1.0 CFNetwork/811.5.4 Darwin/16.7.0"
#define RW_ANI_PROV_APP_NAME     "Setup"
#define RW_ANI_STORE_USER_AGENT  "Configurator/2.21 (Macintosh; OS X 27.0.1; 26A434) AppleWebKit/0625.2.5.11.6"
#define RW_ANI_STORE_FINISH_URL  "https://auth.itunes.apple.com/auth/v1/otp/1.5/finish"
#define RW_ANI_DEFAULT_RINFO     "17106176"

/* BEGIN RW_V55_ANISETTE_HTTP_LOGIC */
#define RW_ANI_PROV_CLIENT_INFO_MAC "<MacBookPro13,3> <Mac OS X;26.6;25F84> <com.apple.AuthKit/1 (com.apple.akd/1.0)>"
#define RW_ANI_PROV_CLIENT_INFO_IOS "<iPhone18,2> <iPhone OS;27.3.1;24C101> <com.apple.AuthKit/1 (com.apple.akd/1.0)>"
#define RW_ANI_PROV_CLIENT_INFO     RW_ANI_PROV_CLIENT_INFO_MAC
#define RW_ANI_MAX_HDR_BYTES        4096u
#define RW_ANI_MAX_BODY_BYTES       32768u
#define RW_ANI_MAX_PROV_SESSIONS    16u
#define RW_ANI_PROV_SESSION_TTL_SEC 120LL
#define RW_ANI_MAX_MD_CACHE         16u
#define RW_ANI_PLATFORM_MAX_BYTES   64LL

typedef enum {
	RW_ANI_PLAT_MAC    = 1,
	RW_ANI_PLAT_IPHONE = 3,
} rw_ani_platform_t;

static inline int
rw_ani_ascii_tolower(int c)
{
	return (c >= 'A' && c <= 'Z') ? (c + ('a' - 'A')) : c;
}

static inline bool
rw_ani_eq_ci(const char *s, size_t slen, const char *lit)
{
	size_t llen = strlen(lit);
	if (slen != llen) return false;
	for (size_t i = 0u; i < llen; i++) {
		if (rw_ani_ascii_tolower((unsigned char)s[i]) != rw_ani_ascii_tolower((unsigned char)lit[i])) {
			return false;
		}
	}
	return true;
}

/*
 * Parse /private/var/hakios_sapd/adi_platform.txt or ?platform= query:
 *   - Default: RW_ANI_PLAT_IPHONE (native iOS ADI platform 3 from apple-auth v0.1.6).
 *   - Explicit "mac" / "macos" -> RW_ANI_PLAT_MAC (platform 1).
 *   - Explicit "iphone" / "ios" -> RW_ANI_PLAT_IPHONE (platform 3).
 *   - Existing persisted Mac adi.pb files auto-detect via profile->platform() without forced relogin.
 */
static inline rw_ani_platform_t
rw_ani_parse_platform_flag(const char *raw, size_t len)
{
	if (raw == NULL || len == 0u) {
		return RW_ANI_PLAT_IPHONE;
	}
	size_t s = 0u;
	while (s < len && (raw[s] == ' ' || raw[s] == '\t' || raw[s] == '\r' || raw[s] == '\n')) {
		s++;
	}
	if (s >= len || raw[s] == '#') {
		return RW_ANI_PLAT_IPHONE;
	}
	size_t e = s;
	while (e < len && raw[e] != '\r' && raw[e] != '\n' && raw[e] != ' ' && raw[e] != '\t') {
		e++;
	}
	size_t tlen = e - s;
	if (rw_ani_eq_ci(raw + s, tlen, "mac") || rw_ani_eq_ci(raw + s, tlen, "macos")) {
		return RW_ANI_PLAT_MAC;
	}
	if (rw_ani_eq_ci(raw + s, tlen, "iphone") || rw_ani_eq_ci(raw + s, tlen, "ios")) {
		return RW_ANI_PLAT_IPHONE;
	}
	return RW_ANI_PLAT_IPHONE;
}

static inline const char *
rw_ani_client_info_for_platform(rw_ani_platform_t plat)
{
	return (plat == RW_ANI_PLAT_IPHONE) ? RW_ANI_PROV_CLIENT_INFO_IOS : RW_ANI_PROV_CLIENT_INFO_MAC;
}

static inline const char *
rw_ani_platform_name(rw_ani_platform_t plat)
{
	return (plat == RW_ANI_PLAT_IPHONE) ? "iphone" : "mac";
}

static inline bool
rw_ani_serial_is_valid(const char *s, size_t len)
{
	if (s == NULL || len < 8u || len > 32u) {
		return false;
	}
	for (size_t i = 0u; i < len; i++) {
		unsigned char c = (unsigned char)s[i];
		bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
		          (c >= '0' && c <= '9') || c == '-';
		if (!ok) return false;
	}
	return true;
}

static inline bool
rw_ani_find_hdr_end(const char *buf, size_t len, size_t *hdr_end_out)
{
	if (hdr_end_out != NULL) *hdr_end_out = 0u;
	if (buf == NULL || len < 4u) return false;
	for (size_t i = 0u; i + 3u < len; i++) {
		if (buf[i] == '\r' && buf[i + 1u] == '\n' &&
		    buf[i + 2u] == '\r' && buf[i + 3u] == '\n') {
			if (hdr_end_out != NULL) *hdr_end_out = i + 4u;
			return true;
		}
	}
	return false;
}

static inline bool
rw_ani_prefix_ci(const char *s, size_t slen, const char *prefix, size_t plen)
{
	if (slen < plen) return false;
	for (size_t i = 0u; i < plen; i++) {
		if (rw_ani_ascii_tolower((unsigned char)s[i]) != rw_ani_ascii_tolower((unsigned char)prefix[i])) {
			return false;
		}
	}
	return true;
}

static inline bool
rw_ani_parse_content_length(const char *hdrs, size_t hdr_len, size_t *cl_out, int *err_status_out)
{
	if (cl_out != NULL) *cl_out = 0u;
	if (err_status_out != NULL) *err_status_out = 400;
	if (hdrs == NULL || hdr_len < 4u) return false;

	bool seen_cl = false;
	size_t cl_val = 0u;
	size_t pos = 0u;
	/* Skip request line */
	while (pos + 1u < hdr_len && !(hdrs[pos] == '\r' && hdrs[pos + 1u] == '\n')) {
		pos++;
	}
	if (pos + 1u >= hdr_len) return false;
	pos += 2u;

	while (pos < hdr_len) {
		size_t line_start = pos;
		while (pos + 1u < hdr_len && !(hdrs[pos] == '\r' && hdrs[pos + 1u] == '\n')) {
			pos++;
		}
		size_t line_len = pos - line_start;
		if (pos + 1u < hdr_len) pos += 2u;
		else break;
		if (line_len == 0u) break;

		const char *line = hdrs + line_start;
		if (rw_ani_prefix_ci(line, line_len, "transfer-encoding:", 18u)) {
			if (err_status_out != NULL) *err_status_out = 400;
			return false;
		}
		if (rw_ani_prefix_ci(line, line_len, "content-length:", 15u)) {
			size_t vpos = 15u;
			while (vpos < line_len && (line[vpos] == ' ' || line[vpos] == '\t')) vpos++;
			size_t vend = line_len;
			while (vend > vpos && (line[vend - 1u] == ' ' || line[vend - 1u] == '\t')) vend--;
			if (vend == vpos) {
				if (err_status_out != NULL) *err_status_out = 400;
				return false;
			}
			uint64_t val = 0ULL;
			for (size_t i = vpos; i < vend; i++) {
				if (line[i] < '0' || line[i] > '9') {
					if (err_status_out != NULL) *err_status_out = 400;
					return false;
				}
				uint64_t d = (uint64_t)(line[i] - '0');
				if (val > (UINT64_MAX - d) / 10ULL) {
					if (err_status_out != NULL) *err_status_out = 413;
					return false;
				}
				val = val * 10ULL + d;
			}
			if (val > (uint64_t)RW_ANI_MAX_BODY_BYTES) {
				if (err_status_out != NULL) *err_status_out = 413;
				return false;
			}
			if (seen_cl && cl_val != (size_t)val) {
				if (err_status_out != NULL) *err_status_out = 400;
				return false;
			}
			seen_cl = true;
			cl_val = (size_t)val;
		}
	}
	if (cl_out != NULL) *cl_out = cl_val;
	return true;
}

static inline bool
rw_ani_parse_positive_dsid(const char *s, size_t len, uint64_t *out)
{
	if (out != NULL) *out = 0ULL;
	if (s == NULL || len == 0u || len > 20u) return false;
	uint64_t val = 0ULL;
	for (size_t i = 0u; i < len; i++) {
		if (s[i] < '0' || s[i] > '9') return false;
		uint64_t d = (uint64_t)(s[i] - '0');
		if (val > (UINT64_MAX - d) / 10ULL) return false;
		val = val * 10ULL + d;
	}
	if (val == 0ULL || val == UINT64_MAX || val == (UINT64_MAX - 1ULL)) {
		return false;
	}
	if (out != NULL) *out = val;
	return true;
}

static inline bool
rw_ani_parse_u32_nonzero(const char *s, size_t len, uint32_t *out)
{
	if (out != NULL) *out = 0u;
	if (s == NULL || len == 0u || len > 10u) return false;
	uint64_t val = 0ULL;
	for (size_t i = 0u; i < len; i++) {
		if (s[i] < '0' || s[i] > '9') return false;
		val = val * 10ULL + (uint64_t)(s[i] - '0');
		if (val > 0x7fffffffULL) return false;
	}
	if (val == 0ULL) return false;
	if (out != NULL) *out = (uint32_t)val;
	return true;
}

typedef struct {
	uint32_t session_id;
	uint64_t dsid;
	int64_t created_at;
	bool is_store_amd;
	bool active;
} rw_prov_slot_meta_t;

static inline bool
rw_prov_slot_is_expired(const rw_prov_slot_meta_t *m, int64_t now)
{
	if (m == NULL || !m->active) return false;
	return (now < m->created_at) || ((now - m->created_at) >= RW_ANI_PROV_SESSION_TTL_SEC);
}

static inline size_t
rw_prov_sweep_expired(rw_prov_slot_meta_t *slots, size_t cap, int64_t now)
{
	size_t evicted = 0u;
	if (slots == NULL) return 0u;
	for (size_t i = 0u; i < cap; i++) {
		if (rw_prov_slot_is_expired(&slots[i], now)) {
			slots[i].active = false;
			slots[i].session_id = 0u;
			slots[i].dsid = 0ULL;
			evicted++;
		}
	}
	return evicted;
}

static inline size_t
rw_prov_pick_slot(rw_prov_slot_meta_t *slots, size_t cap, int64_t now)
{
	(void)rw_prov_sweep_expired(slots, cap, now);
	for (size_t i = 0u; i < cap; i++) {
		if (!slots[i].active) return i;
	}
	size_t oldest = 0u;
	for (size_t i = 1u; i < cap; i++) {
		if (slots[i].created_at < slots[oldest].created_at) {
			oldest = i;
		}
	}
	return oldest;
}

static inline int
rw_prov_find_slot(const rw_prov_slot_meta_t *slots, size_t cap,
    uint32_t sid, uint64_t dsid, bool is_store_amd, int64_t now)
{
	if (slots == NULL || sid == 0u) return -1;
	for (size_t i = 0u; i < cap; i++) {
		if (!slots[i].active) continue;
		if (rw_prov_slot_is_expired(&slots[i], now)) continue;
		if (slots[i].session_id == sid &&
		    slots[i].is_store_amd == is_store_amd &&
		    (is_store_amd || slots[i].dsid == dsid)) {
			return (int)i;
		}
	}
	return -1;
}

static inline uint32_t
rw_prov_next_sid(uint32_t *counter)
{
	if (counter == NULL) return 1u;
	uint32_t v = *counter;
	if (v == 0u || v >= 0x7fffffffu) {
		v = 1u;
	}
	*counter = (v >= 0x7fffffffu) ? 1u : (v + 1u);
	return v;
}

static inline __attribute__((unused)) bool
rw_ani_parse_http_status_line(const char *buf, size_t len, long *code_out)
{
	if (code_out != NULL) *code_out = 0L;
	if (buf == NULL || len < 12u) return false;
	if (memcmp(buf, "HTTP/1.", 7u) != 0 || (buf[7] != '0' && buf[7] != '1') || buf[8] != ' ') {
		return false;
	}
	size_t i = 8u;
	while (i < len && buf[i] == ' ') i++;
	if (i + 3u > len) return false;
	long code = 0L;
	for (size_t k = 0u; k < 3u; k++) {
		char c = buf[i + k];
		if (c < '0' || c > '9') return false;
		code = code * 10L + (long)(c - '0');
	}
	if (i + 3u < len && buf[i + 3u] != ' ' && buf[i + 3u] != '\r' && buf[i + 3u] != '\n') {
		return false;
	}
	if (code < 100L || code > 599L) return false;
	if (code_out != NULL) *code_out = code;
	return true;
}

static inline __attribute__((unused)) bool
rw_ani_decode_chunked_bounds(const uint8_t *src, size_t src_len,
    uint8_t *dst, size_t dst_cap, size_t *out_len)
{
	if (out_len != NULL) *out_len = 0u;
	if (src == NULL || (dst == NULL && dst_cap > 0u)) return false;
	size_t pos = 0u;
	size_t out_pos = 0u;
	while (pos < src_len) {
		size_t crlf = pos;
		while (crlf + 1u < src_len && !(src[crlf] == '\r' && src[crlf + 1u] == '\n')) {
			crlf++;
		}
		if (crlf + 1u >= src_len) return false;
		size_t hex_end = pos;
		while (hex_end < crlf && src[hex_end] != ';' && src[hex_end] != ' ' && src[hex_end] != '\t') {
			hex_end++;
		}
		if (hex_end == pos || (hex_end - pos) > 8u) return false;
		uint64_t csz = 0ULL;
		for (size_t i = pos; i < hex_end; i++) {
			uint8_t c = src[i];
			uint64_t nib = 0ULL;
			if (c >= '0' && c <= '9') nib = (uint64_t)(c - '0');
			else if (c >= 'a' && c <= 'f') nib = (uint64_t)(c - 'a' + 10);
			else if (c >= 'A' && c <= 'F') nib = (uint64_t)(c - 'A' + 10);
			else return false;
			if (csz > (UINT64_MAX >> 4)) return false;
			csz = (csz << 4) | nib;
		}
		pos = crlf + 2u;
		if (csz == 0ULL) {
			if (out_len != NULL) *out_len = out_pos;
			return true;
		}
		if (csz > (uint64_t)(src_len - pos) || csz > (uint64_t)(dst_cap - out_pos)) {
			return false;
		}
		if (dst != NULL) {
			memcpy(dst + out_pos, src + pos, (size_t)csz);
		}
		out_pos += (size_t)csz;
		pos += (size_t)csz;
		if (pos + 2u > src_len || src[pos] != '\r' || src[pos + 1u] != '\n') {
			return false;
		}
		pos += 2u;
	}
	return false;
}

static inline __attribute__((unused)) bool
rw_ani_skip_dns_name(const uint8_t *pkt, size_t pkt_len, size_t off, size_t *next_off_out)
{
	if (next_off_out != NULL) *next_off_out = off;
	if (pkt == NULL || off >= pkt_len) return false;
	for (unsigned steps = 0u; steps < 128u && off < pkt_len; steps++) {
		uint8_t tag = pkt[off];
		if (tag == 0u) {
			if (next_off_out != NULL) *next_off_out = off + 1u;
			return true;
		}
		if ((tag & 0xc0u) == 0xc0u) {
			if (off + 2u > pkt_len) return false;
			if (next_off_out != NULL) *next_off_out = off + 2u;
			return true;
		}
		if ((tag & 0xc0u) != 0u) {
			return false;
		}
		size_t adv = 1u + (size_t)tag;
		if (adv > pkt_len - off) return false;
		off += adv;
	}
	return false;
}

typedef struct {
	uint32_t fail_streak;
	int64_t  until_ms;
} rw_ani_backoff_t;

static inline __attribute__((unused)) void
rw_ani_backoff_init(rw_ani_backoff_t *b)
{
	if (b == NULL) return;
	b->fail_streak = 0u;
	b->until_ms = 0LL;
}

static inline __attribute__((unused)) bool
rw_ani_backoff_is_open(const rw_ani_backoff_t *b, int64_t now_ms)
{
	if (b == NULL || b->fail_streak == 0u || b->until_ms <= 0LL) return false;
	return now_ms < b->until_ms;
}

static inline __attribute__((unused)) int64_t
rw_ani_backoff_on_failure(rw_ani_backoff_t *b, int64_t now_ms, int64_t base_ms, int64_t max_ms)
{
	if (b == NULL || base_ms <= 0LL || max_ms < base_ms) return 0LL;
	if (b->fail_streak < 16u) b->fail_streak++;
	int64_t delay = base_ms;
	for (uint32_t i = 1u; i < b->fail_streak; i++) {
		if (delay >= max_ms / 2LL) {
			delay = max_ms;
			break;
		}
		delay *= 2LL;
	}
	if (delay > max_ms) delay = max_ms;
	b->until_ms = (now_ms <= INT64_MAX - delay) ? (now_ms + delay) : INT64_MAX;
	return delay;
}

static inline __attribute__((unused)) void
rw_ani_backoff_on_success(rw_ani_backoff_t *b)
{
	if (b == NULL) return;
	b->fail_streak = 0u;
	b->until_ms = 0LL;
}

static inline uint32_t
rw_ani_rotl32(uint32_t x, unsigned n)
{
	return (x << n) | (x >> (32u - n));
}

static inline void
rw_ani_sha1_compress(uint32_t h[5], const uint8_t block[64])
{
	uint32_t w[80];
	for (size_t i = 0u; i < 16u; i++) {
		w[i] = ((uint32_t)block[i * 4u] << 24) |
		       ((uint32_t)block[i * 4u + 1u] << 16) |
		       ((uint32_t)block[i * 4u + 2u] << 8) |
		       ((uint32_t)block[i * 4u + 3u]);
	}
	for (size_t i = 16u; i < 80u; i++) {
		w[i] = rw_ani_rotl32(w[i - 3u] ^ w[i - 8u] ^ w[i - 14u] ^ w[i - 16u], 1u);
	}
	uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
	for (size_t i = 0u; i < 80u; i++) {
		uint32_t f, k;
		if (i < 20u) {
			f = (b & c) | ((~b) & d);
			k = 0x5A827999u;
		} else if (i < 40u) {
			f = b ^ c ^ d;
			k = 0x6ED9EBA1u;
		} else if (i < 60u) {
			f = (b & c) | (b & d) | (c & d);
			k = 0x8F1BBCDCu;
		} else {
			f = b ^ c ^ d;
			k = 0xCA62C1D6u;
		}
		uint32_t tmp = rw_ani_rotl32(a, 5u) + f + e + k + w[i];
		e = d;
		d = c;
		c = rw_ani_rotl32(b, 30u);
		b = a;
		a = tmp;
	}
	h[0] += a;
	h[1] += b;
	h[2] += c;
	h[3] += d;
	h[4] += e;
	volatile uint32_t *vw = w;
	for (size_t i = 0u; i < 80u; i++) vw[i] = 0u;
}

/*
 * Clean-room Apple ADIGenerateOTPCode derivation verified bit-for-bit against macOS 27 (26A434) adid:
 *   digest = SHA-1(otp16 || mid60)    (76-byte input; platform-agnostic for Mac & iOS ADI)
 *   code   = be64(digest[0..7]) % 1000000   (unsigned 64-bit modulo -> 0..999999)
 */
static inline __attribute__((unused)) bool
rw_ani_derive_login_code(const uint8_t otp16[16], const uint8_t mid60[60], uint32_t *out_code)
{
	if (otp16 == NULL || mid60 == NULL || out_code == NULL) {
		return false;
	}
	uint8_t blk0[64];
	uint8_t blk1[64];
	memcpy(blk0, otp16, 16u);
	memcpy(blk0 + 16u, mid60, 48u);
	memset(blk1, 0, sizeof(blk1));
	memcpy(blk1, mid60 + 48u, 12u);
	blk1[12] = 0x80u;
	/* Bit length = 76 * 8 = 608 = 0x0260 in big-endian 64-bit trailer at bytes 56..63 */
	blk1[62] = 0x02u;
	blk1[63] = 0x60u;

	uint32_t h[5] = { 0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u };
	rw_ani_sha1_compress(h, blk0);
	rw_ani_sha1_compress(h, blk1);

	uint64_t v = ((uint64_t)h[0] << 32) | (uint64_t)h[1];
	*out_code = (uint32_t)(v % 1000000ULL);

	volatile uint8_t *v0 = blk0;
	volatile uint8_t *v1 = blk1;
	volatile uint32_t *vh = h;
	for (size_t i = 0u; i < 64u; i++) { v0[i] = 0u; v1[i] = 0u; }
	for (size_t i = 0u; i < 5u; i++) vh[i] = 0u;
	return true;
}

static inline __attribute__((unused)) uint32_t
rw_ani_login_code_ttl_sec(int64_t unix_sec)
{
	int64_t s = (unix_sec >= 0LL) ? unix_sec : 0LL;
	return (uint32_t)(30LL - (s % 30LL));
}
/* END RW_V55_ANISETTE_HTTP_LOGIC */

/* BEGIN RW_V58_FPDEC_WATCH_LOGIC */
#define RW_FPDEC_CRED_DIR_DEFAULT    "/private/var/hakios/fairplay"
#define RW_FPDEC_APPS_ROOT_DEFAULT   "/private/var/containers/Bundle/Application"
#define RW_FPDEC_BIN_DEFAULT         "/hakios/bin/hakios-fpdec"
#define RW_FPDEC_LDID_DEFAULT        "/var/jb/usr/bin/ldid"
#define RW_FPDEC_LOG_PATH_DEFAULT    "/var/log/redwood_fpdec.log"
#define RW_FPDEC_DEBOUNCE_MS         1500u
#define RW_FPDEC_MAX_DEBOUNCE_MS     10000u
#define RW_FPDEC_COOLDOWN_MS         3000u
#define RW_FPDEC_LOG_MAX_BYTES       65536u
#define RW_FPDEC_LOG_TAIL_KEEP_BYTES 32768u
#define RW_FPDEC_MAX_STDOUT_BYTES    32768u
#define RW_FPDEC_MODEL_V2_SIZE       4184u
#define RW_FPDEC_ARMED_MARKER_NAME   ".rw_fpdec_armed"
#define RW_FPDEC_REQ_PREFIX          ".rw_fpdec_req_"
#define RW_FPDEC_SYNC_TIMEOUT_MS     45000LL

typedef struct {
	bool pending;
	int64_t first_event_ms;
	int64_t last_event_ms;
	int64_t last_scan_done_ms;
	bool has_scanned;
} rw_fpdec_debounce_t;

static inline __attribute__((unused)) void
rw_fpdec_debounce_init(rw_fpdec_debounce_t *d)
{
	if (d == NULL) return;
	d->pending = false;
	d->first_event_ms = 0;
	d->last_event_ms = 0;
	d->last_scan_done_ms = 0;
	d->has_scanned = false;
}

static inline __attribute__((unused)) void
rw_fpdec_debounce_on_event(rw_fpdec_debounce_t *d, int64_t now_ms)
{
	if (d == NULL) return;
	if (!d->pending || now_ms < d->first_event_ms) {
		d->pending = true;
		d->first_event_ms = now_ms;
	}
	d->last_event_ms = now_ms;
}

static inline __attribute__((unused)) void
rw_fpdec_debounce_on_scan_done(rw_fpdec_debounce_t *d, int64_t now_ms)
{
	if (d == NULL) return;
	d->pending = false;
	d->first_event_ms = 0;
	d->last_event_ms = 0;
	d->last_scan_done_ms = now_ms;
	d->has_scanned = true;
}

/* Returns -1 for zero-power infinite sleep, 0 to trigger scan now, or >0 ms remaining wait. */
static inline __attribute__((unused)) int64_t
rw_fpdec_debounce_next_timeout_ms(const rw_fpdec_debounce_t *d, int64_t now_ms)
{
	if (d == NULL || !d->pending) return -1;
	if (now_ms < 0 || d->first_event_ms < 0 || d->last_event_ms < 0) {
		return 0;
	}
	if (now_ms < d->last_event_ms || now_ms < d->first_event_ms) {
		return 0;
	}
	int64_t quiet_elapsed = now_ms - d->last_event_ms;
	int64_t quiet_rem = (quiet_elapsed >= (int64_t)RW_FPDEC_DEBOUNCE_MS)
	    ? 0 : ((int64_t)RW_FPDEC_DEBOUNCE_MS - quiet_elapsed);
	int64_t max_elapsed = now_ms - d->first_event_ms;
	int64_t max_rem = (max_elapsed >= (int64_t)RW_FPDEC_MAX_DEBOUNCE_MS)
	    ? 0 : ((int64_t)RW_FPDEC_MAX_DEBOUNCE_MS - max_elapsed);
	int64_t rem = (quiet_rem < max_rem) ? quiet_rem : max_rem;
	if (d->has_scanned && d->last_scan_done_ms >= 0 && now_ms >= d->last_scan_done_ms) {
		int64_t cool_elapsed = now_ms - d->last_scan_done_ms;
		int64_t cool_rem = (cool_elapsed >= (int64_t)RW_FPDEC_COOLDOWN_MS)
		    ? 0 : ((int64_t)RW_FPDEC_COOLDOWN_MS - cool_elapsed);
		if (cool_rem > rem) {
			rem = cool_rem;
		}
	}
	return rem;
}

static inline __attribute__((unused)) size_t
rw_fpdec_log_tail_offset(const uint8_t *buf, size_t len, size_t keep_max)
{
	if (buf == NULL || len == 0u || keep_max == 0u) return len;
	if (len <= keep_max) return 0u;
	size_t start = len - keep_max;
	for (size_t i = start; i < len; i++) {
		if (buf[i] == '\n') {
			return i + 1u;
		}
	}
	return start;
}

static inline bool
rw_fpdec_ends_with_ci(const char *s, const char *suf)
{
	if (s == NULL || suf == NULL) return false;
	size_t sl = strlen(s);
	size_t fl = strlen(suf);
	if (sl < fl) return false;
	for (size_t i = 0u; i < fl; i++) {
		int a = (unsigned char)s[sl - fl + i];
		int b = (unsigned char)suf[i];
		if (a >= 'A' && a <= 'Z') a += ('a' - 'A');
		if (b >= 'A' && b <= 'Z') b += ('a' - 'A');
		if (a != b) return false;
	}
	return true;
}

static inline bool
rw_fpdec_is_cred_filename(const char *name)
{
	if (name == NULL || name[0] == '\0' || name[0] == '.') return false;
	if (rw_fpdec_ends_with_ci(name, ".tmp")) return false;
	return rw_fpdec_ends_with_ci(name, ".cred") ||
	       rw_fpdec_ends_with_ci(name, ".bin") ||
	       rw_fpdec_ends_with_ci(name, ".hex") ||
	       rw_fpdec_ends_with_ci(name, ".fpsenr2") ||
	       rw_fpdec_ends_with_ci(name, ".fpsenr1") ||
	       rw_fpdec_ends_with_ci(name, ".model");
}

static inline bool
rw_fpdec_is_hex_char(int c)
{
	return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

static inline bool
rw_fpdec_extract_selector_from_filename(const char *name, char out[18])
{
	if (out != NULL) out[0] = '\0';
	if (name == NULL || out == NULL || strlen(name) < 17u) return false;
	if (name[8] != '_' && name[8] != ':') return false;
	if (name[17] != '\0' && name[17] != '.') return false;
	for (size_t i = 0u; i < 17u; i++) {
		if (i == 8u) {
			out[i] = ':';
			continue;
		}
		int c = (unsigned char)name[i];
		if (!rw_fpdec_is_hex_char(c)) {
			out[0] = '\0';
			return false;
		}
		if (c >= 'A' && c <= 'F') c += ('a' - 'A');
		out[i] = (char)c;
	}
	out[17] = '\0';
	return true;
}

static inline bool
rw_fpdec_extract_fpsenr2_selector(const uint8_t *hdr56, size_t file_size, char out[18])
{
	if (out != NULL) out[0] = '\0';
	if (hdr56 == NULL || out == NULL || file_size != RW_FPDEC_MODEL_V2_SIZE) return false;
	if (memcmp(hdr56, "FPSENR2\0", 8u) != 0) return false;
	uint32_t ver = (uint32_t)hdr56[8] | ((uint32_t)hdr56[9] << 8) |
	               ((uint32_t)hdr56[10] << 16) | ((uint32_t)hdr56[11] << 24);
	uint32_t sz  = (uint32_t)hdr56[12] | ((uint32_t)hdr56[13] << 8) |
	               ((uint32_t)hdr56[14] << 16) | ((uint32_t)hdr56[15] << 24);
	if (ver != 2u || sz != RW_FPDEC_MODEL_V2_SIZE) return false;
	uint32_t uid = (uint32_t)hdr56[48] | ((uint32_t)hdr56[49] << 8) |
	               ((uint32_t)hdr56[50] << 16) | ((uint32_t)hdr56[51] << 24);
	uint32_t kid = (uint32_t)hdr56[52] | ((uint32_t)hdr56[53] << 8) |
	               ((uint32_t)hdr56[54] << 16) | ((uint32_t)hdr56[55] << 24);
	snprintf(out, 18u, "%08x:%08x", uid, kid);
	return true;
}

static inline bool
rw_fpdec_should_spawn_scan(size_t cred_count, bool bin_present)
{
	return cred_count > 0u && bin_present;
}

static inline bool
rw_fpdec_extract_json_u64_field(const char *json, const char *key, uint64_t *out)
{
	if (out != NULL) *out = 0ULL;
	if (json == NULL || key == NULL || out == NULL) return false;
	char pat[64];
	int pn = snprintf(pat, sizeof(pat), "\"%s\":", key);
	if (pn <= 0 || (size_t)pn >= sizeof(pat)) return false;
	const char *p = strstr(json, pat);
	if (p == NULL) return false;
	p += (size_t)pn;
	while (*p == ' ' || *p == '\t') p++;
	if (*p < '0' || *p > '9') return false;
	uint64_t val = 0ULL;
	while (*p >= '0' && *p <= '9') {
		uint64_t d = (uint64_t)(*p - '0');
		if (val > (UINT64_MAX - d) / 10ULL) return false;
		val = val * 10ULL + d;
		p++;
	}
	*out = val;
	return true;
}

static inline bool
rw_fpdec_sanitize_scan_summary(const char *raw, size_t raw_len, char *out, size_t cap)
{
	if (out == NULL || cap < 32u) return false;
	if (raw == NULL || raw_len < 2u) {
		snprintf(out, cap, "{\"status\":\"unavailable\"}");
		return false;
	}
	size_t s = 0u;
	size_t e = raw_len;
	while (s < e && (raw[s] == ' ' || raw[s] == '\t' || raw[s] == '\r' || raw[s] == '\n')) s++;
	while (e > s && (raw[e - 1u] == ' ' || raw[e - 1u] == '\t' || raw[e - 1u] == '\r' || raw[e - 1u] == '\n')) e--;
	size_t n = e - s;
	if (n < 2u || n + 1u > cap || raw[s] != '{' || raw[e - 1u] != '}') {
		snprintf(out, cap, "{\"status\":\"unavailable\"}");
		return false;
	}
	for (size_t i = 0u; i < n; i++) {
		unsigned char c = (unsigned char)raw[s + i];
		if (c < 0x20u || c == 0x7fu) {
			snprintf(out, cap, "{\"status\":\"unavailable\"}");
			return false;
		}
		out[i] = (char)c;
	}
	out[n] = '\0';
	return true;
}

static inline __attribute__((unused)) bool
rw_fpdec_is_req_filename(const char *name)
{
	static const size_t k_pfx = sizeof(RW_FPDEC_REQ_PREFIX) - 1u;
	if (name == NULL) return false;
	size_t n = strlen(name);
	if (n <= k_pfx || n > 96u) return false;
	if (strncmp(name, RW_FPDEC_REQ_PREFIX, k_pfx) != 0) return false;
	for (size_t i = k_pfx; i < n; i++) {
		unsigned char c = (unsigned char)name[i];
		bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
		          (c >= 'A' && c <= 'Z') || c == '_' || c == '-' || c == '.';
		if (!ok) return false;
	}
	return true;
}

static inline __attribute__((unused)) bool
rw_fpdec_normalize_bundle_path(const char *apps_root, const char *raw, char *out, size_t cap)
{
	if (out != NULL && cap > 0u) out[0] = '\0';
	if (apps_root == NULL || apps_root[0] != '/' || raw == NULL || out == NULL || cap < 32u) {
		return false;
	}
	size_t rlen = strlen(raw);
	while (rlen > 0u && (raw[rlen - 1u] == '\n' || raw[rlen - 1u] == '\r' ||
	                     raw[rlen - 1u] == ' ' || raw[rlen - 1u] == '\t')) {
		rlen--;
	}
	while (rlen > 1u && raw[rlen - 1u] == '/') rlen--;
	if (rlen < 6u || rlen >= 1024u) return false;

	for (size_t i = 0u; i < rlen; i++) {
		unsigned char c = (unsigned char)raw[i];
		if (c < 0x20u || c == 0x7fu || c == '\\') return false;
	}

	size_t root_len = strlen(apps_root);
	while (root_len > 1u && apps_root[root_len - 1u] == '/') root_len--;

	static const char k_priv_root[] = "/private/var/containers/Bundle/Application";
	static const char k_var_pfx[]   = "/var/containers/Bundle/Application/";
	const char *rel = NULL;
	size_t rel_len = 0u;
	if (rlen > root_len + 1u && memcmp(raw, apps_root, root_len) == 0 && raw[root_len] == '/') {
		rel = raw + root_len + 1u;
		rel_len = rlen - root_len - 1u;
	} else if (root_len == sizeof(k_priv_root) - 1u &&
	           memcmp(apps_root, k_priv_root, sizeof(k_priv_root) - 1u) == 0 &&
	           rlen > sizeof(k_var_pfx) - 1u &&
	           memcmp(raw, k_var_pfx, sizeof(k_var_pfx) - 1u) == 0) {
		rel = raw + (sizeof(k_var_pfx) - 1u);
		rel_len = rlen - (sizeof(k_var_pfx) - 1u);
	} else {
		return false;
	}

	if (rel_len < 5u) return false;
	/* Reject empty segments, "." or ".." anywhere in rel */
	size_t seg_start = 0u;
	for (size_t i = 0u; i <= rel_len; i++) {
		if (i == rel_len || rel[i] == '/') {
			size_t slen = i - seg_start;
			if (slen == 0u) return false;
			if (slen == 1u && rel[seg_start] == '.') return false;
			if (slen == 2u && rel[seg_start] == '.' && rel[seg_start + 1u] == '.') return false;
			seg_start = i + 1u;
		}
	}

	if (root_len + 1u + rel_len + 1u > cap) return false;
	memcpy(out, apps_root, root_len);
	out[root_len] = '/';
	memcpy(out + root_len + 1u, rel, rel_len);
	out[root_len + 1u + rel_len] = '\0';
	if (!rw_fpdec_ends_with_ci(out, ".app")) {
		out[0] = '\0';
		return false;
	}
	return true;
}
/* END RW_V58_FPDEC_WATCH_LOGIC */

/* BEGIN RW_V59_FP_ENROLL_LOGIC */
static inline __attribute__((unused)) bool
rw_fp_enroll_contains_ci(const char *hay, const char *needle)
{
	if (hay == NULL || needle == NULL || needle[0] == '\0') return false;
	size_t nlen = strlen(needle);
	size_t hlen = strlen(hay);
	if (nlen > hlen) return false;
	for (size_t i = 0u; i + nlen <= hlen; i++) {
		size_t j = 0u;
		for (; j < nlen; j++) {
			if (rw_ani_ascii_tolower((unsigned char)hay[i + j]) !=
			    rw_ani_ascii_tolower((unsigned char)needle[j])) {
				break;
			}
		}
		if (j == nlen) return true;
	}
	return false;
}

static inline __attribute__((unused)) bool
rw_fp_enroll_is_limit_failure(const char *failure_type, const char *message)
{
	if (failure_type != NULL) {
		if (strcmp(failure_type, "2015") == 0 ||
		    strcmp(failure_type, "3005") == 0 ||
		    strcmp(failure_type, "5002") == 0) {
			return true;
		}
	}
	if (message != NULL && message[0] != '\0') {
		if (rw_fp_enroll_contains_ci(message, "5 computers") ||
		    rw_fp_enroll_contains_ci(message, "authorized 5") ||
		    rw_fp_enroll_contains_ci(message, "deauthorize") ||
		    rw_fp_enroll_contains_ci(message, "authorization limit")) {
			return true;
		}
	}
	return false;
}

static inline __attribute__((unused)) bool
rw_fp_enroll_is_auth_expired(long http_status, const char *failure_type)
{
	if (http_status == 401L || http_status == 403L) return true;
	if (failure_type != NULL) {
		if (strcmp(failure_type, "2002") == 0 ||
		    strcmp(failure_type, "2034") == 0 ||
		    strcmp(failure_type, "2042") == 0 ||
		    strcmp(failure_type, "5000") == 0) {
			return true;
		}
	}
	return false;
}

static inline __attribute__((unused)) bool
rw_fp_enroll_build_pod_url(const char *pod, char *out, size_t cap)
{
	if (out != NULL && cap > 0u) out[0] = '\0';
	if (pod == NULL || pod[0] == '\0' || out == NULL || cap < 64u) return false;
	const char *p = pod;
	if (*p == 'p' || *p == 'P') p++;
	if (*p < '0' || *p > '9') return false;
	unsigned long v = 0UL;
	size_t digits = 0u;
	while (p[digits] != '\0') {
		if (p[digits] < '0' || p[digits] > '9' || digits >= 3u) return false;
		v = v * 10UL + (unsigned long)(p[digits] - '0');
		digits++;
	}
	if (v < 1UL || v > 999UL) return false;
	int n = snprintf(out, cap, "https://p%lu-buy.itunes.apple.com/commerce/machine/authorize", v);
	return n > 0 && (size_t)n < cap;
}

static inline __attribute__((unused)) bool
rw_fp_enroll_valid_apple_url(const char *url)
{
	if (url == NULL || strncmp(url, "https://", 8u) != 0) return false;
	const char *h = url + 8u;
	const char *slash = strchr(h, '/');
	if (slash == NULL || slash == h) return false;
	size_t hlen = (size_t)(slash - h);
	if (hlen < 11u || hlen > 128u) return false;
	for (size_t i = 0u; i < hlen; i++) {
		unsigned char c = (unsigned char)h[i];
		bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
		          (c >= '0' && c <= '9') || c == '.' || c == '-';
		if (!ok) return false;
	}
	static const char k_suf[] = ".apple.com";
	size_t slen = sizeof(k_suf) - 1u;
	if (hlen <= slen) return false;
	for (size_t i = 0u; i < slen; i++) {
		if (rw_ani_ascii_tolower((unsigned char)h[hlen - slen + i]) != (unsigned char)k_suf[i]) {
			return false;
		}
	}
	for (const char *q = slash; *q != '\0'; q++) {
		unsigned char c = (unsigned char)*q;
		if (c <= 0x20u || c >= 0x7fu) return false;
	}
	return true;
}

static inline __attribute__((unused)) bool
rw_fp_enroll_format_cred_name(uint32_t user_id, uint32_t key_id, char out[32])
{
	if (out == NULL || user_id == 0u || key_id == 0u) return false;
	int n = snprintf(out, 32u, "%08x_%08x.cred", user_id, key_id);
	return n == 22;
}

typedef enum {
	RW_FP_ENROLL_RUN = 0,
	RW_FP_ENROLL_SKIP_LIMIT = 1,
	RW_FP_ENROLL_SKIP_EXISTS = 2,
	RW_FP_ENROLL_SKIP_BACKOFF = 3,
} rw_fp_enroll_gate_t;

static inline __attribute__((unused)) rw_fp_enroll_gate_t
rw_fp_enroll_decide_gate(size_t existing_creds, bool force, bool limit_reached, bool in_backoff)
{
	if (limit_reached && !force) return RW_FP_ENROLL_SKIP_LIMIT;
	if (existing_creds > 0u && !force) return RW_FP_ENROLL_SKIP_EXISTS;
	if (in_backoff && !force) return RW_FP_ENROLL_SKIP_BACKOFF;
	return RW_FP_ENROLL_RUN;
}

static inline __attribute__((unused)) uint32_t
rw_fp_enroll_user_id_from_dsid(uint64_t dsid)
{
	return (uint32_t)(dsid & 0xffffffffULL);
}

static inline __attribute__((unused)) bool
rw_fp_enroll_selector_matches_user(const char *selector, uint32_t user_id)
{
	if (selector == NULL || user_id == 0u) return false;
	char pfx[9];
	snprintf(pfx, sizeof(pfx), "%08x", user_id);
	for (size_t i = 0u; i < 8u; i++) {
		unsigned char a = (unsigned char)selector[i];
		unsigned char b = (unsigned char)pfx[i];
		if (a == '\0') return false;
		if (a >= 'A' && a <= 'F') a = (unsigned char)(a - 'A' + 'a');
		if (a != b) return false;
	}
	return selector[8] == ':' || selector[8] == '_';
}

static inline __attribute__((unused)) rw_fp_enroll_gate_t
rw_fp_enroll_decide_gate_for_dsid(bool dsid_has_cred, bool force, bool limit_reached, bool in_backoff)
{
	if (limit_reached && !force) return RW_FP_ENROLL_SKIP_LIMIT;
	if (dsid_has_cred && !force) return RW_FP_ENROLL_SKIP_EXISTS;
	if (in_backoff && !force) return RW_FP_ENROLL_SKIP_BACKOFF;
	return RW_FP_ENROLL_RUN;
}
/* END RW_V59_FP_ENROLL_LOGIC */

static volatile sig_atomic_t g_stop = 0;
static volatile uint64_t g_ani_tmp_seq = 0ULL;

static void
handle_signal(int sig)
{
	(void)sig;
	g_stop = 1;
}

static int64_t
rw_ani_monotonic_ms(void)
{
	struct timespec ts;
	if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
		return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
	}
	return (int64_t)time(NULL) * 1000LL;
}

static NSString *
rw_safe_nsstr(const char *s, NSString *fallback)
{
	if (s != NULL && s[0] != '\0') {
		NSString *ns = [NSString stringWithUTF8String:s];
		if (ns != nil) return ns;
	}
	return fallback != nil ? fallback : @"";
}

static std::string
rw_json_escape(const std::string &s)
{
	std::string out;
	out.reserve(s.size() + 8u);
	for (unsigned char c : s) {
		if (c == '"') out += "\\\"";
		else if (c == '\\') out += "\\\\";
		else if (c == '\n') out += "\\n";
		else if (c == '\r') out += "\\r";
		else if (c == '\t') out += "\\t";
		else if (c < 0x20u || c == 0x7fu) {
			char esc[8];
			snprintf(esc, sizeof(esc), "\\u%04x", (unsigned)c);
			out += esc;
		} else {
			out.push_back((char)c);
		}
	}
	return out;
}

static void
rw_set_socket_flags(int fd)
{
	if (fd < 0) return;
	(void)fcntl(fd, F_SETFD, FD_CLOEXEC);
#ifdef SO_NOSIGPIPE
	int one = 1;
	(void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
}

static std::string
iso_utc_now(void)
{
	time_t t = time(NULL);
	struct tm g;
	gmtime_r(&t, &g);
	char buf[32];
	strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &g);
	return std::string(buf);
}

static std::string
bytes_to_hex(const uint8_t *data, size_t len, bool upper)
{
	const char *hd = upper ? "0123456789ABCDEF" : "0123456789abcdef";
	std::string out;
	out.reserve(len * 2u);
	for (size_t i = 0; i < len; i++) {
		out.push_back(hd[data[i] >> 4]);
		out.push_back(hd[data[i] & 0x0fu]);
	}
	return out;
}

static bool
hex_to_bytes(const char *hex, uint8_t *out, size_t want_len)
{
	if (!hex || strlen(hex) != want_len * 2u) {
		return false;
	}
	for (size_t i = 0; i < want_len; i++) {
		unsigned v = 0;
		char pair[3] = { hex[i * 2u], hex[i * 2u + 1u], '\0' };
		char *end = NULL;
		v = (unsigned)strtoul(pair, &end, 16);
		if (end != pair + 2) {
			return false;
		}
		out[i] = (uint8_t)v;
	}
	return true;
}

static bool
atomic_write_file(const std::string &path, const void *data, size_t len, mode_t mode)
{
	uint64_t seq = __atomic_fetch_add(&g_ani_tmp_seq, 1ULL, __ATOMIC_RELAXED) + 1ULL;
	char suffix[48];
	snprintf(suffix, sizeof(suffix), ".%ld.%llu.tmp", (long)getpid(), (unsigned long long)seq);
	std::string tmp = path + suffix;
	int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, mode);
	if (fd < 0) {
		return false;
	}
	const uint8_t *p = (const uint8_t *)data;
	size_t written = 0;
	while (written < len) {
		ssize_t n = write(fd, p + written, len - written);
		if (n < 0 && errno == EINTR) continue;
		if (n <= 0) {
			close(fd);
			unlink(tmp.c_str());
			return false;
		}
		written += (size_t)n;
	}
	bool ok = (fchmod(fd, mode) == 0 && fsync(fd) == 0);
	if (close(fd) != 0) ok = false;
	if (!ok || rename(tmp.c_str(), path.c_str()) != 0) {
		unlink(tmp.c_str());
		return false;
	}
	return true;
}

static bool
read_whole_file(const std::string &path, std::vector<uint8_t> &out, size_t max_bytes)
{
	int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0) {
		return false;
	}
	struct stat st;
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 || (size_t)st.st_size > max_bytes) {
		close(fd);
		return false;
	}
	out.resize((size_t)st.st_size);
	size_t got = 0;
	while (got < out.size()) {
		ssize_t n = read(fd, out.data() + got, out.size() - got);
		if (n < 0 && errno == EINTR) continue;
		if (n <= 0) {
			close(fd);
			out.clear();
			return false;
		}
		got += (size_t)n;
	}
	close(fd);
	return true;
}

/* ============================================================================
 * Multi-IPv4 Resilient DNS + SecureTransport HTTPS Client (Apple Root CA G3)
 * ============================================================================ */

static void
push_unique_ip(std::vector<struct in_addr> &out, struct in_addr a)
{
	if (a.s_addr == 0u || a.s_addr == htonl(INADDR_LOOPBACK)) {
		return;
	}
	for (const auto &ex : out) {
		if (ex.s_addr == a.s_addr) {
			return;
		}
	}
	out.push_back(a);
}

static void
udp_dns_a_all(const char *server_ip, const char *host, std::vector<struct in_addr> &out)
{
	if (server_ip == NULL || host == NULL || host[0] == '\0' || strlen(host) > 200u) return;
	int fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0) return;
	rw_set_socket_flags(fd);
	struct timeval tv = { 2, 0 };
	(void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	struct sockaddr_in sa;
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_port = htons(53);
	if (inet_pton(AF_INET, server_ip, &sa.sin_addr) != 1) {
		close(fd);
		return;
	}

	uint8_t pkt[256];
	memset(pkt, 0, sizeof(pkt));
	uint16_t qid = (uint16_t)(arc4random() & 0xffffu);
	pkt[0] = (uint8_t)(qid >> 8);
	pkt[1] = (uint8_t)(qid & 0xffu);
	pkt[2] = 0x01;
	pkt[5] = 0x01;
	size_t pos = 12;
	const char *p = host;
	while (*p) {
		const char *dot = strchr(p, '.');
		size_t l = dot ? (size_t)(dot - p) : strlen(p);
		if (l == 0 || l > 63 || pos + 1u + l + 5u > sizeof(pkt)) {
			close(fd);
			return;
		}
		pkt[pos++] = (uint8_t)l;
		memcpy(pkt + pos, p, l);
		pos += l;
		if (!dot) break;
		p = dot + 1;
	}
	pkt[pos++] = 0;
	pkt[pos++] = 0; pkt[pos++] = 1;
	pkt[pos++] = 0; pkt[pos++] = 1;

	if (sendto(fd, pkt, pos, 0, (struct sockaddr *)&sa, sizeof(sa)) != (ssize_t)pos) {
		close(fd);
		return;
	}
	int64_t dns_deadline = rw_ani_monotonic_ms() + 2000LL;
	ssize_t n = -1;
	uint8_t resp[512];
	while (!g_stop) {
		int64_t rem = dns_deadline - rw_ani_monotonic_ms();
		if (rem <= 0) break;
		int wait_ms = (rem < 250LL) ? (int)rem : 250;
		struct pollfd dpfd;
		dpfd.fd = fd;
		dpfd.events = POLLIN;
		dpfd.revents = 0;
		int pr = poll(&dpfd, 1, wait_ms);
		if (pr > 0 && (dpfd.revents & POLLIN) != 0) {
			n = recvfrom(fd, resp, sizeof(resp), 0, NULL, NULL);
			break;
		}
		if (pr < 0 && errno != EINTR) break;
	}
	close(fd);
	if (n < 12 || resp[0] != pkt[0] || resp[1] != pkt[1] || (resp[2] & 0x80u) == 0u) return;

	size_t rlen_total = (size_t)n;
	uint16_t qdcount = (uint16_t)((resp[4] << 8) | resp[5]);
	uint16_t ancount = (uint16_t)((resp[6] << 8) | resp[7]);
	size_t off = 12u;
	for (uint16_t q = 0u; q < qdcount; q++) {
		if (!rw_ani_skip_dns_name(resp, rlen_total, off, &off) || off + 4u > rlen_total) {
			return;
		}
		off += 4u;
	}
	for (uint16_t i = 0; i < ancount && off < rlen_total; i++) {
		if (!rw_ani_skip_dns_name(resp, rlen_total, off, &off)) break;
		if (off + 10u > rlen_total) break;
		uint16_t rtype = (uint16_t)((resp[off] << 8) | resp[off + 1]);
		uint16_t rlen = (uint16_t)((resp[off + 8] << 8) | resp[off + 9]);
		off += 10u;
		if (rlen > rlen_total - off) break;
		if (rtype == 1u && rlen == 4u) {
			struct in_addr a;
			memcpy(&a.s_addr, resp + off, 4);
			push_unique_ip(out, a);
		}
		off += rlen;
	}
}

typedef const void *(*rw_sc_create_t)(CFAllocatorRef, CFStringRef, void *, void *);
typedef CFPropertyListRef (*rw_sc_copy_t)(const void *, CFStringRef);

static pthread_once_t g_sc_once = PTHREAD_ONCE_INIT;
static rw_sc_create_t g_sc_create = NULL;
static rw_sc_copy_t g_sc_copy = NULL;

static void
rw_resolve_sc_once(void)
{
	void *sc = dlopen("/System/Library/Frameworks/SystemConfiguration.framework/SystemConfiguration", RTLD_LAZY | RTLD_LOCAL);
	if (sc != NULL) {
		g_sc_create = (rw_sc_create_t)dlsym(sc, "SCDynamicStoreCreate");
		g_sc_copy = (rw_sc_copy_t)dlsym(sc, "SCDynamicStoreCopyValue");
	}
}

static std::vector<std::string>
discover_ipv4_dns_servers(void)
{
	std::vector<std::string> servers;
	auto add_v4 = [&](const char *s) {
		struct in_addr tmp;
		if (!s || inet_pton(AF_INET, s, &tmp) != 1) return;
		std::string ss(s);
		for (const auto &e : servers) if (e == ss) return;
		servers.push_back(ss);
	};

	(void)pthread_once(&g_sc_once, rw_resolve_sc_once);
	if (g_sc_create != NULL && g_sc_copy != NULL) {
		const void *store = g_sc_create(NULL, CFSTR("redwood_anisetted"), NULL, NULL);
		if (store) {
			CFPropertyListRef g4 = g_sc_copy(store, CFSTR("State:/Network/Global/IPv4"));
			if (g4 && CFGetTypeID(g4) == CFDictionaryGetTypeID()) {
				NSDictionary *d = (__bridge NSDictionary *)g4;
				NSString *router = d[@"Router"];
				if ([router isKindOfClass:[NSString class]]) add_v4(router.UTF8String);
			}
			if (g4) CFRelease(g4);

			CFPropertyListRef gd = g_sc_copy(store, CFSTR("State:/Network/Global/DNS"));
			if (gd && CFGetTypeID(gd) == CFDictionaryGetTypeID()) {
				NSDictionary *d = (__bridge NSDictionary *)gd;
				NSArray *addrs = d[@"ServerAddresses"];
				if ([addrs isKindOfClass:[NSArray class]]) {
					for (id item in addrs) {
						if ([item isKindOfClass:[NSString class]]) add_v4([(NSString *)item UTF8String]);
					}
				}
			}
			if (gd) CFRelease(gd);
			CFRelease(store);
		}
	}
	/* Multi-carrier / multi-edge public DNS supplements (global resolvers first, then regional) */
	add_v4("8.8.8.8");
	add_v4("1.1.1.1");
	add_v4("223.5.5.5");
	add_v4("119.29.29.29");
	return servers;
}

struct BadIpEntry {
	uint32_t addr;
	int64_t  until_ms;
};
static BadIpEntry g_bad_ips[16];
static pthread_mutex_t g_bad_ip_mu = PTHREAD_MUTEX_INITIALIZER;

static bool
is_bad_ip(struct in_addr a)
{
	int64_t now_ms = rw_ani_monotonic_ms();
	bool bad = false;
	pthread_mutex_lock(&g_bad_ip_mu);
	for (size_t i = 0; i < sizeof(g_bad_ips) / sizeof(g_bad_ips[0]); i++) {
		if (g_bad_ips[i].addr == a.s_addr && g_bad_ips[i].until_ms > now_ms) {
			bad = true;
			break;
		}
	}
	pthread_mutex_unlock(&g_bad_ip_mu);
	return bad;
}

static void
mark_bad_ip(struct in_addr a)
{
	int64_t now_ms = rw_ani_monotonic_ms();
	pthread_mutex_lock(&g_bad_ip_mu);
	size_t slot = 0;
	int64_t oldest_until = INT64_MAX;
	bool found = false;
	for (size_t i = 0; i < sizeof(g_bad_ips) / sizeof(g_bad_ips[0]); i++) {
		if (g_bad_ips[i].addr == a.s_addr || g_bad_ips[i].until_ms <= now_ms) {
			slot = i;
			found = true;
			break;
		}
		if (g_bad_ips[i].until_ms < oldest_until) {
			oldest_until = g_bad_ips[i].until_ms;
			slot = i;
		}
	}
	(void)found;
	g_bad_ips[slot].addr = a.s_addr;
	g_bad_ips[slot].until_ms = now_ms + 600000LL;
	pthread_mutex_unlock(&g_bad_ip_mu);
}

static int
connect_nonblock_ms(struct in_addr addr, uint16_t port, int timeout_ms)
{
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) return -1;
	rw_set_socket_flags(fd);
	int fl = fcntl(fd, F_GETFL, 0);
	if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) != 0) {
		close(fd);
		return -1;
	}
	struct sockaddr_in sin;
	memset(&sin, 0, sizeof(sin));
	sin.sin_family = AF_INET;
	sin.sin_port = htons(port);
	sin.sin_addr = addr;

	int rc = connect(fd, (struct sockaddr *)&sin, sizeof(sin));
	if (rc != 0 && errno != EINPROGRESS) {
		close(fd);
		return -1;
	}
	if (rc != 0) {
		int64_t deadline = rw_ani_monotonic_ms() + (int64_t)timeout_ms;
		for (;;) {
			if (g_stop) {
				close(fd);
				return -1;
			}
			int64_t rem = deadline - rw_ani_monotonic_ms();
			if (rem <= 0) {
				close(fd);
				return -1;
			}
			int slice = (rem < 250LL) ? (int)rem : 250;
			struct pollfd pfd;
			pfd.fd = fd;
			pfd.events = POLLOUT;
			pfd.revents = 0;
			int pr = poll(&pfd, 1, slice);
			if (pr < 0 && errno == EINTR) continue;
			if (pr == 0) continue;
			if (pr < 0) {
				close(fd);
				return -1;
			}
			break;
		}
		int so_err = 0;
		socklen_t elen = sizeof(so_err);
		if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &elen) != 0 || so_err != 0) {
			close(fd);
			return -1;
		}
	}
	(void)fcntl(fd, F_SETFL, fl);
	struct timeval tv = { 10, 0 };
	(void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	(void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	return fd;
}

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
static OSStatus
st_read(SSLConnectionRef conn, void *data, size_t *len)
{
	int fd = *(const int *)conn;
	size_t want = *len, got = 0;
	while (got < want) {
		ssize_t n = recv(fd, (uint8_t *)data + got, want - got, 0);
		if (n > 0) got += (size_t)n;
		else if (n == 0) { *len = got; return errSSLClosedGraceful; }
		else if (errno == EINTR) continue;
		else if (errno == EAGAIN || errno == EWOULDBLOCK) {
			/* Socket is blocking with SO_RCVTIMEO: EAGAIN means hard read timeout, never spin. */
			*len = got;
			return got > 0 ? noErr : errSSLClosedAbort;
		}
		else { *len = got; return errSSLClosedAbort; }
	}
	*len = got;
	return noErr;
}

static OSStatus
st_write(SSLConnectionRef conn, const void *data, size_t *len)
{
	int fd = *(const int *)conn;
	size_t want = *len, sent = 0;
	while (sent < want) {
		ssize_t n = send(fd, (const uint8_t *)data + sent, want - sent, 0);
		if (n > 0) sent += (size_t)n;
		else if (n < 0 && errno == EINTR) continue;
		else { *len = sent; return errSSLClosedAbort; }
	}
	*len = sent;
	return noErr;
}

static void
ani_console_log(const char *fmt, ...)
{
	char buf[512];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (n <= 0) return;
	size_t len = (size_t)n < sizeof(buf) ? (size_t)n : (sizeof(buf) - 1u);
	(void)fwrite(buf, 1, len, stderr);
	fflush(stderr);
	int cfd = open("/dev/console", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
	if (cfd >= 0) {
		(void)write(cfd, buf, len);
		close(cfd);
	}
}

@interface RWAniNoRedirectDelegate : NSObject <NSURLSessionTaskDelegate>
@end

@implementation RWAniNoRedirectDelegate
- (void)URLSession:(NSURLSession *)session
              task:(NSURLSessionTask *)task
willPerformHTTPRedirection:(NSHTTPURLResponse *)response
        newRequest:(NSURLRequest *)request
 completionHandler:(void (^)(NSURLRequest * _Nullable))completionHandler
{
	(void)session;
	(void)task;
	(void)response;
	(void)request;
	if (completionHandler != nil) {
		completionHandler(nil);
	}
}
@end

struct AniHttpResp {
	NSData *data = nil;
	long status = 0;
	NSArray<NSHTTPCookie *> *set_cookies = nil;
	NSString *storefront = nil;
	NSString *pod_hdr = nil;
	NSString *amd_action = nil;
	NSString *location = nil;
};

static AniHttpResp
https_apple_nsurlsession_ex(NSString *method, NSURL *u, NSDictionary *hdrs, NSData *body,
    bool follow_redirects, double timeout_sec)
{
	AniHttpResp out;
	if (u == nil || u.host == nil || u.host.length == 0) return out;
	NSString *lowHost = u.host.lowercaseString;
	if (![lowHost hasSuffix:@".apple.com"] && ![lowHost hasSuffix:@".mzstatic.com"]) {
		fprintf(stderr, "[redwood_anisetted] REFUSE non-apple host: %s\n", u.host.UTF8String);
		return out;
	}
	NSURLSessionConfiguration *cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
	cfg.timeoutIntervalForRequest = timeout_sec;
	cfg.timeoutIntervalForResource = timeout_sec + 5.0;
	cfg.allowsExpensiveNetworkAccess = YES;
	cfg.allowsConstrainedNetworkAccess = YES;
	cfg.URLCache = nil;
	cfg.HTTPCookieStorage = nil;
	cfg.HTTPShouldSetCookies = NO;
	cfg.HTTPCookieAcceptPolicy = NSHTTPCookieAcceptPolicyNever;
	RWAniNoRedirectDelegate *del = follow_redirects ? nil : [[RWAniNoRedirectDelegate alloc] init];
	NSURLSession *session = [NSURLSession sessionWithConfiguration:cfg delegate:del delegateQueue:nil];

	NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:u
	    cachePolicy:NSURLRequestReloadIgnoringLocalCacheData timeoutInterval:timeout_sec];
	req.HTTPMethod = method;
	for (NSString *k in hdrs) {
		id v = hdrs[k];
		if ([v isKindOfClass:[NSString class]]) {
			[req setValue:(NSString *)v forHTTPHeaderField:k];
		}
	}
	if (body.length > 0) {
		req.HTTPBody = body;
	}
	SEL h3Sel = sel_registerName("setAssumesHTTP3Capable:");
	if ([req respondsToSelector:h3Sel]) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(req, h3Sel, NO);
	}
	SEL allowH3Sel = sel_registerName("set_allowsHTTP3:");
	if ([req respondsToSelector:allowH3Sel]) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(req, allowH3Sel, NO);
	}

	dispatch_semaphore_t sem = dispatch_semaphore_create(0);
	__block NSData *respData = nil;
	__block NSHTTPURLResponse *httpResp = nil;
	__block NSError *respErr = nil;
	NSURLSessionDataTask *task = [session dataTaskWithRequest:req
	    completionHandler:^(NSData *data, NSURLResponse *response, NSError *error) {
		    if ([response isKindOfClass:[NSHTTPURLResponse class]]) {
			    httpResp = (NSHTTPURLResponse *)response;
		    }
		    respData = data;
		    respErr = error;
		    dispatch_semaphore_signal(sem);
	    }];
	[task resume];
	long long wait_ns = (long long)((timeout_sec + 3.0) * (double)NSEC_PER_SEC);
	long waited = dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, wait_ns));
	if (waited != 0) {
		[task cancel];
		[session invalidateAndCancel];
		ani_console_log("[redwood_anisetted] NSURLSession timeout for %s\n", u.host.UTF8String);
		return out;
	}
	[session finishTasksAndInvalidate];
	if (httpResp != nil && httpResp.statusCode > 0) {
		out.status = (long)httpResp.statusCode;
		out.data = respData;
		NSDictionary *rf = httpResp.allHeaderFields;
		if ([rf isKindOfClass:[NSDictionary class]]) {
			out.set_cookies = [NSHTTPCookie cookiesWithResponseHeaderFields:rf forURL:httpResp.URL ?: u];
			for (id rk in rf) {
				if (![rk isKindOfClass:[NSString class]]) continue;
				id rv = rf[rk];
				if (![rv isKindOfClass:[NSString class]]) continue;
				NSString *rkl = [(NSString *)rk lowercaseString];
				if ([rkl isEqualToString:@"x-set-apple-store-front"]) out.storefront = (NSString *)rv;
				else if ([rkl isEqualToString:@"pod"]) out.pod_hdr = (NSString *)rv;
				else if ([rkl isEqualToString:@"x-apple-amd-action"]) out.amd_action = (NSString *)rv;
				else if ([rkl isEqualToString:@"location"]) out.location = (NSString *)rv;
			}
		}
		return out;
	}
	ani_console_log("[redwood_anisetted] NSURLSession failed for %s: %s (%ld)\n",
	    u.host.UTF8String,
	    respErr.domain ? respErr.domain.UTF8String : "unknown",
	    (long)(respErr ? respErr.code : 0));
	return out;
}

static NSData *
https_apple_nsurlsession(NSString *method, NSURL *u, NSDictionary *hdrs, NSData *body, long *statusOut)
{
	AniHttpResp r = https_apple_nsurlsession_ex(method, u, hdrs, body, true, 15.0);
	if (statusOut) *statusOut = r.status;
	return r.data;
}

static NSData *
https_apple_ipv4(NSString *method, NSString *urlStr, NSDictionary *hdrs, NSData *body, long *statusOut)
{
	if (statusOut) *statusOut = 0;
	NSURL *u = [NSURL URLWithString:urlStr];
	NSString *host = u.host;
	if (!host.length) return nil;
	/* Strict Apple-only endpoint guard */
	if (![host.lowercaseString hasSuffix:@".apple.com"]) {
		fprintf(stderr, "[redwood_anisetted] REFUSE non-apple host: %s\n", host.UTF8String);
		return nil;
	}
	/* Primary path: native iOS NSURLSession (handles IPv4/IPv6/NAT64, system DNS, TLS 1.3 & Apple Root CA). */
	long nsStatus = 0;
	NSData *nsData = https_apple_nsurlsession(method, u, hdrs, body, &nsStatus);
	if (nsStatus > 0) {
		if (statusOut) *statusOut = nsStatus;
		return nsData;
	}
	NSString *path = u.path.length ? u.path : @"/";
	if (u.query.length) path = [path stringByAppendingFormat:@"?%@", u.query];

	std::vector<struct in_addr> ips;
	auto servers = discover_ipv4_dns_servers();
	for (const auto &srv : servers) {
		if (g_stop) return nil;
		udp_dns_a_all(srv.c_str(), host.UTF8String, ips);
		size_t good = 0;
		for (const auto &ip : ips) {
			if (!is_bad_ip(ip)) good++;
		}
		if (good >= 2u) break;
	}
	if (g_stop) return nil;
	if (ips.empty()) {
		struct addrinfo hints, *res = NULL;
		memset(&hints, 0, sizeof(hints));
		hints.ai_family = AF_INET;
		hints.ai_socktype = SOCK_STREAM;
		if (getaddrinfo(host.UTF8String, "443", &hints, &res) == 0 && res) {
			for (struct addrinfo *p = res; p; p = p->ai_next) {
				push_unique_ip(ips, ((struct sockaddr_in *)p->ai_addr)->sin_addr);
			}
			freeaddrinfo(res);
		}
	}

	int fd = -1;
	SSLContextRef ssl = NULL;
	char ipbuf[64] = "";
	int tls_attempts = 0;
	/* Pass 1: try non-blacklisted IPs first (1.8s fast failover + TLS handshake failover);
	 * Pass 2: fallback to blacklisted IPs if all failed. */
	for (int pass = 0; pass < 2 && ssl == NULL && !g_stop; pass++) {
		for (const auto &ip : ips) {
			if (g_stop || tls_attempts >= 4) break;
			bool bad = is_bad_ip(ip);
			if ((pass == 0 && bad) || (pass == 1 && !bad)) continue;
			inet_ntop(AF_INET, &ip, ipbuf, sizeof(ipbuf));
			int cand_fd = connect_nonblock_ms(ip, 443, 1800);
			if (cand_fd < 0) {
				if (pass == 0) mark_bad_ip(ip);
				continue;
			}
			tls_attempts++;
			SSLContextRef cand_ssl = SSLCreateContext(NULL, kSSLClientSide, kSSLStreamType);
			if (!cand_ssl) {
				close(cand_fd);
				continue;
			}
			fd = cand_fd;
			SSLSetIOFuncs(cand_ssl, st_read, st_write);
			SSLSetConnection(cand_ssl, &fd);
			SSLSetPeerDomainName(cand_ssl, host.UTF8String, strlen(host.UTF8String));
			OSStatus hs = SSLHandshake(cand_ssl);
			if (hs != noErr) {
				fprintf(stderr, "[redwood_anisetted] TLS handshake %s (%s) err=%d\n", host.UTF8String, ipbuf, (int)hs);
				CFRelease(cand_ssl);
				close(fd);
				fd = -1;
				if (pass == 0) mark_bad_ip(ip);
				continue;
			}
			ssl = cand_ssl;
			break;
		}
	}
	if (fd < 0 || ssl == NULL) {
		fprintf(stderr, "[redwood_anisetted] connect/TLS failed for %s (%zu candidates)\n", host.UTF8String, ips.size());
		return nil;
	}

	NSMutableString *req = [NSMutableString stringWithFormat:@"%@ %@ HTTP/1.1\r\nHost: %@\r\nConnection: close\r\n", method, path, host];
	for (NSString *k in hdrs) {
		[req appendFormat:@"%@: %@\r\n", k, hdrs[k]];
	}
	if (body) {
		[req appendFormat:@"Content-Length: %lu\r\n", (unsigned long)body.length];
	}
	[req appendString:@"\r\n"];

	NSData *reqHdr = [req dataUsingEncoding:NSUTF8StringEncoding];
	size_t processed = 0;
	if (!reqHdr.length || SSLWrite(ssl, reqHdr.bytes, reqHdr.length, &processed) != noErr) {
		SSLClose(ssl); CFRelease(ssl); close(fd); return nil;
	}
	if (body.length > 0 && SSLWrite(ssl, body.bytes, body.length, &processed) != noErr) {
		SSLClose(ssl); CFRelease(ssl); close(fd); return nil;
	}

	NSMutableData *raw = [NSMutableData data];
	uint8_t buf[4096];
	int64_t read_deadline = rw_ani_monotonic_ms() + 20000LL;
	for (;;) {
		if (g_stop || rw_ani_monotonic_ms() >= read_deadline) {
			break;
		}
		size_t n = 0;
		OSStatus r = SSLRead(ssl, buf, sizeof(buf), &n);
		if (n > 0) {
			if (raw.length + n > 1048576u) break;
			[raw appendBytes:buf length:n];
		}
		if (r != noErr) {
			break;
		}
	}
	SSLClose(ssl);
	CFRelease(ssl);
	close(fd);

	const char *bytes = (const char *)raw.bytes;
	size_t len = raw.length;
	size_t hdr_end = 0u;
	if (!rw_ani_find_hdr_end(bytes, len, &hdr_end) || hdr_end < 4u) return nil;
	const char *sep = bytes + (hdr_end - 4u);
	long code = 0;
	if (!rw_ani_parse_http_status_line(bytes, (size_t)(sep - bytes), &code)) return nil;
	if (statusOut) *statusOut = code;
	NSString *hdrStr = [[NSString alloc] initWithBytes:bytes length:(size_t)(sep - bytes) encoding:NSISOLatin1StringEncoding];
	const uint8_t *bptr = (const uint8_t *)(sep + 4);
	size_t blen = len - hdr_end;
	if ([hdrStr.lowercaseString containsString:@"transfer-encoding: chunked"]) {
		std::vector<uint8_t> unchunked(blen > 0u ? blen : 1u);
		size_t out_len = 0u;
		if (!rw_ani_decode_chunked_bounds(bptr, blen, unchunked.data(), unchunked.size(), &out_len)) {
			return nil;
		}
		return [NSData dataWithBytes:unchunked.data() length:out_len];
	}
	return [NSData dataWithBytes:bptr length:blen];
}
#pragma clang diagnostic pop

/* ============================================================================
 * Persistent Clean-Room ADI State Manager
 * ============================================================================ */

struct AnisetteState {
	pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
	std::string state_dir = RW_ANI_DEFAULT_STATE_DIR;
	apple_auth::HardwareId hw{};
	std::string device_id;
	std::string local_user_hash;
	std::string serial_number;
	std::string store_guid;
	std::string routing_info = RW_ANI_DEFAULT_RINFO;
	std::unique_ptr<apple_auth::Profile> profile;
	std::unique_ptr<apple_auth::Profile> store_profile;
	std::unordered_map<uint64_t, std::unique_ptr<apple_auth::Profile>> md_profiles;
	rw_prov_slot_meta_t prov_meta[RW_ANI_MAX_PROV_SESSIONS] = {};
	std::unique_ptr<apple_auth::ProvisioningSession> prov_sessions[RW_ANI_MAX_PROV_SESSIONS];
	uint32_t next_prov_sid = 1u;
	rw_ani_backoff_t gsa_backoff = { 0u, 0LL };
	rw_ani_backoff_t store_backoff = { 0u, 0LL };
	int64_t last_reprov_ok_ms = 0LL;
	int last_reprov_plat = 0;
	int64_t last_sync_ok_ms = 0LL;

	std::string meta_path(void) const { return state_dir + "/state.json"; }
	std::string prof_path(void) const { return state_dir + "/profile.bin"; }
	std::string store_prof_path(void) const { return state_dir + "/store_profile.bin"; }
	std::string md_prof_path(uint64_t dsid) const {
		char buf[128];
		snprintf(buf, sizeof(buf), "/md_%llu.bin", (unsigned long long)dsid);
		return state_dir + std::string(buf);
	}

	void sweep_prov_locked(int64_t now) {
		for (size_t i = 0u; i < RW_ANI_MAX_PROV_SESSIONS; i++) {
			if (rw_prov_slot_is_expired(&prov_meta[i], now)) {
				prov_meta[i].active = false;
				prov_meta[i].session_id = 0u;
				prov_meta[i].dsid = 0ULL;
				prov_sessions[i].reset();
			}
		}
	}

	static rw_ani_platform_t configured_platform(void) {
		int fd = open(RW_ANI_PLATFORM_PATH, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
		if (fd < 0) {
			return RW_ANI_PLAT_IPHONE;
		}
		rw_ani_platform_t plat = RW_ANI_PLAT_IPHONE;
		struct stat st;
		if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
		    (st.st_mode & (S_IWGRP | S_IWOTH)) == 0 &&
		    st.st_size >= 0 && st.st_size <= RW_ANI_PLATFORM_MAX_BYTES) {
			char raw[RW_ANI_PLATFORM_MAX_BYTES + 1];
			ssize_t n;
			do {
				n = read(fd, raw, (size_t)RW_ANI_PLATFORM_MAX_BYTES);
			} while (n < 0 && errno == EINTR);
			if (n > 0) {
				raw[n] = '\0';
				plat = rw_ani_parse_platform_flag(raw, (size_t)n);
			}
		}
		close(fd);
		return plat;
	}

	static rw_ani_platform_t platform_of_profile(const apple_auth::Profile &p) {
		return (p.platform() == apple_auth::ProfilePlatform::iphone)
		    ? RW_ANI_PLAT_IPHONE
		    : RW_ANI_PLAT_MAC;
	}

	static std::string generate_synthetic_serial(void) {
		static const char kAlpha[] = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";
		uint8_t rnd[10];
		arc4random_buf(rnd, sizeof(rnd));
		std::string s;
		s.reserve(10u);
		for (size_t i = 0u; i < sizeof(rnd); i++) {
			s.push_back(kAlpha[rnd[i] & 31u]);
		}
		return s;
	}

	void ensure_identity_locked(void) {
		if (device_id.empty() || local_user_hash.empty()) {
			arc4random_buf(hw.data(), hw.size());
			device_id = [[[NSUUID UUID] UUIDString] UTF8String];
			NSData *didBytes = [NSData dataWithBytes:device_id.data() length:device_id.size()];
			NSString *b64 = [didBytes base64EncodedStringWithOptions:0];
			if (b64.length > 0) {
				local_user_hash = b64.UTF8String;
			} else {
				uint8_t lu_raw[32];
				arc4random_buf(lu_raw, sizeof(lu_raw));
				local_user_hash = bytes_to_hex(lu_raw, sizeof(lu_raw), true);
			}
			routing_info = RW_ANI_DEFAULT_RINFO;
		}
		if (!rw_ani_serial_is_valid(serial_number.c_str(), serial_number.size())) {
			serial_number = generate_synthetic_serial();
		}
		if (store_guid.empty()) {
			uint8_t g_raw[6];
			arc4random_buf(g_raw, sizeof(g_raw));
			store_guid = bytes_to_hex(g_raw, sizeof(g_raw), true);
		}
	}

	bool save_meta_locked(void) const {
		NSMutableDictionary *d = [@{
			@"hw_hex": rw_safe_nsstr(bytes_to_hex(hw.data(), hw.size(), false).c_str(), @""),
			@"device_id": rw_safe_nsstr(device_id.c_str(), @""),
			@"local_user_hash": rw_safe_nsstr(local_user_hash.c_str(), @""),
			@"store_guid": rw_safe_nsstr(store_guid.c_str(), @""),
			@"rinfo": rw_safe_nsstr(routing_info.c_str(), @RW_ANI_DEFAULT_RINFO),
		} mutableCopy];
		if (rw_ani_serial_is_valid(serial_number.c_str(), serial_number.size())) {
			d[@"serial_number"] = rw_safe_nsstr(serial_number.c_str(), @"");
		}
		NSData *json = [NSJSONSerialization dataWithJSONObject:d options:0 error:nil];
		if (!json.length) return false;
		return atomic_write_file(meta_path(), json.bytes, json.length, 0600);
	}

	void load_from_disk_locked(void) {
		std::vector<uint8_t> mb;
		if (!read_whole_file(meta_path(), mb, 16384u)) {
			return;
		}
		id obj = [NSJSONSerialization JSONObjectWithData:[NSData dataWithBytes:mb.data() length:mb.size()] options:0 error:nil];
		if (![obj isKindOfClass:[NSDictionary class]]) return;
		NSDictionary *d = (NSDictionary *)obj;
		NSString *hwHex = d[@"hw_hex"];
		NSString *devId = d[@"device_id"];
		NSString *lu = d[@"local_user_hash"];
		NSString *sn = d[@"serial_number"];
		NSString *sg = d[@"store_guid"];
		NSString *ri = d[@"rinfo"];
		if (![hwHex isKindOfClass:[NSString class]] || ![devId isKindOfClass:[NSString class]] ||
		    ![lu isKindOfClass:[NSString class]]) {
			return;
		}
		apple_auth::HardwareId parsed_hw{};
		if (!hex_to_bytes(hwHex.UTF8String, parsed_hw.data(), parsed_hw.size())) return;
		hw = parsed_hw;
		device_id = devId.UTF8String;
		local_user_hash = lu.UTF8String;
		if ([sn isKindOfClass:[NSString class]] && sn.UTF8String != NULL &&
		    rw_ani_serial_is_valid(sn.UTF8String, strlen(sn.UTF8String))) {
			serial_number = sn.UTF8String;
		}
		if ([sg isKindOfClass:[NSString class]] && sg.length > 0) {
			store_guid = sg.UTF8String;
		}
		if ([ri isKindOfClass:[NSString class]] && ri.length > 0) {
			routing_info = ri.UTF8String;
		}

		std::vector<uint8_t> pb;
		if (read_whole_file(prof_path(), pb, 65536u)) {
			try {
				auto p = apple_auth::Profile::import_file(
				    apple_auth::ByteView(pb.data(), pb.size()), hw, RW_ANI_PROFILE_NAME);
				rw_ani_platform_t loaded_plat = platform_of_profile(p);
				profile = std::make_unique<apple_auth::Profile>(std::move(p));
				fprintf(stderr, "[redwood_anisetted] loaded persisted ADI profile (%zu B, plat=%s, rinfo=%s)\n",
				    pb.size(), rw_ani_platform_name(loaded_plat), routing_info.c_str());
			} catch (const std::exception &e) {
				fprintf(stderr, "[redwood_anisetted] persisted profile invalid (%s), will re-provision on demand\n", e.what());
				profile.reset();
			}
		}

		std::vector<uint8_t> spb;
		if (read_whole_file(store_prof_path(), spb, 65536u)) {
			try {
				auto sp = apple_auth::Profile::import_file(
				    apple_auth::ByteView(spb.data(), spb.size()), hw, RW_ANI_STORE_PROF_NAME);
				store_profile = std::make_unique<apple_auth::Profile>(std::move(sp));
				fprintf(stderr, "[redwood_anisetted] loaded persisted Store AMD profile (%zu B)\n", spb.size());
			} catch (const std::exception &e) {
				fprintf(stderr, "[redwood_anisetted] persisted Store profile invalid (%s), will re-provision on demand\n", e.what());
				store_profile.reset();
			}
		}
	}

	bool provision_locked(bool force_reset, int plat_override = 0) {
		if (force_reset) {
			profile.reset();
			unlink(prof_path().c_str());
			rw_ani_backoff_on_success(&gsa_backoff);
		}
		if (profile) return true;
		int64_t now_ms = rw_ani_monotonic_ms();
		if (!force_reset && rw_ani_backoff_is_open(&gsa_backoff, now_ms)) {
			return false;
		}

		(void)mkdir("/private/var/hakios_sapd", 0755);
		(void)mkdir(state_dir.c_str(), 0700);
		(void)chmod(state_dir.c_str(), 0700);
		ensure_identity_locked();

		rw_ani_platform_t target_plat = configured_platform();
		if (plat_override == RW_ANI_PLAT_MAC || plat_override == RW_ANI_PLAT_IPHONE) {
			target_plat = (rw_ani_platform_t)plat_override;
		}
		if (force_reset && target_plat == RW_ANI_PLAT_IPHONE && local_user_hash.size() == 64u && !device_id.empty()) {
			NSData *didBytes = [NSData dataWithBytes:device_id.data() length:device_id.size()];
			NSString *b64 = [didBytes base64EncodedStringWithOptions:0];
			if (b64.length > 0) {
				local_user_hash = b64.UTF8String;
			}
		}
		const char *ci_str = rw_ani_client_info_for_platform(target_plat);
		apple_auth::ProfilePlatform aa_plat = (target_plat == RW_ANI_PLAT_IPHONE)
		    ? apple_auth::ProfilePlatform::iphone
		    : apple_auth::ProfilePlatform::mac;

		NSMutableDictionary *hdrs = [@{
			@"User-Agent": (target_plat == RW_ANI_PLAT_IPHONE) ? @"akd/1.0" : @RW_ANI_PROV_USER_AGENT,
			@"Content-Type": @"application/x-www-form-urlencoded",
			@"X-Mme-Device-Id": rw_safe_nsstr(device_id.c_str(), @""),
			@"X-Apple-I-MD-LU": rw_safe_nsstr(local_user_hash.c_str(), @""),
			@"X-MMe-Client-Info": rw_safe_nsstr(ci_str, @RW_ANI_PROV_CLIENT_INFO_MAC),
			@"X-Apple-Client-App-Name": (target_plat == RW_ANI_PLAT_IPHONE) ? @"akd" : @RW_ANI_PROV_APP_NAME,
			@"X-Apple-I-Client-Time": rw_safe_nsstr(iso_utc_now().c_str(), @""),
			@"X-Apple-I-TimeZone": @"UTC",
		} mutableCopy];
		if (target_plat == RW_ANI_PLAT_IPHONE) {
			hdrs[@"X-Apple-I-Locale"] = @"en_US";
		} else {
			hdrs[@"X-Apple-Locale"] = @"en_US";
		}
		if (rw_ani_serial_is_valid(serial_number.c_str(), serial_number.size())) {
			hdrs[@"X-Apple-I-SRL-NO"] = rw_safe_nsstr(serial_number.c_str(), @"");
		}

		long st = 0;
		NSData *bagData = https_apple_ipv4(@"GET", @"https://gsa.apple.com/grandslam/GsService2/lookup", hdrs, nil, &st);
		if (st != 200 || !bagData.length) {
			int64_t dms = rw_ani_backoff_on_failure(&gsa_backoff, rw_ani_monotonic_ms(), 2000LL, 30000LL);
			ani_console_log("[redwood_anisetted] lookup failed http=%ld (backoff=%lldms)\n", st, (long long)dms);
			return false;
		}
		NSDictionary *bagPl = [NSPropertyListSerialization propertyListWithData:bagData options:0 format:NULL error:nil];
		NSDictionary *urls = [bagPl isKindOfClass:[NSDictionary class]] ? bagPl[@"urls"] : nil;
		NSString *startUrl = [urls isKindOfClass:[NSDictionary class]] ? urls[@"midStartProvisioning"] : nil;
		NSString *endUrl = [urls isKindOfClass:[NSDictionary class]] ? urls[@"midFinishProvisioning"] : nil;
		if (![startUrl isKindOfClass:[NSString class]] || !startUrl.length ||
		    ![endUrl isKindOfClass:[NSString class]] || !endUrl.length) {
			(void)rw_ani_backoff_on_failure(&gsa_backoff, rw_ani_monotonic_ms(), 2000LL, 30000LL);
			ani_console_log("[redwood_anisetted] lookup missing provisioning URLs\n");
			return false;
		}

		hdrs[@"X-Apple-I-Client-Time"] = rw_safe_nsstr(iso_utc_now().c_str(), @"");
		NSString *startXml = @"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
		    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
		    "<plist version=\"1.0\"><dict><key>Header</key><dict/><key>Request</key><dict/></dict></plist>";
		NSData *spimResp = https_apple_ipv4(@"POST", startUrl, hdrs, [startXml dataUsingEncoding:NSUTF8StringEncoding], &st);
		if (st != 200 || !spimResp.length) {
			(void)rw_ani_backoff_on_failure(&gsa_backoff, rw_ani_monotonic_ms(), 2000LL, 30000LL);
			ani_console_log("[redwood_anisetted] midStartProvisioning failed http=%ld\n", st);
			return false;
		}
		NSDictionary *spimPl = [NSPropertyListSerialization propertyListWithData:spimResp options:0 format:NULL error:nil];
		NSDictionary *spimRespDict = [spimPl isKindOfClass:[NSDictionary class]] ? spimPl[@"Response"] : nil;
		NSString *spimB64 = [spimRespDict isKindOfClass:[NSDictionary class]] ? spimRespDict[@"spim"] : nil;
		NSData *spim = [spimB64 isKindOfClass:[NSString class]] ? [[NSData alloc] initWithBase64EncodedString:spimB64 options:0] : nil;
		if (!spim.length) {
			(void)rw_ani_backoff_on_failure(&gsa_backoff, rw_ani_monotonic_ms(), 2000LL, 30000LL);
			NSDictionary *stDict = [spimRespDict isKindOfClass:[NSDictionary class]] ? spimRespDict[@"Status"] : nil;
			ani_console_log("[redwood_anisetted] missing spim (ec=%s em=%s)\n",
			    [stDict isKindOfClass:[NSDictionary class]] && stDict[@"ec"] ? [stDict[@"ec"] description].UTF8String : "?",
			    [stDict isKindOfClass:[NSDictionary class]] && stDict[@"em"] ? [stDict[@"em"] description].UTF8String : "?");
			return false;
		}

		try {
			apple_auth::ProvisioningSession ps(
			    apple_auth::ByteView((const uint8_t *)spim.bytes, spim.length),
			    hw, (uint32_t)time(NULL), aa_plat);
			std::string cpimB64 = apple_auth::base64(ps.request());

			hdrs[@"X-Apple-I-Client-Time"] = rw_safe_nsstr(iso_utc_now().c_str(), @"");
			NSString *endXml = [NSString stringWithFormat:
			    @"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
			    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
			    "<plist version=\"1.0\"><dict><key>Header</key><dict/><key>Request</key><dict>"
			    "<key>cpim</key><string>%s</string></dict></dict></plist>", cpimB64.c_str()];
			NSData *endResp = https_apple_ipv4(@"POST", endUrl, hdrs, [endXml dataUsingEncoding:NSUTF8StringEncoding], &st);
			if (st != 200 || !endResp.length) {
				(void)rw_ani_backoff_on_failure(&gsa_backoff, rw_ani_monotonic_ms(), 2000LL, 30000LL);
				ani_console_log("[redwood_anisetted] midFinishProvisioning failed http=%ld\n", st);
				return false;
			}
			NSDictionary *endPl = [NSPropertyListSerialization propertyListWithData:endResp options:0 format:NULL error:nil];
			NSDictionary *er = [endPl isKindOfClass:[NSDictionary class]] ? endPl[@"Response"] : nil;
			NSString *ptmB64 = [er isKindOfClass:[NSDictionary class]] ? er[@"ptm"] : nil;
			NSString *tkB64 = [er isKindOfClass:[NSDictionary class]] ? er[@"tk"] : nil;
			NSString *ri = [er isKindOfClass:[NSDictionary class]] ? er[@"X-Apple-I-MD-RINFO"] : nil;
			NSData *ptm = [ptmB64 isKindOfClass:[NSString class]] ? [[NSData alloc] initWithBase64EncodedString:ptmB64 options:0] : nil;
			NSData *tk = [tkB64 isKindOfClass:[NSString class]] ? [[NSData alloc] initWithBase64EncodedString:tkB64 options:0] : nil;
			if (!ptm.length || tk.length != 16) {
				(void)rw_ani_backoff_on_failure(&gsa_backoff, rw_ani_monotonic_ms(), 2000LL, 30000LL);
				NSDictionary *estDict = [er isKindOfClass:[NSDictionary class]] ? er[@"Status"] : nil;
				ani_console_log("[redwood_anisetted] invalid ptm/tk (ec=%s em=%s)\n",
				    [estDict isKindOfClass:[NSDictionary class]] && estDict[@"ec"] ? [estDict[@"ec"] description].UTF8String : "?",
				    [estDict isKindOfClass:[NSDictionary class]] && estDict[@"em"] ? [estDict[@"em"] description].UTF8String : "?");
				return false;
			}

			apple_auth::Block tkBlk{};
			memcpy(tkBlk.data(), tk.bytes, 16);
			auto p = ps.finish(apple_auth::ByteView((const uint8_t *)ptm.bytes, ptm.length), tkBlk);
			auto blob = p.export_file(hw, RW_ANI_PROFILE_NAME);

			if ([ri isKindOfClass:[NSString class]] && ri.length > 0) {
				routing_info = ri.UTF8String;
			} else {
				routing_info = RW_ANI_DEFAULT_RINFO;
			}
			(void)save_meta_locked();
			(void)atomic_write_file(prof_path(), blob.data(), blob.size(), 0600);
			profile = std::make_unique<apple_auth::Profile>(std::move(p));
			last_reprov_ok_ms = rw_ani_monotonic_ms();
			last_reprov_plat = (int)target_plat;
			rw_ani_backoff_on_success(&gsa_backoff);
			ani_console_log("[redwood_anisetted] provisioned OK (plat=%s, blob=%zu B, rinfo=%s)\n",
			    rw_ani_platform_name(target_plat), blob.size(), routing_info.c_str());
			return true;
		} catch (const std::exception &e) {
			(void)rw_ani_backoff_on_failure(&gsa_backoff, rw_ani_monotonic_ms(), 2000LL, 30000LL);
			ani_console_log("[redwood_anisetted] provision exception: %s\n", e.what());
			return false;
		}
	}

	std::string build_identity_json(void) {
		pthread_mutex_lock(&mu);
		bool had_guid = !store_guid.empty();
		bool had_dev = !device_id.empty();
		ensure_identity_locked();
		if (!had_guid || !had_dev) {
			(void)mkdir("/private/var/hakios_sapd", 0755);
			(void)mkdir(state_dir.c_str(), 0700);
			(void)chmod(state_dir.c_str(), 0700);
			(void)save_meta_locked();
		}
		NSDictionary *d = @{
			@"store_guid": rw_safe_nsstr(store_guid.c_str(), @""),
			@"serial": rw_safe_nsstr(serial_number.c_str(), @""),
		};
		pthread_mutex_unlock(&mu);
		NSData *json = [NSJSONSerialization dataWithJSONObject:d options:0 error:nil];
		return json.length ? std::string((const char *)json.bytes, json.length) : "{}";
	}

	/*
	 * In-place ADI resynchronization (apple-auth v0.1.7 Profile::synchronize + midSyncMachine)
	 * for GrandSlam ec=-22421 / hsc=434 without rotating or deleting the existing ADI profile.
	 */
	int synchronize_machine_json(const std::vector<uint8_t> &sim, std::string &out_json) {
		out_json.clear();
		if (sim.size() != 32u || sim[0] != 0u || sim[1] != 0u || sim[2] != 0u || sim[3] != 4u) {
			out_json = "{\"status\":\"error\",\"error\":\"invalid_sim\"}";
			return 400;
		}
		std::string srm_b64;
		std::string mid_b64;
		std::string rinfo_snap;
		std::string dev_snap;
		std::string lu_snap;
		std::string srl_snap;
		rw_ani_platform_t active_plat = RW_ANI_PLAT_IPHONE;

		pthread_mutex_lock(&mu);
		int64_t now_ms = rw_ani_monotonic_ms();
		if (last_sync_ok_ms > 0LL && (now_ms - last_sync_ok_ms) < 5000LL && profile) {
			rinfo_snap = routing_info;
			pthread_mutex_unlock(&mu);
			out_json = std::string("{\"status\":\"synced\",\"coalesced\":true,\"rinfo\":\"") + rinfo_snap + "\"}";
			return 200;
		}
		if (!provision_locked(false) || !profile) {
			pthread_mutex_unlock(&mu);
			out_json = "{\"status\":\"error\",\"error\":\"not_provisioned\"}";
			return 503;
		}
		try {
			auto srm = profile->synchronize(
			    apple_auth::ByteView(sim.data(), sim.size()), (uint32_t)time(NULL));
			srm_b64 = apple_auth::base64(srm);
			mid_b64 = profile->machine_id_header();
			active_plat = platform_of_profile(*profile);
			rinfo_snap = routing_info;
			dev_snap = device_id;
			lu_snap = local_user_hash;
			srl_snap = serial_number;
		} catch (const std::exception &e) {
			pthread_mutex_unlock(&mu);
			ani_console_log("[redwood_anisetted] sync SRM error: %s\n", e.what());
			out_json = "{\"status\":\"error\",\"error\":\"srm_failed\"}";
			return 500;
		}
		pthread_mutex_unlock(&mu);

		const char *ci_str = rw_ani_client_info_for_platform(active_plat);
		NSMutableDictionary *hdrs = [@{
			@"User-Agent": (active_plat == RW_ANI_PLAT_IPHONE) ? @"akd/1.0" : @RW_ANI_PROV_USER_AGENT,
			@"Content-Type": @"application/x-www-form-urlencoded",
			@"X-Mme-Device-Id": rw_safe_nsstr(dev_snap.c_str(), @""),
			@"X-Apple-I-MD-LU": rw_safe_nsstr(lu_snap.c_str(), @""),
			@"X-MMe-Client-Info": rw_safe_nsstr(ci_str, @RW_ANI_PROV_CLIENT_INFO_MAC),
			@"X-Apple-Client-App-Name": (active_plat == RW_ANI_PLAT_IPHONE) ? @"akd" : @RW_ANI_PROV_APP_NAME,
			@"X-Apple-I-Client-Time": rw_safe_nsstr(iso_utc_now().c_str(), @""),
			@"X-Apple-I-TimeZone": @"UTC",
		} mutableCopy];
		if (active_plat == RW_ANI_PLAT_IPHONE) {
			hdrs[@"X-Apple-I-Locale"] = @"en_US";
		} else {
			hdrs[@"X-Apple-Locale"] = @"en_US";
		}
		if (rw_ani_serial_is_valid(srl_snap.c_str(), srl_snap.size())) {
			hdrs[@"X-Apple-I-SRL-NO"] = rw_safe_nsstr(srl_snap.c_str(), @"");
		}

		long st = 0;
		NSData *bagData = https_apple_ipv4(@"GET", @"https://gsa.apple.com/grandslam/GsService2/lookup", hdrs, nil, &st);
		if (st != 200 || !bagData.length) {
			ani_console_log("[redwood_anisetted] sync lookup failed http=%ld\n", st);
			out_json = "{\"status\":\"error\",\"error\":\"lookup_failed\"}";
			return 503;
		}
		NSDictionary *bagPl = [NSPropertyListSerialization propertyListWithData:bagData options:0 format:NULL error:nil];
		NSDictionary *urls = [bagPl isKindOfClass:[NSDictionary class]] ? bagPl[@"urls"] : nil;
		NSString *syncUrl = [urls isKindOfClass:[NSDictionary class]] ? urls[@"midSyncMachine"] : nil;
		if (![syncUrl isKindOfClass:[NSString class]] || !syncUrl.length) {
			ani_console_log("[redwood_anisetted] sync missing midSyncMachine URL\n");
			out_json = "{\"status\":\"error\",\"error\":\"no_sync_url\"}";
			return 503;
		}

		hdrs[@"X-Apple-I-Client-Time"] = rw_safe_nsstr(iso_utc_now().c_str(), @"");
		NSDictionary *reqPl = @{
			@"Header": @{},
			@"Request": @{
				@"srm": rw_safe_nsstr(srm_b64.c_str(), @""),
				@"X-Apple-I-MD-M": rw_safe_nsstr(mid_b64.c_str(), @""),
				@"X-Apple-I-MD-RINFO": rw_safe_nsstr(rinfo_snap.c_str(), @RW_ANI_DEFAULT_RINFO),
			},
		};
		NSData *bodyData = [NSPropertyListSerialization dataWithPropertyList:reqPl
		    format:NSPropertyListXMLFormat_v1_0 options:0 error:nil];
		if (!bodyData.length) {
			out_json = "{\"status\":\"error\",\"error\":\"plist_encode_failed\"}";
			return 500;
		}
		NSData *respData = https_apple_ipv4(@"POST", syncUrl, hdrs, bodyData, &st);
		if (st != 200 || !respData.length) {
			ani_console_log("[redwood_anisetted] midSyncMachine failed http=%ld\n", st);
			out_json = "{\"status\":\"error\",\"error\":\"sync_http_failed\"}";
			return 503;
		}
		NSDictionary *respPl = [NSPropertyListSerialization propertyListWithData:respData options:0 format:NULL error:nil];
		NSDictionary *respDict = [respPl isKindOfClass:[NSDictionary class]] ? respPl[@"Response"] : nil;
		NSDictionary *stDict = [respDict isKindOfClass:[NSDictionary class]] ? respDict[@"Status"] : nil;
		long long ec = -1;
		if ([stDict isKindOfClass:[NSDictionary class]] && [stDict[@"ec"] respondsToSelector:@selector(longLongValue)]) {
			ec = [stDict[@"ec"] longLongValue];
		}
		if (ec != 0) {
			ani_console_log("[redwood_anisetted] midSyncMachine rejected ec=%lld\n", ec);
			char ebuf[96];
			snprintf(ebuf, sizeof(ebuf), "{\"status\":\"error\",\"error\":\"sync_rejected\",\"ec\":%lld}", ec);
			out_json = ebuf;
			return 502;
		}
		id riObj = respDict[@"X-Apple-I-MD-RINFO"];
		std::string new_ri;
		if ([riObj isKindOfClass:[NSString class]] && [(NSString *)riObj length] > 0) {
			const char *rs = [(NSString *)riObj UTF8String];
			bool all_digits = (rs != NULL && rs[0] != '\0');
			for (size_t i = 0u; all_digits && rs[i] != '\0'; i++) {
				if (rs[i] < '0' || rs[i] > '9') all_digits = false;
			}
			if (all_digits) new_ri = rs;
		} else if ([riObj respondsToSelector:@selector(longLongValue)]) {
			long long rv = [riObj longLongValue];
			if (rv >= 0) new_ri = std::to_string(rv);
		}
		pthread_mutex_lock(&mu);
		if (!new_ri.empty() && new_ri != routing_info) {
			routing_info = new_ri;
			(void)save_meta_locked();
		}
		rinfo_snap = routing_info;
		last_sync_ok_ms = rw_ani_monotonic_ms();
		pthread_mutex_unlock(&mu);
		ani_console_log("[redwood_anisetted] midSyncMachine OK (in-place, rinfo=%s)\n", rinfo_snap.c_str());
		out_json = std::string("{\"status\":\"synced\",\"rinfo\":\"") + rinfo_snap + "\"}";
		return 200;
	}

	std::string build_headers_json(bool force_reprovision, int plat_override = 0, int64_t coalesce_ms = 0LL) {
		pthread_mutex_lock(&mu);
		bool eff_force = force_reprovision;
		if (eff_force && coalesce_ms > 0LL && profile && last_reprov_ok_ms > 0LL) {
			int64_t now_ms = rw_ani_monotonic_ms();
			bool plat_match = (plat_override == 0 || plat_override == (int)platform_of_profile(*profile));
			if (plat_match && now_ms >= last_reprov_ok_ms && (now_ms - last_reprov_ok_ms) < coalesce_ms) {
				eff_force = false;
			}
		}
		bool ok = provision_locked(eff_force, plat_override);
		std::string out;
		if (ok && profile) {
			try {
				rw_ani_platform_t active_plat = platform_of_profile(*profile);
				const char *ci_str = rw_ani_client_info_for_platform(active_plat);
				std::string mid = profile->machine_id_header();
				std::string otp = profile->otp_header(apple_auth::time_counter(time(NULL)));
				std::string now = iso_utc_now();
				NSMutableDictionary *d = [@{
					@"X-Apple-I-MD": rw_safe_nsstr(otp.c_str(), @""),
					@"X-Apple-I-MD-M": rw_safe_nsstr(mid.c_str(), @""),
					@"X-Apple-I-MD-RINFO": rw_safe_nsstr(routing_info.c_str(), @RW_ANI_DEFAULT_RINFO),
					@"X-Apple-I-MD-LU": rw_safe_nsstr(local_user_hash.c_str(), @""),
					@"X-Apple-I-Client-Time": rw_safe_nsstr(now.c_str(), @""),
					@"X-Apple-I-TimeZone": @"UTC",
					@"X-Apple-Locale": @"en_US",
					@"X-Redwood-GSA-Client-Info": rw_safe_nsstr(ci_str, @RW_ANI_PROV_CLIENT_INFO_MAC),
					@"X-Redwood-GSA-Device-Id": rw_safe_nsstr(device_id.c_str(), @""),
					@"X-Redwood-ADI-Platform": rw_safe_nsstr(rw_ani_platform_name(active_plat), @"mac"),
				} mutableCopy];
				if (active_plat == RW_ANI_PLAT_IPHONE) {
					d[@"X-Apple-I-Locale"] = @"en_US";
				}
				if (rw_ani_serial_is_valid(serial_number.c_str(), serial_number.size())) {
					d[@"X-Apple-I-SRL-NO"] = rw_safe_nsstr(serial_number.c_str(), @"");
				}
				NSData *json = [NSJSONSerialization dataWithJSONObject:d options:0 error:nil];
				if (json.length) {
					out.assign((const char *)json.bytes, json.length);
				}
			} catch (const std::exception &e) {
				ani_console_log("[redwood_anisetted] otp error: %s\n", e.what());
			}
		}
		pthread_mutex_unlock(&mu);
		return out;
	}

	std::string build_login_code_json(void) {
		pthread_mutex_lock(&mu);
		bool ok = provision_locked(false);
		std::string out;
		if (ok && profile) {
			try {
				int64_t now = (int64_t)time(NULL);
				if (now < 0LL) now = 0LL;
				uint32_t ctr = apple_auth::time_counter(now);
				uint32_t ttl = rw_ani_login_code_ttl_sec(now);
				apple_auth::Block otp16 = profile->otp(ctr);
				apple_auth::MachineId mid60 = profile->machine_id();
				uint32_t code = 0u;
				bool derived = rw_ani_derive_login_code(otp16.data(), mid60.data(), &code);
				volatile uint8_t *votp = otp16.data();
				for (size_t i = 0u; i < otp16.size(); i++) votp[i] = 0u;
				if (derived) {
					const char *aplat = rw_ani_platform_name(platform_of_profile(*profile));
					char buf[160];
					int n = snprintf(buf, sizeof(buf),
					    "{\"code\":%u,\"counter\":%u,\"ttl\":%u,\"adi_platform\":\"%s\"}",
					    code, ctr, ttl, aplat);
					if (n > 0 && (size_t)n < sizeof(buf)) {
						out.assign(buf, (size_t)n);
					}
				}
			} catch (const std::exception &e) {
				fprintf(stderr, "[redwood_anisetted] login_code error: %s\n", e.what());
			}
		}
		pthread_mutex_unlock(&mu);
		return out;
	}

	bool provision_store_locked(bool force_reset) {
		if (force_reset) {
			store_profile.reset();
			unlink(store_prof_path().c_str());
			rw_ani_backoff_on_success(&store_backoff);
		}
		if (store_profile) return true;
		int64_t now_ms = rw_ani_monotonic_ms();
		if (!force_reset && rw_ani_backoff_is_open(&store_backoff, now_ms)) {
			return false;
		}

		(void)mkdir("/private/var/hakios_sapd", 0755);
		(void)mkdir(state_dir.c_str(), 0700);
		(void)chmod(state_dir.c_str(), 0700);
		ensure_identity_locked();

		NSMutableDictionary *hdrs = [@{
			@"User-Agent": @RW_ANI_PROV_USER_AGENT,
			@"Content-Type": @"application/x-www-form-urlencoded",
			@"X-Mme-Device-Id": rw_safe_nsstr(device_id.c_str(), @""),
			@"X-Apple-I-MD-LU": rw_safe_nsstr(local_user_hash.c_str(), @""),
			@"X-MMe-Client-Info": @RW_ANI_PROV_CLIENT_INFO,
			@"X-Apple-Client-App-Name": @RW_ANI_PROV_APP_NAME,
			@"X-Apple-I-Client-Time": rw_safe_nsstr(iso_utc_now().c_str(), @""),
			@"X-Apple-I-TimeZone": @"UTC",
			@"X-Apple-Locale": @"en_US",
		} mutableCopy];

		long st = 0;
		NSData *bagData = https_apple_ipv4(@"GET", @"https://gsa.apple.com/grandslam/GsService2/lookup", hdrs, nil, &st);
		if (st != 200 || !bagData.length) {
			int64_t dms = rw_ani_backoff_on_failure(&store_backoff, rw_ani_monotonic_ms(), 2000LL, 30000LL);
			fprintf(stderr, "[redwood_anisetted] store lookup failed http=%ld (backoff=%lldms)\n", st, (long long)dms);
			return false;
		}
		NSDictionary *bagPl = [NSPropertyListSerialization propertyListWithData:bagData options:0 format:NULL error:nil];
		NSDictionary *urls = [bagPl isKindOfClass:[NSDictionary class]] ? bagPl[@"urls"] : nil;
		NSString *startUrl = [urls isKindOfClass:[NSDictionary class]] ? urls[@"midStartProvisioning"] : nil;
		if (![startUrl isKindOfClass:[NSString class]] || !startUrl.length) {
			(void)rw_ani_backoff_on_failure(&store_backoff, rw_ani_monotonic_ms(), 2000LL, 30000LL);
			return false;
		}

		hdrs[@"X-Apple-I-Client-Time"] = rw_safe_nsstr(iso_utc_now().c_str(), @"");
		NSString *startXml = @"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
		    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
		    "<plist version=\"1.0\"><dict><key>Header</key><dict/><key>Request</key><dict/></dict></plist>";
		NSData *spimResp = https_apple_ipv4(@"POST", startUrl, hdrs, [startXml dataUsingEncoding:NSUTF8StringEncoding], &st);
		if (st != 200 || !spimResp.length) {
			(void)rw_ani_backoff_on_failure(&store_backoff, rw_ani_monotonic_ms(), 2000LL, 30000LL);
			fprintf(stderr, "[redwood_anisetted] store midStartProvisioning failed http=%ld\n", st);
			return false;
		}
		NSDictionary *spimPl = [NSPropertyListSerialization propertyListWithData:spimResp options:0 format:NULL error:nil];
		NSDictionary *spimRespDict = [spimPl isKindOfClass:[NSDictionary class]] ? spimPl[@"Response"] : nil;
		NSString *spimB64 = [spimRespDict isKindOfClass:[NSDictionary class]] ? spimRespDict[@"spim"] : nil;
		NSData *spim = [spimB64 isKindOfClass:[NSString class]] ? [[NSData alloc] initWithBase64EncodedString:spimB64 options:0] : nil;
		if (!spim.length) {
			(void)rw_ani_backoff_on_failure(&store_backoff, rw_ani_monotonic_ms(), 2000LL, 30000LL);
			return false;
		}

		try {
			apple_auth::ProvisioningSession ps(
			    apple_auth::ByteView((const uint8_t *)spim.bytes, spim.length),
			    hw, (uint32_t)time(NULL), apple_auth::ProfileKind::store);
			std::string cpimB64 = apple_auth::base64(ps.request());

			NSDictionary *storeHdrs = @{
				@"User-Agent": @RW_ANI_STORE_USER_AGENT,
				@"Content-Type": @"application/x-apple-plist",
				@"Accept-Language": @"en-US",
			};
			NSString *endXml = [NSString stringWithFormat:
			    @"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
			    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
			    "<plist version=\"1.0\"><dict>"
			    "<key>clientData</key><string>%s</string>"
			    "<key>guid</key><string>%s</string>"
			    "</dict></plist>", cpimB64.c_str(), store_guid.c_str()];
			NSData *endResp = https_apple_ipv4(@"POST", @RW_ANI_STORE_FINISH_URL, storeHdrs,
			    [endXml dataUsingEncoding:NSUTF8StringEncoding], &st);
			if (st != 200 || !endResp.length) {
				(void)rw_ani_backoff_on_failure(&store_backoff, rw_ani_monotonic_ms(), 2000LL, 30000LL);
				fprintf(stderr, "[redwood_anisetted] store amd-finish-provisioning failed http=%ld\n", st);
				return false;
			}
			NSDictionary *endPl = [NSPropertyListSerialization propertyListWithData:endResp options:0 format:NULL error:nil];
			NSString *siB64 = [endPl isKindOfClass:[NSDictionary class]] ? endPl[@"settingInfo"] : nil;
			NSString *tkB64 = [endPl isKindOfClass:[NSDictionary class]] ? endPl[@"transportKey"] : nil;
			NSData *si = [siB64 isKindOfClass:[NSString class]] ? [[NSData alloc] initWithBase64EncodedString:siB64 options:0] : nil;
			NSData *tk = [tkB64 isKindOfClass:[NSString class]] ? [[NSData alloc] initWithBase64EncodedString:tkB64 options:0] : nil;
			if (!si.length || tk.length != 16) {
				(void)rw_ani_backoff_on_failure(&store_backoff, rw_ani_monotonic_ms(), 2000LL, 30000LL);
				fprintf(stderr, "[redwood_anisetted] store invalid settingInfo/transportKey\n");
				return false;
			}

			apple_auth::Block tkBlk{};
			memcpy(tkBlk.data(), tk.bytes, 16);
			auto p = ps.finish(apple_auth::ByteView((const uint8_t *)si.bytes, si.length), tkBlk);
			auto blob = p.export_file(hw, RW_ANI_STORE_PROF_NAME);
			(void)save_meta_locked();
			(void)atomic_write_file(store_prof_path(), blob.data(), blob.size(), 0600);
			store_profile = std::make_unique<apple_auth::Profile>(std::move(p));
			rw_ani_backoff_on_success(&store_backoff);
			ani_console_log("[redwood_anisetted] provisioned Store AMD OK (blob=%zu B)\n", blob.size());
			return true;
		} catch (const std::exception &e) {
			(void)rw_ani_backoff_on_failure(&store_backoff, rw_ani_monotonic_ms(), 2000LL, 30000LL);
			ani_console_log("[redwood_anisetted] store provision exception: %s\n", e.what());
			return false;
		}
	}

	std::string build_store_headers_json(bool force_reprovision) {
		pthread_mutex_lock(&mu);
		bool ok = provision_store_locked(force_reprovision);
		std::string out;
		if (ok && store_profile) {
			try {
				std::string mid = store_profile->machine_id_header();
				std::string otp = store_profile->otp_header(apple_auth::time_counter(time(NULL)));
				NSDictionary *d = @{
					@"X-Apple-AMD": rw_safe_nsstr(otp.c_str(), @""),
					@"X-Apple-AMD-M": rw_safe_nsstr(mid.c_str(), @""),
					@"X-Apple-AMD-RINFO": rw_safe_nsstr(routing_info.c_str(), @RW_ANI_DEFAULT_RINFO),
				};
				NSData *json = [NSJSONSerialization dataWithJSONObject:d options:0 error:nil];
				if (json.length) {
					out.assign((const char *)json.bytes, json.length);
				}
			} catch (const std::exception &e) {
				fprintf(stderr, "[redwood_anisetted] store otp error: %s\n", e.what());
			}
		}
		pthread_mutex_unlock(&mu);
		return out;
	}

	std::string build_kbsync_json(uint64_t dsid, const std::string &hw_hex_opt) {
		if (dsid == 0ULL) return "";
		std::string guid_hex;
		pthread_mutex_lock(&mu);
		bool had_guid = !store_guid.empty();
		ensure_identity_locked();
		if (!had_guid) {
			(void)mkdir("/private/var/hakios_sapd", 0755);
			(void)mkdir(state_dir.c_str(), 0700);
			(void)chmod(state_dir.c_str(), 0700);
			(void)save_meta_locked();
		}
		guid_hex = store_guid;
		pthread_mutex_unlock(&mu);

		std::vector<uint8_t> hw_bytes;
		std::string used_hex;
		if (hw_hex_opt.size() == 12u || hw_hex_opt.size() == 40u) {
			hw_bytes.resize(hw_hex_opt.size() / 2u);
			if (hex_to_bytes(hw_hex_opt.c_str(), hw_bytes.data(), hw_bytes.size())) {
				used_hex = hw_hex_opt;
			} else {
				hw_bytes.clear();
			}
		}
		if (hw_bytes.empty()) {
			hw_bytes.resize(6u);
			if (!hex_to_bytes(guid_hex.c_str(), hw_bytes.data(), 6u)) {
				return "";
			}
			used_hex = guid_hex;
		}
		try {
			auto pkt = apple_auth::generate_kbsync(dsid, apple_auth::ByteView(hw_bytes.data(), hw_bytes.size()));
			std::string b64 = apple_auth::base64(pkt);
			NSDictionary *d = @{
				@"kbsync": rw_safe_nsstr(b64.c_str(), @""),
				@"bytes": @(pkt.size()),
				@"dsid": [NSString stringWithFormat:@"%llu", (unsigned long long)dsid],
				@"guid": rw_safe_nsstr(used_hex.c_str(), @""),
			};
			NSData *json = [NSJSONSerialization dataWithJSONObject:d options:0 error:nil];
			if (json.length) {
				return std::string((const char *)json.bytes, json.length);
			}
		} catch (const std::exception &e) {
			fprintf(stderr, "[redwood_anisetted] kbsync error: %s\n", e.what());
		}
		return "";
	}

	apple_auth::Profile *load_md_profile_locked(uint64_t dsid) {
		if (dsid == 0ULL || dsid == UINT64_MAX || dsid == (UINT64_MAX - 1ULL)) return nullptr;
		auto it = md_profiles.find(dsid);
		if (it != md_profiles.end() && it->second) {
			return it->second.get();
		}
		std::vector<uint8_t> mb;
		if (!read_whole_file(md_prof_path(dsid), mb, 65536u)) {
			return nullptr;
		}
		try {
			auto p = apple_auth::Profile::import_file(
			    apple_auth::ByteView(mb.data(), mb.size()), hw, RW_ANI_STORE_PROF_NAME);
			if (md_profiles.size() >= RW_ANI_MAX_MD_CACHE) {
				md_profiles.erase(md_profiles.begin());
			}
			auto up = std::make_unique<apple_auth::Profile>(std::move(p));
			apple_auth::Profile *raw = up.get();
			md_profiles[dsid] = std::move(up);
			fprintf(stderr, "[redwood_anisetted] loaded persisted MD profile (dsid=%llu, %zu B)\n",
			    (unsigned long long)dsid, mb.size());
			return raw;
		} catch (const std::exception &e) {
			fprintf(stderr, "[redwood_anisetted] persisted MD profile invalid (dsid=%llu: %s)\n",
			    (unsigned long long)dsid, e.what());
			unlink(md_prof_path(dsid).c_str());
			return nullptr;
		}
	}

	int build_md_headers_json(uint64_t dsid, std::string &out_json) {
		out_json.clear();
		pthread_mutex_lock(&mu);
		apple_auth::Profile *p = load_md_profile_locked(dsid);
		if (!p) {
			pthread_mutex_unlock(&mu);
			out_json = "{\"provisioned\":false}";
			return 404;
		}
		int status = 500;
		try {
			std::string mid = p->machine_id_header();
			std::string otp = p->otp_header(apple_auth::time_counter(time(NULL)));
			NSDictionary *d = @{
				@"X-Apple-MD": rw_safe_nsstr(otp.c_str(), @""),
				@"X-Apple-MD-M": rw_safe_nsstr(mid.c_str(), @""),
			};
			NSData *json = [NSJSONSerialization dataWithJSONObject:d options:0 error:nil];
			if (json.length) {
				out_json.assign((const char *)json.bytes, json.length);
				status = 200;
			}
		} catch (const std::exception &e) {
			fprintf(stderr, "[redwood_anisetted] md otp error (dsid=%llu): %s\n",
			    (unsigned long long)dsid, e.what());
			out_json = "{\"error\":\"md_otp_failed\"}";
		}
		pthread_mutex_unlock(&mu);
		return status;
	}

	int start_provisioning_json(uint64_t dsid, bool is_store_amd,
	    const std::vector<uint8_t> &req_body, std::string &out_json) {
		out_json.clear();
		std::vector<uint8_t> spim_bytes;
		if (req_body.empty()) {
			out_json = "{\"error\":\"empty_spim\"}";
			return 400;
		}
		if (req_body[0] == '{') {
			NSData *raw = [NSData dataWithBytes:req_body.data() length:req_body.size()];
			id obj = [NSJSONSerialization JSONObjectWithData:raw options:0 error:nil];
			NSString *b64 = [obj isKindOfClass:[NSDictionary class]] ? ((NSDictionary *)obj)[@"spim"] : nil;
			NSData *dec = [b64 isKindOfClass:[NSString class]]
			    ? [[NSData alloc] initWithBase64EncodedString:b64 options:NSDataBase64DecodingIgnoreUnknownCharacters] : nil;
			if (dec.length == 0) {
				out_json = "{\"error\":\"invalid_spim_json\"}";
				return 400;
			}
			spim_bytes.assign((const uint8_t *)dec.bytes, (const uint8_t *)dec.bytes + dec.length);
		} else {
			spim_bytes = req_body;
		}
		if (spim_bytes.size() < 64u || spim_bytes.size() > 4096u) {
			out_json = "{\"error\":\"invalid_spim_size\"}";
			return 400;
		}

		pthread_mutex_lock(&mu);
		(void)mkdir("/private/var/hakios_sapd", 0755);
		(void)mkdir(state_dir.c_str(), 0700);
		(void)chmod(state_dir.c_str(), 0700);
		bool had_id = !device_id.empty();
		ensure_identity_locked();
		if (!had_id) {
			(void)save_meta_locked();
		}
		int64_t now = (int64_t)time(NULL);
		sweep_prov_locked(now);
		uint64_t eff_dsid = is_store_amd ? UINT64_MAX : dsid;
		int status = 500;
		try {
			auto ps = std::make_unique<apple_auth::ProvisioningSession>(
			    apple_auth::ByteView(spim_bytes.data(), spim_bytes.size()),
			    hw, (uint32_t)now, eff_dsid);
			std::string cpim_b64 = apple_auth::base64(ps->request());
			size_t slot = rw_prov_pick_slot(prov_meta, RW_ANI_MAX_PROV_SESSIONS, now);
			uint32_t sid = rw_prov_next_sid(&next_prov_sid);
			prov_sessions[slot].reset();
			prov_sessions[slot] = std::move(ps);
			prov_meta[slot].session_id = sid;
			prov_meta[slot].dsid = eff_dsid;
			prov_meta[slot].created_at = now;
			prov_meta[slot].is_store_amd = is_store_amd;
			prov_meta[slot].active = true;

			NSDictionary *d = @{
				@"session_id": @(sid),
				@"cpim": rw_safe_nsstr(cpim_b64.c_str(), @""),
			};
			NSData *json = [NSJSONSerialization dataWithJSONObject:d options:0 error:nil];
			if (json.length) {
				out_json.assign((const char *)json.bytes, json.length);
				status = 200;
				fprintf(stderr, "[redwood_anisetted] %s start OK (dsid=%llu sid=%u spim=%zu B)\n",
				    is_store_amd ? "store" : "md", (unsigned long long)eff_dsid, sid, spim_bytes.size());
			}
		} catch (const std::exception &e) {
			fprintf(stderr, "[redwood_anisetted] %s start exception (dsid=%llu): %s\n",
			    is_store_amd ? "store" : "md", (unsigned long long)eff_dsid, e.what());
			NSDictionary *ed = @{
				@"error": @"start_failed",
				@"detail": rw_safe_nsstr(e.what(), @"exception"),
			};
			NSData *ej = [NSJSONSerialization dataWithJSONObject:ed options:0 error:nil];
			out_json = ej.length ? std::string((const char *)ej.bytes, ej.length) : "{\"error\":\"start_failed\"}";
			status = 400;
		}
		pthread_mutex_unlock(&mu);
		return status;
	}

	int finish_provisioning_json(uint64_t dsid, bool is_store_amd, uint32_t sid,
	    const std::vector<uint8_t> &req_body, std::string &out_json) {
		out_json.clear();
		if (req_body.empty()) {
			out_json = "{\"error\":\"empty_body\"}";
			return 400;
		}
		NSData *raw = [NSData dataWithBytes:req_body.data() length:req_body.size()];
		id obj = [NSJSONSerialization JSONObjectWithData:raw options:0 error:nil];
		if (![obj isKindOfClass:[NSDictionary class]]) {
			out_json = "{\"error\":\"invalid_json\"}";
			return 400;
		}
		NSDictionary *dict = (NSDictionary *)obj;
		NSString *siB64 = [dict[@"settingInfo"] isKindOfClass:[NSString class]] ? dict[@"settingInfo"] : nil;
		NSString *tkB64 = [dict[@"transportKey"] isKindOfClass:[NSString class]] ? dict[@"transportKey"] : nil;
		NSData *si = siB64.length ? [[NSData alloc] initWithBase64EncodedString:siB64 options:NSDataBase64DecodingIgnoreUnknownCharacters] : nil;
		NSData *tk = tkB64.length ? [[NSData alloc] initWithBase64EncodedString:tkB64 options:NSDataBase64DecodingIgnoreUnknownCharacters] : nil;
		if (!si.length || tk.length != 16) {
			out_json = "{\"error\":\"invalid_settingInfo_or_transportKey\"}";
			return 400;
		}
		apple_auth::Block tkBlk{};
		memcpy(tkBlk.data(), tk.bytes, 16);

		pthread_mutex_lock(&mu);
		int64_t now = (int64_t)time(NULL);
		sweep_prov_locked(now);
		uint64_t eff_dsid = is_store_amd ? UINT64_MAX : dsid;
		int idx = rw_prov_find_slot(prov_meta, RW_ANI_MAX_PROV_SESSIONS, sid, eff_dsid, is_store_amd, now);
		if (idx < 0 || !prov_sessions[idx]) {
			pthread_mutex_unlock(&mu);
			out_json = "{\"error\":\"session_not_found\"}";
			return 404;
		}
		int status = 500;
		try {
			auto p = prov_sessions[idx]->finish(
			    apple_auth::ByteView((const uint8_t *)si.bytes, si.length), tkBlk);
			auto blob = p.export_file(hw, RW_ANI_STORE_PROF_NAME);
			(void)save_meta_locked();
			if (is_store_amd) {
				(void)atomic_write_file(store_prof_path(), blob.data(), blob.size(), 0600);
				store_profile = std::make_unique<apple_auth::Profile>(std::move(p));
			} else {
				(void)atomic_write_file(md_prof_path(dsid), blob.data(), blob.size(), 0600);
				if (md_profiles.size() >= RW_ANI_MAX_MD_CACHE && md_profiles.find(dsid) == md_profiles.end()) {
					md_profiles.erase(md_profiles.begin());
				}
				md_profiles[dsid] = std::make_unique<apple_auth::Profile>(std::move(p));
			}
			prov_sessions[idx].reset();
			prov_meta[idx].active = false;
			prov_meta[idx].session_id = 0u;
			prov_meta[idx].dsid = 0ULL;
			fprintf(stderr, "[redwood_anisetted] %s finish OK (dsid=%llu sid=%u blob=%zu B)\n",
			    is_store_amd ? "store" : "md", (unsigned long long)eff_dsid, sid, blob.size());
			out_json = "{\"status\":\"ok\"}";
			status = 200;
		} catch (const std::exception &e) {
			fprintf(stderr, "[redwood_anisetted] %s finish exception (dsid=%llu sid=%u): %s\n",
			    is_store_amd ? "store" : "md", (unsigned long long)eff_dsid, sid, e.what());
			prov_sessions[idx].reset();
			prov_meta[idx].active = false;
			prov_meta[idx].session_id = 0u;
			prov_meta[idx].dsid = 0ULL;
			NSDictionary *ed = @{
				@"error": @"finish_failed",
				@"detail": rw_safe_nsstr(e.what(), @"exception"),
			};
			NSData *ej = [NSJSONSerialization dataWithJSONObject:ed options:0 error:nil];
			out_json = ej.length ? std::string((const char *)ej.bytes, ej.length) : "{\"error\":\"finish_failed\"}";
			status = 500;
		}
		pthread_mutex_unlock(&mu);
		return status;
	}

	void erase_md_profile(uint64_t dsid) {
		pthread_mutex_lock(&mu);
		md_profiles.erase(dsid);
		unlink(md_prof_path(dsid).c_str());
		for (size_t i = 0u; i < RW_ANI_MAX_PROV_SESSIONS; i++) {
			if (prov_meta[i].active && !prov_meta[i].is_store_amd && prov_meta[i].dsid == dsid) {
				prov_meta[i].active = false;
				prov_meta[i].session_id = 0u;
				prov_meta[i].dsid = 0ULL;
				prov_sessions[i].reset();
			}
		}
		pthread_mutex_unlock(&mu);
		fprintf(stderr, "[redwood_anisetted] erased MD profile (dsid=%llu)\n", (unsigned long long)dsid);
	}

	void erase_store_profile(void) {
		pthread_mutex_lock(&mu);
		store_profile.reset();
		unlink(store_prof_path().c_str());
		rw_ani_backoff_on_success(&store_backoff);
		for (size_t i = 0u; i < RW_ANI_MAX_PROV_SESSIONS; i++) {
			if (prov_meta[i].active && prov_meta[i].is_store_amd) {
				prov_meta[i].active = false;
				prov_meta[i].session_id = 0u;
				prov_meta[i].dsid = 0ULL;
				prov_sessions[i].reset();
			}
		}
		pthread_mutex_unlock(&mu);
		fprintf(stderr, "[redwood_anisetted] erased Store AMD profile\n");
	}

	std::string build_health_json(void) {
		pthread_mutex_lock(&mu);
		bool prov = (profile != nullptr);
		bool sprov = (store_profile != nullptr);
		size_t md_cnt = md_profiles.size();
		const char *aplat = prov ? rw_ani_platform_name(platform_of_profile(*profile)) : "none";
		std::string ri = rw_json_escape(routing_info);
		pthread_mutex_unlock(&mu);
		std::string ver = rw_json_escape(apple_auth::version() ? apple_auth::version() : "unknown");
		std::string out;
		out.reserve(288u + ri.size() + ver.size());
		char head[192];
		snprintf(head, sizeof(head),
		    "{\"status\":\"ok\",\"provisioned\":%s,\"adi_platform\":\"%s\",\"store_provisioned\":%s,\"md_v1\":true,\"md_count\":%zu,\"kbsync\":true,\"login_code\":true,\"rinfo\":\"",
		    prov ? "true" : "false", aplat, sprov ? "true" : "false", md_cnt);
		out += head;
		out += ri;
		out += "\",\"version\":\"";
		out += ver;
		out += "\"}";
		return out;
	}
};

static AnisetteState g_state;

/* ============================================================================
 * Zero-Power Event-Driven FairPlay Auto-Decryptor (kqueue EVFILT_VNODE)
 * ============================================================================ */

struct FairPlayAutoDecrypt {
	pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
	pthread_mutex_t scan_mu = PTHREAD_MUTEX_INITIALIZER;
	pthread_mutex_t log_mu = PTHREAD_MUTEX_INITIALIZER;
	std::string cred_dir = RW_FPDEC_CRED_DIR_DEFAULT;
	std::string apps_root = RW_FPDEC_APPS_ROOT_DEFAULT;
	std::string fpdec_bin = RW_FPDEC_BIN_DEFAULT;
	std::string ldid_bin = RW_FPDEC_LDID_DEFAULT;
	std::string log_path = RW_FPDEC_LOG_PATH_DEFAULT;

	bool watcher_active = false;
	bool thread_started = false;
	pthread_t watch_tid{};
	int kq_fd = -1;

	uint64_t scans_total = 0ULL;
	int64_t last_scan_ts = 0;
	int last_scan_rc = 0;
	std::string last_summary = "{\"status\":\"idle\"}";

	void ensure_cred_dir(void) {
		size_t sl = cred_dir.rfind('/');
		if (sl != std::string::npos && sl > 0u) {
			std::string parent = cred_dir.substr(0, sl);
			(void)mkdir(parent.c_str(), 0755);
		}
		(void)mkdir(cred_dir.c_str(), 0700);
		struct stat st;
		if (lstat(cred_dir.c_str(), &st) == 0 && !S_ISLNK(st.st_mode) && S_ISDIR(st.st_mode)) {
			(void)chmod(cred_dir.c_str(), 0700);
		}
	}

	size_t list_credentials(std::vector<std::string> &selectors_out) {
		selectors_out.clear();
		struct stat dst;
		if (lstat(cred_dir.c_str(), &dst) != 0 || S_ISLNK(dst.st_mode) || !S_ISDIR(dst.st_mode)) {
			return 0u;
		}
		DIR *d = opendir(cred_dir.c_str());
		if (d == NULL) return 0u;
		size_t count = 0u;
		struct dirent *de;
		while ((de = readdir(d)) != NULL && count < 32u) {
			if (!rw_fpdec_is_cred_filename(de->d_name)) continue;
			std::string full = cred_dir + "/" + de->d_name;
			struct stat fst;
			if (lstat(full.c_str(), &fst) != 0 || S_ISLNK(fst.st_mode) || !S_ISREG(fst.st_mode) ||
			    fst.st_size <= 0 || fst.st_size > 8192) {
				continue;
			}
			count++;
			char sel[18] = "";
			bool got_sel = false;
			if (fst.st_size == (off_t)RW_FPDEC_MODEL_V2_SIZE) {
				int fd = open(full.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
				if (fd >= 0) {
					uint8_t hdr56[56];
					ssize_t nr = pread(fd, hdr56, sizeof(hdr56), 0);
					close(fd);
					if (nr == (ssize_t)sizeof(hdr56)) {
						got_sel = rw_fpdec_extract_fpsenr2_selector(hdr56, (size_t)fst.st_size, sel);
					}
				}
			}
			if (!got_sel) {
				got_sel = rw_fpdec_extract_selector_from_filename(de->d_name, sel);
			}
			std::string s = got_sel ? std::string(sel) : std::string("any");
			bool dup = false;
			for (const auto &ex : selectors_out) {
				if (ex == s) { dup = true; break; }
			}
			if (!dup) selectors_out.push_back(s);
		}
		closedir(d);
		return count;
	}

	void append_summary_log(const char *line, size_t len) {
		if (line == NULL || len == 0u) return;
		if (len > RW_FPDEC_LOG_MAX_BYTES) len = RW_FPDEC_LOG_MAX_BYTES;
		int cfd = open("/dev/console", O_WRONLY | O_APPEND | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
		if (cfd >= 0) {
			(void)write(cfd, line, len);
			close(cfd);
		}
		pthread_mutex_lock(&log_mu);
		int lfd = open(log_path.c_str(), O_RDWR | O_CREAT | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0644);
		if (lfd >= 0) {
			struct stat st;
			if (fstat(lfd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size >= 0) {
				size_t cur = (size_t)st.st_size;
				if (cur > RW_FPDEC_LOG_MAX_BYTES || len > RW_FPDEC_LOG_MAX_BYTES - cur) {
					size_t keep_cap = (len < RW_FPDEC_LOG_TAIL_KEEP_BYTES)
					    ? (RW_FPDEC_LOG_TAIL_KEEP_BYTES - len) : 0u;
					size_t read_sz = (cur <= RW_FPDEC_LOG_MAX_BYTES) ? cur : RW_FPDEC_LOG_MAX_BYTES;
					off_t read_off = (off_t)(cur - read_sz);
					size_t kept_len = 0u;
					if (keep_cap > 0u && read_sz > 0u) {
						std::vector<uint8_t> tmp(read_sz);
						size_t got = 0u;
						while (got < read_sz) {
							ssize_t nr = pread(lfd, tmp.data() + got, read_sz - got, read_off + (off_t)got);
							if (nr < 0 && errno == EINTR) continue;
							if (nr <= 0) break;
							got += (size_t)nr;
						}
						if (got > 0u) {
							size_t tail_off = rw_fpdec_log_tail_offset(tmp.data(), got, keep_cap);
							size_t tail_len = got - tail_off;
							size_t written = 0u;
							while (written < tail_len) {
								ssize_t nw = pwrite(lfd, tmp.data() + tail_off + written,
								    tail_len - written, (off_t)written);
								if (nw < 0 && errno == EINTR) continue;
								if (nw <= 0) break;
								written += (size_t)nw;
							}
							if (written == tail_len) {
								kept_len = tail_len;
							}
						}
					}
					if (ftruncate(lfd, (off_t)kept_len) != 0) {
						(void)ftruncate(lfd, 0);
						kept_len = 0u;
					}
					(void)lseek(lfd, (off_t)kept_len, SEEK_SET);
				} else {
					(void)lseek(lfd, 0, SEEK_END);
				}
				size_t w = 0u;
				while (w < len) {
					ssize_t nw = write(lfd, line + w, len - w);
					if (nw < 0 && errno == EINTR) continue;
					if (nw <= 0) break;
					w += (size_t)nw;
				}
			}
			close(lfd);
		}
		pthread_mutex_unlock(&log_mu);
	}

	void sync_armed_marker(size_t cred_cnt, bool bin_ok) {
		std::string marker = apps_root + "/" + RW_FPDEC_ARMED_MARKER_NAME;
		if (rw_fpdec_should_spawn_scan(cred_cnt, bin_ok)) {
			int fd = open(marker.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0644);
			if (fd >= 0) {
				struct stat st;
				if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) {
					(void)fchmod(fd, 0644);
					const char body[] = "1\n";
					ssize_t ignored = write(fd, body, sizeof(body) - 1u);
					(void)ignored;
				}
				close(fd);
			}
		} else {
			(void)unlink(marker.c_str());
		}
	}

	std::string run_fpdec_argv_sync(const char *trigger, char *const argv_cmd[], bool single_bundle) {
		pthread_mutex_lock(&scan_mu);
		std::vector<std::string> sels;
		size_t cred_cnt = list_credentials(sels);
		bool bin_ok = (access(fpdec_bin.c_str(), X_OK) == 0);
		sync_armed_marker(cred_cnt, bin_ok);

		if (!rw_fpdec_should_spawn_scan(cred_cnt, bin_ok)) {
			pthread_mutex_unlock(&scan_mu);
			if (cred_cnt == 0u) {
				return "{\"status\":\"ok\",\"skipped\":\"no_credentials\",\"cred_count\":0}";
			}
			return "{\"status\":\"error\",\"error\":\"fpdec_binary_missing\"}";
		}

		int pfd[2] = { -1, -1 };
		if (pipe(pfd) != 0) {
			pthread_mutex_unlock(&scan_mu);
			return "{\"status\":\"error\",\"error\":\"pipe_failed\"}";
		}
		(void)fcntl(pfd[0], F_SETFD, FD_CLOEXEC);
		(void)fcntl(pfd[1], F_SETFD, FD_CLOEXEC);
		int fl = fcntl(pfd[0], F_GETFL, 0);
		if (fl >= 0) (void)fcntl(pfd[0], F_SETFL, fl | O_NONBLOCK);

		posix_spawn_file_actions_t fa;
		if (posix_spawn_file_actions_init(&fa) != 0) {
			close(pfd[0]);
			close(pfd[1]);
			pthread_mutex_unlock(&scan_mu);
			return "{\"status\":\"error\",\"error\":\"spawn_init_failed\"}";
		}
		int devnull = open("/dev/null", O_RDWR | O_CLOEXEC);
		if (devnull >= 0) {
			(void)posix_spawn_file_actions_adddup2(&fa, devnull, STDIN_FILENO);
			(void)posix_spawn_file_actions_adddup2(&fa, devnull, STDERR_FILENO);
		}
		(void)posix_spawn_file_actions_adddup2(&fa, pfd[1], STDOUT_FILENO);
		(void)posix_spawn_file_actions_addclose(&fa, pfd[0]);

		pid_t pid = -1;
		int sp = posix_spawn(&pid, fpdec_bin.c_str(), &fa, NULL, argv_cmd, environ);
		posix_spawn_file_actions_destroy(&fa);
		if (devnull >= 0) close(devnull);
		close(pfd[1]);

		if (sp != 0 || pid <= 0) {
			close(pfd[0]);
			pthread_mutex_unlock(&scan_mu);
			return "{\"status\":\"error\",\"error\":\"spawn_failed\"}";
		}

		std::string cap_out;
		cap_out.reserve(2048u);
		int64_t deadline_ms = rw_ani_monotonic_ms() + 120000LL;
		bool timed_out = false;
		char buf[1024];
		for (;;) {
			if (g_stop) {
				timed_out = true;
				break;
			}
			int64_t now_ms = rw_ani_monotonic_ms();
			if (now_ms >= deadline_ms) {
				timed_out = true;
				break;
			}
			int64_t rem_ms = deadline_ms - now_ms;
			int poll_ms = (rem_ms < 500LL) ? (int)rem_ms : 500;
			struct pollfd rpf;
			rpf.fd = pfd[0];
			rpf.events = POLLIN;
			rpf.revents = 0;
			int pr = poll(&rpf, 1, poll_ms);
			if (pr > 0) {
				if ((rpf.revents & (POLLERR | POLLNVAL)) != 0 && (rpf.revents & POLLIN) == 0) {
					break;
				}
				ssize_t nr = read(pfd[0], buf, sizeof(buf));
				if (nr > 0) {
					if (cap_out.size() < RW_FPDEC_MAX_STDOUT_BYTES) {
						size_t take = (size_t)nr;
						if (cap_out.size() + take > RW_FPDEC_MAX_STDOUT_BYTES) {
							take = RW_FPDEC_MAX_STDOUT_BYTES - cap_out.size();
						}
						cap_out.append(buf, take);
					}
				} else if (nr == 0) {
					break;
				} else if (errno != EAGAIN && errno != EINTR) {
					break;
				}
			} else if (pr < 0 && errno != EINTR) {
				break;
			}
		}
		close(pfd[0]);
		if (timed_out) {
			(void)kill(pid, SIGKILL);
		}
		int status = 0;
		bool waited = false;
		for (;;) {
			pid_t wr = waitpid(pid, &status, 0);
			if (wr == pid) {
				waited = true;
				break;
			}
			if (wr < 0 && errno == EINTR) continue;
			break;
		}
		int exit_rc = (waited && !timed_out && WIFEXITED(status)) ? WEXITSTATUS(status) : -1;

		char clean[RW_FPDEC_MAX_STDOUT_BYTES + 64u];
		(void)rw_fpdec_sanitize_scan_summary(cap_out.data(), cap_out.size(), clean, sizeof(clean));

		uint64_t b_scan = single_bundle ? 1ULL : 0ULL;
		uint64_t b_dec = 0ULL, bin_dec = 0ULL, pg_dec = 0ULL, errs = 0ULL;
		if (!single_bundle) {
			(void)rw_fpdec_extract_json_u64_field(clean, "bundles_scanned", &b_scan);
			(void)rw_fpdec_extract_json_u64_field(clean, "bundles_decrypted", &b_dec);
		}
		(void)rw_fpdec_extract_json_u64_field(clean, "binaries_decrypted", &bin_dec);
		(void)rw_fpdec_extract_json_u64_field(clean, "pages_decrypted", &pg_dec);
		(void)rw_fpdec_extract_json_u64_field(clean, "errors", &errs);
		if (single_bundle && bin_dec > 0ULL) {
			b_dec = 1ULL;
		}

		pthread_mutex_lock(&mu);
		scans_total++;
		last_scan_ts = (int64_t)time(NULL);
		last_scan_rc = exit_rc;
		last_summary = clean;
		pthread_mutex_unlock(&mu);

		char logln[256];
		int ln = snprintf(logln, sizeof(logln),
		    "redwood_fpdec[auto]: trigger=%s rc=%d bundles=%llu decrypted_bundles=%llu binaries=%llu pages=%llu errors=%llu\n",
		    trigger ? trigger : "auto", exit_rc,
		    (unsigned long long)b_scan, (unsigned long long)b_dec,
		    (unsigned long long)bin_dec, (unsigned long long)pg_dec, (unsigned long long)errs);
		if (ln > 0) {
			append_summary_log(logln, (size_t)ln < sizeof(logln) ? (size_t)ln : sizeof(logln) - 1u);
		}

		pthread_mutex_unlock(&scan_mu);
		return std::string(clean);
	}

	std::string run_scan_sync(const char *trigger) {
		char *argv_scan[10] = {
			(char *)fpdec_bin.c_str(),
			(char *)"--scan-installed",
			(char *)"--apps-root", (char *)apps_root.c_str(),
			(char *)"--cred-dir",  (char *)cred_dir.c_str(),
			(char *)"--resign",    (char *)ldid_bin.c_str(),
			(char *)"--json",
			NULL,
		};
		return run_fpdec_argv_sync(trigger, argv_scan, false);
	}

	std::string run_bundle_sync(const char *trigger, const std::string &raw_bundle_path) {
		char norm[1024];
		if (!rw_fpdec_normalize_bundle_path(apps_root.c_str(), raw_bundle_path.c_str(), norm, sizeof(norm))) {
			return "{\"status\":\"error\",\"error\":\"invalid_bundle_path\"}";
		}
		struct stat bst;
		if (lstat(norm, &bst) != 0 || S_ISLNK(bst.st_mode) || !S_ISDIR(bst.st_mode)) {
			return "{\"status\":\"error\",\"error\":\"bundle_not_found\"}";
		}
		char root_real[PATH_MAX];
		char bun_real[PATH_MAX];
		if (realpath(apps_root.c_str(), root_real) == NULL || realpath(norm, bun_real) == NULL) {
			return "{\"status\":\"error\",\"error\":\"realpath_failed\"}";
		}
		size_t rlen = strlen(root_real);
		if (strncmp(bun_real, root_real, rlen) != 0 || bun_real[rlen] != '/') {
			return "{\"status\":\"error\",\"error\":\"bundle_outside_root\"}";
		}
		char *argv_bun[10] = {
			(char *)fpdec_bin.c_str(),
			(char *)"--bundle",   bun_real,
			(char *)"--cred-dir", (char *)cred_dir.c_str(),
			(char *)"--resign",   (char *)ldid_bin.c_str(),
			(char *)"--json",
			NULL,
		};
		return run_fpdec_argv_sync(trigger, argv_bun, true);
	}

	bool process_pending_requests(void) {
		DIR *d = opendir(apps_root.c_str());
		if (d == NULL) return false;
		std::vector<std::string> req_files;
		struct dirent *de;
		while ((de = readdir(d)) != NULL && req_files.size() < 16u) {
			if (rw_fpdec_is_req_filename(de->d_name)) {
				req_files.emplace_back(de->d_name);
			}
		}
		closedir(d);
		if (req_files.empty()) return false;

		for (const auto &fn : req_files) {
			std::string full = apps_root + "/" + fn;
			char buf[1024];
			size_t got = 0u;
			int fd = open(full.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
			if (fd >= 0) {
				struct stat st;
				if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0 && st.st_size < (off_t)sizeof(buf)) {
					ssize_t nr = read(fd, buf, sizeof(buf) - 1u);
					if (nr > 0) got = (size_t)nr;
				}
				close(fd);
			}
			if (got > 0u) {
				buf[got] = '\0';
				(void)run_bundle_sync("installd_req", std::string(buf));
			}
			(void)unlink(full.c_str());
		}
		return true;
	}

	std::string build_status_json(void) {
		std::vector<std::string> sels;
		size_t cred_cnt = list_credentials(sels);
		bool bin_ok = (access(fpdec_bin.c_str(), X_OK) == 0);

		pthread_mutex_lock(&mu);
		bool active = watcher_active;
		uint64_t scans = scans_total;
		int64_t ts = last_scan_ts;
		int rc = last_scan_rc;
		std::string summary = last_summary;
		pthread_mutex_unlock(&mu);

		std::string esc_dir = rw_json_escape(cred_dir);
		std::string out;
		out.reserve(512u + esc_dir.size() + summary.size());
		out += "{\"status\":\"ok\",\"cred_dir\":\"";
		out += esc_dir;
		char head[128];
		snprintf(head, sizeof(head),
		    "\",\"fpdec_bin_present\":%s,\"cred_count\":%zu,\"selectors\":[",
		    bin_ok ? "true" : "false", cred_cnt);
		out += head;
		for (size_t i = 0u; i < sels.size(); i++) {
			if (i > 0u) out += ",";
			out += "\"";
			out += rw_json_escape(sels[i]);
			out += "\"";
		}
		char tail[256];
		snprintf(tail, sizeof(tail),
		    "],\"watcher_active\":%s,\"scans_total\":%llu,\"last_scan_ts\":%lld,"
		    "\"last_scan_rc\":%d,\"last_summary\":",
		    active ? "true" : "false", (unsigned long long)scans,
		    (long long)ts, rc);
		out += tail;
		out += summary;
		out += "}";
		return out;
	}

#ifdef __APPLE__
	static int open_evtonly_dir(const std::string &path) {
		struct stat st;
		if (lstat(path.c_str(), &st) != 0 || S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) {
			return -1;
		}
		int fd = open(path.c_str(), O_EVTONLY | O_NOFOLLOW | O_CLOEXEC);
		if (fd < 0) {
			return -1;
		}
		struct stat fst;
		if (fstat(fd, &fst) != 0 || !S_ISDIR(fst.st_mode)) {
			close(fd);
			return -1;
		}
		return fd;
	}

	static void register_vnode_watch(int kq, int fd, void *udata) {
		if (kq < 0 || fd < 0) return;
		struct kevent kev;
		EV_SET(&kev, (uintptr_t)fd, EVFILT_VNODE, EV_ADD | EV_CLEAR,
		    NOTE_WRITE | NOTE_RENAME | NOTE_EXTEND | NOTE_LINK | NOTE_DELETE | NOTE_REVOKE,
		    0, udata);
		(void)kevent(kq, &kev, 1, NULL, 0, NULL);
	}

	static void *watcher_entry(void *arg) {
		FairPlayAutoDecrypt *self = (FairPlayAutoDecrypt *)arg;
		self->watcher_loop();
		return NULL;
	}

	void watcher_loop(void) {
		pthread_mutex_lock(&mu);
		int kq = kq_fd;
		pthread_mutex_unlock(&mu);
		if (kq < 0) return;

		int cred_fd = open_evtonly_dir(cred_dir);
		int apps_fd = open_evtonly_dir(apps_root);
		register_vnode_watch(kq, cred_fd, (void *)1);
		register_vnode_watch(kq, apps_fd, (void *)2);

		pthread_mutex_lock(&mu);
		watcher_active = true;
		pthread_mutex_unlock(&mu);

		rw_fpdec_debounce_t deb;
		rw_fpdec_debounce_init(&deb);

		/* One-shot startup marker sync + pending installd reqs + startup scan ONLY if credentials exist */
		{
			std::vector<std::string> sels;
			size_t ccnt = list_credentials(sels);
			bool bok = (access(fpdec_bin.c_str(), X_OK) == 0);
			sync_armed_marker(ccnt, bok);
			(void)process_pending_requests();
			if (rw_fpdec_should_spawn_scan(ccnt, bok)) {
				(void)run_scan_sync("boot");
				rw_fpdec_debounce_on_scan_done(&deb, rw_ani_monotonic_ms());
			}
		}

		while (!g_stop) {
			int64_t wait_ms = rw_fpdec_debounce_next_timeout_ms(&deb, rw_ani_monotonic_ms());
			if (wait_ms == 0) {
				if (cred_fd < 0) {
					ensure_cred_dir();
					cred_fd = open_evtonly_dir(cred_dir);
					register_vnode_watch(kq, cred_fd, (void *)1);
				}
				if (apps_fd < 0) {
					apps_fd = open_evtonly_dir(apps_root);
					register_vnode_watch(kq, apps_fd, (void *)2);
				}
				(void)run_scan_sync("kqueue");
				rw_fpdec_debounce_on_scan_done(&deb, rw_ani_monotonic_ms());
				continue;
			}
			struct timespec wait_ts;
			const struct timespec *ts_ptr = NULL;
			if (wait_ms > 0) {
				wait_ts.tv_sec = (time_t)(wait_ms / 1000LL);
				wait_ts.tv_nsec = (long)((wait_ms % 1000LL) * 1000000LL);
				ts_ptr = &wait_ts;
			}
			struct kevent evs[4];
			/* Zero-power idle: infinite timeout (NULL) when no debounce window is active */
			int n = kevent(kq, NULL, 0, evs, 4, ts_ptr);
			if (g_stop) break;
			if (n < 0) {
				if (errno == EINTR) continue;
				break;
			}
			if (n == 0) {
				continue;
			}
			int64_t ev_now_ms = rw_ani_monotonic_ms();
			for (int i = 0; i < n; i++) {
				if ((evs[i].flags & EV_ERROR) != 0u) {
					continue;
				}
				if (evs[i].filter == EVFILT_USER) {
					continue;
				}
				if (evs[i].filter == EVFILT_VNODE) {
					if ((evs[i].fflags & (NOTE_DELETE | NOTE_REVOKE)) != 0u) {
						if (evs[i].udata == (void *)1) {
							if (cred_fd >= 0) close(cred_fd);
							ensure_cred_dir();
							cred_fd = open_evtonly_dir(cred_dir);
							register_vnode_watch(kq, cred_fd, (void *)1);
						} else if (evs[i].udata == (void *)2) {
							if (apps_fd >= 0) close(apps_fd);
							apps_fd = open_evtonly_dir(apps_root);
							register_vnode_watch(kq, apps_fd, (void *)2);
						}
					}
					if (evs[i].udata == (void *)1) {
						std::vector<std::string> sels;
						sync_armed_marker(list_credentials(sels), access(fpdec_bin.c_str(), X_OK) == 0);
					}
					if (evs[i].udata == (void *)2) {
						if (process_pending_requests()) {
							rw_fpdec_debounce_on_scan_done(&deb, rw_ani_monotonic_ms());
							continue;
						}
						std::vector<std::string> sels;
						if (list_credentials(sels) == 0u) {
							continue;
						}
					}
					rw_fpdec_debounce_on_event(&deb, ev_now_ms);
				}
			}
		}

		pthread_mutex_lock(&mu);
		watcher_active = false;
		pthread_mutex_unlock(&mu);

		if (cred_fd >= 0) close(cred_fd);
		if (apps_fd >= 0) close(apps_fd);
	}

	void start(void) {
		ensure_cred_dir();
		int kq = kqueue();
		if (kq < 0) return;
		(void)fcntl(kq, F_SETFD, FD_CLOEXEC);
		struct kevent uev;
		EV_SET(&uev, 1u, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, NULL);
		(void)kevent(kq, &uev, 1, NULL, 0, NULL);
		pthread_mutex_lock(&mu);
		kq_fd = kq;
		pthread_mutex_unlock(&mu);
		if (pthread_create(&watch_tid, NULL, watcher_entry, this) == 0) {
			thread_started = true;
		} else {
			pthread_mutex_lock(&mu);
			kq_fd = -1;
			pthread_mutex_unlock(&mu);
			close(kq);
		}
	}

	void stop(void) {
		pthread_mutex_lock(&mu);
		int kq = kq_fd;
		pthread_mutex_unlock(&mu);
		if (kq >= 0) {
			struct kevent trig;
			EV_SET(&trig, 1u, EVFILT_USER, 0, NOTE_TRIGGER, 0, NULL);
			(void)kevent(kq, &trig, 1, NULL, 0, NULL);
		}
		if (thread_started) {
			(void)pthread_join(watch_tid, NULL);
			thread_started = false;
		}
		pthread_mutex_lock(&mu);
		if (kq_fd >= 0) {
			close(kq_fd);
			kq_fd = -1;
		}
		pthread_mutex_unlock(&mu);
	}
#else
	void start(void) { ensure_cred_dir(); }
	void stop(void) {}
#endif
};

static FairPlayAutoDecrypt g_fpdec;

/* ============================================================================
 * Zero-VM On-Device FairPlay Machine Authorization & Credential Enrollment
 * (Pure-C++20 kbsync + commerce/machine/authorize + keybag + SC Info.sidb)
 * ============================================================================ */

struct FairPlayAutoEnroll {
	pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
	std::vector<uint64_t> limit_reached_dsids;
	std::unordered_map<uint64_t, uint32_t> enrolled_dsids;
	uint64_t last_dsid = 0ULL;
	uint32_t last_user_id = 0u;
	size_t last_keys_written = 0u;
	int64_t last_attempt_ts = 0LL;
	uint64_t backoff_dsid = 0ULL;
	int64_t backoff_until_ms = 0LL;
	std::string last_status = "idle";
	std::string last_error;

	std::string state_path(void) const {
		return g_state.state_dir + "/fp_enroll_state.json";
	}

	bool dsid_has_existing_cred_locked(uint64_t dsid, const std::vector<std::string> &existing_sels) const {
		if (dsid == 0ULL || existing_sels.empty()) return false;
		uint32_t low_uid = rw_fp_enroll_user_id_from_dsid(dsid);
		uint32_t mapped_uid = 0u;
		auto it = enrolled_dsids.find(dsid);
		if (it != enrolled_dsids.end()) {
			mapped_uid = it->second;
		} else if (last_dsid == dsid && last_user_id != 0u) {
			mapped_uid = last_user_id;
		}
		for (const auto &sel : existing_sels) {
			if (mapped_uid != 0u && rw_fp_enroll_selector_matches_user(sel.c_str(), mapped_uid)) {
				return true;
			}
			if (low_uid != 0u && rw_fp_enroll_selector_matches_user(sel.c_str(), low_uid)) {
				return true;
			}
		}
		return false;
	}

	void record_enrolled_dsid_locked(uint64_t dsid, uint32_t uid) {
		if (dsid == 0ULL || uid == 0u) return;
		if (enrolled_dsids.size() >= 32u && enrolled_dsids.find(dsid) == enrolled_dsids.end()) {
			enrolled_dsids.erase(enrolled_dsids.begin());
		}
		enrolled_dsids[dsid] = uid;
	}

	bool is_limit_reached_locked(uint64_t dsid) const {
		for (uint64_t d : limit_reached_dsids) {
			if (d == dsid) return true;
		}
		return false;
	}

	void mark_limit_reached_locked(uint64_t dsid) {
		if (dsid == 0ULL || is_limit_reached_locked(dsid)) return;
		if (limit_reached_dsids.size() >= 32u) {
			limit_reached_dsids.erase(limit_reached_dsids.begin());
		}
		limit_reached_dsids.push_back(dsid);
	}

	void load_state(void) {
		pthread_mutex_lock(&mu);
		std::vector<uint8_t> raw;
		if (read_whole_file(state_path(), raw, 16384u)) {
			id obj = [NSJSONSerialization JSONObjectWithData:[NSData dataWithBytes:raw.data() length:raw.size()] options:0 error:nil];
			if ([obj isKindOfClass:[NSDictionary class]]) {
				NSDictionary *d = (NSDictionary *)obj;
				id lds = d[@"limit_reached_dsids"];
				if ([lds isKindOfClass:[NSArray class]]) {
					limit_reached_dsids.clear();
					for (id it in (NSArray *)lds) {
						uint64_t dv = 0ULL;
						if ([it isKindOfClass:[NSNumber class]]) {
							dv = [(NSNumber *)it unsignedLongLongValue];
						} else if ([it isKindOfClass:[NSString class]]) {
							NSString *s = (NSString *)it;
							(void)rw_ani_parse_positive_dsid(s.UTF8String, strlen(s.UTF8String), &dv);
						}
						if (dv > 0ULL) mark_limit_reached_locked(dv);
					}
				}
				if ([d[@"last_dsid"] isKindOfClass:[NSNumber class]]) {
					last_dsid = [(NSNumber *)d[@"last_dsid"] unsignedLongLongValue];
				}
				if ([d[@"last_user_id"] isKindOfClass:[NSNumber class]]) {
					last_user_id = [(NSNumber *)d[@"last_user_id"] unsignedIntValue];
				}
				if ([d[@"last_keys_written"] isKindOfClass:[NSNumber class]]) {
					last_keys_written = (size_t)[(NSNumber *)d[@"last_keys_written"] unsignedLongLongValue];
				}
				if ([d[@"last_attempt_ts"] isKindOfClass:[NSNumber class]]) {
					last_attempt_ts = [(NSNumber *)d[@"last_attempt_ts"] longLongValue];
				}
				if ([d[@"last_status"] isKindOfClass:[NSString class]]) {
					last_status = [(NSString *)d[@"last_status"] UTF8String];
				}
				if ([d[@"last_error"] isKindOfClass:[NSString class]]) {
					last_error = [(NSString *)d[@"last_error"] UTF8String];
				}
				id eds = d[@"enrolled_dsids"];
				if ([eds isKindOfClass:[NSDictionary class]]) {
					enrolled_dsids.clear();
					NSDictionary *ed = (NSDictionary *)eds;
					for (id k in ed) {
						if (![k isKindOfClass:[NSString class]]) continue;
						uint64_t dv = 0ULL;
						NSString *ks = (NSString *)k;
						if (!rw_ani_parse_positive_dsid(ks.UTF8String, strlen(ks.UTF8String), &dv)) continue;
						id uv = ed[k];
						uint32_t uid = 0u;
						if ([uv isKindOfClass:[NSNumber class]]) {
							uid = [(NSNumber *)uv unsignedIntValue];
						} else if ([uv isKindOfClass:[NSString class]]) {
							uid = (uint32_t)strtoul([(NSString *)uv UTF8String], NULL, 16);
						}
						if (dv > 0ULL && uid != 0u) {
							record_enrolled_dsid_locked(dv, uid);
						}
					}
				}
			}
		}
		pthread_mutex_unlock(&mu);
	}

	void save_state_locked(void) const {
		NSMutableArray *lds = [NSMutableArray arrayWithCapacity:limit_reached_dsids.size()];
		for (uint64_t d : limit_reached_dsids) {
			[lds addObject:[NSString stringWithFormat:@"%llu", (unsigned long long)d]];
		}
		NSMutableDictionary *eds = [NSMutableDictionary dictionaryWithCapacity:enrolled_dsids.size()];
		for (const auto &kv : enrolled_dsids) {
			NSString *dk = [NSString stringWithFormat:@"%llu", (unsigned long long)kv.first];
			eds[dk] = [NSString stringWithFormat:@"%08x", kv.second];
		}
		NSDictionary *obj = @{
			@"limit_reached_dsids": lds,
			@"enrolled_dsids": eds,
			@"last_dsid": @(last_dsid),
			@"last_user_id": @(last_user_id),
			@"last_keys_written": @((unsigned long long)last_keys_written),
			@"last_attempt_ts": @(last_attempt_ts),
			@"last_status": rw_safe_nsstr(last_status.c_str(), @"idle"),
			@"last_error": rw_safe_nsstr(last_error.c_str(), @""),
		};
		NSData *json = [NSJSONSerialization dataWithJSONObject:obj options:0 error:nil];
		if (json.length > 0) {
			(void)mkdir("/private/var/hakios_sapd", 0755);
			(void)mkdir(g_state.state_dir.c_str(), 0700);
			(void)atomic_write_file(state_path(), json.bytes, json.length, 0600);
		}
	}

	std::string build_status_json(void) {
		std::vector<std::string> sels;
		size_t cred_cnt = g_fpdec.list_credentials(sels);

		std::string sg_pfx;
		pthread_mutex_lock(&g_state.mu);
		if (g_state.store_guid.size() >= 6u) {
			sg_pfx = g_state.store_guid.substr(0, 6) + "******";
		}
		pthread_mutex_unlock(&g_state.mu);

		pthread_mutex_lock(&mu);
		uint64_t ldsid = last_dsid;
		uint32_t luid = last_user_id;
		size_t lkw = last_keys_written;
		int64_t lts = last_attempt_ts;
		size_t lim_cnt = limit_reached_dsids.size();
		bool in_bo = (rw_ani_monotonic_ms() < backoff_until_ms);
		std::string lst = last_status;
		std::string lerr = last_error;
		pthread_mutex_unlock(&mu);

		NSMutableArray *selArr = [NSMutableArray arrayWithCapacity:sels.size()];
		for (const auto &s : sels) {
			[selArr addObject:rw_safe_nsstr(s.c_str(), @"")];
		}
		NSDictionary *d = @{
			@"status": @"ok",
			@"zero_vm_enroll": @YES,
			@"has_creds": @(cred_cnt > 0u),
			@"cred_count": @((unsigned long long)cred_cnt),
			@"selectors": selArr,
			@"last_dsid": @(ldsid),
			@"last_user_id": [NSString stringWithFormat:@"%08x", luid],
			@"last_keys_written": @((unsigned long long)lkw),
			@"last_attempt_ts": @(lts),
			@"last_status": rw_safe_nsstr(lst.c_str(), @"idle"),
			@"last_error": rw_safe_nsstr(lerr.c_str(), @""),
			@"limit_reached_count": @((unsigned long long)lim_cnt),
			@"in_cooldown": @(in_bo),
			@"store_guid_hint": rw_safe_nsstr(sg_pfx.c_str(), @""),
		};
		NSData *json = [NSJSONSerialization dataWithJSONObject:d options:0 error:nil];
		return json.length ? std::string((const char *)json.bytes, json.length) : "{\"status\":\"ok\"}";
	}

	int enroll_sync(const std::vector<uint8_t> &req_body, std::string &out_json) {
		out_json.clear();
		if (req_body.empty()) {
			out_json = "{\"status\":\"error\",\"error\":\"empty_body\"}";
			return 400;
		}
		NSData *raw = [NSData dataWithBytes:req_body.data() length:req_body.size()];
		id obj = [NSJSONSerialization JSONObjectWithData:raw options:0 error:nil];
		if (![obj isKindOfClass:[NSDictionary class]]) {
			out_json = "{\"status\":\"error\",\"error\":\"invalid_json\"}";
			return 400;
		}
		NSDictionary *req = (NSDictionary *)obj;

		uint64_t dsid = 0ULL;
		id dsidObj = req[@"dsid"];
		if ([dsidObj isKindOfClass:[NSNumber class]]) {
			dsid = [(NSNumber *)dsidObj unsignedLongLongValue];
		} else if ([dsidObj isKindOfClass:[NSString class]]) {
			NSString *ds = (NSString *)dsidObj;
			(void)rw_ani_parse_positive_dsid(ds.UTF8String, strlen(ds.UTF8String), &dsid);
		}
		NSString *xtokNs = [req[@"x_token"] isKindOfClass:[NSString class]] ? (NSString *)req[@"x_token"] : nil;
		NSString *podNs = [req[@"pod"] isKindOfClass:[NSString class]] ? (NSString *)req[@"pod"] : nil;
		NSString *sfNs = [req[@"storefront"] isKindOfClass:[NSString class]] ? (NSString *)req[@"storefront"] : nil;
		NSString *urlNs = [req[@"authorize_url"] isKindOfClass:[NSString class]] ? (NSString *)req[@"authorize_url"] : nil;
		NSString *mnameNs = [req[@"machine_name"] isKindOfClass:[NSString class]] ? (NSString *)req[@"machine_name"] : nil;
		bool force = [req[@"force"] isKindOfClass:[NSNumber class]] && [(NSNumber *)req[@"force"] boolValue];

		if (dsid == 0ULL || xtokNs == nil || xtokNs.length == 0 || xtokNs.length > 4096) {
			out_json = "{\"status\":\"error\",\"error\":\"missing_dsid_or_x_token\"}";
			return 400;
		}

		char target_url[256] = "";
		if (urlNs.length > 0 && rw_fp_enroll_valid_apple_url(urlNs.UTF8String)) {
			snprintf(target_url, sizeof(target_url), "%s", urlNs.UTF8String);
		} else if (podNs.length > 0 && rw_fp_enroll_build_pod_url(podNs.UTF8String, target_url, sizeof(target_url))) {
			/* resolved from pod */
		} else {
			/* Fallback to Apple's default Store buy host */
			snprintf(target_url, sizeof(target_url), "https://buy.itunes.apple.com/commerce/machine/authorize");
		}

		pthread_mutex_lock(&mu);
		std::vector<std::string> existing_sels;
		size_t existing_cnt = g_fpdec.list_credentials(existing_sels);
		bool dsid_has_cred = dsid_has_existing_cred_locked(dsid, existing_sels);
		bool lim = is_limit_reached_locked(dsid);
		int64_t now_ms = rw_ani_monotonic_ms();
		bool in_bo = (backoff_dsid == dsid && now_ms < backoff_until_ms);
		rw_fp_enroll_gate_t gate = rw_fp_enroll_decide_gate_for_dsid(dsid_has_cred, force, lim, in_bo);
		if (gate == RW_FP_ENROLL_SKIP_LIMIT) {
			pthread_mutex_unlock(&mu);
			out_json = "{\"status\":\"limit_reached\",\"error\":\"max_5_computers\"}";
			return 409;
		}
		if (gate == RW_FP_ENROLL_SKIP_EXISTS) {
			pthread_mutex_unlock(&mu);
			NSMutableArray *arr = [NSMutableArray arrayWithCapacity:existing_sels.size()];
			for (const auto &s : existing_sels) [arr addObject:rw_safe_nsstr(s.c_str(), @"")];
			NSDictionary *d = @{
				@"status": @"already_enrolled",
				@"cred_count": @((unsigned long long)existing_cnt),
				@"selectors": arr,
			};
			NSData *j = [NSJSONSerialization dataWithJSONObject:d options:0 error:nil];
			out_json = j.length ? std::string((const char *)j.bytes, j.length) : "{\"status\":\"already_enrolled\"}";
			return 200;
		}
		if (gate == RW_FP_ENROLL_SKIP_BACKOFF) {
			int64_t rem = (backoff_until_ms - now_ms + 999LL) / 1000LL;
			pthread_mutex_unlock(&mu);
			char buf[128];
			snprintf(buf, sizeof(buf), "{\"status\":\"cooldown\",\"retry_after_sec\":%lld}", (long long)rem);
			out_json = buf;
			return 429;
		}

		last_dsid = dsid;
		last_attempt_ts = (int64_t)time(NULL);
		last_status = "enrolling";
		last_error.clear();

		/* Snapshot persistent store_guid + fresh GSA ADI + Store AMD headers from g_state */
		uint8_t hw6[rw_fp_enroll::kHardwareBytes] = {};
		std::string guid_upper;
		std::string dev_id_snap;
		std::string lu_snap;
		std::string rinfo_snap;
		std::string md_otp, md_mid, amd_otp, amd_mid;
		bool gsa_ok = false, store_ok = false;

		pthread_mutex_lock(&g_state.mu);
		bool had_guid = !g_state.store_guid.empty();
		g_state.ensure_identity_locked();
		if (!had_guid) {
			(void)mkdir("/private/var/hakios_sapd", 0755);
			(void)mkdir(g_state.state_dir.c_str(), 0700);
			(void)save_meta_locked_helper();
		}
		guid_upper = g_state.store_guid;
		dev_id_snap = g_state.device_id;
		lu_snap = g_state.local_user_hash;
		rinfo_snap = g_state.routing_info;
		gsa_ok = g_state.provision_locked(false);
		if (gsa_ok && g_state.profile) {
			try {
				md_mid = g_state.profile->machine_id_header();
				md_otp = g_state.profile->otp_header(apple_auth::time_counter(time(NULL)));
			} catch (...) { gsa_ok = false; }
		}
		store_ok = g_state.provision_store_locked(false);
		if (store_ok && g_state.store_profile) {
			try {
				amd_mid = g_state.store_profile->machine_id_header();
				amd_otp = g_state.store_profile->otp_header(apple_auth::time_counter(time(NULL)));
			} catch (...) { store_ok = false; }
		}
		pthread_mutex_unlock(&g_state.mu);

		if (guid_upper.size() != 12u || !hex_to_bytes(guid_upper.c_str(), hw6, 6u)) {
			last_status = "error";
			last_error = "invalid_store_guid";
			backoff_dsid = dsid;
			backoff_until_ms = rw_ani_monotonic_ms() + 60000LL;
			save_state_locked();
			pthread_mutex_unlock(&mu);
			out_json = "{\"status\":\"error\",\"error\":\"invalid_store_guid\"}";
			return 500;
		}
		for (char &ch : guid_upper) {
			if (ch >= 'a' && ch <= 'f') ch = (char)(ch - ('a' - 'A'));
		}

		/* Deterministic clean ASCII machine name (no spaces/apostrophes) */
		std::string machine_name = "RedwoodMac";
		if (mnameNs.length > 0 && mnameNs.length <= 48) {
			std::string clean;
			const char *ms = mnameNs.UTF8String;
			for (size_t i = 0u; ms[i] != '\0'; i++) {
				unsigned char c = (unsigned char)ms[i];
				if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
				    (c >= '0' && c <= '9') || c == '-' || c == '_') {
					clean.push_back((char)c);
				}
			}
			if (!clean.empty()) machine_name = clean;
		} else if (guid_upper.size() >= 4u) {
			machine_name = "RedwoodMac-" + guid_upper.substr(8, 4);
		}

		uint8_t kbsync[rw_fp_enroll::kStoreKbsyncBytes] = {};
		uint8_t payload[rw_fp_enroll::kSessionPayloadBytes] = {};
		std::string kberr;
		if (!rw_fp_enroll::derive_machine_authorize(hw6, dsid, kbsync, payload, &kberr)) {
			rw_fp_enroll::secure_zero(hw6, sizeof(hw6));
			last_status = "error";
			last_error = kberr.empty() ? "kbsync_derive_failed" : kberr;
			backoff_dsid = dsid;
			backoff_until_ms = rw_ani_monotonic_ms() + 60000LL;
			save_state_locked();
			pthread_mutex_unlock(&mu);
			out_json = "{\"status\":\"error\",\"error\":\"kbsync_derive_failed\"}";
			return 500;
		}
		NSString *kbB64 = [[NSData dataWithBytes:kbsync length:sizeof(kbsync)] base64EncodedStringWithOptions:0];
		rw_fp_enroll::secure_zero(kbsync, sizeof(kbsync));

		NSDictionary *plistDict = @{
			@"kbsync": kbB64 ?: @"",
			@"guid": rw_safe_nsstr(guid_upper.c_str(), @""),
			@"machineName": rw_safe_nsstr(machine_name.c_str(), @"RedwoodMac"),
			@"ownerDsid": @(dsid),
			@"needDiv": @"1",
			@"xToken": xtokNs,
			@"reason": @"refetchApps",
		};
		NSError *plErr = nil;
		NSData *plistBody = [NSPropertyListSerialization dataWithPropertyList:plistDict
		                                                              format:NSPropertyListXMLFormat_v1_0
		                                                             options:0
		                                                               error:&plErr];
		if (!plistBody.length) {
			rw_fp_enroll::secure_zero(payload, sizeof(payload));
			rw_fp_enroll::secure_zero(hw6, sizeof(hw6));
			last_status = "error";
			last_error = "plist_encode_failed";
			backoff_dsid = dsid;
			backoff_until_ms = rw_ani_monotonic_ms() + 60000LL;
			save_state_locked();
			pthread_mutex_unlock(&mu);
			out_json = "{\"status\":\"error\",\"error\":\"plist_encode_failed\"}";
			return 500;
		}

		NSString *dsidStr = [NSString stringWithFormat:@"%llu", (unsigned long long)dsid];
		NSMutableDictionary *hdrs = [@{
			@"User-Agent": @RW_ANI_STORE_USER_AGENT,
			@"Content-Type": @"application/x-apple-plist",
			@"Accept-Language": @"en-US",
			@"X-MMe-Client-Info": @RW_ANI_PROV_CLIENT_INFO,
			@"X-FM-Dsid": dsidStr,
			@"X-Dsid": dsidStr,
			@"ICloud-DSID": dsidStr,
			@"X-Token": xtokNs,
			@"X-Apple-I-Client-Time": rw_safe_nsstr(iso_utc_now().c_str(), @""),
			@"X-Apple-Locale": @"en_US",
			@"X-Apple-I-TimeZone": @"UTC",
		} mutableCopy];
		if (!dev_id_snap.empty()) hdrs[@"X-Mme-Device-Id"] = rw_safe_nsstr(dev_id_snap.c_str(), @"");
		if (!lu_snap.empty()) hdrs[@"X-Apple-I-MD-LU"] = rw_safe_nsstr(lu_snap.c_str(), @"");
		if (!rinfo_snap.empty()) hdrs[@"X-Apple-I-MD-RINFO"] = rw_safe_nsstr(rinfo_snap.c_str(), @RW_ANI_DEFAULT_RINFO);
		if (gsa_ok && !md_otp.empty() && !md_mid.empty()) {
			hdrs[@"X-Apple-I-MD"] = rw_safe_nsstr(md_otp.c_str(), @"");
			hdrs[@"X-Apple-I-MD-M"] = rw_safe_nsstr(md_mid.c_str(), @"");
		}
		if (store_ok && !amd_otp.empty() && !amd_mid.empty()) {
			hdrs[@"X-Apple-AMD"] = rw_safe_nsstr(amd_otp.c_str(), @"");
			hdrs[@"X-Apple-AMD-M"] = rw_safe_nsstr(amd_mid.c_str(), @"");
		}
		if (sfNs.length > 0 && sfNs.length <= 64) {
			hdrs[@"X-Apple-Store-Front"] = sfNs;
		}

		ani_console_log("[redwood_anisetted] fp_enroll POST %s dsid=%llu gsa=%d amd=%d guid=%s...\n",
		    target_url, (unsigned long long)dsid, gsa_ok ? 1 : 0, store_ok ? 1 : 0,
		    guid_upper.substr(0, 6).c_str());

		long http_st = 0;
		NSData *respData = https_apple_ipv4(@"POST", rw_safe_nsstr(target_url, @""), hdrs, plistBody, &http_st);
		if (http_st == 0 || !respData.length) {
			rw_fp_enroll::secure_zero(payload, sizeof(payload));
			rw_fp_enroll::secure_zero(hw6, sizeof(hw6));
			last_status = "network_error";
			last_error = "apple_connect_failed";
			backoff_dsid = dsid;
			backoff_until_ms = rw_ani_monotonic_ms() + 60000LL;
			save_state_locked();
			pthread_mutex_unlock(&mu);
			out_json = "{\"status\":\"error\",\"error\":\"apple_connect_failed\"}";
			return 502;
		}

		id respPl = [NSPropertyListSerialization propertyListWithData:respData options:0 format:NULL error:nil];
		NSDictionary *fields = [respPl isKindOfClass:[NSDictionary class]] ? (NSDictionary *)respPl : nil;

		std::string ft_str;
		std::string msg_str;
		if (fields != nil) {
			id ftObj = fields[@"failureType"];
			if ([ftObj isKindOfClass:[NSString class]]) ft_str = [(NSString *)ftObj UTF8String];
			else if ([ftObj isKindOfClass:[NSNumber class]]) ft_str = [[(NSNumber *)ftObj stringValue] UTF8String];
			if ([fields[@"customerMessage"] isKindOfClass:[NSString class]]) {
				msg_str += [(NSString *)fields[@"customerMessage"] UTF8String];
			}
			id dlg = fields[@"dialog"];
			if ([dlg isKindOfClass:[NSDictionary class]]) {
				NSDictionary *dd = (NSDictionary *)dlg;
				if ([dd[@"message"] isKindOfClass:[NSString class]]) {
					msg_str += " ";
					msg_str += [(NSString *)dd[@"message"] UTF8String];
				}
				if ([dd[@"explanation"] isKindOfClass:[NSString class]]) {
					msg_str += " ";
					msg_str += [(NSString *)dd[@"explanation"] UTF8String];
				}
			}
		}

		if (rw_fp_enroll_is_limit_failure(ft_str.c_str(), msg_str.c_str())) {
			rw_fp_enroll::secure_zero(payload, sizeof(payload));
			rw_fp_enroll::secure_zero(hw6, sizeof(hw6));
			mark_limit_reached_locked(dsid);
			last_status = "limit_reached";
			last_error = ft_str.empty() ? "max_5_computers" : ("failureType_" + ft_str);
			save_state_locked();
			pthread_mutex_unlock(&mu);
			ani_console_log("[redwood_anisetted] fp_enroll LIMIT REACHED (5 computers) dsid=%llu ft=%s\n",
			    (unsigned long long)dsid, ft_str.c_str());
			out_json = "{\"status\":\"limit_reached\",\"error\":\"max_5_computers\"}";
			return 409;
		}

		if (rw_fp_enroll_is_auth_expired(http_st, ft_str.c_str())) {
			rw_fp_enroll::secure_zero(payload, sizeof(payload));
			rw_fp_enroll::secure_zero(hw6, sizeof(hw6));
			last_status = "session_expired";
			last_error = ft_str.empty() ? ("http_" + std::to_string(http_st)) : ("failureType_" + ft_str);
			backoff_dsid = dsid;
			backoff_until_ms = rw_ani_monotonic_ms() + 60000LL;
			save_state_locked();
			pthread_mutex_unlock(&mu);
			ani_console_log("[redwood_anisetted] fp_enroll session expired http=%ld ft=%s\n",
			    http_st, ft_str.c_str());
			out_json = "{\"status\":\"session_expired\",\"error\":\"auth_expired\"}";
			return 401;
		}

		NSData *kbData = (fields != nil && [fields[@"keybag"] isKindOfClass:[NSData class]])
		    ? (NSData *)fields[@"keybag"] : nil;
		if (http_st != 200 || !ft_str.empty() || kbData.length == 0) {
			rw_fp_enroll::secure_zero(payload, sizeof(payload));
			rw_fp_enroll::secure_zero(hw6, sizeof(hw6));
			char ebuf[128];
			snprintf(ebuf, sizeof(ebuf), "http_%ld_ft_%s_kb_%lu",
			    http_st, ft_str.empty() ? "none" : ft_str.c_str(), (unsigned long)kbData.length);
			last_status = "rejected";
			last_error = ebuf;
			backoff_dsid = dsid;
			backoff_until_ms = rw_ani_monotonic_ms() + 60000LL;
			save_state_locked();
			pthread_mutex_unlock(&mu);
			ani_console_log("[redwood_anisetted] fp_enroll rejected: %s\n", ebuf);
			NSDictionary *ed = @{
				@"status": @"error",
				@"error": @"authorize_rejected",
				@"http_status": @(http_st),
				@"failure_type": rw_safe_nsstr(ft_str.c_str(), @""),
			};
			NSData *ej = [NSJSONSerialization dataWithJSONObject:ed options:0 error:nil];
			out_json = ej.length ? std::string((const char *)ej.bytes, ej.length) : "{\"status\":\"error\"}";
			return 502;
		}

		rw_fp_enroll::EnrollResult eres;
		std::string uerr;
		bool unwrapped = rw_fp_enroll::unwrap_keybag_to_keys(
		    (const uint8_t *)kbData.bytes, kbData.length, payload, hw6, dsid, eres, &uerr);
		rw_fp_enroll::secure_zero(payload, sizeof(payload));
		rw_fp_enroll::secure_zero(hw6, sizeof(hw6));
		if (!unwrapped || eres.keys.empty()) {
			eres.clear();
			last_status = "unwrap_failed";
			last_error = uerr.empty() ? "keybag_unwrap_failed" : uerr;
			backoff_dsid = dsid;
			backoff_until_ms = rw_ani_monotonic_ms() + 60000LL;
			save_state_locked();
			pthread_mutex_unlock(&mu);
			ani_console_log("[redwood_anisetted] fp_enroll unwrap failed: %s (kb=%lu)\n",
			    last_error.c_str(), (unsigned long)kbData.length);
			NSDictionary *ed = @{
				@"status": @"error",
				@"error": @"unwrap_failed",
				@"detail": rw_safe_nsstr(uerr.c_str(), @"unwrap_failed"),
			};
			NSData *ej = [NSJSONSerialization dataWithJSONObject:ed options:0 error:nil];
			out_json = ej.length ? std::string((const char *)ej.bytes, ej.length) : "{\"status\":\"error\"}";
			return 500;
		}

		g_fpdec.ensure_cred_dir();
		size_t written = 0u;
		NSMutableArray *writtenSels = [NSMutableArray arrayWithCapacity:eres.keys.size()];
		for (const auto &ak : eres.keys) {
			char fn[32] = "";
			if (!rw_fp_enroll_format_cred_name(eres.user_id, ak.key_id, fn)) continue;
			std::string full = g_fpdec.cred_dir + "/" + fn;
			if (atomic_write_file(full, ak.credential, rw_fp_enroll::kModelKeyBytes, 0600)) {
				written++;
				char sel[24];
				snprintf(sel, sizeof(sel), "%08x_%08x", eres.user_id, ak.key_id);
				[writtenSels addObject:[NSString stringWithUTF8String:sel]];
			}
		}
		uint32_t uid_done = eres.user_id;
		eres.clear();

		last_user_id = uid_done;
		last_keys_written = written;
		last_status = (written > 0u) ? "enrolled" : "write_failed";
		last_error = (written > 0u) ? "" : "cred_write_failed";
		if (written > 0u) {
			record_enrolled_dsid_locked(dsid, uid_done);
		}
		backoff_dsid = 0ULL;
		backoff_until_ms = 0LL;
		save_state_locked();
		pthread_mutex_unlock(&mu);

		ani_console_log("[redwood_anisetted] fp_enroll OK user=%08x keys_written=%zu (zero-VM)\n",
		    uid_done, written);

		std::string scan_json = g_fpdec.run_scan_sync("auto_enroll");
		NSDictionary *okd = @{
			@"status": @"ok",
			@"user_id": [NSString stringWithFormat:@"%08x", uid_done],
			@"keys_written": @((unsigned long long)written),
			@"selectors": writtenSels,
		};
		NSData *okj = [NSJSONSerialization dataWithJSONObject:okd options:0 error:nil];
		out_json = okj.length ? std::string((const char *)okj.bytes, okj.length) : "{\"status\":\"ok\"}";
		(void)scan_json;
		return (written > 0u) ? 200 : 500;
	}

	static bool save_meta_locked_helper(void) {
		return g_state.save_meta_locked();
	}
};

static FairPlayAutoEnroll g_fpenroll;

/* ============================================================================
 * In-Memory Configurator Session & Acquire Pipeline (adapted from iauth PR #25/#33)
 * - Captures accountsd's already-authenticated Configurator/2.21 /auth/v1/native
 *   session (memory-only, zero extra /auth/v1/native calls, zero secrets logged/on disk).
 * - Acquires plaintext universal iOS IPA + SINF via:
 *     1) DownloadDispatch ent/download (on 9610 + auto_purchase -> MZFinance buyProduct STDQ/GAME)
 *     2) Optional MDM iOS externalVersionId lookup retry when requested evid is refused
 *     3) MZFinance volumeStoreDownloadProduct fallback
 *     4) DownloadDispatch /r/redownload fallback
 * ============================================================================ */

static std::string
rw_cfg_scalar_str(id obj)
{
	if ([obj isKindOfClass:[NSString class]]) {
		const char *s = [(NSString *)obj UTF8String];
		return s ? std::string(s) : std::string();
	}
	if ([obj isKindOfClass:[NSNumber class]]) {
		NSString *ns = [(NSNumber *)obj stringValue];
		const char *s = ns.UTF8String;
		return s ? std::string(s) : std::string();
	}
	return std::string();
}

static bool
rw_cfg_is_digits(const std::string &s)
{
	if (s.empty()) return false;
	for (char c : s) {
		if (c < '0' || c > '9') return false;
	}
	return true;
}

static bool
rw_cfg_safe_hdr_str(const std::string &s, size_t max_len)
{
	if (s.empty() || s.size() > max_len) return false;
	for (unsigned char c : s) {
		if (c < 0x20u || c == 0x7fu || c == '\r' || c == '\n') return false;
	}
	return true;
}

static std::string
rw_cfg_extract_pod(const std::string &host)
{
	if (host.size() < 2u || (host[0] != 'p' && host[0] != 'P')) return "";
	size_t i = 1u;
	while (i < host.size() && host[i] >= '0' && host[i] <= '9') i++;
	if (i > 1u && (i == host.size() || host[i] == '-')) {
		return host.substr(1u, i - 1u);
	}
	return "";
}

static std::string
rw_cfg_norm_storefront(const std::string &sf)
{
	if (sf.empty()) return "143465-19,29";
	if (sf.size() >= 3u) {
		std::string tail = sf.substr(sf.size() - 3u);
		if (tail == ",32" || tail == ",34" || tail == ",42") {
			return sf.substr(0u, sf.size() - 3u) + ",29";
		}
	}
	return sf;
}

static std::string
rw_cfg_format_cookies(const std::unordered_map<std::string, std::string> &jar)
{
	std::string out;
	for (const auto &kv : jar) {
		if (kv.first.empty()) continue;
		if (!out.empty()) out += "; ";
		out += kv.first;
		out += "=";
		out += kv.second;
	}
	return out;
}

static void
rw_cfg_merge_cookie_hdr(std::unordered_map<std::string, std::string> &jar, const std::string &hdr)
{
	size_t pos = 0u;
	while (pos < hdr.size() && jar.size() < 64u) {
		size_t semi = hdr.find(';', pos);
		std::string part = (semi == std::string::npos) ? hdr.substr(pos) : hdr.substr(pos, semi - pos);
		size_t s = 0u;
		while (s < part.size() && (part[s] == ' ' || part[s] == '\t')) s++;
		size_t eq = part.find('=', s);
		if (eq != std::string::npos && eq > s) {
			std::string k = part.substr(s, eq - s);
			std::string v = part.substr(eq + 1u);
			if (rw_cfg_safe_hdr_str(k, 128u) && v.size() <= 4096u &&
			    k.find(' ') == std::string::npos) {
				bool ok = true;
				for (unsigned char c : v) {
					if (c < 0x20u || c == 0x7fu || c == ';') { ok = false; break; }
				}
				if (ok) jar[k] = v;
			}
		}
		if (semi == std::string::npos) break;
		pos = semi + 1u;
	}
}

static NSData *
rw_cfg_encode_xml_plist(NSDictionary *dict)
{
	if (![dict isKindOfClass:[NSDictionary class]]) return nil;
	return [NSPropertyListSerialization dataWithPropertyList:dict
	                                                format:NSPropertyListXMLFormat_v1_0
	                                               options:0
	                                                 error:nil];
}

static NSDictionary *
rw_cfg_parse_plist_dict(NSData *data)
{
	if (data.length == 0) return nil;
	id obj = [NSPropertyListSerialization propertyListWithData:data options:0 format:NULL error:nil];
	return [obj isKindOfClass:[NSDictionary class]] ? (NSDictionary *)obj : nil;
}

static std::string
rw_cfg_sanitize_msg(const std::string &raw)
{
	char buf[96];
	rw_auth_sanitize_diag_str(raw.c_str(), buf, sizeof(buf), true);
	return std::string(buf);
}

struct CfgSession {
	std::string dsid;
	std::string password_token;
	std::string pod;
	std::string storefront;
	std::string guid;
	std::unordered_map<std::string, std::string> cookies;
	int64_t saved_at_ms = 0LL;

	bool valid(void) const {
		return !dsid.empty() && !password_token.empty();
	}
};

struct CfgManager {
	pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
	CfgSession sess;

	int set_session_json(const std::vector<uint8_t> &body, std::string &out_json) {
		out_json.clear();
		if (body.empty()) {
			out_json = "{\"ok\":false,\"error\":\"empty_body\"}";
			return 400;
		}
		NSData *raw = [NSData dataWithBytes:body.data() length:body.size()];
		id obj = [NSJSONSerialization JSONObjectWithData:raw options:0 error:nil];
		if (![obj isKindOfClass:[NSDictionary class]]) {
			out_json = "{\"ok\":false,\"error\":\"invalid_json\"}";
			return 400;
		}
		NSDictionary *j = (NSDictionary *)obj;
		std::string dsid = rw_cfg_scalar_str(j[@"dsid"]);
		std::string tok = rw_cfg_scalar_str(j[@"password_token"]);
		if (!rw_cfg_is_digits(dsid) || !rw_cfg_safe_hdr_str(tok, 4096u)) {
			out_json = "{\"ok\":false,\"error\":\"missing_dsid_or_token\"}";
			return 400;
		}
		std::string pod = rw_cfg_scalar_str(j[@"pod"]);
		if (!pod.empty() && !rw_cfg_is_digits(pod)) {
			pod = rw_cfg_extract_pod(pod);
		}
		std::string sf = rw_cfg_norm_storefront(rw_cfg_scalar_str(j[@"storefront"]));
		if (!rw_cfg_safe_hdr_str(sf, 64u)) sf = "143465-19,29";
		std::string guid = rw_cfg_scalar_str(j[@"guid"]);

		std::unordered_map<std::string, std::string> ck_jar;
		id ckDict = j[@"cookies"];
		if ([ckDict isKindOfClass:[NSDictionary class]]) {
			NSDictionary *cd = (NSDictionary *)ckDict;
			for (id k in cd) {
				if (ck_jar.size() >= 64u) break;
				std::string ks = rw_cfg_scalar_str(k);
				std::string vs = rw_cfg_scalar_str(cd[k]);
				if (rw_cfg_safe_hdr_str(ks, 128u) && vs.size() <= 4096u &&
				    ks.find(' ') == std::string::npos &&
				    vs.find('\r') == std::string::npos && vs.find('\n') == std::string::npos) {
					ck_jar[ks] = vs;
				}
			}
		}
		std::string ckHdr = rw_cfg_scalar_str(j[@"cookie_header"]);
		if (!ckHdr.empty()) {
			rw_cfg_merge_cookie_hdr(ck_jar, ckHdr);
		}
		if (pod.empty()) {
			auto it = ck_jar.find("itspod");
			if (it != ck_jar.end() && rw_cfg_is_digits(it->second)) {
				pod = it->second;
			}
		}

		pthread_mutex_lock(&mu);
		sess.dsid = dsid;
		sess.password_token = tok;
		sess.pod = pod;
		sess.storefront = sf;
		sess.guid = guid;
		sess.cookies = std::move(ck_jar);
		sess.saved_at_ms = rw_ani_monotonic_ms();
		size_t ck_cnt = sess.cookies.size();
		pthread_mutex_unlock(&mu);

		ani_console_log("[redwood_anisetted] CFG session updated dsid=%s pod=%s sf=%s cookies=%zu tok_len=%zu\n",
		    dsid.c_str(), pod.empty() ? "default" : pod.c_str(), sf.c_str(), ck_cnt, tok.size());
		out_json = "{\"ok\":true,\"authenticated\":true}";
		return 200;
	}

	void erase_session(const std::string &rejected_token) {
		pthread_mutex_lock(&mu);
		if (!rejected_token.empty() && sess.password_token != rejected_token) {
			pthread_mutex_unlock(&mu);
			return;
		}
		if (!sess.password_token.empty()) {
			rw_fp_enroll::secure_zero(sess.password_token.data(), sess.password_token.size());
		}
		sess = CfgSession{};
		pthread_mutex_unlock(&mu);
	}

	std::string status_json(void) {
		pthread_mutex_lock(&mu);
		bool auth = sess.valid();
		std::string dsid = auth ? sess.dsid : "";
		std::string pod = auth ? sess.pod : "";
		std::string sf = auth ? sess.storefront : "";
		size_t ck_cnt = auth ? sess.cookies.size() : 0u;
		int64_t age_sec = (auth && sess.saved_at_ms > 0LL)
		    ? ((rw_ani_monotonic_ms() - sess.saved_at_ms) / 1000LL) : 0LL;
		pthread_mutex_unlock(&mu);
		if (age_sec < 0LL) age_sec = 0LL;
		NSDictionary *d = @{
			@"authenticated": @(auth),
			@"dsid": rw_safe_nsstr(dsid.c_str(), @""),
			@"pod": rw_safe_nsstr(pod.c_str(), @""),
			@"storefront": rw_safe_nsstr(sf.c_str(), @""),
			@"cookie_count": @((unsigned long long)ck_cnt),
			@"age_sec": @((long long)age_sec),
			@"has_token": @(auth),
		};
		NSData *j = [NSJSONSerialization dataWithJSONObject:d options:0 error:nil];
		return j.length ? std::string((const char *)j.bytes, j.length) : "{\"authenticated\":false}";
	}

	static std::string lookup_ios_external_version(uint64_t itemId, const std::string &cc) {
		NSDictionary *hdrs = @{
			@"User-Agent": @RW_ANI_STORE_USER_AGENT,
			@"Accept": @"application/json",
		};
		static const char *const kPlatforms[3] = { "enterprisestore", "iphone", "ipad" };
		NSString *idKey = [NSString stringWithFormat:@"%llu", (unsigned long long)itemId];
		for (int i = 0; i < 3; i++) {
			NSString *urlStr = [NSString stringWithFormat:
			    @"https://uclient-api.itunes.apple.com/WebObjects/MZStorePlatform.woa/wa/lookup"
			     "?version=2&id=%llu&p=mdm-lockup&caller=MDM&platform=%s&cc=%s&l=en",
			    (unsigned long long)itemId, kPlatforms[i], cc.c_str()];
			NSURL *u = [NSURL URLWithString:urlStr];
			if (u == nil) continue;
			AniHttpResp r = https_apple_nsurlsession_ex(@"GET", u, hdrs, nil, true, 8.0);
			if (r.status != 200 || r.data.length == 0) continue;
			id obj = [NSJSONSerialization JSONObjectWithData:r.data options:0 error:nil];
			if (![obj isKindOfClass:[NSDictionary class]]) continue;
			NSDictionary *results = [((NSDictionary *)obj)[@"results"] isKindOfClass:[NSDictionary class]]
			    ? (NSDictionary *)((NSDictionary *)obj)[@"results"] : nil;
			NSDictionary *entry = [results[idKey] isKindOfClass:[NSDictionary class]]
			    ? (NSDictionary *)results[idKey] : nil;
			NSArray *offers = [entry[@"offers"] isKindOfClass:[NSArray class]]
			    ? (NSArray *)entry[@"offers"] : nil;
			if (offers.count == 0 || ![offers[0] isKindOfClass:[NSDictionary class]]) continue;
			NSDictionary *ver = [((NSDictionary *)offers[0])[@"version"] isKindOfClass:[NSDictionary class]]
			    ? (NSDictionary *)((NSDictionary *)offers[0])[@"version"] : nil;
			std::string extId = rw_cfg_scalar_str(ver[@"externalId"]);
			if (!extId.empty() && extId != "0" && rw_cfg_is_digits(extId)) {
				return extId;
			}
		}
		return "";
	}

	NSDictionary *snapshot_store_amd(bool force_reprov) {
		std::string js = g_state.build_store_headers_json(force_reprov);
		if (js.empty()) return nil;
		id parsed = [NSJSONSerialization JSONObjectWithData:[NSData dataWithBytes:js.data() length:js.size()]
		                                            options:0 error:nil];
		return [parsed isKindOfClass:[NSDictionary class]] ? (NSDictionary *)parsed : nil;
	}

	int acquire_sync(const std::vector<uint8_t> &body, std::vector<uint8_t> &plist_out,
	    std::string &err_json) {
		plist_out.clear();
		err_json.clear();
		if (body.empty()) {
			err_json = "{\"ok\":false,\"error\":\"empty_body\"}";
			return 400;
		}
		NSData *raw = [NSData dataWithBytes:body.data() length:body.size()];
		id obj = [NSJSONSerialization JSONObjectWithData:raw options:0 error:nil];
		if (![obj isKindOfClass:[NSDictionary class]]) {
			err_json = "{\"ok\":false,\"error\":\"invalid_json\"}";
			return 400;
		}
		NSDictionary *j = (NSDictionary *)obj;
		std::string itemStr = rw_cfg_scalar_str(j[@"item_id"]);
		uint64_t itemId = rw_cfg_is_digits(itemStr) ? strtoull(itemStr.c_str(), NULL, 10) : 0ULL;
		if (itemId == 0ULL) {
			err_json = "{\"ok\":false,\"error\":\"missing_item_id\"}";
			return 400;
		}
		std::string reqEvid = rw_cfg_scalar_str(j[@"external_version_id"]);
		if (reqEvid == "0" || !rw_cfg_is_digits(reqEvid)) reqEvid.clear();
		std::string reqDsid = rw_cfg_scalar_str(j[@"dsid"]);
		std::string reqPod = rw_cfg_scalar_str(j[@"pod"]);
		if (!reqPod.empty() && !rw_cfg_is_digits(reqPod)) reqPod = rw_cfg_extract_pod(reqPod);
		std::string reqSf = rw_cfg_scalar_str(j[@"storefront"]);
		std::string reqTok = rw_cfg_scalar_str(j[@"x_token"]);
		std::string reqCookie = rw_cfg_scalar_str(j[@"cookie"]);
		bool autoPurchase = ([j[@"auto_purchase"] isKindOfClass:[NSNumber class]] &&
		    [(NSNumber *)j[@"auto_purchase"] boolValue]);
		bool savedOnly = ([j[@"saved_session_only"] isKindOfClass:[NSNumber class]] &&
		    [(NSNumber *)j[@"saved_session_only"] boolValue]);

		std::string guid;
		pthread_mutex_lock(&g_state.mu);
		bool had_guid = !g_state.store_guid.empty();
		g_state.ensure_identity_locked();
		if (!had_guid) {
			(void)mkdir("/private/var/hakios_sapd", 0755);
			(void)mkdir(g_state.state_dir.c_str(), 0700);
			(void)chmod(g_state.state_dir.c_str(), 0700);
			(void)g_state.save_meta_locked();
		}
		guid = g_state.store_guid;
		pthread_mutex_unlock(&g_state.mu);

		uint8_t hw6[6] = { 0 };
		if (guid.size() != 12u || !hex_to_bytes(guid.c_str(), hw6, 6u)) {
			err_json = "{\"ok\":false,\"error\":\"invalid_store_guid\"}";
			return 500;
		}
		for (char &ch : guid) {
			if (ch >= 'a' && ch <= 'f') ch = (char)(ch - ('a' - 'A'));
		}

		CfgSession saved;
		pthread_mutex_lock(&mu);
		saved = sess;
		pthread_mutex_unlock(&mu);

		struct CredCand {
			const char *tag;
			bool is_saved;
			std::string dsid;
			std::string token;
			std::string pod;
			std::string storefront;
			std::string cookie_hdr;
		};
		std::vector<CredCand> cands;
		if (saved.valid() && (reqDsid.empty() || saved.dsid == reqDsid)) {
			std::string ck = rw_cfg_format_cookies(saved.cookies);
			if (ck.empty()) ck = reqCookie;
			cands.push_back({
				"cfg_session", true, saved.dsid, saved.password_token,
				saved.pod.empty() ? reqPod : saved.pod,
				rw_cfg_norm_storefront(saved.storefront.empty() ? reqSf : saved.storefront),
				ck,
			});
		}
		if (!savedOnly && !reqDsid.empty() && !reqTok.empty() &&
		    (cands.empty() || cands[0].token != reqTok)) {
			cands.push_back({
				"store_xtoken", false, reqDsid, reqTok, reqPod,
				rw_cfg_norm_storefront(reqSf), reqCookie,
			});
		}
		if (cands.empty()) {
			err_json = "{\"ok\":false,\"needs_auth\":true,\"error\":\"no_configurator_session\"}";
			return 401;
		}

		uint8_t serial9[9] = { 0x54u, 0xc8u, 0xb0u, 0xa9u, 0x88u, hw6[2], hw6[3], hw6[4], hw6[5] };
		NSString *serialB64 = [[NSData dataWithBytes:serial9 length:sizeof(serial9)] base64EncodedStringWithOptions:0];
		std::string lastErr = "acquire_failed";
		bool anyAuthErr = false;

		for (const auto &cred : cands) {
			uint64_t dsidNum = rw_cfg_is_digits(cred.dsid) ? strtoull(cred.dsid.c_str(), NULL, 10) : 0ULL;
			if (dsidNum == 0ULL) continue;
			std::string cc = rw_store_country_code_for_storefront(cred.storefront.c_str());

			std::string evid = reqEvid;
			if (evid.empty()) {
				evid = lookup_ios_external_version(itemId, cc);
				ani_console_log("[redwood_anisetted] CFG MDM lookup item=%llu cc=%s -> evid=%s\n",
				    (unsigned long long)itemId, cc.c_str(), evid.empty() ? "none" : evid.c_str());
			}

			std::string kbsyncB64;
			try {
				auto kb = apple_auth::generate_kbsync(dsidNum, apple_auth::ByteView(hw6, 6u));
				kbsyncB64 = apple_auth::base64(kb);
			} catch (const std::exception &) {
				lastErr = "kbsync_failed";
				continue;
			}

			auto make_hdrs = [&](NSString *contentType, bool includeTok, NSDictionary *amd) -> NSMutableDictionary * {
				NSMutableDictionary *h = [@{
					@"User-Agent": @RW_ANI_STORE_USER_AGENT,
					@"Content-Type": contentType,
					@"Accept": @"*/*",
					@"Accept-Language": @"en",
					@"X-Apple-Client-Application": @RW_DD_CONFIGURATOR_CLIENT_APP,
					@"X-Apple-TZ": @"0",
					@"X-Dsid": rw_safe_nsstr(cred.dsid.c_str(), @""),
					@"iCloud-DSID": rw_safe_nsstr(cred.dsid.c_str(), @""),
					@"X-Apple-Store-Front": rw_safe_nsstr(cred.storefront.c_str(), @"143465-19,29"),
				} mutableCopy];
				if (includeTok) {
					h[@"X-Token"] = rw_safe_nsstr(cred.token.c_str(), @"");
				}
				if (!cred.cookie_hdr.empty()) {
					h[@"Cookie"] = rw_safe_nsstr(cred.cookie_hdr.c_str(), @"");
				}
				if ([amd isKindOfClass:[NSDictionary class]]) {
					for (NSString *ak in @[ @"X-Apple-AMD", @"X-Apple-AMD-M", @"X-Apple-AMD-RINFO" ]) {
						id av = amd[ak];
						if ([av isKindOfClass:[NSString class]] && [(NSString *)av length] > 0) {
							h[ak] = (NSString *)av;
						}
					}
				}
				return h;
			};

			auto post_with_amd = [&](NSString *urlStr, NSString *contentType, NSDictionary *payload) -> AniHttpResp {
				NSData *bodyData = rw_cfg_encode_xml_plist(payload);
				AniHttpResp res;
				if (!bodyData.length) return res;
				NSDictionary *amd = snapshot_store_amd(false);
				for (int amdTry = 0; amdTry < 2; amdTry++) {
					NSURL *curU = [NSURL URLWithString:urlStr];
					NSString *origHost = curU.host.lowercaseString;
					for (int hop = 0; hop < 4 && curU != nil; hop++) {
						bool sameHost = (origHost != nil && [curU.host.lowercaseString isEqualToString:origHost]);
						res = https_apple_nsurlsession_ex(@"POST", curU,
						    make_hdrs(contentType, sameHost, amd), bodyData, false, 15.0);
						if ((res.status == 302 || res.status == 307) && res.location.length > 0) {
							NSURL *nextU = [NSURL URLWithString:res.location relativeToURL:curU].absoluteURL;
							if (nextU != nil && rw_store_is_apple_download_host(nextU.host.UTF8String)) {
								curU = nextU;
								continue;
							}
						}
						break;
					}
					bool needReprov = (res.amd_action.length > 0);
					if (!needReprov && res.status == 200 && res.data.length > 0) {
						NSDictionary *doc = rw_cfg_parse_plist_dict(res.data);
						if (doc && rw_cfg_scalar_str(doc[@"failureType"]) == "5392") needReprov = true;
					}
					if (!needReprov || amdTry == 1) break;
					amd = snapshot_store_amd(true);
				}
				return res;
			};

			auto try_extract = [&](const AniHttpResp &r, const char *stage,
			    std::string &failOut, std::string &msgOut) -> bool {
				failOut.clear();
				msgOut.clear();
				if (r.status != 200 || r.data.length == 0) {
					msgOut = "HTTP_" + std::to_string(r.status);
					return false;
				}
				NSDictionary *doc = rw_cfg_parse_plist_dict(r.data);
				if (!doc) {
					msgOut = "not_plist";
					return false;
				}
				failOut = rw_cfg_scalar_str(doc[@"failureType"]);
				msgOut = rw_cfg_sanitize_msg(rw_cfg_scalar_str(doc[@"customerMessage"]));
				if (!failOut.empty()) return false;
				NSArray *songs = [doc[@"songList"] isKindOfClass:[NSArray class]] ? (NSArray *)doc[@"songList"] : nil;
				if (songs.count == 0 || ![songs[0] isKindOfClass:[NSDictionary class]]) {
					msgOut = "no_songs";
					return false;
				}
				NSDictionary *it0 = (NSDictionary *)songs[0];
				if (it0[@"dpInfo"] != nil || it0[@"dp-info"] != nil) {
					msgOut = "has_dpinfo";
					return false;
				}
				NSString *uStr = [it0[@"URL"] isKindOfClass:[NSString class]] ? (NSString *)it0[@"URL"] : nil;
				NSURL *parsedU = uStr.length ? [NSURL URLWithString:uStr] : nil;
				if (!parsedU || ![parsedU.scheme.lowercaseString isEqualToString:@"https"] ||
				    !rw_store_is_apple_download_host(parsedU.host.UTF8String)) {
					msgOut = "bad_or_mac_asset";
					return false;
				}
				NSMutableDictionary *norm = [doc mutableCopy];
				norm[@"status"] = @0;
				norm[@"jingleDocType"] = @"purchaseSuccess";
				if (!norm[@"dsPersonId"]) {
					norm[@"dsPersonId"] = rw_safe_nsstr(cred.dsid.c_str(), @"");
				}
				[norm removeObjectForKey:@"failureType"];
				[norm removeObjectForKey:@"dialog"];
				[norm removeObjectForKey:@"authorized"];
				if ([norm[@"cancel-purchase-batch"] boolValue]) {
					[norm removeObjectForKey:@"cancel-purchase-batch"];
				}
				NSData *enc = rw_cfg_encode_xml_plist(norm);
				if (!enc.length) return false;
				plist_out.assign((const uint8_t *)enc.bytes, (const uint8_t *)enc.bytes + enc.length);
				NSArray *sinfs = [it0[@"sinfs"] isKindOfClass:[NSArray class]] ? (NSArray *)it0[@"sinfs"] : nil;
				ani_console_log("[redwood_anisetted] CFG acquire OK cred=%s stage=%s item=%llu evid=%s songs=%lu sinfs=%lu host=%s bytes=%zu\n",
				    cred.tag, stage, (unsigned long long)itemId,
				    evid.empty() ? "none" : evid.c_str(),
				    (unsigned long)songs.count, (unsigned long)sinfs.count,
				    parsedU.host.UTF8String ?: "?", plist_out.size());
				return true;
			};

			auto run_ent = [&](std::string &failOut, std::string &msgOut) -> bool {
				if (evid.empty()) { msgOut = "no_evid"; return false; }
				NSString *u = [NSString stringWithFormat:
				    @"https://downloaddispatch.itunes.apple.com/WebObjects/DownloadDispatch.woa/wa/ent/download?guid=%s",
				    guid.c_str()];
				NSDictionary *pl = @{
					@"creditDisplay": @"",
					@"guid": rw_safe_nsstr(guid.c_str(), @""),
					@"kbsync": rw_safe_nsstr(kbsyncB64.c_str(), @""),
					@"salableAdamId": [NSString stringWithFormat:@"%llu", (unsigned long long)itemId],
					@"serialNumber": serialB64 ?: @"",
					@"externalVersionId": rw_safe_nsstr(evid.c_str(), @""),
				};
				AniHttpResp r = post_with_amd(u, @"application/x-www-form-urlencoded; charset=utf-8", pl);
				return try_extract(r, "ent/download", failOut, msgOut);
			};

			auto run_free_buy = [&](std::string &failOut, std::string &msgOut) -> bool {
				NSString *host = cred.pod.empty()
				    ? @"buy.itunes.apple.com"
				    : [NSString stringWithFormat:@"p%s-buy.itunes.apple.com", cred.pod.c_str()];
				NSString *u = [NSString stringWithFormat:@"https://%@/WebObjects/MZFinance.woa/wa/buyProduct", host];
				static const char *const kPricings[2] = { "STDQ", "GAME" };
				for (int pi = 0; pi < 2; pi++) {
					NSDictionary *pl = @{
						@"appExtVrsId": @"0",
						@"buyWithoutAuthorization": @"true",
						@"clientCorrelationKey": [[NSUUID UUID] UUIDString],
						@"guid": rw_safe_nsstr(guid.c_str(), @""),
						@"hasAskedToFulfillPreorder": @"true",
						@"hasBeenAuthedForBuy": @YES,
						@"hasDoneAgeCheck": @"true",
						@"needDiv": @"0",
						@"origPage": [NSString stringWithFormat:@"Software-%llu", (unsigned long long)itemId],
						@"origPageLocation": @"Buy",
						@"price": @"0",
						@"pricingParameters": rw_safe_nsstr(kPricings[pi], @"STDQ"),
						@"productType": @"C",
						@"salableAdamId": @(itemId),
					};
					AniHttpResp r = post_with_amd(u, @"application/x-apple-plist", pl);
					failOut.clear();
					msgOut.clear();
					if (r.status == 500) {
						ani_console_log("[redwood_anisetted] CFG MZFinance buyProduct HTTP 500 (license exists) item=%llu\n",
						    (unsigned long long)itemId);
						return true;
					}
					if (r.status != 200 || r.data.length == 0) {
						msgOut = "HTTP_" + std::to_string(r.status);
						return false;
					}
					NSDictionary *doc = rw_cfg_parse_plist_dict(r.data);
					if (!doc) { msgOut = "not_plist"; return false; }
					failOut = rw_cfg_scalar_str(doc[@"failureType"]);
					msgOut = rw_cfg_sanitize_msg(rw_cfg_scalar_str(doc[@"customerMessage"]));
					std::string jdt = rw_cfg_scalar_str(doc[@"jingleDocType"]);
					bool st0 = ([doc[@"status"] isKindOfClass:[NSNumber class]] &&
					    [(NSNumber *)doc[@"status"] integerValue] == 0);
					ani_console_log("[redwood_anisetted] CFG MZFinance buyProduct cred=%s pp=%s item=%llu http=%ld fail=%s jdt=%s st0=%d msg=%s\n",
					    cred.tag, kPricings[pi], (unsigned long long)itemId, r.status,
					    failOut.empty() ? "none" : failOut.c_str(),
					    jdt.empty() ? "none" : jdt.c_str(), st0 ? 1 : 0, msgOut.c_str());
					if (failOut == "5002" || (failOut.empty() && jdt == "purchaseSuccess" && st0)) {
						return true;
					}
					if (failOut == "2059" && pi == 0) continue;
					return false;
				}
				return false;
			};

			std::string failCode, failMsg;
			auto run_ent_licensed = [&]() -> bool {
				if (run_ent(failCode, failMsg)) return true;
				ani_console_log("[redwood_anisetted] CFG ent/download miss cred=%s item=%llu fail=%s msg=%s\n",
				    cred.tag, (unsigned long long)itemId,
				    failCode.empty() ? "none" : failCode.c_str(), failMsg.c_str());
				if (failCode != "9610" || !autoPurchase) return false;
				std::string pFail, pMsg;
				if (!run_free_buy(pFail, pMsg)) {
					failCode = pFail;
					failMsg = pMsg;
					return false;
				}
				if (run_ent(failCode, failMsg)) return true;
				ani_console_log("[redwood_anisetted] CFG ent/download retry miss cred=%s item=%llu fail=%s msg=%s\n",
				    cred.tag, (unsigned long long)itemId,
				    failCode.empty() ? "none" : failCode.c_str(), failMsg.c_str());
				return false;
			};

			if (run_ent_licensed()) return 200;

			if (!reqEvid.empty() && failCode.empty() && failMsg != "HTTP_401") {
				std::string iosEvid = lookup_ios_external_version(itemId, cc);
				ani_console_log("[redwood_anisetted] CFG MDM retry lookup item=%llu cc=%s old=%s new=%s\n",
				    (unsigned long long)itemId, cc.c_str(), evid.c_str(),
				    iosEvid.empty() ? "none" : iosEvid.c_str());
				if (!iosEvid.empty() && iosEvid != evid) {
					evid = iosEvid;
					if (run_ent_licensed()) return 200;
				}
			}

			bool isAuthFail = (failCode == "1008" || failCode == "2034" || failCode == "2042" ||
			    failMsg.find("password has changed") != std::string::npos || failMsg == "HTTP_401");
			if (isAuthFail) {
				anyAuthErr = true;
				lastErr = failCode.empty() ? failMsg : ("auth_fail_" + failCode);
				if (cred.is_saved) {
					ani_console_log("[redwood_anisetted] CFG saved session rejected (%s); clearing\n", lastErr.c_str());
					erase_session(cred.token);
				}
				continue;
			}

			/* Step 3: volumeStoreDownloadProduct fallback */
			{
				NSString *host = cred.pod.empty()
				    ? @"buy.itunes.apple.com"
				    : [NSString stringWithFormat:@"p%s-buy.itunes.apple.com", cred.pod.c_str()];
				NSString *u = [NSString stringWithFormat:
				    @"https://%@/WebObjects/MZFinance.woa/wa/volumeStoreDownloadProduct?guid=%s",
				    host, guid.c_str()];
				NSMutableDictionary *pl = [@{
					@"creditDisplay": @"",
					@"guid": rw_safe_nsstr(guid.c_str(), @""),
					@"salableAdamId": @(itemId),
					@"serialNumber": @"0",
				} mutableCopy];
				if (!evid.empty()) pl[@"externalVersionId"] = rw_safe_nsstr(evid.c_str(), @"");
				AniHttpResp r = post_with_amd(u, @"application/x-apple-plist", pl);
				std::string vFail, vMsg;
				if (try_extract(r, "volumeStore", vFail, vMsg)) return 200;
				ani_console_log("[redwood_anisetted] CFG volumeStore miss cred=%s item=%llu fail=%s msg=%s\n",
				    cred.tag, (unsigned long long)itemId,
				    vFail.empty() ? "none" : vFail.c_str(), vMsg.c_str());
				if (!vFail.empty()) lastErr = "vol_" + vFail;
				else if (!vMsg.empty()) lastErr = vMsg;
			}

			/* Step 4: DownloadDispatch /r/redownload fallback */
			{
				NSString *u = [NSString stringWithFormat:
				    @"https://downloaddispatch.itunes.apple.com/r/redownload?guid=%s", guid.c_str()];
				NSMutableDictionary *pl = [@{
					@"creditDisplay": @"",
					@"guid": rw_safe_nsstr(guid.c_str(), @""),
					@"salableAdamId": @(itemId),
					@"serialNumber": @"0",
				} mutableCopy];
				if (!evid.empty()) pl[@"appExtVrsId"] = rw_safe_nsstr(evid.c_str(), @"");
				AniHttpResp r = post_with_amd(u, @"application/x-apple-plist", pl);
				std::string rFail, rMsg;
				if (try_extract(r, "redownload", rFail, rMsg)) return 200;
				ani_console_log("[redwood_anisetted] CFG redownload miss cred=%s item=%llu fail=%s msg=%s\n",
				    cred.tag, (unsigned long long)itemId,
				    rFail.empty() ? "none" : rFail.c_str(), rMsg.c_str());
				if (!failCode.empty()) lastErr = "ent_" + failCode;
				else if (!rFail.empty()) lastErr = "rdl_" + rFail;
			}
		}

		int retSt = anyAuthErr ? 401 : 502;
		NSDictionary *ed = @{
			@"ok": @NO,
			@"needs_auth": @(anyAuthErr),
			@"error": rw_safe_nsstr(lastErr.c_str(), @"acquire_failed"),
		};
		NSData *ej = [NSJSONSerialization dataWithJSONObject:ed options:0 error:nil];
		err_json = ej.length ? std::string((const char *)ej.bytes, ej.length) : "{\"ok\":false}";
		return retSt;
	}
};

static CfgManager g_cfg;

static void
send_all(int fd, const void *buf, size_t len)
{
	const uint8_t *p = (const uint8_t *)buf;
	size_t sent = 0;
	while (sent < len) {
		ssize_t n = send(fd, p + sent, len - sent, 0);
		if (n < 0 && errno == EINTR) continue;
		if (n <= 0) break;
		sent += (size_t)n;
	}
}

static void
send_http_bytes(int cfd, int status, const char *reason, const char *content_type,
    const void *data, size_t len)
{
	char hdr[256];
	int n = snprintf(hdr, sizeof(hdr),
	    "HTTP/1.1 %d %s\r\n"
	    "Content-Type: %s\r\n"
	    "Content-Length: %zu\r\n"
	    "Cache-Control: no-store\r\n"
	    "Connection: close\r\n\r\n",
	    status, reason, content_type ? content_type : "application/octet-stream", len);
	if (n > 0) {
		send_all(cfd, hdr, (size_t)n);
	}
	if (data != NULL && len > 0u) {
		send_all(cfd, data, len);
	}
}

static void
send_http_json(int cfd, int status, const char *reason, const std::string &body)
{
	send_http_bytes(cfd, status, reason, "application/json", body.data(), body.size());
}

static const char *
http_reason(int status)
{
	switch (status) {
	case 200: return "OK";
	case 400: return "Bad Request";
	case 401: return "Unauthorized";
	case 403: return "Forbidden";
	case 404: return "Not Found";
	case 405: return "Method Not Allowed";
	case 409: return "Conflict";
	case 413: return "Payload Too Large";
	case 429: return "Too Many Requests";
	case 500: return "Internal Server Error";
	case 502: return "Bad Gateway";
	case 503: return "Service Unavailable";
	default: return "Error";
	}
}

static bool
recv_http_request(int cfd, std::string &method_out, std::string &path_out,
    std::vector<uint8_t> &body_out, int &err_status_out)
{
	method_out.clear();
	path_out.clear();
	body_out.clear();
	err_status_out = 400;

	std::vector<uint8_t> raw;
	raw.reserve(1024u);
	size_t hdr_end = 0u;
	char chunk[2048];

	/* Phase 1: loop recv() until \r\n\r\n header boundary arrives */
	while (!rw_ani_find_hdr_end((const char *)raw.data(), raw.size(), &hdr_end)) {
		if (raw.size() >= RW_ANI_MAX_HDR_BYTES) {
			err_status_out = 400;
			return false;
		}
		size_t want = sizeof(chunk);
		if (raw.size() + want > RW_ANI_MAX_HDR_BYTES) {
			want = RW_ANI_MAX_HDR_BYTES - raw.size();
		}
		ssize_t n = recv(cfd, chunk, want, 0);
		if (n < 0 && errno == EINTR) {
			if (g_stop) {
				err_status_out = 0;
				return false;
			}
			continue;
		}
		if (n <= 0) {
			/* Clean EOF before any request bytes (probe / disconnected short connection): skip useless reply */
			err_status_out = (n == 0 && raw.empty()) ? 0 : 400;
			return false;
		}
		raw.insert(raw.end(), (const uint8_t *)chunk, (const uint8_t *)chunk + n);
	}

	/* Parse request line safely inside [0, hdr_end): reject NUL/control bytes & truncated paths */
	size_t rl_end = 0u;
	while (rl_end + 1u < hdr_end && !(raw[rl_end] == '\r' && raw[rl_end + 1u] == '\n')) {
		unsigned char c = raw[rl_end];
		if (c < 0x20u || c == 0x7fu) {
			err_status_out = 400;
			return false;
		}
		rl_end++;
	}
	const char *rl = (const char *)raw.data();
	size_t sp1 = 0u;
	while (sp1 < rl_end && rl[sp1] != ' ') sp1++;
	if (sp1 == 0u || sp1 > 15u || sp1 + 1u >= rl_end) {
		err_status_out = 400;
		return false;
	}
	size_t pstart = sp1 + 1u;
	size_t sp2 = pstart;
	while (sp2 < rl_end && rl[sp2] != ' ') sp2++;
	size_t plen = sp2 - pstart;
	if (plen == 0u || plen > 255u || rl[pstart] != '/') {
		err_status_out = 400;
		return false;
	}
	if (sp2 < rl_end) {
		size_t vstart = sp2 + 1u;
		if (rl_end - vstart < 7u || memcmp(rl + vstart, "HTTP/1.", 7u) != 0) {
			err_status_out = 400;
			return false;
		}
	}
	method_out.assign(rl, sp1);
	path_out.assign(rl + pstart, plen);

	size_t content_len = 0u;
	if (!rw_ani_parse_content_length((const char *)raw.data(), hdr_end, &content_len, &err_status_out)) {
		return false;
	}

	/* Phase 2: loop recv() until exact Content-Length body bytes are assembled */
	size_t total_need = hdr_end + content_len;
	while (raw.size() < total_need) {
		size_t remain = total_need - raw.size();
		size_t want = remain < sizeof(chunk) ? remain : sizeof(chunk);
		ssize_t n = recv(cfd, chunk, want, 0);
		if (n < 0 && errno == EINTR) {
			if (g_stop) {
				err_status_out = 0;
				return false;
			}
			continue;
		}
		if (n <= 0) {
			/* Clean EOF before any request bytes (probe / disconnected short connection): skip useless reply */
			err_status_out = (n == 0 && raw.empty()) ? 0 : 400;
			return false;
		}
		raw.insert(raw.end(), (const uint8_t *)chunk, (const uint8_t *)chunk + n);
	}
	if (content_len > 0u) {
		body_out.assign(raw.begin() + (ptrdiff_t)hdr_end, raw.begin() + (ptrdiff_t)total_need);
	}
	return true;
}

static bool
parse_query_params(const char *path, uint64_t *dsid_out, uint32_t *sid_out, std::string *hw_out)
{
	if (dsid_out != NULL) *dsid_out = 0ULL;
	if (sid_out != NULL) *sid_out = 0u;
	if (hw_out != NULL) hw_out->clear();
	const char *q = strchr(path, '?');
	if (q == NULL) return true;
	q++;
	while (*q != '\0') {
		const char *amp = strchr(q, '&');
		size_t plen = amp != NULL ? (size_t)(amp - q) : strlen(q);
		if (plen > 5u && strncmp(q, "dsid=", 5u) == 0 && dsid_out != NULL) {
			uint64_t v = 0ULL;
			if (rw_ani_parse_positive_dsid(q + 5u, plen - 5u, &v)) {
				*dsid_out = v;
			}
		} else if (plen > 11u && strncmp(q, "session_id=", 11u) == 0 && sid_out != NULL) {
			uint32_t s = 0u;
			if (rw_ani_parse_u32_nonzero(q + 11u, plen - 11u, &s)) {
				*sid_out = s;
			}
		} else if (plen > 3u && strncmp(q, "hw=", 3u) == 0 && hw_out != NULL) {
			size_t vlen = plen - 3u;
			if (vlen == 12u || vlen == 40u) {
				hw_out->assign(q + 3u, vlen);
			}
		}
		if (!amp) break;
		q = amp + 1;
	}
	return true;
}

static bool
path_is_endpoint(const char *path, const char *ep)
{
	size_t n = strlen(ep);
	return strncmp(path, ep, n) == 0 && (path[n] == '\0' || path[n] == '?');
}

static volatile int32_t g_async_workers = 0;
#define RW_ANI_MAX_ASYNC_WORKERS 8

static bool
rw_try_acquire_async_worker(void)
{
	int32_t cur = __atomic_load_n(&g_async_workers, __ATOMIC_ACQUIRE);
	while (cur < RW_ANI_MAX_ASYNC_WORKERS) {
		if (__atomic_compare_exchange_n(&g_async_workers, &cur, cur + 1,
		        false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
			return true;
		}
	}
	return false;
}

static void
rw_release_async_worker(void)
{
	__atomic_sub_fetch(&g_async_workers, 1, __ATOMIC_ACQ_REL);
}

static void
handle_client(int cfd)
{
	@autoreleasepool {
		struct timeval tv = { 2, 0 };
		(void)setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
		(void)setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

		std::string method_str, path_str;
		std::vector<uint8_t> req_body;
		int err_st = 400;
		if (!recv_http_request(cfd, method_str, path_str, req_body, err_st)) {
			if (err_st != 0) {
				send_http_json(cfd, err_st, http_reason(err_st),
				    err_st == 413 ? "{\"error\":\"payload_too_large\"}" : "{\"error\":\"bad_request\"}");
			}
			close(cfd);
			return;
		}
		const char *method = method_str.c_str();
		const char *path = path_str.c_str();

		if (strcmp(path, "/health") == 0) {
			send_http_json(cfd, 200, "OK", g_state.build_health_json());
			close(cfd);
			return;
		}
		if (path_is_endpoint(path, "/identity")) {
			if (strcmp(method, "GET") != 0) {
				send_http_json(cfd, 405, "Method Not Allowed", "{\"error\":\"method_not_allowed\"}");
				close(cfd);
				return;
			}
			send_http_json(cfd, 200, "OK", g_state.build_identity_json());
			close(cfd);
			return;
		}
		if (path_is_endpoint(path, "/sync")) {
			if (strcmp(method, "POST") != 0) {
				send_http_json(cfd, 405, "Method Not Allowed", "{\"error\":\"method_not_allowed\"}");
				close(cfd);
				return;
			}
			if (!rw_try_acquire_async_worker()) {
				send_http_json(cfd, 503, "Service Unavailable", "{\"error\":\"busy\"}");
				close(cfd);
				return;
			}
			struct SyncJob {
				int fd;
				std::vector<uint8_t> sim;
			};
			SyncJob *job = new (std::nothrow) SyncJob{ cfd, std::move(req_body) };
			if (job != NULL) {
				pthread_t th;
				if (pthread_create(&th, NULL, [](void *arg) -> void * {
					@autoreleasepool {
						SyncJob *j = (SyncJob *)arg;
						struct timeval rtv = { 20, 0 };
						(void)setsockopt(j->fd, SOL_SOCKET, SO_SNDTIMEO, &rtv, sizeof(rtv));
						std::string body;
						int st = g_state.synchronize_machine_json(j->sim, body);
						send_http_json(j->fd, st, http_reason(st), body);
						close(j->fd);
						delete j;
					}
					rw_release_async_worker();
					return NULL;
				}, job) == 0) {
					pthread_detach(th);
					return;
				}
				delete job;
			}
			rw_release_async_worker();
			send_http_json(cfd, 503, "Service Unavailable", "{\"error\":\"worker_spawn_failed\"}");
			close(cfd);
			return;
		}
		if (path_is_endpoint(path, "/login_code")) {
			if (strcmp(method, "GET") != 0) {
				send_http_json(cfd, 405, "Method Not Allowed", "{\"error\":\"method_not_allowed\"}");
				close(cfd);
				return;
			}
			std::string body = g_state.build_login_code_json();
			if (!body.empty()) {
				send_http_json(cfd, 200, "OK", body);
			} else {
				send_http_json(cfd, 503, "Service Unavailable", "{\"error\":\"login_code_unavailable\"}");
			}
			close(cfd);
			return;
		}
		if (path_is_endpoint(path, "/v1/fairplay/status")) {
			if (strcmp(method, "GET") != 0) {
				send_http_json(cfd, 405, "Method Not Allowed", "{\"error\":\"method_not_allowed\"}");
				close(cfd);
				return;
			}
			send_http_json(cfd, 200, "OK", g_fpdec.build_status_json());
			close(cfd);
			return;
		}
		if (path_is_endpoint(path, "/v1/fairplay/enroll_status")) {
			if (strcmp(method, "GET") != 0) {
				send_http_json(cfd, 405, "Method Not Allowed", "{\"error\":\"method_not_allowed\"}");
				close(cfd);
				return;
			}
			send_http_json(cfd, 200, "OK", g_fpenroll.build_status_json());
			close(cfd);
			return;
		}
		if (path_is_endpoint(path, "/v1/configurator/status")) {
			if (strcmp(method, "GET") != 0) {
				send_http_json(cfd, 405, "Method Not Allowed", "{\"error\":\"method_not_allowed\"}");
				close(cfd);
				return;
			}
			send_http_json(cfd, 200, "OK", g_cfg.status_json());
			close(cfd);
			return;
		}
		if (path_is_endpoint(path, "/v1/configurator/session")) {
			if (strcmp(method, "POST") != 0) {
				send_http_json(cfd, 405, "Method Not Allowed", "{\"error\":\"method_not_allowed\"}");
				close(cfd);
				return;
			}
			std::string body;
			int st = g_cfg.set_session_json(req_body, body);
			send_http_json(cfd, st, http_reason(st), body);
			close(cfd);
			return;
		}
		if (path_is_endpoint(path, "/v1/configurator/erase")) {
			if (strcmp(method, "POST") != 0) {
				send_http_json(cfd, 405, "Method Not Allowed", "{\"error\":\"method_not_allowed\"}");
				close(cfd);
				return;
			}
			std::string rej;
			if (!req_body.empty()) {
				id jo = [NSJSONSerialization JSONObjectWithData:[NSData dataWithBytes:req_body.data() length:req_body.size()]
				                                        options:0 error:nil];
				if ([jo isKindOfClass:[NSDictionary class]]) {
					rej = rw_cfg_scalar_str(((NSDictionary *)jo)[@"rejected_token"]);
				}
			}
			g_cfg.erase_session(rej);
			send_http_json(cfd, 200, "OK", "{\"ok\":true,\"erased\":true}");
			close(cfd);
			return;
		}
		if (path_is_endpoint(path, "/v1/configurator/acquire")) {
			if (strcmp(method, "POST") != 0) {
				send_http_json(cfd, 405, "Method Not Allowed", "{\"error\":\"method_not_allowed\"}");
				close(cfd);
				return;
			}
			if (!rw_try_acquire_async_worker()) {
				send_http_json(cfd, 503, "Service Unavailable", "{\"ok\":false,\"error\":\"busy\"}");
				close(cfd);
				return;
			}
			struct CfgAcquireJob {
				int fd;
				std::vector<uint8_t> body;
			};
			CfgAcquireJob *job = new (std::nothrow) CfgAcquireJob{ cfd, std::move(req_body) };
			if (job != NULL) {
				pthread_t th;
				if (pthread_create(&th, NULL, [](void *arg) -> void * {
					@autoreleasepool {
						CfgAcquireJob *j = (CfgAcquireJob *)arg;
						struct timeval rtv = { 55, 0 };
						(void)setsockopt(j->fd, SOL_SOCKET, SO_SNDTIMEO, &rtv, sizeof(rtv));
						std::vector<uint8_t> plist;
						std::string err_json;
						int st = g_cfg.acquire_sync(j->body, plist, err_json);
						if (st == 200 && !plist.empty()) {
							send_http_bytes(j->fd, 200, "OK", "application/x-apple-plist", plist.data(), plist.size());
						} else {
							send_http_json(j->fd, st, http_reason(st), err_json);
						}
						close(j->fd);
						delete j;
					}
					rw_release_async_worker();
					return NULL;
				}, job) == 0) {
					pthread_detach(th);
					return;
				}
				delete job;
			}
			rw_release_async_worker();
			send_http_json(cfd, 503, "Service Unavailable", "{\"ok\":false,\"error\":\"worker_spawn_failed\"}");
			close(cfd);
			return;
		}
		if (path_is_endpoint(path, "/v1/fairplay/auto_enroll")) {
			if (strcmp(method, "POST") != 0) {
				send_http_json(cfd, 405, "Method Not Allowed", "{\"error\":\"method_not_allowed\"}");
				close(cfd);
				return;
			}
			if (!rw_try_acquire_async_worker()) {
				send_http_json(cfd, 503, "Service Unavailable", "{\"error\":\"busy\"}");
				close(cfd);
				return;
			}
			struct FpEnrollJob {
				int fd;
				std::vector<uint8_t> body;
			};
			FpEnrollJob *job = new (std::nothrow) FpEnrollJob{ cfd, std::move(req_body) };
			if (job != NULL) {
				pthread_t th;
				if (pthread_create(&th, NULL, [](void *arg) -> void * {
					@autoreleasepool {
						FpEnrollJob *j = (FpEnrollJob *)arg;
						struct timeval etv = { 30, 0 };
						(void)setsockopt(j->fd, SOL_SOCKET, SO_SNDTIMEO, &etv, sizeof(etv));
						std::string resp;
						int st = g_fpenroll.enroll_sync(j->body, resp);
						if (!j->body.empty()) {
							rw_fp_enroll::secure_zero(j->body.data(), j->body.size());
						}
						send_http_json(j->fd, st, http_reason(st), resp);
						close(j->fd);
						delete j;
					}
					rw_release_async_worker();
					return NULL;
				}, job) == 0) {
					pthread_detach(th);
					return;
				}
				delete job;
			}
			rw_release_async_worker();
			send_http_json(cfd, 503, "Service Unavailable", "{\"error\":\"worker_spawn_failed\"}");
			close(cfd);
			return;
		}
		if (path_is_endpoint(path, "/v1/fairplay/scan")) {
			if (strcmp(method, "POST") != 0) {
				send_http_json(cfd, 405, "Method Not Allowed", "{\"error\":\"method_not_allowed\"}");
				close(cfd);
				return;
			}
			if (!rw_try_acquire_async_worker()) {
				send_http_json(cfd, 503, "Service Unavailable", "{\"error\":\"busy\"}");
				close(cfd);
				return;
			}
			struct FpScanJob {
				int fd;
			};
			FpScanJob *job = new (std::nothrow) FpScanJob{ cfd };
			if (job != NULL) {
				pthread_t th;
				if (pthread_create(&th, NULL, [](void *arg) -> void * {
					@autoreleasepool {
						FpScanJob *j = (FpScanJob *)arg;
						struct timeval stv = { 15, 0 };
						(void)setsockopt(j->fd, SOL_SOCKET, SO_SNDTIMEO, &stv, sizeof(stv));
						send_http_json(j->fd, 200, "OK", g_fpdec.run_scan_sync("http"));
						close(j->fd);
						delete j;
					}
					rw_release_async_worker();
					return NULL;
				}, job) == 0) {
					pthread_detach(th);
					return;
				}
				delete job;
			}
			rw_release_async_worker();
			send_http_json(cfd, 503, "Service Unavailable", "{\"error\":\"worker_spawn_failed\"}");
			close(cfd);
			return;
		}
		if (path_is_endpoint(path, "/v1/fairplay/decrypt")) {
			if (strcmp(method, "POST") != 0) {
				send_http_json(cfd, 405, "Method Not Allowed", "{\"error\":\"method_not_allowed\"}");
				close(cfd);
				return;
			}
			std::string bun_req((const char *)req_body.data(), req_body.size());
			char norm[1024];
			if (!rw_fpdec_normalize_bundle_path(g_fpdec.apps_root.c_str(), bun_req.c_str(), norm, sizeof(norm))) {
				send_http_json(cfd, 400, "Bad Request", "{\"error\":\"invalid_bundle_path\"}");
				close(cfd);
				return;
			}
			if (!rw_try_acquire_async_worker()) {
				send_http_json(cfd, 503, "Service Unavailable", "{\"error\":\"busy\"}");
				close(cfd);
				return;
			}
			struct FpDecryptJob {
				int fd;
				std::string bundle;
			};
			FpDecryptJob *job = new (std::nothrow) FpDecryptJob{ cfd, std::string(norm) };
			if (job != NULL) {
				pthread_t th;
				if (pthread_create(&th, NULL, [](void *arg) -> void * {
					@autoreleasepool {
						FpDecryptJob *j = (FpDecryptJob *)arg;
						struct timeval stv = { 15, 0 };
						(void)setsockopt(j->fd, SOL_SOCKET, SO_SNDTIMEO, &stv, sizeof(stv));
						send_http_json(j->fd, 200, "OK", g_fpdec.run_bundle_sync("installd_http", j->bundle));
						close(j->fd);
						delete j;
					}
					rw_release_async_worker();
					return NULL;
				}, job) == 0) {
					pthread_detach(th);
					return;
				}
				delete job;
			}
			rw_release_async_worker();
			send_http_json(cfd, 503, "Service Unavailable", "{\"error\":\"worker_spawn_failed\"}");
			close(cfd);
			return;
		}
		if (strcmp(path, "/shutdown") == 0) {
			/* Security gate: only honor loopback /shutdown after anisette_url.txt has been removed */
			if (g_state.state_dir == RW_ANI_DEFAULT_STATE_DIR &&
			    access("/private/var/hakios_sapd/anisette_url.txt", F_OK) != 0) {
				send_http_json(cfd, 200, "OK", "{\"status\":\"stopping\"}");
				g_stop = 1;
			} else {
				send_http_json(cfd, 403, "Forbidden", "{\"error\":\"still_enabled\"}");
			}
			close(cfd);
			return;
		}
		if (path_is_endpoint(path, "/kbsync")) {
			uint64_t dsid = 0ULL;
			std::string hw_opt;
			(void)parse_query_params(path, &dsid, NULL, &hw_opt);
			if (dsid == 0ULL) {
				send_http_json(cfd, 400, "Bad Request", "{\"error\":\"invalid_dsid\"}");
				close(cfd);
				return;
			}
			std::string body = g_state.build_kbsync_json(dsid, hw_opt);
			if (!body.empty()) {
				send_http_json(cfd, 200, "OK", body);
			} else {
				send_http_json(cfd, 500, "Internal Server Error", "{\"error\":\"kbsync_failed\"}");
			}
			close(cfd);
			return;
		}
		/* Store V1 MD (per-DSID) endpoints */
		if (path_is_endpoint(path, "/md")) {
			uint64_t dsid = 0ULL;
			(void)parse_query_params(path, &dsid, NULL, NULL);
			if (dsid == 0ULL) {
				send_http_json(cfd, 400, "Bad Request", "{\"error\":\"invalid_dsid\"}");
				close(cfd);
				return;
			}
			if (strcmp(method, "DELETE") == 0) {
				g_state.erase_md_profile(dsid);
				send_http_json(cfd, 200, "OK", "{\"status\":\"erased\"}");
				close(cfd);
				return;
			}
			std::string body;
			int st = g_state.build_md_headers_json(dsid, body);
			send_http_json(cfd, st, http_reason(st), body);
			close(cfd);
			return;
		}
		if (path_is_endpoint(path, "/md/start")) {
			if (strcmp(method, "POST") != 0) {
				send_http_json(cfd, 405, "Method Not Allowed", "{\"error\":\"method_not_allowed\"}");
				close(cfd);
				return;
			}
			uint64_t dsid = 0ULL;
			(void)parse_query_params(path, &dsid, NULL, NULL);
			if (dsid == 0ULL) {
				send_http_json(cfd, 400, "Bad Request", "{\"error\":\"invalid_dsid\"}");
				close(cfd);
				return;
			}
			std::string body;
			int st = g_state.start_provisioning_json(dsid, false, req_body, body);
			send_http_json(cfd, st, http_reason(st), body);
			close(cfd);
			return;
		}
		if (path_is_endpoint(path, "/md/finish")) {
			if (strcmp(method, "POST") != 0) {
				send_http_json(cfd, 405, "Method Not Allowed", "{\"error\":\"method_not_allowed\"}");
				close(cfd);
				return;
			}
			uint64_t dsid = 0ULL;
			uint32_t sid = 0u;
			(void)parse_query_params(path, &dsid, &sid, NULL);
			if (dsid == 0ULL || sid == 0u) {
				send_http_json(cfd, 400, "Bad Request", "{\"error\":\"invalid_dsid_or_session\"}");
				close(cfd);
				return;
			}
			std::string body;
			int st = g_state.finish_provisioning_json(dsid, false, sid, req_body, body);
			send_http_json(cfd, st, http_reason(st), body);
			close(cfd);
			return;
		}
		if (path_is_endpoint(path, "/md/erase")) {
			uint64_t dsid = 0ULL;
			(void)parse_query_params(path, &dsid, NULL, NULL);
			if (dsid == 0ULL) {
				send_http_json(cfd, 400, "Bad Request", "{\"error\":\"invalid_dsid\"}");
				close(cfd);
				return;
			}
			g_state.erase_md_profile(dsid);
			send_http_json(cfd, 200, "OK", "{\"status\":\"erased\"}");
			close(cfd);
			return;
		}
		/* Store V1.5 AMD (dsid=-1) server-driven provisioning & erase endpoints */
		if (path_is_endpoint(path, "/store/start")) {
			if (strcmp(method, "POST") != 0) {
				send_http_json(cfd, 405, "Method Not Allowed", "{\"error\":\"method_not_allowed\"}");
				close(cfd);
				return;
			}
			std::string body;
			int st = g_state.start_provisioning_json(UINT64_MAX, true, req_body, body);
			send_http_json(cfd, st, http_reason(st), body);
			close(cfd);
			return;
		}
		if (path_is_endpoint(path, "/store/finish")) {
			if (strcmp(method, "POST") != 0) {
				send_http_json(cfd, 405, "Method Not Allowed", "{\"error\":\"method_not_allowed\"}");
				close(cfd);
				return;
			}
			uint32_t sid = 0u;
			(void)parse_query_params(path, NULL, &sid, NULL);
			if (sid == 0u) {
				send_http_json(cfd, 400, "Bad Request", "{\"error\":\"invalid_session\"}");
				close(cfd);
				return;
			}
			std::string body;
			int st = g_state.finish_provisioning_json(UINT64_MAX, true, sid, req_body, body);
			send_http_json(cfd, st, http_reason(st), body);
			close(cfd);
			return;
		}
		if (path_is_endpoint(path, "/store/erase")) {
			g_state.erase_store_profile();
			send_http_json(cfd, 200, "OK", "{\"status\":\"erased\"}");
			close(cfd);
			return;
		}
		bool reprov = (path_is_endpoint(path, "/reprovision") || strstr(path, "reprovision=1") != NULL);
		int plat_override = 0;
		if (reprov) {
			if (strstr(path, "platform=mac") != NULL) {
				plat_override = RW_ANI_PLAT_MAC;
			} else if (strstr(path, "platform=iphone") != NULL || strstr(path, "platform=ios") != NULL) {
				plat_override = RW_ANI_PLAT_IPHONE;
			}
		}
		if (path_is_endpoint(path, "/store")) {
			std::string body = g_state.build_store_headers_json(reprov);
			if (!body.empty()) {
				send_http_json(cfd, 200, "OK", body);
			} else {
				send_http_json(cfd, 503, "Service Unavailable", "{\"error\":\"store_provision_failed\"}");
			}
			close(cfd);
			return;
		}
		if (strcmp(path, "/") == 0 || strcmp(path, "/v1/headers") == 0 || reprov) {
			if (reprov) {
				if (!rw_try_acquire_async_worker()) {
					send_http_json(cfd, 503, "Service Unavailable", "{\"error\":\"busy\"}");
					close(cfd);
					return;
				}
				struct ReprovJob {
					int fd;
					int plat_override;
				};
				ReprovJob *job = new (std::nothrow) ReprovJob{ cfd, plat_override };
				if (job != NULL) {
					pthread_t th;
					if (pthread_create(&th, NULL, [](void *arg) -> void * {
						@autoreleasepool {
							ReprovJob *j = (ReprovJob *)arg;
							struct timeval rtv = { 20, 0 };
							(void)setsockopt(j->fd, SOL_SOCKET, SO_SNDTIMEO, &rtv, sizeof(rtv));
							std::string body = g_state.build_headers_json(true, j->plat_override, 10000LL);
							if (!body.empty()) {
								send_http_json(j->fd, 200, "OK", body);
							} else {
								send_http_json(j->fd, 503, "Service Unavailable", "{\"error\":\"provision_failed\"}");
							}
							close(j->fd);
							delete j;
						}
						rw_release_async_worker();
						return NULL;
					}, job) == 0) {
						pthread_detach(th);
						return;
					}
					delete job;
				}
				rw_release_async_worker();
				send_http_json(cfd, 503, "Service Unavailable", "{\"error\":\"worker_spawn_failed\"}");
				close(cfd);
				return;
			}
			std::string body = g_state.build_headers_json(false, plat_override);
			if (!body.empty()) {
				send_http_json(cfd, 200, "OK", body);
			} else {
				send_http_json(cfd, 503, "Service Unavailable", "{\"error\":\"provision_failed\"}");
			}
			close(cfd);
			return;
		}
		send_http_json(cfd, 404, "Not Found", "{\"error\":\"not_found\"}");
		close(cfd);
	}
}

int
main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	setvbuf(stderr, NULL, _IONBF, 0);
	signal(SIGPIPE, SIG_IGN);
	/* Use sigaction without SA_RESTART so SIGTERM/SIGINT immediately wakes infinite poll(-1) */
	struct sigaction sa_term;
	memset(&sa_term, 0, sizeof(sa_term));
	sa_term.sa_handler = handle_signal;
	sa_term.sa_flags = 0;
	(void)sigaction(SIGTERM, &sa_term, NULL);
	(void)sigaction(SIGINT, &sa_term, NULL);

	uint16_t port = RW_ANI_DEFAULT_PORT;
	bool custom_args = false;
	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
			unsigned long p = strtoul(argv[++i], NULL, 10);
			if (p > 0 && p <= 65535) port = (uint16_t)p;
			custom_args = true;
		} else if (strcmp(argv[i], "--state-dir") == 0 && i + 1 < argc) {
			g_state.state_dir = argv[++i];
			custom_args = true;
		}
	}

	/* On Garnet ZERO_MAC_FAIRPLAY=1 images, auto-seed anisette_url.txt unless explicitly disabled. */
	if (!custom_args && access("/private/var/hakios_sapd/disable_anisetted", F_OK) == 0) {
		return 0;
	}
	if (access("/private/var/hakios_sapd/anisette_url.txt", F_OK) != 0) {
		(void)mkdir("/private/var/hakios_sapd", 0755);
		int ufd = open("/private/var/hakios_sapd/anisette_url.txt", O_WRONLY | O_CREAT | O_TRUNC, 0644);
		if (ufd >= 0) {
			static const char kDefaultUrl[] = "http://127.0.0.1:6969\n";
			(void)write(ufd, kDefaultUrl, sizeof(kDefaultUrl) - 1);
			close(ufd);
		}
	}

	@autoreleasepool {
		pthread_mutex_lock(&g_state.mu);
		g_state.load_from_disk_locked();
		pthread_mutex_unlock(&g_state.mu);
		g_fpenroll.load_state();
	}

	int lfd = socket(AF_INET, SOCK_STREAM, 0);
	if (lfd < 0) {
		perror("socket");
		return 1;
	}
	rw_set_socket_flags(lfd);
	int one = 1;
	(void)setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

	struct sockaddr_in sa;
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_port = htons(port);
	sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (bind(lfd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
		fprintf(stderr, "[redwood_anisetted] bind 127.0.0.1:%u failed: %s\n", (unsigned)port, strerror(errno));
		close(lfd);
		return 2;
	}
	if (listen(lfd, 64) != 0) {
		perror("listen");
		close(lfd);
		return 3;
	}
	ani_console_log("[redwood_anisetted] listening on 127.0.0.1:%u state_dir=%s (apple-auth %s)\n",
	    (unsigned)port, g_state.state_dir.c_str(), apple_auth::version());

	g_fpdec.start();

	while (!g_stop) {
		struct pollfd pfd;
		pfd.fd = lfd;
		pfd.events = POLLIN;
		pfd.revents = 0;
		/* Zero idle dark-standby timer wakeups (0.000/s): sleep indefinitely until request or SIGTERM */
		int pr = poll(&pfd, 1, -1);
		if (pr <= 0) continue;
		if ((pfd.revents & (POLLERR | POLLNVAL)) != 0 && (pfd.revents & POLLIN) == 0) {
			break;
		}
		int cfd = accept(lfd, NULL, NULL);
		if (cfd < 0) {
			if (errno == EMFILE || errno == ENFILE) {
				struct timespec nap = { 0, 50000000L };
				(void)nanosleep(&nap, NULL);
			}
			continue;
		}
		rw_set_socket_flags(cfd);
		handle_client(cfd);
	}

	g_fpdec.stop();
	close(lfd);
	for (int drain = 0; drain < 125 && __atomic_load_n(&g_async_workers, __ATOMIC_ACQUIRE) > 0; drain++) {
		struct timespec nap = { 0, 20000000L };
		(void)nanosleep(&nap, NULL);
	}
	fprintf(stderr, "[redwood_anisetted] clean shutdown\n");
	return 0;
}
