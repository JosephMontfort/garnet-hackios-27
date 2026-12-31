// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 GIT-LINCC & contributors
// Upstream: https://github.com/GIT-LINCC/nx789j-hakios-ios26
// Notice: Keep this header and license intact; if porting or re-implementing
// this module's design, please credit the upstream repository in your README.

/*
 * redwood_anisette_util.h -- Pure-C11 helpers for opt-in Anisette-v3 HTTP relay
 * configuration (URL validation and routingInfo parsing).
 *
 * Shared by userland/inject_store26.m, userland/redwood_bio_ctl.c, and host ASan+UBSan tests.
 */
#ifndef REDWOOD_ANISETTE_UTIL_H
#define REDWOOD_ANISETTE_UTIL_H

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#define RW_ANISETTE_URL_PATH          "/private/var/hakios_sapd/anisette_url.txt"
#define RW_ANISETTE_DEFAULT_RINFO     17106176ULL
#define RW_AUTH_NATIVE_MODE_PATH      "/private/var/hakios_sapd/auth_native_mode.txt"
#define RW_AUTH_NATIVE_MODE_MAX_BYTES 64
#define RW_AUTH_NATIVE_ITUNES_UA_STR       "iTunes/12.13 (Macintosh; OS X 14.5)"
#define RW_AUTH_NATIVE_MAC_UA_STR          "MacAppStore/3.0 TestFlight/4.4.0 (Macintosh; OS X 13.1; 22C65) AppleWebKit/8614.3.7.1.5 AMS/1 (dt:1)"
#define RW_AUTH_NATIVE_REDFIN_UA_STR       "iTunes/12.6.5 (Macintosh; OS X 10.13.6) AppleWebKit/605.1.15"
#define RW_AUTH_NATIVE_CONFIGURATOR_UA_STR "Configurator/2.21 (Macintosh; OS X 27.0.1; 26A434) AppleWebKit/0625.2.5.11.6"
#define RW_DD_CONFIGURATOR_CLIENT_APP      "me.majd.ipatool"

typedef enum {
	RW_AUTH_NATIVE_OFF          = 0,
	RW_AUTH_NATIVE_FAST         = 1,
	RW_AUTH_NATIVE_ITUNES_UA    = 2,
	RW_AUTH_NATIVE_MAC_FAST     = 3,
	RW_AUTH_NATIVE_CONFIGURATOR = 4,
} rw_auth_native_mode_t;

static inline bool
rw_anisette_sanitize_url(const char *raw, char *out, size_t cap)
{
	if (out != NULL && cap > 0u) out[0] = '\0';
	if (raw == NULL || out == NULL || cap < 16u) return false;

	const char *s = raw;
	while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
	if (*s == '\0' || *s == '#') return false;

	size_t len = 0u;
	while (s[len] != '\0' && s[len] != '\r' && s[len] != '\n') len++;
	while (len > 0u && (s[len - 1u] == ' ' || s[len - 1u] == '\t')) len--;
	if (len == 0u || len >= cap) return false;

	if (len == 3u && (s[0] == 'o' || s[0] == 'O') &&
	    (s[1] == 'f' || s[1] == 'F') && (s[2] == 'f' || s[2] == 'F')) {
		return false;
	}

	bool is_http = (len >= 10u && strncmp(s, "http://", 7u) == 0);
	bool is_https = (len >= 11u && strncmp(s, "https://", 8u) == 0);
	if (!is_http && !is_https) return false;

	size_t host_off = is_https ? 8u : 7u;
	if (host_off >= len || s[host_off] == '/' || s[host_off] == ' ') return false;

	for (size_t i = 0u; i < len; i++) {
		unsigned char ch = (unsigned char)s[i];
		if (ch <= 0x20u || ch >= 0x7fu) return false;
	}

	memcpy(out, s, len);
	out[len] = '\0';
	return true;
}

static inline uint64_t
rw_anisette_parse_rinfo(const char *s)
{
	if (s == NULL || *s == '\0') return RW_ANISETTE_DEFAULT_RINFO;
	while (*s == ' ' || *s == '\t') s++;
	if (*s < '0' || *s > '9') return RW_ANISETTE_DEFAULT_RINFO;
	uint64_t val = 0ULL;
	while (*s >= '0' && *s <= '9') {
		uint64_t d = (uint64_t)(*s - '0');
		if (val > (UINT64_MAX - d) / 10ULL) return RW_ANISETTE_DEFAULT_RINFO;
		val = val * 10ULL + d;
		s++;
	}
	return val > 0ULL ? val : RW_ANISETTE_DEFAULT_RINFO;
}

/* Parse http://<host>[:<port>][/<path>] for direct POSIX TCP probing (https:// returns false). */
static inline bool
rw_anisette_parse_http_endpoint(const char *url, char *host_out, size_t host_cap,
    uint16_t *port_out, char *path_out, size_t path_cap)
{
	if (host_out != NULL && host_cap > 0u) host_out[0] = '\0';
	if (path_out != NULL && path_cap > 0u) path_out[0] = '\0';
	if (port_out != NULL) *port_out = 0u;
	if (url == NULL || host_out == NULL || host_cap < 4u || port_out == NULL ||
	    path_out == NULL || path_cap < 2u) {
		return false;
	}
	if (strncmp(url, "http://", 7u) != 0) return false;
	const char *p = url + 7u;
	if (*p == '\0' || *p == '/' || *p == ':' || *p == '[') return false;

	const char *slash = strchr(p, '/');
	const char *auth_end = slash != NULL ? slash : (p + strlen(p));
	const char *colon = NULL;
	for (const char *c = p; c < auth_end; c++) {
		unsigned char ch = (unsigned char)*c;
		if (ch <= 0x20u || ch >= 0x7fu || ch == '@') return false;
		if (*c == ':') {
			if (colon != NULL) return false;
			colon = c;
		}
	}

	const char *host_end = colon != NULL ? colon : auth_end;
	size_t hlen = (size_t)(host_end - p);
	if (hlen == 0u || hlen >= host_cap) return false;

	uint32_t port = 80u;
	if (colon != NULL) {
		const char *pp = colon + 1u;
		if (pp >= auth_end) return false;
		port = 0u;
		for (; pp < auth_end; pp++) {
			if (*pp < '0' || *pp > '9') return false;
			port = port * 10u + (uint32_t)(*pp - '0');
			if (port > 65535u) return false;
		}
		if (port == 0u) return false;
	}

	const char *path = slash != NULL ? slash : "/";
	size_t plen = strlen(path);
	if (plen == 0u || plen >= path_cap) return false;
	for (size_t i = 0u; i < plen; i++) {
		unsigned char ch = (unsigned char)path[i];
		if (ch <= 0x20u || ch >= 0x7fu) return false;
	}

	memcpy(host_out, p, hlen);
	host_out[hlen] = '\0';
	*port_out = (uint16_t)port;
	memcpy(path_out, path, plen + 1u);
	return true;
}

static inline bool
rw_anisette_find_json_value(const char *body, size_t body_len, const char *key,
    char *val_out, size_t val_cap)
{
	if (val_out != NULL && val_cap > 0u) val_out[0] = '\0';
	if (body == NULL || body_len == 0u || key == NULL || key[0] == '\0') return false;
	size_t klen = strlen(key);
	if (klen + 3u >= body_len) return false;

	for (size_t i = 0u; i + klen + 2u < body_len; i++) {
		if (body[i] != '"') continue;
		if (memcmp(body + i + 1u, key, klen) != 0) continue;
		if (body[i + 1u + klen] != '"') continue;

		size_t pos = i + 2u + klen;
		while (pos < body_len && (body[pos] == ' ' || body[pos] == '\t' || body[pos] == '\r' || body[pos] == '\n')) pos++;
		if (pos >= body_len || body[pos] != ':') continue;
		pos++;
		while (pos < body_len && (body[pos] == ' ' || body[pos] == '\t' || body[pos] == '\r' || body[pos] == '\n')) pos++;
		if (pos >= body_len) return false;

		if (body[pos] == '"') {
			pos++;
			size_t start = pos;
			while (pos < body_len && body[pos] != '"') {
				if (body[pos] == '\\' && pos + 1u < body_len) pos += 2u;
				else pos++;
			}
			if (pos >= body_len || pos == start) return false;
			size_t vlen = pos - start;
			if (val_out != NULL && val_cap > 1u) {
				size_t cp = vlen < val_cap - 1u ? vlen : val_cap - 1u;
				memcpy(val_out, body + start, cp);
				val_out[cp] = '\0';
			}
			return true;
		}
		if (body[pos] >= '0' && body[pos] <= '9') {
			size_t start = pos;
			while (pos < body_len && body[pos] >= '0' && body[pos] <= '9') pos++;
			size_t vlen = pos - start;
			if (val_out != NULL && val_cap > 1u) {
				size_t cp = vlen < val_cap - 1u ? vlen : val_cap - 1u;
				memcpy(val_out, body + start, cp);
				val_out[cp] = '\0';
			}
			return true;
		}
		return false;
	}
	return false;
}

static inline bool
rw_anisette_check_json_body(const char *body, size_t body_len,
    bool *has_mid_out, bool *has_otp_out, bool *has_lu_out, uint64_t *rinfo_out)
{
	char tmp[64];
	bool mid = rw_anisette_find_json_value(body, body_len, "X-Apple-I-MD-M", tmp, sizeof(tmp));
	bool otp = rw_anisette_find_json_value(body, body_len, "X-Apple-I-MD", tmp, sizeof(tmp));
	bool lu = rw_anisette_find_json_value(body, body_len, "X-Apple-I-MD-LU", tmp, sizeof(tmp));
	uint64_t rinfo = RW_ANISETTE_DEFAULT_RINFO;
	if (rw_anisette_find_json_value(body, body_len, "X-Apple-I-MD-RINFO", tmp, sizeof(tmp))) {
		rinfo = rw_anisette_parse_rinfo(tmp);
	}
	if (has_mid_out != NULL) *has_mid_out = mid;
	if (has_otp_out != NULL) *has_otp_out = otp;
	if (has_lu_out != NULL) *has_lu_out = lu;
	if (rinfo_out != NULL) *rinfo_out = rinfo;
	return mid && otp;
}

static inline bool
rw_anisette_is_loopback_url(const char *url)
{
	if (url == NULL) return false;
	return (strncmp(url, "http://127.0.0.1:", 17u) == 0 ||
	        strncmp(url, "http://localhost:", 17u) == 0);
}

static inline bool
rw_anisette_parse_u64_strict(const char *s, uint64_t *out)
{
	if (out != NULL) *out = 0ULL;
	if (s == NULL || *s < '0' || *s > '9') return false;
	uint64_t val = 0ULL;
	while (*s >= '0' && *s <= '9') {
		uint64_t d = (uint64_t)(*s - '0');
		if (val > (UINT64_MAX - d) / 10ULL) return false;
		val = val * 10ULL + d;
		s++;
	}
	if (*s != '\0' || val == 0ULL) return false;
	if (out != NULL) *out = val;
	return true;
}

static inline bool
rw_anisette_check_store_json_body(const char *body, size_t body_len,
    bool *has_amd_m_out, bool *has_amd_out)
{
	char tmp[96];
	bool mid = rw_anisette_find_json_value(body, body_len, "X-Apple-AMD-M", tmp, sizeof(tmp));
	bool otp = rw_anisette_find_json_value(body, body_len, "X-Apple-AMD", tmp, sizeof(tmp));
	if (has_amd_m_out != NULL) *has_amd_m_out = mid;
	if (has_amd_out != NULL) *has_amd_out = otp;
	return mid && otp;
}

static inline bool
rw_anisette_check_kbsync_json_body(const char *body, size_t body_len,
    bool *has_kbsync_out, uint64_t *bytes_out)
{
	char kb[384], bstr[32];
	bool has_kb = rw_anisette_find_json_value(body, body_len, "kbsync", kb, sizeof(kb)) && strlen(kb) >= 64u;
	uint64_t nbytes = 0ULL;
	if (rw_anisette_find_json_value(body, body_len, "bytes", bstr, sizeof(bstr))) {
		(void)rw_anisette_parse_u64_strict(bstr, &nbytes);
	}
	if (has_kbsync_out != NULL) *has_kbsync_out = has_kb;
	if (bytes_out != NULL) *bytes_out = nbytes;
	return has_kb && nbytes >= 64ULL;
}

static inline int
rw_ascii_tolower(int c)
{
	return (c >= 'A' && c <= 'Z') ? (c + ('a' - 'A')) : c;
}

static inline bool
rw_ascii_streq_ci(const char *a, const char *b)
{
	if (a == NULL || b == NULL) return false;
	while (*a != '\0' && *b != '\0') {
		if (rw_ascii_tolower((unsigned char)*a) != rw_ascii_tolower((unsigned char)*b)) {
			return false;
		}
		a++;
		b++;
	}
	return *a == '\0' && *b == '\0';
}

/* Parse auth_native_mode.txt content into explicit mode; unrecognized/malformed text fails closed to OFF. */
static inline rw_auth_native_mode_t
rw_auth_native_parse_mode(const char *raw, size_t len)
{
	char tok[24];
	size_t i = 0u, n = 0u;

	if (raw == NULL || len == 0u) return RW_AUTH_NATIVE_OFF;
	while (i < len && (raw[i] == ' ' || raw[i] == '\t' || raw[i] == '\r' || raw[i] == '\n')) {
		i++;
	}
	if (i >= len || raw[i] == '#') return RW_AUTH_NATIVE_OFF;
	while (i < len && raw[i] != ' ' && raw[i] != '\t' && raw[i] != '\r' && raw[i] != '\n' && raw[i] != '\0') {
		if (n + 1u >= sizeof(tok)) return RW_AUTH_NATIVE_OFF;
		tok[n++] = raw[i++];
	}
	tok[n] = '\0';
	if (rw_ascii_streq_ci(tok, "configurator") || rw_ascii_streq_ci(tok, "native")) return RW_AUTH_NATIVE_CONFIGURATOR;
	if (rw_ascii_streq_ci(tok, "mac-fast") || rw_ascii_streq_ci(tok, "macappstore")) return RW_AUTH_NATIVE_MAC_FAST;
	if (rw_ascii_streq_ci(tok, "fast")) return RW_AUTH_NATIVE_FAST;
	if (rw_ascii_streq_ci(tok, "itunes-ua")) return RW_AUTH_NATIVE_ITUNES_UA;
	return RW_AUTH_NATIVE_OFF;
}

static inline bool
rw_store_agent_is(const char *user_agent, const char *name)
{
	if (user_agent == NULL || name == NULL || name[0] == '\0') return false;
	size_t n = strlen(name);
	for (size_t i = 0u; i < n; i++) {
		if (user_agent[i] == '\0' ||
		    rw_ascii_tolower((unsigned char)user_agent[i]) != rw_ascii_tolower((unsigned char)name[i])) {
			return false;
		}
	}
	char next = user_agent[n];
	return next == '\0' || next == '/' || next == ' ';
}

/*
 * Store client policy for iOS 27.3.1 (24C101), aligned with OneiOS PR #626 / #702:
 * Apple binds passwordToken to the client User-Agent; purchases of iOS apps must use
 * Configurator/2.21, so App Store daemons and accountsd (non-Music callers) sign in
 * with Configurator/2.21 on POST /auth/v1/native. Music / itunescloudd stay on
 * MacAppStore/3.0 ... AMS/1 (dt:1) on /auth/v1/native/fast.
 */
static inline bool
rw_store_client_is_macappstore(const char *proc, const char *path,
    const char *user_agent, rw_auth_native_mode_t raw_mode)
{
	if (raw_mode == RW_AUTH_NATIVE_MAC_FAST) return true;
	if (raw_mode == RW_AUTH_NATIVE_OFF || raw_mode == RW_AUTH_NATIVE_ITUNES_UA) return false;
	if (raw_mode == RW_AUTH_NATIVE_FAST) return false;
	if (proc == NULL || proc[0] == '\0') return false;
	static const char *const kStoreProcs[] = {
		"AppStore", "appstored", "itunesstored", "amsaccountsd", "StoreKitUIService"
	};
	for (size_t i = 0u; i < sizeof(kStoreProcs) / sizeof(kStoreProcs[0]); i++) {
		if (strcmp(proc, kStoreProcs[i]) == 0) return false;
	}
	if (strcmp(proc, "Music") == 0 || strcmp(proc, "itunescloudd") == 0) return true;
	if (strcmp(proc, "accountsd") != 0) return false;
	if (path != NULL && strcmp(path, "/auth/v1/native/fast") == 0) return true;
	if (rw_store_agent_is(user_agent, "MacAppStore")) return true;
	static const char *const kMusicAgents[] = {
		"Music", "com.apple.Music", "itunescloudd", "com.apple.itunescloudd"
	};
	for (size_t i = 0u; i < sizeof(kMusicAgents) / sizeof(kMusicAgents[0]); i++) {
		if (rw_store_agent_is(user_agent, kMusicAgents[i])) return true;
	}
	return false;
}

static inline void
rw_auth_sanitize_diag_str(const char *raw, char *out, size_t cap, bool allow_spaces)
{
	if (out == NULL || cap == 0u) return;
	if (raw == NULL || raw[0] == '\0') {
		snprintf(out, cap, "none");
		return;
	}
	size_t n = 0u;
	for (size_t i = 0u; raw[i] != '\0' && n + 1u < cap; i++) {
		unsigned char c = (unsigned char)raw[i];
		if (c == '@') {
			/* Never leak email addresses in diagnostic strings. */
			snprintf(out, cap, "<redacted>");
			return;
		}
		if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
		    (c >= '0' && c <= '9') ||
		    c == '-' || c == '_' || c == '.' || c == '/' || c == ':' ||
		    c == ';' || c == '(' || c == ')' || c == ',' || c == '+' || c == '=') {
			out[n++] = (char)c;
		} else if (allow_spaces && (c == ' ' || c == '\t' || c == '\r' || c == '\n')) {
			if (n > 0u && out[n - 1u] != ' ') {
				out[n++] = ' ';
			}
		}
	}
	while (n > 0u && out[n - 1u] == ' ') n--;
	if (n == 0u) {
		snprintf(out, cap, "none");
	} else {
		out[n] = '\0';
	}
}

static inline bool
rw_store_host_is_itunes_buy(const char *host)
{
	if (host == NULL || host[0] == '\0') return false;
	if (rw_ascii_streq_ci(host, "buy.itunes.apple.com")) return true;
	size_t hlen = strlen(host);
	static const char kBuySuffix[] = "-buy.itunes.apple.com";
	size_t slen = sizeof(kBuySuffix) - 1u;
	if (hlen <= slen) return false;
	return rw_ascii_streq_ci(host + (hlen - slen), kBuySuffix);
}

static inline bool
rw_store_host_is_itunes_buylite(const char *host)
{
	if (host == NULL || host[0] == '\0') return false;
	if (rw_ascii_streq_ci(host, "buylite.itunes.apple.com")) return true;
	size_t hlen = strlen(host);
	static const char kBuyLiteSuffix[] = "-buylite.itunes.apple.com";
	size_t slen = sizeof(kBuyLiteSuffix) - 1u;
	if (hlen <= slen || hlen > 64u) return false;
	if (!rw_ascii_streq_ci(host + (hlen - slen), kBuyLiteSuffix)) return false;
	size_t pfx_len = hlen - slen;
	for (size_t i = 0u; i < pfx_len; i++) {
		unsigned char c = (unsigned char)host[i];
		if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
		      (c >= '0' && c <= '9'))) {
			return false;
		}
	}
	return true;
}

static inline bool
rw_store_is_confirm_buy_path(const char *path)
{
	return path != NULL && strcmp(path, "/buy/v1/confirmBuy") == 0;
}

static inline bool
rw_store_is_convert_wizard_path(const char *path)
{
	return path != NULL && strstr(path, "convertWizard") != NULL;
}

static inline bool
rw_store_is_account_wizard_path(const char *path)
{
	return path != NULL && (strstr(path, "convertWizard") != NULL ||
	    strstr(path, "signupWizard") != NULL ||
	    strstr(path, "signUpWizard") != NULL);
}

static inline bool
rw_store_is_review_form_path(const char *path)
{
	if (path == NULL) return false;
	static const char kForm[] = "/convertAccountFieldsSrv";
	size_t n = sizeof(kForm) - 1u;
	size_t len = strlen(path);
	return len >= n && strcmp(path + (len - n), kForm) == 0;
}

static inline bool
rw_store_should_align_ua(const char *host, const char *path)
{
	if (host == NULL || host[0] == '\0') return false;
	if (rw_ascii_streq_ci(host, "bag.itunes.apple.com") ||
	    rw_ascii_streq_ci(host, "init.itunes.apple.com") ||
	    rw_ascii_streq_ci(host, "client-api.itunes.apple.com") ||
	    rw_ascii_streq_ci(host, "xp.apple.com")) {
		return false;
	}
	if (rw_store_host_is_itunes_buylite(host)) {
		/* OneiOS PR #697: non-STDRDL confirmBuy keeps native iOS UA; STDRDL is rewritten before UA alignment. */
		return false;
	}
	if (rw_store_is_review_form_path(path)) return false;
	if (rw_store_is_account_wizard_path(path) && !rw_store_is_convert_wizard_path(path)) {
		return false;
	}
	if (rw_ascii_streq_ci(host, "auth.itunes.apple.com")) {
		return path != NULL && strncmp(path, "/auth/v1/native", 15u) == 0;
	}
	if (rw_ascii_streq_ci(host, "pd.itunes.apple.com") ||
	    rw_ascii_streq_ci(host, "entitlements.itunes.apple.com") ||
	    rw_ascii_streq_ci(host, "ts.itunes.apple.com")) {
		return true;
	}
	if (rw_store_host_is_itunes_buy(host)) return true;
	if (path != NULL && (strstr(path, "buyProduct") != NULL ||
	    strstr(path, "volumeStoreDownloadProduct") != NULL)) {
		size_t hlen = strlen(host);
		static const char kApple[] = ".apple.com";
		size_t alen = sizeof(kApple) - 1u;
		return hlen > alen && rw_ascii_streq_ci(host + (hlen - alen), kApple);
	}
	return false;
}

static inline bool
rw_ascii_contains_ci(const char *haystack, const char *needle)
{
	if (haystack == NULL || needle == NULL || needle[0] == '\0') return false;
	size_t nlen = strlen(needle);
	for (const char *p = haystack; *p != '\0'; p++) {
		size_t i = 0u;
		while (i < nlen && p[i] != '\0') {
			unsigned char a = (unsigned char)p[i];
			unsigned char b = (unsigned char)needle[i];
			if (a >= 'A' && a <= 'Z') a = (unsigned char)(a + ('a' - 'A'));
			if (b >= 'A' && b <= 'Z') b = (unsigned char)(b + ('a' - 'A'));
			if (a != b) break;
			i++;
		}
		if (i == nlen) return true;
	}
	return false;
}

static inline bool
rw_store_should_rewrite_stdrdl_to_vol(
    const char *host,
    const char *path,
    const char *pricing_params,
    const char *adam_id,
    const char *guid)
{
	bool match_buy = (rw_store_host_is_itunes_buy(host) &&
	    path != NULL && strstr(path, "buyProduct") != NULL);
	bool match_buylite = (rw_store_host_is_itunes_buylite(host) &&
	    rw_store_is_confirm_buy_path(path));
	if (!match_buy && !match_buylite) return false;
	if (pricing_params == NULL || strcmp(pricing_params, "STDRDL") != 0) return false;
	return adam_id != NULL && adam_id[0] != '\0' && guid != NULL && guid[0] != '\0';
}

static inline bool
rw_store_should_auto_download_stdq(
    bool is_iap,
    bool status_is_zero,
    bool has_dialog,
    bool has_failure_type,
    bool has_valid_song_list,
    const char *pricing_params)
{
	if (is_iap || !status_is_zero || has_dialog || has_failure_type || has_valid_song_list) {
		return false;
	}
	return pricing_params == NULL || pricing_params[0] == '\0' ||
	    strcmp(pricing_params, "STDQ") == 0;
}

static inline bool
rw_store_purchase_needs_normalization(
    bool has_valid_songs,
    bool is_mac_asset,
    bool status_is_zero,
    const char *jingle_doc_type,
    bool has_failure_type,
    bool has_dialog,
    bool has_authorized,
    bool has_ds_person_id,
    uint64_t dsid)
{
	if (!has_valid_songs || is_mac_asset) {
		return false;
	}
	bool jdt_ok = (jingle_doc_type != NULL && strcmp(jingle_doc_type, "purchaseSuccess") == 0);
	bool dsid_missing = (!has_ds_person_id && dsid > 0ULL);
	return !status_is_zero || !jdt_ok || has_failure_type || has_dialog ||
	    has_authorized || dsid_missing;
}

static inline bool
rw_store_failure_is_transient_buy(const char *failure_type)
{
	return failure_type != NULL && strcmp(failure_type, "5002") == 0;
}

static inline bool
rw_store_failure_is_signin_req(const char *failure_type)
{
	if (failure_type == NULL) return false;
	return strcmp(failure_type, "2042") == 0 ||
	    strcmp(failure_type, "2071") == 0 ||
	    strcmp(failure_type, "2072") == 0 ||
	    strcmp(failure_type, "2034") == 0 ||
	    strcmp(failure_type, "2059") == 0;
}

static inline bool
rw_store_failure_is_incompatible_buy(const char *failure_type, const char *msg)
{
	if (failure_type != NULL && (strcmp(failure_type, "5001") == 0 ||
	    strcmp(failure_type, "3056") == 0 || strcmp(failure_type, "3059") == 0)) {
		return true;
	}
	if (msg == NULL || msg[0] == '\0') return false;
	if (rw_ascii_contains_ci(msg, "not compatible") ||
	    rw_ascii_contains_ci(msg, "incompatible") ||
	    rw_ascii_contains_ci(msg, "newer version of macos") ||
	    rw_ascii_contains_ci(msg, "requires macos") ||
	    rw_ascii_contains_ci(msg, "requires os x") ||
	    rw_ascii_contains_ci(msg, "not available for this computer") ||
	    rw_ascii_contains_ci(msg, "not supported on this") ||
	    strstr(msg, "\xe4\xba\x92\xe6\x8f\x9b\xe6\x80\xa7") != NULL || /* 互換性 */
	    strstr(msg, "\xe5\xaf\xbe\xe5\xbf\x9c\xe3\x81\x97\xe3\x81\xa6\xe3\x81\x84\xe3\x81\xbe\xe3\x81\x9b\xe3\x82\x93") != NULL) { /* 対応していません */
		return true;
	}
	return false;
}

static inline bool
rw_store_url_is_osxapps(const char *url)
{
	if (url == NULL) return false;
	return rw_ascii_contains_ci(url, "://osxapps.itunes.apple.com/");
}

static inline bool
rw_store_is_apple_download_host(const char *host)
{
	if (host == NULL || host[0] == '\0') return false;
	if (rw_ascii_streq_ci(host, "osxapps.itunes.apple.com")) return false;
	size_t hlen = strlen(host);
	static const char kApple[] = ".apple.com";
	static const char kMz[] = ".mzstatic.com";
	if (hlen > sizeof(kApple) - 1u &&
	    rw_ascii_streq_ci(host + (hlen - (sizeof(kApple) - 1u)), kApple)) {
		return true;
	}
	if (hlen > sizeof(kMz) - 1u &&
	    rw_ascii_streq_ci(host + (hlen - (sizeof(kMz) - 1u)), kMz)) {
		return true;
	}
	return false;
}

static inline const char *
rw_store_country_code_for_storefront(const char *sf)
{
	static const struct { const char *id; const char *cc; } kMap[] = {
		{"143441", "us"}, {"143442", "fr"}, {"143443", "de"}, {"143444", "gb"},
		{"143445", "at"}, {"143446", "be"}, {"143447", "fi"}, {"143448", "gr"},
		{"143449", "ie"}, {"143450", "it"}, {"143451", "lu"}, {"143452", "nl"},
		{"143453", "pt"}, {"143454", "es"}, {"143455", "ca"}, {"143456", "se"},
		{"143457", "no"}, {"143458", "dk"}, {"143459", "ch"}, {"143460", "au"},
		{"143461", "nz"}, {"143462", "jp"}, {"143463", "hk"}, {"143464", "sg"},
		{"143465", "cn"}, {"143466", "kr"}, {"143467", "in"}, {"143468", "mx"},
		{"143469", "ru"}, {"143470", "tw"}, {"143471", "vn"}, {"143472", "za"},
		{"143473", "my"}, {"143474", "ph"}, {"143475", "th"}, {"143476", "id"},
		{"143477", "pk"}, {"143478", "pl"}, {"143479", "sa"}, {"143480", "tr"},
		{"143481", "ae"}, {"143482", "hu"}, {"143483", "cl"}, {"143487", "ro"},
		{"143489", "cz"}, {"143491", "il"}, {"143492", "ua"}, {"143503", "br"},
		{"143505", "ar"}, {"143515", "mo"},
	};
	if (sf == NULL || sf[0] == '\0') return "us";
	size_t n = 0u;
	while (sf[n] >= '0' && sf[n] <= '9') n++;
	if (n == 0u) return "us";
	for (size_t i = 0u; i < sizeof(kMap) / sizeof(kMap[0]); i++) {
		if (strlen(kMap[i].id) == n && strncmp(kMap[i].id, sf, n) == 0) {
			return kMap[i].cc;
		}
	}
	return "us";
}

/*
 * Match Apple's password-authorization prompt dialogs when MZBuy omits failureType
 * (observed on Garnet iOS 27.3.1 pre-79 storefront 143467: http=200 st=-9999 fail=none
 * msg="Sign in with AppleAccount" expl="Enter the password for appleId to authorise this transaction.").
 * Never matches incompatible, transient 5002, billing, terms, or 2FA dialogs.
 */
static inline bool
rw_store_failure_is_password_prompt_dialog(const char *msg)
{
	if (msg == NULL || msg[0] == '\0') return false;
	if (rw_store_failure_is_incompatible_buy(NULL, msg)) return false;
	if (rw_ascii_contains_ci(msg, "verification code") ||
	    rw_ascii_contains_ci(msg, "two-factor") ||
	    rw_ascii_contains_ci(msg, "terms and conditions") ||
	    rw_ascii_contains_ci(msg, "billing") ||
	    rw_ascii_contains_ci(msg, "payment method") ||
	    rw_ascii_contains_ci(msg, "insufficient")) {
		return false;
	}
	bool has_enter_pw = rw_ascii_contains_ci(msg, "enter the password") ||
	    rw_ascii_contains_ci(msg, "enter your password");
	bool has_auth_ctx = rw_ascii_contains_ci(msg, "authoris") ||
	    rw_ascii_contains_ci(msg, "authoriz") ||
	    rw_ascii_contains_ci(msg, "transaction") ||
	    rw_ascii_contains_ci(msg, "purchase") ||
	    rw_ascii_contains_ci(msg, "download");
	if (has_enter_pw && has_auth_ctx) return true;
	if (rw_ascii_contains_ci(msg, "sign in with appleaccount") ||
	    rw_ascii_contains_ci(msg, "sign in with apple account") ||
	    rw_ascii_contains_ci(msg, "sign in with apple id") ||
	    rw_ascii_contains_ci(msg, "sign-in required")) {
		return true;
	}
	return false;
}

/*
 * Only allow auto_purchase=true for free apps or redownloads; never auto-buy paid apps.
 */
static inline bool
rw_store_should_auto_purchase(bool is_free_known, bool is_free_val, const char *pricing_params)
{
	if (is_free_known) return is_free_val;
	if (pricing_params != NULL && strcmp(pricing_params, "STDRDL") == 0) return true;
	return false;
}

static inline bool
rw_store_failure_is_unable_to_process(const char *msg)
{
	if (msg == NULL || msg[0] == '\0') return false;
	return rw_ascii_contains_ci(msg, "unable to process your request");
}

/*
 * Decide whether AMSPurchaseProtocolHandler should route the response through
 * hakios-anisetted POST /v1/configurator/acquire (adapted from iauth PR #25/#33).
 * Returns a short non-NULL reason tag, or NULL when native handling should proceed.
 */
static inline const char *
rw_store_cfg_acquire_reason_ex(
    bool is_buy_product,
    bool is_confirm_buy,
    bool is_vol_dl,
    bool is_iap,
    bool status_is_zero,
    bool has_dialog,
    bool has_valid_song_list,
    bool is_stdrdl,
    const char *failure_type,
    const char *msg,
    const char *first_asset_url)
{
	if (is_iap) return NULL;
	if (!is_buy_product && !is_confirm_buy && !is_vol_dl) return NULL;
	if (has_valid_song_list && first_asset_url != NULL && rw_store_url_is_osxapps(first_asset_url)) {
		return "mac_build";
	}
	if (has_valid_song_list) return NULL;
	bool has_ft = (failure_type != NULL && failure_type[0] != '\0' && strcmp(failure_type, "none") != 0);
	if (has_ft && rw_store_failure_is_incompatible_buy(failure_type, msg)) {
		return "incompat";
	}
	if (has_dialog && rw_store_failure_is_incompatible_buy(failure_type, msg)) {
		return "incompat";
	}
	if (has_ft && rw_store_failure_is_signin_req(failure_type)) {
		return "signin_req";
	}
	if (has_dialog && rw_store_failure_is_password_prompt_dialog(msg)) {
		return "password_dlg";
	}
	if (has_ft && rw_store_failure_is_transient_buy(failure_type)) {
		return "transient";
	}
	if (is_confirm_buy && has_dialog && !has_ft &&
	    (is_stdrdl || rw_store_failure_is_unable_to_process(msg))) {
		return "confirm_fail";
	}
	if ((is_buy_product || is_vol_dl) && has_dialog && !has_ft && is_stdrdl) {
		return "stdrdl_dlg";
	}
	if (is_buy_product && status_is_zero && !has_dialog && !has_ft) {
		return "empty";
	}
	return NULL;
}

static inline const char *
rw_store_cfg_acquire_reason(
    bool is_buy_product,
    bool is_confirm_buy,
    bool is_vol_dl,
    bool is_iap,
    bool status_is_zero,
    bool has_dialog,
    bool has_valid_song_list,
    const char *failure_type,
    const char *msg,
    const char *first_asset_url)
{
	return rw_store_cfg_acquire_reason_ex(
	    is_buy_product, is_confirm_buy, is_vol_dl, is_iap,
	    status_is_zero, has_dialog, has_valid_song_list, false,
	    failure_type, msg, first_asset_url);
}

typedef enum {
	RW_VOL_DL_NONE = 0,
	RW_VOL_DL_STDQ_AUTO = 1,
	RW_VOL_DL_TRANSIENT_RETRY = 2,
	RW_VOL_DL_INCOMPAT_FALLBACK = 3,
	RW_VOL_DL_OSXAPPS_FALLBACK = 4
} rw_store_vol_dl_action_t;

static inline rw_store_vol_dl_action_t
rw_store_classify_buy_resp(
    bool is_buy_product,
    bool is_vol_dl,
    bool is_iap,
    bool status_is_zero,
    bool has_dialog,
    bool has_valid_song_list,
    const char *pricing_params,
    const char *failure_type,
    const char *msg,
    const char *first_asset_url)
{
	if (has_valid_song_list && first_asset_url != NULL && rw_store_url_is_osxapps(first_asset_url)) {
		return RW_VOL_DL_OSXAPPS_FALLBACK;
	}
	bool has_ft = (failure_type != NULL && failure_type[0] != '\0' && strcmp(failure_type, "none") != 0);
	if (is_buy_product && rw_store_should_auto_download_stdq(
	        is_iap, status_is_zero, has_dialog, has_ft, has_valid_song_list, pricing_params)) {
		return RW_VOL_DL_STDQ_AUTO;
	}
	if (!has_valid_song_list && has_ft && (is_buy_product || is_vol_dl)) {
		if (rw_store_failure_is_transient_buy(failure_type)) {
			return RW_VOL_DL_TRANSIENT_RETRY;
		}
		if (is_buy_product && rw_store_failure_is_incompatible_buy(failure_type, msg)) {
			return RW_VOL_DL_INCOMPAT_FALLBACK;
		}
	}
	if (is_buy_product && !has_valid_song_list && has_dialog &&
	    rw_store_failure_is_incompatible_buy(failure_type, msg)) {
		return RW_VOL_DL_INCOMPAT_FALLBACK;
	}
	return RW_VOL_DL_NONE;
}

static inline rw_auth_native_mode_t
rw_auth_native_should_rewrite(
    bool is_accountsd,
    bool anisette_enabled,
    rw_auth_native_mode_t mode,
    const char *http_method,
    const char *host,
    const char *path)
{
	if (!is_accountsd || !anisette_enabled) return RW_AUTH_NATIVE_OFF;
	if (mode != RW_AUTH_NATIVE_FAST &&
	    mode != RW_AUTH_NATIVE_ITUNES_UA &&
	    mode != RW_AUTH_NATIVE_MAC_FAST &&
	    mode != RW_AUTH_NATIVE_CONFIGURATOR) {
		return RW_AUTH_NATIVE_OFF;
	}
	if (!rw_ascii_streq_ci(http_method, "POST")) return RW_AUTH_NATIVE_OFF;
	if (!rw_ascii_streq_ci(host, "auth.itunes.apple.com")) return RW_AUTH_NATIVE_OFF;
	if (path == NULL || strcmp(path, "/auth/v1/native") != 0) return RW_AUTH_NATIVE_OFF;
	return mode;
}

/*
 * Bounded 1-shot fallback when /auth/v1/native/fast hits Apple's daiquiri sketchy
 * rate-limit or transient load-shedding (HTTP 429 / 503): retry POST /auth/v1/native once on l7services.
 */
static inline bool
rw_auth_native_should_fallback_on_429(
    rw_auth_native_mode_t eff_mode,
    long http_status,
    bool already_retried)
{
	return (eff_mode == RW_AUTH_NATIVE_FAST || eff_mode == RW_AUTH_NATIVE_MAC_FAST) &&
	    (http_status == 429L) && !already_retried;
}

/*
 * Native iOS /auth/v1/native/fast and mac-fast MUST NOT carry a legacy macOS
 * SAP v200 X-Apple-ActionSignature (from local /usr/local/sapd). On devices
 * where sapd is running for AppStore amp-api, accountsd AMSMescal hooks sign
 * the /auth/v1/native body with SAP v200; sending that macOS SAP v200
 * X-Apple-ActionSignature to /auth/v1/native/fast with an iOS User-Agent
 * causes Apple to reject the request with HTTP 400 (AMSErrorDomain:301).
 */
static inline bool
rw_auth_native_should_strip_sap_sig(rw_auth_native_mode_t eff_mode)
{
	return (eff_mode == RW_AUTH_NATIVE_FAST || eff_mode == RW_AUTH_NATIVE_MAC_FAST);
}

static inline bool
rw_auth_native_should_strip_lu(rw_auth_native_mode_t eff_mode)
{
	return (eff_mode == RW_AUTH_NATIVE_CONFIGURATOR);
}

typedef enum {
	RW_AUTH_FB_NONE              = 0,
	RW_AUTH_FB_NATIVE_NOSIG      = 1, /* POST /auth/v1/native, iOS UA, sig=0 */
	RW_AUTH_FB_NATIVE_ITUNES_SAP = 2, /* POST /auth/v1/native, iTunes/12.6.5 UA, original SAP v200 sig=1 */
	RW_AUTH_FB_MAC_FAST_NOSIG    = 3, /* POST /auth/v1/native/fast, MacAppStore UA + X-Apple-I-MD-LU, sig=0 */
} rw_auth_native_fallback_stage_t;

#define RW_AUTH_FRONT_DOOR_MAX_REPEATS 2

/*
 * Seconds to wait before repeating the exact same Configurator /auth/v1/native sign-in
 * after a transient Apple front-door drop (empty 200, 204, 301/302/307/308, 403, 404, 429, 5xx),
 * matching OneiOS PR #626: Apple permits ~1 request per 30-50s per IP and answers fast retries with 429.
 */
static inline int
rw_auth_native_front_door_repeat_delay_sec(long http_status, unsigned long body_len, int repeats)
{
	if (repeats < 0 || repeats >= RW_AUTH_FRONT_DOOR_MAX_REPEATS) return -1;
	long eff = (http_status == 200L && body_len == 0UL) ? 204L : http_status;
	if (eff == 429L) return 50;
	bool redirected = (eff == 301L || eff == 302L || eff == 307L || eff == 308L);
	bool refused = (eff == 403L || eff == 404L || (eff >= 500L && eff <= 599L));
	return (eff == 204L || redirected || refused) ? 30 : -1;
}

static inline bool
rw_auth_native_status_is_fallback_eligible(long http_status, bool allow_401)
{
	if (http_status == 204L || http_status == 400L || http_status == 403L ||
	    http_status == 429L || http_status == 503L) {
		return true;
	}
	if (allow_401 && http_status == 401L) {
		return true;
	}
	return false;
}

static inline bool
rw_auth_native_resp_is_fallback_eligible(
    long http_status,
    unsigned long body_len,
    bool allow_401)
{
	/* Apple front doors silently reject/drop requests with empty 200 or 204. */
	if (http_status == 200L && body_len == 0UL) {
		return true;
	}
	return rw_auth_native_status_is_fallback_eligible(http_status, allow_401);
}

/*
 * Bounded, strictly acyclic fallback ladder for accountsd POST /auth/v1/native*:
 *   - CONFIGURATOR: only fall back on HTTP 400 (format rejection); front-door drops
 *                   (204, empty-200, 429, 5xx) use delayed same-client repeat instead.
 *       orig_had_sig=true:  NONE -> ITUNES_SAP -> MAC_FAST_NOSIG -> NATIVE_NOSIG -> NONE
 *       orig_had_sig=false: NONE -> MAC_FAST_NOSIG -> NATIVE_NOSIG -> NONE
 *   - orig_had_sig=true,  FAST:     NONE -> ITUNES_SAP -> MAC_FAST_NOSIG -> NATIVE_NOSIG -> NONE
 *   - orig_had_sig=true,  MAC_FAST: NONE -> ITUNES_SAP -> NATIVE_NOSIG -> NONE
 *   - orig_had_sig=false, FAST:     NONE -> NATIVE_NOSIG -> MAC_FAST_NOSIG -> NONE
 *   - orig_had_sig=false, MAC_FAST: NONE -> NATIVE_NOSIG -> NONE
 */
static inline rw_auth_native_fallback_stage_t
rw_auth_native_next_fallback_stage_ex(
    rw_auth_native_mode_t eff_mode,
    rw_auth_native_fallback_stage_t cur_stage,
    long http_status,
    unsigned long body_len,
    long retry_after_sec,
    bool orig_had_sig)
{
	if (retry_after_sec > 0L) return RW_AUTH_FB_NONE;
	if (eff_mode != RW_AUTH_NATIVE_FAST &&
	    eff_mode != RW_AUTH_NATIVE_MAC_FAST &&
	    eff_mode != RW_AUTH_NATIVE_CONFIGURATOR) {
		return RW_AUTH_FB_NONE;
	}
	if (cur_stage == RW_AUTH_FB_NONE) {
		if (eff_mode == RW_AUTH_NATIVE_CONFIGURATOR) {
			if (http_status != 400L) return RW_AUTH_FB_NONE;
			return orig_had_sig ? RW_AUTH_FB_NATIVE_ITUNES_SAP : RW_AUTH_FB_MAC_FAST_NOSIG;
		}
		if (!rw_auth_native_resp_is_fallback_eligible(http_status, body_len, false)) {
			return RW_AUTH_FB_NONE;
		}
		return orig_had_sig ? RW_AUTH_FB_NATIVE_ITUNES_SAP : RW_AUTH_FB_NATIVE_NOSIG;
	}
	if (cur_stage == RW_AUTH_FB_NATIVE_ITUNES_SAP) {
		if (!rw_auth_native_resp_is_fallback_eligible(http_status, body_len, true)) {
			return RW_AUTH_FB_NONE;
		}
		return (eff_mode == RW_AUTH_NATIVE_MAC_FAST) ? RW_AUTH_FB_NATIVE_NOSIG : RW_AUTH_FB_MAC_FAST_NOSIG;
	}
	if (cur_stage == RW_AUTH_FB_MAC_FAST_NOSIG) {
		if (!rw_auth_native_resp_is_fallback_eligible(http_status, body_len, true)) {
			return RW_AUTH_FB_NONE;
		}
		return (orig_had_sig || eff_mode == RW_AUTH_NATIVE_CONFIGURATOR) ? RW_AUTH_FB_NATIVE_NOSIG : RW_AUTH_FB_NONE;
	}
	if (cur_stage == RW_AUTH_FB_NATIVE_NOSIG) {
		if (!rw_auth_native_resp_is_fallback_eligible(http_status, body_len, true)) {
			return RW_AUTH_FB_NONE;
		}
		if (!orig_had_sig && eff_mode == RW_AUTH_NATIVE_FAST) {
			return RW_AUTH_FB_MAC_FAST_NOSIG;
		}
		return RW_AUTH_FB_NONE;
	}
	return RW_AUTH_FB_NONE;
}

static inline rw_auth_native_fallback_stage_t
rw_auth_native_next_fallback_stage(
    rw_auth_native_mode_t eff_mode,
    rw_auth_native_fallback_stage_t cur_stage,
    long http_status,
    long retry_after_sec,
    bool orig_had_sig)
{
	return rw_auth_native_next_fallback_stage_ex(
	    eff_mode, cur_stage, http_status, 1UL, retry_after_sec, orig_had_sig);
}

static inline bool
rw_auth_native_should_fallback_on_status(
    rw_auth_native_mode_t eff_mode,
    long http_status,
    bool already_retried,
    long retry_after_sec)
{
	if (already_retried || retry_after_sec > 0L) return false;
	if (eff_mode == RW_AUTH_NATIVE_MAC_FAST) {
		return (http_status == 400L || http_status == 429L || http_status == 503L);
	}
	return (eff_mode == RW_AUTH_NATIVE_FAST) &&
	    (http_status == 400L || http_status == 429L || http_status == 503L);
}

/*
 * Anti-storm circuit breaker for accountsd POST /auth/v1/native*:
 * - Allows up to 3 silent requests per 30s sliding window; 4th+ trips a 30s local cooldown.
 * - Interactive user credential entries bypass the local silent burst cooldown (while keeping
 *   an independent bounded 3/30s -> 15s anti-loop cap), so background silent PET bursts never
 *   block a real password entry.
 * - Genuine server-imposed Retry-After / 429 cooldowns (clamped 15..180s) ALWAYS block both
 *   silent and interactive requests to prevent hammering Apple's rate limiter.
 */
typedef struct {
	int64_t cooldown_until_ms;
	int64_t window_start_ms;
	uint32_t window_count;
	int64_t last_ok_ms;
	int64_t server_cooldown_until_ms;
	int64_t interactive_cooldown_until_ms;
	int64_t interactive_window_start_ms;
	uint32_t interactive_window_count;
} rw_auth_native_guard_t;

static inline bool
rw_auth_native_guard_allow_ex(rw_auth_native_guard_t *g, int64_t now_ms, bool is_interactive)
{
	if (g == NULL) return true;
	if (g->server_cooldown_until_ms > now_ms) {
		return false;
	}
	if (is_interactive) {
		if (g->interactive_cooldown_until_ms > now_ms) {
			return false;
		}
		if (g->interactive_window_start_ms == 0LL || (now_ms - g->interactive_window_start_ms) >= 30000LL) {
			g->interactive_window_start_ms = now_ms;
			g->interactive_window_count = 0u;
		}
		if (g->interactive_window_count >= 3u) {
			g->interactive_cooldown_until_ms = now_ms + 15000LL;
			g->interactive_window_count = 0u;
			g->interactive_window_start_ms = 0LL;
			return false;
		}
		g->interactive_window_count++;
		return true;
	}
	if (g->cooldown_until_ms > now_ms) {
		return false;
	}
	if (g->window_start_ms == 0LL || (now_ms - g->window_start_ms) >= 30000LL) {
		g->window_start_ms = now_ms;
		g->window_count = 0u;
	}
	if (g->window_count >= 3u) {
		g->cooldown_until_ms = now_ms + 30000LL;
		g->window_count = 0u;
		g->window_start_ms = 0LL;
		return false;
	}
	g->window_count++;
	return true;
}

static inline bool
rw_auth_native_guard_allow(rw_auth_native_guard_t *g, int64_t now_ms)
{
	return rw_auth_native_guard_allow_ex(g, now_ms, false);
}

static inline int64_t
rw_auth_native_guard_rem_ms(const rw_auth_native_guard_t *g, int64_t now_ms, bool is_interactive)
{
	if (g == NULL) return 0LL;
	int64_t until = g->server_cooldown_until_ms;
	int64_t local_until = is_interactive ? g->interactive_cooldown_until_ms : g->cooldown_until_ms;
	if (local_until > until) {
		until = local_until;
	}
	return (until > now_ms) ? (until - now_ms) : 0LL;
}

static inline void
rw_auth_native_guard_record(rw_auth_native_guard_t *g, int64_t now_ms,
    long http_status, unsigned long body_len, long retry_after_sec, bool auth_ok)
{
	if (g == NULL) return;
	if (auth_ok && http_status == 200L && body_len > 0UL) {
		g->last_ok_ms = now_ms;
		return;
	}
	int64_t cool_ms = 0LL;
	if (retry_after_sec > 0L && (http_status == 429L || (http_status == 200L && body_len == 0UL))) {
		long clamped = retry_after_sec;
		if (clamped < 15L) clamped = 15L;
		if (clamped > 180L) clamped = 180L;
		cool_ms = (int64_t)clamped * 1000LL;
	} else if (http_status == 429L) {
		cool_ms = 30000LL;
	}
	if (cool_ms > 0LL) {
		int64_t target = now_ms + cool_ms;
		if (target > g->server_cooldown_until_ms) {
			g->server_cooldown_until_ms = target;
		}
		if (target > g->cooldown_until_ms) {
			g->cooldown_until_ms = target;
		}
	}
}

static inline void
rw_auth_native_cluster_tag(const char *daiquiri_hdr, char *out, size_t cap)
{
	if (out == NULL || cap == 0u) return;
	const char *tag = "none";
	if (daiquiri_hdr != NULL && daiquiri_hdr[0] != '\0') {
		if (strstr(daiquiri_hdr, "sketchy") != NULL) tag = "sketchy";
		else if (strstr(daiquiri_hdr, "l7services") != NULL) tag = "l7services";
		else tag = "other";
	}
	size_t n = strlen(tag);
	if (n >= cap) n = cap - 1u;
	memcpy(out, tag, n);
	out[n] = '\0';
}

#ifndef _WIN32
static inline bool
rw_auth_native_validate_stat(mode_t mode, uid_t uid, off_t size, uid_t expected_uid)
{
	if (!S_ISREG(mode)) return false;
	if (uid != expected_uid) return false;
	if ((mode & (mode_t)0022) != 0) return false;
	if (size <= 0 || size > (off_t)RW_AUTH_NATIVE_MODE_MAX_BYTES) return false;
	return true;
}

/*
 * Read auth_native_mode.txt with C1 security invariants:
 * - Missing file (ENOENT) -> default RW_AUTH_NATIVE_FAST (native iOS UA without dt:1 so Apple
 *   returns iOS storefront ,29 and refreshes mz_at0-<pod> cookies for native iOS MZBuy;
 *   caller still gates on anisette_url active).
 * - Symlink (ELOOP), non-root, group/world-writable, FIFO, directory, oversized (>64 B), or I/O error
 *   -> fail-closed RW_AUTH_NATIVE_OFF.
 */
static inline rw_auth_native_mode_t
rw_auth_native_read_mode_uid(const char *path, uid_t expected_uid)
{
	char buf[RW_AUTH_NATIVE_MODE_MAX_BYTES + 1];
	struct stat st;
	int fd;
	size_t total = 0u;

	if (path == NULL || path[0] == '\0') return RW_AUTH_NATIVE_OFF;
	do {
		fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
	} while (fd < 0 && errno == EINTR);
	if (fd < 0) {
		return (errno == ENOENT) ? RW_AUTH_NATIVE_CONFIGURATOR : RW_AUTH_NATIVE_OFF;
	}
	if (fstat(fd, &st) != 0 ||
	    !rw_auth_native_validate_stat(st.st_mode, st.st_uid, st.st_size, expected_uid)) {
		close(fd);
		return RW_AUTH_NATIVE_OFF;
	}
	while (total < (size_t)RW_AUTH_NATIVE_MODE_MAX_BYTES) {
		ssize_t r = read(fd, buf + total, (size_t)RW_AUTH_NATIVE_MODE_MAX_BYTES - total);
		if (r < 0) {
			if (errno == EINTR) continue;
			close(fd);
			return RW_AUTH_NATIVE_OFF;
		}
		if (r == 0) break;
		total += (size_t)r;
	}
	close(fd);
	if (total == 0u) return RW_AUTH_NATIVE_OFF;
	buf[total] = '\0';
	return rw_auth_native_parse_mode(buf, total);
}
#endif /* !_WIN32 */


/*
 * Bounded Anisette sync / provision / time-adjustment / GSA loop breakers.
 *
 * When Apple's GsService2 returns a retryable Anisette error (e.g. hsc=434 /
 * X-Apple-I-MD-Action: resync) and akd calls syncAnisetteWithSIMData:, returning
 * YES unconditionally without changing the ADI state traps akd in an infinite
 * ~1 req/s retry loop (loading spinner forever).
 *   - 1st sync in window: no-op YES (avoids rotating MID on a transient sync).
 *   - 2nd sync in window: trigger 1-shot /reprovision so akd retries with a fresh
 *     in-sync ADI profile, then return YES.
 *   - 3rd+ sync in window: return NO + error to break any persistent loop.
 */
typedef enum {
	RW_SYNC_ACTION_NOOP_OK        = 0,
	RW_SYNC_ACTION_REPROVISION_OK = 1,
	RW_SYNC_ACTION_FAIL_BREAK     = 2,
} rw_anisette_sync_action_t;

typedef struct {
	int64_t  window_start_ms;
	uint32_t count;
	int64_t  last_sync_ok_ms;
} rw_anisette_sync_tracker_t;

static inline rw_anisette_sync_action_t
rw_anisette_sync_decide(rw_anisette_sync_tracker_t *tr, int64_t now_ms, int64_t window_ms)
{
	if (tr == NULL) return RW_SYNC_ACTION_NOOP_OK;
	if (window_ms <= 0LL) window_ms = 30000LL;
	if (tr->count == 0u || now_ms < tr->window_start_ms ||
	    (now_ms - tr->window_start_ms) > window_ms) {
		tr->window_start_ms = now_ms;
		tr->count = 1u;
		return RW_SYNC_ACTION_NOOP_OK;
	}
	tr->count++;
	if (tr->count == 2u) {
		return RW_SYNC_ACTION_REPROVISION_OK;
	}
	return RW_SYNC_ACTION_FAIL_BREAK;
}

static inline void
rw_anisette_sync_record_inplace_ok(rw_anisette_sync_tracker_t *tr, int64_t now_ms)
{
	if (tr == NULL || now_ms <= 0LL) return;
	tr->last_sync_ok_ms = now_ms;
}

/*
 * Coalesces concurrent 434 sync calls that were already in flight when an
 * in-place /sync succeeded within coalesce_ms, preventing a second concurrent
 * 434 from escalating to /reprovision and rotating X-Apple-I-MD-M (which
 * causes Apple GSA to demand a fresh 2FA SMS OTP).
 */
static inline rw_anisette_sync_action_t
rw_anisette_sync_decide_coalesced(
    rw_anisette_sync_tracker_t *tr,
    int64_t now_ms,
    int64_t window_ms,
    int64_t coalesce_ms,
    bool *coalesced_out)
{
	if (coalesced_out != NULL) *coalesced_out = false;
	if (tr == NULL) return RW_SYNC_ACTION_NOOP_OK;
	if (coalesce_ms > 0LL && tr->last_sync_ok_ms > 0LL &&
	    now_ms >= tr->last_sync_ok_ms &&
	    (now_ms - tr->last_sync_ok_ms) <= coalesce_ms) {
		if (coalesced_out != NULL) *coalesced_out = true;
		return RW_SYNC_ACTION_NOOP_OK;
	}
	return rw_anisette_sync_decide(tr, now_ms, window_ms);
}

static inline bool
rw_anisette_repeat_should_break(
    rw_anisette_sync_tracker_t *tr,
    int64_t now_ms,
    int64_t window_ms,
    uint32_t max_ok)
{
	if (tr == NULL) return false;
	if (window_ms <= 0LL) window_ms = 30000LL;
	if (max_ok == 0u) max_ok = 1u;
	if (tr->count == 0u || now_ms < tr->window_start_ms ||
	    (now_ms - tr->window_start_ms) > window_ms) {
		tr->window_start_ms = now_ms;
		tr->count = 1u;
		return false;
	}
	tr->count++;
	return tr->count > max_ok;
}

typedef enum {
	RW_AIAS_LOOP_ALLOW       = 0,
	RW_AIAS_LOOP_REPROVISION = 1,
	RW_AIAS_LOOP_STUCK       = 2,
} rw_gsa_aias_loop_action_t;

typedef struct {
	int64_t  window_start_ms;
	uint32_t count;
	bool     reprov_fired;
	char     last_op[24];
} rw_gsa_aias_loop_tracker_t;

static inline rw_gsa_aias_loop_action_t
rw_gsa_aias_loop_decide(
    rw_gsa_aias_loop_tracker_t *tr,
    const char *op_cstr,
    int64_t now_ms,
    int64_t window_ms)
{
	const char *eff_op = (op_cstr != NULL && op_cstr[0] != '\0') ? op_cstr : "none";
	size_t olen = 0u;
	char norm_op[24];

	if (tr == NULL) return RW_AIAS_LOOP_ALLOW;
	if (window_ms <= 0LL) window_ms = 20000LL;
	while (eff_op[olen] != '\0' && olen + 1u < sizeof(norm_op)) {
		norm_op[olen] = eff_op[olen];
		olen++;
	}
	norm_op[olen] = '\0';

	if (tr->count == 0u || now_ms < tr->window_start_ms ||
	    (now_ms - tr->window_start_ms) > window_ms ||
	    strcmp(tr->last_op, norm_op) != 0) {
		tr->window_start_ms = now_ms;
		tr->count = 1u;
		tr->reprov_fired = false;
		memcpy(tr->last_op, norm_op, olen + 1u);
		return RW_AIAS_LOOP_ALLOW;
	}
	tr->count++;
	if (tr->count == 6u && !tr->reprov_fired) {
		tr->reprov_fired = true;
		return RW_AIAS_LOOP_REPROVISION;
	}
	if (tr->count >= 10u) {
		return RW_AIAS_LOOP_STUCK;
	}
	return RW_AIAS_LOOP_ALLOW;
}

static inline void
rw_gsa_sanitize_token(const char *raw, char *out, size_t cap, bool allow_space)
{
	size_t n = 0u;
	if (out == NULL || cap == 0u) return;
	if (raw == NULL || raw[0] == '\0') {
		if (cap >= 5u) {
			memcpy(out, "none", 5u);
		} else {
			out[0] = '\0';
		}
		return;
	}
	for (size_t i = 0u; raw[i] != '\0' && n + 1u < cap; i++) {
		unsigned char c = (unsigned char)raw[i];
		if (c == '\r' || c == '\n' || c == '\t') {
			if (allow_space) {
				if (n > 0u && out[n - 1u] != ' ') out[n++] = ' ';
			} else {
				out[n++] = '_';
			}
			continue;
		}
		if (c < 0x20u || c >= 0x7Fu) continue;
		if (!allow_space && c == ' ') {
			out[n++] = '_';
			continue;
		}
		out[n++] = (char)c;
	}
	while (n > 0u && out[n - 1u] == ' ') n--;
	if (n == 0u && cap >= 5u) {
		memcpy(out, "none", 5u);
	} else {
		out[n] = '\0';
	}
}

/*
 * Strict Objective-C runtime type-encoding single-arg matcher.
 * Pattern codes:
 *   '@' : Objective-C object pointer ('@')
 *   'q' : integer scalar ('q', 'Q', 'l', 'L', 'i', 'I', 's', 'S')
 *   'B' : boolean ('B', 'c', 'C')
 *   '^' : pointer ('^', '*')
 *   'v' : void ('v')
 *   '?' : any non-struct single-register scalar/pointer (never dereferenced as ObjC)
 * Note: skips leading ObjC type qualifiers ('r','n','N','o','O','R','V').
 */
static inline char
rw_objc_type_strip_qual(const char *enc)
{
	if (enc == NULL) return '\0';
	while (*enc == 'r' || *enc == 'n' || *enc == 'N' ||
	       *enc == 'o' || *enc == 'O' || *enc == 'R' || *enc == 'V') {
		enc++;
	}
	return *enc;
}

static inline bool
rw_objc_type_is_int(char c)
{
	return c == 'q' || c == 'Q' || c == 'l' || c == 'L' ||
	       c == 'i' || c == 'I' || c == 's' || c == 'S';
}

static inline bool
rw_objc_type_is_bool(char c)
{
	return c == 'B' || c == 'c' || c == 'C';
}

static inline bool
rw_objc_type_matches_pat(const char *enc, char pat)
{
	char c = rw_objc_type_strip_qual(enc);
	if (c == '\0') return false;
	switch (pat) {
	case '@': return c == '@';
	case 'q': return rw_objc_type_is_int(c);
	case 'B': return rw_objc_type_is_bool(c);
	case '^': return c == '^' || c == '*';
	case 'v': return c == 'v';
	case '?': return c == '@' || rw_objc_type_is_int(c) || rw_objc_type_is_bool(c) || c == '^' || c == '*';
	default:  return c == pat;
	}
}

/*
 * Per-noise-bucket rate-limit classifier for appstored NSErrorTrap.
 * Returns per-bucket cap (> 0) and writes *bucket_out in [0, RW_STORE_NSERR_NOISE_BUCKETS),
 * or returns 0u if the domain/code is not a known high-frequency noise source.
 */
#define RW_STORE_NSERR_NOISE_BUCKETS 5u
#define RW_STORE_NSERR_GLOBAL_CAP 240u

static inline uint32_t
rw_store_nserr_bucket_cap(const char *domain, long code, uint32_t *bucket_out)
{
	if (bucket_out != NULL) *bucket_out = 0u;
	if (domain == NULL || domain[0] == '\0') return 0u;
	if (strcmp(domain, "NSURLErrorDomain") == 0) {
		if (code == -999L) {
			if (bucket_out != NULL) *bucket_out = 0u;
			return 10u;
		}
		if (code == -1009L) {
			if (bucket_out != NULL) *bucket_out = 1u;
			return 4u;
		}
		return 0u;
	}
	if (strcmp(domain, "ASDServerErrorDomain") == 0 && code == 3027L) {
		if (bucket_out != NULL) *bucket_out = 2u;
		return 6u;
	}
	if (strcmp(domain, "AMSErrorDomain") == 0 &&
	    (code == 4L || code == 5L || code == 7L || code == 12L || code == 102L || code == 600L)) {
		if (bucket_out != NULL) *bucket_out = 3u;
		return 10u;
	}
	if (strcmp(domain, "MIInstallerErrorDomain") == 0 && code == 131L) {
		if (bucket_out != NULL) *bucket_out = 4u;
		return 6u;
	}
	return 0u;
}

#endif /* REDWOOD_ANISETTE_UTIL_H */
