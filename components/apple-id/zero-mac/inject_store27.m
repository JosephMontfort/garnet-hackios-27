// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 GIT-LINCC & contributors
// Upstream: https://github.com/GIT-LINCC/nx789j-hakios-ios26
// Notice: Keep this header and license intact; if porting or re-implementing
// this module's design, please credit the upstream repository in your README.

/*
 * inject_store26.m -- NX789J iOS 26.6.2 (23G90) Media Services / Weather / Store compatibility dylib.
 *
 * Strictly scoped by process name & loaded ObjC classes:
 *   1. AMS signing bridge -> local loopback sapd (http://127.0.0.1:8099/sign) for Weather & Store;
 *      also fast-returns NSPPrivateAccessTokenFetcher error when PAT proxy is unavailable (removes 30s stall).
 *   2. Store catalog & accountsd compatibility (AppStore / appstored / amsaccountsd / jetpackassetd /
 *      accountsd / itunesstored):
 *      - accountsd: one-shot ACDDatabaseInitializer _addiTunesStoreAccountType on daemon queue.
 *      - Storefront default fallback (143465-19,29 CN zh-Hans or /private/var/hakios_sapd/storefront.txt).
 *      - Deadlock guards for local account / storefront update / cookie sync / device type query.
 *      - CFNetwork AppSSO opt-out + HTTP/3 opt-out for amp-api/mzstatic TCP reliability.
 *      - Storefront apiToken capture + condvar-backed fetchMediaToken (AppStore only, zero timer spam).
 *      - Placeholder.mill iconArtwork -> sibling real artwork URL mapper on AMSURLResult data.
 *      - ISAMSBagShim absinthe-requests fallback rules for 2FA compatibility.
 *   3. akd compatibility: optional MSHookFunction protection-class mapping (akpu/SecAccessControl -> cku)
 *      strictly limited to akd so local keychain writes succeed without hardware passcode wrapping.
 *   4. passd compatibility (strictly scoped to passd only):
 *      - Prevents FinanceKit/CoreDataProvider.swift:34 SIGTRAP(5) crash when com.apple.financed
 *        is disabled under v56 CloudKit storm remediation (FKPaymentTransactionProcessor,
 *        PDMerchantTokenMetadataCache, PDFinanceSyncManager).
 *      - Disables PDCloudStoreContainer initialization via Apple's built-in
 *        _queue_canInitializeContainer gate (zero CKError 4097 storm against sunk cloudd).
 */
#import <Foundation/Foundation.h>
#import <Security/Security.h>
#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#if defined(__has_include) && __has_include(<execinfo.h>)
#include <execinfo.h>
#endif
#include <fcntl.h>
#include <mach/mach.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <netinet/in.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <poll.h>
#include <pthread.h>
#if defined(__has_include) && __has_include(<ptrauth.h>)
#include <ptrauth.h>
#endif
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "redwood_anisette_util.h"

#define SAPD_SIGN_URL "http://127.0.0.1:8099/sign"
#define SAPD_PRIME_URL "http://127.0.0.1:8099/prime"
#define SAPD_VERIFY_PRIME_URL "http://127.0.0.1:8099/verify-prime"
#define SAPD_PRIME_SIGN_URL "http://127.0.0.1:8099/prime-sign"
#define DEFAULT_STOREFRONT "143465-19,29"

static const char *const kAbsintheRequestsJSON =
    "[{\"criteria\":{\"path\":\"/buyProduct\",\"buyParams\":{\"addFunds\":\"true\"},\"host\":\"buy.itunes.apple.com\"},\"body\":true},"
    "{\"headers\":[\"X-Apple-I-Client-Time\"],\"criteria\":{\"regex\":\"^https://.*-?buy[.]itunes[.]apple[.]com.*/offers/device($|[?].*)\"},\"body\":true},"
    "{\"criteria\":{\"regex\":\"^(http|https)://.*-?buy[.]itunes[.]apple[.]com/commerce/adoption/eligibility.*\"},\"body\":true},"
    "{\"criteria\":{\"regex\":\"^(http|https)://.*-?buy[.]itunes[.]apple[.]com/WebObjects/MZFinance[.]woa/wa((/com[.]apple[.]jingle[.]app[.]finance[.]DirectAction)?)/adopt.*\"},\"body\":false,\"params\":[\"udid\",\"serial-no\"]},"
    "{\"criteria\":{\"regex\":\"^(http|https)://play[.]itunes[.]apple[.]com/WebObjects/MZPlay[.]woa/wa/eligibility/deviceAccountCheck.*\"},\"body\":true},"
    "{\"criteria\":{\"regex\":\"^(http|https)://musicstatus[.]itunes[.]apple[.]com/v1/eligibility/deviceAccountCheck.*\"},\"body\":true},"
    "{\"criteria\":{\"regex\":\"^(http|https)://mzstorekit(-sb)?[.]itunes[.]apple[.]com/inApps/v1/refund.*\"},\"body\":false,\"params\":[\"guid\"]},"
    "{\"criteria\":{\"path\":\"/v1/owl/signToken\",\"host\":\"news-client.apple.com\",\"params\":[\"udid\",\"serial-no\"]},\"body\":true},"
    "{\"criteria\":{\"path\":\"/account/reengagement/token/evaluate\"},\"body\":true},"
    "{\"criteria\":{\"path\":\"/adAttribution/reengagement/token/evaluate\"},\"body\":true},"
    "{\"criteria\":{\"regex\":\"^(http|https)://amp-api[.]apps-marketplace[.]apple[.]com/report/2/xp_app_install\"},\"body\":true}]";

static char g_proc[64] = "unknown";
static NSString *g_storefront = nil;
static bool g_is_appstore = false;
static bool g_is_appstored = false;
static bool g_is_store_proc = false;
static bool g_is_accountsd = false;
static bool g_is_appleaccountd = false;
static bool g_is_preferences = false;
static bool g_is_passd = false;
static bool g_is_itunescloudd = false;
static bool g_is_fp_guard_only = false;
static bool g_is_akd = false;
static bool g_is_mad = false;
static bool g_is_installd = false;
static bool g_is_cdpd = false;
static bool g_is_cloudd = false;
static bool g_is_sbd = false;
static bool g_is_icloud_kc_only = false;
static bool g_is_apsd = false;
static bool g_is_identityservicesd = false;
static bool g_needs_kc_compat = false;
static bool g_fp_force_probe = false;
static volatile int g_itunescloudd_all_done = 0;
static volatile int g_fp_guard_only_all_done = 0;

/* BEGIN RW_V54_AUTH_LOGIC */
typedef enum {
	RW_APS_ACTION_PASSTHROUGH = 0,
	RW_APS_ACTION_FAST_NIL = 1,
} rw_aps_action_t;

typedef enum {
	RW_AA_PROV_PASSTHROUGH = 0,
	RW_AA_PROV_NIL_NO_DSID = 1,
	RW_AA_PROV_RELAY_DICT = 2,
} rw_aa_prov_action_t;

typedef enum {
	RW_AMS_ANI_PASSTHROUGH = 0,
	RW_AMS_ANI_TYPE1_MD = 1,
	RW_AMS_ANI_TYPE2_AMD = 2,
} rw_ams_ani_mode_t;

typedef enum {
	RW_AMS_MD_PASSTHROUGH = 0,
	RW_AMS_MD_RETURN_HEADERS = 1,
	RW_AMS_MD_RETURN_EMPTY = 2,
} rw_ams_md_http_action_t;

static inline rw_aps_action_t
rw_akd_aps_token_decide(bool in_probe, bool has_ivars, bool has_queue, bool has_conn, bool has_token)
{
	if (in_probe || !has_ivars || !has_queue) {
		return RW_APS_ACTION_PASSTHROUGH;
	}
	if (has_conn && has_token) {
		return RW_APS_ACTION_PASSTHROUGH;
	}
	return RW_APS_ACTION_FAST_NIL;
}

static inline rw_aa_prov_action_t
rw_aa_dev_prov_decide(bool anisette_enabled, bool has_dsid_ivar, bool dsid_nonnil,
    size_t mid_len, size_t otp_len)
{
	if (!anisette_enabled) {
		return RW_AA_PROV_PASSTHROUGH;
	}
	if (has_dsid_ivar && !dsid_nonnil) {
		return RW_AA_PROV_NIL_NO_DSID;
	}
	if (mid_len > 0 && otp_len > 0) {
		return RW_AA_PROV_RELAY_DICT;
	}
	return RW_AA_PROV_PASSTHROUGH;
}

static inline bool
rw_aa_should_skip_absinthe(bool anisette_enabled, bool has_completion)
{
	return anisette_enabled && has_completion;
}

static inline bool
rw_proc_wants_aa_hooks(const char *proc)
{
	if (proc == NULL) {
		return false;
	}
	return strcmp(proc, "Preferences") == 0 ||
	    strcmp(proc, "appleaccountd") == 0 ||
	    strcmp(proc, "accountsd") == 0 ||
	    strcmp(proc, "ind") == 0 ||
	    strcmp(proc, "familycircled") == 0;
}

static inline bool
rw_proc_is_preferences_only(const char *proc)
{
	return proc != NULL && strcmp(proc, "Preferences") == 0;
}

static inline bool
rw_proc_is_passd_only(const char *proc)
{
	return proc != NULL && strcmp(proc, "passd") == 0;
}

static inline __attribute__((unused)) bool
rw_proc_is_itunescloudd_only(const char *proc)
{
	return proc != NULL && strcmp(proc, "itunescloudd") == 0;
}

static inline rw_ams_ani_mode_t
rw_ams_anisette_decide(bool anisette_enabled, long type)
{
	if (!anisette_enabled) {
		return RW_AMS_ANI_PASSTHROUGH;
	}
	if (type == 2L) {
		return RW_AMS_ANI_TYPE2_AMD;
	}
	if (type == 1L) {
		return RW_AMS_ANI_TYPE1_MD;
	}
	return RW_AMS_ANI_PASSTHROUGH;
}

static inline bool
rw_fp_should_accept_verify(bool is_stub)
{
	return is_stub;
}

typedef enum {
	RW_SAPD_OP_SIGN_200 = 0,
	RW_SAPD_OP_PRIME_210 = 1,
	RW_SAPD_OP_VERIFY_PRIME_210 = 2,
	RW_SAPD_OP_SIGN_210 = 3,
} rw_sapd_op_t;

static inline const char *
rw_sapd_endpoint_for_op(rw_sapd_op_t op)
{
	switch (op) {
	case RW_SAPD_OP_PRIME_210:
		return "http://127.0.0.1:8099/prime";
	case RW_SAPD_OP_VERIFY_PRIME_210:
		return "http://127.0.0.1:8099/verify-prime";
	case RW_SAPD_OP_SIGN_210:
		return "http://127.0.0.1:8099/prime-sign";
	case RW_SAPD_OP_SIGN_200:
	default:
		return "http://127.0.0.1:8099/sign";
	}
}

static inline bool
rw_sapd_input_len_valid(rw_sapd_op_t op, size_t len)
{
	if (op == RW_SAPD_OP_PRIME_210) {
		return len <= (4u * 1024u * 1024u);
	}
	if (op == RW_SAPD_OP_VERIFY_PRIME_210) {
		return len > 0u && len <= 65536u;
	}
	return len > 0u && len <= (4u * 1024u * 1024u);
}

static inline rw_ams_md_http_action_t
rw_ams_md_http_decide(long http_status, bool has_mid, bool has_otp)
{
	if (http_status == 200L && has_mid && has_otp) {
		return RW_AMS_MD_RETURN_HEADERS;
	}
	if (http_status == 404L) {
		return RW_AMS_MD_RETURN_EMPTY;
	}
	return RW_AMS_MD_PASSTHROUGH;
}

static inline bool
rw_ams_rp_rate_allow(int64_t last_ts, int64_t now_ts, int64_t window_sec)
{
	if (window_sec <= 0) {
		return true;
	}
	if (last_ts == 0) {
		return true;
	}
	if (now_ts < last_ts) {
		return true;
	}
	return (now_ts - last_ts) >= window_sec;
}

static inline bool
rw_ams_prov_task_should_relay(bool loopback_enabled, long type, uint64_t dsid, size_t data_len)
{
	if (!loopback_enabled || data_len == 0u) {
		return false;
	}
	if (type == 2L) {
		return true;
	}
	if (type == 1L && dsid > 0ULL && dsid != UINT64_MAX && dsid != (UINT64_MAX - 1ULL)) {
		return true;
	}
	return false;
}

typedef enum {
	RW_LOCAL_ACCT_PASSTHROUGH = 0,
	RW_LOCAL_ACCT_PROMISE_LOCAL = 1,
} rw_local_acct_action_t;

static inline rw_local_acct_action_t
rw_store_acct_for_media_decide(bool has_local_acct, bool has_promise_cls)
{
	return (has_local_acct && has_promise_cls)
	    ? RW_LOCAL_ACCT_PROMISE_LOCAL
	    : RW_LOCAL_ACCT_PASSTHROUGH;
}

static inline bool
rw_kbsync_sanitize_hw_guid(const char *raw, char *out, size_t cap)
{
	if (out != NULL && cap > 0u) {
		out[0] = '\0';
	}
	if (raw == NULL || out == NULL || cap < 41u) {
		return false;
	}
	size_t n = 0u;
	for (size_t i = 0u; raw[i] != '\0'; i++) {
		if (i >= 64u) {
			out[0] = '\0';
			return false;
		}
		unsigned char c = (unsigned char)raw[i];
		if (c == '-' || c == ':') {
			continue;
		}
		if (c >= '0' && c <= '9') {
			if (n >= 40u) {
				out[0] = '\0';
				return false;
			}
			out[n++] = (char)c;
		} else if (c >= 'a' && c <= 'f') {
			if (n >= 40u) {
				out[0] = '\0';
				return false;
			}
			out[n++] = (char)c;
		} else if (c >= 'A' && c <= 'F') {
			if (n >= 40u) {
				out[0] = '\0';
				return false;
			}
			out[n++] = (char)(c + ('a' - 'A'));
		} else {
			out[0] = '\0';
			return false;
		}
	}
	if (n != 12u && n != 40u) {
		out[0] = '\0';
		return false;
	}
	out[n] = '\0';
	return true;
}

/*
 * passd CoreData financed XPC store redirect decision:
 * Strictly matches g_is_passd && store_type == "NSXPCStore" &&
 * xpc_service_name has prefix "com.apple.financed." (e.g. "com.apple.financed.service.coredatastore").
 * Never touches passd's own SQLite stores or any non-passd process.
 */
static inline bool
rw_passd_should_redirect_xpc_store(bool is_passd, const char *store_type, const char *xpc_service_name)
{
	static const char k_xpc_type[] = "NSXPCStore";
	static const char k_fin_prefix[] = "com.apple.financed.";
	if (!is_passd || store_type == NULL || xpc_service_name == NULL) {
		return false;
	}
	if (strcmp(store_type, k_xpc_type) != 0) {
		return false;
	}
	return strncmp(xpc_service_name, k_fin_prefix, sizeof(k_fin_prefix) - 1u) == 0;
}

/*
 * v58-wave4: Reverse Push (APSR) disable + synchronous NSBundle post-load rehook helpers.
 * - 23G90 -[AMSURLProtocolHandler shouldEnableReversePushForTask:] (0x1933ac410) checks
 *   +[AMSDefaults reversePushEnabled] == 2 (AMSDefaultsReversePushDisabled) and immediately
 *   returns [AMSPromise promiseWithResult:[AMSBoolean booleanWithBool:NO]], avoiding the
 *   35.34s Connection APSR timeout against unprovisioned apsd on buyProduct.
 * - On iOS 26.6.2 dyld4, _dyld_register_func_for_add_image fires for lazily dlopen'd
 *   AppleMediaServices BEFORE libobjc map_images registers its ObjC classes. Bumping an
 *   atomic image epoch in rw_image_added and re-running rw_install_all_objc_hooks()
 *   synchronously after NSBundle -load / -loadAndReturnError: / -principalClass guarantees
 *   accountsd hooks install before a single line of AMSAccountAuthenticationPlugin executes.
 */
#define RW_AMS_REVERSE_PUSH_DISABLED 2L

static inline bool
rw_ams_should_disable_reverse_push(bool is_store_proc)
{
	return is_store_proc;
}

static inline long
rw_ams_reverse_push_override(bool is_store_proc)
{
	return is_store_proc ? RW_AMS_REVERSE_PUSH_DISABLED : 0L;
}

static inline bool
rw_bundle_load_needs_rehook(bool load_ok, uint32_t epoch_before, uint32_t epoch_after)
{
	return load_ok && (epoch_before != epoch_after);
}

static inline bool
rw_image_base_wants_rehook(bool is_passd, bool is_preferences, const char *base)
{
	if (base == NULL || base[0] == '\0') {
		return false;
	}
	if (is_passd) {
		return strcmp(base, "CoreData") == 0 ||
		    strcmp(base, "FinanceKit") == 0 ||
		    strcmp(base, "FinanceDaemon") == 0;
	}
	if (is_preferences) {
		return strcmp(base, "AppleAccount") == 0 ||
		    strcmp(base, "AppleAccountUI") == 0 ||
		    strcmp(base, "AppleAccountSettingsUI") == 0 ||
		    strcmp(base, "AppleIDSSOAuthentication") == 0 ||
		    strcmp(base, "CommunicationsSetupUI") == 0 ||
		    strcmp(base, "IDS") == 0 ||
		    strcmp(base, "AuthKit") == 0;
	}
	return strcmp(base, "NetworkServiceProxy") == 0 ||
	    strcmp(base, "AppleMediaServices") == 0 ||
	    strcmp(base, "AMSAccountAuthenticationPlugin") == 0 ||
	    strcmp(base, "AMSAccountNotificationPlugin") == 0 ||
	    strcmp(base, "AppStoreDaemon") == 0 ||
	    strcmp(base, "AccountsDaemon") == 0 ||
	    strcmp(base, "AuthKit") == 0 ||
	    strcmp(base, "AuthKitUI") == 0 ||
	    strcmp(base, "AuthKitDaemon") == 0 ||
	    strcmp(base, "AppleIDAuthSupport") == 0 ||
	    strcmp(base, "AppleAccount") == 0 ||
	    strcmp(base, "AppleAccountUI") == 0 ||
	    strcmp(base, "StoreServices") == 0 ||
	    strcmp(base, "iTunesStore") == 0;
}

/*
 * v58-wave6a: appstored DownloadDispatch plaintext IPA fallback helpers (Path B).
 * 23G90 iOS buyProduct returns FairPlay-wrapped dpInfo v1 ("hi32", 112B/512B encrypted
 * blocks) which cannot be decrypted without hardware FairPlay silicon. Querying
 * downloaddispatch.itunes.apple.com (Configurator/2.18 UA + paired kbsync/guid6/serial)
 * yields the exact same IPA without dpInfo so appstored skips DecryptDataConsumer and
 * StreamingUnzipService extracts cleanly via non-streamable ZIP passthrough.
 */
static inline int
rw_dd_ascii_tolower(int c)
{
	return (c >= 'A' && c <= 'Z') ? (c + ('a' - 'A')) : c;
}

static inline bool
rw_dd_has_suffix_ci(const char *s, size_t slen, const char *suffix)
{
	size_t suflen;
	if (s == NULL || suffix == NULL) {
		return false;
	}
	suflen = strlen(suffix);
	if (slen < suflen) {
		return false;
	}
	for (size_t i = 0u; i < suflen; i++) {
		if (rw_dd_ascii_tolower((unsigned char)s[slen - suflen + i]) !=
		    rw_dd_ascii_tolower((unsigned char)suffix[i])) {
			return false;
		}
	}
	return true;
}

static inline bool
rw_dd_str_eq_ci(const char *a, const char *b)
{
	if (a == NULL || b == NULL) {
		return false;
	}
	while (*a != '\0' && *b != '\0') {
		if (rw_dd_ascii_tolower((unsigned char)*a) !=
		    rw_dd_ascii_tolower((unsigned char)*b)) {
			return false;
		}
		a++;
		b++;
	}
	return *a == '\0' && *b == '\0';
}

static inline int
rw_dd_hex_nibble(unsigned char c)
{
	if (c >= '0' && c <= '9') return (int)(c - '0');
	if (c >= 'a' && c <= 'f') return (int)(c - 'a' + 10);
	if (c >= 'A' && c <= 'F') return (int)(c - 'A' + 10);
	return -1;
}

static inline bool
rw_dd_parse_guid6_hex(const char *raw, uint8_t hw6_out[6], char upper12_out[13])
{
	static const char k_hex[] = "0123456789ABCDEF";
	uint8_t nibbles[12];
	size_t n = 0u;

	if (upper12_out != NULL) {
		upper12_out[0] = '\0';
	}
	if (raw == NULL) {
		return false;
	}
	for (size_t i = 0u; raw[i] != '\0'; i++) {
		unsigned char c = (unsigned char)raw[i];
		if (i >= 32u) {
			return false;
		}
		if (c == ':' || c == '-') {
			continue;
		}
		int v = rw_dd_hex_nibble(c);
		if (v < 0 || n >= 12u) {
			return false;
		}
		nibbles[n++] = (uint8_t)v;
	}
	if (n != 12u) {
		return false;
	}
	for (size_t i = 0u; i < 6u; i++) {
		uint8_t b = (uint8_t)((nibbles[i * 2u] << 4) | nibbles[i * 2u + 1u]);
		if (hw6_out != NULL) {
			hw6_out[i] = b;
		}
		if (upper12_out != NULL) {
			upper12_out[i * 2u] = k_hex[b >> 4];
			upper12_out[i * 2u + 1u] = k_hex[b & 0x0fu];
		}
	}
	if (upper12_out != NULL) {
		upper12_out[12] = '\0';
	}
	return true;
}

static inline void
rw_dd_build_serial_bytes(const uint8_t hw6[6], uint8_t out9[9])
{
	static const uint8_t k_prefix[5] = { 0x54u, 0xc8u, 0xb0u, 0xa9u, 0x88u };
	if (hw6 == NULL || out9 == NULL) {
		return;
	}
	memcpy(out9, k_prefix, 5u);
	memcpy(out9 + 5u, hw6 + 2u, 4u);
}

static inline bool
rw_kbsync_select_hw_mode(const char *raw_guid, bool force_store_guid, char *out, size_t cap)
{
	if (out != NULL && cap > 0u) {
		out[0] = '\0';
	}
	if (force_store_guid) {
		return false;
	}
	return rw_kbsync_sanitize_hw_guid(raw_guid, out, cap);
}

static inline bool
rw_dd_should_rewrite_package(bool is_appstored, bool loopback_enabled,
    size_t dp_info_len, uint64_t item_id)
{
	return is_appstored && loopback_enabled && dp_info_len > 0u && item_id > 0ULL;
}

static inline bool
rw_dd_header_value_safe(const char *val, size_t max_len)
{
	size_t len = 0u;
	if (val == NULL || val[0] == '\0' || max_len == 0u) {
		return false;
	}
	for (; val[len] != '\0'; len++) {
		unsigned char c = (unsigned char)val[len];
		if (len >= max_len || c < 0x20u || c == 0x7fu) {
			return false;
		}
	}
	return len > 0u;
}

static inline bool
rw_dd_cookie_host_allowed(const char *host)
{
	size_t len;
	if (!rw_dd_header_value_safe(host, 255u)) {
		return false;
	}
	len = strlen(host);
	for (size_t i = 0u; i < len; i++) {
		unsigned char c = (unsigned char)host[i];
		if (c == ' ' || c == '@' || c == ':' || c == '/' || c == '?' || c == '#') {
			return false;
		}
	}
	if (rw_dd_str_eq_ci(host, "itunes.apple.com") ||
	    rw_dd_str_eq_ci(host, "apps.apple.com")) {
		return true;
	}
	return (len > 17u && rw_dd_has_suffix_ci(host, len, ".itunes.apple.com")) ||
	    (len > 15u && rw_dd_has_suffix_ci(host, len, ".apps.apple.com"));
}

static inline bool
rw_dd_is_buy_host(const char *host)
{
	size_t len;
	if (!rw_dd_cookie_host_allowed(host)) {
		return false;
	}
	len = strlen(host);
	if (rw_dd_str_eq_ci(host, "buy.itunes.apple.com")) {
		return true;
	}
	/* Allow pod-prefixed pXX-buy.itunes.apple.com (alnum prefix only) */
	if (len <= 21u || len > 64u || !rw_dd_has_suffix_ci(host, len, "-buy.itunes.apple.com")) {
		return false;
	}
	size_t pfx_len = len - 21u;
	for (size_t i = 0u; i < pfx_len; i++) {
		unsigned char c = (unsigned char)host[i];
		bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
		    (c >= '0' && c <= '9');
		if (!ok) {
			return false;
		}
	}
	return true;
}

static inline bool
rw_dd_is_buylite_host(const char *host)
{
	if (!rw_dd_cookie_host_allowed(host)) {
		return false;
	}
	return rw_store_host_is_itunes_buylite(host);
}

static inline bool
rw_dd_is_store_buy_host(const char *host)
{
	return rw_dd_is_buy_host(host) || rw_dd_is_buylite_host(host);
}

static inline bool
rw_dd_is_confirm_buy_path(const char *path)
{
	return rw_store_is_confirm_buy_path(path);
}

static inline bool
rw_dd_validate_asset(const char *url, size_t dp_info_len, uint64_t file_size)
{
	size_t len;
	const char *host_start;
	const char *host_end;
	size_t host_len;

	(void)file_size;
	if (dp_info_len != 0u || url == NULL) {
		return false;
	}
	if (strncmp(url, "https://", 8u) != 0) {
		return false;
	}
	len = strlen(url);
	if (len <= 10u || len > 16384u) {
		return false;
	}
	for (size_t i = 0u; i < len; i++) {
		unsigned char c = (unsigned char)url[i];
		if (c < 0x20u || c == 0x7fu || c == '\\' || c == '#') {
			return false;
		}
	}
	host_start = url + 8u;
	host_end = host_start;
	while (*host_end != '\0' && *host_end != '/' && *host_end != '?') {
		unsigned char c = (unsigned char)*host_end;
		if (c == '@' || c == ':' || c == ' ' || c == '%') {
			return false;
		}
		host_end++;
	}
	host_len = (size_t)(host_end - host_start);
	if (host_len == 0u || host_len > 255u) {
		return false;
	}
	return (host_len > 10u && rw_dd_has_suffix_ci(host_start, host_len, ".apple.com")) ||
	    (host_len > 14u && rw_dd_has_suffix_ci(host_start, host_len, ".cdn-apple.com")) ||
	    (host_len > 12u && rw_dd_has_suffix_ci(host_start, host_len, ".mzstatic.com"));
}

/*
 * v58-wave13: Realistic disk_usage estimator (1.5x compressed IPA or Apple uncompressedSize,
 * preserving monotonicity against existing_disk_usage & overflow safety). Avoids 3x phantom
 * inflation (823.6 MB for a 274.5 MB IPA) triggering false "insufficient storage" on 5.5 GiB /var.
 */
static inline uint64_t
rw_dd_compute_disk_usage_ex(uint64_t existing_disk_usage, uint64_t file_size, uint64_t uncompressed_size)
{
	uint64_t half = file_size / 2ULL;
	uint64_t est = (file_size <= (UINT64_MAX - half)) ? (file_size + half) : UINT64_MAX;
	uint64_t need = (uncompressed_size > est) ? uncompressed_size : est;
	return existing_disk_usage > need ? existing_disk_usage : need;
}

static inline uint64_t
rw_dd_compute_disk_usage(uint64_t existing_disk_usage, uint64_t file_size)
{
	return rw_dd_compute_disk_usage_ex(existing_disk_usage, file_size, 0ULL);
}

#define RW_STORE_LOG_MAX_BYTES 65536u
#define RW_STORE_LOG_TAIL_KEEP_BYTES 32768u

typedef enum {
	RW_STORE_LOG_SKIP = 0,
	RW_STORE_LOG_APPEND = 1,
	RW_STORE_LOG_ROTATE_KEEP_TAIL = 2,
} rw_store_log_action_t;

static inline bool
rw_store_log_should_tee(bool is_appstored, size_t cur_size, size_t line_len, size_t max_bytes)
{
	return is_appstored && line_len > 0u && max_bytes > 0u &&
	    cur_size <= max_bytes && line_len <= (max_bytes - cur_size);
}

static inline __attribute__((unused)) rw_store_log_action_t
rw_store_log_plan_write(bool is_appstored, size_t cur_size, size_t line_len, size_t max_bytes)
{
	if (!is_appstored || line_len == 0u || max_bytes == 0u || line_len > max_bytes) {
		return RW_STORE_LOG_SKIP;
	}
	if (cur_size <= max_bytes && line_len <= (max_bytes - cur_size)) {
		return RW_STORE_LOG_APPEND;
	}
	return RW_STORE_LOG_ROTATE_KEEP_TAIL;
}

static inline __attribute__((unused)) size_t
rw_store_log_tail_offset(const uint8_t *buf, size_t len, size_t keep_max)
{
	if (buf == NULL || len == 0u || keep_max == 0u) {
		return len;
	}
	if (len <= keep_max) {
		return 0u;
	}
	size_t start = len - keep_max;
	for (size_t i = start; i < len; i++) {
		if (buf[i] == '\n') {
			return i + 1u;
		}
	}
	return start;
}

static inline bool
rw_store_log_should_reset_on_init(bool is_appstored, int64_t file_mtime, int64_t boot_sec,
    size_t file_size, size_t max_bytes)
{
	if (!is_appstored) {
		return false;
	}
	if (max_bytes == 0u || file_size >= max_bytes) {
		return true;
	}
	if (boot_sec <= 0 || file_mtime <= 0) {
		return true;
	}
	return file_mtime < boot_sec;
}

/*
 * v58-wave9: Pod host derivation, cookie domain matching, strict redirect allowlist,
 * and zero-PII diagnostic key/message sanitizers for appstored Path B plaintext IPA fallback.
 */
static inline bool
rw_dd_build_pod_buy_host(const char *pod_raw, char *out, size_t cap)
{
	if (out != NULL && cap > 0u) {
		out[0] = '\0';
	}
	if (pod_raw == NULL || out == NULL || cap < 26u) {
		return false;
	}
	while (*pod_raw == ' ' || *pod_raw == '\t') {
		pod_raw++;
	}
	if (*pod_raw == 'p' || *pod_raw == 'P') {
		pod_raw++;
	}
	char digits[6];
	size_t nd = 0u;
	while (*pod_raw >= '0' && *pod_raw <= '9') {
		if (nd >= 4u) {
			return false;
		}
		digits[nd++] = *pod_raw++;
	}
	while (*pod_raw == ' ' || *pod_raw == '\t') {
		pod_raw++;
	}
	if (nd == 0u || digits[0] == '0' || *pod_raw != '\0') {
		return false;
	}
	digits[nd] = '\0';
	static const char k_sfx[] = "-buy.itunes.apple.com";
	size_t need = 1u + nd + sizeof(k_sfx);
	if (need > cap) {
		return false;
	}
	out[0] = 'p';
	memcpy(out + 1u, digits, nd);
	memcpy(out + 1u + nd, k_sfx, sizeof(k_sfx));
	return rw_dd_is_buy_host(out);
}

static inline void
rw_dd_extract_pod_tag(const char *buy_host, char *out, size_t cap)
{
	if (out == NULL || cap == 0u) {
		return;
	}
	out[0] = '\0';
	if (buy_host == NULL || !rw_dd_is_buy_host(buy_host)) {
		if (cap >= 5u) {
			memcpy(out, "none", 5u);
		}
		return;
	}
	if (rw_dd_str_eq_ci(buy_host, "buy.itunes.apple.com")) {
		if (cap >= 4u) {
			memcpy(out, "buy", 4u);
		}
		return;
	}
	size_t len = strlen(buy_host);
	size_t pfx_len = (len > 21u) ? (len - 21u) : 0u;
	if (pfx_len == 0u || pfx_len >= cap || pfx_len > 12u) {
		if (cap >= 5u) {
			memcpy(out, "none", 5u);
		}
		return;
	}
	for (size_t i = 0u; i < pfx_len; i++) {
		out[i] = (char)rw_dd_ascii_tolower((unsigned char)buy_host[i]);
	}
	out[pfx_len] = '\0';
}

static inline bool
rw_dd_cookie_domain_matches_host(const char *cookie_domain, const char *target_host)
{
	if (cookie_domain == NULL || target_host == NULL) {
		return false;
	}
	if (*cookie_domain == '.') {
		cookie_domain++;
	}
	if (!rw_dd_header_value_safe(cookie_domain, 255u) ||
	    !rw_dd_cookie_host_allowed(target_host)) {
		return false;
	}
	size_t dlen = strlen(cookie_domain);
	size_t hlen = strlen(target_host);
	/* Restrict cookie domains to apple.com / *.apple.com */
	bool is_apple = rw_dd_str_eq_ci(cookie_domain, "apple.com") ||
	    (dlen > 10u && rw_dd_has_suffix_ci(cookie_domain, dlen, ".apple.com"));
	if (!is_apple || hlen < dlen) {
		return false;
	}
	if (hlen == dlen) {
		return rw_dd_str_eq_ci(target_host, cookie_domain);
	}
	return target_host[hlen - dlen - 1u] == '.' &&
	    rw_dd_has_suffix_ci(target_host, hlen, cookie_domain);
}

static inline bool
rw_dd_redirect_url_allowed(const char *url, char *host_out, size_t host_cap)
{
	if (host_out != NULL && host_cap > 0u) {
		host_out[0] = '\0';
	}
	if (url == NULL || strncmp(url, "https://", 8u) != 0) {
		return false;
	}
	size_t len = strlen(url);
	if (len <= 12u || len > 2048u) {
		return false;
	}
	for (size_t i = 0u; i < len; i++) {
		unsigned char c = (unsigned char)url[i];
		if (c <= 0x20u || c == 0x7fu || c == '\\' || c == '#') {
			return false;
		}
	}
	const char *h0 = url + 8u;
	const char *h1 = h0;
	while (*h1 != '\0' && *h1 != '/' && *h1 != '?') {
		unsigned char c = (unsigned char)*h1;
		if (c == '@' || c == ':' || c == '%') {
			return false;
		}
		h1++;
	}
	size_t hlen = (size_t)(h1 - h0);
	if (hlen == 0u || hlen >= 256u || *h1 != '/') {
		return false;
	}
	char host[256];
	for (size_t i = 0u; i < hlen; i++) {
		host[i] = (char)rw_dd_ascii_tolower((unsigned char)h0[i]);
	}
	host[hlen] = '\0';

	const char *p0 = h1;
	const char *p1 = p0;
	while (*p1 != '\0' && *p1 != '?') {
		if (*p1 == '%') {
			return false;
		}
		p1++;
	}
	size_t plen = (size_t)(p1 - p0);
	if (plen == 0u || plen >= 256u) {
		return false;
	}
	char path[256];
	memcpy(path, p0, plen);
	path[plen] = '\0';

	bool ok = false;
	if (strcmp(host, "downloaddispatch.itunes.apple.com") == 0) {
		ok = strcmp(path, "/WebObjects/DownloadDispatch.woa/wa/ent/download") == 0 ||
		    strcmp(path, "/ent/download") == 0 ||
		    strcmp(path, "/r/redownload") == 0 ||
		    strcmp(path, "/up/updateProduct") == 0;
	} else if (rw_dd_is_buy_host(host)) {
		ok = strcmp(path, "/WebObjects/MZFinance.woa/wa/volumeStoreDownloadProduct") == 0 ||
		    strcmp(path, "/WebObjects/MZFinance.woa/wa/redownloadProduct") == 0 ||
		    strcmp(path, "/WebObjects/MZFinance.woa/wa/buyProduct") == 0 ||
		    strcmp(path, "/WebObjects/MZBuy.woa/wa/buyProduct") == 0;
	}
	if (ok && host_out != NULL && host_cap > hlen) {
		memcpy(host_out, host, hlen + 1u);
	}
	return ok;
}

static inline bool
rw_dd_is_mzat_cookie_name(const char *name)
{
	if (name == NULL) {
		return false;
	}
	size_t len = strlen(name);
	size_t dpos = 0u;
	if (len >= 8u &&
	    rw_dd_ascii_tolower((unsigned char)name[0]) == 'm' &&
	    rw_dd_ascii_tolower((unsigned char)name[1]) == 'z' &&
	    name[2] == '_' &&
	    rw_dd_ascii_tolower((unsigned char)name[3]) == 'a' &&
	    rw_dd_ascii_tolower((unsigned char)name[4]) == 't') {
		if (name[5] == '0' && name[6] == '-') {
			dpos = 7u;
		} else if (len >= 11u && name[5] == '_' &&
		    rw_dd_ascii_tolower((unsigned char)name[6]) == 's' &&
		    rw_dd_ascii_tolower((unsigned char)name[7]) == 's' &&
		    rw_dd_ascii_tolower((unsigned char)name[8]) == 'l' &&
		    name[9] == '-') {
			dpos = 10u;
		}
	}
	if (dpos == 0u || dpos >= len) {
		return false;
	}
	for (size_t i = dpos; i < len; i++) {
		if (name[i] < '0' || name[i] > '9') {
			return false;
		}
	}
	return true;
}

static inline bool
rw_dd_is_safe_diag_key(const char *key)
{
	static const char *const k_safe[] = {
		"failureType", "customerMessage", "status", "jingleDocType",
		"songList", "downloads", "dialog", "action", "metrics",
		"errorNumber", "cancel-purchase-batch", "pings",
		"is-purchased-redownload", "dsPersonId", "keybag",
		"m-allowed", "subscriptions", "page-data",
	};
	if (key == NULL || key[0] == '\0') {
		return false;
	}
	for (size_t i = 0u; i < sizeof(k_safe) / sizeof(k_safe[0]); i++) {
		if (strcmp(key, k_safe[i]) == 0) {
			return true;
		}
	}
	return false;
}

static inline void
rw_dd_sanitize_customer_msg(const char *raw, char *out, size_t cap)
{
	if (out == NULL || cap == 0u) {
		return;
	}
	out[0] = '\0';
	if (raw == NULL || raw[0] == '\0') {
		if (cap >= 5u) {
			memcpy(out, "none", 5u);
		}
		return;
	}
	size_t max_out = cap - 1u;
	if (max_out > 64u) {
		max_out = 64u;
	}
	size_t opos = 0u;
	bool saw_non_ascii = false;
	const char *p = raw;
	while (*p != '\0' && opos < max_out) {
		while (*p != '\0' && ((unsigned char)*p <= 0x20u || (unsigned char)*p >= 0x7fu)) {
			if ((unsigned char)*p >= 0x80u) {
				saw_non_ascii = true;
			}
			p++;
		}
		if (*p == '\0') {
			break;
		}
		const char *t0 = p;
		size_t digits = 0u;
		size_t letters = 0u;
		size_t tok_chars = 0u;
		bool redact = false;
		while (*p != '\0' && (unsigned char)*p > 0x20u && (unsigned char)*p < 0x7fu) {
			unsigned char c = (unsigned char)*p;
			if (c == '@' || c == '=' || c == ';' || c == '"' || c == '\'' || c == '\\') {
				redact = true;
			}
			if (c >= '0' && c <= '9') {
				digits++;
			} else if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) {
				letters++;
			}
			tok_chars++;
			p++;
		}
		size_t tlen = (size_t)(p - t0);
		if (tlen >= 3u) {
			for (size_t j = 0u; j + 2u < tlen; j++) {
				if (t0[j] == ':' && t0[j + 1u] == '/' && t0[j + 2u] == '/') {
					redact = true;
					break;
				}
			}
		}
		if (digits >= 8u || (tok_chars >= 20u && ((digits > 0u && letters > 0u) || tok_chars >= 24u))) {
			redact = true;
		}
		if (opos > 0u) {
			if (opos + 1u >= max_out) {
				break;
			}
			out[opos++] = ' ';
		}
		if (redact) {
			if (opos + 3u > max_out) {
				break;
			}
			out[opos++] = '<';
			out[opos++] = 'R';
			out[opos++] = '>';
		} else {
			for (size_t j = 0u; j < tlen && opos < max_out; j++) {
				unsigned char c = (unsigned char)t0[j];
				out[opos++] = (c >= 0x20u && c < 0x7fu) ? (char)c : '?';
			}
		}
	}
	if (opos == 0u) {
		if (saw_non_ascii && cap >= 10u) {
			memcpy(out, "non_ascii", 10u);
		} else if (cap >= 5u) {
			memcpy(out, "none", 5u);
		}
		return;
	}
	out[opos] = '\0';
}

/*
 * v58-wave11: Session-bound GUID (12-hex MAC or 40-hex iOS deviceGUID) parser,
 * winning buyProduct auth-header & structural body-key allowlists (zero PII).
 */
static inline bool
rw_dd_parse_hw_tail4_hex(const char *raw, uint8_t tail4_out[4], char clean_out[41], size_t *hex_len_out)
{
	static const char k_hex[] = "0123456789ABCDEF";
	uint8_t nibbles[40];
	size_t n = 0u;

	if (clean_out != NULL) {
		clean_out[0] = '\0';
	}
	if (hex_len_out != NULL) {
		*hex_len_out = 0u;
	}
	if (raw == NULL) {
		return false;
	}
	for (size_t i = 0u; raw[i] != '\0'; i++) {
		unsigned char c = (unsigned char)raw[i];
		if (i >= 64u) {
			return false;
		}
		if (c == ':' || c == '-') {
			continue;
		}
		int v = rw_dd_hex_nibble(c);
		if (v < 0 || n >= 40u) {
			return false;
		}
		nibbles[n++] = (uint8_t)v;
	}
	if (n != 12u && n != 24u && n != 32u && n != 40u) {
		return false;
	}
	size_t nbytes = n / 2u;
	for (size_t i = 0u; i < nbytes; i++) {
		uint8_t b = (uint8_t)((nibbles[i * 2u] << 4) | nibbles[i * 2u + 1u]);
		if (clean_out != NULL) {
			clean_out[i * 2u] = k_hex[b >> 4];
			clean_out[i * 2u + 1u] = k_hex[b & 0x0fu];
		}
		if (tail4_out != NULL && i >= (nbytes - 4u)) {
			tail4_out[i - (nbytes - 4u)] = b;
		}
	}
	if (clean_out != NULL) {
		clean_out[n] = '\0';
	}
	if (hex_len_out != NULL) {
		*hex_len_out = n;
	}
	return true;
}

static inline void
rw_dd_build_serial_bytes_tail4(const uint8_t tail4[4], uint8_t out9[9])
{
	static const uint8_t k_prefix[5] = { 0x54u, 0xc8u, 0xb0u, 0xa9u, 0x88u };
	if (tail4 == NULL || out9 == NULL) {
		return;
	}
	memcpy(out9, k_prefix, 5u);
	memcpy(out9 + 5u, tail4, 4u);
}

static inline bool
rw_dd_is_buy_product_path(const char *path)
{
	if (path == NULL) {
		return false;
	}
	return strcmp(path, "/WebObjects/MZBuy.woa/wa/buyProduct") == 0 ||
	    strcmp(path, "/WebObjects/MZFinance.woa/wa/buyProduct") == 0;
}

static inline __attribute__((unused)) bool
rw_dd_is_download_capture_path(const char *path)
{
	if (path == NULL || path[0] == '\0') {
		return false;
	}
	if (rw_dd_is_buy_product_path(path)) {
		return true;
	}
	return strcmp(path, "/WebObjects/MZFinance.woa/wa/redownloadProduct") == 0 ||
	    strcmp(path, "/WebObjects/MZBuy.woa/wa/redownloadProduct") == 0 ||
	    strcmp(path, "/WebObjects/MZFinance.woa/wa/volumeStoreDownloadProduct") == 0 ||
	    strcmp(path, "/WebObjects/MZBuy.woa/wa/volumeStoreDownloadProduct") == 0 ||
	    strcmp(path, "/WebObjects/DownloadDispatch.woa/wa/ent/download") == 0 ||
	    strcmp(path, "/contentRestore") == 0 ||
	    strcmp(path, "/r/redownload") == 0 ||
	    strcmp(path, "/up/updateProduct") == 0 ||
	    strstr(path, "contentRestore") != NULL ||
	    strstr(path, "redownload") != NULL ||
	    strstr(path, "downloadProduct") != NULL ||
	    strstr(path, "buyProduct") != NULL ||
	    strstr(path, "updateProduct") != NULL;
}

static inline bool
rw_dd_is_cloneable_auth_header(const char *name)
{
	static const char *const k_allowed[] = {
		"X-Token",
		"X-Dsid",
		"iCloud-DSID",
		"X-Apple-ADSID",
		"X-Apple-GS-Token",
		"X-Apple-GS-Token-Identifier",
		"X-Apple-Store-Front",
		"X-Apple-Tz",
		"X-Apple-Client-Versions",
		"X-Apple-Client-Application",
		"X-Apple-I-MD",
		"X-Apple-I-MD-M",
		"X-Apple-I-MD-RINFO",
		"X-Apple-I-MD-LU",
		"X-Apple-I-SRL-NO",
		"X-MMe-Client-Info",
		"X-Mme-Device-Id",
		"Accept-Language",
		"X-Apple-Requesting-Process",
		"X-Apple-Issuing-Process",
	};
	if (name == NULL || name[0] == '\0') {
		return false;
	}
	for (size_t i = 0u; i < sizeof(k_allowed) / sizeof(k_allowed[0]); i++) {
		if (rw_dd_str_eq_ci(name, k_allowed[i])) {
			return true;
		}
	}
	return false;
}

static inline bool
rw_dd_is_safe_req_body_key(const char *key)
{
	static const char *const k_safe[] = {
		"salableAdamId", "pricingParameters", "productType", "needDiv",
		"guid", "kbsync", "sbsync", "serialNumber",
		"buyWithoutAuthorization", "hasDoneAgeCheck", "hasAskedToFulfillPreorder",
		"appExtVrsId", "externalVersionId", "creditDisplay", "price",
		"origPage", "origPageLocation", "mtEventTime", "isRedownload",
		"ageCheck", "deviceId", "machineName", "vid",
		"hasAppThinning", "clientCorrelationKey", "pg", "quantity",
		"bid", "bvrs", "appName", "offerName",
		"hasConfirmedDownload", "requestType", "isFree", "isUpdate", "isInApp",
	};
	if (key == NULL || key[0] == '\0') {
		return false;
	}
	for (size_t i = 0u; i < sizeof(k_safe) / sizeof(k_safe[0]); i++) {
		if (strcmp(key, k_safe[i]) == 0) {
			return true;
		}
	}
	return false;
}

/*
 * v58-wave12: 23G90 appstored thinning-header strip (X-Apple-TA-Device / X-Apple-TA-OS-Version),
 * full buyProduct header cloning filter, zero-PII key-name sanitizer, Mescal sign strategy,
 * and self-contained RFC 3174 SHA-1 (zero deprecated CommonCrypto warnings, zero PrivateFrameworks).
 */
typedef enum {
	RW_DD_SIGN_NONE = 0,
	RW_DD_SIGN_AMS_BAG = 1,
	RW_DD_SIGN_SHA1_20 = 2,
} rw_dd_sign_mode_t;

static inline bool
rw_dd_has_prefix_ci(const char *s, const char *pfx)
{
	if (s == NULL || pfx == NULL) {
		return false;
	}
	while (*pfx != '\0') {
		if (*s == '\0' ||
		    rw_dd_ascii_tolower((unsigned char)*s) != rw_dd_ascii_tolower((unsigned char)*pfx)) {
			return false;
		}
		s++;
		pfx++;
	}
	return true;
}

static inline bool
rw_dd_is_thinning_header(const char *name)
{
	if (name == NULL || name[0] == '\0') {
		return false;
	}
	return rw_dd_str_eq_ci(name, "X-Apple-TA-Device") ||
	    rw_dd_str_eq_ci(name, "X-Apple-TA-OS-Version") ||
	    rw_dd_has_prefix_ci(name, "X-Apple-TA-") ||
	    rw_dd_has_prefix_ci(name, "X-Apple-Thinning") ||
	    rw_dd_has_prefix_ci(name, "X-Apple-Asset-Thinning");
}

static inline bool
rw_dd_is_thinning_param_key(const char *key)
{
	if (key == NULL || key[0] == '\0') {
		return false;
	}
	return rw_dd_str_eq_ci(key, "variant-id") ||
	    rw_dd_str_eq_ci(key, "variantId") ||
	    rw_dd_str_eq_ci(key, "variant_id") ||
	    rw_dd_str_eq_ci(key, "thinning-variant") ||
	    rw_dd_str_eq_ci(key, "thinningVariant") ||
	    rw_dd_str_eq_ci(key, "device-variant") ||
	    rw_dd_str_eq_ci(key, "deviceVariant") ||
	    rw_dd_str_eq_ci(key, "hasAppThinning") ||
	    rw_dd_str_eq_ci(key, "appThinning");
}

static inline const char *
rw_dd_choose_effective_guid(const char *kbsync_guid, const char *win_guid_raw,
    bool prefer_matched_kbsync)
{
	bool has_kb = (kbsync_guid != NULL && kbsync_guid[0] != '\0');
	bool has_win = (win_guid_raw != NULL && win_guid_raw[0] != '\0');
	if (prefer_matched_kbsync) {
		return has_kb ? kbsync_guid : (has_win ? win_guid_raw : "");
	}
	return has_win ? win_guid_raw : (has_kb ? kbsync_guid : "");
}

static inline bool
rw_dd_sanitize_key_name(const char *name, char *out, size_t cap)
{
	if (out != NULL && cap > 0u) {
		out[0] = '\0';
	}
	if (name == NULL || name[0] == '\0' || out == NULL || cap < 2u) {
		return false;
	}
	size_t len = 0u;
	while (name[len] != '\0') {
		unsigned char c = (unsigned char)name[len];
		bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
		    (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
		if (!ok || len >= 48u || len + 1u >= cap) {
			out[0] = '\0';
			return false;
		}
		out[len] = (char)c;
		len++;
	}
	out[len] = '\0';
	return len > 0u;
}

static inline bool
rw_dd_is_cloneable_buy_header(const char *name)
{
	static const char *const k_deny[] = {
		"Host", "Content-Length", "Content-Type", "Connection",
		"Keep-Alive", "Transfer-Encoding", "Proxy-Connection",
		"TE", "Trailer", "Upgrade", "Accept-Encoding",
		"Cookie", "User-Agent", "X-Apple-ActionSignature",
		"X-Apple-AMD", "X-Apple-AMD-M", "X-Apple-AMD-RINFO",
		"X-Apple-MD", "X-Apple-MD-M",
		"X-Apple-I-MD", "X-Apple-I-MD-M", "X-Apple-I-MD-RINFO", "X-Apple-I-MD-LU",
	};
	char clean[64];
	if (!rw_dd_sanitize_key_name(name, clean, sizeof(clean))) {
		return false;
	}
	if (rw_dd_is_thinning_header(clean)) {
		return false;
	}
	for (size_t i = 0u; i < sizeof(k_deny) / sizeof(k_deny[0]); i++) {
		if (rw_dd_str_eq_ci(clean, k_deny[i])) {
			return false;
		}
	}
	return true;
}

static inline rw_dd_sign_mode_t
rw_dd_select_sign_mode(bool has_bag, int attempt)
{
	if (attempt <= 0) {
		return has_bag ? RW_DD_SIGN_AMS_BAG : RW_DD_SIGN_SHA1_20;
	}
	if (attempt == 1) {
		return has_bag ? RW_DD_SIGN_SHA1_20 : RW_DD_SIGN_NONE;
	}
	return RW_DD_SIGN_NONE;
}

/*
 * v58-w58l: Cold-restart & /contentRestore Stage 6 recovery invariants:
 * - Always enter Stage 6 when any live iOS identity/bag/cookie/body context exists
 *   (covers cold-restarted appstored resuming an interrupted AppInstallDownloadTask).
 * - Real iOS MZBuy.woa/wa/buyProduct requires Base64 <string> kbsync (kb_t=str) and
 *   omits Mac Configurator 9-byte serialNumber (sending <data> kbsync + Mac serial
 *   triggered Error 1004 on /contentRestore).
 * - Apple also places dpInfo inside songList[0].sinfs[i].dpInfo (23G90 0x10035b460).
 * - Never let downloaddispatch.itunes.apple.com overwrite a captured *-buy raw Cookie.
 */
static inline bool
rw_dd_should_run_stage6(bool has_win_body, bool has_ios_ua, bool has_cookie, bool has_bag)
{
	return has_win_body || has_ios_ua || has_cookie || has_bag;
}

static inline bool
rw_dd_ios_buy_kbsync_as_data(bool is_ios_mzbuy)
{
	return !is_ios_mzbuy;
}

static inline bool
rw_dd_ios_buy_include_mac_serial(bool is_ios_mzbuy)
{
	return !is_ios_mzbuy;
}

static inline size_t
rw_dd_combined_dp_len(size_t top_dp_len, size_t sinf_dp_len)
{
	return (top_dp_len > 0u) ? top_dp_len : sinf_dp_len;
}

static inline bool
rw_dd_should_overwrite_buy_cookie(bool is_buy_host, bool has_existing_buy_cookie)
{
	return is_buy_host || !has_existing_buy_cookie;
}

static inline uint32_t
rw_dd_rotl32(uint32_t x, unsigned n)
{
	return (x << n) | (x >> (32u - n));
}

static inline void
rw_dd_sha1_block(uint32_t state[5], const uint8_t blk[64])
{
	uint32_t w[80];
	for (unsigned i = 0u; i < 16u; i++) {
		w[i] = ((uint32_t)blk[i * 4u] << 24) |
		    ((uint32_t)blk[i * 4u + 1u] << 16) |
		    ((uint32_t)blk[i * 4u + 2u] << 8) |
		    (uint32_t)blk[i * 4u + 3u];
	}
	for (unsigned i = 16u; i < 80u; i++) {
		w[i] = rw_dd_rotl32(w[i - 3u] ^ w[i - 8u] ^ w[i - 14u] ^ w[i - 16u], 1u);
	}
	uint32_t a = state[0], b = state[1], c = state[2], d = state[3], e = state[4];
	for (unsigned i = 0u; i < 80u; i++) {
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
		uint32_t tmp = rw_dd_rotl32(a, 5u) + f + e + k + w[i];
		e = d;
		d = c;
		c = rw_dd_rotl32(b, 30u);
		b = a;
		a = tmp;
	}
	state[0] += a;
	state[1] += b;
	state[2] += c;
	state[3] += d;
	state[4] += e;
}

static inline void
rw_dd_sha1(const uint8_t *data, size_t len, uint8_t out20[20])
{
	uint32_t state[5] = {
		0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u
	};
	if (out20 == NULL) {
		return;
	}
	if (data == NULL) {
		len = 0u;
	}
	size_t off = 0u;
	while (len - off >= 64u) {
		rw_dd_sha1_block(state, data + off);
		off += 64u;
	}
	uint8_t tail[128];
	memset(tail, 0, sizeof(tail));
	size_t rem = len - off;
	if (rem > 0u) {
		memcpy(tail, data + off, rem);
	}
	tail[rem] = 0x80u;
	size_t padded = (rem < 56u) ? 64u : 128u;
	uint64_t bitlen = (uint64_t)len * 8ULL;
	for (unsigned i = 0u; i < 8u; i++) {
		tail[padded - 1u - i] = (uint8_t)((bitlen >> (i * 8u)) & 0xffu);
	}
	rw_dd_sha1_block(state, tail);
	if (padded == 128u) {
		rw_dd_sha1_block(state, tail + 64u);
	}
	for (unsigned i = 0u; i < 5u; i++) {
		out20[i * 4u] = (uint8_t)((state[i] >> 24) & 0xffu);
		out20[i * 4u + 1u] = (uint8_t)((state[i] >> 16) & 0xffu);
		out20[i * 4u + 2u] = (uint8_t)((state[i] >> 8) & 0xffu);
		out20[i * 4u + 3u] = (uint8_t)(state[i] & 0xffu);
	}
}

/*
 * v58-wave16: Monotonic exponential backoff / circuit breaker (shared for loopback
 * sapd/anisetted recovery and native fairplayd negative-cache storm suppression) +
 * main-thread synchronous timeout cap.
 */
typedef struct {
	uint32_t fail_streak;
	int64_t  until_ms;
} rw_backoff_state_t;

static inline __attribute__((unused)) bool
rw_backoff_is_open(const rw_backoff_state_t *b, int64_t now_ms)
{
	if (b == NULL || b->fail_streak == 0u || b->until_ms <= 0LL) {
		return false;
	}
	return now_ms < b->until_ms;
}

static inline __attribute__((unused)) int64_t
rw_backoff_record_failure(rw_backoff_state_t *b, int64_t now_ms, int64_t base_ms, int64_t max_ms)
{
	if (b == NULL || base_ms <= 0LL || max_ms < base_ms) {
		return 0LL;
	}
	if (b->fail_streak < 16u) {
		b->fail_streak++;
	}
	int64_t delay = base_ms;
	for (uint32_t i = 1u; i < b->fail_streak; i++) {
		if (delay >= max_ms / 2LL) {
			delay = max_ms;
			break;
		}
		delay *= 2LL;
	}
	if (delay > max_ms) {
		delay = max_ms;
	}
	b->until_ms = (now_ms <= INT64_MAX - delay) ? (now_ms + delay) : INT64_MAX;
	return delay;
}

static inline __attribute__((unused)) void
rw_backoff_record_success(rw_backoff_state_t *b)
{
	if (b == NULL) {
		return;
	}
	b->fail_streak = 0u;
	b->until_ms = 0LL;
}

static inline __attribute__((unused)) int64_t
rw_sync_effective_timeout_sec(int64_t requested_sec, bool is_main_thread)
{
	if (requested_sec <= 0LL) {
		return 0LL;
	}
	if (requested_sec > 60LL) {
		requested_sec = 60LL;
	}
	if (is_main_thread && requested_sec > 3LL) {
		return 3LL;
	}
	return requested_sec;
}

/*
 * v58-wave17: Startup console log coalescer, dyld add_image replay/filetype gate,
 * and routine-vs-error console verbosity decision helpers (zero heap, pure C).
 */
#define RW_STORE_MH_BUNDLE          8u
#define RW_STORE_IMG_ACT_NONE       0u
#define RW_STORE_IMG_ACT_PROBE_VFX  1u
#define RW_STORE_IMG_ACT_REHOOK     2u

typedef enum {
	RW_GRP_PAT = 0,
	RW_GRP_MESCAL,
	RW_GRP_SSV,
	RW_GRP_FP,
	RW_GRP_ACD,
	RW_GRP_ACD_AMS,
	RW_GRP_RP,
	RW_GRP_AMS,
	RW_GRP_ASD,
	RW_GRP_KC,
	RW_GRP_AK_APS,
	RW_GRP_AA,
	RW_GRP_AK_NAT,
	RW_GRP_AK_SVC,
	RW_GRP_AK_APC,
	RW_GRP_AK_REQ,
	RW_GRP_AMS_ANI,
	RW_GRP_AMS_KB,
	RW_GRP_IPA,
	RW_GRP_PASSD,
	RW_GRP_MAD,
	RW_GRP_VFX,
	RW_GRP_COUNT
} rw_store_hook_group_t;

typedef struct {
	uint16_t counts[RW_GRP_COUNT];
	uint32_t total_hooks;
} rw_store_boot_summary_t;

static inline __attribute__((unused)) bool
rw_store_verbose_enabled(const char *env_val)
{
	if (env_val == NULL || env_val[0] == '\0') {
		return false;
	}
	return strcmp(env_val, "1") == 0 ||
	       strcmp(env_val, "true") == 0 || strcmp(env_val, "TRUE") == 0 ||
	       strcmp(env_val, "yes") == 0 || strcmp(env_val, "YES") == 0 ||
	       strcmp(env_val, "on") == 0 || strcmp(env_val, "ON") == 0;
}

static inline __attribute__((unused)) bool
rw_store_should_emit_routine_console(bool verbose, bool is_error)
{
	return is_error || verbose;
}

static inline __attribute__((unused)) uint32_t
rw_store_add_image_decide(bool in_register, bool is_passd, bool is_preferences,
    bool metal_vfx_hooked, uint32_t filetype, bool has_dylib_id, const char *base_name)
{
	if (in_register) {
		return RW_STORE_IMG_ACT_NONE;
	}
	uint32_t act = RW_STORE_IMG_ACT_NONE;
	if (!is_passd && !is_preferences && !metal_vfx_hooked && filetype == RW_STORE_MH_BUNDLE) {
		act |= RW_STORE_IMG_ACT_PROBE_VFX;
	}
	if (has_dylib_id && base_name != NULL &&
	    rw_image_base_wants_rehook(is_passd, is_preferences, base_name)) {
		act |= RW_STORE_IMG_ACT_REHOOK;
	}
	return act;
}

static inline __attribute__((unused)) void
rw_store_boot_summary_init(rw_store_boot_summary_t *s)
{
	if (s != NULL) {
		memset(s, 0, sizeof(*s));
	}
}

static inline __attribute__((unused)) void
rw_store_boot_summary_record(rw_store_boot_summary_t *s, rw_store_hook_group_t grp, int cnt)
{
	if (s == NULL || cnt <= 0 || (unsigned)grp >= (unsigned)RW_GRP_COUNT) {
		return;
	}
	uint32_t add = (uint32_t)cnt;
	uint32_t cur = (uint32_t)s->counts[grp];
	if (cur + add > 65535u) {
		add = 65535u - cur;
	}
	s->counts[grp] = (uint16_t)(cur + add);
	if (s->total_hooks <= UINT32_MAX - add) {
		s->total_hooks += add;
	} else {
		s->total_hooks = UINT32_MAX;
	}
}

static inline __attribute__((unused)) size_t
rw_store_boot_summary_format(const rw_store_boot_summary_t *s, char *out, size_t cap)
{
	static const char *const k_names[RW_GRP_COUNT] = {
		"pat", "mescal", "ssv", "fp", "acd", "acd_ams", "rp", "ams", "asd", "kc",
		"ak_aps", "aa", "ak_nat", "ak_svc", "ak_apc", "ak_req", "ams_ani", "ams_kb",
		"ipa", "passd", "mad", "vfx"
	};
	if (out == NULL || cap == 0u) {
		return 0u;
	}
	out[0] = '\0';
	if (s == NULL || s->total_hooks == 0u) {
		if (cap >= 5u) {
			memcpy(out, "none", 5u);
			return 4u;
		}
		return 0u;
	}
	size_t pos = 0u;
	for (unsigned i = 0u; i < (unsigned)RW_GRP_COUNT; i++) {
		uint16_t c = s->counts[i];
		if (c == 0u) {
			continue;
		}
		const char *nm = k_names[i];
		size_t nlen = strlen(nm);
		char num[8];
		size_t dlen = 0u;
		uint16_t v = c;
		do {
			num[dlen++] = (char)('0' + (v % 10u));
			v = (uint16_t)(v / 10u);
		} while (v != 0u && dlen < sizeof(num));
		size_t need = (pos > 0u ? 1u : 0u) + nlen + 1u + dlen;
		if (pos + need >= cap) {
			break;
		}
		if (pos > 0u) {
			out[pos++] = ',';
		}
		memcpy(out + pos, nm, nlen);
		pos += nlen;
		out[pos++] = ':';
		while (dlen > 0u) {
			out[pos++] = num[--dlen];
		}
	}
	out[pos] = '\0';
	return pos;
}

/*
 * v58-wave20: Mach-O header bounds, quiet background boot banners, on-demand
 * storefront/VFX scoping, and skip-late-registration when daemon hooks are complete.
 */
#define RW_STORE_MH_MAGIC_64         0xfeedfacfu
#define RW_STORE_MAX_NCMDS           4096u
#define RW_STORE_MAX_SIZEOFCMDS      (4u * 1024u * 1024u)
#define RW_STORE_MIN_DYLIB_NAME_OFF  24u

static inline __attribute__((unused)) bool
rw_store_macho_header_valid(uint32_t magic, uint32_t ncmds, uint32_t sizeofcmds)
{
	if (magic != RW_STORE_MH_MAGIC_64) {
		return false;
	}
	if (ncmds == 0u || ncmds > RW_STORE_MAX_NCMDS) {
		return false;
	}
	if (sizeofcmds < 8u || sizeofcmds > RW_STORE_MAX_SIZEOFCMDS) {
		return false;
	}
	return true;
}

static inline __attribute__((unused)) bool
rw_store_dylib_name_offset_valid(uint32_t name_off, uint32_t cmdsize)
{
	return name_off >= RW_STORE_MIN_DYLIB_NAME_OFF && name_off < cmdsize;
}

static inline __attribute__((unused)) bool
rw_store_should_log_boot_banner(bool is_appstored, bool is_appstore, bool verbose)
{
	return is_appstored || is_appstore || verbose;
}

static inline __attribute__((unused)) bool
rw_store_should_log_fp_backoff(bool is_appstored, bool verbose)
{
	return is_appstored || verbose;
}

static inline __attribute__((unused)) bool
rw_store_proc_needs_storefront(bool is_store_proc)
{
	return is_store_proc;
}

static inline __attribute__((unused)) bool
rw_store_proc_wants_vfx(const char *proc)
{
	if (proc == NULL || proc[0] == '\0') {
		return false;
	}
	return strcmp(proc, "Weather") == 0 ||
	       strcmp(proc, "WeatherWidget") == 0 ||
	       strcmp(proc, "weatherd") == 0 ||
	       strcmp(proc, "AppStore") == 0 ||
	       strcmp(proc, "WeatherPoster") == 0 ||
	       strcmp(proc, "SpringBoard") == 0;
}

static inline __attribute__((unused)) bool
rw_store_should_register_late_hooks(
    bool is_passd,
    bool is_preferences,
    bool is_akd,
    bool passd_all_done,
    bool pref_all_done,
    bool akd_all_done)
{
	if (is_passd && passd_all_done) {
		return false;
	}
	if (is_preferences && pref_all_done) {
		return false;
	}
	if (is_akd && akd_all_done) {
		return false;
	}
	return true;
}

static inline __attribute__((unused)) uint32_t
rw_store_add_image_decide_v20(
    bool in_register,
    bool is_passd,
    bool is_preferences,
    bool wants_vfx,
    bool metal_vfx_hooked,
    bool hooks_complete,
    uint32_t filetype,
    bool has_dylib_id,
    const char *base_name)
{
	if (in_register) {
		return RW_STORE_IMG_ACT_NONE;
	}
	uint32_t act = RW_STORE_IMG_ACT_NONE;
	if (wants_vfx && !is_passd && !is_preferences && !metal_vfx_hooked &&
	    filetype == RW_STORE_MH_BUNDLE) {
		act |= RW_STORE_IMG_ACT_PROBE_VFX;
	}
	if (!hooks_complete && has_dylib_id && base_name != NULL &&
	    rw_image_base_wants_rehook(is_passd, is_preferences, base_name)) {
		act |= RW_STORE_IMG_ACT_REHOOK;
	}
	return act;
}

/*
 * v58-wave21: Zero-IPC fairplayd daemon presence gate, narrow FairPlay XPC lookup
 * suppression (com.apple.fairplayd.{xpc,versioned,} only; never touches active
 * com.apple.fairplaydeviceidentityd), passd/itunescloudd FairPlay negative-cache
 * scoping, and AMSKeybag dsid==0 short-circuit when fairplayd is absent.
 */
static inline __attribute__((unused)) bool
rw_store_force_fp_probe_enabled(const char *env_val)
{
	return rw_store_verbose_enabled(env_val);
}

static inline __attribute__((unused)) bool
rw_fp_should_probe_native(bool daemon_files_present, bool force_probe, bool cb_open)
{
	if (!daemon_files_present && !force_probe) {
		return false;
	}
	return !cb_open;
}

static inline __attribute__((unused)) bool
rw_store_is_blocked_fairplay_xpc(bool fp_unavailable, const char *service_name)
{
	if (!fp_unavailable || service_name == NULL || service_name[0] == '\0') {
		return false;
	}
	return strcmp(service_name, "com.apple.fairplayd.xpc") == 0 ||
	       strcmp(service_name, "com.apple.fairplayd.versioned") == 0 ||
	       strcmp(service_name, "com.apple.fairplayd") == 0;
}

static inline __attribute__((unused)) bool
rw_store_proc_wants_fp_guard(bool is_store_proc, bool is_passd, bool is_itunescloudd)
{
	return is_store_proc || is_passd || is_itunescloudd;
}

static inline __attribute__((unused)) bool
rw_store_kb_should_call_orig(bool fp_can_probe)
{
	return fp_can_probe;
}

static inline __attribute__((unused)) bool
rw_store_image_wants_rehook_w21(
    bool is_passd,
    bool is_preferences,
    bool is_itunescloudd,
    const char *base)
{
	if (base == NULL || base[0] == '\0') {
		return false;
	}
	if (is_itunescloudd) {
		return strcmp(base, "AppleMediaServices") == 0 ||
		       strcmp(base, "StoreServices") == 0 ||
		       strcmp(base, "iTunesStore") == 0;
	}
	if (is_passd) {
		if (strcmp(base, "AppleMediaServices") == 0 ||
		    strcmp(base, "StoreServices") == 0 ||
		    strcmp(base, "PassKitCore") == 0) {
			return true;
		}
	}
	return rw_image_base_wants_rehook(is_passd, is_preferences, base);
}

static inline __attribute__((unused)) bool
rw_store_should_register_late_hooks_w21(
    bool is_passd,
    bool is_preferences,
    bool is_akd,
    bool is_itunescloudd,
    bool passd_all_done,
    bool pref_all_done,
    bool akd_all_done,
    bool itunescloudd_all_done)
{
	if (is_itunescloudd && itunescloudd_all_done) {
		return false;
	}
	return rw_store_should_register_late_hooks(
	    is_passd, is_preferences, is_akd,
	    passd_all_done, pref_all_done, akd_all_done);
}

/*
 * v58-wave22: LaunchDaemon-plist-only presence gate (stock APFS still retains
 * /usr/sbin/fairplayd* binaries even when LaunchDaemon plists are absent) +
 * C-level libxpc FairPlay IPC interception (bootstrap_look_up / bootstrap_look_up2 /
 * xpc_connection_create_mach_service) + expanded fp_guard_only process roster.
 */
#define RW_FP_BOOTSTRAP_UNKNOWN_SERVICE 1102

static inline __attribute__((unused)) bool
rw_proc_is_fp_guard_only(const char *proc)
{
	static const char *const k_procs[] = {
		"itunescloudd",
		"amsondevicestoraged",
		"adprivacyd",
		"promotedcontentd",
		"absd",
	};
	if (proc == NULL || proc[0] == '\0') {
		return false;
	}
	for (size_t i = 0u; i < sizeof(k_procs) / sizeof(k_procs[0]); i++) {
		if (strcmp(proc, k_procs[i]) == 0) {
			return true;
		}
	}
	return false;
}

static inline __attribute__((unused)) bool
rw_store_proc_wants_fp_guard_w22(bool is_store_proc, bool is_passd, bool is_fp_guard_only)
{
	return rw_store_proc_wants_fp_guard(is_store_proc, is_passd, is_fp_guard_only);
}

static inline __attribute__((unused)) bool
rw_store_should_install_fp_ipc_hooks(
    bool is_store_proc,
    bool is_passd,
    bool is_fp_guard_only,
    bool fp_plist_present,
    bool force_probe)
{
	if (!rw_store_proc_wants_fp_guard_w22(is_store_proc, is_passd, is_fp_guard_only)) {
		return false;
	}
	return !fp_plist_present && !force_probe;
}

static inline __attribute__((unused)) bool
rw_store_should_short_circuit_bootstrap(bool fp_unavailable, const char *service_name)
{
	if (!fp_unavailable || service_name == NULL || service_name[0] != 'c') {
		return false;
	}
	return rw_store_is_blocked_fairplay_xpc(true, service_name);
}

static inline __attribute__((unused)) bool
rw_store_image_wants_rehook_w22(
    bool is_passd,
    bool is_preferences,
    bool is_fp_guard_only,
    const char *base)
{
	return rw_store_image_wants_rehook_w21(is_passd, is_preferences, is_fp_guard_only, base);
}

static inline __attribute__((unused)) bool
rw_store_should_register_late_hooks_w22(
    bool is_passd,
    bool is_preferences,
    bool is_akd,
    bool is_fp_guard_only,
    bool passd_all_done,
    bool pref_all_done,
    bool akd_all_done,
    bool fp_guard_only_all_done)
{
	return rw_store_should_register_late_hooks_w21(
	    is_passd, is_preferences, is_akd, is_fp_guard_only,
	    passd_all_done, pref_all_done, akd_all_done, fp_guard_only_all_done);
}

/*
 * FairPlay Route 3 SINF propagation helpers (pure C, zero heap):
 * AppInstallDownloadTask mutates pkg->_propertyValues in memory only without persisting
 * the rewritten Variant B SINF back to storeSystem.db, so AppInstallInstallTask reloads
 * Variant A's stale SINF from SQLite. We propagate the rewritten SINF via a bounded
 * in-memory cache plus a 0600 atomic disk fallback under /private/var/tmp (or appstored's
 * Caches dir) to survive daemon restarts between download and install.
 */
#define RW_DD_SINF_MIN_BYTES         64u
#define RW_DD_SINF_MAX_BYTES         65536u
#define RW_DD_SINF_CACHE_MAX_ENTRIES 32u
#define RW_DD_SINF_FILE_MAX_AGE_SEC  3600LL
#define RW_DD_SINF_DIR_PRIMARY       "/private/var/tmp"
#define RW_DD_SINF_DIR_FALLBACK      "/private/var/mobile/Library/Caches/com.apple.appstored"

static inline __attribute__((unused)) bool
rw_dd_sinf_size_valid(size_t len)
{
	return len >= RW_DD_SINF_MIN_BYTES && len <= RW_DD_SINF_MAX_BYTES;
}

static inline __attribute__((unused)) bool
rw_dd_sinf_format_path(const char *dir, uint64_t item_id, char *out, size_t cap)
{
	if (out != NULL && cap > 0u) {
		out[0] = '\0';
	}
	if (dir == NULL || dir[0] != '/' || item_id == 0ULL || out == NULL || cap < 32u) {
		return false;
	}
	size_t dlen = strlen(dir);
	while (dlen > 1u && dir[dlen - 1u] == '/') {
		dlen--;
	}
	int n = snprintf(out, cap, "%.*s/rw_sinf_%llu.bin",
	    (int)dlen, dir, (unsigned long long)item_id);
	if (n <= 0 || (size_t)n >= cap) {
		out[0] = '\0';
		return false;
	}
	return true;
}

static inline __attribute__((unused)) bool
rw_dd_sinf_file_fresh(int64_t file_mtime, int64_t now_sec, int64_t max_age_sec)
{
	if (max_age_sec <= 0 || now_sec <= 0 || file_mtime <= 0) {
		return true;
	}
	int64_t delta = (now_sec >= file_mtime) ? (now_sec - file_mtime) : (file_mtime - now_sec);
	return delta <= max_age_sec;
}

/*
 * App Store capability compatibility toggle helpers (pure C, host-testable):
 * When /private/var/hakios_sapd/store_compat_all.txt enables high-tier reporting,
 * AppStore and appstored see A19 Pro (0x8150) + full gaming/Metal/camera/sensor
 * capabilities without altering global loader device-tree chip-id (0x8015), which
 * Camera/ARKit calibration in inject_torch26.c relies on.
 */
#define RW_STORE_COMPAT_FLAG_PATH "/private/var/hakios_sapd/store_compat_all.txt"
#define RW_STORE_COMPAT_CHIP_ID   0x8150LL

static inline __attribute__((unused)) bool
rw_store_compat_parse_flag(const char *s, size_t len)
{
	if (s == NULL || len == 0u) {
		return false;
	}
	size_t i = 0u;
	while (i < len && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n')) {
		i++;
	}
	size_t j = len;
	while (j > i && (s[j - 1u] == ' ' || s[j - 1u] == '\t' || s[j - 1u] == '\r' || s[j - 1u] == '\n' || s[j - 1u] == '\0')) {
		j--;
	}
	size_t n = j - i;
	if (n == 1u && s[i] == '1') {
		return true;
	}
	if (n == 2u && (s[i] == 'o' || s[i] == 'O') && (s[i + 1u] == 'n' || s[i + 1u] == 'N')) {
		return true;
	}
	if (n == 3u && (s[i] == 'y' || s[i] == 'Y') && (s[i + 1u] == 'e' || s[i + 1u] == 'E') && (s[i + 2u] == 's' || s[i + 2u] == 'S')) {
		return true;
	}
	if (n == 4u && (s[i] == 't' || s[i] == 'T') && (s[i + 1u] == 'r' || s[i + 1u] == 'R') && (s[i + 2u] == 'u' || s[i + 2u] == 'U') && (s[i + 3u] == 'e' || s[i + 3u] == 'E')) {
		return true;
	}
	return false;
}

static inline __attribute__((unused)) bool
rw_store_compat_bool_override(const char *key, bool *out_val)
{
	static const char *const kTrueCaps[] = {
		"iphone-performance-gaming-tier",
		"iphone-ipad-minimum-performance-a12",
		"DeviceSupportsRaytracing",
		"DeviceSupportsMeshShaders",
		"DeviceSupportsMetalFX",
		"DeviceSupports10BitHDR",
		"DeviceSupportsHDR",
		"arm64",
		"arm64e",
		"64-bit-arm",
		"metal",
		"opengles-1",
		"opengles-2",
		"opengles-3",
		"arkit",
		"gamekit",
		"gyroscope",
		"accelerometer",
		"magnetometer",
		"front-facing-camera",
		"rear-facing-camera",
		"still-camera",
		"auto-focus-camera",
		"video-camera",
		"camera-flash",
		"wifi",
		"bluetooth",
		"bluetooth-le",
		"location-services",
		"gps",
		"nfc",
		"healthkit",
		"telephony",
		"sms",
		"microphone",
		"speaker",
		"peer-peer",
	};
	if (key == NULL || key[0] == '\0') {
		return false;
	}
	for (size_t i = 0u; i < sizeof(kTrueCaps) / sizeof(kTrueCaps[0]); i++) {
		if (strcmp(key, kTrueCaps[i]) == 0) {
			if (out_val != NULL) {
				*out_val = true;
			}
			return true;
		}
	}
	return false;
}

static inline __attribute__((unused)) bool
rw_store_compat_i64_override(const char *key, int64_t *out_val)
{
	if (key == NULL || key[0] == '\0') {
		return false;
	}
	if (strcmp(key, "ChipID") == 0) {
		if (out_val != NULL) {
			*out_val = RW_STORE_COMPAT_CHIP_ID;
		}
		return true;
	}
	return false;
}

static inline __attribute__((unused)) bool
rw_arm64_is_branch_or_ret(uint32_t insn)
{
	if ((insn & 0xfc000000u) == 0x14000000u) {
		return true; /* B <imm26> */
	}
	if ((insn & 0xfffffc1fu) == 0xd61f0000u || (insn & 0xfffffc1fu) == 0xd65f0000u) {
		return true; /* BR / RET Xn */
	}
	if (insn == 0xd65f0fffu || insn == 0xd65f0bffu) {
		return true; /* RETAA / RETAB */
	}
	return false;
}

static inline __attribute__((unused)) bool
rw_arm64_decode_b(uint64_t pc, uint32_t insn, uint64_t *out_target)
{
	if ((insn & 0xfc000000u) != 0x14000000u || out_target == NULL) {
		return false;
	}
	int32_t imm26 = (int32_t)(insn & 0x03ffffffu);
	if ((imm26 & 0x02000000) != 0) {
		imm26 |= (int32_t)0xfc000000u;
	}
	*out_target = pc + (uint64_t)((int64_t)imm26 << 2);
	return true;
}

static inline __attribute__((unused)) bool
rw_arm64_safe_for_mshook(const uint32_t *insns, size_t count)
{
	if (insns == NULL || count < 4u) {
		return false;
	}
	for (size_t i = 0u; i < 4u; i++) {
		if (rw_arm64_is_branch_or_ret(insns[i])) {
			return false;
		}
	}
	return true;
}

static inline __attribute__((unused)) bool
rw_mg_pick_hook_pc(
    uint64_t sym_pc,
    const uint32_t *sym_insns,
    size_t sym_count,
    uint64_t *out_pc,
    bool *out_followed_thunk)
{
	if (out_followed_thunk != NULL) {
		*out_followed_thunk = false;
	}
	if (sym_pc == 0ULL || sym_insns == NULL || out_pc == NULL) {
		return false;
	}
	if (sym_count >= 4u && rw_arm64_safe_for_mshook(sym_insns, sym_count)) {
		*out_pc = sym_pc;
		return true;
	}
	/* MGCopyAnswer on iOS 26 is an 8-byte thunk: mov x1, #0; b <MGCopyAnswer_internal> */
	if (sym_count >= 2u && sym_insns[0] == 0xd2800001u &&
	    rw_arm64_decode_b(sym_pc + 4ULL, sym_insns[1], out_pc)) {
		if (out_followed_thunk != NULL) {
			*out_followed_thunk = true;
		}
		return true;
	}
	return false;
}

/*
 * Stage 1 non-SEP iCloud auth helpers:
 *   - Process scoping for BAA exclusion/fill (akd/Preferences/appleaccountd/accountsd)
 *     and AAAbsintheSigner diagnostics/bridge (Preferences/appleaccountd).
 *   - Strict APNs device token hex validator (64..128 even hex chars -> lowercase).
 *   - Optional loopback-only NAC signer config parser (/private/var/hakios_sapd/nac_signer.conf).
 */
#define RW_APNS_TOKEN_PATH            "/private/var/hakios_sapd/apns_token.txt"
#define RW_APNS_TOKEN_MIN_HEX         64u
#define RW_APNS_TOKEN_MAX_HEX         128u
#define RW_APNS_TOKEN_MAX_FILE_BYTES  256LL
#define RW_APNS_TOKEN_CACHE_TTL_MS    5000LL

#define RW_NAC_SIGNER_CONF_PATH       "/private/var/hakios_sapd/nac_signer.conf"
#define RW_NAC_SIGNER_CONF_MAX_BYTES  512LL
#define RW_NAC_SIGNER_CONF_CACHE_MS   5000LL
#define RW_NAC_SIGNER_MAX_BODY_BYTES  (1024u * 1024u)
#define RW_NAC_SIGNER_MAX_REPLY_BYTES 32768u
#define RW_NAC_SIGNER_NONCE_MIN_LEN   8u
#define RW_NAC_SIGNER_NONCE_MAX_LEN   128u

#define RW_POSIX_MODE_IFMT            0170000u
#define RW_POSIX_MODE_IFREG           0100000u
#define RW_POSIX_MODE_IWGRP           0000020u
#define RW_POSIX_MODE_IROTH           0000004u
#define RW_POSIX_MODE_IWOTH           0000002u

static inline __attribute__((unused)) bool
rw_proc_wants_baa_hooks(const char *proc)
{
	if (proc == NULL || proc[0] == '\0') {
		return false;
	}
	return strcmp(proc, "akd") == 0 ||
	       strcmp(proc, "AppStore") == 0 ||
	       strcmp(proc, "Preferences") == 0 ||
	       strcmp(proc, "appleaccountd") == 0 ||
	       strcmp(proc, "accountsd") == 0 ||
	       strcmp(proc, "ind") == 0 ||
	       strcmp(proc, "familycircled") == 0 ||
	       strcmp(proc, "com.apple.sbd") == 0 ||
	       strcmp(proc, "bird") == 0 ||
	       strcmp(proc, "cloudphotod") == 0 ||
	       strcmp(proc, "syncdefaultsd") == 0 ||
	       strcmp(proc, "dataaccessd") == 0 ||
	       strcmp(proc, "calaccessd") == 0 ||
	       strcmp(proc, "ProtectedCloudKeySyncing") == 0 ||
	       strcmp(proc, "cdpd") == 0 ||
	       strcmp(proc, "icloudmailagent") == 0 ||
	       strcmp(proc, "mstreamd") == 0;
}

static inline __attribute__((unused)) bool
rw_proc_wants_nac_signer_hooks(const char *proc)
{
	if (proc == NULL || proc[0] == '\0') {
		return false;
	}
	return strcmp(proc, "Preferences") == 0 ||
	       strcmp(proc, "appleaccountd") == 0 ||
	       strcmp(proc, "accountsd") == 0 ||
	       strcmp(proc, "ind") == 0;
}

static inline __attribute__((unused)) bool
rw_baa_should_exclude(bool is_baa_proc, bool anisette_enabled)
{
	return is_baa_proc && anisette_enabled;
}

typedef enum {
	RW_BAA_HDRS_PASSTHROUGH = 0,
	RW_BAA_HDRS_USE_SNAPSHOT = 1,
	RW_BAA_HDRS_MERGE_SNAPSHOT = 2,
} rw_baa_hdrs_action_t;

static inline __attribute__((unused)) rw_baa_hdrs_action_t
rw_baa_all_headers_decide(
    bool anisette_enabled,
    bool orig_is_dict,
    bool orig_has_md,
    bool orig_has_mdm,
    bool orig_has_rinfo,
    bool has_snapshot)
{
	if (!anisette_enabled || !has_snapshot) {
		return RW_BAA_HDRS_PASSTHROUGH;
	}
	if (!orig_is_dict) {
		return RW_BAA_HDRS_USE_SNAPSHOT;
	}
	if (!orig_has_md || !orig_has_mdm || !orig_has_rinfo) {
		return RW_BAA_HDRS_MERGE_SNAPSHOT;
	}
	return RW_BAA_HDRS_PASSTHROUGH;
}

static inline __attribute__((unused)) bool
rw_aa_should_skip_absinthe_ex(bool anisette_enabled, bool has_completion, bool nac_bridge_active)
{
	if (nac_bridge_active) {
		return false;
	}
	return rw_aa_should_skip_absinthe(anisette_enabled, has_completion);
}

/*
 * 23G90 ind directly invokes -[AAAbsintheSigner signatureForData:completion:]
 * behind a semaphore (0x10001eba4..0x10001ed9c) instead of going through
 * AAURLSessionContext, and cleanly skips attaching an Absinthe header when
 * sig == nil (0x10001ed68: cbz x1, 0x10001ed9c). When no loopback NAC bridge
 * is active, short-circuiting local Absinthe in ind avoids in-process NAC
 * _KxmB0CKvgWt -42184 / AAError -4403 errors.
 */
static inline __attribute__((unused)) bool
rw_aa_absinthe_signer_should_skip_local(
    const char *proc,
    bool anisette_enabled,
    bool has_completion,
    bool nac_bridge_active)
{
	if (proc == NULL || strcmp(proc, "ind") != 0) {
		return false;
	}
	return rw_aa_should_skip_absinthe_ex(anisette_enabled, has_completion, nac_bridge_active);
}

static inline __attribute__((unused)) bool
rw_anisette_should_retry_connect(bool is_loopback, long status, int attempt)
{
	return is_loopback && status == 0L && attempt >= 0 && attempt < 2;
}

static inline __attribute__((unused)) bool
rw_cache_is_fresh(int64_t cached_at_ms, int64_t now_ms, int64_t ttl_ms)
{
	if (cached_at_ms <= 0LL || ttl_ms <= 0LL || now_ms < cached_at_ms) {
		return false;
	}
	return (now_ms - cached_at_ms) < ttl_ms;
}

static inline __attribute__((unused)) bool
rw_apns_token_validate_stat(uint32_t st_mode, int64_t st_size)
{
	if ((st_mode & RW_POSIX_MODE_IFMT) != RW_POSIX_MODE_IFREG) {
		return false;
	}
	if ((st_mode & (RW_POSIX_MODE_IWGRP | RW_POSIX_MODE_IWOTH)) != 0u) {
		return false;
	}
	if (st_size < (int64_t)RW_APNS_TOKEN_MIN_HEX || st_size > RW_APNS_TOKEN_MAX_FILE_BYTES) {
		return false;
	}
	return true;
}

/*
 * Strictly validate an APNs device token hex string:
 *   - 64..128 even hex characters, normalized to lowercase.
 *   - Rejects leading/embedded/trailing spaces/tabs, non-hex characters, odd lengths,
 *     multi-line payloads, or out-of-range lengths.
 *   - Allows at most a single trailing LF or CRLF line terminator (POSIX text file).
 */
static inline __attribute__((unused)) bool
rw_apns_parse_token_hex(const char *raw, char *out, size_t cap)
{
	if (out != NULL && cap > 0u) {
		out[0] = '\0';
	}
	if (raw == NULL || out == NULL || cap <= RW_APNS_TOKEN_MAX_HEX) {
		return false;
	}
	size_t n = 0u;
	size_t i = 0u;
	for (; raw[i] != '\0'; i++) {
		unsigned char c = (unsigned char)raw[i];
		if (c == '\r' || c == '\n') {
			if (c == '\r') {
				if (raw[i + 1u] != '\n' || raw[i + 2u] != '\0') {
					out[0] = '\0';
					return false;
				}
			} else if (raw[i + 1u] != '\0') {
				out[0] = '\0';
				return false;
			}
			break;
		}
		if (n >= RW_APNS_TOKEN_MAX_HEX) {
			out[0] = '\0';
			return false;
		}
		if (c >= '0' && c <= '9') {
			out[n++] = (char)c;
		} else if (c >= 'a' && c <= 'f') {
			out[n++] = (char)c;
		} else if (c >= 'A' && c <= 'F') {
			out[n++] = (char)(c + ('a' - 'A'));
		} else {
			out[0] = '\0';
			return false;
		}
	}
	if (n < RW_APNS_TOKEN_MIN_HEX || n > RW_APNS_TOKEN_MAX_HEX || (n & 1u) != 0u) {
		out[0] = '\0';
		return false;
	}
	out[n] = '\0';
	return true;
}

typedef struct {
	bool bridge_enabled;
	bool diag_enabled;
	uint16_t port;
	char nonce[RW_NAC_SIGNER_NONCE_MAX_LEN + 1u];
} rw_nac_signer_conf_t;

static inline __attribute__((unused)) bool
rw_nac_conf_validate_stat(uint32_t st_mode, uint32_t st_uid, int64_t st_size)
{
	if ((st_mode & RW_POSIX_MODE_IFMT) != RW_POSIX_MODE_IFREG) {
		return false;
	}
	if (st_uid != 0u) {
		return false;
	}
	if ((st_mode & (RW_POSIX_MODE_IWGRP | RW_POSIX_MODE_IWOTH)) != 0u) {
		return false;
	}
	if (st_size <= 0LL || st_size > RW_NAC_SIGNER_CONF_MAX_BYTES) {
		return false;
	}
	return true;
}

static inline __attribute__((unused)) bool
rw_nac_parse_loopback_endpoint(const char *val, size_t len, uint16_t *port_out)
{
	static const char k_lo[] = "127.0.0.1:";
	const size_t k_lo_len = sizeof(k_lo) - 1u;
	if (port_out != NULL) {
		*port_out = 0u;
	}
	if (val == NULL || port_out == NULL || len <= k_lo_len || len > k_lo_len + 5u) {
		return false;
	}
	if (memcmp(val, k_lo, k_lo_len) != 0) {
		return false;
	}
	uint32_t port = 0u;
	for (size_t i = k_lo_len; i < len; i++) {
		unsigned char c = (unsigned char)val[i];
		if (c < '0' || c > '9') {
			return false;
		}
		port = port * 10u + (uint32_t)(c - '0');
		if (port > 65535u) {
			return false;
		}
	}
	if (port == 0u || port > 65535u) {
		return false;
	}
	*port_out = (uint16_t)port;
	return true;
}

static inline __attribute__((unused)) bool
rw_nac_validate_nonce(const char *val, size_t len, char *out, size_t cap)
{
	if (out != NULL && cap > 0u) {
		out[0] = '\0';
	}
	if (val == NULL || out == NULL || cap <= RW_NAC_SIGNER_NONCE_MAX_LEN) {
		return false;
	}
	if (len < RW_NAC_SIGNER_NONCE_MIN_LEN || len > RW_NAC_SIGNER_NONCE_MAX_LEN) {
		return false;
	}
	for (size_t i = 0u; i < len; i++) {
		unsigned char c = (unsigned char)val[i];
		bool ok = (c >= '0' && c <= '9') ||
		    (c >= 'a' && c <= 'z') ||
		    (c >= 'A' && c <= 'Z') ||
		    c == '-' || c == '_' || c == '.';
		if (!ok) {
			out[0] = '\0';
			return false;
		}
		out[i] = (char)c;
	}
	out[len] = '\0';
	return true;
}

static inline __attribute__((unused)) bool
rw_nac_parse_bool_tok(const char *val, size_t len, bool *out_val)
{
	if (val == NULL || out_val == NULL || len == 0u || len > 5u) {
		return false;
	}
	if (len == 1u && val[0] == '1') {
		*out_val = true;
		return true;
	}
	if (len == 1u && val[0] == '0') {
		*out_val = false;
		return true;
	}
	char lo[8];
	for (size_t i = 0u; i < len; i++) {
		unsigned char c = (unsigned char)val[i];
		lo[i] = (c >= 'A' && c <= 'Z') ? (char)(c + ('a' - 'A')) : (char)c;
	}
	lo[len] = '\0';
	if (strcmp(lo, "on") == 0 || strcmp(lo, "true") == 0 || strcmp(lo, "yes") == 0) {
		*out_val = true;
		return true;
	}
	if (strcmp(lo, "off") == 0 || strcmp(lo, "false") == 0 || strcmp(lo, "no") == 0) {
		*out_val = false;
		return true;
	}
	return false;
}

/*
 * Parse /private/var/hakios_sapd/nac_signer.conf:
 *   Supported key=value lines (comments start with '#', blank lines ignored):
 *     endpoint=127.0.0.1:<port>
 *     nonce=<8..128 safe ASCII token>
 *     diag=0|1|on|off|true|false
 *     enabled=0|1|on|off|true|false  (optional; defaults to enabled when endpoint+nonce present)
 *   Also accepts a single-line shorthand: "127.0.0.1:<port> <nonce>"
 *   Bridge activates ONLY when a valid 127.0.0.1:<port> AND a valid nonce are both configured
 *   and enabled is not explicitly false. Any malformed endpoint/nonce disables bridge safely.
 */
static inline __attribute__((unused)) bool
rw_nac_signer_parse_conf(const char *raw, size_t raw_len, rw_nac_signer_conf_t *out)
{
	if (out == NULL) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	if (raw == NULL || raw_len == 0u || raw_len > (size_t)RW_NAC_SIGNER_CONF_MAX_BYTES) {
		return false;
	}
	bool has_endpoint = false;
	bool has_nonce = false;
	bool explicitly_disabled = false;
	bool invalid_bridge_field = false;
	uint16_t parsed_port = 0u;
	char parsed_nonce[RW_NAC_SIGNER_NONCE_MAX_LEN + 1u];
	parsed_nonce[0] = '\0';

	size_t pos = 0u;
	while (pos < raw_len) {
		size_t line_start = pos;
		while (pos < raw_len && raw[pos] != '\n') {
			if (raw[pos] == '\0') {
				memset(out, 0, sizeof(*out));
				return false;
			}
			pos++;
		}
		size_t line_end = pos;
		if (pos < raw_len && raw[pos] == '\n') {
			pos++;
		}
		if (line_end > line_start && raw[line_end - 1u] == '\r') {
			line_end--;
		}
		while (line_start < line_end && (raw[line_start] == ' ' || raw[line_start] == '\t')) {
			line_start++;
		}
		while (line_end > line_start && (raw[line_end - 1u] == ' ' || raw[line_end - 1u] == '\t')) {
			line_end--;
		}
		if (line_start >= line_end || raw[line_start] == '#') {
			continue;
		}
		const char *line = raw + line_start;
		size_t llen = line_end - line_start;

		const char *eq = (const char *)memchr(line, '=', llen);
		if (eq != NULL) {
			size_t klen = (size_t)(eq - line);
			while (klen > 0u && (line[klen - 1u] == ' ' || line[klen - 1u] == '\t')) {
				klen--;
			}
			const char *val = eq + 1;
			size_t vlen = llen - (size_t)(val - line);
			while (vlen > 0u && (*val == ' ' || *val == '\t')) {
				val++;
				vlen--;
			}
			while (vlen > 0u && (val[vlen - 1u] == ' ' || val[vlen - 1u] == '\t')) {
				vlen--;
			}
			if (klen == 8u && memcmp(line, "endpoint", 8u) == 0) {
				if (rw_nac_parse_loopback_endpoint(val, vlen, &parsed_port)) {
					has_endpoint = true;
				} else {
					invalid_bridge_field = true;
				}
			} else if (klen == 5u && memcmp(line, "nonce", 5u) == 0) {
				if (rw_nac_validate_nonce(val, vlen, parsed_nonce, sizeof(parsed_nonce))) {
					has_nonce = true;
				} else {
					invalid_bridge_field = true;
				}
			} else if (klen == 4u && memcmp(line, "diag", 4u) == 0) {
				bool dv = false;
				if (rw_nac_parse_bool_tok(val, vlen, &dv)) {
					out->diag_enabled = dv;
				}
			} else if (klen == 7u && memcmp(line, "enabled", 7u) == 0) {
				bool ev = false;
				if (rw_nac_parse_bool_tok(val, vlen, &ev)) {
					if (!ev) {
						explicitly_disabled = true;
					}
				} else {
					invalid_bridge_field = true;
				}
			}
		} else {
			/* Shorthand: "127.0.0.1:<port> <nonce>" */
			size_t sp = 0u;
			while (sp < llen && line[sp] != ' ' && line[sp] != '\t') {
				sp++;
			}
			if (sp == 0u || sp >= llen) {
				bool ev = false;
				if (rw_nac_parse_bool_tok(line, llen, &ev) && !ev) {
					explicitly_disabled = true;
				} else {
					invalid_bridge_field = true;
				}
				continue;
			}
			size_t nstart = sp;
			while (nstart < llen && (line[nstart] == ' ' || line[nstart] == '\t')) {
				nstart++;
			}
			if (rw_nac_parse_loopback_endpoint(line, sp, &parsed_port) &&
			    rw_nac_validate_nonce(line + nstart, llen - nstart, parsed_nonce, sizeof(parsed_nonce))) {
				has_endpoint = true;
				has_nonce = true;
			} else {
				invalid_bridge_field = true;
			}
		}
	}

	if (!explicitly_disabled && !invalid_bridge_field && has_endpoint && has_nonce) {
		out->bridge_enabled = true;
		out->port = parsed_port;
		memcpy(out->nonce, parsed_nonce, strlen(parsed_nonce) + 1u);
	}
	return out->bridge_enabled || out->diag_enabled;
}

/*
 * Stage 1B cdpd non-SEP guard helpers (/private/var/hakios_sapd/cdpd_guard.txt).
 * Default ON when file is absent; writing "0"/"off"/"false"/"no" disables the guard
 * for 100% native passthrough. Never blocks sign-out, FollowUp clear, or non-interactive queries.
 */
#define RW_CDPD_GUARD_PATH            "/private/var/hakios_sapd/cdpd_guard.txt"
#define RW_CDPD_GUARD_MAX_BYTES       64LL
#define RW_CDPD_GUARD_CACHE_TTL_MS    5000LL

typedef enum {
	RW_CDPD_OP_HANDLE_STATE = 0,
	RW_CDPD_OP_REPAIR_CDP = 1,
	RW_CDPD_OP_REPAIR_PDP = 2,
	RW_CDPD_OP_SHOULD_REPAIR = 3,
	RW_CDPD_OP_SHOULD_AUTH_REPAIR = 4,
	RW_CDPD_OP_SHOULD_SILENT_ESCROW = 5,
	RW_CDPD_OP_POST_FOLLOWUP = 6,
	RW_CDPD_OP_ALLOW_ENROLLMENT = 7,
	RW_CDPD_OP_CLEAR_FOLLOWUP = 8,
	RW_CDPD_OP_SIGN_OUT_CLEANUP = 9,
} rw_cdpd_op_t;

static inline __attribute__((unused)) bool
rw_proc_is_cdpd_only(const char *proc)
{
	return proc != NULL && strcmp(proc, "cdpd") == 0;
}

/*
 * Stage 2B/2C Tier-1 non-ADP iCloud & PCS MasterKey daemons requiring ONLY
 * akpu->cku keychain compat (zero AppStore/Mescal/FairPlay/Anisette/VFX/rehook overhead).
 */
static inline __attribute__((unused)) bool
rw_proc_is_icloud_kc_only(const char *proc)
{
	if (proc == NULL || proc[0] == '\0') {
		return false;
	}
	return strcmp(proc, "cloudd") == 0 ||
	       strcmp(proc, "bird") == 0 ||
	       strcmp(proc, "cloudphotod") == 0 ||
	       strcmp(proc, "photolibraryd") == 0 ||
	       strcmp(proc, "dataaccessd") == 0 ||
	       strcmp(proc, "calaccessd") == 0 ||
	       strcmp(proc, "com.apple.sbd") == 0 ||
	       strcmp(proc, "ProtectedCloudKeySyncing") == 0 ||
	       strcmp(proc, "syncdefaultsd") == 0 ||
	       strcmp(proc, "icloudmailagent") == 0 ||
	       strcmp(proc, "mstreamd") == 0 ||
	       strcmp(proc, "gamed") == 0;
}

static inline __attribute__((unused)) bool
rw_cdpd_guard_validate_stat(uint32_t st_mode, int64_t st_size)
{
	if ((st_mode & RW_POSIX_MODE_IFMT) != RW_POSIX_MODE_IFREG) {
		return false;
	}
	if ((st_mode & (RW_POSIX_MODE_IWGRP | RW_POSIX_MODE_IWOTH)) != 0u) {
		return false;
	}
	if (st_size < 0LL || st_size > RW_CDPD_GUARD_MAX_BYTES) {
		return false;
	}
	return true;
}

/*
 * Parse /private/var/hakios_sapd/cdpd_guard.txt:
 *   - Default ON (true) when missing/empty/comment-only/unrecognized.
 *   - Explicit "0" / "off" / "false" / "no" (case-insensitive) -> OFF (false).
 *   - Explicit "1" / "on" / "true" / "yes" -> ON (true).
 */
static inline __attribute__((unused)) bool
rw_cdpd_guard_parse_flag(const char *raw, size_t len)
{
	if (raw == NULL || len == 0u) {
		return true;
	}
	size_t s = 0u;
	while (s < len && (raw[s] == ' ' || raw[s] == '\t' || raw[s] == '\r' || raw[s] == '\n')) {
		s++;
	}
	if (s >= len || raw[s] == '#') {
		return true;
	}
	size_t e = s;
	while (e < len && raw[e] != '\r' && raw[e] != '\n' && raw[e] != ' ' && raw[e] != '\t') {
		e++;
	}
	bool val = true;
	if (rw_nac_parse_bool_tok(raw + s, e - s, &val)) {
		return val;
	}
	return true;
}

/*
 * Decide whether cdpd guard should short-circuit an operation:
 *   - Strictly limited to cdpd when guard_enabled == true.
 *   - Interactive state/repair ops (HANDLE_STATE, REPAIR_CDP, REPAIR_PDP) short-circuit
 *     ONLY when has_ui_provider == true; non-interactive (uiProvider == nil) ALWAYS pass through.
 *   - Repair-check / silent-escrow / post-followup / enrollment ops short-circuit to prevent
 *     Octagon interactive prompts and background repair storms.
 *   - Sign-out, cleanup, and clearFollowUp ops NEVER short-circuit.
 */
static inline __attribute__((unused)) bool
rw_cdpd_should_short_circuit(bool is_cdpd, bool guard_enabled, rw_cdpd_op_t op, bool has_ui_provider)
{
	if (!is_cdpd || !guard_enabled) {
		return false;
	}
	switch (op) {
	case RW_CDPD_OP_HANDLE_STATE:
	case RW_CDPD_OP_REPAIR_CDP:
	case RW_CDPD_OP_REPAIR_PDP:
		return has_ui_provider;
	case RW_CDPD_OP_SHOULD_REPAIR:
	case RW_CDPD_OP_SHOULD_AUTH_REPAIR:
	case RW_CDPD_OP_SHOULD_SILENT_ESCROW:
	case RW_CDPD_OP_POST_FOLLOWUP:
	case RW_CDPD_OP_ALLOW_ENROLLMENT:
		return true;
	case RW_CDPD_OP_CLEAR_FOLLOWUP:
	case RW_CDPD_OP_SIGN_OUT_CLEANUP:
	default:
		return false;
	}
}

/*
 * Stage 2D cloudd compatibility helpers (strictly scoped to cloudd only):
 *   1. Dual-persona normalization: maps libredwood26 legacy synthetic persona UUID
 *      (11111111-1111-4111-8111-000000000501) used by group-0 user apps to the real
 *      kernel Personal Persona (queried dynamically from launchPersona/currentPersona/
 *      UMUserPersonaAttributes, fallback FEEDEEEE-DDDD-CCCC-BBBB-0000000001F5) so
 *      CKPersona / CKDAppContainerTuple / CKDAccountStore / _CKPersonasAreEquivalent
 *      never reject MobileNotes & third-party apps with "Invalid persona for container".
 *   2. C2 / CFNetwork HTTP/3 opt-out for icloud-content.com: forces HTTP/2 over TCP
 *      TLSv1.3 (which enjoys PPPoE TCP MSS clamping) on MMCS upload sessions so
 *      nsurlsessiond does not hit the IPv6 PPPoE 1492 B PMTU black hole over UDP/443 QUIC.
 */
#define RW_LEGACY_SYNTH_PERSONA_UUID        "11111111-1111-4111-8111-000000000501"
#define RW_REAL_PERSONAL_PERSONA_FALLBACK   "FEEDEEEE-DDDD-CCCC-BBBB-0000000001F5"

static inline __attribute__((unused)) bool
rw_proc_is_cloudd_only(const char *proc)
{
	return proc != NULL && strcmp(proc, "cloudd") == 0;
}

static inline __attribute__((unused)) bool
rw_cloudd_is_legacy_synth_persona(const char *persona_str)
{
	static const char k_legacy[] = RW_LEGACY_SYNTH_PERSONA_UUID;
	if (persona_str == NULL) {
		return false;
	}
	size_t n = strlen(persona_str);
	if (n != sizeof(k_legacy) - 1u) {
		return false;
	}
	return rw_dd_str_eq_ci(persona_str, k_legacy);
}

static inline __attribute__((unused)) bool
rw_cloudd_normalize_persona_str(
    const char *in_persona,
    const char *real_personal,
    char *out,
    size_t cap)
{
	if (out != NULL && cap > 0u) {
		out[0] = '\0';
	}
	if (!rw_cloudd_is_legacy_synth_persona(in_persona) || out == NULL || cap == 0u) {
		return false;
	}
	const char *target = RW_REAL_PERSONAL_PERSONA_FALLBACK;
	if (real_personal != NULL && real_personal[0] != '\0' &&
	    !rw_cloudd_is_legacy_synth_persona(real_personal)) {
		target = real_personal;
	}
	size_t tlen = strlen(target);
	if (tlen == 0u || tlen >= cap) {
		out[0] = '\0';
		return false;
	}
	memcpy(out, target, tlen + 1u);
	return true;
}

static inline __attribute__((unused)) bool
rw_cloudd_host_should_disable_http3(const char *host)
{
	static const char k_suffix[] = "icloud-content.com";
	const size_t k_suf_len = sizeof(k_suffix) - 1u;
	if (host == NULL || host[0] == '\0') {
		return false;
	}
	size_t len = strlen(host);
	if (len > 255u) {
		return false;
	}
	/* Trim at most one trailing FQDN dot. */
	if (len > 0u && host[len - 1u] == '.') {
		len--;
	}
	if (len < k_suf_len) {
		return false;
	}
	/* Reject leading dot, double dots, or non-hostname delimiters. */
	if (host[0] == '.') {
		return false;
	}
	for (size_t i = 0u; i < len; i++) {
		unsigned char c = (unsigned char)host[i];
		bool ok = (c >= 'a' && c <= 'z') ||
		          (c >= 'A' && c <= 'Z') ||
		          (c >= '0' && c <= '9') ||
		          c == '-' || c == '.';
		if (!ok) {
			return false;
		}
		if (c == '.' && i + 1u < len && host[i + 1u] == '.') {
			return false;
		}
	}
	size_t off = len - k_suf_len;
	for (size_t i = 0u; i < k_suf_len; i++) {
		if (rw_dd_ascii_tolower((unsigned char)host[off + i]) != (unsigned char)k_suffix[i]) {
			return false;
		}
	}
	if (off == 0u) {
		return true;
	}
	return host[off - 1u] == '.';
}

/*
 * Parse C2RequestOptions sessionConfigurationName ("route=<host>:outOfProcess=T:...")
 * and match only the route host against icloud-content.com.
 */
static inline __attribute__((unused)) bool
rw_cloudd_c2_cfg_name_should_disable_http3(const char *cfg_name)
{
	if (cfg_name == NULL || cfg_name[0] == '\0') {
		return false;
	}
	const char *p = cfg_name;
	while (*p != '\0') {
		if ((p == cfg_name || p[-1] == ':' || p[-1] == ';') &&
		    rw_dd_has_prefix_ci(p, "route=")) {
			const char *h = p + 6;
			size_t hlen = 0u;
			while (h[hlen] != '\0' && h[hlen] != ':' && h[hlen] != ';') {
				if (hlen >= 255u) {
					return false;
				}
				hlen++;
			}
			if (hlen > 0u) {
				char host_buf[256];
				memcpy(host_buf, h, hlen);
				host_buf[hlen] = '\0';
				if (rw_cloudd_host_should_disable_http3(host_buf)) {
					return true;
				}
			}
			p = h + hlen;
			continue;
		}
		p++;
	}
	return false;
}

static inline __attribute__((unused)) bool
rw_cloudd_image_wants_rehook(const char *base)
{
	if (base == NULL || base[0] == '\0') {
		return false;
	}
	return strcmp(base, "CloudKit") == 0 ||
	       strcmp(base, "CloudKitDaemon") == 0 ||
	       strcmp(base, "C2") == 0 ||
	       strcmp(base, "UserManagement") == 0;
}

/*
 * Stage 3 native standalone apsd P12 client identity helpers (strictly apsd only).
 * Loads an on-device PKCS#12 push activation identity (cert + RSA private key) into
 * memory via SecPKCS12Import so 23G90 apsd connects directly to courier.push.apple.com:5223
 * without a VM forwarding daemon and without SEP/BAA hardware attestation.
 */
#define RW_APSD_IDENTITY_P12_PRIMARY   "/private/var/hakios_sapd/apns_identity.p12"
#define RW_APSD_IDENTITY_P12_FALLBACK  "/private/var/mobile/Library/ApplePushService/apns_identity.p12"
#define RW_APSD_IDENTITY_PASS_PRIMARY  "/private/var/hakios_sapd/apns_identity.pass"
#define RW_APSD_IDENTITY_PASS_FALLBACK "/private/var/mobile/Library/ApplePushService/apns_identity.pass"
#define RW_APSD_P12_MIN_BYTES          128LL
#define RW_APSD_P12_MAX_BYTES          65536LL
#define RW_APSD_PASS_MAX_BYTES         256LL
#define RW_APSD_RETRY_TTL_MS           5000LL

static inline __attribute__((unused)) bool
rw_proc_is_apsd_only(const char *proc)
{
	return proc != NULL && strcmp(proc, "apsd") == 0;
}

static inline __attribute__((unused)) bool
rw_apsd_p12_validate_stat(uint32_t st_mode, int64_t st_size)
{
	if ((st_mode & RW_POSIX_MODE_IFMT) != RW_POSIX_MODE_IFREG) {
		return false;
	}
	/* Reject group-writable, world-readable, or world-writable private-key P12 files. */
	if ((st_mode & (RW_POSIX_MODE_IWGRP | RW_POSIX_MODE_IROTH | RW_POSIX_MODE_IWOTH)) != 0u) {
		return false;
	}
	if (st_size < RW_APSD_P12_MIN_BYTES || st_size > RW_APSD_P12_MAX_BYTES) {
		return false;
	}
	return true;
}

static inline __attribute__((unused)) bool
rw_apsd_pass_validate_stat(uint32_t st_mode, int64_t st_size)
{
	if ((st_mode & RW_POSIX_MODE_IFMT) != RW_POSIX_MODE_IFREG) {
		return false;
	}
	if ((st_mode & (RW_POSIX_MODE_IWGRP | RW_POSIX_MODE_IROTH | RW_POSIX_MODE_IWOTH)) != 0u) {
		return false;
	}
	if (st_size < 0LL || st_size > RW_APSD_PASS_MAX_BYTES) {
		return false;
	}
	return true;
}

/*
 * Parse optional single-line PKCS#12 passphrase file (empty passphrase allowed).
 * Strips at most one trailing LF or CRLF; rejects embedded NUL/CR/LF or overflow.
 */
static inline __attribute__((unused)) bool
rw_apsd_parse_passphrase(const char *raw, size_t len, char *out, size_t cap)
{
	if (out != NULL && cap > 0u) {
		out[0] = '\0';
	}
	if (out == NULL || cap == 0u) {
		return false;
	}
	if (raw == NULL || len == 0u) {
		return true;
	}
	size_t n = len;
	if (n > 0u && raw[n - 1u] == '\n') {
		n--;
		if (n > 0u && raw[n - 1u] == '\r') {
			n--;
		}
	}
	if (n >= cap) {
		out[0] = '\0';
		return false;
	}
	for (size_t i = 0u; i < n; i++) {
		if (raw[i] == '\0' || raw[i] == '\r' || raw[i] == '\n') {
			out[0] = '\0';
			return false;
		}
		out[i] = raw[i];
	}
	out[n] = '\0';
	return true;
}

static inline __attribute__((unused)) bool
rw_apsd_should_override_identity(bool is_apsd, bool has_loaded_identity)
{
	return is_apsd && has_loaded_identity;
}

/*
 * GSA GsService2 identity alignment & Anisette reprovision helpers.
 * Strictly scopes Mac OS X provisioning Client-Info / Device-Id alignment to
 * https://gsa.apple.com/grandslam/... inside akd while keeping native iOS headers
 * intact for AppStore, appstored, and setup.icloud.com.
 */
static inline __attribute__((unused)) bool
rw_url_is_gsa_host(const char *url)
{
	if (url == NULL || url[0] == '\0') {
		return false;
	}
	size_t len = 0u;
	for (; url[len] != '\0'; len++) {
		unsigned char c = (unsigned char)url[len];
		if (len >= 2048u || c <= 0x20u || c >= 0x7fu || c == '\\' || c == '@' || c == '#') {
			return false;
		}
	}
	static const char k_scheme[] = "https://";
	const size_t slen = sizeof(k_scheme) - 1u;
	if (len < slen + 13u) {
		return false;
	}
	for (size_t i = 0u; i < slen; i++) {
		if (rw_dd_ascii_tolower((unsigned char)url[i]) != (unsigned char)k_scheme[i]) {
			return false;
		}
	}
	const char *p = url + slen;
	static const char *const k_hosts[] = { "gsa.apple.com", "gsas.apple.com", "idmsa.apple.com" };
	bool host_ok = false;
	for (size_t hi = 0u; hi < sizeof(k_hosts) / sizeof(k_hosts[0]); hi++) {
		size_t hlen = strlen(k_hosts[hi]);
		if (len < slen + hlen) {
			continue;
		}
		bool eq = true;
		for (size_t i = 0u; i < hlen; i++) {
			if (rw_dd_ascii_tolower((unsigned char)p[i]) != (unsigned char)k_hosts[hi][i]) {
				eq = false;
				break;
			}
		}
		if (eq) {
			const char *after = p + hlen;
			if (after[0] == ':' && after[1] == '4' && after[2] == '4' && after[3] == '3') {
				after += 4;
			}
			if (after[0] == '/' || after[0] == '?' || after[0] == '\0') {
				host_ok = true;
				break;
			}
		}
	}
	return host_ok;
}

static inline __attribute__((unused)) const char *
rw_gsa_safe_op_name(const char *op)
{
	if (op == NULL || op[0] == '\0') {
		return "none";
	}
	static const char *const k_ops[] = {
		"init", "complete", "apptokens", "fetch", "rc", "validate", "lookup", "teardown",
	};
	for (size_t i = 0u; i < sizeof(k_ops) / sizeof(k_ops[0]); i++) {
		if (strcmp(op, k_ops[i]) == 0) {
			return k_ops[i];
		}
	}
	return "other";
}

static inline __attribute__((unused)) void
rw_gsa_format_safe_path(const char *url, char *out, size_t cap)
{
	if (out == NULL || cap == 0u) {
		return;
	}
	out[0] = '\0';
	if (url == NULL || url[0] == '\0') {
		return;
	}
	const char *p = strstr(url, "://");
	p = (p != NULL) ? (p + 3) : url;
	/* Strip any RFC 3986 userinfo@ prefix (e.g. CoreDAV CDVURLWithUser) before logging. */
	const char *auth_at = NULL;
	for (const char *q = p; *q != '\0' && *q != '/' && *q != '?' && *q != '#'; q++) {
		if (*q == '@') {
			auth_at = q;
		}
	}
	if (auth_at != NULL) {
		p = auth_at + 1;
	}
	size_t n = 0u;
	size_t lim = cap - 1u;
	if (lim > 96u) {
		lim = 96u;
	}
	while (*p != '\0' && *p != '?' && *p != '#' && n < lim) {
		unsigned char c = (unsigned char)*p;
		if (c <= 0x20u || c >= 0x7fu) {
			break;
		}
		out[n++] = (char)c;
		p++;
	}
	out[n] = '\0';
	/* Strip trailing altDSID path segment on /lookup/v2/<altDSID> to preserve zero-PII logs. */
	char *lv2 = strstr(out, "/lookup/v2/");
	if (lv2 != NULL) {
		lv2[10] = '\0';
		return;
	}
	/* Redact any path segment carrying an email, >=7-digit DSID, or UUID/long hex ID. */
	char *slash = strchr(out, '/');
	if (slash == NULL) {
		return;
	}
	char cleaned[104];
	size_t w = (size_t)(slash - out);
	if (w >= sizeof(cleaned) - 1u) {
		return;
	}
	memcpy(cleaned, out, w);
	const char *seg = slash;
	while (*seg != '\0' && w + 1u < sizeof(cleaned)) {
		if (*seg == '/') {
			cleaned[w++] = *seg++;
			continue;
		}
		const char *end = seg;
		bool has_at = false;
		size_t digs = 0u;
		size_t hex_chars = 0u;
		bool all_hex_dash = true;
		while (*end != '\0' && *end != '/') {
			unsigned char ch = (unsigned char)*end;
			if (ch == '@') {
				has_at = true;
			}
			if (ch >= '0' && ch <= '9') {
				digs++;
				hex_chars++;
			} else if ((ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F')) {
				hex_chars++;
			} else if (ch != '-') {
				all_hex_dash = false;
			}
			end++;
		}
		size_t slen = (size_t)(end - seg);
		bool redact = has_at || digs >= 7u || (all_hex_dash && hex_chars >= 12u);
		if (redact) {
			if (w + 1u < sizeof(cleaned)) {
				cleaned[w++] = '*';
			}
		} else {
			for (size_t k = 0u; k < slen && w + 1u < sizeof(cleaned); k++) {
				cleaned[w++] = seg[k];
			}
		}
		seg = end;
	}
	cleaned[w] = '\0';
	size_t out_n = w < lim ? w : lim;
	memcpy(out, cleaned, out_n);
	out[out_n] = '\0';
}

static inline __attribute__((unused)) bool
rw_proc_wants_aa_login_delegates_align(const char *proc)
{
	if (proc == NULL || proc[0] == '\0') {
		return false;
	}
	return strcmp(proc, "accountsd") == 0 ||
	       strcmp(proc, "appleaccountd") == 0 ||
	       strcmp(proc, "Preferences") == 0;
}

static inline __attribute__((unused)) bool
rw_proc_wants_icloud_identity_align(const char *proc)
{
	if (proc == NULL || proc[0] == '\0') {
		return false;
	}
	return strcmp(proc, "accountsd") == 0 ||
	       strcmp(proc, "appleaccountd") == 0 ||
	       strcmp(proc, "Preferences") == 0 ||
	       strcmp(proc, "ind") == 0 ||
	       strcmp(proc, "familycircled") == 0 ||
	       strcmp(proc, "cloudd") == 0 ||
	       strcmp(proc, "com.apple.sbd") == 0 ||
	       strcmp(proc, "bird") == 0 ||
	       strcmp(proc, "cloudphotod") == 0 ||
	       strcmp(proc, "syncdefaultsd") == 0 ||
	       strcmp(proc, "dataaccessd") == 0 ||
	       strcmp(proc, "calaccessd") == 0 ||
	       strcmp(proc, "ProtectedCloudKeySyncing") == 0 ||
	       strcmp(proc, "cdpd") == 0 ||
	       strcmp(proc, "icloudmailagent") == 0 ||
	       strcmp(proc, "mstreamd") == 0;
}

static inline __attribute__((unused)) bool
rw_proc_is_dav_daemon(const char *proc)
{
	if (proc == NULL || proc[0] == '\0') {
		return false;
	}
	return strcmp(proc, "dataaccessd") == 0 ||
	       strcmp(proc, "calaccessd") == 0;
}

/*
 * Strict HTTPS-only matcher for *.icloud.com (and exact icloud.com).
 * Rejects non-HTTPS, credentials, control/whitespace, double dots, invalid DNS
 * labels, and lookalike suffixes like evilicloud.com or apple.com.
 */
static inline __attribute__((unused)) bool
rw_url_is_icloud_host(const char *url)
{
	if (url == NULL || url[0] == '\0') {
		return false;
	}
	static const char k_https[] = "https://";
	const size_t slen = sizeof(k_https) - 1u;
	for (size_t i = 0u; i < slen; i++) {
		if (url[i] == '\0' ||
		    rw_dd_ascii_tolower((unsigned char)url[i]) != (unsigned char)k_https[i]) {
			return false;
		}
	}
	const char *p = url + slen;
	size_t hlen = 0u;
	char host[128];
	while (p[hlen] != '\0' && p[hlen] != '/' && p[hlen] != '?' && p[hlen] != ':') {
		unsigned char c = (unsigned char)p[hlen];
		if (hlen + 1u >= sizeof(host)) {
			return false;
		}
		bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
		          (c >= '0' && c <= '9') || c == '.' || c == '-';
		if (!ok) {
			return false;
		}
		host[hlen++] = (char)rw_dd_ascii_tolower(c);
	}
	host[hlen] = '\0';
	if (hlen < 10u || host[0] == '.' || host[0] == '-' ||
	    host[hlen - 1u] == '.' || host[hlen - 1u] == '-') {
		return false;
	}
	for (size_t i = 1u; i < hlen; i++) {
		if (host[i] == '.' && host[i - 1u] == '.') {
			return false;
		}
	}
	const char *rest = p + hlen;
	if (rest[0] == ':') {
		if (strncmp(rest, ":443", 4u) != 0) {
			return false;
		}
		rest += 4;
	}
	if (rest[0] != '\0' && rest[0] != '/' && rest[0] != '?') {
		return false;
	}
	for (size_t i = 0u; rest[i] != '\0'; i++) {
		unsigned char c = (unsigned char)rest[i];
		if (i >= 2048u || c <= 0x20u || c >= 0x7fu || c == '\\' || c == '#') {
			return false;
		}
	}
	if (strcmp(host, "icloud.com") == 0) {
		return true;
	}
	static const char k_suf[] = ".icloud.com";
	const size_t suflen = sizeof(k_suf) - 1u;
	return hlen > suflen && strcmp(host + (hlen - suflen), k_suf) == 0;
}

/*
 * Strict HTTPS-only *.icloud.com matcher for CoreDAV daemons (dataaccessd /
 * calaccessd), where -[CoreDAVTask performCoreDAVTask] rewrites URLs via
 * CDVURLWithUser: into https://<percent-encoded-user>@pXX-contacts.icloud.com:443/...
 * Allows at most one '@' in the authority with a password-free RFC 3986 userinfo
 * (explicitly rejecting ':', second '@', empty userinfo, and lookalike hosts).
 */
static inline __attribute__((unused)) bool
rw_url_is_icloud_dav_host(const char *url)
{
	if (url == NULL || url[0] == '\0') {
		return false;
	}
	static const char k_https[] = "https://";
	const size_t slen = sizeof(k_https) - 1u;
	for (size_t i = 0u; i < slen; i++) {
		if (url[i] == '\0' ||
		    rw_dd_ascii_tolower((unsigned char)url[i]) != (unsigned char)k_https[i]) {
			return false;
		}
	}
	const char *p = url + slen;
	const char *at = NULL;
	size_t auth_len = 0u;
	while (p[auth_len] != '\0' && p[auth_len] != '/' && p[auth_len] != '?') {
		unsigned char c = (unsigned char)p[auth_len];
		if (auth_len >= 384u || c <= 0x20u || c >= 0x7fu || c == '\\' || c == '#') {
			return false;
		}
		if (c == '@') {
			if (at != NULL) {
				return false;
			}
			at = p + auth_len;
		}
		auth_len++;
	}
	if (at == NULL) {
		return rw_url_is_icloud_host(url);
	}
	size_t ulen = (size_t)(at - p);
	if (ulen == 0u || ulen > 256u) {
		return false;
	}
	for (size_t i = 0u; i < ulen; i++) {
		unsigned char c = (unsigned char)p[i];
		bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
		          (c >= '0' && c <= '9') || c == '.' || c == '-' ||
		          c == '_' || c == '~' || c == '%' || c == '+' ||
		          c == '!' || c == '$' || c == '&' || c == '\'' ||
		          c == '(' || c == ')' || c == '*' || c == ',' ||
		          c == ';' || c == '=';
		if (!ok) {
			return false;
		}
	}
	const char *after = at + 1;
	size_t after_len = strlen(after);
	if (after_len == 0u || after_len > 2040u) {
		return false;
	}
	char stripped[2064];
	memcpy(stripped, k_https, slen);
	memcpy(stripped + slen, after, after_len + 1u);
	return rw_url_is_icloud_host(stripped);
}

static inline __attribute__((unused)) bool
rw_url_is_icloud_host_for_proc(const char *proc, const char *url)
{
	if (rw_proc_is_dav_daemon(proc)) {
		return rw_url_is_icloud_dav_host(url);
	}
	return rw_url_is_icloud_host(url);
}

static inline __attribute__((unused)) bool
rw_url_is_aa_login_delegates(const char *url)
{
	if (url == NULL || url[0] == '\0') {
		return false;
	}
	size_t len = 0u;
	for (; url[len] != '\0'; len++) {
		unsigned char c = (unsigned char)url[len];
		if (len >= 2048u || c <= 0x20u || c >= 0x7fu || c == '\\' || c == '@' || c == '#') {
			return false;
		}
	}
	static const char k_pfx[] = "https://setup.icloud.com";
	const size_t plen = sizeof(k_pfx) - 1u;
	if (len < plen + 30u) {
		return false;
	}
	for (size_t i = 0u; i < plen; i++) {
		if (rw_dd_ascii_tolower((unsigned char)url[i]) != (unsigned char)k_pfx[i]) {
			return false;
		}
	}
	const char *p = url + plen;
	if (p[0] == ':' && p[1] == '4' && p[2] == '4' && p[3] == '3') {
		p += 4;
	}
	static const char k_path[] = "/setup/iosbuddy/loginDelegates";
	const size_t path_len = sizeof(k_path) - 1u;
	if (strncmp(p, k_path, path_len) != 0) {
		return false;
	}
	return p[path_len] == '\0' || p[path_len] == '?' || p[path_len] == '/';
}

static inline __attribute__((unused)) bool
rw_url_is_aa_signin_login(const char *url)
{
	if (url == NULL || url[0] == '\0') {
		return false;
	}
	size_t len = 0u;
	for (; url[len] != '\0'; len++) {
		unsigned char c = (unsigned char)url[len];
		if (len >= 2048u || c <= 0x20u || c >= 0x7fu || c == '\\' || c == '@' || c == '#') {
			return false;
		}
	}
	static const char k_pfx[] = "https://setup.icloud.com";
	const size_t plen = sizeof(k_pfx) - 1u;
	if (len < plen + 22u) {
		return false;
	}
	for (size_t i = 0u; i < plen; i++) {
		if (rw_dd_ascii_tolower((unsigned char)url[i]) != (unsigned char)k_pfx[i]) {
			return false;
		}
	}
	const char *p = url + plen;
	if (p[0] == ':' && p[1] == '4' && p[2] == '4' && p[3] == '3') {
		p += 4;
	}
	static const char k_path[] = "/setup/signin/v2/login";
	const size_t path_len = sizeof(k_path) - 1u;
	if (strncmp(p, k_path, path_len) != 0) {
		return false;
	}
	return p[path_len] == '\0' || p[path_len] == '?' || p[path_len] == '/';
}

static inline __attribute__((unused)) bool
rw_url_is_aa_login_or_create(const char *url)
{
	if (url == NULL || url[0] == '\0') {
		return false;
	}
	size_t len = 0u;
	for (; url[len] != '\0'; len++) {
		unsigned char c = (unsigned char)url[len];
		if (len >= 2048u || c <= 0x20u || c >= 0x7fu || c == '\\' || c == '@' || c == '#') {
			return false;
		}
	}
	static const char k_pfx[] = "https://setup.icloud.com";
	const size_t plen = sizeof(k_pfx) - 1u;
	if (len < plen + 29u) {
		return false;
	}
	for (size_t i = 0u; i < plen; i++) {
		if (rw_dd_ascii_tolower((unsigned char)url[i]) != (unsigned char)k_pfx[i]) {
			return false;
		}
	}
	const char *p = url + plen;
	if (p[0] == ':' && p[1] == '4' && p[2] == '4' && p[3] == '3') {
		p += 4;
	}
	static const char k_path[] = "/setup/login_or_create_account";
	const size_t path_len = sizeof(k_path) - 1u;
	if (strncmp(p, k_path, path_len) != 0) {
		return false;
	}
	return p[path_len] == '\0' || p[path_len] == '?' || p[path_len] == '/';
}

static inline __attribute__((unused)) bool
rw_url_is_aa_token_exchange(const char *url)
{
	return rw_url_is_aa_login_delegates(url) ||
	       rw_url_is_aa_signin_login(url) ||
	       rw_url_is_aa_login_or_create(url);
}

static inline __attribute__((unused)) const char *
rw_aa_login_safe_endpoint(const char *url)
{
	if (url == NULL || url[0] == '\0') {
		return "none";
	}
	static const char k_pfx[] = "https://setup.icloud.com/";
	const size_t plen = sizeof(k_pfx) - 1u;
	for (size_t i = 0u; i < plen; i++) {
		if (url[i] == '\0' ||
		    rw_dd_ascii_tolower((unsigned char)url[i]) != (unsigned char)k_pfx[i]) {
			return "other";
		}
	}
	const char *path = url + plen;
	if (strncmp(path, "setup/signin/v2/login", 21u) == 0 &&
	    (path[21] == '\0' || path[21] == '?' || path[21] == '/')) {
		return "signin_v2_login";
	}
	if (strncmp(path, "setup/iosbuddy/loginDelegates", 29u) == 0 &&
	    (path[29] == '\0' || path[29] == '?' || path[29] == '/')) {
		return "loginDelegates";
	}
	if (strncmp(path, "setup/login_or_create_account", 29u) == 0 &&
	    (path[29] == '\0' || path[29] == '?' || path[29] == '/')) {
		return "login_or_create";
	}
	if (strncmp(path, "setup/register/", 15u) == 0) {
		return "register";
	}
	return "other";
}

/*
 * Strict zero-PII diagnostic text sanitizer for AppleAccount HTTP error bodies/messages.
 * Replaces any email-like token ('@'), long digit run (>=7 digits), or long opaque
 * alnum/hex/base64 token (>=20 chars) with '*', collapses whitespace, and caps output.
 */
static inline __attribute__((unused)) void
rw_aa_sanitize_diag_text(const char *in, size_t in_len, char *out, size_t cap)
{
	if (out == NULL || cap == 0u) {
		return;
	}
	out[0] = '\0';
	if (in == NULL || in_len == 0u || cap < 2u) {
		return;
	}
	size_t w = 0u;
	size_t i = 0u;
	bool prev_sp = true;
	while (i < in_len && w + 1u < cap) {
		unsigned char c = (unsigned char)in[i];
		if (c == '\0') {
			break;
		}
		if (c <= 0x20u || c >= 0x7fu) {
			if (!prev_sp && w + 1u < cap) {
				out[w++] = ' ';
				prev_sp = true;
			}
			i++;
			continue;
		}
		/* Scan contiguous non-whitespace word to check for email / long ID / token */
		size_t ws = i;
		bool has_at = false;
		size_t max_dig = 0u;
		size_t cur_dig = 0u;
		size_t max_tok = 0u;
		size_t cur_tok = 0u;
		while (i < in_len) {
			unsigned char ch = (unsigned char)in[i];
			if (ch <= 0x20u || ch >= 0x7fu) {
				break;
			}
			if (ch == '@') {
				has_at = true;
			}
			if (ch >= '0' && ch <= '9') {
				cur_dig++;
				if (cur_dig > max_dig) {
					max_dig = cur_dig;
				}
			} else {
				cur_dig = 0u;
			}
			bool is_tok = (ch >= '0' && ch <= '9') ||
			    (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
			    ch == '+' || ch == '/' || ch == '=' || ch == '_' || ch == '-';
			if (is_tok) {
				cur_tok++;
				if (cur_tok > max_tok) {
					max_tok = cur_tok;
				}
			} else {
				cur_tok = 0u;
			}
			i++;
		}
		size_t wlen = i - ws;
		if (has_at || max_dig >= 7u || max_tok >= 20u) {
			if (w + 1u < cap) {
				out[w++] = '*';
				prev_sp = false;
			}
		} else {
			for (size_t k = 0u; k < wlen && w + 1u < cap; k++) {
				char ch = in[ws + k];
				if (ch == '<' || ch == '>' || ch == '"' || ch == '\'') {
					ch = ' ';
				}
				if (ch == ' ') {
					if (!prev_sp) {
						out[w++] = ' ';
						prev_sp = true;
					}
				} else {
					out[w++] = ch;
					prev_sp = false;
				}
			}
		}
	}
	while (w > 0u && out[w - 1u] == ' ') {
		w--;
	}
	out[w] = '\0';
}

/*
 * Irreversible 24-bit FNV-1a token fingerprint (6 hex chars) strictly for zero-PII
 * change/equality tracking across loginDelegates / signin/v2/login / cloudd / Quota.
 */
static inline __attribute__((unused)) uint32_t
rw_diag_fnv24(const char *s, size_t n)
{
	if (s == NULL || n == 0u) {
		return 0u;
	}
	uint32_t h = 2166136261u;
	for (size_t i = 0u; i < n; i++) {
		h ^= (uint8_t)s[i];
		h *= 16777619u;
	}
	h = (h ^ (h >> 24)) & 0x00ffffffu;
	return h == 0u ? 1u : h;
}

#define RW_AK_PUSH_CMD_LOGIN_CODE 100ULL /* 0x64: AKPushMessageCommandShowLoginCode -> ADIGenerateOTPCode */
#define RW_SELF_2FA_DISABLE_PATH  "/private/var/hakios_sapd/disable_self_2fa"

static inline __attribute__((unused)) bool
rw_ak_push_should_suppress_cmd_ex(bool anisette_enabled, bool self_2fa_enabled, uint64_t cmd)
{
	return anisette_enabled && !self_2fa_enabled && cmd == RW_AK_PUSH_CMD_LOGIN_CODE;
}

static inline __attribute__((unused)) bool
rw_ak_push_should_suppress_cmd(bool anisette_enabled, uint64_t cmd)
{
	return rw_ak_push_should_suppress_cmd_ex(anisette_enabled, false, cmd);
}

static inline __attribute__((unused)) bool
rw_ak_login_code_url_build(const char *base_url, char *out, size_t cap)
{
	if (out != NULL && cap > 0u) out[0] = '\0';
	if (base_url == NULL || out == NULL || cap < 32u) return false;
	if (strncmp(base_url, "http://", 7u) != 0) return false;
	const char *host = base_url + 7u;
	bool is_lb = false;
	if (strncmp(host, "127.0.0.1", 9u) == 0 &&
	    (host[9] == ':' || host[9] == '/' || host[9] == '\0')) {
		is_lb = true;
	} else if (strncmp(host, "localhost", 9u) == 0 &&
	    (host[9] == ':' || host[9] == '/' || host[9] == '\0')) {
		is_lb = true;
	} else if (strncmp(host, "[::1]", 5u) == 0 &&
	    (host[5] == ':' || host[5] == '/' || host[5] == '\0')) {
		is_lb = true;
	}
	if (!is_lb) return false;
	const char *path_start = strchr(host, '/');
	size_t prefix_len = path_start != NULL ? (size_t)(path_start - base_url) : strlen(base_url);
	static const char k_ep[] = "/login_code";
	const size_t ep_len = sizeof(k_ep) - 1u;
	if (prefix_len == 0u || prefix_len + ep_len + 1u > cap) return false;
	memcpy(out, base_url, prefix_len);
	memcpy(out + prefix_len, k_ep, ep_len + 1u);
	return true;
}

static inline __attribute__((unused)) bool
rw_ak_login_code_validate(int64_t raw_val, uint32_t *out_code)
{
	if (out_code != NULL) *out_code = 0u;
	if (raw_val < 0LL || raw_val > 999999LL) return false;
	if (out_code != NULL) *out_code = (uint32_t)raw_val;
	return true;
}

static inline __attribute__((unused)) bool
rw_url_is_gsa_grandslam(const char *url)
{
	if (url == NULL || url[0] == '\0') {
		return false;
	}
	size_t len = 0u;
	for (; url[len] != '\0'; len++) {
		unsigned char c = (unsigned char)url[len];
		if (len >= 2048u || c <= 0x20u || c >= 0x7fu || c == '\\' || c == '@' || c == '#') {
			return false;
		}
	}
	static const char k_scheme[] = "https://";
	static const char k_host[] = "gsa.apple.com";
	const size_t slen = sizeof(k_scheme) - 1u;
	const size_t hlen = sizeof(k_host) - 1u;
	if (len < slen + hlen + 10u) {
		return false;
	}
	for (size_t i = 0u; i < slen; i++) {
		if (rw_dd_ascii_tolower((unsigned char)url[i]) != (unsigned char)k_scheme[i]) {
			return false;
		}
	}
	const char *p = url + slen;
	for (size_t i = 0u; i < hlen; i++) {
		if (rw_dd_ascii_tolower((unsigned char)p[i]) != (unsigned char)k_host[i]) {
			return false;
		}
	}
	p += hlen;
	if (p[0] == ':' && p[1] == '4' && p[2] == '4' && p[3] == '3') {
		p += 4;
	}
	if (strncmp(p, "/grandslam", 10u) != 0) {
		return false;
	}
	return p[10] == '/' || p[10] == '?' || p[10] == '\0';
}

static inline __attribute__((unused)) bool
rw_gsa_prov_headers_valid(const char *ci, const char *did)
{
	if (ci == NULL || did == NULL || ci[0] == '\0' || did[0] == '\0') {
		return false;
	}
	size_t ci_len = 0u;
	for (; ci[ci_len] != '\0'; ci_len++) {
		unsigned char c = (unsigned char)ci[ci_len];
		if (ci_len >= 256u || c < 0x20u || c >= 0x7fu) {
			return false;
		}
	}
	if (strstr(ci, "<macOS;") != NULL) {
		return false;
	}
	size_t did_len = 0u;
	for (; did[did_len] != '\0'; did_len++) {
		unsigned char c = (unsigned char)did[did_len];
		if (did_len >= 128u || c <= 0x20u || c >= 0x7fu) {
			return false;
		}
	}
	return true;
}

static inline __attribute__((unused)) bool
rw_hdr_is_redwood_internal(const char *key)
{
	static const char k_pfx[] = "x-redwood-";
	if (key == NULL) {
		return false;
	}
	for (size_t i = 0u; i < sizeof(k_pfx) - 1u; i++) {
		if (key[i] == '\0' || rw_dd_ascii_tolower((unsigned char)key[i]) != (unsigned char)k_pfx[i]) {
			return false;
		}
	}
	return true;
}

static inline __attribute__((unused)) bool
rw_anisette_reprov_cooldown_allow(int64_t now_ms, int64_t last_ms, int64_t cooldown_ms)
{
	if (cooldown_ms <= 0LL || last_ms <= 0LL || now_ms < last_ms) {
		return true;
	}
	return (now_ms - last_ms) >= cooldown_ms;
}

static inline __attribute__((unused)) bool
rw_proc_wants_signout_hooks(const char *proc)
{
	if (proc == NULL || proc[0] == '\0') {
		return false;
	}
	return strcmp(proc, "Preferences") == 0 ||
	       strcmp(proc, "appleaccountd") == 0;
}

static inline __attribute__((unused)) bool
rw_acd_should_allow_remove_override(const char *acct_type, const char *err_domain, long err_code)
{
	if (acct_type == NULL || err_domain == NULL) {
		return false;
	}
	return strcmp(acct_type, "com.apple.account.AppleAccount") == 0 &&
	       strcmp(err_domain, "com.apple.accounts") == 0 &&
	       err_code == 17L;
}

static inline __attribute__((unused)) bool
rw_fp_should_auto_enroll(
    bool is_appstored,
    bool loopback,
    bool armed_marker_exists,
    uint64_t dsid,
    bool has_xtoken,
    uint64_t latched_done_dsid,
    uint64_t last_attempt_dsid,
    int64_t now_ms,
    int64_t last_attempt_ms)
{
	if (!is_appstored || !loopback || armed_marker_exists || dsid == 0ULL || !has_xtoken) {
		return false;
	}
	if (latched_done_dsid == dsid) {
		return false;
	}
	if (last_attempt_dsid == dsid && last_attempt_ms > 0LL &&
	    now_ms >= last_attempt_ms && (now_ms - last_attempt_ms) < 120000LL) {
		return false;
	}
	return true;
}

static inline __attribute__((unused)) bool
rw_store_valid_storefront_str(const char *sf)
{
	if (sf == NULL) {
		return false;
	}
	size_t n = strlen(sf);
	if (n < 6u || n > 32u) {
		return false;
	}
	if (!(sf[0] >= '0' && sf[0] <= '9')) {
		return false;
	}
	size_t digits = 0u;
	for (size_t i = 0u; i < n; i++) {
		unsigned char c = (unsigned char)sf[i];
		if (c >= '0' && c <= '9') {
			digits++;
		} else if (c != '-' && c != ',') {
			return false;
		}
	}
	return digits >= 6u;
}

/*
 * Normalize macOS/desktop storefront format suffixes (",13", ",12") returned by
 * /auth/v1/native/fast under mac-fast UA back to iOS (",29", or the same-country
 * existing iOS format suffix >= 26 if provided in old_sf). Prevents
 * 143480-2,29 <-> 143480-2,13 storefront ping-pong that invalidates AMSBag and
 * triggers AppStore mid-purchase bootstrap restarts.
 */
static inline __attribute__((unused)) bool
rw_store_normalize_ios_storefront(const char *new_sf, const char *old_sf, char *out, size_t cap)
{
	if (new_sf == NULL || out == NULL || cap < 16u) {
		return false;
	}
	size_t country_len = 0u;
	while (new_sf[country_len] >= '0' && new_sf[country_len] <= '9' && country_len < 8u) {
		country_len++;
	}
	if (country_len != 6u) {
		return false;
	}
	const char *comma = strchr(new_sf + country_len, ',');
	if (comma == NULL) {
		return false;
	}
	const char *p = new_sf + country_len;
	if (p < comma) {
		if (*p != '-') {
			return false;
		}
		p++;
		if (p == comma) {
			return false;
		}
		while (p < comma) {
			if (*p < '0' || *p > '9') {
				return false;
			}
			p++;
		}
	}
	const char *fmt_start = comma + 1;
	size_t fmt_len = 0u;
	while (fmt_start[fmt_len] >= '0' && fmt_start[fmt_len] <= '9' && fmt_len < 4u) {
		fmt_len++;
	}
	if (fmt_len != 2u) {
		return false;
	}
	const char *tail = fmt_start + fmt_len;
	if (*tail != '\0' && *tail != ' ' && *tail != '\t') {
		return false;
	}
	if (!((fmt_start[0] == '1' && fmt_start[1] == '3') ||
	      (fmt_start[0] == '1' && fmt_start[1] == '2') ||
	      (fmt_start[0] == '3' && fmt_start[1] == '2') ||
	      (fmt_start[0] == '3' && fmt_start[1] == '4'))) {
		return false;
	}
	char target_fmt[3] = { '2', '9', '\0' };
	if (old_sf != NULL && strncmp(old_sf, new_sf, 6u) == 0 &&
	    (old_sf[6] == '-' || old_sf[6] == ',')) {
		const char *oc = strchr(old_sf + 6u, ',');
		if (oc != NULL &&
		    oc[1] >= '0' && oc[1] <= '9' &&
		    oc[2] >= '0' && oc[2] <= '9' &&
		    (oc[3] == '\0' || oc[3] == ' ' || oc[3] == '\t')) {
			int ofmt = (oc[1] - '0') * 10 + (oc[2] - '0');
			if (ofmt >= 26 && ofmt <= 99) {
				target_fmt[0] = oc[1];
				target_fmt[1] = oc[2];
			}
		}
	}
	size_t prefix_len = (size_t)(comma - new_sf);
	size_t tail_len = strlen(tail);
	if (prefix_len + 1u + 2u + tail_len + 1u > cap) {
		return false;
	}
	memcpy(out, new_sf, prefix_len);
	out[prefix_len] = ',';
	out[prefix_len + 1u] = target_fmt[0];
	out[prefix_len + 2u] = target_fmt[1];
	memcpy(out + prefix_len + 3u, tail, tail_len + 1u);
	return true;
}

/*
 * Validate short-lived park guard JSON written by redwood_store_switch before
 * deactivating an active iTunesStore account for multi-region sign-in.
 */
static inline __attribute__((unused)) bool
rw_store_switch_park_guard_matches(const char *json, size_t len, const char *acct_id, int64_t now_unix)
{
	if (json == NULL || len < 20u || len > 512u || acct_id == NULL || now_unix <= 0LL) {
		return false;
	}
	size_t id_want = strlen(acct_id);
	if (id_want < 8u || id_want > 64u) {
		return false;
	}
	for (size_t i = 0u; i < id_want; i++) {
		unsigned char c = (unsigned char)acct_id[i];
		bool ok = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
		    (c >= 'a' && c <= 'z') || c == '-';
		if (!ok) {
			return false;
		}
	}
	char buf[520];
	memcpy(buf, json, len);
	buf[len] = '\0';

	const char *id_key = strstr(buf, "\"id\":\"");
	if (id_key == NULL) {
		return false;
	}
	const char *id_val = id_key + 6;
	const char *id_end = strchr(id_val, '"');
	if (id_end == NULL || (size_t)(id_end - id_val) != id_want ||
	    memcmp(id_val, acct_id, id_want) != 0) {
		return false;
	}
	const char *exp_key = strstr(buf, "\"expires\":");
	if (exp_key == NULL) {
		return false;
	}
	const char *p = exp_key + 10;
	while (*p == ' ' || *p == '\t') {
		p++;
	}
	if (!(*p >= '0' && *p <= '9')) {
		return false;
	}
	uint64_t exp_u = 0ULL;
	size_t digits = 0u;
	while (*p >= '0' && *p <= '9') {
		if (digits >= 18u) {
			return false;
		}
		exp_u = exp_u * 10ULL + (uint64_t)(*p - '0');
		digits++;
		p++;
	}
	int64_t exp_val = (int64_t)exp_u;
	if (exp_val <= 0LL) {
		return false;
	}
	if (now_unix > exp_val || (exp_val - now_unix) > 30LL) {
		return false;
	}
	return true;
}

/*
 * v7 Anisette loopback reliability & non-SEP no-orig-fallback helpers:
 *   - Strict parser for http://127.0.0.1:<port>[/path[?query]] and http://localhost:<port>[/path[?query]]
 *     used by the direct POSIX loopback HTTP/1.1 client (zero CFNetwork/NWPath -1009 / proxy interference).
 *   - Bounded HTTP/1.1 response parser (status line + optional Content-Length, rejects Transfer-Encoding).
 *   - Boot-aware connect retry (25x200ms=5s on background queue, 3x100ms on main thread) + short
 *     loopback backoff (500..2000ms vs 2000..16000ms remote) + 25s last-good fallback cache.
 *   - Strict no-orig-fallback guard: when anisette_url.txt is configured on non-SEP NX789J,
 *     NEVER fall back to hardware AKADIProxy (which always emits -45017 -> -8025 -> -8001 -> RenewCredentials).
 */
static inline __attribute__((unused)) bool
rw_anisette_parse_loopback_url(const char *url, uint16_t *port_out, char *path_out, size_t path_cap)
{
	if (port_out != NULL) *port_out = 0u;
	if (path_out != NULL && path_cap > 0u) path_out[0] = '\0';
	if (url == NULL || port_out == NULL || path_out == NULL || path_cap < 2u) {
		return false;
	}
	static const char k_http[] = "http://";
	for (size_t i = 0u; i < 7u; i++) {
		if (url[i] == '\0' || rw_dd_ascii_tolower((unsigned char)url[i]) != (unsigned char)k_http[i]) {
			return false;
		}
	}
	const char *p = url + 7;
	static const char k_ip[] = "127.0.0.1:";
	static const char k_lh[] = "localhost:";
	bool matched = false;
	if (strncmp(p, k_ip, 10u) == 0) {
		p += 10;
		matched = true;
	} else {
		bool eq = true;
		for (size_t i = 0u; i < 10u; i++) {
			if (p[i] == '\0' || rw_dd_ascii_tolower((unsigned char)p[i]) != (unsigned char)k_lh[i]) {
				eq = false;
				break;
			}
		}
		if (eq) {
			p += 10;
			matched = true;
		}
	}
	if (!matched) {
		return false;
	}
	uint32_t port = 0u;
	size_t pdig = 0u;
	while (*p >= '0' && *p <= '9') {
		if (pdig >= 5u) {
			return false;
		}
		port = port * 10u + (uint32_t)(*p - '0');
		pdig++;
		p++;
	}
	if (pdig == 0u || port == 0u || port > 65535u) {
		return false;
	}
	if (*p == '\0') {
		*port_out = (uint16_t)port;
		path_out[0] = '/';
		path_out[1] = '\0';
		return true;
	}
	if (*p != '/') {
		return false;
	}
	size_t plen = 0u;
	while (p[plen] != '\0') {
		unsigned char c = (unsigned char)p[plen];
		if (c <= 0x20u || c >= 0x7fu || c == '#' || c == '\\' || plen + 1u >= path_cap) {
			return false;
		}
		path_out[plen] = (char)c;
		plen++;
	}
	path_out[plen] = '\0';
	*port_out = (uint16_t)port;
	return true;
}

static inline __attribute__((unused)) bool
rw_http1_parse_response(const uint8_t *buf, size_t len, long *status_out,
    size_t *body_off_out, size_t *body_len_out)
{
	if (status_out != NULL) *status_out = 0L;
	if (body_off_out != NULL) *body_off_out = 0u;
	if (body_len_out != NULL) *body_len_out = 0u;
	if (buf == NULL || len < 16u) {
		return false;
	}
	size_t hdr_end = 0u;
	for (size_t i = 0u; i + 3u < len; i++) {
		if (buf[i] == '\r' && buf[i + 1u] == '\n' &&
		    buf[i + 2u] == '\r' && buf[i + 3u] == '\n') {
			hdr_end = i + 4u;
			break;
		}
	}
	if (hdr_end < 16u) {
		return false;
	}
	/* Parse HTTP/1.0 or HTTP/1.1 status line */
	if (memcmp(buf, "HTTP/1.", 7u) != 0 || (buf[7] != '0' && buf[7] != '1') || buf[8] != ' ') {
		return false;
	}
	size_t i = 9u;
	while (i < hdr_end && buf[i] == ' ') i++;
	if (i + 3u > hdr_end) {
		return false;
	}
	long code = 0L;
	for (size_t k = 0u; k < 3u; k++) {
		uint8_t c = buf[i + k];
		if (c < '0' || c > '9') {
			return false;
		}
		code = code * 10L + (long)(c - '0');
	}
	if (code < 100L || code > 599L) {
		return false;
	}
	if (i + 3u < hdr_end && buf[i + 3u] != ' ' && buf[i + 3u] != '\r' && buf[i + 3u] != '\n') {
		return false;
	}

	/* Scan header lines for Content-Length and reject Transfer-Encoding */
	bool has_cl = false;
	size_t cl_val = 0u;
	size_t pos = 0u;
	while (pos + 1u < hdr_end && !(buf[pos] == '\r' && buf[pos + 1u] == '\n')) {
		pos++;
	}
	if (pos + 2u > hdr_end) {
		return false;
	}
	pos += 2u;
	while (pos < hdr_end) {
		size_t ls = pos;
		while (pos + 1u < hdr_end && !(buf[pos] == '\r' && buf[pos + 1u] == '\n')) {
			pos++;
		}
		size_t llen = pos - ls;
		if (pos + 2u <= hdr_end) pos += 2u;
		else break;
		if (llen == 0u) break;

		if (llen >= 18u) {
			static const char k_te[] = "transfer-encoding:";
			bool is_te = true;
			for (size_t k = 0u; k < 18u; k++) {
				if (rw_dd_ascii_tolower(buf[ls + k]) != (unsigned char)k_te[k]) {
					is_te = false;
					break;
				}
			}
			if (is_te) {
				return false;
			}
		}
		if (llen >= 15u) {
			static const char k_cl[] = "content-length:";
			bool is_cl = true;
			for (size_t k = 0u; k < 15u; k++) {
				if (rw_dd_ascii_tolower(buf[ls + k]) != (unsigned char)k_cl[k]) {
					is_cl = false;
					break;
				}
			}
			if (is_cl) {
				size_t vp = ls + 15u;
				size_t ve = ls + llen;
				while (vp < ve && (buf[vp] == ' ' || buf[vp] == '\t')) vp++;
				while (ve > vp && (buf[ve - 1u] == ' ' || buf[ve - 1u] == '\t')) ve--;
				if (vp == ve) {
					return false;
				}
				uint64_t val = 0ULL;
				for (size_t k = vp; k < ve; k++) {
					if (buf[k] < '0' || buf[k] > '9') {
						return false;
					}
					uint64_t d = (uint64_t)(buf[k] - '0');
					if (val > (UINT64_MAX - d) / 10ULL) {
						return false;
					}
					val = val * 10ULL + d;
				}
				if (val > (uint64_t)(len - hdr_end)) {
					return false;
				}
				if (has_cl && cl_val != (size_t)val) {
					return false;
				}
				has_cl = true;
				cl_val = (size_t)val;
			}
		}
	}
	size_t rem = len - hdr_end;
	size_t blen = has_cl ? cl_val : rem;
	if (status_out != NULL) *status_out = code;
	if (body_off_out != NULL) *body_off_out = hdr_end;
	if (body_len_out != NULL) *body_len_out = blen;
	return true;
}

static inline __attribute__((unused)) bool
rw_anisette_should_retry_connect_ex(bool is_loopback, long status, int attempt, bool is_main_thread)
{
	if (!is_loopback || status != 0L || attempt < 0) {
		return false;
	}
	int max_retries = is_main_thread ? 3 : 25;
	return attempt < max_retries;
}

static inline __attribute__((unused)) void
rw_anisette_backoff_bounds(bool is_loopback, int64_t *base_ms_out, int64_t *max_ms_out)
{
	if (base_ms_out != NULL) *base_ms_out = is_loopback ? 500LL : 2000LL;
	if (max_ms_out != NULL) *max_ms_out = is_loopback ? 2000LL : 16000LL;
}

static inline __attribute__((unused)) bool
rw_anisette_should_fallback_to_orig(bool anisette_configured)
{
	return !anisette_configured;
}

static inline __attribute__((unused)) bool
rw_anisette_fallback_cache_usable(int64_t cached_at_ms, int64_t now_ms, int64_t max_age_ms)
{
	return cached_at_ms > 0LL && max_age_ms > 0LL &&
	       now_ms >= cached_at_ms && (now_ms - cached_at_ms) < max_age_ms;
}

/*
 * P2-8: identityservicesd zero-VM iMessage compatibility helpers (strictly g_is_identityservicesd):
 *   - Replaces SEP-only SecKeyP256Private keygen/load with software EC-P256 (97-byte X9.63
 *     privateKeyBlob satisfying CoreCrypto compact-point Y <= (p-1)/2) so NGM signing,
 *     prekey signing, ECDH key agreement, PQ3 Tetra registration, and Keychain reload all work.
 *   - Bridges IDSValidationQueue validation-data to local redwood_nacd (op="ids-validation")
 *     and aligns IDSRegistrationMessage hardware/os/software/deviceName/privateDeviceData +
 *     User-Agent to the Mac14,2 / macOS,27.0.1,26A434 identity that signed NAC & Albert APNs.
 *   - Disables Pisco / SEP BAA signing in identityservicesd when the loopback NAC bridge is armed.
 */
#define RW_IDS_VALIDATION_MIN_BYTES     32u
#define RW_IDS_VALIDATION_MAX_BYTES     8192u
#define RW_IDS_P256_X963_PRIV_BYTES     97u
#define RW_IDS_DEFAULT_HW_MODEL         "Mac14,2"
#define RW_IDS_DEFAULT_OS_VERSION       "macOS,27.0.1,26A434"
#define RW_IDS_DEFAULT_SW_VERSION       "26A434"
#define RW_IDS_DEFAULT_OS_PROD_VERSION  "27.0.1"
#define RW_IDS_DEFAULT_DEVICE_NAME      "MacBook Air"
#define RW_IDS_DEFAULT_UA_STR           "[macOS,27.0.1,26A434,Mac14,2]"
#define RW_IDS_PREWARM_COOLDOWN_MS      60000LL

static inline __attribute__((unused)) bool
rw_proc_is_identityservicesd_only(const char *proc)
{
	return proc != NULL && strcmp(proc, "identityservicesd") == 0;
}

static inline __attribute__((unused)) bool
rw_ids_should_use_sw_p256(bool is_ids)
{
	return is_ids;
}

/*
 * Software EC-P256 X9.63 private key external representation:
 *   byte[0]      = 0x04 (uncompressed point)
 *   byte[1..32]  = X (32B big-endian)
 *   byte[33..64] = Y (32B big-endian)
 *   byte[65..96] = d (32B big-endian private scalar)
 * CoreCrypto compact point (ccec_compact_export_pub / SecKeyP256Private):
 *   Y <= (p - 1) / 2, where p = 2^256 - 2^224 + 2^192 + 2^96 - 1.
 */
static inline __attribute__((unused)) bool
rw_ids_p256_x963_is_sw_priv_blob(const uint8_t *buf, size_t len)
{
	return buf != NULL && len == RW_IDS_P256_X963_PRIV_BYTES && buf[0] == 0x04u;
}

static inline __attribute__((unused)) bool
rw_ids_p256_x963_is_compact(const uint8_t *buf, size_t len)
{
	if (!rw_ids_p256_x963_is_sw_priv_blob(buf, len)) {
		return false;
	}
	static const uint8_t k_p256_half_p[32] = {
		0x7fu, 0xffu, 0xffu, 0xffu, 0x80u, 0x00u, 0x00u, 0x00u,
		0x80u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
		0x00u, 0x00u, 0x00u, 0x00u, 0x7fu, 0xffu, 0xffu, 0xffu,
		0xffu, 0xffu, 0xffu, 0xffu, 0xffu, 0xffu, 0xffu, 0xffu,
	};
	return memcmp(buf + 33u, k_p256_half_p, 32u) <= 0;
}

static inline __attribute__((unused)) bool
rw_ids_uuid_str_valid(const char *s)
{
	if (s == NULL) {
		return false;
	}
	for (size_t i = 0u; i < 36u; i++) {
		char c = s[i];
		if (c == '\0') {
			return false;
		}
		if (i == 8u || i == 13u || i == 18u || i == 23u) {
			if (c != '-') {
				return false;
			}
		} else {
			bool is_hex = (c >= '0' && c <= '9') ||
			              (c >= 'a' && c <= 'f') ||
			              (c >= 'A' && c <= 'F');
			if (!is_hex) {
				return false;
			}
		}
	}
	return s[36] == '\0';
}

static inline __attribute__((unused)) bool
rw_ids_device_name_needs_align(const char *name)
{
	if (name == NULL || name[0] == '\0') {
		return true;
	}
	for (size_t i = 0u; name[i] != '\0'; i++) {
		char c0 = name[i];
		if ((c0 == 'i' || c0 == 'I') && name[i + 1u] != '\0') {
			char c1 = name[i + 1u];
			if (c1 == 'p' || c1 == 'P') {
				if ((name[i + 2u] == 'h' || name[i + 2u] == 'H') &&
				    (name[i + 3u] == 'o' || name[i + 3u] == 'O') &&
				    (name[i + 4u] == 'n' || name[i + 4u] == 'N') &&
				    (name[i + 5u] == 'e' || name[i + 5u] == 'E')) {
					return true;
				}
				if ((name[i + 2u] == 'a' || name[i + 2u] == 'A') &&
				    (name[i + 3u] == 'd' || name[i + 3u] == 'D')) {
					return true;
				}
			}
		}
	}
	return false;
}

static inline __attribute__((unused)) const char *
rw_ids_uri_scheme_tag(const char *uri)
{
	if (uri == NULL || uri[0] == '\0') {
		return "none";
	}
	if (strncmp(uri, "mailto:", 7u) == 0) {
		return "mailto";
	}
	if (strncmp(uri, "tel:", 4u) == 0) {
		return "tel";
	}
	return "other";
}

/*
 * Strictly zero-PII diagnostic sanitizer for Apple IDS server response text/alerts:
 * drops emails, URLs, tokens/codes (>=4 consecutive digits or digit-hyphen groups),
 * and non-ASCII/control chars so logs can never leak PII or customer codes.
 */
static inline __attribute__((unused)) void
rw_ids_sanitize_diag_text(const char *in, char *out, size_t cap)
{
	if (out == NULL || cap == 0u) {
		return;
	}
	out[0] = '\0';
	if (in == NULL || in[0] == '\0' || cap < 2u) {
		return;
	}
	size_t w = 0u;
	size_t i = 0u;
	while (in[i] != '\0' && w + 1u < cap) {
		unsigned char c = (unsigned char)in[i];
		if (c <= 0x20u || c >= 0x7fu) {
			if (w > 0u && out[w - 1u] != ' ') {
				out[w++] = ' ';
			}
			i++;
			continue;
		}
		/* Consume one whitespace-delimited token and inspect for PII/URL/codes */
		size_t ts = i;
		bool has_at = false;
		bool has_url = false;
		size_t digits = 0u;
		while (in[i] != '\0' && (unsigned char)in[i] > 0x20u && (unsigned char)in[i] < 0x7fu) {
			char tc = in[i];
			if (tc == '@') {
				has_at = true;
			}
			if (tc >= '0' && tc <= '9') {
				digits++;
			}
			if (tc == ':' && in[i + 1u] == '/' && in[i + 2u] == '/') {
				has_url = true;
			}
			i++;
		}
		size_t tlen = i - ts;
		if (has_at || has_url || digits >= 4u) {
			const char *rep = has_at ? "<EMAIL>" : (has_url ? "<URL>" : "<NUM>");
			for (size_t r = 0u; rep[r] != '\0' && w + 1u < cap; r++) {
				out[w++] = rep[r];
			}
		} else {
			for (size_t k = 0u; k < tlen && w + 1u < cap; k++) {
				char tc = in[ts + k];
				if (tc == '"' || tc == '\'' || tc == '\\' || tc == ';' || tc == '=') {
					continue;
				}
				out[w++] = tc;
			}
		}
	}
	while (w > 0u && out[w - 1u] == ' ') {
		w--;
	}
	out[w] = '\0';
}

static inline __attribute__((unused)) bool
rw_ids_should_disable_pisco_baa(bool is_ids, bool bridge_enabled)
{
	return is_ids && bridge_enabled;
}

static inline __attribute__((unused)) bool
rw_ids_should_bridge_validation(
    bool is_ids,
    bool bridge_enabled,
    bool cb_open,
    bool has_msg,
    bool responds_set_val)
{
	if (!is_ids || !bridge_enabled || cb_open) {
		return false;
	}
	if (has_msg && !responds_set_val) {
		return false;
	}
	return true;
}

static inline __attribute__((unused)) bool
rw_ids_validation_len_valid(size_t len)
{
	return len >= RW_IDS_VALIDATION_MIN_BYTES && len <= RW_IDS_VALIDATION_MAX_BYTES;
}

static inline __attribute__((unused)) bool
rw_ids_meta_field_safe(const char *s, size_t max_len)
{
	if (s == NULL || s[0] == '\0' || max_len == 0u) {
		return false;
	}
	size_t n = 0u;
	for (; s[n] != '\0'; n++) {
		unsigned char c = (unsigned char)s[n];
		if (n >= max_len || c < 0x20u || c >= 0x7fu) {
			return false;
		}
		if (c == '[' || c == ']' || c == '"' || c == '\'' || c == '\\' || c == ';' || c == '@') {
			return false;
		}
	}
	return n > 0u;
}

static inline __attribute__((unused)) bool
rw_ids_format_user_agent_string(const char *os_version, const char *hw_model, char *out, size_t cap)
{
	if (out != NULL && cap > 0u) {
		out[0] = '\0';
	}
	if (out == NULL || cap < 8u ||
	    !rw_ids_meta_field_safe(os_version, 64u) ||
	    !rw_ids_meta_field_safe(hw_model, 32u)) {
		return false;
	}
	int n = snprintf(out, cap, "[%s,%s]", os_version, hw_model);
	if (n <= 0 || (size_t)n >= cap) {
		out[0] = '\0';
		return false;
	}
	return true;
}

static inline __attribute__((unused)) bool
rw_ids_image_wants_rehook(const char *base)
{
	if (base == NULL || base[0] == '\0') {
		return false;
	}
	return strcmp(base, "MessageProtection") == 0 ||
	       strcmp(base, "FTServices") == 0 ||
	       strcmp(base, "IDSFoundation") == 0;
}

/*
 * P2-8c: PQ3/Tetra non-SEP SecKeyCreateWithData / SecKeyCopyAttributes helpers
 * (strictly scoped to g_is_identityservicesd):
 *   - 23G90 MessageProtection TetraECDHKey (0x231330ce0) takes its non-CryptoKit-SEP
 *     fallback when SecureEnclave.isAvailable == false, calling SecKeyCreateWithData
 *     with kSecAttrTokenID="com.apple.setoken:aks" and "toid"=keyData on the 97B X9.63
 *     software EC-P256 private key generated by SecKeyP256Private.
 *   - TetraECDHKey persistence (0x231344828) calls SecKeyCopyAttributes(secKey) and
 *     traps (brk #1) if "toid" (kSecAttrTokenOID) is absent. Synthesizing "toid" from
 *     SecKeyCopyExternalRepresentation ONLY for callers inside MessageProtection.__TEXT
 *     leaves Security.framework's 23 internal SecKeyCopyAttributes callers untouched.
 */
static inline __attribute__((unused)) bool
rw_ids_is_setoken_id(const char *token_id)
{
	static const char k_setoken[] = "com.apple.setoken";
	if (token_id == NULL) {
		return false;
	}
	if (strcmp(token_id, k_setoken) == 0) {
		return true;
	}
	return strncmp(token_id, "com.apple.setoken:", 18u) == 0 && token_id[18] != '\0';
}

static inline __attribute__((unused)) bool
rw_ids_should_sw_import_seckey(bool is_ids, const char *token_id,
    const uint8_t *key_data, size_t key_len,
    const uint8_t *toid_data, size_t toid_len,
    bool *use_toid_out)
{
	if (use_toid_out != NULL) {
		*use_toid_out = false;
	}
	if (!is_ids || !rw_ids_is_setoken_id(token_id)) {
		return false;
	}
	if (rw_ids_p256_x963_is_sw_priv_blob(key_data, key_len)) {
		return true;
	}
	if (rw_ids_p256_x963_is_sw_priv_blob(toid_data, toid_len)) {
		if (use_toid_out != NULL) {
			*use_toid_out = true;
		}
		return true;
	}
	return false;
}

static inline __attribute__((unused)) bool
rw_ids_addr_in_range(uintptr_t addr, uintptr_t start, uintptr_t end)
{
	return start != (uintptr_t)0u && end > start && addr >= start && addr < end;
}

static inline __attribute__((unused)) bool
rw_ids_should_synthesize_toid_attr(bool is_ids, uintptr_t ret_addr,
    uintptr_t mp_start, uintptr_t mp_end,
    bool has_toid, bool has_token_id, bool is_ec_p256_priv)
{
	return is_ids &&
	       rw_ids_addr_in_range(ret_addr, mp_start, mp_end) &&
	       !has_toid && !has_token_id && is_ec_p256_priv;
}

/*
 * P2-8d: PNR validation-mode arbiter override & zero-PII diagnostics (identityservicesd only).
 *   - Default is RW_IDS_PNR_MODE_PASSTHROUGH (0): preserves stock Apple id-preflight so
 *     carriers whose entitlement servers reject getPhoneNumber (e.g. China Unicom 46001
 *     es.10010.com -> 6002 STATUS_DISALLOWED_ACTION) are never trapped in a 30-minute
 *     background ENT timeout loop when Cellular Data is OFF.
 *   - Opt-in override file /private/var/hakios_sapd/ids_pnr_mode.txt (uid=0, non-group/world
 *     writable, <=64 B): absent/empty/comment -> 0 (stock passthrough); "4"/"smsless"/"ent"/
 *     "entitlement" -> 4 (SMSLess short-circuit for carriers that grant TS.43 getPhoneNumber);
 *     "1"/"preflight" -> 1; "3" -> 3; "0"/"off"/"stock"/"default"/"passthrough"/invalid -> 0.
 */
#define RW_IDS_PNR_MODE_PATH          "/private/var/hakios_sapd/ids_pnr_mode.txt"
#define RW_IDS_PNR_MODE_MAX_BYTES     64LL
#define RW_IDS_PNR_MODE_CACHE_TTL_MS  5000LL
#define RW_IDS_PNR_MODE_PASSTHROUGH   0L
#define RW_IDS_PNR_MODE_PREFLIGHT     1L
#define RW_IDS_PNR_MODE_SMSLESS       4L

static inline __attribute__((unused)) bool
rw_ids_pnr_mode_validate_stat(uint32_t st_mode, uint32_t st_uid, int64_t st_size)
{
	if ((st_mode & RW_POSIX_MODE_IFMT) != RW_POSIX_MODE_IFREG) {
		return false;
	}
	if (st_uid != 0u) {
		return false;
	}
	if ((st_mode & (RW_POSIX_MODE_IWGRP | RW_POSIX_MODE_IWOTH)) != 0u) {
		return false;
	}
	if (st_size < 0LL || st_size > RW_IDS_PNR_MODE_MAX_BYTES) {
		return false;
	}
	return true;
}

static inline __attribute__((unused)) long
rw_ids_pnr_mode_parse(const char *raw, size_t len)
{
	if (raw == NULL || len == 0u) {
		return RW_IDS_PNR_MODE_PASSTHROUGH;
	}
	size_t s = 0u;
	while (s < len && (raw[s] == ' ' || raw[s] == '\t' || raw[s] == '\r' || raw[s] == '\n')) {
		s++;
	}
	if (s >= len || raw[s] == '#') {
		return RW_IDS_PNR_MODE_PASSTHROUGH;
	}
	size_t e = s;
	while (e < len && raw[e] != '\r' && raw[e] != '\n' && raw[e] != ' ' && raw[e] != '\t' && raw[e] != '#') {
		e++;
	}
	size_t tlen = e - s;
	if (tlen == 0u || tlen > 15u) {
		return RW_IDS_PNR_MODE_PASSTHROUGH;
	}
	char tok[16];
	for (size_t i = 0u; i < tlen; i++) {
		unsigned char c = (unsigned char)raw[s + i];
		if (c == '\0') {
			return RW_IDS_PNR_MODE_PASSTHROUGH;
		}
		tok[i] = (c >= 'A' && c <= 'Z') ? (char)(c + ('a' - 'A')) : (char)c;
	}
	tok[tlen] = '\0';
	if (strcmp(tok, "0") == 0 || strcmp(tok, "off") == 0 ||
	    strcmp(tok, "stock") == 0 || strcmp(tok, "default") == 0 ||
	    strcmp(tok, "passthrough") == 0) {
		return RW_IDS_PNR_MODE_PASSTHROUGH;
	}
	if (strcmp(tok, "1") == 0 || strcmp(tok, "preflight") == 0) {
		return RW_IDS_PNR_MODE_PREFLIGHT;
	}
	if (strcmp(tok, "3") == 0) {
		return 3L;
	}
	if (strcmp(tok, "4") == 0 || strcmp(tok, "smsless") == 0 ||
	    strcmp(tok, "ent") == 0 || strcmp(tok, "entitlement") == 0) {
		return RW_IDS_PNR_MODE_SMSLESS;
	}
	return RW_IDS_PNR_MODE_PASSTHROUGH;
}

static inline __attribute__((unused)) long
rw_ids_pnr_resolve_validation_mode(bool is_ids, long configured_mode, long orig_mode)
{
	if (!is_ids) {
		return orig_mode;
	}
	if (configured_mode == RW_IDS_PNR_MODE_PREFLIGHT ||
	    configured_mode == 3L ||
	    configured_mode == RW_IDS_PNR_MODE_SMSLESS) {
		return configured_mode;
	}
	return orig_mode;
}

/*
 * Store FairPlay device-type ("dt:1") process & mode scope:
 * Native iOS /auth/v1/native/fast and MZBuy MUST NOT inject "(dt:1)" into AMSUserAgent/SSDevice:
 * - In appstored, "(dt:1)" triggers MZBuy AMSErrorDomain Code=305 ("Fairplay 故障").
 * - In accountsd default mode ("fast"), "(dt:1)" makes Apple return macOS ",13" storefront and
 *   "mz_at0_fr" instead of refreshing iOS "mz_at0-<pod>", causing MZBuy failureType=2071
 *   (BadPasswordToken_message).
 * Only emit "(dt:1)" in accountsd when an administrator explicitly opts into "mac-fast" mode.
 */
static inline __attribute__((unused)) bool
rw_store_fp_devtype_wants_dt1(bool is_accountsd, bool anisette_configured, bool is_mac_fast_mode)
{
	return is_accountsd && anisette_configured && is_mac_fast_mode;
}

/*
 * Multi-region FairPlay auto-enroll per-DSID latch:
 * appstored (uid=501) cannot inspect root-only /private/var/hakios/fairplay/, so it must NOT
 * block 2nd-region accounts on the global .rw_fpdec_armed file. Instead, appstored latches
 * completed DSIDs in an 8-slot set and lets redwood_anisetted authoritatively gate per-DSID.
 */
static inline __attribute__((unused)) bool
rw_fp_dsid_set_contains(const uint64_t *slots, size_t cap, uint64_t dsid)
{
	if (slots == NULL || cap == 0u || dsid == 0ULL) {
		return false;
	}
	for (size_t i = 0u; i < cap; i++) {
		if (slots[i] == dsid) {
			return true;
		}
	}
	return false;
}

static inline __attribute__((unused)) bool
rw_fp_dsid_set_add(uint64_t *slots, size_t cap, uint64_t dsid)
{
	if (slots == NULL || cap == 0u || dsid == 0ULL) {
		return false;
	}
	for (size_t i = 0u; i < cap; i++) {
		if (slots[i] == dsid) {
			return true;
		}
	}
	for (size_t i = 0u; i < cap; i++) {
		if (slots[i] == 0ULL) {
			slots[i] = dsid;
			return true;
		}
	}
	for (size_t i = 1u; i < cap; i++) {
		slots[i - 1u] = slots[i];
	}
	slots[cap - 1u] = dsid;
	return true;
}

static inline __attribute__((unused)) bool
rw_fp_should_auto_enroll_per_dsid(
    bool is_appstored,
    bool loopback,
    uint64_t dsid,
    bool has_xtoken,
    const uint64_t *done_slots,
    size_t done_cap,
    uint64_t last_attempt_dsid,
    int64_t now_ms,
    int64_t last_attempt_ms)
{
	if (!is_appstored || !loopback || dsid == 0ULL || !has_xtoken) {
		return false;
	}
	if (rw_fp_dsid_set_contains(done_slots, done_cap, dsid)) {
		return false;
	}
	if (last_attempt_dsid == dsid && last_attempt_ms > 0LL &&
	    now_ms >= last_attempt_ms && (now_ms - last_attempt_ms) < 120000LL) {
		return false;
	}
	return true;
}
/* END RW_V54_AUTH_LOGIC */

#define RW_STORE_CONSOLE_LOG_PRIMARY "/private/var/tmp/store_console.log"
#define RW_STORE_CONSOLE_LOG_FALLBACK "/private/var/mobile/Library/Caches/com.apple.appstored/redwood_store.log"

static int64_t
rw_store_log_get_boot_sec(void)
{
	int mib[2] = { CTL_KERN, KERN_BOOTTIME };
	struct timeval bt;
	size_t sz = sizeof(bt);
	memset(&bt, 0, sizeof(bt));
	if (sysctl(mib, 2, &bt, &sz, NULL, 0) == 0 && bt.tv_sec > 0) {
		return (int64_t)bt.tv_sec;
	}
	return 0;
}

static int
rw_open_retry(const char *path, int flags, mode_t mode)
{
	int fd;
	do {
		fd = open(path, flags, mode);
	} while (fd < 0 && errno == EINTR);
	return fd;
}

static void
rw_store_log_reset_on_boot(void)
{
	if (!g_is_appstored) {
		return;
	}
	static const char *const k_paths[2] = {
		RW_STORE_CONSOLE_LOG_PRIMARY,
		RW_STORE_CONSOLE_LOG_FALLBACK,
	};
	int64_t boot_sec = rw_store_log_get_boot_sec();
	for (size_t i = 0u; i < 2u; i++) {
		/* Open without O_TRUNC first, validate regular file via fstat(fd), then ftruncate(fd, 0). */
		int fd = rw_open_retry(k_paths[i],
		    O_WRONLY | O_CREAT | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0644);
		if (fd >= 0) {
			struct stat fst;
			bool ok = (fstat(fd, &fst) == 0 && S_ISREG(fst.st_mode));
			if (ok) {
				size_t cur_sz = (fst.st_size > 0) ? (size_t)fst.st_size : 0u;
				bool need_trunc = rw_store_log_should_reset_on_init(true,
				    (int64_t)fst.st_mtime, boot_sec, cur_sz, RW_STORE_LOG_MAX_BYTES);
				if (need_trunc) {
					(void)ftruncate(fd, 0);
				}
			}
			close(fd);
			if (ok) {
				return;
			}
		}
	}
}

static pthread_mutex_t g_store_log_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_boot_summary_mu = PTHREAD_MUTEX_INITIALIZER;
static rw_store_boot_summary_t g_boot_summary;
static bool g_store_verbose = false;

static void
rw_record_boot_hooks(rw_store_hook_group_t grp, int cnt)
{
	if (cnt <= 0) {
		return;
	}
	pthread_mutex_lock(&g_boot_summary_mu);
	rw_store_boot_summary_record(&g_boot_summary, grp, cnt);
	pthread_mutex_unlock(&g_boot_summary_mu);
}

static size_t
rw_format_boot_hooks(char *out, size_t cap)
{
	pthread_mutex_lock(&g_boot_summary_mu);
	size_t n = rw_store_boot_summary_format(&g_boot_summary, out, cap);
	pthread_mutex_unlock(&g_boot_summary_mu);
	return n;
}

static int64_t
rw_monotonic_ms(void)
{
	struct timespec ts;
	if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
		return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
	}
	struct timeval tv;
	gettimeofday(&tv, NULL);
	return (int64_t)tv.tv_sec * 1000LL + (int64_t)(tv.tv_usec / 1000L);
}

static void
rw_write_all_fd(int fd, const void *buf, size_t len)
{
	const uint8_t *p = (const uint8_t *)buf;
	size_t off = 0u;
	while (off < len) {
		ssize_t nw = write(fd, p + off, len - off);
		if (nw < 0 && errno == EINTR) {
			continue;
		}
		if (nw <= 0) {
			break;
		}
		off += (size_t)nw;
	}
}

static void
rw_log_tee_appstored(const char *line, size_t len)
{
	if (!g_is_appstored || line == NULL || len == 0u) {
		return;
	}
	if (len > RW_STORE_LOG_MAX_BYTES) {
		len = RW_STORE_LOG_MAX_BYTES;
	}
	static const char *const k_paths[2] = {
		RW_STORE_CONSOLE_LOG_PRIMARY,
		RW_STORE_CONSOLE_LOG_FALLBACK,
	};
	pthread_mutex_lock(&g_store_log_mu);
	for (size_t i = 0u; i < 2u; i++) {
		int fd = rw_open_retry(k_paths[i], O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK, 0644);
		if (fd < 0) {
			continue;
		}
		struct stat st;
		if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) {
			close(fd);
			continue;
		}
		size_t cur_sz = (size_t)st.st_size;
		rw_store_log_action_t act = rw_store_log_plan_write(true, cur_sz, len, RW_STORE_LOG_MAX_BYTES);
		if (act == RW_STORE_LOG_APPEND) {
			if (lseek(fd, 0, SEEK_END) >= 0) {
				rw_write_all_fd(fd, line, len);
			}
		} else if (act == RW_STORE_LOG_ROTATE_KEEP_TAIL) {
			size_t keep_cap = (len < RW_STORE_LOG_TAIL_KEEP_BYTES)
			    ? (RW_STORE_LOG_TAIL_KEEP_BYTES - len) : 0u;
			size_t read_sz = (cur_sz <= RW_STORE_LOG_MAX_BYTES) ? cur_sz : RW_STORE_LOG_MAX_BYTES;
			off_t read_off = (off_t)(cur_sz - read_sz);
			size_t kept_len = 0u;
			if (keep_cap > 0u && read_sz > 0u) {
				uint8_t *tmp = (uint8_t *)malloc(read_sz);
				if (tmp != NULL) {
					size_t got = 0u;
					while (got < read_sz) {
						ssize_t nr = pread(fd, tmp + got, read_sz - got, read_off + (off_t)got);
						if (nr < 0 && errno == EINTR) continue;
						if (nr <= 0) break;
						got += (size_t)nr;
					}
					if (got > 0u) {
						size_t tail_off = rw_store_log_tail_offset(tmp, got, keep_cap);
						size_t tail_len = got - tail_off;
						size_t written = 0u;
						while (written < tail_len) {
							ssize_t nw = pwrite(fd, tmp + tail_off + written,
							    tail_len - written, (off_t)written);
							if (nw < 0 && errno == EINTR) continue;
							if (nw <= 0) break;
							written += (size_t)nw;
						}
						if (written == tail_len) {
							kept_len = tail_len;
						}
					}
					free(tmp);
				}
			}
			if (ftruncate(fd, (off_t)kept_len) != 0) {
				(void)ftruncate(fd, 0);
				kept_len = 0u;
			}
			if (lseek(fd, (off_t)kept_len, SEEK_SET) >= 0) {
				rw_write_all_fd(fd, line, len);
			}
		}
		close(fd);
		pthread_mutex_unlock(&g_store_log_mu);
		return;
	}
	pthread_mutex_unlock(&g_store_log_mu);
}

static void
rw_log(const char *fmt, ...)
{
	char line[1024];
	va_list ap;
	int n;
	int fd;

	va_start(ap, fmt);
	n = vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	if (n <= 0) {
		return;
	}
	if (n > (int)sizeof(line) - 1) {
		n = (int)sizeof(line) - 1;
	}
	if (line[n - 1] != '\n') {
		if (n >= (int)sizeof(line) - 1) {
			line[n - 1] = '\n';
		} else {
			line[n++] = '\n';
			line[n] = '\0';
		}
	}
	fd = rw_open_retry("/dev/console", O_WRONLY | O_APPEND | O_NOCTTY | O_NONBLOCK | O_CLOEXEC, 0);
	if (fd >= 0) {
		ssize_t wr;
		do {
			wr = write(fd, line, (size_t)n);
		} while (wr < 0 && errno == EINTR);
		(void)wr;
		close(fd);
	}
	if (g_is_appstored) {
		rw_log_tee_appstored(line, (size_t)n);
	}
}

static bool
rw_hook_method(const char *cls_name, const char *sel_name, bool is_class_method, IMP replacement, IMP *orig_out)
{
	if (cls_name == NULL || sel_name == NULL || replacement == NULL) {
		return false;
	}
	Class cls = objc_getClass(cls_name);
	SEL sel = sel_registerName(sel_name);
	Method m;

	if (cls == Nil) {
		return false;
	}
	if (is_class_method) {
		m = class_getClassMethod(cls, sel);
		if (m == NULL) {
			return false;
		}
		IMP cur = method_getImplementation(m);
		if (cur == replacement) {
			return true;
		}
		Class meta = object_getClass((id)cls);
		if (meta == Nil) {
			return false;
		}
		Class super_meta = class_getSuperclass(meta);
		if (super_meta != Nil && class_getInstanceMethod(super_meta, sel) == m) {
			/* Do not mutate superclass method directly; add on subclass metaclass */
			if (orig_out != NULL) {
				__atomic_store_n(orig_out, cur, __ATOMIC_RELEASE);
			}
			return class_addMethod(meta, sel, replacement, method_getTypeEncoding(m));
		}
		if (orig_out != NULL) {
			__atomic_store_n(orig_out, cur, __ATOMIC_RELEASE);
		}
		method_setImplementation(m, replacement);
		return true;
	}
	m = class_getInstanceMethod(cls, sel);
	if (m == NULL) {
		return false;
	}
	IMP cur = method_getImplementation(m);
	if (cur == replacement) {
		return true;
	}
	Class super_cls = class_getSuperclass(cls);
	if (super_cls != Nil && class_getInstanceMethod(super_cls, sel) == m) {
		if (orig_out != NULL) {
			__atomic_store_n(orig_out, cur, __ATOMIC_RELEASE);
		}
		return class_addMethod(cls, sel, replacement, method_getTypeEncoding(m));
	}
	if (orig_out != NULL) {
		__atomic_store_n(orig_out, cur, __ATOMIC_RELEASE);
	}
	method_setImplementation(m, replacement);
	return true;
}

/* ============================================================================
 * PART 1: Local loopback sapd signing client + PAT fast-error
 * ============================================================================ */

static pthread_mutex_t g_sync_http_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_sapd_cb_mu = PTHREAD_MUTEX_INITIALIZER;
static rw_backoff_state_t g_sapd_cb = { 0u, 0LL };
static pthread_mutex_t g_ani_cb_mu = PTHREAD_MUTEX_INITIALIZER;
static rw_backoff_state_t g_ani_cb = { 0u, 0LL };
static pthread_mutex_t g_fp_cb_mu = PTHREAD_MUTEX_INITIALIZER;
static rw_backoff_state_t g_fp_native_cb = { 0u, 0LL };
static _Thread_local int t_in_sapd_sign = 0;

static bool
rw_cb_is_open(pthread_mutex_t *mu, const rw_backoff_state_t *cb)
{
	int64_t now_ms = rw_monotonic_ms();
	pthread_mutex_lock(mu);
	bool open = rw_backoff_is_open(cb, now_ms);
	pthread_mutex_unlock(mu);
	return open;
}

static void
rw_cb_fail(pthread_mutex_t *mu, rw_backoff_state_t *cb, int64_t base_ms, int64_t max_ms)
{
	int64_t now_ms = rw_monotonic_ms();
	pthread_mutex_lock(mu);
	(void)rw_backoff_record_failure(cb, now_ms, base_ms, max_ms);
	pthread_mutex_unlock(mu);
}

static void
rw_cb_ok(pthread_mutex_t *mu, rw_backoff_state_t *cb)
{
	pthread_mutex_lock(mu);
	rw_backoff_record_success(cb);
	pthread_mutex_unlock(mu);
}

static uint32_t g_fp_backoff_log_cnt = 0u;
static volatile int g_fp_disk_cache = 0; /* 0=unprobed, 1=present, -1=absent */

typedef void (*rw_mshook_fn_t)(void *sym, void *rep, void **orig);
static pthread_mutex_t g_mshook_mu = PTHREAD_MUTEX_INITIALIZER;
static rw_mshook_fn_t g_mshook_fn = NULL;
static int g_mshook_tried = 0;

static rw_mshook_fn_t
rw_resolve_mshook(void)
{
	if (__atomic_load_n(&g_mshook_tried, __ATOMIC_ACQUIRE) != 0) {
		return __atomic_load_n(&g_mshook_fn, __ATOMIC_ACQUIRE);
	}
	pthread_mutex_lock(&g_mshook_mu);
	if (__atomic_load_n(&g_mshook_tried, __ATOMIC_RELAXED) == 0) {
		void *h = dlopen("/var/jb/usr/lib/libsubstrate.dylib", RTLD_NOW | RTLD_LOCAL);
		if (h == NULL) {
			h = dlopen("/var/jb/Library/Frameworks/CydiaSubstrate.framework/CydiaSubstrate",
			    RTLD_NOW | RTLD_LOCAL);
		}
		rw_mshook_fn_t fn = (h != NULL) ? (rw_mshook_fn_t)dlsym(h, "MSHookFunction") : NULL;
		__atomic_store_n(&g_mshook_fn, fn, __ATOMIC_RELEASE);
		__atomic_store_n(&g_mshook_tried, 1, __ATOMIC_RELEASE);
	}
	rw_mshook_fn_t res = __atomic_load_n(&g_mshook_fn, __ATOMIC_ACQUIRE);
	pthread_mutex_unlock(&g_mshook_mu);
	return res;
}

static bool
rw_fp_daemon_files_present(void)
{
	int cached = __atomic_load_n(&g_fp_disk_cache, __ATOMIC_ACQUIRE);
	if (cached != 0) {
		return cached > 0;
	}
	/*
	 * Check ONLY LaunchDaemon plists: stock read-only APFS still contains
	 * /usr/sbin/fairplayd.H2 even when launchd has no LaunchDaemon plist to
	 * register com.apple.fairplayd{,.versioned,.xpc}.
	 */
	static const char *const k_paths[] = {
		"/System/Library/LaunchDaemons/com.apple.fairplayd.H2.plist",
		"/System/Library/LaunchDaemons/com.apple.fairplayd.plist",
		"/System/Library/LaunchDaemons/com.apple.fairplayd.H2.dev.plist",
	};
	bool found = false;
	for (size_t i = 0u; i < sizeof(k_paths) / sizeof(k_paths[0]); i++) {
		if (access(k_paths[i], F_OK) == 0) {
			found = true;
			break;
		}
	}
	__atomic_store_n(&g_fp_disk_cache, found ? 1 : -1, __ATOMIC_RELEASE);
	return found;
}

static bool
rw_fp_can_probe_native(void)
{
	bool disk_present = rw_fp_daemon_files_present();
	if (!disk_present && !g_fp_force_probe) {
		return false;
	}
	return rw_fp_should_probe_native(disk_present, g_fp_force_probe,
	    rw_cb_is_open(&g_fp_cb_mu, &g_fp_native_cb));
}

static void
rw_fp_cb_record_fail(void)
{
	int64_t now_ms = rw_monotonic_ms();
	bool log_now = false;
	pthread_mutex_lock(&g_fp_cb_mu);
	if (!rw_backoff_is_open(&g_fp_native_cb, now_ms)) {
		(void)rw_backoff_record_failure(&g_fp_native_cb, now_ms, 15000LL, 120000LL);
		if (__atomic_fetch_add(&g_fp_backoff_log_cnt, 1u, __ATOMIC_RELAXED) == 0u) {
			log_now = true;
		}
	}
	pthread_mutex_unlock(&g_fp_cb_mu);
	if (log_now && rw_store_should_log_fp_backoff(g_is_appstored, g_store_verbose)) {
		rw_log("redwood_store[%s]: fairplayd unavailable -> negative backoff armed (15s..120s)\n", g_proc);
	}
}

static NSURLSession *
rw_sapd_session(void)
{
	static NSURLSession *session = nil;
	static dispatch_once_t onceToken;

	dispatch_once(&onceToken, ^{
		NSURLSessionConfiguration *cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
		cfg.timeoutIntervalForRequest = 16.0;
		cfg.timeoutIntervalForResource = 20.0;
		cfg.requestCachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
		cfg.HTTPShouldUsePipelining = NO;
		cfg.HTTPShouldSetCookies = NO;
		cfg.HTTPCookieStorage = nil;
		cfg.URLCache = nil;
		cfg.connectionProxyDictionary = @{};
		cfg.HTTPMaximumConnectionsPerHost = 8;
		session = [NSURLSession sessionWithConfiguration:cfg];
	});
	return session;
}

static NSData *
rw_sync_http_request(NSURLSession *sess, NSURLRequest *req, int64_t timeout_sec,
    size_t max_body, long *status_out, NSString *__autoreleasing *redir_out)
{
	if (status_out != NULL) {
		*status_out = 0;
	}
	if (redir_out != NULL) {
		*redir_out = nil;
	}
	if (sess == nil || req == nil || timeout_sec <= 0 || max_body == 0u) {
		return nil;
	}
	int64_t eff_timeout = rw_sync_effective_timeout_sec(timeout_sec, pthread_main_np() != 0);
	if (eff_timeout <= 0) {
		return nil;
	}
	bool wantRedir = (redir_out != NULL);
	__block NSData *respData = nil;
	__block long respStatus = 0;
	__block NSString *respRedir = nil;
	__block bool timedOut = false;
	dispatch_semaphore_t sem = dispatch_semaphore_create(0);
	NSURLSessionDataTask *task = [sess dataTaskWithRequest:req
	    completionHandler:^(NSData *body, NSURLResponse *resp, NSError *err) {
		(void)err;
		long st = 0;
		NSString *loc = nil;
		if ([resp isKindOfClass:[NSHTTPURLResponse class]]) {
			NSHTTPURLResponse *hr = (NSHTTPURLResponse *)resp;
			st = hr.statusCode;
			if (wantRedir &&
			    (st == 301 || st == 302 || st == 303 || st == 307 || st == 308)) {
				NSDictionary *hf = hr.allHeaderFields;
				for (id hk in hf) {
					if ([hk isKindOfClass:[NSString class]] &&
					    [(NSString *)hk caseInsensitiveCompare:@"Location"] == NSOrderedSame &&
					    [hf[hk] isKindOfClass:[NSString class]]) {
						loc = [(NSString *)hf[hk] copy];
						break;
					}
				}
			}
		}
		NSData *kept = (body.length > 0 && body.length <= max_body) ? [body copy] : nil;
		pthread_mutex_lock(&g_sync_http_mu);
		if (!timedOut) {
			respStatus = st;
			respData = kept;
			respRedir = loc;
		}
		pthread_mutex_unlock(&g_sync_http_mu);
		dispatch_semaphore_signal(sem);
	}];
	if (task == nil) {
		return nil;
	}
	[task resume];
	long waited = dispatch_semaphore_wait(sem,
	    dispatch_time(DISPATCH_TIME_NOW, eff_timeout * NSEC_PER_SEC));
	NSData *outData = nil;
	long outStatus = 0;
	NSString *outRedir = nil;
	pthread_mutex_lock(&g_sync_http_mu);
	if (waited != 0) {
		timedOut = true;
		respData = nil;
		respRedir = nil;
	} else {
		outData = respData;
		outStatus = respStatus;
		outRedir = respRedir;
	}
	pthread_mutex_unlock(&g_sync_http_mu);
	if (waited != 0) {
		[task cancel];
		return nil;
	}
	if (status_out != NULL) {
		*status_out = outStatus;
	}
	if (redir_out != NULL) {
		*redir_out = outRedir;
	}
	return outData;
}

/*
 * Direct POSIX loopback HTTP/1.1 client for 127.0.0.1:<port> / localhost:<port>.
 * Completely bypasses CFNetwork / NWPath / system proxy so early-boot Anisette
 * fetches never fail with NSURLError -1009 (No network route) before Wi-Fi is up.
 */
static NSData *
rw_posix_loopback_http(const char *method, const char *url_cstr, const char *content_type,
    NSData *reqBody, int64_t timeout_sec, size_t max_body, long *status_out)
{
	if (status_out != NULL) {
		*status_out = 0L;
	}
	if (method == NULL || url_cstr == NULL || timeout_sec <= 0 ||
	    max_body == 0u || max_body > (4u * 1024u * 1024u)) {
		return nil;
	}
	uint16_t port = 0u;
	char path_buf[512];
	if (!rw_anisette_parse_loopback_url(url_cstr, &port, path_buf, sizeof(path_buf))) {
		return nil;
	}
	int64_t eff_timeout = rw_sync_effective_timeout_sec(timeout_sec, pthread_main_np() != 0);
	if (eff_timeout <= 0LL) {
		return nil;
	}
	int64_t deadline_ms = rw_monotonic_ms() + eff_timeout * 1000LL;

	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) {
		return nil;
	}
	(void)fcntl(fd, F_SETFD, FD_CLOEXEC);
	int one = 1;
	(void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
	int fl = fcntl(fd, F_GETFL, 0);
	if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) != 0) {
		close(fd);
		return nil;
	}

	struct sockaddr_in addr;
	memset(&addr, 0, sizeof(addr));
	addr.sin_len = sizeof(addr);
	addr.sin_family = AF_INET;
	addr.sin_port = htons(port);
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

	int rc = connect(fd, (struct sockaddr *)&addr, sizeof(addr));
	if (rc != 0) {
		if (errno != EINPROGRESS) {
			close(fd);
			return nil;
		}
		for (;;) {
			int64_t rem = deadline_ms - rw_monotonic_ms();
			if (rem <= 0LL) {
				close(fd);
				return nil;
			}
			int pms = (rem > 2000LL) ? 2000 : (int)rem;
			struct pollfd pfd;
			pfd.fd = fd;
			pfd.events = POLLOUT;
			pfd.revents = 0;
			int pr = poll(&pfd, 1, pms);
			if (pr < 0 && errno == EINTR) {
				continue;
			}
			if (pr <= 0) {
				close(fd);
				return nil;
			}
			int so_err = 0;
			socklen_t so_len = sizeof(so_err);
			if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &so_len) != 0 || so_err != 0) {
				close(fd);
				return nil;
			}
			break;
		}
	}

	char hdr[1024];
	int hlen = 0;
	unsigned long blen_req = (reqBody != nil) ? (unsigned long)reqBody.length : 0UL;
	if (content_type != NULL && content_type[0] != '\0' && blen_req > 0UL) {
		hlen = snprintf(hdr, sizeof(hdr),
		    "%s %s HTTP/1.1\r\n"
		    "Host: 127.0.0.1:%u\r\n"
		    "User-Agent: RedwoodAnisette/1.0\r\n"
		    "Accept: application/json\r\n"
		    "Content-Type: %s\r\n"
		    "Content-Length: %lu\r\n"
		    "Connection: close\r\n\r\n",
		    method, path_buf, (unsigned)port, content_type, blen_req);
	} else if (blen_req > 0UL) {
		hlen = snprintf(hdr, sizeof(hdr),
		    "%s %s HTTP/1.1\r\n"
		    "Host: 127.0.0.1:%u\r\n"
		    "User-Agent: RedwoodAnisette/1.0\r\n"
		    "Accept: application/json\r\n"
		    "Content-Length: %lu\r\n"
		    "Connection: close\r\n\r\n",
		    method, path_buf, (unsigned)port, blen_req);
	} else {
		hlen = snprintf(hdr, sizeof(hdr),
		    "%s %s HTTP/1.1\r\n"
		    "Host: 127.0.0.1:%u\r\n"
		    "User-Agent: RedwoodAnisette/1.0\r\n"
		    "Accept: application/json\r\n"
		    "Connection: close\r\n\r\n",
		    method, path_buf, (unsigned)port);
	}
	if (hlen <= 0 || (size_t)hlen >= sizeof(hdr)) {
		close(fd);
		return nil;
	}

	const uint8_t *parts[2] = { (const uint8_t *)hdr, (blen_req > 0UL) ? (const uint8_t *)reqBody.bytes : NULL };
	size_t plens[2] = { (size_t)hlen, (size_t)blen_req };
	for (int pi = 0; pi < 2; pi++) {
		size_t sent = 0u;
		while (sent < plens[pi]) {
			ssize_t nw = send(fd, parts[pi] + sent, plens[pi] - sent, 0);
			if (nw > 0) {
				sent += (size_t)nw;
				continue;
			}
			if (nw < 0 && errno == EINTR) {
				continue;
			}
			if (nw < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
				int64_t rem = deadline_ms - rw_monotonic_ms();
				if (rem <= 0LL) {
					close(fd);
					return nil;
				}
				struct pollfd pfd;
				pfd.fd = fd;
				pfd.events = POLLOUT;
				pfd.revents = 0;
				int pr = poll(&pfd, 1, (rem > 1000LL) ? 1000 : (int)rem);
				if (pr < 0 && errno == EINTR) {
					continue;
				}
				if (pr == 0) {
					if (rw_monotonic_ms() >= deadline_ms) {
						close(fd);
						return nil;
					}
					continue;
				}
				if (pr < 0) {
					close(fd);
					return nil;
				}
				continue;
			}
			close(fd);
			return nil;
		}
	}

	size_t max_raw = max_body + 8192u;
	NSMutableData *raw = [NSMutableData dataWithCapacity:1024];
	uint8_t rbuf[2048];
	bool eof_ok = false;
	for (;;) {
		ssize_t nr = recv(fd, rbuf, sizeof(rbuf), 0);
		if (nr > 0) {
			if (raw.length + (size_t)nr > max_raw) {
				close(fd);
				return nil;
			}
			[raw appendBytes:rbuf length:(size_t)nr];
			continue;
		}
		if (nr == 0) {
			eof_ok = true;
			break;
		}
		if (errno == EINTR) {
			continue;
		}
		if (errno == EAGAIN || errno == EWOULDBLOCK) {
			int64_t rem = deadline_ms - rw_monotonic_ms();
			if (rem <= 0LL) {
				break;
			}
			struct pollfd pfd;
			pfd.fd = fd;
			pfd.events = POLLIN;
			pfd.revents = 0;
			int pr = poll(&pfd, 1, (rem > 1000LL) ? 1000 : (int)rem);
			if (pr < 0 && errno == EINTR) {
				continue;
			}
			if (pr == 0) {
				if (rw_monotonic_ms() >= deadline_ms) {
					break;
				}
				continue;
			}
			if (pr < 0) {
				break;
			}
			continue;
		}
		break;
	}
	close(fd);
	if (!eof_ok || raw.length < 16u) {
		return nil;
	}
	long st = 0L;
	size_t boff = 0u, blen = 0u;
	if (!rw_http1_parse_response((const uint8_t *)raw.bytes, (size_t)raw.length, &st, &boff, &blen)) {
		return nil;
	}
	if (status_out != NULL) {
		*status_out = st;
	}
	if (blen == 0u || blen > max_body) {
		return nil;
	}
	return [NSData dataWithBytes:(const uint8_t *)raw.bytes + boff length:blen];
}

static NSData *
rw_anisette_http_request(NSString *method, NSString *urlStr, NSString *contentType,
    NSData *reqBody, int64_t timeout_sec, size_t max_body, long *status_out)
{
	if (status_out != NULL) {
		*status_out = 0L;
	}
	if (method == nil || urlStr == nil || urlStr.UTF8String == NULL) {
		return nil;
	}
	if (rw_anisette_is_loopback_url(urlStr.UTF8String)) {
		return rw_posix_loopback_http(method.UTF8String, urlStr.UTF8String,
		    contentType != nil ? contentType.UTF8String : NULL,
		    reqBody, timeout_sec, max_body, status_out);
	}
	NSURL *url = [NSURL URLWithString:urlStr];
	if (url == nil) {
		return nil;
	}
	NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:url];
	req.HTTPMethod = method;
	[req setValue:@"RedwoodAnisette/1.0" forHTTPHeaderField:@"User-Agent"];
	[req setValue:@"application/json" forHTTPHeaderField:@"Accept"];
	if (contentType != nil) {
		[req setValue:contentType forHTTPHeaderField:@"Content-Type"];
	}
	if (reqBody != nil) {
		req.HTTPBody = reqBody;
	}
	return rw_sync_http_request(rw_sapd_session(), req, timeout_sec, max_body, status_out, NULL);
}

static NSData *
rw_sapd_post_op(rw_sapd_op_t op, NSData *data, int64_t timeout_sec, long *status_out)
{
	if (status_out != NULL) {
		*status_out = 0L;
	}
	if (t_in_sapd_sign > 0) {
		return nil;
	}
	NSData *payload = data;
	if (payload == nil) {
		if (op != RW_SAPD_OP_PRIME_210) {
			return nil;
		}
		payload = [NSData data];
	} else if (![payload isKindOfClass:[NSData class]]) {
		return nil;
	}
	if (!rw_sapd_input_len_valid(op, (size_t)payload.length)) {
		return nil;
	}
	if (rw_cb_is_open(&g_sapd_cb_mu, &g_sapd_cb)) {
		return nil;
	}
	const char *ep = rw_sapd_endpoint_for_op(op);
	NSURL *url = [NSURL URLWithString:[NSString stringWithUTF8String:ep]];
	if (url == nil) {
		return nil;
	}
	NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:url];
	req.HTTPMethod = @"POST";
	req.HTTPBody = payload;
	[req setValue:@"application/octet-stream" forHTTPHeaderField:@"Content-Type"];

	t_in_sapd_sign++;
	long status = 0;
	NSData *body = rw_sync_http_request(rw_sapd_session(), req, timeout_sec, 65536u, &status, NULL);
	t_in_sapd_sign--;
	if (status_out != NULL) {
		*status_out = status;
	}
	if (status > 0) {
		rw_cb_ok(&g_sapd_cb_mu, &g_sapd_cb);
	} else {
		rw_cb_fail(&g_sapd_cb_mu, &g_sapd_cb, 2000LL, 16000LL);
	}
	return (status == 200 && body.length > 0) ? body : nil;
}

static NSData *
rw_sapd_sign(NSData *data)
{
	return rw_sapd_post_op(RW_SAPD_OP_SIGN_200, data, 15, NULL);
}

static NSData *
rw_sapd_prime(NSData *data)
{
	return rw_sapd_post_op(RW_SAPD_OP_PRIME_210, data, 20, NULL);
}

static bool
rw_sapd_verify_prime(NSData *sig)
{
	long st = 0L;
	(void)rw_sapd_post_op(RW_SAPD_OP_VERIFY_PRIME_210, sig, 10, &st);
	return st == 200L;
}

static NSData *
rw_sapd_prime_sign(NSData *data)
{
	return rw_sapd_post_op(RW_SAPD_OP_SIGN_210, data, 15, NULL);
}

typedef id (*rw_mescal_init_fn_t)(__attribute__((ns_consumed)) id, SEL, NSInteger)
    __attribute__((ns_returns_retained));
static rw_mescal_init_fn_t orig_mescal_session_initType = NULL;
static const void *kRwMescalPrimeKey = &kRwMescalPrimeKey;

static bool
rw_mescal_session_is_prime(id sess)
{
	return sess != nil && objc_getAssociatedObject(sess, kRwMescalPrimeKey) != nil;
}

static void
rw_mescal_session_mark_prime(id sess)
{
	if (sess != nil) {
		objc_setAssociatedObject(sess, kRwMescalPrimeKey, @YES, OBJC_ASSOCIATION_RETAIN);
	}
}

__attribute__((ns_returns_retained))
static id
hook_mescal_session_initType(__attribute__((ns_consumed)) id self, SEL _cmd, NSInteger type)
{
	id res = orig_mescal_session_initType != NULL ? orig_mescal_session_initType(self, _cmd, type) : nil;
	if (res != nil && type == 2) {
		rw_mescal_session_mark_prime(res);
	}
	return res;
}

static NSData *
rw_mescal_sign_for_session(id sess, NSData *data)
{
	if (rw_mescal_session_is_prime(sess)) {
		NSData *psig = rw_sapd_prime_sign(data);
		if (psig.length > 0) {
			return psig;
		}
	}
	return rw_sapd_sign(data);
}

static id (*orig_mescal_session_signErr)(id, SEL, id, id, NSError *__autoreleasing *);
static id
hook_mescal_session_signErr(id self, SEL _cmd, id data, id bag, NSError *__autoreleasing *error)
{
	NSData *sig = rw_mescal_sign_for_session(self, data);
	if (sig.length > 0) {
		rw_log("redwood_store[%s]: mescal signData:bag:error: prime=%d %lu -> %lu B\n",
		    g_proc, rw_mescal_session_is_prime(self) ? 1 : 0,
		    (unsigned long)[(NSData *)data length], (unsigned long)sig.length);
		if (error != NULL) {
			*error = nil;
		}
		return sig;
	}
	return orig_mescal_session_signErr != NULL ? orig_mescal_session_signErr(self, _cmd, data, bag, error) : nil;
}

static id (*orig_mescal_session_signBag)(id, SEL, id, id);
static id
hook_mescal_session_signBag(id self, SEL _cmd, id data, id bag)
{
	NSData *sig = rw_mescal_sign_for_session(self, data);
	Class promiseCls = objc_getClass("AMSPromise");
	if (sig.length > 0 && promiseCls != Nil) {
		id p = ((id (*)(id, SEL, id))objc_msgSend)((id)promiseCls, sel_registerName("promiseWithResult:"), sig);
		if (p != nil) {
			rw_log("redwood_store[%s]: mescal session signData:bag: prime=%d %lu -> %lu B\n",
			    g_proc, rw_mescal_session_is_prime(self) ? 1 : 0,
			    (unsigned long)[(NSData *)data length], (unsigned long)sig.length);
			return p;
		}
	}
	return orig_mescal_session_signBag != NULL ? orig_mescal_session_signBag(self, _cmd, data, bag) : nil;
}

static id (*orig_mescal_session_primeSigBag)(id, SEL, id, id);
static id
hook_mescal_session_primeSigBag(id self, SEL _cmd, id data, id bag)
{
	rw_mescal_session_mark_prime(self);
	NSData *sig = rw_sapd_prime(data);
	Class promiseCls = objc_getClass("AMSPromise");
	if (sig.length > 0 && promiseCls != Nil) {
		id p = ((id (*)(id, SEL, id))objc_msgSend)((id)promiseCls, sel_registerName("promiseWithResult:"), sig);
		if (p != nil) {
			rw_log("redwood_store[%s]: mescal primeSignatureForData:bag: %lu -> %lu B\n",
			    g_proc, (unsigned long)(data != nil ? [(NSData *)data length] : 0u),
			    (unsigned long)sig.length);
			return p;
		}
	}
	return orig_mescal_session_primeSigBag != NULL ? orig_mescal_session_primeSigBag(self, _cmd, data, bag) : nil;
}

static id (*orig_mescal_session_primeSigErr)(id, SEL, id, id, NSError *__autoreleasing *);
static id
hook_mescal_session_primeSigErr(id self, SEL _cmd, id data, id bag, NSError *__autoreleasing *error)
{
	rw_mescal_session_mark_prime(self);
	NSData *sig = rw_sapd_prime(data);
	if (sig.length > 0) {
		rw_log("redwood_store[%s]: mescal primeSignatureForData:bag:error: %lu -> %lu B\n",
		    g_proc, (unsigned long)(data != nil ? [(NSData *)data length] : 0u),
		    (unsigned long)sig.length);
		if (error != NULL) {
			*error = nil;
		}
		return sig;
	}
	return orig_mescal_session_primeSigErr != NULL ? orig_mescal_session_primeSigErr(self, _cmd, data, bag, error) : nil;
}

static id (*orig_mescal_session_verifyPrime)(id, SEL, id);
static id
hook_mescal_session_verifyPrime(id self, SEL _cmd, id sig)
{
	rw_mescal_session_mark_prime(self);
	if ([sig isKindOfClass:[NSData class]] && rw_sapd_verify_prime((NSData *)sig)) {
		Class binCls = objc_getClass("AMSBinaryPromise");
		if (binCls != Nil) {
			id bp = ((id (*)(id, SEL))objc_msgSend)((id)binCls, sel_registerName("promiseWithSuccess"));
			if (bp != nil) {
				rw_log("redwood_store[%s]: mescal verifyPrimeSignature: %lu B -> ok\n",
				    g_proc, (unsigned long)[(NSData *)sig length]);
				return bp;
			}
		}
	}
	return orig_mescal_session_verifyPrime != NULL ? orig_mescal_session_verifyPrime(self, _cmd, sig) : nil;
}

static BOOL (*orig_mescal_session_verifyPrimeErr)(id, SEL, id, NSError *__autoreleasing *);
static BOOL
hook_mescal_session_verifyPrimeErr(id self, SEL _cmd, id sig, NSError *__autoreleasing *error)
{
	rw_mescal_session_mark_prime(self);
	if ([sig isKindOfClass:[NSData class]] && rw_sapd_verify_prime((NSData *)sig)) {
		rw_log("redwood_store[%s]: mescal verifyPrimeSignature:error: %lu B -> ok\n",
		    g_proc, (unsigned long)[(NSData *)sig length]);
		if (error != NULL) {
			*error = nil;
		}
		return YES;
	}
	return orig_mescal_session_verifyPrimeErr != NULL ? orig_mescal_session_verifyPrimeErr(self, _cmd, sig, error) : NO;
}

static id (*orig_mescal_sigPromise)(id, SEL, id, NSInteger, id);
static id
hook_mescal_sigPromise(id self, SEL _cmd, id data, NSInteger type, id bag)
{
	NSData *sig = (type == 2) ? rw_sapd_prime_sign(data) : nil;
	if (sig.length == 0) {
		sig = rw_sapd_sign(data);
	}
	Class promiseCls = objc_getClass("AMSPromise");
	if (sig.length > 0 && promiseCls != Nil) {
		id p = ((id (*)(id, SEL, id))objc_msgSend)((id)promiseCls, sel_registerName("promiseWithResult:"), sig);
		if (p != nil) {
			rw_log("redwood_store[%s]: mescal signaturePromiseFromData type=%ld %lu -> %lu B\n",
			    g_proc, (long)type, (unsigned long)[(NSData *)data length], (unsigned long)sig.length);
			return p;
		}
	}
	return orig_mescal_sigPromise != NULL ? orig_mescal_sigPromise(self, _cmd, data, type, bag) : nil;
}

static id (*orig_fp_signData)(id, SEL, id, NSError *__autoreleasing *);
static id
hook_fp_signData(id self, SEL _cmd, id data, NSError *__autoreleasing *error)
{
	NSData *sig = rw_sapd_sign(data);
	if (sig.length > 0) {
		rw_log("redwood_store[%s]: mescal fp signData %lu -> %lu B\n",
		    g_proc, (unsigned long)[(NSData *)data length], (unsigned long)sig.length);
		if (error != NULL) {
			*error = nil;
		}
		return sig;
	}
	return orig_fp_signData != NULL ? orig_fp_signData(self, _cmd, data, error) : nil;
}

static id (*orig_fp_primingSignData)(id, SEL, id, NSError *__autoreleasing *);
static id
hook_fp_primingSignData(id self, SEL _cmd, id data, NSError *__autoreleasing *error)
{
	NSData *sig = rw_sapd_prime(data);
	if (sig.length > 0) {
		rw_log("redwood_store[%s]: mescal fp primingSignatureForData %lu -> %lu B\n",
		    g_proc, (unsigned long)(data != nil ? [(NSData *)data length] : 0u),
		    (unsigned long)sig.length);
		if (error != NULL) {
			*error = nil;
		}
		return sig;
	}
	return orig_fp_primingSignData != NULL ? orig_fp_primingSignData(self, _cmd, data, error) : nil;
}

/* ARC-safe init ABI: self is ns_consumed (+1), return value is ns_returns_retained (+1). */
typedef id (*rw_fp_init_fn_t)(__attribute__((ns_consumed)) id, SEL, NSInteger, id,
    NSError *__autoreleasing *) __attribute__((ns_returns_retained));
typedef id (*rw_objc_alloc_fn_t)(id, SEL) __attribute__((ns_returns_retained));
typedef id (*rw_objc_init_fn_t)(__attribute__((ns_consumed)) id, SEL) __attribute__((ns_returns_retained));
typedef id (*rw_objc_init1_fn_t)(__attribute__((ns_consumed)) id, SEL, id) __attribute__((ns_returns_retained));
static rw_fp_init_fn_t orig_fp_initType = NULL;
static const void *kRwFpStubKey = &kRwFpStubKey;

__attribute__((ns_returns_retained))
static id
hook_fp_initType(__attribute__((ns_consumed)) id self, SEL _cmd, NSInteger type, id logKey,
    NSError *__autoreleasing *error)
{
	if (rw_fp_can_probe_native() && orig_fp_initType != NULL) {
		NSError *e = nil;
		id res = orig_fp_initType(self, _cmd, type, logKey, &e);
		if (res != nil) {
			rw_cb_ok(&g_fp_cb_mu, &g_fp_native_cb);
			if (error != NULL) {
				*error = e;
			}
			return res;
		}
		rw_fp_cb_record_fail();
	}
	if (error != NULL) {
		*error = nil;
	}
	Class cls = objc_getClass("AMSMescalFairPlay");
	if (cls == Nil) {
		return nil;
	}
	id stub = ((rw_objc_alloc_fn_t)objc_msgSend)((id)cls, sel_registerName("alloc"));
	if (stub != nil) {
		objc_setAssociatedObject(stub, kRwFpStubKey, @YES, OBJC_ASSOCIATION_RETAIN);
	}
	return stub;
}

static id (*orig_fp_exchangeData)(id, SEL, id, NSError *__autoreleasing *);
static id
hook_fp_exchangeData(id self, SEL _cmd, id data, NSError *__autoreleasing *error)
{
	if (objc_getAssociatedObject(self, kRwFpStubKey) != nil) {
		if (error != NULL) {
			*error = [NSError errorWithDomain:@"AMSErrorDomain"
			                             code:204
			                         userInfo:@{ NSLocalizedDescriptionKey: @"sapd loopback unavailable" }];
		}
		return nil;
	}
	return orig_fp_exchangeData != NULL ? orig_fp_exchangeData(self, _cmd, data, error) : nil;
}

static BOOL (*orig_fp_isComplete)(id, SEL);
static BOOL
hook_fp_isComplete(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return YES;
}

static BOOL (*orig_fp_verifySig)(id, SEL, id, id, NSError *__autoreleasing *);
static BOOL
hook_fp_verifySig(id self, SEL _cmd, id sig, id data, NSError *__autoreleasing *error)
{
	bool is_stub = (objc_getAssociatedObject(self, kRwFpStubKey) != nil);
	if (rw_fp_should_accept_verify(is_stub)) {
		if (error != NULL) {
			*error = nil;
		}
		return YES;
	}
	return orig_fp_verifySig != NULL ? orig_fp_verifySig(self, _cmd, sig, data, error) : NO;
}

static BOOL (*orig_fp_verifyPrime)(id, SEL, id, NSError *__autoreleasing *);
static BOOL
hook_fp_verifyPrime(id self, SEL _cmd, id sig, NSError *__autoreleasing *error)
{
	if ([sig isKindOfClass:[NSData class]] && rw_sapd_verify_prime((NSData *)sig)) {
		if (error != NULL) {
			*error = nil;
		}
		return YES;
	}
	bool is_stub = (objc_getAssociatedObject(self, kRwFpStubKey) != nil);
	if (rw_fp_should_accept_verify(is_stub)) {
		if (error != NULL) {
			*error = nil;
		}
		return YES;
	}
	return orig_fp_verifyPrime != NULL ? orig_fp_verifyPrime(self, _cmd, sig, error) : NO;
}

/* Legacy StoreServices SSVFairPlaySAPSession bridge -> local loopback sapd */
static _Thread_local int t_in_ssv_sap = 0;

static id (*orig_ssv_sig_err)(id, SEL, id, NSError *__autoreleasing *);
static id
hook_ssv_sig_err(id self, SEL _cmd, id data, NSError *__autoreleasing *error)
{
	if (t_in_ssv_sap == 0 && data != nil) {
		t_in_ssv_sap++;
		NSData *sig = rw_sapd_sign(data);
		t_in_ssv_sap--;
		if (sig.length > 0) {
			rw_log("redwood_store[%s]: SSVFairPlaySAPSession signatureWithData %lu -> %lu B\n",
			    g_proc, (unsigned long)[(NSData *)data length], (unsigned long)sig.length);
			if (error != NULL) {
				*error = nil;
			}
			return sig;
		}
	}
	return orig_ssv_sig_err != NULL ? orig_ssv_sig_err(self, _cmd, data, error) : nil;
}

static id (*orig_ssv_isign_err)(id, SEL, id, NSError *__autoreleasing *);
static id
hook_ssv_isign_err(id self, SEL _cmd, id data, NSError *__autoreleasing *error)
{
	if (t_in_ssv_sap == 0 && data != nil) {
		t_in_ssv_sap++;
		NSData *sig = rw_sapd_sign(data);
		t_in_ssv_sap--;
		if (sig.length > 0) {
			if (error != NULL) {
				*error = nil;
			}
			return sig;
		}
	}
	return orig_ssv_isign_err != NULL ? orig_ssv_isign_err(self, _cmd, data, error) : nil;
}

static void (*orig_ssv_sign_comp)(id, SEL, id, void (^)(NSData *, NSError *));
static void
hook_ssv_sign_comp(id self, SEL _cmd, id data, void (^completion)(NSData *, NSError *))
{
	if (completion != nil && data != nil) {
		void (^cb)(NSData *, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			NSData *sig = rw_sapd_sign(data);
			if (sig.length > 0) {
				cb(sig, nil);
				return;
			}
			if (orig_ssv_sign_comp != NULL) {
				orig_ssv_sign_comp(self, _cmd, data, cb);
			} else {
				cb(nil, nil);
			}
		});
		return;
	}
	if (orig_ssv_sign_comp != NULL) {
		orig_ssv_sign_comp(self, _cmd, data, completion);
	}
}

static BOOL (*orig_ssv_primed)(id, SEL);
static BOOL
hook_ssv_primed(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return YES;
}

/*
 * v58-wave16: Self-healing native fairplayd lookup-storm suppression.
 * 23G90 disassembly verified:
 *   - -[AMSFairPlayContext fairplayContextIDWithError:] (0x19396633c) returns 0u + AMSErrorDomain/505
 *     when _XtCqEf5X fails (com.apple.fairplayd.versioned + com.apple.fairplayd lookup ESRCH).
 *   - -[SSDevice _fairPlayDeviceTypeString] (0x1d7b57e2c) returns nil when _CjHbHx fails.
 *   - -[SSVFairPlaySubscriptionController _enumerateSubscriptionInfoUsingBlock:] (0x1d7d5f86c)
 *     returns void without invoking block when FairPlay reports 0 subscriptions.
 * First call always probes orig (zero regression if fairplayd ever starts); failures arm exponential
 * cooldown (15s -> 120s) eliminating 30+ launchd failed-lookup storms during boot.
 */
static unsigned int (*orig_ams_fp_ctx_id)(id, SEL, NSError *__autoreleasing *);
static unsigned int
hook_ams_fp_ctx_id(id self, SEL _cmd, NSError *__autoreleasing *error)
{
	if (!rw_fp_can_probe_native()) {
		if (error != NULL) {
			*error = [NSError errorWithDomain:@"AMSErrorDomain"
			                             code:505
			                         userInfo:@{ NSLocalizedDescriptionKey: @"FairPlay context unavailable" }];
		}
		return 0u;
	}
	if (orig_ams_fp_ctx_id == NULL) {
		return 0u;
	}
	unsigned int ctx = orig_ams_fp_ctx_id(self, _cmd, error);
	if (ctx != 0u) {
		rw_cb_ok(&g_fp_cb_mu, &g_fp_native_cb);
	} else {
		rw_fp_cb_record_fail();
	}
	return ctx;
}

static unsigned int (*orig_kb_fp_ctx)(id, SEL, NSError *__autoreleasing *);
static unsigned int
hook_kb_fp_ctx(id self, SEL _cmd, NSError *__autoreleasing *error)
{
	if (!rw_fp_can_probe_native()) {
		if (error != NULL) {
			*error = [NSError errorWithDomain:@"AMSErrorDomain"
			                             code:505
			                         userInfo:@{ NSLocalizedDescriptionKey: @"FairPlay context unavailable" }];
		}
		return 0u;
	}
	if (orig_kb_fp_ctx == NULL) {
		return 0u;
	}
	unsigned int ctx = orig_kb_fp_ctx(self, _cmd, error);
	if (ctx != 0u) {
		rw_cb_ok(&g_fp_cb_mu, &g_fp_native_cb);
	} else {
		rw_fp_cb_record_fail();
	}
	return ctx;
}

static unsigned int (*orig_kb_fp_ctx_swift)(id, SEL, NSError *__autoreleasing *);
static unsigned int
hook_kb_fp_ctx_swift(id self, SEL _cmd, NSError *__autoreleasing *error)
{
	if (!rw_fp_can_probe_native()) {
		if (error != NULL) {
			*error = [NSError errorWithDomain:@"AMSErrorDomain"
			                             code:505
			                         userInfo:@{ NSLocalizedDescriptionKey: @"FairPlay context unavailable" }];
		}
		return 0u;
	}
	if (orig_kb_fp_ctx_swift == NULL) {
		return 0u;
	}
	unsigned int ctx = orig_kb_fp_ctx_swift(self, _cmd, error);
	if (ctx != 0u) {
		rw_cb_ok(&g_fp_cb_mu, &g_fp_native_cb);
	} else {
		rw_fp_cb_record_fail();
	}
	return ctx;
}

static BOOL (*orig_kb_import_div)(id, SEL, id, NSError *__autoreleasing *);
static BOOL
hook_kb_import_div(id self, SEL _cmd, id data, NSError *__autoreleasing *error)
{
	if (!rw_fp_can_probe_native()) {
		if (error != NULL) {
			*error = [NSError errorWithDomain:@"AMSErrorDomain"
			                             code:505
			                         userInfo:@{ NSLocalizedDescriptionKey: @"FairPlay diversity bag unavailable" }];
		}
		return NO;
	}
	if (orig_kb_import_div == NULL) {
		return NO;
	}
	BOOL ok = orig_kb_import_div(self, _cmd, data, error);
	if (ok) {
		rw_cb_ok(&g_fp_cb_mu, &g_fp_native_cb);
	} else {
		rw_fp_cb_record_fail();
	}
	return ok;
}

static NSString *rw_anisette_configured_url(void);

static bool
rw_accountsd_wants_dt1_live(void)
{
	if (!g_is_accountsd || rw_anisette_configured_url() == nil) {
		return false;
	}
	rw_auth_native_mode_t m = rw_auth_native_read_mode_uid(RW_AUTH_NATIVE_MODE_PATH, (uid_t)0);
	return rw_store_fp_devtype_wants_dt1(true, true, m == RW_AUTH_NATIVE_MAC_FAST);
}

static id (*orig_ss_fp_devtype)(id, SEL);
static id
hook_ss_fp_devtype(id self, SEL _cmd)
{
	if (!rw_fp_can_probe_native()) {
		if (rw_accountsd_wants_dt1_live()) {
			return @"dt:1";
		}
		return nil;
	}
	if (orig_ss_fp_devtype == NULL) {
		return nil;
	}
	id res = orig_ss_fp_devtype(self, _cmd);
	if (res != nil) {
		rw_cb_ok(&g_fp_cb_mu, &g_fp_native_cb);
	} else {
		rw_fp_cb_record_fail();
	}
	return res;
}

static void (*orig_ssv_sub_enum)(id, SEL, id);
static void
hook_ssv_sub_enum(id self, SEL _cmd, id block)
{
	if (!rw_fp_can_probe_native()) {
		return;
	}
	if (orig_ssv_sub_enum != NULL) {
		orig_ssv_sub_enum(self, _cmd, block);
	}
}

static id (*orig_ssv_sub_status)(id, SEL, unsigned long long);
static id
hook_ssv_sub_status(id self, SEL _cmd, unsigned long long accountUID)
{
	if (!rw_fp_can_probe_native()) {
		return nil;
	}
	if (orig_ssv_sub_status == NULL) {
		return nil;
	}
	id res = orig_ssv_sub_status(self, _cmd, accountUID);
	if (res == nil) {
		rw_fp_cb_record_fail();
	}
	return res;
}

static BOOL (*orig_ssv_sub_stop)(id, SEL, NSError *__autoreleasing *);
static BOOL
hook_ssv_sub_stop(id self, SEL _cmd, NSError *__autoreleasing *error)
{
	if (!rw_fp_can_probe_native()) {
		if (error != NULL) {
			*error = [NSError errorWithDomain:@"SSVFairPlayErrorDomain"
			                             code:-1
			                         userInfo:@{ NSLocalizedDescriptionKey: @"FairPlay unavailable" }];
		}
		return NO;
	}
	if (orig_ssv_sub_stop == NULL) {
		return NO;
	}
	BOOL ok = orig_ssv_sub_stop(self, _cmd, error);
	if (!ok) {
		rw_fp_cb_record_fail();
	}
	return ok;
}

static BOOL (*orig_ssv_sub_import1)(id, SEL, id, NSError *__autoreleasing *);
static BOOL
hook_ssv_sub_import1(id self, SEL _cmd, id data, NSError *__autoreleasing *error)
{
	if (!rw_fp_can_probe_native()) {
		if (error != NULL) {
			*error = [NSError errorWithDomain:@"SSVFairPlayErrorDomain"
			                             code:-1
			                         userInfo:@{ NSLocalizedDescriptionKey: @"FairPlay unavailable" }];
		}
		return NO;
	}
	if (orig_ssv_sub_import1 == NULL) {
		return NO;
	}
	BOOL ok = orig_ssv_sub_import1(self, _cmd, data, error);
	if (!ok) {
		rw_fp_cb_record_fail();
	}
	return ok;
}

static BOOL (*orig_ssv_sub_import2)(id, SEL, id, id, NSError *__autoreleasing *);
static BOOL
hook_ssv_sub_import2(id self, SEL _cmd, id data, id leaseInfo, NSError *__autoreleasing *error)
{
	if (!rw_fp_can_probe_native()) {
		if (error != NULL) {
			*error = [NSError errorWithDomain:@"SSVFairPlayErrorDomain"
			                             code:-1
			                         userInfo:@{ NSLocalizedDescriptionKey: @"FairPlay unavailable" }];
		}
		return NO;
	}
	if (orig_ssv_sub_import2 == NULL) {
		return NO;
	}
	BOOL ok = orig_ssv_sub_import2(self, _cmd, data, leaseInfo, error);
	if (!ok) {
		rw_fp_cb_record_fail();
	}
	return ok;
}

static BOOL (*orig_ssv_sub_genbag)(id, SEL, unsigned long long, unsigned int, id,
    NSData *__autoreleasing *, NSError *__autoreleasing *);
static BOOL
hook_ssv_sub_genbag(id self, SEL _cmd, unsigned long long accountUID, unsigned int txType,
    id machineIDData, NSData *__autoreleasing *outBagData, NSError *__autoreleasing *error)
{
	if (!rw_fp_can_probe_native()) {
		if (outBagData != NULL) {
			*outBagData = nil;
		}
		if (error != NULL) {
			*error = [NSError errorWithDomain:@"SSVFairPlayErrorDomain"
			                             code:-1
			                         userInfo:@{ NSLocalizedDescriptionKey: @"FairPlay unavailable" }];
		}
		return NO;
	}
	if (orig_ssv_sub_genbag == NULL) {
		return NO;
	}
	BOOL ok = orig_ssv_sub_genbag(self, _cmd, accountUID, txType, machineIDData, outBagData, error);
	if (!ok) {
		rw_fp_cb_record_fail();
	}
	return ok;
}

typedef id (*rw_ssv_sap_init_fn_t)(__attribute__((ns_consumed)) id, SEL, NSInteger)
    __attribute__((ns_returns_retained));
static rw_ssv_sap_init_fn_t orig_ssv_sap_ctx_init = NULL;

__attribute__((ns_returns_retained))
static id
hook_ssv_sap_ctx_init(__attribute__((ns_consumed)) id self, SEL _cmd, NSInteger version)
{
	if (!rw_fp_can_probe_native()) {
		return nil;
	}
	if (orig_ssv_sap_ctx_init == NULL) {
		return nil;
	}
	id res = orig_ssv_sap_ctx_init(self, _cmd, version);
	if (res == nil) {
		rw_fp_cb_record_fail();
	}
	return res;
}

typedef id (*rw_xpc_init_mach_fn_t)(__attribute__((ns_consumed)) id, SEL, id, NSUInteger)
    __attribute__((ns_returns_retained));
typedef id (*rw_xpc_init_ep_fn_t)(__attribute__((ns_consumed)) id, SEL, id)
    __attribute__((ns_returns_retained));
static rw_xpc_init_mach_fn_t orig_fp_xpc_init_mach = NULL;
static volatile uint32_t g_fp_xpc_blocked = 0u;

__attribute__((ns_returns_retained))
static id
hook_fp_xpc_init_mach(__attribute__((ns_consumed)) id self, SEL _cmd, id serviceName, NSUInteger options)
{
	rw_xpc_init_mach_fn_t orig_fn = __atomic_load_n(&orig_fp_xpc_init_mach, __ATOMIC_ACQUIRE);
	const char *svc_c = [serviceName isKindOfClass:[NSString class]]
	    ? [(NSString *)serviceName UTF8String]
	    : NULL;
	if (rw_store_is_blocked_fairplay_xpc(!rw_fp_can_probe_native(), svc_c)) {
		Class listenerCls = objc_getClass("NSXPCListener");
		SEL s_anon = sel_registerName("anonymousListener");
		SEL s_ep = sel_registerName("endpoint");
		SEL s_init_ep = sel_registerName("initWithListenerEndpoint:");
		SEL s_inv = sel_registerName("invalidate");
		if (listenerCls != Nil &&
		    [(id)listenerCls respondsToSelector:s_anon] &&
		    [self respondsToSelector:s_init_ep]) {
			id listener = ((id (*)(id, SEL))objc_msgSend)((id)listenerCls, s_anon);
			id ep = (listener != nil && [listener respondsToSelector:s_ep])
			    ? ((id (*)(id, SEL))objc_msgSend)(listener, s_ep)
			    : nil;
			if (ep != nil) {
				id conn = ((rw_xpc_init_ep_fn_t)objc_msgSend)(self, s_init_ep, ep);
				if ([listener respondsToSelector:s_inv]) {
					((void (*)(id, SEL))objc_msgSend)(listener, s_inv);
				}
				if (conn != nil && [conn respondsToSelector:s_inv]) {
					((void (*)(id, SEL))objc_msgSend)(conn, s_inv);
				}
				uint32_t prior = __atomic_fetch_add(&g_fp_xpc_blocked, 1u, __ATOMIC_RELAXED);
				if (prior == 0u && g_store_verbose) {
					rw_log("redwood_store[%s]: short-circuited %s XPC lookup (fairplayd absent)\n",
					    g_proc, svc_c);
				}
				return conn;
			}
			if (listener != nil && [listener respondsToSelector:s_inv]) {
				((void (*)(id, SEL))objc_msgSend)(listener, s_inv);
			}
		}
	}
	return orig_fn != NULL ? orig_fn(self, _cmd, serviceName, options) : nil;
}

static id
hook_fp_devtype_nil_only(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return nil;
}

/*
 * v58-wave22: C-level libxpc FairPlay IPC short-circuit.
 * Obfuscated CoreADI/FairPlay C helpers (_XtCqEf5X, _CjHbHx, MusicLibrary/HomeSharing)
 * call bootstrap_look_up / bootstrap_look_up2 / xpc_connection_create_mach_service
 * directly in libxpc.dylib, bypassing ObjC hooks. All 3 23G90 prologues are verified
 * PAC-clean (pacibsp + sub/stp/add, 0 PC-relative instructions in first 4 insns).
 * For xpc_connection_create_mach_service, we synthesize a genuine cancelled client
 * connection via anonymous listener -> xpc_endpoint_create ->
 * xpc_connection_create_from_endpoint (never returning a raw listener, which would
 * SIGABRT on send) with +1 raw ownership matching C/ARC callers and zero launchd IPC.
 */
typedef int (*rw_bs_lookup_fn_t)(uint32_t bp, const char *service_name, uint32_t *sp);
typedef int (*rw_bs_lookup2_fn_t)(uint32_t bp, const char *service_name, uint32_t *sp,
    pid_t target_pid, uint64_t flags);
typedef void *(*rw_xpc_create_mach_fn_t)(const char *name, void *targetq, uint64_t flags);
typedef void *(*rw_xpc_create_anon_fn_t)(const char *name, void *targetq);
typedef void *(*rw_xpc_ep_create_fn_t)(void *listener);
typedef void *(*rw_xpc_create_from_ep_fn_t)(void *endpoint);
typedef void (*rw_xpc_set_tq_fn_t)(void *conn, void *targetq);
typedef void (*rw_xpc_set_ev_fn_t)(void *conn, void *handler_block);
typedef void (*rw_xpc_void_fn_t)(void *obj);

static rw_bs_lookup_fn_t orig_fp_bootstrap_look_up = NULL;
static rw_bs_lookup2_fn_t orig_fp_bootstrap_look_up2 = NULL;
static rw_xpc_create_mach_fn_t orig_fp_xpc_create_mach = NULL;
static rw_xpc_create_anon_fn_t g_fn_xpc_create = NULL;
static rw_xpc_ep_create_fn_t g_fn_xpc_ep_create = NULL;
static rw_xpc_create_from_ep_fn_t g_fn_xpc_create_from_ep = NULL;
static rw_xpc_set_tq_fn_t g_fn_xpc_set_tq = NULL;
static rw_xpc_set_ev_fn_t g_fn_xpc_set_ev = NULL;
static rw_xpc_void_fn_t g_fn_xpc_cancel = NULL;
static rw_xpc_void_fn_t g_fn_xpc_resume = NULL;
static rw_xpc_void_fn_t g_fn_xpc_release = NULL;
static pthread_mutex_t g_fp_ipc_mu = PTHREAD_MUTEX_INITIALIZER;
static volatile uint32_t g_fp_c_ipc_blocked = 0u;
static _Thread_local int t_in_fp_xpc_hook = 0;

static int
hook_fp_bootstrap_look_up(uint32_t bp, const char *service_name, uint32_t *sp)
{
	if (rw_store_should_short_circuit_bootstrap(!rw_fp_can_probe_native(), service_name)) {
		if (sp != NULL) {
			*sp = 0u;
		}
		uint32_t prior = __atomic_fetch_add(&g_fp_c_ipc_blocked, 1u, __ATOMIC_RELAXED);
		if (prior == 0u && g_store_verbose) {
			rw_log("redwood_store[%s]: short-circuited bootstrap_look_up(%s)\n",
			    g_proc, service_name);
		}
		return RW_FP_BOOTSTRAP_UNKNOWN_SERVICE;
	}
	rw_bs_lookup_fn_t orig_fn = __atomic_load_n(&orig_fp_bootstrap_look_up, __ATOMIC_ACQUIRE);
	if (orig_fn != NULL) {
		return orig_fn(bp, service_name, sp);
	}
	if (sp != NULL) {
		*sp = 0u;
	}
	return RW_FP_BOOTSTRAP_UNKNOWN_SERVICE;
}

static int
hook_fp_bootstrap_look_up2(uint32_t bp, const char *service_name, uint32_t *sp,
    pid_t target_pid, uint64_t flags)
{
	if (rw_store_should_short_circuit_bootstrap(!rw_fp_can_probe_native(), service_name)) {
		if (sp != NULL) {
			*sp = 0u;
		}
		uint32_t prior = __atomic_fetch_add(&g_fp_c_ipc_blocked, 1u, __ATOMIC_RELAXED);
		if (prior == 0u && g_store_verbose) {
			rw_log("redwood_store[%s]: short-circuited bootstrap_look_up2(%s)\n",
			    g_proc, service_name);
		}
		return RW_FP_BOOTSTRAP_UNKNOWN_SERVICE;
	}
	rw_bs_lookup2_fn_t orig_fn = __atomic_load_n(&orig_fp_bootstrap_look_up2, __ATOMIC_ACQUIRE);
	if (orig_fn != NULL) {
		return orig_fn(bp, service_name, sp, target_pid, flags);
	}
	if (sp != NULL) {
		*sp = 0u;
	}
	return RW_FP_BOOTSTRAP_UNKNOWN_SERVICE;
}

static void *
hook_fp_xpc_create_mach(const char *name, void *targetq, uint64_t flags)
{
	if (t_in_fp_xpc_hook == 0 &&
	    rw_store_should_short_circuit_bootstrap(!rw_fp_can_probe_native(), name)) {
		rw_xpc_create_anon_fn_t fn_create = __atomic_load_n(&g_fn_xpc_create, __ATOMIC_ACQUIRE);
		rw_xpc_ep_create_fn_t fn_ep = __atomic_load_n(&g_fn_xpc_ep_create, __ATOMIC_ACQUIRE);
		rw_xpc_create_from_ep_fn_t fn_from_ep = __atomic_load_n(&g_fn_xpc_create_from_ep, __ATOMIC_ACQUIRE);
		rw_xpc_set_tq_fn_t fn_set_tq = __atomic_load_n(&g_fn_xpc_set_tq, __ATOMIC_ACQUIRE);
		rw_xpc_set_ev_fn_t fn_set_ev = __atomic_load_n(&g_fn_xpc_set_ev, __ATOMIC_ACQUIRE);
		rw_xpc_void_fn_t fn_cancel = __atomic_load_n(&g_fn_xpc_cancel, __ATOMIC_ACQUIRE);
		rw_xpc_void_fn_t fn_resume = __atomic_load_n(&g_fn_xpc_resume, __ATOMIC_ACQUIRE);
		rw_xpc_void_fn_t fn_release = __atomic_load_n(&g_fn_xpc_release, __ATOMIC_ACQUIRE);
		if (fn_create != NULL && fn_ep != NULL && fn_from_ep != NULL &&
		    fn_set_ev != NULL && fn_cancel != NULL && fn_resume != NULL && fn_release != NULL) {
			static void (^const k_noop_ev)(void *) = ^(void *ev) {
				(void)ev;
			};
			t_in_fp_xpc_hook++;
			void *client = NULL;
			void *listener = fn_create(NULL, NULL);
			if (listener != NULL) {
				void *ep = fn_ep(listener);
				if (ep != NULL) {
					client = fn_from_ep(ep);
					if (client != NULL && targetq != NULL && fn_set_tq != NULL) {
						fn_set_tq(client, targetq);
					}
					fn_release(ep);
				}
				/*
				 * 23G90 __xpc_connection_dispose (0x197f88eec) enforces BOTH
				 * state==0x8 (cancelled+finalized) AND suspend_count==0 before
				 * final release; set a global no-op event handler, cancel, and
				 * resume listener so its receive right tears down cleanly with
				 * zero _xpc_api_misuse while client stays fresh and immediately
				 * observes XPC_ERROR_CONNECTION_INVALID upon caller resume.
				 */
				fn_set_ev(listener, (__bridge void *)k_noop_ev);
				fn_cancel(listener);
				fn_resume(listener);
				fn_release(listener);
			}
			t_in_fp_xpc_hook--;
			if (client != NULL) {
				uint32_t prior = __atomic_fetch_add(&g_fp_c_ipc_blocked, 1u, __ATOMIC_RELAXED);
				if (prior == 0u && g_store_verbose) {
					rw_log("redwood_store[%s]: short-circuited xpc_connection_create_mach_service(%s)\n",
					    g_proc, name);
				}
				return client;
			}
		}
	}
	rw_xpc_create_mach_fn_t orig_fn = __atomic_load_n(&orig_fp_xpc_create_mach, __ATOMIC_ACQUIRE);
	return orig_fn != NULL ? orig_fn(name, targetq, flags) : NULL;
}

static void
install_fp_ipc_hooks(void)
{
	static bool fp_ipc_done = false;
	if (!rw_store_should_install_fp_ipc_hooks(g_is_store_proc, g_is_passd, g_is_fp_guard_only,
	        rw_fp_daemon_files_present(), g_fp_force_probe)) {
		return;
	}
	pthread_mutex_lock(&g_fp_ipc_mu);
	if (fp_ipc_done) {
		pthread_mutex_unlock(&g_fp_ipc_mu);
		return;
	}
	fp_ipc_done = true;
	rw_mshook_fn_t mshook = rw_resolve_mshook();
	if (mshook == NULL) {
		pthread_mutex_unlock(&g_fp_ipc_mu);
		return;
	}
	int cnt = 0;
	void *sym_bs1 = dlsym(RTLD_DEFAULT, "bootstrap_look_up");
	void *sym_bs2 = dlsym(RTLD_DEFAULT, "bootstrap_look_up2");
	void *sym_xpc = dlsym(RTLD_DEFAULT, "xpc_connection_create_mach_service");
	if (sym_bs1 != NULL) {
		mshook(sym_bs1, (void *)hook_fp_bootstrap_look_up, (void **)&orig_fp_bootstrap_look_up);
		cnt++;
	}
	if (sym_bs2 != NULL && sym_bs2 != sym_bs1) {
		mshook(sym_bs2, (void *)hook_fp_bootstrap_look_up2, (void **)&orig_fp_bootstrap_look_up2);
		cnt++;
	}
	if (sym_xpc != NULL) {
		rw_xpc_create_anon_fn_t fn_create =
		    (rw_xpc_create_anon_fn_t)dlsym(RTLD_DEFAULT, "xpc_connection_create");
		rw_xpc_ep_create_fn_t fn_ep =
		    (rw_xpc_ep_create_fn_t)dlsym(RTLD_DEFAULT, "xpc_endpoint_create");
		rw_xpc_create_from_ep_fn_t fn_from_ep =
		    (rw_xpc_create_from_ep_fn_t)dlsym(RTLD_DEFAULT, "xpc_connection_create_from_endpoint");
		rw_xpc_set_tq_fn_t fn_set_tq =
		    (rw_xpc_set_tq_fn_t)dlsym(RTLD_DEFAULT, "xpc_connection_set_target_queue");
		rw_xpc_set_ev_fn_t fn_set_ev =
		    (rw_xpc_set_ev_fn_t)dlsym(RTLD_DEFAULT, "xpc_connection_set_event_handler");
		rw_xpc_void_fn_t fn_cancel =
		    (rw_xpc_void_fn_t)dlsym(RTLD_DEFAULT, "xpc_connection_cancel");
		rw_xpc_void_fn_t fn_resume =
		    (rw_xpc_void_fn_t)dlsym(RTLD_DEFAULT, "xpc_connection_resume");
		rw_xpc_void_fn_t fn_release =
		    (rw_xpc_void_fn_t)dlsym(RTLD_DEFAULT, "xpc_release");
		if (fn_create != NULL && fn_ep != NULL && fn_from_ep != NULL &&
		    fn_set_ev != NULL && fn_cancel != NULL && fn_resume != NULL && fn_release != NULL) {
			__atomic_store_n(&g_fn_xpc_create, fn_create, __ATOMIC_RELEASE);
			__atomic_store_n(&g_fn_xpc_ep_create, fn_ep, __ATOMIC_RELEASE);
			__atomic_store_n(&g_fn_xpc_create_from_ep, fn_from_ep, __ATOMIC_RELEASE);
			__atomic_store_n(&g_fn_xpc_set_tq, fn_set_tq, __ATOMIC_RELEASE);
			__atomic_store_n(&g_fn_xpc_set_ev, fn_set_ev, __ATOMIC_RELEASE);
			__atomic_store_n(&g_fn_xpc_cancel, fn_cancel, __ATOMIC_RELEASE);
			__atomic_store_n(&g_fn_xpc_resume, fn_resume, __ATOMIC_RELEASE);
			__atomic_store_n(&g_fn_xpc_release, fn_release, __ATOMIC_RELEASE);
			mshook(sym_xpc, (void *)hook_fp_xpc_create_mach, (void **)&orig_fp_xpc_create_mach);
			cnt++;
		}
	}
	__atomic_thread_fence(__ATOMIC_RELEASE);
	pthread_mutex_unlock(&g_fp_ipc_mu);
	if (cnt > 0) {
		rw_record_boot_hooks(RW_GRP_FP, cnt);
		if (g_store_verbose) {
			rw_log("redwood_store[%s]: installed FairPlay C-IPC short-circuit hooks (%d)\n",
			    g_proc, cnt);
		}
	}
}

static void
install_fp_guard_hooks(void)
{
	static int done_fp_ctx = 0;
	static int done_kb_fp = 0;
	static int done_ss_fp = 0;
	static int done_sap_ctx = 0;
	static int done_fp_xpc = 0;
	static int done_ua_nil = 0;

	if (!rw_store_proc_wants_fp_guard_w22(g_is_store_proc, g_is_passd, g_is_fp_guard_only)) {
		return;
	}
	if (!done_fp_ctx && objc_getClass("AMSFairPlayContext") != Nil) {
		if (rw_hook_method("AMSFairPlayContext", "fairplayContextIDWithError:", false,
		        (IMP)hook_ams_fp_ctx_id, (IMP *)&orig_ams_fp_ctx_id)) {
			done_fp_ctx = 1;
			rw_record_boot_hooks(RW_GRP_FP, 1);
		}
	}
	if (!done_kb_fp && objc_getClass("AMSKeybag") != Nil) {
		int cnt = 0;
		cnt += rw_hook_method("AMSKeybag", "fairplayContextWithError:", false,
		    (IMP)hook_kb_fp_ctx, (IMP *)&orig_kb_fp_ctx) ? 1 : 0;
		cnt += rw_hook_method("AMSKeybag", "fairplayContextWithErrorForSwift:", false,
		    (IMP)hook_kb_fp_ctx_swift, (IMP *)&orig_kb_fp_ctx_swift) ? 1 : 0;
		cnt += rw_hook_method("AMSKeybag", "importDiversityBagWithData:error:", false,
		    (IMP)hook_kb_import_div, (IMP *)&orig_kb_import_div) ? 1 : 0;
		if (cnt > 0) {
			done_kb_fp = 1;
			rw_record_boot_hooks(RW_GRP_FP, cnt);
		}
	}
	if (!done_ss_fp &&
	    (objc_getClass("SSDevice") != Nil || objc_getClass("SSVFairPlaySubscriptionController") != Nil)) {
		int cnt = 0;
		cnt += rw_hook_method("SSDevice", "_fairPlayDeviceTypeString", false,
		    (IMP)hook_ss_fp_devtype, (IMP *)&orig_ss_fp_devtype) ? 1 : 0;
		cnt += rw_hook_method("SSVFairPlaySubscriptionController", "_enumerateSubscriptionInfoUsingBlock:", false,
		    (IMP)hook_ssv_sub_enum, (IMP *)&orig_ssv_sub_enum) ? 1 : 0;
		cnt += rw_hook_method("SSVFairPlaySubscriptionController", "subscriptionStatusForAccountUniqueIdentifier:", false,
		    (IMP)hook_ssv_sub_status, (IMP *)&orig_ssv_sub_status) ? 1 : 0;
		cnt += rw_hook_method("SSVFairPlaySubscriptionController", "stopSubscriptionLease:", false,
		    (IMP)hook_ssv_sub_stop, (IMP *)&orig_ssv_sub_stop) ? 1 : 0;
		cnt += rw_hook_method("SSVFairPlaySubscriptionController", "importSubscriptionKeyBagData:returningError:", false,
		    (IMP)hook_ssv_sub_import1, (IMP *)&orig_ssv_sub_import1) ? 1 : 0;
		cnt += rw_hook_method("SSVFairPlaySubscriptionController", "importSubscriptionKeyBagData:leaseInfoData:returningError:", false,
		    (IMP)hook_ssv_sub_import2, (IMP *)&orig_ssv_sub_import2) ? 1 : 0;
		cnt += rw_hook_method("SSVFairPlaySubscriptionController",
		    "generateSubscriptionBagRequestWithAccountUniqueIdentifier:transactionType:machineIDData:returningSubscriptionBagData:error:",
		    false, (IMP)hook_ssv_sub_genbag, (IMP *)&orig_ssv_sub_genbag) ? 1 : 0;
		if (cnt > 0) {
			done_ss_fp = 1;
			rw_record_boot_hooks(RW_GRP_FP, cnt);
		}
	}
	if (!done_sap_ctx && objc_getClass("SSVFairPlaySAPContext") != Nil) {
		if (rw_hook_method("SSVFairPlaySAPContext", "initWithSAPVersion:", false,
		        (IMP)hook_ssv_sap_ctx_init, (IMP *)&orig_ssv_sap_ctx_init)) {
			done_sap_ctx = 1;
			rw_record_boot_hooks(RW_GRP_FP, 1);
		}
	}
	if (!done_fp_xpc && objc_getClass("NSXPCConnection") != Nil) {
		if (rw_hook_method("NSXPCConnection", "initWithMachServiceName:options:", false,
		        (IMP)hook_fp_xpc_init_mach, (IMP *)&orig_fp_xpc_init_mach)) {
			done_fp_xpc = 1;
			rw_record_boot_hooks(RW_GRP_FP, 1);
		}
	}
	if (!done_ua_nil && (g_is_passd || g_is_fp_guard_only) && objc_getClass("AMSUserAgent") != Nil) {
		if (rw_hook_method("AMSUserAgent", "_sharedComponentFairPlayDeviceType", false,
		        (IMP)hook_fp_devtype_nil_only, NULL)) {
			done_ua_nil = 1;
			rw_record_boot_hooks(RW_GRP_FP, 1);
		}
	}
	if (g_is_fp_guard_only && done_fp_ctx && done_kb_fp && done_ss_fp && done_sap_ctx && done_fp_xpc && done_ua_nil) {
		__atomic_store_n(&g_fp_guard_only_all_done, 1, __ATOMIC_RELEASE);
		if (g_is_itunescloudd) {
			__atomic_store_n(&g_itunescloudd_all_done, 1, __ATOMIC_RELEASE);
		}
	}
}

/* ============================================================================
 * PART 1B: RedwoodMetal NBFunction.functionConstantsDictionary -> MTLFunctionConstant
 * Fixes Swift VFX.framework Dictionary._unconditionallyBridgeFromObjectiveC
 * (swift_dynamicCastFailure because NBFunctionConstant inherits from NSObject).
 * ============================================================================ */
static id (*orig_nb_func_consts)(id, SEL);
static volatile int g_metal_vfx_hooked = 0;
static pthread_mutex_t g_metal_vfx_mu = PTHREAD_MUTEX_INITIALIZER;

static id
hook_nb_func_consts(id self, SEL _cmd)
{
	if (orig_nb_func_consts == NULL) {
		return nil;
	}
	static char kRwNbFuncConstsKey;
	id cached = objc_getAssociatedObject(self, &kRwNbFuncConstsKey);
	if (cached != nil) {
		if (cached == (id)kCFBooleanFalse) {
			return orig_nb_func_consts(self, _cmd);
		}
		return cached;
	}
	id raw = orig_nb_func_consts(self, _cmd);
	if (raw == nil || ![raw isKindOfClass:[NSDictionary class]]) {
		return raw;
	}
	NSDictionary *dict = (NSDictionary *)raw;
	if (dict.count == 0) {
		objc_setAssociatedObject(self, &kRwNbFuncConstsKey, (id)kCFBooleanFalse, OBJC_ASSOCIATION_RETAIN);
		return dict;
	}
	static Class s_mtlBaseCls = Nil;
	static Class s_mtlIntCls = Nil;
	static SEL s_initSel = NULL;
	static SEL s_nameSel = NULL;
	static SEL s_typeSel = NULL;
	static SEL s_indexSel = NULL;
	static SEL s_isReqSel = NULL;
	static SEL s_reqSel = NULL;
	static BOOL s_canInit = NO;
	static dispatch_once_t s_mtlOnce;
	dispatch_once(&s_mtlOnce, ^{
		s_mtlBaseCls = objc_getClass("MTLFunctionConstant");
		s_mtlIntCls = objc_getClass("MTLFunctionConstantInternal");
		s_initSel = sel_registerName("initWithName:type:index:required:");
		s_nameSel = sel_registerName("name");
		s_typeSel = sel_registerName("type");
		s_indexSel = sel_registerName("index");
		s_isReqSel = sel_registerName("isRequired");
		s_reqSel = sel_registerName("required");
		s_canInit = (s_mtlBaseCls != Nil && s_mtlIntCls != Nil &&
		    [s_mtlIntCls instancesRespondToSelector:s_initSel]);
	});
	if (!s_canInit) {
		return dict;
	}
	typedef id (*mtl_fc_init_fn_t)(__attribute__((ns_consumed)) id, SEL, NSString *, NSUInteger,
	    NSUInteger, BOOL) __attribute__((ns_returns_retained));
	BOOL needsWrap = NO;
	for (id k in dict) {
		id v = dict[k];
		if (![v isKindOfClass:s_mtlBaseCls]) {
			needsWrap = YES;
			break;
		}
	}
	if (!needsWrap) {
		objc_setAssociatedObject(self, &kRwNbFuncConstsKey, (id)kCFBooleanFalse, OBJC_ASSOCIATION_RETAIN);
		return dict;
	}
	NSMutableDictionary *out = [NSMutableDictionary dictionaryWithCapacity:dict.count];
	for (id k in dict) {
		id v = dict[k];
		if ([v isKindOfClass:s_mtlBaseCls]) {
			out[k] = v;
			continue;
		}
		NSString *cname = nil;
		if ([v respondsToSelector:s_nameSel]) {
			cname = ((NSString *(*)(id, SEL))objc_msgSend)(v, s_nameSel);
		}
		if (cname == nil && [k isKindOfClass:[NSString class]]) {
			cname = (NSString *)k;
		}
		if (cname == nil) {
			continue;
		}
		NSUInteger ctype = 0;
		if ([v respondsToSelector:s_typeSel]) {
			ctype = ((NSUInteger (*)(id, SEL))objc_msgSend)(v, s_typeSel);
		}
		NSUInteger cindex = 0;
		if ([v respondsToSelector:s_indexSel]) {
			cindex = ((NSUInteger (*)(id, SEL))objc_msgSend)(v, s_indexSel);
		}
		BOOL creq = NO;
		if ([v respondsToSelector:s_isReqSel]) {
			creq = ((BOOL (*)(id, SEL))objc_msgSend)(v, s_isReqSel);
		} else if ([v respondsToSelector:s_reqSel]) {
			creq = ((BOOL (*)(id, SEL))objc_msgSend)(v, s_reqSel);
		}
		id allocObj = ((rw_objc_alloc_fn_t)objc_msgSend)((id)s_mtlIntCls, sel_registerName("alloc"));
		id realFc = allocObj != nil
		    ? ((mtl_fc_init_fn_t)objc_msgSend)(allocObj, s_initSel, cname, ctype, cindex, creq)
		    : nil;
		if (realFc != nil) {
			out[k] = realFc;
		}
	}
	NSDictionary *immutable = [out copy];
	if (immutable != nil) {
		objc_setAssociatedObject(self, &kRwNbFuncConstsKey, immutable, OBJC_ASSOCIATION_RETAIN);
		return immutable;
	}
	return out;
}

static void
try_hook_metal_vfx(void)
{
	if (__atomic_load_n(&g_metal_vfx_hooked, __ATOMIC_ACQUIRE)) {
		return;
	}
	pthread_mutex_lock(&g_metal_vfx_mu);
	if (!__atomic_load_n(&g_metal_vfx_hooked, __ATOMIC_RELAXED) &&
	    objc_getClass("NBFunction") != Nil &&
	    rw_hook_method("NBFunction", "functionConstantsDictionary", false,
	        (IMP)hook_nb_func_consts, (IMP *)&orig_nb_func_consts)) {
		__atomic_store_n(&g_metal_vfx_hooked, 1, __ATOMIC_RELEASE);
		pthread_mutex_unlock(&g_metal_vfx_mu);
		rw_record_boot_hooks(RW_GRP_VFX, 1);
		if (g_store_verbose) {
			rw_log("redwood_store[%s]: hooked NBFunction.functionConstantsDictionary -> MTLFunctionConstantInternal\n",
			    g_proc);
		}
		return;
	}
	pthread_mutex_unlock(&g_metal_vfx_mu);
}

/* NSPPrivateAccessTokenFetcher fast error (eliminates 30s timeout stall) */
static void (*orig_pat_fetch)(id, SEL, dispatch_queue_t, id);
static volatile int g_pat_hooked = 0;

static void
hook_pat_fetch(id self, SEL _cmd, dispatch_queue_t queue, id handler)
{
	(void)self;
	(void)_cmd;
	if (handler == nil) {
		return;
	}
	static int logged = 0;
	if (__atomic_fetch_add(&logged, 1, __ATOMIC_RELAXED) < 2) {
		rw_log("redwood_store[%s]: PAT unavailable -> immediate fallback\n", g_proc);
	}
	void (^done)(NSData *, NSError *) = [(void (^)(NSData *, NSError *))handler copy];
	NSError *err = [NSError errorWithDomain:@"NSPErrorDomain"
	                                   code:1
	                               userInfo:@{ NSLocalizedDescriptionKey: @"PAT unavailable on device" }];
	dispatch_queue_t q = queue != nil ? queue : dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0);
	dispatch_async(q, ^{
		done(nil, err);
	});
}

static void
try_hook_pat(void)
{
	if (g_pat_hooked) {
		return;
	}
	if (rw_hook_method("NSPPrivateAccessTokenFetcher", "fetchTokenWithQueue:completionHandler:",
	        false, (IMP)hook_pat_fetch, (IMP *)&orig_pat_fetch)) {
		g_pat_hooked = 1;
		rw_record_boot_hooks(RW_GRP_PAT, 1);
		if (g_store_verbose) {
			rw_log("redwood_store[%s]: hooked NSPPrivateAccessTokenFetcher\n", g_proc);
		}
	}
}

static void
install_mescal_hooks(void)
{
	static int done_ams = 0;
	static int done_ssv = 0;
	if (!done_ams &&
	    (objc_getClass("AMSMescalSession") != Nil ||
	     objc_getClass("AMSMescal") != Nil ||
	     objc_getClass("AMSMescalFairPlay") != Nil)) {
		int cnt = 0;
		cnt += rw_hook_method("AMSMescalSession", "initWithType:", false,
		    (IMP)hook_mescal_session_initType, (IMP *)&orig_mescal_session_initType) ? 1 : 0;
		cnt += rw_hook_method("AMSMescalSession", "signData:bag:error:", false,
		    (IMP)hook_mescal_session_signErr, (IMP *)&orig_mescal_session_signErr) ? 1 : 0;
		cnt += rw_hook_method("AMSMescalSession", "signData:bag:", false,
		    (IMP)hook_mescal_session_signBag, (IMP *)&orig_mescal_session_signBag) ? 1 : 0;
		cnt += rw_hook_method("AMSMescalSession", "primeSignatureForData:bag:", false,
		    (IMP)hook_mescal_session_primeSigBag, (IMP *)&orig_mescal_session_primeSigBag) ? 1 : 0;
		cnt += rw_hook_method("AMSMescalSession", "primeSignatureForData:bag:error:", false,
		    (IMP)hook_mescal_session_primeSigErr, (IMP *)&orig_mescal_session_primeSigErr) ? 1 : 0;
		cnt += rw_hook_method("AMSMescalSession", "verifyPrimeSignature:", false,
		    (IMP)hook_mescal_session_verifyPrime, (IMP *)&orig_mescal_session_verifyPrime) ? 1 : 0;
		cnt += rw_hook_method("AMSMescalSession", "verifyPrimeSignature:error:", false,
		    (IMP)hook_mescal_session_verifyPrimeErr, (IMP *)&orig_mescal_session_verifyPrimeErr) ? 1 : 0;
		cnt += rw_hook_method("AMSMescal", "signaturePromiseFromData:type:bag:", true,
		    (IMP)hook_mescal_sigPromise, (IMP *)&orig_mescal_sigPromise) ? 1 : 0;
		cnt += rw_hook_method("AMSMescalFairPlay", "signData:error:", false,
		    (IMP)hook_fp_signData, (IMP *)&orig_fp_signData) ? 1 : 0;
		cnt += rw_hook_method("AMSMescalFairPlay", "primingSignatureForData:error:", false,
		    (IMP)hook_fp_primingSignData, (IMP *)&orig_fp_primingSignData) ? 1 : 0;
		cnt += rw_hook_method("AMSMescalFairPlay", "initWithMescalType:logKey:error:", false,
		    (IMP)hook_fp_initType, (IMP *)&orig_fp_initType) ? 1 : 0;
		cnt += rw_hook_method("AMSMescalFairPlay", "exchangeData:error:", false,
		    (IMP)hook_fp_exchangeData, (IMP *)&orig_fp_exchangeData) ? 1 : 0;
		cnt += rw_hook_method("AMSMescalFairPlay", "isComplete", false,
		    (IMP)hook_fp_isComplete, (IMP *)&orig_fp_isComplete) ? 1 : 0;
		cnt += rw_hook_method("AMSMescalFairPlay", "verifySignature:forData:error:", false,
		    (IMP)hook_fp_verifySig, (IMP *)&orig_fp_verifySig) ? 1 : 0;
		cnt += rw_hook_method("AMSMescalFairPlay", "verifyPrimeSignature:error:", false,
		    (IMP)hook_fp_verifyPrime, (IMP *)&orig_fp_verifyPrime) ? 1 : 0;
		if (cnt > 0) {
			done_ams = 1;
			rw_record_boot_hooks(RW_GRP_MESCAL, cnt);
			if (g_store_verbose) {
				rw_log("redwood_store[%s]: mescal hooks installed (%d)\n", g_proc, cnt);
			}
		}
	}
	if (!done_ssv && g_is_store_proc && objc_getClass("SSVFairPlaySAPSession") != Nil) {
		int cnt = 0;
		cnt += rw_hook_method("SSVFairPlaySAPSession", "signatureWithData:error:", false,
		    (IMP)hook_ssv_sig_err, (IMP *)&orig_ssv_sig_err) ? 1 : 0;
		cnt += rw_hook_method("SSVFairPlaySAPSession", "_signData:error:", false,
		    (IMP)hook_ssv_isign_err, (IMP *)&orig_ssv_isign_err) ? 1 : 0;
		cnt += rw_hook_method("SSVFairPlaySAPSession", "signData:completionBlock:", false,
		    (IMP)hook_ssv_sign_comp, (IMP *)&orig_ssv_sign_comp) ? 1 : 0;
		cnt += rw_hook_method("SSVFairPlaySAPSession", "primed", false,
		    (IMP)hook_ssv_primed, (IMP *)&orig_ssv_primed) ? 1 : 0;
		if (cnt > 0) {
			done_ssv = 1;
			rw_record_boot_hooks(RW_GRP_SSV, cnt);
			if (g_store_verbose) {
				rw_log("redwood_store[%s]: SSVFairPlaySAPSession hooks installed (%d)\n", g_proc, cnt);
			}
		}
	}
	install_fp_guard_hooks();
}

/* ============================================================================
 * PART 2: App Store catalog / accountsd / icon / network compatibility
 * ============================================================================ */

static pthread_mutex_t g_token_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_token_cv = PTHREAD_COND_INITIALIZER;
static char g_api_token[1536] = "";

static void
rw_capture_api_token(NSData *data)
{
	if (data == nil || data.length < 40 || data.length > 65536) {
		return;
	}
	NSString *str = [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding];
	if (str == nil) {
		return;
	}
	const char *body = str.UTF8String;
	if (body == NULL) {
		return;
	}
	char best[1536] = "";
	size_t best_len = 0;
	for (const char *p = body; *p != '\0'; p++) {
		if (*p == '"') {
			const char *end = strchr(p + 1, '"');
			if (end == NULL) {
				break;
			}
			size_t len = (size_t)(end - p - 1);
			if (len > best_len && len < sizeof(best)) {
				best_len = len;
				memcpy(best, p + 1, len);
				best[len] = '\0';
			}
			p = end;
		}
	}
	if (best_len > 40) {
		pthread_mutex_lock(&g_token_mu);
		bool changed = (strcmp(g_api_token, best) != 0);
		if (changed) {
			strlcpy(g_api_token, best, sizeof(g_api_token));
			pthread_cond_broadcast(&g_token_cv);
		}
		pthread_mutex_unlock(&g_token_mu);
		if (changed) {
			rw_log("redwood_store[%s]: captured storefront apiToken (%zu chars)\n", g_proc, best_len);
		}
	}
}

static id
rw_make_media_token(void)
{
	Class tokCls = objc_getClass("AMSMediaToken");
	if (tokCls == Nil) {
		return nil;
	}
	char buf[1536] = "";
	pthread_mutex_lock(&g_token_mu);
	strlcpy(buf, g_api_token, sizeof(buf));
	pthread_mutex_unlock(&g_token_mu);

	NSString *tokStr = buf[0] != '\0' ? [NSString stringWithUTF8String:buf] : @"redwood-media-token";
	NSDate *exp = [NSDate dateWithTimeIntervalSinceNow:36000.0];
	typedef id (*rw_media_tok_init_fn_t)(__attribute__((ns_consumed)) id, SEL, id, id, double, BOOL)
	    __attribute__((ns_returns_retained));
	id alloc = ((rw_objc_alloc_fn_t)objc_msgSend)((id)tokCls, sel_registerName("alloc"));
	if (alloc == nil) {
		return nil;
	}
	return ((rw_media_tok_init_fn_t)objc_msgSend)(
	    alloc, sel_registerName("initWithString:expirationDate:lifetime:valid:"),
	    tokStr, exp, 36000.0, YES);
}

/* accountsd: initialize iTunes Store account type once on daemon queue */
static id (*orig_acd_moc)(id, SEL);
static id
hook_acd_moc(id self, SEL _cmd)
{
	static int ran = 0;
	id ctx = orig_acd_moc != NULL ? orig_acd_moc(self, _cmd) : nil;
	if (__atomic_exchange_n(&ran, 1, __ATOMIC_ACQ_REL) == 0) {
		Class initCls = objc_getClass("ACDDatabaseInitializer");
		if (initCls != Nil) {
			id alloc = ((rw_objc_alloc_fn_t)objc_msgSend)((id)initCls, sel_registerName("alloc"));
			id initr = alloc != nil ? ((rw_objc_init1_fn_t)objc_msgSend)(
			    alloc, sel_registerName("initWithDatabaseConnection:"), self) : nil;
			if (initr != nil) {
				((void (*)(id, SEL))objc_msgSend)(initr, sel_registerName("_addiTunesStoreAccountType"));
				NSError *err = nil;
				BOOL ok = ((BOOL (*)(id, SEL, NSError *__autoreleasing *))objc_msgSend)(
				    self, sel_registerName("saveWithError:"), &err);
				if (rw_store_should_emit_routine_console(g_store_verbose, !ok || err != nil)) {
					rw_log("redwood_store[accountsd]: _addiTunesStoreAccountType saved=%d err=%s\n",
					    ok ? 1 : 0, err ? err.localizedDescription.UTF8String : "none");
				}
			}
		}
	}
	return ctx;
}

/* Storefront getters */
static id (*orig_ams_storefront)(id, SEL);
static id
hook_ams_storefront(id self, SEL _cmd)
{
	id was = orig_ams_storefront != NULL ? orig_ams_storefront(self, _cmd) : nil;
	return was != nil ? was : g_storefront;
}

static id (*orig_ams_storefront_media)(id, SEL, id);
static id
hook_ams_storefront_media(id self, SEL _cmd, id mediaType)
{
	id was = orig_ams_storefront_media != NULL ? orig_ams_storefront_media(self, _cmd, mediaType) : nil;
	return was != nil ? was : g_storefront;
}

static id (*orig_cached_storefront)(id, SEL);
static id
hook_cached_storefront(id self, SEL _cmd)
{
	id was = orig_cached_storefront != NULL ? orig_cached_storefront(self, _cmd) : nil;
	return was != nil ? was : g_storefront;
}

static id (*orig_bag_storefront_fixed)(id, SEL, id);
static id
hook_bag_storefront_fixed(id self, SEL _cmd, id mediaType)
{
	id was = orig_bag_storefront_fixed != NULL ? orig_bag_storefront_fixed(self, _cmd, mediaType) : nil;
	return was != nil ? was : g_storefront;
}

static id (*orig_bag_storefront_active)(id, SEL, id);
static id
hook_bag_storefront_active(id self, SEL _cmd, id mediaType)
{
	id was = orig_bag_storefront_active != NULL ? orig_bag_storefront_active(self, _cmd, mediaType) : nil;
	return was != nil ? was : g_storefront;
}

static NSString *rw_anisette_configured_url(void);

static void (*orig_ams_set_storefront_media)(id, SEL, id, id);
static void
hook_ams_set_storefront_media(id self, SEL _cmd, id storefront, id mediaType)
{
	id effSf = storefront;
	if ([storefront isKindOfClass:[NSString class]] && rw_anisette_configured_url() != nil) {
		const char *newStr = [(NSString *)storefront UTF8String];
		const char *oldStr = NULL;
		id oldObj = nil;
		if (self != nil) {
			if (orig_ams_storefront_media != NULL) {
				oldObj = orig_ams_storefront_media(self, sel_registerName("ams_storefrontForMediaType:"), mediaType);
			} else if (mediaType != nil && [self respondsToSelector:sel_registerName("ams_storefrontForMediaType:")]) {
				oldObj = ((id (*)(id, SEL, id))objc_msgSend)(self, sel_registerName("ams_storefrontForMediaType:"), mediaType);
			} else if ([self respondsToSelector:sel_registerName("ams_storefront")]) {
				oldObj = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("ams_storefront"));
			}
		}
		if ([oldObj isKindOfClass:[NSString class]]) {
			oldStr = [(NSString *)oldObj UTF8String];
		}
		char normBuf[64];
		if (rw_store_normalize_ios_storefront(newStr, oldStr, normBuf, sizeof(normBuf))) {
			effSf = [NSString stringWithUTF8String:normBuf];
			rw_log("redwood_store[%s]: normalized macOS storefront suffix -> %s\n", g_proc, normBuf);
		}
	}
	if (orig_ams_set_storefront_media != NULL) {
		orig_ams_set_storefront_media(self, _cmd, effSf, mediaType);
	}
}

/* Deadlock & compatibility guards */
static NSDictionary *rw_fetch_anisette_headers_ex(bool include_gsa_meta);

static id (*orig_fp_devtype)(id, SEL);
static id
hook_fp_devtype(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return @"REDWOOD-STORE-CLIENT";
}

/*
 * accountsd-specific -[AMSUserAgent _sharedComponentFairPlayDeviceType]:
 * 23G90 AppleMediaServices (0x1932ea7a0) formats "dt:%lu" or returns nil when
 * AMSFairPlayGetDeviceType fails (-42184). In default native iOS "fast" mode we
 * return nil (suppressing -42184 without injecting dt:1, so Apple refreshes iOS
 * mz_at0-<pod> cookies and ,29 storefront). Only emit "dt:1" if explicitly opted
 * into "mac-fast" via auth_native_mode.txt.
 */
static id (*orig_fp_devtype_acd)(id, SEL);
static id
hook_fp_devtype_accountsd(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	if (rw_accountsd_wants_dt1_live()) {
		return @"dt:1";
	}
	return nil;
}

static id
rw_account_continue_block(id self, SEL _cmd, id block)
{
	(void)_cmd;
	if (block != nil) {
		void (^cb)(id, id) = (void (^)(id, id))block;
		cb(self, nil);
	}
	Class promiseCls = objc_getClass("AMSPromise");
	return promiseCls != Nil ? ((id (*)(id, SEL, id))objc_msgSend)(
	    (id)promiseCls, sel_registerName("promiseWithResult:"), nil) : nil;
}

static void
rw_teach_account_promise(void)
{
	static int done = 0;
	if (__atomic_load_n(&done, __ATOMIC_ACQUIRE)) {
		return;
	}
	Class acctCls = objc_getClass("ACAccount");
	if (acctCls == Nil) {
		return;
	}
	if (__atomic_exchange_n(&done, 1, __ATOMIC_ACQ_REL) != 0) {
		return;
	}
	if (class_getInstanceMethod(acctCls, sel_registerName("continueWithBlock:")) == NULL) {
		class_addMethod(acctCls, sel_registerName("continueWithBlock:"), (IMP)rw_account_continue_block, "@@:@?");
	}
	if (class_getInstanceMethod(acctCls, sel_registerName("thenWithBlock:")) == NULL) {
		class_addMethod(acctCls, sel_registerName("thenWithBlock:"), (IMP)rw_account_continue_block, "@@:@?");
	}
}

static id (*orig_acct_for_media)(id, SEL, id, BOOL);
static _Thread_local int t_in_acct_for_media = 0;
static id
hook_acct_for_media(id self, SEL _cmd, id mediaType, BOOL updateSf)
{
	/* On iOS 27.3.1, ams_localiTunesAccount can re-enter _ams_localiTunesAccountForAccountMediaType:updateStorefront:;
	 * guard against infinite recursion (stack overflow in appstored). */
	if (t_in_acct_for_media > 0) {
		return orig_acct_for_media != NULL ? orig_acct_for_media(self, _cmd, mediaType, updateSf) : nil;
	}
	rw_teach_account_promise();
	t_in_acct_for_media++;
	id local = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("ams_localiTunesAccount"));
	t_in_acct_for_media--;
	Class promiseCls = objc_getClass("AMSPromise");
	if (rw_store_acct_for_media_decide(local != nil, promiseCls != Nil) == RW_LOCAL_ACCT_PROMISE_LOCAL) {
		return ((id (*)(id, SEL, id))objc_msgSend)((id)promiseCls, sel_registerName("promiseWithResult:"), local);
	}
	if (orig_acct_for_media != NULL) {
		return orig_acct_for_media(self, _cmd, mediaType, updateSf);
	}
	return nil;
}

static id (*orig_update_sf)(id, SEL, id);
static id
hook_update_sf(id self, SEL _cmd, id account)
{
	Class bpCls = objc_getClass("AMSBinaryPromise");
	if (bpCls != Nil) {
		return ((id (*)(id, SEL))objc_msgSend)((id)bpCls, sel_registerName("promiseWithSuccess"));
	}
	if (orig_update_sf != NULL) {
		return orig_update_sf(self, _cmd, account);
	}
	return nil;
}

static void (*orig_asd_start_purchase)(id, SEL, id, id);
static void
hook_asd_start_purchase(id self, SEL _cmd, id purchase, id handler)
{
	long long item_id = 0;
	NSString *bidStr = nil;
	if (purchase != nil) {
		SEL itemSel = sel_registerName("itemID");
		if ([purchase respondsToSelector:itemSel]) {
			id num = ((id (*)(id, SEL))objc_msgSend)(purchase, itemSel);
			if ([num isKindOfClass:[NSNumber class]]) {
				item_id = [(NSNumber *)num longLongValue];
			}
		}
		SEL bidSel = sel_registerName("bundleID");
		if ([purchase respondsToSelector:bidSel]) {
			id bid = ((id (*)(id, SEL))objc_msgSend)(purchase, bidSel);
			if ([bid isKindOfClass:[NSString class]]) {
				bidStr = (NSString *)bid;
			}
		}
	}
	const char *bundle = (bidStr != nil && bidStr.UTF8String != NULL && bidStr.UTF8String[0] != '\0')
	    ? bidStr.UTF8String : "nil";
	rw_log("redwood_store[%s]: ASDPurchaseManager startPurchase item=%lld bundle=%s\n",
	    g_proc, item_id, bundle);
	if (orig_asd_start_purchase != NULL) {
		orig_asd_start_purchase(self, _cmd, purchase, handler);
	}
}

static NSString *rw_anisette_configured_url(void);
static void rw_dd_capture_purchase_bag(id bag);

static pthread_mutex_t g_buy_account_mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_buy_account_dsid = 0ULL;
static NSString *g_buy_account_name = nil;

static uint64_t
rw_pp_extract_u64(id obj)
{
	if ([obj isKindOfClass:[NSNumber class]]) {
		long long v = [(NSNumber *)obj longLongValue];
		return v > 0 ? (uint64_t)v : 0ULL;
	}
	if ([obj isKindOfClass:[NSString class]]) {
		uint64_t parsed = 0ULL;
		if (rw_anisette_parse_u64_strict([(NSString *)obj UTF8String], &parsed)) {
			return parsed;
		}
	}
	return 0ULL;
}

static pthread_mutex_t g_buy_free_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_last_buy_is_free = -1;
static int64_t g_last_buy_free_ms = 0LL;
struct rw_item_free_entry {
	uint64_t item_id;
	int is_free;
	int64_t ts_ms;
};
static struct rw_item_free_entry g_item_free_map[32];
static unsigned g_item_free_next = 0u;

static void
rw_record_buy_is_free(uint64_t itemId, int isFree)
{
	if (isFree != 0 && isFree != 1) return;
	int64_t nowMs = rw_monotonic_ms();
	pthread_mutex_lock(&g_buy_free_mu);
	g_last_buy_is_free = isFree;
	g_last_buy_free_ms = nowMs;
	if (itemId > 0ULL) {
		for (unsigned i = 0u; i < 32u; i++) {
			if (g_item_free_map[i].item_id == itemId) {
				g_item_free_map[i].is_free = isFree;
				g_item_free_map[i].ts_ms = nowMs;
				pthread_mutex_unlock(&g_buy_free_mu);
				return;
			}
		}
		unsigned slot = g_item_free_next % 32u;
		g_item_free_next++;
		g_item_free_map[slot].item_id = itemId;
		g_item_free_map[slot].is_free = isFree;
		g_item_free_map[slot].ts_ms = nowMs;
	}
	pthread_mutex_unlock(&g_buy_free_mu);
}

static bool
rw_lookup_buy_is_free(uint64_t itemId, bool *outIsFree)
{
	if (outIsFree == NULL) return false;
	*outIsFree = false;
	int64_t nowMs = rw_monotonic_ms();
	pthread_mutex_lock(&g_buy_free_mu);
	if (itemId > 0ULL) {
		for (unsigned i = 0u; i < 32u; i++) {
			if (g_item_free_map[i].item_id == itemId &&
			    g_item_free_map[i].ts_ms > 0LL &&
			    nowMs >= g_item_free_map[i].ts_ms &&
			    (nowMs - g_item_free_map[i].ts_ms) <= 120000LL) {
				*outIsFree = (g_item_free_map[i].is_free == 1);
				pthread_mutex_unlock(&g_buy_free_mu);
				return true;
			}
		}
	}
	if ((g_last_buy_is_free == 0 || g_last_buy_is_free == 1) &&
	    g_last_buy_free_ms > 0LL &&
	    nowMs >= g_last_buy_free_ms &&
	    (nowMs - g_last_buy_free_ms) <= 120000LL) {
		*outIsFree = (g_last_buy_is_free == 1);
		pthread_mutex_unlock(&g_buy_free_mu);
		return true;
	}
	pthread_mutex_unlock(&g_buy_free_mu);
	return false;
}

static id (*orig_ams_encode_purchase)(id, SEL);
static id
hook_ams_encode_purchase(id self, SEL _cmd)
{
	int has_acct = 0;
	int is_free = -1;
	int has_bp = 0;
	int stripped_thin = 0;
	uint64_t bpItemId = 0ULL;
	SEL bagSel = sel_registerName("bag");
	if (g_is_appstored && self != nil && [self respondsToSelector:bagSel]) {
		id bag = ((id (*)(id, SEL))objc_msgSend)(self, bagSel);
		if (bag != nil) {
			rw_dd_capture_purchase_bag(bag);
		}
	}
	SEL infoSel = sel_registerName("purchaseInfo");
	id info = (self != nil && [self respondsToSelector:infoSel])
	    ? ((id (*)(id, SEL))objc_msgSend)(self, infoSel) : nil;
	if (info != nil) {
		SEL acctSel = sel_registerName("account");
		if ([info respondsToSelector:acctSel]) {
			id acctObj = ((id (*)(id, SEL))objc_msgSend)(info, acctSel);
			has_acct = (acctObj != nil) ? 1 : 0;
			/* Cache account username strictly in memory (never logged) to replace "[?]" in dialogs (iauth PR #25). */
			if (acctObj != nil) {
				NSString *uName = nil;
				uint64_t aDsid = 0ULL;
				if ([acctObj respondsToSelector:sel_registerName("username")]) {
					id uo = ((id (*)(id, SEL))objc_msgSend)(acctObj, sel_registerName("username"));
					if ([uo isKindOfClass:[NSString class]] && [(NSString *)uo length] > 0) {
						uName = [(NSString *)uo copy];
					}
				}
				if ([acctObj respondsToSelector:sel_registerName("ams_DSID")]) {
					id dso = ((id (*)(id, SEL))objc_msgSend)(acctObj, sel_registerName("ams_DSID"));
					aDsid = rw_pp_extract_u64(dso);
				}
				if (uName.length > 0 && aDsid > 0ULL) {
					pthread_mutex_lock(&g_buy_account_mu);
					g_buy_account_dsid = aDsid;
					g_buy_account_name = uName;
					pthread_mutex_unlock(&g_buy_account_mu);
				}
			}
		}
		SEL freeSel = sel_registerName("isFree");
		if ([info respondsToSelector:freeSel]) {
			is_free = ((BOOL (*)(id, SEL))objc_msgSend)(info, freeSel) ? 1 : 0;
		}
		SEL bpSel = sel_registerName("buyParams");
		if ([info respondsToSelector:bpSel]) {
			id bpObj = ((id (*)(id, SEL))objc_msgSend)(info, bpSel);
			has_bp = (bpObj != nil) ? 1 : 0;
			if (bpObj != nil) {
				id idVal = nil;
				SEL paramSel = sel_registerName("parameterForKey:");
				SEL dictSel = sel_registerName("dictionary");
				if ([bpObj respondsToSelector:paramSel]) {
					idVal = ((id (*)(id, SEL, id))objc_msgSend)(bpObj, paramSel, @"salableAdamId");
					if (idVal == nil) {
						idVal = ((id (*)(id, SEL, id))objc_msgSend)(bpObj, paramSel, @"appAdamId");
					}
				} else if ([bpObj respondsToSelector:dictSel]) {
					id d = ((id (*)(id, SEL))objc_msgSend)(bpObj, dictSel);
					if ([d isKindOfClass:[NSDictionary class]]) {
						idVal = ((NSDictionary *)d)[@"salableAdamId"] ?: ((NSDictionary *)d)[@"appAdamId"];
					}
				}
				if (idVal != nil) {
					bpItemId = rw_pp_extract_u64(idVal);
				}
			}
		}
		if (g_is_appstored && (is_free == 0 || is_free == 1)) {
			rw_record_buy_is_free(bpItemId, is_free);
		}
		/* v58-wave12: Mirror 23G90 appstored universal-variant path ("Requesting universal variant,
		 * not adding thinning headers") BEFORE AMSMescal signs the native buyProduct request. */
		NSString *baseStr = g_is_appstored ? rw_anisette_configured_url() : nil;
		bool loopback = (baseStr != nil && rw_anisette_is_loopback_url(baseStr.UTF8String));
		SEL ahSel = sel_registerName("additionalHeaders");
		SEL setAhSel = sel_registerName("setAdditionalHeaders:");
		if (loopback && [info respondsToSelector:ahSel] && [info respondsToSelector:setAhSel]) {
			id ahObj = ((id (*)(id, SEL))objc_msgSend)(info, ahSel);
			if ([ahObj isKindOfClass:[NSDictionary class]] && [(NSDictionary *)ahObj count] > 0) {
				NSDictionary *ah = (NSDictionary *)ahObj;
				NSMutableDictionary *cleanAh = [NSMutableDictionary dictionaryWithCapacity:ah.count];
				char strippedNames[128] = "";
				size_t spos = 0u;
				for (id k in ah) {
					if ([k isKindOfClass:[NSString class]] &&
					    rw_dd_is_thinning_header([(NSString *)k UTF8String])) {
						char kn[64];
						if (rw_dd_sanitize_key_name([(NSString *)k UTF8String], kn, sizeof(kn))) {
							size_t kl = strlen(kn);
							if (spos + kl + 2u < sizeof(strippedNames)) {
								if (spos > 0u) strippedNames[spos++] = ',';
								memcpy(strippedNames + spos, kn, kl);
								spos += kl;
								strippedNames[spos] = '\0';
							}
						}
						stripped_thin++;
						continue;
					}
					cleanAh[k] = ah[k];
				}
				if (stripped_thin > 0) {
					((void (*)(id, SEL, id))objc_msgSend)(info, setAhSel, cleanAh);
					rw_log("redwood_store[%s]: AMSPurchaseRequestEncoder stripped thinning headers (%d: %s)\n",
					    g_proc, stripped_thin, strippedNames[0] ? strippedNames : "unknown");
				}
			}
		}
	}
	rw_log("redwood_store[%s]: AMSPurchaseRequestEncoder encodeRequest acct=%d free=%d bp=%d thin_strip=%d\n",
	    g_proc, has_acct, is_free, has_bp, stripped_thin);
	return orig_ams_encode_purchase != NULL ? orig_ams_encode_purchase(self, _cmd) : nil;
}

/*
 * v58-w58i: Strip X-Apple-TA-* thinning headers on AMSURLRequestEncoder for appstored
 * buy/redownload/update/restore requests BEFORE AMSMescal signs them, matching
 * AMSPurchaseRequestEncoder so redownloads & retries receive plaintext universal IPAs
 * instead of FairPlay dp_info packages that fail with AMSErrorDomain/505.
 */
static id (*orig_ams_url_encode_req)(id, SEL, id, id);
static _Thread_local int t_in_ams_url_encode = 0;

static id
hook_ams_url_encode_req(id self, SEL _cmd, id req, id params)
{
	if (!g_is_appstored || t_in_ams_url_encode > 0 || self == nil || req == nil) {
		return orig_ams_url_encode_req != NULL ? orig_ams_url_encode_req(self, _cmd, req, params) : nil;
	}
	id effReq = req;
	id effParams = params;
	t_in_ams_url_encode++;
	@autoreleasepool {
		NSURL *u = [req respondsToSelector:@selector(URL)]
		    ? ((NSURL *(*)(id, SEL))objc_msgSend)(req, @selector(URL)) : nil;
		NSString *host = u.host;
		NSString *path = u.path;
		bool isBuyOrDdHost = (host != nil &&
		    (rw_dd_is_buy_host(host.UTF8String) ||
		     rw_dd_str_eq_ci(host.UTF8String, "downloaddispatch.itunes.apple.com")));
		bool isDlPath = (path != nil && rw_dd_is_download_capture_path(path.UTF8String));
		NSString *baseStr = rw_anisette_configured_url();
		bool loopback = (baseStr != nil && rw_anisette_is_loopback_url(baseStr.UTF8String));

		if (loopback && (isBuyOrDdHost || isDlPath)) {
			int has_bag = 0;
			SEL bagSel = sel_registerName("bag");
			if ([self respondsToSelector:bagSel]) {
				id bag = ((id (*)(id, SEL))objc_msgSend)(self, bagSel);
				if (bag != nil) {
					rw_dd_capture_purchase_bag(bag);
					has_bag = 1;
				}
			}
			int stripped_thin = 0;
			int stripped_pthin = 0;
			if ([req isKindOfClass:[NSURLRequest class]]) {
				NSDictionary<NSString *, NSString *> *hdrs = ((NSURLRequest *)req).allHTTPHeaderFields;
				bool foundThin = false;
				for (id k in hdrs) {
					if ([k isKindOfClass:[NSString class]] &&
					    rw_dd_is_thinning_header([(NSString *)k UTF8String])) {
						foundThin = true;
						break;
					}
				}
				if (foundThin) {
					NSMutableURLRequest *mreq = [req isKindOfClass:[NSMutableURLRequest class]]
					    ? (NSMutableURLRequest *)req
					    : [(NSURLRequest *)req mutableCopy];
					if (mreq != nil) {
						for (id k in [hdrs allKeys]) {
							if ([k isKindOfClass:[NSString class]] &&
							    rw_dd_is_thinning_header([(NSString *)k UTF8String])) {
								[mreq setValue:nil forHTTPHeaderField:(NSString *)k];
								stripped_thin++;
							}
						}
						effReq = mreq;
					}
				}
			}
			SEL ahSel = sel_registerName("additionalHeaders");
			SEL setAhSel = sel_registerName("setAdditionalHeaders:");
			if ([self respondsToSelector:ahSel] && [self respondsToSelector:setAhSel]) {
				id ahObj = ((id (*)(id, SEL))objc_msgSend)(self, ahSel);
				if ([ahObj isKindOfClass:[NSDictionary class]] && [(NSDictionary *)ahObj count] > 0) {
					NSDictionary *ah = (NSDictionary *)ahObj;
					NSMutableDictionary *cleanAh = nil;
					for (id k in ah) {
						if ([k isKindOfClass:[NSString class]] &&
						    rw_dd_is_thinning_header([(NSString *)k UTF8String])) {
							if (cleanAh == nil) {
								cleanAh = [ah mutableCopy];
							}
							[cleanAh removeObjectForKey:k];
							stripped_thin++;
						}
					}
					if (cleanAh != nil) {
						((void (*)(id, SEL, id))objc_msgSend)(self, setAhSel, cleanAh);
					}
				}
			}
			NSString *pkeys = nil;
			NSString *ikeys = nil;
			if ([params isKindOfClass:[NSDictionary class]]) {
				NSDictionary *pd = (NSDictionary *)params;
				NSMutableDictionary *cleanPd = nil;
				NSMutableString *ks = [NSMutableString string];
				for (id pk in [pd allKeys]) {
					if ([pk isKindOfClass:[NSString class]]) {
						const char *pks = [(NSString *)pk UTF8String];
						char clean[64];
						if (rw_dd_sanitize_key_name(pks, clean, sizeof(clean))) {
							if (ks.length > 0) [ks appendString:@","];
							[ks appendFormat:@"%s", clean];
						}
						if (isDlPath && rw_dd_is_thinning_param_key(pks)) {
							if (cleanPd == nil) {
								cleanPd = [pd mutableCopy];
							}
							[cleanPd removeObjectForKey:pk];
							stripped_pthin++;
						}
					}
				}
				pkeys = ks;
				id itemsObj = pd[@"items"];
				if (isDlPath && [itemsObj isKindOfClass:[NSArray class]] && [(NSArray *)itemsObj count] > 0) {
					NSArray *itemsArr = (NSArray *)itemsObj;
					NSMutableArray *cleanItems = nil;
					for (NSUInteger idx = 0; idx < itemsArr.count; idx++) {
						id elem = itemsArr[idx];
						if (![elem isKindOfClass:[NSDictionary class]]) {
							continue;
						}
						NSDictionary *ed = (NSDictionary *)elem;
						if (idx == 0) {
							NSMutableString *iks = [NSMutableString string];
							for (id ik in [ed allKeys]) {
								if ([ik isKindOfClass:[NSString class]]) {
									char clean[64];
									if (rw_dd_sanitize_key_name([(NSString *)ik UTF8String], clean, sizeof(clean))) {
										if (iks.length > 0) [iks appendString:@","];
										[iks appendFormat:@"%s", clean];
									}
								}
							}
							ikeys = iks;
						}
						NSMutableDictionary *cleanEd = nil;
						for (id ik in [ed allKeys]) {
							if ([ik isKindOfClass:[NSString class]] &&
							    rw_dd_is_thinning_param_key([(NSString *)ik UTF8String])) {
								if (cleanEd == nil) {
									cleanEd = [ed mutableCopy];
								}
								[cleanEd removeObjectForKey:ik];
								stripped_pthin++;
							}
						}
						if (cleanEd != nil) {
							if (cleanItems == nil) {
								cleanItems = [itemsArr mutableCopy];
							}
							cleanItems[idx] = cleanEd;
						}
					}
					if (cleanItems != nil) {
						if (cleanPd == nil) {
							cleanPd = [pd mutableCopy];
						}
						cleanPd[@"items"] = cleanItems;
					}
				}
				if (cleanPd != nil) {
					effParams = cleanPd;
				}
			}
			rw_log("redwood_store[appstored]: AMSURLRequestEncoder buy/dl host=%.48s path=%.64s thin_strip=%d pthin_strip=%d bag=%d pkeys=%.96s ikeys=%.96s\n",
			    host != nil ? host.UTF8String : "none",
			    path != nil ? path.UTF8String : "none",
			    stripped_thin, stripped_pthin, has_bag,
			    (pkeys != nil && pkeys.length > 0) ? pkeys.UTF8String : "none",
			    (ikeys != nil && ikeys.length > 0) ? ikeys.UTF8String : "none");
		}
	}
	id res = orig_ams_url_encode_req != NULL ? orig_ams_url_encode_req(self, _cmd, effReq, effParams) : nil;
	t_in_ams_url_encode--;
	return res;
}

static void (*orig_add_cookies4)(id, SEL, id, id, id, BOOL);
static void
hook_add_cookies4(id self, SEL _cmd, id account, id client, id bag, BOOL cleanup)
{
	/* Only skip anonymous/local catalog account to avoid accountsd deadlock; pass real signed-in Apple IDs through! */
	if (account == nil) {
		return;
	}
	SEL localSel = sel_registerName("ams_isLocalAccount");
	if ([account respondsToSelector:localSel] &&
	    ((BOOL (*)(id, SEL))objc_msgSend)(account, localSel)) {
		return;
	}
	if (orig_add_cookies4 != NULL) {
		orig_add_cookies4(self, _cmd, account, client, bag, cleanup);
	}
}

static BOOL
hook_no_remote_signing(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return NO;
}

/* Network request hooks: disable AppSSO & disable HTTP/3 on amp-api/mzstatic */
static void
rw_apply_request_flags(id req, NSURL *url)
{
	if (req == nil) {
		return;
	}
	SEL ssoSel = sel_registerName("set_preventsAppSSO:");
	if ([req respondsToSelector:ssoSel]) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(req, ssoSel, YES);
	}
	NSString *host = url.host;
	if (host != nil && ([host containsString:@"amp-api"] || [host containsString:@"mzstatic.com"])) {
		SEL h3Sel = sel_registerName("setAssumesHTTP3Capable:");
		if ([req respondsToSelector:h3Sel]) {
			((void (*)(id, SEL, BOOL))objc_msgSend)(req, h3Sel, NO);
		}
		SEL allowH3Sel = sel_registerName("set_allowsHTTP3:");
		if ([req respondsToSelector:allowH3Sel]) {
			((void (*)(id, SEL, BOOL))objc_msgSend)(req, allowH3Sel, NO);
		}
	}
}

/* ARC-safe init ABI: consumes +1 self and returns +1 retained without autorelease churn */
typedef id (*rw_mreq_init_fn_t)(__attribute__((ns_consumed)) id, SEL, NSURL *,
    NSURLRequestCachePolicy, NSTimeInterval) __attribute__((ns_returns_retained));
static rw_mreq_init_fn_t orig_mreq_initURL;
__attribute__((ns_returns_retained))
static id
hook_mreq_initURL(__attribute__((ns_consumed)) id self, SEL _cmd, NSURL *url,
    NSURLRequestCachePolicy policy, NSTimeInterval timeout)
{
	id r = orig_mreq_initURL != NULL ? orig_mreq_initURL(self, _cmd, url, policy, timeout) : nil;
	rw_apply_request_flags(r, url);
	return r;
}

static void (*orig_mreq_setURL)(id, SEL, NSURL *);
static void
hook_mreq_setURL(id self, SEL _cmd, NSURL *url)
{
	if (orig_mreq_setURL != NULL) {
		orig_mreq_setURL(self, _cmd, url);
	}
	rw_apply_request_flags(self, url);
}

static NSString *rw_anisette_configured_url(void);

/*
 * accountsd MZAuth legacy SAP v200 compatibility rewrite + zero-PII diagnostics:
 * Strictly scoped to g_is_accountsd + active anisette_url + POST https://auth.itunes.apple.com/auth/v1/native.
 * Preserves all AMSURLRequestEncoder headers (X-Apple-AMD*, X-Apple-ActionSignature, X-Apple-GS-Token,
 * x-apple-age-area-compliance-id), cookies, and HTTP body verbatim on a mutableCopy.
 * On HTTP 429 from /auth/v1/native/fast (daiquiri-amp-commerce-sketchy), performs a single
 * bounded 1-shot fallback to the original POST /auth/v1/native request (l7services).
 */
#define RW_STORE_AUTH_DIAG_LOG "/private/var/tmp/store_auth_diag.log"
#define RW_STORE_AUTH_DIAG_MAX_BYTES 16384u
static NSString *const kRWAuthNativeNoRewriteProp = @"RWAuthNativeNoRewrite";
static volatile int g_auth_native_log_cnt = 0;
static pthread_mutex_t g_auth_native_guard_mu = PTHREAD_MUTEX_INITIALIZER;
static rw_auth_native_guard_t g_auth_native_guard = { 0 };

static bool
rw_accountsd_req_is_interactive(id req)
{
	if (req == nil || ![req isKindOfClass:[NSURLRequest class]]) {
		return false;
	}
	NSData *body = ((NSURLRequest *)req).HTTPBody;
	if (body == nil || body.length == 0u || body.length > 65536u) {
		return false;
	}
	id pl = [NSPropertyListSerialization propertyListWithData:body options:0 format:NULL error:nil];
	if (![pl isKindOfClass:[NSDictionary class]]) {
		return false;
	}
	NSDictionary *d = (NSDictionary *)pl;
	id silentObj = d[@"isSilentAuthentication"];
	if ([silentObj respondsToSelector:@selector(boolValue)] && [silentObj boolValue]) {
		return false;
	}
	id csObj = d[@"credentialSource"];
	if ([csObj respondsToSelector:@selector(longLongValue)]) {
		return ([csObj longLongValue] == 0LL);
	}
	id credObj = d[@"password"];
	if ([credObj isKindOfClass:[NSString class]]) {
		NSString *cs = (NSString *)credObj;
		if (cs.length > 0u && ![cs hasPrefix:@"PET:"] && ![cs hasPrefix:@"A2K"]) {
			return true;
		}
	}
	return false;
}

static bool
rw_accountsd_auth_guard_try_enter(bool isInteractive, int64_t *remMsOut)
{
	int64_t now = rw_monotonic_ms();
	pthread_mutex_lock(&g_auth_native_guard_mu);
	bool ok = rw_auth_native_guard_allow_ex(&g_auth_native_guard, now, isInteractive);
	int64_t rem = !ok ? rw_auth_native_guard_rem_ms(&g_auth_native_guard, now, isInteractive) : 0LL;
	pthread_mutex_unlock(&g_auth_native_guard_mu);
	if (remMsOut != NULL) {
		*remMsOut = rem;
	}
	return ok;
}

static void
rw_accountsd_auth_guard_record_outcome(long httpSt, unsigned long bodyLen,
    long retryAfterSec, bool authOk)
{
	int64_t now = rw_monotonic_ms();
	pthread_mutex_lock(&g_auth_native_guard_mu);
	rw_auth_native_guard_record(&g_auth_native_guard, now, httpSt, bodyLen, retryAfterSec, authOk);
	pthread_mutex_unlock(&g_auth_native_guard_mu);
}

static NSHTTPURLResponse *rw_ams_extract_http_response(id result, id error);

static long
rw_ams_extract_retry_after_sec(id result, id error)
{
	NSHTTPURLResponse *hr = rw_ams_extract_http_response(result, error);
	if (hr == nil) return 0L;
	NSDictionary *hdrs = hr.allHeaderFields;
	for (id k in hdrs) {
		if ([k isKindOfClass:[NSString class]] &&
		    [(NSString *)k caseInsensitiveCompare:@"retry-after"] == NSOrderedSame) {
			id v = hdrs[k];
			if ([v isKindOfClass:[NSString class]]) {
				long s = strtol([(NSString *)v UTF8String], NULL, 10);
				return s > 0L ? s : 0L;
			}
			if ([v respondsToSelector:@selector(longValue)]) {
				long s = [v longValue];
				return s > 0L ? s : 0L;
			}
		}
	}
	return 0L;
}

static void
rw_store_auth_diag_append(const char *line, size_t len)
{
	if (line == NULL || len == 0u || len > 1024u) {
		return;
	}
	pthread_mutex_lock(&g_store_log_mu);
	int fd = rw_open_retry(RW_STORE_AUTH_DIAG_LOG,
	    O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW | O_CLOEXEC, 0644);
	if (fd >= 0) {
		struct stat st;
		if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) {
			if (geteuid() == 0 && st.st_uid == 0) {
				(void)fchown(fd, 501, 501);
			}
			if (st.st_size >= (off_t)RW_STORE_AUTH_DIAG_MAX_BYTES) {
				(void)ftruncate(fd, 0);
			}
			rw_write_all_fd(fd, line, len);
		}
		close(fd);
	}
	pthread_mutex_unlock(&g_store_log_mu);
}

static NSDictionary *rw_fetch_store_amd_headers(void);
static NSData *rw_anisette_loopback_req(NSString *method, NSString *pathSuffix,
    NSString *contentType, NSData *reqBody, long *statusOut);

static pthread_mutex_t g_store_guid_mu = PTHREAD_MUTEX_INITIALIZER;
static NSString *g_cached_store_guid = nil;
static int64_t g_store_guid_last_try_ms = 0LL;
static _Thread_local int t_in_store_guid_fetch = 0;

static NSString *
rw_fetch_store_guid_cached(void)
{
	if (t_in_store_guid_fetch > 0) {
		return nil;
	}
	int64_t now_ms = rw_monotonic_ms();
	pthread_mutex_lock(&g_store_guid_mu);
	if (g_cached_store_guid != nil) {
		NSString *hit = g_cached_store_guid;
		pthread_mutex_unlock(&g_store_guid_mu);
		return hit;
	}
	if (g_store_guid_last_try_ms > 0LL && now_ms >= g_store_guid_last_try_ms &&
	    (now_ms - g_store_guid_last_try_ms) < 5000LL) {
		pthread_mutex_unlock(&g_store_guid_mu);
		return nil;
	}
	g_store_guid_last_try_ms = now_ms;
	pthread_mutex_unlock(&g_store_guid_mu);

	NSString *baseStr = rw_anisette_configured_url();
	if (baseStr == nil || !rw_anisette_is_loopback_url(baseStr.UTF8String)) {
		return nil;
	}
	NSString *trimmed = [baseStr hasSuffix:@"/"] ? [baseStr substringToIndex:baseStr.length - 1] : baseStr;
	NSString *idUrl = [trimmed stringByAppendingString:@"/identity"];
	t_in_store_guid_fetch++;
	long st = 0;
	NSData *resp = rw_anisette_http_request(@"GET", idUrl, nil, nil, 1, 8192u, &st);
	t_in_store_guid_fetch--;
	if (st != 200 || resp == nil || resp.length == 0) {
		return nil;
	}
	id parsed = [NSJSONSerialization JSONObjectWithData:resp options:0 error:nil];
	if (![parsed isKindOfClass:[NSDictionary class]]) {
		return nil;
	}
	id gObj = ((NSDictionary *)parsed)[@"store_guid"];
	if (![gObj isKindOfClass:[NSString class]]) {
		return nil;
	}
	NSString *gs = (NSString *)gObj;
	const char *cs = gs.UTF8String;
	if (cs == NULL || gs.length != 12u) {
		return nil;
	}
	for (size_t i = 0u; i < 12u; i++) {
		char c = cs[i];
		bool hex = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f');
		if (!hex) {
			return nil;
		}
	}
	NSString *up = [gs uppercaseString];
	pthread_mutex_lock(&g_store_guid_mu);
	g_cached_store_guid = up;
	pthread_mutex_unlock(&g_store_guid_mu);
	rw_log("redwood_store[%s]: AMSDevice store_guid aligned to provisioned Mac GUID\n", g_proc);
	return up;
}

static id (*orig_ams_dev_guid)(id, SEL);
static id
hook_ams_dev_guid(id self, SEL _cmd)
{
	if (g_is_store_proc) {
		NSString *g = rw_fetch_store_guid_cached();
		if (g != nil) {
			return g;
		}
	}
	return orig_ams_dev_guid != NULL ? orig_ams_dev_guid(self, _cmd) : nil;
}

static id (*orig_ams_dev_udid)(id, SEL);
static id
hook_ams_dev_udid(id self, SEL _cmd)
{
	if (g_is_store_proc) {
		NSString *g = rw_fetch_store_guid_cached();
		if (g != nil) {
			return g;
		}
	}
	return orig_ams_dev_udid != NULL ? orig_ams_dev_udid(self, _cmd) : nil;
}

static id (*orig_nsurlsession_cfg_del_q)(id, SEL, id, id, id);
static id
hook_nsurlsession_cfg_del_q(id self, SEL _cmd, id cfg, id del, id queue)
{
	id effCfg = cfg;
	if (g_is_store_proc && cfg != nil) {
		id copyCfg = [cfg copy];
		if (copyCfg != nil) {
			SEL allowH3Sel = sel_registerName("set_allowsHTTP3:");
			if ([copyCfg respondsToSelector:allowH3Sel]) {
				((void (*)(id, SEL, BOOL))objc_msgSend)(copyCfg, allowH3Sel, NO);
			}
			effCfg = copyCfg;
		}
	}
	return orig_nsurlsession_cfg_del_q != NULL
	    ? orig_nsurlsession_cfg_del_q(self, _cmd, effCfg, del, queue) : nil;
}

static long long (*orig_ams_req_props_rp_type)(id, SEL);
static long long
hook_ams_req_props_rp_type(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	if (rw_ams_should_disable_reverse_push(g_is_store_proc)) {
		return 1LL; /* Disabled by caller on iOS 27.3 */
	}
	return orig_ams_req_props_rp_type != NULL ? orig_ams_req_props_rp_type(self, _cmd) : 0LL;
}

static NSDictionary *
rw_decode_store_req_plist(NSURLRequest *req)
{
	if (req == nil) return nil;
	NSData *body = req.HTTPBody;
	if (body == nil || body.length == 0u || body.length > 65536u) return nil;
	const uint8_t *b = (const uint8_t *)body.bytes;
	if (body.length > 2u && b[0] == 0x1fu && b[1] == 0x8bu) {
		SEL decSel = sel_registerName("ams_decompressedData");
		if ([body respondsToSelector:decSel]) {
			id plain = ((id (*)(id, SEL))objc_msgSend)(body, decSel);
			if ([plain isKindOfClass:[NSData class]]) {
				body = (NSData *)plain;
			}
		}
	}
	id pl = [NSPropertyListSerialization propertyListWithData:body options:0 format:NULL error:nil];
	if (![pl isKindOfClass:[NSDictionary class]]) {
		pl = [NSJSONSerialization JSONObjectWithData:body options:0 error:nil];
	}
	return [pl isKindOfClass:[NSDictionary class]] ? (NSDictionary *)pl : nil;
}

static NSString *
rw_pp_clean_ext_version(id val)
{
	if (val == nil || val == [NSNull null]) return nil;
	NSString *s = [val description];
	if (s.length == 0 || s.length > 24) return nil;
	const char *cs = s.UTF8String;
	if (cs == NULL) return nil;
	for (size_t i = 0u; cs[i] != '\0'; i++) {
		if (cs[i] < '0' || cs[i] > '9') return nil;
	}
	return s;
}

static NSString *rw_pp_extract_adam_from_buyparams(id bpObj);
static NSString *rw_dd_resolve_buy_host_for_rewrite(const char *hostStr);

static id
rw_maybe_rewrite_store_ua(id req)
{
	if (req == nil || ![req isKindOfClass:[NSURLRequest class]]) {
		return req;
	}
	NSString *aniBase = rw_anisette_configured_url();
	if (aniBase == nil) {
		return req;
	}
	NSURLRequest *urlReq = (NSURLRequest *)req;
	NSURL *u = urlReq.URL;
	if (u == nil || u.host == nil) {
		return req;
	}
	const char *hostStr = u.host.UTF8String;
	const char *pathStr = (u.path != nil && u.path.UTF8String != NULL) ? u.path.UTF8String : "";

	/* OneiOS PR #626/#697: rewrite STDRDL buyProduct or buylite confirmBuy -> volumeStoreDownloadProduct
	 * BEFORE rw_store_should_align_ua so non-STDRDL confirmBuy keeps iOS's native UA. */
	if (g_is_appstored && rw_anisette_is_loopback_url(aniBase.UTF8String) &&
	    ((rw_dd_is_buy_host(hostStr) && strstr(pathStr, "buyProduct") != NULL) ||
	     (rw_dd_is_buylite_host(hostStr) && rw_dd_is_confirm_buy_path(pathStr)))) {
		NSDictionary *bpl = rw_decode_store_req_plist(urlReq);
		if (bpl != nil) {
			NSString *pp = [bpl[@"pricingParameters"] isKindOfClass:[NSString class]]
			    ? (NSString *)bpl[@"pricingParameters"] : nil;
			NSString *adamId = (bpl[@"salableAdamId"] != nil) ? [bpl[@"salableAdamId"] description] : nil;
			if (adamId.length == 0 && bpl[@"appAdamId"] != nil) {
				adamId = [bpl[@"appAdamId"] description];
			}
			if (adamId.length == 0) {
				adamId = rw_pp_extract_adam_from_buyparams(bpl[@"buyParams"]);
			}
			NSString *guid = [bpl[@"guid"] isKindOfClass:[NSString class]]
			    ? (NSString *)bpl[@"guid"] : nil;
			if (guid.length == 0) {
				guid = rw_fetch_store_guid_cached();
			}
			if (rw_store_should_rewrite_stdrdl_to_vol(hostStr, pathStr,
			        pp.UTF8String, adamId.UTF8String, guid.UTF8String)) {
				NSString *targetHost = rw_dd_resolve_buy_host_for_rewrite(hostStr);
				NSString *extVrs = rw_pp_clean_ext_version(bpl[@"appExtVrsId"] ?: bpl[@"externalVersionId"]);
				NSString *query = (u.query.length > 0) ? [NSString stringWithFormat:@"?%@", u.query] : @"";
				NSString *newUrlStr = [NSString stringWithFormat:
				    @"https://%@/WebObjects/MZFinance.woa/wa/volumeStoreDownloadProduct%@",
				    targetHost, query];
				NSURL *newURL = [NSURL URLWithString:newUrlStr];
				NSMutableDictionary *newBody = [NSMutableDictionary dictionaryWithDictionary:@{
					@"salableAdamId": adamId,
					@"guid": guid,
					@"creditDisplay": @"",
				}];
				if (extVrs.length > 0) {
					newBody[@"externalVersionId"] = extVrs;
				}
				NSData *newBodyData = [NSPropertyListSerialization dataWithPropertyList:newBody
				                                                                 format:NSPropertyListXMLFormat_v1_0
				                                                                options:0
				                                                                  error:nil];
				if (newURL != nil && newBodyData.length > 0) {
					NSMutableURLRequest *rwReq = [req isKindOfClass:[NSMutableURLRequest class]]
					    ? (NSMutableURLRequest *)req : [urlReq mutableCopy];
					if (rwReq != nil) {
						bool fromConfirm = rw_dd_is_confirm_buy_path(pathStr);
						rwReq.URL = newURL;
						rwReq.HTTPBody = newBodyData;
						[rwReq setValue:nil forHTTPHeaderField:@"X-Apple-ActionSignature"];
						[rwReq setValue:nil forHTTPHeaderField:@"Content-Encoding"];
						[rwReq setValue:@"application/x-apple-plist" forHTTPHeaderField:@"Content-Type"];
						[rwReq setValue:[NSString stringWithFormat:@"%lu", (unsigned long)newBodyData.length]
						    forHTTPHeaderField:@"Content-Length"];
						[rwReq setValue:@RW_AUTH_NATIVE_CONFIGURATOR_UA_STR forHTTPHeaderField:@"User-Agent"];
						rw_log("redwood_store[appstored]: STDRDL %s -> volumeStoreDownloadProduct host=%.48s item=%.24s ext=%s guid_len=%lu\n",
						    fromConfirm ? "confirmBuy" : "buyProduct",
						    targetHost.UTF8String ?: "?",
						    adamId.UTF8String ?: "?",
						    extVrs.UTF8String ?: "auto",
						    (unsigned long)guid.length);
						return rwReq;
					}
				}
			}
		}
	}

	if (!rw_store_should_align_ua(hostStr, pathStr)) {
		return req;
	}
	rw_auth_native_mode_t rawMode = rw_auth_native_read_mode_uid(RW_AUTH_NATIVE_MODE_PATH, (uid_t)0);
	NSString *curUa = [urlReq valueForHTTPHeaderField:@"User-Agent"];
	bool useMac = rw_store_client_is_macappstore(g_proc, pathStr, curUa.UTF8String, rawMode);
	NSString *targetUa = useMac ? @RW_AUTH_NATIVE_MAC_UA_STR : @RW_AUTH_NATIVE_CONFIGURATOR_UA_STR;

	if ([curUa isKindOfClass:[NSString class]] && [curUa isEqualToString:targetUa]) {
		return req;
	}
	NSMutableURLRequest *mreq = [req isKindOfClass:[NSMutableURLRequest class]]
	    ? (NSMutableURLRequest *)req : [urlReq mutableCopy];
	if (mreq == nil) {
		return req;
	}
	[mreq setValue:targetUa forHTTPHeaderField:@"User-Agent"];
	return mreq;
}

static bool
rw_req_is_accountsd_auth_native(id req)
{
	if (!g_is_accountsd || req == nil || ![req isKindOfClass:[NSURLRequest class]]) {
		return false;
	}
	NSURLRequest *urlReq = (NSURLRequest *)req;
	NSURL *url = urlReq.URL;
	NSString *method = urlReq.HTTPMethod;
	NSString *host = url.host;
	NSString *path = url.path;
	if (url == nil || method == nil || host == nil || path == nil) {
		return false;
	}
	return rw_auth_native_should_rewrite(true, true, RW_AUTH_NATIVE_CONFIGURATOR,
	    method.UTF8String, host.UTF8String, path.UTF8String) != RW_AUTH_NATIVE_OFF;
}

static id
rw_rewrite_accountsd_auth_request_ex(id req, rw_auth_native_mode_t *modeOut)
{
	if (modeOut != NULL) {
		*modeOut = RW_AUTH_NATIVE_OFF;
	}
	if (!rw_req_is_accountsd_auth_native(req)) {
		return req;
	}
	NSURLRequest *urlReq = (NSURLRequest *)req;
	if ([NSURLProtocol propertyForKey:kRWAuthNativeNoRewriteProp inRequest:urlReq] != nil) {
		return req;
	}
	if (rw_anisette_configured_url() == nil) {
		return req;
	}
	NSURL *url = urlReq.URL;
	NSString *method = urlReq.HTTPMethod;
	NSString *host = url.host;
	NSString *path = url.path;
	NSString *callerUa = [urlReq valueForHTTPHeaderField:@"User-Agent"];
	NSString *callerTok = nil;
	if ([callerUa isKindOfClass:[NSString class]] && callerUa.length > 0) {
		callerTok = [[callerUa componentsSeparatedByString:@"/"] firstObject];
	}
	rw_auth_native_mode_t rawMode = rw_auth_native_read_mode_uid(RW_AUTH_NATIVE_MODE_PATH, (uid_t)0);
	rw_auth_native_mode_t chosen = rawMode;
	if (rawMode == RW_AUTH_NATIVE_CONFIGURATOR &&
	    rw_store_client_is_macappstore(g_proc, path.UTF8String, callerUa.UTF8String, rawMode)) {
		chosen = RW_AUTH_NATIVE_MAC_FAST;
	}
	rw_auth_native_mode_t effMode = rw_auth_native_should_rewrite(
	    g_is_accountsd, true, chosen, method.UTF8String, host.UTF8String, path.UTF8String);
	if (effMode == RW_AUTH_NATIVE_CONFIGURATOR) {
		NSMutableURLRequest *mreq = [urlReq mutableCopy];
		if (mreq == nil) {
			return req;
		}
		[mreq setValue:@RW_AUTH_NATIVE_CONFIGURATOR_UA_STR forHTTPHeaderField:@"User-Agent"];
		int strippedLu = 0;
		if (rw_auth_native_should_strip_lu(effMode) &&
		    [mreq valueForHTTPHeaderField:@"X-Apple-I-MD-LU"] != nil) {
			[mreq setValue:nil forHTTPHeaderField:@"X-Apple-I-MD-LU"];
			strippedLu = 1;
		}
		if ([mreq valueForHTTPHeaderField:@"X-Apple-AMD"] == nil ||
		    [mreq valueForHTTPHeaderField:@"X-Apple-AMD-M"] == nil) {
			NSDictionary *amd = rw_fetch_store_amd_headers();
			for (NSString *ak in amd) {
				[mreq setValue:amd[ak] forHTTPHeaderField:ak];
			}
		}
		if (modeOut != NULL) {
			*modeOut = RW_AUTH_NATIVE_CONFIGURATOR;
		}
		NSDictionary *bpl = rw_decode_store_req_plist(mreq);
		int guidLen = 0;
		int isSilent = -1;
		if (bpl != nil) {
			id gv = bpl[@"guid"];
			if ([gv isKindOfClass:[NSString class]]) guidLen = (int)[(NSString *)gv length];
			id sv = bpl[@"isSilentAuthentication"];
			if ([sv respondsToSelector:@selector(intValue)]) isSilent = [sv intValue];
		}
		NSString *storeGuid = rw_fetch_store_guid_cached();
		rw_log("redwood_store[accountsd]: store sign-in: sent to /auth/v1/native as Configurator/2.21 "
		       "(sig=%d amd=%d imd=%d lu=0 stripped_lu=%d guid_len=%d sguid=%d silent=%d caller=%.32s)\n",
		    [mreq valueForHTTPHeaderField:@"X-Apple-ActionSignature"].length > 0 ? 1 : 0,
		    ([mreq valueForHTTPHeaderField:@"X-Apple-AMD"].length > 0 &&
		     [mreq valueForHTTPHeaderField:@"X-Apple-AMD-M"].length > 0) ? 1 : 0,
		    ([mreq valueForHTTPHeaderField:@"X-Apple-I-MD"].length > 0 &&
		     [mreq valueForHTTPHeaderField:@"X-Apple-I-MD-M"].length > 0) ? 1 : 0,
		    strippedLu, guidLen, storeGuid != nil ? 1 : 0, isSilent,
		    callerTok != nil && callerTok.UTF8String != NULL ? callerTok.UTF8String : "none");
		return mreq;
	}
	if (effMode == RW_AUTH_NATIVE_MAC_FAST || effMode == RW_AUTH_NATIVE_FAST) {
		NSURLComponents *comps = [NSURLComponents componentsWithURL:url resolvingAgainstBaseURL:NO];
		if (comps == nil) {
			return req;
		}
		comps.path = @"/auth/v1/native/fast";
		NSURL *newURL = comps.URL;
		if (newURL == nil) {
			return req;
		}
		NSMutableURLRequest *mreq = [urlReq mutableCopy];
		if (mreq == nil) {
			return req;
		}
		mreq.URL = newURL;
		int strippedSig = 0;
		if (rw_auth_native_should_strip_sap_sig(effMode)) {
			if ([mreq valueForHTTPHeaderField:@"X-Apple-ActionSignature"] != nil) {
				[mreq setValue:nil forHTTPHeaderField:@"X-Apple-ActionSignature"];
				strippedSig = 1;
			}
		}
		if (effMode == RW_AUTH_NATIVE_MAC_FAST) {
			[mreq setValue:@RW_AUTH_NATIVE_MAC_UA_STR forHTTPHeaderField:@"User-Agent"];
			NSString *curLu = [mreq valueForHTTPHeaderField:@"X-Apple-I-MD-LU"];
			if (curLu == nil || curLu.length == 0) {
				NSDictionary *ani = rw_fetch_anisette_headers_ex(true);
				id luObj = ani[@"X-Apple-I-MD-LU"];
				if ([luObj isKindOfClass:[NSString class]] && [(NSString *)luObj length] > 0) {
					[mreq setValue:(NSString *)luObj forHTTPHeaderField:@"X-Apple-I-MD-LU"];
				}
			}
		}
		if (modeOut != NULL) {
			*modeOut = effMode;
		}
		if (__atomic_load_n(&g_auth_native_log_cnt, __ATOMIC_RELAXED) < 8 &&
		    __atomic_fetch_add(&g_auth_native_log_cnt, 1, __ATOMIC_RELAXED) < 8) {
			rw_log("redwood_store[accountsd]: auth_native mode=%s path=/auth/v1/native -> /auth/v1/native/fast strip_sig=%d caller=%.32s\n",
			    effMode == RW_AUTH_NATIVE_MAC_FAST ? "mac-fast" : "fast", strippedSig,
			    callerTok != nil && callerTok.UTF8String != NULL ? callerTok.UTF8String : "none");
		}
		return mreq;
	}
	if (effMode == RW_AUTH_NATIVE_ITUNES_UA) {
		NSMutableURLRequest *mreq = [urlReq mutableCopy];
		if (mreq == nil) {
			return req;
		}
		[mreq setValue:@RW_AUTH_NATIVE_ITUNES_UA_STR forHTTPHeaderField:@"User-Agent"];
		if (modeOut != NULL) {
			*modeOut = RW_AUTH_NATIVE_ITUNES_UA;
		}
		if (__atomic_load_n(&g_auth_native_log_cnt, __ATOMIC_RELAXED) < 4 &&
		    __atomic_fetch_add(&g_auth_native_log_cnt, 1, __ATOMIC_RELAXED) < 4) {
			rw_log("redwood_store[accountsd]: auth_native mode=itunes-ua path=/auth/v1/native ua=iTunes/12.13\n");
		}
		return mreq;
	}
	return req;
}

static id
rw_rewrite_accountsd_auth_request(id req)
{
	return rw_rewrite_accountsd_auth_request_ex(req, NULL);
}

static long
rw_ams_extract_http_status(id result, id error)
{
	if (result != nil) {
		SEL rscSel = sel_registerName("responseStatusCode");
		if ([result respondsToSelector:rscSel]) {
			long st = ((long (*)(id, SEL))objc_msgSend)(result, rscSel);
			if (st > 0) {
				return st;
			}
		}
		SEL respSel = sel_registerName("response");
		if ([result respondsToSelector:respSel]) {
			id resp = ((id (*)(id, SEL))objc_msgSend)(result, respSel);
			if ([resp isKindOfClass:[NSHTTPURLResponse class]]) {
				long st = (long)[(NSHTTPURLResponse *)resp statusCode];
				if (st > 0) {
					return st;
				}
			}
		}
	}
	if ([error isKindOfClass:[NSError class]]) {
		NSError *e = (NSError *)error;
		id sc = e.userInfo[@"AMSStatusCode"];
		if ([sc respondsToSelector:@selector(longValue)]) {
			long st = [sc longValue];
			if (st > 0) return st;
		}
		id ue = e.userInfo[NSUnderlyingErrorKey];
		if ([ue isKindOfClass:[NSError class]]) {
			id usc = ((NSError *)ue).userInfo[@"AMSStatusCode"];
			if ([usc respondsToSelector:@selector(longValue)]) {
				long st = [usc longValue];
				if (st > 0) return st;
			}
		}
	}
	return 0;
}

static void
rw_copy_safe_token(const char *raw, char *out, size_t cap)
{
	if (out == NULL || cap == 0u) return;
	if (raw == NULL || raw[0] == '\0') {
		strlcpy(out, "none", cap);
		return;
	}
	size_t n = 0u;
	for (size_t i = 0u; raw[i] != '\0' && n + 1u < cap && n < 24u; i++) {
		unsigned char c = (unsigned char)raw[i];
		if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
		    (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.') {
			out[n++] = (char)c;
		} else {
			break;
		}
	}
	if (n == 0u) {
		strlcpy(out, "none", cap);
	} else {
		out[n] = '\0';
	}
}

static NSHTTPURLResponse *
rw_ams_extract_http_response(id result, id error)
{
	if (result != nil && [result respondsToSelector:sel_registerName("response")]) {
		id resp = ((id (*)(id, SEL))objc_msgSend)(result, sel_registerName("response"));
		if ([resp isKindOfClass:[NSHTTPURLResponse class]]) {
			return (NSHTTPURLResponse *)resp;
		}
	}
	if ([error isKindOfClass:[NSError class]]) {
		NSError *cur = (NSError *)error;
		for (int depth = 0; depth < 3 && cur != nil; depth++) {
			NSDictionary *ui = cur.userInfo;
			static NSString *const kRespKeys[] = {
				@"AMSURLResponse", @"AMSResponse", @"response", @"NSURLResponse", @"NSHTTPURLResponse", @"AMSURLResult"
			};
			for (size_t i = 0u; i < sizeof(kRespKeys) / sizeof(kRespKeys[0]); i++) {
				id r = ui[kRespKeys[i]];
				if ([r isKindOfClass:[NSHTTPURLResponse class]]) {
					return (NSHTTPURLResponse *)r;
				}
				if (r != nil && [r respondsToSelector:sel_registerName("response")]) {
					id inner = ((id (*)(id, SEL))objc_msgSend)(r, sel_registerName("response"));
					if ([inner isKindOfClass:[NSHTTPURLResponse class]]) {
						return (NSHTTPURLResponse *)inner;
					}
				}
			}
			id ue = ui[NSUnderlyingErrorKey];
			cur = [ue isKindOfClass:[NSError class]] ? (NSError *)ue : nil;
		}
	}
	return nil;
}

static void
rw_accountsd_diag_log_auth_resp(const char *tag, rw_auth_native_mode_t effMode,
    NSURLRequest *req, id result, id error, int64_t dtMs)
{
	const char *modeStr = (effMode == RW_AUTH_NATIVE_CONFIGURATOR) ? "configurator" :
	    (effMode == RW_AUTH_NATIVE_MAC_FAST) ? "mac-fast" :
	    (effMode == RW_AUTH_NATIVE_FAST) ? "fast" :
	    (effMode == RW_AUTH_NATIVE_ITUNES_UA) ? "itunes-ua" : "off";
	const char *pathStr = (req.URL.path.UTF8String != NULL) ? req.URL.path.UTF8String : "none";
	NSDictionary *rh = req.allHTTPHeaderFields;
	int hasSig = (rh[@"X-Apple-ActionSignature"] != nil) ? 1 : 0;
	int hasAmd = (rh[@"X-Apple-AMD"] != nil && rh[@"X-Apple-AMD-M"] != nil) ? 1 : 0;
	int hasMd  = (rh[@"X-Apple-MD"] != nil && rh[@"X-Apple-MD-M"] != nil) ? 1 : 0;
	int hasImd = (rh[@"X-Apple-I-MD"] != nil && rh[@"X-Apple-I-MD-M"] != nil) ? 1 : 0;
	int hasLu  = (rh[@"X-Apple-I-MD-LU"] != nil) ? 1 : 0;
	int hasGs  = (rh[@"X-Apple-GS-Token"] != nil) ? 1 : 0;
	NSString *uaVal = [req valueForHTTPHeaderField:@"User-Agent"];
	int uaMac = ([uaVal isKindOfClass:[NSString class]] && [uaVal containsString:@"dt:1"]) ? 1 : 0;
	int ckCount = 0;
	NSString *ckHdr = [req valueForHTTPHeaderField:@"Cookie"];
	if ([ckHdr isKindOfClass:[NSString class]] && ckHdr.length > 0) {
		ckCount = (int)[[ckHdr componentsSeparatedByString:@";"] count];
	}
	char sfBuf[16] = "none";
	id sfVal = rh[@"X-Apple-Store-Front"];
	if ([sfVal isKindOfClass:[NSString class]]) {
		const char *s = [(NSString *)sfVal UTF8String];
		size_t n = 0u;
		while (s != NULL && s[n] >= '0' && s[n] <= '9' && n + 1u < sizeof(sfBuf)) {
			sfBuf[n] = s[n];
			n++;
		}
		if (n > 0u) sfBuf[n] = '\0';
	}

	long httpSt = rw_ams_extract_http_status(result, error);
	char cluster[16] = "none";
	char retryAfter[16] = "none";
	char amdAct[24] = "none";
	char mdAct[24] = "none";
	char b2fReason[24] = "none";
	NSHTTPURLResponse *hr = rw_ams_extract_http_response(result, error);
	if (hr != nil) {
		if (httpSt <= 0 && hr.statusCode > 0) {
			httpSt = (long)hr.statusCode;
		}
		NSDictionary *hdrs = hr.allHeaderFields;
		for (id k in hdrs) {
			if (![k isKindOfClass:[NSString class]]) continue;
			NSString *ks = [(NSString *)k lowercaseString];
			id v = hdrs[k];
			if (![v isKindOfClass:[NSString class]]) continue;
			const char *vs = [(NSString *)v UTF8String];
			if ([ks isEqualToString:@"x-daiquiri-instance"]) {
				rw_auth_native_cluster_tag(vs, cluster, sizeof(cluster));
			} else if ([ks isEqualToString:@"retry-after"]) {
				rw_copy_safe_token(vs, retryAfter, sizeof(retryAfter));
			} else if ([ks isEqualToString:@"x-apple-amd-action"]) {
				rw_copy_safe_token(vs, amdAct, sizeof(amdAct));
			} else if ([ks isEqualToString:@"x-apple-md-action"]) {
				rw_copy_safe_token(vs, mdAct, sizeof(mdAct));
			} else if ([ks isEqualToString:@"x-b2f-err-reason"]) {
				rw_copy_safe_token(vs, b2fReason, sizeof(b2fReason));
			}
		}
	}

	char ftBuf[24] = "none";
	char stBuf[16] = "none";
	char cmsgBuf[72] = "none";
	int hasDsid = 0, hasTok = 0, hasDlg = 0;
	unsigned long bodyLen = 0UL;
	if (result != nil && [result respondsToSelector:sel_registerName("data")]) {
		NSData *d = ((NSData *(*)(id, SEL))objc_msgSend)(result, sel_registerName("data"));
		if ([d isKindOfClass:[NSData class]]) {
			bodyLen = (unsigned long)d.length;
			if (d.length > 0 && d.length <= 262144u) {
				id pl = [NSPropertyListSerialization propertyListWithData:d options:0 format:NULL error:nil];
				if ([pl isKindOfClass:[NSDictionary class]]) {
					NSDictionary *pd = (NSDictionary *)pl;
					id ft = pd[@"failureType"];
					if ([ft isKindOfClass:[NSString class]]) rw_copy_safe_token([(NSString *)ft UTF8String], ftBuf, sizeof(ftBuf));
					else if ([ft respondsToSelector:@selector(longLongValue)]) snprintf(ftBuf, sizeof(ftBuf), "%lld", [ft longLongValue]);
					id st = pd[@"status"];
					if ([st respondsToSelector:@selector(longLongValue)]) snprintf(stBuf, sizeof(stBuf), "%lld", [st longLongValue]);
					hasDsid = (pd[@"dsPersonId"] != nil || pd[@"accountInfo"] != nil) ? 1 : 0;
					hasTok  = (pd[@"passwordToken"] != nil || pd[@"authToken"] != nil || pd[@"download-queue-info"] != nil) ? 1 : 0;
					hasDlg  = (pd[@"dialog"] != nil) ? 1 : 0;
					id cm = pd[@"customerMessage"];
					if ([cm isKindOfClass:[NSString class]]) {
						rw_dd_sanitize_customer_msg([(NSString *)cm UTF8String], cmsgBuf, sizeof(cmsgBuf));
					}
				} else {
					NSString *txt = [[NSString alloc] initWithBytes:d.bytes
					                                         length:(d.length < 256u ? d.length : 256u)
					                                       encoding:NSUTF8StringEncoding];
					if (txt != nil) {
						if ([txt containsString:@"mzauth"] || [txt rangeOfString:@"rate limit" options:NSCaseInsensitiveSearch].location != NSNotFound) {
							strlcpy(cmsgBuf, "rate_limit_mzauth", sizeof(cmsgBuf));
						} else if ([txt containsString:@"403 Forbidden"]) {
							strlcpy(cmsgBuf, "nginx_403", sizeof(cmsgBuf));
						}
					}
				}
			}
		}
	}

	char errDom[32] = "none";
	long errCode = 0;
	if ([error isKindOfClass:[NSError class]]) {
		NSError *e = (NSError *)error;
		rw_copy_safe_token(e.domain.UTF8String, errDom, sizeof(errDom));
		errCode = (long)e.code;
	}

	char line[600];
	int n = snprintf(line, sizeof(line),
	    "ts=%lld tag=%s mode=%s path=%s http=%ld dt_ms=%lld body=%lu "
	    "req(sig=%d,amd=%d,md=%d,imd=%d,lu=%d,gs=%d,ua_mac=%d,ck=%d,sf=%s) "
	    "hdr(cluster=%s,ra=%s,b2f=%s,amd_act=%s,md_act=%s) "
	    "pl(ft=%s,st=%s,dsid=%d,tok=%d,dlg=%d,msg=%s) err(%s:%ld)\n",
	    (long long)time(NULL), tag ? tag : "?", modeStr, pathStr,
	    httpSt, (long long)dtMs, bodyLen,
	    hasSig, hasAmd, hasMd, hasImd, hasLu, hasGs, uaMac, ckCount, sfBuf,
	    cluster, retryAfter, b2fReason, amdAct, mdAct,
	    ftBuf, stBuf, hasDsid, hasTok, hasDlg, cmsgBuf,
	    errDom, errCode);
	if (n > 0) {
		size_t wlen = ((size_t)n >= sizeof(line)) ? (sizeof(line) - 1u) : (size_t)n;
		rw_store_auth_diag_append(line, wlen);
		rw_log("redwood_store[accountsd]: auth_diag %.*s", (int)wlen, line);
	}
	if (httpSt != 200L || result == nil || bodyLen == 0UL || error != nil) {
		NSMutableArray<NSString *> *hkArr = [NSMutableArray array];
		for (id hk in rh) {
			if ([hk isKindOfClass:[NSString class]]) {
				[hkArr addObject:(NSString *)hk];
			}
		}
		[hkArr sortUsingSelector:@selector(compare:)];
		NSString *hkStr = (hkArr.count > 0) ? [hkArr componentsJoinedByString:@","] : @"none";

		NSString *bkStr = @"none";
		NSData *reqBody = req.HTTPBody;
		if (reqBody != nil && reqBody.length > 0u && reqBody.length <= 65536u) {
			id bpl = [NSPropertyListSerialization propertyListWithData:reqBody options:0 format:NULL error:nil];
			if ([bpl isKindOfClass:[NSDictionary class]]) {
				NSMutableArray<NSString *> *bkArr = [NSMutableArray array];
				for (id bk in (NSDictionary *)bpl) {
					if ([bk isKindOfClass:[NSString class]]) {
						[bkArr addObject:(NSString *)bk];
					}
				}
				[bkArr sortUsingSelector:@selector(compare:)];
				if (bkArr.count > 0) {
					bkStr = [bkArr componentsJoinedByString:@","];
				}
			}
		}

		NSString *ekStr = @"none";
		char edescBuf[96] = "none";
		char amsDesc[96] = "none", amsFail[96] = "none", amsUrl[96] = "none", amsCorr[48] = "none", dbgDesc[96] = "none";
		char ueDom[32] = "none", ueDesc[64] = "none";
		long amsHttpSc = 0, amsSc = 0, ueCode = 0;
		if ([error isKindOfClass:[NSError class]]) {
			NSError *e = (NSError *)error;
			NSDictionary *ui = e.userInfo;
			if (ui.count > 0) {
				NSMutableArray<NSString *> *ekArr = [NSMutableArray array];
				for (id ek in ui) {
					if ([ek isKindOfClass:[NSString class]]) {
						[ekArr addObject:(NSString *)ek];
					}
				}
				[ekArr sortUsingSelector:@selector(compare:)];
				if (ekArr.count > 0) {
					ekStr = [ekArr componentsJoinedByString:@","];
				}
			}
			if ([ui[@"AMSDescription"] isKindOfClass:[NSString class]]) {
				rw_auth_sanitize_diag_str([(NSString *)ui[@"AMSDescription"] UTF8String], amsDesc, sizeof(amsDesc), true);
			}
			if ([ui[@"AMSFailureReason"] isKindOfClass:[NSString class]]) {
				rw_auth_sanitize_diag_str([(NSString *)ui[@"AMSFailureReason"] UTF8String], amsFail, sizeof(amsFail), true);
			}
			if ([ui[@"AMSHTTPStatusCode"] respondsToSelector:@selector(longValue)]) {
				amsHttpSc = [ui[@"AMSHTTPStatusCode"] longValue];
			}
			if ([ui[@"AMSStatusCode"] respondsToSelector:@selector(longValue)]) {
				amsSc = [ui[@"AMSStatusCode"] longValue];
			}
			if ([ui[@"AMSServerCorrelationKey"] isKindOfClass:[NSString class]]) {
				rw_auth_sanitize_diag_str([(NSString *)ui[@"AMSServerCorrelationKey"] UTF8String], amsCorr, sizeof(amsCorr), false);
			}
			id uObj = ui[@"AMSURL"];
			NSURL *uVal = [uObj isKindOfClass:[NSURL class]] ? (NSURL *)uObj :
			    ([uObj isKindOfClass:[NSString class]] ? [NSURL URLWithString:(NSString *)uObj] : nil);
			if (uVal != nil) {
				NSString *hp = [NSString stringWithFormat:@"%@%@", uVal.host ?: @"?", uVal.path ?: @""];
				rw_auth_sanitize_diag_str(hp.UTF8String, amsUrl, sizeof(amsUrl), false);
			}
			if ([ui[@"NSDebugDescription"] isKindOfClass:[NSString class]]) {
				rw_auth_sanitize_diag_str([(NSString *)ui[@"NSDebugDescription"] UTF8String], dbgDesc, sizeof(dbgDesc), true);
			}
			id ue = ui[NSUnderlyingErrorKey];
			if ([ue isKindOfClass:[NSError class]]) {
				NSError *ueErr = (NSError *)ue;
				rw_copy_safe_token(ueErr.domain.UTF8String, ueDom, sizeof(ueDom));
				ueCode = (long)ueErr.code;
				if (ueErr.localizedDescription.UTF8String != NULL) {
					rw_auth_sanitize_diag_str(ueErr.localizedDescription.UTF8String, ueDesc, sizeof(ueDesc), true);
				}
			}
			NSString *desc = e.localizedFailureReason ?: e.localizedDescription;
			if ([desc isKindOfClass:[NSString class]] && desc.UTF8String != NULL) {
				rw_auth_sanitize_diag_str(desc.UTF8String, edescBuf, sizeof(edescBuf), true);
			}
		}

		char uaBuf[160] = "none";
		if ([uaVal isKindOfClass:[NSString class]] && uaVal.UTF8String != NULL) {
			rw_auth_sanitize_diag_str(uaVal.UTF8String, uaBuf, sizeof(uaBuf), true);
		}

		NSString *rhkStr = @"none";
		NSString *ckNamesStr = @"none";
		char sfSetBuf[32] = "none";
		char rcBuf[24] = "none";
		char podBuf[16] = "0";
		char respCt[48] = "none", respCorr[48] = "none", respSrv[48] = "none";
		if (hr != nil && hr.allHeaderFields.count > 0) {
			NSMutableArray<NSString *> *rhkArr = [NSMutableArray array];
			NSMutableArray<NSString *> *ckNames = [NSMutableArray array];
			for (id rhk in hr.allHeaderFields) {
				if (![rhk isKindOfClass:[NSString class]]) continue;
				NSString *rk = (NSString *)rhk;
				[rhkArr addObject:rk];
				NSString *rkl = [rk lowercaseString];
				id rv = hr.allHeaderFields[rhk];
				if (![rv isKindOfClass:[NSString class]]) continue;
				NSString *rvs = (NSString *)rv;
				if ([rkl isEqualToString:@"x-set-apple-store-front"]) {
					rw_copy_safe_token(rvs.UTF8String, sfSetBuf, sizeof(sfSetBuf));
				} else if ([rkl isEqualToString:@"x-apple-reason-code"]) {
					rw_copy_safe_token(rvs.UTF8String, rcBuf, sizeof(rcBuf));
				} else if ([rkl isEqualToString:@"content-type"]) {
					rw_auth_sanitize_diag_str(rvs.UTF8String, respCt, sizeof(respCt), false);
				} else if ([rkl isEqualToString:@"x-apple-jingle-correlation-key"]) {
					rw_auth_sanitize_diag_str(rvs.UTF8String, respCorr, sizeof(respCorr), false);
				} else if ([rkl isEqualToString:@"server"]) {
					rw_auth_sanitize_diag_str(rvs.UTF8String, respSrv, sizeof(respSrv), false);
				} else if ([rkl isEqualToString:@"set-cookie"]) {
					NSArray<NSString *> *parts = [rvs componentsSeparatedByString:@","];
					for (NSString *part in parts) {
						NSRange eq = [part rangeOfString:@"="];
						if (eq.location == NSNotFound) continue;
						NSString *nm = [[part substringToIndex:eq.location]
						    stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
						if (nm.length > 0 && nm.length <= 32 &&
						    [nm rangeOfString:@" "].location == NSNotFound &&
						    [nm caseInsensitiveCompare:@"Expires"] != NSOrderedSame &&
						    [nm caseInsensitiveCompare:@"Path"] != NSOrderedSame &&
						    [nm caseInsensitiveCompare:@"Domain"] != NSOrderedSame &&
						    [nm caseInsensitiveCompare:@"Max-Age"] != NSOrderedSame) {
							[ckNames addObject:nm];
							if ([nm isEqualToString:@"itspod"]) {
								NSString *val = [part substringFromIndex:eq.location + 1];
								NSRange sc = [val rangeOfString:@";"];
								if (sc.location != NSNotFound) val = [val substringToIndex:sc.location];
								rw_copy_safe_token(val.UTF8String, podBuf, sizeof(podBuf));
							}
						}
					}
				}
			}
			[rhkArr sortUsingSelector:@selector(compare:)];
			if (rhkArr.count > 0) {
				rhkStr = [rhkArr componentsJoinedByString:@","];
			}
			if (ckNames.count > 0) {
				ckNamesStr = [ckNames componentsJoinedByString:@","];
			}
		}

		NSDictionary *bplInfo = rw_decode_store_req_plist(req);
		int guidLen = 0;
		int isSilent = -1;
		if (bplInfo != nil) {
			id gv = bplInfo[@"guid"];
			if ([gv isKindOfClass:[NSString class]]) guidLen = (int)[(NSString *)gv length];
			id sv = bplInfo[@"isSilentAuthentication"];
			if ([sv respondsToSelector:@selector(intValue)]) isSilent = [sv intValue];
			if ([bkStr isEqualToString:@"none"]) {
				NSMutableArray<NSString *> *bkArr = [NSMutableArray array];
				for (id bk in bplInfo) {
					if ([bk isKindOfClass:[NSString class]]) [bkArr addObject:(NSString *)bk];
				}
				[bkArr sortUsingSelector:@selector(compare:)];
				if (bkArr.count > 0) bkStr = [bkArr componentsJoinedByString:@","];
			}
		}

		rw_log("redwood_store[accountsd]: auth_diag_hdrs tag=%s http=%ld req_len=%lu guid_len=%d silent=%d ua=%.120s hdrs=%.420s\n",
		    tag ? tag : "?", httpSt, (unsigned long)req.HTTPBody.length, guidLen, isSilent,
		    uaBuf, hkStr.UTF8String ?: "none");
		rw_log("redwood_store[accountsd]: auth_diag_resp tag=%s http=%ld body_keys=%.200s resp_hdrs=%.220s ck_names=%.120s sf_set=%s rc=%s pod=%s err_keys=%.120s err_desc=%.80s\n",
		    tag ? tag : "?", httpSt, bkStr.UTF8String ?: "none",
		    rhkStr.UTF8String ?: "none", ckNamesStr.UTF8String ?: "none",
		    sfSetBuf, rcBuf, podBuf, ekStr.UTF8String ?: "none", edescBuf);
		rw_log("redwood_store[accountsd]: auth_diag_err tag=%s http=%ld ams_http=%ld ams_sc=%ld url=%s corr=%s desc=%s reason=%s dbg=%s ue(%s:%ld:%s) resp(ct=%s,srv=%s,corr=%s)\n",
		    tag ? tag : "?", httpSt, amsHttpSc, amsSc, amsUrl, amsCorr,
		    amsDesc, amsFail, dbgDesc, ueDom, ueCode, ueDesc,
		    respCt, respSrv, respCorr);
	}
}

static char kSynthBuyAssocKey;
static void rw_dd_capture_request_headers(id req);
static void rw_dd_capture_response_cookies(id result);
static void rw_dd_sinf_cache_store(uint64_t itemId, NSString *bundleId, NSData *sinfData);
static void (*orig_purchase_proto_handle)(id, SEL, id, id, id, id);
static void hook_purchase_proto_handle(id self, SEL _cmd, id task, id metrics, id decodedObj, id completion);

static NSDictionary *
rw_lookup_synth_buy(id obj)
{
	if (!g_is_appstored || obj == nil) {
		return nil;
	}
	id synth = objc_getAssociatedObject(obj, &kSynthBuyAssocKey);
	if (![synth isKindOfClass:[NSDictionary class]] &&
	    [obj respondsToSelector:sel_registerName("task")]) {
		id taskObj = ((id (*)(id, SEL))objc_msgSend)(obj, sel_registerName("task"));
		if (taskObj != nil) {
			synth = objc_getAssociatedObject(taskObj, &kSynthBuyAssocKey);
		}
	}
	return [synth isKindOfClass:[NSDictionary class]] ? (NSDictionary *)synth : nil;
}

static void
rw_apply_synth_buy_to_result(id result, NSDictionary *synth)
{
	if (result == nil || ![synth isKindOfClass:[NSDictionary class]]) {
		return;
	}
	objc_setAssociatedObject(result, &kSynthBuyAssocKey, synth, OBJC_ASSOCIATION_RETAIN);
	NSData *data = [synth[@"data"] isKindOfClass:[NSData class]] ? (NSData *)synth[@"data"] : nil;
	NSDictionary *obj = [synth[@"obj"] isKindOfClass:[NSDictionary class]] ? (NSDictionary *)synth[@"obj"] : nil;
	if (data != nil) {
		SEL setDataSel = sel_registerName("setData:");
		if ([result respondsToSelector:setDataSel]) {
			((void (*)(id, SEL, id))objc_msgSend)(result, setDataSel, data);
		} else {
			Ivar iv = class_getInstanceVariable(object_getClass(result), "_data");
			if (iv != NULL) object_setIvar(result, iv, data);
		}
	}
	if (obj != nil) {
		SEL setObjSel = sel_registerName("setObject:");
		if ([result respondsToSelector:setObjSel]) {
			((void (*)(id, SEL, id))objc_msgSend)(result, setObjSel, obj);
		} else {
			Ivar iv = class_getInstanceVariable(object_getClass(result), "_object");
			if (iv != NULL) object_setIvar(result, iv, obj);
		}
	}
}

static id
rw_wrap_purchase_proto_completion(id completion, NSString *path, NSString *itemId)
{
	if (completion == nil) {
		return nil;
	}
	void (^origComp)(id) = [(void (^)(id))completion copy];
	NSString *pathCopy = [path copy] ?: @"/";
	NSString *itemCopy = [itemId copy] ?: @"none";
	void (^wrapped)(id) = ^(id urlAction) {
		long atype = -1L;
		char rsnBuf[48] = "none";
		char ridBuf[48] = "none";
		char dlgSelBuf[48] = "none";
		char errDomBuf[48] = "none";
		long errCode = 0L;
		unsigned long ubpLen = 0UL;
		if (urlAction != nil) {
			if ([urlAction respondsToSelector:sel_registerName("actionType")]) {
				atype = ((long (*)(id, SEL))objc_msgSend)(urlAction, sel_registerName("actionType"));
			}
			if ([urlAction respondsToSelector:sel_registerName("reason")]) {
				id rsn = ((id (*)(id, SEL))objc_msgSend)(urlAction, sel_registerName("reason"));
				if ([rsn isKindOfClass:[NSString class]]) {
					rw_auth_sanitize_diag_str([(NSString *)rsn UTF8String], rsnBuf, sizeof(rsnBuf), false);
				}
			}
			if ([urlAction respondsToSelector:sel_registerName("retryIdentifier")]) {
				id rid = ((id (*)(id, SEL))objc_msgSend)(urlAction, sel_registerName("retryIdentifier"));
				if ([rid isKindOfClass:[NSString class]]) {
					rw_auth_sanitize_diag_str([(NSString *)rid UTF8String], ridBuf, sizeof(ridBuf), false);
				}
			}
			if ([urlAction respondsToSelector:sel_registerName("updatedBuyParams")]) {
				id ubp = ((id (*)(id, SEL))objc_msgSend)(urlAction, sel_registerName("updatedBuyParams"));
				if ([ubp isKindOfClass:[NSString class]]) {
					ubpLen = (unsigned long)[(NSString *)ubp length];
				}
			}
			if ([urlAction respondsToSelector:sel_registerName("dialogResult")]) {
				id dr = ((id (*)(id, SEL))objc_msgSend)(urlAction, sel_registerName("dialogResult"));
				if (dr != nil && [dr respondsToSelector:sel_registerName("selectedActionIdentifier")]) {
					id ds = ((id (*)(id, SEL))objc_msgSend)(dr, sel_registerName("selectedActionIdentifier"));
					if ([ds isKindOfClass:[NSString class]]) {
						rw_auth_sanitize_diag_str([(NSString *)ds UTF8String], dlgSelBuf, sizeof(dlgSelBuf), false);
					}
				}
			}
			if ([urlAction respondsToSelector:sel_registerName("error")]) {
				id ae = ((id (*)(id, SEL))objc_msgSend)(urlAction, sel_registerName("error"));
				if ([ae isKindOfClass:[NSError class]]) {
					NSError *ne = (NSError *)ae;
					if (ne.domain.length > 0) {
						rw_auth_sanitize_diag_str(ne.domain.UTF8String, errDomBuf, sizeof(errDomBuf), false);
					}
					errCode = (long)ne.code;
				}
			}
		}
		rw_log("redwood_store[appstored]: PurchaseProtoAction path=%.64s item=%.24s actionType=%ld reason=%s retryId=%s ubpLen=%lu dlgSel=%s err=%s:%ld\n",
		    pathCopy.UTF8String ?: "/", itemCopy.UTF8String ?: "none",
		    atype, rsnBuf, ridBuf, ubpLen, dlgSelBuf, errDomBuf, errCode);
		origComp(urlAction);
	};
	return wrapped;
}

/* Capture storefront apiToken (non-accountsd) or rewrite accountsd /auth/v1/native on AMSURLSession */
static _Thread_local int t_in_sess_create = 0;
static void (*orig_sess_create)(id, SEL, id, unsigned long long, id, id, id);
static void (*orig_sess_create4)(id, SEL, id, id, id, id);
static id (*orig_sess_data_task_sp)(id, SEL, id, unsigned long long, id);
static id (*orig_sess_data_task_cb)(id, SEL, id, id);
static id (*orig_sess_data_task)(id, SEL, id);

static NSUInteger
rw_ams_extract_body_len(id result)
{
	if (result != nil && [result respondsToSelector:sel_registerName("data")]) {
		NSData *d = ((NSData *(*)(id, SEL))objc_msgSend)(result, sel_registerName("data"));
		if ([d isKindOfClass:[NSData class]]) {
			return d.length;
		}
	}
	return 0u;
}

static NSMutableURLRequest *
rw_accountsd_build_fallback_req(NSURLRequest *origReqCopy, NSURLRequest *effReqCopy,
    rw_auth_native_fallback_stage_t stage, const char **tagOut, rw_auth_native_mode_t *modeOut)
{
	NSMutableURLRequest *fbReq = [origReqCopy mutableCopy];
	if (fbReq == nil) {
		return nil;
	}
	[NSURLProtocol setProperty:@YES forKey:kRWAuthNativeNoRewriteProp inRequest:fbReq];
	if (stage == RW_AUTH_FB_NATIVE_NOSIG) {
		[fbReq setValue:nil forHTTPHeaderField:@"X-Apple-ActionSignature"];
		if (tagOut != NULL) *tagOut = "fb_nosig";
		if (modeOut != NULL) *modeOut = RW_AUTH_NATIVE_OFF;
		return fbReq;
	}
	if (stage == RW_AUTH_FB_NATIVE_ITUNES_SAP) {
		/* Preserve origReqCopy's SAP v200 X-Apple-ActionSignature and pair with iTunes/12.6.5 UA (ios-redfin). */
		[fbReq setValue:@RW_AUTH_NATIVE_REDFIN_UA_STR forHTTPHeaderField:@"User-Agent"];
		if (tagOut != NULL) *tagOut = "fb_itunes_sap";
		if (modeOut != NULL) *modeOut = RW_AUTH_NATIVE_ITUNES_UA;
		return fbReq;
	}
	if (stage == RW_AUTH_FB_MAC_FAST_NOSIG) {
		NSURLComponents *comps = [NSURLComponents componentsWithURL:origReqCopy.URL resolvingAgainstBaseURL:NO];
		if (comps == nil) {
			return nil;
		}
		comps.path = @"/auth/v1/native/fast";
		NSURL *newURL = comps.URL;
		if (newURL == nil) {
			return nil;
		}
		fbReq.URL = newURL;
		[fbReq setValue:nil forHTTPHeaderField:@"X-Apple-ActionSignature"];
		[fbReq setValue:@RW_AUTH_NATIVE_MAC_UA_STR forHTTPHeaderField:@"User-Agent"];
		NSString *effLu = [effReqCopy valueForHTTPHeaderField:@"X-Apple-I-MD-LU"];
		if (effLu == nil || effLu.length == 0) {
			NSDictionary *ani = rw_fetch_anisette_headers_ex(true);
			id luObj = ani[@"X-Apple-I-MD-LU"];
			if ([luObj isKindOfClass:[NSString class]] && [(NSString *)luObj length] > 0) {
				effLu = (NSString *)luObj;
			}
		}
		if ([effLu isKindOfClass:[NSString class]] && effLu.length > 0) {
			[fbReq setValue:effLu forHTTPHeaderField:@"X-Apple-I-MD-LU"];
		}
		if (tagOut != NULL) *tagOut = "fb_mac_fast";
		if (modeOut != NULL) *modeOut = RW_AUTH_NATIVE_MAC_FAST;
		return fbReq;
	}
	return nil;
}

static void
rw_accountsd_run_auth_fallback(id sessionSelf, NSURLRequest *origReqCopy, NSURLRequest *effReqCopy,
    rw_auth_native_mode_t effMode, rw_auth_native_fallback_stage_t stage, bool origHadSig,
    id primResult, id primError, long primHttpSt, NSUInteger primBodyLen, long primRaSec,
    void (^origDone)(id, id))
{
	const char *fbTag = "fb";
	rw_auth_native_mode_t fbMode = RW_AUTH_NATIVE_OFF;
	NSMutableURLRequest *fbReq = rw_accountsd_build_fallback_req(origReqCopy, effReqCopy, stage, &fbTag, &fbMode);
	if (fbReq == nil || sessionSelf == nil ||
	    ![sessionSelf respondsToSelector:sel_registerName("dataTaskPromiseWithRequest:")]) {
		rw_accountsd_auth_guard_record_outcome(primHttpSt, (unsigned long)primBodyLen, primRaSec, false);
		origDone(primResult, primError);
		return;
	}
	int64_t tFb0 = rw_monotonic_ms();
	id fbPromise = ((id (*)(id, SEL, id))objc_msgSend)(
	    sessionSelf, sel_registerName("dataTaskPromiseWithRequest:"), fbReq);
	if (fbPromise == nil || ![fbPromise respondsToSelector:sel_registerName("addFinishBlock:")]) {
		rw_accountsd_auth_guard_record_outcome(primHttpSt, (unsigned long)primBodyLen, primRaSec, false);
		origDone(primResult, primError);
		return;
	}
	rw_log("redwood_store[accountsd]: auth_native fallback stage=%d (%s) path=%s\n",
	    (int)stage, fbTag, fbReq.URL.path.UTF8String ?: "?");
	void (^fbDone)(id, NSError *) = ^(id fbResult, NSError *fbError) {
		rw_accountsd_diag_log_auth_resp(fbTag, fbMode, fbReq, fbResult, fbError, rw_monotonic_ms() - tFb0);
		long fbSt = rw_ams_extract_http_status(fbResult, fbError);
		long fbRa = rw_ams_extract_retry_after_sec(fbResult, fbError);
		NSUInteger fbBodyLen = rw_ams_extract_body_len(fbResult);
		if (fbResult != nil && fbBodyLen > 0u && fbSt == 200L) {
			rw_log("redwood_store[accountsd]: auth_diag_done tag=%s outcome=ok http=%ld body=%lu\n",
			    fbTag, fbSt, (unsigned long)fbBodyLen);
			rw_accountsd_auth_guard_record_outcome(fbSt, (unsigned long)fbBodyLen, fbRa, true);
			origDone(fbResult, fbError);
			return;
		}
		rw_auth_native_fallback_stage_t nextStage = rw_auth_native_next_fallback_stage_ex(
		    effMode, stage, fbSt, (unsigned long)fbBodyLen, fbRa, origHadSig);
		if (nextStage != RW_AUTH_FB_NONE) {
			rw_accountsd_run_auth_fallback(sessionSelf, origReqCopy, effReqCopy,
			    effMode, nextStage, origHadSig,
			    primResult, primError, primHttpSt, primBodyLen, primRaSec > 0L ? primRaSec : fbRa,
			    origDone);
			return;
		}
		if (fbResult != nil && fbBodyLen > 0u) {
			rw_log("redwood_store[accountsd]: auth_diag_done tag=%s outcome=fb_body http=%ld body=%lu\n",
			    fbTag, fbSt, (unsigned long)fbBodyLen);
			rw_accountsd_auth_guard_record_outcome(fbSt, (unsigned long)fbBodyLen, fbRa, false);
			origDone(fbResult, fbError);
		} else {
			rw_log("redwood_store[accountsd]: auth_diag_done tag=%s outcome=prim_fallback http=%ld body=%lu\n",
			    fbTag, primHttpSt, (unsigned long)primBodyLen);
			rw_accountsd_auth_guard_record_outcome(primHttpSt, (unsigned long)primBodyLen,
			    primRaSec > 0L ? primRaSec : fbRa, false);
			origDone(primResult, primError);
		}
	};
	((void (*)(id, SEL, id))objc_msgSend)(fbPromise, sel_registerName("addFinishBlock:"), fbDone);
}

static int g_front_door_repeats = 0;

static int
rw_accountsd_next_front_door_repeat(long httpSt, unsigned long bodyLen)
{
	pthread_mutex_lock(&g_auth_native_guard_mu);
	int delay = rw_auth_native_front_door_repeat_delay_sec(httpSt, bodyLen, g_front_door_repeats);
	g_front_door_repeats = (delay < 0) ? 0 : (g_front_door_repeats + 1);
	pthread_mutex_unlock(&g_auth_native_guard_mu);
	return delay;
}

static NSMutableURLRequest *
rw_accountsd_build_cfg_repeat_req(NSURLRequest *effReqCopy)
{
	NSMutableURLRequest *rep = [effReqCopy mutableCopy];
	if (rep == nil) return nil;
	[NSURLProtocol setProperty:@YES forKey:kRWAuthNativeNoRewriteProp inRequest:rep];
	NSDictionary *amd = rw_fetch_store_amd_headers();
	for (NSString *k in amd) {
		[rep setValue:amd[k] forHTTPHeaderField:k];
	}
	return rep;
}

static void
rw_accountsd_log_signin_outcome(const char *tag, id result, id error)
{
	if (result == nil || ![result respondsToSelector:sel_registerName("data")]) {
		return;
	}
	NSData *d = ((NSData *(*)(id, SEL))objc_msgSend)(result, sel_registerName("data"));
	if (![d isKindOfClass:[NSData class]] || d.length == 0u || d.length > 262144u) {
		return;
	}
	id pl = [NSPropertyListSerialization propertyListWithData:d options:0 format:NULL error:nil];
	if (![pl isKindOfClass:[NSDictionary class]]) {
		return;
	}
	NSDictionary *pd = (NSDictionary *)pl;
	NSMutableArray<NSString *> *keys = [NSMutableArray array];
	for (id k in pd) {
		if ([k isKindOfClass:[NSString class]]) [keys addObject:(NSString *)k];
	}
	[keys sortUsingSelector:@selector(compare:)];
	NSString *kstr = keys.count > 0 ? [keys componentsJoinedByString:@","] : @"none";
	int hasDsid = (pd[@"dsPersonId"] != nil || pd[@"accountInfo"] != nil) ? 1 : 0;
	int hasTok = (pd[@"passwordToken"] != nil || pd[@"authToken"] != nil) ? 1 : 0;
	char dlgId[32] = "none";
	id dlg = pd[@"dialog"];
	if ([dlg isKindOfClass:[NSDictionary class]]) {
		id did = ((NSDictionary *)dlg)[@"dialogId"];
		if ([did isKindOfClass:[NSString class]]) rw_copy_safe_token([(NSString *)did UTF8String], dlgId, sizeof(dlgId));
	}
	long errCode = [error isKindOfClass:[NSError class]] ? (long)((NSError *)error).code : 0L;
	rw_log("redwood_store[accountsd]: store sign-in outcome tag=%s len=%lu dsid=%d tok=%d dlg_id=%s err=%ld keys=%.260s\n",
	    tag ? tag : "?", (unsigned long)d.length, hasDsid, hasTok, dlgId, errCode, kstr.UTF8String ?: "none");
}

static void
rw_accountsd_report_cfg_session(id result, NSURLRequest *req)
{
	if (!g_is_accountsd || result == nil) {
		return;
	}
	NSString *aniBase = rw_anisette_configured_url();
	if (aniBase == nil || !rw_anisette_is_loopback_url(aniBase.UTF8String)) {
		return;
	}
	if (![result respondsToSelector:sel_registerName("data")]) {
		return;
	}
	NSData *d = ((NSData *(*)(id, SEL))objc_msgSend)(result, sel_registerName("data"));
	if (![d isKindOfClass:[NSData class]] || d.length == 0u || d.length > 262144u) {
		return;
	}
	id pl = [NSPropertyListSerialization propertyListWithData:d options:0 format:NULL error:nil];
	if (![pl isKindOfClass:[NSDictionary class]]) {
		return;
	}
	NSDictionary *pd = (NSDictionary *)pl;
	id stObj = pd[@"status"];
	if ([stObj respondsToSelector:@selector(integerValue)] && [stObj integerValue] != 0) {
		return;
	}
	id maObj = pd[@"m-allowed"];
	if ([maObj isKindOfClass:[NSNumber class]] && ![(NSNumber *)maObj boolValue]) {
		return;
	}
	id dsidObj = pd[@"dsPersonId"];
	if (dsidObj == nil && [pd[@"accountInfo"] isKindOfClass:[NSDictionary class]]) {
		dsidObj = ((NSDictionary *)pd[@"accountInfo"])[@"dsPersonId"];
	}
	uint64_t dsidNum = rw_pp_extract_u64(dsidObj);
	id tokObj = pd[@"passwordToken"];
	if (dsidNum == 0ULL || ![tokObj isKindOfClass:[NSString class]] || [(NSString *)tokObj length] == 0) {
		return;
	}
	NSString *dsidStr = [NSString stringWithFormat:@"%llu", (unsigned long long)dsidNum];
	NSString *tokStr = [(NSString *)tokObj copy];

	NSHTTPURLResponse *hr = rw_ams_extract_http_response(result, nil);
	NSURL *respUrl = (hr != nil && hr.URL != nil) ? hr.URL : req.URL;
	NSMutableDictionary<NSString *, NSString *> *ckDict = [NSMutableDictionary dictionaryWithCapacity:16];
	NSString *podStr = nil;
	NSString *sfStr = nil;
	if (hr != nil && [hr.allHeaderFields isKindOfClass:[NSDictionary class]]) {
		NSDictionary *rf = hr.allHeaderFields;
		if (respUrl != nil) {
			NSArray<NSHTTPCookie *> *cks = [NSHTTPCookie cookiesWithResponseHeaderFields:rf forURL:respUrl];
			for (NSHTTPCookie *c in cks) {
				if (c.name.length > 0 && c.value != nil && ckDict.count < 64) {
					ckDict[c.name] = c.value;
				}
			}
		}
		for (id rk in rf) {
			if (![rk isKindOfClass:[NSString class]]) continue;
			id rv = rf[rk];
			if (![rv isKindOfClass:[NSString class]] || [(NSString *)rv length] == 0) continue;
			NSString *kl = [(NSString *)rk lowercaseString];
			if ([kl isEqualToString:@"pod"]) {
				podStr = [(NSString *)rv copy];
			} else if ([kl isEqualToString:@"x-set-apple-store-front"]) {
				sfStr = [(NSString *)rv copy];
			}
		}
	}
	if (podStr.length == 0 && ckDict[@"itspod"].length > 0) {
		podStr = [ckDict[@"itspod"] copy];
	}
	if (sfStr.length == 0 && req != nil) {
		NSString *rsf = [req valueForHTTPHeaderField:@"X-Apple-Store-Front"];
		if (rsf.length > 0) {
			sfStr = [rsf copy];
		}
	}
	if (sfStr.length >= 3 &&
	    ([sfStr hasSuffix:@",32"] || [sfStr hasSuffix:@",34"] || [sfStr hasSuffix:@",42"])) {
		sfStr = [[sfStr substringToIndex:sfStr.length - 3] stringByAppendingString:@",29"];
	}
	NSString *guidStr = rw_fetch_store_guid_cached();
	NSMutableDictionary *payload = [NSMutableDictionary dictionaryWithDictionary:@{
		@"dsid": dsidStr,
		@"password_token": tokStr,
		@"cookies": ckDict,
	}];
	if (podStr.length > 0) payload[@"pod"] = podStr;
	if (sfStr.length > 0) payload[@"storefront"] = sfStr;
	if (guidStr.length > 0) payload[@"guid"] = guidStr;
	NSData *jsonBody = [NSJSONSerialization dataWithJSONObject:payload options:0 error:nil];
	if (jsonBody.length == 0) {
		return;
	}
	NSString *endpoint = [aniBase stringByAppendingString:@"/v1/configurator/session"];
	NSUInteger ckCnt = ckDict.count;
	char podBuf[16] = "default";
	char sfBuf[32] = "default";
	if (podStr.length > 0) rw_auth_sanitize_diag_str(podStr.UTF8String, podBuf, sizeof(podBuf), false);
	if (sfStr.length > 0) rw_auth_sanitize_diag_str(sfStr.UTF8String, sfBuf, sizeof(sfBuf), false);
	NSString *podLog = [NSString stringWithUTF8String:podBuf] ?: @"default";
	NSString *sfLog = [NSString stringWithUTF8String:sfBuf] ?: @"default";
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
		@autoreleasepool {
			long st = 0L;
			(void)rw_anisette_http_request(@"POST", endpoint, @"application/json", jsonBody, 4, 4096u, &st);
			rw_log("redwood_store[accountsd]: cfg_sess_saved http=%ld dsid=1 tok=1 ck=%lu pod=%.12s sf=%.24s\n",
			    st, (unsigned long)ckCnt,
			    podLog.UTF8String ?: "default", sfLog.UTF8String ?: "default");
		}
	});
}

static id
rw_accountsd_wrap_auth_completion(id sessionSelf, id origReq, id effReq,
    rw_auth_native_mode_t effMode, id h2)
{
	if (h2 == nil || origReq == nil || effReq == nil) {
		return h2;
	}
	int64_t t0 = rw_monotonic_ms();
	NSURLRequest *origReqCopy = [(NSURLRequest *)origReq copy];
	NSURLRequest *effReqCopy = [(NSURLRequest *)effReq copy];
	bool origHadSig = ([origReqCopy valueForHTTPHeaderField:@"X-Apple-ActionSignature"].length > 0);
	void (^origDone)(id, id) = [(void (^)(id, id))h2 copy];
	void (^wrapped)(id, id) = ^(id result, id error) {
		int64_t dtMs = rw_monotonic_ms() - t0;
		rw_accountsd_diag_log_auth_resp("primary", effMode, effReqCopy, result, error, dtMs);
		long httpSt = rw_ams_extract_http_status(result, error);
		long raSec = rw_ams_extract_retry_after_sec(result, error);
		NSUInteger primBodyLen = rw_ams_extract_body_len(result);
		if (httpSt == 200L && primBodyLen > 0u && error == nil) {
			(void)rw_accountsd_next_front_door_repeat(200L, (unsigned long)primBodyLen);
			rw_accountsd_log_signin_outcome("primary", result, error);
			rw_accountsd_report_cfg_session(result, effReqCopy);
			rw_accountsd_auth_guard_record_outcome(httpSt, (unsigned long)primBodyLen, raSec, true);
			origDone(result, error);
			return;
		}
		if (effMode == RW_AUTH_NATIVE_CONFIGURATOR && httpSt != 400L &&
		    sessionSelf != nil && [sessionSelf respondsToSelector:sel_registerName("dataTaskPromiseWithRequest:")]) {
			int delaySec = rw_accountsd_next_front_door_repeat(httpSt, (unsigned long)primBodyLen);
			if (delaySec > 0) {
				rw_log("redwood_store[accountsd]: store sign-in front-door drop http=%ld body=%lu -> retry in %ds\n",
				    httpSt, (unsigned long)primBodyLen, delaySec);
				__block id keptSession = sessionSelf;
				dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)delaySec * NSEC_PER_SEC),
				    dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
					NSMutableURLRequest *repReq = rw_accountsd_build_cfg_repeat_req(effReqCopy);
					if (repReq == nil) {
						keptSession = nil;
						rw_accountsd_auth_guard_record_outcome(httpSt, (unsigned long)primBodyLen, raSec, false);
						origDone(result, error);
						return;
					}
					int64_t tRep0 = rw_monotonic_ms();
					id repPromise = ((id (*)(id, SEL, id))objc_msgSend)(
					    keptSession, sel_registerName("dataTaskPromiseWithRequest:"), repReq);
					if (repPromise == nil || ![repPromise respondsToSelector:sel_registerName("addFinishBlock:")]) {
						keptSession = nil;
						rw_accountsd_auth_guard_record_outcome(httpSt, (unsigned long)primBodyLen, raSec, false);
						origDone(result, error);
						return;
					}
					void (^repDone)(id, NSError *) = ^(id repRes, NSError *repErr) {
						rw_accountsd_diag_log_auth_resp("cfg_retry", effMode, repReq, repRes, repErr, rw_monotonic_ms() - tRep0);
						long rSt = rw_ams_extract_http_status(repRes, repErr);
						long rRa = rw_ams_extract_retry_after_sec(repRes, repErr);
						NSUInteger rLen = rw_ams_extract_body_len(repRes);
						bool rOk = (rSt == 200L && rLen > 0u && repErr == nil);
						if (rOk) {
							rw_accountsd_log_signin_outcome("cfg_retry", repRes, repErr);
							rw_accountsd_report_cfg_session(repRes, repReq);
						}
						rw_accountsd_auth_guard_record_outcome(rSt, (unsigned long)rLen, rRa, rOk);
						keptSession = nil;
						origDone(repRes, repErr);
					};
					((void (*)(id, SEL, id))objc_msgSend)(repPromise, sel_registerName("addFinishBlock:"), repDone);
				});
				return;
			}
		}
		rw_auth_native_fallback_stage_t nextStage = rw_auth_native_next_fallback_stage_ex(
		    effMode, RW_AUTH_FB_NONE, httpSt, (unsigned long)primBodyLen, raSec, origHadSig);
		if (nextStage != RW_AUTH_FB_NONE && sessionSelf != nil &&
		    [sessionSelf respondsToSelector:sel_registerName("dataTaskPromiseWithRequest:")]) {
			rw_accountsd_run_auth_fallback(sessionSelf, origReqCopy, effReqCopy,
			    effMode, nextStage, origHadSig,
			    result, error, httpSt, primBodyLen, raSec, origDone);
			return;
		}
		rw_accountsd_auth_guard_record_outcome(httpSt, (unsigned long)primBodyLen, raSec, false);
		origDone(result, error);
	};
	return wrapped;
}

static bool
rw_accountsd_maybe_shortcircuit_auth(id req, id h2)
{
	bool isInteractive = rw_accountsd_req_is_interactive(req);
	int64_t remMs = 0LL;
	if (rw_accountsd_auth_guard_try_enter(isInteractive, &remMs)) {
		return false;
	}
	char line[256];
	int n = snprintf(line, sizeof(line),
	    "ts=%lld tag=cb_skip mode=guard path=/auth/v1/native http=0 dt_ms=0 rem_ms=%lld ia=%d\n",
	    (long long)time(NULL), (long long)remMs, isInteractive ? 1 : 0);
	if (n > 0) {
		size_t wlen = ((size_t)n >= sizeof(line)) ? (sizeof(line) - 1u) : (size_t)n;
		rw_store_auth_diag_append(line, wlen);
	}
	if (h2 != nil) {
		void (^origDone)(id, id) = [(void (^)(id, id))h2 copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
			NSError *err = [NSError errorWithDomain:@"AMSErrorDomain"
			                                   code:301
			                               userInfo:@{ NSLocalizedDescriptionKey: @"auth_native storm cooldown active" }];
			origDone(nil, err);
		});
	}
	return true;
}

static void
hook_sess_create(id self, SEL _cmd, id req, unsigned long long sp, id activity, id h1, id h2)
{
	if (t_in_sess_create > 0) {
		if (orig_sess_create != NULL) {
			orig_sess_create(self, _cmd, req, sp, activity, h1, h2);
		}
		return;
	}
	if (g_is_accountsd) {
		bool isNoRewrite = ([req isKindOfClass:[NSURLRequest class]] &&
		    [NSURLProtocol propertyForKey:kRWAuthNativeNoRewriteProp inRequest:(NSURLRequest *)req] != nil);
		bool isAuth = (!isNoRewrite && rw_req_is_accountsd_auth_native(req));
		if (isAuth && rw_accountsd_maybe_shortcircuit_auth(req, h2)) {
			return;
		}
		rw_auth_native_mode_t effMode = RW_AUTH_NATIVE_OFF;
		id effReq = isAuth ? rw_rewrite_accountsd_auth_request_ex(req, &effMode) : req;
		id effH2 = (isAuth && h2 != nil) ? rw_accountsd_wrap_auth_completion(self, req, effReq, effMode, h2) : h2;
		if (orig_sess_create != NULL) {
			t_in_sess_create++;
			orig_sess_create(self, _cmd, effReq, sp, activity, h1, effH2);
			t_in_sess_create--;
		}
		return;
	}
	NSURL *u = [req respondsToSelector:@selector(URL)] ? ((NSURL *(*)(id, SEL))objc_msgSend)(req, @selector(URL)) : nil;
	NSString *us = u.absoluteString;
	bool want_api_tok = (us != nil && [us containsString:@"apiToken"]);
	bool want_dd_cap = false;
	id effReq = rw_maybe_rewrite_store_ua(req);
	if (g_is_appstored) {
		rw_dd_capture_request_headers(effReq);
		NSURL *eu = [effReq respondsToSelector:@selector(URL)] ? ((NSURL *(*)(id, SEL))objc_msgSend)(effReq, @selector(URL)) : u;
		NSString *host = eu.host;
		if (host != nil && rw_dd_cookie_host_allowed(host.UTF8String)) {
			want_dd_cap = true;
		}
	}
	if ((want_api_tok || want_dd_cap || g_is_appstored) && h2 != nil) {
		void (^origDone)(id, id) = [(void (^)(id, id))h2 copy];
		void (^wrapped)(id, id) = ^(id result, id error) {
			if (g_is_appstored && result != nil) {
				NSDictionary *synth = rw_lookup_synth_buy(result);
				if (synth != nil) {
					rw_apply_synth_buy_to_result(result, synth);
					error = nil;
					NSData *sd = [synth[@"data"] isKindOfClass:[NSData class]] ? (NSData *)synth[@"data"] : nil;
					rw_log("redwood_store[appstored]: PurchaseProto synth applied to AMSURLResult (data=%lu)\n",
					    (unsigned long)sd.length);
				}
			}
			if (want_api_tok && result != nil && [result respondsToSelector:sel_registerName("data")]) {
				NSData *d = ((NSData *(*)(id, SEL))objc_msgSend)(result, sel_registerName("data"));
				rw_capture_api_token(d);
			}
			if (want_dd_cap && result != nil) {
				rw_dd_capture_response_cookies(result);
			}
			origDone(result, error);
		};
		if (orig_sess_create != NULL) {
			t_in_sess_create++;
			orig_sess_create(self, _cmd, effReq, sp, activity, h1, wrapped);
			t_in_sess_create--;
		}
		return;
	}
	if (orig_sess_create != NULL) {
		t_in_sess_create++;
		orig_sess_create(self, _cmd, effReq, sp, activity, h1, h2);
		t_in_sess_create--;
	}
}

static void
hook_sess_create4(id self, SEL _cmd, id req, id activity, id h1, id h2)
{
	if (t_in_sess_create > 0) {
		if (orig_sess_create4 != NULL) {
			orig_sess_create4(self, _cmd, req, activity, h1, h2);
		}
		return;
	}
	if (g_is_accountsd) {
		bool isNoRewrite = ([req isKindOfClass:[NSURLRequest class]] &&
		    [NSURLProtocol propertyForKey:kRWAuthNativeNoRewriteProp inRequest:(NSURLRequest *)req] != nil);
		bool isAuth = (!isNoRewrite && rw_req_is_accountsd_auth_native(req));
		if (isAuth && rw_accountsd_maybe_shortcircuit_auth(req, h2)) {
			return;
		}
		rw_auth_native_mode_t effMode = RW_AUTH_NATIVE_OFF;
		id effReq = isAuth ? rw_rewrite_accountsd_auth_request_ex(req, &effMode) : req;
		id effH2 = (isAuth && h2 != nil) ? rw_accountsd_wrap_auth_completion(self, req, effReq, effMode, h2) : h2;
		if (orig_sess_create4 != NULL) {
			t_in_sess_create++;
			orig_sess_create4(self, _cmd, effReq, activity, h1, effH2);
			t_in_sess_create--;
		}
		return;
	}
	NSURL *u = [req respondsToSelector:@selector(URL)] ? ((NSURL *(*)(id, SEL))objc_msgSend)(req, @selector(URL)) : nil;
	NSString *us = u.absoluteString;
	bool want_api_tok = (us != nil && [us containsString:@"apiToken"]);
	bool want_dd_cap = false;
	id effReq = rw_maybe_rewrite_store_ua(req);
	if (g_is_appstored) {
		rw_dd_capture_request_headers(effReq);
		NSURL *eu = [effReq respondsToSelector:@selector(URL)] ? ((NSURL *(*)(id, SEL))objc_msgSend)(effReq, @selector(URL)) : u;
		NSString *host = eu.host;
		if (host != nil && rw_dd_cookie_host_allowed(host.UTF8String)) {
			want_dd_cap = true;
		}
	}
	if ((want_api_tok || want_dd_cap || g_is_appstored) && h2 != nil) {
		void (^origDone)(id, id) = [(void (^)(id, id))h2 copy];
		void (^wrapped)(id, id) = ^(id result, id error) {
			if (g_is_appstored && result != nil) {
				NSDictionary *synth = rw_lookup_synth_buy(result);
				if (synth != nil) {
					rw_apply_synth_buy_to_result(result, synth);
					error = nil;
					NSData *sd = [synth[@"data"] isKindOfClass:[NSData class]] ? (NSData *)synth[@"data"] : nil;
					rw_log("redwood_store[appstored]: PurchaseProto synth applied to AMSURLResult (data=%lu)\n",
					    (unsigned long)sd.length);
				}
			}
			if (want_api_tok && result != nil && [result respondsToSelector:sel_registerName("data")]) {
				NSData *d = ((NSData *(*)(id, SEL))objc_msgSend)(result, sel_registerName("data"));
				rw_capture_api_token(d);
			}
			if (want_dd_cap && result != nil) {
				rw_dd_capture_response_cookies(result);
			}
			origDone(result, error);
		};
		if (orig_sess_create4 != NULL) {
			t_in_sess_create++;
			orig_sess_create4(self, _cmd, effReq, activity, h1, wrapped);
			t_in_sess_create--;
		}
		return;
	}
	if (orig_sess_create4 != NULL) {
		t_in_sess_create++;
		orig_sess_create4(self, _cmd, effReq, activity, h1, h2);
		t_in_sess_create--;
	}
}

/* Additional AMSURLSession entry points (OneiOS PR #626): rewrite request & capture headers
 * without altering completionHandler ABI (signpostID width varies I/Q across builds). */
static void rw_dd_capture_request_headers(id req);

static id
rw_sess_rewrite_and_capture_req(id req)
{
	if (g_is_accountsd) {
		return req;
	}
	id effReq = rw_maybe_rewrite_store_ua(req);
	if (g_is_appstored) {
		rw_dd_capture_request_headers(effReq);
	}
	return effReq;
}

static id
hook_sess_data_task_sp(id self, SEL _cmd, id req, unsigned long long sp, id completion)
{
	if (t_in_sess_create > 0 || orig_sess_data_task_sp == NULL) {
		return orig_sess_data_task_sp != NULL ? orig_sess_data_task_sp(self, _cmd, req, sp, completion) : nil;
	}
	id effReq = rw_sess_rewrite_and_capture_req(req);
	t_in_sess_create++;
	id task = orig_sess_data_task_sp(self, _cmd, effReq, sp, completion);
	t_in_sess_create--;
	return task;
}

static id
hook_sess_data_task_cb(id self, SEL _cmd, id req, id completion)
{
	if (t_in_sess_create > 0 || orig_sess_data_task_cb == NULL) {
		return orig_sess_data_task_cb != NULL ? orig_sess_data_task_cb(self, _cmd, req, completion) : nil;
	}
	id effReq = rw_sess_rewrite_and_capture_req(req);
	t_in_sess_create++;
	id task = orig_sess_data_task_cb(self, _cmd, effReq, completion);
	t_in_sess_create--;
	return task;
}

static id
hook_sess_data_task(id self, SEL _cmd, id req)
{
	if (t_in_sess_create > 0 || orig_sess_data_task == NULL) {
		return orig_sess_data_task != NULL ? orig_sess_data_task(self, _cmd, req) : nil;
	}
	id effReq = rw_sess_rewrite_and_capture_req(req);
	t_in_sess_create++;
	id task = orig_sess_data_task(self, _cmd, effReq);
	t_in_sess_create--;
	return task;
}

/* AppStore fetchMediaToken: wait cleanly on condvar for real token or storefront apiToken */
static id (*orig_fetch_media_token)(id, SEL);
static id
hook_fetch_media_token(id self, SEL _cmd)
{
	if (orig_fetch_media_token == NULL) {
		return nil;
	}
	if (!g_is_appstore) {
		return orig_fetch_media_token(self, _cmd);
	}
	Class mutCls = objc_getClass("AMSMutablePromise");
	id ours = mutCls != Nil ? [[mutCls alloc] init] : nil;
	id real = orig_fetch_media_token(self, _cmd);
	if (ours == nil || real == nil || ![real respondsToSelector:sel_registerName("addFinishBlock:")]) {
		return real;
	}
	void (^finishBlock)(id, id) = ^(id result, id error) {
		if (((BOOL (*)(id, SEL))objc_msgSend)(ours, sel_registerName("isFinished"))) {
			return;
		}
		if (result != nil) {
			((void (*)(id, SEL, id))objc_msgSend)(ours, sel_registerName("finishWithResult:"), result);
		} else {
			/* Wait up to 12s on condvar (monotonic relative on Apple) for storefront apiToken */
			dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
				int64_t end_ms = rw_monotonic_ms() + 12000LL;
				pthread_mutex_lock(&g_token_mu);
				while (g_api_token[0] == '\0') {
					int64_t rem_ms = end_ms - rw_monotonic_ms();
					if (rem_ms <= 0LL) {
						break;
					}
#ifdef __APPLE__
					struct timespec rel;
					rel.tv_sec = (time_t)(rem_ms / 1000LL);
					rel.tv_nsec = (long)((rem_ms % 1000LL) * 1000000LL);
					if (pthread_cond_timedwait_relative_np(&g_token_cv, &g_token_mu, &rel) != 0) {
						break;
					}
#else
					struct timespec ts;
					struct timeval tv;
					gettimeofday(&tv, NULL);
					ts.tv_sec = tv.tv_sec + (time_t)(rem_ms / 1000LL);
					ts.tv_nsec = tv.tv_usec * 1000L + (long)((rem_ms % 1000LL) * 1000000LL);
					if (ts.tv_nsec >= 1000000000L) {
						ts.tv_sec++;
						ts.tv_nsec -= 1000000000L;
					}
					if (pthread_cond_timedwait(&g_token_cv, &g_token_mu, &ts) != 0) {
						break;
					}
#endif
				}
				pthread_mutex_unlock(&g_token_mu);

				if (!((BOOL (*)(id, SEL))objc_msgSend)(ours, sel_registerName("isFinished"))) {
					id made = rw_make_media_token();
					if (made != nil) {
						((void (*)(id, SEL, id))objc_msgSend)(ours, sel_registerName("finishWithResult:"), made);
					} else if ([ours respondsToSelector:sel_registerName("finishWithError:")]) {
						NSError *ferr = [error isKindOfClass:[NSError class]]
						    ? (NSError *)error
						    : [NSError errorWithDomain:@"AMSErrorDomain"
						                          code:301
						                      userInfo:@{ NSLocalizedDescriptionKey: @"media token unavailable" }];
						((void (*)(id, SEL, id))objc_msgSend)(ours, sel_registerName("finishWithError:"), ferr);
					}
				}
			});
		}
	};
	((void (*)(id, SEL, id))objc_msgSend)(real, sel_registerName("addFinishBlock:"), finishBlock);
	return ours;
}

/* Fix Placeholder.mill iconArtwork URLs -> sibling real artwork URL */
static int
rw_fix_icons_walk(id obj, int depth)
{
	if (obj == nil || depth >= 32) {
		return 0;
	}
	int changed = 0;
	if ([obj isKindOfClass:[NSDictionary class]]) {
		static NSString *const iconKeys[4] = {
			@"iconArtwork", @"customIconArtwork", @"circularIconArtwork", @"ovalIconArtwork"
		};
		static NSString *const artKeys[4] = {
			@"artwork", @"customArtwork", @"circularArtwork", @"ovalArtwork"
		};
		NSDictionary *dict = (NSDictionary *)obj;
		for (int i = 0; i < 4; i++) {
			id ia = dict[iconKeys[i]];
			id aw = dict[artKeys[i]];
			if ([ia isKindOfClass:[NSMutableDictionary class]] && [aw isKindOfClass:[NSDictionary class]]) {
				id iau = ((NSDictionary *)ia)[@"url"];
				id awu = ((NSDictionary *)aw)[@"url"];
				if ([iau isKindOfClass:[NSString class]] && [awu isKindOfClass:[NSString class]] &&
				    [(NSString *)iau containsString:@"Placeholder.mill"] &&
				    ![(NSString *)awu containsString:@"Placeholder.mill"]) {
					((NSMutableDictionary *)ia)[@"url"] = awu;
					changed++;
				}
			}
		}
		for (id val in dict.allValues) {
			changed += rw_fix_icons_walk(val, depth + 1);
		}
	} else if ([obj isKindOfClass:[NSArray class]]) {
		for (id item in (NSArray *)obj) {
			changed += rw_fix_icons_walk(item, depth + 1);
		}
	}
	return changed;
}

static id (*orig_result_data)(id, SEL);
static id
hook_result_data(id self, SEL _cmd)
{
	if (g_is_appstored && self != nil) {
		NSDictionary *synth = rw_lookup_synth_buy(self);
		if (synth != nil && [synth[@"data"] isKindOfClass:[NSData class]]) {
			return synth[@"data"];
		}
	}
	if (orig_result_data == NULL) {
		return nil;
	}
	NSData *data = orig_result_data(self, _cmd);
	if (!g_is_appstore || data == nil) {
		return data;
	}
	static char kIconCacheKey;
	id cached = objc_getAssociatedObject(self, &kIconCacheKey);
	if (cached != nil) {
		return cached == (id)kCFBooleanFalse ? data : cached;
	}
	id resp = [self respondsToSelector:@selector(response)] ? ((id (*)(id, SEL))objc_msgSend)(self, @selector(response)) : nil;
	NSURL *u = [resp respondsToSelector:@selector(URL)] ? ((NSURL *(*)(id, SEL))objc_msgSend)(resp, @selector(URL)) : nil;
	NSString *us = u.absoluteString;
	NSData *patched = nil;
	if (us != nil && [us containsString:@"amp-api"] &&
	    data.length >= 16u && data.length <= 4u * 1024u * 1024u &&
	    memmem(data.bytes, data.length, "Placeholder.mill", 16u) != NULL) {
		NSError *err = nil;
		id root = [NSJSONSerialization JSONObjectWithData:data options:NSJSONReadingMutableContainers error:&err];
		if (root != nil && rw_fix_icons_walk(root, 0) > 0) {
			patched = [NSJSONSerialization dataWithJSONObject:root options:0 error:&err];
		}
	}
	objc_setAssociatedObject(self, &kIconCacheKey, patched != nil ? (id)patched : (id)kCFBooleanFalse, OBJC_ASSOCIATION_RETAIN);
	return patched != nil ? patched : data;
}

static id (*orig_result_object)(id, SEL);
static id
hook_result_object(id self, SEL _cmd)
{
	if (g_is_appstored && self != nil) {
		NSDictionary *synth = rw_lookup_synth_buy(self);
		if (synth != nil && synth[@"obj"] != nil) {
			return synth[@"obj"];
		}
	}
	return orig_result_object != NULL ? orig_result_object(self, _cmd) : nil;
}

/* ISAMSBagShim absinthe-requests fallback */
static NSArray *
rw_absinthe_array(void)
{
	static NSArray *arr = nil;
	static dispatch_once_t onceToken;
	dispatch_once(&onceToken, ^{
		NSData *d = [NSData dataWithBytes:kAbsintheRequestsJSON length:strlen(kAbsintheRequestsJSON)];
		id obj = [NSJSONSerialization JSONObjectWithData:d options:0 error:nil];
		if ([obj isKindOfClass:[NSArray class]]) {
			arr = (NSArray *)obj;
		}
	});
	return arr;
}

static id (*orig_shim_arrayForKey)(id, SEL, id);
static id
hook_shim_arrayForKey(id self, SEL _cmd, id key)
{
	id r = orig_shim_arrayForKey != NULL ? orig_shim_arrayForKey(self, _cmd, key) : nil;
	if (r == nil && [key isKindOfClass:[NSString class]] && [(NSString *)key isEqualToString:@"absinthe-requests"]) {
		return rw_absinthe_array();
	}
	return r;
}

static id (*orig_shim_bagVal)(id, SEL, id, NSInteger);
static id
hook_shim_bagVal(id self, SEL _cmd, id key, NSInteger valType)
{
	id r = orig_shim_bagVal != NULL ? orig_shim_bagVal(self, _cmd, key, valType) : nil;
	if (r == nil && [key isKindOfClass:[NSString class]] && [(NSString *)key isEqualToString:@"absinthe-requests"]) {
		return rw_absinthe_array();
	}
	return r;
}

static NSInteger (*orig_ams_reverse_push_enabled)(id, SEL);
static NSInteger
hook_ams_reverse_push_enabled(id self, SEL _cmd)
{
	if (rw_ams_should_disable_reverse_push(g_is_store_proc)) {
		return (NSInteger)rw_ams_reverse_push_override(g_is_store_proc);
	}
	return orig_ams_reverse_push_enabled != NULL ? orig_ams_reverse_push_enabled(self, _cmd) : 0;
}

static id (*orig_ams_should_enable_rp)(id, SEL, id);
static uint32_t g_rp_disable_log_cnt = 0;
static id
hook_ams_should_enable_rp(id self, SEL _cmd, id task)
{
	if (rw_ams_should_disable_reverse_push(g_is_store_proc)) {
		Class promiseCls = objc_getClass("AMSPromise");
		Class boolCls = objc_getClass("AMSBoolean");
		if (promiseCls != Nil && boolCls != Nil) {
			id noObj = ((id (*)(id, SEL, BOOL))objc_msgSend)(
			    (id)boolCls, sel_registerName("booleanWithBool:"), NO);
			id p = noObj != nil ? ((id (*)(id, SEL, id))objc_msgSend)(
			    (id)promiseCls, sel_registerName("promiseWithResult:"), noObj) : nil;
			if (p != nil) {
				if (g_store_verbose &&
				    __atomic_fetch_add(&g_rp_disable_log_cnt, 1u, __ATOMIC_RELAXED) < 1u) {
					rw_log("redwood_store[%s]: Reverse push disabled -> direct HTTPS (skip 35s APSR hang)\n",
					    g_proc);
				}
				return p;
			}
		}
	}
	return orig_ams_should_enable_rp != NULL ? orig_ams_should_enable_rp(self, _cmd, task) : nil;
}

static volatile int g_acd_ams_plugin_hooked = 0;
static volatile int g_acd_ams_logout_hooked = 0;

static void
rw_acd_write_park_hook_ready(void)
{
	static int wrote = 0;
	if (!g_is_accountsd || __atomic_exchange_n(&wrote, 1, __ATOMIC_ACQ_REL) != 0) {
		return;
	}
	const char *dir = "/private/var/mobile/Library/Preferences/com.redwood.storeswitch";
	const char *path = "/private/var/mobile/Library/Preferences/com.redwood.storeswitch/.hook_ready";
	(void)mkdir(dir, 0700);
	char buf[32];
	int n = snprintf(buf, sizeof(buf), "%d\n", (int)getpid());
	if (n <= 0 || (size_t)n >= sizeof(buf)) {
		return;
	}
	int fd = rw_open_retry(path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0644);
	if (fd >= 0) {
		ssize_t wr;
		do {
			wr = write(fd, buf, (size_t)n);
		} while (wr < 0 && errno == EINTR);
		close(fd);
	}
}

static bool
rw_acd_park_guard_active_for_account(id account)
{
	if (!g_is_accountsd || account == nil) {
		return false;
	}
	id acctType = [account respondsToSelector:@selector(accountType)]
	    ? ((id (*)(id, SEL))objc_msgSend)(account, @selector(accountType)) : nil;
	id typeId = [acctType respondsToSelector:@selector(identifier)]
	    ? ((id (*)(id, SEL))objc_msgSend)(acctType, @selector(identifier)) : nil;
	if (![typeId isKindOfClass:[NSString class]] ||
	    ![(NSString *)typeId isEqualToString:@"com.apple.account.iTunesStore"]) {
		return false;
	}
	id identObj = [account respondsToSelector:@selector(identifier)]
	    ? ((id (*)(id, SEL))objc_msgSend)(account, @selector(identifier)) : nil;
	if (![identObj isKindOfClass:[NSString class]]) {
		return false;
	}
	const char *identStr = [(NSString *)identObj UTF8String];
	if (identStr == NULL || identStr[0] == '\0') {
		return false;
	}
	int fd = rw_open_retry(
	    "/private/var/mobile/Library/Preferences/com.redwood.storeswitch/park_guard.json",
	    O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0);
	if (fd < 0) {
		return false;
	}
	struct stat st;
	char buf[520];
	ssize_t n = -1;
	if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size >= 20 && st.st_size <= 512 &&
	    (st.st_uid == 501u || st.st_uid == 0u)) {
		do {
			n = read(fd, buf, sizeof(buf) - 1u);
		} while (n < 0 && errno == EINTR);
	}
	close(fd);
	if (n <= 0) {
		return false;
	}
	buf[n] = '\0';
	return rw_store_switch_park_guard_matches(buf, (size_t)n, identStr, (int64_t)time(NULL));
}

static BOOL (*orig_ams_plugin_should_signout)(id, SEL, id);
static BOOL
hook_ams_plugin_should_signout(id self, SEL _cmd, id account)
{
	if (rw_acd_park_guard_active_for_account(account)) {
		rw_log("redwood_store[accountsd]: store_switch park guard active -> skip _shouldSignOutOfModifiedAccount\n");
		return NO;
	}
	return orig_ams_plugin_should_signout != NULL ? orig_ams_plugin_should_signout(self, _cmd, account) : NO;
}

static void (*orig_ams_plugin_logout)(id, SEL, id, id);
static void
hook_ams_plugin_logout(id self, SEL _cmd, id account, id store)
{
	if (rw_acd_park_guard_active_for_account(account)) {
		rw_log("redwood_store[accountsd]: store_switch park guard active -> skip _logoutOfAccount\n");
		return;
	}
	if (orig_ams_plugin_logout != NULL) {
		orig_ams_plugin_logout(self, _cmd, account, store);
	}
}

static void (*orig_ams_plugin_remove_auth)(id, SEL, id, id);
static void
hook_ams_plugin_remove_auth(id self, SEL _cmd, id account, id store)
{
	if (rw_acd_park_guard_active_for_account(account)) {
		rw_log("redwood_store[accountsd]: store_switch park guard active -> preserve token/cookies\n");
		return;
	}
	if (orig_ams_plugin_remove_auth != NULL) {
		orig_ams_plugin_remove_auth(self, _cmd, account, store);
	}
}

static id (*orig_ams_logout_task_logout)(id, SEL);
static id
hook_ams_logout_task_logout(id self, SEL _cmd)
{
	id acct = [self respondsToSelector:@selector(account)]
	    ? ((id (*)(id, SEL))objc_msgSend)(self, @selector(account)) : nil;
	if (rw_acd_park_guard_active_for_account(acct)) {
		rw_log("redwood_store[accountsd]: store_switch guard active -> skip AMSLogoutTask logout\n");
		Class bpCls = objc_getClass("AMSBinaryPromise");
		if (bpCls != Nil && [(id)bpCls respondsToSelector:sel_registerName("promiseWithSuccess")]) {
			return ((id (*)(id, SEL))objc_msgSend)((id)bpCls, sel_registerName("promiseWithSuccess"));
		}
		Class pCls = objc_getClass("AMSPromise");
		if (pCls != Nil && [(id)pCls respondsToSelector:sel_registerName("promiseWithResult:")]) {
			return ((id (*)(id, SEL, id))objc_msgSend)((id)pCls, sel_registerName("promiseWithResult:"), @YES);
		}
		return nil;
	}
	return orig_ams_logout_task_logout != NULL ? orig_ams_logout_task_logout(self, _cmd) : nil;
}

static void
install_store_hooks(void)
{
	if (!g_is_store_proc) {
		return;
	}
	static bool done_acd = false;
	static bool done_acd_ams = false;
	static bool done_acd_park = false;
	static bool done_acd_logout = false;
	static bool done_ams = false;
	static bool done_rp = false;
	static bool done_asd = false;
	static bool done_req = false;
	static bool done_shim = false;

	if (g_is_accountsd) {
		rw_acd_write_park_hook_ready();
	}
	if (g_is_accountsd && !done_acd_park && objc_getClass("AMSAccountNotificationPlugin") != Nil) {
		int pcnt = 0;
		pcnt += rw_hook_method("AMSAccountNotificationPlugin", "_shouldSignOutOfModifiedAccount:", true,
		    (IMP)hook_ams_plugin_should_signout, (IMP *)&orig_ams_plugin_should_signout) ? 1 : 0;
		pcnt += rw_hook_method("AMSAccountNotificationPlugin", "_logoutOfAccount:store:", false,
		    (IMP)hook_ams_plugin_logout, (IMP *)&orig_ams_plugin_logout) ? 1 : 0;
		pcnt += rw_hook_method("AMSAccountNotificationPlugin", "_removeAuthenticationStateForAccount:store:", false,
		    (IMP)hook_ams_plugin_remove_auth, (IMP *)&orig_ams_plugin_remove_auth) ? 1 : 0;
		if (pcnt > 0) {
			done_acd_park = true;
			__atomic_store_n(&g_acd_ams_plugin_hooked, 1, __ATOMIC_RELEASE);
			rw_record_boot_hooks(RW_GRP_ACD_AMS, pcnt);
			if (g_store_verbose) {
				rw_log("redwood_store[accountsd]: AMSAccountNotificationPlugin park guard armed (%d)\n", pcnt);
			}
		}
	}
	if (g_is_accountsd && !done_acd_logout && objc_getClass("AMSLogoutTask") != Nil) {
		if (rw_hook_method("AMSLogoutTask", "logout", false,
		        (IMP)hook_ams_logout_task_logout, (IMP *)&orig_ams_logout_task_logout)) {
			done_acd_logout = true;
			__atomic_store_n(&g_acd_ams_logout_hooked, 1, __ATOMIC_RELEASE);
			rw_record_boot_hooks(RW_GRP_ACD_AMS, 1);
			if (g_store_verbose) {
				rw_log("redwood_store[accountsd]: AMSLogoutTask logout guard armed\n");
			}
		}
	}

	if (g_is_accountsd && !done_acd) {
		if (rw_hook_method("ACDDatabaseConnection", "managedObjectContext", false,
		        (IMP)hook_acd_moc, (IMP *)&orig_acd_moc)) {
			done_acd = true;
			rw_record_boot_hooks(RW_GRP_ACD, 1);
			if (g_store_verbose) {
				rw_log("redwood_store[accountsd]: hooked ACDDatabaseConnection\n");
			}
		}
	}
	if (g_is_accountsd && !done_acd_ams && objc_getClass("AMSURLSession") != Nil) {
		int cnt = 0;
		cnt += rw_hook_method("AMSURLSession",
		    "createDataTaskWithRequest:signpostID:activity:dataTaskCreationCompletionHandler:requestCompletionHandler:",
		    false, (IMP)hook_sess_create, (IMP *)&orig_sess_create) ? 1 : 0;
		cnt += rw_hook_method("AMSURLSession",
		    "createDataTaskWithRequest:activity:dataTaskCreationCompletionHandler:requestCompletionHandler:",
		    false, (IMP)hook_sess_create4, (IMP *)&orig_sess_create4) ? 1 : 0;
		cnt += rw_hook_method("AMSDefaults", "enableRemoteSecuritySigning", true,
		    (IMP)hook_no_remote_signing, NULL) ? 1 : 0;
		cnt += rw_hook_method("AMSURLRequestEncoder", "enableRemoteSecuritySigning", false,
		    (IMP)hook_no_remote_signing, NULL) ? 1 : 0;
		cnt += rw_hook_method("AMSUserAgent", "_sharedComponentFairPlayDeviceType", false,
		    (IMP)hook_fp_devtype_accountsd, (IMP *)&orig_fp_devtype_acd) ? 1 : 0;
		cnt += rw_hook_method("ACAccount", "ams_setStorefront:forMediaType:", false,
		    (IMP)hook_ams_set_storefront_media, (IMP *)&orig_ams_set_storefront_media) ? 1 : 0;
		if (cnt > 0) {
			done_acd_ams = true;
			rw_record_boot_hooks(RW_GRP_ACD_AMS, cnt);
			if (g_store_verbose) {
				rw_log("redwood_store[accountsd]: auth_native/AMS hooks installed (%d)\n", cnt);
			}
		}
	}
	static bool done_store_h3 = false;
	if (g_is_store_proc && !done_store_h3 && objc_getClass("NSURLSession") != Nil) {
		if (rw_hook_method("NSURLSession", "sessionWithConfiguration:delegate:delegateQueue:", true,
		        (IMP)hook_nsurlsession_cfg_del_q, (IMP *)&orig_nsurlsession_cfg_del_q)) {
			done_store_h3 = true;
			rw_log("redwood_store[%s]: NSURLSession HTTP/3 disabled\n", g_proc);
		}
	}
	static bool done_store_guid = false;
	if (g_is_store_proc && !done_store_guid && objc_getClass("AMSDevice") != Nil) {
		int gcnt = 0;
		gcnt += rw_hook_method("AMSDevice", "deviceGUID", true,
		    (IMP)hook_ams_dev_guid, (IMP *)&orig_ams_dev_guid) ? 1 : 0;
		gcnt += rw_hook_method("AMSDevice", "uniqueDeviceId", true,
		    (IMP)hook_ams_dev_udid, (IMP *)&orig_ams_dev_udid) ? 1 : 0;
		if (gcnt > 0) {
			done_store_guid = true;
		}
	}
	if (!done_rp &&
	    (objc_getClass("AMSDefaults") != Nil || objc_getClass("AMSURLProtocolHandler") != Nil ||
	     objc_getClass("AMSURLRequestProperties") != Nil)) {
		int cnt = 0;
		cnt += rw_hook_method("AMSDefaults", "reversePushEnabled", true,
		    (IMP)hook_ams_reverse_push_enabled, (IMP *)&orig_ams_reverse_push_enabled) ? 1 : 0;
		cnt += rw_hook_method("AMSURLProtocolHandler", "shouldEnableReversePushForTask:", false,
		    (IMP)hook_ams_should_enable_rp, (IMP *)&orig_ams_should_enable_rp) ? 1 : 0;
		cnt += rw_hook_method("AMSURLRequestProperties", "reversePushType", false,
		    (IMP)hook_ams_req_props_rp_type, (IMP *)&orig_ams_req_props_rp_type) ? 1 : 0;
		if (cnt > 0) {
			done_rp = true;
			rw_record_boot_hooks(RW_GRP_RP, cnt);
			if (g_store_verbose) {
				rw_log("redwood_store[%s]: AMS Reverse Push disabled (%d)\n", g_proc, cnt);
			}
		}
	}
	if (!done_req) {
		if (rw_hook_method("NSMutableURLRequest", "initWithURL:cachePolicy:timeoutInterval:", false,
		        (IMP)hook_mreq_initURL, (IMP *)&orig_mreq_initURL)) {
			rw_hook_method("NSMutableURLRequest", "setURL:", false,
			    (IMP)hook_mreq_setURL, (IMP *)&orig_mreq_setURL);
			done_req = true;
		}
	}
	if (!g_is_accountsd && !done_ams && objc_getClass("AMSBagNetworkDataSource") != Nil) {
		int cnt = 0;
		cnt += rw_hook_method("ACAccount", "ams_storefront", false, (IMP)hook_ams_storefront, (IMP *)&orig_ams_storefront) ? 1 : 0;
		cnt += rw_hook_method("ACAccount", "ams_storefrontForMediaType:", false, (IMP)hook_ams_storefront_media, (IMP *)&orig_ams_storefront_media) ? 1 : 0;
		cnt += rw_hook_method("ACAccount", "ams_setStorefront:forMediaType:", false, (IMP)hook_ams_set_storefront_media, (IMP *)&orig_ams_set_storefront_media) ? 1 : 0;
		cnt += rw_hook_method("AMSBagNetworkDataSource", "cachedStorefront", false, (IMP)hook_cached_storefront, (IMP *)&orig_cached_storefront) ? 1 : 0;
		cnt += rw_hook_method("AMSBagFixedAccountProvider", "bagStorefrontForAccountMediaType:", false, (IMP)hook_bag_storefront_fixed, (IMP *)&orig_bag_storefront_fixed) ? 1 : 0;
		cnt += rw_hook_method("AMSBagActiveAccountProvider", "bagStorefrontForAccountMediaType:", false, (IMP)hook_bag_storefront_active, (IMP *)&orig_bag_storefront_active) ? 1 : 0;
		cnt += rw_hook_method("AMSUserAgent", "_sharedComponentFairPlayDeviceType", false, (IMP)hook_fp_devtype, (IMP *)&orig_fp_devtype) ? 1 : 0;
		cnt += rw_hook_method("ACAccountStore", "_ams_localiTunesAccountForAccountMediaType:updateStorefront:", false, (IMP)hook_acct_for_media, (IMP *)&orig_acct_for_media) ? 1 : 0;
		cnt += rw_hook_method("ACAccountStore", "_updateStorefrontInLocalAccount:", false, (IMP)hook_update_sf, (IMP *)&orig_update_sf) ? 1 : 0;
		cnt += rw_hook_method("NSMutableURLRequest", "ams_addCookiesForAccount:clientInfo:bag:cleanupGlobalCookies:", false, (IMP)hook_add_cookies4, (IMP *)&orig_add_cookies4) ? 1 : 0;
		cnt += rw_hook_method("AMSDefaults", "enableRemoteSecuritySigning", true, (IMP)hook_no_remote_signing, NULL) ? 1 : 0;
		cnt += rw_hook_method("AMSURLRequestEncoder", "enableRemoteSecuritySigning", false, (IMP)hook_no_remote_signing, NULL) ? 1 : 0;
		if (g_is_appstored) {
			cnt += rw_hook_method("AMSURLRequestEncoder", "requestByEncodingRequest:parameters:", false,
			    (IMP)hook_ams_url_encode_req, (IMP *)&orig_ams_url_encode_req) ? 1 : 0;
		}
		cnt += rw_hook_method("AMSURLSession", "createDataTaskWithRequest:signpostID:activity:dataTaskCreationCompletionHandler:requestCompletionHandler:", false,
		    (IMP)hook_sess_create, (IMP *)&orig_sess_create) ? 1 : 0;
		cnt += rw_hook_method("AMSURLSession", "createDataTaskWithRequest:activity:dataTaskCreationCompletionHandler:requestCompletionHandler:", false,
		    (IMP)hook_sess_create4, (IMP *)&orig_sess_create4) ? 1 : 0;
		Class amsSessCls = objc_getClass("AMSURLSession");
		if (amsSessCls != Nil) {
			Method mSp = class_getInstanceMethod(amsSessCls, sel_registerName("dataTaskWithRequest:signpostID:completionHandler:"));
			if (mSp != NULL && method_getNumberOfArguments(mSp) == 5u) {
				cnt += rw_hook_method("AMSURLSession", "dataTaskWithRequest:signpostID:completionHandler:", false,
				    (IMP)hook_sess_data_task_sp, (IMP *)&orig_sess_data_task_sp) ? 1 : 0;
			}
			Method mCb = class_getInstanceMethod(amsSessCls, sel_registerName("dataTaskWithRequest:completionHandler:"));
			if (mCb != NULL && method_getNumberOfArguments(mCb) == 4u) {
				cnt += rw_hook_method("AMSURLSession", "dataTaskWithRequest:completionHandler:", false,
				    (IMP)hook_sess_data_task_cb, (IMP *)&orig_sess_data_task_cb) ? 1 : 0;
			}
			Method mDt = class_getInstanceMethod(amsSessCls, sel_registerName("dataTaskWithRequest:"));
			if (mDt != NULL && method_getNumberOfArguments(mDt) == 3u) {
				cnt += rw_hook_method("AMSURLSession", "dataTaskWithRequest:", false,
				    (IMP)hook_sess_data_task, (IMP *)&orig_sess_data_task) ? 1 : 0;
			}
		}
		cnt += rw_hook_method("AMSMediaTokenService", "fetchMediaToken", false, (IMP)hook_fetch_media_token, (IMP *)&orig_fetch_media_token) ? 1 : 0;
		cnt += rw_hook_method("AMSURLResult", "data", false, (IMP)hook_result_data, (IMP *)&orig_result_data) ? 1 : 0;
		if (g_is_appstored) {
			cnt += rw_hook_method("AMSURLResult", "object", false, (IMP)hook_result_object, (IMP *)&orig_result_object) ? 1 : 0;
		}
		cnt += rw_hook_method("AMSPurchaseRequestEncoder", "encodeRequest", false, (IMP)hook_ams_encode_purchase, (IMP *)&orig_ams_encode_purchase) ? 1 : 0;
		if (cnt > 0) {
			done_ams = true;
			rw_record_boot_hooks(RW_GRP_AMS, cnt);
			if (g_store_verbose) {
				rw_log("redwood_store[%s]: store AMS hooks installed (%d, sf=%s)\n", g_proc, cnt, g_storefront.UTF8String);
			}
		}
	}
	static bool done_ams_pp = false;
	if (g_is_appstored && !done_ams_pp && objc_getClass("AMSPurchaseProtocolHandler") != Nil) {
		Class ppCls = objc_getClass("AMSPurchaseProtocolHandler");
		SEL ppSel = sel_registerName("handleCompletionWithTask:metrics:decodedObject:completionHandler:");
		Method ppM = class_getInstanceMethod(ppCls, ppSel);
		if (ppM != NULL && method_getNumberOfArguments(ppM) == 6u) {
			if (rw_hook_method("AMSPurchaseProtocolHandler",
			        "handleCompletionWithTask:metrics:decodedObject:completionHandler:",
			        false, (IMP)hook_purchase_proto_handle, (IMP *)&orig_purchase_proto_handle)) {
				done_ams_pp = true;
				rw_log("redwood_store[appstored]: AMSPurchaseProtocolHandler hooked (6-arg ABI)\n");
			}
		} else {
			done_ams_pp = true;
			rw_log("redwood_store[appstored]: AMSPurchaseProtocolHandler skipped (nargs=%u)\n",
			    ppM != NULL ? method_getNumberOfArguments(ppM) : 0u);
		}
	}
	if (!g_is_accountsd && !done_asd && objc_getClass("ASDPurchaseManager") != Nil) {
		if (rw_hook_method("ASDPurchaseManager", "startPurchase:withResultHandler:", false,
		        (IMP)hook_asd_start_purchase, (IMP *)&orig_asd_start_purchase)) {
			done_asd = true;
			rw_record_boot_hooks(RW_GRP_ASD, 1);
			if (g_store_verbose) {
				rw_log("redwood_store[%s]: ASDPurchaseManager purchase trace armed\n", g_proc);
			}
		}
	}
	if (!done_shim && objc_getClass("ISAMSBagShim") != Nil) {
		done_shim = true;
		rw_hook_method("ISAMSBagShim", "arrayForKey:", false, (IMP)hook_shim_arrayForKey, (IMP *)&orig_shim_arrayForKey);
		rw_hook_method("ISAMSBagShim", "_bagValueForKey:valueType:", false, (IMP)hook_shim_bagVal, (IMP *)&orig_shim_bagVal);
	}
}

/* ============================================================================
 * PART 3: akd protection-class compatibility (akpu/SecAccessControl -> cku)
 * ============================================================================ */

static OSStatus (*orig_SecItemAdd)(CFDictionaryRef, CFTypeRef *);
static OSStatus (*orig_SecItemUpdate)(CFDictionaryRef, CFDictionaryRef);
static pthread_mutex_t g_kc_hook_mu = PTHREAD_MUTEX_INITIALIZER;
static _Thread_local int t_in_sec_item = 0;

static CFDictionaryRef
rw_adjust_kc_dict(CFDictionaryRef dict)
{
	if (dict == NULL || CFGetTypeID(dict) != CFDictionaryGetTypeID()) {
		return NULL;
	}
	CFTypeRef ac = CFDictionaryGetValue(dict, kSecAttrAccessControl);
	CFTypeRef acc = CFDictionaryGetValue(dict, kSecAttrAccessible);
	if (ac != NULL) {
		CFMutableDictionaryRef copy = CFDictionaryCreateMutableCopy(NULL, 0, dict);
		if (copy != NULL) {
			CFDictionaryRemoveValue(copy, kSecAttrAccessControl);
			CFDictionarySetValue(copy, kSecAttrAccessible, kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly);
		}
		return copy;
	}
	if (acc != NULL && CFGetTypeID(acc) == CFStringGetTypeID() &&
	    CFEqual(acc, kSecAttrAccessibleWhenPasscodeSetThisDeviceOnly)) {
		CFMutableDictionaryRef copy = CFDictionaryCreateMutableCopy(NULL, 0, dict);
		if (copy != NULL) {
			CFDictionarySetValue(copy, kSecAttrAccessible, kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly);
		}
		return copy;
	}
	return NULL;
}

static OSStatus
hook_SecItemAdd(CFDictionaryRef attrs, CFTypeRef *result)
{
	OSStatus (*fn)(CFDictionaryRef, CFTypeRef *) = __atomic_load_n(&orig_SecItemAdd, __ATOMIC_ACQUIRE);
	if (fn == NULL) {
		return errSecUnimplemented;
	}
	if (t_in_sec_item > 0) {
		return fn(attrs, result);
	}
	t_in_sec_item++;
	CFDictionaryRef adj = rw_adjust_kc_dict(attrs);
	OSStatus st;
	if (adj != NULL) {
		st = fn(adj, result);
		CFRelease(adj);
	} else {
		st = fn(attrs, result);
	}
	t_in_sec_item--;
	return st;
}

static OSStatus
hook_SecItemUpdate(CFDictionaryRef query, CFDictionaryRef attrs)
{
	OSStatus (*fn)(CFDictionaryRef, CFDictionaryRef) = __atomic_load_n(&orig_SecItemUpdate, __ATOMIC_ACQUIRE);
	if (fn == NULL) {
		return errSecUnimplemented;
	}
	if (t_in_sec_item > 0) {
		return fn(query, attrs);
	}
	t_in_sec_item++;
	CFDictionaryRef adj = rw_adjust_kc_dict(attrs);
	OSStatus st;
	if (adj != NULL) {
		st = fn(query, adj);
		CFRelease(adj);
	} else {
		st = fn(query, attrs);
	}
	t_in_sec_item--;
	return st;
}

static void
install_akd_kc_hooks(void)
{
	static bool kc_done = false;
	if (!g_needs_kc_compat) {
		return;
	}
	pthread_mutex_lock(&g_kc_hook_mu);
	if (kc_done) {
		pthread_mutex_unlock(&g_kc_hook_mu);
		return;
	}
	kc_done = true;
	rw_mshook_fn_t mshook = rw_resolve_mshook();
	if (mshook == NULL) {
		pthread_mutex_unlock(&g_kc_hook_mu);
		rw_log("redwood_store[%s]: libsubstrate not present, skipping inline SecItem hook\n", g_proc);
		return;
	}
	mshook((void *)SecItemAdd, (void *)hook_SecItemAdd, (void **)&orig_SecItemAdd);
	mshook((void *)SecItemUpdate, (void *)hook_SecItemUpdate, (void **)&orig_SecItemUpdate);
	__atomic_thread_fence(__ATOMIC_RELEASE);
	pthread_mutex_unlock(&g_kc_hook_mu);
	rw_record_boot_hooks(RW_GRP_KC, 2);
	if (g_store_verbose) {
		rw_log("redwood_store[%s]: installed SecItemAdd/SecItemUpdate protection-class mapping\n", g_proc);
	}
}

static pthread_mutex_t g_store_compat_mu = PTHREAD_MUTEX_INITIALIZER;
static int64_t g_store_compat_last_check_ns = -1;
static bool g_store_compat_cached_on = false;
static bool g_store_compat_mg_done = false;

static bool
rw_store_compat_enabled(void)
{
	struct timespec ts;
	int64_t now_ns = 0;
	if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
		now_ns = (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
	}
	pthread_mutex_lock(&g_store_compat_mu);
	if (g_store_compat_last_check_ns >= 0 && now_ns > 0 &&
	    (now_ns - g_store_compat_last_check_ns) < 3000000000LL) {
		bool cached = g_store_compat_cached_on;
		pthread_mutex_unlock(&g_store_compat_mu);
		return cached;
	}
	bool enabled = false;
	int fd = rw_open_retry(RW_STORE_COMPAT_FLAG_PATH, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0);
	if (fd >= 0) {
		struct stat st;
		if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) {
			char buf[32];
			ssize_t n;
			do {
				n = read(fd, buf, sizeof(buf) - 1u);
			} while (n < 0 && errno == EINTR);
			if (n > 0) {
				buf[n] = '\0';
				enabled = rw_store_compat_parse_flag(buf, (size_t)n);
			}
		}
		close(fd);
	}
	g_store_compat_cached_on = enabled;
	g_store_compat_last_check_ns = now_ns;
	pthread_mutex_unlock(&g_store_compat_mu);
	return enabled;
}

static bool
rw_cfstring_to_cstr(CFStringRef key, char *buf, size_t cap)
{
	if (key == NULL || buf == NULL || cap == 0u) {
		return false;
	}
	if (CFGetTypeID(key) != CFStringGetTypeID()) {
		return false;
	}
	return CFStringGetCString(key, buf, (CFIndex)cap, kCFStringEncodingUTF8) ? true : false;
}

static CFTypeRef (*orig_MGCopyAnswer)(CFStringRef, CFDictionaryRef);
static CFTypeRef
hook_MGCopyAnswer(CFStringRef key, CFDictionaryRef options)
{
	if (rw_store_compat_enabled()) {
		char kbuf[128];
		if (rw_cfstring_to_cstr(key, kbuf, sizeof(kbuf))) {
			int64_t i64v = 0;
			if (rw_store_compat_i64_override(kbuf, &i64v)) {
				return CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt64Type, &i64v);
			}
			bool bval = false;
			if (rw_store_compat_bool_override(kbuf, &bval)) {
				CFBooleanRef ref = bval ? kCFBooleanTrue : kCFBooleanFalse;
				CFRetain(ref);
				return ref;
			}
		}
	}
	return orig_MGCopyAnswer != NULL ? orig_MGCopyAnswer(key, options) : NULL;
}

static CFTypeRef (*orig_MGCopyAnswerWithError)(CFStringRef, CFDictionaryRef, int *);
static CFTypeRef
hook_MGCopyAnswerWithError(CFStringRef key, CFDictionaryRef options, int *outError)
{
	if (rw_store_compat_enabled()) {
		char kbuf[128];
		if (rw_cfstring_to_cstr(key, kbuf, sizeof(kbuf))) {
			int64_t i64v = 0;
			if (rw_store_compat_i64_override(kbuf, &i64v)) {
				if (outError != NULL) {
					*outError = 0;
				}
				return CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt64Type, &i64v);
			}
			bool bval = false;
			if (rw_store_compat_bool_override(kbuf, &bval)) {
				if (outError != NULL) {
					*outError = 0;
				}
				CFBooleanRef ref = bval ? kCFBooleanTrue : kCFBooleanFalse;
				CFRetain(ref);
				return ref;
			}
		}
	}
	return orig_MGCopyAnswerWithError != NULL ? orig_MGCopyAnswerWithError(key, options, outError) : NULL;
}

static Boolean (*orig_MGGetBoolAnswer)(CFStringRef);
static Boolean
hook_MGGetBoolAnswer(CFStringRef key)
{
	if (rw_store_compat_enabled()) {
		char kbuf[128];
		bool bval = false;
		if (rw_cfstring_to_cstr(key, kbuf, sizeof(kbuf)) &&
		    rw_store_compat_bool_override(kbuf, &bval)) {
			return bval ? true : false;
		}
	}
	return orig_MGGetBoolAnswer != NULL ? orig_MGGetBoolAnswer(key) : false;
}

static SInt32 (*orig_MGGetSInt32Answer)(CFStringRef, SInt32);
static SInt32
hook_MGGetSInt32Answer(CFStringRef key, SInt32 defaultVal)
{
	if (rw_store_compat_enabled()) {
		char kbuf[128];
		int64_t i64v = 0;
		if (rw_cfstring_to_cstr(key, kbuf, sizeof(kbuf)) &&
		    rw_store_compat_i64_override(kbuf, &i64v)) {
			return (SInt32)i64v;
		}
	}
	return orig_MGGetSInt32Answer != NULL ? orig_MGGetSInt32Answer(key, defaultVal) : defaultVal;
}

static SInt64 (*orig_MGGetSInt64Answer)(CFStringRef, SInt64);
static SInt64
hook_MGGetSInt64Answer(CFStringRef key, SInt64 defaultVal)
{
	if (rw_store_compat_enabled()) {
		char kbuf[128];
		int64_t i64v = 0;
		if (rw_cfstring_to_cstr(key, kbuf, sizeof(kbuf)) &&
		    rw_store_compat_i64_override(kbuf, &i64v)) {
			return (SInt64)i64v;
		}
	}
	return orig_MGGetSInt64Answer != NULL ? orig_MGGetSInt64Answer(key, defaultVal) : defaultVal;
}

static void *
rw_mg_safe_hook_ptr(void *fn)
{
	if (fn == NULL) {
		return NULL;
	}
	uint64_t raw_pc = (uint64_t)(uintptr_t)ptrauth_strip(fn, ptrauth_key_function_pointer);
	const uint32_t *insns = (const uint32_t *)(uintptr_t)raw_pc;
	uint64_t target_pc = 0ULL;
	bool followed = false;
	if (!rw_mg_pick_hook_pc(raw_pc, insns, 4u, &target_pc, &followed)) {
		return NULL;
	}
	if (followed) {
		const uint32_t *tinsns = (const uint32_t *)(uintptr_t)target_pc;
		if (!rw_arm64_safe_for_mshook(tinsns, 4u)) {
			return NULL;
		}
		return ptrauth_sign_unauthenticated((void *)(uintptr_t)target_pc,
		    ptrauth_key_function_pointer, 0);
	}
	return fn;
}

static uint32_t g_mi_caps_mismatch_log_cnt = 0u;
static CFDictionaryRef (*orig_MICheckCapabilitiesMatch)(CFTypeRef, CFDictionaryRef);
static CFDictionaryRef
hook_MICheckCapabilitiesMatch(CFTypeRef caps, CFDictionaryRef options)
{
	if (rw_store_compat_enabled()) {
		CFStringRef k = CFSTR("CapabilitiesMatch");
		CFBooleanRef v = kCFBooleanTrue;
		return CFDictionaryCreate(kCFAllocatorDefault,
		    (const void **)&k, (const void **)&v, 1,
		    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	}
	CFDictionaryRef res = orig_MICheckCapabilitiesMatch != NULL ? orig_MICheckCapabilitiesMatch(caps, options) : NULL;
	if (res != NULL) {
		CFTypeRef matchVal = CFDictionaryGetValue(res, CFSTR("CapabilitiesMatch"));
		if (matchVal == kCFBooleanFalse) {
			uint32_t seq = __atomic_fetch_add(&g_mi_caps_mismatch_log_cnt, 1u, __ATOMIC_RELAXED);
			if (seq < 12u) {
				CFTypeRef capKey = CFDictionaryGetValue(res, CFSTR("MismatchedCapability"));
				char capBuf[48] = "unknown";
				if (capKey != NULL && CFGetTypeID(capKey) == CFStringGetTypeID()) {
					CFStringGetCString((CFStringRef)capKey, capBuf, sizeof(capBuf), kCFStringEncodingUTF8);
				}
				rw_log("redwood_store[%s]: MICheckCapabilitiesMatch MISMATCH cap=%.48s\n", g_proc, capBuf);
			}
		}
	}
	return res;
}

static id (*orig_mi_check_caps)(id, SEL, id, id, NSError *__autoreleasing *);
static id
hook_mi_check_caps(id self, SEL _cmd, id caps, id options, NSError *__autoreleasing *error)
{
	if (rw_store_compat_enabled()) {
		if (error != NULL) {
			*error = nil;
		}
		return @{ @"CapabilitiesMatch": @YES };
	}
	id res = orig_mi_check_caps != NULL ? orig_mi_check_caps(self, _cmd, caps, options, error) : nil;
	if ([res isKindOfClass:[NSDictionary class]]) {
		id mv = ((NSDictionary *)res)[@"CapabilitiesMatch"];
		if ([mv respondsToSelector:@selector(boolValue)] && ![mv boolValue]) {
			uint32_t seq = __atomic_fetch_add(&g_mi_caps_mismatch_log_cnt, 1u, __ATOMIC_RELAXED);
			if (seq < 12u) {
				id mc = ((NSDictionary *)res)[@"MismatchedCapability"];
				char capBuf[48] = "unknown";
				if ([mc isKindOfClass:[NSString class]]) {
					rw_auth_sanitize_diag_str([(NSString *)mc UTF8String], capBuf, sizeof(capBuf), false);
				}
				rw_log("redwood_store[%s]: MIClient checkCapabilities MISMATCH cap=%.48s\n", g_proc, capBuf);
			}
		}
	}
	return res;
}

static void
install_store_compat_mg_hooks(void)
{
	if (!g_is_appstore && !g_is_appstored && !g_is_installd) {
		return;
	}
	pthread_mutex_lock(&g_store_compat_mu);
	if (g_store_compat_mg_done) {
		pthread_mutex_unlock(&g_store_compat_mu);
		return;
	}
	g_store_compat_mg_done = true;
	pthread_mutex_unlock(&g_store_compat_mu);

	int hooked = 0;
	int mi_hooked = 0;
	rw_mshook_fn_t mshook = rw_resolve_mshook();
	if (mshook != NULL) {
		void *mg = dlopen("/usr/lib/libMobileGestalt.dylib", RTLD_LAZY | RTLD_LOCAL);
		if (mg != NULL) {
			void *fn_copy = rw_mg_safe_hook_ptr(dlsym(mg, "MGCopyAnswer"));
			if (fn_copy != NULL) {
				mshook(fn_copy, (void *)hook_MGCopyAnswer, (void **)&orig_MGCopyAnswer);
				hooked++;
			}
			void *fn_copy_err = rw_mg_safe_hook_ptr(dlsym(mg, "MGCopyAnswerWithError"));
			if (fn_copy_err != NULL) {
				mshook(fn_copy_err, (void *)hook_MGCopyAnswerWithError, (void **)&orig_MGCopyAnswerWithError);
				hooked++;
			}
			void *fn_bool = rw_mg_safe_hook_ptr(dlsym(mg, "MGGetBoolAnswer"));
			if (fn_bool != NULL) {
				mshook(fn_bool, (void *)hook_MGGetBoolAnswer, (void **)&orig_MGGetBoolAnswer);
				hooked++;
			}
			void *fn_i32 = rw_mg_safe_hook_ptr(dlsym(mg, "MGGetSInt32Answer"));
			if (fn_i32 != NULL) {
				mshook(fn_i32, (void *)hook_MGGetSInt32Answer, (void **)&orig_MGGetSInt32Answer);
				hooked++;
			}
			void *fn_i64 = rw_mg_safe_hook_ptr(dlsym(mg, "MGGetSInt64Answer"));
			if (fn_i64 != NULL) {
				mshook(fn_i64, (void *)hook_MGGetSInt64Answer, (void **)&orig_MGGetSInt64Answer);
				hooked++;
			}
		} else {
			rw_log("redwood_store[%s]: dlopen libMobileGestalt failed\n", g_proc);
		}
		void *mi = dlopen("/System/Library/PrivateFrameworks/MobileInstallation.framework/MobileInstallation",
		    RTLD_LAZY | RTLD_LOCAL | RTLD_NOLOAD);
		if (mi != NULL) {
			void *fn_mi = rw_mg_safe_hook_ptr(dlsym(mi, "MobileInstallationCheckCapabilitiesMatch"));
			if (fn_mi != NULL) {
				mshook(fn_mi, (void *)hook_MICheckCapabilitiesMatch, (void **)&orig_MICheckCapabilitiesMatch);
				mi_hooked++;
			}
		}
	} else {
		rw_log("redwood_store[%s]: libsubstrate not present, skipping store_compat MG hooks\n", g_proc);
	}
	if (g_is_installd && objc_getClass("MICapabilitiesManager") != Nil) {
		if (rw_hook_method("MICapabilitiesManager", "checkCapabilities:withOptions:error:",
		    false, (IMP)hook_mi_check_caps, (IMP *)&orig_mi_check_caps)) {
			mi_hooked++;
		}
	}
	bool active = rw_store_compat_enabled();
	rw_log("redwood_store[%s]: store_compat_all mg=%d mi=%d active=%d (chip=0x%llx)\n",
	    g_proc, hooked, mi_hooked, active ? 1 : 0, (unsigned long long)RW_STORE_COMPAT_CHIP_ID);
}

/* ============================================================================
 * PART 3B: mobileactivationd local activation state (strictly scoped to mad)
 * ============================================================================ */

static BOOL (*orig_mad_should_hactivate)(id, SEL);
static BOOL
hook_mad_should_hactivate(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	static int logged = 0;
	if (g_store_verbose && __atomic_exchange_n(&logged, 1, __ATOMIC_ACQ_REL) == 0) {
		rw_log("redwood_store[mobileactivationd]: -[DeviceType should_hactivate] -> YES\n");
	}
	return YES;
}

static void (*orig_mad_get_state)(id, SEL, void (^)(id, id));
static void
hook_mad_get_state(id self, SEL _cmd, void (^completion)(id, id))
{
	if (orig_mad_get_state == NULL) {
		if (completion != nil) {
			completion(@"Activated", nil);
		}
		return;
	}
	if (completion == nil) {
		orig_mad_get_state(self, _cmd, completion);
		return;
	}
	void (^cb)(id, id) = [completion copy];
	void (^wrapped)(id, id) = ^(id state, id err) {
		if ([state isKindOfClass:[NSDictionary class]]) {
			NSDictionary *d = (NSDictionary *)state;
			id cur = d[@"ActivationState"];
			if ([cur isKindOfClass:[NSString class]] && [(NSString *)cur isEqualToString:@"Activated"] && err == nil) {
				cb(state, nil);
				return;
			}
			NSMutableDictionary *md = [d mutableCopy];
			md[@"ActivationState"] = @"Activated";
			cb(md, nil);
			return;
		}
		if ([state isKindOfClass:[NSString class]]) {
			cb(@"Activated", nil);
			return;
		}
		cb(state != nil ? state : @"Activated", state != nil ? err : nil);
	};
	orig_mad_get_state(self, _cmd, wrapped);
}

static void
install_mad_hooks(void)
{
	if (!g_is_mad) {
		return;
	}
	int cnt = 0;
	cnt += rw_hook_method("DeviceType", "should_hactivate", false,
	    (IMP)hook_mad_should_hactivate, (IMP *)&orig_mad_should_hactivate) ? 1 : 0;
	cnt += rw_hook_method("MobileActivationDaemon", "getActivationStateWithCompletionBlock:", false,
	    (IMP)hook_mad_get_state, (IMP *)&orig_mad_get_state) ? 1 : 0;
	rw_record_boot_hooks(RW_GRP_MAD, cnt);
	if (rw_store_should_log_boot_banner(false, false, g_store_verbose)) {
		rw_log("redwood_store[mobileactivationd]: loaded (mad=1 hooks=mad:%d)\n", cnt);
	}
}

/* ============================================================================
 * PART 4: Opt-in Anisette-v3 HTTP Relay (AKNativeAnisetteService /
 *         AKAnisetteProvisioningController / AMSAnisette)
 *
 * Default OFF (when /private/var/hakios_sapd/anisette_url.txt is absent or
 * "off", 100% passthrough to Apple's original implementation).
 * ============================================================================ */

static _Thread_local int t_in_anisette_fetch = 0;

static NSString *
rw_anisette_configured_url(void)
{
	char raw[320] = "";
	char clean[320] = "";
	int fd = rw_open_retry(RW_ANISETTE_URL_PATH, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0);
	if (fd < 0) {
		return nil;
	}
	struct stat st;
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
		close(fd);
		return nil;
	}
	ssize_t n;
	do {
		n = read(fd, raw, sizeof(raw) - 1u);
	} while (n < 0 && errno == EINTR);
	close(fd);
	if (n <= 0) {
		return nil;
	}
	raw[n] = '\0';
	if (!rw_anisette_sanitize_url(raw, clean, sizeof(clean))) {
		return nil;
	}
	return [NSString stringWithUTF8String:clean];
}

static pthread_mutex_t g_ani_last_hdrs_mu = PTHREAD_MUTEX_INITIALIZER;
static NSDictionary *g_ani_last_hdrs = nil;
static int64_t g_ani_last_hdrs_ms = 0LL;
static uint32_t g_ani_fail_log_cnt = 0u;

static NSDictionary *
rw_filter_cached_anisette_hdrs(NSDictionary *full, bool include_gsa_meta)
{
	if (full == nil) {
		return nil;
	}
	if (include_gsa_meta) {
		return full;
	}
	NSMutableDictionary *out = [NSMutableDictionary dictionaryWithCapacity:full.count];
	for (NSString *k in full) {
		if (![k isKindOfClass:[NSString class]] || rw_hdr_is_redwood_internal(k.UTF8String)) {
			continue;
		}
		out[k] = full[k];
	}
	return out;
}

static NSDictionary *
rw_load_fallback_anisette_hdrs(bool include_gsa_meta)
{
	int64_t now_ms = rw_monotonic_ms();
	NSDictionary *snap = nil;
	pthread_mutex_lock(&g_ani_last_hdrs_mu);
	if (g_ani_last_hdrs != nil &&
	    rw_anisette_fallback_cache_usable(g_ani_last_hdrs_ms, now_ms, 25000LL)) {
		snap = g_ani_last_hdrs;
	}
	pthread_mutex_unlock(&g_ani_last_hdrs_mu);
	return rw_filter_cached_anisette_hdrs(snap, include_gsa_meta);
}

static void
rw_invalidate_fallback_anisette_hdrs(void)
{
	pthread_mutex_lock(&g_ani_last_hdrs_mu);
	g_ani_last_hdrs = nil;
	g_ani_last_hdrs_ms = 0LL;
	pthread_mutex_unlock(&g_ani_last_hdrs_mu);
}

static NSError *
rw_anisette_unavailable_error(void)
{
	if (__atomic_fetch_add(&g_ani_fail_log_cnt, 1u, __ATOMIC_RELAXED) < 8u) {
		rw_log("redwood_store[%s]: Anisette relay unavailable (blocking hardware AKADIProxy -45017 fallback)\n",
		    g_proc);
	}
	return [NSError errorWithDomain:NSURLErrorDomain
	                           code:-1004
	                       userInfo:@{ NSLocalizedDescriptionKey: @"Local Anisette relay unavailable" }];
}

static NSDictionary *
rw_fetch_anisette_headers_ex(bool include_gsa_meta)
{
	if (t_in_anisette_fetch > 0) {
		return nil;
	}
	NSString *urlStr = rw_anisette_configured_url();
	if (urlStr == nil) {
		return nil;
	}
	bool is_loopback = rw_anisette_is_loopback_url(urlStr.UTF8String);
	if (rw_cb_is_open(&g_ani_cb_mu, &g_ani_cb)) {
		return is_loopback ? rw_load_fallback_anisette_hdrs(include_gsa_meta) : nil;
	}

	bool is_main = (pthread_main_np() != 0);
	t_in_anisette_fetch++;
	long status = 0;
	NSData *respData = nil;
	for (int attempt = 0; ; attempt++) {
		status = 0;
		respData = rw_anisette_http_request(@"GET", urlStr, nil, nil, 18, 65536u, &status);
		if (!rw_anisette_should_retry_connect_ex(is_loopback, status, attempt, is_main)) {
			break;
		}
		usleep(is_main ? 100000 : 200000);
	}
	t_in_anisette_fetch--;

	if (status == 0 || status == 503) {
		int64_t cb_base = 500LL, cb_max = 2000LL;
		rw_anisette_backoff_bounds(is_loopback, &cb_base, &cb_max);
		rw_cb_fail(&g_ani_cb_mu, &g_ani_cb, cb_base, cb_max);
		return is_loopback ? rw_load_fallback_anisette_hdrs(include_gsa_meta) : nil;
	}
	rw_cb_ok(&g_ani_cb_mu, &g_ani_cb);
	if (status != 200 || respData == nil) {
		return is_loopback ? rw_load_fallback_anisette_hdrs(include_gsa_meta) : nil;
	}
	id parsed = [NSJSONSerialization JSONObjectWithData:respData options:0 error:nil];
	if (![parsed isKindOfClass:[NSDictionary class]]) {
		return nil;
	}
	NSDictionary *dict = (NSDictionary *)parsed;
	id otp = dict[@"X-Apple-I-MD"];
	id mid = dict[@"X-Apple-I-MD-M"];
	if (![otp isKindOfClass:[NSString class]] || [(NSString *)otp length] == 0 ||
	    ![mid isKindOfClass:[NSString class]] || [(NSString *)mid length] == 0) {
		return nil;
	}

	NSMutableDictionary *full = [NSMutableDictionary dictionaryWithCapacity:12];
	static NSString *const kCopyKeys[] = {
		@"X-Apple-I-MD", @"X-Apple-I-MD-M", @"X-Apple-I-MD-RINFO",
		@"X-Apple-I-MD-LU", @"X-Apple-I-SRL-NO",
		@"X-Apple-I-Client-Time", @"X-Apple-I-TimeZone", @"X-Apple-Locale",
	};
	for (size_t i = 0; i < sizeof(kCopyKeys) / sizeof(kCopyKeys[0]); i++) {
		id v = dict[kCopyKeys[i]];
		if ([v isKindOfClass:[NSString class]] && [(NSString *)v length] > 0) {
			full[kCopyKeys[i]] = v;
		} else if ([v isKindOfClass:[NSNumber class]]) {
			full[kCopyKeys[i]] = [(NSNumber *)v stringValue];
		}
	}
	/* Only propagate X-MMe-Client-Info when paired with X-Mme-Device-Id and free of edge-blocked "macOS;" */
	id ci = dict[@"X-MMe-Client-Info"];
	id devId = dict[@"X-Mme-Device-Id"];
	if ([ci isKindOfClass:[NSString class]] && [(NSString *)ci length] > 0 &&
	    [devId isKindOfClass:[NSString class]] && [(NSString *)devId length] > 0 &&
	    ![(NSString *)ci containsString:@"<macOS;"]) {
		full[@"X-MMe-Client-Info"] = ci;
		full[@"X-Mme-Device-Id"] = devId;
	}
	/* Capture internal GSA provisioning identity metadata into snapshot cache */
	id gsaCi = dict[@"X-Redwood-GSA-Client-Info"];
	id gsaDevId = dict[@"X-Redwood-GSA-Device-Id"];
	if ([gsaCi isKindOfClass:[NSString class]] && [gsaDevId isKindOfClass:[NSString class]] &&
	    rw_gsa_prov_headers_valid([(NSString *)gsaCi UTF8String], [(NSString *)gsaDevId UTF8String])) {
		full[@"X-Redwood-GSA-Client-Info"] = gsaCi;
		full[@"X-Redwood-GSA-Device-Id"] = gsaDevId;
	}
	if (full[@"X-Apple-I-MD-RINFO"] == nil) {
		full[@"X-Apple-I-MD-RINFO"] = [NSString stringWithFormat:@"%llu", (unsigned long long)RW_ANISETTE_DEFAULT_RINFO];
	}
	if (is_loopback) {
		NSDictionary *snapCopy = [full copy];
		int64_t now_ms = rw_monotonic_ms();
		pthread_mutex_lock(&g_ani_last_hdrs_mu);
		g_ani_last_hdrs = snapCopy;
		g_ani_last_hdrs_ms = now_ms;
		pthread_mutex_unlock(&g_ani_last_hdrs_mu);
	}
	return rw_filter_cached_anisette_hdrs(full, include_gsa_meta);
}

static NSDictionary *
rw_fetch_anisette_headers(void)
{
	return rw_fetch_anisette_headers_ex(false);
}

static id
rw_build_ak_anisette_data(NSDictionary *hdrs)
{
	if (hdrs == nil) {
		return nil;
	}
	Class cls = objc_getClass("AKAnisetteData");
	if (cls == Nil) {
		return nil;
	}
	id allocObj = ((rw_objc_alloc_fn_t)objc_msgSend)((id)cls, sel_registerName("alloc"));
	id data = allocObj != nil ? ((rw_objc_init_fn_t)objc_msgSend)(allocObj, sel_registerName("init")) : nil;
	if (data == nil) {
		return nil;
	}
	NSString *mid = hdrs[@"X-Apple-I-MD-M"];
	NSString *otp = hdrs[@"X-Apple-I-MD"];
	NSString *rinfoStr = hdrs[@"X-Apple-I-MD-RINFO"];
	uint64_t rinfo = rw_anisette_parse_rinfo(rinfoStr != nil ? rinfoStr.UTF8String : NULL);

	((void (*)(id, SEL, id))objc_msgSend)(data, sel_registerName("setMachineID:"), mid);
	((void (*)(id, SEL, id))objc_msgSend)(data, sel_registerName("setOneTimePassword:"), otp);
	((void (*)(id, SEL, uint64_t))objc_msgSend)(data, sel_registerName("setRoutingInfo:"), rinfo);
	return data;
}

static id
rw_build_ak_attestation_data(NSDictionary *hdrs)
{
	if (hdrs == nil) {
		return nil;
	}
	Class cls = objc_getClass("AKAttestationData");
	if (cls == Nil) {
		return nil;
	}
	NSMutableDictionary *attDict = [NSMutableDictionary dictionaryWithCapacity:4];
	static NSString *const kAttKeys[] = {
		@"X-Apple-I-MD", @"X-Apple-I-MD-M", @"X-Apple-I-MD-RINFO", @"X-Apple-I-MD-LU"
	};
	for (size_t i = 0; i < sizeof(kAttKeys) / sizeof(kAttKeys[0]); i++) {
		id v = hdrs[kAttKeys[i]];
		if ([v isKindOfClass:[NSString class]] && [(NSString *)v length] > 0) {
			attDict[kAttKeys[i]] = v;
		}
	}
	if (attDict[@"X-Apple-I-MD"] == nil || attDict[@"X-Apple-I-MD-M"] == nil) {
		return nil;
	}
	id allocObj = ((rw_objc_alloc_fn_t)objc_msgSend)((id)cls, sel_registerName("alloc"));
	return allocObj != nil
	    ? ((rw_objc_init1_fn_t)objc_msgSend)(allocObj, sel_registerName("initWithDictionary:"), attDict)
	    : nil;
}

static id
rw_build_ak_baa_attestation_data(NSDictionary *hdrs)
{
	id akd = rw_build_ak_anisette_data(hdrs);
	if (akd == nil) {
		return nil;
	}
	Class cls = objc_getClass("AKBAAAttestationData");
	if (cls == Nil) {
		return nil;
	}
	id allocObj = ((rw_objc_alloc_fn_t)objc_msgSend)((id)cls, sel_registerName("alloc"));
	id baa = allocObj != nil ? ((rw_objc_init_fn_t)objc_msgSend)(allocObj, sel_registerName("init")) : nil;
	if (baa == nil) {
		return nil;
	}
	SEL updSel = sel_registerName("updateFromAnisetteData:");
	if ([baa respondsToSelector:updSel]) {
		((void (*)(id, SEL, id))objc_msgSend)(baa, updSel, akd);
	} else {
		NSString *mid = hdrs[@"X-Apple-I-MD-M"];
		NSString *otp = hdrs[@"X-Apple-I-MD"];
		NSString *rinfoStr = hdrs[@"X-Apple-I-MD-RINFO"];
		uint64_t rinfo = rw_anisette_parse_rinfo(rinfoStr != nil ? rinfoStr.UTF8String : NULL);
		((void (*)(id, SEL, id))objc_msgSend)(baa, sel_registerName("setMachineID:"), mid);
		((void (*)(id, SEL, id))objc_msgSend)(baa, sel_registerName("setOneTimePassword:"), otp);
		((void (*)(id, SEL, uint64_t))objc_msgSend)(baa, sel_registerName("setRoutingInfo:"), rinfo);
	}
	SEL exclSel = sel_registerName("setClientOrHostExcludesBAA:");
	if ([baa respondsToSelector:exclSel]) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(baa, exclSel, YES);
	}
	return baa;
}

_Static_assert(RW_POSIX_MODE_IFMT == (uint32_t)S_IFMT &&
    RW_POSIX_MODE_IFREG == (uint32_t)S_IFREG &&
    RW_POSIX_MODE_IWGRP == (uint32_t)S_IWGRP &&
    RW_POSIX_MODE_IWOTH == (uint32_t)S_IWOTH,
    "POSIX stat mode bit constants mismatch");

/*
 * Stage 1 non-SEP iCloud auth BAA exclusion & AKBAAAttestationData population hooks.
 * Strictly scoped to akd / Preferences / appleaccountd / accountsd when Anisette relay is enabled.
 */
static _Thread_local int t_in_baa_hook = 0;
static uint32_t g_baa_log_cnt = 0;

static bool
rw_baa_has_mid_otp(id obj)
{
	if (obj == nil) {
		return false;
	}
	SEL midSel = sel_registerName("machineID");
	SEL otpSel = sel_registerName("oneTimePassword");
	if (![obj respondsToSelector:midSel] || ![obj respondsToSelector:otpSel]) {
		return false;
	}
	id mid = ((id (*)(id, SEL))objc_msgSend)(obj, midSel);
	id otp = ((id (*)(id, SEL))objc_msgSend)(obj, otpSel);
	return [mid isKindOfClass:[NSString class]] && [(NSString *)mid length] > 0 &&
	       [otp isKindOfClass:[NSString class]] && [(NSString *)otp length] > 0;
}

static void
rw_baa_fill_from_hdrs(id baa, NSDictionary *hdrs)
{
	if (baa == nil || hdrs == nil) {
		return;
	}
	id midObj = hdrs[@"X-Apple-I-MD-M"];
	id otpObj = hdrs[@"X-Apple-I-MD"];
	if (![midObj isKindOfClass:[NSString class]] || [(NSString *)midObj length] == 0 ||
	    ![otpObj isKindOfClass:[NSString class]] || [(NSString *)otpObj length] == 0) {
		return;
	}
	NSString *rinfoStr = [hdrs[@"X-Apple-I-MD-RINFO"] isKindOfClass:[NSString class]]
	    ? (NSString *)hdrs[@"X-Apple-I-MD-RINFO"] : nil;
	uint64_t rinfo = rw_anisette_parse_rinfo(rinfoStr != nil ? rinfoStr.UTF8String : NULL);

	SEL setMid = sel_registerName("setMachineID:");
	SEL setOtp = sel_registerName("setOneTimePassword:");
	SEL setRi = sel_registerName("setRoutingInfo:");
	SEL setExcl = sel_registerName("setClientOrHostExcludesBAA:");
	if ([baa respondsToSelector:setMid]) {
		((void (*)(id, SEL, id))objc_msgSend)(baa, setMid, midObj);
	}
	if ([baa respondsToSelector:setOtp]) {
		((void (*)(id, SEL, id))objc_msgSend)(baa, setOtp, otpObj);
	}
	if ([baa respondsToSelector:setRi]) {
		((void (*)(id, SEL, uint64_t))objc_msgSend)(baa, setRi, rinfo);
	}
	if ([baa respondsToSelector:setExcl]) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(baa, setExcl, YES);
	}
}

static BOOL (*orig_ak_device_strong_id)(id, SEL);
static BOOL
hook_ak_device_strong_id(id self, SEL _cmd)
{
	if (rw_baa_should_exclude(rw_proc_wants_baa_hooks(g_proc), rw_anisette_configured_url() != nil)) {
		if (g_store_verbose && __atomic_fetch_add(&g_baa_log_cnt, 1, __ATOMIC_RELAXED) < 4) {
			rw_log("redwood_store[%s]: AKDevice.isStrongDeviceIdentitySupported -> NO\n", g_proc);
		}
		return NO;
	}
	BOOL (*orig_fn)(id, SEL) = __atomic_load_n(&orig_ak_device_strong_id, __ATOMIC_ACQUIRE);
	return orig_fn != NULL ? orig_fn(self, _cmd) : NO;
}

static void (*orig_ak_should_exclude_baa)(id, SEL, id, id, void (^)(BOOL, NSError *));
static void
hook_ak_should_exclude_baa(id self, SEL _cmd, id procName, id hostName, void (^completion)(BOOL, NSError *))
{
	if (rw_baa_should_exclude(rw_proc_wants_baa_hooks(g_proc), rw_anisette_configured_url() != nil)) {
		if (completion != nil) {
			void (^cb)(BOOL, NSError *) = [completion copy];
			dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
				cb(YES, nil);
			});
		}
		if (g_store_verbose && __atomic_fetch_add(&g_baa_log_cnt, 1, __ATOMIC_RELAXED) < 4) {
			rw_log("redwood_store[%s]: AKStrongDeviceIdentitySigner _shouldExcludeBAA -> YES\n", g_proc);
		}
		return;
	}
	void (*orig_fn)(id, SEL, id, id, void (^)(BOOL, NSError *)) =
	    __atomic_load_n(&orig_ak_should_exclude_baa, __ATOMIC_ACQUIRE);
	if (orig_fn != NULL) {
		orig_fn(self, _cmd, procName, hostName, completion);
	}
}

static BOOL (*orig_nat_vm_baa_exempt)(id, SEL);
static BOOL
hook_nat_vm_baa_exempt(id self, SEL _cmd)
{
	if (rw_baa_should_exclude(rw_proc_wants_baa_hooks(g_proc), rw_anisette_configured_url() != nil)) {
		if (g_store_verbose && __atomic_fetch_add(&g_baa_log_cnt, 1, __ATOMIC_RELAXED) < 4) {
			rw_log("redwood_store[%s]: AKNativeAnisetteService._isProcessExemptedFromVMBAA -> YES\n", g_proc);
		}
		return YES;
	}
	BOOL (*orig_fn)(id, SEL) = __atomic_load_n(&orig_nat_vm_baa_exempt, __ATOMIC_ACQUIRE);
	return orig_fn != NULL ? orig_fn(self, _cmd) : NO;
}

static void (*orig_baa_update_from_anisette)(id, SEL, id);
static void
hook_baa_update_from_anisette(id self, SEL _cmd, id anisetteData)
{
	void (*orig_fn)(id, SEL, id) = __atomic_load_n(&orig_baa_update_from_anisette, __ATOMIC_ACQUIRE);
	if (t_in_baa_hook > 0 || !rw_baa_should_exclude(rw_proc_wants_baa_hooks(g_proc),
	        rw_anisette_configured_url() != nil)) {
		if (orig_fn != NULL) {
			orig_fn(self, _cmd, anisetteData);
		}
		return;
	}
	t_in_baa_hook++;
	NSDictionary *hdrs = nil;
	id useData = anisetteData;
	if (!rw_baa_has_mid_otp(useData)) {
		hdrs = rw_fetch_anisette_headers();
		id made = rw_build_ak_anisette_data(hdrs);
		if (made != nil) {
			useData = made;
		}
	}
	if (orig_fn != NULL) {
		orig_fn(self, _cmd, useData);
	}
	if (!rw_baa_has_mid_otp(self)) {
		if (hdrs == nil) {
			hdrs = rw_fetch_anisette_headers();
		}
		rw_baa_fill_from_hdrs(self, hdrs);
	}
	t_in_baa_hook--;
}

static void (*orig_baa_encode_with_coder)(id, SEL, id);
static void
hook_baa_encode_with_coder(id self, SEL _cmd, id coder)
{
	void (*orig_fn)(id, SEL, id) = __atomic_load_n(&orig_baa_encode_with_coder, __ATOMIC_ACQUIRE);
	if (t_in_baa_hook == 0 && rw_baa_should_exclude(rw_proc_wants_baa_hooks(g_proc),
	        rw_anisette_configured_url() != nil)) {
		t_in_baa_hook++;
		if (!rw_baa_has_mid_otp(self)) {
			NSDictionary *hdrs = rw_fetch_anisette_headers();
			if (hdrs != nil) {
				rw_baa_fill_from_hdrs(self, hdrs);
				if (__atomic_fetch_add(&g_baa_log_cnt, 1, __ATOMIC_RELAXED) < 4) {
					rw_log("redwood_store[%s]: AKBAAAttestationData encodeWithCoder filled from Anisette snapshot\n",
					    g_proc);
				}
			}
		}
		t_in_baa_hook--;
	}
	if (orig_fn != NULL) {
		orig_fn(self, _cmd, coder);
	}
}

static NSDictionary *(*orig_baa_all_headers)(id, SEL);
static NSDictionary *
hook_baa_all_headers(id self, SEL _cmd)
{
	NSDictionary *(*orig_fn)(id, SEL) = __atomic_load_n(&orig_baa_all_headers, __ATOMIC_ACQUIRE);
	bool active = (t_in_baa_hook == 0) &&
	    rw_baa_should_exclude(rw_proc_wants_baa_hooks(g_proc), rw_anisette_configured_url() != nil);
	if (!active) {
		return orig_fn != NULL ? orig_fn(self, _cmd) : nil;
	}
	t_in_baa_hook++;
	NSDictionary *hdrs = nil;
	if (!rw_baa_has_mid_otp(self)) {
		hdrs = rw_fetch_anisette_headers();
		rw_baa_fill_from_hdrs(self, hdrs);
	}
	NSDictionary *origDict = orig_fn != NULL ? orig_fn(self, _cmd) : nil;
	bool origIsDict = [origDict isKindOfClass:[NSDictionary class]];
	bool origHasMd = origIsDict &&
	    [origDict[@"X-Apple-I-MD"] isKindOfClass:[NSString class]] &&
	    [(NSString *)origDict[@"X-Apple-I-MD"] length] > 0;
	bool origHasMdm = origIsDict &&
	    [origDict[@"X-Apple-I-MD-M"] isKindOfClass:[NSString class]] &&
	    [(NSString *)origDict[@"X-Apple-I-MD-M"] length] > 0;
	bool origHasRinfo = origIsDict &&
	    (([origDict[@"X-Apple-I-MD-RINFO"] isKindOfClass:[NSString class]] &&
	      [(NSString *)origDict[@"X-Apple-I-MD-RINFO"] length] > 0) ||
	     [origDict[@"X-Apple-I-MD-RINFO"] isKindOfClass:[NSNumber class]]);

	if ((!origIsDict || !origHasMd || !origHasMdm || !origHasRinfo) && hdrs == nil) {
		hdrs = rw_fetch_anisette_headers();
	}
	rw_baa_hdrs_action_t act = rw_baa_all_headers_decide(
	    true, origIsDict, origHasMd, origHasMdm, origHasRinfo, hdrs != nil);
	NSDictionary *result = origDict;
	if (act == RW_BAA_HDRS_USE_SNAPSHOT) {
		if (__atomic_fetch_add(&g_baa_log_cnt, 1, __ATOMIC_RELAXED) < 4) {
			rw_log("redwood_store[%s]: AKBAAAttestationData allHeaders orig=nil -> snapshot fallback\n", g_proc);
		}
		NSMutableDictionary *pub = [NSMutableDictionary dictionaryWithCapacity:hdrs.count];
		for (NSString *k in hdrs) {
			if (![k isKindOfClass:[NSString class]] || rw_hdr_is_redwood_internal(k.UTF8String)) {
				continue;
			}
			id v = hdrs[k];
			if ([v isKindOfClass:[NSString class]] && [(NSString *)v length] > 0) {
				pub[k] = v;
			}
		}
		result = [pub copy];
	} else if (act == RW_BAA_HDRS_MERGE_SNAPSHOT) {
		NSMutableDictionary *merged = [NSMutableDictionary dictionaryWithDictionary:origDict];
		for (NSString *k in hdrs) {
			if (![k isKindOfClass:[NSString class]] || rw_hdr_is_redwood_internal(k.UTF8String)) {
				continue;
			}
			id v = hdrs[k];
			if ([v isKindOfClass:[NSString class]] && [(NSString *)v length] > 0) {
				merged[k] = v;
			}
		}
		if (__atomic_fetch_add(&g_baa_log_cnt, 1, __ATOMIC_RELAXED) < 4) {
			rw_log("redwood_store[%s]: AKBAAAttestationData allHeaders merged missing Anisette keys\n", g_proc);
		}
		result = [merged copy];
	}
	t_in_baa_hook--;
	return result;
}

static NSData *rw_anisette_loopback_req(NSString *method, NSString *pathSuffix,
    NSString *contentType, NSData *reqBody, long *statusOut);

static int64_t g_gsa_id_cache_ts_ms = 0LL;
static int64_t g_ani_reprov_last_ms = 0LL;
static uint32_t g_ani_reprov_log_cnt = 0;

static bool
rw_trigger_anisette_reprovision(const char *reason)
{
	int64_t now_ms = rw_monotonic_ms();
	int64_t last_ms = __atomic_load_n(&g_ani_reprov_last_ms, __ATOMIC_ACQUIRE);
	if (!rw_anisette_reprov_cooldown_allow(now_ms, last_ms, 15000LL)) {
		return rw_fetch_anisette_headers() != nil;
	}
	if (!__atomic_compare_exchange_n(&g_ani_reprov_last_ms, &last_ms, now_ms,
	        false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
		return rw_fetch_anisette_headers() != nil;
	}
	long st = 0;
	NSData *resp = rw_anisette_loopback_req(@"GET", @"/reprovision", nil, nil, &st);
	bool ok = (st == 200 && resp != nil && resp.length > 0);
	__atomic_store_n(&g_gsa_id_cache_ts_ms, 0LL, __ATOMIC_RELEASE);
	rw_invalidate_fallback_anisette_hdrs();
	if (__atomic_fetch_add(&g_ani_reprov_log_cnt, 1, __ATOMIC_RELAXED) < 12) {
		rw_log("redwood_store[%s]: Anisette /reprovision (%s) -> status=%ld ok=%d\n",
		    g_proc, reason != NULL ? reason : "sync", st, ok ? 1 : 0);
	}
	return ok || (rw_fetch_anisette_headers() != nil);
}

static pthread_mutex_t g_ani_loop_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_ani_sync_exec_mu = PTHREAD_MUTEX_INITIALIZER;
static rw_anisette_sync_tracker_t g_ani_sync_tr = { 0LL, 0u, 0LL };
static rw_anisette_sync_tracker_t g_ani_prov_tr = { 0LL, 0u };
static rw_anisette_sync_tracker_t g_ani_time_tr = { 0LL, 0u };
static rw_anisette_sync_tracker_t g_ani_baa_tr = { 0LL, 0u };
static uint32_t g_ani_sync_log_cnt = 0u;
static uint32_t g_ani_aux_log_cnt = 0u;

static NSError *
rw_anisette_loop_break_error(const char *kind)
{
	NSString *msg = [NSString stringWithFormat:@"Anisette %s retry loop broken",
	    kind != NULL ? kind : "sync"];
	return [NSError errorWithDomain:@"AKAnisetteError"
	                           code:-8004
	                       userInfo:@{ NSLocalizedDescriptionKey: msg }];
}

static bool
rw_handle_anisette_sync_call(const char *tag, id simData, NSError *__autoreleasing *errOut)
{
	NSUInteger simLen = [simData isKindOfClass:[NSData class]] ? [(NSData *)simData length] : 0u;
	rw_anisette_sync_action_t act;
	uint32_t cnt = 0u;
	bool coalesced = false;

	pthread_mutex_lock(&g_ani_sync_exec_mu);
	pthread_mutex_lock(&g_ani_loop_mu);
	act = rw_anisette_sync_decide_coalesced(&g_ani_sync_tr, rw_monotonic_ms(), 30000LL, 5000LL, &coalesced);
	cnt = g_ani_sync_tr.count;
	pthread_mutex_unlock(&g_ani_loop_mu);

	const char *actName = coalesced ? "coalesced_ok" :
	    (act == RW_SYNC_ACTION_NOOP_OK) ? "noop_ok" :
	    (act == RW_SYNC_ACTION_REPROVISION_OK) ? "reprov_ok" : "break_loop";
	uint32_t lseq = __atomic_fetch_add(&g_ani_sync_log_cnt, 1u, __ATOMIC_RELAXED);
	if (lseq < 24u || (lseq % 10u) == 0u) {
		rw_log("redwood_store[%s]: anisette_sync (%s) sim_len=%lu cnt=%u act=%s\n",
		    g_proc, tag != NULL ? tag : "sync", (unsigned long)simLen, cnt, actName);
	}
	if (coalesced) {
		pthread_mutex_unlock(&g_ani_sync_exec_mu);
		if (errOut != NULL) *errOut = nil;
		return true;
	}
	if (act == RW_SYNC_ACTION_FAIL_BREAK) {
		pthread_mutex_unlock(&g_ani_sync_exec_mu);
		if (errOut != NULL) *errOut = rw_anisette_loop_break_error("sync");
		return false;
	}
	if (act == RW_SYNC_ACTION_NOOP_OK && simLen == 32u) {
		NSData *sd = (NSData *)simData;
		const uint8_t *sb = (const uint8_t *)sd.bytes;
		NSString *baseStr = rw_anisette_configured_url();
		if (sb != NULL && sb[0] == 0u && sb[1] == 0u && sb[2] == 0u && sb[3] == 4u &&
		    baseStr != nil && rw_anisette_is_loopback_url(baseStr.UTF8String)) {
			long syncSt = 0;
			NSData *syncResp = rw_anisette_loopback_req(
			    @"POST", @"/sync", @"application/octet-stream", sd, &syncSt);
			bool syncOk = (syncSt == 200 && syncResp != nil && syncResp.length > 0);
			__atomic_store_n(&g_gsa_id_cache_ts_ms, 0LL, __ATOMIC_RELEASE);
			rw_invalidate_fallback_anisette_hdrs();
			rw_log("redwood_store[%s]: Anisette /sync (%s) -> status=%ld ok=%d (in-place, no MID rotation)\n",
			    g_proc, tag != NULL ? tag : "sync", syncSt, syncOk ? 1 : 0);
			if (syncOk) {
				pthread_mutex_lock(&g_ani_loop_mu);
				rw_anisette_sync_record_inplace_ok(&g_ani_sync_tr, rw_monotonic_ms());
				pthread_mutex_unlock(&g_ani_loop_mu);
				pthread_mutex_unlock(&g_ani_sync_exec_mu);
				if (errOut != NULL) *errOut = nil;
				return true;
			}
		}
	}
	if (act == RW_SYNC_ACTION_REPROVISION_OK) {
		bool ok = rw_trigger_anisette_reprovision("sync_loop_434");
		pthread_mutex_unlock(&g_ani_sync_exec_mu);
		if (ok) {
			if (errOut != NULL) *errOut = nil;
			return true;
		}
		if (errOut != NULL) *errOut = rw_anisette_unavailable_error();
		return false;
	}
	bool haveHdrs = (rw_fetch_anisette_headers() != nil);
	pthread_mutex_unlock(&g_ani_sync_exec_mu);
	if (haveHdrs) {
		if (errOut != NULL) *errOut = nil;
		return true;
	}
	if (errOut != NULL) *errOut = rw_anisette_unavailable_error();
	return false;
}

static bool
rw_handle_anisette_prov_call(const char *tag, NSError *__autoreleasing *errOut)
{
	bool shouldBreak = false;
	uint32_t cnt = 0u;
	pthread_mutex_lock(&g_ani_loop_mu);
	shouldBreak = rw_anisette_repeat_should_break(&g_ani_prov_tr, rw_monotonic_ms(), 30000LL, 3u);
	cnt = g_ani_prov_tr.count;
	pthread_mutex_unlock(&g_ani_loop_mu);

	uint32_t lseq = __atomic_fetch_add(&g_ani_aux_log_cnt, 1u, __ATOMIC_RELAXED);
	if (lseq < 24u || shouldBreak) {
		rw_log("redwood_store[%s]: anisette_prov (%s) cnt=%u break=%d\n",
		    g_proc, tag != NULL ? tag : "prov", cnt, shouldBreak ? 1 : 0);
	}
	if (shouldBreak) {
		if (errOut != NULL) *errOut = rw_anisette_loop_break_error("provision");
		return false;
	}
	if (cnt == 2u) {
		if (rw_trigger_anisette_reprovision("prov_repeat")) {
			if (errOut != NULL) *errOut = nil;
			return true;
		}
	}
	if (rw_fetch_anisette_headers() != nil) {
		if (errOut != NULL) *errOut = nil;
		return true;
	}
	if (errOut != NULL) *errOut = rw_anisette_unavailable_error();
	return false;
}

static bool
rw_handle_anisette_time_adj_call(const char *tag, id serverTime, NSError *__autoreleasing *errOut)
{
	bool shouldBreak = false;
	uint32_t cnt = 0u;
	long long deltaSec = 0LL;
	if ([serverTime isKindOfClass:[NSDate class]]) {
		double srv = [(NSDate *)serverTime timeIntervalSince1970];
		double loc = (double)time(NULL);
		deltaSec = (long long)(srv - loc);
	}
	pthread_mutex_lock(&g_ani_loop_mu);
	shouldBreak = rw_anisette_repeat_should_break(&g_ani_time_tr, rw_monotonic_ms(), 30000LL, 2u);
	cnt = g_ani_time_tr.count;
	pthread_mutex_unlock(&g_ani_loop_mu);

	uint32_t lseq = __atomic_fetch_add(&g_ani_aux_log_cnt, 1u, __ATOMIC_RELAXED);
	if (lseq < 24u || shouldBreak) {
		rw_log("redwood_store[%s]: anisette_time_adj (%s) delta_sec=%lld cnt=%u break=%d\n",
		    g_proc, tag != NULL ? tag : "time", deltaSec, cnt, shouldBreak ? 1 : 0);
	}
	if (shouldBreak) {
		if (errOut != NULL) *errOut = rw_anisette_loop_break_error("time_adj");
		return false;
	}
	if (errOut != NULL) *errOut = nil;
	return true;
}

static bool
rw_handle_anisette_refresh_baa_call(const char *tag, NSError *__autoreleasing *errOut)
{
	bool shouldBreak = false;
	uint32_t cnt = 0u;
	pthread_mutex_lock(&g_ani_loop_mu);
	shouldBreak = rw_anisette_repeat_should_break(&g_ani_baa_tr, rw_monotonic_ms(), 30000LL, 3u);
	cnt = g_ani_baa_tr.count;
	pthread_mutex_unlock(&g_ani_loop_mu);

	uint32_t lseq = __atomic_fetch_add(&g_ani_aux_log_cnt, 1u, __ATOMIC_RELAXED);
	if (lseq < 24u || shouldBreak) {
		rw_log("redwood_store[%s]: anisette_refresh_baa (%s) cnt=%u break=%d\n",
		    g_proc, tag != NULL ? tag : "baa", cnt, shouldBreak ? 1 : 0);
	}
	if (shouldBreak) {
		if (errOut != NULL) *errOut = rw_anisette_loop_break_error("refresh_baa");
		return false;
	}
	if (errOut != NULL) *errOut = nil;
	return true;
}

/* AKNativeAnisetteService hooks (inside akd) */
static void (*orig_nat_fetch)(id, SEL, BOOL, void (^)(id, NSError *));
static void
hook_nat_fetch(id self, SEL _cmd, BOOL prov, void (^completion)(id, NSError *))
{
	if (completion != nil && rw_anisette_configured_url() != nil) {
		void (^cb)(id, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			NSDictionary *hdrs = rw_fetch_anisette_headers();
			id akd = rw_build_ak_anisette_data(hdrs);
			if (akd != nil) {
				id riObj = hdrs[@"X-Apple-I-MD-RINFO"];
				const char *ris = ([riObj isKindOfClass:[NSString class]] && [(NSString *)riObj UTF8String] != NULL)
				    ? [(NSString *)riObj UTF8String] : "none";
				rw_log("redwood_store[%s]: AKNativeAnisetteService relay OK (rinfo=%s)\n",
				    g_proc, ris);
				cb(akd, nil);
				return;
			}
			if (rw_anisette_should_fallback_to_orig(true) && orig_nat_fetch != NULL) {
				orig_nat_fetch(self, _cmd, prov, cb);
			} else {
				cb(nil, rw_anisette_unavailable_error());
			}
		});
		return;
	}
	if (orig_nat_fetch != NULL) {
		orig_nat_fetch(self, _cmd, prov, completion);
	}
}

/* AKAnisetteProvisioningService XPC delegate hooks (inside akd) */
static void (*orig_svc_fetch)(id, SEL, id, BOOL, void (^)(id, NSError *));
static void
hook_svc_fetch(id self, SEL _cmd, id ctx, BOOL prov, void (^completion)(id, NSError *))
{
	if (completion != nil && rw_anisette_configured_url() != nil) {
		void (^cb)(id, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			NSDictionary *hdrs = rw_fetch_anisette_headers();
			id akd = rw_build_ak_anisette_data(hdrs);
			if (akd != nil) {
				id riObj = hdrs[@"X-Apple-I-MD-RINFO"];
				const char *ris = ([riObj isKindOfClass:[NSString class]] && [(NSString *)riObj UTF8String] != NULL)
				    ? [(NSString *)riObj UTF8String] : "none";
				rw_log("redwood_store[%s]: AKAnisetteProvisioningService XPC relay OK (rinfo=%s)\n",
				    g_proc, ris);
				cb(akd, nil);
				return;
			}
			if (rw_anisette_should_fallback_to_orig(true) && orig_svc_fetch != NULL) {
				orig_svc_fetch(self, _cmd, ctx, prov, cb);
			} else {
				cb(nil, rw_anisette_unavailable_error());
			}
		});
		return;
	}
	if (orig_svc_fetch != NULL) {
		orig_svc_fetch(self, _cmd, ctx, prov, completion);
	}
}

static void (*orig_svc_prov)(id, SEL, id, void (^)(BOOL, NSError *));
static void
hook_svc_prov(id self, SEL _cmd, id ctx, void (^completion)(BOOL, NSError *))
{
	if (completion != nil && rw_anisette_configured_url() != nil) {
		void (^cb)(BOOL, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			NSError *err = nil;
			if (rw_handle_anisette_prov_call("svc_prov", &err)) {
				cb(YES, nil);
				return;
			}
			if (rw_anisette_should_fallback_to_orig(true) && orig_svc_prov != NULL) {
				orig_svc_prov(self, _cmd, ctx, cb);
			} else {
				cb(NO, err ?: rw_anisette_unavailable_error());
			}
		});
		return;
	}
	if (orig_svc_prov != NULL) {
		orig_svc_prov(self, _cmd, ctx, completion);
	}
}

static void (*orig_svc_sync)(id, SEL, id, id, void (^)(BOOL, NSError *));
static void
hook_svc_sync(id self, SEL _cmd, id ctx, id simData, void (^completion)(BOOL, NSError *))
{
	if (completion != nil && rw_anisette_configured_url() != nil) {
		void (^cb)(BOOL, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			NSError *err = nil;
			if (rw_handle_anisette_sync_call("svc_sync", simData, &err)) {
				cb(YES, nil);
				return;
			}
			if (rw_anisette_should_fallback_to_orig(true) && orig_svc_sync != NULL) {
				orig_svc_sync(self, _cmd, ctx, simData, cb);
			} else {
				cb(NO, err ?: rw_anisette_unavailable_error());
			}
		});
		return;
	}
	if (orig_svc_sync != NULL) {
		orig_svc_sync(self, _cmd, ctx, simData, completion);
	}
}

static void (*orig_nat_prov)(id, SEL, void (^)(BOOL, NSError *));
static void
hook_nat_prov(id self, SEL _cmd, void (^completion)(BOOL, NSError *))
{
	if (completion != nil && rw_anisette_configured_url() != nil) {
		void (^cb)(BOOL, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			NSError *err = nil;
			if (rw_handle_anisette_prov_call("nat_prov", &err)) {
				cb(YES, nil);
				return;
			}
			if (rw_anisette_should_fallback_to_orig(true) && orig_nat_prov != NULL) {
				orig_nat_prov(self, _cmd, cb);
			} else {
				cb(NO, err ?: rw_anisette_unavailable_error());
			}
		});
		return;
	}
	if (orig_nat_prov != NULL) {
		orig_nat_prov(self, _cmd, completion);
	}
}

static void (*orig_nat_sync)(id, SEL, id, void (^)(BOOL, NSError *));
static void
hook_nat_sync(id self, SEL _cmd, id simData, void (^completion)(BOOL, NSError *))
{
	if (completion != nil && rw_anisette_configured_url() != nil) {
		void (^cb)(BOOL, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			NSError *err = nil;
			if (rw_handle_anisette_sync_call("nat_sync", simData, &err)) {
				cb(YES, nil);
				return;
			}
			if (rw_anisette_should_fallback_to_orig(true) && orig_nat_sync != NULL) {
				orig_nat_sync(self, _cmd, simData, cb);
			} else {
				cb(NO, err ?: rw_anisette_unavailable_error());
			}
		});
		return;
	}
	if (orig_nat_sync != NULL) {
		orig_nat_sync(self, _cmd, simData, completion);
	}
}

static void (*orig_nat_erase)(id, SEL, void (^)(BOOL, NSError *));
static void
hook_nat_erase(id self, SEL _cmd, void (^completion)(BOOL, NSError *))
{
	if (completion != nil && rw_anisette_configured_url() != nil) {
		void (^cb)(BOOL, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			if (rw_trigger_anisette_reprovision("nat_erase")) {
				cb(YES, nil);
				return;
			}
			if (rw_anisette_should_fallback_to_orig(true) && orig_nat_erase != NULL) {
				orig_nat_erase(self, _cmd, cb);
			} else {
				cb(NO, rw_anisette_unavailable_error());
			}
		});
		return;
	}
	if (orig_nat_erase != NULL) {
		orig_nat_erase(self, _cmd, completion);
	}
}

static void (*orig_nat_legacy)(id, SEL, id, void (^)(id, NSError *));
static void
hook_nat_legacy(id self, SEL _cmd, id dsid, void (^completion)(id, NSError *))
{
	if (completion != nil && rw_anisette_configured_url() != nil) {
		void (^cb)(id, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			id akd = rw_build_ak_anisette_data(rw_fetch_anisette_headers());
			if (akd != nil) {
				cb(akd, nil);
				return;
			}
			if (rw_anisette_should_fallback_to_orig(true) && orig_nat_legacy != NULL) {
				orig_nat_legacy(self, _cmd, dsid, cb);
			} else {
				cb(nil, rw_anisette_unavailable_error());
			}
		});
		return;
	}
	if (orig_nat_legacy != NULL) {
		orig_nat_legacy(self, _cmd, dsid, completion);
	}
}

static void (*orig_nat_att_req)(id, SEL, id, void (^)(id, NSError *));
static void
hook_nat_att_req(id self, SEL _cmd, id reqData, void (^completion)(id, NSError *))
{
	if (completion != nil && rw_anisette_configured_url() != nil) {
		void (^cb)(id, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			id baa = rw_build_ak_baa_attestation_data(rw_fetch_anisette_headers());
			if (baa != nil) {
				cb(baa, nil);
				return;
			}
			if (rw_anisette_should_fallback_to_orig(true) && orig_nat_att_req != NULL) {
				orig_nat_att_req(self, _cmd, reqData, cb);
			} else {
				cb(nil, rw_anisette_unavailable_error());
			}
		});
		return;
	}
	if (orig_nat_att_req != NULL) {
		orig_nat_att_req(self, _cmd, reqData, completion);
	}
}

/* 23G90 AKNativeAnisetteService internal leaf hooks (strictly block hardware AKADIProxy -45017) */
static id (*orig_nat_tq_last_dsid)(id, SEL, NSError *__autoreleasing *);
static id
hook_nat_tq_last_dsid(id self, SEL _cmd, NSError *__autoreleasing *error)
{
	if (rw_anisette_configured_url() != nil) {
		id akd = rw_build_ak_anisette_data(rw_fetch_anisette_headers());
		if (akd != nil) {
			if (error != NULL) *error = nil;
			return akd;
		}
		if (!rw_anisette_should_fallback_to_orig(true)) {
			if (error != NULL) *error = rw_anisette_unavailable_error();
			return nil;
		}
	}
	return orig_nat_tq_last_dsid != NULL ? orig_nat_tq_last_dsid(self, _cmd, error) : nil;
}

static id (*orig_nat_tq_for_dsid)(id, SEL, unsigned long long, NSError *__autoreleasing *);
static id
hook_nat_tq_for_dsid(id self, SEL _cmd, unsigned long long dsid, NSError *__autoreleasing *error)
{
	if (rw_anisette_configured_url() != nil) {
		id akd = rw_build_ak_anisette_data(rw_fetch_anisette_headers());
		if (akd != nil) {
			if (error != NULL) *error = nil;
			return akd;
		}
		if (!rw_anisette_should_fallback_to_orig(true)) {
			if (error != NULL) *error = rw_anisette_unavailable_error();
			return nil;
		}
	}
	return orig_nat_tq_for_dsid != NULL ? orig_nat_tq_for_dsid(self, _cmd, dsid, error) : nil;
}

static void (*orig_nat_reset_id)(id, SEL, void (^)(NSError *));
static void
hook_nat_reset_id(id self, SEL _cmd, void (^completion)(NSError *))
{
	if (completion != nil && rw_anisette_configured_url() != nil) {
		void (^cb)(NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			if (rw_trigger_anisette_reprovision("nat_reset_id")) {
				cb(nil);
				return;
			}
			if (rw_anisette_should_fallback_to_orig(true) && orig_nat_reset_id != NULL) {
				orig_nat_reset_id(self, _cmd, cb);
			} else {
				cb(rw_anisette_unavailable_error());
			}
		});
		return;
	}
	if (orig_nat_reset_id != NULL) {
		orig_nat_reset_id(self, _cmd, completion);
	}
}

/* iOS 26 AKAnisetteProvisioningDaemonProtocol XPC hooks on AKAnisetteProvisioningService */
static void (*orig_svc_fetch_dev)(id, SEL, BOOL, id, void (^)(id, NSError *));
static void
hook_svc_fetch_dev(id self, SEL _cmd, BOOL prov, id device, void (^completion)(id, NSError *))
{
	if (completion != nil && rw_anisette_configured_url() != nil) {
		void (^cb)(id, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			NSDictionary *hdrs = rw_fetch_anisette_headers();
			id akd = rw_build_ak_anisette_data(hdrs);
			if (akd != nil) {
				cb(akd, nil);
				return;
			}
			if (rw_anisette_should_fallback_to_orig(true) && orig_svc_fetch_dev != NULL) {
				orig_svc_fetch_dev(self, _cmd, prov, device, cb);
			} else {
				cb(nil, rw_anisette_unavailable_error());
			}
		});
		return;
	}
	if (orig_svc_fetch_dev != NULL) {
		orig_svc_fetch_dev(self, _cmd, prov, device, completion);
	}
}

static void (*orig_svc_ifetch_dev)(id, SEL, BOOL, id, void (^)(id, NSError *));
static void
hook_svc_ifetch_dev(id self, SEL _cmd, BOOL prov, id device, void (^completion)(id, NSError *))
{
	if (completion != nil && rw_anisette_configured_url() != nil) {
		void (^cb)(id, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			id akd = rw_build_ak_anisette_data(rw_fetch_anisette_headers());
			if (akd != nil) {
				cb(akd, nil);
				return;
			}
			if (rw_anisette_should_fallback_to_orig(true) && orig_svc_ifetch_dev != NULL) {
				orig_svc_ifetch_dev(self, _cmd, prov, device, cb);
			} else {
				cb(nil, rw_anisette_unavailable_error());
			}
		});
		return;
	}
	if (orig_svc_ifetch_dev != NULL) {
		orig_svc_ifetch_dev(self, _cmd, prov, device, completion);
	}
}

static id (*orig_svc_sync_dev_data)(id, SEL, id, BOOL);
static id
hook_svc_sync_dev_data(id self, SEL _cmd, id device, BOOL prov)
{
	if (rw_anisette_configured_url() != nil) {
		id akd = rw_build_ak_anisette_data(rw_fetch_anisette_headers());
		if (akd != nil) {
			return akd;
		}
		if (!rw_anisette_should_fallback_to_orig(true)) {
			(void)rw_anisette_unavailable_error();
			return nil;
		}
	}
	return orig_svc_sync_dev_data != NULL ? orig_svc_sync_dev_data(self, _cmd, device, prov) : nil;
}

static void (*orig_svc_prov_dev)(id, SEL, id, void (^)(BOOL, NSError *));
static void
hook_svc_prov_dev(id self, SEL _cmd, id device, void (^completion)(BOOL, NSError *))
{
	if (completion != nil && rw_anisette_configured_url() != nil) {
		void (^cb)(BOOL, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			NSError *err = nil;
			if (rw_handle_anisette_prov_call("svc_prov_dev", &err)) {
				cb(YES, nil);
				return;
			}
			if (rw_anisette_should_fallback_to_orig(true) && orig_svc_prov_dev != NULL) {
				orig_svc_prov_dev(self, _cmd, device, cb);
			} else {
				cb(NO, err ?: rw_anisette_unavailable_error());
			}
		});
		return;
	}
	if (orig_svc_prov_dev != NULL) {
		orig_svc_prov_dev(self, _cmd, device, completion);
	}
}

static void (*orig_svc_sync_dev)(id, SEL, id, id, void (^)(BOOL, NSError *));
static void
hook_svc_sync_dev(id self, SEL _cmd, id simData, id device, void (^completion)(BOOL, NSError *))
{
	if (completion != nil && rw_anisette_configured_url() != nil) {
		void (^cb)(BOOL, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			NSError *err = nil;
			if (rw_handle_anisette_sync_call("svc_sync_dev", simData, &err)) {
				cb(YES, nil);
				return;
			}
			if (rw_anisette_should_fallback_to_orig(true) && orig_svc_sync_dev != NULL) {
				orig_svc_sync_dev(self, _cmd, simData, device, cb);
			} else {
				cb(NO, err ?: rw_anisette_unavailable_error());
			}
		});
		return;
	}
	if (orig_svc_sync_dev != NULL) {
		orig_svc_sync_dev(self, _cmd, simData, device, completion);
	}
}

static void (*orig_svc_erase_dev)(id, SEL, id, void (^)(BOOL, NSError *));
static void
hook_svc_erase_dev(id self, SEL _cmd, id device, void (^completion)(BOOL, NSError *))
{
	if (completion != nil && rw_anisette_configured_url() != nil) {
		void (^cb)(BOOL, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			if (rw_trigger_anisette_reprovision("svc_erase_dev")) {
				cb(YES, nil);
				return;
			}
			if (rw_anisette_should_fallback_to_orig(true) && orig_svc_erase_dev != NULL) {
				orig_svc_erase_dev(self, _cmd, device, cb);
			} else {
				cb(NO, rw_anisette_unavailable_error());
			}
		});
		return;
	}
	if (orig_svc_erase_dev != NULL) {
		orig_svc_erase_dev(self, _cmd, device, completion);
	}
}

static void (*orig_svc_reset_id)(id, SEL, void (^)(NSError *));
static void
hook_svc_reset_id(id self, SEL _cmd, void (^completion)(NSError *))
{
	if (completion != nil && rw_anisette_configured_url() != nil) {
		void (^cb)(NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			if (rw_trigger_anisette_reprovision("svc_reset_id")) {
				cb(nil);
				return;
			}
			if (rw_anisette_should_fallback_to_orig(true) && orig_svc_reset_id != NULL) {
				orig_svc_reset_id(self, _cmd, cb);
			} else {
				cb(rw_anisette_unavailable_error());
			}
		});
		return;
	}
	if (orig_svc_reset_id != NULL) {
		orig_svc_reset_id(self, _cmd, completion);
	}
}

/* 23G90 AKAnisetteProvisioningDaemonProtocol: block signature is void (^)(uint64_t, NSError *) */
static void (*orig_svc_set_time_adj)(id, SEL, id, void (^)(uint64_t, NSError *));
static void
hook_svc_set_time_adj(id self, SEL _cmd, id serverTime, void (^completion)(uint64_t, NSError *))
{
	if (completion != nil && rw_anisette_configured_url() != nil) {
		void (^cb)(uint64_t, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			NSError *err = nil;
			if (rw_handle_anisette_time_adj_call("svc_time_adj", serverTime, &err)) {
				cb(1ULL, nil);
			} else {
				cb(0ULL, err);
			}
		});
		return;
	}
	if (orig_svc_set_time_adj != NULL) {
		orig_svc_set_time_adj(self, _cmd, serverTime, completion);
	}
}

static void (*orig_svc_refresh_baa)(id, SEL, void (^)(NSError *));
static void
hook_svc_refresh_baa(id self, SEL _cmd, void (^completion)(NSError *))
{
	if (completion != nil && rw_anisette_configured_url() != nil) {
		void (^cb)(NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			NSError *err = nil;
			(void)rw_handle_anisette_refresh_baa_call("svc_baa", &err);
			cb(err);
		});
		return;
	}
	if (orig_svc_refresh_baa != NULL) {
		orig_svc_refresh_baa(self, _cmd, completion);
	}
}

static void (*orig_svc_legacy_dev)(id, SEL, id, id, void (^)(id, NSError *));
static void
hook_svc_legacy_dev(id self, SEL _cmd, id dsid, id device, void (^completion)(id, NSError *))
{
	if (completion != nil && rw_anisette_configured_url() != nil) {
		void (^cb)(id, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			id akd = rw_build_ak_anisette_data(rw_fetch_anisette_headers());
			if (akd != nil) {
				cb(akd, nil);
				return;
			}
			if (rw_anisette_should_fallback_to_orig(true) && orig_svc_legacy_dev != NULL) {
				orig_svc_legacy_dev(self, _cmd, dsid, device, cb);
			} else {
				cb(nil, rw_anisette_unavailable_error());
			}
		});
		return;
	}
	if (orig_svc_legacy_dev != NULL) {
		orig_svc_legacy_dev(self, _cmd, dsid, device, completion);
	}
}

static void (*orig_svc_legacy_ctx)(id, SEL, id, id, void (^)(id, NSError *));
static void
hook_svc_legacy_ctx(id self, SEL _cmd, id ctx, id dsid, void (^completion)(id, NSError *))
{
	if (completion != nil && rw_anisette_configured_url() != nil) {
		void (^cb)(id, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			id akd = rw_build_ak_anisette_data(rw_fetch_anisette_headers());
			if (akd != nil) {
				cb(akd, nil);
				return;
			}
			if (rw_anisette_should_fallback_to_orig(true) && orig_svc_legacy_ctx != NULL) {
				orig_svc_legacy_ctx(self, _cmd, ctx, dsid, cb);
			} else {
				cb(nil, rw_anisette_unavailable_error());
			}
		});
		return;
	}
	if (orig_svc_legacy_ctx != NULL) {
		orig_svc_legacy_ctx(self, _cmd, ctx, dsid, completion);
	}
}

static void (*orig_svc_att_req)(id, SEL, id, void (^)(id, NSError *));
static void
hook_svc_att_req(id self, SEL _cmd, id reqData, void (^completion)(id, NSError *))
{
	if (completion != nil && rw_anisette_configured_url() != nil) {
		void (^cb)(id, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			id baa = rw_build_ak_baa_attestation_data(rw_fetch_anisette_headers());
			if (baa != nil) {
				cb(baa, nil);
				return;
			}
			if (rw_anisette_should_fallback_to_orig(true) && orig_svc_att_req != NULL) {
				orig_svc_att_req(self, _cmd, reqData, cb);
			} else {
				cb(nil, rw_anisette_unavailable_error());
			}
		});
		return;
	}
	if (orig_svc_att_req != NULL) {
		orig_svc_att_req(self, _cmd, reqData, completion);
	}
}

static void (*orig_svc_iatt_req)(id, SEL, id, void (^)(id, NSError *));
static void
hook_svc_iatt_req(id self, SEL _cmd, id reqData, void (^completion)(id, NSError *))
{
	if (completion != nil && rw_anisette_configured_url() != nil) {
		void (^cb)(id, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			id baa = rw_build_ak_baa_attestation_data(rw_fetch_anisette_headers());
			if (baa != nil) {
				cb(baa, nil);
				return;
			}
			if (rw_anisette_should_fallback_to_orig(true) && orig_svc_iatt_req != NULL) {
				orig_svc_iatt_req(self, _cmd, reqData, cb);
			} else {
				cb(nil, rw_anisette_unavailable_error());
			}
		});
		return;
	}
	if (orig_svc_iatt_req != NULL) {
		orig_svc_iatt_req(self, _cmd, reqData, completion);
	}
}

static void (*orig_svc_att_dev)(id, SEL, id, id, void (^)(id, NSError *));
static void
hook_svc_att_dev(id self, SEL _cmd, id device, id req, void (^completion)(id, NSError *))
{
	if (completion != nil && rw_anisette_configured_url() != nil) {
		void (^cb)(id, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			id att = rw_build_ak_attestation_data(rw_fetch_anisette_headers());
			if (att != nil) {
				cb(att, nil);
				return;
			}
			if (rw_anisette_should_fallback_to_orig(true) && orig_svc_att_dev != NULL) {
				orig_svc_att_dev(self, _cmd, device, req, cb);
			} else {
				cb(nil, rw_anisette_unavailable_error());
			}
		});
		return;
	}
	if (orig_svc_att_dev != NULL) {
		orig_svc_att_dev(self, _cmd, device, req, completion);
	}
}

/* AKAnisetteProvisioningController hooks (client-side AuthKit.framework) */
static id (*orig_apc_data_err)(id, SEL, NSError *__autoreleasing *);
static id
hook_apc_data_err(id self, SEL _cmd, NSError *__autoreleasing *error)
{
	if (rw_anisette_configured_url() != nil) {
		id akd = rw_build_ak_anisette_data(rw_fetch_anisette_headers());
		if (akd != nil) {
			if (error != NULL) *error = nil;
			return akd;
		}
		if (!rw_anisette_should_fallback_to_orig(true)) {
			if (error != NULL) *error = rw_anisette_unavailable_error();
			return nil;
		}
	}
	return orig_apc_data_err != NULL ? orig_apc_data_err(self, _cmd, error) : nil;
}

static void (*orig_apc_data_comp)(id, SEL, void (^)(id, NSError *));
static void
hook_apc_data_comp(id self, SEL _cmd, void (^completion)(id, NSError *))
{
	if (completion != nil && rw_anisette_configured_url() != nil) {
		void (^cb)(id, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			id akd = rw_build_ak_anisette_data(rw_fetch_anisette_headers());
			if (akd != nil) {
				cb(akd, nil);
				return;
			}
			if (rw_anisette_should_fallback_to_orig(true) && orig_apc_data_comp != NULL) {
				orig_apc_data_comp(self, _cmd, cb);
			} else {
				cb(nil, rw_anisette_unavailable_error());
			}
		});
		return;
	}
	if (orig_apc_data_comp != NULL) {
		orig_apc_data_comp(self, _cmd, completion);
	}
}

static id (*orig_apc_req_err)(id, SEL, id, NSError *__autoreleasing *);
static id
hook_apc_req_err(id self, SEL _cmd, id req, NSError *__autoreleasing *error)
{
	if (rw_anisette_configured_url() != nil) {
		id akd = rw_build_ak_anisette_data(rw_fetch_anisette_headers());
		if (akd != nil) {
			if (error != NULL) *error = nil;
			return akd;
		}
		if (!rw_anisette_should_fallback_to_orig(true)) {
			if (error != NULL) *error = rw_anisette_unavailable_error();
			return nil;
		}
	}
	return orig_apc_req_err != NULL ? orig_apc_req_err(self, _cmd, req, error) : nil;
}

static void (*orig_apc_req_comp)(id, SEL, id, void (^)(id, NSError *));
static void
hook_apc_req_comp(id self, SEL _cmd, id req, void (^completion)(id, NSError *))
{
	if (completion != nil && rw_anisette_configured_url() != nil) {
		void (^cb)(id, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			id akd = rw_build_ak_anisette_data(rw_fetch_anisette_headers());
			if (akd != nil) {
				cb(akd, nil);
				return;
			}
			if (rw_anisette_should_fallback_to_orig(true) && orig_apc_req_comp != NULL) {
				orig_apc_req_comp(self, _cmd, req, cb);
			} else {
				cb(nil, rw_anisette_unavailable_error());
			}
		});
		return;
	}
	if (orig_apc_req_comp != NULL) {
		orig_apc_req_comp(self, _cmd, req, completion);
	}
}

static id (*orig_apc_fetch_err)(id, SEL, BOOL, NSError *__autoreleasing *);
static id
hook_apc_fetch_err(id self, SEL _cmd, BOOL prov, NSError *__autoreleasing *error)
{
	if (rw_anisette_configured_url() != nil) {
		id akd = rw_build_ak_anisette_data(rw_fetch_anisette_headers());
		if (akd != nil) {
			if (error != NULL) *error = nil;
			return akd;
		}
		if (!rw_anisette_should_fallback_to_orig(true)) {
			if (error != NULL) *error = rw_anisette_unavailable_error();
			return nil;
		}
	}
	return orig_apc_fetch_err != NULL ? orig_apc_fetch_err(self, _cmd, prov, error) : nil;
}

static void (*orig_apc_fetch_comp)(id, SEL, BOOL, void (^)(id, NSError *));
static void
hook_apc_fetch_comp(id self, SEL _cmd, BOOL prov, void (^completion)(id, NSError *))
{
	if (completion != nil && rw_anisette_configured_url() != nil) {
		void (^cb)(id, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			id akd = rw_build_ak_anisette_data(rw_fetch_anisette_headers());
			if (akd != nil) {
				cb(akd, nil);
				return;
			}
			if (rw_anisette_should_fallback_to_orig(true) && orig_apc_fetch_comp != NULL) {
				orig_apc_fetch_comp(self, _cmd, prov, cb);
			} else {
				cb(nil, rw_anisette_unavailable_error());
			}
		});
		return;
	}
	if (orig_apc_fetch_comp != NULL) {
		orig_apc_fetch_comp(self, _cmd, prov, completion);
	}
}

static id (*orig_apc_ifetch_err)(id, SEL, BOOL, NSError *__autoreleasing *);
static id
hook_apc_ifetch_err(id self, SEL _cmd, BOOL prov, NSError *__autoreleasing *error)
{
	if (rw_anisette_configured_url() != nil) {
		id akd = rw_build_ak_anisette_data(rw_fetch_anisette_headers());
		if (akd != nil) {
			if (error != NULL) *error = nil;
			return akd;
		}
		if (!rw_anisette_should_fallback_to_orig(true)) {
			if (error != NULL) *error = rw_anisette_unavailable_error();
			return nil;
		}
	}
	return orig_apc_ifetch_err != NULL ? orig_apc_ifetch_err(self, _cmd, prov, error) : nil;
}

static void (*orig_apc_ifetch_comp)(id, SEL, BOOL, void (^)(id, NSError *));
static void
hook_apc_ifetch_comp(id self, SEL _cmd, BOOL prov, void (^completion)(id, NSError *))
{
	if (completion != nil && rw_anisette_configured_url() != nil) {
		void (^cb)(id, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			id akd = rw_build_ak_anisette_data(rw_fetch_anisette_headers());
			if (akd != nil) {
				cb(akd, nil);
				return;
			}
			if (rw_anisette_should_fallback_to_orig(true) && orig_apc_ifetch_comp != NULL) {
				orig_apc_ifetch_comp(self, _cmd, prov, cb);
			} else {
				cb(nil, rw_anisette_unavailable_error());
			}
		});
		return;
	}
	if (orig_apc_ifetch_comp != NULL) {
		orig_apc_ifetch_comp(self, _cmd, prov, completion);
	}
}

static void (*orig_apc_legacy_comp)(id, SEL, id, void (^)(id, NSError *));
static void
hook_apc_legacy_comp(id self, SEL _cmd, id dsid, void (^completion)(id, NSError *))
{
	if (completion != nil && rw_anisette_configured_url() != nil) {
		void (^cb)(id, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			id akd = rw_build_ak_anisette_data(rw_fetch_anisette_headers());
			if (akd != nil) {
				cb(akd, nil);
				return;
			}
			if (rw_anisette_should_fallback_to_orig(true) && orig_apc_legacy_comp != NULL) {
				orig_apc_legacy_comp(self, _cmd, dsid, cb);
			} else {
				cb(nil, rw_anisette_unavailable_error());
			}
		});
		return;
	}
	if (orig_apc_legacy_comp != NULL) {
		orig_apc_legacy_comp(self, _cmd, dsid, completion);
	}
}

static void (*orig_apc_sync_comp)(id, SEL, id, void (^)(BOOL, NSError *));
static void
hook_apc_sync_comp(id self, SEL _cmd, id simData, void (^completion)(BOOL, NSError *))
{
	if (completion != nil && rw_anisette_configured_url() != nil) {
		void (^cb)(BOOL, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			NSError *err = nil;
			if (rw_handle_anisette_sync_call("apc_sync", simData, &err)) {
				cb(YES, nil);
				return;
			}
			if (rw_anisette_should_fallback_to_orig(true) && orig_apc_sync_comp != NULL) {
				orig_apc_sync_comp(self, _cmd, simData, cb);
			} else {
				cb(NO, err ?: rw_anisette_unavailable_error());
			}
		});
		return;
	}
	if (orig_apc_sync_comp != NULL) {
		orig_apc_sync_comp(self, _cmd, simData, completion);
	}
}

static void (*orig_apc_erase_comp)(id, SEL, void (^)(BOOL, NSError *));
static void
hook_apc_erase_comp(id self, SEL _cmd, void (^completion)(BOOL, NSError *))
{
	if (completion != nil && rw_anisette_configured_url() != nil) {
		void (^cb)(BOOL, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			if (rw_trigger_anisette_reprovision("apc_erase")) {
				cb(YES, nil);
				return;
			}
			if (rw_anisette_should_fallback_to_orig(true) && orig_apc_erase_comp != NULL) {
				orig_apc_erase_comp(self, _cmd, cb);
			} else {
				cb(NO, rw_anisette_unavailable_error());
			}
		});
		return;
	}
	if (orig_apc_erase_comp != NULL) {
		orig_apc_erase_comp(self, _cmd, completion);
	}
}

static void (*orig_apc_reset_id)(id, SEL, void (^)(NSError *));
static void
hook_apc_reset_id(id self, SEL _cmd, void (^completion)(NSError *))
{
	if (completion != nil && rw_anisette_configured_url() != nil) {
		void (^cb)(NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			if (rw_trigger_anisette_reprovision("apc_reset_id")) {
				cb(nil);
				return;
			}
			if (rw_anisette_should_fallback_to_orig(true) && orig_apc_reset_id != NULL) {
				orig_apc_reset_id(self, _cmd, cb);
			} else {
				cb(rw_anisette_unavailable_error());
			}
		});
		return;
	}
	if (orig_apc_reset_id != NULL) {
		orig_apc_reset_id(self, _cmd, completion);
	}
}

/* 23G90 AKAnisetteProvisioningController client-side block signature is void (^)(NSError *) */
static void (*orig_apc_set_time_adj)(id, SEL, id, void (^)(NSError *));
static void
hook_apc_set_time_adj(id self, SEL _cmd, id serverTime, void (^completion)(NSError *))
{
	if (completion != nil && rw_anisette_configured_url() != nil) {
		void (^cb)(NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			NSError *err = nil;
			(void)rw_handle_anisette_time_adj_call("apc_time_adj", serverTime, &err);
			cb(err);
		});
		return;
	}
	if (orig_apc_set_time_adj != NULL) {
		orig_apc_set_time_adj(self, _cmd, serverTime, completion);
	}
}

static void (*orig_apc_refresh_baa)(id, SEL, void (^)(NSError *));
static void
hook_apc_refresh_baa(id self, SEL _cmd, void (^completion)(NSError *))
{
	if (completion != nil && rw_anisette_configured_url() != nil) {
		void (^cb)(NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			NSError *err = nil;
			(void)rw_handle_anisette_refresh_baa_call("apc_baa", &err);
			cb(err);
		});
		return;
	}
	if (orig_apc_refresh_baa != NULL) {
		orig_apc_refresh_baa(self, _cmd, completion);
	}
}

static void (*orig_apc_prov_comp)(id, SEL, void (^)(BOOL, NSError *));
static void
hook_apc_prov_comp(id self, SEL _cmd, void (^completion)(BOOL, NSError *))
{
	if (completion != nil && rw_anisette_configured_url() != nil) {
		void (^cb)(BOOL, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			NSError *err = nil;
			if (rw_handle_anisette_prov_call("apc_prov", &err)) {
				cb(YES, nil);
				return;
			}
			if (rw_anisette_should_fallback_to_orig(true) && orig_apc_prov_comp != NULL) {
				orig_apc_prov_comp(self, _cmd, cb);
			} else {
				cb(NO, err ?: rw_anisette_unavailable_error());
			}
		});
		return;
	}
	if (orig_apc_prov_comp != NULL) {
		orig_apc_prov_comp(self, _cmd, completion);
	}
}

static NSDictionary *
rw_fetch_store_amd_headers(void)
{
	if (t_in_anisette_fetch > 0 || rw_cb_is_open(&g_ani_cb_mu, &g_ani_cb)) {
		return nil;
	}
	NSString *baseStr = rw_anisette_configured_url();
	if (baseStr == nil) {
		return nil;
	}
	/* Only hit /store on local redwood_anisetted loopback; fallback cleanly for remote servers */
	if (![baseStr hasPrefix:@"http://127.0.0.1:"] && ![baseStr hasPrefix:@"http://localhost:"]) {
		return rw_fetch_anisette_headers();
	}
	NSString *trimmed = [baseStr hasSuffix:@"/"] ? [baseStr substringToIndex:baseStr.length - 1] : baseStr;
	NSString *storeUrl = [trimmed stringByAppendingString:@"/store"];

	bool is_loopback = rw_anisette_is_loopback_url(baseStr.UTF8String);
	bool is_main = (pthread_main_np() != 0);
	t_in_anisette_fetch++;
	long status = 0;
	NSData *respData = nil;
	for (int attempt = 0; ; attempt++) {
		status = 0;
		respData = rw_anisette_http_request(@"GET", storeUrl, nil, nil, 18, 65536u, &status);
		if (!rw_anisette_should_retry_connect_ex(is_loopback, status, attempt, is_main)) {
			break;
		}
		usleep(is_main ? 100000 : 200000);
	}
	t_in_anisette_fetch--;

	if (status == 0 || status == 503) {
		int64_t cb_base = 500LL, cb_max = 2000LL;
		rw_anisette_backoff_bounds(is_loopback, &cb_base, &cb_max);
		rw_cb_fail(&g_ani_cb_mu, &g_ani_cb, cb_base, cb_max);
		return nil;
	}
	rw_cb_ok(&g_ani_cb_mu, &g_ani_cb);
	if (status != 200 || respData == nil) {
		return nil;
	}
	id parsed = [NSJSONSerialization JSONObjectWithData:respData options:0 error:nil];
	if (![parsed isKindOfClass:[NSDictionary class]]) {
		return nil;
	}
	NSDictionary *dict = (NSDictionary *)parsed;
	id otp = dict[@"X-Apple-AMD"];
	id mid = dict[@"X-Apple-AMD-M"];
	if (![otp isKindOfClass:[NSString class]] || [(NSString *)otp length] == 0 ||
	    ![mid isKindOfClass:[NSString class]] || [(NSString *)mid length] == 0) {
		return nil;
	}
	/* Stock 23G90 AMSAnisette +_headersForRequest:account:type: (type == 2) emits ONLY X-Apple-AMD and X-Apple-AMD-M. */
	return @{
		@"X-Apple-AMD": otp,
		@"X-Apple-AMD-M": mid,
	};
}

/* AMSAnisette + AMSAnisetteProvisionTask hooks:
 * - Stock 23G90 +[AMSAnisette headersForRequest:account:type:bag:] (0x193402844) checks BOTH
 *   md-domains (type=1) and amd-domains (type=2), calls +_headersForRequest:account:type:, and merges both.
 *   Do NOT short-circuit headersForRequest:account:type:bag:; hook ONLY +_headersForRequest:account:type:
 *   so buyProduct receives both X-Apple-AMD* (type=2, dsid=-1) and per-DSID Store V1 X-Apple-MD* (type=1).
 * - Hook AMSAnisetteProvisionTask's two CoreADI leaves (_startProvisioningWithOutputSessionID:error: and
 *   _processFinishProvisioningResult:sessionID:error:) so stock AMS executes md-finish-provisioning /
 *   amd-finish-provisioning with genuine account tokens, cookies, guid, kbsync, and keybag import. */

static uint64_t
rw_account_extract_dsid(id account)
{
	if (account == nil) {
		return 0ULL;
	}
	SEL dsidSel = sel_registerName("ams_DSID");
	if (![account respondsToSelector:dsidSel]) {
		return 0ULL;
	}
	id d = ((id (*)(id, SEL))objc_msgSend)(account, dsidSel);
	if ([d isKindOfClass:[NSNumber class]]) {
		return [(NSNumber *)d unsignedLongLongValue];
	}
	if ([d isKindOfClass:[NSString class]]) {
		uint64_t v = 0ULL;
		if (rw_anisette_parse_u64_strict([(NSString *)d UTF8String], &v)) {
			return v;
		}
	}
	return 0ULL;
}

static NSData *
rw_anisette_loopback_req(NSString *method, NSString *pathSuffix, NSString *contentType,
    NSData *reqBody, long *statusOut)
{
	if (statusOut != NULL) {
		*statusOut = 0;
	}
	if (t_in_anisette_fetch > 0 || method == nil || pathSuffix == nil) {
		return nil;
	}
	if (rw_cb_is_open(&g_ani_cb_mu, &g_ani_cb) && [method isEqualToString:@"GET"]) {
		return nil;
	}
	NSString *baseStr = rw_anisette_configured_url();
	if (baseStr == nil || !rw_anisette_is_loopback_url(baseStr.UTF8String)) {
		return nil;
	}
	NSString *trimmed = [baseStr hasSuffix:@"/"] ? [baseStr substringToIndex:baseStr.length - 1] : baseStr;
	NSString *fullUrl = [trimmed stringByAppendingString:pathSuffix];

	bool is_main = (pthread_main_np() != 0);
	t_in_anisette_fetch++;
	long respStatus = 0;
	NSData *respData = nil;
	for (int attempt = 0; ; attempt++) {
		respStatus = 0;
		respData = rw_anisette_http_request(method, fullUrl, contentType, reqBody, 18, 65536u, &respStatus);
		bool canRetry = [method isEqualToString:@"GET"] &&
		    ![pathSuffix hasPrefix:@"/reprovision"];
		if (!canRetry ||
		    !rw_anisette_should_retry_connect_ex(true, respStatus, attempt, is_main)) {
			break;
		}
		usleep(is_main ? 100000 : 200000);
	}
	t_in_anisette_fetch--;

	if (respStatus == 0 || respStatus == 503) {
		int64_t cb_base = 500LL, cb_max = 2000LL;
		rw_anisette_backoff_bounds(true, &cb_base, &cb_max);
		rw_cb_fail(&g_ani_cb_mu, &g_ani_cb, cb_base, cb_max);
	} else {
		rw_cb_ok(&g_ani_cb_mu, &g_ani_cb);
	}
	if (statusOut != NULL) {
		*statusOut = respStatus;
	}
	return respData;
}

static uint32_t g_md_unprov_log_cnt = 0;

static NSDictionary *
rw_ams_anisette_headers_for_type(long type, id account)
{
	NSString *baseStr = rw_anisette_configured_url();
	rw_ams_ani_mode_t mode = rw_ams_anisette_decide(baseStr != nil, type);
	if (mode == RW_AMS_ANI_TYPE2_AMD) {
		return rw_fetch_store_amd_headers();
	}
	if (mode == RW_AMS_ANI_TYPE1_MD && baseStr != nil && rw_anisette_is_loopback_url(baseStr.UTF8String)) {
		uint64_t dsid = rw_account_extract_dsid(account);
		if (dsid == 0ULL || dsid == UINT64_MAX || dsid == (UINT64_MAX - 1ULL)) {
			return @{};
		}
		long st = 0;
		NSString *suffix = [NSString stringWithFormat:@"/md?dsid=%llu", (unsigned long long)dsid];
		NSData *resp = rw_anisette_loopback_req(@"GET", suffix, nil, nil, &st);
		id otp = nil, mid = nil;
		if (st == 200 && resp.length > 0) {
			id parsed = [NSJSONSerialization JSONObjectWithData:resp options:0 error:nil];
			if ([parsed isKindOfClass:[NSDictionary class]]) {
				otp = ((NSDictionary *)parsed)[@"X-Apple-MD"];
				mid = ((NSDictionary *)parsed)[@"X-Apple-MD-M"];
			}
		}
		bool hasOtp = [otp isKindOfClass:[NSString class]] && [(NSString *)otp length] > 0;
		bool hasMid = [mid isKindOfClass:[NSString class]] && [(NSString *)mid length] > 0;
		rw_ams_md_http_action_t act = rw_ams_md_http_decide(st, hasMid, hasOtp);
		if (act == RW_AMS_MD_RETURN_HEADERS) {
			/* Stock 23G90 +[AMSAnisette _headersForRequest:account:type:] (0x1938bb24c..0x1938bb2e0, type == 1)
			 * emits ONLY X-Apple-MD and X-Apple-MD-M (24B Store V4 OTP envelope for account.ams_DSID). */
			return @{
				@"X-Apple-MD": otp,
				@"X-Apple-MD-M": mid,
			};
		}
		if (act == RW_AMS_MD_RETURN_EMPTY) {
			if (__atomic_fetch_add(&g_md_unprov_log_cnt, 1, __ATOMIC_RELAXED) < 6) {
				rw_log("redwood_store[%s]: AMSAnisette type=1 dsid=%llu unprovisioned (404) -> empty dict (await SP)\n",
				    g_proc, (unsigned long long)dsid);
			}
			return @{};
		}
	}
	return nil;
}

static id (*orig_ams_anisette_ihdrs)(id, SEL, id, id, long);
static id
hook_ams_anisette_ihdrs(id self, SEL _cmd, id req, id account, long type)
{
	NSDictionary *hdrs = rw_ams_anisette_headers_for_type(type, account);
	if (hdrs != nil) {
		return hdrs;
	}
	return orig_ams_anisette_ihdrs != NULL ? orig_ams_anisette_ihdrs(self, _cmd, req, account, type) : nil;
}

static id (*orig_ams_ani_handle_action)(id, SEL, id, id, id, long, id);
static uint32_t g_ams_act_log_cnt = 0;
static id
hook_ams_ani_handle_action(id self, SEL _cmd, id actionName, id actionData, id account, long type, id bag)
{
	if (__atomic_fetch_add(&g_ams_act_log_cnt, 1, __ATOMIC_RELAXED) < 12) {
		const char *an = [actionName isKindOfClass:[NSString class]] ? [(NSString *)actionName UTF8String] : "(nil)";
		unsigned long dlen = [actionData isKindOfClass:[NSData class]] ? (unsigned long)[(NSData *)actionData length] : 0UL;
		uint64_t dsid = rw_account_extract_dsid(account);
		rw_log("redwood_store[%s]: AMSAnisette _handleActionName=%s type=%ld data=%lu B dsid=%llu\n",
		    g_proc, an ? an : "(nil)", type, dlen, (unsigned long long)dsid);
	}
	return orig_ams_ani_handle_action != NULL
	    ? orig_ams_ani_handle_action(self, _cmd, actionName, actionData, account, type, bag) : nil;
}

static pthread_mutex_t g_reprov_mu = PTHREAD_MUTEX_INITIALIZER;
static int64_t g_last_reprov[4] = { 0, 0, 0, 0 };

static bool
rw_trigger_local_erase(long type, id account, bool *rate_limited_out)
{
	if (rate_limited_out != NULL) {
		*rate_limited_out = false;
	}
	if (t_in_anisette_fetch > 0 || (type != 1 && type != 2)) {
		return false;
	}
	NSString *baseStr = rw_anisette_configured_url();
	if (baseStr == nil || !rw_anisette_is_loopback_url(baseStr.UTF8String)) {
		return false;
	}
	uint64_t dsid = (type == 1) ? rw_account_extract_dsid(account) : 0ULL;
	if (type == 1 && (dsid == 0ULL || dsid == UINT64_MAX || dsid == (UINT64_MAX - 1ULL))) {
		return false;
	}
	int64_t now = (int64_t)time(NULL);
	pthread_mutex_lock(&g_reprov_mu);
	if (!rw_ams_rp_rate_allow(g_last_reprov[type], now, 15LL)) {
		pthread_mutex_unlock(&g_reprov_mu);
		if (rate_limited_out != NULL) {
			*rate_limited_out = true;
		}
		return false;
	}
	g_last_reprov[type] = now;
	pthread_mutex_unlock(&g_reprov_mu);

	NSString *suffix = (type == 2)
	    ? @"/store/erase"
	    : [NSString stringWithFormat:@"/md/erase?dsid=%llu", (unsigned long long)dsid];
	long st = 0;
	(void)rw_anisette_loopback_req(@"POST", suffix, nil, nil, &st);
	if (st == 200) {
		rw_log("redwood_store[%s]: AMSAnisette local erase OK (type=%ld dsid=%llu)\n",
		    g_proc, type, (unsigned long long)dsid);
		return true;
	}
	return false;
}

static id (*orig_ams_ani_erase)(id, SEL, long, id);
static id
hook_ams_ani_erase(id self, SEL _cmd, long type, id account)
{
	NSString *baseStr = rw_anisette_configured_url();
	if (baseStr != nil && rw_anisette_is_loopback_url(baseStr.UTF8String) && (type == 1 || type == 2)) {
		bool limited = false;
		if (rw_trigger_local_erase(type, account, &limited)) {
			Class actCls = objc_getClass("AMSURLAction");
			if (actCls != Nil) {
				id retry = ((id (*)(id, SEL))objc_msgSend)((id)actCls, sel_registerName("retryAction"));
				if (retry != nil) {
					return retry;
				}
			}
		}
		if (limited) {
			rw_log("redwood_store[%s]: AMSAnisette RP rate-limited (type=%ld) -> stop retry loop\n", g_proc, type);
			return nil;
		}
	}
	return orig_ams_ani_erase != NULL ? orig_ams_ani_erase(self, _cmd, type, account) : nil;
}

static id (*orig_ams_ani_sync)(id, SEL, id, long, id, id);
static id
hook_ams_ani_sync(id self, SEL _cmd, id actionData, long type, id account, id bag)
{
	NSString *baseStr = rw_anisette_configured_url();
	if (baseStr != nil && rw_anisette_is_loopback_url(baseStr.UTF8String) && (type == 1 || type == 2)) {
		bool limited = false;
		if (rw_trigger_local_erase(type, account, &limited)) {
			Class actCls = objc_getClass("AMSURLAction");
			if (actCls != Nil) {
				id retry = ((id (*)(id, SEL))objc_msgSend)((id)actCls, sel_registerName("retryAction"));
				if (retry != nil) {
					return retry;
				}
			}
		}
		if (limited) {
			rw_log("redwood_store[%s]: AMSAnisette SM rate-limited (type=%ld) -> stop retry loop\n", g_proc, type);
			return nil;
		}
	}
	return orig_ams_ani_sync != NULL ? orig_ams_ani_sync(self, _cmd, actionData, type, account, bag) : nil;
}

/*
 * AMSAnisetteProvisionTask CoreADI leaves (23G90 0x1938bc920 & 0x1938bc484):
 * Stock AMSAnisetteProvisionTask performs POST md-finish-provisioning / amd-finish-provisioning
 * with real account tokens, cookies, guid, kbsync and dsId; we bridge ONLY the two CoreADI leaves
 * to redwood_anisetted (/md/start + /md/finish for type=1, /store/start + /store/finish for type=2).
 */
static NSData *(*orig_ams_prov_start)(id, SEL, uint32_t *, NSError *__autoreleasing *);
static NSData *
hook_ams_prov_start(id self, SEL _cmd, uint32_t *outSessionID, NSError *__autoreleasing *error)
{
	NSString *baseStr = rw_anisette_configured_url();
	bool loopback = (baseStr != nil && rw_anisette_is_loopback_url(baseStr.UTF8String));
	long type = [self respondsToSelector:sel_registerName("type")]
	    ? ((long (*)(id, SEL))objc_msgSend)(self, sel_registerName("type")) : 0L;
	id account = [self respondsToSelector:sel_registerName("account")]
	    ? ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("account")) : nil;
	id dataObj = [self respondsToSelector:sel_registerName("data")]
	    ? ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("data")) : nil;
	NSData *spim = [dataObj isKindOfClass:[NSData class]] ? (NSData *)dataObj : nil;
	uint64_t dsid = (type == 1L) ? rw_account_extract_dsid(account) : 0ULL;

	if (!rw_ams_prov_task_should_relay(loopback, type, dsid, spim != nil ? (size_t)spim.length : 0u)) {
		return orig_ams_prov_start != NULL ? orig_ams_prov_start(self, _cmd, outSessionID, error) : nil;
	}

	NSString *suffix = (type == 2L)
	    ? @"/store/start"
	    : [NSString stringWithFormat:@"/md/start?dsid=%llu", (unsigned long long)dsid];
	long st = 0;
	NSData *resp = rw_anisette_loopback_req(@"POST", suffix, @"application/octet-stream", spim, &st);
	if (st == 200 && resp.length > 0) {
		id parsed = [NSJSONSerialization JSONObjectWithData:resp options:0 error:nil];
		if ([parsed isKindOfClass:[NSDictionary class]]) {
			id sidObj = ((NSDictionary *)parsed)[@"session_id"];
			id cpimB64 = ((NSDictionary *)parsed)[@"cpim"];
			uint32_t sid = [sidObj isKindOfClass:[NSNumber class]] ? [(NSNumber *)sidObj unsignedIntValue] : 0u;
			NSData *cpim = [cpimB64 isKindOfClass:[NSString class]]
			    ? [[NSData alloc] initWithBase64EncodedString:(NSString *)cpimB64 options:NSDataBase64DecodingIgnoreUnknownCharacters] : nil;
			if (sid > 0u && cpim.length > 0) {
				if (outSessionID != NULL) *outSessionID = sid;
				if (error != NULL) *error = nil;
				rw_log("redwood_store[%s]: AMSAnisetteProvisionTask start OK (type=%ld dsid=%llu sid=%u spim=%lu -> cpim=%lu B)\n",
				    g_proc, type, (unsigned long long)dsid, sid, (unsigned long)spim.length, (unsigned long)cpim.length);
				return cpim;
			}
		}
	}
	NSString *detail = resp.length > 0 ? [[NSString alloc] initWithData:resp encoding:NSUTF8StringEncoding] : @"";
	rw_log("redwood_store[%s]: AMSAnisetteProvisionTask start FAIL (type=%ld dsid=%llu http=%ld %.120s)\n",
	    g_proc, type, (unsigned long long)dsid, st, detail.UTF8String ? detail.UTF8String : "");
	if (error != NULL) {
		*error = [NSError errorWithDomain:@"AMSErrorDomain"
		                             code:307
		                         userInfo:@{ NSLocalizedDescriptionKey: @"redwood_anisetted start provisioning failed" }];
	}
	return nil;
}

static BOOL (*orig_ams_prov_finish)(id, SEL, id, uint32_t, NSError *__autoreleasing *);
static BOOL
hook_ams_prov_finish(id self, SEL _cmd, id result, uint32_t sessionID, NSError *__autoreleasing *error)
{
	NSString *baseStr = rw_anisette_configured_url();
	bool loopback = (baseStr != nil && rw_anisette_is_loopback_url(baseStr.UTF8String));
	long type = [self respondsToSelector:sel_registerName("type")]
	    ? ((long (*)(id, SEL))objc_msgSend)(self, sel_registerName("type")) : 0L;
	id account = [self respondsToSelector:sel_registerName("account")]
	    ? ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("account")) : nil;
	uint64_t dsid = (type == 1L) ? rw_account_extract_dsid(account) : 0ULL;

	if (!rw_ams_prov_task_should_relay(loopback, type, dsid, sessionID > 0u ? 1u : 0u)) {
		return orig_ams_prov_finish != NULL ? orig_ams_prov_finish(self, _cmd, result, sessionID, error) : NO;
	}

	id obj = (result != nil && [result respondsToSelector:sel_registerName("object")])
	    ? ((id (*)(id, SEL))objc_msgSend)(result, sel_registerName("object")) : nil;
	NSDictionary *dict = [obj isKindOfClass:[NSDictionary class]] ? (NSDictionary *)obj : nil;
	id si = dict[@"settingInfo"];
	id tk = dict[@"transportKey"];
	id kb = dict[@"keybag"];

	/* Exact match to 23G90 0x1938bc5f8..0x1938bc638: import optional keybag into AMSKeybag */
	NSData *kbData = nil;
	if ([kb isKindOfClass:[NSData class]] && [(NSData *)kb length] > 0) {
		kbData = (NSData *)kb;
	} else if ([kb isKindOfClass:[NSString class]] && [(NSString *)kb length] > 0) {
		kbData = [[NSData alloc] initWithBase64EncodedString:(NSString *)kb options:NSDataBase64DecodingIgnoreUnknownCharacters];
	}
	if (kbData.length > 0) {
		Class kbCls = objc_getClass("AMSKeybag");
		if (kbCls != Nil) {
			id kbInst = ((id (*)(id, SEL))objc_msgSend)((id)kbCls, sel_registerName("sharedInstance"));
			if (kbInst != nil && [kbInst respondsToSelector:sel_registerName("importKeybagWithData:error:")]) {
				NSError *kbErr = nil;
				BOOL kbOk = ((BOOL (*)(id, SEL, id, NSError *__autoreleasing *))objc_msgSend)(
				    kbInst, sel_registerName("importKeybagWithData:error:"), kbData, &kbErr);
				if (!kbOk) {
					rw_log("redwood_store[%s]: AMSAnisetteProvisionTask importKeybag failed\n", g_proc);
					if (error != NULL) *error = kbErr;
					return NO;
				}
			}
		}
	}

	NSString *siStr = [si isKindOfClass:[NSString class]] ? (NSString *)si
	    : ([si isKindOfClass:[NSData class]] ? [(NSData *)si base64EncodedStringWithOptions:0] : nil);
	NSString *tkStr = [tk isKindOfClass:[NSString class]] ? (NSString *)tk
	    : ([tk isKindOfClass:[NSData class]] ? [(NSData *)tk base64EncodedStringWithOptions:0] : nil);
	if (siStr.length == 0 || tkStr.length == 0) {
		rw_log("redwood_store[%s]: AMSAnisetteProvisionTask finish missing settingInfo/transportKey (type=%ld dsid=%llu)\n",
		    g_proc, type, (unsigned long long)dsid);
		if (error != NULL) {
			*error = [NSError errorWithDomain:@"AMSErrorDomain"
			                             code:307
			                         userInfo:@{ NSLocalizedDescriptionKey: @"finish provisioning response missing settingInfo/transportKey" }];
		}
		return NO;
	}

	NSDictionary *payload = @{ @"settingInfo": siStr, @"transportKey": tkStr };
	NSData *jsonBody = [NSJSONSerialization dataWithJSONObject:payload options:0 error:nil];
	NSString *suffix = (type == 2L)
	    ? [NSString stringWithFormat:@"/store/finish?session_id=%u", sessionID]
	    : [NSString stringWithFormat:@"/md/finish?dsid=%llu&session_id=%u", (unsigned long long)dsid, sessionID];
	long st = 0;
	NSData *resp = rw_anisette_loopback_req(@"POST", suffix, @"application/json", jsonBody, &st);
	if (st == 200) {
		if (error != NULL) *error = nil;
		rw_log("redwood_store[%s]: AMSAnisetteProvisionTask finish OK (type=%ld dsid=%llu sid=%u)\n",
		    g_proc, type, (unsigned long long)dsid, sessionID);
		return YES;
	}
	NSString *detail = resp.length > 0 ? [[NSString alloc] initWithData:resp encoding:NSUTF8StringEncoding] : @"";
	rw_log("redwood_store[%s]: AMSAnisetteProvisionTask finish FAIL (type=%ld dsid=%llu sid=%u http=%ld %.140s)\n",
	    g_proc, type, (unsigned long long)dsid, sessionID, st, detail.UTF8String ? detail.UTF8String : "");
	if (error != NULL) {
		*error = [NSError errorWithDomain:@"AMSErrorDomain"
		                             code:307
		                         userInfo:@{ NSLocalizedDescriptionKey: @"redwood_anisetted finish provisioning failed" }];
	}
	return NO;
}

/* ============================================================================
 * PART 4B: Opt-in AMSKeybag (kbsync / importKeybag) loopback fallback
 * Only activates when local loopback redwood_anisetted is enabled AND native
 * FairPlay keybag fails (AMSErrorDomain/505 on non-FairPlay silicon).
 * ============================================================================ */

static _Thread_local int t_in_kb_sync = 0;
static _Thread_local int t_in_kb_import = 0;

static NSData *
rw_fetch_local_kbsync_for_hw(uint64_t dsid, NSString *explicitHw, bool force_store_guid,
    char *guid_out, size_t guid_cap)
{
	if (guid_out != NULL && guid_cap > 0u) {
		guid_out[0] = '\0';
	}
	if (dsid == 0ULL || t_in_anisette_fetch > 0 || rw_cb_is_open(&g_ani_cb_mu, &g_ani_cb)) {
		return nil;
	}
	NSString *baseStr = rw_anisette_configured_url();
	if (baseStr == nil || !rw_anisette_is_loopback_url(baseStr.UTF8String)) {
		return nil;
	}
	NSString *trimmed = [baseStr hasSuffix:@"/"] ? [baseStr substringToIndex:baseStr.length - 1] : baseStr;
	char hw_buf[41] = "";
	if (!force_store_guid && [explicitHw isKindOfClass:[NSString class]] && explicitHw.length > 0) {
		(void)rw_kbsync_select_hw_mode(explicitHw.UTF8String, false, hw_buf, sizeof(hw_buf));
	}
	if (!force_store_guid && hw_buf[0] == '\0') {
		Class devCls = objc_getClass("AMSDevice");
		SEL guidSel = sel_registerName("deviceGUID");
		if (devCls != Nil && [(id)devCls respondsToSelector:guidSel]) {
			id guidObj = ((id (*)(id, SEL))objc_msgSend)((id)devCls, guidSel);
			if ([guidObj isKindOfClass:[NSString class]]) {
				(void)rw_kbsync_select_hw_mode([(NSString *)guidObj UTF8String],
				    false, hw_buf, sizeof(hw_buf));
			}
		}
	}
	NSString *full = (hw_buf[0] != '\0')
	    ? [NSString stringWithFormat:@"%@/kbsync?dsid=%llu&hw=%s", trimmed, (unsigned long long)dsid, hw_buf]
	    : [NSString stringWithFormat:@"%@/kbsync?dsid=%llu", trimmed, (unsigned long long)dsid];

	t_in_anisette_fetch++;
	long status = 0;
	NSData *respData = rw_anisette_http_request(@"GET", full, nil, nil, 4, 16384u, &status);
	t_in_anisette_fetch--;

	if (status == 0 || status == 503) {
		int64_t cb_base = 500LL, cb_max = 2000LL;
		rw_anisette_backoff_bounds(true, &cb_base, &cb_max);
		rw_cb_fail(&g_ani_cb_mu, &g_ani_cb, cb_base, cb_max);
		return nil;
	}
	rw_cb_ok(&g_ani_cb_mu, &g_ani_cb);
	if (status != 200 || respData == nil) {
		return nil;
	}
	id parsed = [NSJSONSerialization JSONObjectWithData:respData options:0 error:nil];
	if (![parsed isKindOfClass:[NSDictionary class]]) {
		return nil;
	}
	NSDictionary *dict = (NSDictionary *)parsed;
	id b64 = dict[@"kbsync"];
	if (![b64 isKindOfClass:[NSString class]] || [(NSString *)b64 length] < 64) {
		return nil;
	}
	NSData *pkt = [[NSData alloc] initWithBase64EncodedString:(NSString *)b64 options:0];
	if (pkt.length < 64) {
		return nil;
	}
	if (guid_out != NULL && guid_cap > 0u) {
		id g = dict[@"guid"];
		if ([g isKindOfClass:[NSString class]] && [(NSString *)g UTF8String] != NULL) {
			strlcpy(guid_out, [(NSString *)g UTF8String], guid_cap);
		}
	}
	return pkt;
}

static NSData *
rw_fetch_local_kbsync_ex(uint64_t dsid, bool force_store_guid, char *guid_out, size_t guid_cap)
{
	return rw_fetch_local_kbsync_for_hw(dsid, nil, force_store_guid, guid_out, guid_cap);
}

static NSData *
rw_fetch_local_kbsync(uint64_t dsid)
{
	return rw_fetch_local_kbsync_ex(dsid, false, NULL, 0u);
}

static uint64_t
rw_extract_dsid(id accountID)
{
	if ([accountID isKindOfClass:[NSNumber class]]) {
		return [(NSNumber *)accountID unsignedLongLongValue];
	}
	if ([accountID isKindOfClass:[NSString class]]) {
		uint64_t v = 0ULL;
		if (rw_anisette_parse_u64_strict([(NSString *)accountID UTF8String], &v)) {
			return v;
		}
	}
	return 0ULL;
}

typedef id (*rw_kb_sync_fn_t)(id, SEL, id, unsigned int, NSError *__autoreleasing *);
static rw_kb_sync_fn_t orig_kb_sync_acct = NULL;
static rw_kb_sync_fn_t orig_kb_sync_legacy = NULL;
static rw_kb_sync_fn_t orig_kb_sync_swift = NULL;

static id
rw_kb_sync_common(rw_kb_sync_fn_t orig_fn, id self, SEL _cmd, id accountID,
    unsigned int txType, NSError *__autoreleasing *error)
{
	if (orig_fn == NULL) {
		return nil;
	}
	if (t_in_kb_sync > 0) {
		return orig_fn(self, _cmd, accountID, txType, error);
	}
	NSError *origErr = nil;
	uint64_t dsid = rw_extract_dsid(accountID);
	NSString *baseStr = rw_anisette_configured_url();
	bool loopback = (baseStr != nil && rw_anisette_is_loopback_url(baseStr.UTF8String));
	bool can_probe = rw_fp_can_probe_native();
	if (!rw_store_kb_should_call_orig(can_probe)) {
		if (loopback && dsid != 0ULL) {
			NSData *pkt = rw_fetch_local_kbsync(dsid);
			if (pkt.length > 0) {
				rw_log("redwood_store[%s]: AMSKeybag kbsync fallback OK (dsid=%llu tx=%u -> %lu B)\n",
				    g_proc, (unsigned long long)dsid, txType, (unsigned long)pkt.length);
				if (error != NULL) *error = nil;
				return pkt;
			}
		}
		if (error != NULL) {
			*error = [NSError errorWithDomain:@"AMSErrorDomain"
			                             code:505
			                         userInfo:@{ NSLocalizedDescriptionKey: @"FairPlay keybag unavailable" }];
		}
		return nil;
	}
	t_in_kb_sync++;
	id res = orig_fn(self, _cmd, accountID, txType, &origErr);
	t_in_kb_sync--;
	if (res != nil && [res isKindOfClass:[NSData class]] && [(NSData *)res length] > 0) {
		rw_cb_ok(&g_fp_cb_mu, &g_fp_native_cb);
		if (error != NULL) *error = origErr;
		return res;
	}
	rw_fp_cb_record_fail();
	if (dsid != 0ULL) {
		NSData *pkt = rw_fetch_local_kbsync(dsid);
		if (pkt.length > 0) {
			rw_log("redwood_store[%s]: AMSKeybag kbsync fallback OK (dsid=%llu tx=%u -> %lu B)\n",
			    g_proc, (unsigned long long)dsid, txType, (unsigned long)pkt.length);
			if (error != NULL) *error = nil;
			return pkt;
		}
	}
	if (error != NULL) *error = origErr;
	return res;
}

static id hook_kb_sync_acct(id self, SEL _cmd, id accountID, unsigned int txType, NSError *__autoreleasing *error) {
	return rw_kb_sync_common(orig_kb_sync_acct, self, _cmd, accountID, txType, error);
}
static id hook_kb_sync_legacy(id self, SEL _cmd, id accountID, unsigned int txType, NSError *__autoreleasing *error) {
	return rw_kb_sync_common(orig_kb_sync_legacy, self, _cmd, accountID, txType, error);
}
static id hook_kb_sync_swift(id self, SEL _cmd, id accountID, unsigned int txType, NSError *__autoreleasing *error) {
	return rw_kb_sync_common(orig_kb_sync_swift, self, _cmd, accountID, txType, error);
}

typedef BOOL (*rw_kb_import_fn_t)(id, SEL, id, NSError *__autoreleasing *);
static rw_kb_import_fn_t orig_kb_import = NULL;
static rw_kb_import_fn_t orig_kb_import_legacy = NULL;

static BOOL
rw_kb_import_common(rw_kb_import_fn_t orig_fn, id self, SEL _cmd, id data, NSError *__autoreleasing *error)
{
	if (orig_fn == NULL) {
		return NO;
	}
	if (t_in_kb_import > 0) {
		return orig_fn(self, _cmd, data, error);
	}
	NSString *baseStr = rw_anisette_configured_url();
	bool loopback = (baseStr != nil && rw_anisette_is_loopback_url(baseStr.UTF8String));
	bool can_probe = rw_fp_can_probe_native();
	if (!rw_store_kb_should_call_orig(can_probe)) {
		if (loopback &&
		    [data isKindOfClass:[NSData class]] && [(NSData *)data length] > 0) {
			if (error != NULL) *error = nil;
			return YES;
		}
		if (error != NULL) {
			*error = [NSError errorWithDomain:@"AMSErrorDomain"
			                             code:505
			                         userInfo:@{ NSLocalizedDescriptionKey: @"FairPlay keybag unavailable" }];
		}
		return NO;
	}
	NSError *origErr = nil;
	t_in_kb_import++;
	BOOL ok = orig_fn(self, _cmd, data, &origErr);
	t_in_kb_import--;
	if (ok) {
		rw_cb_ok(&g_fp_cb_mu, &g_fp_native_cb);
		if (error != NULL) *error = origErr;
		return YES;
	}
	rw_fp_cb_record_fail();
	if (loopback &&
	    [data isKindOfClass:[NSData class]] && [(NSData *)data length] > 0) {
		static int logged = 0;
		if (__atomic_fetch_add(&logged, 1, __ATOMIC_RELAXED) < 4) {
			rw_log("redwood_store[%s]: AMSKeybag importKeybag accepted (%lu B)\n",
			    g_proc, (unsigned long)[(NSData *)data length]);
		}
		if (error != NULL) *error = nil;
		return YES;
	}
	if (error != NULL) *error = origErr;
	return NO;
}

static BOOL hook_kb_import(id self, SEL _cmd, id data, NSError *__autoreleasing *error) {
	return rw_kb_import_common(orig_kb_import, self, _cmd, data, error);
}
static BOOL hook_kb_import_legacy(id self, SEL _cmd, id data, NSError *__autoreleasing *error) {
	return rw_kb_import_common(orig_kb_import_legacy, self, _cmd, data, error);
}

#define RW_AKD_GSA_DIAG_LOG_PATH "/private/var/tmp/akd_gsa_diag.log"
#define RW_AKD_GSA_DIAG_MAX_BYTES 131072LL
#define RW_AKD_GSA_DIAG_MAX_LINES 1024u

static pthread_mutex_t g_gsa_id_mu = PTHREAD_MUTEX_INITIALIZER;
static NSString *g_gsa_cached_ci = nil;
static NSString *g_gsa_cached_did = nil;
static NSString *g_gsa_cached_lu = nil;
static pthread_mutex_t g_gsa_diag_mu = PTHREAD_MUTEX_INITIALIZER;
static uint32_t g_gsa_diag_lines = 0;

static void
rw_gsa_diag_write_line(const char *line, size_t wlen)
{
	if (line == NULL || wlen == 0u) {
		return;
	}
	pthread_mutex_lock(&g_gsa_diag_mu);
	int fd = rw_open_retry(RW_AKD_GSA_DIAG_LOG_PATH,
	    O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK, 0644);
	if (fd >= 0) {
		struct stat st;
		if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) {
			/* Ensure root daemons (e.g. com.apple.sbd) creating the log first don't lock out mobile (501). */
			if (geteuid() == 0 && st.st_uid == 0) {
				(void)fchown(fd, 501, 501);
			}
			if (st.st_size < RW_AKD_GSA_DIAG_MAX_BYTES) {
				ssize_t wr = write(fd, line, wlen);
				(void)wr;
			}
		}
		close(fd);
	}
	pthread_mutex_unlock(&g_gsa_diag_mu);
}

static void
rw_gsa_diag_append(const char *hook_name, const char *url_cstr, const char *op_cstr,
    int has_cpd, int aligned)
{
	if (!(g_is_akd || g_is_appstore || rw_proc_wants_icloud_identity_align(g_proc))) {
		return;
	}
	if (__atomic_fetch_add(&g_gsa_diag_lines, 1, __ATOMIC_RELAXED) >= RW_AKD_GSA_DIAG_MAX_LINES) {
		return;
	}
	char spath[104];
	rw_gsa_format_safe_path(url_cstr, spath, sizeof(spath));
	char line[256];
	int n = snprintf(line, sizeof(line), "[%s] %s path=%s op=%s cpd=%d aligned=%d\n",
	    g_proc, hook_name != NULL ? hook_name : "gsa",
	    spath[0] != '\0' ? spath : "none",
	    rw_gsa_safe_op_name(op_cstr), has_cpd, aligned);
	if (n <= 0) {
		return;
	}
	size_t wlen = (size_t)n >= sizeof(line) ? (sizeof(line) - 1u) : (size_t)n;
	if (g_is_appstore) {
		rw_store_auth_diag_append(line, wlen);
		return;
	}
	rw_gsa_diag_write_line(line, wlen);
}

static void
rw_aa_login_diag_append(const char *tag, const char *ep, long http_st, long plist_st, int nac_flag)
{
	if (!rw_proc_wants_nac_signer_hooks(g_proc)) {
		return;
	}
	if (__atomic_fetch_add(&g_gsa_diag_lines, 1, __ATOMIC_RELAXED) >= RW_AKD_GSA_DIAG_MAX_LINES) {
		return;
	}
	char line[256];
	int n = snprintf(line, sizeof(line), "[%s] %s ep=%s http=%ld status=%ld nac=%d\n",
	    g_proc, tag != NULL ? tag : "aa_login",
	    ep != NULL ? ep : "none", http_st, plist_st, nac_flag);
	if (n <= 0) {
		return;
	}
	size_t wlen = (size_t)n >= sizeof(line) ? (sizeof(line) - 1u) : (size_t)n;
	rw_gsa_diag_write_line(line, wlen);
}

static void
rw_aa_delegates_diag_append(long http_st, long plist_st, int mobileme_ok)
{
	if (!rw_proc_wants_aa_login_delegates_align(g_proc)) {
		return;
	}
	if (__atomic_fetch_add(&g_gsa_diag_lines, 1, __ATOMIC_RELAXED) >= RW_AKD_GSA_DIAG_MAX_LINES) {
		return;
	}
	char line[256];
	int n = snprintf(line, sizeof(line),
	    "[%s] AALoginDelegatesResp ep=loginDelegates http=%ld status=%ld mobileme_ok=%d\n",
	    g_proc, http_st, plist_st, mobileme_ok);
	if (n <= 0) {
		return;
	}
	size_t wlen = (size_t)n >= sizeof(line) ? (sizeof(line) - 1u) : (size_t)n;
	rw_gsa_diag_write_line(line, wlen);
}

static void
rw_aa_raw_diag_append(const char *tag, const char *body)
{
	if (!rw_proc_wants_aa_login_delegates_align(g_proc) || body == NULL) {
		return;
	}
	if (__atomic_fetch_add(&g_gsa_diag_lines, 1, __ATOMIC_RELAXED) >= RW_AKD_GSA_DIAG_MAX_LINES) {
		return;
	}
	char line[384];
	int n = snprintf(line, sizeof(line), "[%s] %s %s\n",
	    g_proc, tag != NULL ? tag : "AADiag", body);
	if (n <= 0) {
		return;
	}
	size_t wlen = (size_t)n >= sizeof(line) ? (sizeof(line) - 1u) : (size_t)n;
	rw_gsa_diag_write_line(line, wlen);
}

static bool
rw_get_cached_gsa_identity(NSString *__autoreleasing *ciOut, NSString *__autoreleasing *didOut,
    NSString *__autoreleasing *luOut)
{
	int64_t now_ms = rw_monotonic_ms();
	int64_t cached_ts = __atomic_load_n(&g_gsa_id_cache_ts_ms, __ATOMIC_ACQUIRE);
	if (cached_ts > 0LL && (now_ms - cached_ts) >= 0LL && (now_ms - cached_ts) < 60000LL) {
		pthread_mutex_lock(&g_gsa_id_mu);
		NSString *ci = g_gsa_cached_ci;
		NSString *did = g_gsa_cached_did;
		NSString *lu = g_gsa_cached_lu;
		pthread_mutex_unlock(&g_gsa_id_mu);
		if (ci.length > 0 && did.length > 0) {
			if (ciOut != NULL) *ciOut = ci;
			if (didOut != NULL) *didOut = did;
			if (luOut != NULL) *luOut = lu;
			return true;
		}
	}
	NSDictionary *hdrs = rw_fetch_anisette_headers_ex(true);
	id ciObj = hdrs[@"X-Redwood-GSA-Client-Info"];
	id didObj = hdrs[@"X-Redwood-GSA-Device-Id"];
	id luObj = hdrs[@"X-Apple-I-MD-LU"];
	if (![ciObj isKindOfClass:[NSString class]] || [(NSString *)ciObj length] == 0 ||
	    ![didObj isKindOfClass:[NSString class]] || [(NSString *)didObj length] == 0) {
		return false;
	}
	NSString *ciStr = [(NSString *)ciObj copy];
	NSString *didStr = [(NSString *)didObj copy];
	NSString *luStr = ([luObj isKindOfClass:[NSString class]] && [(NSString *)luObj length] > 0)
	    ? [(NSString *)luObj copy] : nil;
	pthread_mutex_lock(&g_gsa_id_mu);
	g_gsa_cached_ci = ciStr;
	g_gsa_cached_did = didStr;
	g_gsa_cached_lu = luStr;
	pthread_mutex_unlock(&g_gsa_id_mu);
	__atomic_store_n(&g_gsa_id_cache_ts_ms, now_ms, __ATOMIC_RELEASE);
	if (ciOut != NULL) *ciOut = ciStr;
	if (didOut != NULL) *didOut = didStr;
	if (luOut != NULL) *luOut = luStr;
	return true;
}

static bool
rw_url_wants_aligned_identity(const char *url)
{
	if (url == NULL || url[0] == '\0') {
		return false;
	}
	if (rw_url_is_gsa_host(url)) {
		return true;
	}
	return rw_proc_wants_icloud_identity_align(g_proc) &&
	       rw_url_is_icloud_host_for_proc(g_proc, url);
}

static uint32_t g_icloud_align_log_cnt = 0u;

static void
rw_apply_gsa_identity_to_mreq(NSMutableURLRequest *mreq, NSDictionary *hdrs, const char *hook_name)
{
	if (mreq == nil) {
		return;
	}
	NSString *reqUrlStr = mreq.URL.absoluteString;
	if (reqUrlStr == nil || !rw_url_wants_aligned_identity(reqUrlStr.UTF8String)) {
		return;
	}
	bool isIcloud = rw_url_is_icloud_host_for_proc(g_proc, reqUrlStr.UTF8String);
	NSString *gsaCi = nil;
	NSString *gsaDevId = nil;
	NSString *gsaLu = nil;
	if (hdrs != nil) {
		id ciObj = hdrs[@"X-Redwood-GSA-Client-Info"];
		id didObj = hdrs[@"X-Redwood-GSA-Device-Id"];
		id luObj = hdrs[@"X-Apple-I-MD-LU"];
		if ([ciObj isKindOfClass:[NSString class]] && [(NSString *)ciObj length] > 0) {
			gsaCi = (NSString *)ciObj;
		}
		if ([didObj isKindOfClass:[NSString class]] && [(NSString *)didObj length] > 0) {
			gsaDevId = (NSString *)didObj;
		}
		if ([luObj isKindOfClass:[NSString class]] && [(NSString *)luObj length] > 0) {
			gsaLu = (NSString *)luObj;
		}
	}
	if (gsaCi == nil || gsaDevId == nil) {
		(void)rw_get_cached_gsa_identity(&gsaCi, &gsaDevId, &gsaLu);
	}
	if (gsaCi.length > 0 && gsaDevId.length > 0) {
		[mreq setValue:gsaCi forHTTPHeaderField:@"X-MMe-Client-Info"];
		[mreq setValue:gsaDevId forHTTPHeaderField:@"X-Mme-Device-Id"];
		[mreq setValue:gsaDevId forHTTPHeaderField:@"X-Apple-I-Provisioning-Device-Id"];
		if (isIcloud) {
			[mreq setValue:gsaDevId forHTTPHeaderField:@"Device-UDID"];
			[mreq setValue:gsaDevId forHTTPHeaderField:@"X-Apple-Device-Id"];
			if ([mreq valueForHTTPHeaderField:@"X-Client-UDID"] != nil) {
				[mreq setValue:gsaDevId forHTTPHeaderField:@"X-Client-UDID"];
			}
			if ([mreq valueForHTTPHeaderField:@"X-Apple-Client-Info"] != nil) {
				[mreq setValue:gsaCi forHTTPHeaderField:@"X-Apple-Client-Info"];
			}
		}
		if (gsaLu.length > 0) {
			[mreq setValue:gsaLu forHTTPHeaderField:@"X-Apple-I-MD-LU"];
		}
		if (!isIcloud || __atomic_fetch_add(&g_icloud_align_log_cnt, 1u, __ATOMIC_RELAXED) < 20u) {
			rw_gsa_diag_append(hook_name, reqUrlStr.UTF8String, NULL, 0, 1);
		}
	}
}

/* NSMutableURLRequest (AuthKit) -ak_addAnisetteHeaders: injects paired MD/MD-M/RINFO/LU/SRL/Client-Info */
static void (*orig_ak_add_anisette_hdrs)(id, SEL);
static void
hook_ak_add_anisette_hdrs(id self, SEL _cmd)
{
	if (rw_anisette_configured_url() != nil && [self isKindOfClass:[NSMutableURLRequest class]]) {
		NSMutableURLRequest *mreq = (NSMutableURLRequest *)self;
		NSString *reqUrlStr = mreq.URL.absoluteString;
		bool wantAlign = (reqUrlStr != nil && rw_url_wants_aligned_identity(reqUrlStr.UTF8String));
		NSDictionary *hdrs = rw_fetch_anisette_headers_ex(wantAlign);
		if (hdrs != nil) {
			for (NSString *k in hdrs) {
				if (![k isKindOfClass:[NSString class]] || rw_hdr_is_redwood_internal(k.UTF8String)) {
					continue;
				}
				id v = hdrs[k];
				if ([v isKindOfClass:[NSString class]] && [(NSString *)v length] > 0) {
					[mreq setValue:(NSString *)v forHTTPHeaderField:k];
				}
			}
			if (wantAlign) {
				rw_apply_gsa_identity_to_mreq(mreq, hdrs, "ak_addAnisette");
			}
			return;
		}
	}
	if (orig_ak_add_anisette_hdrs != NULL) {
		orig_ak_add_anisette_hdrs(self, _cmd);
	}
}

/*
 * NSMutableURLRequest (AuthKit) GSA/iCloud identity alignment hooks for
 * AKAppleIDServerResourceLoadDelegate & iCloudQuota (p158-quota.icloud.com).
 * Strictly no-op on AppStore / appstored / non-iCloud hosts.
 */
static void (*orig_ak_add_attest_hdrs)(id, SEL);
static void
hook_ak_add_attest_hdrs(id self, SEL _cmd)
{
	if (orig_ak_add_attest_hdrs != NULL) {
		orig_ak_add_attest_hdrs(self, _cmd);
	}
	if (rw_anisette_configured_url() != nil && [self isKindOfClass:[NSMutableURLRequest class]]) {
		NSMutableURLRequest *mreq = (NSMutableURLRequest *)self;
		NSString *reqUrlStr = mreq.URL.absoluteString;
		if (reqUrlStr != nil && rw_url_wants_aligned_identity(reqUrlStr.UTF8String)) {
			NSDictionary *hdrs = rw_fetch_anisette_headers_ex(true);
			if (hdrs != nil) {
				static NSString *const kAttAniKeys[] = {
					@"X-Apple-I-MD", @"X-Apple-I-MD-M",
					@"X-Apple-I-MD-RINFO", @"X-Apple-I-MD-LU",
				};
				for (size_t i = 0; i < sizeof(kAttAniKeys) / sizeof(kAttAniKeys[0]); i++) {
					id v = hdrs[kAttAniKeys[i]];
					if ([v isKindOfClass:[NSString class]] && [(NSString *)v length] > 0) {
						[mreq setValue:(NSString *)v forHTTPHeaderField:kAttAniKeys[i]];
					}
				}
				rw_apply_gsa_identity_to_mreq(mreq, hdrs, "ak_addAttest");
			}
		}
	}
}

static void (*orig_ak_add_client_info_hdr)(id, SEL);
static void
hook_ak_add_client_info_hdr(id self, SEL _cmd)
{
	if (orig_ak_add_client_info_hdr != NULL) {
		orig_ak_add_client_info_hdr(self, _cmd);
	}
	if (rw_anisette_configured_url() != nil && [self isKindOfClass:[NSMutableURLRequest class]]) {
		NSMutableURLRequest *mreq = (NSMutableURLRequest *)self;
		NSString *reqUrlStr = mreq.URL.absoluteString;
		if (reqUrlStr != nil && rw_url_wants_aligned_identity(reqUrlStr.UTF8String)) {
			NSString *gsaCi = nil;
			if (rw_get_cached_gsa_identity(&gsaCi, NULL, NULL) && gsaCi.length > 0) {
				bool isIcloud = rw_url_is_icloud_host_for_proc(g_proc, reqUrlStr.UTF8String);
				[mreq setValue:gsaCi forHTTPHeaderField:@"X-MMe-Client-Info"];
				if (isIcloud && [mreq valueForHTTPHeaderField:@"X-Apple-Client-Info"] != nil) {
					[mreq setValue:gsaCi forHTTPHeaderField:@"X-Apple-Client-Info"];
				}
				if (!isIcloud ||
				    __atomic_fetch_add(&g_icloud_align_log_cnt, 1u, __ATOMIC_RELAXED) < 20u) {
					rw_gsa_diag_append("ak_addClientInfo", reqUrlStr.UTF8String, NULL, 0, 1);
				}
			}
		}
	}
}

static void (*orig_ak_add_device_udid_hdr)(id, SEL);
static void
hook_ak_add_device_udid_hdr(id self, SEL _cmd)
{
	if (orig_ak_add_device_udid_hdr != NULL) {
		orig_ak_add_device_udid_hdr(self, _cmd);
	}
	if (rw_anisette_configured_url() != nil && [self isKindOfClass:[NSMutableURLRequest class]]) {
		NSMutableURLRequest *mreq = (NSMutableURLRequest *)self;
		NSString *reqUrlStr = mreq.URL.absoluteString;
		if (reqUrlStr != nil && rw_url_wants_aligned_identity(reqUrlStr.UTF8String)) {
			rw_apply_gsa_identity_to_mreq(mreq, nil, "ak_addDeviceUDID");
		}
	}
}

static void (*orig_ak_add_prov_udid_hdr)(id, SEL);
static void
hook_ak_add_prov_udid_hdr(id self, SEL _cmd)
{
	if (orig_ak_add_prov_udid_hdr != NULL) {
		orig_ak_add_prov_udid_hdr(self, _cmd);
	}
	if (rw_anisette_configured_url() != nil && [self isKindOfClass:[NSMutableURLRequest class]]) {
		NSMutableURLRequest *mreq = (NSMutableURLRequest *)self;
		NSString *reqUrlStr = mreq.URL.absoluteString;
		if (reqUrlStr != nil && rw_url_wants_aligned_identity(reqUrlStr.UTF8String)) {
			NSString *gsaDevId = nil;
			if (rw_get_cached_gsa_identity(NULL, &gsaDevId, NULL) && gsaDevId.length > 0) {
				[mreq setValue:gsaDevId forHTTPHeaderField:@"X-Apple-I-Provisioning-Device-Id"];
				if (!rw_url_is_icloud_host_for_proc(g_proc, reqUrlStr.UTF8String) ||
				    __atomic_fetch_add(&g_icloud_align_log_cnt, 1u, __ATOMIC_RELAXED) < 20u) {
					rw_gsa_diag_append("ak_addProvUDID", reqUrlStr.UTF8String, NULL, 0, 1);
				}
			}
		}
	}
}

static void
rw_dict_set_key_ci(NSMutableDictionary *dict, NSString *key, id val)
{
	if (dict == nil || key == nil) {
		return;
	}
	NSMutableArray<NSString *> *dups = nil;
	for (id ek in dict) {
		if ([ek isKindOfClass:[NSString class]] &&
		    [(NSString *)ek caseInsensitiveCompare:key] == NSOrderedSame &&
		    ![(NSString *)ek isEqualToString:key]) {
			if (dups == nil) {
				dups = [NSMutableArray arrayWithCapacity:2];
			}
			[dups addObject:(NSString *)ek];
		}
	}
	for (NSString *dk in dups) {
		[dict removeObjectForKey:dk];
	}
	if (val != nil) {
		dict[key] = val;
	}
}

/*
 * AppleIDAuthSupport.framework AIASSession GsService2 identity alignment (strictly akd-only).
 * 23G90 akd sends SRP init/complete requests through -[AIASSession requestWithURL:data:clientInfo:...]
 * to https://gsa.apple.com/grandslam/GsService2. Apple GSA enforces that both HTTP headers
 * (X-MMe-Client-Info, X-Mme-Device-Id) and Request.cpd match the ADI provisioning identity from
 * redwood_anisetted (otherwise returning ec=-22410 or ec=-80044). Scoped strictly to g_is_akd +
 * gsa.apple.com/grandslam/... so AppStore/appstored/setup.icloud.com preserve native iOS headers.
 */
static id (*orig_aias_req_with_url)(id, SEL, id, id, id, id, id, id, id, id);
static _Thread_local int t_in_aias_hook = 0;
static uint32_t g_aias_gsa_log_cnt = 0;
static pthread_mutex_t g_aias_loop_mu = PTHREAD_MUTEX_INITIALIZER;
static rw_gsa_aias_loop_tracker_t g_aias_loop_tr;

static id
hook_aias_request_with_url(id self, SEL _cmd, id url, id data, id clientInfo,
    id proxiedClientInfo, id companionClientInfo, id teamId, id clientId, id additionalHeaders)
{
	id (*orig_fn)(id, SEL, id, id, id, id, id, id, id, id) =
	    __atomic_load_n(&orig_aias_req_with_url, __ATOMIC_ACQUIRE);
	id effData = data;
	id effClientInfo = clientInfo;
	id effAddHdrs = additionalHeaders;

	if (t_in_aias_hook == 0 && g_is_akd && rw_anisette_configured_url() != nil &&
	    [url isKindOfClass:[NSURL class]]) {
		NSString *urlStr = [(NSURL *)url absoluteString];
		if (urlStr != nil && rw_url_is_gsa_host(urlStr.UTF8String)) {
			t_in_aias_hook++;
			const char *opCstr = NULL;
			if ([data isKindOfClass:[NSDictionary class]]) {
				id oObj = [(NSDictionary *)data objectForKey:@"o"];
				if ([oObj isKindOfClass:[NSString class]]) {
					opCstr = [(NSString *)oObj UTF8String];
				}
			}
			rw_gsa_aias_loop_action_t loopAct = RW_AIAS_LOOP_ALLOW;
			uint32_t loopCnt = 0u;
			pthread_mutex_lock(&g_aias_loop_mu);
			loopAct = rw_gsa_aias_loop_decide(&g_aias_loop_tr, opCstr, rw_monotonic_ms(), 20000LL);
			loopCnt = g_aias_loop_tr.count;
			pthread_mutex_unlock(&g_aias_loop_mu);
			if (loopAct == RW_AIAS_LOOP_REPROVISION) {
				rw_log("redwood_store[%s]: gsa_req loop detected (op=%s cnt=%u) -> triggering /reprovision\n",
				    g_proc, rw_gsa_safe_op_name(opCstr), loopCnt);
				(void)rw_trigger_anisette_reprovision("aias_gsa_loop");
			} else if (loopAct == RW_AIAS_LOOP_STUCK && (loopCnt % 5u) == 0u) {
				char sp[104];
				rw_gsa_format_safe_path(urlStr.UTF8String, sp, sizeof(sp));
				rw_log("redwood_store[%s]: gsa_req STUCK loop op=%s cnt=%u path=%s\n",
				    g_proc, rw_gsa_safe_op_name(opCstr), loopCnt, sp[0] ? sp : "none");
			}
			NSDictionary *hdrs = rw_fetch_anisette_headers_ex(true);
			id gsaCi = hdrs[@"X-Redwood-GSA-Client-Info"];
			id gsaDevId = hdrs[@"X-Redwood-GSA-Device-Id"];
			if ([gsaCi isKindOfClass:[NSString class]] && [(NSString *)gsaCi length] > 0 &&
			    [gsaDevId isKindOfClass:[NSString class]] && [(NSString *)gsaDevId length] > 0) {
				effClientInfo = gsaCi;

				NSMutableDictionary *mHdrs = [additionalHeaders isKindOfClass:[NSDictionary class]]
				    ? [(NSDictionary *)additionalHeaders mutableCopy]
				    : [NSMutableDictionary dictionaryWithCapacity:8];
				rw_dict_set_key_ci(mHdrs, @"X-MMe-Client-Info", gsaCi);
				rw_dict_set_key_ci(mHdrs, @"X-Mme-Device-Id", gsaDevId);
				if (mHdrs[@"X-Apple-I-Provisioning-Device-Id"] != nil) {
					rw_dict_set_key_ci(mHdrs, @"X-Apple-I-Provisioning-Device-Id", gsaDevId);
				}
				static NSString *const kGsaAniKeys[] = {
					@"X-Apple-I-MD", @"X-Apple-I-MD-M",
					@"X-Apple-I-MD-RINFO", @"X-Apple-I-MD-LU",
				};
				for (size_t i = 0; i < sizeof(kGsaAniKeys) / sizeof(kGsaAniKeys[0]); i++) {
					id v = hdrs[kGsaAniKeys[i]];
					if ([v isKindOfClass:[NSString class]] && [(NSString *)v length] > 0) {
						rw_dict_set_key_ci(mHdrs, kGsaAniKeys[i], v);
					}
				}
				effAddHdrs = [mHdrs copy];

				bool hasCpd = false;
				if ([data isKindOfClass:[NSDictionary class]]) {
					NSDictionary *dataDict = (NSDictionary *)data;
					id cpdObj = dataDict[@"cpd"];
					if ([cpdObj isKindOfClass:[NSDictionary class]]) {
						hasCpd = true;
						NSMutableDictionary *mData = [dataDict mutableCopy];
						NSMutableDictionary *mCpd = [(NSDictionary *)cpdObj mutableCopy];
						rw_dict_set_key_ci(mCpd, @"X-Mme-Device-Id", gsaDevId);
						if (mCpd[@"X-MMe-Client-Info"] != nil) {
							rw_dict_set_key_ci(mCpd, @"X-MMe-Client-Info", gsaCi);
						}
						if (mCpd[@"X-Apple-I-Provisioning-Device-Id"] != nil) {
							rw_dict_set_key_ci(mCpd, @"X-Apple-I-Provisioning-Device-Id", gsaDevId);
						}
						for (size_t i = 0; i < sizeof(kGsaAniKeys) / sizeof(kGsaAniKeys[0]); i++) {
							NSString *k = kGsaAniKeys[i];
							id v = hdrs[k];
							if (![v isKindOfClass:[NSString class]] || [(NSString *)v length] == 0) {
								continue;
							}
							if ([k isEqualToString:@"X-Apple-I-MD-RINFO"] &&
							    [mCpd[k] isKindOfClass:[NSNumber class]]) {
								uint64_t rv = rw_anisette_parse_rinfo([(NSString *)v UTF8String]);
								rw_dict_set_key_ci(mCpd, k, @(rv));
							} else {
								rw_dict_set_key_ci(mCpd, k, v);
							}
						}
						mData[@"cpd"] = [mCpd copy];
						effData = [mData copy];
					}
				}
				rw_gsa_diag_append("AIASSession", urlStr.UTF8String, opCstr, hasCpd ? 1 : 0, 1);
				uint32_t seq = __atomic_fetch_add(&g_aias_gsa_log_cnt, 1u, __ATOMIC_RELAXED) + 1u;
				if (seq <= 24u || (seq % 10u) == 0u) {
					char sp[104];
					rw_gsa_format_safe_path(urlStr.UTF8String, sp, sizeof(sp));
					rw_log("redwood_store[%s]: gsa_req seq=%u op=%s path=%s cpd=%d aligned=1\n",
					    g_proc, seq, rw_gsa_safe_op_name(opCstr), sp[0] ? sp : "none", hasCpd ? 1 : 0);
				}
			} else {
				rw_gsa_diag_append("AIASSession", urlStr.UTF8String, opCstr, 0, 0);
				uint32_t seq = __atomic_fetch_add(&g_aias_gsa_log_cnt, 1u, __ATOMIC_RELAXED) + 1u;
				if (seq <= 24u || (seq % 10u) == 0u) {
					char sp[104];
					rw_gsa_format_safe_path(urlStr.UTF8String, sp, sizeof(sp));
					rw_log("redwood_store[%s]: gsa_req seq=%u op=%s path=%s cpd=0 aligned=0\n",
					    g_proc, seq, rw_gsa_safe_op_name(opCstr), sp[0] ? sp : "none");
				}
			}
			t_in_aias_hook--;
		}
	}
	return orig_fn != NULL
	    ? orig_fn(self, _cmd, url, effData, effClientInfo, proxiedClientInfo,
	          companionClientInfo, teamId, clientId, effAddHdrs)
	    : nil;
}

/*
 * Zero-PII GsService2 response telemetry (strictly akd-only):
 * Captures HTTP status, X-Apple-I-MD-Action / X-Apple-I-MD-Data headers, and
 * Response.Status protocol fields (hsc, ec, sec, au, a, sim/spd/m2/tok presence, em)
 * without ever logging credentials, Apple IDs, cookies, or raw token values.
 */
static pthread_mutex_t g_gsa_resp_mu = PTHREAD_MUTEX_INITIALIZER;
static NSMutableDictionary *g_gsa_resp_tasks = nil;
static uint32_t g_gsa_resp_seq = 0u;
static _Thread_local int t_in_gsa_plist = 0;

static void
rw_gsa_obj_to_token(id obj, char *out, size_t cap, bool allow_space)
{
	if ([obj isKindOfClass:[NSString class]]) {
		rw_auth_sanitize_diag_str([(NSString *)obj UTF8String], out, cap, allow_space);
	} else if ([obj isKindOfClass:[NSNumber class]]) {
		char tmp[32];
		snprintf(tmp, sizeof(tmp), "%lld", [(NSNumber *)obj longLongValue]);
		rw_auth_sanitize_diag_str(tmp, out, cap, false);
	} else {
		rw_auth_sanitize_diag_str(NULL, out, cap, false);
	}
}

static void
rw_gsa_log_plist_dict(const char *srcTag, const char *pathStr, long httpStatus,
    const char *mdAct, int mdData, NSDictionary *plist, NSError *taskErr)
{
	NSDictionary *resp = nil;
	NSDictionary *st = nil;
	if ([plist isKindOfClass:[NSDictionary class]]) {
		id r = plist[@"Response"];
		if ([r isKindOfClass:[NSDictionary class]]) {
			resp = (NSDictionary *)r;
			id s = resp[@"Status"];
			if ([s isKindOfClass:[NSDictionary class]]) {
				st = (NSDictionary *)s;
			}
		} else {
			id s = plist[@"Status"];
			if ([s isKindOfClass:[NSDictionary class]]) {
				resp = plist;
				st = (NSDictionary *)s;
			}
		}
	}
	if (st == nil && taskErr == nil && httpStatus <= 0L) {
		return;
	}
	uint32_t seq = __atomic_fetch_add(&g_gsa_resp_seq, 1u, __ATOMIC_RELAXED) + 1u;
	if (seq > 40u && (seq % 10u) != 0u) {
		return;
	}
	char hsc[16], ec[20], sec[20], au[36], act[24], rsh[16], em[96];
	rw_gsa_obj_to_token(st[@"hsc"], hsc, sizeof(hsc), false);
	rw_gsa_obj_to_token(st[@"ec"], ec, sizeof(ec), false);
	rw_gsa_obj_to_token(st[@"sec"], sec, sizeof(sec), false);
	rw_gsa_obj_to_token(st[@"au"], au, sizeof(au), false);
	rw_gsa_obj_to_token(st[@"a"] ?: resp[@"a"], act, sizeof(act), false);
	rw_gsa_obj_to_token(st[@"rsh"], rsh, sizeof(rsh), false);
	rw_gsa_obj_to_token(st[@"em"], em, sizeof(em), true);

	int hasSim = (resp[@"sim"] != nil || resp[@"SIMData"] != nil || st[@"sim"] != nil) ? 1 : 0;
	int hasSpd = (resp[@"spd"] != nil) ? 1 : 0;
	int hasM2 = (resp[@"M2"] != nil) ? 1 : 0;
	int hasTok = (resp[@"t"] != nil) ? 1 : 0;
	char errDom[40];
	long errCode = 0L;
	if (taskErr != nil) {
		rw_gsa_sanitize_token(taskErr.domain.UTF8String, errDom, sizeof(errDom), false);
		errCode = (long)taskErr.code;
	} else {
		rw_gsa_sanitize_token(NULL, errDom, sizeof(errDom), false);
	}
	rw_log("redwood_store[%s]: gsa_resp(%s) seq=%u path=%s http=%ld md_act=%s md_data=%d "
	       "hsc=%s ec=%s sec=%s au=%s act=%s rsh=%s sim=%d spd=%d m2=%d tok=%d err=%s:%ld em=%s\n",
	    g_proc, srcTag != NULL ? srcTag : "gsa", seq,
	    (pathStr != NULL && pathStr[0] != '\0') ? pathStr : "none",
	    httpStatus,
	    (mdAct != NULL && mdAct[0] != '\0') ? mdAct : "none",
	    mdData, hsc, ec, sec, au, act, rsh, hasSim, hasSpd, hasM2, hasTok, errDom, errCode, em);
}

static void (*orig_aias_did_recv_resp)(id, SEL, id, id, id, void (^)(NSURLSessionResponseDisposition));
static void
hook_aias_did_recv_resp(id self, SEL _cmd, id session, id dataTask, id response,
    void (^completionHandler)(NSURLSessionResponseDisposition))
{
	if (g_is_akd && dataTask != nil && [response isKindOfClass:[NSHTTPURLResponse class]]) {
		NSHTTPURLResponse *hr = (NSHTTPURLResponse *)response;
		NSString *uStr = hr.URL.absoluteString;
		if (uStr != nil && rw_url_is_gsa_host(uStr.UTF8String)) {
			char sp[104];
			rw_gsa_format_safe_path(uStr.UTF8String, sp, sizeof(sp));
			NSDictionary *ah = hr.allHeaderFields;
			NSString *mdActObj = nil;
			BOOL hasMdData = NO;
			for (id k in ah) {
				if (![k isKindOfClass:[NSString class]]) continue;
				NSString *ks = (NSString *)k;
				if ([ks caseInsensitiveCompare:@"X-Apple-I-MD-Action"] == NSOrderedSame &&
				    [ah[k] isKindOfClass:[NSString class]]) {
					mdActObj = (NSString *)ah[k];
				} else if ([ks caseInsensitiveCompare:@"X-Apple-I-MD-Data"] == NSOrderedSame) {
					hasMdData = YES;
				}
			}
			NSNumber *key = @((uintptr_t)(__bridge void *)dataTask);
			pthread_mutex_lock(&g_gsa_resp_mu);
			if (g_gsa_resp_tasks == nil) {
				g_gsa_resp_tasks = [[NSMutableDictionary alloc] initWithCapacity:16];
			}
			if (g_gsa_resp_tasks.count > 32) {
				[g_gsa_resp_tasks removeAllObjects];
			}
			g_gsa_resp_tasks[key] = [@{
				@"path": [NSString stringWithUTF8String:sp[0] ? sp : "none"],
				@"http": @((long)hr.statusCode),
				@"md_act": mdActObj ?: @"none",
				@"md_data": @(hasMdData ? 1 : 0),
				@"buf": [NSMutableData dataWithCapacity:1024],
			} mutableCopy];
			pthread_mutex_unlock(&g_gsa_resp_mu);
		}
	}
	if (orig_aias_did_recv_resp != NULL) {
		orig_aias_did_recv_resp(self, _cmd, session, dataTask, response, completionHandler);
	}
}

static void (*orig_aias_did_recv_data)(id, SEL, id, id, id);
static void
hook_aias_did_recv_data(id self, SEL _cmd, id session, id dataTask, id data)
{
	if (g_is_akd && dataTask != nil && [data isKindOfClass:[NSData class]]) {
		NSNumber *key = @((uintptr_t)(__bridge void *)dataTask);
		pthread_mutex_lock(&g_gsa_resp_mu);
		NSMutableDictionary *entry = g_gsa_resp_tasks[key];
		NSMutableData *buf = entry[@"buf"];
		if (buf != nil && buf.length < 65536u) {
			NSData *d = (NSData *)data;
			NSUInteger avail = 65536u - buf.length;
			NSUInteger take = d.length < avail ? d.length : avail;
			if (take > 0u) {
				[buf appendBytes:d.bytes length:take];
			}
		}
		pthread_mutex_unlock(&g_gsa_resp_mu);
	}
	if (orig_aias_did_recv_data != NULL) {
		orig_aias_did_recv_data(self, _cmd, session, dataTask, data);
	}
}

static void (*orig_aias_did_complete)(id, SEL, id, id, id);
static void
hook_aias_did_complete(id self, SEL _cmd, id session, id task, id error)
{
	if (g_is_akd && task != nil) {
		NSNumber *key = @((uintptr_t)(__bridge void *)task);
		NSMutableDictionary *entry = nil;
		pthread_mutex_lock(&g_gsa_resp_mu);
		entry = g_gsa_resp_tasks[key];
		if (entry != nil) {
			[g_gsa_resp_tasks removeObjectForKey:key];
		}
		pthread_mutex_unlock(&g_gsa_resp_mu);
		if (entry != nil) {
			NSData *buf = entry[@"buf"];
			NSDictionary *plist = nil;
			if ([buf isKindOfClass:[NSData class]] && buf.length > 0u) {
				t_in_gsa_plist++;
				id parsed = [NSPropertyListSerialization propertyListWithData:buf
				                                                      options:0
				                                                       format:NULL
				                                                        error:NULL];
				t_in_gsa_plist--;
				if ([parsed isKindOfClass:[NSDictionary class]]) {
					plist = (NSDictionary *)parsed;
				}
			}
			char mdActSan[32];
			rw_gsa_obj_to_token(entry[@"md_act"], mdActSan, sizeof(mdActSan), false);
			rw_gsa_log_plist_dict("aias",
			    [entry[@"path"] isKindOfClass:[NSString class]] ? [(NSString *)entry[@"path"] UTF8String] : "none",
			    [entry[@"http"] longValue],
			    mdActSan,
			    [entry[@"md_data"] intValue],
			    plist,
			    [error isKindOfClass:[NSError class]] ? (NSError *)error : nil);
		}
	}
	if (orig_aias_did_complete != NULL) {
		orig_aias_did_complete(self, _cmd, session, task, error);
	}
}

static id (*orig_plist_with_data)(id, SEL, id, NSPropertyListReadOptions, NSPropertyListFormat *, NSError *__autoreleasing *);
static id
hook_plist_with_data(id self, SEL _cmd, id data, NSPropertyListReadOptions opt,
    NSPropertyListFormat *fmt, NSError *__autoreleasing *err)
{
	id res = orig_plist_with_data != NULL ? orig_plist_with_data(self, _cmd, data, opt, fmt, err) : nil;
	if (g_is_akd && t_in_gsa_plist == 0 && [res isKindOfClass:[NSDictionary class]]) {
		NSDictionary *d = (NSDictionary *)res;
		if ([d[@"Response"] isKindOfClass:[NSDictionary class]] &&
		    [((NSDictionary *)d[@"Response"])[@"Status"] isKindOfClass:[NSDictionary class]]) {
			t_in_gsa_plist++;
			rw_gsa_log_plist_dict("plist", "gsa_plist", 0L, "none", 0, d, nil);
			t_in_gsa_plist--;
		}
	}
	return res;
}

/*
 * akd: -[AKAppleIDPushHelperService _publicAPSToken] fast-nil guard.
 * 23G90 akd (0x100195ea4 / sub_1001964d8) calls dispatch_sync(_pushServiceQueue, ...) and
 * waits up to AKTimeout (30s) on _apsTokenSemaphore whenever _apsConnection != nil and
 * [_apsConnection publicToken] == nil. Probe [_apsConnection publicToken] on _pushServiceQueue:
 * if non-nil, pass through 100% to orig (zero regression if APNs works); if nil, return nil
 * immediately (identical return value to post-30s timeout without touching AKTimeout).
 */
static NSData *(*orig_ak_public_aps_token)(id, SEL);
static _Thread_local int t_in_ak_aps_probe = 0;
static uint32_t g_ak_aps_skip_log_cnt = 0;

static NSData *
hook_ak_public_aps_token(id self, SEL _cmd)
{
	if (t_in_ak_aps_probe > 0 || self == nil) {
		return orig_ak_public_aps_token != NULL ? orig_ak_public_aps_token(self, _cmd) : nil;
	}
	Class cls = object_getClass(self);
	Ivar q_ivar = cls != Nil ? class_getInstanceVariable(cls, "_pushServiceQueue") : NULL;
	Ivar conn_ivar = cls != Nil ? class_getInstanceVariable(cls, "_apsConnection") : NULL;
	bool has_ivars = (q_ivar != NULL && conn_ivar != NULL &&
	    ivar_getOffset(q_ivar) > 0 && ivar_getOffset(conn_ivar) > 0);
	if (!has_ivars) {
		return orig_ak_public_aps_token != NULL ? orig_ak_public_aps_token(self, _cmd) : nil;
	}
	id q_obj = object_getIvar(self, q_ivar);
	if (q_obj == nil) {
		return orig_ak_public_aps_token != NULL ? orig_ak_public_aps_token(self, _cmd) : nil;
	}
	dispatch_queue_t q = (dispatch_queue_t)q_obj;
	__block bool has_conn = false;
	__block bool has_tok = false;
	SEL pub_sel = sel_registerName("publicToken");

	t_in_ak_aps_probe++;
	const char *cur_lbl = dispatch_queue_get_label(DISPATCH_CURRENT_QUEUE_LABEL);
	const char *q_lbl = dispatch_queue_get_label(q);
	if (cur_lbl != NULL && q_lbl != NULL && q_lbl[0] != '\0' && strcmp(cur_lbl, q_lbl) == 0) {
		id conn = object_getIvar(self, conn_ivar);
		has_conn = (conn != nil);
		if (conn != nil && [conn respondsToSelector:pub_sel]) {
			NSData *tok = ((NSData *(*)(id, SEL))objc_msgSend)(conn, pub_sel);
			has_tok = (tok != nil);
		}
	} else {
		dispatch_sync(q, ^{
			id conn = object_getIvar(self, conn_ivar);
			has_conn = (conn != nil);
			if (conn != nil && [conn respondsToSelector:pub_sel]) {
				NSData *tok = ((NSData *(*)(id, SEL))objc_msgSend)(conn, pub_sel);
				has_tok = (tok != nil);
			}
		});
	}
	t_in_ak_aps_probe--;

	if (rw_akd_aps_token_decide(false, true, true, has_conn, has_tok) == RW_APS_ACTION_PASSTHROUGH) {
		return orig_ak_public_aps_token != NULL ? orig_ak_public_aps_token(self, _cmd) : nil;
	}
	if (__atomic_fetch_add(&g_ak_aps_skip_log_cnt, 1, __ATOMIC_RELAXED) < 4) {
		rw_log("redwood_store[akd]: _publicAPSToken fast-nil (conn=%d, skip 30s APSTokenPopulate wait)\n",
		    has_conn ? 1 : 0);
	}
	return nil;
}

/*
 * Self-2FA Trusted Device support (clean-room ADIGenerateOTPCode via redwood_anisetted /login_code):
 *   - Active whenever loopback redwood_anisetted is configured and the emergency kill-switch
 *     file /private/var/hakios_sapd/disable_self_2fa is absent.
 *   - Hooks +[AKAppleIDCodeGenerator generateLoginCode:] in akd so BOTH Settings -> Get Verification
 *     Code and incoming APNs cmd=100 Allow/Don't Allow popups generate genuine Apple 6-digit codes.
 *   - Never logs the live 6-digit code value anywhere.
 */
static bool
rw_self_2fa_enabled(void)
{
	NSString *urlStr = rw_anisette_configured_url();
	if (urlStr == nil || urlStr.UTF8String == NULL) {
		return false;
	}
	if (!rw_anisette_is_loopback_url(urlStr.UTF8String)) {
		return false;
	}
	return access(RW_SELF_2FA_DISABLE_PATH, F_OK) != 0;
}

static bool
rw_fetch_login_code(uint32_t *out_code)
{
	if (out_code != NULL) *out_code = 0u;
	if (out_code == NULL || t_in_anisette_fetch > 0) {
		return false;
	}
	NSString *baseStr = rw_anisette_configured_url();
	if (baseStr == nil || baseStr.UTF8String == NULL) {
		return false;
	}
	char epBuf[360];
	if (!rw_ak_login_code_url_build(baseStr.UTF8String, epBuf, sizeof(epBuf))) {
		return false;
	}
	NSString *epStr = [NSString stringWithUTF8String:epBuf];
	if (epStr == nil) {
		return false;
	}

	bool is_main = (pthread_main_np() != 0);
	t_in_anisette_fetch++;
	long status = 0;
	NSData *respData = nil;
	for (int attempt = 0; ; attempt++) {
		status = 0;
		respData = rw_anisette_http_request(@"GET", epStr, nil, nil, 8, 4096u, &status);
		if (!rw_anisette_should_retry_connect_ex(true, status, attempt, is_main)) {
			break;
		}
		usleep(is_main ? 100000 : 200000);
	}
	t_in_anisette_fetch--;

	if (status != 200 || respData == nil || respData.length == 0u) {
		return false;
	}
	id parsed = [NSJSONSerialization JSONObjectWithData:respData options:0 error:nil];
	if (![parsed isKindOfClass:[NSDictionary class]]) {
		return false;
	}
	id codeObj = ((NSDictionary *)parsed)[@"code"];
	if (![codeObj isKindOfClass:[NSNumber class]]) {
		return false;
	}
	int64_t raw = [(NSNumber *)codeObj longLongValue];
	return rw_ak_login_code_validate(raw, out_code);
}

static id (*orig_ak_generate_login_code)(id, SEL, NSError **);
static uint32_t g_ak_codegen_log_cnt = 0;

static id
hook_ak_generate_login_code(id self, SEL _cmd, NSError **errorOut)
{
	if (g_is_akd && rw_self_2fa_enabled()) {
		uint32_t code = 0u;
		if (rw_fetch_login_code(&code)) {
			if (errorOut != NULL) {
				*errorOut = nil;
			}
			if (__atomic_fetch_add(&g_ak_codegen_log_cnt, 1, __ATOMIC_RELAXED) < 16) {
				rw_log("redwood_store[akd]: AKAppleIDCodeGenerator generateLoginCode -> local ADI OK\n");
			}
			rw_gsa_diag_append("login_code", "akd/2fa/generate", "ok", 200, 1);
			return [NSNumber numberWithUnsignedInt:code];
		}
		if (__atomic_fetch_add(&g_ak_codegen_log_cnt, 1, __ATOMIC_RELAXED) < 16) {
			rw_log("redwood_store[akd]: AKAppleIDCodeGenerator local /login_code unavailable, delegating to orig\n");
		}
		rw_gsa_diag_append("login_code", "akd/2fa/generate", "unavailable", 503, 0);
	}
	id (*orig_fn)(id, SEL, NSError **) = __atomic_load_n(&orig_ak_generate_login_code, __ATOMIC_ACQUIRE);
	return orig_fn != NULL ? orig_fn(self, _cmd, errorOut) : nil;
}

/*
 * akd: -[AKAppleIDPushHelperService _shouldProcessPushMessage:withAccount:] (0x1001976ec).
 * When self-2FA is enabled (default on loopback redwood_anisetted), allows command == 100
 * (AKPushMessageCommandShowLoginCode) through so akd calls our hooked
 * +[AKAppleIDCodeGenerator generateLoginCode:] and presents the native Allow/Don't Allow
 * map & 6-digit code alert. If /private/var/hakios_sapd/disable_self_2fa is present, cleanly
 * suppresses command == 100 as an emergency fallback.
 */
static BOOL (*orig_ak_should_process_push)(id, SEL, id, id);
static uint32_t g_ak_push_suppress_log_cnt = 0;
static uint32_t g_ak_push_allow_log_cnt = 0;

static BOOL
hook_ak_should_process_push(id self, SEL _cmd, id message, id account)
{
	if (g_is_akd && message != nil) {
		SEL cmd_sel = sel_registerName("command");
		if ([message respondsToSelector:cmd_sel]) {
			uint64_t cmd = ((NSUInteger (*)(id, SEL))objc_msgSend)(message, cmd_sel);
			bool ani_on = (rw_anisette_configured_url() != nil);
			bool self2fa = rw_self_2fa_enabled();
			if (rw_ak_push_should_suppress_cmd_ex(ani_on, self2fa, cmd)) {
				if (__atomic_fetch_add(&g_ak_push_suppress_log_cnt, 1, __ATOMIC_RELAXED) < 16) {
					rw_log("redwood_store[akd]: suppress 2FA login-code push cmd=%llu (self-2FA disabled)\n",
					    (unsigned long long)cmd);
				}
				rw_gsa_diag_append("push_suppress", "akd/push/login_code", "disabled", 0, 1);
				return NO;
			}
			if (ani_on && self2fa && cmd == RW_AK_PUSH_CMD_LOGIN_CODE) {
				if (__atomic_fetch_add(&g_ak_push_allow_log_cnt, 1, __ATOMIC_RELAXED) < 16) {
					rw_log("redwood_store[akd]: allow 2FA login-code push cmd=%llu (self-2FA active)\n",
					    (unsigned long long)cmd);
				}
				rw_gsa_diag_append("push_allow", "akd/push/login_code", "self_2fa", 200, 1);
			}
		}
	}
	BOOL (*orig_fn)(id, SEL, id, id) = __atomic_load_n(&orig_ak_should_process_push, __ATOMIC_ACQUIRE);
	return orig_fn != NULL ? orig_fn(self, _cmd, message, account) : NO;
}

/*
 * Stage 1 APNs Token injection for -[AKAppleIDPushHelperService publicAPSTokenString].
 * Reads /private/var/hakios_sapd/apns_token.txt (0644, 64..128 even hex chars) with a
 * short 5s monotonic TTL cache. When absent or invalid, transparently delegates to orig
 * without ever fabricating an invalid token string.
 */
static pthread_mutex_t g_apns_tok_mu = PTHREAD_MUTEX_INITIALIZER;
static int64_t g_apns_tok_cached_at_ms = 0LL;
static bool g_apns_tok_valid = false;
static char g_apns_tok_buf[RW_APNS_TOKEN_MAX_HEX + 1u];
static uint32_t g_apns_tok_log_cnt = 0;

static bool
rw_read_cached_apns_token(char *out, size_t cap)
{
	if (out == NULL || cap <= RW_APNS_TOKEN_MAX_HEX) {
		return false;
	}
	out[0] = '\0';
	int64_t now_ms = rw_monotonic_ms();
	pthread_mutex_lock(&g_apns_tok_mu);
	if (rw_cache_is_fresh(g_apns_tok_cached_at_ms, now_ms, RW_APNS_TOKEN_CACHE_TTL_MS)) {
		bool ok = g_apns_tok_valid;
		if (ok) {
			strlcpy(out, g_apns_tok_buf, cap);
		}
		pthread_mutex_unlock(&g_apns_tok_mu);
		return ok;
	}
	pthread_mutex_unlock(&g_apns_tok_mu);

	char parsed[RW_APNS_TOKEN_MAX_HEX + 1u];
	parsed[0] = '\0';
	bool valid = false;
	int fd = rw_open_retry(RW_APNS_TOKEN_PATH, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0);
	if (fd >= 0) {
		struct stat st;
		if (fstat(fd, &st) == 0 &&
		    rw_apns_token_validate_stat((uint32_t)st.st_mode, (int64_t)st.st_size)) {
			char raw[RW_APNS_TOKEN_MAX_FILE_BYTES + 1];
			ssize_t n;
			do {
				n = read(fd, raw, (size_t)RW_APNS_TOKEN_MAX_FILE_BYTES);
			} while (n < 0 && errno == EINTR);
			if (n > 0) {
				raw[n] = '\0';
				valid = rw_apns_parse_token_hex(raw, parsed, sizeof(parsed));
			}
		}
		close(fd);
	}

	pthread_mutex_lock(&g_apns_tok_mu);
	g_apns_tok_cached_at_ms = now_ms;
	g_apns_tok_valid = valid;
	if (valid) {
		strlcpy(g_apns_tok_buf, parsed, sizeof(g_apns_tok_buf));
		strlcpy(out, parsed, cap);
	} else {
		g_apns_tok_buf[0] = '\0';
	}
	pthread_mutex_unlock(&g_apns_tok_mu);
	return valid;
}

static NSString *(*orig_ak_public_aps_token_string)(id, SEL);
static NSString *
hook_ak_public_aps_token_string(id self, SEL _cmd)
{
	char tok[RW_APNS_TOKEN_MAX_HEX + 1u];
	if (rw_read_cached_apns_token(tok, sizeof(tok))) {
		NSString *nsTok = [NSString stringWithUTF8String:tok];
		if (nsTok != nil && nsTok.length >= RW_APNS_TOKEN_MIN_HEX) {
			if (__atomic_fetch_add(&g_apns_tok_log_cnt, 1, __ATOMIC_RELAXED) < 4) {
				rw_log("redwood_store[%s]: AKAppleIDPushHelperService publicAPSTokenString -> file (len=%lu)\n",
				    g_proc, (unsigned long)nsTok.length);
			}
			return nsTok;
		}
	}
	NSString *(*orig_fn)(id, SEL) = __atomic_load_n(&orig_ak_public_aps_token_string, __ATOMIC_ACQUIRE);
	return orig_fn != NULL ? orig_fn(self, _cmd) : nil;
}

/*
 * AppleAccount (Preferences / appleaccountd / accountsd):
 * 23G90 -[AADeviceProvisioningSession deviceProvisioningInfo] (0x1b953417c) calls static
 * CoreADI _qi864985u0 in-process and returns @{@"mid_data": b64NSString, @"otp_data": b64NSString}
 * consumed by addProvisioningInfoToURLRequest:sendEmptyValues: (X-Apple-MD-M / X-Apple-MD) and
 * addProvisioningInfoToAARequest:withFallback:. Relay paired GSA MID/OTP when opt-in enabled.
 */
static NSDictionary *(*orig_aa_dev_prov_info)(id, SEL);
static uint32_t g_aa_prov_log_cnt = 0;

static NSDictionary *
hook_aa_dev_prov_info(id self, SEL _cmd)
{
	bool enabled = (rw_anisette_configured_url() != nil);
	if (!enabled) {
		return orig_aa_dev_prov_info != NULL ? orig_aa_dev_prov_info(self, _cmd) : nil;
	}
	Class cls = object_getClass(self);
	Ivar dsid_ivar = cls != Nil ? class_getInstanceVariable(cls, "_dsid") : NULL;
	bool has_dsid_ivar = (dsid_ivar != NULL && ivar_getOffset(dsid_ivar) > 0);
	bool dsid_nonnil = has_dsid_ivar ? (object_getIvar(self, dsid_ivar) != nil) : true;
	if (has_dsid_ivar && !dsid_nonnil) {
		return nil;
	}
	NSDictionary *hdrs = rw_fetch_anisette_headers();
	NSString *mid = [hdrs[@"X-Apple-I-MD-M"] isKindOfClass:[NSString class]] ? hdrs[@"X-Apple-I-MD-M"] : nil;
	NSString *otp = [hdrs[@"X-Apple-I-MD"] isKindOfClass:[NSString class]] ? hdrs[@"X-Apple-I-MD"] : nil;
	rw_aa_prov_action_t act = rw_aa_dev_prov_decide(enabled, has_dsid_ivar, dsid_nonnil,
	    mid != nil ? (size_t)mid.length : 0, otp != nil ? (size_t)otp.length : 0);
	if (act == RW_AA_PROV_NIL_NO_DSID) {
		return nil;
	}
	if (act == RW_AA_PROV_RELAY_DICT) {
		if (__atomic_fetch_add(&g_aa_prov_log_cnt, 1, __ATOMIC_RELAXED) < 4) {
			rw_log("redwood_store[%s]: AADeviceProvisioningSession relay OK (mid_len=%lu otp_len=%lu)\n",
			    g_proc, (unsigned long)mid.length, (unsigned long)otp.length);
		}
		return @{
			@"mid_data": mid,
			@"otp_data": otp,
		};
	}
	return orig_aa_dev_prov_info != NULL ? orig_aa_dev_prov_info(self, _cmd) : nil;
}

/*
 * Stage 1 AAAbsintheSigner diagnostic observer + optional loopback NAC signer bridge
 * (Preferences / appleaccountd only). Default OFF: activates only when root-owned
 * /private/var/hakios_sapd/nac_signer.conf explicitly configures 127.0.0.1:<port> + nonce.
 * Never logs account identifiers, passwords, nonces, request bodies, or raw signatures.
 */
static pthread_mutex_t g_nac_conf_mu = PTHREAD_MUTEX_INITIALIZER;
static int64_t g_nac_conf_cached_at_ms = 0LL;
static rw_nac_signer_conf_t g_nac_conf_cache;
static pthread_mutex_t g_nac_cb_mu = PTHREAD_MUTEX_INITIALIZER;
static rw_backoff_state_t g_nac_cb = { 0u, 0LL };
static uint64_t g_nac_req_seq = 0ULL;
static uint32_t g_nac_diag_log_cnt = 0;

static void
rw_read_cached_nac_conf(rw_nac_signer_conf_t *out)
{
	if (out == NULL) {
		return;
	}
	memset(out, 0, sizeof(*out));
	int64_t now_ms = rw_monotonic_ms();
	pthread_mutex_lock(&g_nac_conf_mu);
	if (rw_cache_is_fresh(g_nac_conf_cached_at_ms, now_ms, RW_NAC_SIGNER_CONF_CACHE_MS)) {
		*out = g_nac_conf_cache;
		pthread_mutex_unlock(&g_nac_conf_mu);
		return;
	}
	pthread_mutex_unlock(&g_nac_conf_mu);

	rw_nac_signer_conf_t parsed;
	memset(&parsed, 0, sizeof(parsed));
	int fd = rw_open_retry(RW_NAC_SIGNER_CONF_PATH, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0);
	if (fd >= 0) {
		struct stat st;
		if (fstat(fd, &st) == 0 &&
		    rw_nac_conf_validate_stat((uint32_t)st.st_mode, (uint32_t)st.st_uid, (int64_t)st.st_size)) {
			char raw[RW_NAC_SIGNER_CONF_MAX_BYTES + 1];
			ssize_t n;
			do {
				n = read(fd, raw, (size_t)RW_NAC_SIGNER_CONF_MAX_BYTES);
			} while (n < 0 && errno == EINTR);
			if (n > 0) {
				raw[n] = '\0';
				(void)rw_nac_signer_parse_conf(raw, (size_t)n, &parsed);
			}
		}
		close(fd);
	}

	pthread_mutex_lock(&g_nac_conf_mu);
	g_nac_conf_cached_at_ms = now_ms;
	g_nac_conf_cache = parsed;
	*out = parsed;
	pthread_mutex_unlock(&g_nac_conf_mu);
}

static bool
rw_nac_read_all(int fd, void *buf, size_t len)
{
	uint8_t *p = (uint8_t *)buf;
	size_t off = 0u;
	while (off < len) {
		ssize_t nr = read(fd, p + off, len - off);
		if (nr < 0 && errno == EINTR) {
			continue;
		}
		if (nr <= 0) {
			return false;
		}
		off += (size_t)nr;
	}
	return true;
}

static bool
rw_nac_write_all(int fd, const void *buf, size_t len)
{
	const uint8_t *p = (const uint8_t *)buf;
	size_t off = 0u;
	while (off < len) {
		ssize_t nw = write(fd, p + off, len - off);
		if (nw < 0 && errno == EINTR) {
			continue;
		}
		if (nw <= 0) {
			return false;
		}
		off += (size_t)nw;
	}
	return true;
}

static NSData *
rw_nac_bridge_sign(const rw_nac_signer_conf_t *conf, NSData *body)
{
	if (conf == NULL || !conf->bridge_enabled || conf->port == 0u || conf->nonce[0] == '\0' ||
	    body == nil || body.length == 0u || body.length > RW_NAC_SIGNER_MAX_BODY_BYTES) {
		return nil;
	}
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) {
		return nil;
	}
	int one = 1;
	(void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
	int flags = fcntl(fd, F_GETFL, 0);
	if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) {
		close(fd);
		return nil;
	}

	struct sockaddr_in addr;
	memset(&addr, 0, sizeof(addr));
	addr.sin_len = sizeof(addr);
	addr.sin_family = AF_INET;
	addr.sin_port = htons(conf->port);
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

	int rc = connect(fd, (struct sockaddr *)&addr, sizeof(addr));
	if (rc != 0) {
		if (errno != EINPROGRESS) {
			close(fd);
			return nil;
		}
		struct pollfd pfd;
		pfd.fd = fd;
		pfd.events = POLLOUT;
		pfd.revents = 0;
		int pr;
		do {
			pr = poll(&pfd, 1, 2000);
		} while (pr < 0 && errno == EINTR);
		int so_err = 0;
		socklen_t so_len = sizeof(so_err);
		if (pr <= 0 || getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &so_len) != 0 || so_err != 0) {
			close(fd);
			return nil;
		}
	}
	if (fcntl(fd, F_SETFL, flags) != 0) {
		close(fd);
		return nil;
	}
	struct timeval snd_tv = { 5, 0 };
	struct timeval rcv_tv = { 45, 0 };
	(void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &snd_tv, sizeof(snd_tv));
	(void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &rcv_tv, sizeof(rcv_tv));

	uint64_t req_id = __atomic_add_fetch(&g_nac_req_seq, 1ULL, __ATOMIC_RELAXED);
	NSString *nonceStr = [NSString stringWithUTF8String:conf->nonce];
	NSString *bodyEnc = [body base64EncodedStringWithOptions:0];
	if (nonceStr == nil || bodyEnc == nil) {
		close(fd);
		return nil;
	}
	NSDictionary *reqObj = @{
		@"op": @"nac-sign",
		@"nonce": nonceStr,
		@"request": @(req_id),
		@"body": bodyEnc,
	};
	NSData *wireReq = [NSJSONSerialization dataWithJSONObject:reqObj options:0 error:nil];
	if (wireReq == nil || wireReq.length == 0u || wireReq.length > 1500000u) {
		close(fd);
		return nil;
	}
	uint32_t reqLenNet = htonl((uint32_t)wireReq.length);
	if (!rw_nac_write_all(fd, &reqLenNet, sizeof(reqLenNet)) ||
	    !rw_nac_write_all(fd, wireReq.bytes, wireReq.length)) {
		close(fd);
		return nil;
	}

	uint32_t repLenNet = 0u;
	if (!rw_nac_read_all(fd, &repLenNet, sizeof(repLenNet))) {
		close(fd);
		return nil;
	}
	uint32_t repLen = ntohl(repLenNet);
	if (repLen == 0u || repLen > RW_NAC_SIGNER_MAX_REPLY_BYTES) {
		close(fd);
		return nil;
	}
	NSMutableData *wireRep = [NSMutableData dataWithLength:repLen];
	if (wireRep == nil || !rw_nac_read_all(fd, wireRep.mutableBytes, repLen)) {
		close(fd);
		return nil;
	}
	close(fd);

	id parsed = [NSJSONSerialization JSONObjectWithData:wireRep options:0 error:nil];
	if (![parsed isKindOfClass:[NSDictionary class]]) {
		return nil;
	}
	NSDictionary *rep = (NSDictionary *)parsed;
	id repNonce = rep[@"nonce"];
	id repReq = rep[@"request"];
	id repSig = rep[@"signature"];
	if (![repNonce isKindOfClass:[NSString class]] || ![(NSString *)repNonce isEqualToString:nonceStr] ||
	    ![repReq isKindOfClass:[NSNumber class]] || [(NSNumber *)repReq unsignedLongLongValue] != req_id ||
	    ![repSig isKindOfClass:[NSString class]] || [(NSString *)repSig length] == 0u) {
		return nil;
	}
	NSData *outSig = [[NSData alloc] initWithBase64EncodedString:(NSString *)repSig options:0];
	if (outSig == nil || outSig.length == 0u || outSig.length > 16384u) {
		return nil;
	}
	return outSig;
}

static void (*orig_aa_absinthe_signer_sig)(id, SEL, NSData *, void (^)(NSData *, NSError *));
static void
hook_aa_absinthe_signer_sig(id self, SEL _cmd, NSData *data, void (^completion)(NSData *, NSError *))
{
	void (*orig_fn)(id, SEL, NSData *, void (^)(NSData *, NSError *)) =
	    __atomic_load_n(&orig_aa_absinthe_signer_sig, __ATOMIC_ACQUIRE);
	rw_nac_signer_conf_t conf;
	rw_read_cached_nac_conf(&conf);
	bool diag = conf.diag_enabled || g_store_verbose;
	size_t in_len = [data isKindOfClass:[NSData class]] ? (size_t)data.length : 0u;

	if (conf.bridge_enabled && completion != nil &&
	    [data isKindOfClass:[NSData class]] && in_len > 0u && in_len <= RW_NAC_SIGNER_MAX_BODY_BYTES &&
	    !rw_cb_is_open(&g_nac_cb_mu, &g_nac_cb)) {
		void (^cb)(NSData *, NSError *) = [completion copy];
		NSData *bodyCopy = [data copy];
		rw_nac_signer_conf_t confCopy = conf;
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			@autoreleasepool {
				NSData *outSig = rw_nac_bridge_sign(&confCopy, bodyCopy);
				if (outSig != nil) {
					rw_cb_ok(&g_nac_cb_mu, &g_nac_cb);
					rw_aa_login_diag_append("AAAbsintheBridge", "absinthe_sign",
					    1L, (long)in_len, (int)outSig.length);
					if (diag && __atomic_fetch_add(&g_nac_diag_log_cnt, 1, __ATOMIC_RELAXED) < 16) {
						rw_log("redwood_store[%s]: AAAbsintheSigner bridge OK (in_len=%zu out_len=%lu)\n",
						    g_proc, in_len, (unsigned long)outSig.length);
					}
					cb(outSig, nil);
					return;
				}
				rw_cb_fail(&g_nac_cb_mu, &g_nac_cb, 2000LL, 15000LL);
				rw_aa_login_diag_append("AAAbsintheBridge", "absinthe_sign",
				    0L, (long)in_len, 0);
				if (diag && __atomic_fetch_add(&g_nac_diag_log_cnt, 1, __ATOMIC_RELAXED) < 16) {
					rw_log("redwood_store[%s]: AAAbsintheSigner bridge unavailable/timeout -> orig fallback (in_len=%zu)\n",
					    g_proc, in_len);
				}
				if (orig_fn != NULL) {
					orig_fn(self, _cmd, bodyCopy, cb);
				} else {
					cb(nil, nil);
				}
			}
		});
		return;
	}

	if (rw_aa_absinthe_signer_should_skip_local(g_proc, rw_anisette_configured_url() != nil,
	        completion != nil, conf.bridge_enabled)) {
		if (diag && __atomic_fetch_add(&g_nac_diag_log_cnt, 1, __ATOMIC_RELAXED) < 16) {
			rw_log("redwood_store[%s]: AAAbsintheSigner skip local Absinthe (in_len=%zu)\n",
			    g_proc, in_len);
		}
		void (^cb)(NSData *, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			cb(nil, nil);
		});
		return;
	}

	if (diag && completion != nil && orig_fn != NULL) {
		void (^orig_cb)(NSData *, NSError *) = [completion copy];
		orig_fn(self, _cmd, data, ^(NSData *sigOut, NSError *errOut) {
			if (__atomic_fetch_add(&g_nac_diag_log_cnt, 1, __ATOMIC_RELAXED) < 16) {
				const char *edom = (errOut != nil && errOut.domain != nil && errOut.domain.UTF8String != NULL)
				    ? errOut.domain.UTF8String : "none";
				long ecode = errOut != nil ? (long)errOut.code : 0L;
				unsigned long slen = [sigOut isKindOfClass:[NSData class]] ? (unsigned long)sigOut.length : 0UL;
				rw_log("redwood_store[%s]: AAAbsintheSigner orig done (in_len=%zu sig_len=%lu err=%s:%ld)\n",
				    g_proc, in_len, slen, edom, ecode);
			}
			orig_cb(sigOut, errOut);
		});
		return;
	}

	if (orig_fn != NULL) {
		orig_fn(self, _cmd, data, completion);
	}
}

/*
 * Phase B: Clean Settings Sign-Out hooks (Preferences / appleaccountd only).
 * Adapted from tiann/iauth src/auth_compat.mm (GPL-3.0-or-later):
 * NX789J has no backupd (MobileBackup) or SEP Find My Activation Lock hardware,
 * and several absent dataclass daemons (homed/healthd/backupd) cause Settings
 * sign-out to fail with AAError -11 / -12 or stall for minutes.
 */
static void (*orig_aa_so_start)(id, SEL, id, id);
static void
hook_aa_so_start(id self, SEL _cmd, id acct, id comp)
{
	rw_log("redwood_store[%s]: SignOut signOutAppleAccount:start\n", g_proc);
	{
		char dln[160];
		int dn = snprintf(dln, sizeof(dln), "[%s] SignOut signOutAppleAccount:start\n", g_proc);
		if (dn > 0) rw_gsa_diag_write_line(dln, (size_t)dn < sizeof(dln) ? (size_t)dn : sizeof(dln) - 1u);
	}
	void (^origCb)(BOOL, NSError *) = comp;
	void (^wrap)(BOOL, NSError *) = ^(BOOL ok, NSError *err) {
		const char *edom = (err != nil && err.domain != nil && err.domain.UTF8String != NULL)
		    ? err.domain.UTF8String : "none";
		rw_log("redwood_store[%s]: SignOut signOutAppleAccount:done ok=%d err=%s:%ld\n",
		    g_proc, ok ? 1 : 0, edom, err != nil ? (long)err.code : 0L);
		{
			char dln[192];
			int dn = snprintf(dln, sizeof(dln), "[%s] SignOut signOutAppleAccount:done ok=%d err=%s:%ld\n",
			    g_proc, ok ? 1 : 0, edom, err != nil ? (long)err.code : 0L);
			if (dn > 0) rw_gsa_diag_write_line(dln, (size_t)dn < sizeof(dln) ? (size_t)dn : sizeof(dln) - 1u);
		}
		if (ok) {
			NSString *aniBase = rw_anisette_configured_url();
			if (aniBase != nil && rw_anisette_is_loopback_url(aniBase.UTF8String)) {
				NSString *endpoint = [aniBase stringByAppendingString:@"/v1/configurator/erase"];
				dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
					@autoreleasepool {
						NSData *emptyJson = [@"{}" dataUsingEncoding:NSUTF8StringEncoding];
						long st = 0L;
						(void)rw_anisette_http_request(@"POST", endpoint, @"application/json", emptyJson, 4, 1024u, &st);
						rw_log("redwood_store[%s]: SignOut cfg_erase http=%ld\n", g_proc, st);
					}
				});
			}
		}
		if (origCb != nil) {
			origCb(ok, err);
		}
	};
	void (*orig_fn)(id, SEL, id, id) = __atomic_load_n(&orig_aa_so_start, __ATOMIC_ACQUIRE);
	if (orig_fn != NULL) {
		orig_fn(self, _cmd, acct, wrap);
	}
}

static void (*orig_aaui_completed_restore)(id, SEL, id);
static void
hook_aaui_completed_restore(id self, SEL _cmd, id comp)
{
	(void)self;
	(void)_cmd;
	rw_log("redwood_store[%s]: SignOut _completedRestoreFromiCloud -> YES (no backupd)\n", g_proc);
	{
		char dln[160];
		int dn = snprintf(dln, sizeof(dln), "[%s] SignOut _completedRestoreFromiCloud -> YES\n", g_proc);
		if (dn > 0) rw_gsa_diag_write_line(dln, (size_t)dn < sizeof(dln) ? (size_t)dn : sizeof(dln) - 1u);
	}
	void (^cb)(BOOL) = comp;
	if (cb != nil) {
		cb(YES);
	}
}

static void (*orig_aaui_conv_completed_restore)(id, SEL, id);
static void
hook_aaui_conv_completed_restore(id self, SEL _cmd, id comp)
{
	(void)self;
	(void)_cmd;
	rw_log("redwood_store[%s]: SignOut conv._completedRestoreFromiCloud -> YES\n", g_proc);
	{
		char dln[160];
		int dn = snprintf(dln, sizeof(dln), "[%s] SignOut conv._completedRestoreFromiCloud -> YES\n", g_proc);
		if (dn > 0) rw_gsa_diag_write_line(dln, (size_t)dn < sizeof(dln) ? (size_t)dn : sizeof(dln) - 1u);
	}
	void (^cb)(BOOL) = comp;
	if (cb != nil) {
		cb(YES);
	}
}

static BOOL (*orig_aaui_dls_state_known)(id, SEL);
static uint32_t g_dls_known_log_cnt = 0u;
static BOOL
hook_aaui_dls_state_known(id self, SEL _cmd)
{
	BOOL (*orig_fn)(id, SEL) = __atomic_load_n(&orig_aaui_dls_state_known, __ATOMIC_ACQUIRE);
	BOOL orig = (orig_fn != NULL) ? orig_fn(self, _cmd) : NO;
	if (!orig && __atomic_fetch_add(&g_dls_known_log_cnt, 1u, __ATOMIC_RELAXED) < 6u) {
		rw_log("redwood_store[%s]: AAUIDeviceLocatorService.isStateKnown orig=0 -> YES\n", g_proc);
		char dln[160];
		int dn = snprintf(dln, sizeof(dln), "[%s] AAUIDeviceLocatorService.isStateKnown orig=0 -> YES\n", g_proc);
		if (dn > 0) rw_gsa_diag_write_line(dln, (size_t)dn < sizeof(dln) ? (size_t)dn : sizeof(dln) - 1u);
	}
	return YES;
}

static BOOL (*orig_aaui_dls_enabled)(id, SEL);
static uint32_t g_dls_en_log_cnt = 0u;
static BOOL
hook_aaui_dls_enabled(id self, SEL _cmd)
{
	BOOL (*orig_fn)(id, SEL) = __atomic_load_n(&orig_aaui_dls_enabled, __ATOMIC_ACQUIRE);
	BOOL en = (orig_fn != NULL) ? orig_fn(self, _cmd) : NO;
	if (__atomic_fetch_add(&g_dls_en_log_cnt, 1u, __ATOMIC_RELAXED) < 6u) {
		rw_log("redwood_store[%s]: AAUIDeviceLocatorService.isEnabled orig=%d -> NO\n",
		    g_proc, en ? 1 : 0);
		char dln[160];
		int dn = snprintf(dln, sizeof(dln), "[%s] AAUIDeviceLocatorService.isEnabled orig=%d -> NO\n",
		    g_proc, en ? 1 : 0);
		if (dn > 0) rw_gsa_diag_write_line(dln, (size_t)dn < sizeof(dln) ? (size_t)dn : sizeof(dln) - 1u);
	}
	return NO;
}

static BOOL (*orig_aa_better_signout)(id, SEL);
static BOOL
hook_aa_better_signout(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return NO;
}

static BOOL (*orig_aaui_signout_redesign)(id, SEL);
static BOOL
hook_aaui_signout_redesign(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return NO;
}

static id (*orig_aaui_so_dataclass_opts)(id, SEL);
static id
hook_aaui_so_dataclass_opts(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return @{};
}

static BOOL (*orig_acd_can_remove)(id, SEL, id, id, NSError *__autoreleasing *);
static BOOL
hook_acd_can_remove(id self, SEL _cmd, id account, id store, NSError *__autoreleasing *error)
{
	NSError *localErr = nil;
	BOOL (*orig_fn)(id, SEL, id, id, NSError *__autoreleasing *) =
	    __atomic_load_n(&orig_acd_can_remove, __ATOMIC_ACQUIRE);
	BOOL ok = (orig_fn != NULL) ? orig_fn(self, _cmd, account, store, &localErr) : YES;
	if (!ok && localErr != nil) {
		const char *acctTypeC = NULL;
		if (account != nil && [account respondsToSelector:sel_registerName("accountType")]) {
			id at = ((id (*)(id, SEL))objc_msgSend)(account, sel_registerName("accountType"));
			if (at != nil && [at respondsToSelector:sel_registerName("identifier")]) {
				id ident = ((id (*)(id, SEL))objc_msgSend)(at, sel_registerName("identifier"));
				if ([ident isKindOfClass:[NSString class]]) {
					acctTypeC = [(NSString *)ident UTF8String];
				}
			}
		}
		const char *domC = (localErr.domain != nil) ? localErr.domain.UTF8String : NULL;
		long code = (long)localErr.code;
		if (rw_acd_should_allow_remove_override(acctTypeC, domC, code)) {
			char dln[192];
			int dn = snprintf(dln, sizeof(dln),
			    "[%s] ACDAccountNotifier.canRemoveAccount override AppleAccount ACErrorDeniedByPlugin(17) -> YES\n",
			    g_proc);
			if (dn > 0) rw_gsa_diag_write_line(dln, (size_t)dn < sizeof(dln) ? (size_t)dn : sizeof(dln) - 1u);
			if (error != NULL) {
				*error = nil;
			}
			return YES;
		}
	}
	if (error != NULL) {
		*error = localErr;
	}
	return ok;
}

/*
 * Phase B: Prevent Settings "Signing in..." 180s hang on IDSSignInController
 * when iMessage/FaceTime APNs registration is unavailable during zero-VM login.
 */
static double (*orig_ids_signin_timeout)(id, SEL);
static double
hook_ids_signin_timeout(id self, SEL _cmd)
{
	double (*orig_fn)(id, SEL) = __atomic_load_n(&orig_ids_signin_timeout, __ATOMIC_ACQUIRE);
	double orig = (orig_fn != NULL) ? orig_fn(self, _cmd) : 5.0;
	return (orig > 5.0 || orig <= 0.0) ? 5.0 : orig;
}

static void (*orig_ids_signin_cred)(id, SEL, id, id, unsigned long long, BOOL, id);
static void
hook_ids_signin_cred(id self, SEL _cmd, id user, id cred, unsigned long long svc, BOOL waitReg, id comp)
{
	if (waitReg) {
		char dln[160];
		int dn = snprintf(dln, sizeof(dln), "[%s] IDSSignInController svc=%llu waitReg=1 -> NO\n", g_proc, svc);
		if (dn > 0) rw_gsa_diag_write_line(dln, (size_t)dn < sizeof(dln) ? (size_t)dn : sizeof(dln) - 1u);
	}
	void (*orig_fn)(id, SEL, id, id, unsigned long long, BOOL, id) =
	    __atomic_load_n(&orig_ids_signin_cred, __ATOMIC_ACQUIRE);
	if (orig_fn != NULL) {
		orig_fn(self, _cmd, user, cred, svc, NO, comp);
	}
}

static void (*orig_ids_signin_user)(id, SEL, id, unsigned long long, BOOL, id);
static void
hook_ids_signin_user(id self, SEL _cmd, id user, unsigned long long svc, BOOL waitReg, id comp)
{
	if (waitReg) {
		char dln[160];
		int dn = snprintf(dln, sizeof(dln), "[%s] IDSSignInController(noCred) svc=%llu waitReg=1 -> NO\n", g_proc, svc);
		if (dn > 0) rw_gsa_diag_write_line(dln, (size_t)dn < sizeof(dln) ? (size_t)dn : sizeof(dln) - 1u);
	}
	void (*orig_fn)(id, SEL, id, unsigned long long, BOOL, id) =
	    __atomic_load_n(&orig_ids_signin_user, __ATOMIC_ACQUIRE);
	if (orig_fn != NULL) {
		orig_fn(self, _cmd, user, svc, NO, comp);
	}
}

/*
 * AppleAccount (Preferences / appleaccountd / accountsd):
 * 23G90 -[AAURLSessionContext _additionalAbsintheHeadersForData:withFlowID:completion:] (0x1b950dfd0)
 * runs in-process static NAC _KxmB0CKvgWt (fails -42184) and its callback (0x1b950e0b8) injects
 * poison header X-MMe-Nas-E: -42184. Caller's completion block_invoke_2 (0x1b950de68) calls
 * dispatch_sync(self->_signingQueue, ...), so invoke completion(nil, nil) asynchronously to
 * guarantee zero deadlock while cleanly omitting X-MMe-Nas-E.
 * When loopback nac_signer.conf bridge is explicitly active in Preferences/appleaccountd,
 * allow execution to proceed into hooked -[AAAbsintheSigner signatureForData:completion:].
 */
static void (*orig_aa_absinthe_hdrs)(id, SEL, id, id, void (^)(NSDictionary *, NSError *));
static uint32_t g_aa_absinthe_log_cnt = 0;

static void
hook_aa_absinthe_hdrs(id self, SEL _cmd, id data, id flowID, void (^completion)(NSDictionary *, NSError *))
{
	bool nac_bridge_active = false;
	if (rw_proc_wants_nac_signer_hooks(g_proc)) {
		rw_nac_signer_conf_t nac_conf;
		rw_read_cached_nac_conf(&nac_conf);
		nac_bridge_active = nac_conf.bridge_enabled;
	}
	if (rw_aa_should_skip_absinthe_ex(rw_anisette_configured_url() != nil, completion != nil, nac_bridge_active)) {
		if (__atomic_fetch_add(&g_aa_absinthe_log_cnt, 1, __ATOMIC_RELAXED) < 4) {
			rw_log("redwood_store[%s]: AAURLSessionContext skip local Absinthe (omit X-MMe-Nas-E)\n",
			    g_proc);
		}
		void (^cb)(NSDictionary *, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			cb(nil, nil);
		});
		return;
	}
	if (orig_aa_absinthe_hdrs != NULL) {
		orig_aa_absinthe_hdrs(self, _cmd, data, flowID, completion);
	}
}

/*
 * Zero-PII observer for 23G90 -[AALoginAccountResponse _parseResponse:responseBody:]
 * (0x1b94f95fc: (NSInteger httpStatus, NSDictionary *responseBody) -> void).
 * Records only allowlisted endpoint label, HTTP status, numeric plist status, and
 * whether loopback NAC bridge is configured; never reads or logs credentials/PII.
 */
static void (*orig_aa_login_acct_parse)(id, SEL, NSInteger, id);
static void
hook_aa_login_acct_parse(id self, SEL _cmd, NSInteger httpStatus, id responseBody)
{
	void (*orig_fn)(id, SEL, NSInteger, id) =
	    __atomic_load_n(&orig_aa_login_acct_parse, __ATOMIC_ACQUIRE);
	if (orig_fn != NULL) {
		orig_fn(self, _cmd, httpStatus, responseBody);
	}
	if (!rw_proc_wants_nac_signer_hooks(g_proc) || self == nil) {
		return;
	}
	const char *ep = "signin_v2_login";
	SEL hrSel = sel_registerName("httpResponse");
	if ([self respondsToSelector:hrSel]) {
		id hrObj = ((id (*)(id, SEL))objc_msgSend)(self, hrSel);
		if ([hrObj isKindOfClass:[NSHTTPURLResponse class]]) {
			NSString *u = [(NSHTTPURLResponse *)hrObj URL].absoluteString;
			if (u != nil && u.UTF8String != NULL) {
				ep = rw_aa_login_safe_endpoint(u.UTF8String);
			}
		}
	}
	long plistSt = -9999L;
	SEL stSel = sel_registerName("status");
	if ([self respondsToSelector:stSel]) {
		id stObj = ((id (*)(id, SEL))objc_msgSend)(self, stSel);
		if ([stObj respondsToSelector:@selector(integerValue)]) {
			plistSt = (long)[stObj integerValue];
		}
	}
	if (plistSt == -9999L && [responseBody isKindOfClass:[NSDictionary class]]) {
		NSDictionary *rb = (NSDictionary *)responseBody;
		id altSt = rb[@"status"];
		if (altSt == nil) {
			altSt = rb[@"errorCode"];
		}
		if (altSt == nil) {
			altSt = rb[@"error"];
		}
		if ([altSt respondsToSelector:@selector(integerValue)]) {
			plistSt = (long)[altSt integerValue];
		}
	}
	rw_nac_signer_conf_t nac_conf;
	rw_read_cached_nac_conf(&nac_conf);
	rw_aa_login_diag_append("AALoginAccountResp", ep, (long)httpStatus, plistSt,
	    nac_conf.bridge_enabled ? 1 : 0);
}

/*
 * AppleAccount PET->iCloud token-exchange GSA/ADI identity alignment (strictly
 * accountsd / appleaccountd / Preferences + exact setup.icloud.com
 * /setup/iosbuddy/loginDelegates and /setup/signin/v2/login):
 * akd mints the GSA PET on gsa.apple.com using redwood_anisetted's ADI identity
 * (X-Redwood-GSA-Client-Info + X-Redwood-GSA-Device-Id + X-Apple-I-MD*). Aligning
 * ONLY these two token-exchange requests keeps all other setup.icloud.com,
 * AppStore, appstored, and cloudd traffic 100% native iOS.
 */
static id
rw_align_aa_token_exchange_req(id reqObj, const char *hookTag)
{
	if (reqObj == nil || !rw_proc_wants_aa_login_delegates_align(g_proc) ||
	    rw_anisette_configured_url() == nil || ![reqObj isKindOfClass:[NSURLRequest class]]) {
		return reqObj;
	}
	NSString *reqUrlStr = [(NSURLRequest *)reqObj URL].absoluteString;
	if (reqUrlStr == nil || !rw_url_is_aa_token_exchange(reqUrlStr.UTF8String)) {
		return reqObj;
	}
	NSDictionary *hdrs = rw_fetch_anisette_headers_ex(true);
	id ciObj = hdrs[@"X-Redwood-GSA-Client-Info"];
	id didObj = hdrs[@"X-Redwood-GSA-Device-Id"];
	id luObj = hdrs[@"X-Apple-I-MD-LU"];
	id mdObj = hdrs[@"X-Apple-I-MD"];
	id mdmObj = hdrs[@"X-Apple-I-MD-M"];
	if (![ciObj isKindOfClass:[NSString class]] || [(NSString *)ciObj length] == 0 ||
	    ![didObj isKindOfClass:[NSString class]] || [(NSString *)didObj length] == 0) {
		rw_gsa_diag_append(hookTag, reqUrlStr.UTF8String, NULL, 0, 0);
		return reqObj;
	}
	NSMutableURLRequest *mreq = [reqObj isKindOfClass:[NSMutableURLRequest class]]
	    ? (NSMutableURLRequest *)reqObj
	    : [(NSURLRequest *)reqObj mutableCopy];
	if (mreq == nil) {
		return reqObj;
	}
	[mreq setValue:(NSString *)ciObj forHTTPHeaderField:@"X-MMe-Client-Info"];
	[mreq setValue:(NSString *)didObj forHTTPHeaderField:@"X-Mme-Device-Id"];
	[mreq setValue:(NSString *)didObj forHTTPHeaderField:@"Device-UDID"];
	[mreq setValue:(NSString *)didObj forHTTPHeaderField:@"X-Apple-I-Provisioning-Device-Id"];
	if ([mreq valueForHTTPHeaderField:@"X-Client-UDID"] != nil) {
		[mreq setValue:(NSString *)didObj forHTTPHeaderField:@"X-Client-UDID"];
	}
	if ([mreq valueForHTTPHeaderField:@"X-Apple-Device-Id"] != nil) {
		[mreq setValue:(NSString *)didObj forHTTPHeaderField:@"X-Apple-Device-Id"];
	}
	if ([luObj isKindOfClass:[NSString class]] && [(NSString *)luObj length] > 0) {
		[mreq setValue:(NSString *)luObj forHTTPHeaderField:@"X-Apple-I-MD-LU"];
	}
	if ([mdObj isKindOfClass:[NSString class]] && [(NSString *)mdObj length] > 0 &&
	    [mdmObj isKindOfClass:[NSString class]] && [(NSString *)mdmObj length] > 0) {
		[mreq setValue:(NSString *)mdObj forHTTPHeaderField:@"X-Apple-MD"];
		[mreq setValue:(NSString *)mdmObj forHTTPHeaderField:@"X-Apple-MD-M"];
	}
	rw_gsa_diag_append(hookTag, reqUrlStr.UTF8String, NULL, 0, 1);
	return mreq;
}

static id (*orig_aa_base_req_url_req)(id, SEL);
static id
hook_aa_base_req_url_req(id self, SEL _cmd)
{
	id (*orig_fn)(id, SEL) = __atomic_load_n(&orig_aa_base_req_url_req, __ATOMIC_ACQUIRE);
	id reqObj = orig_fn != NULL ? orig_fn(self, _cmd) : nil;
	if (reqObj == nil || !rw_proc_wants_icloud_identity_align(g_proc) ||
	    rw_anisette_configured_url() == nil || ![reqObj isKindOfClass:[NSURLRequest class]]) {
		return reqObj;
	}
	NSString *reqUrlStr = [(NSURLRequest *)reqObj URL].absoluteString;
	if (reqUrlStr == nil || !rw_url_is_icloud_host_for_proc(g_proc, reqUrlStr.UTF8String)) {
		return reqObj;
	}
	NSMutableURLRequest *mreq = [reqObj isKindOfClass:[NSMutableURLRequest class]]
	    ? (NSMutableURLRequest *)reqObj
	    : [(NSURLRequest *)reqObj mutableCopy];
	if (mreq == nil) {
		return reqObj;
	}
	rw_apply_gsa_identity_to_mreq(mreq, nil, "AAReqAlign");
	return mreq;
}

static void (*orig_aa_add_devid_hdr)(id, SEL);
static void
hook_aa_add_devid_hdr(id self, SEL _cmd)
{
	void (*orig_fn)(id, SEL) = __atomic_load_n(&orig_aa_add_devid_hdr, __ATOMIC_ACQUIRE);
	if (orig_fn != NULL) {
		orig_fn(self, _cmd);
	}
	if (rw_proc_wants_icloud_identity_align(g_proc) &&
	    rw_anisette_configured_url() != nil && [self isKindOfClass:[NSMutableURLRequest class]]) {
		rw_apply_gsa_identity_to_mreq((NSMutableURLRequest *)self, nil, "aa_addDeviceID");
	}
}

static id (*orig_aa_login_delegates_url_req)(id, SEL);
static id
hook_aa_login_delegates_url_req(id self, SEL _cmd)
{
	id (*orig_fn)(id, SEL) = __atomic_load_n(&orig_aa_login_delegates_url_req, __ATOMIC_ACQUIRE);
	id reqObj = orig_fn != NULL ? orig_fn(self, _cmd) : nil;
	return rw_align_aa_token_exchange_req(reqObj, "AALoginDelegatesReq");
}

static id (*orig_aa_login_acct_url_req)(id, SEL);
static id
hook_aa_login_acct_url_req(id self, SEL _cmd)
{
	id (*orig_fn)(id, SEL) = __atomic_load_n(&orig_aa_login_acct_url_req, __ATOMIC_ACQUIRE);
	id reqObj = orig_fn != NULL ? orig_fn(self, _cmd) : nil;
	return rw_align_aa_token_exchange_req(reqObj, "AALoginAccountReq");
}

static id (*orig_lakitu_url_req)(id, SEL);
static id
hook_lakitu_url_req(id self, SEL _cmd)
{
	id (*orig_fn)(id, SEL) = __atomic_load_n(&orig_lakitu_url_req, __ATOMIC_ACQUIRE);
	id reqObj = orig_fn != NULL ? orig_fn(self, _cmd) : nil;
	if (!g_is_sbd || reqObj == nil || rw_anisette_configured_url() == nil ||
	    ![reqObj isKindOfClass:[NSURLRequest class]]) {
		return reqObj;
	}
	NSString *reqUrlStr = [(NSURLRequest *)reqObj URL].absoluteString;
	if (reqUrlStr == nil || !rw_url_is_icloud_host(reqUrlStr.UTF8String)) {
		return reqObj;
	}
	NSMutableURLRequest *mreq = [reqObj isKindOfClass:[NSMutableURLRequest class]]
	    ? (NSMutableURLRequest *)reqObj
	    : [(NSURLRequest *)reqObj mutableCopy];
	if (mreq == nil) {
		return reqObj;
	}
	rw_apply_gsa_identity_to_mreq(mreq, nil, "LakituReq");
	return mreq;
}

static id
rw_dict_get_key_ci(NSDictionary *dict, NSString *key)
{
	if (dict == nil || key == nil) {
		return nil;
	}
	id direct = dict[key];
	if (direct != nil) {
		return direct;
	}
	for (id ek in dict) {
		if ([ek isKindOfClass:[NSString class]] &&
		    [(NSString *)ek caseInsensitiveCompare:key] == NSOrderedSame) {
			return dict[ek];
		}
	}
	return nil;
}

/*
 * Verified 23G90 ABI (0x1b950e41c / 0x1b950e67c):
 * -[AAURLSessionContext URLSession:task:getAppleIDHeadersForResponse:completionHandler:]
 * completionHandler is void (^)(BOOL shouldRetry, NSDictionary *headers).
 */
static void (*orig_aa_ctx_appleid_hdrs)(id, SEL, id, id, id, void (^)(BOOL, NSDictionary *));
static void
hook_aa_ctx_appleid_hdrs(id self, SEL _cmd, id session, id task, id response,
    void (^completionHandler)(BOOL, NSDictionary *))
{
	void (*orig_fn)(id, SEL, id, id, id, void (^)(BOOL, NSDictionary *)) =
	    __atomic_load_n(&orig_aa_ctx_appleid_hdrs, __ATOMIC_ACQUIRE);
	if (orig_fn == NULL) {
		if (completionHandler != nil) {
			completionHandler(NO, nil);
		}
		return;
	}
	NSString *taskUrlStr = nil;
	bool hasClientUdid = false;
	int reqHasAuth = 0;
	int reqHasMd = 0;
	unsigned long reqBodyLen = 0UL;
	if (rw_proc_wants_icloud_identity_align(g_proc) &&
	    rw_anisette_configured_url() != nil && completionHandler != nil && task != nil) {
		id req = nil;
		if ([task respondsToSelector:@selector(currentRequest)]) {
			req = ((id (*)(id, SEL))objc_msgSend)(task, @selector(currentRequest));
		}
		if (req == nil && [task respondsToSelector:@selector(originalRequest)]) {
			req = ((id (*)(id, SEL))objc_msgSend)(task, @selector(originalRequest));
		}
		if ([req isKindOfClass:[NSURLRequest class]]) {
			NSURLRequest *ureq = (NSURLRequest *)req;
			taskUrlStr = ureq.URL.absoluteString;
			hasClientUdid = ([ureq valueForHTTPHeaderField:@"X-Client-UDID"] != nil);
			NSString *authHdr = [ureq valueForHTTPHeaderField:@"Authorization"];
			reqHasAuth = (authHdr != nil && authHdr.length > 0) ? 1 : 0;
			NSString *mdHdr = [ureq valueForHTTPHeaderField:@"X-Apple-MD"];
			reqHasMd = (mdHdr != nil && mdHdr.length > 0) ? 1 : 0;
			reqBodyLen = (unsigned long)ureq.HTTPBody.length;
		}
	}
	if (taskUrlStr == nil || !rw_url_is_icloud_host_for_proc(g_proc, taskUrlStr.UTF8String)) {
		orig_fn(self, _cmd, session, task, response, completionHandler);
		return;
	}
	void (^cb)(BOOL, NSDictionary *) = [completionHandler copy];
	NSString *urlCopy = [taskUrlStr copy];
	orig_fn(self, _cmd, session, task, response, ^(BOOL shouldRetry, NSDictionary *hdrsIn) {
		if (shouldRetry) {
			NSString *gsaCi = nil;
			NSString *gsaDevId = nil;
			NSString *gsaLu = nil;
			if (rw_get_cached_gsa_identity(&gsaCi, &gsaDevId, &gsaLu) &&
			    gsaCi.length > 0 && gsaDevId.length > 0) {
				NSMutableDictionary *m = [hdrsIn isKindOfClass:[NSDictionary class]]
				    ? [hdrsIn mutableCopy]
				    : [NSMutableDictionary dictionaryWithCapacity:10];
				int hadDevId = (rw_dict_get_key_ci(m, @"X-Apple-Device-Id") != nil) ? 1 : 0;
				id srlObj = rw_dict_get_key_ci(m, @"X-Apple-I-SRL-NO");
				unsigned long srlLen = [srlObj isKindOfClass:[NSString class]]
				    ? (unsigned long)[(NSString *)srlObj length] : 0UL;
				int hasNas = (rw_dict_get_key_ci(m, @"X-MMe-Nas-Qualify") != nil) ? 1 : 0;
				int hasNasE = (rw_dict_get_key_ci(m, @"X-MMe-Nas-E") != nil) ? 1 : 0;
				int hasImd = (rw_dict_get_key_ci(m, @"X-Apple-I-MD") != nil &&
				    rw_dict_get_key_ci(m, @"X-Apple-I-MD-M") != nil) ? 1 : 0;
				int hasRinfo = (rw_dict_get_key_ci(m, @"X-Apple-I-MD-RINFO") != nil) ? 1 : 0;

				rw_dict_set_key_ci(m, @"X-MMe-Client-Info", gsaCi);
				rw_dict_set_key_ci(m, @"X-Mme-Device-Id", gsaDevId);
				rw_dict_set_key_ci(m, @"Device-UDID", gsaDevId);
				rw_dict_set_key_ci(m, @"X-Apple-I-Provisioning-Device-Id", gsaDevId);
				if (hadDevId || rw_url_is_icloud_host_for_proc(g_proc, urlCopy.UTF8String)) {
					rw_dict_set_key_ci(m, @"X-Apple-Device-Id", gsaDevId);
				}
				if (hasClientUdid) {
					rw_dict_set_key_ci(m, @"X-Client-UDID", gsaDevId);
				}
				if (gsaLu.length > 0) {
					rw_dict_set_key_ci(m, @"X-Apple-I-MD-LU", gsaLu);
				}
				if (rw_url_is_aa_token_exchange(urlCopy.UTF8String) ||
				    __atomic_fetch_add(&g_icloud_align_log_cnt, 1u, __ATOMIC_RELAXED) < 20u) {
					rw_gsa_diag_append("AAURLSessionCtx", urlCopy.UTF8String, NULL, 0, 1);
				}
				if (rw_url_is_aa_signin_login(urlCopy.UTF8String) ||
				    rw_url_is_aa_login_or_create(urlCopy.UTF8String)) {
					char wbuf[224];
					snprintf(wbuf, sizeof(wbuf),
					    "ep=%s auth=%d md=%d imd=%d rinfo=%d nas=%d nas_e=%d had_devid=%d srl_len=%lu body=%lu",
					    rw_aa_login_safe_endpoint(urlCopy.UTF8String),
					    reqHasAuth, reqHasMd, hasImd, hasRinfo,
					    hasNas, hasNasE, hadDevId, srlLen, reqBodyLen);
					rw_aa_raw_diag_append("AATokenExchWire", wbuf);
				}
				cb(shouldRetry, [m copy]);
				return;
			}
			rw_gsa_diag_append("AAURLSessionCtx", urlCopy.UTF8String, NULL, 0, 0);
		}
		cb(shouldRetry, hdrsIn);
	});
}

/*
 * Align AKAppleIDSession header dictionaries for GSA hosts (gsa/gsas/idmsa.apple.com,
 * including AppStore RemoteUI trustedDeviceSecondaryAuth) and HTTPS *.icloud.com requests
 * in rw_proc_wants_icloud_identity_align() daemons. Ensures X-MMe-Client-Info / Device-Id /
 * X-Apple-I-MD* match the redwood_anisetted identity so neither GSA 2FA RUI nor escrowproxy
 * rejects mismatched headers.
 */
static NSDictionary *
rw_align_appleid_headers_dict(NSDictionary *hdrsIn, NSString *urlCopy, const char *hookTag)
{
	if (urlCopy == nil || !rw_url_wants_aligned_identity(urlCopy.UTF8String) ||
	    rw_anisette_configured_url() == nil) {
		return hdrsIn;
	}
	bool isIcloud = rw_proc_wants_icloud_identity_align(g_proc) &&
	    rw_url_is_icloud_host_for_proc(g_proc, urlCopy.UTF8String);
	bool hasMd = ([hdrsIn isKindOfClass:[NSDictionary class]] &&
	    rw_dict_get_key_ci(hdrsIn, @"X-Apple-I-MD") != nil &&
	    rw_dict_get_key_ci(hdrsIn, @"X-Apple-I-MD-M") != nil);
	NSString *gsaCi = nil;
	NSString *gsaDevId = nil;
	NSString *gsaLu = nil;
	NSDictionary *freshAni = nil;
	if (!hasMd) {
		freshAni = rw_fetch_anisette_headers_ex(true);
		if ([freshAni isKindOfClass:[NSDictionary class]]) {
			id ciObj = freshAni[@"X-Redwood-GSA-Client-Info"];
			id didObj = freshAni[@"X-Redwood-GSA-Device-Id"];
			id luObj = freshAni[@"X-Apple-I-MD-LU"];
			if ([ciObj isKindOfClass:[NSString class]] && [(NSString *)ciObj length] > 0) {
				gsaCi = (NSString *)ciObj;
			}
			if ([didObj isKindOfClass:[NSString class]] && [(NSString *)didObj length] > 0) {
				gsaDevId = (NSString *)didObj;
			}
			if ([luObj isKindOfClass:[NSString class]] && [(NSString *)luObj length] > 0) {
				gsaLu = (NSString *)luObj;
			}
		}
	}
	if (gsaCi == nil || gsaDevId == nil) {
		(void)rw_get_cached_gsa_identity(&gsaCi, &gsaDevId, &gsaLu);
	}
	if (gsaCi.length == 0 || gsaDevId.length == 0) {
		return hdrsIn;
	}
	NSMutableDictionary *m = [hdrsIn isKindOfClass:[NSDictionary class]]
	    ? [hdrsIn mutableCopy]
	    : [NSMutableDictionary dictionaryWithCapacity:10];
	bool hasClientUdid = (rw_dict_get_key_ci(m, @"X-Client-UDID") != nil);
	rw_dict_set_key_ci(m, @"X-MMe-Client-Info", gsaCi);
	rw_dict_set_key_ci(m, @"X-Mme-Device-Id", gsaDevId);
	rw_dict_set_key_ci(m, @"X-Apple-I-Provisioning-Device-Id", gsaDevId);
	if (isIcloud) {
		rw_dict_set_key_ci(m, @"Device-UDID", gsaDevId);
		rw_dict_set_key_ci(m, @"X-Apple-Device-Id", gsaDevId);
		if (hasClientUdid) {
			rw_dict_set_key_ci(m, @"X-Client-UDID", gsaDevId);
		}
	}
	if (gsaLu.length > 0) {
		rw_dict_set_key_ci(m, @"X-Apple-I-MD-LU", gsaLu);
	}
	if (!hasMd && [freshAni isKindOfClass:[NSDictionary class]]) {
		static NSString *const kAniKeys[] = {
			@"X-Apple-I-MD", @"X-Apple-I-MD-M", @"X-Apple-I-MD-RINFO",
		};
		for (size_t i = 0; i < sizeof(kAniKeys) / sizeof(kAniKeys[0]); i++) {
			id v = freshAni[kAniKeys[i]];
			if ([v isKindOfClass:[NSString class]] && [(NSString *)v length] > 0) {
				rw_dict_set_key_ci(m, kAniKeys[i], (NSString *)v);
			}
		}
	}
	if (!isIcloud || __atomic_fetch_add(&g_icloud_align_log_cnt, 1u, __ATOMIC_RELAXED) < 20u) {
		rw_gsa_diag_append(hookTag, urlCopy.UTF8String, NULL, 0, 1);
	}
	return [m copy];
}

static NSDictionary *(*orig_ak_sess_appleid_hdrs_sync)(id, SEL, id);
static NSDictionary *
hook_ak_sess_appleid_hdrs_sync(id self, SEL _cmd, id req)
{
	NSDictionary *(*orig_fn)(id, SEL, id) =
	    __atomic_load_n(&orig_ak_sess_appleid_hdrs_sync, __ATOMIC_ACQUIRE);
	NSDictionary *hdrs = orig_fn != NULL ? orig_fn(self, _cmd, req) : nil;
	if ([req isKindOfClass:[NSURLRequest class]]) {
		NSString *u = [(NSURLRequest *)req URL].absoluteString;
		if (u != nil && rw_url_wants_aligned_identity(u.UTF8String)) {
			return rw_align_appleid_headers_dict(hdrs, u, "AKSessSync");
		}
	}
	return hdrs;
}

static void (*orig_ak_sess_appleid_hdrs_async)(id, SEL, id, id, id, void (^)(BOOL, NSDictionary *));
static void
hook_ak_sess_appleid_hdrs_async(id self, SEL _cmd, id session, id task, id response,
    void (^completionHandler)(BOOL, NSDictionary *))
{
	void (*orig_fn)(id, SEL, id, id, id, void (^)(BOOL, NSDictionary *)) =
	    __atomic_load_n(&orig_ak_sess_appleid_hdrs_async, __ATOMIC_ACQUIRE);
	if (orig_fn == NULL) {
		if (completionHandler != nil) {
			completionHandler(NO, nil);
		}
		return;
	}
	NSString *taskUrlStr = nil;
	if (rw_anisette_configured_url() != nil && completionHandler != nil && task != nil) {
		id req = nil;
		if ([task respondsToSelector:@selector(currentRequest)]) {
			req = ((id (*)(id, SEL))objc_msgSend)(task, @selector(currentRequest));
		}
		if (req == nil && [task respondsToSelector:@selector(originalRequest)]) {
			req = ((id (*)(id, SEL))objc_msgSend)(task, @selector(originalRequest));
		}
		if ([req isKindOfClass:[NSURLRequest class]]) {
			taskUrlStr = [(NSURLRequest *)req URL].absoluteString;
		}
	}
	if (taskUrlStr == nil || !rw_url_wants_aligned_identity(taskUrlStr.UTF8String)) {
		orig_fn(self, _cmd, session, task, response, completionHandler);
		return;
	}
	void (^cb)(BOOL, NSDictionary *) = [completionHandler copy];
	NSString *urlCopy = [taskUrlStr copy];
	orig_fn(self, _cmd, session, task, response, ^(BOOL shouldRetry, NSDictionary *hdrsIn) {
		if (shouldRetry || [hdrsIn isKindOfClass:[NSDictionary class]]) {
			NSDictionary *aligned = rw_align_appleid_headers_dict(hdrsIn, urlCopy, "AKSessCtx");
			cb(shouldRetry, aligned);
			return;
		}
		cb(shouldRetry, hdrsIn);
	});
}

/*
 * iOS 26 CFNetwork local authenticator prefers
 * -URLSession:task:getAppleIDRequestOrHeadersForResponse:completionHandler:
 * with block type v@?B@"NSDictionary"@"NSURLRequest" (verified in 23G90 AuthKit).
 */
static void (*orig_ak_sess_appleid_req_or_hdrs_async)(id, SEL, id, id, id,
    void (^)(BOOL, NSDictionary *, NSURLRequest *));
static void
hook_ak_sess_appleid_req_or_hdrs_async(id self, SEL _cmd, id session, id task, id response,
    void (^completionHandler)(BOOL, NSDictionary *, NSURLRequest *))
{
	void (*orig_fn)(id, SEL, id, id, id, void (^)(BOOL, NSDictionary *, NSURLRequest *)) =
	    __atomic_load_n(&orig_ak_sess_appleid_req_or_hdrs_async, __ATOMIC_ACQUIRE);
	if (orig_fn == NULL) {
		if (completionHandler != nil) {
			completionHandler(NO, nil, nil);
		}
		return;
	}
	NSString *taskUrlStr = nil;
	if (rw_anisette_configured_url() != nil && completionHandler != nil && task != nil) {
		id req = nil;
		if ([task respondsToSelector:@selector(currentRequest)]) {
			req = ((id (*)(id, SEL))objc_msgSend)(task, @selector(currentRequest));
		}
		if (req == nil && [task respondsToSelector:@selector(originalRequest)]) {
			req = ((id (*)(id, SEL))objc_msgSend)(task, @selector(originalRequest));
		}
		if ([req isKindOfClass:[NSURLRequest class]]) {
			taskUrlStr = [(NSURLRequest *)req URL].absoluteString;
		}
	}
	if (taskUrlStr == nil || !rw_url_wants_aligned_identity(taskUrlStr.UTF8String)) {
		orig_fn(self, _cmd, session, task, response, completionHandler);
		return;
	}
	void (^cb)(BOOL, NSDictionary *, NSURLRequest *) = [completionHandler copy];
	NSString *urlCopy = [taskUrlStr copy];
	orig_fn(self, _cmd, session, task, response,
	    ^(BOOL shouldRetry, NSDictionary *hdrsIn, NSURLRequest *reqIn) {
		NSDictionary *hdrsOut = hdrsIn;
		NSURLRequest *reqOut = reqIn;
		if (shouldRetry || [hdrsIn isKindOfClass:[NSDictionary class]]) {
			hdrsOut = rw_align_appleid_headers_dict(hdrsIn, urlCopy, "AKSessReqHdrs");
		}
		if ([reqIn isKindOfClass:[NSURLRequest class]]) {
			NSString *ru = reqIn.URL.absoluteString;
			if (ru != nil && rw_url_wants_aligned_identity(ru.UTF8String)) {
				NSMutableURLRequest *mreq = [reqIn mutableCopy];
				if (mreq != nil) {
					rw_apply_gsa_identity_to_mreq(mreq, nil, "AKSessReq");
					reqOut = [mreq copy];
				}
			}
		}
		cb(shouldRetry, hdrsOut, reqOut);
	});
}

/* Read-only zero-PII diagnostic for AppStore AuthKit RUI responses on GSA hosts */
static void (*orig_ak_rui_process_resp)(id, SEL, id);
static void
hook_ak_rui_process_resp(id self, SEL _cmd, id resp)
{
	void (*orig_fn)(id, SEL, id) =
	    __atomic_load_n(&orig_ak_rui_process_resp, __ATOMIC_ACQUIRE);
	if (orig_fn != NULL) {
		orig_fn(self, _cmd, resp);
	}
	if (!g_is_appstore || ![resp isKindOfClass:[NSHTTPURLResponse class]]) {
		return;
	}
	NSHTTPURLResponse *httpResp = (NSHTTPURLResponse *)resp;
	NSString *u = httpResp.URL.absoluteString;
	if (u == nil || !rw_url_is_gsa_host(u.UTF8String)) {
		return;
	}
	NSDictionary *hdrs = httpResp.allHeaderFields;
	NSString *mdAct = nil;
	NSString *akAct = nil;
	NSString *akErr = nil;
	NSString *ct = nil;
	if ([hdrs isKindOfClass:[NSDictionary class]]) {
		for (id k in hdrs) {
			if (![k isKindOfClass:[NSString class]]) {
				continue;
			}
			id v = hdrs[k];
			if (![v isKindOfClass:[NSString class]]) {
				continue;
			}
			NSString *ks = (NSString *)k;
			if ([ks caseInsensitiveCompare:@"X-Apple-I-MD-Action"] == NSOrderedSame) {
				mdAct = (NSString *)v;
			} else if ([ks caseInsensitiveCompare:@"X-Apple-Action"] == NSOrderedSame ||
			           [ks caseInsensitiveCompare:@"X-Apple-I-RUI-Action"] == NSOrderedSame) {
				akAct = (NSString *)v;
			} else if ([ks caseInsensitiveCompare:@"X-Apple-I-Error-Code"] == NSOrderedSame ||
			           [ks caseInsensitiveCompare:@"X-Apple-Error-Code"] == NSOrderedSame) {
				akErr = (NSString *)v;
			} else if ([ks caseInsensitiveCompare:@"Content-Type"] == NSOrderedSame) {
				ct = (NSString *)v;
			}
		}
	}
	char spath[104];
	rw_gsa_format_safe_path(u.UTF8String, spath, sizeof(spath));
	char line[320];
	int n = snprintf(line, sizeof(line),
	    "[AppStore] ak_rui_resp path=%s http=%ld md_act=%.24s ak_act=%.32s ak_err=%.24s ct=%.40s\n",
	    spath[0] != '\0' ? spath : "none",
	    (long)httpResp.statusCode,
	    mdAct.length > 0 ? mdAct.UTF8String : "none",
	    akAct.length > 0 ? akAct.UTF8String : "none",
	    akErr.length > 0 ? akErr.UTF8String : "none",
	    ct.length > 0 ? ct.UTF8String : "none");
	if (n > 0) {
		size_t wlen = (size_t)n >= sizeof(line) ? (sizeof(line) - 1u) : (size_t)n;
		rw_store_auth_diag_append(line, wlen);
	}
}

/*
 * Extract strictly zero-PII com.apple.mobileme sub-status & token lengths/FNV24 fingerprints
 * from AALoginDelegatesResponse / AALoginAccountResponse responseDictionary.
 */
static void
rw_aa_extract_mm_token_diag(NSDictionary *rd, long *mmStOut,
    unsigned long *mmLenOut, uint32_t *mmH6Out,
    unsigned long *ckLenOut, uint32_t *ckH6Out)
{
	*mmStOut = -9999L;
	*mmLenOut = 0UL;
	*mmH6Out = 0u;
	*ckLenOut = 0UL;
	*ckH6Out = 0u;
	if (![rd isKindOfClass:[NSDictionary class]]) {
		return;
	}
	id dels = rd[@"delegates"];
	id mmObj = [dels isKindOfClass:[NSDictionary class]]
	    ? ((NSDictionary *)dels)[@"com.apple.mobileme"] : nil;
	if (![mmObj isKindOfClass:[NSDictionary class]]) {
		return;
	}
	NSDictionary *mm = (NSDictionary *)mmObj;
	id stObj = mm[@"status"];
	if ([stObj respondsToSelector:@selector(integerValue)]) {
		*mmStOut = (long)[stObj integerValue];
	}
	id sdObj = mm[@"service-data"];
	id tokObj = [sdObj isKindOfClass:[NSDictionary class]]
	    ? ((NSDictionary *)sdObj)[@"tokens"] : nil;
	if (![tokObj isKindOfClass:[NSDictionary class]]) {
		tokObj = mm[@"tokens"];
	}
	if (![tokObj isKindOfClass:[NSDictionary class]]) {
		return;
	}
	NSDictionary *toks = (NSDictionary *)tokObj;
	id mmeTok = toks[@"mmeAuthToken"];
	if ([mmeTok isKindOfClass:[NSString class]] && [(NSString *)mmeTok UTF8String] != NULL) {
		const char *s = [(NSString *)mmeTok UTF8String];
		size_t n = strlen(s);
		*mmLenOut = (unsigned long)n;
		*mmH6Out = rw_diag_fnv24(s, n);
	}
	id ckTok = toks[@"cloudKitToken"];
	if ([ckTok isKindOfClass:[NSString class]] && [(NSString *)ckTok UTF8String] != NULL) {
		const char *s = [(NSString *)ckTok UTF8String];
		size_t n = strlen(s);
		*ckLenOut = (unsigned long)n;
		*ckH6Out = rw_diag_fnv24(s, n);
	}
}

static void (*orig_aa_set_auth_token)(id, SEL, id);
static uint32_t g_aa_set_tok_cnt = 0u;
static void
hook_aa_set_auth_token(id self, SEL _cmd, id token)
{
	void (*orig_fn)(id, SEL, id) = __atomic_load_n(&orig_aa_set_auth_token, __ATOMIC_ACQUIRE);
	if (rw_proc_wants_aa_login_delegates_align(g_proc) &&
	    __atomic_fetch_add(&g_aa_set_tok_cnt, 1u, __ATOMIC_RELAXED) < 48u) {
		unsigned long tlen = 0UL;
		uint32_t th6 = 0u;
		if ([token isKindOfClass:[NSString class]] && [(NSString *)token UTF8String] != NULL) {
			const char *s = [(NSString *)token UTF8String];
			size_t n = strlen(s);
			tlen = (unsigned long)n;
			th6 = rw_diag_fnv24(s, n);
		}
		char buf[96];
		snprintf(buf, sizeof(buf), "len=%lu h6=%06x", tlen, th6);
		rw_aa_raw_diag_append("AASetAuthToken", buf);
	}
	if (orig_fn != NULL) {
		orig_fn(self, _cmd, token);
	}
}

static id (*orig_aa_get_auth_token)(id, SEL);
static uint64_t g_aa_get_tok_last = UINT64_MAX;
static id
hook_aa_get_auth_token(id self, SEL _cmd)
{
	id (*orig_fn)(id, SEL) = __atomic_load_n(&orig_aa_get_auth_token, __ATOMIC_ACQUIRE);
	id ret = orig_fn != NULL ? orig_fn(self, _cmd) : nil;
	if (rw_proc_wants_aa_login_delegates_align(g_proc)) {
		unsigned long tlen = 0UL;
		uint32_t th6 = 0u;
		if ([ret isKindOfClass:[NSString class]] && [(NSString *)ret UTF8String] != NULL) {
			const char *s = [(NSString *)ret UTF8String];
			size_t n = strlen(s);
			tlen = (unsigned long)n;
			th6 = rw_diag_fnv24(s, n);
		}
		uint64_t sig = (((uint64_t)tlen) << 24) | (uint64_t)th6;
		if (__atomic_exchange_n(&g_aa_get_tok_last, sig, __ATOMIC_RELAXED) != sig) {
			char buf[96];
			snprintf(buf, sizeof(buf), "len=%lu h6=%06x", tlen, th6);
			rw_aa_raw_diag_append("AAGetAuthToken", buf);
		}
	}
	return ret;
}

static uint32_t g_aa_http401_cnt = 0u;
static uint32_t g_aa_http200_cnt = 0u;

/*
 * ARC-safe zero-PII observer for 23G90 -[AAResponse initWithHTTPResponse:data:mediaType:]
 * (0x1b951bdb8): records ONLY HTTP status, numeric plist status, safe plist key names,
 * irreversible 24-bit token fingerprints, and strictly sanitized error text.
 */
typedef id (*rw_aa_resp_init_media_fn_t)(__attribute__((ns_consumed)) id, SEL, id, id, id)
    __attribute__((ns_returns_retained));
static rw_aa_resp_init_media_fn_t orig_aa_resp_init_media = NULL;

__attribute__((ns_returns_retained))
static id
hook_aa_resp_init_media(__attribute__((ns_consumed)) id self, SEL _cmd,
    id httpResponse, id data, id mediaType)
{
	rw_aa_resp_init_media_fn_t orig_fn =
	    __atomic_load_n(&orig_aa_resp_init_media, __ATOMIC_ACQUIRE);
	if (orig_fn == NULL) {
		return nil;
	}
	id ret = orig_fn(self, _cmd, httpResponse, data, mediaType);
	if (ret != nil && rw_proc_wants_aa_login_delegates_align(g_proc) &&
	    [httpResponse isKindOfClass:[NSHTTPURLResponse class]]) {
		NSHTTPURLResponse *hr = (NSHTTPURLResponse *)httpResponse;
		NSString *u = hr.URL.absoluteString;
		SEL rdSel = sel_registerName("responseDictionary");
		id rdObj = [ret respondsToSelector:rdSel]
		    ? ((id (*)(id, SEL))objc_msgSend)(ret, rdSel) : nil;
		if (u != nil && rw_url_is_aa_login_delegates(u.UTF8String)) {
			long httpSt = (long)hr.statusCode;
			long plistSt = -9999L;
			int mmOk = -1;
			SEL stSel = sel_registerName("status");
			if ([ret respondsToSelector:stSel]) {
				id stObj = ((id (*)(id, SEL))objc_msgSend)(ret, stSel);
				if ([stObj respondsToSelector:@selector(integerValue)]) {
					plistSt = (long)[stObj integerValue];
				}
			}
			SEL rpSel = sel_registerName("responseParametersForServiceIdentifier:");
			if ([ret respondsToSelector:rpSel]) {
				id mmDict = ((id (*)(id, SEL, id))objc_msgSend)(ret, rpSel, @"com.apple.mobileme");
				if ([mmDict isKindOfClass:[NSDictionary class]]) {
					id mmSt = [(NSDictionary *)mmDict objectForKey:@"status"];
					if ([mmSt respondsToSelector:@selector(integerValue)]) {
						mmOk = ([(id)mmSt integerValue] == 0) ? 1 : 0;
					}
				}
			}
			rw_aa_delegates_diag_append(httpSt, plistSt, mmOk);
			long mmSt2 = -9999L;
			unsigned long mmLen = 0UL, ckLen = 0UL;
			uint32_t mmH6 = 0u, ckH6 = 0u;
			rw_aa_extract_mm_token_diag([rdObj isKindOfClass:[NSDictionary class]] ? (NSDictionary *)rdObj : nil,
			    &mmSt2, &mmLen, &mmH6, &ckLen, &ckH6);
			char tbuf[160];
			snprintf(tbuf, sizeof(tbuf), "ep=loginDelegates mm_st=%ld mm_len=%lu mm_h6=%06x ck_len=%lu ck_h6=%06x",
			    mmSt2, mmLen, mmH6, ckLen, ckH6);
			rw_aa_raw_diag_append("AATokenExchTokens", tbuf);
		} else if (u != nil && (rw_url_is_aa_signin_login(u.UTF8String) ||
		    rw_url_is_aa_login_or_create(u.UTF8String))) {
			long httpSt = (long)hr.statusCode;
			unsigned long dlen = [data isKindOfClass:[NSData class]]
			    ? (unsigned long)[(NSData *)data length] : 0UL;
			char ctBuf[40] = "none";
			NSString *ctStr = [hr valueForHTTPHeaderField:@"Content-Type"];
			if ([ctStr isKindOfClass:[NSString class]] && ctStr.UTF8String != NULL) {
				const char *cs = ctStr.UTF8String;
				size_t cl = strcspn(cs, "; \t\r\n");
				rw_aa_sanitize_diag_text(cs, cl, ctBuf, sizeof(ctBuf));
			}
			char keysBuf[96] = "none";
			char msgBuf[112] = "none";
			if ([rdObj isKindOfClass:[NSDictionary class]]) {
				NSDictionary *rd = (NSDictionary *)rdObj;
				size_t kp = 0u;
				keysBuf[0] = '\0';
				for (id k in rd) {
					if (![k isKindOfClass:[NSString class]]) {
						continue;
					}
					const char *ks = [(NSString *)k UTF8String];
					if (ks == NULL) {
						continue;
					}
					char sk[32];
					rw_aa_sanitize_diag_text(ks, strlen(ks), sk, sizeof(sk));
					if (sk[0] == '\0') {
						continue;
					}
					int wn = snprintf(keysBuf + kp, sizeof(keysBuf) - kp, "%s%s",
					    kp > 0u ? "," : "", sk);
					if (wn <= 0 || kp + (size_t)wn >= sizeof(keysBuf) - 1u) {
						break;
					}
					kp += (size_t)wn;
				}
				if (keysBuf[0] == '\0') {
					strlcpy(keysBuf, "empty", sizeof(keysBuf));
				}
				static NSString *const kMsgKeys[] = {
					@"status-message", @"localizedError", @"errorMessage",
					@"message", @"error", @"title",
				};
				for (size_t mi = 0u; mi < sizeof(kMsgKeys) / sizeof(kMsgKeys[0]); mi++) {
					id mv = rd[kMsgKeys[mi]];
					if ([mv isKindOfClass:[NSString class]] && [(NSString *)mv UTF8String] != NULL) {
						const char *ms = [(NSString *)mv UTF8String];
						rw_aa_sanitize_diag_text(ms, strlen(ms), msgBuf, sizeof(msgBuf));
						if (msgBuf[0] != '\0') {
							break;
						}
					}
				}
			}
			if (strcmp(msgBuf, "none") == 0 && httpSt != 200L &&
			    [data isKindOfClass:[NSData class]] && dlen > 0UL) {
				NSData *nd = (NSData *)data;
				size_t scanLen = (size_t)(dlen > 512UL ? 512UL : dlen);
				rw_aa_sanitize_diag_text((const char *)nd.bytes, scanLen, msgBuf, sizeof(msgBuf));
				if (msgBuf[0] == '\0') {
					strlcpy(msgBuf, "binary", sizeof(msgBuf));
				}
			}
			long mmSt2 = -9999L;
			unsigned long mmLen = 0UL, ckLen = 0UL;
			uint32_t mmH6 = 0u, ckH6 = 0u;
			rw_aa_extract_mm_token_diag([rdObj isKindOfClass:[NSDictionary class]] ? (NSDictionary *)rdObj : nil,
			    &mmSt2, &mmLen, &mmH6, &ckLen, &ckH6);
			char rbuf[352];
			snprintf(rbuf, sizeof(rbuf),
			    "ep=%s http=%ld bytes=%lu ct=%s keys=%s mm_st=%ld mm_len=%lu mm_h6=%06x ck_len=%lu ck_h6=%06x msg=%s",
			    rw_aa_login_safe_endpoint(u.UTF8String),
			    httpSt, dlen, ctBuf, keysBuf, mmSt2, mmLen, mmH6, ckLen, ckH6, msgBuf);
			rw_aa_raw_diag_append("AATokenExchResp", rbuf);
		} else if (u != nil && (long)hr.statusCode == 401L &&
		    strstr(u.UTF8String, "icloud.com") != NULL &&
		    __atomic_fetch_add(&g_aa_http401_cnt, 1u, __ATOMIC_RELAXED) < 24u) {
			char safePath[96] = "other";
			rw_gsa_format_safe_path(u.UTF8String, safePath, sizeof(safePath));
			char msgBuf[96] = "none";
			unsigned long dlen = [data isKindOfClass:[NSData class]]
			    ? (unsigned long)[(NSData *)data length] : 0UL;
			if ([rdObj isKindOfClass:[NSDictionary class]]) {
				NSDictionary *rd = (NSDictionary *)rdObj;
				id mv = rd[@"status-message"] ?: rd[@"localizedError"] ?: rd[@"errorMessage"] ?: rd[@"error"];
				if ([mv isKindOfClass:[NSString class]] && [(NSString *)mv UTF8String] != NULL) {
					rw_aa_sanitize_diag_text([(NSString *)mv UTF8String],
					    strlen([(NSString *)mv UTF8String]), msgBuf, sizeof(msgBuf));
				}
			}
			char ebuf[256];
			snprintf(ebuf, sizeof(ebuf), "path=%s bytes=%lu msg=%s", safePath, dlen, msgBuf);
			rw_aa_raw_diag_append("AAHttp401", ebuf);
		} else if (u != nil && (long)hr.statusCode == 200L &&
		    rw_url_is_icloud_host(u.UTF8String) &&
		    __atomic_fetch_add(&g_aa_http200_cnt, 1u, __ATOMIC_RELAXED) < 16u) {
			char safePath[96] = "other";
			rw_gsa_format_safe_path(u.UTF8String, safePath, sizeof(safePath));
			unsigned long dlen = [data isKindOfClass:[NSData class]]
			    ? (unsigned long)[(NSData *)data length] : 0UL;
			char ebuf[192];
			snprintf(ebuf, sizeof(ebuf), "path=%s bytes=%lu", safePath, dlen);
			rw_aa_raw_diag_append("AAHttp200", ebuf);
		}
	}
	return ret;
}

static volatile int g_passd_all_done = 0;
static volatile int g_pref_all_done = 0;
static volatile int g_akd_all_done = 0;
static bool g_wants_vfx = false;

static void
rw_aa_followup_diag_log(const char *method_tag, id ident)
{
	if (__atomic_fetch_add(&g_gsa_diag_lines, 1, __ATOMIC_RELAXED) >= RW_AKD_GSA_DIAG_MAX_LINES) {
		return;
	}
	char sid[96];
	sid[0] = '\0';
	if ([ident isKindOfClass:[NSString class]]) {
		const char *raw = [(NSString *)ident UTF8String];
		if (raw != NULL) {
			rw_aa_sanitize_diag_text(raw, strlen(raw), sid, sizeof(sid));
		}
	}
	char line[224];
	int n = snprintf(line, sizeof(line), "[%s] %s id=%s\n",
	    g_proc, method_tag != NULL ? method_tag : "AAFollowUpPost",
	    sid[0] != '\0' ? sid : "none");
	if (n > 0) {
		size_t wlen = (size_t)n >= sizeof(line) ? (sizeof(line) - 1u) : (size_t)n;
		rw_gsa_diag_write_line(line, wlen);
	}
}

static void (*orig_aa_fu_post_comp)(id, SEL, id, id, id);
static void
hook_aa_fu_post_comp(id self, SEL _cmd, id ident, id userInfo, id completion)
{
	rw_aa_followup_diag_log("AAFollowUpPost", ident);
	void (*orig_fn)(id, SEL, id, id, id) =
	    __atomic_load_n(&orig_aa_fu_post_comp, __ATOMIC_ACQUIRE);
	if (orig_fn != NULL) {
		orig_fn(self, _cmd, ident, userInfo, completion);
	}
}

static BOOL (*orig_aa_fu_post_err)(id, SEL, id, id, NSError **);
static BOOL
hook_aa_fu_post_err(id self, SEL _cmd, id ident, id userInfo, NSError **error)
{
	rw_aa_followup_diag_log("AAFollowUpPostSync", ident);
	BOOL (*orig_fn)(id, SEL, id, id, NSError **) =
	    __atomic_load_n(&orig_aa_fu_post_err, __ATOMIC_ACQUIRE);
	return orig_fn != NULL ? orig_fn(self, _cmd, ident, userInfo, error) : NO;
}

static void (*orig_aa_fu_post_acct_comp)(id, SEL, id, id, id, id);
static void
hook_aa_fu_post_acct_comp(id self, SEL _cmd, id ident, id account, id userInfo, id completion)
{
	rw_aa_followup_diag_log("AAFollowUpPostAcct", ident);
	void (*orig_fn)(id, SEL, id, id, id, id) =
	    __atomic_load_n(&orig_aa_fu_post_acct_comp, __ATOMIC_ACQUIRE);
	if (orig_fn != NULL) {
		orig_fn(self, _cmd, ident, account, userInfo, completion);
	}
}

static void (*orig_acd_renew_creds)(id, SEL, id, id, id);
static void
hook_acd_renew_creds(id self, SEL _cmd, id account, id options, id completion)
{
	if (g_is_accountsd &&
	    __atomic_fetch_add(&g_gsa_diag_lines, 1, __ATOMIC_RELAXED) < RW_AKD_GSA_DIAG_MAX_LINES) {
		char stype[64];
		stype[0] = '\0';
		char sclient[64];
		sclient[0] = '\0';
		if (account != nil && [account respondsToSelector:@selector(accountType)]) {
			id at = ((id (*)(id, SEL))objc_msgSend)(account, @selector(accountType));
			if (at != nil && [at respondsToSelector:@selector(identifier)]) {
				id tid = ((id (*)(id, SEL))objc_msgSend)(at, @selector(identifier));
				if ([tid isKindOfClass:[NSString class]]) {
					const char *raw = [(NSString *)tid UTF8String];
					if (raw != NULL) {
						rw_aa_sanitize_diag_text(raw, strlen(raw), stype, sizeof(stype));
					}
				}
			}
		}
		if ([self respondsToSelector:@selector(client)]) {
			id cli = ((id (*)(id, SEL))objc_msgSend)(self, @selector(client));
			if (cli != nil && [cli respondsToSelector:@selector(bundleID)]) {
				id bid = ((id (*)(id, SEL))objc_msgSend)(cli, @selector(bundleID));
				if ([bid isKindOfClass:[NSString class]]) {
					const char *raw = [(NSString *)bid UTF8String];
					if (raw != NULL) {
						rw_aa_sanitize_diag_text(raw, strlen(raw), sclient, sizeof(sclient));
					}
				}
			}
		}
		int force = 0;
		if ([options isKindOfClass:[NSDictionary class]]) {
			id fv = [(NSDictionary *)options objectForKey:@"ACRenewCredentialsShouldForceKey"];
			if ([fv respondsToSelector:@selector(boolValue)]) {
				force = [(id)fv boolValue] ? 1 : 0;
			}
		}
		char line[256];
		int n = snprintf(line, sizeof(line), "[accountsd] ACRenewCreds client=%s type=%s force=%d\n",
		    sclient[0] != '\0' ? sclient : "unknown",
		    stype[0] != '\0' ? stype : "unknown", force);
		if (n > 0) {
			size_t wlen = (size_t)n >= sizeof(line) ? (sizeof(line) - 1u) : (size_t)n;
			rw_gsa_diag_write_line(line, wlen);
		}
	}
	void (*orig_fn)(id, SEL, id, id, id) =
	    __atomic_load_n(&orig_acd_renew_creds, __ATOMIC_ACQUIRE);
	if (orig_fn != NULL) {
		orig_fn(self, _cmd, account, options, completion);
	}
}

static void
install_anisette_hooks(void)
{
	static bool done_nat = false;
	static bool done_svc = false;
	static bool done_apc = false;
	static bool done_ams_ani = false;
	static bool done_ams_kb = false;
	static bool done_req_ani = false;
	static bool done_aias = false;
	static bool done_akd_aps = false;
	static bool done_ak_aps_str = false;
	static bool done_baa_dev = false;
	static bool done_baa_signer = false;
	static bool done_baa_data = false;
	static bool done_aa_prov = false;
	static bool done_aa_abs = false;
	static bool done_aa_nac = false;
	static bool done_aa_login_diag = false;
	static bool done_aa_ld_req = false;
	static bool done_aa_la_req = false;
	static bool done_aa_ctx_hdr = false;
	static bool done_aa_resp_diag = false;
	static bool done_aa_set_tok = false;
	static bool done_aa_get_tok = false;
	static bool done_aa_base_req = false;
	static bool done_aa_add_devid = false;
	static bool done_ak_sess = false;
	static bool done_ak_rui_resp = false;
	static bool done_lakitu_req = false;
	static bool done_aa_so_ctrl = false;
	static bool done_aaui_so_del = false;
	static bool done_aaui_conv_del = false;
	static bool done_aaui_dls = false;
	static bool done_aa_ff = false;
	static bool done_aaui_ff = false;
	static bool done_aaui_so_ui = false;
	static bool done_ids_signin = false;
	static bool done_acd_can_rm = false;
	static bool done_acd_renew_diag = false;
	static bool done_aa_fu_diag = false;

	static bool done_akd_codegen = false;

	if (g_is_akd && !done_akd_codegen && objc_getClass("AKAppleIDCodeGenerator") != Nil) {
		done_akd_codegen = true;
		if (rw_hook_method("AKAppleIDCodeGenerator", "generateLoginCode:",
		        true, (IMP)hook_ak_generate_login_code, (IMP *)&orig_ak_generate_login_code)) {
			rw_record_boot_hooks(RW_GRP_AK_APS, 1);
			if (g_store_verbose) {
				rw_log("redwood_store[akd]: +[AKAppleIDCodeGenerator generateLoginCode:] self-2FA hook armed\n");
			}
		}
	}
	if (g_is_akd && !done_akd_aps && objc_getClass("AKAppleIDPushHelperService") != Nil) {
		done_akd_aps = true;
		int pcnt = 0;
		if (rw_hook_method("AKAppleIDPushHelperService", "_publicAPSToken",
		        false, (IMP)hook_ak_public_aps_token, (IMP *)&orig_ak_public_aps_token)) {
			pcnt++;
		}
		if (rw_hook_method("AKAppleIDPushHelperService", "_shouldProcessPushMessage:withAccount:",
		        false, (IMP)hook_ak_should_process_push, (IMP *)&orig_ak_should_process_push)) {
			pcnt++;
		}
		if (pcnt > 0) {
			rw_record_boot_hooks(RW_GRP_AK_APS, pcnt);
			if (g_store_verbose) {
				rw_log("redwood_store[akd]: AKAppleIDPushHelperService hooks armed (%d)\n", pcnt);
			}
		}
	}
	if (rw_proc_wants_baa_hooks(g_proc)) {
		if (!g_is_icloud_kc_only && !g_is_cdpd && !done_ak_aps_str && objc_getClass("AKAppleIDPushHelperService") != Nil) {
			done_ak_aps_str = true;
			if (rw_hook_method("AKAppleIDPushHelperService", "publicAPSTokenString",
			        false, (IMP)hook_ak_public_aps_token_string, (IMP *)&orig_ak_public_aps_token_string)) {
				rw_record_boot_hooks(RW_GRP_AK_APS, 1);
				if (g_store_verbose) {
					rw_log("redwood_store[%s]: AKAppleIDPushHelperService publicAPSTokenString token-file hook armed\n",
					    g_proc);
				}
			}
		}
		if (!done_baa_dev && objc_getClass("AKDevice") != Nil) {
			done_baa_dev = true;
			if (rw_hook_method("AKDevice", "isStrongDeviceIdentitySupported",
			        false, (IMP)hook_ak_device_strong_id, (IMP *)&orig_ak_device_strong_id)) {
				rw_record_boot_hooks(RW_GRP_AK_NAT, 1);
				if (g_store_verbose) {
					rw_log("redwood_store[%s]: AKDevice isStrongDeviceIdentitySupported->NO armed\n", g_proc);
				}
			}
		}
		if (!done_baa_signer && objc_getClass("AKStrongDeviceIdentitySigner") != Nil) {
			done_baa_signer = true;
			if (rw_hook_method("AKStrongDeviceIdentitySigner",
			        "_shouldExcludeBAAForProcessName:requestHostName:completion:",
			        false, (IMP)hook_ak_should_exclude_baa, (IMP *)&orig_ak_should_exclude_baa)) {
				rw_record_boot_hooks(RW_GRP_AK_NAT, 1);
				if (g_store_verbose) {
					rw_log("redwood_store[%s]: AKStrongDeviceIdentitySigner _shouldExcludeBAA->YES armed\n", g_proc);
				}
			}
		}
		if (!done_baa_data && objc_getClass("AKBAAAttestationData") != Nil) {
			done_baa_data = true;
			int bcnt = 0;
			bcnt += rw_hook_method("AKBAAAttestationData", "updateFromAnisetteData:",
			    false, (IMP)hook_baa_update_from_anisette, (IMP *)&orig_baa_update_from_anisette) ? 1 : 0;
			bcnt += rw_hook_method("AKBAAAttestationData", "encodeWithCoder:",
			    false, (IMP)hook_baa_encode_with_coder, (IMP *)&orig_baa_encode_with_coder) ? 1 : 0;
			bcnt += rw_hook_method("AKBAAAttestationData", "allHeaders",
			    false, (IMP)hook_baa_all_headers, (IMP *)&orig_baa_all_headers) ? 1 : 0;
			rw_record_boot_hooks(RW_GRP_AK_NAT, bcnt);
			if (g_store_verbose && bcnt > 0) {
				rw_log("redwood_store[%s]: AKBAAAttestationData Anisette fill/fallback hooks armed (%d)\n",
				    g_proc, bcnt);
			}
		}
	}
	if (rw_proc_wants_aa_hooks(g_proc)) {
		if (!done_aa_prov && objc_getClass("AADeviceProvisioningSession") != Nil) {
			done_aa_prov = true;
			if (rw_hook_method("AADeviceProvisioningSession", "deviceProvisioningInfo",
			        false, (IMP)hook_aa_dev_prov_info, (IMP *)&orig_aa_dev_prov_info)) {
				rw_record_boot_hooks(RW_GRP_AA, 1);
				if (g_store_verbose) {
					rw_log("redwood_store[%s]: AADeviceProvisioningSession opt-in relay armed\n", g_proc);
				}
			}
		}
		if (!done_aa_abs && objc_getClass("AAURLSessionContext") != Nil) {
			done_aa_abs = true;
			if (rw_hook_method("AAURLSessionContext", "_additionalAbsintheHeadersForData:withFlowID:completion:",
			        false, (IMP)hook_aa_absinthe_hdrs, (IMP *)&orig_aa_absinthe_hdrs)) {
				rw_record_boot_hooks(RW_GRP_AA, 1);
				if (g_store_verbose) {
					rw_log("redwood_store[%s]: AAURLSessionContext opt-in Absinthe skip armed\n", g_proc);
				}
			}
		}
		if (!done_aa_fu_diag && objc_getClass("AAFollowUpController") != Nil) {
			done_aa_fu_diag = true;
			int fcnt = 0;
			fcnt += rw_hook_method("AAFollowUpController", "postFollowUpWithIdentifier:userInfo:completion:",
			    false, (IMP)hook_aa_fu_post_comp, (IMP *)&orig_aa_fu_post_comp) ? 1 : 0;
			fcnt += rw_hook_method("AAFollowUpController", "postFollowUpWithIdentifier:userInfo:error:",
			    false, (IMP)hook_aa_fu_post_err, (IMP *)&orig_aa_fu_post_err) ? 1 : 0;
			fcnt += rw_hook_method("AAFollowUpController", "postFollowUpWithIdentifier:forAccount:userInfo:completion:",
			    false, (IMP)hook_aa_fu_post_acct_comp, (IMP *)&orig_aa_fu_post_acct_comp) ? 1 : 0;
			rw_record_boot_hooks(RW_GRP_AA, fcnt);
		}
	}
	if (rw_proc_wants_nac_signer_hooks(g_proc)) {
		if (!done_aa_nac && objc_getClass("AAAbsintheSigner") != Nil) {
			done_aa_nac = true;
			if (rw_hook_method("AAAbsintheSigner", "signatureForData:completion:",
			        false, (IMP)hook_aa_absinthe_signer_sig, (IMP *)&orig_aa_absinthe_signer_sig)) {
				rw_record_boot_hooks(RW_GRP_AA, 1);
				if (g_store_verbose) {
					rw_log("redwood_store[%s]: AAAbsintheSigner diag+optional loopback bridge armed\n", g_proc);
				}
			}
		}
		if (!done_aa_login_diag && objc_getClass("AALoginAccountResponse") != Nil) {
			done_aa_login_diag = true;
			if (rw_hook_method("AALoginAccountResponse", "_parseResponse:responseBody:",
			        false, (IMP)hook_aa_login_acct_parse, (IMP *)&orig_aa_login_acct_parse)) {
				rw_record_boot_hooks(RW_GRP_AA, 1);
			}
		}
	}
	if (rw_proc_wants_signout_hooks(g_proc)) {
		if (!done_aa_so_ctrl && objc_getClass("AASignOutFlowController") != Nil) {
			done_aa_so_ctrl = true;
			if (rw_hook_method("AASignOutFlowController", "signOutAppleAccount:completion:",
			        false, (IMP)hook_aa_so_start, (IMP *)&orig_aa_so_start)) {
				rw_record_boot_hooks(RW_GRP_AA, 1);
			}
		}
		if (!done_aaui_so_del && objc_getClass("AAUISignOutFlowControllerDelegate") != Nil) {
			done_aaui_so_del = true;
			if (rw_hook_method("AAUISignOutFlowControllerDelegate", "_completedRestoreFromiCloud:",
			        false, (IMP)hook_aaui_completed_restore, (IMP *)&orig_aaui_completed_restore)) {
				rw_record_boot_hooks(RW_GRP_AA, 1);
			}
		}
		if (!done_aaui_conv_del && objc_getClass("AAUIAccountConversionSignOutFlowControllerDelegate") != Nil) {
			done_aaui_conv_del = true;
			if (rw_hook_method("AAUIAccountConversionSignOutFlowControllerDelegate", "_completedRestoreFromiCloud:",
			        false, (IMP)hook_aaui_conv_completed_restore, (IMP *)&orig_aaui_conv_completed_restore)) {
				rw_record_boot_hooks(RW_GRP_AA, 1);
			}
		}
		if (!done_aaui_dls && objc_getClass("AAUIDeviceLocatorService") != Nil) {
			done_aaui_dls = true;
			int dcnt = 0;
			dcnt += rw_hook_method("AAUIDeviceLocatorService", "isStateKnown",
			    false, (IMP)hook_aaui_dls_state_known, (IMP *)&orig_aaui_dls_state_known) ? 1 : 0;
			dcnt += rw_hook_method("AAUIDeviceLocatorService", "isEnabled",
			    false, (IMP)hook_aaui_dls_enabled, (IMP *)&orig_aaui_dls_enabled) ? 1 : 0;
			rw_record_boot_hooks(RW_GRP_AA, dcnt);
		}
		if (!done_aa_ff && objc_getClass("AAFeatureFlags") != Nil) {
			done_aa_ff = true;
			if (rw_hook_method("AAFeatureFlags", "isBetterSignOutEnabled",
			        true, (IMP)hook_aa_better_signout, (IMP *)&orig_aa_better_signout)) {
				rw_record_boot_hooks(RW_GRP_AA, 1);
			}
		}
		if (!done_aaui_ff && objc_getClass("AAUIFeatureFlags") != Nil) {
			done_aaui_ff = true;
			if (rw_hook_method("AAUIFeatureFlags", "isSignOutRedesignEnabled",
			        true, (IMP)hook_aaui_signout_redesign, (IMP *)&orig_aaui_signout_redesign)) {
				rw_record_boot_hooks(RW_GRP_AA, 1);
			}
		}
		if (!done_aaui_so_ui && objc_getClass("AAUISignOutController") != Nil) {
			done_aaui_so_ui = true;
			if (rw_hook_method("AAUISignOutController", "_dataclassOptions",
			        false, (IMP)hook_aaui_so_dataclass_opts, (IMP *)&orig_aaui_so_dataclass_opts)) {
				rw_record_boot_hooks(RW_GRP_AA, 1);
			}
		}
		if (g_is_preferences && !done_ids_signin && objc_getClass("IDSSignInController") != Nil) {
			done_ids_signin = true;
			int icnt = 0;
			icnt += rw_hook_method("IDSSignInController", "signInTimeout",
			    false, (IMP)hook_ids_signin_timeout, (IMP *)&orig_ids_signin_timeout) ? 1 : 0;
			icnt += rw_hook_method("IDSSignInController",
			    "signInUsername:withProvidedCredential:onService:waitUntilRegistered:completion:",
			    false, (IMP)hook_ids_signin_cred, (IMP *)&orig_ids_signin_cred) ? 1 : 0;
			icnt += rw_hook_method("IDSSignInController",
			    "signInUsername:onService:waitUntilRegistered:withCompletion:",
			    false, (IMP)hook_ids_signin_user, (IMP *)&orig_ids_signin_user) ? 1 : 0;
			rw_record_boot_hooks(RW_GRP_AA, icnt);
		}
	}
	if (g_is_accountsd && !done_acd_can_rm && objc_getClass("ACDAccountNotifier") != Nil) {
		done_acd_can_rm = true;
		if (rw_hook_method("ACDAccountNotifier", "canRemoveAccount:inStore:error:",
		        false, (IMP)hook_acd_can_remove, (IMP *)&orig_acd_can_remove)) {
			rw_record_boot_hooks(RW_GRP_AA, 1);
		}
	}
	if (g_is_accountsd && !done_acd_renew_diag && objc_getClass("ACDAccountStore") != Nil) {
		done_acd_renew_diag = true;
		if (rw_hook_method("ACDAccountStore", "renewCredentialsForAccount:options:completion:",
		        false, (IMP)hook_acd_renew_creds, (IMP *)&orig_acd_renew_creds)) {
			rw_record_boot_hooks(RW_GRP_AA, 1);
		}
	}
	if (rw_proc_wants_icloud_identity_align(g_proc) && !g_is_cloudd) {
		if (!done_aa_base_req && objc_getClass("AARequest") != Nil) {
			done_aa_base_req = true;
			if (rw_hook_method("AARequest", "urlRequest",
			        false, (IMP)hook_aa_base_req_url_req, (IMP *)&orig_aa_base_req_url_req)) {
				rw_record_boot_hooks(RW_GRP_AA, 1);
			}
		}
		if (!done_aa_add_devid && objc_getClass("NSMutableURLRequest") != Nil) {
			if (rw_hook_method("NSMutableURLRequest", "aa_addDeviceIDHeader",
			        false, (IMP)hook_aa_add_devid_hdr, (IMP *)&orig_aa_add_devid_hdr)) {
				done_aa_add_devid = true;
				rw_record_boot_hooks(RW_GRP_AA, 1);
			}
		}
		if (!done_aa_ctx_hdr && objc_getClass("AAURLSessionContext") != Nil) {
			done_aa_ctx_hdr = true;
			if (rw_hook_method("AAURLSessionContext",
			        "URLSession:task:getAppleIDHeadersForResponse:completionHandler:",
			        false, (IMP)hook_aa_ctx_appleid_hdrs, (IMP *)&orig_aa_ctx_appleid_hdrs)) {
				rw_record_boot_hooks(RW_GRP_AA, 1);
			}
		}
		if (g_is_sbd && !done_lakitu_req && objc_getClass("LakituRequest") != Nil) {
			done_lakitu_req = true;
			if (rw_hook_method("LakituRequest", "urlRequest",
			        false, (IMP)hook_lakitu_url_req, (IMP *)&orig_lakitu_url_req)) {
				rw_record_boot_hooks(RW_GRP_AA, 1);
			}
		}
	}
	if (g_is_appstore || g_is_akd || (rw_proc_wants_icloud_identity_align(g_proc) && !g_is_cloudd)) {
		if (!done_ak_sess && objc_getClass("AKAppleIDSession") != Nil) {
			done_ak_sess = true;
			int scnt = 0;
			scnt += rw_hook_method("AKAppleIDSession", "appleIDHeadersForRequest:",
			    false, (IMP)hook_ak_sess_appleid_hdrs_sync, (IMP *)&orig_ak_sess_appleid_hdrs_sync) ? 1 : 0;
			scnt += rw_hook_method("AKAppleIDSession",
			    "URLSession:task:getAppleIDHeadersForResponse:completionHandler:",
			    false, (IMP)hook_ak_sess_appleid_hdrs_async, (IMP *)&orig_ak_sess_appleid_hdrs_async) ? 1 : 0;
			scnt += rw_hook_method("AKAppleIDSession",
			    "URLSession:task:getAppleIDRequestOrHeadersForResponse:completionHandler:",
			    false, (IMP)hook_ak_sess_appleid_req_or_hdrs_async,
			    (IMP *)&orig_ak_sess_appleid_req_or_hdrs_async) ? 1 : 0;
			rw_record_boot_hooks(RW_GRP_AK_REQ, scnt);
		}
	}
	if (g_is_appstore && !done_ak_rui_resp &&
	    objc_getClass("AKAppleIDServerResourceLoadDelegate") != Nil) {
		if (rw_hook_method("AKAppleIDServerResourceLoadDelegate", "processResponse:",
		        false, (IMP)hook_ak_rui_process_resp, (IMP *)&orig_ak_rui_process_resp)) {
			done_ak_rui_resp = true;
			rw_record_boot_hooks(RW_GRP_AK_REQ, 1);
		}
	}
	if (rw_proc_wants_aa_login_delegates_align(g_proc)) {
		if (!done_aa_ld_req && objc_getClass("AALoginDelegatesRequest") != Nil) {
			done_aa_ld_req = true;
			if (rw_hook_method("AALoginDelegatesRequest", "urlRequest",
			        false, (IMP)hook_aa_login_delegates_url_req, (IMP *)&orig_aa_login_delegates_url_req)) {
				rw_record_boot_hooks(RW_GRP_AA, 1);
			}
		}
		if (!done_aa_la_req && objc_getClass("AALoginAccountRequest") != Nil) {
			done_aa_la_req = true;
			if (rw_hook_method("AALoginAccountRequest", "urlRequest",
			        false, (IMP)hook_aa_login_acct_url_req, (IMP *)&orig_aa_login_acct_url_req)) {
				rw_record_boot_hooks(RW_GRP_AA, 1);
			}
		}
		if (!done_aa_resp_diag && objc_getClass("AAResponse") != Nil) {
			done_aa_resp_diag = true;
			if (rw_hook_method("AAResponse", "initWithHTTPResponse:data:mediaType:",
			        false, (IMP)hook_aa_resp_init_media, (IMP *)&orig_aa_resp_init_media)) {
				rw_record_boot_hooks(RW_GRP_AA, 1);
			}
		}
		if (!done_aa_set_tok && objc_getClass("ACAccount") != Nil) {
			if (rw_hook_method("ACAccount", "aa_setAuthToken:",
			        false, (IMP)hook_aa_set_auth_token, (IMP *)&orig_aa_set_auth_token)) {
				done_aa_set_tok = true;
				rw_record_boot_hooks(RW_GRP_AA, 1);
			}
		}
		if (!done_aa_get_tok && objc_getClass("ACAccount") != Nil) {
			if (rw_hook_method("ACAccount", "aa_authToken",
			        false, (IMP)hook_aa_get_auth_token, (IMP *)&orig_aa_get_auth_token)) {
				done_aa_get_tok = true;
				rw_record_boot_hooks(RW_GRP_AA, 1);
			}
		}
	}

	if (!done_nat && objc_getClass("AKNativeAnisetteService") != Nil) {
		done_nat = true;
		int cnt = 0;
		cnt += rw_hook_method("AKNativeAnisetteService", "fetchAnisetteDataAndProvisionIfNecessary:withCompletion:",
		    false, (IMP)hook_nat_fetch, (IMP *)&orig_nat_fetch) ? 1 : 0;
		cnt += rw_hook_method("AKNativeAnisetteService", "provisionAnisetteWithCompletion:",
		    false, (IMP)hook_nat_prov, (IMP *)&orig_nat_prov) ? 1 : 0;
		cnt += rw_hook_method("AKNativeAnisetteService", "syncAnisetteWithSIMData:completion:",
		    false, (IMP)hook_nat_sync, (IMP *)&orig_nat_sync) ? 1 : 0;
		cnt += rw_hook_method("AKNativeAnisetteService", "eraseAnisetteWithCompletion:",
		    false, (IMP)hook_nat_erase, (IMP *)&orig_nat_erase) ? 1 : 0;
		cnt += rw_hook_method("AKNativeAnisetteService", "legacyAnisetteDataForDSID:withCompletion:",
		    false, (IMP)hook_nat_legacy, (IMP *)&orig_nat_legacy) ? 1 : 0;
		cnt += rw_hook_method("AKNativeAnisetteService", "fetchAttestationDataForRequestData:completion:",
		    false, (IMP)hook_nat_att_req, (IMP *)&orig_nat_att_req) ? 1 : 0;
		cnt += rw_hook_method("AKNativeAnisetteService", "_tq_anisetteDataWithRoutingInfoForLastKnownDSIDWithError:",
		    false, (IMP)hook_nat_tq_last_dsid, (IMP *)&orig_nat_tq_last_dsid) ? 1 : 0;
		cnt += rw_hook_method("AKNativeAnisetteService", "_tq_anisetteDataForDSID:withError:",
		    false, (IMP)hook_nat_tq_for_dsid, (IMP *)&orig_nat_tq_for_dsid) ? 1 : 0;
		cnt += rw_hook_method("AKNativeAnisetteService", "resetDeviceIdentityWithCompletion:",
		    false, (IMP)hook_nat_reset_id, (IMP *)&orig_nat_reset_id) ? 1 : 0;
		if (rw_proc_wants_baa_hooks(g_proc)) {
			cnt += rw_hook_method("AKNativeAnisetteService", "_isProcessExemptedFromVMBAA",
			    false, (IMP)hook_nat_vm_baa_exempt, (IMP *)&orig_nat_vm_baa_exempt) ? 1 : 0;
		}
		rw_record_boot_hooks(RW_GRP_AK_NAT, cnt);
		if (g_store_verbose) {
			rw_log("redwood_store[%s]: AKNativeAnisetteService opt-in relay armed (%d)\n", g_proc, cnt);
		}
	}
	if (!done_svc && objc_getClass("AKAnisetteProvisioningService") != Nil) {
		done_svc = true;
		int cnt = 0;
		cnt += rw_hook_method("AKAnisetteProvisioningService", "fetchAnisetteDataForContext:provisionIfNecessary:withCompletion:",
		    false, (IMP)hook_svc_fetch, (IMP *)&orig_svc_fetch) ? 1 : 0;
		cnt += rw_hook_method("AKAnisetteProvisioningService", "provisionAnisetteForContext:withCompletion:",
		    false, (IMP)hook_svc_prov, (IMP *)&orig_svc_prov) ? 1 : 0;
		cnt += rw_hook_method("AKAnisetteProvisioningService", "syncAnisetteForContext:withSIMData:completion:",
		    false, (IMP)hook_svc_sync, (IMP *)&orig_svc_sync) ? 1 : 0;
		cnt += rw_hook_method("AKAnisetteProvisioningService", "fetchAnisetteDataAndProvisionIfNecessary:device:completion:",
		    false, (IMP)hook_svc_fetch_dev, (IMP *)&orig_svc_fetch_dev) ? 1 : 0;
		cnt += rw_hook_method("AKAnisetteProvisioningService", "_fetchAnisetteDataAndProvisionIfNecessary:device:completion:",
		    false, (IMP)hook_svc_ifetch_dev, (IMP *)&orig_svc_ifetch_dev) ? 1 : 0;
		cnt += rw_hook_method("AKAnisetteProvisioningService", "anisetteDataForDevice:provisionIfNecessary:",
		    false, (IMP)hook_svc_sync_dev_data, (IMP *)&orig_svc_sync_dev_data) ? 1 : 0;
		cnt += rw_hook_method("AKAnisetteProvisioningService", "provisionAnisetteForDevice:completion:",
		    false, (IMP)hook_svc_prov_dev, (IMP *)&orig_svc_prov_dev) ? 1 : 0;
		cnt += rw_hook_method("AKAnisetteProvisioningService", "syncAnisetteWithSIMData:device:completion:",
		    false, (IMP)hook_svc_sync_dev, (IMP *)&orig_svc_sync_dev) ? 1 : 0;
		cnt += rw_hook_method("AKAnisetteProvisioningService", "eraseAnisetteForDevice:completion:",
		    false, (IMP)hook_svc_erase_dev, (IMP *)&orig_svc_erase_dev) ? 1 : 0;
		cnt += rw_hook_method("AKAnisetteProvisioningService", "resetDeviceIdentityWithCompletion:",
		    false, (IMP)hook_svc_reset_id, (IMP *)&orig_svc_reset_id) ? 1 : 0;
		cnt += rw_hook_method("AKAnisetteProvisioningService", "setTimeAdjustmentWithServerTime:completion:",
		    false, (IMP)hook_svc_set_time_adj, (IMP *)&orig_svc_set_time_adj) ? 1 : 0;
		cnt += rw_hook_method("AKAnisetteProvisioningService", "refreshBAADeviceTokenWithCompletion:",
		    false, (IMP)hook_svc_refresh_baa, (IMP *)&orig_svc_refresh_baa) ? 1 : 0;
		cnt += rw_hook_method("AKAnisetteProvisioningService", "legacyAnisetteDataForDSID:device:completion:",
		    false, (IMP)hook_svc_legacy_dev, (IMP *)&orig_svc_legacy_dev) ? 1 : 0;
		cnt += rw_hook_method("AKAnisetteProvisioningService", "legacyAnisetteDataForContext:DSID:withCompletion:",
		    false, (IMP)hook_svc_legacy_ctx, (IMP *)&orig_svc_legacy_ctx) ? 1 : 0;
		cnt += rw_hook_method("AKAnisetteProvisioningService", "attestationDataForRequestData:completion:",
		    false, (IMP)hook_svc_att_req, (IMP *)&orig_svc_att_req) ? 1 : 0;
		cnt += rw_hook_method("AKAnisetteProvisioningService", "_attestationDataForRequestData:completion:",
		    false, (IMP)hook_svc_iatt_req, (IMP *)&orig_svc_iatt_req) ? 1 : 0;
		cnt += rw_hook_method("AKAnisetteProvisioningService", "attestationDataForDevice:withRequest:completion:",
		    false, (IMP)hook_svc_att_dev, (IMP *)&orig_svc_att_dev) ? 1 : 0;
		rw_record_boot_hooks(RW_GRP_AK_SVC, cnt);
		if (g_store_verbose) {
			rw_log("redwood_store[%s]: AKAnisetteProvisioningService XPC relay armed (%d)\n", g_proc, cnt);
		}
	}
	if (!done_apc && objc_getClass("AKAnisetteProvisioningController") != Nil) {
		done_apc = true;
		int cnt = 0;
		cnt += rw_hook_method("AKAnisetteProvisioningController", "anisetteDataWithError:",
		    false, (IMP)hook_apc_data_err, (IMP *)&orig_apc_data_err) ? 1 : 0;
		cnt += rw_hook_method("AKAnisetteProvisioningController", "anisetteDataWithCompletion:",
		    false, (IMP)hook_apc_data_comp, (IMP *)&orig_apc_data_comp) ? 1 : 0;
		cnt += rw_hook_method("AKAnisetteProvisioningController", "anisetteDataForURLRequest:error:",
		    false, (IMP)hook_apc_req_err, (IMP *)&orig_apc_req_err) ? 1 : 0;
		cnt += rw_hook_method("AKAnisetteProvisioningController", "anisetteDataForURLRequest:completion:",
		    false, (IMP)hook_apc_req_comp, (IMP *)&orig_apc_req_comp) ? 1 : 0;
		cnt += rw_hook_method("AKAnisetteProvisioningController", "fetchAnisetteDataAndProvisionIfNecessary:error:",
		    false, (IMP)hook_apc_fetch_err, (IMP *)&orig_apc_fetch_err) ? 1 : 0;
		cnt += rw_hook_method("AKAnisetteProvisioningController", "fetchAnisetteDataAndProvisionIfNecessary:withCompletion:",
		    false, (IMP)hook_apc_fetch_comp, (IMP *)&orig_apc_fetch_comp) ? 1 : 0;
		cnt += rw_hook_method("AKAnisetteProvisioningController", "_fetchAnisetteDataAndProvisionIfNecessary:error:",
		    false, (IMP)hook_apc_ifetch_err, (IMP *)&orig_apc_ifetch_err) ? 1 : 0;
		cnt += rw_hook_method("AKAnisetteProvisioningController", "_fetchAnisetteDataAndProvisionIfNecessary:withCompletion:",
		    false, (IMP)hook_apc_ifetch_comp, (IMP *)&orig_apc_ifetch_comp) ? 1 : 0;
		cnt += rw_hook_method("AKAnisetteProvisioningController", "legacyAnisetteDataForDSID:withCompletion:",
		    false, (IMP)hook_apc_legacy_comp, (IMP *)&orig_apc_legacy_comp) ? 1 : 0;
		cnt += rw_hook_method("AKAnisetteProvisioningController", "syncWithSIMData:completion:",
		    false, (IMP)hook_apc_sync_comp, (IMP *)&orig_apc_sync_comp) ? 1 : 0;
		cnt += rw_hook_method("AKAnisetteProvisioningController", "eraseWithCompletion:",
		    false, (IMP)hook_apc_erase_comp, (IMP *)&orig_apc_erase_comp) ? 1 : 0;
		cnt += rw_hook_method("AKAnisetteProvisioningController", "resetDeviceIdentityWithCompletion:",
		    false, (IMP)hook_apc_reset_id, (IMP *)&orig_apc_reset_id) ? 1 : 0;
		cnt += rw_hook_method("AKAnisetteProvisioningController", "setTimeAdjustmentWithServerTime:completion:",
		    false, (IMP)hook_apc_set_time_adj, (IMP *)&orig_apc_set_time_adj) ? 1 : 0;
		cnt += rw_hook_method("AKAnisetteProvisioningController", "refreshBAADeviceTokenWithCompletion:",
		    false, (IMP)hook_apc_refresh_baa, (IMP *)&orig_apc_refresh_baa) ? 1 : 0;
		cnt += rw_hook_method("AKAnisetteProvisioningController", "provisionWithCompletion:",
		    false, (IMP)hook_apc_prov_comp, (IMP *)&orig_apc_prov_comp) ? 1 : 0;
		rw_record_boot_hooks(RW_GRP_AK_APC, cnt);
		if (g_store_verbose) {
			rw_log("redwood_store[%s]: AKAnisetteProvisioningController opt-in relay armed (%d)\n", g_proc, cnt);
		}
	}
	if (!done_req_ani && objc_getClass("AKAnisetteData") != Nil) {
		int rcnt = 0;
		rcnt += rw_hook_method("NSMutableURLRequest", "ak_addAnisetteHeaders",
		    false, (IMP)hook_ak_add_anisette_hdrs, (IMP *)&orig_ak_add_anisette_hdrs) ? 1 : 0;
		rcnt += rw_hook_method("NSMutableURLRequest", "ak_addAttestationDataHeaders",
		    false, (IMP)hook_ak_add_attest_hdrs, (IMP *)&orig_ak_add_attest_hdrs) ? 1 : 0;
		rcnt += rw_hook_method("NSMutableURLRequest", "ak_addClientInfoHeader",
		    false, (IMP)hook_ak_add_client_info_hdr, (IMP *)&orig_ak_add_client_info_hdr) ? 1 : 0;
		rcnt += rw_hook_method("NSMutableURLRequest", "ak_addDeviceUDIDHeader",
		    false, (IMP)hook_ak_add_device_udid_hdr, (IMP *)&orig_ak_add_device_udid_hdr) ? 1 : 0;
		rcnt += rw_hook_method("NSMutableURLRequest", "ak_addProvisioningUDIDHeader",
		    false, (IMP)hook_ak_add_prov_udid_hdr, (IMP *)&orig_ak_add_prov_udid_hdr) ? 1 : 0;
		if (rcnt > 0) {
			done_req_ani = true;
			rw_record_boot_hooks(RW_GRP_AK_REQ, rcnt);
			if (g_store_verbose) {
				rw_log("redwood_store[%s]: NSMutableURLRequest AuthKit GSA header hooks armed (%d)\n",
				    g_proc, rcnt);
			}
		}
	}
	if (g_is_akd && !done_aias && objc_getClass("AIASSession") != Nil) {
		if (rw_hook_method("AIASSession",
		        "requestWithURL:data:clientInfo:proxiedClientInfo:companionClientInfo:appleITeamId:appleIClientId:additionalHeaders:",
		        false, (IMP)hook_aias_request_with_url, (IMP *)&orig_aias_req_with_url)) {
			done_aias = true;
			int respDelCnt = 0;
			respDelCnt += rw_hook_method("AIASSession",
			    "URLSession:dataTask:didReceiveResponse:completionHandler:",
			    false, (IMP)hook_aias_did_recv_resp, (IMP *)&orig_aias_did_recv_resp) ? 1 : 0;
			respDelCnt += rw_hook_method("AIASSession",
			    "URLSession:dataTask:didReceiveData:",
			    false, (IMP)hook_aias_did_recv_data, (IMP *)&orig_aias_did_recv_data) ? 1 : 0;
			respDelCnt += rw_hook_method("AIASSession",
			    "URLSession:task:didCompleteWithError:",
			    false, (IMP)hook_aias_did_complete, (IMP *)&orig_aias_did_complete) ? 1 : 0;
			int plistFb = 0;
			if (respDelCnt < 3) {
				plistFb = rw_hook_method("NSPropertyListSerialization",
				    "propertyListWithData:options:format:error:",
				    true, (IMP)hook_plist_with_data, (IMP *)&orig_plist_with_data) ? 1 : 0;
			}
			rw_record_boot_hooks(RW_GRP_AK_REQ, 1 + respDelCnt + plistFb);
			rw_log("redwood_store[akd]: AIASSession GSA hooks armed (req=1 resp_del=%d plist_fb=%d)\n",
			    respDelCnt, plistFb);
		}
	}
	if (!done_ams_ani && !g_is_icloud_kc_only && !g_is_cdpd && objc_getClass("AMSAnisette") != Nil) {
		int cnt = 0;
		/* Do NOT short-circuit +headersForRequest:account:type:bag: so stock AMS merges both V1 MD & V1.5 AMD */
		cnt += rw_hook_method("AMSAnisette", "_headersForRequest:account:type:",
		    true, (IMP)hook_ams_anisette_ihdrs, (IMP *)&orig_ams_anisette_ihdrs) ? 1 : 0;
		cnt += rw_hook_method("AMSAnisette", "_handleActionName:actionData:account:type:bag:",
		    true, (IMP)hook_ams_ani_handle_action, (IMP *)&orig_ams_ani_handle_action) ? 1 : 0;
		cnt += rw_hook_method("AMSAnisette", "_eraseProvisioningForType:account:",
		    true, (IMP)hook_ams_ani_erase, (IMP *)&orig_ams_ani_erase) ? 1 : 0;
		cnt += rw_hook_method("AMSAnisette", "_syncMachineWithActionData:type:account:bag:",
		    true, (IMP)hook_ams_ani_sync, (IMP *)&orig_ams_ani_sync) ? 1 : 0;
		if (objc_getClass("AMSAnisetteProvisionTask") != Nil) {
			cnt += rw_hook_method("AMSAnisetteProvisionTask", "_startProvisioningWithOutputSessionID:error:",
			    false, (IMP)hook_ams_prov_start, (IMP *)&orig_ams_prov_start) ? 1 : 0;
			cnt += rw_hook_method("AMSAnisetteProvisionTask", "_processFinishProvisioningResult:sessionID:error:",
			    false, (IMP)hook_ams_prov_finish, (IMP *)&orig_ams_prov_finish) ? 1 : 0;
		}
		if (cnt > 0) {
			done_ams_ani = true;
			rw_record_boot_hooks(RW_GRP_AMS_ANI, cnt);
			if (g_store_verbose) {
				rw_log("redwood_store[%s]: AMSAnisette V1+V1.5 & ProvisionTask opt-in relay armed (%d)\n", g_proc, cnt);
			}
		}
	}
	if (!done_ams_kb && g_is_store_proc && objc_getClass("AMSKeybag") != Nil) {
		int cnt = 0;
		cnt += rw_hook_method("AMSKeybag", "keybagSyncDataWithAccountID:transactionType:error:",
		    false, (IMP)hook_kb_sync_acct, (IMP *)&orig_kb_sync_acct) ? 1 : 0;
		cnt += rw_hook_method("AMSKeybag", "keybagSyncData:transactionType:outError:",
		    false, (IMP)hook_kb_sync_legacy, (IMP *)&orig_kb_sync_legacy) ? 1 : 0;
		cnt += rw_hook_method("AMSKeybag", "keybagSyncDataWithAccountID:transactionType:errorForSwift:",
		    false, (IMP)hook_kb_sync_swift, (IMP *)&orig_kb_sync_swift) ? 1 : 0;
		cnt += rw_hook_method("AMSKeybag", "importKeybagWithData:error:",
		    false, (IMP)hook_kb_import, (IMP *)&orig_kb_import) ? 1 : 0;
		cnt += rw_hook_method("AMSKeybag", "importKeybagData:outError:",
		    false, (IMP)hook_kb_import_legacy, (IMP *)&orig_kb_import_legacy) ? 1 : 0;
		if (cnt > 0) {
			done_ams_kb = true;
			rw_record_boot_hooks(RW_GRP_AMS_KB, cnt);
			if (g_store_verbose) {
				rw_log("redwood_store[%s]: AMSKeybag opt-in kbsync fallback armed (%d)\n", g_proc, cnt);
			}
		}
	}
	if (g_is_preferences && done_aa_prov && done_aa_abs && done_aa_nac && done_aa_login_diag &&
	    done_aa_ld_req && done_aa_la_req && done_aa_ctx_hdr && done_aa_resp_diag &&
	    done_baa_dev && done_apc && done_req_ani &&
	    done_aa_so_ctrl && done_aaui_so_del && done_aaui_dls &&
	    done_aa_ff && done_aaui_ff && done_aaui_so_ui && done_ids_signin) {
		__atomic_store_n(&g_pref_all_done, 1, __ATOMIC_RELEASE);
	}
	if (g_is_akd && done_akd_aps && done_ak_aps_str && done_baa_dev && done_baa_signer && done_baa_data &&
	    done_nat && done_svc && done_apc && done_req_ani && done_aias) {
		__atomic_store_n(&g_akd_all_done, 1, __ATOMIC_RELEASE);
	}
}

/* ============================================================================
 * PART 4C: appstored Plaintext .ipa DownloadDispatch Compat (Path B, Wave 9+11)
 * Strictly scoped to g_is_appstored + active loopback redwood_anisetted.
 * When iOS buyProduct returns FairPlay dp_info ("hi32"), transparently fetches
 * a non-dpInfo plaintext universal .ipa using session-bound GUID (matching
 * appstored's winning buyProduct / AMSDevice.deviceGUID), full allowlisted
 * winning auth headers (X-Token, X-Dsid, iCloud-DSID, X-Apple-ADSID,
 * X-Apple-GS-Token*, Store AMD, general ADI X-Apple-I-MD*), and unpolluted
 * winning buyProduct Cookie header across a 6-stage upstream waterfall:
 *   1. DownloadDispatch ent/download (Configurator/2.21 + paired kbsync/tail4 serial)
 *   2. volumeStoreDownloadProduct on account's exact pod (pXX-buy.itunes.apple.com)
 *   3. DownloadDispatch /r/redownload (appExtVrsId)
 *   4. DownloadDispatch /up/updateProduct (appExtVrsId, when evid > 0)
 *   5. ConfiguratorBuy MZFinance.woa/wa/buyProduct (STDRDL + sapd ActionSignature)
 *   6. ClonedAppStoreBuy (appstored's exact winning buyProduct URL/UA/auth/cookie + needDiv=0)
 * Updates AppPackage->_propertyValues so stock appstored skips DecryptDataConsumer
 * and StreamingUnzipService extracts natively via non-streamable ZIP passthrough.
 * ============================================================================ */

#define RW_DD_CONFIGURATOR_UA \
	"Configurator/2.21 (Macintosh; OS X 27.0.1; 26A434) AppleWebKit/0625.2.5.11.6"
#define RW_DD_DOWNLOAD_DISPATCH_URL \
	"https://downloaddispatch.itunes.apple.com/WebObjects/DownloadDispatch.woa/wa/ent/download"
#define RW_DD_VOLUME_STORE_PATH \
	"/WebObjects/MZFinance.woa/wa/volumeStoreDownloadProduct"
#define RW_DD_REDOWNLOAD_URL \
	"https://downloaddispatch.itunes.apple.com/r/redownload"
#define RW_DD_UPDATE_PRODUCT_URL \
	"https://downloaddispatch.itunes.apple.com/up/updateProduct"
#define RW_DD_FINANCE_BUY_PRODUCT_PATH \
	"/WebObjects/MZFinance.woa/wa/buyProduct"
#define RW_DD_BUY_PRODUCT_PATH \
	"/WebObjects/MZBuy.woa/wa/buyProduct"
#define RW_DD_DEFAULT_BUY_HOST "p25-buy.itunes.apple.com"

@interface RWDDNoRedirectDelegate : NSObject <NSURLSessionTaskDelegate>
@end

@implementation RWDDNoRedirectDelegate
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

static pthread_mutex_t g_dd_cache_mu = PTHREAD_MUTEX_INITIALIZER;
static NSMutableDictionary<NSString *, NSString *> *g_dd_cookies = nil;
static NSMutableDictionary<NSString *, NSString *> *g_dd_buy_cookies = nil;
static NSString *g_dd_xtoken = nil;
static NSString *g_dd_buy_xtoken = nil;
static NSString *g_dd_adsid = nil;
static NSString *g_dd_storefront = nil;
static uint64_t g_dd_dsid = 0ULL;
static NSString *g_dd_buy_host = nil;
static NSMutableDictionary<NSString *, NSString *> *g_dd_win_buy_hdrs = nil;
static NSMutableDictionary<NSString *, NSString *> *g_dd_win_buy_all_hdrs = nil;
static NSDictionary *g_dd_win_buy_body = nil;
static id g_dd_win_buy_bag = nil;
static NSString *g_dd_win_buy_cookie_raw = nil;
static NSString *g_dd_win_buy_ua = nil;
static NSString *g_dd_win_buy_url = nil;
static NSString *g_dd_win_buy_guid = nil;
static NSString *g_dd_win_buy_guid_raw = nil;
static NSString *g_dd_win_buy_hdr_names = nil;
static NSString *g_dd_win_buy_body_keys = nil;
static NSString *g_dd_win_buy_thin_hdrs = nil;
static NSString *g_dd_win_buy_resp_summary = nil;
static _Thread_local int t_in_dd_fetch = 0;

static NSString *
rw_dd_resolve_buy_host_for_rewrite(const char *hostStr)
{
	if (hostStr != NULL && rw_dd_is_buy_host(hostStr)) {
		return [[NSString stringWithUTF8String:hostStr] lowercaseString];
	}
	pthread_mutex_lock(&g_dd_cache_mu);
	NSString *cached = (g_dd_buy_host.length > 0 && rw_dd_is_buy_host(g_dd_buy_host.UTF8String))
	    ? [g_dd_buy_host copy] : nil;
	pthread_mutex_unlock(&g_dd_cache_mu);
	return cached != nil ? cached : @RW_DD_DEFAULT_BUY_HOST;
}

static void
rw_dd_capture_purchase_bag(id bag)
{
	if (!g_is_appstored || t_in_dd_fetch > 0 || bag == nil) {
		return;
	}
	pthread_mutex_lock(&g_dd_cache_mu);
	g_dd_win_buy_bag = bag;
	pthread_mutex_unlock(&g_dd_cache_mu);
}

static bool
rw_dd_cookie_name_valid(const char *s)
{
	if (!rw_dd_header_value_safe(s, 256u)) {
		return false;
	}
	for (size_t i = 0u; s[i] != '\0'; i++) {
		char c = s[i];
		if (c == '=' || c == ';' || c == ',' || c == ' ' || c == '\t') {
			return false;
		}
	}
	return true;
}

static bool
rw_dd_cookie_val_valid(const char *s)
{
	if (s == NULL) {
		return false;
	}
	size_t len = 0u;
	for (; s[len] != '\0'; len++) {
		unsigned char c = (unsigned char)s[len];
		if (len >= 8192u || c < 0x20u || c == 0x7fu || c == ';') {
			return false;
		}
	}
	return true;
}

static void
rw_dd_store_cookie_pair(NSMutableDictionary<NSString *, NSString *> *dst, NSString *name, NSString *val)
{
	if (dst == nil || name == nil || val == nil) {
		return;
	}
	if (dst.count >= 128 && dst[name] == nil) {
		return;
	}
	const char *ns = name.UTF8String;
	const char *vs = val.UTF8String;
	if (!rw_dd_cookie_name_valid(ns) || !rw_dd_cookie_val_valid(vs)) {
		return;
	}
	dst[name] = val;
}

static void
rw_dd_merge_cookie_header(NSMutableDictionary<NSString *, NSString *> *dst, NSString *hdr)
{
	if (dst == nil || ![hdr isKindOfClass:[NSString class]] || hdr.length == 0 || hdr.length > 65536) {
		return;
	}
	NSCharacterSet *ws = [NSCharacterSet whitespaceAndNewlineCharacterSet];
	NSArray<NSString *> *parts = [hdr componentsSeparatedByString:@";"];
	for (NSString *part in parts) {
		NSString *trimmed = [part stringByTrimmingCharactersInSet:ws];
		NSRange eq = [trimmed rangeOfString:@"="];
		if (eq.location == NSNotFound || eq.location == 0) {
			continue;
		}
		NSString *k = [[trimmed substringToIndex:eq.location] stringByTrimmingCharactersInSet:ws];
		NSString *v = [[trimmed substringFromIndex:eq.location + 1] stringByTrimmingCharactersInSet:ws];
		rw_dd_store_cookie_pair(dst, k, v);
	}
}

static bool
rw_dd_cookie_not_expired(NSHTTPCookie *c, NSDate *now)
{
	if (c == nil) {
		return false;
	}
	NSDate *exp = c.expiresDate;
	if (exp != nil && [exp compare:now] != NSOrderedDescending) {
		return false;
	}
	return true;
}

static void
rw_dd_merge_cookie_collection(NSMutableDictionary<NSString *, NSString *> *dst, id obj,
    const char *filterTargetHost)
{
	if (dst == nil || obj == nil) {
		return;
	}
	NSDate *now = [NSDate date];
	if ([obj isKindOfClass:[NSArray class]]) {
		for (id elem in (NSArray *)obj) {
			if ([elem isKindOfClass:[NSHTTPCookie class]]) {
				NSHTTPCookie *c = (NSHTTPCookie *)elem;
				if (!rw_dd_cookie_not_expired(c, now)) {
					continue;
				}
				if (filterTargetHost != NULL &&
				    !rw_dd_cookie_domain_matches_host(c.domain.UTF8String, filterTargetHost)) {
					continue;
				}
				rw_dd_store_cookie_pair(dst, c.name, c.value);
			}
		}
	} else if ([obj isKindOfClass:[NSDictionary class]]) {
		NSDictionary *d = (NSDictionary *)obj;
		for (id k in d) {
			id v = d[k];
			if ([v isKindOfClass:[NSHTTPCookie class]]) {
				NSHTTPCookie *c = (NSHTTPCookie *)v;
				if (!rw_dd_cookie_not_expired(c, now)) {
					continue;
				}
				if (filterTargetHost != NULL &&
				    !rw_dd_cookie_domain_matches_host(c.domain.UTF8String, filterTargetHost)) {
					continue;
				}
				rw_dd_store_cookie_pair(dst, c.name, c.value);
			} else if ([k isKindOfClass:[NSString class]] && [v isKindOfClass:[NSString class]]) {
				rw_dd_store_cookie_pair(dst, (NSString *)k, (NSString *)v);
			}
		}
	}
}

static void
rw_dd_set_header_ci(NSMutableDictionary<NSString *, NSString *> *dict, NSString *key, NSString *val)
{
	if (dict == nil || key == nil) {
		return;
	}
	NSMutableArray<NSString *> *dups = nil;
	for (NSString *ek in dict) {
		if ([ek caseInsensitiveCompare:key] == NSOrderedSame && ![ek isEqualToString:key]) {
			if (dups == nil) {
				dups = [NSMutableArray arrayWithCapacity:2];
			}
			[dups addObject:ek];
		}
	}
	for (NSString *dk in dups) {
		[dict removeObjectForKey:dk];
	}
	if (val != nil && val.length > 0) {
		dict[key] = val;
	} else {
		[dict removeObjectForKey:key];
	}
}

static NSString *
rw_dd_collect_safe_key_csv(NSArray *keys, bool (*filter_fn)(const char *))
{
	if (keys.count == 0) {
		return nil;
	}
	NSArray *sorted = [keys sortedArrayUsingComparator:^NSComparisonResult(id a, id b) {
		NSString *sa = [a isKindOfClass:[NSString class]] ? (NSString *)a : @"";
		NSString *sb = [b isKindOfClass:[NSString class]] ? (NSString *)b : @"";
		return [sa caseInsensitiveCompare:sb];
	}];
	char buf[320] = "";
	size_t pos = 0u;
	size_t skipped = 0u;
	for (id k in sorted) {
		if (![k isKindOfClass:[NSString class]]) {
			skipped++;
			continue;
		}
		const char *ks = [(NSString *)k UTF8String];
		char clean[64];
		if (ks == NULL || !rw_dd_sanitize_key_name(ks, clean, sizeof(clean))) {
			skipped++;
			continue;
		}
		if (filter_fn != NULL && !filter_fn(clean)) {
			continue;
		}
		size_t kl = strlen(clean);
		if (pos + kl + 2u < sizeof(buf) - 12u) {
			if (pos > 0u) {
				buf[pos++] = ',';
			}
			memcpy(buf + pos, clean, kl);
			pos += kl;
			buf[pos] = '\0';
		} else {
			skipped++;
		}
	}
	if (skipped > 0u && pos < sizeof(buf) - 10u) {
		snprintf(buf + pos, sizeof(buf) - pos, "%s+%zu", pos > 0u ? "," : "", skipped);
	}
	return (buf[0] != '\0') ? [NSString stringWithUTF8String:buf] : nil;
}

static NSString *
rw_diag_collect_key_csv(NSArray *keys, size_t maxBuf, size_t *countOut)
{
	if (countOut != NULL) {
		*countOut = (size_t)keys.count;
	}
	if (keys.count == 0 || maxBuf < 16u) {
		return nil;
	}
	if (maxBuf > 512u) {
		maxBuf = 512u;
	}
	NSArray *sorted = [keys sortedArrayUsingComparator:^NSComparisonResult(id a, id b) {
		NSString *sa = [a isKindOfClass:[NSString class]] ? (NSString *)a : @"";
		NSString *sb = [b isKindOfClass:[NSString class]] ? (NSString *)b : @"";
		return [sa caseInsensitiveCompare:sb];
	}];
	char buf[512];
	buf[0] = '\0';
	size_t pos = 0u;
	size_t skipped = 0u;
	for (id k in sorted) {
		if (![k isKindOfClass:[NSString class]]) {
			skipped++;
			continue;
		}
		const char *ks = [(NSString *)k UTF8String];
		char clean[64];
		if (ks == NULL || !rw_dd_sanitize_key_name(ks, clean, sizeof(clean))) {
			skipped++;
			continue;
		}
		size_t kl = strlen(clean);
		if (pos + kl + 2u < maxBuf - 12u) {
			if (pos > 0u) {
				buf[pos++] = ',';
			}
			memcpy(buf + pos, clean, kl);
			pos += kl;
			buf[pos] = '\0';
		} else {
			skipped++;
		}
	}
	if (skipped > 0u && pos < maxBuf - 10u) {
		snprintf(buf + pos, maxBuf - pos, "%s+%zu", pos > 0u ? "," : "", skipped);
	}
	return (buf[0] != '\0') ? [NSString stringWithUTF8String:buf] : nil;
}

static void
rw_diag_log_song0_keys(const char *tag, NSString *path, NSDictionary *root)
{
	if (root == nil || ![root isKindOfClass:[NSDictionary class]]) {
		return;
	}
	id slObj = root[@"songList"];
	if (![slObj isKindOfClass:[NSArray class]] || [(NSArray *)slObj count] == 0) {
		return;
	}
	id it0Obj = [(NSArray *)slObj objectAtIndex:0];
	if (![it0Obj isKindOfClass:[NSDictionary class]]) {
		return;
	}
	NSDictionary *it0 = (NSDictionary *)it0Obj;
	size_t s0Cnt = 0u;
	NSString *s0Keys = rw_diag_collect_key_csv([it0 allKeys], 380u, &s0Cnt);
	size_t mCnt = 0u;
	NSString *mKeys = nil;
	id metaObj = it0[@"metadata"];
	if ([metaObj isKindOfClass:[NSDictionary class]]) {
		mKeys = rw_diag_collect_key_csv([(NSDictionary *)metaObj allKeys], 380u, &mCnt);
	}
	NSDictionary *md = [metaObj isKindOfClass:[NSDictionary class]] ? (NSDictionary *)metaObj : nil;
	char kindBuf[32] = "none", ptBuf[16] = "none", bidBuf[72] = "none", evidBuf[32] = "none";
	char minOsBuf[24] = "none", hostBuf[64] = "none", jdtBuf[32] = "none", stBuf[16] = "none";
	id kindObj = it0[@"kind"] ?: md[@"kind"];
	if (kindObj != nil) rw_auth_sanitize_diag_str([[kindObj description] UTF8String], kindBuf, sizeof(kindBuf), false);
	id ptObj = it0[@"product-type"] ?: md[@"product-type"];
	if (ptObj != nil) rw_auth_sanitize_diag_str([[ptObj description] UTF8String], ptBuf, sizeof(ptBuf), false);
	id bidObj = md[@"softwareVersionBundleId"] ?: it0[@"softwareVersionBundleId"];
	if ([bidObj isKindOfClass:[NSString class]]) rw_auth_sanitize_diag_str([(NSString *)bidObj UTF8String], bidBuf, sizeof(bidBuf), false);
	id evidObj = md[@"softwareVersionExternalIdentifier"] ?: it0[@"softwareVersionExternalIdentifier"];
	if (evidObj != nil) rw_auth_sanitize_diag_str([[evidObj description] UTF8String], evidBuf, sizeof(evidBuf), false);
	id minOsObj = md[@"minimumOSVersion"] ?: it0[@"minimumOSVersion"];
	if (minOsObj != nil) rw_auth_sanitize_diag_str([[minOsObj description] UTF8String], minOsBuf, sizeof(minOsBuf), false);
	id urlObj = it0[@"URL"] ?: it0[@"url"];
	if ([urlObj isKindOfClass:[NSString class]]) {
		NSURL *pu = [NSURL URLWithString:(NSString *)urlObj];
		if (pu.host.length > 0) rw_auth_sanitize_diag_str(pu.host.UTF8String, hostBuf, sizeof(hostBuf), false);
	}
	if (root[@"jingleDocType"] != nil) rw_auth_sanitize_diag_str([[root[@"jingleDocType"] description] UTF8String], jdtBuf, sizeof(jdtBuf), false);
	if (root[@"status"] != nil) rw_auth_sanitize_diag_str([[root[@"status"] description] UTF8String], stBuf, sizeof(stBuf), false);
	id dpObj = it0[@"dpInfo"] ?: it0[@"dp-info"];
	unsigned long dpLen = [dpObj isKindOfClass:[NSData class]] ? (unsigned long)[(NSData *)dpObj length]
	    : ([dpObj isKindOfClass:[NSString class]] ? (unsigned long)[(NSString *)dpObj length] : 0UL);
	unsigned long sinfCnt = [it0[@"sinfs"] isKindOfClass:[NSArray class]] ? (unsigned long)[(NSArray *)it0[@"sinfs"] count] : 0UL;
	rw_log("redwood_store[%s]: %s path=%.64s kind=%s pt=%s bid=%s evid=%s minOS=%s dp=%lu sinfs=%lu asset_host=%s jdt=%s st=%s song0_cnt=%lu song0=%.360s meta_cnt=%lu meta=%.360s\n",
	    g_proc, tag != NULL ? tag : "song0",
	    path != nil ? path.UTF8String : "none",
	    kindBuf, ptBuf, bidBuf, evidBuf, minOsBuf, dpLen, sinfCnt, hostBuf, jdtBuf, stBuf,
	    (unsigned long)s0Cnt, s0Keys.UTF8String ?: "none",
	    (unsigned long)mCnt, mKeys.UTF8String ?: "none");
}

static void rw_dd_capture_buy_resp_diag(NSData *data, long httpStatus, NSString *path, const char *httpMethod);
static void rw_fp_maybe_trigger_auto_enroll(uint64_t dsid, NSString *xToken, NSString *buyHost, NSString *storefront);

static void
rw_dd_capture_request_headers(id req)
{
	if (!g_is_appstored || t_in_dd_fetch > 0 || req == nil || ![req isKindOfClass:[NSURLRequest class]]) {
		return;
	}
	NSURLRequest *urlReq = (NSURLRequest *)req;
	NSURL *reqURL = urlReq.URL;
	NSString *host = reqURL.host;
	if (host == nil || !rw_dd_cookie_host_allowed(host.UTF8String)) {
		return;
	}
	bool isBuyHost = rw_dd_is_buy_host(host.UTF8String);
	bool isBuyLiteHost = rw_dd_is_buylite_host(host.UTF8String);
	bool isStoreBuyHost = isBuyHost || isBuyLiteHost;
	bool isDdHost = rw_dd_str_eq_ci(host.UTF8String, "downloaddispatch.itunes.apple.com");
	NSString *path = reqURL.path;
	bool isConfirmBuy = isBuyLiteHost && path != nil && rw_dd_is_confirm_buy_path(path.UTF8String);
	bool isBuyProduct = isBuyHost && path != nil && rw_dd_is_buy_product_path(path.UTF8String);
	bool isBuyOrDl = ((isBuyHost || isDdHost) && path != nil && rw_dd_is_download_capture_path(path.UTF8String)) || isConfirmBuy;
	NSDictionary<NSString *, NSString *> *hdrs = urlReq.allHTTPHeaderFields;

	NSString *parsedWinURL = nil;
	NSString *parsedWinGuid = nil;
	NSString *parsedWinGuidRaw = nil;
	NSString *parsedWinHdrNames = nil;
	NSString *parsedWinThinNames = nil;
	NSString *parsedWinBodyKeys = nil;
	NSDictionary *parsedWinBody = nil;
	char diagPp[24] = "none";
	char diagPt[16] = "none";
	int diagHasSer = 0, diagKbType = -1;
	if (isBuyOrDl) {
		if (isBuyProduct) {
			NSString *candURL = [NSString stringWithFormat:@"https://%@%@", [host lowercaseString], path];
			if (rw_dd_redirect_url_allowed(candURL.UTF8String, NULL, 0u)) {
				parsedWinURL = candURL;
			}
		}
		NSURLComponents *comps = [NSURLComponents componentsWithURL:reqURL resolvingAgainstBaseURL:NO];
		for (NSURLQueryItem *qi in comps.queryItems) {
			if ([qi.name isKindOfClass:[NSString class]] &&
			    [qi.name caseInsensitiveCompare:@"guid"] == NSOrderedSame &&
			    [qi.value isKindOfClass:[NSString class]]) {
				if (rw_dd_header_value_safe(qi.value.UTF8String, 64u)) {
					parsedWinGuidRaw = [qi.value copy];
				}
				char cleanG[41] = "";
				if (rw_dd_parse_hw_tail4_hex(qi.value.UTF8String, NULL, cleanG, NULL)) {
					parsedWinGuid = [NSString stringWithUTF8String:cleanG];
				}
				break;
			}
		}
		if (hdrs.count > 0) {
			parsedWinHdrNames = rw_dd_collect_safe_key_csv([hdrs allKeys], NULL);
			parsedWinThinNames = rw_dd_collect_safe_key_csv([hdrs allKeys], rw_dd_is_thinning_header);
		}
		NSDictionary *bd = rw_decode_store_req_plist(urlReq);
		if (bd != nil) {
			if (bd.count <= 64) {
				parsedWinBody = [bd copy];
			}
			parsedWinBodyKeys = rw_dd_collect_safe_key_csv([bd allKeys], NULL);
			if ([bd[@"pricingParameters"] isKindOfClass:[NSString class]]) {
				rw_auth_sanitize_diag_str([(NSString *)bd[@"pricingParameters"] UTF8String], diagPp, sizeof(diagPp), false);
			}
			if ([bd[@"productType"] isKindOfClass:[NSString class]]) {
				rw_auth_sanitize_diag_str([(NSString *)bd[@"productType"] UTF8String], diagPt, sizeof(diagPt), false);
			}
			if (bd[@"serialNumber"] != nil) {
				diagHasSer = 1;
			}
			if ([bd[@"kbsync"] isKindOfClass:[NSData class]]) {
				diagKbType = (int)[(NSData *)bd[@"kbsync"] length];
			} else if ([bd[@"kbsync"] isKindOfClass:[NSString class]]) {
				diagKbType = (int)[(NSString *)bd[@"kbsync"] length];
			}
			if ([bd[@"guid"] isKindOfClass:[NSString class]]) {
				NSString *bg = (NSString *)bd[@"guid"];
				if (parsedWinGuidRaw == nil && rw_dd_header_value_safe(bg.UTF8String, 64u)) {
					parsedWinGuidRaw = [bg copy];
				}
				if (parsedWinGuid == nil) {
					char cleanG[41] = "";
					if (rw_dd_parse_hw_tail4_hex(bg.UTF8String, NULL, cleanG, NULL)) {
						parsedWinGuid = [NSString stringWithUTF8String:cleanG];
					}
				}
			}
		}
	}

	pthread_mutex_lock(&g_dd_cache_mu);
	if (g_dd_cookies == nil) {
		g_dd_cookies = [NSMutableDictionary dictionaryWithCapacity:24];
	}
	if (g_dd_buy_cookies == nil) {
		g_dd_buy_cookies = [NSMutableDictionary dictionaryWithCapacity:24];
	}
	if (g_dd_win_buy_hdrs == nil) {
		g_dd_win_buy_hdrs = [NSMutableDictionary dictionaryWithCapacity:16];
	}
	if (g_dd_win_buy_all_hdrs == nil) {
		g_dd_win_buy_all_hdrs = [NSMutableDictionary dictionaryWithCapacity:24];
	}
	if (isBuyHost) {
		g_dd_buy_host = [host lowercaseString];
	}
	if (isBuyOrDl) {
		if (parsedWinURL.length > 0) {
			g_dd_win_buy_url = parsedWinURL;
		}
		if (parsedWinGuid.length > 0) {
			g_dd_win_buy_guid = parsedWinGuid;
		}
		if (parsedWinGuidRaw.length > 0) {
			g_dd_win_buy_guid_raw = parsedWinGuidRaw;
		}
		if (parsedWinHdrNames.length > 0 &&
		    (g_dd_win_buy_hdr_names == nil || parsedWinHdrNames.length >= g_dd_win_buy_hdr_names.length)) {
			g_dd_win_buy_hdr_names = parsedWinHdrNames;
		}
		if (parsedWinThinNames.length > 0) {
			g_dd_win_buy_thin_hdrs = parsedWinThinNames;
		}
		if (parsedWinBody.count > 0 &&
		    (isBuyProduct || isConfirmBuy || parsedWinBody[@"salableAdamId"] != nil ||
		     parsedWinBody[@"appAdamId"] != nil)) {
			g_dd_win_buy_body = parsedWinBody;
			if (parsedWinBodyKeys.length > 0) {
				g_dd_win_buy_body_keys = parsedWinBodyKeys;
			}
		}
	}
	int sawRawCk = 0, sawGsTok = 0;
	unsigned long wireCkLen = 0UL;
	for (NSString *k in hdrs) {
		id vo = hdrs[k];
		if (![k isKindOfClass:[NSString class]] || ![vo isKindOfClass:[NSString class]]) {
			continue;
		}
		NSString *v = (NSString *)vo;
		if ([k caseInsensitiveCompare:@"Cookie"] == NSOrderedSame) {
			wireCkLen = (unsigned long)v.length;
			rw_dd_merge_cookie_header(g_dd_cookies, v);
			if (isStoreBuyHost || isDdHost) {
				rw_dd_merge_cookie_header(g_dd_buy_cookies, v);
				if (isBuyOrDl && rw_dd_header_value_safe(v.UTF8String, 65536u) &&
				    rw_dd_should_overwrite_buy_cookie(isStoreBuyHost, g_dd_win_buy_cookie_raw.length > 0)) {
					g_dd_win_buy_cookie_raw = [v copy];
					sawRawCk = 1;
				}
			}
		} else if ([k caseInsensitiveCompare:@"User-Agent"] == NSOrderedSame) {
			if (isBuyOrDl && rw_dd_header_value_safe(v.UTF8String, 512u)) {
				g_dd_win_buy_ua = [v copy];
			}
		} else if ([k caseInsensitiveCompare:@"X-Token"] == NSOrderedSame) {
			if (rw_dd_header_value_safe(v.UTF8String, 4096u)) {
				g_dd_xtoken = [v copy];
				if (isStoreBuyHost || isDdHost) {
					g_dd_buy_xtoken = [v copy];
				}
			}
		} else if ([k caseInsensitiveCompare:@"X-Apple-ADSID"] == NSOrderedSame) {
			if (rw_dd_header_value_safe(v.UTF8String, 128u)) {
				g_dd_adsid = [v copy];
			}
		} else if ([k caseInsensitiveCompare:@"X-Apple-Store-Front"] == NSOrderedSame) {
			if (rw_dd_header_value_safe(v.UTF8String, 64u)) {
				g_dd_storefront = [v copy];
			}
		} else if ([k caseInsensitiveCompare:@"X-Dsid"] == NSOrderedSame ||
		           [k caseInsensitiveCompare:@"iCloud-DSID"] == NSOrderedSame) {
			uint64_t parsed = 0ULL;
			if (rw_anisette_parse_u64_strict(v.UTF8String, &parsed)) {
				if (g_dd_dsid != 0ULL && parsed != g_dd_dsid) {
					[g_dd_cookies removeAllObjects];
					[g_dd_buy_cookies removeAllObjects];
					[g_dd_win_buy_hdrs removeAllObjects];
					[g_dd_win_buy_all_hdrs removeAllObjects];
					g_dd_win_buy_body = nil;
					g_dd_xtoken = nil;
					g_dd_buy_xtoken = nil;
					g_dd_win_buy_cookie_raw = nil;
				}
				g_dd_dsid = parsed;
			}
		}
		if ([k caseInsensitiveCompare:@"X-Apple-GS-Token"] == NSOrderedSame && v.length > 0) {
			sawGsTok = 1;
		}
		if (isBuyOrDl && rw_dd_is_cloneable_auth_header(k.UTF8String) &&
		    rw_dd_header_value_safe(v.UTF8String, 4096u) &&
		    (g_dd_win_buy_hdrs.count < 128 || g_dd_win_buy_hdrs[k] != nil)) {
			rw_dd_set_header_ci(g_dd_win_buy_hdrs, k, [v copy]);
		}
		if (isBuyOrDl && rw_dd_is_cloneable_buy_header(k.UTF8String) &&
		    rw_dd_header_value_safe(v.UTF8String, 4096u) &&
		    (g_dd_win_buy_all_hdrs.count < 128 || g_dd_win_buy_all_hdrs[k] != nil)) {
			rw_dd_set_header_ci(g_dd_win_buy_all_hdrs, k, [v copy]);
		}
	}
	uint64_t snapEnrollDsid = g_dd_dsid;
	NSString *snapEnrollTok = (g_dd_buy_xtoken.length > 0) ? g_dd_buy_xtoken : g_dd_xtoken;
	NSString *snapEnrollHost = g_dd_buy_host;
	NSString *snapEnrollSf = g_dd_storefront;
	pthread_mutex_unlock(&g_dd_cache_mu);
	if (isStoreBuyHost && snapEnrollDsid > 0ULL && snapEnrollTok.length > 0) {
		rw_fp_maybe_trigger_auto_enroll(snapEnrollDsid, snapEnrollTok, snapEnrollHost, snapEnrollSf);
	}
	if (isStoreBuyHost || isDdHost) {
		int hasSig = 0, hasAmd = 0, hasMd = 0, hasImd = 0, hasXtok = 0;
		char uaTok[32] = "none";
		for (NSString *hk in hdrs) {
			if (![hk isKindOfClass:[NSString class]]) continue;
			id hv = hdrs[hk];
			if (![hv isKindOfClass:[NSString class]] || [(NSString *)hv length] == 0) continue;
			if ([hk caseInsensitiveCompare:@"X-Apple-ActionSignature"] == NSOrderedSame) hasSig = 1;
			else if ([hk caseInsensitiveCompare:@"X-Apple-AMD"] == NSOrderedSame) hasAmd = 1;
			else if ([hk caseInsensitiveCompare:@"X-Apple-MD"] == NSOrderedSame) hasMd = 1;
			else if ([hk caseInsensitiveCompare:@"X-Apple-I-MD"] == NSOrderedSame) hasImd = 1;
			else if ([hk caseInsensitiveCompare:@"X-Token"] == NSOrderedSame) hasXtok = 1;
			else if ([hk caseInsensitiveCompare:@"User-Agent"] == NSOrderedSame) {
				NSString *first = [[(NSString *)hv componentsSeparatedByString:@" "] firstObject];
				rw_auth_sanitize_diag_str(first.UTF8String, uaTok, sizeof(uaTok), false);
			}
		}
		rw_log("redwood_store[appstored]: captured req host=%.48s path=%.64s is_dl=%d ck=%d ck_len=%lu gs=%d hdrs=%lu ua=%.32s sig=%d amd=%d md=%d imd=%d xtok=%d guid_len=%lu pp=%s pt=%s ser=%d kb_len=%d hdr_names=%.160s body_keys=%.80s\n",
		    host.UTF8String,
		    path != nil ? path.UTF8String : "none",
		    isBuyOrDl ? 1 : 0, sawRawCk, wireCkLen, sawGsTok,
		    (unsigned long)hdrs.count,
		    uaTok, hasSig, hasAmd, hasMd, hasImd, hasXtok,
		    (unsigned long)parsedWinGuidRaw.length,
		    diagPp, diagPt, diagHasSer, diagKbType,
		    parsedWinHdrNames != nil ? parsedWinHdrNames.UTF8String : "none",
		    parsedWinBodyKeys != nil ? parsedWinBodyKeys.UTF8String : "none");
		if (path != nil && [path containsString:@"volumeStoreDownloadProduct"]) {
			char mBuf[16] = "none";
			if (urlReq.HTTPMethod.length > 0) {
				rw_auth_sanitize_diag_str(urlReq.HTTPMethod.UTF8String, mBuf, sizeof(mBuf), false);
			}
			char ctBuf[48] = "none";
			NSString *ct = [urlReq valueForHTTPHeaderField:@"Content-Type"];
			if (ct.length > 0) {
				NSString *ctBase = [[ct componentsSeparatedByString:@";"] firstObject];
				rw_auth_sanitize_diag_str(ctBase.UTF8String, ctBuf, sizeof(ctBuf), false);
			}
			rw_log("redwood_store[appstored]: vol_dl_req method=%.12s host=%.48s path=%.64s q_len=%lu body_len=%lu stream=%d ct=%.48s guid_len=%lu hdr_names=%.200s body_keys=%.160s\n",
			    mBuf, host.UTF8String, path.UTF8String,
			    (unsigned long)reqURL.query.length,
			    (unsigned long)urlReq.HTTPBody.length,
			    urlReq.HTTPBodyStream != nil ? 1 : 0,
			    ctBuf,
			    (unsigned long)parsedWinGuidRaw.length,
			    parsedWinHdrNames != nil ? parsedWinHdrNames.UTF8String : "none",
			    parsedWinBodyKeys != nil ? parsedWinBodyKeys.UTF8String : "none");
		}
	}
}

static pthread_mutex_t g_fp_enroll_trig_mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_fp_enroll_done_dsids[8] = { 0ULL };
static uint64_t g_fp_enroll_last_dsid = 0ULL;
static int64_t  g_fp_enroll_last_ms = 0LL;

static void
rw_fp_maybe_trigger_auto_enroll(uint64_t dsid, NSString *xToken, NSString *buyHost, NSString *storefront)
{
	NSString *baseStr = rw_anisette_configured_url();
	bool loopback = (baseStr != nil && rw_anisette_is_loopback_url(baseStr.UTF8String));
	bool has_tok = (xToken != nil && xToken.length > 0 && xToken.length <= 4096);
	int64_t now_ms = rw_monotonic_ms();

	pthread_mutex_lock(&g_fp_enroll_trig_mu);
	bool go = rw_fp_should_auto_enroll_per_dsid(
	    g_is_appstored, loopback, dsid, has_tok,
	    g_fp_enroll_done_dsids, sizeof(g_fp_enroll_done_dsids) / sizeof(g_fp_enroll_done_dsids[0]),
	    g_fp_enroll_last_dsid, now_ms, g_fp_enroll_last_ms);
	if (go) {
		g_fp_enroll_last_dsid = dsid;
		g_fp_enroll_last_ms = now_ms;
	}
	pthread_mutex_unlock(&g_fp_enroll_trig_mu);
	if (!go) {
		return;
	}

	NSString *baseCopy = [baseStr copy];
	NSString *tokCopy = [xToken copy];
	NSString *sfCopy = (storefront != nil && storefront.length > 0) ? [storefront copy] : nil;
	char podBuf[16] = "";
	if (buyHost != nil && buyHost.UTF8String != NULL) {
		rw_dd_extract_pod_tag(buyHost.UTF8String, podBuf, sizeof(podBuf));
	}
	NSString *podCopy = (podBuf[0] != '\0' && strcmp(podBuf, "none") != 0)
	    ? [NSString stringWithUTF8String:podBuf] : nil;

	dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
		@autoreleasepool {
			NSString *trimmed = [baseCopy stringByTrimmingCharactersInSet:
			    [NSCharacterSet characterSetWithCharactersInString:@"/"]];
			NSString *enrollUrl = [trimmed stringByAppendingString:@"/v1/fairplay/auto_enroll"];

			NSMutableDictionary *payload = [@{
				@"dsid": @(dsid),
				@"x_token": tokCopy,
			} mutableCopy];
			if (podCopy.length > 0) payload[@"pod"] = podCopy;
			if (sfCopy.length > 0) payload[@"storefront"] = sfCopy;
			NSData *body = [NSJSONSerialization dataWithJSONObject:payload options:0 error:nil];
			if (body.length == 0) return;

			long status = 0;
			NSData *resp = rw_anisette_http_request(@"POST", enrollUrl, @"application/json", body, 28, 16384u, &status);
			if (status == 200 || status == 409) {
				pthread_mutex_lock(&g_fp_enroll_trig_mu);
				(void)rw_fp_dsid_set_add(g_fp_enroll_done_dsids,
				    sizeof(g_fp_enroll_done_dsids) / sizeof(g_fp_enroll_done_dsids[0]), dsid);
				pthread_mutex_unlock(&g_fp_enroll_trig_mu);
			}
			char aeStatus[32] = "none";
			char aeErr[48] = "none";
			char aeDetail[96] = "none";
			char aeFt[24] = "none";
			long aeHttp = 0L;
			if (resp.length > 0 && resp.length <= 4096u) {
				id jo = [NSJSONSerialization JSONObjectWithData:resp options:0 error:nil];
				if ([jo isKindOfClass:[NSDictionary class]]) {
					NSDictionary *jd = (NSDictionary *)jo;
					if ([jd[@"status"] isKindOfClass:[NSString class]]) {
						rw_auth_sanitize_diag_str([(NSString *)jd[@"status"] UTF8String], aeStatus, sizeof(aeStatus), false);
					}
					if ([jd[@"error"] isKindOfClass:[NSString class]]) {
						rw_auth_sanitize_diag_str([(NSString *)jd[@"error"] UTF8String], aeErr, sizeof(aeErr), false);
					}
					if ([jd[@"detail"] isKindOfClass:[NSString class]]) {
						rw_auth_sanitize_diag_str([(NSString *)jd[@"detail"] UTF8String], aeDetail, sizeof(aeDetail), true);
					}
					if ([jd[@"failure_type"] isKindOfClass:[NSString class]]) {
						rw_auth_sanitize_diag_str([(NSString *)jd[@"failure_type"] UTF8String], aeFt, sizeof(aeFt), false);
					}
					if ([jd[@"http_status"] respondsToSelector:@selector(longValue)]) {
						aeHttp = [jd[@"http_status"] longValue];
					}
				}
			}
			rw_log("redwood_store[appstored]: zero-VM fp auto_enroll pod=%.12s http=%ld bytes=%lu status=%s err=%s detail=%s up_http=%ld ft=%s\n",
			    podCopy != nil ? podCopy.UTF8String : "default",
			    status, (unsigned long)resp.length,
			    aeStatus, aeErr, aeDetail, aeHttp, aeFt);
		}
	});
}

static void
rw_dd_capture_response_cookies(id result)
{
	if (!g_is_appstored || t_in_dd_fetch > 0 || result == nil) {
		return;
	}
	/* Capture final wire headers added by AMSURLSession _prepareRequest:logUUID: */
	char reqMethodBuf[16] = "none";
	if ([result respondsToSelector:@selector(task)]) {
		id taskObj = ((id (*)(id, SEL))objc_msgSend)(result, @selector(task));
		if (taskObj != nil) {
			id origR = nil;
			id curR = nil;
			if ([taskObj respondsToSelector:@selector(originalRequest)]) {
				origR = ((id (*)(id, SEL))objc_msgSend)(taskObj, @selector(originalRequest));
				rw_dd_capture_request_headers(origR);
			}
			if ([taskObj respondsToSelector:@selector(currentRequest)]) {
				curR = ((id (*)(id, SEL))objc_msgSend)(taskObj, @selector(currentRequest));
				rw_dd_capture_request_headers(curR);
			}
			id effR = curR ?: origR;
			if ([effR isKindOfClass:[NSURLRequest class]]) {
				NSString *m = ((NSURLRequest *)effR).HTTPMethod;
				if (m.length > 0) {
					rw_auth_sanitize_diag_str(m.UTF8String, reqMethodBuf, sizeof(reqMethodBuf), false);
				}
			}
		}
	}
	if (![result respondsToSelector:@selector(response)]) {
		return;
	}
	id respObj = ((id (*)(id, SEL))objc_msgSend)(result, @selector(response));
	if (![respObj isKindOfClass:[NSHTTPURLResponse class]]) {
		return;
	}
	NSHTTPURLResponse *httpResp = (NSHTTPURLResponse *)respObj;
	NSURL *u = httpResp.URL;
	if (u == nil || u.host == nil || !rw_dd_cookie_host_allowed(u.host.UTF8String)) {
		return;
	}
	bool isBuyHost = rw_dd_is_buy_host(u.host.UTF8String);
	bool isStoreBuyHost = isBuyHost || rw_dd_is_buylite_host(u.host.UTF8String);
	bool isVolDlPath = (u.path != nil && [u.path containsString:@"volumeStoreDownloadProduct"]);
	bool isBuyRespCap = (u.path != nil) &&
	    ((isBuyHost && rw_dd_is_download_capture_path(u.path.UTF8String)) ||
	     (isStoreBuyHost && rw_dd_is_confirm_buy_path(u.path.UTF8String)));
	NSDictionary *fields = httpResp.allHeaderFields;
	if (![fields isKindOfClass:[NSDictionary class]] || fields.count == 0) {
		if (isVolDlPath || isBuyRespCap) {
			NSData *respBody = [result respondsToSelector:sel_registerName("data")]
			    ? ((NSData *(*)(id, SEL))objc_msgSend)(result, sel_registerName("data")) : nil;
			if ([respBody isKindOfClass:[NSData class]] && respBody.length > 0 && respBody.length <= 2 * 1024 * 1024) {
				rw_dd_capture_buy_resp_diag(respBody, httpResp.statusCode, u.path, reqMethodBuf);
			} else if (isVolDlPath) {
				rw_log("redwood_store[appstored]: vol_dl_resp method=%.12s host=%.48s path=%.64s http=%ld bytes=%lu top_cnt=0 keys=none\n",
				    reqMethodBuf, u.host.UTF8String, u.path.UTF8String,
				    (long)httpResp.statusCode,
				    (unsigned long)([respBody isKindOfClass:[NSData class]] ? respBody.length : 0u));
			}
		}
		return;
	}
	NSArray<NSHTTPCookie *> *cookies = [NSHTTPCookie cookiesWithResponseHeaderFields:fields forURL:u];
	NSString *podHost = nil;
	NSString *respSf = nil;
	for (id rk in fields) {
		if (![rk isKindOfClass:[NSString class]]) {
			continue;
		}
		NSString *ks = (NSString *)rk;
		id rv = fields[rk];
		if (![rv isKindOfClass:[NSString class]]) {
			continue;
		}
		if ([ks caseInsensitiveCompare:@"pod"] == NSOrderedSame) {
			char pbuf[64] = "";
			if (rw_dd_build_pod_buy_host([(NSString *)rv UTF8String], pbuf, sizeof(pbuf))) {
				podHost = [NSString stringWithUTF8String:pbuf];
			}
		} else if ([ks caseInsensitiveCompare:@"X-Set-Apple-Store-Front"] == NSOrderedSame) {
			if (rw_dd_header_value_safe([(NSString *)rv UTF8String], 64u)) {
				respSf = [(NSString *)rv copy];
			}
		}
	}

	pthread_mutex_lock(&g_dd_cache_mu);
	if (g_dd_cookies == nil) {
		g_dd_cookies = [NSMutableDictionary dictionaryWithCapacity:24];
	}
	if (g_dd_buy_cookies == nil) {
		g_dd_buy_cookies = [NSMutableDictionary dictionaryWithCapacity:24];
	}
	if (cookies.count > 0) {
		rw_dd_merge_cookie_collection(g_dd_cookies, cookies, NULL);
		if (isStoreBuyHost) {
			rw_dd_merge_cookie_collection(g_dd_buy_cookies, cookies, NULL);
		}
	}
	if (podHost != nil) {
		g_dd_buy_host = podHost;
	} else if (isBuyHost) {
		g_dd_buy_host = [u.host lowercaseString];
	}
	if (respSf != nil) {
		g_dd_storefront = respSf;
	}
	pthread_mutex_unlock(&g_dd_cache_mu);
	if ((isBuyRespCap || isVolDlPath) &&
	    [result respondsToSelector:sel_registerName("data")]) {
		NSData *respBody = ((NSData *(*)(id, SEL))objc_msgSend)(result, sel_registerName("data"));
		if ([respBody isKindOfClass:[NSData class]] && respBody.length > 0 && respBody.length <= 2 * 1024 * 1024) {
			rw_dd_capture_buy_resp_diag(respBody, httpResp.statusCode, u.path, reqMethodBuf);
		} else if (isVolDlPath) {
			rw_log("redwood_store[appstored]: vol_dl_resp method=%.12s host=%.48s path=%.64s http=%ld bytes=%lu top_cnt=0 keys=none\n",
			    reqMethodBuf, u.host.UTF8String, u.path != nil ? u.path.UTF8String : "none",
			    (long)httpResp.statusCode,
			    (unsigned long)([respBody isKindOfClass:[NSData class]] ? respBody.length : 0u));
		}
	}
}

static NSURLSession *
rw_dd_session(void)
{
	static NSURLSession *session = nil;
	static RWDDNoRedirectDelegate *delegate = nil;
	static dispatch_once_t onceToken;

	dispatch_once(&onceToken, ^{
		NSURLSessionConfiguration *cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
		cfg.timeoutIntervalForRequest = 10.0;
		cfg.timeoutIntervalForResource = 12.0;
		cfg.requestCachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
		cfg.HTTPShouldSetCookies = NO;
		cfg.HTTPCookieStorage = nil;
		cfg.URLCredentialStorage = nil;
		cfg.URLCache = nil;
		cfg.HTTPShouldUsePipelining = NO;
		cfg.HTTPMaximumConnectionsPerHost = 4;
		delegate = [[RWDDNoRedirectDelegate alloc] init];
		session = [NSURLSession sessionWithConfiguration:cfg delegate:delegate delegateQueue:nil];
	});
	return session;
}

static id
rw_get_ivar_obj(id obj, const char *ivar_name)
{
	if (obj == nil || ivar_name == NULL) {
		return nil;
	}
	Class cls = object_getClass(obj);
	Ivar iv = (cls != Nil) ? class_getInstanceVariable(cls, ivar_name) : NULL;
	if (iv == NULL || ivar_getOffset(iv) <= 0) {
		return nil;
	}
	return object_getIvar(obj, iv);
}

static uint64_t
rw_obj_to_u64(id obj)
{
	if ([obj isKindOfClass:[NSNumber class]]) {
		long long sv = [(NSNumber *)obj longLongValue];
		return (sv > 0) ? (uint64_t)sv : 0ULL;
	}
	if ([obj isKindOfClass:[NSString class]]) {
		uint64_t v = 0ULL;
		if (rw_anisette_parse_u64_strict([(NSString *)obj UTF8String], &v)) {
			return v;
		}
	}
	return 0ULL;
}

static id
rw_dd_find_itunes_account(uint64_t dsid)
{
	Class storeCls = objc_getClass("ACAccountStore");
	if (storeCls == Nil) {
		return nil;
	}
	SEL sharedSel = sel_registerName("ams_sharedAccountStore");
	if (![(id)storeCls respondsToSelector:sharedSel]) {
		return nil;
	}
	id store = ((id (*)(id, SEL))objc_msgSend)((id)storeCls, sharedSel);
	if (store == nil) {
		return nil;
	}
	if (dsid > 0ULL) {
		SEL byDsidSel = sel_registerName("ams_iTunesAccountWithDSID:");
		if ([store respondsToSelector:byDsidSel]) {
			id acct = ((id (*)(id, SEL, id))objc_msgSend)(store, byDsidSel, @(dsid));
			if (acct != nil) {
				return acct;
			}
		}
	}
	SEL activeSel = sel_registerName("ams_activeiTunesAccount");
	if ([store respondsToSelector:activeSel]) {
		return ((id (*)(id, SEL))objc_msgSend)(store, activeSel);
	}
	return nil;
}

/*
 * Resolve genuine Store X-Token (passwordToken) matching 23G90
 * -[NSMutableURLRequest(AppleMediaServices) ams_addXTokenHeaderWithAccount:] (0x193ab2a68):
 *   1. Wire-captured X-Token from appstored's own *-buy.itunes.apple.com request
 *   2. -[ACAccount ams_secureToken] (Keychain secure token, NEVER raw account password!)
 *   3. -[ACAccountStore ams_secureTokenForAccount:]
 *   4. Any wire-captured *.itunes.apple.com X-Token
 */
static NSString *
rw_dd_resolve_secure_token(id acct, NSString *buyXtok, NSString *anyXtok, const char **srcOut)
{
	if (srcOut != NULL) {
		*srcOut = "none";
	}
	if (buyXtok.length > 0 && rw_dd_header_value_safe(buyXtok.UTF8String, 4096u)) {
		if (srcOut != NULL) *srcOut = "buy_hdr";
		return buyXtok;
	}
	if (acct != nil) {
		SEL secSel = sel_registerName("ams_secureToken");
		if ([acct respondsToSelector:secSel]) {
			id tok = ((id (*)(id, SEL))objc_msgSend)(acct, secSel);
			if ([tok isKindOfClass:[NSString class]] &&
			    rw_dd_header_value_safe([(NSString *)tok UTF8String], 4096u)) {
				if (srcOut != NULL) *srcOut = "sec_tok";
				return (NSString *)tok;
			}
		}
		Class storeCls = objc_getClass("ACAccountStore");
		SEL sharedSel = sel_registerName("ams_sharedAccountStore");
		SEL storeSecSel = sel_registerName("ams_secureTokenForAccount:");
		if (storeCls != Nil && [(id)storeCls respondsToSelector:sharedSel]) {
			id store = ((id (*)(id, SEL))objc_msgSend)((id)storeCls, sharedSel);
			if (store != nil && [store respondsToSelector:storeSecSel]) {
				id tok = ((id (*)(id, SEL, id))objc_msgSend)(store, storeSecSel, acct);
				if ([tok isKindOfClass:[NSString class]] &&
				    rw_dd_header_value_safe([(NSString *)tok UTF8String], 4096u)) {
					if (srcOut != NULL) *srcOut = "store_sec";
					return (NSString *)tok;
				}
			}
		}
	}
	if (anyXtok.length > 0 && rw_dd_header_value_safe(anyXtok.UTF8String, 4096u)) {
		if (srcOut != NULL) *srcOut = "any_hdr";
		return anyXtok;
	}
	return nil;
}

static NSString *
rw_dd_build_cookie_header_for_host(id acct, NSString *targetHost,
    NSDictionary<NSString *, NSString *> *genCookies,
    NSDictionary<NSString *, NSString *> *buyCookies,
    NSMutableDictionary<NSString *, NSString *> *outMap,
    size_t *countOut, bool *hasMzAtOut)
{
	NSMutableDictionary<NSString *, NSString *> *m = (outMap != nil)
	    ? outMap : [NSMutableDictionary dictionaryWithCapacity:24];
	[m removeAllObjects];
	const char *hostC = (targetHost != nil) ? targetHost.UTF8String : "downloaddispatch.itunes.apple.com";
	NSURL *targetURL = [NSURL URLWithString:[NSString stringWithFormat:@"https://%s/", hostC]];
	NSURL *buyRootURL = [NSURL URLWithString:@"https://buy.itunes.apple.com/"];

	NSHTTPCookieStorage *cs = [NSHTTPCookieStorage sharedHTTPCookieStorage];
	if (cs != nil) {
		if (buyRootURL != nil) {
			rw_dd_merge_cookie_collection(m, [cs cookiesForURL:buyRootURL], hostC);
		}
		if (targetURL != nil) {
			rw_dd_merge_cookie_collection(m, [cs cookiesForURL:targetURL], hostC);
		}
	}
	if (acct != nil) {
		SEL cAllSel = sel_registerName("ams_cookies");
		if ([acct respondsToSelector:cAllSel]) {
			rw_dd_merge_cookie_collection(m, ((id (*)(id, SEL))objc_msgSend)(acct, cAllSel), hostC);
		}
		SEL cUrlSel = sel_registerName("ams_cookiesForURL:");
		if ([acct respondsToSelector:cUrlSel]) {
			if (buyRootURL != nil) {
				rw_dd_merge_cookie_collection(m,
				    ((id (*)(id, SEL, id))objc_msgSend)(acct, cUrlSel, buyRootURL), hostC);
			}
			if (targetURL != nil) {
				rw_dd_merge_cookie_collection(m,
				    ((id (*)(id, SEL, id))objc_msgSend)(acct, cUrlSel, targetURL), hostC);
			}
		}
	}
	if (genCookies != nil) {
		for (NSString *k in genCookies) {
			rw_dd_store_cookie_pair(m, k, genCookies[k]);
		}
	}
	if (buyCookies != nil) {
		for (NSString *k in buyCookies) {
			rw_dd_store_cookie_pair(m, k, buyCookies[k]);
		}
	}

	bool hasMzAt = false;
	NSMutableString *hdr = [NSMutableString stringWithCapacity:512];
	for (NSString *k in m) {
		if (rw_dd_is_mzat_cookie_name(k.UTF8String)) {
			hasMzAt = true;
		}
		if (hdr.length > 0) {
			[hdr appendString:@"; "];
		}
		[hdr appendFormat:@"%@=%@", k, m[k]];
	}
	if (countOut != NULL) *countOut = (size_t)m.count;
	if (hasMzAtOut != NULL) *hasMzAtOut = hasMzAt;
	return hdr;
}

static NSString *
rw_dd_sign_request(NSMutableURLRequest *req, NSData *xmlBody, id bag,
    rw_dd_sign_mode_t mode, const char **sigUsedOut)
{
	if (sigUsedOut != NULL) {
		*sigUsedOut = "none";
	}
	if (mode == RW_DD_SIGN_NONE || req == nil || xmlBody.length == 0) {
		return nil;
	}
	const char *amsMissTag = NULL;
	if (mode == RW_DD_SIGN_AMS_BAG && bag != nil) {
		Class mescalCls = objc_getClass("AMSMescal");
		SEL reqSigSel = sel_registerName("signaturePromiseFromRequest:type:bag:");
		if (mescalCls == Nil || ![(id)mescalCls respondsToSelector:reqSigSel]) {
			amsMissTag = "sha1_20(nosel)";
		} else {
			id prom = ((id (*)(id, SEL, id, NSInteger, id))objc_msgSend)(
			    (id)mescalCls, reqSigSel, req, (NSInteger)1, bag);
			if (prom != nil && [prom respondsToSelector:sel_registerName("addFinishBlock:")]) {
				__block NSString *sigStr = nil;
				__block long errCode = 0;
				__block bool sawErr = false;
				__block bool timedOut = false;
				dispatch_semaphore_t sem = dispatch_semaphore_create(0);
				void (^fin)(id, id) = ^(id res, id err) {
					NSString *cand = nil;
					if ([res isKindOfClass:[NSString class]] && [(NSString *)res length] > 0 &&
					    rw_dd_header_value_safe([(NSString *)res UTF8String], 4096u)) {
						cand = [(NSString *)res copy];
					} else if ([res isKindOfClass:[NSData class]] && [(NSData *)res length] > 0) {
						cand = [(NSData *)res base64EncodedStringWithOptions:0];
					}
					long ec = 0;
					bool hasE = false;
					if ([err isKindOfClass:[NSError class]]) {
						ec = (long)[(NSError *)err code];
						hasE = true;
					}
					pthread_mutex_lock(&g_sync_http_mu);
					if (!timedOut) {
						sigStr = cand;
						errCode = ec;
						sawErr = hasE;
					}
					pthread_mutex_unlock(&g_sync_http_mu);
					dispatch_semaphore_signal(sem);
				};
				((void (*)(id, SEL, id))objc_msgSend)(prom, sel_registerName("addFinishBlock:"), fin);
				long waited = dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 4LL * NSEC_PER_SEC));
				NSString *outSig = nil;
				bool didErr = false;
				long outErrCode = 0;
				pthread_mutex_lock(&g_sync_http_mu);
				if (waited != 0) {
					timedOut = true;
				} else {
					outSig = sigStr;
					didErr = sawErr;
					outErrCode = errCode;
				}
				pthread_mutex_unlock(&g_sync_http_mu);
				if (outSig.length > 0) {
					if (sigUsedOut != NULL) {
						*sigUsedOut = "ams_bag";
					}
					return outSig;
				}
				if (waited != 0) {
					amsMissTag = "sha1_20(to)";
				} else if (didErr) {
					rw_log("redwood_store[appstored]: AMSMescal signaturePromiseFromRequest err=%ld\n", outErrCode);
					amsMissTag = "sha1_20(err)";
				} else {
					amsMissTag = "sha1_20(empty)";
				}
			} else {
				amsMissTag = "sha1_20(noprom)";
			}
		}
	}
	/* Fallback (or explicit SHA1_20): sign 20-byte SHA-1 of XML body (matches AMSMescal Type 1) */
	uint8_t sha20[20];
	rw_dd_sha1((const uint8_t *)xmlBody.bytes, (size_t)xmlBody.length, sha20);
	NSData *sig = rw_sapd_sign([NSData dataWithBytes:sha20 length:sizeof(sha20)]);
	if (sig.length > 0) {
		NSString *sigB64 = [sig base64EncodedStringWithOptions:0];
		if (sigB64.length > 0) {
			if (sigUsedOut != NULL) {
				*sigUsedOut = (amsMissTag != NULL) ? amsMissTag : "sha1_20";
			}
			return sigB64;
		}
	}
	return nil;
}

static NSData *
rw_dd_post_plist_signed(NSString *urlStr, NSDictionary<NSString *, NSString *> *headers,
    NSDictionary *bodyDict, bool allowAppleRedirects, rw_dd_sign_mode_t signMode, id bag,
    const char **sigUsedOut, long *httpStatusOut)
{
	if (httpStatusOut != NULL) {
		*httpStatusOut = 0;
	}
	if (sigUsedOut != NULL) {
		*sigUsedOut = "none";
	}
	if (urlStr == nil || bodyDict == nil) {
		return nil;
	}
	NSError *serErr = nil;
	NSData *xmlBody = [NSPropertyListSerialization dataWithPropertyList:bodyDict
	                                                             format:NSPropertyListXMLFormat_v1_0
	                                                            options:0
	                                                              error:&serErr];
	if (xmlBody.length == 0) {
		return nil;
	}

	NSURL *curURL = [NSURL URLWithString:urlStr];
	if (curURL == nil) {
		return nil;
	}
	NSMutableDictionary<NSString *, NSString *> *effHdrs = (headers != nil)
	    ? [headers mutableCopy] : [NSMutableDictionary dictionary];
	if (signMode != RW_DD_SIGN_NONE) {
		NSMutableURLRequest *signReq = [NSMutableURLRequest requestWithURL:curURL];
		signReq.HTTPMethod = @"POST";
		signReq.HTTPBody = xmlBody;
		for (NSString *k in effHdrs) {
			NSString *v = effHdrs[k];
			if ([v isKindOfClass:[NSString class]] && v.length > 0) {
				[signReq setValue:v forHTTPHeaderField:k];
			}
		}
		NSString *sigHdr = rw_dd_sign_request(signReq, xmlBody, bag, signMode, sigUsedOut);
		if (sigHdr.length > 0) {
			rw_dd_set_header_ci(effHdrs, @"X-Apple-ActionSignature", sigHdr);
		}
	}
	NSString *origHost = curURL.host.lowercaseString;
	NSData *finalResp = nil;
	long finalStatus = 0;

	int maxHops = allowAppleRedirects ? 4 : 1;
	for (int hop = 0; hop < maxHops; hop++) {
		NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:curURL];
		req.HTTPMethod = @"POST";
		req.HTTPBody = xmlBody;
		for (NSString *k in effHdrs) {
			NSString *v = effHdrs[k];
			if ([v isKindOfClass:[NSString class]] && v.length > 0) {
				[req setValue:v forHTTPHeaderField:k];
			}
		}

		t_in_dd_fetch++;
		long status = 0;
		NSString *redirLoc = nil;
		NSData *respData = rw_sync_http_request(rw_dd_session(), req, 12, 2u * 1024u * 1024u, &status, &redirLoc);
		t_in_dd_fetch--;

		finalStatus = status;
		finalResp = respData;
		if (!allowAppleRedirects || redirLoc.length == 0 || hop + 1 >= maxHops) {
			break;
		}
		NSURL *nextURL = [NSURL URLWithString:redirLoc relativeToURL:curURL].absoluteURL;
		char nextHost[256] = "";
		if (nextURL == nil || !rw_dd_redirect_url_allowed(nextURL.absoluteString.UTF8String, nextHost, sizeof(nextHost))) {
			break;
		}
		/* Never forward X-Token or X-Apple-GS-Token across host boundary on redirect */
		if (origHost != nil && !rw_dd_str_eq_ci(origHost.UTF8String, nextHost)) {
			rw_dd_set_header_ci(effHdrs, @"X-Token", nil);
			rw_dd_set_header_ci(effHdrs, @"X-Apple-GS-Token", nil);
			rw_dd_set_header_ci(effHdrs, @"X-Apple-GS-Token-Identifier", nil);
		}
		curURL = nextURL;
	}

	if (httpStatusOut != NULL) {
		*httpStatusOut = finalStatus;
	}
	return finalResp;
}

static NSData *
rw_dd_post_plist_ex(NSString *urlStr, NSDictionary<NSString *, NSString *> *headers,
    NSDictionary *bodyDict, bool allowAppleRedirects, bool signMescal, long *httpStatusOut)
{
	return rw_dd_post_plist_signed(urlStr, headers, bodyDict, allowAppleRedirects,
	    signMescal ? RW_DD_SIGN_SHA1_20 : RW_DD_SIGN_NONE, nil, NULL, httpStatusOut);
}

typedef struct {
	char fail[32];
	long plist_status;
	size_t songs_count;
	size_t dp_len;
	uint64_t uncompressed_size;
	char keys[128];
	char msg[72];
} rw_dd_diag_t;

static void
rw_dd_diag_init(rw_dd_diag_t *d)
{
	if (d == NULL) {
		return;
	}
	memset(d, 0, sizeof(*d));
	strlcpy(d->fail, "none", sizeof(d->fail));
	d->plist_status = -1;
	strlcpy(d->keys, "none", sizeof(d->keys));
	strlcpy(d->msg, "none", sizeof(d->msg));
}

static void
rw_dd_collect_diag_from_root(NSDictionary *root, rw_dd_diag_t *diag)
{
	if (root == nil || diag == NULL) {
		return;
	}
	/* Collect strictly allowlisted structural top-level key names only */
	char kbuf[128] = "";
	size_t kpos = 0u;
	size_t other_cnt = 0u;
	NSArray *sortedKeys = [[root allKeys] sortedArrayUsingComparator:^NSComparisonResult(id a, id b) {
		NSString *sa = [a isKindOfClass:[NSString class]] ? (NSString *)a : @"";
		NSString *sb = [b isKindOfClass:[NSString class]] ? (NSString *)b : @"";
		return [sa compare:sb];
	}];
	for (id k in sortedKeys) {
		if (![k isKindOfClass:[NSString class]]) {
			other_cnt++;
			continue;
		}
		const char *ks = [(NSString *)k UTF8String];
		if (!rw_dd_is_safe_diag_key(ks)) {
			other_cnt++;
			continue;
		}
		size_t kl = strlen(ks);
		if (kpos + kl + 2u < sizeof(kbuf) - 12u) {
			if (kpos > 0u) {
				kbuf[kpos++] = ',';
			}
			memcpy(kbuf + kpos, ks, kl);
			kpos += kl;
			kbuf[kpos] = '\0';
		}
	}
	if (other_cnt > 0u) {
		snprintf(kbuf + kpos, sizeof(kbuf) - kpos, "%s+%zu", kpos > 0u ? "," : "", other_cnt);
	}
	strlcpy(diag->keys, kbuf[0] != '\0' ? kbuf : "empty", sizeof(diag->keys));

	id cm = root[@"customerMessage"];
	if ([cm isKindOfClass:[NSString class]] && [(NSString *)cm length] > 0) {
		rw_dd_sanitize_customer_msg([(NSString *)cm UTF8String], diag->msg, sizeof(diag->msg));
	}
	id stObj = root[@"status"];
	if ([stObj isKindOfClass:[NSNumber class]]) {
		diag->plist_status = (long)[(NSNumber *)stObj integerValue];
	}
	id songsObj = root[@"songList"];
	if ([songsObj isKindOfClass:[NSArray class]]) {
		diag->songs_count = (size_t)[(NSArray *)songsObj count];
	}
}

static bool
rw_dd_parse_asset_plist(NSData *respData, const char *sourceTag,
    NSString *__autoreleasing *outURL, uint64_t *outFileSize,
    NSArray<NSString *> *__autoreleasing *outChunkHashes, uint32_t *outChunkSize,
    NSData *__autoreleasing *outSinf, const char **outSourceTag,
    rw_dd_diag_t *diagOut)
{
	rw_dd_diag_t localDiag;
	rw_dd_diag_t *diag = (diagOut != NULL) ? diagOut : &localDiag;
	rw_dd_diag_init(diag);

	if (respData.length == 0) {
		strlcpy(diag->fail, "empty_body", sizeof(diag->fail));
		return false;
	}
	id plist = [NSPropertyListSerialization propertyListWithData:respData
	                                                     options:NSPropertyListImmutable
	                                                      format:NULL
	                                                       error:nil];
	if (![plist isKindOfClass:[NSDictionary class]]) {
		strlcpy(diag->fail, "not_plist", sizeof(diag->fail));
		return false;
	}
	NSDictionary *root = (NSDictionary *)plist;
	rw_dd_collect_diag_from_root(root, diag);

	id ft = root[@"failureType"];
	if ([ft isKindOfClass:[NSString class]] && [(NSString *)ft length] > 0) {
		char sft[24];
		rw_dd_sanitize_customer_msg([(NSString *)ft UTF8String], sft, sizeof(sft));
		for (size_t i = 0u; sft[i] != '\0'; i++) {
			if (sft[i] == ' ') sft[i] = '_';
		}
		strlcpy(diag->fail, sft[0] != '\0' ? sft : "fail", sizeof(diag->fail));
		return false;
	}
	if ([ft isKindOfClass:[NSNumber class]] && [(NSNumber *)ft longLongValue] != 0) {
		snprintf(diag->fail, sizeof(diag->fail), "%lld", [(NSNumber *)ft longLongValue]);
		return false;
	}
	id metricsObj = root[@"metrics"];
	if ([metricsObj isKindOfClass:[NSDictionary class]]) {
		id mc = ((NSDictionary *)metricsObj)[@"messageCode"];
		if ([mc isKindOfClass:[NSNumber class]] && [(NSNumber *)mc longLongValue] != 0) {
			snprintf(diag->fail, sizeof(diag->fail), "mc=%lld", [(NSNumber *)mc longLongValue]);
		} else if ([mc isKindOfClass:[NSString class]] && [(NSString *)mc length] > 0 &&
		           ![(NSString *)mc isEqualToString:@"0"]) {
			char smc[20];
			rw_dd_sanitize_customer_msg([(NSString *)mc UTF8String], smc, sizeof(smc));
			for (size_t i = 0u; smc[i] != '\0'; i++) {
				if (smc[i] == ' ') smc[i] = '_';
			}
			snprintf(diag->fail, sizeof(diag->fail), "mc=%s", smc[0] != '\0' ? smc : "err");
		}
	}
	id stObj = root[@"status"];
	if ([stObj isKindOfClass:[NSNumber class]] && [(NSNumber *)stObj integerValue] != 0) {
		if (strcmp(diag->fail, "none") == 0) {
			snprintf(diag->fail, sizeof(diag->fail), "st=%ld", (long)[(NSNumber *)stObj integerValue]);
		}
		return false;
	}
	id songsObj = root[@"songList"];
	if (![songsObj isKindOfClass:[NSArray class]] || [(NSArray *)songsObj count] == 0) {
		if (strcmp(diag->fail, "none") == 0) {
			strlcpy(diag->fail, "no_songs", sizeof(diag->fail));
		}
		return false;
	}
	id firstObj = [(NSArray *)songsObj objectAtIndex:0];
	if (![firstObj isKindOfClass:[NSDictionary class]]) {
		strlcpy(diag->fail, "bad_item", sizeof(diag->fail));
		return false;
	}
	NSDictionary *item = (NSDictionary *)firstObj;
	id urlObj = item[@"URL"];
	if (![urlObj isKindOfClass:[NSString class]]) {
		strlcpy(diag->fail, "no_url", sizeof(diag->fail));
		return false;
	}
	NSString *urlStr = (NSString *)urlObj;
	id dpObj = item[@"dpInfo"] != nil ? item[@"dpInfo"] : item[@"dp-info"];
	size_t topDpLen = 0u;
	if ([dpObj isKindOfClass:[NSData class]]) {
		topDpLen = (size_t)[(NSData *)dpObj length];
	} else if ([dpObj isKindOfClass:[NSString class]]) {
		topDpLen = (size_t)[(NSString *)dpObj length];
	}
	NSData *sinfData = nil;
	size_t sinfDpLen = 0u;
	id sinfsObj = item[@"sinfs"];
	if ([sinfsObj isKindOfClass:[NSArray class]]) {
		for (id sEntry in (NSArray *)sinfsObj) {
			if ([sEntry isKindOfClass:[NSDictionary class]]) {
				NSDictionary *se = (NSDictionary *)sEntry;
				if (sinfData == nil) {
					id sd = se[@"sinf"];
					if ([sd isKindOfClass:[NSData class]] && [(NSData *)sd length] > 0) {
						sinfData = (NSData *)sd;
					}
				}
				if (sinfDpLen == 0u) {
					id sdp = se[@"dpInfo"] != nil ? se[@"dpInfo"] : se[@"dp-info"];
					if ([sdp isKindOfClass:[NSData class]]) {
						sinfDpLen = (size_t)[(NSData *)sdp length];
					} else if ([sdp isKindOfClass:[NSString class]]) {
						sinfDpLen = (size_t)[(NSString *)sdp length];
					}
				}
			}
		}
	}
	size_t dpLen = rw_dd_combined_dp_len(topDpLen, sinfDpLen);
	diag->dp_len = dpLen;

	uint64_t fileSize = 0ULL;
	uint64_t uncompressedSize = 0ULL;
	id assetInfo = item[@"asset-info"];
	if ([assetInfo isKindOfClass:[NSDictionary class]]) {
		NSDictionary *ai = (NSDictionary *)assetInfo;
		fileSize = rw_obj_to_u64(ai[@"file-size"]);
		uncompressedSize = rw_obj_to_u64(ai[@"uncompressedSize"]);
		if (uncompressedSize == 0ULL) {
			uncompressedSize = rw_obj_to_u64(ai[@"uncompressed-size"]);
		}
	}
	if (uncompressedSize == 0ULL) {
		uncompressedSize = rw_obj_to_u64(item[@"uncompressedSize"]);
	}
	if (uncompressedSize == 0ULL) {
		uncompressedSize = rw_obj_to_u64(item[@"uncompressed-size"]);
	}
	id metaObj = item[@"metadata"];
	if (uncompressedSize == 0ULL && [metaObj isKindOfClass:[NSDictionary class]]) {
		NSDictionary *md = (NSDictionary *)metaObj;
		uncompressedSize = rw_obj_to_u64(md[@"uncompressedSize"]);
		if (uncompressedSize == 0ULL) {
			uncompressedSize = rw_obj_to_u64(md[@"uncompressed-size"]);
		}
	}
	diag->uncompressed_size = uncompressedSize;
	if (!rw_dd_validate_asset(urlStr.UTF8String, dpLen, fileSize)) {
		strlcpy(diag->fail, dpLen > 0u ? "has_dpinfo" : "bad_url", sizeof(diag->fail));
		return false;
	}

	NSArray<NSString *> *chunkHashes = nil;
	uint32_t chunkSize = 0u;
	id chunksObj = item[@"chunks"];
	if ([chunksObj isKindOfClass:[NSDictionary class]]) {
		NSDictionary *cd = (NSDictionary *)chunksObj;
		uint64_t csz = rw_obj_to_u64(cd[@"chunkSize"]);
		id hObj = cd[@"hashes"];
		if (csz > 0ULL && csz <= (uint64_t)UINT32_MAX &&
		    [hObj isKindOfClass:[NSArray class]] && [(NSArray *)hObj count] > 0) {
			BOOL allStr = YES;
			for (id h in (NSArray *)hObj) {
				if (![h isKindOfClass:[NSString class]] || [(NSString *)h length] < 32) {
					allStr = NO;
					break;
				}
			}
			if (allStr) {
				chunkHashes = (NSArray<NSString *> *)hObj;
				chunkSize = (uint32_t)csz;
			}
		}
	}

	if (outURL == NULL) {
		return false;
	}
	*outURL = urlStr;
	if (outFileSize != NULL) *outFileSize = fileSize;
	if (outChunkHashes != NULL) *outChunkHashes = chunkHashes;
	if (outChunkSize != NULL) *outChunkSize = chunkSize;
	if (outSinf != NULL) *outSinf = sinfData;
	if (outSourceTag != NULL) *outSourceTag = sourceTag;
	return true;
}

static void
rw_dd_capture_buy_resp_diag(NSData *data, long httpStatus, NSString *path, const char *httpMethod)
{
	if (data.length == 0) {
		return;
	}
	rw_dd_diag_t d;
	(void)rw_dd_parse_asset_plist(data, "NativeBuy",
	    NULL, NULL, NULL, NULL, NULL, NULL, &d);
	NSString *sum = [NSString stringWithFormat:@"http=%ld,fail=%.16s,songs=%zu,dp=%zu,keys=%.64s",
	    httpStatus, d.fail, d.songs_count, d.dp_len, d.keys];
	pthread_mutex_lock(&g_dd_cache_mu);
	g_dd_win_buy_resp_summary = sum;
	pthread_mutex_unlock(&g_dd_cache_mu);

	size_t topCnt = 0u;
	NSString *fullKeys = nil;
	NSDictionary *rootDict = nil;
	id plist = [NSPropertyListSerialization propertyListWithData:data
	                                                     options:NSPropertyListImmutable
	                                                      format:NULL
	                                                       error:nil];
	if ([plist isKindOfClass:[NSDictionary class]]) {
		rootDict = (NSDictionary *)plist;
		fullKeys = rw_diag_collect_key_csv([rootDict allKeys], 448u, &topCnt);
	}
	rw_log("redwood_store[%s]: buy_resp method=%.12s path=%.64s http=%ld st=%ld fail=%.24s songs=%zu dp=%zu keys_cnt=%lu keys=%.420s msg=%.72s\n",
	    g_proc, httpMethod != NULL ? httpMethod : "none",
	    path != nil ? path.UTF8String : "none",
	    httpStatus, d.plist_status, d.fail, d.songs_count, d.dp_len,
	    (unsigned long)topCnt,
	    fullKeys.UTF8String ?: d.keys,
	    d.msg);
	if (rootDict != nil) {
		rw_diag_log_song0_keys("buy_resp_song0", path, rootDict);
	}
}

static NSString *
rw_pp_redact_account_name(NSString *text)
{
	if (![text isKindOfClass:[NSString class]] || text.length == 0) return text;
	pthread_mutex_lock(&g_buy_account_mu);
	NSString *name = g_buy_account_name;
	pthread_mutex_unlock(&g_buy_account_mu);
	if (name.length > 0) {
		return [text stringByReplacingOccurrencesOfString:name withString:@"[account]"];
	}
	return text;
}

static id
rw_pp_name_account_in_dialog(id respObj, uint64_t dsid)
{
	if (![respObj isKindOfClass:[NSDictionary class]]) return respObj;
	NSDictionary *pd = (NSDictionary *)respObj;
	id dlgObj = pd[@"dialog"];
	if (![dlgObj isKindOfClass:[NSDictionary class]]) return respObj;
	pthread_mutex_lock(&g_buy_account_mu);
	NSString *name = (dsid != 0ULL && dsid == g_buy_account_dsid) ? g_buy_account_name : nil;
	pthread_mutex_unlock(&g_buy_account_mu);
	if (name.length == 0) return respObj;
	NSDictionary *dlg = (NSDictionary *)dlgObj;
	NSMutableDictionary *named = nil;
	for (NSString *key in @[ @"message", @"explanation" ]) {
		id tv = dlg[key];
		if (![tv isKindOfClass:[NSString class]] || ![(NSString *)tv containsString:@"[?]"]) {
			continue;
		}
		if (named == nil) named = [dlg mutableCopy];
		named[key] = [(NSString *)tv stringByReplacingOccurrencesOfString:@"[?]" withString:name];
	}
	if (named == nil) return respObj;
	NSMutableDictionary *copy = [pd mutableCopy];
	copy[@"dialog"] = named;
	return copy;
}

static NSDictionary *
rw_pp_normalize_purchase_success(NSDictionary *dict, uint64_t dsid, NSData *__autoreleasing *outData)
{
	if (outData != NULL) *outData = nil;
	if (![dict isKindOfClass:[NSDictionary class]]) return nil;
	NSMutableDictionary *norm = [dict mutableCopy];
	if (norm == nil) return nil;
	norm[@"status"] = @0;
	norm[@"jingleDocType"] = @"purchaseSuccess";
	if (norm[@"dsPersonId"] == nil && dsid > 0ULL) {
		norm[@"dsPersonId"] = [NSString stringWithFormat:@"%llu", (unsigned long long)dsid];
	}
	[norm removeObjectForKey:@"failureType"];
	[norm removeObjectForKey:@"dialog"];
	[norm removeObjectForKey:@"authorized"];
	NSDictionary *frozen = [norm copy];
	if (outData != NULL) {
		*outData = [NSPropertyListSerialization dataWithPropertyList:frozen
		                                                      format:NSPropertyListXMLFormat_v1_0
		                                                     options:0
		                                                       error:nil];
	}
	return frozen;
}

static bool
rw_pp_song_list_valid(NSDictionary *dict)
{
	if (![dict isKindOfClass:[NSDictionary class]]) return false;
	id sl = dict[@"songList"];
	if (![sl isKindOfClass:[NSArray class]] || [(NSArray *)sl count] == 0) return false;
	id it0 = ((NSArray *)sl)[0];
	if (![it0 isKindOfClass:[NSDictionary class]]) return false;
	id urlObj = ((NSDictionary *)it0)[@"URL"];
	if ([urlObj isKindOfClass:[NSString class]] && [(NSString *)urlObj length] > 0) return true;
	return false;
}

static void
rw_pp_cache_sinfs_and_enroll(NSDictionary *dict, uint64_t fallbackItemId, uint64_t dsid, NSString *buyHost)
{
	if (![dict isKindOfClass:[NSDictionary class]]) return;
	id sl = dict[@"songList"];
	if (![sl isKindOfClass:[NSArray class]] || [(NSArray *)sl count] == 0) return;
	id it0Obj = ((NSArray *)sl)[0];
	if (![it0Obj isKindOfClass:[NSDictionary class]]) return;
	NSDictionary *it0 = (NSDictionary *)it0Obj;
	NSDictionary *md = [it0[@"metadata"] isKindOfClass:[NSDictionary class]] ? (NSDictionary *)it0[@"metadata"] : nil;
	uint64_t itemId = rw_pp_extract_u64(it0[@"songId"] ?: md[@"itemId"] ?: md[@"item-id"]);
	if (itemId == 0ULL) itemId = fallbackItemId;
	NSString *bid = [md[@"softwareVersionBundleId"] isKindOfClass:[NSString class]]
	    ? (NSString *)md[@"softwareVersionBundleId"] : nil;
	id sinfsObj = it0[@"sinfs"];
	if ([sinfsObj isKindOfClass:[NSArray class]]) {
		for (id seObj in (NSArray *)sinfsObj) {
			if (![seObj isKindOfClass:[NSDictionary class]]) continue;
			id sd = ((NSDictionary *)seObj)[@"sinf"];
			if ([sd isKindOfClass:[NSData class]] && [(NSData *)sd length] > 0) {
				rw_dd_sinf_cache_store(itemId, bid, (NSData *)sd);
				if (fallbackItemId > 0ULL && fallbackItemId != itemId) {
					rw_dd_sinf_cache_store(fallbackItemId, bid, (NSData *)sd);
				}
				break;
			}
		}
	}
	pthread_mutex_lock(&g_dd_cache_mu);
	uint64_t effDsid = (dsid > 0ULL) ? dsid : g_dd_dsid;
	NSString *effTok = (g_dd_buy_xtoken.length > 0) ? g_dd_buy_xtoken : g_dd_xtoken;
	NSString *effHost = (buyHost.length > 0 && rw_dd_is_buy_host(buyHost.UTF8String)) ? buyHost : g_dd_buy_host;
	NSString *effSf = g_dd_storefront;
	pthread_mutex_unlock(&g_dd_cache_mu);
	if (effDsid > 0ULL && effTok.length > 0) {
		rw_fp_maybe_trigger_auto_enroll(effDsid, effTok, effHost, effSf);
	}
}

static void rw_dd_set_header_ci_if_missing(NSMutableDictionary<NSString *, NSString *> *dict,
    NSString *key, NSString *val);

static NSDictionary *
rw_pp_fetch_volume_download(NSURLRequest *origReq, NSString *adamId, NSString *extVrs,
    NSString *fallbackGuid, long *httpStOut)
{
	if (httpStOut != NULL) *httpStOut = 0L;
	if (adamId.length == 0) return nil;
	pthread_mutex_lock(&g_dd_cache_mu);
	NSString *cachedHost = g_dd_buy_host;
	NSString *cachedSf = g_dd_storefront;
	NSString *cachedTok = (g_dd_buy_xtoken.length > 0) ? g_dd_buy_xtoken : g_dd_xtoken;
	uint64_t cachedDsid = g_dd_dsid;
	NSDictionary *cachedBuyHdrs = (g_dd_win_buy_hdrs != nil) ? [g_dd_win_buy_hdrs copy] : nil;
	NSString *cachedCookieRaw = g_dd_win_buy_cookie_raw;
	pthread_mutex_unlock(&g_dd_cache_mu);

	NSString *origHost = origReq.URL.host;
	NSString *buyHost = nil;
	if (origHost.length > 0 && rw_dd_is_buy_host(origHost.UTF8String)) {
		buyHost = [origHost lowercaseString];
	} else if (cachedHost.length > 0 && rw_dd_is_buy_host(cachedHost.UTF8String)) {
		buyHost = cachedHost;
	} else {
		buyHost = @RW_DD_DEFAULT_BUY_HOST;
	}
	bool sameHost = (origHost.length > 0 && rw_dd_str_eq_ci(origHost.UTF8String, buyHost.UTF8String));

	NSString *guid = rw_fetch_store_guid_cached();
	if (guid.length == 0) guid = fallbackGuid;
	if (guid.length == 0) return nil;

	NSMutableDictionary *bodyDict = [NSMutableDictionary dictionaryWithDictionary:@{
		@"salableAdamId": adamId,
		@"guid": guid,
		@"creditDisplay": @"",
	}];
	if (extVrs.length > 0) {
		bodyDict[@"externalVersionId"] = extVrs;
	}

	NSMutableDictionary<NSString *, NSString *> *hdrs = [NSMutableDictionary dictionaryWithCapacity:20];
	if (cachedBuyHdrs != nil) {
		for (NSString *k in cachedBuyHdrs) {
			if (!rw_dd_is_cloneable_auth_header(k.UTF8String)) continue;
			if ([k caseInsensitiveCompare:@"X-Apple-ActionSignature"] == NSOrderedSame) continue;
			NSString *v = cachedBuyHdrs[k];
			if ([v isKindOfClass:[NSString class]] && rw_dd_header_value_safe(v.UTF8String, 4096u)) {
				rw_dd_set_header_ci(hdrs, k, v);
			}
		}
	}
	NSDictionary<NSString *, NSString *> *oh = origReq.allHTTPHeaderFields;
	if (oh != nil) {
		for (NSString *k in oh) {
			if ([k caseInsensitiveCompare:@"X-Apple-ActionSignature"] == NSOrderedSame ||
			    [k caseInsensitiveCompare:@"Content-Encoding"] == NSOrderedSame ||
			    [k caseInsensitiveCompare:@"Content-Length"] == NSOrderedSame ||
			    [k caseInsensitiveCompare:@"Host"] == NSOrderedSame ||
			    rw_dd_is_thinning_header(k.UTF8String)) {
				continue;
			}
			if (!sameHost && ([k caseInsensitiveCompare:@"X-Token"] == NSOrderedSame ||
			    [k caseInsensitiveCompare:@"X-Apple-GS-Token"] == NSOrderedSame ||
			    [k caseInsensitiveCompare:@"X-Apple-GS-Token-Identifier"] == NSOrderedSame)) {
				continue;
			}
			id vo = oh[k];
			if ([vo isKindOfClass:[NSString class]] && rw_dd_header_value_safe([(NSString *)vo UTF8String], 4096u)) {
				rw_dd_set_header_ci(hdrs, k, (NSString *)vo);
			}
		}
	}
	rw_dd_set_header_ci(hdrs, @"User-Agent", @RW_AUTH_NATIVE_CONFIGURATOR_UA_STR);
	rw_dd_set_header_ci(hdrs, @"Content-Type", @"application/x-apple-plist");
	if (cachedTok.length > 0) {
		rw_dd_set_header_ci_if_missing(hdrs, @"X-Token", cachedTok);
	}
	if (cachedDsid > 0ULL) {
		NSString *ds = [NSString stringWithFormat:@"%llu", (unsigned long long)cachedDsid];
		rw_dd_set_header_ci_if_missing(hdrs, @"X-Dsid", ds);
		rw_dd_set_header_ci_if_missing(hdrs, @"iCloud-DSID", ds);
	}
	if (cachedSf.length > 0) {
		rw_dd_set_header_ci_if_missing(hdrs, @"X-Apple-Store-Front", cachedSf);
	}
	if (cachedCookieRaw.length > 0) {
		rw_dd_set_header_ci_if_missing(hdrs, @"Cookie", cachedCookieRaw);
	}

	NSString *urlStr = [NSString stringWithFormat:@"https://%@/WebObjects/MZFinance.woa/wa/volumeStoreDownloadProduct", buyHost];
	long st = 0L;
	NSData *resp = rw_dd_post_plist_signed(urlStr, hdrs, bodyDict, true, RW_DD_SIGN_NONE, nil, NULL, &st);
	if (httpStOut != NULL) *httpStOut = st;
	if (resp.length == 0) return nil;
	id pl = [NSPropertyListSerialization propertyListWithData:resp options:0 format:NULL error:nil];
	return [pl isKindOfClass:[NSDictionary class]] ? (NSDictionary *)pl : nil;
}

static pthread_mutex_t g_cfg_acq_mu = PTHREAD_MUTEX_INITIALIZER;
struct rw_cfg_fail_entry {
	uint64_t item_id;
	int64_t fail_ms;
};
static struct rw_cfg_fail_entry g_cfg_fail_cooldown[16];
static unsigned g_cfg_fail_next = 0u;

static bool
rw_cfg_in_fail_cooldown(uint64_t itemId)
{
	if (itemId == 0ULL) return false;
	int64_t nowMs = rw_monotonic_ms();
	pthread_mutex_lock(&g_cfg_acq_mu);
	for (unsigned i = 0u; i < 16u; i++) {
		if (g_cfg_fail_cooldown[i].item_id == itemId &&
		    g_cfg_fail_cooldown[i].fail_ms > 0LL &&
		    nowMs >= g_cfg_fail_cooldown[i].fail_ms &&
		    (nowMs - g_cfg_fail_cooldown[i].fail_ms) < 10000LL) {
			pthread_mutex_unlock(&g_cfg_acq_mu);
			return true;
		}
	}
	pthread_mutex_unlock(&g_cfg_acq_mu);
	return false;
}

static void
rw_cfg_record_fail(uint64_t itemId)
{
	if (itemId == 0ULL) return;
	int64_t nowMs = rw_monotonic_ms();
	pthread_mutex_lock(&g_cfg_acq_mu);
	for (unsigned i = 0u; i < 16u; i++) {
		if (g_cfg_fail_cooldown[i].item_id == itemId) {
			g_cfg_fail_cooldown[i].fail_ms = nowMs;
			pthread_mutex_unlock(&g_cfg_acq_mu);
			return;
		}
	}
	unsigned slot = g_cfg_fail_next % 16u;
	g_cfg_fail_next++;
	g_cfg_fail_cooldown[slot].item_id = itemId;
	g_cfg_fail_cooldown[slot].fail_ms = nowMs;
	pthread_mutex_unlock(&g_cfg_acq_mu);
}

static NSString *
rw_pp_extract_adam_from_buyparams(id bpObj)
{
	if (![bpObj isKindOfClass:[NSString class]]) return nil;
	NSString *qs = (NSString *)bpObj;
	if (qs.length == 0 || qs.length > 4096) return nil;
	NSURLComponents *c = [NSURLComponents componentsWithString:[@"https://local/?" stringByAppendingString:qs]];
	for (NSURLQueryItem *qi in c.queryItems) {
		if ([qi.name isEqualToString:@"salableAdamId"] || [qi.name isEqualToString:@"appAdamId"]) {
			if (qi.value.length > 0) {
				uint64_t v = rw_pp_extract_u64(qi.value);
				if (v > 0ULL) return [NSString stringWithFormat:@"%llu", (unsigned long long)v];
			}
		}
	}
	return nil;
}

static NSDictionary *
rw_pp_call_cfg_acquire(NSString *aniBase, NSString *adamId, NSString *extVrs, uint64_t dsid,
    NSString *buyHostHint, bool autoPurchase, bool savedOnly, int64_t timeoutSec,
    NSData *__autoreleasing *outData, long *httpStOut, char *errBuf, size_t errCap)
{
	if (outData != NULL) *outData = nil;
	if (httpStOut != NULL) *httpStOut = 0L;
	if (errBuf != NULL && errCap > 0u) errBuf[0] = '\0';
	if (aniBase.length == 0 || adamId.length == 0) return nil;

	pthread_mutex_lock(&g_dd_cache_mu);
	uint64_t effDsid = (dsid > 0ULL) ? dsid : g_dd_dsid;
	NSString *cachedHost = g_dd_buy_host;
	NSString *cachedSf = g_dd_storefront;
	NSString *cachedTok = (g_dd_buy_xtoken.length > 0) ? g_dd_buy_xtoken : g_dd_xtoken;
	NSString *cachedCookieRaw = g_dd_win_buy_cookie_raw;
	NSDictionary *cachedBuyCookies = (g_dd_buy_cookies != nil) ? [g_dd_buy_cookies copy] : nil;
	pthread_mutex_unlock(&g_dd_cache_mu);

	NSString *podHost = (cachedHost.length > 0 && rw_dd_is_buy_host(cachedHost.UTF8String)) ? cachedHost : buyHostHint;
	NSString *cookieHdr = cachedCookieRaw;
	if (cookieHdr.length == 0 && cachedBuyCookies.count > 0) {
		NSMutableArray<NSString *> *parts = [NSMutableArray arrayWithCapacity:cachedBuyCookies.count];
		for (NSString *ck in cachedBuyCookies) {
			NSString *cv = cachedBuyCookies[ck];
			if ([ck isKindOfClass:[NSString class]] && [cv isKindOfClass:[NSString class]]) {
				[parts addObject:[NSString stringWithFormat:@"%@=%@", ck, cv]];
			}
		}
		if (parts.count > 0) cookieHdr = [parts componentsJoinedByString:@"; "];
	}

	NSMutableDictionary *payload = [NSMutableDictionary dictionaryWithDictionary:@{
		@"item_id": adamId,
		@"auto_purchase": @(autoPurchase),
		@"saved_session_only": @(savedOnly),
	}];
	if (extVrs.length > 0) payload[@"external_version_id"] = extVrs;
	if (effDsid > 0ULL) payload[@"dsid"] = [NSString stringWithFormat:@"%llu", (unsigned long long)effDsid];
	if (podHost.length > 0 && rw_dd_is_buy_host(podHost.UTF8String)) payload[@"pod"] = podHost;
	if (cachedSf.length > 0) payload[@"storefront"] = cachedSf;
	if (cachedTok.length > 0) payload[@"x_token"] = cachedTok;
	if (cookieHdr.length > 0) payload[@"cookie"] = cookieHdr;

	NSData *reqJson = [NSJSONSerialization dataWithJSONObject:payload options:0 error:nil];
	if (reqJson.length == 0) return nil;
	NSString *endpoint = [aniBase stringByAppendingString:@"/v1/configurator/acquire"];
	long st = 0L;
	NSData *resp = rw_anisette_http_request(@"POST", endpoint, @"application/json", reqJson,
	    timeoutSec > 0 ? timeoutSec : 50, 262144u, &st);
	if (httpStOut != NULL) *httpStOut = st;
	if (st == 200L && resp.length > 0) {
		id pl = [NSPropertyListSerialization propertyListWithData:resp options:0 format:NULL error:nil];
		if ([pl isKindOfClass:[NSDictionary class]]) {
			NSDictionary *dict = (NSDictionary *)pl;
			if (rw_pp_song_list_valid(dict)) {
				NSDictionary *it0 = (NSDictionary *)((NSArray *)dict[@"songList"])[0];
				NSString *au = [it0[@"URL"] isKindOfClass:[NSString class]] ? (NSString *)it0[@"URL"] : nil;
				bool hasDp = (it0[@"dpInfo"] != nil || it0[@"dp-info"] != nil);
				if (!hasDp && au.length > 0 && !rw_store_url_is_osxapps(au.UTF8String)) {
					if (outData != NULL) *outData = resp;
					return dict;
				}
			}
		}
		if (errBuf != NULL && errCap > 0u) rw_auth_sanitize_diag_str("invalid_plist", errBuf, errCap, false);
		return nil;
	}
	if (resp.length > 0 && errBuf != NULL && errCap > 0u) {
		id jo = [NSJSONSerialization JSONObjectWithData:resp options:0 error:nil];
		if ([jo isKindOfClass:[NSDictionary class]] && [((NSDictionary *)jo)[@"error"] isKindOfClass:[NSString class]]) {
			rw_auth_sanitize_diag_str([(NSString *)((NSDictionary *)jo)[@"error"] UTF8String], errBuf, errCap, true);
		}
	}
	return nil;
}

static void
hook_purchase_proto_handle(id self, SEL _cmd, id task, id metrics, id decodedObj, id completion)
{
	if (!g_is_appstored || t_in_dd_fetch > 0) {
		if (orig_purchase_proto_handle != NULL) {
			orig_purchase_proto_handle(self, _cmd, task, metrics, decodedObj, completion);
		}
		return;
	}
	NSURLRequest *req = nil;
	NSURLRequest *origReq = nil;
	NSString *host = @"?";
	NSString *path = @"/";
	NSString *origHp = @"same";
	int isRedir = 0;
	long httpSt = 0L;
	if ([task isKindOfClass:[NSURLSessionTask class]]) {
		NSURLSessionTask *t = (NSURLSessionTask *)task;
		origReq = t.originalRequest;
		req = t.currentRequest ?: origReq;
		NSURL *u = req.URL;
		if (u.host.length > 0) host = u.host;
		if (u.path.length > 0) path = u.path;
		if (origReq != nil && origReq.URL != nil && u != nil &&
		    ![origReq.URL.absoluteString isEqualToString:u.absoluteString]) {
			isRedir = 1;
			origHp = [NSString stringWithFormat:@"%@%@",
			    origReq.URL.host ?: @"?", origReq.URL.path ?: @"/"];
		}
		if ([t.response isKindOfClass:[NSHTTPURLResponse class]]) {
			httpSt = (long)((NSHTTPURLResponse *)t.response).statusCode;
		}
	}
	NSDictionary *reqBody = rw_decode_store_req_plist(req);
	if (reqBody == nil && origReq != nil && origReq != req) {
		reqBody = rw_decode_store_req_plist(origReq);
	}
	NSString *adamId = (reqBody[@"salableAdamId"] != nil) ? [reqBody[@"salableAdamId"] description] : nil;
	if (adamId.length == 0 && reqBody[@"appAdamId"] != nil) {
		adamId = [reqBody[@"appAdamId"] description];
	}
	if (adamId.length == 0) {
		adamId = rw_pp_extract_adam_from_buyparams(reqBody[@"buyParams"]);
	}
	NSString *pricingParams = [reqBody[@"pricingParameters"] isKindOfClass:[NSString class]]
	    ? (NSString *)reqBody[@"pricingParameters"] : nil;
	NSString *extVrs = rw_pp_clean_ext_version(reqBody[@"appExtVrsId"] ?: reqBody[@"externalVersionId"]);
	NSString *reqGuid = [reqBody[@"guid"] isKindOfClass:[NSString class]] ? (NSString *)reqBody[@"guid"] : nil;
	bool isIAP = (pricingParams != nil && [pricingParams isEqualToString:@"IAP"]);
	bool isBuyProduct = (path != nil && [path containsString:@"buyProduct"]);
	bool isConfirmBuy = (path != nil && [path containsString:@"confirmBuy"]) ||
	    (origHp != nil && [origHp containsString:@"confirmBuy"]);
	bool isVolDl = (path != nil && [path containsString:@"volumeStoreDownloadProduct"]);

	bool isFreeKnown = false;
	bool isFreeVal = false;
	id priceObj = reqBody[@"price"];
	if (priceObj != nil) {
		NSString *ps = [[priceObj description] stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
		if (ps.length > 0) {
			NSScanner *sc = [NSScanner scannerWithString:ps];
			double pv = -1.0;
			if ([sc scanDouble:&pv] && sc.isAtEnd) {
				isFreeKnown = true;
				isFreeVal = (pv == 0.0);
			}
		}
	}
	if (!isFreeKnown) {
		uint64_t aNum = rw_pp_extract_u64(adamId);
		isFreeKnown = rw_lookup_buy_is_free(aNum, &isFreeVal);
	}

	char reqUa[32] = "none";
	char reqPp[24] = "none";
	char reqPt[16] = "none";
	int rSig = 0, rAmd = 0, rMd = 0, rImd = 0, rXtok = 0, rSer = 0, rKbLen = -1;
	unsigned long rCkLen = 0UL;
	if (req != nil) {
		NSDictionary<NSString *, NSString *> *rh = req.allHTTPHeaderFields;
		for (NSString *hk in rh) {
			if (![hk isKindOfClass:[NSString class]]) continue;
			id hv = rh[hk];
			if (![hv isKindOfClass:[NSString class]]) continue;
			NSString *hs = (NSString *)hv;
			if (hs.length == 0) continue;
			if ([hk caseInsensitiveCompare:@"X-Apple-ActionSignature"] == NSOrderedSame) rSig = 1;
			else if ([hk caseInsensitiveCompare:@"X-Apple-AMD"] == NSOrderedSame) rAmd = 1;
			else if ([hk caseInsensitiveCompare:@"X-Apple-MD"] == NSOrderedSame) rMd = 1;
			else if ([hk caseInsensitiveCompare:@"X-Apple-I-MD"] == NSOrderedSame) rImd = 1;
			else if ([hk caseInsensitiveCompare:@"X-Token"] == NSOrderedSame) rXtok = 1;
			else if ([hk caseInsensitiveCompare:@"Cookie"] == NSOrderedSame) rCkLen = (unsigned long)hs.length;
			else if ([hk caseInsensitiveCompare:@"User-Agent"] == NSOrderedSame) {
				NSString *first = [[hs componentsSeparatedByString:@" "] firstObject];
				rw_auth_sanitize_diag_str(first.UTF8String, reqUa, sizeof(reqUa), false);
			}
		}
	}
	if ([reqBody[@"pricingParameters"] isKindOfClass:[NSString class]]) {
		rw_auth_sanitize_diag_str([(NSString *)reqBody[@"pricingParameters"] UTF8String], reqPp, sizeof(reqPp), false);
	}
	if ([reqBody[@"productType"] isKindOfClass:[NSString class]]) {
		rw_auth_sanitize_diag_str([(NSString *)reqBody[@"productType"] UTF8String], reqPt, sizeof(reqPt), false);
	}
	if (reqBody[@"serialNumber"] != nil) rSer = 1;
	if ([reqBody[@"kbsync"] isKindOfClass:[NSData class]]) rKbLen = (int)[(NSData *)reqBody[@"kbsync"] length];
	else if ([reqBody[@"kbsync"] isKindOfClass:[NSString class]]) rKbLen = (int)[(NSString *)reqBody[@"kbsync"] length];

	pthread_mutex_lock(&g_dd_cache_mu);
	uint64_t dsid = g_dd_dsid;
	pthread_mutex_unlock(&g_dd_cache_mu);
	if (req != nil) {
		NSString *xd = [req valueForHTTPHeaderField:@"X-Dsid"];
		if (xd.length > 0) {
			uint64_t parsed = rw_pp_extract_u64(xd);
			if (parsed > 0ULL) dsid = parsed;
		}
	}

	id effObj = rw_pp_name_account_in_dialog(decodedObj, dsid);
	char failBuf[24] = "none";
	char custMsgBuf[88] = "none";
	char dlgMsgBuf[88] = "none";
	char dlgExplBuf[96] = "none";
	char actKindBuf[24] = "none";
	char jdtBuf[24] = "none";
	char assetHostBuf[48] = "none";
	NSString *respKeys = @"none";
	size_t respKeyCnt = 0u;
	NSString *dlgKeys = @"none";
	int dlgOkBtn = 0;
	NSString *firstAssetUrl = nil;
	long plistStatus = -9999L;
	long errNum = 0L;
	bool statusIsZero = false;
	bool hasDialog = false;
	bool hasValidSongs = false;
	int songCnt = 0;
	unsigned long dpLen = 0UL;
	int sinfCnt = 0;

	if ([effObj isKindOfClass:[NSDictionary class]]) {
		NSDictionary *pd = (NSDictionary *)effObj;
		NSString *rk = rw_diag_collect_key_csv([pd allKeys], 448u, &respKeyCnt);
		if (rk.length > 0) respKeys = rk;
		if (pd[@"jingleDocType"] != nil) {
			rw_auth_sanitize_diag_str([[pd[@"jingleDocType"] description] UTF8String], jdtBuf, sizeof(jdtBuf), false);
		}
		id ft = pd[@"failureType"];
		if (ft != nil) {
			rw_auth_sanitize_diag_str([[ft description] UTF8String], failBuf, sizeof(failBuf), false);
		}
		id st = pd[@"status"];
		if ([st respondsToSelector:@selector(integerValue)]) {
			plistStatus = (long)[st integerValue];
			statusIsZero = (plistStatus == 0L);
		}
		id en = pd[@"errorNumber"];
		if ([en respondsToSelector:@selector(integerValue)]) {
			errNum = (long)[en integerValue];
		}
		if ([pd[@"customerMessage"] isKindOfClass:[NSString class]]) {
			NSString *red = rw_pp_redact_account_name((NSString *)pd[@"customerMessage"]);
			rw_auth_sanitize_diag_str(red.UTF8String, custMsgBuf, sizeof(custMsgBuf), true);
		}
		if ([pd[@"dialog"] isKindOfClass:[NSDictionary class]]) {
			hasDialog = true;
			NSDictionary *dd = (NSDictionary *)pd[@"dialog"];
			NSString *dk = rw_dd_collect_safe_key_csv([dd allKeys], NULL);
			if (dk.length > 0) dlgKeys = dk;
			if ([dd[@"okButtonAction"] isKindOfClass:[NSDictionary class]] || dd[@"okButtonString"] != nil) {
				dlgOkBtn = 1;
			}
			if ([dd[@"message"] isKindOfClass:[NSString class]]) {
				NSString *red = rw_pp_redact_account_name((NSString *)dd[@"message"]);
				rw_auth_sanitize_diag_str(red.UTF8String, dlgMsgBuf, sizeof(dlgMsgBuf), true);
			}
			if ([dd[@"explanation"] isKindOfClass:[NSString class]]) {
				NSString *red = rw_pp_redact_account_name((NSString *)dd[@"explanation"]);
				rw_auth_sanitize_diag_str(red.UTF8String, dlgExplBuf, sizeof(dlgExplBuf), true);
			}
		}
		if ([pd[@"action"] isKindOfClass:[NSDictionary class]]) {
			id ak = ((NSDictionary *)pd[@"action"])[@"kind"];
			if (ak != nil) {
				rw_auth_sanitize_diag_str([[ak description] UTF8String], actKindBuf, sizeof(actKindBuf), false);
			}
		}
		hasValidSongs = rw_pp_song_list_valid(pd);
		if ([pd[@"songList"] isKindOfClass:[NSArray class]]) {
			NSArray *sl = (NSArray *)pd[@"songList"];
			songCnt = (int)sl.count;
			if (sl.count > 0 && [sl[0] isKindOfClass:[NSDictionary class]]) {
				NSDictionary *it0 = (NSDictionary *)sl[0];
				id dp = it0[@"dpInfo"] ?: it0[@"dp-info"];
				if ([dp isKindOfClass:[NSData class]]) dpLen = (unsigned long)[(NSData *)dp length];
				else if ([dp isKindOfClass:[NSString class]]) dpLen = (unsigned long)[(NSString *)dp length];
				id sinfs = it0[@"sinfs"];
				if ([sinfs isKindOfClass:[NSArray class]]) sinfCnt = (int)[(NSArray *)sinfs count];
				id au = it0[@"URL"] ?: it0[@"url"];
				if ([au isKindOfClass:[NSString class]]) {
					firstAssetUrl = (NSString *)au;
					NSURL *parsed = [NSURL URLWithString:firstAssetUrl];
					if (parsed.host.length > 0) {
						rw_auth_sanitize_diag_str(parsed.host.UTF8String, assetHostBuf, sizeof(assetHostBuf), false);
					}
				}
			}
		}
		if (songCnt > 0) {
			rw_pp_cache_sinfs_and_enroll(pd, rw_pp_extract_u64(adamId), dsid, host);
		}
	}

	bool signinReq = rw_store_failure_is_signin_req(failBuf);
	rw_log("redwood_store[appstored]: PurchaseProtoReq ua=%.32s sig=%d ck_len=%lu amd=%d md=%d imd=%d xtok=%d guid_len=%lu pp=%s pt=%s ser=%d kb_len=%d redir=%d orig_hp=%.80s item=%.24s free=%d/%d\n",
	    reqUa, rSig, rCkLen, rAmd, rMd, rImd, rXtok, (unsigned long)reqGuid.length,
	    reqPp, reqPt, rSer, rKbLen, isRedir, origHp.UTF8String ?: "same",
	    adamId.UTF8String ?: "none", isFreeKnown ? 1 : 0, isFreeVal ? 1 : 0);
	rw_log("redwood_store[appstored]: PurchaseProtoResp host=%.48s path=%.64s http=%ld st=%ld fail=%s err=%ld signin_req=%d jdt=%s songs=%d dp=%lu sinfs=%d asset=%.48s act=%s keys_cnt=%lu keys=%.420s dlg_keys=%.96s dlg_ok=%d msg=%s dlg=%s expl=%s\n",
	    host.UTF8String ?: "?", path.UTF8String ?: "?",
	    httpSt, plistStatus, failBuf, errNum, signinReq ? 1 : 0, jdtBuf,
	    songCnt, dpLen, sinfCnt, assetHostBuf, actKindBuf,
	    (unsigned long)respKeyCnt,
	    respKeys.UTF8String ?: "none", dlgKeys.UTF8String ?: "none", dlgOkBtn,
	    custMsgBuf, dlgMsgBuf, dlgExplBuf);
	if ([effObj isKindOfClass:[NSDictionary class]]) {
		rw_diag_log_song0_keys("PurchaseProtoSong0", path, (NSDictionary *)effObj);
	}

	bool isStdrdl = (pricingParams != nil && [pricingParams isEqualToString:@"STDRDL"]);
	char combinedMsg[256];
	snprintf(combinedMsg, sizeof(combinedMsg), "%s %s %s", custMsgBuf, dlgMsgBuf, dlgExplBuf);
	const char *cfgReason = rw_store_cfg_acquire_reason_ex(
	    isBuyProduct, isConfirmBuy, isVolDl, isIAP, statusIsZero, hasDialog, hasValidSongs,
	    isStdrdl, failBuf, combinedMsg, firstAssetUrl.UTF8String);
	rw_store_vol_dl_action_t action = rw_store_classify_buy_resp(
	    isBuyProduct, isVolDl, isIAP, statusIsZero, hasDialog, hasValidSongs,
	    pricingParams.UTF8String, failBuf, combinedMsg, firstAssetUrl.UTF8String);

	id wrappedComp = rw_wrap_purchase_proto_completion(completion, path, adamId);
	NSString *aniBase = rw_anisette_configured_url();
	uint64_t adamNum = rw_pp_extract_u64(adamId);
	bool tryCfg = (cfgReason != NULL && adamId.length > 0 && !rw_cfg_in_fail_cooldown(adamNum));
	if ((tryCfg || action != RW_VOL_DL_NONE) && adamId.length > 0 && req != nil &&
	    aniBase != nil && rw_anisette_is_loopback_url(aniBase.UTF8String)) {
		bool autoPurchase = isStdrdl ? false : rw_store_should_auto_purchase(isFreeKnown, isFreeVal, pricingParams.UTF8String);
		bool dropEvidForCfg = (cfgReason != NULL &&
		    (strcmp(cfgReason, "mac_build") == 0 || strcmp(cfgReason, "empty") == 0));
		id selfCopy = self;
		id taskCopy = task;
		id metricsCopy = metrics;
		id effCopy = effObj;
		id compCopy = wrappedComp;
		NSURLRequest *reqCopy = [req copy];
		NSString *aniCopy = [aniBase copy];
		NSString *adamCopy = [adamId copy];
		NSString *extCopy = [extVrs copy];
		NSString *guidCopy = [reqGuid copy];
		NSString *hostCopy = [host copy];
		NSString *reasonStr = cfgReason != NULL ? [NSString stringWithUTF8String:cfgReason] : @"none";
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			@autoreleasepool {
				if (tryCfg) {
					NSData *candData = nil;
					long cSt = 0L;
					char cErr[64] = "";
					NSDictionary *cand = rw_pp_call_cfg_acquire(aniCopy, adamCopy,
					    dropEvidForCfg ? nil : extCopy, dsid, hostCopy,
					    autoPurchase, false, 50, &candData, &cSt, cErr, sizeof(cErr));
					if (cand != nil) {
						NSArray *sl = (NSArray *)cand[@"songList"];
						NSDictionary *it0 = (NSDictionary *)sl[0];
						NSArray *sinfs = [it0[@"sinfs"] isKindOfClass:[NSArray class]] ? (NSArray *)it0[@"sinfs"] : nil;
						NSURL *au = [it0[@"URL"] isKindOfClass:[NSString class]] ? [NSURL URLWithString:it0[@"URL"]] : nil;
						if (candData.length == 0u) {
							candData = [NSPropertyListSerialization dataWithPropertyList:cand
							                                                      format:NSPropertyListXMLFormat_v1_0
							                                                     options:0
							                                                       error:nil];
						}
						if (taskCopy != nil && candData.length > 0u) {
							objc_setAssociatedObject(taskCopy, &kSynthBuyAssocKey,
							    @{@"data": candData, @"obj": cand}, OBJC_ASSOCIATION_RETAIN);
						}
						rw_log("redwood_store[appstored]: PurchaseProto cfg_acquire OK reason=%s auto=%d item=%.24s songs=%lu sinfs=%lu bytes=%lu host=%.48s\n",
						    reasonStr.UTF8String ?: "none", autoPurchase ? 1 : 0, adamCopy.UTF8String ?: "?",
						    (unsigned long)sl.count, (unsigned long)sinfs.count,
						    (unsigned long)candData.length,
						    au.host.UTF8String ?: "?");
						rw_pp_cache_sinfs_and_enroll(cand, adamNum, dsid, hostCopy);
						if (orig_purchase_proto_handle != NULL) {
							orig_purchase_proto_handle(selfCopy, _cmd, taskCopy, metricsCopy, cand, compCopy);
						} else if (compCopy != nil) {
							((void (^)(id))compCopy)(nil);
						}
						return;
					}
					rw_cfg_record_fail(adamNum);
					rw_log("redwood_store[appstored]: PurchaseProto cfg_acquire MISS reason=%s auto=%d item=%.24s http=%ld err=%.64s\n",
					    reasonStr.UTF8String ?: "none", autoPurchase ? 1 : 0, adamCopy.UTF8String ?: "?",
					    cSt, cErr[0] ? cErr : "none");
				}
				id outObj = effCopy;
				if (action != RW_VOL_DL_NONE) {
					int maxAttempts = (action == RW_VOL_DL_STDQ_AUTO || action == RW_VOL_DL_TRANSIENT_RETRY) ? 3 : 1;
					static const useconds_t kAutoDelays[3] = { 0u, 500000u, 1000000u };
					static const useconds_t kRetryDelays[3] = { 500000u, 1200000u, 2000000u };
					for (int attempt = 0; attempt < maxAttempts; attempt++) {
						useconds_t delay = (action == RW_VOL_DL_TRANSIENT_RETRY) ? kRetryDelays[attempt] : kAutoDelays[attempt];
						if (delay > 0u) usleep(delay);
						long vSt = 0L;
						NSDictionary *cand = rw_pp_fetch_volume_download(reqCopy, adamCopy, extCopy, guidCopy, &vSt);
						bool valid = rw_pp_song_list_valid(cand);
						NSString *cft = (cand != nil && cand[@"failureType"] != nil) ? [cand[@"failureType"] description] : nil;
						NSUInteger cCnt = (cand != nil && [cand[@"songList"] isKindOfClass:[NSArray class]])
						    ? [(NSArray *)cand[@"songList"] count] : 0u;
						rw_log("redwood_store[appstored]: PurchaseProto volDL action=%d try=%d/%d item=%.24s http=%ld songs=%lu ft=%.16s\n",
						    (int)action, attempt + 1, maxAttempts, adamCopy.UTF8String ?: "?",
						    vSt, (unsigned long)cCnt, cft != nil ? cft.UTF8String : "none");
						if (valid) {
							NSData *candData = nil;
							NSDictionary *normCand = rw_pp_normalize_purchase_success(cand, dsid, &candData) ?: cand;
							if (taskCopy != nil && candData.length > 0u) {
								objc_setAssociatedObject(taskCopy, &kSynthBuyAssocKey,
								    @{@"data": candData, @"obj": normCand}, OBJC_ASSOCIATION_RETAIN);
							}
							rw_pp_cache_sinfs_and_enroll(normCand, adamNum, dsid, hostCopy);
							outObj = normCand;
							break;
						}
						if (action == RW_VOL_DL_STDQ_AUTO && cft != nil && ![cft isEqualToString:@"9610"]) {
							break;
						}
						if (action == RW_VOL_DL_TRANSIENT_RETRY && cft != nil &&
						    !rw_store_failure_is_transient_buy(cft.UTF8String)) {
							break;
						}
					}
				}
				if (orig_purchase_proto_handle != NULL) {
					orig_purchase_proto_handle(selfCopy, _cmd, taskCopy, metricsCopy, outObj, compCopy);
				} else if (compCopy != nil) {
					((void (^)(id))compCopy)(nil);
				}
			}
		});
		return;
	}

	if (hasValidSongs && [effObj isKindOfClass:[NSDictionary class]]) {
		NSDictionary *pd = (NSDictionary *)effObj;
		bool isMacAsset = (firstAssetUrl.length > 0 && rw_store_url_is_osxapps(firstAssetUrl.UTF8String));
		NSString *curJdt = [pd[@"jingleDocType"] isKindOfClass:[NSString class]] ? (NSString *)pd[@"jingleDocType"] : nil;
		if (rw_store_purchase_needs_normalization(hasValidSongs, isMacAsset, statusIsZero,
		        curJdt.UTF8String, pd[@"failureType"] != nil, hasDialog,
		        pd[@"authorized"] != nil, pd[@"dsPersonId"] != nil, dsid)) {
			NSData *normData = nil;
			NSDictionary *normDict = rw_pp_normalize_purchase_success(pd, dsid, &normData);
			if (normDict != nil && normData.length > 0u) {
				if (task != nil) {
					objc_setAssociatedObject(task, &kSynthBuyAssocKey,
					    @{@"data": normData, @"obj": normDict}, OBJC_ASSOCIATION_RETAIN);
				}
				effObj = normDict;
				rw_log("redwood_store[appstored]: PurchaseProto normalized purchaseSuccess path=%.64s item=%.24s bytes=%lu (was st=%ld jdt=%s)\n",
				    path.UTF8String ?: "/", adamId.UTF8String ?: "none",
				    (unsigned long)normData.length, plistStatus, jdtBuf);
			}
		}
	}

	if (orig_purchase_proto_handle != NULL) {
		orig_purchase_proto_handle(self, _cmd, task, metrics, effObj, wrappedComp);
	} else if (wrappedComp != nil) {
		((void (^)(id))wrappedComp)(nil);
	}
}

static void
rw_dd_set_header_ci_if_missing(NSMutableDictionary<NSString *, NSString *> *dict,
    NSString *key, NSString *val)
{
	if (dict == nil || key == nil || val.length == 0) {
		return;
	}
	for (NSString *ek in dict) {
		if ([ek caseInsensitiveCompare:key] == NSOrderedSame && dict[ek].length > 0) {
			return;
		}
	}
	dict[key] = val;
}

#define RW_DD_FALLBACK_IOS_UA \
	"appstored/1.0 iOS/26.6.2 model/iPhone17,1 hwp/t8140 build/23G90 (6; dt:320)"

static id
rw_dd_resolve_live_bag(id cachedBag, const char **bagSrcOut)
{
	if (bagSrcOut != NULL) {
		*bagSrcOut = "none";
	}
	if (cachedBag != nil) {
		if (bagSrcOut != NULL) *bagSrcOut = "cached";
		return cachedBag;
	}
	/* 23G90 appstored 0x10039c940: [[BagService appstoredService] lastBagNoAsyncBlocking].amsBag */
	Class bsCls = objc_getClass("BagService");
	SEL svcSel = sel_registerName("appstoredService");
	SEL lastSel = sel_registerName("lastBagNoAsyncBlocking");
	SEL amsBagSel = sel_registerName("amsBag");
	if (bsCls != Nil && [(id)bsCls respondsToSelector:svcSel]) {
		id svc = ((id (*)(id, SEL))objc_msgSend)((id)bsCls, svcSel);
		if (svc != nil && [svc respondsToSelector:lastSel]) {
			id recent = ((id (*)(id, SEL))objc_msgSend)(svc, lastSel);
			if (recent != nil && [recent respondsToSelector:amsBagSel]) {
				id bag = ((id (*)(id, SEL))objc_msgSend)(recent, amsBagSel);
				if (bag != nil) {
					if (bagSrcOut != NULL) *bagSrcOut = "bag_svc";
					return bag;
				}
			}
		}
	}
	Class amsBagCls = objc_getClass("AMSBag");
	SEL profSel = sel_registerName("bagForProfile:profileVersion:");
	if (amsBagCls != Nil && [(id)amsBagCls respondsToSelector:profSel]) {
		id bag = ((id (*)(id, SEL, id, id))objc_msgSend)(
		    (id)amsBagCls, profSel, @"AppStore", @"1");
		if (bag != nil) {
			if (bagSrcOut != NULL) *bagSrcOut = "ams_bag";
			return bag;
		}
	}
	return nil;
}

static NSString *
rw_dd_resolve_live_ios_ua(NSString *cachedUA, const char **uaSrcOut)
{
	if (uaSrcOut != NULL) {
		*uaSrcOut = "none";
	}
	if (cachedUA.length > 0 && rw_dd_header_value_safe(cachedUA.UTF8String, 512u)) {
		if (uaSrcOut != NULL) *uaSrcOut = "cached";
		return cachedUA;
	}
	Class procCls = objc_getClass("AMSProcessInfo");
	Class uaCls = objc_getClass("AMSUserAgent");
	SEL curSel = sel_registerName("currentProcess");
	SEL uaSel = sel_registerName("userAgentForProcessInfo:");
	if (procCls != Nil && uaCls != Nil &&
	    [(id)procCls respondsToSelector:curSel] && [(id)uaCls respondsToSelector:uaSel]) {
		id pi = ((id (*)(id, SEL))objc_msgSend)((id)procCls, curSel);
		if (pi != nil) {
			id uaObj = ((id (*)(id, SEL, id))objc_msgSend)((id)uaCls, uaSel, pi);
			if ([uaObj isKindOfClass:[NSString class]] &&
			    rw_dd_header_value_safe([(NSString *)uaObj UTF8String], 512u)) {
				if (uaSrcOut != NULL) *uaSrcOut = "ams_ua";
				return (NSString *)uaObj;
			}
		}
	}
	if (uaSrcOut != NULL) *uaSrcOut = "fallback_ua";
	return @RW_DD_FALLBACK_IOS_UA;
}

static NSString *
rw_dd_resolve_live_device_guid(NSString *cachedGuidRaw)
{
	if (cachedGuidRaw.length > 0 && rw_dd_header_value_safe(cachedGuidRaw.UTF8String, 64u)) {
		return cachedGuidRaw;
	}
	Class devCls = objc_getClass("AMSDevice");
	SEL guidSel = sel_registerName("deviceGUID");
	if (devCls != Nil && [(id)devCls respondsToSelector:guidSel]) {
		id g = ((id (*)(id, SEL))objc_msgSend)((id)devCls, guidSel);
		if ([g isKindOfClass:[NSString class]] &&
		    rw_dd_header_value_safe([(NSString *)g UTF8String], 64u)) {
			return (NSString *)g;
		}
	}
	return nil;
}

/*
 * Encode a genuine iOS MZBuy.woa/wa/buyProduct POST via AppleMediaServices' own
 * AMSURLRequestEncoder (attaches AMSCookieDatabase cookies, Keychain X-Token,
 * AMSUserAgent, Store Anisette AMD/MD, Client-Versions & AMSMescal even on a
 * cold-restarted appstored or after /contentRestore), strips any X-Apple-TA-*
 * thinning headers, ensures X-Apple-ActionSignature, and POSTs cleanly.
 */
static NSData *
rw_dd_post_plist_via_ams_encoder(NSString *urlStr, id acct, id bag,
    NSDictionary<NSString *, NSString *> *fallbackHdrs, NSDictionary *bodyDict,
    const char **sigUsedOut, long *httpStatusOut, int *encOkOut)
{
	if (httpStatusOut != NULL) *httpStatusOut = 0;
	if (sigUsedOut != NULL) *sigUsedOut = "none";
	if (encOkOut != NULL) *encOkOut = 0;
	if (urlStr.length == 0 || bodyDict == nil || bag == nil) {
		return nil;
	}
	Class encCls = objc_getClass("AMSURLRequestEncoder");
	SEL initBagSel = sel_registerName("initWithBag:");
	SEL encodeSel = sel_registerName("requestByEncodingRequest:parameters:");
	if (encCls == Nil || ![encCls instancesRespondToSelector:initBagSel] ||
	    ![encCls instancesRespondToSelector:encodeSel]) {
		return nil;
	}
	NSURL *u = [NSURL URLWithString:urlStr];
	if (u == nil) {
		return nil;
	}
	NSData *xmlBody = [NSPropertyListSerialization dataWithPropertyList:bodyDict
	                                                             format:NSPropertyListXMLFormat_v1_0
	                                                            options:0
	                                                              error:nil];
	if (xmlBody.length == 0) {
		return nil;
	}
	id encAlloc = ((rw_objc_alloc_fn_t)objc_msgSend)((id)encCls, sel_registerName("alloc"));
	id enc = (encAlloc != nil)
	    ? ((rw_objc_init1_fn_t)objc_msgSend)(encAlloc, initBagSel, bag) : nil;
	if (enc == nil) {
		return nil;
	}
	if (acct != nil && [enc respondsToSelector:sel_registerName("setAccount:")]) {
		((void (*)(id, SEL, id))objc_msgSend)(enc, sel_registerName("setAccount:"), acct);
	}
	Class procCls = objc_getClass("AMSProcessInfo");
	if (procCls != Nil && [(id)procCls respondsToSelector:sel_registerName("currentProcess")] &&
	    [enc respondsToSelector:sel_registerName("setClientInfo:")]) {
		id pi = ((id (*)(id, SEL))objc_msgSend)((id)procCls, sel_registerName("currentProcess"));
		if (pi != nil) {
			((void (*)(id, SEL, id))objc_msgSend)(enc, sel_registerName("setClientInfo:"), pi);
		}
	}
	if ([enc respondsToSelector:sel_registerName("setUrlKnownToBeTrusted:")]) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(enc, sel_registerName("setUrlKnownToBeTrusted:"), YES);
	}
	if ([enc respondsToSelector:sel_registerName("setIncludeClientVersions:")]) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(enc, sel_registerName("setIncludeClientVersions:"), YES);
	}
	if ([enc respondsToSelector:sel_registerName("setMescalType:")]) {
		((void (*)(id, SEL, NSInteger))objc_msgSend)(enc, sel_registerName("setMescalType:"), (NSInteger)1);
	}

	NSMutableURLRequest *baseReq = [NSMutableURLRequest requestWithURL:u];
	baseReq.HTTPMethod = @"POST";
	baseReq.HTTPBody = xmlBody;
	[baseReq setValue:@"application/x-apple-plist" forHTTPHeaderField:@"Content-Type"];

	t_in_dd_fetch++;
	id prom = ((id (*)(id, SEL, id, id))objc_msgSend)(enc, encodeSel, baseReq, nil);
	t_in_dd_fetch--;
	if (prom == nil || ![prom respondsToSelector:sel_registerName("addFinishBlock:")]) {
		return nil;
	}

	__block NSURLRequest *encReq = nil;
	__block bool timedOut = false;
	dispatch_semaphore_t sem = dispatch_semaphore_create(0);
	void (^fin)(id, id) = ^(id res, id err) {
		(void)err;
		NSURLRequest *cand = [res isKindOfClass:[NSURLRequest class]] ? [(NSURLRequest *)res copy] : nil;
		pthread_mutex_lock(&g_sync_http_mu);
		if (!timedOut) {
			encReq = cand;
		}
		pthread_mutex_unlock(&g_sync_http_mu);
		dispatch_semaphore_signal(sem);
	};
	((void (*)(id, SEL, id))objc_msgSend)(prom, sel_registerName("addFinishBlock:"), fin);
	long waited = dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 4LL * NSEC_PER_SEC));
	NSURLRequest *resolved = nil;
	pthread_mutex_lock(&g_sync_http_mu);
	if (waited != 0) {
		timedOut = true;
	} else {
		resolved = encReq;
	}
	pthread_mutex_unlock(&g_sync_http_mu);
	if (resolved == nil) {
		return nil;
	}
	if (encOkOut != NULL) *encOkOut = 1;

	NSMutableURLRequest *finalReq = [resolved mutableCopy];
	finalReq.HTTPMethod = @"POST";
	if (finalReq.HTTPBody.length == 0) {
		finalReq.HTTPBody = xmlBody;
	}
	NSDictionary<NSString *, NSString *> *encHdrs = finalReq.allHTTPHeaderFields;
	for (NSString *k in [encHdrs allKeys]) {
		if (rw_dd_is_thinning_header(k.UTF8String)) {
			[finalReq setValue:nil forHTTPHeaderField:k];
		}
	}
	[finalReq setValue:@"application/x-apple-plist" forHTTPHeaderField:@"Content-Type"];
	/* Backfill only headers absent from AMSURLRequestEncoder output (never clobber fresh Cookie/X-Token/UA) */
	if (fallbackHdrs != nil) {
		NSDictionary<NSString *, NSString *> *curHdrs = finalReq.allHTTPHeaderFields;
		for (NSString *fk in fallbackHdrs) {
			NSString *fv = fallbackHdrs[fk];
			if (![fv isKindOfClass:[NSString class]] || fv.length == 0) {
				continue;
			}
			if (rw_dd_is_thinning_header(fk.UTF8String) ||
			    [fk caseInsensitiveCompare:@"X-Apple-ActionSignature"] == NSOrderedSame ||
			    [fk caseInsensitiveCompare:@"Content-Type"] == NSOrderedSame) {
				continue;
			}
			BOOL present = NO;
			for (NSString *ck in curHdrs) {
				if ([ck caseInsensitiveCompare:fk] == NSOrderedSame && curHdrs[ck].length > 0) {
					present = YES;
					break;
				}
			}
			if (!present) {
				[finalReq setValue:fv forHTTPHeaderField:fk];
			}
		}
	}
	NSString *existingSig = nil;
	for (NSString *ck in finalReq.allHTTPHeaderFields) {
		if ([ck caseInsensitiveCompare:@"X-Apple-ActionSignature"] == NSOrderedSame) {
			existingSig = finalReq.allHTTPHeaderFields[ck];
			break;
		}
	}
	if (existingSig.length > 0) {
		if (sigUsedOut != NULL) *sigUsedOut = "ams_enc";
	} else {
		NSData *bodyToSign = (finalReq.HTTPBody.length > 0) ? finalReq.HTTPBody : xmlBody;
		const char *fbSigTag = "none";
		NSString *sigHdr = rw_dd_sign_request(finalReq, bodyToSign, nil, RW_DD_SIGN_SHA1_20, &fbSigTag);
		if (sigHdr.length > 0) {
			[finalReq setValue:sigHdr forHTTPHeaderField:@"X-Apple-ActionSignature"];
			if (sigUsedOut != NULL) *sigUsedOut = "enc+sha1_20";
		}
	}

	t_in_dd_fetch++;
	long status = 0;
	NSData *respData = rw_sync_http_request(rw_dd_session(), finalReq, 12, 2u * 1024u * 1024u, &status, NULL);
	t_in_dd_fetch--;
	if (httpStatusOut != NULL) *httpStatusOut = status;
	return respData;
}

static NSMutableDictionary *
rw_dd_build_cloned_body(NSDictionary *winBuyBody, NSString *itemStr, NSString *evidStr,
    NSString *effGuid, NSData *kbsyncData, NSString *kbsyncB64, NSString *serialB64,
    bool kbsyncAsData, bool includeMacSerial, bool includeEvid,
    NSString *pricingParamOverride, NSString *corrSuffix)
{
	NSMutableDictionary *b = nil;
	id kbVal = (kbsyncAsData && kbsyncData.length > 0) ? (id)kbsyncData : (id)(kbsyncB64 ?: @"");
	if (winBuyBody.count > 0) {
		b = [winBuyBody mutableCopy];
		if (b[@"salableAdamId"] == nil && itemStr.length > 0) {
			b[@"salableAdamId"] = itemStr;
		}
		if (b[@"guid"] == nil && effGuid.length > 0) {
			b[@"guid"] = effGuid;
		}
		if (b[@"kbsync"] == nil && (kbsyncData.length > 0 || kbsyncB64.length > 0)) {
			b[@"kbsync"] = kbVal;
		}
		if (pricingParamOverride.length > 0) {
			b[@"pricingParameters"] = pricingParamOverride;
		}
		b[@"needDiv"] = @"0";
		if (includeEvid && evidStr.length > 0 && b[@"appExtVrsId"] == nil && b[@"externalVersionId"] == nil) {
			b[@"appExtVrsId"] = evidStr;
		}
		/* Refresh mtEventTime & clientCorrelationKey to avoid duplicate-tx Error 1004 replay */
		if (b[@"mtEventTime"] != nil) {
			struct timeval tv;
			gettimeofday(&tv, NULL);
			unsigned long long nowMs = (unsigned long long)tv.tv_sec * 1000ULL +
			    (unsigned long long)(tv.tv_usec / 1000);
			if ([b[@"mtEventTime"] isKindOfClass:[NSNumber class]]) {
				b[@"mtEventTime"] = @(nowMs);
			} else {
				b[@"mtEventTime"] = [NSString stringWithFormat:@"%llu", nowMs];
			}
		}
		if (corrSuffix.length > 0 && [b[@"clientCorrelationKey"] isKindOfClass:[NSString class]]) {
			NSString *origCk = (NSString *)b[@"clientCorrelationKey"];
			if (origCk.length > 0 && origCk.length + corrSuffix.length <= 128) {
				b[@"clientCorrelationKey"] = [origCk stringByAppendingString:corrSuffix];
			}
		}
	} else {
		b = [NSMutableDictionary dictionaryWithDictionary:@{
			@"appAdamId": itemStr ?: @"",
			@"buyWithoutAuthorization": @"true",
			@"creditDisplay": @"",
			@"guid": effGuid ?: @"",
			@"hasAskedToFulfillPreorder": @"true",
			@"hasDoneAgeCheck": @"true",
			@"kbsync": kbVal,
			@"needDiv": @"0",
			@"pg": @"default",
			@"price": @"0",
			@"pricingParameters": pricingParamOverride.length > 0 ? pricingParamOverride : @"STDRDL",
			@"productType": @"C",
			@"salableAdamId": itemStr ?: @"",
		}];
		if (includeMacSerial && serialB64.length > 0) {
			b[@"serialNumber"] = serialB64;
		}
		if (includeEvid && evidStr.length > 0) {
			b[@"appExtVrsId"] = evidStr;
		}
	}
	return b;
}

static bool
rw_dd_fetch_plaintext_asset(uint64_t itemId, uint64_t evid, uint64_t dsidHint,
    NSString *storefrontHint,
    NSString *__autoreleasing *outURL, uint64_t *outFileSize, uint64_t *outUncompressedSize,
    NSArray<NSString *> *__autoreleasing *outChunkHashes, uint32_t *outChunkSize,
    NSData *__autoreleasing *outSinf, const char **outSourceTag)
{
	if (outUncompressedSize != NULL) {
		*outUncompressedSize = 0ULL;
	}
	if (itemId == 0ULL || outURL == NULL) {
		return false;
	}
	int64_t t0_ms = rw_monotonic_ms();

	id acct = rw_dd_find_itunes_account(dsidHint);
	uint64_t dsid = dsidHint;
	if (dsid == 0ULL && acct != nil) {
		dsid = rw_account_extract_dsid(acct);
	}

	NSString *cachedSf = nil;
	NSString *cachedAnyXtok = nil;
	NSString *cachedBuyXtok = nil;
	NSString *cachedAdsid = nil;
	NSString *cachedBuyHost = nil;
	NSDictionary<NSString *, NSString *> *snapGenCookies = nil;
	NSDictionary<NSString *, NSString *> *snapBuyCookies = nil;
	NSDictionary<NSString *, NSString *> *winBuyHdrs = nil;
	NSDictionary<NSString *, NSString *> *winBuyAllHdrs = nil;
	NSDictionary *winBuyBody = nil;
	id winBuyBag = nil;
	NSString *winBuyCookieRaw = nil;
	NSString *winBuyUA = nil;
	NSString *winBuyURL = nil;
	NSString *winBuyGuid = nil;
	NSString *winBuyGuidRaw = nil;
	NSString *winHdrNames = nil;
	NSString *winBodyKeys = nil;
	NSString *winThinHdrs = nil;
	NSString *winRespSummary = nil;

	pthread_mutex_lock(&g_dd_cache_mu);
	if (dsid == 0ULL) {
		dsid = g_dd_dsid;
	}
	cachedSf = g_dd_storefront;
	cachedAnyXtok = g_dd_xtoken;
	cachedBuyXtok = g_dd_buy_xtoken;
	cachedAdsid = g_dd_adsid;
	cachedBuyHost = g_dd_buy_host;
	snapGenCookies = (g_dd_cookies != nil) ? [g_dd_cookies copy] : nil;
	snapBuyCookies = (g_dd_buy_cookies != nil) ? [g_dd_buy_cookies copy] : nil;
	winBuyHdrs = (g_dd_win_buy_hdrs != nil) ? [g_dd_win_buy_hdrs copy] : nil;
	winBuyAllHdrs = (g_dd_win_buy_all_hdrs != nil) ? [g_dd_win_buy_all_hdrs copy] : nil;
	winBuyBody = g_dd_win_buy_body;
	winBuyBag = g_dd_win_buy_bag;
	winBuyCookieRaw = g_dd_win_buy_cookie_raw;
	winBuyUA = g_dd_win_buy_ua;
	winBuyURL = g_dd_win_buy_url;
	winBuyGuid = g_dd_win_buy_guid;
	winBuyGuidRaw = g_dd_win_buy_guid_raw;
	winHdrNames = g_dd_win_buy_hdr_names;
	winBodyKeys = g_dd_win_buy_body_keys;
	winThinHdrs = g_dd_win_buy_thin_hdrs;
	winRespSummary = g_dd_win_buy_resp_summary;
	pthread_mutex_unlock(&g_dd_cache_mu);

	if (dsid == 0ULL) {
		rw_log("redwood_store[appstored]: DownloadDispatch skip item=%llu (no dsid)\n",
		    (unsigned long long)itemId);
		return false;
	}

	/* Obtain session-bound GUID & paired kbsync:
	 *   1. Exact winning buyProduct GUID (12/24/32/40-hex, matches X-Token & mz_at0 session binding!)
	 *   2. AMSDevice.deviceGUID
	 *   3. Fallback store_guid (12-hex) only if device GUID unavailable
	 */
	char rawGuid[48] = "";
	const char *guidSrc = "none";
	NSData *kbsyncData = nil;
	if (winBuyGuid.length > 0) {
		kbsyncData = rw_fetch_local_kbsync_for_hw(dsid, winBuyGuid, false, rawGuid, sizeof(rawGuid));
		if (kbsyncData.length >= 64) {
			guidSrc = "win_buy";
		}
	}
	if (kbsyncData.length < 64) {
		kbsyncData = rw_fetch_local_kbsync_for_hw(dsid, nil, false, rawGuid, sizeof(rawGuid));
		if (kbsyncData.length >= 64) {
			guidSrc = "dev_guid";
		}
	}
	if (kbsyncData.length < 64) {
		kbsyncData = rw_fetch_local_kbsync_ex(dsid, true, rawGuid, sizeof(rawGuid));
		if (kbsyncData.length >= 64) {
			guidSrc = "store_guid";
		}
	}
	uint8_t tail4[4] = { 0u, 0u, 0u, 0u };
	char cleanGuid[41] = "";
	size_t guidHexLen = 0u;
	if (kbsyncData.length < 64 || !rw_dd_parse_hw_tail4_hex(rawGuid, tail4, cleanGuid, &guidHexLen)) {
		rw_log("redwood_store[appstored]: DownloadDispatch skip item=%llu (kbsync/guid unavailable)\n",
		    (unsigned long long)itemId);
		return false;
	}
	uint8_t serial9[9];
	rw_dd_build_serial_bytes_tail4(tail4, serial9);
	NSString *serialB64 = [[NSData dataWithBytes:serial9 length:sizeof(serial9)] base64EncodedStringWithOptions:0];
	NSString *kbsyncB64 = [kbsyncData base64EncodedStringWithOptions:0];
	NSString *guidStr = [NSString stringWithUTF8String:cleanGuid];
	NSString *liveGuidRaw = rw_dd_resolve_live_device_guid(winBuyGuidRaw);
	const char *matchedGuidC = rw_dd_choose_effective_guid(
	    guidStr.UTF8String, liveGuidRaw.UTF8String, true);
	const char *winGuidC = rw_dd_choose_effective_guid(
	    guidStr.UTF8String, liveGuidRaw.UTF8String, false);
	NSString *matchedGuid = [NSString stringWithUTF8String:matchedGuidC];
	NSString *effGuid = [NSString stringWithUTF8String:winGuidC];
	NSString *dsidStr = [NSString stringWithFormat:@"%llu", (unsigned long long)dsid];
	NSString *itemStr = [NSString stringWithFormat:@"%llu", (unsigned long long)itemId];
	NSString *evidStr = (evid > 0ULL) ? [NSString stringWithFormat:@"%llu", (unsigned long long)evid] : nil;

	NSString *storefront = nil;
	if ([storefrontHint isKindOfClass:[NSString class]] && rw_dd_header_value_safe(storefrontHint.UTF8String, 64u)) {
		storefront = storefrontHint;
	} else if (acct != nil && [acct respondsToSelector:sel_registerName("ams_storefront")]) {
		id asf = ((id (*)(id, SEL))objc_msgSend)(acct, sel_registerName("ams_storefront"));
		if ([asf isKindOfClass:[NSString class]] && rw_dd_header_value_safe([(NSString *)asf UTF8String], 64u)) {
			storefront = (NSString *)asf;
		}
	}
	if (storefront == nil) {
		storefront = (cachedSf.length > 0) ? cachedSf : (g_storefront != nil ? g_storefront : @DEFAULT_STOREFRONT);
	}

	const char *xtokSrc = "none";
	NSString *secToken = rw_dd_resolve_secure_token(acct, cachedBuyXtok, cachedAnyXtok, &xtokSrc);
	if (secToken.length > 0 && dsid > 0ULL) {
		rw_fp_maybe_trigger_auto_enroll(dsid, secToken, cachedBuyHost, storefront);
	}

	NSString *adsid = cachedAdsid;
	if (adsid.length == 0 && acct != nil && [acct respondsToSelector:sel_registerName("ams_altDSID")]) {
		id ad = ((id (*)(id, SEL))objc_msgSend)(acct, sel_registerName("ams_altDSID"));
		if ([ad isKindOfClass:[NSString class]] && rw_dd_header_value_safe([(NSString *)ad UTF8String], 128u)) {
			adsid = (NSString *)ad;
		}
	}

	NSMutableDictionary<NSString *, NSString *> *ddCookieMap = [NSMutableDictionary dictionaryWithCapacity:24];
	size_t ddCkCount = 0u;
	bool ddHasMzAt = false;
	NSString *ddCookieHdr = rw_dd_build_cookie_header_for_host(
	    acct, @"downloaddispatch.itunes.apple.com", snapGenCookies, snapBuyCookies,
	    ddCookieMap, &ddCkCount, &ddHasMzAt);

	NSString *buyHost = nil;
	if (cachedBuyHost.length > 0 && rw_dd_is_buy_host(cachedBuyHost.UTF8String)) {
		buyHost = cachedBuyHost;
	} else {
		NSString *itspodVal = ddCookieMap[@"itspod"];
		if (itspodVal.length > 0) {
			char pbuf[64] = "";
			if (rw_dd_build_pod_buy_host(itspodVal.UTF8String, pbuf, sizeof(pbuf))) {
				buyHost = [NSString stringWithUTF8String:pbuf];
			}
		}
	}
	if (buyHost == nil) {
		buyHost = @RW_DD_DEFAULT_BUY_HOST;
	}
	char podTag[16] = "none";
	rw_dd_extract_pod_tag(buyHost.UTF8String, podTag, sizeof(podTag));

	NSMutableDictionary<NSString *, NSString *> *buyCookieMap = [NSMutableDictionary dictionaryWithCapacity:24];
	size_t buyCkCount = 0u;
	bool buyHasMzAt = false;
	NSDictionary<NSString *, NSString *> *buyGenFallback =
	    (snapBuyCookies.count > 0) ? nil : snapGenCookies;
	NSString *buyCookieHdr = rw_dd_build_cookie_header_for_host(
	    acct, buyHost, buyGenFallback, snapBuyCookies,
	    buyCookieMap, &buyCkCount, &buyHasMzAt);

	int hasRawCk = (winBuyCookieRaw.length > 0 &&
	    rw_dd_header_value_safe(winBuyCookieRaw.UTF8String, 65536u)) ? 1 : 0;
	NSString *effBuyCookie = (hasRawCk != 0) ? winBuyCookieRaw : buyCookieHdr;
	NSString *effDdCookie = (hasRawCk != 0) ? winBuyCookieRaw : ddCookieHdr;

	/* Attach all 3 Anisette channels: Store AMD (type=2), Store V1 MD (type=1),
	 * and persistent general GSA ADI (X-Apple-I-MD* via GET /) so md=0 never starves. */
	NSDictionary *amdHdrs = rw_fetch_store_amd_headers();
	NSDictionary *mdHdrs = (acct != nil) ? rw_ams_anisette_headers_for_type(1L, acct) : nil;
	NSDictionary *imdHdrs = rw_fetch_anisette_headers();
	int hasAmd = (amdHdrs != nil && amdHdrs[@"X-Apple-AMD"] != nil && amdHdrs[@"X-Apple-AMD-M"] != nil) ? 1 : 0;
	int hasMd = (mdHdrs != nil && mdHdrs[@"X-Apple-MD"] != nil && mdHdrs[@"X-Apple-MD-M"] != nil) ? 1 : 0;
	int hasImd = (imdHdrs != nil && imdHdrs[@"X-Apple-I-MD"] != nil && imdHdrs[@"X-Apple-I-MD-M"] != nil) ? 1 : 0;
	const char *bagSrc = "none";
	id effBag = rw_dd_resolve_live_bag(winBuyBag, &bagSrc);
	int hasBag = (effBag != nil) ? 1 : 0;
	const char *uaSrc = "none";
	NSString *effIosUA = rw_dd_resolve_live_ios_ua(winBuyUA, &uaSrc);

	/* Configurator base headers for Stages 1..5 */
	NSMutableDictionary<NSString *, NSString *> *baseHdrs = [NSMutableDictionary dictionaryWithCapacity:24];
	if (winBuyHdrs != nil) {
		for (NSString *k in winBuyHdrs) {
			if (!rw_dd_is_cloneable_auth_header(k.UTF8String)) {
				continue;
			}
			NSString *v = winBuyHdrs[k];
			if ([v isKindOfClass:[NSString class]] && rw_dd_header_value_safe(v.UTF8String, 4096u)) {
				rw_dd_set_header_ci(baseHdrs, k, v);
			}
		}
	}
	rw_dd_set_header_ci(baseHdrs, @"User-Agent", @RW_DD_CONFIGURATOR_UA);
	rw_dd_set_header_ci_if_missing(baseHdrs, @"X-Apple-Client-Application", @RW_DD_CONFIGURATOR_CLIENT_APP);
	rw_dd_set_header_ci(baseHdrs, @"Accept", @"*/*");
	rw_dd_set_header_ci_if_missing(baseHdrs, @"Accept-Language", @"en-US");
	rw_dd_set_header_ci(baseHdrs, @"X-Dsid", dsidStr);
	rw_dd_set_header_ci(baseHdrs, @"iCloud-DSID", dsidStr);
	rw_dd_set_header_ci_if_missing(baseHdrs, @"X-Apple-Store-Front", storefront);
	rw_dd_set_header_ci_if_missing(baseHdrs, @"X-Apple-Tz", @"0");
	rw_dd_set_header_ci(baseHdrs, @"X-Guid", matchedGuid);
	if (secToken.length > 0) {
		rw_dd_set_header_ci(baseHdrs, @"X-Token", secToken);
	}
	if (adsid.length > 0) {
		rw_dd_set_header_ci(baseHdrs, @"X-Apple-ADSID", adsid);
	}
	if (imdHdrs != nil) {
		for (NSString *k in imdHdrs) {
			id v = imdHdrs[k];
			if ([v isKindOfClass:[NSString class]] && [(NSString *)v length] > 0) {
				rw_dd_set_header_ci(baseHdrs, k, (NSString *)v);
			}
		}
	}
	if (amdHdrs != nil) {
		for (NSString *k in amdHdrs) {
			id v = amdHdrs[k];
			if ([v isKindOfClass:[NSString class]] && [(NSString *)v length] > 0) {
				rw_dd_set_header_ci(baseHdrs, k, (NSString *)v);
			}
		}
	}
	if (mdHdrs != nil) {
		for (NSString *k in mdHdrs) {
			id v = mdHdrs[k];
			if ([v isKindOfClass:[NSString class]] && [(NSString *)v length] > 0) {
				rw_dd_set_header_ci(baseHdrs, k, (NSString *)v);
			}
		}
	}

	/* Full cloned headers for Stage 6 (preserves exact winning buyProduct headers minus thinning/hop-by-hop) */
	NSMutableDictionary<NSString *, NSString *> *cloneHdrs = [NSMutableDictionary dictionaryWithCapacity:28];
	if (winBuyAllHdrs != nil) {
		for (NSString *k in winBuyAllHdrs) {
			if (!rw_dd_is_cloneable_buy_header(k.UTF8String)) {
				continue;
			}
			NSString *v = winBuyAllHdrs[k];
			if ([v isKindOfClass:[NSString class]] && rw_dd_header_value_safe(v.UTF8String, 4096u)) {
				rw_dd_set_header_ci(cloneHdrs, k, v);
			}
		}
	}
	rw_dd_set_header_ci_if_missing(cloneHdrs, @"Accept", @"*/*");
	rw_dd_set_header_ci_if_missing(cloneHdrs, @"Accept-Language", @"en-US");
	rw_dd_set_header_ci_if_missing(cloneHdrs, @"X-Dsid", dsidStr);
	rw_dd_set_header_ci_if_missing(cloneHdrs, @"iCloud-DSID", dsidStr);
	rw_dd_set_header_ci_if_missing(cloneHdrs, @"X-Apple-Store-Front", storefront);
	rw_dd_set_header_ci_if_missing(cloneHdrs, @"X-Apple-Tz", @"0");
	if (secToken.length > 0) {
		rw_dd_set_header_ci_if_missing(cloneHdrs, @"X-Token", secToken);
	}
	if (adsid.length > 0) {
		rw_dd_set_header_ci_if_missing(cloneHdrs, @"X-Apple-ADSID", adsid);
	}
	if (effIosUA.length > 0) {
		rw_dd_set_header_ci(cloneHdrs, @"User-Agent", effIosUA);
	}
	rw_dd_set_header_ci_if_missing(cloneHdrs, @"X-Apple-Client-Application", @"Software");
	rw_dd_set_header_ci(cloneHdrs, @"Content-Type", @"application/x-apple-plist");
	if (effBuyCookie.length > 0) {
		rw_dd_set_header_ci(cloneHdrs, @"Cookie", effBuyCookie);
	}
	if (imdHdrs != nil) {
		for (NSString *k in imdHdrs) {
			id v = imdHdrs[k];
			if ([v isKindOfClass:[NSString class]] && [(NSString *)v length] > 0) {
				rw_dd_set_header_ci(cloneHdrs, k, (NSString *)v);
			}
		}
	}
	if (amdHdrs != nil) {
		for (NSString *k in amdHdrs) {
			id v = amdHdrs[k];
			if ([v isKindOfClass:[NSString class]] && [(NSString *)v length] > 0) {
				rw_dd_set_header_ci(cloneHdrs, k, (NSString *)v);
			}
		}
	}
	if (mdHdrs != nil) {
		for (NSString *k in mdHdrs) {
			id v = mdHdrs[k];
			if ([v isKindOfClass:[NSString class]] && [(NSString *)v length] > 0) {
				rw_dd_set_header_ci(cloneHdrs, k, (NSString *)v);
			}
		}
	}

	int hasGs = 0;
	for (NSString *k in cloneHdrs) {
		if ([k caseInsensitiveCompare:@"X-Apple-GS-Token"] == NSOrderedSame && cloneHdrs[k].length > 0) {
			hasGs = 1;
			break;
		}
	}

	const char *kbType = "none";
	if (winBuyBody[@"kbsync"] != nil) {
		kbType = [winBuyBody[@"kbsync"] isKindOfClass:[NSData class]] ? "data"
		    : ([winBuyBody[@"kbsync"] isKindOfClass:[NSString class]] ? "str" : "other");
	}
	const char *hdrNamesC = (winHdrNames.length > 0) ? winHdrNames.UTF8String : "none";
	const char *bodyKeysC = (winBodyKeys.length > 0) ? winBodyKeys.UTF8String : "none";
	const char *thinHdrsC = (winThinHdrs.length > 0) ? winThinHdrs.UTF8String : "none";
	const char *respSumC = (winRespSummary.length > 0) ? winRespSummary.UTF8String : "none";
	rw_log("redwood_store[appstored]: DownloadDispatch ctx item=%llu pod=%s guid_len=%zu guid_src=%s xtok=%s gs=%d amd=%d md=%d imd=%d raw_ck=%d win_hdrs=%.240s win_body=%.240s bag=%d(%s) ua=%s guid_raw=%zu kb_t=%s win_thin=%.80s win_resp=%.120s\n",
	    (unsigned long long)itemId, podTag, guidHexLen, guidSrc, xtokSrc,
	    hasGs, hasAmd, hasMd, hasImd, hasRawCk, hdrNamesC, bodyKeysC,
	    hasBag, bagSrc, uaSrc, (size_t)liveGuidRaw.length, kbType, thinHdrsC, respSumC);

	rw_dd_diag_t diag;

	/* Stage 0: Loopback Configurator acquire (auto_purchase=false; already-licensed installs only). */
	NSString *aniBaseStage0 = rw_anisette_configured_url();
	if (aniBaseStage0 != nil && rw_anisette_is_loopback_url(aniBaseStage0.UTF8String)) {
		long s0St = 0L;
		char s0Err[64] = "";
		NSData *s0Data = nil;
		NSDictionary *s0Dict = rw_pp_call_cfg_acquire(aniBaseStage0, itemStr, evidStr, dsid,
		    buyHost, false, false, 20, &s0Data, &s0St, s0Err, sizeof(s0Err));
		if (s0Dict != nil) {
			if (s0Data.length == 0u) {
				s0Data = [NSPropertyListSerialization dataWithPropertyList:s0Dict
				                                                    format:NSPropertyListXMLFormat_v1_0
				                                                   options:0
				                                                     error:nil];
			}
			if (s0Data.length > 0 && rw_dd_parse_asset_plist(s0Data, "ConfiguratorAcquire",
			        outURL, outFileSize, outChunkHashes, outChunkSize, outSinf, outSourceTag, &diag)) {
				if (outUncompressedSize != NULL) *outUncompressedSize = diag.uncompressed_size;
				return true;
			}
		}
		rw_log("redwood_store[appstored]: DownloadDispatch stage0(cfg) miss item=%llu http=%ld err=%.64s\n",
		    (unsigned long long)itemId, s0St, s0Err[0] ? s0Err : "none");
	}

	/* Stage 6 FIRST (v58-wave12 + w58l):
	 * - Warm buyProduct (winBuyBody != nil): Deep-cloned winning buyProduct with exact plist
	 *   types, preserved headers (zero thinning), refreshed correlation/timestamp & Mescal sign.
	 * - Cold restart (Path A) / desktop /contentRestore (Path B) (winBuyBody == nil): Genuine
	 *   iOS MZBuy.woa/wa/buyProduct via AMSURLRequestEncoder (with live BagService/AMSUserAgent/
	 *   AMSDevice bootstrap, Base64 <string> kbsync, 25-char iOS UDID, no Mac 9B serialNumber). */
	if (rw_dd_should_run_stage6(winBuyBody.count > 0, effIosUA.length > 0, effBuyCookie.length > 0, effBag != nil)) {
		NSString *baseBuyURL = (winBuyURL.length > 0)
		    ? winBuyURL
		    : [NSString stringWithFormat:@"https://%@%s", buyHost, RW_DD_BUY_PRODUCT_PATH];
		bool sawDpOnClone = false;
		bool warmBody = (winBuyBody.count > 0);

		/* Stage 6a: Warm deep-clone OR cold/contentRestore AMSURLRequestEncoder iOS MZBuy (STDRDL + needDiv=0) */
		if ((rw_monotonic_ms() - t0_ms) < 24000LL) {
			NSMutableDictionary *b6a = rw_dd_build_cloned_body(
			    winBuyBody, itemStr, evidStr, effGuid, kbsyncData, kbsyncB64, serialB64,
			    rw_dd_ios_buy_kbsync_as_data(true), rw_dd_ios_buy_include_mac_serial(true),
			    warmBody, @"STDRDL", @".r1");
			const char *sigUsed = "none";
			long st6a = 0;
			int encOk = 0;
			NSData *r6a = nil;
			if (!warmBody && effBag != nil) {
				r6a = rw_dd_post_plist_via_ams_encoder(
				    baseBuyURL, acct, effBag, cloneHdrs, b6a, &sigUsed, &st6a, &encOk);
			}
			if (r6a == nil && st6a == 0) {
				r6a = rw_dd_post_plist_signed(baseBuyURL, cloneHdrs, b6a, false,
				    rw_dd_select_sign_mode(hasBag != 0, 0), effBag, &sigUsed, &st6a);
			}
			if (st6a == 200 && rw_dd_parse_asset_plist(r6a, warmBody ? "ClonedAppStoreBuy" : "AMSEncodedBuy",
			        outURL, outFileSize, outChunkHashes, outChunkSize, outSinf, outSourceTag, &diag)) {
				if (outUncompressedSize != NULL) *outUncompressedSize = diag.uncompressed_size;
				return true;
			}
			if (st6a != 200) {
				(void)rw_dd_parse_asset_plist(r6a, warmBody ? "ClonedAppStoreBuy" : "AMSEncodedBuy",
				    NULL, NULL, NULL, NULL, NULL, NULL, &diag);
			}
			if (diag.songs_count > 0 && diag.dp_len > 0) {
				sawDpOnClone = true;
			}
			rw_log("redwood_store[appstored]: DownloadDispatch stage6a(deep) miss item=%llu pod=%s http=%ld fail=%.24s st=%ld songs=%zu dp=%zu sig=%s enc=%d warm=%d xtok=%s gs=%d amd=%d imd=%d raw_ck=%d keys=%.80s msg=\"%.48s\"\n",
			    (unsigned long long)itemId, podTag, st6a, diag.fail, diag.plist_status,
			    diag.songs_count, diag.dp_len, sigUsed, encOk, warmBody ? 1 : 0,
			    xtokSrc, hasGs, hasAmd, hasImd, hasRawCk, diag.keys, diag.msg);
		}

		/* Stage 6b: Warm native alt-sign OR cold/contentRestore iOS MZBuy with appExtVrsId (or STDQ if no evid) */
		if ((rw_monotonic_ms() - t0_ms) < 24000LL) {
			NSString *p6b = warmBody ? nil : (evidStr.length > 0 ? @"STDRDL" : @"STDQ");
			NSMutableDictionary *b6b = rw_dd_build_cloned_body(
			    winBuyBody, itemStr, evidStr, effGuid, kbsyncData, kbsyncB64, serialB64,
			    rw_dd_ios_buy_kbsync_as_data(true), rw_dd_ios_buy_include_mac_serial(true),
			    true, p6b, @".r2");
			const char *sigUsed = "none";
			long st6b = 0;
			int encOk = 0;
			NSData *r6b = nil;
			if (!warmBody && effBag != nil) {
				r6b = rw_dd_post_plist_via_ams_encoder(
				    baseBuyURL, acct, effBag, cloneHdrs, b6b, &sigUsed, &st6b, &encOk);
			}
			if (r6b == nil && st6b == 0) {
				r6b = rw_dd_post_plist_signed(baseBuyURL, cloneHdrs, b6b, false,
				    rw_dd_select_sign_mode(hasBag != 0, 1), effBag, &sigUsed, &st6b);
			}
			if (st6b == 200 && rw_dd_parse_asset_plist(r6b, warmBody ? "ClonedAppStoreBuy" : "AMSEncodedBuy",
			        outURL, outFileSize, outChunkHashes, outChunkSize, outSinf, outSourceTag, &diag)) {
				if (outUncompressedSize != NULL) *outUncompressedSize = diag.uncompressed_size;
				return true;
			}
			if (st6b != 200) {
				(void)rw_dd_parse_asset_plist(r6b, warmBody ? "ClonedAppStoreBuy" : "AMSEncodedBuy",
				    NULL, NULL, NULL, NULL, NULL, NULL, &diag);
			}
			if (diag.songs_count > 0 && diag.dp_len > 0) {
				sawDpOnClone = true;
			}
			rw_log("redwood_store[appstored]: DownloadDispatch stage6b(native) miss item=%llu pod=%s http=%ld fail=%.24s st=%ld songs=%zu dp=%zu sig=%s enc=%d warm=%d xtok=%s gs=%d amd=%d imd=%d raw_ck=%d keys=%.80s msg=\"%.48s\"\n",
			    (unsigned long long)itemId, podTag, st6b, diag.fail, diag.plist_status,
			    diag.songs_count, diag.dp_len, sigUsed, encOk, warmBody ? 1 : 0,
			    xtokSrc, hasGs, hasAmd, hasImd, hasRawCk, diag.keys, diag.msg);
		}

		/* Stage 6b2 (cold/contentRestore only): Direct iOS MZBuy STDQ fallback (e.g. interrupted initial free buy) */
		if (!warmBody && evidStr.length > 0 && (rw_monotonic_ms() - t0_ms) < 24000LL) {
			NSMutableDictionary *b6b2 = rw_dd_build_cloned_body(
			    nil, itemStr, evidStr, effGuid, kbsyncData, kbsyncB64, serialB64,
			    rw_dd_ios_buy_kbsync_as_data(true), rw_dd_ios_buy_include_mac_serial(true),
			    true, @"STDQ", @".r2b");
			const char *sigUsed = "none";
			long st6b2 = 0;
			int encOk = 0;
			NSData *r6b2 = nil;
			if (effBag != nil) {
				r6b2 = rw_dd_post_plist_via_ams_encoder(
				    baseBuyURL, acct, effBag, cloneHdrs, b6b2, &sigUsed, &st6b2, &encOk);
			}
			if (r6b2 == nil && st6b2 == 0) {
				r6b2 = rw_dd_post_plist_signed(baseBuyURL, cloneHdrs, b6b2, false,
				    RW_DD_SIGN_SHA1_20, effBag, &sigUsed, &st6b2);
			}
			if (st6b2 == 200 && rw_dd_parse_asset_plist(r6b2, "AMSEncodedBuySTDQ",
			        outURL, outFileSize, outChunkHashes, outChunkSize, outSinf, outSourceTag, &diag)) {
				if (outUncompressedSize != NULL) *outUncompressedSize = diag.uncompressed_size;
				return true;
			}
			if (st6b2 != 200) {
				(void)rw_dd_parse_asset_plist(r6b2, "AMSEncodedBuySTDQ",
				    NULL, NULL, NULL, NULL, NULL, NULL, &diag);
			}
			rw_log("redwood_store[appstored]: DownloadDispatch stage6b2(stdq) miss item=%llu pod=%s http=%ld fail=%.24s st=%ld songs=%zu dp=%zu sig=%s enc=%d keys=%.80s msg=\"%.48s\"\n",
			    (unsigned long long)itemId, podTag, st6b2, diag.fail, diag.plist_status,
			    diag.songs_count, diag.dp_len, sigUsed, encOk, diag.keys, diag.msg);
		}

		/* Stage 6c: Deep-clone on MZFinance.woa/wa/buyProduct (matched guid + kbsync<string> + STDRDL + needDiv=0) */
		if ((rw_monotonic_ms() - t0_ms) < 24000LL) {
			NSMutableDictionary<NSString *, NSString *> *h6c = [cloneHdrs mutableCopy];
			if (sawDpOnClone) {
				rw_dd_set_header_ci(h6c, @"User-Agent", @RW_DD_CONFIGURATOR_UA);
			}
			if (matchedGuid.length > 0) {
				rw_dd_set_header_ci(h6c, @"X-Guid", matchedGuid);
			}
			NSMutableDictionary *b6c = rw_dd_build_cloned_body(
			    winBuyBody, itemStr, evidStr, matchedGuid, kbsyncData, kbsyncB64, serialB64,
			    false, rw_dd_ios_buy_include_mac_serial(false), true, @"STDRDL", @".r3");
			NSString *u6c = [NSString stringWithFormat:@"https://%@%s?guid=%@",
			    buyHost, RW_DD_FINANCE_BUY_PRODUCT_PATH, matchedGuid];
			const char *sigUsed = "none";
			long st6c = 0;
			NSData *r6c = rw_dd_post_plist_signed(u6c, h6c, b6c, false,
			    rw_dd_select_sign_mode(hasBag != 0, 0), effBag, &sigUsed, &st6c);
			if (st6c == 200 && rw_dd_parse_asset_plist(r6c, "ClonedAppStoreBuy",
			        outURL, outFileSize, outChunkHashes, outChunkSize, outSinf, outSourceTag, &diag)) {
				if (outUncompressedSize != NULL) *outUncompressedSize = diag.uncompressed_size;
				return true;
			}
			if (st6c != 200) {
				(void)rw_dd_parse_asset_plist(r6c, "ClonedAppStoreBuy",
				    NULL, NULL, NULL, NULL, NULL, NULL, &diag);
			}
			rw_log("redwood_store[appstored]: DownloadDispatch stage6c(fin) miss item=%llu pod=%s http=%ld fail=%.24s st=%ld songs=%zu dp=%zu sig=%s xtok=%s gs=%d amd=%d imd=%d raw_ck=%d keys=%.80s msg=\"%.48s\"\n",
			    (unsigned long long)itemId, podTag, st6c, diag.fail, diag.plist_status,
			    diag.songs_count, diag.dp_len, sigUsed, xtokSrc, hasGs, hasAmd, hasImd, hasRawCk, diag.keys, diag.msg);
		}
	}

	/* Stage 1: DownloadDispatch ent/download (Configurator/2.21 + session GUID + kbsync + AMD/ADI) */
	if ((rw_monotonic_ms() - t0_ms) < 24000LL) {
		NSMutableDictionary<NSString *, NSString *> *h1 = [baseHdrs mutableCopy];
		h1[@"Content-Type"] = @"application/x-www-form-urlencoded; charset=utf-8";
		if (effDdCookie.length > 0) {
			h1[@"Cookie"] = effDdCookie;
		}
		NSMutableDictionary *b1 = [NSMutableDictionary dictionaryWithDictionary:@{
			@"creditDisplay": @"",
			@"guid": matchedGuid,
			@"salableAdamId": itemStr,
			@"serialNumber": serialB64,
			@"kbsync": kbsyncB64,
		}];
		if (evidStr != nil) {
			b1[@"externalVersionId"] = evidStr;
		}
		NSString *u1 = [NSString stringWithFormat:@"%s?guid=%@", RW_DD_DOWNLOAD_DISPATCH_URL, matchedGuid];
		long st1 = 0;
		NSData *r1 = rw_dd_post_plist_ex(u1, h1, b1, false, false, &st1);
		if (st1 == 200 && rw_dd_parse_asset_plist(r1, "DownloadDispatch",
		        outURL, outFileSize, outChunkHashes, outChunkSize, outSinf, outSourceTag, &diag)) {
			if (outUncompressedSize != NULL) *outUncompressedSize = diag.uncompressed_size;
			return true;
		}
		if (st1 != 200) {
			(void)rw_dd_parse_asset_plist(r1, "DownloadDispatch",
			    NULL, NULL, NULL, NULL, NULL, NULL, &diag);
		}
		rw_log("redwood_store[appstored]: DownloadDispatch stage1 miss item=%llu pod=%s http=%ld fail=%.24s st=%ld songs=%zu dp=%zu xtok=%s amd=%d md=%d imd=%d gs=%d cookies=%zu mzat=%d evid=%d keys=%.80s msg=\"%.48s\"\n",
		    (unsigned long long)itemId, podTag, st1, diag.fail, diag.plist_status,
		    diag.songs_count, diag.dp_len, xtokSrc, hasAmd, hasMd, hasImd, hasGs,
		    ddCkCount, ddHasMzAt ? 1 : 0, evid > 0ULL ? 1 : 0, diag.keys, diag.msg);
	}

	/* Stage 2: volumeStoreDownloadProduct on account pod (canonical ipatool & Asspp primary) */
	if ((rw_monotonic_ms() - t0_ms) < 24000LL) {
		NSMutableDictionary<NSString *, NSString *> *h2 = [baseHdrs mutableCopy];
		h2[@"Content-Type"] = @"application/x-apple-plist";
		if (effBuyCookie.length > 0) {
			h2[@"Cookie"] = effBuyCookie;
		}
		NSMutableDictionary *b2 = [NSMutableDictionary dictionaryWithDictionary:@{
			@"creditDisplay": @"",
			@"guid": effGuid,
			@"salableAdamId": @(itemId),
			@"serialNumber": @"0",
		}];
		if (evidStr != nil) {
			b2[@"externalVersionId"] = evidStr;
		}
		NSString *u2 = [NSString stringWithFormat:@"https://%@%s?guid=%@",
		    buyHost, RW_DD_VOLUME_STORE_PATH, effGuid];
		long st2 = 0;
		NSData *r2 = rw_dd_post_plist_ex(u2, h2, b2, true, false, &st2);
		if (st2 == 200 && rw_dd_parse_asset_plist(r2, "VolumeStore",
		        outURL, outFileSize, outChunkHashes, outChunkSize, outSinf, outSourceTag, &diag)) {
			if (outUncompressedSize != NULL) *outUncompressedSize = diag.uncompressed_size;
			return true;
		}
		if (st2 != 200) {
			(void)rw_dd_parse_asset_plist(r2, "VolumeStore",
			    NULL, NULL, NULL, NULL, NULL, NULL, &diag);
		}
		rw_log("redwood_store[appstored]: DownloadDispatch stage2(vol) miss item=%llu pod=%s http=%ld fail=%.24s st=%ld songs=%zu dp=%zu xtok=%s amd=%d md=%d imd=%d gs=%d cookies=%zu mzat=%d keys=%.80s msg=\"%.48s\"\n",
		    (unsigned long long)itemId, podTag, st2, diag.fail, diag.plist_status,
		    diag.songs_count, diag.dp_len, xtokSrc, hasAmd, hasMd, hasImd, hasGs,
		    buyCkCount, buyHasMzAt ? 1 : 0, diag.keys, diag.msg);
	}

	/* Stage 3: DownloadDispatch /r/redownload (canonical ipatool & Asspp fallback; appExtVrsId) */
	if ((rw_monotonic_ms() - t0_ms) < 24000LL) {
		NSMutableDictionary<NSString *, NSString *> *h3 = [baseHdrs mutableCopy];
		h3[@"Content-Type"] = @"application/x-apple-plist";
		if (effDdCookie.length > 0) {
			h3[@"Cookie"] = effDdCookie;
		}
		NSMutableDictionary *b3 = [NSMutableDictionary dictionaryWithDictionary:@{
			@"creditDisplay": @"",
			@"guid": effGuid,
			@"salableAdamId": @(itemId),
			@"serialNumber": @"0",
		}];
		if (evidStr != nil) {
			b3[@"appExtVrsId"] = evidStr;
		}
		NSString *u3 = [NSString stringWithFormat:@"%s?guid=%@", RW_DD_REDOWNLOAD_URL, effGuid];
		long st3 = 0;
		NSData *r3 = rw_dd_post_plist_ex(u3, h3, b3, true, false, &st3);
		if (st3 == 200 && rw_dd_parse_asset_plist(r3, "Redownload",
		        outURL, outFileSize, outChunkHashes, outChunkSize, outSinf, outSourceTag, &diag)) {
			if (outUncompressedSize != NULL) *outUncompressedSize = diag.uncompressed_size;
			return true;
		}
		if (st3 != 200) {
			(void)rw_dd_parse_asset_plist(r3, "Redownload",
			    NULL, NULL, NULL, NULL, NULL, NULL, &diag);
		}
		rw_log("redwood_store[appstored]: DownloadDispatch stage3(rdl) miss item=%llu pod=%s http=%ld fail=%.24s st=%ld songs=%zu dp=%zu xtok=%s amd=%d imd=%d keys=%.80s msg=\"%.48s\"\n",
		    (unsigned long long)itemId, podTag, st3, diag.fail, diag.plist_status,
		    diag.songs_count, diag.dp_len, xtokSrc, hasAmd, hasImd, diag.keys, diag.msg);
	}

	/* Stage 4: DownloadDispatch /up/updateProduct (when evid is known) */
	if (evidStr != nil && (rw_monotonic_ms() - t0_ms) < 24000LL) {
		NSMutableDictionary<NSString *, NSString *> *h4 = [baseHdrs mutableCopy];
		h4[@"Content-Type"] = @"application/x-apple-plist";
		if (effDdCookie.length > 0) {
			h4[@"Cookie"] = effDdCookie;
		}
		NSDictionary *b4 = @{
			@"creditDisplay": @"",
			@"guid": effGuid,
			@"salableAdamId": @(itemId),
			@"serialNumber": @"0",
			@"appExtVrsId": evidStr,
		};
		NSString *u4 = [NSString stringWithFormat:@"%s?guid=%@", RW_DD_UPDATE_PRODUCT_URL, effGuid];
		long st4 = 0;
		NSData *r4 = rw_dd_post_plist_ex(u4, h4, b4, true, false, &st4);
		if (st4 == 200 && rw_dd_parse_asset_plist(r4, "UpdateProduct",
		        outURL, outFileSize, outChunkHashes, outChunkSize, outSinf, outSourceTag, &diag)) {
			if (outUncompressedSize != NULL) *outUncompressedSize = diag.uncompressed_size;
			return true;
		}
		if (st4 != 200) {
			(void)rw_dd_parse_asset_plist(r4, "UpdateProduct",
			    NULL, NULL, NULL, NULL, NULL, NULL, &diag);
		}
		rw_log("redwood_store[appstored]: DownloadDispatch stage4(upd) miss item=%llu pod=%s http=%ld fail=%.24s st=%ld songs=%zu dp=%zu keys=%.80s msg=\"%.48s\"\n",
		    (unsigned long long)itemId, podTag, st4, diag.fail, diag.plist_status,
		    diag.songs_count, diag.dp_len, diag.keys, diag.msg);
	}

	/* Stage 5: ConfiguratorBuy on MZFinance.woa/wa/buyProduct (STDRDL + SHA-1 Mescal signature) */
	if ((rw_monotonic_ms() - t0_ms) < 24000LL) {
		NSMutableDictionary<NSString *, NSString *> *h5 = [baseHdrs mutableCopy];
		h5[@"Content-Type"] = @"application/x-apple-plist";
		if (effBuyCookie.length > 0) {
			h5[@"Cookie"] = effBuyCookie;
		}
		NSMutableDictionary *b5 = [NSMutableDictionary dictionaryWithDictionary:@{
			@"buyWithoutAuthorization": @"true",
			@"creditDisplay": @"",
			@"guid": matchedGuid,
			@"hasAskedToFulfillPreorder": @"true",
			@"hasDoneAgeCheck": @"true",
			@"kbsync": kbsyncB64,
			@"needDiv": @"0",
			@"pricingParameters": @"STDRDL",
			@"productType": @"C",
			@"salableAdamId": @(itemId),
			@"serialNumber": serialB64,
		}];
		if (evidStr != nil) {
			b5[@"appExtVrsId"] = evidStr;
		}
		NSString *u5 = [NSString stringWithFormat:@"https://%@%s?guid=%@",
		    buyHost, RW_DD_FINANCE_BUY_PRODUCT_PATH, matchedGuid];
		long st5 = 0;
		NSData *r5 = rw_dd_post_plist_ex(u5, h5, b5, false, true, &st5);
		if (st5 == 200 && rw_dd_parse_asset_plist(r5, "ConfiguratorBuy",
		        outURL, outFileSize, outChunkHashes, outChunkSize, outSinf, outSourceTag, &diag)) {
			if (outUncompressedSize != NULL) *outUncompressedSize = diag.uncompressed_size;
			return true;
		}
		if (st5 != 200) {
			(void)rw_dd_parse_asset_plist(r5, "ConfiguratorBuy",
			    NULL, NULL, NULL, NULL, NULL, NULL, &diag);
		}
		rw_log("redwood_store[appstored]: DownloadDispatch stage5(buy) miss item=%llu pod=%s http=%ld fail=%.24s st=%ld songs=%zu dp=%zu xtok=%s amd=%d imd=%d gs=%d keys=%.80s msg=\"%.48s\"\n",
		    (unsigned long long)itemId, podTag, st5, diag.fail, diag.plist_status,
		    diag.songs_count, diag.dp_len, xtokSrc, hasAmd, hasImd, hasGs, diag.keys, diag.msg);
	}
	return false;
}

static pthread_mutex_t g_dd_sinf_cache_mu = PTHREAD_MUTEX_INITIALIZER;
static NSMutableDictionary<NSNumber *, NSData *> *g_dd_sinf_by_item = nil;
static NSMutableArray<NSNumber *> *g_dd_sinf_item_lru = nil;
static NSMutableDictionary<NSString *, NSData *> *g_dd_sinf_by_bundle = nil;
static NSMutableArray<NSString *> *g_dd_sinf_bundle_lru = nil;
static volatile uint32_t g_dd_sinf_tmp_seq = 0u;

static bool
rw_dd_write_all_checked(int fd, const uint8_t *buf, size_t len)
{
	size_t off = 0u;
	while (off < len) {
		ssize_t nw = write(fd, buf + off, len - off);
		if (nw < 0 && errno == EINTR) {
			continue;
		}
		if (nw <= 0) {
			return false;
		}
		off += (size_t)nw;
	}
	return true;
}

static bool
rw_dd_sinf_persist_file(uint64_t itemId, NSData *sinfData)
{
	if (!g_is_appstored || itemId == 0ULL || sinfData == nil || !rw_dd_sinf_size_valid(sinfData.length)) {
		return false;
	}
	static const char *const k_dirs[2] = {
		RW_DD_SINF_DIR_PRIMARY,
		RW_DD_SINF_DIR_FALLBACK,
	};
	const uint8_t *bytes = (const uint8_t *)sinfData.bytes;
	size_t len = (size_t)sinfData.length;
	uint32_t seq = __atomic_fetch_add(&g_dd_sinf_tmp_seq, 1u, __ATOMIC_RELAXED);
	for (size_t i = 0u; i < 2u; i++) {
		char path[256];
		char tmp_path[300];
		if (!rw_dd_sinf_format_path(k_dirs[i], itemId, path, sizeof(path))) {
			continue;
		}
		int tn = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%ld.%u",
		    path, (long)getpid(), (unsigned)seq);
		if (tn <= 0 || (size_t)tn >= sizeof(tmp_path)) {
			continue;
		}
		int fd = rw_open_retry(tmp_path,
		    O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
		if (fd < 0) {
			continue;
		}
		struct stat st;
		bool ok = (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
		    rw_dd_write_all_checked(fd, bytes, len));
		if (close(fd) != 0) {
			ok = false;
		}
		if (ok && rename(tmp_path, path) == 0) {
			return true;
		}
		(void)unlink(tmp_path);
	}
	return false;
}

static void
rw_dd_sinf_cache_store(uint64_t itemId, NSString *bundleId, NSData *sinfData)
{
	if (!g_is_appstored || sinfData == nil || !rw_dd_sinf_size_valid(sinfData.length)) {
		return;
	}
	NSData *copyData = [sinfData copy];
	if (copyData == nil) {
		return;
	}
	pthread_mutex_lock(&g_dd_sinf_cache_mu);
	if (itemId > 0ULL) {
		if (g_dd_sinf_by_item == nil) {
			g_dd_sinf_by_item = [[NSMutableDictionary alloc] initWithCapacity:8];
			g_dd_sinf_item_lru = [[NSMutableArray alloc] initWithCapacity:8];
		}
		NSNumber *k = @(itemId);
		g_dd_sinf_by_item[k] = copyData;
		[g_dd_sinf_item_lru removeObject:k];
		[g_dd_sinf_item_lru addObject:k];
		while (g_dd_sinf_item_lru.count > RW_DD_SINF_CACHE_MAX_ENTRIES) {
			NSNumber *evict = g_dd_sinf_item_lru.firstObject;
			[g_dd_sinf_item_lru removeObjectAtIndex:0];
			if (evict != nil) {
				[g_dd_sinf_by_item removeObjectForKey:evict];
			}
		}
	}
	if (bundleId != nil && bundleId.length > 0 && bundleId.length <= 256) {
		if (g_dd_sinf_by_bundle == nil) {
			g_dd_sinf_by_bundle = [[NSMutableDictionary alloc] initWithCapacity:8];
			g_dd_sinf_bundle_lru = [[NSMutableArray alloc] initWithCapacity:8];
		}
		NSString *bk = [bundleId copy];
		if (bk != nil) {
			g_dd_sinf_by_bundle[bk] = copyData;
			[g_dd_sinf_bundle_lru removeObject:bk];
			[g_dd_sinf_bundle_lru addObject:bk];
			while (g_dd_sinf_bundle_lru.count > RW_DD_SINF_CACHE_MAX_ENTRIES) {
				NSString *evict = g_dd_sinf_bundle_lru.firstObject;
				[g_dd_sinf_bundle_lru removeObjectAtIndex:0];
				if (evict != nil) {
					[g_dd_sinf_by_bundle removeObjectForKey:evict];
				}
			}
		}
	}
	pthread_mutex_unlock(&g_dd_sinf_cache_mu);
	(void)rw_dd_sinf_persist_file(itemId, copyData);
}

static NSData *
rw_dd_sinf_cache_load(uint64_t itemId, NSString *bundleId, const char **srcOut)
{
	if (srcOut != NULL) {
		*srcOut = "none";
	}
	if (!g_is_appstored) {
		return nil;
	}
	NSData *found = nil;
	pthread_mutex_lock(&g_dd_sinf_cache_mu);
	if (itemId > 0ULL && g_dd_sinf_by_item != nil) {
		found = g_dd_sinf_by_item[@(itemId)];
		if (found != nil && rw_dd_sinf_size_valid(found.length)) {
			if (srcOut != NULL) *srcOut = "mem_item";
			pthread_mutex_unlock(&g_dd_sinf_cache_mu);
			return found;
		}
		found = nil;
	}
	pthread_mutex_unlock(&g_dd_sinf_cache_mu);

	if (itemId > 0ULL) {
		static const char *const k_dirs[2] = {
			RW_DD_SINF_DIR_PRIMARY,
			RW_DD_SINF_DIR_FALLBACK,
		};
		int64_t now_sec = (int64_t)time(NULL);
		for (size_t i = 0u; i < 2u; i++) {
			char path[256];
			if (!rw_dd_sinf_format_path(k_dirs[i], itemId, path, sizeof(path))) {
				continue;
			}
			int fd = rw_open_retry(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0);
			if (fd < 0) {
				continue;
			}
			struct stat st;
			if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0 &&
			    rw_dd_sinf_size_valid((size_t)st.st_size) &&
			    rw_dd_sinf_file_fresh((int64_t)st.st_mtime, now_sec, RW_DD_SINF_FILE_MAX_AGE_SEC)) {
				size_t need = (size_t)st.st_size;
				uint8_t *buf = (uint8_t *)malloc(need);
				if (buf != NULL) {
					size_t got = 0u;
					while (got < need) {
						ssize_t nr = read(fd, buf + got, need - got);
						if (nr < 0 && errno == EINTR) continue;
						if (nr <= 0) break;
						got += (size_t)nr;
					}
					if (got == need) {
						found = [NSData dataWithBytes:buf length:got];
					}
					free(buf);
				}
			}
			close(fd);
			if (found != nil && rw_dd_sinf_size_valid(found.length)) {
				if (srcOut != NULL) *srcOut = (i == 0u) ? "disk_tmp" : "disk_cache";
				pthread_mutex_lock(&g_dd_sinf_cache_mu);
				if (g_dd_sinf_by_item == nil) {
					g_dd_sinf_by_item = [[NSMutableDictionary alloc] initWithCapacity:8];
					g_dd_sinf_item_lru = [[NSMutableArray alloc] initWithCapacity:8];
				}
				NSNumber *k = @(itemId);
				g_dd_sinf_by_item[k] = found;
				[g_dd_sinf_item_lru removeObject:k];
				[g_dd_sinf_item_lru addObject:k];
				while (g_dd_sinf_item_lru.count > RW_DD_SINF_CACHE_MAX_ENTRIES) {
					NSNumber *evict = g_dd_sinf_item_lru.firstObject;
					[g_dd_sinf_item_lru removeObjectAtIndex:0];
					if (evict != nil) {
						[g_dd_sinf_by_item removeObjectForKey:evict];
					}
				}
				pthread_mutex_unlock(&g_dd_sinf_cache_mu);
				return found;
			}
		}
	}

	if (bundleId != nil && bundleId.length > 0 && bundleId.length <= 256) {
		pthread_mutex_lock(&g_dd_sinf_cache_mu);
		if (g_dd_sinf_by_bundle != nil) {
			found = g_dd_sinf_by_bundle[bundleId];
			if (found != nil && rw_dd_sinf_size_valid(found.length)) {
				if (srcOut != NULL) *srcOut = "mem_bid";
				pthread_mutex_unlock(&g_dd_sinf_cache_mu);
				return found;
			}
		}
		pthread_mutex_unlock(&g_dd_sinf_cache_mu);
	}
	return nil;
}

static void (*orig_app_install_dl_main)(id, SEL, id);
static _Thread_local int t_in_app_dl_hook = 0;
static void (*orig_app_install_inst_main)(id, SEL);
static _Thread_local int t_in_app_inst_hook = 0;

static void
hook_app_install_dl_main(id self, SEL _cmd, id handler)
{
	if (!g_is_appstored || t_in_app_dl_hook > 0 || self == nil) {
		if (orig_app_install_dl_main != NULL) {
			orig_app_install_dl_main(self, _cmd, handler);
		}
		return;
	}
	t_in_app_dl_hook++;
	@autoreleasepool {
		id pkg = rw_get_ivar_obj(self, "_package");
		id install = rw_get_ivar_obj(self, "_install");
		id pkgPropsObj = rw_get_ivar_obj(pkg, "_propertyValues");
		id instPropsObj = rw_get_ivar_obj(install, "_propertyValues");

		if ([pkgPropsObj isKindOfClass:[NSDictionary class]] &&
		    [instPropsObj isKindOfClass:[NSDictionary class]]) {
			NSDictionary *pkgProps = (NSDictionary *)pkgPropsObj;
			NSDictionary *instProps = (NSDictionary *)instPropsObj;
			id dpObj = pkgProps[@"dp_info"];
			size_t dpLen = [dpObj isKindOfClass:[NSData class]] ? (size_t)[(NSData *)dpObj length] : 0u;
			size_t sinfLen = [pkgProps[@"sinf"] isKindOfClass:[NSData class]] ? (size_t)[(NSData *)pkgProps[@"sinf"] length] : 0u;
			uint64_t itemId = rw_obj_to_u64(instProps[@"item_id"]);
			if (itemId == 0ULL) {
				itemId = rw_obj_to_u64(instProps[@"adam_id"]);
			}
			uint64_t logEvid = rw_obj_to_u64(instProps[@"evid"] ?: pkgProps[@"evid"] ?: instProps[@"store_software_version_id"]);
			uint64_t logBytes = rw_obj_to_u64(pkgProps[@"bytes_total"]);
			uint64_t logDisk = rw_obj_to_u64(pkgProps[@"disk_usage"]);
			int logSzip = [pkgProps[@"streaming_zip"] respondsToSelector:@selector(intValue)] ? [pkgProps[@"streaming_zip"] intValue] : -1;
			char logBid[72] = "none", logHost[64] = "none";
			if ([instProps[@"bundle_id"] isKindOfClass:[NSString class]]) {
				rw_auth_sanitize_diag_str([(NSString *)instProps[@"bundle_id"] UTF8String], logBid, sizeof(logBid), false);
			}
			id pu = pkgProps[@"package_url"];
			NSURL *puUrl = [pu isKindOfClass:[NSURL class]] ? (NSURL *)pu
			    : ([pu isKindOfClass:[NSString class]] ? [NSURL URLWithString:(NSString *)pu] : nil);
			if (puUrl.host.length > 0) {
				rw_auth_sanitize_diag_str(puUrl.host.UTF8String, logHost, sizeof(logHost), false);
			}
			rw_log("redwood_store[appstored]: AppInstallDownloadTask main START item=%llu evid=%llu bundle=%s dp=%zu sinf=%zu bytes=%llu disk=%llu szip=%d host=%s\n",
			    (unsigned long long)itemId, (unsigned long long)logEvid, logBid,
			    dpLen, sinfLen, (unsigned long long)logBytes, (unsigned long long)logDisk, logSzip, logHost);
			NSString *baseStr = rw_anisette_configured_url();
			bool loopback = (baseStr != nil && rw_anisette_is_loopback_url(baseStr.UTF8String));

			if (rw_dd_should_rewrite_package(g_is_appstored, loopback, dpLen, itemId)) {
				uint64_t evid = rw_obj_to_u64(instProps[@"evid"]);
				if (evid == 0ULL) evid = rw_obj_to_u64(pkgProps[@"evid"]);
				if (evid == 0ULL) evid = rw_obj_to_u64(instProps[@"store_software_version_id"]);
				if (evid == 0ULL) evid = rw_obj_to_u64(instProps[@"external_version_id"]);
				if (evid == 0ULL && install != nil && [install respondsToSelector:sel_registerName("evid")]) {
					evid = rw_obj_to_u64(((id (*)(id, SEL))objc_msgSend)(install, sel_registerName("evid")));
				}
				uint64_t dsid = rw_obj_to_u64(instProps[@"account_id"]);
				if (dsid == 0ULL) {
					dsid = rw_obj_to_u64(instProps[@"dsid"]);
				}
				NSString *sf = [instProps[@"storefront"] isKindOfClass:[NSString class]]
				    ? (NSString *)instProps[@"storefront"] : nil;
				NSString *assetURL = nil;
				uint64_t fileSize = 0ULL;
				uint64_t uncompressedSize = 0ULL;
				NSArray<NSString *> *chunkHashes = nil;
				uint32_t chunkSize = 0u;
				NSData *sinfData = nil;
				const char *sourceTag = NULL;
				if (rw_dd_fetch_plaintext_asset(itemId, evid, dsid, sf,
				        &assetURL, &fileSize, &uncompressedSize, &chunkHashes, &chunkSize, &sinfData, &sourceTag)) {
					NSURL *newURL = [NSURL URLWithString:assetURL];
					if (newURL != nil) {
						NSMutableDictionary *mut = [pkgPropsObj isKindOfClass:[NSMutableDictionary class]]
						    ? (NSMutableDictionary *)pkgPropsObj
						    : [pkgProps mutableCopy];
						uint64_t oldDisk = rw_obj_to_u64(mut[@"disk_usage"]);
						uint64_t newDisk = (fileSize > 0ULL || uncompressedSize > 0ULL)
						    ? rw_dd_compute_disk_usage_ex(oldDisk, fileSize, uncompressedSize)
						    : oldDisk;

						mut[@"package_url"] = newURL;
						[mut removeObjectForKey:@"dp_info"];
						[mut removeObjectForKey:@"clear_hash_array"];
						[mut removeObjectForKey:@"data_promise_id"];
						[mut removeObjectForKey:@"variant_id"];
						[mut removeObjectForKey:@"bytes_offset"];
						[mut removeObjectForKey:@"bytes_remaining"];
						[mut removeObjectForKey:@"delta_algorithm"];
						mut[@"compression"] = @0;
						mut[@"streaming_zip"] = @0;
						if (fileSize > 0ULL) {
							mut[@"bytes_total"] = @(fileSize);
						} else {
							[mut removeObjectForKey:@"bytes_total"];
						}
						if (newDisk > 0ULL) {
							mut[@"disk_usage"] = @(newDisk);
						}
						if (chunkHashes.count > 0 && chunkSize > 0u) {
							mut[@"hash_array"] = chunkHashes;
							mut[@"hash_size"] = @(chunkSize);
							mut[@"hash_type"] = @1;
						} else {
							[mut removeObjectForKey:@"hash_array"];
							[mut removeObjectForKey:@"hash_size"];
							[mut removeObjectForKey:@"hash_type"];
						}
						if (sinfData.length > 0) {
							mut[@"sinf"] = sinfData;
							NSString *bundleId = [instProps[@"bundle_id"] isKindOfClass:[NSString class]]
							    ? (NSString *)instProps[@"bundle_id"] : nil;
							rw_dd_sinf_cache_store(itemId, bundleId, sinfData);
						}
						if (mut != pkgPropsObj) {
							Class pkgCls = object_getClass(pkg);
							Ivar pvIv = (pkgCls != Nil)
							    ? class_getInstanceVariable(pkgCls, "_propertyValues") : NULL;
							if (pvIv != NULL) {
								object_setIvar(pkg, pvIv, mut);
							}
						}
						rw_log("redwood_store[appstored]: plaintext IPA rewrite OK (src=%s item=%llu bytes=%llu disk=%llu chunks=%lu sinf=%lu) old_disk=%llu uncomp=%llu\n",
						    sourceTag != NULL ? sourceTag : "unknown",
						    (unsigned long long)itemId,
						    (unsigned long long)fileSize,
						    (unsigned long long)newDisk,
						    (unsigned long)chunkHashes.count,
						    (unsigned long)sinfData.length,
						    (unsigned long long)oldDisk,
						    (unsigned long long)uncompressedSize);
					}
				}
			} else {
				rw_log("redwood_store[appstored]: AppInstallDownloadTask rewrite skipped loopback=%d dp=%zu item=%llu\n",
				    loopback ? 1 : 0, dpLen, (unsigned long long)itemId);
			}
		} else {
			rw_log("redwood_store[appstored]: AppInstallDownloadTask main START (ivars_nil pkg=%s inst=%s pkgProps=%s instProps=%s)\n",
			    pkg != nil ? object_getClassName(pkg) : "nil",
			    install != nil ? object_getClassName(install) : "nil",
			    pkgPropsObj != nil ? object_getClassName(pkgPropsObj) : "nil",
			    instPropsObj != nil ? object_getClassName(instPropsObj) : "nil");
		}
	}
	t_in_app_dl_hook--;
	id passHandler = handler;
	if (handler != nil) {
		void (^origH)(id) = [(void (^)(id))handler copy];
		id selfRef = self;
		void (^wrappedH)(id) = ^(id err) {
			id useErr = err;
			if (useErr == nil && selfRef != nil) {
				if ([selfRef respondsToSelector:sel_registerName("error")]) {
					useErr = ((id (*)(id, SEL))objc_msgSend)(selfRef, sel_registerName("error"));
				}
				if (useErr == nil) useErr = rw_get_ivar_obj(selfRef, "_error");
			}
			char eDom[48] = "none", ueDom[48] = "none", eDesc[96] = "none";
			long eCode = 0L, ueCode = 0L;
			if ([useErr isKindOfClass:[NSError class]]) {
				NSError *ne = (NSError *)useErr;
				if (ne.domain.length > 0) rw_auth_sanitize_diag_str(ne.domain.UTF8String, eDom, sizeof(eDom), false);
				eCode = (long)ne.code;
				NSString *desc = ne.localizedFailureReason ?: ne.localizedDescription;
				if (desc.length > 0) rw_auth_sanitize_diag_str(desc.UTF8String, eDesc, sizeof(eDesc), true);
				id ue = ne.userInfo[NSUnderlyingErrorKey];
				if ([ue isKindOfClass:[NSError class]]) {
					NSError *une = (NSError *)ue;
					if (une.domain.length > 0) rw_auth_sanitize_diag_str(une.domain.UTF8String, ueDom, sizeof(ueDom), false);
					ueCode = (long)une.code;
				}
			}
			rw_log("redwood_store[appstored]: AppInstallDownloadTask main DONE err=%s:%ld ue=%s:%ld desc=%.88s\n",
			    eDom, eCode, ueDom, ueCode, eDesc);
			origH(err);
		};
		passHandler = [wrappedH copy];
	}
	void (*dl_main_orig)(id, SEL, id) = __atomic_load_n(&orig_app_install_dl_main, __ATOMIC_ACQUIRE);
	if (dl_main_orig != NULL) {
		dl_main_orig(self, _cmd, passHandler);
	}
}

static void rw_diag_log_object_ivars_nopii(const char *tag, id obj);
static void rw_diag_dump_coordinator_brief(const char *tag, id coord);

static void
rw_diag_dump_thread_stack(mach_port_t thr, char *out, size_t cap)
{
	if (out == NULL || cap == 0u) return;
	strlcpy(out, "unavailable", cap);
#if defined(__APPLE__) && defined(__arm64__)
	if (thr == MACH_PORT_NULL) return;
	uintptr_t pcs[12];
	int npcs = 0;
	if (thread_suspend(thr) != KERN_SUCCESS) return;
	arm_thread_state64_t st;
	mach_msg_type_number_t cnt = ARM_THREAD_STATE64_COUNT;
	if (thread_get_state(thr, ARM_THREAD_STATE64, (thread_state_t)&st, &cnt) == KERN_SUCCESS) {
		uintptr_t pc = (uintptr_t)arm_thread_state64_get_pc(st) & (uintptr_t)0x0000007fffffffffULL;
		uintptr_t lr = (uintptr_t)arm_thread_state64_get_lr(st) & (uintptr_t)0x0000007fffffffffULL;
		uintptr_t fp = (uintptr_t)arm_thread_state64_get_fp(st);
		if (pc != 0u) pcs[npcs++] = pc;
		if (lr != 0u && lr != pc) pcs[npcs++] = lr;
		for (int i = 0; i < 10 && npcs < 12; i++) {
			if (fp < 0x10000u || (fp & 0x7u) != 0u) break;
			uintptr_t pair[2] = {0u, 0u};
			vm_size_t outSz = 0u;
			if (vm_read_overwrite(mach_task_self(), (vm_address_t)fp,
			        (vm_size_t)sizeof(pair), (vm_address_t)pair, &outSz) != KERN_SUCCESS ||
			    outSz != sizeof(pair)) {
				break;
			}
			uintptr_t nextFp = pair[0];
			uintptr_t retAddr = pair[1] & (uintptr_t)0x0000007fffffffffULL;
			if (retAddr == 0u) break;
			pcs[npcs++] = retAddr;
			if (nextFp <= fp || (nextFp - fp) > (1024u * 1024u)) break;
			fp = nextFp;
		}
	}
	(void)thread_resume(thr);
	if (npcs <= 0) return;
	size_t pos = 0u;
	out[0] = '\0';
	for (int i = 0; i < npcs && pos + 24u < cap; i++) {
		Dl_info info;
		memset(&info, 0, sizeof(info));
		int n = 0;
		if (dladdr((const void *)pcs[i], &info) != 0 && info.dli_fname != NULL) {
			const char *base = strrchr(info.dli_fname, '/');
			base = (base != NULL && base[1] != '\0') ? (base + 1) : info.dli_fname;
			uintptr_t off = pcs[i] - (uintptr_t)info.dli_fbase;
			if (info.dli_sname != NULL && info.dli_sname[0] != '\0' && info.dli_saddr != NULL) {
				uintptr_t soff = pcs[i] - (uintptr_t)info.dli_saddr;
				n = snprintf(out + pos, cap - pos, "%s%.18s:%.32s+0x%lx",
				    pos > 0u ? " <- " : "", base, info.dli_sname, (unsigned long)soff);
			} else {
				n = snprintf(out + pos, cap - pos, "%s%.22s+0x%lx",
				    pos > 0u ? " <- " : "", base, (unsigned long)off);
			}
		} else {
			n = snprintf(out + pos, cap - pos, "%s0x%lx", pos > 0u ? " <- " : "", (unsigned long)pcs[i]);
		}
		if (n > 0 && pos + (size_t)n < cap) pos += (size_t)n;
	}
#else
	(void)thr;
#endif
}

struct rw_install_wd_state {
	pthread_mutex_t mu;
	int done;
	int refs;
	mach_port_t thr;
};

static void
rw_install_wd_release(struct rw_install_wd_state *st)
{
	if (st == NULL) return;
	if (__atomic_sub_fetch(&st->refs, 1, __ATOMIC_ACQ_REL) == 0) {
		if (st->thr != MACH_PORT_NULL) {
			(void)mach_port_deallocate(mach_task_self(), st->thr);
			st->thr = MACH_PORT_NULL;
		}
		pthread_mutex_destroy(&st->mu);
		free(st);
	}
}

static void
rw_install_wd_fire(struct rw_install_wd_state *st, int sec, id s)
{
	if (st == NULL) return;
	char stackBuf[400];
	bool blocked = false;
	pthread_mutex_lock(&st->mu);
	if (st->done == 0) {
		blocked = true;
		rw_diag_dump_thread_stack(st->thr, stackBuf, sizeof(stackBuf));
	}
	pthread_mutex_unlock(&st->mu);
	if (blocked) {
		rw_log("redwood_store[appstored]: AppInstallInstallTask WATCHDOG %ds STILL BLOCKED self=%p stack=[%s]\n",
		    sec, (__bridge void *)s, stackBuf);
		if (s != nil) {
			rw_diag_log_object_ivars_nopii("InstallTask.WD", s);
			id c = rw_get_ivar_obj(s, "_coordinator");
			if (c != nil) {
				rw_diag_dump_coordinator_brief("InstallTask.WD._coord", c);
			}
		}
	}
	rw_install_wd_release(st);
}

static void
hook_app_install_inst_main(id self, SEL _cmd)
{
	if (!g_is_appstored || t_in_app_inst_hook > 0 || self == nil) {
		void (*inst_main_orig)(id, SEL) = __atomic_load_n(&orig_app_install_inst_main, __ATOMIC_ACQUIRE);
		if (inst_main_orig != NULL) {
			inst_main_orig(self, _cmd);
		}
		return;
	}
	t_in_app_inst_hook++;
	@autoreleasepool {
		id pkg = rw_get_ivar_obj(self, "_package");
		id install = rw_get_ivar_obj(self, "_install");
		id pkgPropsObj = rw_get_ivar_obj(pkg, "_propertyValues");
		id instPropsObj = rw_get_ivar_obj(install, "_propertyValues");
		if ([pkgPropsObj isKindOfClass:[NSDictionary class]] &&
		    [instPropsObj isKindOfClass:[NSDictionary class]]) {
			NSDictionary *pkgProps = (NSDictionary *)pkgPropsObj;
			NSDictionary *instProps = (NSDictionary *)instPropsObj;
			uint64_t itemId = rw_obj_to_u64(instProps[@"item_id"]);
			if (itemId == 0ULL) {
				itemId = rw_obj_to_u64(instProps[@"adam_id"]);
			}
			NSString *bundleId = [instProps[@"bundle_id"] isKindOfClass:[NSString class]]
			    ? (NSString *)instProps[@"bundle_id"] : nil;
			char instBid[72] = "none";
			if (bundleId.length > 0) rw_auth_sanitize_diag_str(bundleId.UTF8String, instBid, sizeof(instBid), false);
			size_t instDp = [pkgProps[@"dp_info"] isKindOfClass:[NSData class]] ? (size_t)[(NSData *)pkgProps[@"dp_info"] length] : 0u;
			size_t instSinf = [pkgProps[@"sinf"] isKindOfClass:[NSData class]] ? (size_t)[(NSData *)pkgProps[@"sinf"] length] : 0u;
			rw_log("redwood_store[appstored]: AppInstallInstallTask main START item=%llu bundle=%s dp=%zu sinf=%zu\n",
			    (unsigned long long)itemId, instBid, instDp, instSinf);
			const char *cacheSrc = "none";
			NSData *cachedSinf = rw_dd_sinf_cache_load(itemId, bundleId, &cacheSrc);
			if (cachedSinf != nil && rw_dd_sinf_size_valid(cachedSinf.length)) {
				id oldSinfObj = pkgProps[@"sinf"];
				size_t oldSinfLen = [oldSinfObj isKindOfClass:[NSData class]]
				    ? (size_t)[(NSData *)oldSinfObj length] : 0u;
				bool sameBytes = ([oldSinfObj isKindOfClass:[NSData class]] &&
				    [(NSData *)oldSinfObj isEqualToData:cachedSinf]);
				if (sameBytes && instDp == 0u) {
					rw_log("redwood_store[appstored]: AppInstallInstallTask SINF already matches (item=%llu sinf=%lu src=%s)\n",
					    (unsigned long long)itemId, (unsigned long)cachedSinf.length,
					    cacheSrc != NULL ? cacheSrc : "none");
				} else {
					NSMutableDictionary *mut = [pkgPropsObj isKindOfClass:[NSMutableDictionary class]]
					    ? (NSMutableDictionary *)pkgPropsObj
					    : [pkgProps mutableCopy];
					if (mut != nil) {
						mut[@"sinf"] = cachedSinf;
						[mut removeObjectForKey:@"dp_info"];
						if (mut != pkgPropsObj) {
							Class pkgCls = object_getClass(pkg);
							Ivar pvIv = (pkgCls != Nil)
							    ? class_getInstanceVariable(pkgCls, "_propertyValues") : NULL;
							if (pvIv != NULL) {
								object_setIvar(pkg, pvIv, mut);
							}
						}
						rw_log("redwood_store[appstored]: AppInstallInstallTask injected rewritten SINF (item=%llu sinf=%lu old=%lu same=%d src=%s)\n",
						    (unsigned long long)itemId,
						    (unsigned long)cachedSinf.length,
						    (unsigned long)oldSinfLen,
						    sameBytes ? 1 : 0,
						    cacheSrc != NULL ? cacheSrc : "none");
					}
				}
			}
		} else {
			rw_log("redwood_store[appstored]: AppInstallInstallTask main START (ivars_nil pkg=%s inst=%s pkgProps=%s instProps=%s)\n",
			    pkg != nil ? object_getClassName(pkg) : "nil",
			    install != nil ? object_getClassName(install) : "nil",
			    pkgPropsObj != nil ? object_getClassName(pkgPropsObj) : "nil",
			    instPropsObj != nil ? object_getClassName(instPropsObj) : "nil");
		}
		rw_diag_log_object_ivars_nopii("AppInstallInstallTask", self);
		id coordObj = rw_get_ivar_obj(self, "_coordinator");
		if (coordObj != nil) {
			rw_diag_dump_coordinator_brief("InstallTask._coord", coordObj);
		}
	}
	t_in_app_inst_hook--;
	struct rw_install_wd_state *wd = (struct rw_install_wd_state *)calloc(1u, sizeof(*wd));
	if (wd != NULL) {
		pthread_mutex_init(&wd->mu, NULL);
		wd->done = 0;
		wd->refs = 3;
		wd->thr = mach_thread_self();
		__weak id weakSelf = self;
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(15LL * NSEC_PER_SEC)),
		    dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
			rw_install_wd_fire(wd, 15, weakSelf);
		});
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(45LL * NSEC_PER_SEC)),
		    dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
			rw_install_wd_fire(wd, 45, weakSelf);
		});
	}
	void (*inst_main_orig)(id, SEL) = __atomic_load_n(&orig_app_install_inst_main, __ATOMIC_ACQUIRE);
	if (inst_main_orig != NULL) {
		@try {
			inst_main_orig(self, _cmd);
		} @catch (NSException *ex) {
			char exName[64] = "unknown", exReason[128] = "none";
			if (ex.name.length > 0) rw_auth_sanitize_diag_str(ex.name.UTF8String, exName, sizeof(exName), false);
			if (ex.reason.length > 0) rw_auth_sanitize_diag_str(ex.reason.UTF8String, exReason, sizeof(exReason), true);
			rw_log("redwood_store[appstored]: AppInstallInstallTask EXCEPTION name=%s reason=%.120s\n",
			    exName, exReason);
			if (wd != NULL) {
				pthread_mutex_lock(&wd->mu);
				wd->done = 1;
				pthread_mutex_unlock(&wd->mu);
				rw_install_wd_release(wd);
			}
			@throw;
		}
	}
	if (wd != NULL) {
		pthread_mutex_lock(&wd->mu);
		wd->done = 1;
		pthread_mutex_unlock(&wd->mu);
		rw_install_wd_release(wd);
	}
	@autoreleasepool {
		id errObj = nil;
		if ([self respondsToSelector:sel_registerName("error")]) {
			errObj = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("error"));
		}
		if (errObj == nil) errObj = rw_get_ivar_obj(self, "_error");
		char eDom[48] = "none", ueDom[48] = "none", eDesc[96] = "none";
		long eCode = 0L, ueCode = 0L;
		if ([errObj isKindOfClass:[NSError class]]) {
			NSError *ne = (NSError *)errObj;
			if (ne.domain.length > 0) rw_auth_sanitize_diag_str(ne.domain.UTF8String, eDom, sizeof(eDom), false);
			eCode = (long)ne.code;
			NSString *desc = ne.localizedFailureReason ?: ne.localizedDescription;
			if (desc.length > 0) rw_auth_sanitize_diag_str(desc.UTF8String, eDesc, sizeof(eDesc), true);
			id ue = ne.userInfo[NSUnderlyingErrorKey];
			if ([ue isKindOfClass:[NSError class]]) {
				NSError *une = (NSError *)ue;
				if (une.domain.length > 0) rw_auth_sanitize_diag_str(une.domain.UTF8String, ueDom, sizeof(ueDom), false);
				ueCode = (long)une.code;
			}
		}
		rw_log("redwood_store[appstored]: AppInstallInstallTask main DONE err=%s:%ld ue=%s:%ld desc=%.88s\n",
		    eDom, eCode, ueDom, ueCode, eDesc);
	}
}

static void
rw_diag_err_brief(id err, char *out, size_t cap)
{
	if (out == NULL || cap == 0u) {
		return;
	}
	strlcpy(out, "none:0", cap);
	if (![err isKindOfClass:[NSError class]]) {
		return;
	}
	NSError *ne = (NSError *)err;
	char dom[64] = "none";
	if (ne.domain.length > 0) {
		rw_auth_sanitize_diag_str(ne.domain.UTF8String, dom, sizeof(dom), false);
	}
	snprintf(out, cap, "%s:%ld", dom, (long)ne.code);
}

static void
rw_diag_dialog_summary(id req, char *out, size_t cap)
{
	if (out == NULL || cap == 0u) {
		return;
	}
	if (req == nil) {
		strlcpy(out, "nil", cap);
		return;
	}
	char clsBuf[48] = "unknown";
	rw_auth_sanitize_diag_str(object_getClassName(req), clsBuf, sizeof(clsBuf), false);
	long style = -1L;
	unsigned long btnCnt = 0UL;
	int hasDef = 0;
	int hasCancel = 0;
	unsigned long txtCnt = 0UL;
	unsigned long msgLen = 0UL;
	unsigned long titleLen = 0UL;
	unsigned long idLen = 0UL;
	if ([req respondsToSelector:sel_registerName("style")]) {
		style = ((long (*)(id, SEL))objc_msgSend)(req, sel_registerName("style"));
	}
	if ([req respondsToSelector:sel_registerName("buttonActions")]) {
		id ba = ((id (*)(id, SEL))objc_msgSend)(req, sel_registerName("buttonActions"));
		if ([ba isKindOfClass:[NSArray class]]) btnCnt = (unsigned long)[(NSArray *)ba count];
	}
	if ([req respondsToSelector:sel_registerName("defaultAction")]) {
		hasDef = (((id (*)(id, SEL))objc_msgSend)(req, sel_registerName("defaultAction")) != nil) ? 1 : 0;
	}
	if ([req respondsToSelector:sel_registerName("cancelAction")]) {
		hasCancel = (((id (*)(id, SEL))objc_msgSend)(req, sel_registerName("cancelAction")) != nil) ? 1 : 0;
	}
	if ([req respondsToSelector:sel_registerName("textFields")]) {
		id tf = ((id (*)(id, SEL))objc_msgSend)(req, sel_registerName("textFields"));
		if ([tf isKindOfClass:[NSArray class]]) txtCnt = (unsigned long)[(NSArray *)tf count];
	}
	if ([req respondsToSelector:sel_registerName("message")]) {
		id ms = ((id (*)(id, SEL))objc_msgSend)(req, sel_registerName("message"));
		if ([ms isKindOfClass:[NSString class]]) msgLen = (unsigned long)[(NSString *)ms length];
	}
	if ([req respondsToSelector:sel_registerName("title")]) {
		id ts = ((id (*)(id, SEL))objc_msgSend)(req, sel_registerName("title"));
		if ([ts isKindOfClass:[NSString class]]) titleLen = (unsigned long)[(NSString *)ts length];
	}
	if ([req respondsToSelector:sel_registerName("identifier")]) {
		id ids = ((id (*)(id, SEL))objc_msgSend)(req, sel_registerName("identifier"));
		if ([ids isKindOfClass:[NSString class]]) idLen = (unsigned long)[(NSString *)ids length];
	}
	snprintf(out, cap, "cls=%s style=%ld btns=%lu def=%d cancel=%d txt=%lu msg_len=%lu title_len=%lu id_len=%lu",
	    clsBuf, style, btnCnt, hasDef, hasCancel, txtCnt, msgLen, titleLen, idLen);
}

static bool __attribute__((unused))
rw_diag_method_sig_ok(Class cls, const char *selName, unsigned expectedNargs, char expectedRet)
{
	if (cls == Nil || selName == NULL) {
		return false;
	}
	Method m = class_getInstanceMethod(cls, sel_registerName(selName));
	if (m == NULL || method_getNumberOfArguments(m) != expectedNargs) {
		return false;
	}
	char *rt = method_copyReturnType(m);
	bool ok = (rt != NULL && rt[0] == expectedRet);
	free(rt);
	return ok;
}

static void
rw_diag_dump_class_methods(const char *clsName)
{
	Class cls = objc_getClass(clsName);
	if (cls == Nil) {
		return;
	}
	unsigned int count = 0u;
	Method *methods = class_copyMethodList(cls, &count);
	if (methods == NULL || count == 0u) {
		free(methods);
		rw_log("redwood_store[appstored]: class_methods cls=%s count=0\n", clsName);
		return;
	}
	NSMutableArray<NSString *> *names = [NSMutableArray arrayWithCapacity:count];
	unsigned int maxLog = (count > 256u) ? 256u : count;
	for (unsigned int i = 0u; i < maxLog; i++) {
		SEL s = method_getName(methods[i]);
		const char *sn = sel_getName(s);
		if (sn != NULL && sn[0] != '\0') {
			[names addObject:[NSString stringWithUTF8String:sn]];
		}
	}
	free(methods);
	[names sortUsingSelector:@selector(compare:)];

	char chunk[320];
	chunk[0] = '\0';
	size_t pos = 0u;
	unsigned int part = 0u;
	for (NSString *ns in names) {
		const char *sn = ns.UTF8String;
		if (sn == NULL) continue;
		size_t sl = strlen(sn);
		if (pos > 0u && pos + sl + 2u >= sizeof(chunk)) {
			rw_log("redwood_store[appstored]: class_methods cls=%s part=%u total=%u %s\n",
			    clsName, part++, count, chunk);
			chunk[0] = '\0';
			pos = 0u;
		}
		if (sl + 1u < sizeof(chunk)) {
			if (pos > 0u) {
				chunk[pos++] = ' ';
			}
			memcpy(chunk + pos, sn, sl);
			pos += sl;
			chunk[pos] = '\0';
		}
	}
	if (pos > 0u) {
		rw_log("redwood_store[appstored]: class_methods cls=%s part=%u total=%u %s\n",
		    clsName, part, count, chunk);
	}
}

static void (*orig_ppt_dialog_diag)(id, SEL, id, id, id, id);
static void
hook_ppt_dialog_diag(id self, SEL _cmd, id req, id purchase, id queue, id completion)
{
	char dsum[160];
	rw_diag_dialog_summary(req, dsum, sizeof(dsum));
	rw_log("redwood_store[appstored]: PerformPurchaseTask handleDialog START %s\n", dsum);
	id passComp = completion;
	if (completion != nil) {
		void (^origC)(id, id) = [(void (^)(id, id))completion copy];
		void (^wrapped)(id, id) = ^(id res, id err) {
			char selBuf[48] = "none";
			char errBuf[88];
			rw_diag_err_brief(err, errBuf, sizeof(errBuf));
			if (res != nil && [res respondsToSelector:sel_registerName("selectedActionIdentifier")]) {
				id sid = ((id (*)(id, SEL))objc_msgSend)(res, sel_registerName("selectedActionIdentifier"));
				if ([sid isKindOfClass:[NSString class]]) {
					rw_auth_sanitize_diag_str([(NSString *)sid UTF8String], selBuf, sizeof(selBuf), false);
				}
			}
			rw_log("redwood_store[appstored]: PerformPurchaseTask handleDialog DONE res=%d sel=%.48s err=%s\n",
			    res != nil ? 1 : 0, selBuf, errBuf);
			origC(res, err);
		};
		passComp = [wrapped copy];
	}
	void (*origFn)(id, SEL, id, id, id, id) = __atomic_load_n(&orig_ppt_dialog_diag, __ATOMIC_ACQUIRE);
	if (origFn != NULL) {
		origFn(self, _cmd, req, purchase, queue, passComp);
	}
}

static void (*orig_ppt_auth_diag)(id, SEL, id, id, id, id);
static void
hook_ppt_auth_diag(id self, SEL _cmd, id req, id purchase, id queue, id completion)
{
	rw_log("redwood_store[appstored]: PerformPurchaseTask handleAuth START req=%d\n", req != nil ? 1 : 0);
	id passComp = completion;
	if (completion != nil) {
		void (^origC)(id, id) = [(void (^)(id, id))completion copy];
		void (^wrapped)(id, id) = ^(id res, id err) {
			char errBuf[88];
			rw_diag_err_brief(err, errBuf, sizeof(errBuf));
			rw_log("redwood_store[appstored]: PerformPurchaseTask handleAuth DONE res=%d err=%s\n",
			    res != nil ? 1 : 0, errBuf);
			origC(res, err);
		};
		passComp = [wrapped copy];
	}
	void (*origFn)(id, SEL, id, id, id, id) = __atomic_load_n(&orig_ppt_auth_diag, __ATOMIC_ACQUIRE);
	if (origFn != NULL) {
		origFn(self, _cmd, req, purchase, queue, passComp);
	}
}

static void (*orig_ppt_eng_diag)(id, SEL, id, id, id, id);
static void
hook_ppt_eng_diag(id self, SEL _cmd, id req, id purchase, id queue, id completion)
{
	char hostBuf[64] = "none";
	char pathBuf[80] = "none";
	if (req != nil && [req respondsToSelector:sel_registerName("URL")]) {
		NSURL *u = ((NSURL *(*)(id, SEL))objc_msgSend)(req, sel_registerName("URL"));
		if ([u isKindOfClass:[NSURL class]]) {
			if (u.host.length > 0) rw_auth_sanitize_diag_str(u.host.UTF8String, hostBuf, sizeof(hostBuf), false);
			if (u.path.length > 0) rw_auth_sanitize_diag_str(u.path.UTF8String, pathBuf, sizeof(pathBuf), false);
		}
	}
	rw_log("redwood_store[appstored]: PerformPurchaseTask handleEngagement START host=%.64s path=%.80s\n",
	    hostBuf, pathBuf);
	id passComp = completion;
	if (completion != nil) {
		void (^origC)(id, id) = [(void (^)(id, id))completion copy];
		void (^wrapped)(id, id) = ^(id res, id err) {
			char errBuf[88];
			rw_diag_err_brief(err, errBuf, sizeof(errBuf));
			rw_log("redwood_store[appstored]: PerformPurchaseTask handleEngagement DONE res=%d err=%s\n",
			    res != nil ? 1 : 0, errBuf);
			origC(res, err);
		};
		passComp = [wrapped copy];
	}
	void (*origFn)(id, SEL, id, id, id, id) = __atomic_load_n(&orig_ppt_eng_diag, __ATOMIC_ACQUIRE);
	if (origFn != NULL) {
		origFn(self, _cmd, req, purchase, queue, passComp);
	}
}

static void (*orig_ppt_auth_dlg_diag)(id, SEL, id, id, id);
static void
hook_ppt_auth_dlg_diag(id self, SEL _cmd, id task, id req, id completion)
{
	char dsum[160];
	rw_diag_dialog_summary(req, dsum, sizeof(dsum));
	rw_log("redwood_store[appstored]: PerformPurchaseTask authDialog START %s\n", dsum);
	id passComp = completion;
	if (completion != nil) {
		void (^origC)(id, id) = [(void (^)(id, id))completion copy];
		void (^wrapped)(id, id) = ^(id res, id err) {
			char selBuf[48] = "none";
			char errBuf[88];
			rw_diag_err_brief(err, errBuf, sizeof(errBuf));
			if (res != nil && [res respondsToSelector:sel_registerName("selectedActionIdentifier")]) {
				id sid = ((id (*)(id, SEL))objc_msgSend)(res, sel_registerName("selectedActionIdentifier"));
				if ([sid isKindOfClass:[NSString class]]) {
					rw_auth_sanitize_diag_str([(NSString *)sid UTF8String], selBuf, sizeof(selBuf), false);
				}
			}
			rw_log("redwood_store[appstored]: PerformPurchaseTask authDialog DONE res=%d sel=%.48s err=%s\n",
			    res != nil ? 1 : 0, selBuf, errBuf);
			origC(res, err);
		};
		passComp = [wrapped copy];
	}
	void (*origFn)(id, SEL, id, id, id) = __atomic_load_n(&orig_ppt_auth_dlg_diag, __ATOMIC_ACQUIRE);
	if (origFn != NULL) {
		origFn(self, _cmd, task, req, passComp);
	}
}

static id (*orig_ams_purchase_perform_diag)(id, SEL);
static id
hook_ams_purchase_perform_diag(id self, SEL _cmd)
{
	id (*origFn)(id, SEL) = __atomic_load_n(&orig_ams_purchase_perform_diag, __ATOMIC_ACQUIRE);
	if (origFn == NULL) {
		return nil;
	}
	id prom = origFn(self, _cmd);
	if (prom != nil && [prom respondsToSelector:sel_registerName("addFinishBlock:")]) {
		void (^fin)(id, id) = ^(id res, id err) {
			char errBuf[88];
			rw_diag_err_brief(err, errBuf, sizeof(errBuf));
			size_t kCnt = 0u;
			NSString *keysCsv = nil;
			unsigned long songCnt = 0UL;
			if (res != nil && [res respondsToSelector:sel_registerName("responseDictionary")]) {
				id rd = ((id (*)(id, SEL))objc_msgSend)(res, sel_registerName("responseDictionary"));
				if ([rd isKindOfClass:[NSDictionary class]]) {
					NSDictionary *dict = (NSDictionary *)rd;
					keysCsv = rw_diag_collect_key_csv([dict allKeys], 448u, &kCnt);
					id sl = dict[@"songList"];
					if ([sl isKindOfClass:[NSArray class]]) {
						songCnt = (unsigned long)[(NSArray *)sl count];
					}
				}
			}
			rw_log("redwood_store[appstored]: AMSPurchaseTask performPurchase DONE res=%d err=%s songs=%lu keys_cnt=%lu keys=%.420s\n",
			    res != nil ? 1 : 0, errBuf, songCnt, (unsigned long)kCnt,
			    keysCsv.UTF8String ?: "none");
		};
		((void (*)(id, SEL, id))objc_msgSend)(prom, sel_registerName("addFinishBlock:"), fin);
	}
	return prom;
}

static void __attribute__((unused))
rw_diag_check_class_selectors(const char *clsName, const char *const *sels, size_t nSels)
{
	Class cls = objc_getClass(clsName);
	if (cls == Nil) {
		rw_log("redwood_store[appstored]: class_probe cls=%s present=0\n", clsName);
		return;
	}
	char buf[320];
	buf[0] = '\0';
	size_t pos = 0u;
	for (size_t i = 0u; i < nSels; i++) {
		Method mi = class_getInstanceMethod(cls, sel_registerName(sels[i]));
		Method mc = class_getClassMethod(cls, sel_registerName(sels[i]));
		int has = (mi != NULL) ? 1 : ((mc != NULL) ? 2 : 0);
		int n = snprintf(buf + pos, sizeof(buf) - pos, "%s%s=%d", pos > 0u ? " " : "", sels[i], has);
		if (n > 0 && pos + (size_t)n < sizeof(buf)) {
			pos += (size_t)n;
		}
	}
	rw_log("redwood_store[appstored]: class_probe cls=%s present=1 %s\n", clsName, buf);
}

static void
rw_diag_err_full(id err, char *out, size_t cap)
{
	if (out == NULL || cap == 0u) return;
	strlcpy(out, "none:0", cap);
	if (![err isKindOfClass:[NSError class]]) return;
	NSError *ne = (NSError *)err;
	char dom[48] = "none", desc[80] = "none", ueDom[48] = "none", ueDesc[64] = "none";
	long ueCode = 0L;
	if (ne.domain.length > 0) rw_auth_sanitize_diag_str(ne.domain.UTF8String, dom, sizeof(dom), false);
	NSString *ds = ne.localizedFailureReason ?: ne.localizedDescription;
	if (ds.length > 0) rw_auth_sanitize_diag_str(ds.UTF8String, desc, sizeof(desc), true);
	id ue = ne.userInfo[NSUnderlyingErrorKey];
	if ([ue isKindOfClass:[NSError class]]) {
		NSError *une = (NSError *)ue;
		if (une.domain.length > 0) rw_auth_sanitize_diag_str(une.domain.UTF8String, ueDom, sizeof(ueDom), false);
		ueCode = (long)une.code;
		NSString *uds = une.localizedFailureReason ?: une.localizedDescription;
		if (uds.length > 0) rw_auth_sanitize_diag_str(uds.UTF8String, ueDesc, sizeof(ueDesc), true);
		snprintf(out, cap, "%s:%ld(%s) ue=%s:%ld(%s)", dom, (long)ne.code, desc, ueDom, ueCode, ueDesc);
		return;
	}
	snprintf(out, cap, "%s:%ld(%s)", dom, (long)ne.code, desc);
}

static id
rw_diag_task_error(id taskObj)
{
	if (taskObj == nil) return nil;
	if ([taskObj respondsToSelector:sel_registerName("error")]) {
		id e = ((id (*)(id, SEL))objc_msgSend)(taskObj, sel_registerName("error"));
		if (e != nil) return e;
	}
	id iv = rw_get_ivar_obj(taskObj, "_error");
	if (iv != nil) return iv;
	return rw_get_ivar_obj(taskObj, "_purchaseError");
}

static unsigned long
rw_diag_response_item_count(id obj)
{
	if (obj == nil) return 0UL;
	if ([obj isKindOfClass:[NSArray class]]) return (unsigned long)[(NSArray *)obj count];
	if ([obj respondsToSelector:sel_registerName("items")]) {
		id it = ((id (*)(id, SEL))objc_msgSend)(obj, sel_registerName("items"));
		if ([it isKindOfClass:[NSArray class]]) return (unsigned long)[(NSArray *)it count];
	}
	id itIv = rw_get_ivar_obj(obj, "_items");
	if ([itIv isKindOfClass:[NSArray class]]) return (unsigned long)[(NSArray *)itIv count];
	if ([obj respondsToSelector:sel_registerName("responseDictionary")]) {
		id rd = ((id (*)(id, SEL))objc_msgSend)(obj, sel_registerName("responseDictionary"));
		if ([rd isKindOfClass:[NSDictionary class]] && [rd[@"songList"] isKindOfClass:[NSArray class]]) {
			return (unsigned long)[(NSArray *)rd[@"songList"] count];
		}
	}
	return 0UL;
}

/* L2: PerformPurchaseTask -mainWithCompletionHandler: / -main, FailPurchaseTask -main, PurchaseImportTask -main */
static void (*orig_ppt_main_comp)(id, SEL, id);
static void
hook_ppt_main_comp(id self, SEL _cmd, id completion)
{
	rw_log("redwood_store[appstored]: PerformPurchaseTask mainWithCompletionHandler START\n");
	id passComp = completion;
	if (completion != nil) {
		void (^origC)(id) = [(void (^)(id))completion copy];
		id selfRef = self;
		void (^wrapped)(id) = ^(id err) {
			char errBuf[192], selfErrBuf[192];
			rw_diag_err_full(err, errBuf, sizeof(errBuf));
			rw_diag_err_full(rw_diag_task_error(selfRef), selfErrBuf, sizeof(selfErrBuf));
			id resp = rw_get_ivar_obj(selfRef, "_purchaseResponse") ?: rw_get_ivar_obj(selfRef, "_response") ?: rw_get_ivar_obj(selfRef, "_storeItemResponse");
			if (resp == nil && [selfRef respondsToSelector:sel_registerName("response")]) {
				resp = ((id (*)(id, SEL))objc_msgSend)(selfRef, sel_registerName("response"));
			}
			unsigned long itemCnt = rw_diag_response_item_count(resp);
			const char *respCls = resp != nil ? object_getClassName(resp) : "nil";
			rw_log("redwood_store[appstored]: PerformPurchaseTask mainWithCompletionHandler DONE err=%.160s self_err=%.160s resp=%s items=%lu\n",
			    errBuf, selfErrBuf, respCls, itemCnt);
			origC(err);
		};
		passComp = [wrapped copy];
	}
	void (*origFn)(id, SEL, id) = __atomic_load_n(&orig_ppt_main_comp, __ATOMIC_ACQUIRE);
	if (origFn != NULL) origFn(self, _cmd, passComp);
}

static void (*orig_ppt_main)(id, SEL);
static void
hook_ppt_main(id self, SEL _cmd)
{
	rw_log("redwood_store[appstored]: PerformPurchaseTask main START\n");
	void (*origFn)(id, SEL) = __atomic_load_n(&orig_ppt_main, __ATOMIC_ACQUIRE);
	if (origFn != NULL) origFn(self, _cmd);
	char selfErrBuf[192];
	rw_diag_err_full(rw_diag_task_error(self), selfErrBuf, sizeof(selfErrBuf));
	id resp = rw_get_ivar_obj(self, "_purchaseResponse") ?: rw_get_ivar_obj(self, "_response") ?: rw_get_ivar_obj(self, "_storeItemResponse");
	unsigned long itemCnt = rw_diag_response_item_count(resp);
	rw_log("redwood_store[appstored]: PerformPurchaseTask main DONE err=%.160s resp=%s items=%lu\n",
	    selfErrBuf, resp != nil ? object_getClassName(resp) : "nil", itemCnt);
}

static void (*orig_fail_purchase_main)(id, SEL);
static void
hook_fail_purchase_main(id self, SEL _cmd)
{
	char errBuf[192];
	rw_diag_err_full(rw_diag_task_error(self), errBuf, sizeof(errBuf));
	rw_log("redwood_store[appstored]: FailPurchaseTask main err=%.160s\n", errBuf);
	void (*origFn)(id, SEL) = __atomic_load_n(&orig_fail_purchase_main, __ATOMIC_ACQUIRE);
	if (origFn != NULL) origFn(self, _cmd);
}

static void (*orig_import_purchase_main)(id, SEL);
static void
hook_import_purchase_main(id self, SEL _cmd)
{
	id items = rw_get_ivar_obj(self, "_storeItems") ?: rw_get_ivar_obj(self, "_items");
	unsigned long cnt = [items isKindOfClass:[NSArray class]] ? (unsigned long)[(NSArray *)items count] : 0UL;
	rw_log("redwood_store[appstored]: PurchaseImportTask main START items=%lu\n", cnt);
	void (*origFn)(id, SEL) = __atomic_load_n(&orig_import_purchase_main, __ATOMIC_ACQUIRE);
	if (origFn != NULL) origFn(self, _cmd);
	char errBuf[192];
	rw_diag_err_full(rw_diag_task_error(self), errBuf, sizeof(errBuf));
	rw_log("redwood_store[appstored]: PurchaseImportTask main DONE items=%lu err=%.160s\n", cnt, errBuf);
}

/* L3-L6: Strict ABI-checked diagnostics, deep object reflection, backtrace, and error origin trap */
static bool
rw_diag_method_sig_args_ok(Class cls, const char *selName, bool isClassMethod, char retPat, const char *argPats)
{
	if (cls == Nil || selName == NULL || argPats == NULL) return false;
	SEL s = sel_registerName(selName);
	Method m = isClassMethod ? class_getClassMethod(cls, s) : class_getInstanceMethod(cls, s);
	if (m == NULL) return false;
	size_t nExtra = strlen(argPats);
	if (method_getNumberOfArguments(m) != (unsigned)(2u + nExtra)) return false;
	char *rt = method_copyReturnType(m);
	bool ok = (rt != NULL && rw_objc_type_matches_pat(rt, retPat));
	free(rt);
	if (!ok) return false;
	for (size_t i = 0u; i < nExtra; i++) {
		char *at = method_copyArgumentType(m, (unsigned)(2u + i));
		bool aok = (at != NULL && rw_objc_type_matches_pat(at, argPats[i]));
		free(at);
		if (!aok) return false;
	}
	return true;
}

static void
rw_diag_format_backtrace(char *out, size_t cap, int skipFrames, int maxFrames)
{
	if (out == NULL || cap == 0u) return;
	strlcpy(out, "none", cap);
#if defined(__has_include) && __has_include(<execinfo.h>)
	void *frames[16];
	int want = skipFrames + maxFrames;
	if (want > 16) want = 16;
	int got = backtrace(frames, want);
	if (got <= skipFrames) return;
	size_t pos = 0u;
	out[0] = '\0';
	for (int i = skipFrames; i < got && pos + 24u < cap; i++) {
		Dl_info info;
		memset(&info, 0, sizeof(info));
		int n = 0;
		if (dladdr(frames[i], &info) != 0 && info.dli_fname != NULL) {
			const char *base = strrchr(info.dli_fname, '/');
			base = (base != NULL && base[1] != '\0') ? (base + 1) : info.dli_fname;
			uintptr_t off = (uintptr_t)frames[i] - (uintptr_t)info.dli_fbase;
			if (info.dli_sname != NULL && info.dli_sname[0] != '\0' && info.dli_saddr != NULL) {
				uintptr_t soff = (uintptr_t)frames[i] - (uintptr_t)info.dli_saddr;
				n = snprintf(out + pos, cap - pos, "%s%.20s:%.36s+0x%lx",
				    pos > 0u ? " <- " : "", base, info.dli_sname, (unsigned long)soff);
			} else {
				n = snprintf(out + pos, cap - pos, "%s%.24s+0x%lx",
				    pos > 0u ? " <- " : "", base, (unsigned long)off);
			}
		} else {
			n = snprintf(out + pos, cap - pos, "%s%p", pos > 0u ? " <- " : "", frames[i]);
		}
		if (n > 0 && pos + (size_t)n < cap) pos += (size_t)n;
	}
#else
	(void)skipFrames;
	(void)maxFrames;
#endif
}

static void
rw_diag_dump_class_methods_typed(const char *clsName)
{
	Class cls = objc_getClass(clsName);
	if (cls == Nil) {
		rw_log("redwood_store[appstored]: typed_methods cls=%s present=0\n", clsName);
		return;
	}
	unsigned int count = 0u;
	Method *methods = class_copyMethodList(cls, &count);
	if (methods == NULL || count == 0u) {
		free(methods);
		rw_log("redwood_store[appstored]: typed_methods cls=%s count=0\n", clsName);
		return;
	}
	char chunk[360];
	chunk[0] = '\0';
	size_t pos = 0u;
	unsigned int part = 0u;
	unsigned int limit = (count > 160u) ? 160u : count;
	for (unsigned int i = 0u; i < limit; i++) {
		const char *sn = sel_getName(method_getName(methods[i]));
		const char *enc = method_getTypeEncoding(methods[i]);
		if (sn == NULL) continue;
		char item[112];
		snprintf(item, sizeof(item), "%.72s[%.32s]", sn, enc != NULL ? enc : "?");
		size_t il = strlen(item);
		if (pos > 0u && pos + il + 2u >= sizeof(chunk)) {
			rw_log("redwood_store[appstored]: typed_methods cls=%s part=%u total=%u %s\n",
			    clsName, part++, count, chunk);
			chunk[0] = '\0';
			pos = 0u;
		}
		int n = snprintf(chunk + pos, sizeof(chunk) - pos, "%s%s", pos > 0u ? " " : "", item);
		if (n > 0 && pos + (size_t)n < sizeof(chunk)) pos += (size_t)n;
	}
	free(methods);
	if (pos > 0u) {
		rw_log("redwood_store[appstored]: typed_methods cls=%s part=%u total=%u %s\n",
		    clsName, part, count, chunk);
	}
}

static bool
rw_diag_class_matches_interesting_prefix(const char *name)
{
	if (name == NULL) return false;
	static const char *const kPrefixes[] = {
		"AppInstall", "AppScheduler", "AssetSession", "AssetPromise", "AssetTask",
		"PurchaseImport", "PerformPurchase", "FailPurchase", "StoreItem",
		"IXAppInstall", "IXInitiating", "IXPromised", "IXDataPromise",
		"_TtC9appstored"
	};
	for (size_t i = 0u; i < sizeof(kPrefixes) / sizeof(kPrefixes[0]); i++) {
		if (strncmp(name, kPrefixes[i], strlen(kPrefixes[i])) == 0) {
			if (strncmp(name, "_TtC9appstored", 14u) == 0) {
				if (strstr(name, "Install") == NULL && strstr(name, "Purchase") == NULL &&
				    strstr(name, "Download") == NULL && strstr(name, "Asset") == NULL &&
				    strstr(name, "Queue") == NULL && strstr(name, "Coordinator") == NULL) {
					return false;
				}
			}
			return true;
		}
	}
	return false;
}

static void
rw_diag_discover_appstored_classes(void)
{
	unsigned int numCls = 0u;
	Class *classes = objc_copyClassList(&numCls);
	if (classes == NULL || numCls == 0u) {
		free(classes);
		return;
	}
	char chunk[360];
	chunk[0] = '\0';
	size_t pos = 0u;
	unsigned int part = 0u;
	unsigned int matched = 0u;
	for (unsigned int i = 0u; i < numCls && matched < 120u; i++) {
		const char *cn = class_getName(classes[i]);
		if (!rw_diag_class_matches_interesting_prefix(cn)) continue;
		matched++;
		size_t cl = strlen(cn);
		if (pos > 0u && pos + cl + 2u >= sizeof(chunk)) {
			rw_log("redwood_store[appstored]: discovered_classes part=%u %s\n", part++, chunk);
			chunk[0] = '\0';
			pos = 0u;
		}
		int n = snprintf(chunk + pos, sizeof(chunk) - pos, "%s%.64s", pos > 0u ? " " : "", cn);
		if (n > 0 && pos + (size_t)n < sizeof(chunk)) pos += (size_t)n;
	}
	free(classes);
	if (pos > 0u) {
		rw_log("redwood_store[appstored]: discovered_classes part=%u total=%u %s\n", part, matched, chunk);
	}
}

static bool
rw_diag_key_is_safe_string(const char *k)
{
	if (k == NULL) return false;
	return strstr(k, "bundle") != NULL || strstr(k, "Bundle") != NULL ||
	       strstr(k, "phase") != NULL || strstr(k, "Phase") != NULL ||
	       strstr(k, "state") != NULL || strstr(k, "State") != NULL ||
	       strstr(k, "status") != NULL || strstr(k, "Status") != NULL ||
	       strstr(k, "kind") != NULL || strstr(k, "type") != NULL ||
	       strstr(k, "Type") != NULL || strstr(k, "reason") != NULL ||
	       strstr(k, "Reason") != NULL || strstr(k, "domain") != NULL ||
	       strstr(k, "storefront") != NULL || strstr(k, "variant") != NULL ||
	       strstr(k, "coord") != NULL || strstr(k, "Coord") != NULL ||
	       strstr(k, "external") != NULL || strstr(k, "External") != NULL ||
	       strstr(k, "logKey") != NULL || strstr(k, "LogKey") != NULL ||
	       strstr(k, "evid") != NULL || strstr(k, "item_id") != NULL ||
	       strstr(k, "adam_id") != NULL || strstr(k, "version") != NULL ||
	       strstr(k, "error") != NULL || strstr(k, "Error") != NULL;
}

static void
rw_diag_dump_dict_safe(const char *tag, NSDictionary *dict)
{
	if (![dict isKindOfClass:[NSDictionary class]]) return;
	NSArray *keys = [[dict allKeys] sortedArrayUsingComparator:^NSComparisonResult(id a, id b) {
		return [[a description] compare:[b description]];
	}];
	char buf[448];
	buf[0] = '\0';
	size_t pos = 0u;
	unsigned int part = 0u;
	for (id k in keys) {
		if (![k isKindOfClass:[NSString class]]) continue;
		const char *ks = [(NSString *)k UTF8String];
		if (ks == NULL) continue;
		id val = dict[k];
		char item[140];
		if (val == nil || val == [NSNull null]) {
			snprintf(item, sizeof(item), "%.28s=null", ks);
		} else if ([val isKindOfClass:[NSError class]]) {
			char eb[96];
			rw_diag_err_full(val, eb, sizeof(eb));
			snprintf(item, sizeof(item), "%.28s=err(%.96s)", ks, eb);
		} else if ([val isKindOfClass:[NSNumber class]]) {
			snprintf(item, sizeof(item), "%.28s=%lld", ks, (long long)[(NSNumber *)val longLongValue]);
		} else if ([val isKindOfClass:[NSData class]]) {
			snprintf(item, sizeof(item), "%.28s=data(%lu)", ks, (unsigned long)[(NSData *)val length]);
		} else if ([val isKindOfClass:[NSURL class]]) {
			NSURL *u = (NSURL *)val;
			char hb[48] = "none";
			if (u.host.length > 0) rw_auth_sanitize_diag_str(u.host.UTF8String, hb, sizeof(hb), false);
			snprintf(item, sizeof(item), "%.28s=url(%.48s)", ks, hb);
		} else if ([val isKindOfClass:[NSUUID class]]) {
			snprintf(item, sizeof(item), "%.28s=uuid(%.36s)", ks, [[(NSUUID *)val UUIDString] UTF8String] ?: "?");
		} else if ([val isKindOfClass:[NSString class]]) {
			if (rw_diag_key_is_safe_string(ks)) {
				char sb[56] = "none";
				rw_auth_sanitize_diag_str([(NSString *)val UTF8String], sb, sizeof(sb), false);
				snprintf(item, sizeof(item), "%.28s=%.56s", ks, sb);
			} else {
				snprintf(item, sizeof(item), "%.28s=str(%lu)", ks, (unsigned long)[(NSString *)val length]);
			}
		} else if ([val isKindOfClass:[NSArray class]]) {
			snprintf(item, sizeof(item), "%.28s=arr(%lu)", ks, (unsigned long)[(NSArray *)val count]);
		} else if ([val isKindOfClass:[NSSet class]]) {
			snprintf(item, sizeof(item), "%.28s=set(%lu)", ks, (unsigned long)[(NSSet *)val count]);
		} else if ([val isKindOfClass:[NSDictionary class]]) {
			snprintf(item, sizeof(item), "%.28s=dict(%lu)", ks, (unsigned long)[(NSDictionary *)val count]);
		} else {
			snprintf(item, sizeof(item), "%.28s=%.36s", ks, object_getClassName(val));
		}
		size_t il = strlen(item);
		if (pos > 0u && pos + il + 2u >= sizeof(buf)) {
			rw_log("redwood_store[appstored]: %s dict(p=%u,cnt=%lu): %s\n",
			    tag, part++, (unsigned long)dict.count, buf);
			buf[0] = '\0';
			pos = 0u;
		}
		int n = snprintf(buf + pos, sizeof(buf) - pos, "%s%s", pos > 0u ? " " : "", item);
		if (n > 0 && pos + (size_t)n < sizeof(buf)) pos += (size_t)n;
	}
	if (pos > 0u) {
		rw_log("redwood_store[appstored]: %s dict(p=%u,cnt=%lu): %s\n",
		    tag, part, (unsigned long)dict.count, buf);
	}
}

static void
rw_diag_log_object_ivars_nopii(const char *tag, id obj)
{
	if (obj == nil) return;
	char buf[448];
	buf[0] = '\0';
	size_t pos = 0u;
	unsigned int totalCnt = 0u;
	unsigned int part = 0u;
	Class cur = [obj class];
	int depth = 0;
	while (cur != Nil && cur != [NSObject class] && depth < 4) {
		unsigned int cnt = 0u;
		Ivar *ivars = class_copyIvarList(cur, &cnt);
		if (ivars != NULL) {
			totalCnt += cnt;
			for (unsigned int i = 0u; i < cnt; i++) {
				const char *name = ivar_getName(ivars[i]);
				const char *enc = ivar_getTypeEncoding(ivars[i]);
				if (name == NULL || enc == NULL) continue;
				ptrdiff_t off = ivar_getOffset(ivars[i]);
				if (off <= 0) continue;
				const uint8_t *base = (const uint8_t *)(__bridge const void *)obj;
				char item[140];
				if (enc[0] == '@') {
					id val = object_getIvar(obj, ivars[i]);
					if (val == nil) {
						snprintf(item, sizeof(item), "%.28s=nil", name);
					} else if ([val isKindOfClass:[NSError class]]) {
						char eb[96];
						rw_diag_err_full(val, eb, sizeof(eb));
						snprintf(item, sizeof(item), "%.28s=err(%.96s)", name, eb);
					} else if ([val isKindOfClass:[NSNumber class]]) {
						snprintf(item, sizeof(item), "%.28s=%lld", name,
						    (long long)[(NSNumber *)val longLongValue]);
					} else if ([val isKindOfClass:[NSUUID class]]) {
						snprintf(item, sizeof(item), "%.28s=uuid(%.36s)", name,
						    [[(NSUUID *)val UUIDString] UTF8String] ?: "?");
					} else if ([val isKindOfClass:[NSURL class]]) {
						NSURL *u = (NSURL *)val;
						char hb[48] = "none";
						if (u.host.length > 0) rw_auth_sanitize_diag_str(u.host.UTF8String, hb, sizeof(hb), false);
						snprintf(item, sizeof(item), "%.28s=url(%.48s)", name, hb);
					} else if ([val isKindOfClass:[NSData class]]) {
						snprintf(item, sizeof(item), "%.28s=data(%lu)", name,
						    (unsigned long)[(NSData *)val length]);
					} else if ([val isKindOfClass:[NSString class]]) {
						if (rw_diag_key_is_safe_string(name)) {
							char sb[56] = "none";
							rw_auth_sanitize_diag_str([(NSString *)val UTF8String], sb, sizeof(sb), false);
							snprintf(item, sizeof(item), "%.28s=%.56s", name, sb);
						} else {
							snprintf(item, sizeof(item), "%.28s=str(%lu)", name,
							    (unsigned long)[(NSString *)val length]);
						}
					} else if ([val isKindOfClass:[NSArray class]]) {
						snprintf(item, sizeof(item), "%.28s=arr(%lu)", name,
						    (unsigned long)[(NSArray *)val count]);
					} else if ([val isKindOfClass:[NSSet class]]) {
						snprintf(item, sizeof(item), "%.28s=set(%lu)", name,
						    (unsigned long)[(NSSet *)val count]);
					} else if ([val isKindOfClass:[NSOrderedSet class]]) {
						snprintf(item, sizeof(item), "%.28s=oset(%lu)", name,
						    (unsigned long)[(NSOrderedSet *)val count]);
					} else if ([val isKindOfClass:[NSDictionary class]]) {
						snprintf(item, sizeof(item), "%.28s=dict(%lu)", name,
						    (unsigned long)[(NSDictionary *)val count]);
					} else {
						snprintf(item, sizeof(item), "%.28s=%.36s", name,
						    object_getClassName(val));
					}
				} else if (enc[0] == 'B' || enc[0] == 'c') {
					unsigned char b = 0u;
					memcpy(&b, base + off, sizeof(b));
					snprintf(item, sizeof(item), "%.28s=%u", name, (unsigned)b);
				} else if (enc[0] == 'q' || enc[0] == 'l') {
					long long v = 0LL;
					memcpy(&v, base + off, sizeof(v));
					snprintf(item, sizeof(item), "%.28s=%lld", name, v);
				} else if (enc[0] == 'Q' || enc[0] == 'L') {
					unsigned long long v = 0ULL;
					memcpy(&v, base + off, sizeof(v));
					snprintf(item, sizeof(item), "%.28s=%llu", name, v);
				} else if (enc[0] == 'i' || enc[0] == 'I') {
					int v = 0;
					memcpy(&v, base + off, sizeof(v));
					snprintf(item, sizeof(item), "%.28s=%d", name, v);
				} else {
					snprintf(item, sizeof(item), "%.28s:(%.8s)", name, enc);
				}
				size_t il = strlen(item);
				if (pos > 0u && pos + il + 2u >= sizeof(buf)) {
					rw_log("redwood_store[appstored]: %s ivars(p=%u): %s\n", tag, part++, buf);
					buf[0] = '\0';
					pos = 0u;
				}
				int n = snprintf(buf + pos, sizeof(buf) - pos, "%s%s", pos > 0u ? " " : "", item);
				if (n > 0 && pos + (size_t)n < sizeof(buf)) pos += (size_t)n;
			}
			free(ivars);
		}
		cur = class_getSuperclass(cur);
		depth++;
	}
	if (pos > 0u || totalCnt == 0u) {
		rw_log("redwood_store[appstored]: %s ivars(p=%u,cnt=%u): %s\n",
		    tag, part, totalCnt, pos > 0u ? buf : "none");
	}
}

static void
rw_diag_dump_coordinator_brief(const char *tag, id coord)
{
	if (coord == nil) return;
	char bid[64] = "none", uid[48] = "none";
	int isComp = -1, hasAsset = -1, hasPh = -1, hasOpts = -1;
	if ([coord respondsToSelector:sel_registerName("bundleID")]) {
		id b = ((id (*)(id, SEL))objc_msgSend)(coord, sel_registerName("bundleID"));
		if ([b isKindOfClass:[NSString class]]) {
			rw_auth_sanitize_diag_str([(NSString *)b UTF8String], bid, sizeof(bid), false);
		}
	}
	if ([coord respondsToSelector:sel_registerName("uniqueIdentifier")]) {
		id u = ((id (*)(id, SEL))objc_msgSend)(coord, sel_registerName("uniqueIdentifier"));
		if ([u isKindOfClass:[NSUUID class]]) {
			strlcpy(uid, [[(NSUUID *)u UUIDString] UTF8String] ?: "none", sizeof(uid));
		}
	}
	if ([coord respondsToSelector:sel_registerName("isComplete")]) {
		isComp = ((BOOL (*)(id, SEL))objc_msgSend)(coord, sel_registerName("isComplete")) ? 1 : 0;
	}
	if ([coord respondsToSelector:sel_registerName("hasAppAssetPromise")]) {
		hasAsset = ((BOOL (*)(id, SEL))objc_msgSend)(coord, sel_registerName("hasAppAssetPromise")) ? 1 : 0;
	}
	if ([coord respondsToSelector:sel_registerName("hasPlaceholderPromise")]) {
		hasPh = ((BOOL (*)(id, SEL))objc_msgSend)(coord, sel_registerName("hasPlaceholderPromise")) ? 1 : 0;
	}
	if ([coord respondsToSelector:sel_registerName("hasInstallOptions")]) {
		hasOpts = ((BOOL (*)(id, SEL))objc_msgSend)(coord, sel_registerName("hasInstallOptions")) ? 1 : 0;
	}
	int isPaused = -1;
	unsigned long long cState = 0ULL;
	int hasCState = 0;
	char errBuf[128] = "none:0";
	if ([coord respondsToSelector:sel_registerName("isPaused")]) {
		isPaused = ((BOOL (*)(id, SEL))objc_msgSend)(coord, sel_registerName("isPaused")) ? 1 : 0;
	}
	if ([coord respondsToSelector:sel_registerName("error")]) {
		id ce = ((id (*)(id, SEL))objc_msgSend)(coord, sel_registerName("error"));
		if (ce != nil) rw_diag_err_full(ce, errBuf, sizeof(errBuf));
	}
	if ([coord respondsToSelector:sel_registerName("coordinationState")]) {
		cState = ((unsigned long long (*)(id, SEL))objc_msgSend)(coord, sel_registerName("coordinationState"));
		hasCState = 1;
	}
	rw_log("redwood_store[appstored]: %s coord cls=%s bid=%.60s uid=%.40s comp=%d asset=%d ph=%d opts=%d paused=%d cstate=%lld(%d) err=%.110s\n",
	    tag, object_getClassName(coord), bid, uid, isComp, hasAsset, hasPh, hasOpts,
	    isPaused, (long long)cState, hasCState, errBuf);
	if (hasAsset == 1 && [coord respondsToSelector:sel_registerName("appAssetPromiseWithError:")]) {
		NSError *pe = nil;
		id prom = ((id (*)(id, SEL, NSError *__autoreleasing *))objc_msgSend)(
		    coord, sel_registerName("appAssetPromiseWithError:"), &pe);
		int pComp = -1;
		double pPct = -1.0;
		char pErr[112] = "none:0";
		if (prom != nil) {
			if ([prom respondsToSelector:sel_registerName("isComplete")]) {
				pComp = ((BOOL (*)(id, SEL))objc_msgSend)(prom, sel_registerName("isComplete")) ? 1 : 0;
			}
			if ([prom respondsToSelector:sel_registerName("percentComplete")]) {
				pPct = ((double (*)(id, SEL))objc_msgSend)(prom, sel_registerName("percentComplete"));
			}
			if ([prom respondsToSelector:sel_registerName("error")]) {
				id pe2 = ((id (*)(id, SEL))objc_msgSend)(prom, sel_registerName("error"));
				if (pe2 != nil) rw_diag_err_full(pe2, pErr, sizeof(pErr));
			}
		} else if (pe != nil) {
			rw_diag_err_full(pe, pErr, sizeof(pErr));
		}
		rw_log("redwood_store[appstored]: %s assetPromise cls=%s comp=%d pct=%.3f err=%.96s\n",
		    tag, prom != nil ? object_getClassName(prom) : "nil", pComp, pPct, pErr);
	}
	if (hasPh == 1 && [coord respondsToSelector:sel_registerName("placeholderPromiseWithError:")]) {
		NSError *pe = nil;
		id prom = ((id (*)(id, SEL, NSError *__autoreleasing *))objc_msgSend)(
		    coord, sel_registerName("placeholderPromiseWithError:"), &pe);
		int pComp = -1;
		char pErr[112] = "none:0";
		if (prom != nil) {
			if ([prom respondsToSelector:sel_registerName("isComplete")]) {
				pComp = ((BOOL (*)(id, SEL))objc_msgSend)(prom, sel_registerName("isComplete")) ? 1 : 0;
			}
			if ([prom respondsToSelector:sel_registerName("error")]) {
				id pe2 = ((id (*)(id, SEL))objc_msgSend)(prom, sel_registerName("error"));
				if (pe2 != nil) rw_diag_err_full(pe2, pErr, sizeof(pErr));
			}
		} else if (pe != nil) {
			rw_diag_err_full(pe, pErr, sizeof(pErr));
		}
		rw_log("redwood_store[appstored]: %s placeholderPromise cls=%s comp=%d err=%.96s\n",
		    tag, prom != nil ? object_getClassName(prom) : "nil", pComp, pErr);
	}
}

static void
rw_diag_dump_op_queue(const char *tag, id queueObj)
{
	if (queueObj == nil) return;
	id oq = rw_get_ivar_obj(queueObj, "_operationQueue");
	if (![oq isKindOfClass:[NSOperationQueue class]]) return;
	NSOperationQueue *q = (NSOperationQueue *)oq;
	NSArray<NSOperation *> *ops = [q operations];
	char opsBuf[320];
	opsBuf[0] = '\0';
	size_t pos = 0u;
	NSUInteger n = ops.count;
	for (NSUInteger i = 0u; i < n && i < 6u && pos + 32u < sizeof(opsBuf); i++) {
		NSOperation *op = ops[i];
		int w = snprintf(opsBuf + pos, sizeof(opsBuf) - pos, "%s%.34s[E%dR%dF%dC%d]",
		    pos > 0u ? " " : "",
		    object_getClassName(op),
		    op.isExecuting ? 1 : 0,
		    op.isReady ? 1 : 0,
		    op.isFinished ? 1 : 0,
		    op.isCancelled ? 1 : 0);
		if (w > 0 && pos + (size_t)w < sizeof(opsBuf)) pos += (size_t)w;
	}
	rw_log("redwood_store[appstored]: %s opQ cnt=%lu maxConc=%ld susp=%d ops=[%s]\n",
	    tag, (unsigned long)n, (long)q.maxConcurrentOperationCount,
	    q.isSuspended ? 1 : 0, pos > 0u ? opsBuf : "empty");
}

static void
rw_diag_dump_import_task_deep(id taskObj)
{
	if (taskObj == nil) return;
	id inst = rw_get_ivar_obj(taskObj, "_install");
	id res = rw_get_ivar_obj(taskObj, "_result");
	id coord = rw_get_ivar_obj(taskObj, "_coordinator");
	if (inst != nil) {
		rw_diag_log_object_ivars_nopii("ImportTask._install", inst);
		id pv = rw_get_ivar_obj(inst, "_propertyValues");
		if ([pv isKindOfClass:[NSDictionary class]]) {
			rw_diag_dump_dict_safe("ImportTask._install._pv", (NSDictionary *)pv);
		}
		id pkgs = rw_get_ivar_obj(inst, "_packages");
		if ([pkgs isKindOfClass:[NSArray class]]) {
			NSArray *pa = (NSArray *)pkgs;
			for (NSUInteger i = 0u; i < pa.count && i < 2u; i++) {
				id pk = pa[i];
				rw_diag_log_object_ivars_nopii("ImportTask._pkg", pk);
				id ppv = rw_get_ivar_obj(pk, "_propertyValues");
				if ([ppv isKindOfClass:[NSDictionary class]]) {
					rw_diag_dump_dict_safe("ImportTask._pkg._pv", (NSDictionary *)ppv);
				}
			}
		}
	}
	if (res != nil) {
		rw_diag_log_object_ivars_nopii("ImportTask._result", res);
	}
	if (coord != nil) {
		rw_diag_dump_coordinator_brief("ImportTask._coord", coord);
	}
}

/* L3: 24C101 AppInstallQueue real selectors (strictly ABI-verified for scalar vs object IDs) */
static void (*orig_aiq_start_ids)(id, SEL, id, id);
static void
hook_aiq_start_ids(id self, SEL _cmd, id installIDs, id tx)
{
	unsigned long cnt = 0UL;
	char idBuf[160] = "none";
	size_t pos = 0u;
	if ([installIDs isKindOfClass:[NSArray class]] ||
	    [installIDs isKindOfClass:[NSSet class]] ||
	    [installIDs isKindOfClass:[NSOrderedSet class]]) {
		idBuf[0] = '\0';
		for (id elem in installIDs) {
			cnt++;
			if (cnt <= 4UL && pos + 24u < sizeof(idBuf)) {
				int n = 0;
				if ([elem isKindOfClass:[NSNumber class]]) {
					long long v = [(NSNumber *)elem longLongValue];
					n = snprintf(idBuf + pos, sizeof(idBuf) - pos, "%s0x%llx(%lld)",
					    pos > 0u ? "," : "", (unsigned long long)v, v);
				} else {
					n = snprintf(idBuf + pos, sizeof(idBuf) - pos, "%s%s",
					    pos > 0u ? "," : "", elem != nil ? object_getClassName(elem) : "nil");
				}
				if (n > 0 && pos + (size_t)n < sizeof(idBuf)) pos += (size_t)n;
			}
		}
		if (pos == 0u) strlcpy(idBuf, "empty", sizeof(idBuf));
	} else if (installIDs != nil) {
		cnt = 1UL;
		strlcpy(idBuf, object_getClassName(installIDs), sizeof(idBuf));
	}
	rw_log("redwood_store[appstored]: AppInstallQueue startInstallIDs START cls=%s cnt=%lu ids=[%s] tx=%s\n",
	    installIDs != nil ? object_getClassName(installIDs) : "nil", cnt, idBuf,
	    tx != nil ? object_getClassName(tx) : "nil");
	void (*origFn)(id, SEL, id, id) = __atomic_load_n(&orig_aiq_start_ids, __ATOMIC_ACQUIRE);
	if (origFn != NULL) origFn(self, _cmd, installIDs, tx);
	rw_log("redwood_store[appstored]: AppInstallQueue startInstallIDs DONE cnt=%lu ids=[%s]\n", cnt, idBuf);
	rw_diag_log_object_ivars_nopii("AppInstallQueue", self);
	rw_diag_dump_op_queue("AppInstallQueue.start", self);
}

static void (*orig_aiq_stop_qq)(id, SEL, long long, long long, id);
static void
hook_aiq_stop_qq(id self, SEL _cmd, long long installID, long long reason, id tx)
{
	char bt[320];
	rw_diag_format_backtrace(bt, sizeof(bt), 1, 8);
	rw_log("redwood_store[appstored]: AppInstallQueue stopInstallID(q,q) id=0x%llx(%lld) reason=%lld tx=%s bt=[%s]\n",
	    (unsigned long long)installID, installID, reason,
	    tx != nil ? object_getClassName(tx) : "nil", bt);
	rw_diag_dump_op_queue("AppInstallQueue.stop", self);
	void (*origFn)(id, SEL, long long, long long, id) = __atomic_load_n(&orig_aiq_stop_qq, __ATOMIC_ACQUIRE);
	if (origFn != NULL) origFn(self, _cmd, installID, reason, tx);
}

static void (*orig_aiq_stop_qo)(id, SEL, long long, id, id);
static void
hook_aiq_stop_qo(id self, SEL _cmd, long long installID, id reason, id tx)
{
	char errBuf[160], bt[320];
	rw_diag_err_full(reason, errBuf, sizeof(errBuf));
	rw_diag_format_backtrace(bt, sizeof(bt), 1, 8);
	rw_log("redwood_store[appstored]: AppInstallQueue stopInstallID(q,@) id=0x%llx(%lld) reason_cls=%s err=%.140s tx=%s bt=[%s]\n",
	    (unsigned long long)installID, installID,
	    reason != nil ? object_getClassName(reason) : "nil", errBuf,
	    tx != nil ? object_getClassName(tx) : "nil", bt);
	void (*origFn)(id, SEL, long long, id, id) = __atomic_load_n(&orig_aiq_stop_qo, __ATOMIC_ACQUIRE);
	if (origFn != NULL) origFn(self, _cmd, installID, reason, tx);
}

static void (*orig_aiq_stop_oq)(id, SEL, id, long long, id);
static void
hook_aiq_stop_oq(id self, SEL _cmd, id installID, long long reason, id tx)
{
	char bt[320];
	rw_diag_format_backtrace(bt, sizeof(bt), 1, 8);
	rw_log("redwood_store[appstored]: AppInstallQueue stopInstallID(@,q) cls=%s reason=%lld tx=%s bt=[%s]\n",
	    installID != nil ? object_getClassName(installID) : "nil", reason,
	    tx != nil ? object_getClassName(tx) : "nil", bt);
	void (*origFn)(id, SEL, id, long long, id) = __atomic_load_n(&orig_aiq_stop_oq, __ATOMIC_ACQUIRE);
	if (origFn != NULL) origFn(self, _cmd, installID, reason, tx);
}

static void (*orig_aiq_stop_oo)(id, SEL, id, id, id);
static void
hook_aiq_stop_oo(id self, SEL _cmd, id installID, id reason, id tx)
{
	char errBuf[160], bt[320];
	rw_diag_err_full(reason, errBuf, sizeof(errBuf));
	rw_diag_format_backtrace(bt, sizeof(bt), 1, 8);
	rw_log("redwood_store[appstored]: AppInstallQueue stopInstallID(@,@) cls=%s reason_cls=%s err=%.140s tx=%s bt=[%s]\n",
	    installID != nil ? object_getClassName(installID) : "nil",
	    reason != nil ? object_getClassName(reason) : "nil", errBuf,
	    tx != nil ? object_getClassName(tx) : "nil", bt);
	void (*origFn)(id, SEL, id, id, id) = __atomic_load_n(&orig_aiq_stop_oo, __ATOMIC_ACQUIRE);
	if (origFn != NULL) origFn(self, _cmd, installID, reason, tx);
}

static void (*orig_aiq_finish_q)(id, SEL, long long, id);
static void
hook_aiq_finish_q(id self, SEL _cmd, long long installID, id tx)
{
	char bt[320];
	rw_diag_format_backtrace(bt, sizeof(bt), 1, 8);
	rw_log("redwood_store[appstored]: AppInstallQueue finishInstallID(q) id=0x%llx(%lld) tx=%s bt=[%s]\n",
	    (unsigned long long)installID, installID,
	    tx != nil ? object_getClassName(tx) : "nil", bt);
	void (*origFn)(id, SEL, long long, id) = __atomic_load_n(&orig_aiq_finish_q, __ATOMIC_ACQUIRE);
	if (origFn != NULL) origFn(self, _cmd, installID, tx);
}

static void (*orig_aiq_finish_o)(id, SEL, id, id);
static void
hook_aiq_finish_o(id self, SEL _cmd, id installID, id tx)
{
	char bt[320];
	rw_diag_format_backtrace(bt, sizeof(bt), 1, 8);
	rw_log("redwood_store[appstored]: AppInstallQueue finishInstallID(@) cls=%s tx=%s bt=[%s]\n",
	    installID != nil ? object_getClassName(installID) : "nil",
	    tx != nil ? object_getClassName(tx) : "nil", bt);
	void (*origFn)(id, SEL, id, id) = __atomic_load_n(&orig_aiq_finish_o, __ATOMIC_ACQUIRE);
	if (origFn != NULL) origFn(self, _cmd, installID, tx);
}

static void (*orig_aiq_start_pp_q)(id, SEL, long long, id);
static void
hook_aiq_start_pp_q(id self, SEL _cmd, long long installID, id tx)
{
	rw_log("redwood_store[appstored]: AppInstallQueue startPostProcessing(q) id=0x%llx(%lld) tx=%s\n",
	    (unsigned long long)installID, installID, tx != nil ? object_getClassName(tx) : "nil");
	void (*origFn)(id, SEL, long long, id) = __atomic_load_n(&orig_aiq_start_pp_q, __ATOMIC_ACQUIRE);
	if (origFn != NULL) origFn(self, _cmd, installID, tx);
}

static void (*orig_aiq_finish_pp_q)(id, SEL, long long, id);
static void
hook_aiq_finish_pp_q(id self, SEL _cmd, long long installID, id tx)
{
	rw_log("redwood_store[appstored]: AppInstallQueue finishPostProcessing(q) id=0x%llx(%lld) tx=%s\n",
	    (unsigned long long)installID, installID, tx != nil ? object_getClassName(tx) : "nil");
	void (*origFn)(id, SEL, long long, id) = __atomic_load_n(&orig_aiq_finish_pp_q, __ATOMIC_ACQUIRE);
	if (origFn != NULL) origFn(self, _cmd, installID, tx);
}

static void (*orig_aiq_promise_consumer_q)(id, SEL, id, id, long long);
static void
hook_aiq_promise_consumer_q(id self, SEL _cmd, id consumer, id promise, long long ref)
{
	rw_log("redwood_store[appstored]: AppInstallQueue willBeginUsingPromise consumer=%s promise=%s ref=%lld\n",
	    consumer != nil ? object_getClassName(consumer) : "nil",
	    promise != nil ? object_getClassName(promise) : "nil", ref);
	void (*origFn)(id, SEL, id, id, long long) = __atomic_load_n(&orig_aiq_promise_consumer_q, __ATOMIC_ACQUIRE);
	if (origFn != NULL) origFn(self, _cmd, consumer, promise, ref);
}

static void (*orig_aiq_promise_consumer_o)(id, SEL, id, id, id);
static void
hook_aiq_promise_consumer_o(id self, SEL _cmd, id consumer, id promise, id ref)
{
	rw_log("redwood_store[appstored]: AppInstallQueue willBeginUsingPromise consumer=%s promise=%s ref=%s\n",
	    consumer != nil ? object_getClassName(consumer) : "nil",
	    promise != nil ? object_getClassName(promise) : "nil",
	    ref != nil ? object_getClassName(ref) : "nil");
	void (*origFn)(id, SEL, id, id, id) = __atomic_load_n(&orig_aiq_promise_consumer_o, __ATOMIC_ACQUIRE);
	if (origFn != NULL) origFn(self, _cmd, consumer, promise, ref);
}

/* L5: IXAppInstallCoordinator & IXDataPromise lifecycle diagnostics in appstored */
static BOOL (*orig_ix_coord_cancel)(id, SEL, id, unsigned long long, NSError *__autoreleasing *);
static BOOL
hook_ix_coord_cancel(id self, SEL _cmd, id reason, unsigned long long client, NSError *__autoreleasing *errOut)
{
	char reasonBuf[160], bt[320];
	rw_diag_err_full(reason, reasonBuf, sizeof(reasonBuf));
	rw_diag_format_backtrace(bt, sizeof(bt), 1, 8);
	rw_diag_dump_coordinator_brief("IXCancel", self);
	NSError *localErr = nil;
	BOOL (*origFn)(id, SEL, id, unsigned long long, NSError *__autoreleasing *) =
	    __atomic_load_n(&orig_ix_coord_cancel, __ATOMIC_ACQUIRE);
	BOOL ok = origFn != NULL ? origFn(self, _cmd, reason, client, &localErr) : NO;
	if (errOut != NULL) *errOut = localErr;
	char outErrBuf[120];
	rw_diag_err_full(localErr, outErrBuf, sizeof(outErrBuf));
	rw_log("redwood_store[appstored]: IXAppInstallCoordinator cancelForReason client=%llu ok=%d reason=%.140s outErr=%.100s bt=[%s]\n",
	    client, ok ? 1 : 0, reasonBuf, outErrBuf, bt);
	return ok;
}

static BOOL (*orig_ix_set_asset_prom)(id, SEL, id, NSError *__autoreleasing *);
static BOOL
hook_ix_set_asset_prom(id self, SEL _cmd, id promise, NSError *__autoreleasing *errOut)
{
	NSError *localErr = nil;
	BOOL (*origFn)(id, SEL, id, NSError *__autoreleasing *) =
	    __atomic_load_n(&orig_ix_set_asset_prom, __ATOMIC_ACQUIRE);
	BOOL ok = origFn != NULL ? origFn(self, _cmd, promise, &localErr) : NO;
	if (errOut != NULL) *errOut = localErr;
	char eb[140];
	rw_diag_err_full(localErr, eb, sizeof(eb));
	rw_log("redwood_store[appstored]: IXAppInstallCoordinator setAppAssetPromise cls=%s ok=%d err=%.120s\n",
	    promise != nil ? object_getClassName(promise) : "nil", ok ? 1 : 0, eb);
	return ok;
}

static BOOL (*orig_ix_set_ph_prom)(id, SEL, id, NSError *__autoreleasing *);
static BOOL
hook_ix_set_ph_prom(id self, SEL _cmd, id promise, NSError *__autoreleasing *errOut)
{
	NSError *localErr = nil;
	BOOL (*origFn)(id, SEL, id, NSError *__autoreleasing *) =
	    __atomic_load_n(&orig_ix_set_ph_prom, __ATOMIC_ACQUIRE);
	BOOL ok = origFn != NULL ? origFn(self, _cmd, promise, &localErr) : NO;
	if (errOut != NULL) *errOut = localErr;
	char eb[140];
	rw_diag_err_full(localErr, eb, sizeof(eb));
	rw_log("redwood_store[appstored]: IXAppInstallCoordinator setPlaceholderPromise cls=%s ok=%d err=%.120s\n",
	    promise != nil ? object_getClassName(promise) : "nil", ok ? 1 : 0, eb);
	return ok;
}

static BOOL (*orig_ix_set_opts)(id, SEL, id, NSError *__autoreleasing *);
static BOOL
hook_ix_set_opts(id self, SEL _cmd, id opts, NSError *__autoreleasing *errOut)
{
	NSError *localErr = nil;
	BOOL (*origFn)(id, SEL, id, NSError *__autoreleasing *) =
	    __atomic_load_n(&orig_ix_set_opts, __ATOMIC_ACQUIRE);
	BOOL ok = origFn != NULL ? origFn(self, _cmd, opts, &localErr) : NO;
	if (errOut != NULL) *errOut = localErr;
	char eb[140];
	rw_diag_err_full(localErr, eb, sizeof(eb));
	rw_log("redwood_store[appstored]: IXAppInstallCoordinator setInstallOptions cls=%s ok=%d err=%.120s\n",
	    opts != nil ? object_getClassName(opts) : "nil", ok ? 1 : 0, eb);
	return ok;
}

static BOOL (*orig_ix_set_cfg_complete)(id, SEL, NSError *__autoreleasing *);
static BOOL
hook_ix_set_cfg_complete(id self, SEL _cmd, NSError *__autoreleasing *errOut)
{
	NSError *localErr = nil;
	BOOL (*origFn)(id, SEL, NSError *__autoreleasing *) =
	    __atomic_load_n(&orig_ix_set_cfg_complete, __ATOMIC_ACQUIRE);
	BOOL ok = origFn != NULL ? origFn(self, _cmd, &localErr) : NO;
	if (errOut != NULL) *errOut = localErr;
	char eb[140];
	rw_diag_err_full(localErr, eb, sizeof(eb));
	rw_diag_dump_coordinator_brief("IXCfgComplete", self);
	rw_log("redwood_store[appstored]: IXAppInstallCoordinator setConfigurationComplete ok=%d err=%.120s\n",
	    ok ? 1 : 0, eb);
	return ok;
}

static BOOL (*orig_ix_set_userdata_prom)(id, SEL, id, NSError *__autoreleasing *);
static BOOL
hook_ix_set_userdata_prom(id self, SEL _cmd, id promise, NSError *__autoreleasing *errOut)
{
	NSError *localErr = nil;
	BOOL (*origFn)(id, SEL, id, NSError *__autoreleasing *) =
	    __atomic_load_n(&orig_ix_set_userdata_prom, __ATOMIC_ACQUIRE);
	BOOL ok = origFn != NULL ? origFn(self, _cmd, promise, &localErr) : NO;
	if (errOut != NULL) *errOut = localErr;
	char eb[140];
	rw_diag_err_full(localErr, eb, sizeof(eb));
	rw_log("redwood_store[appstored]: IXAppInstallCoordinator setUserDataPromise cls=%s ok=%d err=%.120s\n",
	    promise != nil ? object_getClassName(promise) : "nil", ok ? 1 : 0, eb);
	return ok;
}

static void (*orig_asset_session_complete)(id, SEL, id, id, id);
static uint32_t g_asset_session_log_cnt = 0u;
static void
hook_asset_session_complete(id self, SEL _cmd, id session, id task, id err)
{
	if (g_is_appstored && (err != nil || task != nil)) {
		long long rx = -1LL, exp = -1LL;
		long status = -1L;
		char hostBuf[64] = "none", eb[140] = "none:0";
		if ([task isKindOfClass:[NSURLSessionTask class]]) {
			NSURLSessionTask *t = (NSURLSessionTask *)task;
			rx = (long long)t.countOfBytesReceived;
			exp = (long long)t.countOfBytesExpectedToReceive;
			if ([t.response isKindOfClass:[NSHTTPURLResponse class]]) {
				status = (long)[(NSHTTPURLResponse *)t.response statusCode];
			}
			NSString *h = t.currentRequest.URL.host ?: t.originalRequest.URL.host;
			if (h.length > 0) rw_auth_sanitize_diag_str(h.UTF8String, hostBuf, sizeof(hostBuf), false);
		}
		if (err != nil || rx >= 1048576LL) {
			uint32_t seq = __atomic_fetch_add(&g_asset_session_log_cnt, 1u, __ATOMIC_RELAXED);
			if (seq < 40u) {
				rw_diag_err_full(err, eb, sizeof(eb));
				rw_log("redwood_store[appstored]: AssetSession didComplete http=%ld rx=%lld/%lld host=%s err=%.120s\n",
				    status, rx, exp, hostBuf, eb);
			}
		}
	}
	void (*origFn)(id, SEL, id, id, id) = __atomic_load_n(&orig_asset_session_complete, __ATOMIC_ACQUIRE);
	if (origFn != NULL) origFn(self, _cmd, session, task, err);
}

static BOOL (*orig_ix_dp_cancel)(id, SEL, id, unsigned long long, NSError *__autoreleasing *);
static BOOL
hook_ix_dp_cancel(id self, SEL _cmd, id reason, unsigned long long client, NSError *__autoreleasing *errOut)
{
	char reasonBuf[160], bt[280];
	rw_diag_err_full(reason, reasonBuf, sizeof(reasonBuf));
	rw_diag_format_backtrace(bt, sizeof(bt), 1, 6);
	rw_log("redwood_store[appstored]: IXDataPromise(%s) cancelForReason client=%llu reason=%.140s bt=[%s]\n",
	    self != nil ? object_getClassName(self) : "nil", client, reasonBuf, bt);
	BOOL (*origFn)(id, SEL, id, unsigned long long, NSError *__autoreleasing *) =
	    __atomic_load_n(&orig_ix_dp_cancel, __ATOMIC_ACQUIRE);
	return origFn != NULL ? origFn(self, _cmd, reason, client, errOut) : NO;
}

/* L5b: IXAppInstallCoordinator client delegate callbacks, AssetSession response/retry, & pipeline stage tasks */
static void (*orig_ix_cd_did_complete)(id, SEL, id);
static void
hook_ix_cd_did_complete(id self, SEL _cmd, id appRecord)
{
	rw_diag_dump_coordinator_brief("IXClientDel.didComplete", self);
	rw_log("redwood_store[appstored]: IXAppInstallCoordinator _clientDelegate_didComplete rec=%s\n",
	    appRecord != nil ? object_getClassName(appRecord) : "nil");
	void (*origFn)(id, SEL, id) = __atomic_load_n(&orig_ix_cd_did_complete, __ATOMIC_ACQUIRE);
	if (origFn != NULL) origFn(self, _cmd, appRecord);
}

static void (*orig_ix_cd_did_cancel)(id, SEL, id, unsigned long long);
static void
hook_ix_cd_did_cancel(id self, SEL _cmd, id reason, unsigned long long client)
{
	char eb[160];
	rw_diag_err_full(reason, eb, sizeof(eb));
	rw_diag_dump_coordinator_brief("IXClientDel.didCancel", self);
	rw_log("redwood_store[appstored]: IXAppInstallCoordinator _clientDelegate_didCancel client=%llu reason=%.140s\n",
	    client, eb);
	void (*origFn)(id, SEL, id, unsigned long long) = __atomic_load_n(&orig_ix_cd_did_cancel, __ATOMIC_ACQUIRE);
	if (origFn != NULL) origFn(self, _cmd, reason, client);
}

static void (*orig_ix_cd_ph_installed)(id, SEL, id);
static void
hook_ix_cd_ph_installed(id self, SEL _cmd, id appRecord)
{
	rw_diag_dump_coordinator_brief("IXClientDel.phInstalled", self);
	void (*origFn)(id, SEL, id) = __atomic_load_n(&orig_ix_cd_ph_installed, __ATOMIC_ACQUIRE);
	if (origFn != NULL) origFn(self, _cmd, appRecord);
}

static void (*orig_ix_cd_prom_begin)(id, SEL, unsigned long long);
static void
hook_ix_cd_prom_begin(id self, SEL _cmd, unsigned long long ident)
{
	rw_log("redwood_store[appstored]: IXAppInstallCoordinator _clientDelegate_promiseDidBeginFulfillment id=%llu\n", ident);
	void (*origFn)(id, SEL, unsigned long long) = __atomic_load_n(&orig_ix_cd_prom_begin, __ATOMIC_ACQUIRE);
	if (origFn != NULL) origFn(self, _cmd, ident);
}

static void (*orig_asset_session_resp)(id, SEL, id, id, id, id);
static uint32_t g_asset_session_resp_cnt = 0u;
static void
hook_asset_session_resp(id self, SEL _cmd, id session, id dataTask, id response, id comp)
{
	if (g_is_appstored && [response isKindOfClass:[NSHTTPURLResponse class]]) {
		NSHTTPURLResponse *hr = (NSHTTPURLResponse *)response;
		long status = (long)hr.statusCode;
		long long expLen = (long long)hr.expectedContentLength;
		if ((status != 200L && status != 206L) || expLen >= 1048576LL) {
			uint32_t seq = __atomic_fetch_add(&g_asset_session_resp_cnt, 1u, __ATOMIC_RELAXED);
			if (seq < 40u) {
				char hb[64] = "none";
				if (hr.URL.host.length > 0) rw_auth_sanitize_diag_str(hr.URL.host.UTF8String, hb, sizeof(hb), false);
				rw_log("redwood_store[appstored]: AssetSession didReceiveResponse http=%ld expLen=%lld host=%s\n",
				    status, expLen, hb);
			}
		}
	}
	void (*origFn)(id, SEL, id, id, id, id) = __atomic_load_n(&orig_asset_session_resp, __ATOMIC_ACQUIRE);
	if (origFn != NULL) origFn(self, _cmd, session, dataTask, response, comp);
}

static void (*orig_asset_session_retry)(id, SEL, id, id, id);
static void
hook_asset_session_retry(id self, SEL _cmd, id session, id task, id err)
{
	char eb[160];
	rw_diag_err_full(err, eb, sizeof(eb));
	rw_log("redwood_store[appstored]: AssetSession willRetryBackgroundDataTask err=%.140s\n", eb);
	void (*origFn)(id, SEL, id, id, id) = __atomic_load_n(&orig_asset_session_retry, __ATOMIC_ACQUIRE);
	if (origFn != NULL) origFn(self, _cmd, session, task, err);
}

static void (*orig_preamble_main)(id, SEL);
static void
hook_preamble_main(id self, SEL _cmd)
{
	rw_log("redwood_store[appstored]: AppInstallPreambleTask main START\n");
	void (*origFn)(id, SEL) = __atomic_load_n(&orig_preamble_main, __ATOMIC_ACQUIRE);
	if (origFn != NULL) origFn(self, _cmd);
	char eb[160];
	rw_diag_err_full(rw_diag_task_error(self), eb, sizeof(eb));
	rw_log("redwood_store[appstored]: AppInstallPreambleTask main DONE err=%.140s\n", eb);
}

static void (*orig_postproc_main)(id, SEL);
static void
hook_postproc_main(id self, SEL _cmd)
{
	rw_log("redwood_store[appstored]: AppInstallPostProcessTask main START\n");
	void (*origFn)(id, SEL) = __atomic_load_n(&orig_postproc_main, __ATOMIC_ACQUIRE);
	if (origFn != NULL) origFn(self, _cmd);
	char eb[160];
	rw_diag_err_full(rw_diag_task_error(self), eb, sizeof(eb));
	rw_log("redwood_store[appstored]: AppInstallPostProcessTask main DONE err=%.140s\n", eb);
}

static void (*orig_postamble_main)(id, SEL);
static void
hook_postamble_main(id self, SEL _cmd)
{
	rw_log("redwood_store[appstored]: AppInstallPostambleTask main START\n");
	void (*origFn)(id, SEL) = __atomic_load_n(&orig_postamble_main, __ATOMIC_ACQUIRE);
	if (origFn != NULL) origFn(self, _cmd);
	char eb[160];
	rw_diag_err_full(rw_diag_task_error(self), eb, sizeof(eb));
	rw_log("redwood_store[appstored]: AppInstallPostambleTask main DONE err=%.140s\n", eb);
}

/* L6: NSError origin trap in appstored for install/store error domains (per-bucket noise-throttled) */
static id (*orig_nserror_with_domain)(id, SEL, id, long, id);
static _Thread_local int t_in_nserror_trap = 0;
static uint32_t g_nserror_trap_cnt = 0u;
static uint32_t g_nserror_bucket_cnt[RW_STORE_NSERR_NOISE_BUCKETS];
static id
hook_nserror_with_domain(id self, SEL _cmd, id domain, long code, id userInfo)
{
	id (*origFn)(id, SEL, id, long, id) = __atomic_load_n(&orig_nserror_with_domain, __ATOMIC_ACQUIRE);
	id res = (origFn != NULL) ? origFn(self, _cmd, domain, code, userInfo) : nil;
	if (!g_is_appstored || t_in_nserror_trap > 0 || code == 0L || ![domain isKindOfClass:[NSString class]]) {
		return res;
	}
	const char *ds = [(NSString *)domain UTF8String];
	if (ds == NULL) return res;
	bool interesting = (strcmp(ds, "ASDErrorDomain") == 0 ||
	                    strcmp(ds, "ASDServerErrorDomain") == 0 ||
	                    strcmp(ds, "IXErrorDomain") == 0 ||
	                    strcmp(ds, "IXUserPresentableErrorDomain") == 0 ||
	                    strcmp(ds, "MIInstallerErrorDomain") == 0 ||
	                    strcmp(ds, "SZExtractorErrorDomain") == 0 ||
	                    strcmp(ds, "AMSErrorDomain") == 0 ||
	                    strcmp(ds, "NSURLErrorDomain") == 0);
	if (!interesting) return res;
	uint32_t bucket = 0u;
	uint32_t bcap = rw_store_nserr_bucket_cap(ds, code, &bucket);
	if (bcap > 0u && bucket < RW_STORE_NSERR_NOISE_BUCKETS) {
		uint32_t bcnt = __atomic_fetch_add(&g_nserror_bucket_cnt[bucket], 1u, __ATOMIC_RELAXED);
		if (bcnt >= bcap) return res;
	}
	uint32_t seq = __atomic_fetch_add(&g_nserror_trap_cnt, 1u, __ATOMIC_RELAXED);
	if (seq >= RW_STORE_NSERR_GLOBAL_CAP) return res;
	t_in_nserror_trap++;
	char eb[192], bt[300];
	rw_diag_err_full(res, eb, sizeof(eb));
	rw_diag_format_backtrace(bt, sizeof(bt), 1, 6);
	rw_log("redwood_store[appstored]: NSErrorTrap #%u %.180s bt=[%s]\n", seq + 1u, eb, bt);
	t_in_nserror_trap--;
	return res;
}

/* L4: AppInstallImportAndPolicyTask -main & -mainWithCompletionHandler: */
static void (*orig_import_policy_main)(id, SEL);
static void
hook_import_policy_main(id self, SEL _cmd)
{
	rw_log("redwood_store[appstored]: AppInstallImportAndPolicyTask main START\n");
	void (*origFn)(id, SEL) = __atomic_load_n(&orig_import_policy_main, __ATOMIC_ACQUIRE);
	if (origFn != NULL) origFn(self, _cmd);
	char errBuf[192];
	rw_diag_err_full(rw_diag_task_error(self), errBuf, sizeof(errBuf));
	rw_log("redwood_store[appstored]: AppInstallImportAndPolicyTask main DONE err=%.160s\n", errBuf);
	rw_diag_log_object_ivars_nopii("AppInstallImportAndPolicyTask", self);
	rw_diag_dump_import_task_deep(self);
}

static void (*orig_import_policy_main_comp)(id, SEL, id);
static void
hook_import_policy_main_comp(id self, SEL _cmd, id comp)
{
	rw_log("redwood_store[appstored]: AppInstallImportAndPolicyTask mainWithCompletionHandler START\n");
	id passComp = comp;
	if (comp != nil) {
		void (^origC)(id) = [(void (^)(id))comp copy];
		id selfRef = self;
		void (^wrapped)(id) = ^(id err) {
			char errBuf[192], selfErrBuf[192];
			rw_diag_err_full(err, errBuf, sizeof(errBuf));
			rw_diag_err_full(rw_diag_task_error(selfRef), selfErrBuf, sizeof(selfErrBuf));
			rw_log("redwood_store[appstored]: AppInstallImportAndPolicyTask mainWithCompletionHandler DONE err=%.160s self_err=%.160s\n",
			    errBuf, selfErrBuf);
			rw_diag_log_object_ivars_nopii("AppInstallImportAndPolicyTask", selfRef);
			rw_diag_dump_import_task_deep(selfRef);
			origC(err);
		};
		passComp = [wrapped copy];
	}
	void (*origFn)(id, SEL, id) = __atomic_load_n(&orig_import_policy_main_comp, __ATOMIC_ACQUIRE);
	if (origFn != NULL) origFn(self, _cmd, passComp);
}

static void
install_appstored_download_hooks(void)
{
	static bool done_app_dl = false;
	static bool done_app_inst = false;
	static bool dumped_app_dl = false;
	static bool dumped_app_inst = false;
	static bool done_ppt = false;
	static bool done_ams_pt = false;
	static bool probed_classes = false;
	if (!g_is_appstored) {
		return;
	}
	if (!dumped_app_dl && objc_getClass("AppInstallDownloadTask") != Nil) {
		dumped_app_dl = true;
		rw_diag_dump_class_methods("AppInstallDownloadTask");
	}
	if (!done_app_dl && objc_getClass("AppInstallDownloadTask") != Nil) {
		Class dlCls = objc_getClass("AppInstallDownloadTask");
		if (rw_diag_method_sig_args_ok(dlCls, "mainWithCompletionHandler:", false, 'v', "@") &&
		    rw_hook_method("AppInstallDownloadTask", "mainWithCompletionHandler:", false,
		        (IMP)hook_app_install_dl_main, (IMP *)&orig_app_install_dl_main)) {
			done_app_dl = true;
			rw_record_boot_hooks(RW_GRP_IPA, 1);
			rw_log("redwood_store[appstored]: AppInstallDownloadTask plaintext IPA fallback armed\n");
		}
	}
	if (!dumped_app_inst && objc_getClass("AppInstallInstallTask") != Nil) {
		dumped_app_inst = true;
		rw_diag_dump_class_methods("AppInstallInstallTask");
	}
	if (!done_app_inst && objc_getClass("AppInstallInstallTask") != Nil) {
		Class instCls = objc_getClass("AppInstallInstallTask");
		if (rw_diag_method_sig_args_ok(instCls, "main", false, 'v', "") &&
		    rw_hook_method("AppInstallInstallTask", "main", false,
		        (IMP)hook_app_install_inst_main, (IMP *)&orig_app_install_inst_main)) {
			done_app_inst = true;
			rw_record_boot_hooks(RW_GRP_IPA, 1);
			rw_log("redwood_store[appstored]: AppInstallInstallTask SINF propagation armed\n");
		}
	}
	if (!done_ppt && objc_getClass("PerformPurchaseTask") != Nil) {
		done_ppt = true;
		Class pptCls = objc_getClass("PerformPurchaseTask");
		rw_diag_dump_class_methods("PerformPurchaseTask");
		int hCnt = 0;
		if (rw_diag_method_sig_args_ok(pptCls, "handleDialogRequest:purchase:purchaseQueue:completion:", false, 'v', "@@@@") &&
		    rw_hook_method("PerformPurchaseTask", "handleDialogRequest:purchase:purchaseQueue:completion:", false,
		        (IMP)hook_ppt_dialog_diag, (IMP *)&orig_ppt_dialog_diag)) hCnt++;
		if (rw_diag_method_sig_args_ok(pptCls, "handleAuthenticateRequest:purchase:purchaseQueue:completion:", false, 'v', "@@@@") &&
		    rw_hook_method("PerformPurchaseTask", "handleAuthenticateRequest:purchase:purchaseQueue:completion:", false,
		        (IMP)hook_ppt_auth_diag, (IMP *)&orig_ppt_auth_diag)) hCnt++;
		if (rw_diag_method_sig_args_ok(pptCls, "handleEngagementRequest:purchase:purchaseQueue:completion:", false, 'v', "@@@@") &&
		    rw_hook_method("PerformPurchaseTask", "handleEngagementRequest:purchase:purchaseQueue:completion:", false,
		        (IMP)hook_ppt_eng_diag, (IMP *)&orig_ppt_eng_diag)) hCnt++;
		if (rw_diag_method_sig_args_ok(pptCls, "authenticateTask:handleDialogRequest:completion:", false, 'v', "@@@") &&
		    rw_hook_method("PerformPurchaseTask", "authenticateTask:handleDialogRequest:completion:", false,
		        (IMP)hook_ppt_auth_dlg_diag, (IMP *)&orig_ppt_auth_dlg_diag)) hCnt++;
		rw_log("redwood_store[appstored]: PerformPurchaseTask diag hooks armed (%d/4, passthrough)\n", hCnt);
	}
	if (!done_ams_pt && objc_getClass("AMSPurchaseTask") != Nil) {
		done_ams_pt = true;
		Class amsPtCls = objc_getClass("AMSPurchaseTask");
		rw_diag_dump_class_methods("AMSPurchaseTask");
		int ok = 0;
		if (rw_diag_method_sig_args_ok(amsPtCls, "performPurchase", false, '@', "") &&
		    rw_hook_method("AMSPurchaseTask", "performPurchase", false,
		        (IMP)hook_ams_purchase_perform_diag, (IMP *)&orig_ams_purchase_perform_diag)) ok = 1;
		rw_log("redwood_store[appstored]: AMSPurchaseTask performPurchase diag hook=%d (passthrough)\n", ok);
	}
	if (!probed_classes) {
		probed_classes = true;
		rw_diag_discover_appstored_classes();
		rw_diag_dump_class_methods_typed("AppInstallQueue");
		rw_diag_dump_class_methods_typed("AppInstallImportResult");
		rw_diag_dump_class_methods_typed("AppInstallScheduler");
		rw_diag_dump_class_methods_typed("AssetSession");

		/* L2: PerformPurchaseTask main, FailPurchaseTask, PurchaseImportTask */
		Class pptCls = objc_getClass("PerformPurchaseTask");
		if (pptCls != Nil) {
			if (rw_diag_method_sig_args_ok(pptCls, "mainWithCompletionHandler:", false, 'v', "@") &&
			    rw_hook_method("PerformPurchaseTask", "mainWithCompletionHandler:", false,
			        (IMP)hook_ppt_main_comp, (IMP *)&orig_ppt_main_comp)) {
				rw_log("redwood_store[appstored]: L2 PerformPurchaseTask mainWithCompletionHandler armed\n");
			} else if (rw_diag_method_sig_args_ok(pptCls, "main", false, 'v', "") &&
			    rw_hook_method("PerformPurchaseTask", "main", false,
			        (IMP)hook_ppt_main, (IMP *)&orig_ppt_main)) {
				rw_log("redwood_store[appstored]: L2 PerformPurchaseTask main armed\n");
			}
		}
		Class failCls = objc_getClass("FailPurchaseTask");
		if (failCls != Nil && rw_diag_method_sig_args_ok(failCls, "main", false, 'v', "") &&
		    rw_hook_method("FailPurchaseTask", "main", false, (IMP)hook_fail_purchase_main, (IMP *)&orig_fail_purchase_main)) {
			rw_log("redwood_store[appstored]: L2 FailPurchaseTask main armed\n");
		}
		Class impPurchCls = objc_getClass("PurchaseImportTask");
		if (impPurchCls != Nil && rw_diag_method_sig_args_ok(impPurchCls, "main", false, 'v', "") &&
		    rw_hook_method("PurchaseImportTask", "main", false, (IMP)hook_import_purchase_main, (IMP *)&orig_import_purchase_main)) {
			rw_log("redwood_store[appstored]: L2 PurchaseImportTask main armed\n");
		}

		/* L3: AppInstallQueue (strictly per-argument ABI-checked!) */
		Class aiqCls = objc_getClass("AppInstallQueue");
		if (aiqCls != Nil) {
			int aiqCnt = 0;
			if (rw_diag_method_sig_args_ok(aiqCls, "startInstallIDs:transaction:", false, 'v', "@@") &&
			    rw_hook_method("AppInstallQueue", "startInstallIDs:transaction:", false,
			        (IMP)hook_aiq_start_ids, (IMP *)&orig_aiq_start_ids)) aiqCnt++;

			if (rw_diag_method_sig_args_ok(aiqCls, "stopInstallID:withReason:transaction:", false, 'v', "qq@") &&
			    rw_hook_method("AppInstallQueue", "stopInstallID:withReason:transaction:", false,
			        (IMP)hook_aiq_stop_qq, (IMP *)&orig_aiq_stop_qq)) aiqCnt++;
			else if (rw_diag_method_sig_args_ok(aiqCls, "stopInstallID:withReason:transaction:", false, 'v', "q@@") &&
			    rw_hook_method("AppInstallQueue", "stopInstallID:withReason:transaction:", false,
			        (IMP)hook_aiq_stop_qo, (IMP *)&orig_aiq_stop_qo)) aiqCnt++;
			else if (rw_diag_method_sig_args_ok(aiqCls, "stopInstallID:withReason:transaction:", false, 'v', "@q@") &&
			    rw_hook_method("AppInstallQueue", "stopInstallID:withReason:transaction:", false,
			        (IMP)hook_aiq_stop_oq, (IMP *)&orig_aiq_stop_oq)) aiqCnt++;
			else if (rw_diag_method_sig_args_ok(aiqCls, "stopInstallID:withReason:transaction:", false, 'v', "@@@") &&
			    rw_hook_method("AppInstallQueue", "stopInstallID:withReason:transaction:", false,
			        (IMP)hook_aiq_stop_oo, (IMP *)&orig_aiq_stop_oo)) aiqCnt++;

			if (rw_diag_method_sig_args_ok(aiqCls, "finishInstallID:transaction:", false, 'v', "q@") &&
			    rw_hook_method("AppInstallQueue", "finishInstallID:transaction:", false,
			        (IMP)hook_aiq_finish_q, (IMP *)&orig_aiq_finish_q)) aiqCnt++;
			else if (rw_diag_method_sig_args_ok(aiqCls, "finishInstallID:transaction:", false, 'v', "@@") &&
			    rw_hook_method("AppInstallQueue", "finishInstallID:transaction:", false,
			        (IMP)hook_aiq_finish_o, (IMP *)&orig_aiq_finish_o)) aiqCnt++;

			if (rw_diag_method_sig_args_ok(aiqCls, "startPostProcessingForID:transaction:", false, 'v', "q@") &&
			    rw_hook_method("AppInstallQueue", "startPostProcessingForID:transaction:", false,
			        (IMP)hook_aiq_start_pp_q, (IMP *)&orig_aiq_start_pp_q)) aiqCnt++;
			if (rw_diag_method_sig_args_ok(aiqCls, "finishPostProcessingForID:transaction:", false, 'v', "q@") &&
			    rw_hook_method("AppInstallQueue", "finishPostProcessingForID:transaction:", false,
			        (IMP)hook_aiq_finish_pp_q, (IMP *)&orig_aiq_finish_pp_q)) aiqCnt++;

			if (rw_diag_method_sig_args_ok(aiqCls, "coordinatorPromiseDataConsumer:willBeginUsingPromise:forReference:", false, 'v', "@@q") &&
			    rw_hook_method("AppInstallQueue", "coordinatorPromiseDataConsumer:willBeginUsingPromise:forReference:", false,
			        (IMP)hook_aiq_promise_consumer_q, (IMP *)&orig_aiq_promise_consumer_q)) aiqCnt++;
			else if (rw_diag_method_sig_args_ok(aiqCls, "coordinatorPromiseDataConsumer:willBeginUsingPromise:forReference:", false, 'v', "@@@") &&
			    rw_hook_method("AppInstallQueue", "coordinatorPromiseDataConsumer:willBeginUsingPromise:forReference:", false,
			        (IMP)hook_aiq_promise_consumer_o, (IMP *)&orig_aiq_promise_consumer_o)) aiqCnt++;

			rw_log("redwood_store[appstored]: L3 AppInstallQueue hooks armed (%d)\n", aiqCnt);
		}

		/* L4: AppInstallImportAndPolicyTask */
		Class ipCls = objc_getClass("AppInstallImportAndPolicyTask");
		if (ipCls != Nil) {
			int ipCnt = 0;
			if (rw_diag_method_sig_args_ok(ipCls, "mainWithCompletionHandler:", false, 'v', "@") &&
			    rw_hook_method("AppInstallImportAndPolicyTask", "mainWithCompletionHandler:", false,
			        (IMP)hook_import_policy_main_comp, (IMP *)&orig_import_policy_main_comp)) ipCnt++;
			if (rw_diag_method_sig_args_ok(ipCls, "main", false, 'v', "") &&
			    rw_hook_method("AppInstallImportAndPolicyTask", "main", false,
			        (IMP)hook_import_policy_main, (IMP *)&orig_import_policy_main)) ipCnt++;
			rw_log("redwood_store[appstored]: L4 AppInstallImportAndPolicyTask hooks armed (%d)\n", ipCnt);
		}

		/* L5: IXAppInstallCoordinator, AssetSession, Pipeline Tasks & IXDataPromise */
		rw_diag_dump_class_methods_typed("IXAppInstallCoordinator");
		rw_diag_dump_class_methods_typed("IXInitiatingAppInstallCoordinator");
		Class ixCls = objc_getClass("IXAppInstallCoordinator");
		if (ixCls != Nil) {
			int hCancel = 0, hAsset = 0, hPh = 0, hOpts = 0, hCfg = 0, hUd = 0;
			int hDelComp = 0, hDelCanc = 0, hDelPh = 0, hDelProm = 0;
			if (rw_diag_method_sig_args_ok(ixCls, "cancelForReason:client:error:", false, 'B', "@q^") &&
			    rw_hook_method("IXAppInstallCoordinator", "cancelForReason:client:error:", false,
			        (IMP)hook_ix_coord_cancel, (IMP *)&orig_ix_coord_cancel)) hCancel = 1;
			if (rw_diag_method_sig_args_ok(ixCls, "setAppAssetPromise:error:", false, 'B', "@^") &&
			    rw_hook_method("IXAppInstallCoordinator", "setAppAssetPromise:error:", false,
			        (IMP)hook_ix_set_asset_prom, (IMP *)&orig_ix_set_asset_prom)) hAsset = 1;
			if (rw_diag_method_sig_args_ok(ixCls, "setPlaceholderPromise:error:", false, 'B', "@^") &&
			    rw_hook_method("IXAppInstallCoordinator", "setPlaceholderPromise:error:", false,
			        (IMP)hook_ix_set_ph_prom, (IMP *)&orig_ix_set_ph_prom)) hPh = 1;
			if (rw_diag_method_sig_args_ok(ixCls, "setInstallOptions:error:", false, 'B', "@^") &&
			    rw_hook_method("IXAppInstallCoordinator", "setInstallOptions:error:", false,
			        (IMP)hook_ix_set_opts, (IMP *)&orig_ix_set_opts)) hOpts = 1;
			if (rw_diag_method_sig_args_ok(ixCls, "setConfigurationCompleteWithError:", false, 'B', "^") &&
			    rw_hook_method("IXAppInstallCoordinator", "setConfigurationCompleteWithError:", false,
			        (IMP)hook_ix_set_cfg_complete, (IMP *)&orig_ix_set_cfg_complete)) hCfg = 1;
			if (rw_diag_method_sig_args_ok(ixCls, "setUserDataPromise:error:", false, 'B', "@^") &&
			    rw_hook_method("IXAppInstallCoordinator", "setUserDataPromise:error:", false,
			        (IMP)hook_ix_set_userdata_prom, (IMP *)&orig_ix_set_userdata_prom)) hUd = 1;
			if (rw_diag_method_sig_args_ok(ixCls, "_clientDelegate_didCompleteForApplicationRecord:", false, 'v', "@") &&
			    rw_hook_method("IXAppInstallCoordinator", "_clientDelegate_didCompleteForApplicationRecord:", false,
			        (IMP)hook_ix_cd_did_complete, (IMP *)&orig_ix_cd_did_complete)) hDelComp = 1;
			if (rw_diag_method_sig_args_ok(ixCls, "_clientDelegate_didCancelWithError:client:", false, 'v', "@q") &&
			    rw_hook_method("IXAppInstallCoordinator", "_clientDelegate_didCancelWithError:client:", false,
			        (IMP)hook_ix_cd_did_cancel, (IMP *)&orig_ix_cd_did_cancel)) hDelCanc = 1;
			if (rw_diag_method_sig_args_ok(ixCls, "_clientDelegate_placeholderDidInstallForApplicationRecord:", false, 'v', "@") &&
			    rw_hook_method("IXAppInstallCoordinator", "_clientDelegate_placeholderDidInstallForApplicationRecord:", false,
			        (IMP)hook_ix_cd_ph_installed, (IMP *)&orig_ix_cd_ph_installed)) hDelPh = 1;
			if (rw_diag_method_sig_args_ok(ixCls, "_clientDelegate_promiseDidBeginFulfillmentWithIdentifier:", false, 'v', "q") &&
			    rw_hook_method("IXAppInstallCoordinator", "_clientDelegate_promiseDidBeginFulfillmentWithIdentifier:", false,
			        (IMP)hook_ix_cd_prom_begin, (IMP *)&orig_ix_cd_prom_begin)) hDelProm = 1;
			int ixCnt = hCancel + hAsset + hPh + hOpts + hCfg + hUd + hDelComp + hDelCanc + hDelPh + hDelProm;
			rw_log("redwood_store[appstored]: L5 IXAppInstallCoordinator hooks armed (%d: cancel=%d asset=%d ph=%d opts=%d cfg=%d ud=%d dComp=%d dCanc=%d dPh=%d dProm=%d)\n",
			    ixCnt, hCancel, hAsset, hPh, hOpts, hCfg, hUd, hDelComp, hDelCanc, hDelPh, hDelProm);
		}
		Class asCls = objc_getClass("AssetSession");
		if (asCls != Nil) {
			int asComp = 0, asResp = 0, asRetry = 0;
			if (rw_diag_method_sig_args_ok(asCls, "URLSession:task:didCompleteWithError:", false, 'v', "@@@") &&
			    rw_hook_method("AssetSession", "URLSession:task:didCompleteWithError:", false,
			        (IMP)hook_asset_session_complete, (IMP *)&orig_asset_session_complete)) asComp = 1;
			if (rw_diag_method_sig_args_ok(asCls, "URLSession:dataTask:didReceiveResponse:completionHandler:", false, 'v', "@@@@") &&
			    rw_hook_method("AssetSession", "URLSession:dataTask:didReceiveResponse:completionHandler:", false,
			        (IMP)hook_asset_session_resp, (IMP *)&orig_asset_session_resp)) asResp = 1;
			if (rw_diag_method_sig_args_ok(asCls, "URLSession:_willRetryBackgroundDataTask:withError:", false, 'v', "@@@") &&
			    rw_hook_method("AssetSession", "URLSession:_willRetryBackgroundDataTask:withError:", false,
			        (IMP)hook_asset_session_retry, (IMP *)&orig_asset_session_retry)) asRetry = 1;
			rw_log("redwood_store[appstored]: L5 AssetSession hooks armed (comp=%d resp=%d retry=%d)\n",
			    asComp, asResp, asRetry);
		}
		int stPre = 0, stPP = 0, stPost = 0;
		Class preCls = objc_getClass("AppInstallPreambleTask");
		if (preCls != Nil && rw_diag_method_sig_args_ok(preCls, "main", false, 'v', "") &&
		    rw_hook_method("AppInstallPreambleTask", "main", false, (IMP)hook_preamble_main, (IMP *)&orig_preamble_main)) stPre = 1;
		Class ppCls = objc_getClass("AppInstallPostProcessTask");
		if (ppCls != Nil && rw_diag_method_sig_args_ok(ppCls, "main", false, 'v', "") &&
		    rw_hook_method("AppInstallPostProcessTask", "main", false, (IMP)hook_postproc_main, (IMP *)&orig_postproc_main)) stPP = 1;
		Class postCls = objc_getClass("AppInstallPostambleTask");
		if (postCls != Nil && rw_diag_method_sig_args_ok(postCls, "main", false, 'v', "") &&
		    rw_hook_method("AppInstallPostambleTask", "main", false, (IMP)hook_postamble_main, (IMP *)&orig_postamble_main)) stPost = 1;
		rw_log("redwood_store[appstored]: L5 pipeline stage hooks armed (pre=%d postproc=%d postamble=%d)\n",
		    stPre, stPP, stPost);
		Class dpCls = objc_getClass("IXDataPromise");
		if (dpCls != Nil) {
			int dpCnt = 0;
			if (rw_diag_method_sig_args_ok(dpCls, "cancelForReason:client:error:", false, 'B', "@q^") &&
			    rw_hook_method("IXDataPromise", "cancelForReason:client:error:", false,
			        (IMP)hook_ix_dp_cancel, (IMP *)&orig_ix_dp_cancel)) dpCnt++;
			rw_log("redwood_store[appstored]: L5 IXDataPromise hooks armed (%d)\n", dpCnt);
		}

		/* L6: NSError origin trap for ASDErrorDomain / IXErrorDomain / MIInstallerErrorDomain */
		Class errCls = objc_getClass("NSError");
		if (errCls != Nil &&
		    rw_diag_method_sig_args_ok(errCls, "errorWithDomain:code:userInfo:", true, '@', "@q@") &&
		    rw_hook_method("NSError", "errorWithDomain:code:userInfo:", true,
		        (IMP)hook_nserror_with_domain, (IMP *)&orig_nserror_with_domain)) {
			rw_log("redwood_store[appstored]: L6 NSError origin trap armed\n");
		}
	}
}

/* ============================================================================
 * PART 5: passd FinanceKit SIGTRAP & CloudStore 4097 guard (strictly g_is_passd)
 * ============================================================================ */

static id
hook_passd_fk_make_tx_proc(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return nil;
}

/* ARC-safe init ABI: consumes +1 self from alloc and returns nil (+1 retained). */
__attribute__((ns_returns_retained))
static id
hook_passd_fk_tx_proc_init(__attribute__((ns_consumed)) id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return nil;
}

static void
hook_passd_void_noop(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
}

static void
hook_passd_void_noop1(id self, SEL _cmd, id a1)
{
	(void)self;
	(void)_cmd;
	(void)a1;
}

static void
hook_passd_void_noop2(id self, SEL _cmd, id a1, id a2)
{
	(void)self;
	(void)_cmd;
	(void)a1;
	(void)a2;
}

static id
hook_passd_nil2(id self, SEL _cmd, id a1, id a2)
{
	(void)self;
	(void)_cmd;
	(void)a1;
	(void)a2;
	return nil;
}

/* 23G90 FinanceDaemon 0x22c3ff314: processMessagesWithCompletionHandler: takes 0-arg void (^)(void). */
static void
hook_passd_fd_process_msgs(id self, SEL _cmd, id handler)
{
	(void)self;
	(void)_cmd;
	if (handler != nil) {
		void (^cb)(void) = (void (^)(void))handler;
		cb();
	}
}

static BOOL
hook_passd_bool_yes_err(id self, SEL _cmd, NSError *__autoreleasing *error)
{
	(void)self;
	(void)_cmd;
	if (error != NULL) {
		*error = nil;
	}
	return YES;
}

static BOOL
hook_passd_bool_yes_arg_err(id self, SEL _cmd, id arg, NSError *__autoreleasing *error)
{
	(void)self;
	(void)_cmd;
	(void)arg;
	if (error != NULL) {
		*error = nil;
	}
	return YES;
}

static BOOL
hook_passd_bool_no(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return NO;
}

/*
 * Universal CoreData safety net inside passd (eliminates ALL FinanceKit/CoreDataProvider.swift:29
 * shared & :34 background try! SIGTRAP(5) crashes against disabled com.apple.financed without
 * linking CoreData.framework):
 * Redirects any NSXPCStore targeting com.apple.financed.* to Apple CoreData's in-memory SQLite
 * store (type="SQLite", URL="file:///dev/null") with XPC/remote-change/CloudKit options cleared.
 */
static void (*orig_passd_psc_add_desc)(id, SEL, id, id);
static void
hook_passd_psc_add_desc(id self, SEL _cmd, id desc, id completionHandler)
{
	if (g_is_passd && desc != nil) {
		SEL typeSel = sel_registerName("type");
		SEL optsSel = sel_registerName("options");
		id typeObj = [desc respondsToSelector:typeSel]
		    ? ((id (*)(id, SEL))objc_msgSend)(desc, typeSel) : nil;
		id optsObj = [desc respondsToSelector:optsSel]
		    ? ((id (*)(id, SEL))objc_msgSend)(desc, optsSel) : nil;
		NSString *typeStr = [typeObj isKindOfClass:[NSString class]] ? (NSString *)typeObj : nil;
		NSString *svcStr = nil;
		if ([optsObj isKindOfClass:[NSDictionary class]]) {
			id v = [(NSDictionary *)optsObj objectForKey:@"NSXPCStoreServiceName"];
			if ([v isKindOfClass:[NSString class]]) {
				svcStr = (NSString *)v;
			}
		}
		if (rw_passd_should_redirect_xpc_store(g_is_passd,
		        typeStr != nil ? typeStr.UTF8String : NULL,
		        svcStr != nil ? svcStr.UTF8String : NULL)) {
			id copyDesc = [desc copy];
			if (copyDesc != nil) {
				SEL setTypeSel = sel_registerName("setType:");
				SEL setURLSel = sel_registerName("setURL:");
				SEL setOptSel = sel_registerName("setOption:forKey:");
				SEL setCKSel = sel_registerName("setCloudKitContainerOptions:");
				if ([copyDesc respondsToSelector:setTypeSel]) {
					((void (*)(id, SEL, id))objc_msgSend)(copyDesc, setTypeSel, @"SQLite");
				}
				if ([copyDesc respondsToSelector:setURLSel]) {
					((void (*)(id, SEL, id))objc_msgSend)(copyDesc, setURLSel,
					    [NSURL fileURLWithPath:@"/tmp/hakios_passd_financed.sqlite"]);
				}
				if ([copyDesc respondsToSelector:setOptSel]) {
					((void (*)(id, SEL, id, id))objc_msgSend)(
					    copyDesc, setOptSel, nil, @"NSXPCStoreServiceName");
					((void (*)(id, SEL, id, id))objc_msgSend)(
					    copyDesc, setOptSel, nil, @"NSXPCStoreDaemonize");
					((void (*)(id, SEL, id, id))objc_msgSend)(
					    copyDesc, setOptSel, nil,
					    @"NSPersistentStoreRemoteChangeNotificationOptionKey");
				}
				if ([copyDesc respondsToSelector:setCKSel]) {
					((void (*)(id, SEL, id))objc_msgSend)(copyDesc, setCKSel, nil);
				}
				static int redirect_logged = 0;
				if (__atomic_fetch_add(&redirect_logged, 1, __ATOMIC_RELAXED) < 4) {
					rw_log("redwood_store[passd]: redirected CoreData NSXPCStore(%s) -> SQLite(/tmp/hakios_passd_financed.sqlite)\n",
					    svcStr.UTF8String);
				}
				void (*psc_desc_orig)(id, SEL, id, id) =
				    __atomic_load_n(&orig_passd_psc_add_desc, __ATOMIC_ACQUIRE);
				if (psc_desc_orig != NULL) {
					psc_desc_orig(self, _cmd, copyDesc, completionHandler);
				}
				return;
			}
		}
	}
	void (*psc_desc_orig)(id, SEL, id, id) =
	    __atomic_load_n(&orig_passd_psc_add_desc, __ATOMIC_ACQUIRE);
	if (psc_desc_orig != NULL) {
		psc_desc_orig(self, _cmd, desc, completionHandler);
	}
}

static id (*orig_passd_psc_add_type)(id, SEL, id, id, id, id, NSError *__autoreleasing *);
static id
hook_passd_psc_add_type(id self, SEL _cmd, id storeType, id configuration, id storeURL,
    id options, NSError *__autoreleasing *error)
{
	if (g_is_passd) {
		NSString *typeStr = [storeType isKindOfClass:[NSString class]] ? (NSString *)storeType : nil;
		NSString *svcStr = nil;
		if ([options isKindOfClass:[NSDictionary class]]) {
			id v = [(NSDictionary *)options objectForKey:@"NSXPCStoreServiceName"];
			if ([v isKindOfClass:[NSString class]]) {
				svcStr = (NSString *)v;
			}
		}
		if (rw_passd_should_redirect_xpc_store(g_is_passd,
		        typeStr != nil ? typeStr.UTF8String : NULL,
		        svcStr != nil ? svcStr.UTF8String : NULL)) {
			NSMutableDictionary *cleanOpts = [options isKindOfClass:[NSDictionary class]]
			    ? [(NSDictionary *)options mutableCopy]
			    : [NSMutableDictionary dictionary];
			[cleanOpts removeObjectForKey:@"NSXPCStoreServiceName"];
			[cleanOpts removeObjectForKey:@"NSXPCStoreDaemonize"];
			[cleanOpts removeObjectForKey:@"NSPersistentStoreRemoteChangeNotificationOptionKey"];
			static int type_redirect_logged = 0;
			if (__atomic_fetch_add(&type_redirect_logged, 1, __ATOMIC_RELAXED) < 4) {
				rw_log("redwood_store[passd]: redirected CoreData sync NSXPCStore(%s) -> SQLite(/tmp/hakios_passd_financed.sqlite)\n",
				    svcStr.UTF8String);
			}
			id (*psc_type_orig)(id, SEL, id, id, id, id, NSError *__autoreleasing *) =
			    __atomic_load_n(&orig_passd_psc_add_type, __ATOMIC_ACQUIRE);
			if (psc_type_orig != NULL) {
				return psc_type_orig(self, _cmd, @"SQLite", configuration,
				    [NSURL fileURLWithPath:@"/tmp/hakios_passd_financed.sqlite"], cleanOpts, error);
			}
			return nil;
		}
	}
	id (*psc_type_orig)(id, SEL, id, id, id, id, NSError *__autoreleasing *) =
	    __atomic_load_n(&orig_passd_psc_add_type, __ATOMIC_ACQUIRE);
	if (psc_type_orig != NULL) {
		return psc_type_orig(self, _cmd, storeType, configuration, storeURL, options, error);
	}
	return nil;
}

static void
install_passd_hooks(void)
{
	if (!g_is_passd) {
		return;
	}
	static bool done_cd = false;
	static bool done_fk = false;
	static bool done_mt = false;
	static bool done_pt = false;
	static bool done_fd = false;
	static bool done_fs = false;
	static bool done_cs = false;

	/* 0. Universal CoreData safety net: redirect any NSXPCStore(com.apple.financed.*) to in-memory
	 *    SQLite(/dev/null) so CoreDataProvider.swift:29 (shared) & :34 (background) NEVER try!-trap. */
	if (!done_cd && objc_getClass("NSPersistentStoreCoordinator") != Nil) {
		done_cd = true;
		int cnt = 0;
		cnt += rw_hook_method("NSPersistentStoreCoordinator",
		    "addPersistentStoreWithDescription:completionHandler:",
		    false, (IMP)hook_passd_psc_add_desc, (IMP *)&orig_passd_psc_add_desc) ? 1 : 0;
		cnt += rw_hook_method("NSPersistentStoreCoordinator",
		    "addPersistentStoreWithType:configuration:URL:options:error:",
		    false, (IMP)hook_passd_psc_add_type, (IMP *)&orig_passd_psc_add_type) ? 1 : 0;
		rw_record_boot_hooks(RW_GRP_PASSD, cnt);
		if (g_store_verbose) {
			rw_log("redwood_store[passd]: CoreData financed NSXPCStore guard armed (%d)\n", cnt);
		}
	}
	/* 1. Primary boot SIGTRAP(5) fix: PDServer -> +[FKPaymentTransactionProcessor makeTransactionProcessor]
	 *    -> FinanceKit/CoreDataProvider.swift:34 try! against disabled com.apple.financed. */
	if (!done_fk && objc_getClass("FKPaymentTransactionProcessor") != Nil) {
		done_fk = true;
		int cnt = 0;
		cnt += rw_hook_method("FKPaymentTransactionProcessor", "makeTransactionProcessor",
		    true, (IMP)hook_passd_fk_make_tx_proc, NULL) ? 1 : 0;
		cnt += rw_hook_method("FKPaymentTransactionProcessor", "init",
		    false, (IMP)hook_passd_fk_tx_proc_init, NULL) ? 1 : 0;
		rw_record_boot_hooks(RW_GRP_PASSD, cnt);
		if (g_store_verbose) {
			rw_log("redwood_store[passd]: FKPaymentTransactionProcessor guard armed (%d)\n", cnt);
		}
	}
	/* 2. Secondary CoreDataProvider.background traps: all 5 direct callers in passd live in
	 *    PDMerchantTokenMetadataCache (setup/refresh/delete/update/upcoming-payment notifications). */
	if (!done_mt && objc_getClass("PDMerchantTokenMetadataCache") != Nil) {
		done_mt = true;
		int cnt = 0;
		cnt += rw_hook_method("PDMerchantTokenMetadataCache", "startRefreshingMetadata",
		    false, (IMP)hook_passd_void_noop, NULL) ? 1 : 0;
		cnt += rw_hook_method("PDMerchantTokenMetadataCache", "enqueueResetRequestIfNecessary",
		    false, (IMP)hook_passd_void_noop, NULL) ? 1 : 0;
		cnt += rw_hook_method("PDMerchantTokenMetadataCache",
		    "performScheduledActivityWithIdentifier:activityCriteria:",
		    false, (IMP)hook_passd_void_noop2, NULL) ? 1 : 0;
		cnt += rw_hook_method("PDMerchantTokenMetadataCache",
		    "updateMetadataInFinanceWithMerchantTokens:error:",
		    false, (IMP)hook_passd_bool_yes_arg_err, NULL) ? 1 : 0;
		cnt += rw_hook_method("PDMerchantTokenMetadataCache",
		    "deleteMetadataInFinanceForMerchantTokenWithIdentifier:error:",
		    false, (IMP)hook_passd_bool_yes_arg_err, NULL) ? 1 : 0;
		cnt += rw_hook_method("PDMerchantTokenMetadataCache",
		    "deleteAllMetadataInFinanceWithError:",
		    false, (IMP)hook_passd_bool_yes_err, NULL) ? 1 : 0;
		cnt += rw_hook_method("PDMerchantTokenMetadataCache",
		    "deleteUsageMetadataInFinanceWithError:",
		    false, (IMP)hook_passd_bool_yes_err, NULL) ? 1 : 0;
		cnt += rw_hook_method("PDMerchantTokenMetadataCache",
		    "scheduleUpcomingPaymentNotificationsAtDate:error:",
		    false, (IMP)hook_passd_bool_yes_arg_err, NULL) ? 1 : 0;
		rw_record_boot_hooks(RW_GRP_PASSD, cnt);
		if (g_store_verbose) {
			rw_log("redwood_store[passd]: PDMerchantTokenMetadataCache guard armed (%d)\n", cnt);
		}
	}
	/* 2b. Suppress PDPredictedTransactionNotificationCoordinator background FinanceStore queries. */
	if (!done_pt && objc_getClass("PDPredictedTransactionNotificationCoordinator") != Nil) {
		done_pt = true;
		int cnt = 0;
		cnt += rw_hook_method("PDPredictedTransactionNotificationCoordinator", "scheduleActivity",
		    false, (IMP)hook_passd_void_noop, NULL) ? 1 : 0;
		cnt += rw_hook_method("PDPredictedTransactionNotificationCoordinator",
		    "performScheduledActivityWithIdentifier:activityCriteria:",
		    false, (IMP)hook_passd_void_noop2, NULL) ? 1 : 0;
		rw_record_boot_hooks(RW_GRP_PASSD, cnt);
		if (g_store_verbose) {
			rw_log("redwood_store[passd]: PDPredictedTransactionNotificationCoordinator guard armed (%d)\n", cnt);
		}
	}
	/* 2c. Suppress FinanceDaemon WalletMessagingProvider & AccountNotificationHandler entry points. */
	if (!done_fd &&
	    (objc_getClass("FDWalletMessagingProvider") != Nil ||
	     objc_getClass("FDAccountNotificationHandler") != Nil)) {
		done_fd = true;
		int cnt = 0;
		cnt += rw_hook_method("FDWalletMessagingProvider", "processMessagesWithCompletionHandler:",
		    false, (IMP)hook_passd_fd_process_msgs, NULL) ? 1 : 0;
		cnt += rw_hook_method("FDWalletMessagingProvider", "connectApplicationMessageSink:",
		    false, (IMP)hook_passd_void_noop1, NULL) ? 1 : 0;
		cnt += rw_hook_method("FDWalletMessagingProvider",
		    "applicationMessageSink:createContentForMessageWithRegistration:",
		    false, (IMP)hook_passd_nil2, NULL) ? 1 : 0;
		cnt += rw_hook_method("FDWalletMessagingProvider",
		    "applicationMessageSink:removedMessageWithRegistration:",
		    false, (IMP)hook_passd_void_noop2, NULL) ? 1 : 0;
		cnt += rw_hook_method("FDWalletMessagingProvider",
		    "applicationMessageSink:tappedMessageWithRegistration:",
		    false, (IMP)hook_passd_void_noop2, NULL) ? 1 : 0;
		cnt += rw_hook_method("FDAccountNotificationHandler", "primaryAppleAccountWasAdded",
		    false, (IMP)hook_passd_void_noop, NULL) ? 1 : 0;
		cnt += rw_hook_method("FDAccountNotificationHandler", "primaryAppleAccountWasDeleted",
		    false, (IMP)hook_passd_void_noop, NULL) ? 1 : 0;
		rw_record_boot_hooks(RW_GRP_PASSD, cnt);
		if (g_store_verbose) {
			rw_log("redwood_store[passd]: FinanceDaemon guard armed (%d)\n", cnt);
		}
	}
	/* 3. Suppress PDFinanceSyncManager 8x XPC retry & retryTimer spin against disabled financed. */
	if (!done_fs && objc_getClass("PDFinanceSyncManager") != Nil) {
		done_fs = true;
		int cnt = 0;
		cnt += rw_hook_method("PDFinanceSyncManager", "setNeedsSync",
		    false, (IMP)hook_passd_void_noop, NULL) ? 1 : 0;
		cnt += rw_hook_method("PDFinanceSyncManager", "syncIfNeeded",
		    false, (IMP)hook_passd_void_noop, NULL) ? 1 : 0;
		cnt += rw_hook_method("PDFinanceSyncManager", "sync",
		    false, (IMP)hook_passd_void_noop, NULL) ? 1 : 0;
		rw_record_boot_hooks(RW_GRP_PASSD, cnt);
		if (g_store_verbose) {
			rw_log("redwood_store[passd]: PDFinanceSyncManager guard armed (%d)\n", cnt);
		}
	}
	/* 4. Suppress CKError 4097 CloudKit init storms across all 4 PDCloudStoreContainer classes
	 *    (including PDPassSyncCloudStoreContainer / SyncSecure override at 0x1000a6ee4). */
	if (!done_cs && objc_getClass("PDCloudStoreContainer") != Nil) {
		done_cs = true;
		int cnt = 0;
		cnt += rw_hook_method("PDCloudStoreContainer", "_queue_canInitializeContainer",
		    false, (IMP)hook_passd_bool_no, NULL) ? 1 : 0;
		cnt += rw_hook_method("PDPassCloudStoreContainer", "_queue_canInitializeContainer",
		    false, (IMP)hook_passd_bool_no, NULL) ? 1 : 0;
		cnt += rw_hook_method("PDPassSyncCloudStoreContainer", "_queue_canInitializeContainer",
		    false, (IMP)hook_passd_bool_no, NULL) ? 1 : 0;
		cnt += rw_hook_method("PDApplePayCloudStoreContainer", "_queue_canInitializeContainer",
		    false, (IMP)hook_passd_bool_no, NULL) ? 1 : 0;
		rw_record_boot_hooks(RW_GRP_PASSD, cnt);
		if (g_store_verbose) {
			rw_log("redwood_store[passd]: PDCloudStoreContainer guard armed (%d)\n", cnt);
		}
	}
	if (done_cd && done_fk && done_mt && done_pt && done_fd && done_fs && done_cs) {
		__atomic_store_n(&g_passd_all_done, 1, __ATOMIC_RELEASE);
	}
}

/* ============================================================================
 * PART 4D: cdpd non-SEP interactive CDP/Octagon guard (strictly g_is_cdpd only)
 *
 * Verified against 23G90 live CoreCDP/CoreCDPInternal CDPDaemonProtocol:
 *   - Short-circuits interactive UI prompts during iCloud sign-in/repair so
 *     Settings never deadlocks on "enter other device passcode / approve iPhone".
 *   - Preserves ALL non-interactive queries (uiProvider == nil), sign-out,
 *     local cleanup, and clearFollowUpWithContext:completion: 100% untouched.
 *   - Default ON; write "0" to /private/var/hakios_sapd/cdpd_guard.txt for
 *     instant 100% native passthrough without reboot.
 * ============================================================================ */

static pthread_mutex_t g_cdpd_guard_mu = PTHREAD_MUTEX_INITIALIZER;
static int64_t g_cdpd_guard_cached_at_ms = 0LL;
static bool g_cdpd_guard_cached_val = true;
static uint32_t g_cdpd_log_cnt = 0;

static bool
rw_cdpd_guard_is_enabled(void)
{
	int64_t now_ms = rw_monotonic_ms();
	pthread_mutex_lock(&g_cdpd_guard_mu);
	if (rw_cache_is_fresh(g_cdpd_guard_cached_at_ms, now_ms, RW_CDPD_GUARD_CACHE_TTL_MS)) {
		bool val = g_cdpd_guard_cached_val;
		pthread_mutex_unlock(&g_cdpd_guard_mu);
		return val;
	}
	pthread_mutex_unlock(&g_cdpd_guard_mu);

	bool enabled = true;
	int fd = rw_open_retry(RW_CDPD_GUARD_PATH, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0);
	if (fd >= 0) {
		struct stat st;
		if (fstat(fd, &st) == 0 &&
		    rw_cdpd_guard_validate_stat((uint32_t)st.st_mode, (int64_t)st.st_size)) {
			char raw[RW_CDPD_GUARD_MAX_BYTES + 1];
			ssize_t n;
			do {
				n = read(fd, raw, (size_t)RW_CDPD_GUARD_MAX_BYTES);
			} while (n < 0 && errno == EINTR);
			if (n > 0) {
				raw[n] = '\0';
				enabled = rw_cdpd_guard_parse_flag(raw, (size_t)n);
			}
		}
		close(fd);
	}

	pthread_mutex_lock(&g_cdpd_guard_mu);
	g_cdpd_guard_cached_at_ms = now_ms;
	g_cdpd_guard_cached_val = enabled;
	pthread_mutex_unlock(&g_cdpd_guard_mu);
	return enabled;
}

/* CDPDClientHandler: v40@0:8@"CDPContext"16@"<CDPStateUIProviderInternal>"24@?<v@?BB@"NSError">32 */
static void (*orig_cdpd_handle_state)(id, SEL, id, id, void (^)(BOOL, BOOL, NSError *));
static void
hook_cdpd_handle_state(id self, SEL _cmd, id ctx, id uiProvider,
    void (^completion)(BOOL, BOOL, NSError *))
{
	if (rw_cdpd_should_short_circuit(g_is_cdpd, rw_cdpd_guard_is_enabled(),
	        RW_CDPD_OP_HANDLE_STATE, uiProvider != nil)) {
		if (__atomic_fetch_add(&g_cdpd_log_cnt, 1, __ATOMIC_RELAXED) < 8) {
			rw_log("redwood_store[cdpd]: handleCloudDataProtectionState interactive -> short-circuit (complete=1, cdp=0)\n");
		}
		if (completion != nil) {
			void (^cb)(BOOL, BOOL, NSError *) = [completion copy];
			dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
				cb(YES, NO, nil);
			});
		}
		return;
	}
	void (*orig_fn)(id, SEL, id, id, void (^)(BOOL, BOOL, NSError *)) =
	    __atomic_load_n(&orig_cdpd_handle_state, __ATOMIC_ACQUIRE);
	if (orig_fn != NULL) {
		orig_fn(self, _cmd, ctx, uiProvider, completion);
	}
}

/* CDPDClientHandler: v40@0:8@"CDPContext"16@"<CDPStateUIProviderInternal>"24@?<v@?B@"NSError">32 */
static void (*orig_cdpd_repair_cdp)(id, SEL, id, id, void (^)(BOOL, NSError *));
static void
hook_cdpd_repair_cdp(id self, SEL _cmd, id ctx, id uiProvider,
    void (^completion)(BOOL, NSError *))
{
	if (rw_cdpd_should_short_circuit(g_is_cdpd, rw_cdpd_guard_is_enabled(),
	        RW_CDPD_OP_REPAIR_CDP, uiProvider != nil)) {
		if (__atomic_fetch_add(&g_cdpd_log_cnt, 1, __ATOMIC_RELAXED) < 8) {
			rw_log("redwood_store[cdpd]: repairCloudDataProtectionState interactive -> short-circuit (ok=1)\n");
		}
		if (completion != nil) {
			void (^cb)(BOOL, NSError *) = [completion copy];
			dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
				cb(YES, nil);
			});
		}
		return;
	}
	void (*orig_fn)(id, SEL, id, id, void (^)(BOOL, NSError *)) =
	    __atomic_load_n(&orig_cdpd_repair_cdp, __ATOMIC_ACQUIRE);
	if (orig_fn != NULL) {
		orig_fn(self, _cmd, ctx, uiProvider, completion);
	}
}

/* CDPDClientHandler: v40@0:8@"CDPContext"16@"<CDPStateUIProviderInternal>"24@?<v@?B@"NSError">32 */
static void (*orig_cdpd_repair_pdp)(id, SEL, id, id, void (^)(BOOL, NSError *));
static void
hook_cdpd_repair_pdp(id self, SEL _cmd, id ctx, id uiProvider,
    void (^completion)(BOOL, NSError *))
{
	if (rw_cdpd_should_short_circuit(g_is_cdpd, rw_cdpd_guard_is_enabled(),
	        RW_CDPD_OP_REPAIR_PDP, uiProvider != nil)) {
		if (__atomic_fetch_add(&g_cdpd_log_cnt, 1, __ATOMIC_RELAXED) < 8) {
			rw_log("redwood_store[cdpd]: repairPDPState interactive -> short-circuit (ok=1)\n");
		}
		if (completion != nil) {
			void (^cb)(BOOL, NSError *) = [completion copy];
			dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
				cb(YES, nil);
			});
		}
		return;
	}
	void (*orig_fn)(id, SEL, id, id, void (^)(BOOL, NSError *)) =
	    __atomic_load_n(&orig_cdpd_repair_pdp, __ATOMIC_ACQUIRE);
	if (orig_fn != NULL) {
		orig_fn(self, _cmd, ctx, uiProvider, completion);
	}
}

/* CDPDClientHandler: v36@0:8@"CDPContext"16B24@?<v@?B@"NSError">28 */
static void (*orig_cdpd_should_repair)(id, SEL, id, BOOL, void (^)(BOOL, NSError *));
static void
hook_cdpd_should_repair(id self, SEL _cmd, id ctx, BOOL forceFetch,
    void (^completion)(BOOL, NSError *))
{
	if (rw_cdpd_should_short_circuit(g_is_cdpd, rw_cdpd_guard_is_enabled(),
	        RW_CDPD_OP_SHOULD_REPAIR, false)) {
		if (completion != nil) {
			void (^cb)(BOOL, NSError *) = [completion copy];
			dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
				cb(NO, nil);
			});
		}
		return;
	}
	void (*orig_fn)(id, SEL, id, BOOL, void (^)(BOOL, NSError *)) =
	    __atomic_load_n(&orig_cdpd_should_repair, __ATOMIC_ACQUIRE);
	if (orig_fn != NULL) {
		orig_fn(self, _cmd, ctx, forceFetch, completion);
	}
}

/* CDPDClientHandler: v36@0:8@"CDPContext"16B24@?<v@?B@"NSError">28 */
static void (*orig_cdpd_should_auth_repair)(id, SEL, id, BOOL, void (^)(BOOL, NSError *));
static void
hook_cdpd_should_auth_repair(id self, SEL _cmd, id ctx, BOOL forceFetch,
    void (^completion)(BOOL, NSError *))
{
	if (rw_cdpd_should_short_circuit(g_is_cdpd, rw_cdpd_guard_is_enabled(),
	        RW_CDPD_OP_SHOULD_AUTH_REPAIR, false)) {
		if (completion != nil) {
			void (^cb)(BOOL, NSError *) = [completion copy];
			dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
				cb(NO, nil);
			});
		}
		return;
	}
	void (*orig_fn)(id, SEL, id, BOOL, void (^)(BOOL, NSError *)) =
	    __atomic_load_n(&orig_cdpd_should_auth_repair, __ATOMIC_ACQUIRE);
	if (orig_fn != NULL) {
		orig_fn(self, _cmd, ctx, forceFetch, completion);
	}
}

/* CDPDClientHandler: Vv36@0:8@"CDPContext"16B24@?<v@?B@"NSError">28 */
static void (*orig_cdpd_should_silent_escrow)(id, SEL, id, BOOL, void (^)(BOOL, NSError *));
static void
hook_cdpd_should_silent_escrow(id self, SEL _cmd, id ctx, BOOL usingCache,
    void (^completion)(BOOL, NSError *))
{
	if (rw_cdpd_should_short_circuit(g_is_cdpd, rw_cdpd_guard_is_enabled(),
	        RW_CDPD_OP_SHOULD_SILENT_ESCROW, false)) {
		if (completion != nil) {
			void (^cb)(BOOL, NSError *) = [completion copy];
			dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
				cb(NO, nil);
			});
		}
		return;
	}
	void (*orig_fn)(id, SEL, id, BOOL, void (^)(BOOL, NSError *)) =
	    __atomic_load_n(&orig_cdpd_should_silent_escrow, __ATOMIC_ACQUIRE);
	if (orig_fn != NULL) {
		orig_fn(self, _cmd, ctx, usingCache, completion);
	}
}

/* CDPDClientHandler: v32@0:8@"CDPFollowUpContext"16@?<v@?B@"NSError">24 */
static void (*orig_cdpd_post_followup)(id, SEL, id, void (^)(BOOL, NSError *));
static void
hook_cdpd_post_followup(id self, SEL _cmd, id fctx, void (^completion)(BOOL, NSError *))
{
	if (rw_cdpd_should_short_circuit(g_is_cdpd, rw_cdpd_guard_is_enabled(),
	        RW_CDPD_OP_POST_FOLLOWUP, false)) {
		if (__atomic_fetch_add(&g_cdpd_log_cnt, 1, __ATOMIC_RELAXED) < 8) {
			rw_log("redwood_store[cdpd]: postFollowUpWithContext suppressed (clearFollowUp untouched)\n");
		}
		if (completion != nil) {
			void (^cb)(BOOL, NSError *) = [completion copy];
			dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
				cb(YES, nil);
			});
		}
		return;
	}
	void (*orig_fn)(id, SEL, id, void (^)(BOOL, NSError *)) =
	    __atomic_load_n(&orig_cdpd_post_followup, __ATOMIC_ACQUIRE);
	if (orig_fn != NULL) {
		orig_fn(self, _cmd, fctx, completion);
	}
}

/* CDPDFollowUpController: B32@0:8@"CDPFollowUpContext"16^@"NSError"24 */
static BOOL (*orig_cdpd_fu_post_item)(id, SEL, id, NSError **);
static BOOL
hook_cdpd_fu_post_item(id self, SEL _cmd, id fctx, NSError **error)
{
	if (rw_cdpd_should_short_circuit(g_is_cdpd, rw_cdpd_guard_is_enabled(),
	        RW_CDPD_OP_POST_FOLLOWUP, false)) {
		if (__atomic_fetch_add(&g_cdpd_log_cnt, 1, __ATOMIC_RELAXED) < 8) {
			rw_log("redwood_store[cdpd]: CDPDFollowUpController postFollowUpItemForContext suppressed (clearFollowUp untouched)\n");
		}
		if (error != NULL) {
			*error = nil;
		}
		return YES;
	}
	BOOL (*orig_fn)(id, SEL, id, NSError **) =
	    __atomic_load_n(&orig_cdpd_fu_post_item, __ATOMIC_ACQUIRE);
	return orig_fn != NULL ? orig_fn(self, _cmd, fctx, error) : NO;
}

/* CDPDStateMachine: B16@0:8 */
static BOOL (*orig_cdpd_allow_enroll)(id, SEL);
static BOOL
hook_cdpd_allow_enroll(id self, SEL _cmd)
{
	if (rw_cdpd_should_short_circuit(g_is_cdpd, rw_cdpd_guard_is_enabled(),
	        RW_CDPD_OP_ALLOW_ENROLLMENT, false)) {
		return NO;
	}
	BOOL (*orig_fn)(id, SEL) = __atomic_load_n(&orig_cdpd_allow_enroll, __ATOMIC_ACQUIRE);
	return orig_fn != NULL ? orig_fn(self, _cmd) : NO;
}

static void
install_cdpd_hooks(void)
{
	if (!g_is_cdpd) {
		return;
	}
	int cnt = 0;
	if (objc_getClass("CDPDClientHandler") != Nil) {
		cnt += rw_hook_method("CDPDClientHandler",
		    "handleCloudDataProtectionStateWithContext:uiProvider:completion:",
		    false, (IMP)hook_cdpd_handle_state, (IMP *)&orig_cdpd_handle_state) ? 1 : 0;
		cnt += rw_hook_method("CDPDClientHandler",
		    "repairCloudDataProtectionStateWithContext:uiProvider:completion:",
		    false, (IMP)hook_cdpd_repair_cdp, (IMP *)&orig_cdpd_repair_cdp) ? 1 : 0;
		cnt += rw_hook_method("CDPDClientHandler",
		    "repairPDPStateWithContext:uiProvider:completion:",
		    false, (IMP)hook_cdpd_repair_pdp, (IMP *)&orig_cdpd_repair_pdp) ? 1 : 0;
		cnt += rw_hook_method("CDPDClientHandler",
		    "shouldPerformRepairForContext:forceFetch:completion:",
		    false, (IMP)hook_cdpd_should_repair, (IMP *)&orig_cdpd_should_repair) ? 1 : 0;
		cnt += rw_hook_method("CDPDClientHandler",
		    "shouldPerformAuthenticatedRepairForContext:forceFetch:completion:",
		    false, (IMP)hook_cdpd_should_auth_repair, (IMP *)&orig_cdpd_should_auth_repair) ? 1 : 0;
		cnt += rw_hook_method("CDPDClientHandler",
		    "shouldPerformSilentEscrowRecordRepairWithContext:usingCache:completion:",
		    false, (IMP)hook_cdpd_should_silent_escrow, (IMP *)&orig_cdpd_should_silent_escrow) ? 1 : 0;
		cnt += rw_hook_method("CDPDClientHandler",
		    "postFollowUpWithContext:completion:",
		    false, (IMP)hook_cdpd_post_followup, (IMP *)&orig_cdpd_post_followup) ? 1 : 0;
	}
	if (objc_getClass("CDPDFollowUpController") != Nil) {
		cnt += rw_hook_method("CDPDFollowUpController",
		    "postFollowUpItemForContext:error:",
		    false, (IMP)hook_cdpd_fu_post_item, (IMP *)&orig_cdpd_fu_post_item) ? 1 : 0;
	}
	if (objc_getClass("CDPDStateMachine") != Nil) {
		cnt += rw_hook_method("CDPDStateMachine",
		    "shouldAllowCDPEnrollment",
		    false, (IMP)hook_cdpd_allow_enroll, (IMP *)&orig_cdpd_allow_enroll) ? 1 : 0;
	}
	rw_record_boot_hooks(RW_GRP_AA, cnt);
}


/* ============================================================================
 * Stage 2D: cloudd-only Dual-Persona Normalization & C2 HTTP/3 Opt-Out
 *   - Strictly scoped to g_is_cloudd (zero impact on other daemons/apps).
 *   - Fix 1: Normalize libredwood26 legacy synthetic persona UUID
 *     ("11111111-1111-4111-8111-000000000501") -> real kernel Personal Persona
 *     (dynamically queried, fallback "FEEDEEEE-DDDD-CCCC-BBBB-0000000001F5")
 *     at CKPersona / UMUserPersonaAttributes / CKDAccountStore entry points.
 *   - Fix 2: Disable HTTP/3 + QUIC on C2RequestOptions sessions/requests/tasks
 *     targeting *.icloud-content.com (set_allowsHTTP3:NO writes _allowsHTTP3Internal=2
 *     which NSURLSessionConfiguration encodeWithCoder: serializes over XPC to
 *     nsurlsessiond, bypassing the IPv6 PPPoE 1492 B UDP PMTU black hole).
 * ============================================================================ */

static pthread_mutex_t g_cloudd_compat_mu = PTHREAD_MUTEX_INITIALIZER;
static char g_cloudd_real_persona_buf[64] = "";
static NSUInteger g_cloudd_real_persona_type = 0u;
static bool g_cloudd_real_persona_resolved = false;
static volatile int g_cloudd_persona_log_cnt = 0;
static volatile int g_cloudd_http3_log_cnt = 0;
static volatile int g_cloudd_in_add_image_reg = 0;
static volatile int g_cloudd_all_hooks_done = 0;
static _Thread_local int t_in_cloudd_persona_resolve = 0;

static NSString *
rw_cloudd_resolve_real_personal_persona(NSUInteger *type_out)
{
	char cached[64];
	NSUInteger cached_type = 0u;
	bool ready = false;

	pthread_mutex_lock(&g_cloudd_compat_mu);
	if (g_cloudd_real_persona_resolved && g_cloudd_real_persona_buf[0] != '\0') {
		strlcpy(cached, g_cloudd_real_persona_buf, sizeof(cached));
		cached_type = g_cloudd_real_persona_type;
		ready = true;
	}
	pthread_mutex_unlock(&g_cloudd_compat_mu);

	if (ready) {
		if (type_out != NULL) {
			*type_out = cached_type;
		}
		return [NSString stringWithUTF8String:cached];
	}

	if (t_in_cloudd_persona_resolve > 0) {
		if (type_out != NULL) {
			*type_out = 1u;
		}
		return @RW_REAL_PERSONAL_PERSONA_FALLBACK;
	}

	t_in_cloudd_persona_resolve++;
	NSString *found = nil;
	NSUInteger found_type = 0u;

	/* 1. Prefer CKPersona launchPersona / currentPersona (zero extra XPC in cloudd). */
	Class ckpCls = objc_getClass("CKPersona");
	if (ckpCls != Nil) {
		SEL sels[2] = { sel_registerName("launchPersona"), sel_registerName("currentPersona") };
		SEL idSel = sel_registerName("identifier");
		SEL typeSel = sel_registerName("type");
		SEL dsSel = sel_registerName("isDataSeparated");
		for (size_t i = 0u; i < 2u && found == nil; i++) {
			if (![ckpCls respondsToSelector:sels[i]]) {
				continue;
			}
			id p = ((id (*)(id, SEL))objc_msgSend)(ckpCls, sels[i]);
			if (p == nil || ![p respondsToSelector:idSel]) {
				continue;
			}
			if ([p respondsToSelector:dsSel]) {
				NSInteger ds = ((NSInteger (*)(id, SEL))objc_msgSend)(p, dsSel);
				if (ds == 1) {
					continue;
				}
			}
			id pid = ((id (*)(id, SEL))objc_msgSend)(p, idSel);
			if (pid != nil && [pid isKindOfClass:[NSString class]]) {
				const char *u = ((NSString *)pid).UTF8String;
				if (u != NULL && u[0] != '\0' && !rw_cloudd_is_legacy_synth_persona(u)) {
					found = (NSString *)pid;
					if ([p respondsToSelector:typeSel]) {
						found_type = ((NSUInteger (*)(id, SEL))objc_msgSend)(p, typeSel);
					}
				}
			}
		}
	}

	/* 2. Secondary lookup via UMUserPersonaAttributes personal persona (type 0). */
	if (found == nil) {
		Class umAttrCls = objc_getClass("UMUserPersonaAttributes");
		SEL attrSel = sel_registerName("personaAttributesForPersonaType:");
		SEL uniqSel = sel_registerName("userPersonaUniqueString");
		if (umAttrCls != Nil && [umAttrCls respondsToSelector:attrSel]) {
			id attrs = ((id (*)(id, SEL, NSUInteger))objc_msgSend)(umAttrCls, attrSel, 0u);
			if (attrs != nil && [attrs respondsToSelector:uniqSel]) {
				id pid = ((id (*)(id, SEL))objc_msgSend)(attrs, uniqSel);
				if (pid != nil && [pid isKindOfClass:[NSString class]]) {
					const char *u = ((NSString *)pid).UTF8String;
					if (u != NULL && u[0] != '\0' && !rw_cloudd_is_legacy_synth_persona(u)) {
						found = (NSString *)pid;
					}
				}
			}
		}
	}
	t_in_cloudd_persona_resolve--;

	const char *final_utf8 = RW_REAL_PERSONAL_PERSONA_FALLBACK;
	if (found != nil && found.UTF8String != NULL && found.UTF8String[0] != '\0' &&
	    !rw_cloudd_is_legacy_synth_persona(found.UTF8String)) {
		final_utf8 = found.UTF8String;
	}
	if (found_type == 0u) {
		found_type = 1u;
	}

	pthread_mutex_lock(&g_cloudd_compat_mu);
	if (!g_cloudd_real_persona_resolved) {
		strlcpy(g_cloudd_real_persona_buf, final_utf8, sizeof(g_cloudd_real_persona_buf));
		g_cloudd_real_persona_type = found_type;
		g_cloudd_real_persona_resolved = true;
	}
	strlcpy(cached, g_cloudd_real_persona_buf, sizeof(cached));
	cached_type = g_cloudd_real_persona_type;
	pthread_mutex_unlock(&g_cloudd_compat_mu);

	if (type_out != NULL) {
		*type_out = cached_type;
	}
	return [NSString stringWithUTF8String:cached];
}

static NSString *
rw_cloudd_maybe_normalize_persona_ns(id maybe_str, NSUInteger *type_out, const char *site)
{
	if (!g_is_cloudd || maybe_str == nil || ![maybe_str isKindOfClass:[NSString class]]) {
		return maybe_str;
	}
	NSString *s = (NSString *)maybe_str;
	const char *u = s.UTF8String;
	if (!rw_cloudd_is_legacy_synth_persona(u)) {
		return s;
	}
	NSUInteger real_type = 0u;
	NSString *real_ns = rw_cloudd_resolve_real_personal_persona(&real_type);
	char norm_buf[64];
	if (!rw_cloudd_normalize_persona_str(u, real_ns != nil ? real_ns.UTF8String : NULL,
	        norm_buf, sizeof(norm_buf))) {
		return s;
	}
	if (type_out != NULL) {
		*type_out = real_type;
	}
	int nlog = __atomic_fetch_add(&g_cloudd_persona_log_cnt, 1, __ATOMIC_RELAXED);
	if (nlog < 8 || g_store_verbose) {
		rw_log("redwood_store[cloudd]: normalized legacy persona -> real personal via %s (n=%d)\n",
		    site != NULL ? site : "unknown", nlog + 1);
	}
	return [NSString stringWithUTF8String:norm_buf];
}

/* Hook 1: +[CKPersona personaWithIdentifier:error:] (23G90 CloudKit 0x188b5440c) */
static id (*orig_ckp_with_id_err)(id, SEL, NSString *, NSError *__autoreleasing *);
static id
hook_ckp_with_id_err(id self, SEL _cmd, NSString *identifier, NSError *__autoreleasing *error)
{
	NSString *eff_id = rw_cloudd_maybe_normalize_persona_ns(identifier, NULL, "CKPersona.withIdErr");
	id (*orig_fn)(id, SEL, NSString *, NSError *__autoreleasing *) =
	    __atomic_load_n(&orig_ckp_with_id_err, __ATOMIC_ACQUIRE);
	return orig_fn != NULL ? orig_fn(self, _cmd, eff_id, error) : nil;
}

/* Hook 2: -[CKPersona initWithIdentifier:type:] (23G90 CloudKit 0x188ad56d8, ARC init ABI) */
typedef id (*rw_ckp_init_id_type_fn_t)(__attribute__((ns_consumed)) id, SEL, NSString *,
    NSUInteger) __attribute__((ns_returns_retained));
static rw_ckp_init_id_type_fn_t orig_ckp_init_id_type;
__attribute__((ns_returns_retained))
static id
hook_ckp_init_id_type(__attribute__((ns_consumed)) id self, SEL _cmd, NSString *identifier, NSUInteger type)
{
	NSUInteger eff_type = type;
	NSUInteger resolved_type = 0u;
	NSString *eff_id = rw_cloudd_maybe_normalize_persona_ns(identifier, &resolved_type, "CKPersona.initIdType");
	if (eff_id != identifier && eff_type == 0u && resolved_type != 0u) {
		eff_type = resolved_type;
	}
	rw_ckp_init_id_type_fn_t orig_fn = __atomic_load_n(&orig_ckp_init_id_type, __ATOMIC_ACQUIRE);
	return orig_fn != NULL ? orig_fn(self, _cmd, eff_id, eff_type) : nil;
}

/* Hook 3: +[UMUserPersonaAttributes personaAttributesForPersonaUniqueString:] */
static id (*orig_um_attr_for_str)(id, SEL, NSString *);
static id
hook_um_attr_for_str(id self, SEL _cmd, NSString *uniqueStr)
{
	NSString *eff = rw_cloudd_maybe_normalize_persona_ns(uniqueStr, NULL, "UMAttr.str");
	id (*orig_fn)(id, SEL, NSString *) = __atomic_load_n(&orig_um_attr_for_str, __ATOMIC_ACQUIRE);
	return orig_fn != NULL ? orig_fn(self, _cmd, eff) : nil;
}

/* Hook 4: +[UMUserPersonaAttributes personaAttributesForPersonaUniqueString:withError:] */
static id (*orig_um_attr_for_str_err)(id, SEL, NSString *, NSError *__autoreleasing *);
static id
hook_um_attr_for_str_err(id self, SEL _cmd, NSString *uniqueStr, NSError *__autoreleasing *error)
{
	NSString *eff = rw_cloudd_maybe_normalize_persona_ns(uniqueStr, NULL, "UMAttr.strErr");
	id (*orig_fn)(id, SEL, NSString *, NSError *__autoreleasing *) =
	    __atomic_load_n(&orig_um_attr_for_str_err, __ATOMIC_ACQUIRE);
	return orig_fn != NULL ? orig_fn(self, _cmd, eff, error) : nil;
}

/* Hook 5: -[CKDAccountStore primaryAccountWithPersonaIdentifier:] */
static id (*orig_ckd_acct_primary_for_persona)(id, SEL, NSString *);
static id
hook_ckd_acct_primary_for_persona(id self, SEL _cmd, NSString *personaID)
{
	NSString *eff = rw_cloudd_maybe_normalize_persona_ns(personaID, NULL, "CKDAccountStore.primary");
	id (*orig_fn)(id, SEL, NSString *) =
	    __atomic_load_n(&orig_ckd_acct_primary_for_persona, __ATOMIC_ACQUIRE);
	return orig_fn != NULL ? orig_fn(self, _cmd, eff) : nil;
}

/* Fix 2 helpers: check C2RequestOptions / URL / NSURLRequest / NSURLSessionTask for icloud-content.com */
static bool
rw_cloudd_url_should_disable_http3(id maybe_url)
{
	if (maybe_url == nil || ![maybe_url isKindOfClass:[NSURL class]]) {
		return false;
	}
	NSString *host = ((NSURL *)maybe_url).host;
	return host != nil && rw_cloudd_host_should_disable_http3(host.UTF8String);
}

static bool
rw_cloudd_c2_opts_should_disable_http3(id c2_opts, NSString *cfg_name)
{
	if (cfg_name != nil && [cfg_name isKindOfClass:[NSString class]] &&
	    rw_cloudd_c2_cfg_name_should_disable_http3(cfg_name.UTF8String)) {
		return true;
	}
	if (c2_opts == nil) {
		return false;
	}
	SEL origHostSel = sel_registerName("originalHost");
	if ([c2_opts respondsToSelector:origHostSel]) {
		id h = ((id (*)(id, SEL))objc_msgSend)(c2_opts, origHostSel);
		if (h != nil && [h isKindOfClass:[NSString class]] &&
		    rw_cloudd_host_should_disable_http3(((NSString *)h).UTF8String)) {
			return true;
		}
	}
	SEL invUrlSel = sel_registerName("invokedURL");
	if ([c2_opts respondsToSelector:invUrlSel]) {
		id u = ((id (*)(id, SEL))objc_msgSend)(c2_opts, invUrlSel);
		if (rw_cloudd_url_should_disable_http3(u)) {
			return true;
		}
	}
	return false;
}

static void
rw_cloudd_log_http3_optout(const char *site)
{
	int nlog = __atomic_fetch_add(&g_cloudd_http3_log_cnt, 1, __ATOMIC_RELAXED);
	if (nlog < 8 || g_store_verbose) {
		rw_log("redwood_store[cloudd]: disabled HTTP/3+QUIC for icloud-content.com via %s (n=%d)\n",
		    site != NULL ? site : "unknown", nlog + 1);
	}
}

static void
rw_cloudd_apply_task_http3_optout(id task)
{
	if (task == nil) {
		return;
	}
	SEL setH3 = sel_registerName("set_assumesHTTP3Capable:");
	if ([task respondsToSelector:setH3]) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(task, setH3, NO);
	}
	SEL setQuic = sel_registerName("set_allowsQUIC:");
	if ([task respondsToSelector:setQuic]) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(task, setQuic, NO);
	}
}

/* Hook 6: -[C2RequestOptions sessionConfigurationWithName:] (23G90 C2 0x2490d572c) */
static id (*orig_c2_session_cfg_name)(id, SEL, NSString *);
static id
hook_c2_session_cfg_name(id self, SEL _cmd, NSString *name)
{
	id (*orig_fn)(id, SEL, NSString *) = __atomic_load_n(&orig_c2_session_cfg_name, __ATOMIC_ACQUIRE);
	id cfg = orig_fn != NULL ? orig_fn(self, _cmd, name) : nil;
	if (g_is_cloudd && cfg != nil && rw_cloudd_c2_opts_should_disable_http3(self, name)) {
		/*
		 * 23G90 CFNetwork -[NSURLSessionConfiguration set_allowsHTTP3:NO] (0x198bed6d8)
		 * stores _allowsHTTP3Internal=2 (explicit disable), which encodeWithCoder:
		 * (0x198a20f7c) serializes across XPC to nsurlsessiond.
		 */
		SEL setAllowsH3 = sel_registerName("set_allowsHTTP3:");
		if ([cfg respondsToSelector:setAllowsH3]) {
			((void (*)(id, SEL, BOOL))objc_msgSend)(cfg, setAllowsH3, NO);
			rw_cloudd_log_http3_optout("C2.sessionConfig");
		}
	}
	return cfg;
}

/* Hook 7: -[C2RequestOptions copyAndDecorateRequest:] (23G90 C2 0x2490d42e8) */
static uint64_t g_ck_out_tok_last = UINT64_MAX;
typedef id (*rw_c2_copy_decorate_fn_t)(id, SEL, id) __attribute__((ns_returns_retained));
static rw_c2_copy_decorate_fn_t orig_c2_copy_decorate_req = NULL;
__attribute__((ns_returns_retained))
static id
hook_c2_copy_decorate_req(id self, SEL _cmd, id req)
{
	rw_c2_copy_decorate_fn_t orig_fn = __atomic_load_n(&orig_c2_copy_decorate_req, __ATOMIC_ACQUIRE);
	id decorated = orig_fn != NULL ? orig_fn(self, _cmd, req) : nil;
	if (g_is_cloudd && decorated != nil) {
		if ([decorated isKindOfClass:[NSURLRequest class]]) {
			NSURLRequest *ureq = (NSURLRequest *)decorated;
			NSString *uStr = ureq.URL.absoluteString;
			int alignedCk = 0;
			int hadCkDid = ([ureq valueForHTTPHeaderField:@"X-CloudKit-DeviceID"] != nil) ? 1 : 0;
			if (uStr != nil && rw_url_is_icloud_host(uStr.UTF8String) &&
			    rw_anisette_configured_url() != nil &&
			    [decorated isKindOfClass:[NSMutableURLRequest class]]) {
				NSString *gsaCi = nil;
				NSString *gsaDevId = nil;
				if (rw_get_cached_gsa_identity(&gsaCi, &gsaDevId, NULL) &&
				    gsaCi.length > 0 && gsaDevId.length > 0) {
					NSMutableURLRequest *mreq = (NSMutableURLRequest *)decorated;
					[mreq setValue:gsaCi forHTTPHeaderField:@"X-MMe-Client-Info"];
					if (hadCkDid) {
						[mreq setValue:gsaDevId forHTTPHeaderField:@"X-CloudKit-DeviceID"];
					}
					if ([mreq valueForHTTPHeaderField:@"X-Mme-Device-Id"] != nil) {
						[mreq setValue:gsaDevId forHTTPHeaderField:@"X-Mme-Device-Id"];
					}
					if ([mreq valueForHTTPHeaderField:@"X-Apple-Device-Id"] != nil) {
						[mreq setValue:gsaDevId forHTTPHeaderField:@"X-Apple-Device-Id"];
					}
					alignedCk = 1;
				}
			}
			NSString *ckTok = [ureq valueForHTTPHeaderField:@"X-CloudKit-AuthToken"];
			if ([ckTok isKindOfClass:[NSString class]] && ckTok.UTF8String != NULL && ckTok.length > 0) {
				const char *ts = ckTok.UTF8String;
				size_t tn = strlen(ts);
				uint32_t th6 = rw_diag_fnv24(ts, tn);
				int hasMd = ([ureq valueForHTTPHeaderField:@"X-Apple-I-MD"] != nil) ? 1 : 0;
				uint64_t sig = (((uint64_t)tn) << 27) | (((uint64_t)alignedCk) << 26) |
				    (((uint64_t)hadCkDid) << 25) | (((uint64_t)hasMd) << 24) | (uint64_t)th6;
				if (__atomic_exchange_n(&g_ck_out_tok_last, sig, __ATOMIC_RELAXED) != sig &&
				    __atomic_fetch_add(&g_gsa_diag_lines, 1, __ATOMIC_RELAXED) < RW_AKD_GSA_DIAG_MAX_LINES) {
					char hbuf[64] = "none";
					NSString *h = ureq.URL.host;
					if ([h isKindOfClass:[NSString class]] && h.UTF8String != NULL) {
						rw_aa_sanitize_diag_text(h.UTF8String, strlen(h.UTF8String), hbuf, sizeof(hbuf));
					}
					char line[256];
					int ln = snprintf(line, sizeof(line),
					    "[cloudd] CKOutToken len=%zu h6=%06x md=%d aligned=%d ckd_did=%d host=%s\n",
					    tn, th6, hasMd, alignedCk, hadCkDid, hbuf);
					if (ln > 0) {
						size_t wlen = (size_t)ln >= sizeof(line) ? (sizeof(line) - 1u) : (size_t)ln;
						rw_gsa_diag_write_line(line, wlen);
					}
				}
			}
		}
		bool match = rw_cloudd_c2_opts_should_disable_http3(self, nil);
		if (!match && [decorated isKindOfClass:[NSURLRequest class]]) {
			match = rw_cloudd_url_should_disable_http3(((NSURLRequest *)decorated).URL);
		}
		if (match) {
			SEL setAssumesH3 = sel_registerName("setAssumesHTTP3Capable:");
			if ([decorated respondsToSelector:setAssumesH3]) {
				((void (*)(id, SEL, BOOL))objc_msgSend)(decorated, setAssumesH3, NO);
				rw_cloudd_log_http3_optout("C2.decorateReq");
			}
		}
	}
	return decorated;
}

/* Hook 8: -[C2RequestOptions decorateTask:] (23G90 C2 0x2490d7454) */
static id (*orig_c2_decorate_task)(id, SEL, id);
static id
hook_c2_decorate_task(id self, SEL _cmd, id task)
{
	id (*orig_fn)(id, SEL, id) = __atomic_load_n(&orig_c2_decorate_task, __ATOMIC_ACQUIRE);
	id ret = orig_fn != NULL ? orig_fn(self, _cmd, task) : nil;
	if (g_is_cloudd && (task != nil || ret != nil)) {
		bool match = rw_cloudd_c2_opts_should_disable_http3(self, nil);
		id probe = task != nil ? task : ret;
		if (!match && probe != nil && [probe isKindOfClass:[NSURLSessionTask class]]) {
			NSURLSessionTask *st = (NSURLSessionTask *)probe;
			match = rw_cloudd_url_should_disable_http3(st.originalRequest.URL) ||
			        rw_cloudd_url_should_disable_http3(st.currentRequest.URL);
		}
		if (match) {
			rw_cloudd_apply_task_http3_optout(task);
			if (ret != nil && ret != task) {
				rw_cloudd_apply_task_http3_optout(ret);
			}
			rw_cloudd_log_http3_optout("C2.decorateTask");
		}
	}
	return ret;
}

static bool
rw_cloudd_hooks_complete(void)
{
	return __atomic_load_n(&orig_ckp_with_id_err, __ATOMIC_ACQUIRE) != NULL &&
	       __atomic_load_n(&orig_ckp_init_id_type, __ATOMIC_ACQUIRE) != NULL &&
	       __atomic_load_n(&orig_um_attr_for_str, __ATOMIC_ACQUIRE) != NULL &&
	       __atomic_load_n(&orig_um_attr_for_str_err, __ATOMIC_ACQUIRE) != NULL &&
	       __atomic_load_n(&orig_ckd_acct_primary_for_persona, __ATOMIC_ACQUIRE) != NULL &&
	       __atomic_load_n(&orig_c2_session_cfg_name, __ATOMIC_ACQUIRE) != NULL &&
	       __atomic_load_n(&orig_c2_copy_decorate_req, __ATOMIC_ACQUIRE) != NULL &&
	       __atomic_load_n(&orig_c2_decorate_task, __ATOMIC_ACQUIRE) != NULL;
}

static void
install_cloudd_compat_hooks(void)
{
	if (!g_is_cloudd) {
		return;
	}
	pthread_mutex_lock(&g_cloudd_compat_mu);
	int cnt = 0;
	if (objc_getClass("CKPersona") != Nil) {
		cnt += rw_hook_method("CKPersona", "personaWithIdentifier:error:", true,
		    (IMP)hook_ckp_with_id_err, (IMP *)&orig_ckp_with_id_err) ? 1 : 0;
		cnt += rw_hook_method("CKPersona", "initWithIdentifier:type:", false,
		    (IMP)hook_ckp_init_id_type, (IMP *)&orig_ckp_init_id_type) ? 1 : 0;
	}
	if (objc_getClass("UMUserPersonaAttributes") != Nil) {
		cnt += rw_hook_method("UMUserPersonaAttributes",
		    "personaAttributesForPersonaUniqueString:", true,
		    (IMP)hook_um_attr_for_str, (IMP *)&orig_um_attr_for_str) ? 1 : 0;
		cnt += rw_hook_method("UMUserPersonaAttributes",
		    "personaAttributesForPersonaUniqueString:withError:", true,
		    (IMP)hook_um_attr_for_str_err, (IMP *)&orig_um_attr_for_str_err) ? 1 : 0;
	}
	if (objc_getClass("CKDAccountStore") != Nil) {
		cnt += rw_hook_method("CKDAccountStore",
		    "primaryAccountWithPersonaIdentifier:", false,
		    (IMP)hook_ckd_acct_primary_for_persona,
		    (IMP *)&orig_ckd_acct_primary_for_persona) ? 1 : 0;
	}
	if (objc_getClass("C2RequestOptions") != Nil) {
		cnt += rw_hook_method("C2RequestOptions",
		    "sessionConfigurationWithName:", false,
		    (IMP)hook_c2_session_cfg_name, (IMP *)&orig_c2_session_cfg_name) ? 1 : 0;
		cnt += rw_hook_method("C2RequestOptions",
		    "copyAndDecorateRequest:", false,
		    (IMP)hook_c2_copy_decorate_req, (IMP *)&orig_c2_copy_decorate_req) ? 1 : 0;
		cnt += rw_hook_method("C2RequestOptions",
		    "decorateTask:", false,
		    (IMP)hook_c2_decorate_task, (IMP *)&orig_c2_decorate_task) ? 1 : 0;
	}
	if (rw_cloudd_hooks_complete()) {
		__atomic_store_n(&g_cloudd_all_hooks_done, 1, __ATOMIC_RELEASE);
	}
	pthread_mutex_unlock(&g_cloudd_compat_mu);
	rw_record_boot_hooks(RW_GRP_AA, cnt);
}


static void
rw_cloudd_image_added(const struct mach_header *hdr, intptr_t slide)
{
	(void)slide;
	if (!g_is_cloudd ||
	    __atomic_load_n(&g_cloudd_in_add_image_reg, __ATOMIC_ACQUIRE) != 0 ||
	    __atomic_load_n(&g_cloudd_all_hooks_done, __ATOMIC_ACQUIRE) != 0) {
		return;
	}
	if (hdr == NULL || hdr->magic != MH_MAGIC_64) {
		return;
	}
	const struct mach_header_64 *hdr64 = (const struct mach_header_64 *)hdr;
	if (!rw_store_macho_header_valid(hdr64->magic, hdr64->ncmds, hdr64->sizeofcmds)) {
		return;
	}
	const uint8_t *cmds_base = (const uint8_t *)(hdr64 + 1);
	uint32_t cmds_size = hdr64->sizeofcmds;
	uint32_t off = 0u;
	const char *name = NULL;
	for (uint32_t i = 0; i < hdr64->ncmds && off <= cmds_size; i++) {
		if (cmds_size - off < sizeof(struct load_command)) {
			break;
		}
		const struct load_command *cmd = (const struct load_command *)(cmds_base + off);
		if (cmd->cmdsize < sizeof(struct load_command) || cmd->cmdsize > cmds_size - off) {
			break;
		}
		if (cmd->cmd == LC_ID_DYLIB && cmd->cmdsize >= sizeof(struct dylib_command)) {
			uint32_t noff = ((const struct dylib_command *)cmd)->dylib.name.offset;
			if (rw_store_dylib_name_offset_valid(noff, cmd->cmdsize)) {
				const char *cand = (const char *)cmd + noff;
				size_t avail = (size_t)(cmd->cmdsize - noff);
				if (memchr(cand, '\0', avail) != NULL) {
					name = cand;
				}
			}
			break;
		}
		off += cmd->cmdsize;
	}
	if (name == NULL) {
		return;
	}
	const char *base = strrchr(name, '/');
	base = base != NULL ? base + 1 : name;
	if (rw_cloudd_image_wants_rehook(base)) {
		install_cloudd_compat_hooks();
	}
}

static void
rw_cloudd_register_add_image_if_needed(void)
{
	if (!g_is_cloudd || __atomic_load_n(&g_cloudd_all_hooks_done, __ATOMIC_ACQUIRE) != 0) {
		return;
	}
	__atomic_store_n(&g_cloudd_in_add_image_reg, 1, __ATOMIC_RELEASE);
	_dyld_register_func_for_add_image(rw_cloudd_image_added);
	__atomic_store_n(&g_cloudd_in_add_image_reg, 0, __ATOMIC_RELEASE);
	if (__atomic_load_n(&g_cloudd_all_hooks_done, __ATOMIC_ACQUIRE) == 0) {
		install_cloudd_compat_hooks();
	}
}

/* ============================================================================
 * PART 4F: apsd standalone P12 client identity & BAA opt-out (strictly g_is_apsd)
 *   - Loads /private/var/hakios_sapd/apns_identity.p12 (fallback
 *     /private/var/mobile/Library/ApplePushService/apns_identity.p12) in-memory
 *     via SecPKCS12Import and serves it from APSKeychainClientIdentityProvider.
 *   - Disables BAA/MultiIdentityProvider probes in APSIdentityUtilities and
 *     short-circuits hasUnderlyingIdentityChanged when the P12 identity is active.
 *   - Zero impact when P12 file is absent (100% native passthrough).
 * ============================================================================ */

static pthread_mutex_t g_apsd_id_mu = PTHREAD_MUTEX_INITIALIZER;
static SecIdentityRef g_apsd_identity = NULL;
static int64_t g_apsd_last_attempt_ms = 0LL;
static bool g_apsd_logged_miss = false;

static BOOL (*orig_aps_util_baa_enabled)(id, SEL);
static BOOL (*orig_aps_util_use_multi)(id, SEL);
static BOOL (*orig_aps_util_dev_id_supported)(id, SEL);
static BOOL (*orig_aps_util_albert_supported)(id, SEL);
static void (*orig_aps_kc_copy_identity)(id, SEL, SecIdentityRef *);
static BOOL (*orig_aps_kc_has_underlying_changed)(id, SEL);

static void
rw_apsd_secure_zero(void *buf, size_t len)
{
	volatile unsigned char *p = (volatile unsigned char *)buf;
	for (size_t i = 0u; i < len; i++) {
		p[i] = 0u;
	}
}

static bool
rw_apsd_read_file_checked(
    const char *path,
    bool is_p12,
    uint8_t *buf,
    size_t cap,
    size_t *out_len,
    int *out_errno)
{
	if (out_len != NULL) {
		*out_len = 0u;
	}
	if (out_errno != NULL) {
		*out_errno = 0;
	}
	if (path == NULL || buf == NULL || cap == 0u) {
		return false;
	}
	int fd = rw_open_retry(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC, 0);
	if (fd < 0) {
		if (out_errno != NULL) {
			*out_errno = errno;
		}
		return false;
	}
	struct stat st;
	if (fstat(fd, &st) != 0) {
		if (out_errno != NULL) {
			*out_errno = errno;
		}
		close(fd);
		return false;
	}
	bool stat_ok = is_p12
	    ? rw_apsd_p12_validate_stat((uint32_t)st.st_mode, (int64_t)st.st_size)
	    : rw_apsd_pass_validate_stat((uint32_t)st.st_mode, (int64_t)st.st_size);
	if (!stat_ok || (size_t)st.st_size > cap) {
		if (out_errno != NULL) {
			*out_errno = EACCES;
		}
		close(fd);
		return false;
	}
	size_t target = (size_t)st.st_size;
	size_t off = 0u;
	while (off < target) {
		ssize_t r = read(fd, buf + off, target - off);
		if (r < 0 && errno == EINTR) {
			continue;
		}
		if (r <= 0) {
			if (out_errno != NULL) {
				*out_errno = (r < 0) ? errno : EIO;
			}
			close(fd);
			return false;
		}
		off += (size_t)r;
	}
	close(fd);
	if (out_len != NULL) {
		*out_len = off;
	}
	return true;
}

static void
rw_apsd_load_p12_locked(void)
{
	static const char *const k_p12_paths[2] = {
		RW_APSD_IDENTITY_P12_PRIMARY,
		RW_APSD_IDENTITY_P12_FALLBACK,
	};
	static const char *const k_pass_paths[2] = {
		RW_APSD_IDENTITY_PASS_PRIMARY,
		RW_APSD_IDENTITY_PASS_FALLBACK,
	};
	uint8_t *p12_buf = (uint8_t *)malloc((size_t)RW_APSD_P12_MAX_BYTES);
	if (p12_buf == NULL) {
		return;
	}
	size_t p12_len = 0u;
	int chosen_idx = -1;
	int last_err = ENOENT;
	for (int i = 0; i < 2; i++) {
		int err = 0;
		if (rw_apsd_read_file_checked(k_p12_paths[i], true, p12_buf,
		    (size_t)RW_APSD_P12_MAX_BYTES, &p12_len, &err)) {
			chosen_idx = i;
			break;
		}
		if (err != 0) {
			last_err = err;
		}
	}
	if (chosen_idx < 0) {
		rw_apsd_secure_zero(p12_buf, (size_t)RW_APSD_P12_MAX_BYTES);
		free(p12_buf);
		if (!g_apsd_logged_miss && last_err != ENOENT) {
			g_apsd_logged_miss = true;
			rw_log("redwood_store[apsd]: standalone P12 unreadable (errno=%d)\n", last_err);
		}
		return;
	}

	char pass_raw[(size_t)RW_APSD_PASS_MAX_BYTES];
	char pass_clean[(size_t)RW_APSD_PASS_MAX_BYTES + 1u];
	pass_clean[0] = '\0';
	size_t pass_raw_len = 0u;
	int pass_err = 0;
	if (rw_apsd_read_file_checked(k_pass_paths[chosen_idx], false,
	    (uint8_t *)pass_raw, sizeof(pass_raw), &pass_raw_len, &pass_err)) {
		if (!rw_apsd_parse_passphrase(pass_raw, pass_raw_len, pass_clean, sizeof(pass_clean))) {
			pass_clean[0] = '\0';
		}
	}

	@autoreleasepool {
		NSData *p12Data = [NSData dataWithBytes:p12_buf length:p12_len];
		NSString *p12Pass = [NSString stringWithUTF8String:pass_clean];
		NSDictionary *opts = @{
			(__bridge id)kSecImportExportPassphrase : (p12Pass != nil ? p12Pass : @""),
		};
		CFArrayRef items = NULL;
		OSStatus st = SecPKCS12Import((__bridge CFDataRef)p12Data,
		    (__bridge CFDictionaryRef)opts, &items);
		if (st == errSecSuccess && items != NULL) {
			CFIndex cnt = CFArrayGetCount(items);
			for (CFIndex idx = 0; idx < cnt; idx++) {
				CFTypeRef elem = CFArrayGetValueAtIndex(items, idx);
				if (elem == NULL || CFGetTypeID(elem) != CFDictionaryGetTypeID()) {
					continue;
				}
				CFTypeRef val = CFDictionaryGetValue((CFDictionaryRef)elem, kSecImportItemIdentity);
				if (val == NULL || CFGetTypeID(val) != SecIdentityGetTypeID()) {
					continue;
				}
				SecIdentityRef ident = (SecIdentityRef)val;
				SecCertificateRef cert = NULL;
				SecKeyRef pkey = NULL;
				OSStatus c_st = SecIdentityCopyCertificate(ident, &cert);
				OSStatus k_st = SecIdentityCopyPrivateKey(ident, &pkey);
				size_t cert_len = 0u;
				if (c_st == errSecSuccess && cert != NULL) {
					CFDataRef cdata = SecCertificateCopyData(cert);
					if (cdata != NULL) {
						cert_len = (size_t)CFDataGetLength(cdata);
						CFRelease(cdata);
					}
				}
				if (c_st == errSecSuccess && cert != NULL && k_st == errSecSuccess && pkey != NULL) {
					g_apsd_identity = (SecIdentityRef)CFRetain(ident);
					rw_log("redwood_store[apsd]: loaded standalone P12 identity (path=%s p12_bytes=%zu cert_bytes=%zu)\n",
					    k_p12_paths[chosen_idx], p12_len, cert_len);
				} else {
					rw_log("redwood_store[apsd]: P12 identity validation failed (cert_st=%d key_st=%d)\n",
					    (int)c_st, (int)k_st);
				}
				if (cert != NULL) {
					CFRelease(cert);
				}
				if (pkey != NULL) {
					CFRelease(pkey);
				}
				if (g_apsd_identity != NULL) {
					break;
				}
			}
			CFRelease(items);
		} else {
			rw_log("redwood_store[apsd]: SecPKCS12Import failed (path=%s status=%d p12_bytes=%zu)\n",
			    k_p12_paths[chosen_idx], (int)st, p12_len);
		}
	}

	rw_apsd_secure_zero(pass_raw, sizeof(pass_raw));
	rw_apsd_secure_zero(pass_clean, sizeof(pass_clean));
	rw_apsd_secure_zero(p12_buf, (size_t)RW_APSD_P12_MAX_BYTES);
	free(p12_buf);
}

static SecIdentityRef
rw_apsd_copy_cached_identity(void)
{
	if (!g_is_apsd) {
		return NULL;
	}
	pthread_mutex_lock(&g_apsd_id_mu);
	if (g_apsd_identity != NULL) {
		SecIdentityRef out = (SecIdentityRef)CFRetain(g_apsd_identity);
		pthread_mutex_unlock(&g_apsd_id_mu);
		return out;
	}
	int64_t now_ms = rw_monotonic_ms();
	if (g_apsd_last_attempt_ms == 0LL ||
	    !rw_cache_is_fresh(g_apsd_last_attempt_ms, now_ms, RW_APSD_RETRY_TTL_MS)) {
		g_apsd_last_attempt_ms = now_ms;
		rw_apsd_load_p12_locked();
	}
	SecIdentityRef out = (g_apsd_identity != NULL) ? (SecIdentityRef)CFRetain(g_apsd_identity) : NULL;
	pthread_mutex_unlock(&g_apsd_id_mu);
	return out;
}

static bool
rw_apsd_has_identity(void)
{
	SecIdentityRef ident = rw_apsd_copy_cached_identity();
	if (ident != NULL) {
		CFRelease(ident);
		return true;
	}
	return false;
}

static BOOL
hook_aps_util_baa_enabled(id self, SEL _cmd)
{
	if (rw_apsd_should_override_identity(g_is_apsd, rw_apsd_has_identity())) {
		return NO;
	}
	BOOL (*fn)(id, SEL) = __atomic_load_n(&orig_aps_util_baa_enabled, __ATOMIC_ACQUIRE);
	return fn != NULL ? fn(self, _cmd) : NO;
}

static BOOL
hook_aps_util_use_multi(id self, SEL _cmd)
{
	if (rw_apsd_should_override_identity(g_is_apsd, rw_apsd_has_identity())) {
		return NO;
	}
	BOOL (*fn)(id, SEL) = __atomic_load_n(&orig_aps_util_use_multi, __ATOMIC_ACQUIRE);
	return fn != NULL ? fn(self, _cmd) : NO;
}

static BOOL
hook_aps_util_dev_id_supported(id self, SEL _cmd)
{
	if (rw_apsd_should_override_identity(g_is_apsd, rw_apsd_has_identity())) {
		return NO;
	}
	BOOL (*fn)(id, SEL) = __atomic_load_n(&orig_aps_util_dev_id_supported, __ATOMIC_ACQUIRE);
	return fn != NULL ? fn(self, _cmd) : NO;
}

static BOOL
hook_aps_util_albert_supported(id self, SEL _cmd)
{
	if (rw_apsd_should_override_identity(g_is_apsd, rw_apsd_has_identity())) {
		return YES;
	}
	BOOL (*fn)(id, SEL) = __atomic_load_n(&orig_aps_util_albert_supported, __ATOMIC_ACQUIRE);
	return fn != NULL ? fn(self, _cmd) : NO;
}

static void
hook_aps_kc_copy_identity(id self, SEL _cmd, SecIdentityRef *outIdentity)
{
	if (g_is_apsd) {
		SecIdentityRef ident = rw_apsd_copy_cached_identity();
		if (ident != NULL) {
			if (outIdentity != NULL) {
				*outIdentity = ident;
			} else {
				CFRelease(ident);
			}
			return;
		}
	}
	void (*fn)(id, SEL, SecIdentityRef *) =
	    __atomic_load_n(&orig_aps_kc_copy_identity, __ATOMIC_ACQUIRE);
	if (fn != NULL) {
		fn(self, _cmd, outIdentity);
	}
}

static BOOL
hook_aps_kc_has_underlying_changed(id self, SEL _cmd)
{
	if (rw_apsd_should_override_identity(g_is_apsd, rw_apsd_has_identity())) {
		return NO;
	}
	BOOL (*fn)(id, SEL) =
	    __atomic_load_n(&orig_aps_kc_has_underlying_changed, __ATOMIC_ACQUIRE);
	return fn != NULL ? fn(self, _cmd) : NO;
}

static void
install_apsd_hooks(void)
{
	if (!g_is_apsd) {
		return;
	}
	int cnt = 0;
	if (objc_getClass("APSIdentityUtilities") != Nil) {
		cnt += rw_hook_method("APSIdentityUtilities", "baaPushIdentityEnabled", false,
		    (IMP)hook_aps_util_baa_enabled, (IMP *)&orig_aps_util_baa_enabled) ? 1 : 0;
		cnt += rw_hook_method("APSIdentityUtilities", "useMultiIdentityProvider", false,
		    (IMP)hook_aps_util_use_multi, (IMP *)&orig_aps_util_use_multi) ? 1 : 0;
		cnt += rw_hook_method("APSIdentityUtilities", "deviceIdentitySupported", false,
		    (IMP)hook_aps_util_dev_id_supported, (IMP *)&orig_aps_util_dev_id_supported) ? 1 : 0;
		cnt += rw_hook_method("APSIdentityUtilities", "albertIdentitySupported", false,
		    (IMP)hook_aps_util_albert_supported, (IMP *)&orig_aps_util_albert_supported) ? 1 : 0;
	}
	if (objc_getClass("APSKeychainClientIdentityProvider") != Nil) {
		cnt += rw_hook_method("APSKeychainClientIdentityProvider", "_copyClientIdentityFromKeychain:", false,
		    (IMP)hook_aps_kc_copy_identity, (IMP *)&orig_aps_kc_copy_identity) ? 1 : 0;
		cnt += rw_hook_method("APSKeychainClientIdentityProvider", "hasUnderlyingIdentityChanged", false,
		    (IMP)hook_aps_kc_has_underlying_changed, (IMP *)&orig_aps_kc_has_underlying_changed) ? 1 : 0;
	}
	rw_record_boot_hooks(RW_GRP_AA, cnt);
}

/* ============================================================================
 * PART 4G: identityservicesd zero-VM iMessage compatibility (strictly g_is_identityservicesd)
 *   1. Replaces SEP-only SecKeyP256Private compact keygen & KeyRef import with software
 *      EC-P256 (97-byte X9.63 blob with CoreCrypto compact Y <= (p-1)/2) so NGM signing,
 *      prekey signing, ECDH, PQ3 Tetra registration, and Keychain persistence all succeed.
 *   2. Bridges IDSValidationQueue validation-data to local redwood_nacd (op="ids-validation")
 *      and aligns IDSRegistrationMessage hardware/os/software/deviceName/privateDeviceData
 *      (dt=1, ap=0, pn=macOS, h=1, m=0, p=0, s=0, t=0, u=platform_uuid) + User-Agent
 *      to match the Mac14,2 / macOS,27.0.1,26A434 identity.
 *   3. Disables Pisco (+[IDSValidationSession isSigningSupported] -> NO) and SEP BAA
 *      (-[FTIDSMessage wantsBAASigning] / -[IDSProfileValidateInvitationContext wantsBAASigning] -> NO)
 *      whenever nac_signer.conf bridge is armed, and records strictly zero-PII registration
 *      request/response diagnostics via -[IDSRegistrationMessage handleResponseDictionary:].
 * ============================================================================ */

static pthread_mutex_t g_ids_hook_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_ids_nac_cb_mu = PTHREAD_MUTEX_INITIALIZER;
static rw_backoff_state_t g_ids_nac_cb = { 0u, 0LL };
static pthread_mutex_t g_ids_ua_mu = PTHREAD_MUTEX_INITIALIZER;
static char g_ids_ua_buf[128] = RW_IDS_DEFAULT_UA_STR;
static int64_t g_ids_prewarm_ts_ms = 0LL;
static volatile int g_ids_in_add_image_reg = 0;
static volatile int g_ids_all_hooks_done = 0;
static uint32_t g_ids_diag_lines = 0u;
static uint32_t g_ids_swkey_log_cnt = 0u;
static pthread_mutex_t g_ids_seckey_hook_mu = PTHREAD_MUTEX_INITIALIZER;
static uintptr_t g_ids_mp_text_start = 0u;
static uintptr_t g_ids_mp_text_end = 0u;
static uint32_t g_ids_seckey_import_log_cnt = 0u;
static uint32_t g_ids_seckey_attr_log_cnt = 0u;
static _Thread_local int t_in_ids_seckey_hook = 0;

static void
rw_ids_diag_line(const char *fmt, ...)
{
	if (!g_is_identityservicesd || fmt == NULL) {
		return;
	}
	if (__atomic_fetch_add(&g_ids_diag_lines, 1u, __ATOMIC_RELAXED) >= 96u) {
		return;
	}
	char body[384];
	va_list ap;
	va_start(ap, fmt);
	int bn = vsnprintf(body, sizeof(body), fmt, ap);
	va_end(ap);
	if (bn <= 0) {
		return;
	}
	char line[440];
	int ln = snprintf(line, sizeof(line), "[identityservicesd] %s\n", body);
	if (ln <= 0) {
		return;
	}
	size_t wlen = (size_t)ln >= sizeof(line) ? (sizeof(line) - 1u) : (size_t)ln;
	rw_gsa_diag_write_line(line, wlen);
}

typedef struct {
	NSData   *validationData;
	NSString *hwModel;
	NSString *osVersion;
	NSString *softwareVersion;
	NSString *osProductVersion;
	NSString *deviceUuid;
} rw_ids_nac_reply_t;

static dispatch_queue_t
rw_ids_resolve_primary_queue(void)
{
	typedef dispatch_queue_t (*im_primary_queue_fn_t)(void);
	static im_primary_queue_fn_t fn = NULL;
	static int resolved = 0;
	if (__atomic_load_n(&resolved, __ATOMIC_ACQUIRE) == 0) {
		void *sym = dlsym(RTLD_DEFAULT, "im_primary_queue");
		__atomic_store_n(&fn, (im_primary_queue_fn_t)sym, __ATOMIC_RELEASE);
		__atomic_store_n(&resolved, 1, __ATOMIC_RELEASE);
	}
	im_primary_queue_fn_t f = __atomic_load_n(&fn, __ATOMIC_ACQUIRE);
	if (f != NULL) {
		dispatch_queue_t q = f();
		if (q != nil) {
			return q;
		}
	}
	return dispatch_get_main_queue();
}

static bool
rw_ids_nac_bridge_fetch(const rw_nac_signer_conf_t *conf, rw_ids_nac_reply_t *out)
{
	if (out != NULL) {
		out->validationData = nil;
		out->hwModel = nil;
		out->osVersion = nil;
		out->softwareVersion = nil;
		out->osProductVersion = nil;
		out->deviceUuid = nil;
	}
	if (conf == NULL || !conf->bridge_enabled || conf->port == 0u || conf->nonce[0] == '\0' || out == NULL) {
		return false;
	}
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) {
		return false;
	}
	int one = 1;
	(void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
	int flags = fcntl(fd, F_GETFL, 0);
	if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) {
		close(fd);
		return false;
	}

	struct sockaddr_in addr;
	memset(&addr, 0, sizeof(addr));
	addr.sin_len = sizeof(addr);
	addr.sin_family = AF_INET;
	addr.sin_port = htons(conf->port);
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

	int rc = connect(fd, (struct sockaddr *)&addr, sizeof(addr));
	if (rc != 0) {
		if (errno != EINPROGRESS) {
			close(fd);
			return false;
		}
		struct pollfd pfd;
		pfd.fd = fd;
		pfd.events = POLLOUT;
		pfd.revents = 0;
		int pr;
		do {
			pr = poll(&pfd, 1, 2000);
		} while (pr < 0 && errno == EINTR);
		int so_err = 0;
		socklen_t so_len = sizeof(so_err);
		if (pr <= 0 || getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &so_len) != 0 || so_err != 0) {
			close(fd);
			return false;
		}
	}
	if (fcntl(fd, F_SETFL, flags) != 0) {
		close(fd);
		return false;
	}
	struct timeval snd_tv = { 5, 0 };
	struct timeval rcv_tv = { 45, 0 };
	(void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &snd_tv, sizeof(snd_tv));
	(void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &rcv_tv, sizeof(rcv_tv));

	uint64_t req_id = __atomic_add_fetch(&g_nac_req_seq, 1ULL, __ATOMIC_RELAXED);
	NSString *nonceStr = [NSString stringWithUTF8String:conf->nonce];
	if (nonceStr == nil) {
		close(fd);
		return false;
	}
	NSDictionary *reqObj = @{
		@"op": @"ids-validation",
		@"nonce": nonceStr,
		@"request": @(req_id),
	};
	NSData *wireReq = [NSJSONSerialization dataWithJSONObject:reqObj options:0 error:nil];
	if (wireReq == nil || wireReq.length == 0u || wireReq.length > 4096u) {
		close(fd);
		return false;
	}
	uint32_t reqLenNet = htonl((uint32_t)wireReq.length);
	if (!rw_nac_write_all(fd, &reqLenNet, sizeof(reqLenNet)) ||
	    !rw_nac_write_all(fd, wireReq.bytes, wireReq.length)) {
		close(fd);
		return false;
	}

	uint32_t repLenNet = 0u;
	if (!rw_nac_read_all(fd, &repLenNet, sizeof(repLenNet))) {
		close(fd);
		return false;
	}
	uint32_t repLen = ntohl(repLenNet);
	if (repLen == 0u || repLen > RW_NAC_SIGNER_MAX_REPLY_BYTES) {
		close(fd);
		return false;
	}
	NSMutableData *wireRep = [NSMutableData dataWithLength:repLen];
	if (wireRep == nil || !rw_nac_read_all(fd, wireRep.mutableBytes, repLen)) {
		close(fd);
		return false;
	}
	close(fd);

	id parsed = [NSJSONSerialization JSONObjectWithData:wireRep options:0 error:nil];
	if (![parsed isKindOfClass:[NSDictionary class]]) {
		return false;
	}
	NSDictionary *rep = (NSDictionary *)parsed;
	id repNonce = rep[@"nonce"];
	id repReq = rep[@"request"];
	id repVal = rep[@"validation_data"];
	if (![repNonce isKindOfClass:[NSString class]] || ![(NSString *)repNonce isEqualToString:nonceStr] ||
	    ![repReq isKindOfClass:[NSNumber class]] || [(NSNumber *)repReq unsignedLongLongValue] != req_id ||
	    ![repVal isKindOfClass:[NSString class]] || [(NSString *)repVal length] == 0u) {
		return false;
	}
	NSData *valData = [[NSData alloc] initWithBase64EncodedString:(NSString *)repVal options:0];
	if (valData == nil || !rw_ids_validation_len_valid((size_t)valData.length)) {
		return false;
	}

	const char *hw_c = RW_IDS_DEFAULT_HW_MODEL;
	const char *os_c = RW_IDS_DEFAULT_OS_VERSION;
	const char *sw_c = RW_IDS_DEFAULT_SW_VERSION;
	const char *pv_c = RW_IDS_DEFAULT_OS_PROD_VERSION;
	NSString *uuidVal = nil;
	id hwObj = rep[@"hw_model"];
	id osObj = rep[@"os_version"];
	id swObj = rep[@"software_version"];
	id pvObj = rep[@"os_product_version"];
	id duObj = rep[@"device_uuid"];
	if ([hwObj isKindOfClass:[NSString class]] && rw_ids_meta_field_safe([(NSString *)hwObj UTF8String], 32u)) {
		hw_c = [(NSString *)hwObj UTF8String];
	}
	if ([osObj isKindOfClass:[NSString class]] && rw_ids_meta_field_safe([(NSString *)osObj UTF8String], 64u)) {
		os_c = [(NSString *)osObj UTF8String];
	}
	if ([swObj isKindOfClass:[NSString class]] && rw_ids_meta_field_safe([(NSString *)swObj UTF8String], 32u)) {
		sw_c = [(NSString *)swObj UTF8String];
	}
	if ([pvObj isKindOfClass:[NSString class]] && rw_ids_meta_field_safe([(NSString *)pvObj UTF8String], 32u)) {
		pv_c = [(NSString *)pvObj UTF8String];
	}
	if ([duObj isKindOfClass:[NSString class]] && rw_ids_uuid_str_valid([(NSString *)duObj UTF8String])) {
		uuidVal = [(NSString *)duObj uppercaseString];
	}

	char ua_fmt[128];
	if (rw_ids_format_user_agent_string(os_c, hw_c, ua_fmt, sizeof(ua_fmt))) {
		pthread_mutex_lock(&g_ids_ua_mu);
		strlcpy(g_ids_ua_buf, ua_fmt, sizeof(g_ids_ua_buf));
		pthread_mutex_unlock(&g_ids_ua_mu);
	}

	out->validationData = valData;
	out->hwModel = [NSString stringWithUTF8String:hw_c] ?: @RW_IDS_DEFAULT_HW_MODEL;
	out->osVersion = [NSString stringWithUTF8String:os_c] ?: @RW_IDS_DEFAULT_OS_VERSION;
	out->softwareVersion = [NSString stringWithUTF8String:sw_c] ?: @RW_IDS_DEFAULT_SW_VERSION;
	out->osProductVersion = [NSString stringWithUTF8String:pv_c] ?: @RW_IDS_DEFAULT_OS_PROD_VERSION;
	out->deviceUuid = uuidVal;
	return true;
}

static int
rw_ids_align_registration_message(id msg, const rw_ids_nac_reply_t *rep)
{
	if (msg == nil || rep == nil) {
		return 0;
	}
	SEL setHw = sel_registerName("setHardwareVersion:");
	if ([msg respondsToSelector:setHw] && rep->hwModel.length > 0) {
		((void (*)(id, SEL, NSString *))objc_msgSend)(msg, setHw, rep->hwModel);
	}
	SEL setOs = sel_registerName("setOsVersion:");
	if ([msg respondsToSelector:setOs] && rep->osVersion.length > 0) {
		((void (*)(id, SEL, NSString *))objc_msgSend)(msg, setOs, rep->osVersion);
	}
	SEL setSw = sel_registerName("setSoftwareVersion:");
	if ([msg respondsToSelector:setSw] && rep->softwareVersion.length > 0) {
		((void (*)(id, SEL, NSString *))objc_msgSend)(msg, setSw, rep->softwareVersion);
	}
	SEL getDevName = sel_registerName("deviceName");
	SEL setDevName = sel_registerName("setDeviceName:");
	if ([msg respondsToSelector:getDevName] && [msg respondsToSelector:setDevName]) {
		id dnObj = ((id (*)(id, SEL))objc_msgSend)(msg, getDevName);
		const char *dn_c = [dnObj isKindOfClass:[NSString class]] ? [(NSString *)dnObj UTF8String] : NULL;
		if (rw_ids_device_name_needs_align(dn_c)) {
			((void (*)(id, SEL, NSString *))objc_msgSend)(msg, setDevName, @RW_IDS_DEFAULT_DEVICE_NAME);
		}
	}
	int alignedPdd = 0;
	SEL getPdd = sel_registerName("privateDeviceData");
	SEL setPdd = sel_registerName("setPrivateDeviceData:");
	if ([msg respondsToSelector:getPdd] && [msg respondsToSelector:setPdd]) {
		id pddObj = ((id (*)(id, SEL))objc_msgSend)(msg, getPdd);
		NSMutableDictionary *mut = [pddObj isKindOfClass:[NSDictionary class]]
		    ? [(NSDictionary *)pddObj mutableCopy]
		    : [NSMutableDictionary dictionaryWithCapacity:14];
		if (mut != nil) {
			/* Full macOS private-device-data alignment (matching Mac14,2 + NAC IOPlatformUUID).
			 * Strip iPhone-only hardware color keys (c/ec) and match native iOS 26.6.2 flag types. */
			BOOL flagIsNum = [mut[@"h"] isKindOfClass:[NSNumber class]] ||
			                 [mut[@"v"] isKindOfClass:[NSNumber class]];
			id v0 = flagIsNum ? (id)@0 : (id)@"0";
			id v1 = flagIsNum ? (id)@1 : (id)@"1";
			[mut removeObjectForKey:@"c"];
			[mut removeObjectForKey:@"ec"];
			mut[@"ap"] = v0;
			mut[@"dt"] = @1;
			mut[@"gt"] = v0;
			mut[@"h"]  = v1;
			mut[@"m"]  = v0;
			mut[@"p"]  = v0;
			mut[@"pb"] = rep->softwareVersion.length > 0
			    ? rep->softwareVersion : @RW_IDS_DEFAULT_SW_VERSION;
			mut[@"pn"] = @"macOS";
			mut[@"pv"] = rep->osProductVersion.length > 0
			    ? rep->osProductVersion : @RW_IDS_DEFAULT_OS_PROD_VERSION;
			mut[@"s"]  = v0;
			mut[@"t"]  = v0;
			mut[@"v"]  = v1;
			if (rep->deviceUuid != nil && rep->deviceUuid.length == 36u) {
				mut[@"u"] = rep->deviceUuid;
				alignedPdd = 2;
			} else {
				alignedPdd = 1;
			}
			((void (*)(id, SEL, NSDictionary *))objc_msgSend)(msg, setPdd, mut);
		}
	}
	return alignedPdd;
}

/* Strictly zero-PII summary of outgoing IDSRegistrationMessage (structure & NGM key presence only) */
static void
rw_ids_diag_outgoing_regmsg(id msg)
{
	if (msg == nil) {
		return;
	}
	Class regCls = objc_getClass("IDSRegistrationMessage");
	if (regCls == Nil || ![msg isKindOfClass:regCls]) {
		return;
	}
	SEL svcsSel = sel_registerName("services");
	SEL pddSel = sel_registerName("privateDeviceData");
	id svcsObj = [msg respondsToSelector:svcsSel] ? ((id (*)(id, SEL))objc_msgSend)(msg, svcsSel) : nil;
	id pddObj = [msg respondsToSelector:pddSel] ? ((id (*)(id, SEL))objc_msgSend)(msg, pddSel) : nil;

	int svcCount = 0;
	int ngmCnt = 0;
	int prekeyCnt = 0;
	int ktCnt = 0;
	int mailtoCnt = 0;
	int telCnt = 0;
	int otherUriCnt = 0;
	char svcList[128];
	svcList[0] = '\0';
	if ([svcsObj isKindOfClass:[NSArray class]]) {
		NSArray *svcs = (NSArray *)svcsObj;
		svcCount = (int)svcs.count;
		for (id sObj in svcs) {
			if (![sObj isKindOfClass:[NSDictionary class]]) continue;
			NSDictionary *sd = (NSDictionary *)sObj;
			id sName = sd[@"service"];
			if ([sName isKindOfClass:[NSString class]]) {
				const char *sn = [(NSString *)sName UTF8String];
				const char *tail = sn != NULL ? strrchr(sn, '.') : NULL;
				const char *shortName = (tail != NULL && tail[1] != '\0') ? tail + 1 : (sn ?: "?");
				if (svcList[0] != '\0') strlcat(svcList, ",", sizeof(svcList));
				strlcat(svcList, shortName, sizeof(svcList));
			}
			id usersObj = sd[@"users"];
			if ([usersObj isKindOfClass:[NSArray class]]) {
				for (id uObj in (NSArray *)usersObj) {
					if (![uObj isKindOfClass:[NSDictionary class]]) continue;
					NSDictionary *ud = (NSDictionary *)uObj;
					if (ud[@"kt-loggable-data"] != nil) ktCnt++;
					id cdObj = ud[@"client-data"];
					if ([cdObj isKindOfClass:[NSDictionary class]]) {
						NSDictionary *cd = (NSDictionary *)cdObj;
						if (cd[@"public-message-identity-ngm-version"] != nil) ngmCnt++;
						if (cd[@"public-message-ngm-device-prekey-data-key"] != nil) prekeyCnt++;
					}
					id urisObj = ud[@"uris"];
					if ([urisObj isKindOfClass:[NSArray class]]) {
						for (id uriEnt in (NSArray *)urisObj) {
							NSString *uStr = nil;
							if ([uriEnt isKindOfClass:[NSDictionary class]]) {
								id v = ((NSDictionary *)uriEnt)[@"uri"];
								if ([v isKindOfClass:[NSString class]]) uStr = (NSString *)v;
							} else if ([uriEnt isKindOfClass:[NSString class]]) {
								uStr = (NSString *)uriEnt;
							}
							const char *tag = rw_ids_uri_scheme_tag(uStr.UTF8String);
							if (strcmp(tag, "mailto") == 0) mailtoCnt++;
							else if (strcmp(tag, "tel") == 0) telCnt++;
							else otherUriCnt++;
						}
					}
				}
			}
		}
	}
	long pddDt = -1L;
	int pddKeyCnt = 0;
	char pddSchema[160];
	pddSchema[0] = '\0';
	if ([pddObj isKindOfClass:[NSDictionary class]]) {
		NSDictionary *pd = (NSDictionary *)pddObj;
		pddKeyCnt = (int)pd.count;
		id dtObj = pd[@"dt"];
		if ([dtObj isKindOfClass:[NSNumber class]]) {
			pddDt = [(NSNumber *)dtObj longValue];
		}
		NSArray *sortedPddKeys = [[pd allKeys] sortedArrayUsingComparator:^NSComparisonResult(id a, id b) {
			NSString *sa = [a isKindOfClass:[NSString class]] ? (NSString *)a : @"";
			NSString *sb = [b isKindOfClass:[NSString class]] ? (NSString *)b : @"";
			return [sa compare:sb];
		}];
		for (id k in sortedPddKeys) {
			if (![k isKindOfClass:[NSString class]]) continue;
			char kn[16];
			rw_ids_sanitize_diag_text([(NSString *)k UTF8String], kn, sizeof(kn));
			if (kn[0] == '\0') continue;
			id v = pd[k];
			char t = '?';
			if ([v isKindOfClass:[NSNumber class]]) t = 'n';
			else if ([v isKindOfClass:[NSString class]]) t = 's';
			else if ([v isKindOfClass:[NSData class]]) t = 'd';
			char tok[20];
			snprintf(tok, sizeof(tok), "%s:%c", kn, t);
			if (pddSchema[0] != '\0') strlcat(pddSchema, ",", sizeof(pddSchema));
			strlcat(pddSchema, tok, sizeof(pddSchema));
		}
	}
	rw_ids_diag_line("OUT reg svcs=%d[%s] ngm=%d prekey=%d kt=%d uri=m:%d,t:%d,o:%d pdd_k=%d dt=%ld pdd=[%s]",
	    svcCount, svcList, ngmCnt, prekeyCnt, ktCnt, mailtoCnt, telCnt, otherUriCnt, pddKeyCnt, pddDt, pddSchema);
}

/* Hook 1a: +[SecKeyP256Private compactPrivateKeyWithAccessControl:] -> software compact EC-P256 97B X9.63 */
static NSData *(*orig_ids_seckey_compact)(id, SEL, id);
static NSData *
hook_ids_seckey_compact(id self, SEL _cmd, id accessControl)
{
	if (rw_ids_should_use_sw_p256(g_is_identityservicesd)) {
		NSDictionary *attrs = @{
			(__bridge id)kSecAttrKeyType : (__bridge id)kSecAttrKeyTypeECSECPrimeRandom,
			(__bridge id)kSecAttrKeySizeInBits : @256,
			(__bridge id)kSecAttrIsPermanent : @NO,
		};
		for (unsigned attempt = 1u; attempt <= 64u; attempt++) {
			CFErrorRef cfErr = NULL;
			SecKeyRef priv = SecKeyCreateRandomKey((__bridge CFDictionaryRef)attrs, &cfErr);
			if (cfErr != NULL) {
				CFRelease(cfErr);
				cfErr = NULL;
			}
			if (priv == NULL) {
				break;
			}
			CFDataRef extRef = SecKeyCopyExternalRepresentation(priv, &cfErr);
			CFRelease(priv);
			if (cfErr != NULL) {
				CFRelease(cfErr);
				cfErr = NULL;
			}
			if (extRef == NULL) {
				continue;
			}
			NSData *ext = CFBridgingRelease(extRef);
			if (rw_ids_p256_x963_is_compact((const uint8_t *)ext.bytes, (size_t)ext.length)) {
				if (__atomic_fetch_add(&g_ids_swkey_log_cnt, 1u, __ATOMIC_RELAXED) < 8u) {
					rw_ids_diag_line("SecKeyP256 compact sw-key OK bytes=%lu attempts=%u",
					    (unsigned long)ext.length, attempt);
					rw_log("redwood_store[identityservicesd]: SecKeyP256 compact sw-key generated (bytes=%lu attempts=%u)\n",
					    (unsigned long)ext.length, attempt);
				}
				return ext;
			}
		}
		rw_ids_diag_line("SecKeyP256 compact sw-key FAIL -> fallback orig");
	}
	NSData *(*orig_fn)(id, SEL, id) = __atomic_load_n(&orig_ids_seckey_compact, __ATOMIC_ACQUIRE);
	return orig_fn != NULL ? orig_fn(self, _cmd, accessControl) : nil;
}

/* Hook 1b: -[SecKeyP256Private getPrivateKeyRefWithError:] -> import 97B X9.63 software EC-P256 SecKeyRef */
static id (*orig_ids_seckey_get_priv)(id, SEL, NSError *__autoreleasing *);
static id
hook_ids_seckey_get_priv(id self, SEL _cmd, NSError *__autoreleasing *error)
{
	if (rw_ids_should_use_sw_p256(g_is_identityservicesd)) {
		SEL blobSel = sel_registerName("privateKeyBlob");
		if ([self respondsToSelector:blobSel]) {
			id blobObj = ((id (*)(id, SEL))objc_msgSend)(self, blobSel);
			if ([blobObj isKindOfClass:[NSData class]]) {
				NSData *blob = (NSData *)blobObj;
				if (rw_ids_p256_x963_is_sw_priv_blob((const uint8_t *)blob.bytes, (size_t)blob.length)) {
					NSDictionary *attrs = @{
						(__bridge id)kSecAttrKeyType : (__bridge id)kSecAttrKeyTypeECSECPrimeRandom,
						(__bridge id)kSecAttrKeyClass : (__bridge id)kSecAttrKeyClassPrivate,
						(__bridge id)kSecAttrKeySizeInBits : @256,
					};
					CFErrorRef cfErr = NULL;
					SecKeyRef sk = SecKeyCreateWithData((__bridge CFDataRef)blob,
					    (__bridge CFDictionaryRef)attrs, &cfErr);
					if (sk != NULL) {
						if (cfErr != NULL) {
							CFRelease(cfErr);
						}
						return CFBridgingRelease(sk);
					}
					if (error != NULL && cfErr != NULL) {
						*error = CFBridgingRelease(cfErr);
					} else if (cfErr != NULL) {
						CFRelease(cfErr);
					}
					rw_ids_diag_line("SecKeyP256 getPrivateKeyRef sw-import FAIL");
					return nil;
				}
			}
		}
	}
	id (*orig_fn)(id, SEL, NSError *__autoreleasing *) =
	    __atomic_load_n(&orig_ids_seckey_get_priv, __ATOMIC_ACQUIRE);
	return orig_fn != NULL ? orig_fn(self, _cmd, error) : nil;
}

/*
 * P2-8c: Record MessageProtection.__TEXT bounds and bridge PQ3 TetraECDHKey's
 * non-SEP SecKeyCreateWithData (com.apple.setoken:aks + 97B X9.63 software key)
 * and SecKeyCopyAttributes ("toid" synthesis strictly for MessageProtection callers).
 */
static bool
rw_ids_record_mp_text_bounds_from_hdr(const struct mach_header *hdr, intptr_t slide)
{
	if (hdr == NULL || hdr->magic != MH_MAGIC_64) {
		return false;
	}
	const struct mach_header_64 *hdr64 = (const struct mach_header_64 *)hdr;
	if (!rw_store_macho_header_valid(hdr64->magic, hdr64->ncmds, hdr64->sizeofcmds)) {
		return false;
	}
	const uint8_t *cmds_base = (const uint8_t *)(hdr64 + 1);
	uint32_t cmds_size = hdr64->sizeofcmds;
	uint32_t off = 0u;
	for (uint32_t i = 0; i < hdr64->ncmds && off <= cmds_size; i++) {
		if (cmds_size - off < sizeof(struct load_command)) {
			break;
		}
		const struct load_command *cmd = (const struct load_command *)(cmds_base + off);
		if (cmd->cmdsize < sizeof(struct load_command) || cmd->cmdsize > cmds_size - off) {
			break;
		}
		if (cmd->cmd == LC_SEGMENT_64 && cmd->cmdsize >= sizeof(struct segment_command_64)) {
			const struct segment_command_64 *seg = (const struct segment_command_64 *)cmd;
			if (strncmp(seg->segname, SEG_TEXT, sizeof(seg->segname)) == 0 && seg->vmsize > 0u) {
				uintptr_t start = (uintptr_t)seg->vmaddr + (uintptr_t)slide;
				uintptr_t end = start + (uintptr_t)seg->vmsize;
				if (start != 0u && end > start) {
					__atomic_store_n(&g_ids_mp_text_start, start, __ATOMIC_RELEASE);
					__atomic_store_n(&g_ids_mp_text_end, end, __ATOMIC_RELEASE);
					return true;
				}
			}
		}
		off += cmd->cmdsize;
	}
	return false;
}

static bool
rw_ids_refresh_mp_text_bounds(void)
{
	if (__atomic_load_n(&g_ids_mp_text_end, __ATOMIC_ACQUIRE) != 0u) {
		return true;
	}
	uint32_t cnt = _dyld_image_count();
	for (uint32_t i = 0u; i < cnt; i++) {
		const char *nm = _dyld_get_image_name(i);
		if (nm == NULL) {
			continue;
		}
		const char *base = strrchr(nm, '/');
		base = base != NULL ? base + 1 : nm;
		if (strcmp(base, "MessageProtection") == 0) {
			const struct mach_header *hdr = _dyld_get_image_header(i);
			intptr_t slide = _dyld_get_image_vmaddr_slide(i);
			if (rw_ids_record_mp_text_bounds_from_hdr(hdr, slide)) {
				return true;
			}
		}
	}
	return false;
}

static bool
rw_ids_attrs_is_sw_p256_priv(CFDictionaryRef attrs)
{
	if (attrs == NULL) {
		return false;
	}
	CFTypeRef kt = CFDictionaryGetValue(attrs, kSecAttrKeyType);
	if (kt == NULL || !CFEqual(kt, kSecAttrKeyTypeECSECPrimeRandom)) {
		return false;
	}
	CFTypeRef kc = CFDictionaryGetValue(attrs, kSecAttrKeyClass);
	if (kc == NULL || !CFEqual(kc, kSecAttrKeyClassPrivate)) {
		return false;
	}
	CFTypeRef ks = CFDictionaryGetValue(attrs, kSecAttrKeySizeInBits);
	if (ks == NULL) {
		return false;
	}
	if (CFGetTypeID(ks) == CFNumberGetTypeID()) {
		int bits = 0;
		if (!CFNumberGetValue((CFNumberRef)ks, kCFNumberIntType, &bits) || bits != 256) {
			return false;
		}
	} else if (CFGetTypeID(ks) == CFStringGetTypeID()) {
		if (!CFEqual(ks, CFSTR("256"))) {
			return false;
		}
	} else {
		return false;
	}
	return true;
}

static SecKeyRef (*orig_ids_SecKeyCreateWithData)(CFDataRef, CFDictionaryRef, CFErrorRef *);
static SecKeyRef
hook_ids_SecKeyCreateWithData(CFDataRef keyData, CFDictionaryRef attributes, CFErrorRef *error)
{
	SecKeyRef (*orig_fn)(CFDataRef, CFDictionaryRef, CFErrorRef *) =
	    __atomic_load_n(&orig_ids_SecKeyCreateWithData, __ATOMIC_ACQUIRE);
	if (orig_fn == NULL) {
		return NULL;
	}
	if (g_is_identityservicesd && t_in_ids_seckey_hook == 0 && attributes != NULL) {
		CFTypeRef tkObj = CFDictionaryGetValue(attributes, kSecAttrTokenID);
		char tkbuf[64];
		if (tkObj != NULL && CFGetTypeID(tkObj) == CFStringGetTypeID() &&
		    rw_cfstring_to_cstr((CFStringRef)tkObj, tkbuf, sizeof(tkbuf))) {
			const uint8_t *kd_ptr = NULL;
			size_t kd_len = 0u;
			if (keyData != NULL && CFGetTypeID(keyData) == CFDataGetTypeID()) {
				CFIndex l = CFDataGetLength(keyData);
				if (l > 0) {
					kd_ptr = CFDataGetBytePtr(keyData);
					kd_len = (size_t)l;
				}
			}
			CFTypeRef toidObj = CFDictionaryGetValue(attributes, CFSTR("toid"));
			CFDataRef toidData = (toidObj != NULL && CFGetTypeID(toidObj) == CFDataGetTypeID())
			    ? (CFDataRef)toidObj : NULL;
			const uint8_t *td_ptr = NULL;
			size_t td_len = 0u;
			if (toidData != NULL) {
				CFIndex l = CFDataGetLength(toidData);
				if (l > 0) {
					td_ptr = CFDataGetBytePtr(toidData);
					td_len = (size_t)l;
				}
			}
			bool use_toid = false;
			if (rw_ids_should_sw_import_seckey(g_is_identityservicesd, tkbuf,
			    kd_ptr, kd_len, td_ptr, td_len, &use_toid)) {
				CFDataRef swData = use_toid ? toidData : keyData;
				int bits256 = 256;
				CFNumberRef szNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &bits256);
				const void *keys[3] = {
					kSecAttrKeyType,
					kSecAttrKeyClass,
					kSecAttrKeySizeInBits,
				};
				const void *vals[3] = {
					kSecAttrKeyTypeECSECPrimeRandom,
					kSecAttrKeyClassPrivate,
					szNum,
				};
				CFDictionaryRef swAttrs = CFDictionaryCreate(kCFAllocatorDefault,
				    keys, vals, 3, &kCFTypeDictionaryKeyCallBacks,
				    &kCFTypeDictionaryValueCallBacks);
				if (szNum != NULL) {
					CFRelease(szNum);
				}
				if (swAttrs != NULL) {
					t_in_ids_seckey_hook++;
					SecKeyRef sk = orig_fn(swData, swAttrs, error);
					t_in_ids_seckey_hook--;
					CFRelease(swAttrs);
					if (__atomic_fetch_add(&g_ids_seckey_import_log_cnt, 1u, __ATOMIC_RELAXED) < 12u) {
						rw_ids_diag_line("Tetra SecKeyCreateWithData sw-import ok=%d use_toid=%d",
						    sk != NULL ? 1 : 0, use_toid ? 1 : 0);
					}
					return sk;
				}
			}
		}
	}
	return orig_fn(keyData, attributes, error);
}

static CFDictionaryRef (*orig_ids_SecKeyCopyAttributes)(SecKeyRef);
static CFDictionaryRef
hook_ids_SecKeyCopyAttributes(SecKeyRef key)
{
	void *ra_raw = __builtin_return_address(0);
#if defined(__has_feature) && __has_feature(ptrauth_calls)
	uintptr_t ra = (uintptr_t)ptrauth_strip(ra_raw, ptrauth_key_return_address);
#else
	uintptr_t ra = (uintptr_t)ra_raw;
#endif
	CFDictionaryRef (*orig_fn)(SecKeyRef) =
	    __atomic_load_n(&orig_ids_SecKeyCopyAttributes, __ATOMIC_ACQUIRE);
	if (orig_fn == NULL) {
		return NULL;
	}
	CFDictionaryRef attrs = orig_fn(key);
	if (g_is_identityservicesd && t_in_ids_seckey_hook == 0 && attrs != NULL && key != NULL) {
		uintptr_t mp_end = __atomic_load_n(&g_ids_mp_text_end, __ATOMIC_ACQUIRE);
		if (mp_end == 0u) {
			rw_ids_refresh_mp_text_bounds();
			mp_end = __atomic_load_n(&g_ids_mp_text_end, __ATOMIC_ACQUIRE);
		}
		uintptr_t mp_start = __atomic_load_n(&g_ids_mp_text_start, __ATOMIC_ACQUIRE);
		bool has_toid = CFDictionaryGetValue(attrs, CFSTR("toid")) != NULL;
		bool has_tkid = CFDictionaryGetValue(attrs, kSecAttrTokenID) != NULL;
		bool is_p256_priv = rw_ids_attrs_is_sw_p256_priv(attrs);
		if (rw_ids_should_synthesize_toid_attr(g_is_identityservicesd, ra,
		    mp_start, mp_end, has_toid, has_tkid, is_p256_priv)) {
			t_in_ids_seckey_hook++;
			CFDataRef ext = SecKeyCopyExternalRepresentation(key, NULL);
			t_in_ids_seckey_hook--;
			if (ext != NULL) {
				CFIndex elen = CFDataGetLength(ext);
				if (elen > 0 && rw_ids_p256_x963_is_sw_priv_blob(
				    CFDataGetBytePtr(ext), (size_t)elen)) {
					CFMutableDictionaryRef m = CFDictionaryCreateMutableCopy(
					    kCFAllocatorDefault, 0, attrs);
					if (m != NULL) {
						CFDictionarySetValue(m, CFSTR("toid"), ext);
						CFRelease(ext);
						CFRelease(attrs);
						if (__atomic_fetch_add(&g_ids_seckey_attr_log_cnt, 1u, __ATOMIC_RELAXED) < 12u) {
							rw_ids_diag_line("Tetra SecKeyCopyAttributes MP toid synth OK bytes=%ld",
							    (long)elen);
						}
						return m;
					}
				}
				CFRelease(ext);
			}
		}
	}
	return attrs;
}

static void
install_ids_seckey_hooks(void)
{
	static bool sk_done = false;
	if (!g_is_identityservicesd) {
		return;
	}
	pthread_mutex_lock(&g_ids_seckey_hook_mu);
	if (sk_done) {
		pthread_mutex_unlock(&g_ids_seckey_hook_mu);
		return;
	}
	sk_done = true;
	bool mp_ok = rw_ids_refresh_mp_text_bounds();
	rw_mshook_fn_t mshook = rw_resolve_mshook();
	if (mshook == NULL) {
		pthread_mutex_unlock(&g_ids_seckey_hook_mu);
		rw_ids_diag_line("install_ids_seckey_hooks skipped (no libsubstrate)");
		return;
	}
	mshook((void *)SecKeyCreateWithData, (void *)hook_ids_SecKeyCreateWithData,
	    (void **)&orig_ids_SecKeyCreateWithData);
	mshook((void *)SecKeyCopyAttributes, (void *)hook_ids_SecKeyCopyAttributes,
	    (void **)&orig_ids_SecKeyCopyAttributes);
	__atomic_thread_fence(__ATOMIC_RELEASE);
	pthread_mutex_unlock(&g_ids_seckey_hook_mu);
	rw_record_boot_hooks(RW_GRP_KC, 2);
	rw_ids_diag_line("Tetra SecKey hooks installed (mp_bounds=%d)", mp_ok ? 1 : 0);
}

/* Hook 7: -[IDSRegistrationMessage handleResponseDictionary:] -> strictly zero-PII response breakdown */
static void (*orig_ids_regmsg_handle_resp)(id, SEL, NSDictionary *);
static void
hook_ids_regmsg_handle_resp(id self, SEL _cmd, NSDictionary *response)
{
	void (*orig_fn)(id, SEL, NSDictionary *) =
	    __atomic_load_n(&orig_ids_regmsg_handle_resp, __ATOMIC_ACQUIRE);
	if (orig_fn != NULL) {
		orig_fn(self, _cmd, response);
	}
	if (!g_is_identityservicesd || ![response isKindOfClass:[NSDictionary class]]) {
		return;
	}
	@autoreleasepool {
		long topStatus = -1L;
		if ([response[@"status"] isKindOfClass:[NSNumber class]]) {
			topStatus = [(NSNumber *)response[@"status"] longValue];
		}
		long hbi = -1L;
		if ([response[@"next-hbi"] isKindOfClass:[NSNumber class]]) {
			hbi = [(NSNumber *)response[@"next-hbi"] longValue];
		}
		char topKeys[96];
		topKeys[0] = '\0';
		NSArray *sortedKeys = [[response allKeys] sortedArrayUsingComparator:^NSComparisonResult(id a, id b) {
			NSString *sa = [a isKindOfClass:[NSString class]] ? (NSString *)a : @"";
			NSString *sb = [b isKindOfClass:[NSString class]] ? (NSString *)b : @"";
			return [sa compare:sb];
		}];
		for (id k in sortedKeys) {
			if (![k isKindOfClass:[NSString class]]) continue;
			char kn[32];
			rw_ids_sanitize_diag_text([(NSString *)k UTF8String], kn, sizeof(kn));
			if (kn[0] == '\0') continue;
			if (topKeys[0] != '\0') strlcat(topKeys, ",", sizeof(topKeys));
			strlcat(topKeys, kn, sizeof(topKeys));
		}
		char msgClean[80];
		msgClean[0] = '\0';
		if ([response[@"message"] isKindOfClass:[NSString class]]) {
			rw_ids_sanitize_diag_text([(NSString *)response[@"message"] UTF8String],
			    msgClean, sizeof(msgClean));
		}
		char alertClean[128];
		alertClean[0] = '\0';
		id topAlert = response[@"alert"];
		if ([topAlert isKindOfClass:[NSDictionary class]]) {
			NSDictionary *ad = (NSDictionary *)topAlert;
			char tBuf[48], bBuf[72];
			tBuf[0] = '\0';
			bBuf[0] = '\0';
			if ([ad[@"title"] isKindOfClass:[NSString class]]) {
				rw_ids_sanitize_diag_text([(NSString *)ad[@"title"] UTF8String], tBuf, sizeof(tBuf));
			}
			if ([ad[@"body"] isKindOfClass:[NSString class]]) {
				rw_ids_sanitize_diag_text([(NSString *)ad[@"body"] UTF8String], bBuf, sizeof(bBuf));
			}
			snprintf(alertClean, sizeof(alertClean), "t=%s|b=%s", tBuf, bBuf);
		}
		char svcSummary[128];
		svcSummary[0] = '\0';
		int svcCnt = 0;
		id svcsObj = response[@"services"];
		if ([svcsObj isKindOfClass:[NSArray class]]) {
			NSArray *svcs = (NSArray *)svcsObj;
			svcCnt = (int)svcs.count;
			for (id sObj in svcs) {
				if (![sObj isKindOfClass:[NSDictionary class]]) continue;
				NSDictionary *sd = (NSDictionary *)sObj;
				const char *sn = [sd[@"service"] isKindOfClass:[NSString class]]
				    ? [(NSString *)sd[@"service"] UTF8String] : "?";
				const char *tail = sn != NULL ? strrchr(sn, '.') : NULL;
				const char *shortName = (tail != NULL && tail[1] != '\0') ? tail + 1 : (sn ?: "?");
				long sSt = [sd[@"status"] isKindOfClass:[NSNumber class]]
				    ? [(NSNumber *)sd[@"status"] longValue] : -1L;
				int uCnt = 0;
				long firstUSt = -1L;
				int certCnt = 0;
				int uAlertCnt = 0;
				if ([sd[@"users"] isKindOfClass:[NSArray class]]) {
					NSArray *us = (NSArray *)sd[@"users"];
					uCnt = (int)us.count;
					for (id uObj in us) {
						if (![uObj isKindOfClass:[NSDictionary class]]) continue;
						NSDictionary *ud = (NSDictionary *)uObj;
						if (firstUSt == -1L && [ud[@"status"] isKindOfClass:[NSNumber class]]) {
							firstUSt = [(NSNumber *)ud[@"status"] longValue];
						}
						if ([ud[@"cert"] isKindOfClass:[NSData class]] &&
						    [(NSData *)ud[@"cert"] length] > 0u) {
							certCnt++;
						}
						if ([ud[@"alert"] isKindOfClass:[NSDictionary class]]) {
							uAlertCnt++;
							if (alertClean[0] == '\0') {
								NSDictionary *ad = (NSDictionary *)ud[@"alert"];
								char tBuf[48], bBuf[72];
								tBuf[0] = '\0';
								bBuf[0] = '\0';
								if ([ad[@"title"] isKindOfClass:[NSString class]]) {
									rw_ids_sanitize_diag_text([(NSString *)ad[@"title"] UTF8String], tBuf, sizeof(tBuf));
								}
								if ([ad[@"body"] isKindOfClass:[NSString class]]) {
									rw_ids_sanitize_diag_text([(NSString *)ad[@"body"] UTF8String], bBuf, sizeof(bBuf));
								}
								snprintf(alertClean, sizeof(alertClean), "u_t=%s|b=%s", tBuf, bBuf);
							}
						}
					}
				}
				char ent[48];
				snprintf(ent, sizeof(ent), "%s:%ld/u%d:%ld/c%d/a%d",
				    shortName, sSt, uCnt, firstUSt, certCnt, uAlertCnt);
				if (svcSummary[0] != '\0') strlcat(svcSummary, ",", sizeof(svcSummary));
				strlcat(svcSummary, ent, sizeof(svcSummary));
			}
		}
		rw_ids_diag_line("RESP st=%ld hbi=%ld keys=[%s] svcs=%d[%s] msg=[%s] alert=[%s]",
		    topStatus, hbi, topKeys, svcCnt, svcSummary, msgClean, alertClean);
	}
}

/* Hook 2: +[IDSValidationSession isSigningSupported] */
static BOOL (*orig_ids_val_sess_signing_supported)(id, SEL);
static BOOL
hook_ids_val_sess_signing_supported(id self, SEL _cmd)
{
	rw_nac_signer_conf_t conf;
	rw_read_cached_nac_conf(&conf);
	if (rw_ids_should_disable_pisco_baa(g_is_identityservicesd, conf.bridge_enabled)) {
		return NO;
	}
	BOOL (*orig_fn)(id, SEL) = __atomic_load_n(&orig_ids_val_sess_signing_supported, __ATOMIC_ACQUIRE);
	return orig_fn != NULL ? orig_fn(self, _cmd) : NO;
}

/* Hook 3: -[FTIDSMessage wantsBAASigning] */
static BOOL (*orig_ids_ftids_wants_baa)(id, SEL);
static BOOL
hook_ids_ftids_wants_baa(id self, SEL _cmd)
{
	rw_nac_signer_conf_t conf;
	rw_read_cached_nac_conf(&conf);
	if (rw_ids_should_disable_pisco_baa(g_is_identityservicesd, conf.bridge_enabled)) {
		return NO;
	}
	BOOL (*orig_fn)(id, SEL) = __atomic_load_n(&orig_ids_ftids_wants_baa, __ATOMIC_ACQUIRE);
	return orig_fn != NULL ? orig_fn(self, _cmd) : NO;
}

/* Hook 4: -[IDSProfileValidateInvitationContext wantsBAASigning] */
static BOOL (*orig_ids_prof_val_wants_baa)(id, SEL);
static BOOL
hook_ids_prof_val_wants_baa(id self, SEL _cmd)
{
	rw_nac_signer_conf_t conf;
	rw_read_cached_nac_conf(&conf);
	if (rw_ids_should_disable_pisco_baa(g_is_identityservicesd, conf.bridge_enabled)) {
		return NO;
	}
	BOOL (*orig_fn)(id, SEL) = __atomic_load_n(&orig_ids_prof_val_wants_baa, __ATOMIC_ACQUIRE);
	return orig_fn != NULL ? orig_fn(self, _cmd) : NO;
}

/* Hook 4b: -[IDSProfileGetDefaultInvitationContext wantsBAASigning] */
static BOOL (*orig_ids_prof_def_wants_baa)(id, SEL);
static BOOL
hook_ids_prof_def_wants_baa(id self, SEL _cmd)
{
	rw_nac_signer_conf_t conf;
	rw_read_cached_nac_conf(&conf);
	if (rw_ids_should_disable_pisco_baa(g_is_identityservicesd, conf.bridge_enabled)) {
		return NO;
	}
	BOOL (*orig_fn)(id, SEL) = __atomic_load_n(&orig_ids_prof_def_wants_baa, __ATOMIC_ACQUIRE);
	return orig_fn != NULL ? orig_fn(self, _cmd) : NO;
}

/* Hook 4c: -[IDSAuthenticateMessage wantsBAASigning] (id-authenticate-phone-number) */
static BOOL (*orig_ids_auth_msg_wants_baa)(id, SEL);
static BOOL
hook_ids_auth_msg_wants_baa(id self, SEL _cmd)
{
	rw_nac_signer_conf_t conf;
	rw_read_cached_nac_conf(&conf);
	if (rw_ids_should_disable_pisco_baa(g_is_identityservicesd, conf.bridge_enabled)) {
		return NO;
	}
	BOOL (*orig_fn)(id, SEL) = __atomic_load_n(&orig_ids_auth_msg_wants_baa, __ATOMIC_ACQUIRE);
	return orig_fn != NULL ? orig_fn(self, _cmd) : NO;
}

/* Hook 4d: -[IDSAuthenticateUsersMessage wantsBAASigning] (id-authenticate-multiple-users) */
static BOOL (*orig_ids_auth_users_wants_baa)(id, SEL);
static BOOL
hook_ids_auth_users_wants_baa(id self, SEL _cmd)
{
	rw_nac_signer_conf_t conf;
	rw_read_cached_nac_conf(&conf);
	if (rw_ids_should_disable_pisco_baa(g_is_identityservicesd, conf.bridge_enabled)) {
		return NO;
	}
	BOOL (*orig_fn)(id, SEL) = __atomic_load_n(&orig_ids_auth_users_wants_baa, __ATOMIC_ACQUIRE);
	return orig_fn != NULL ? orig_fn(self, _cmd) : NO;
}

/* Hook 5: -[FTDeviceSupport userAgentString] -> aligned "[macOS,27.0.1,26A434,Mac14,2]" */
static NSString *(*orig_ids_ftdev_ua_str)(id, SEL);
static NSString *
hook_ids_ftdev_ua_str(id self, SEL _cmd)
{
	rw_nac_signer_conf_t conf;
	rw_read_cached_nac_conf(&conf);
	if (rw_ids_should_disable_pisco_baa(g_is_identityservicesd, conf.bridge_enabled)) {
		char ua_copy[128];
		pthread_mutex_lock(&g_ids_ua_mu);
		strlcpy(ua_copy, g_ids_ua_buf, sizeof(ua_copy));
		pthread_mutex_unlock(&g_ids_ua_mu);
		NSString *ua = [NSString stringWithUTF8String:ua_copy];
		if (ua != nil && ua.length > 0) {
			return ua;
		}
		return @RW_IDS_DEFAULT_UA_STR;
	}
	NSString *(*orig_fn)(id, SEL) = __atomic_load_n(&orig_ids_ftdev_ua_str, __ATOMIC_ACQUIRE);
	return orig_fn != NULL ? orig_fn(self, _cmd) : nil;
}

/* Hook 6: -[IDSValidationQueue queueBuildingValidationDataIfNecessaryForMessage:subsystem:withQueueCompletion:sendBlock:] */
typedef void (*rw_ids_valq_fn_t)(id, SEL, id, NSInteger, void (^)(BOOL), void (^)(id));
static rw_ids_valq_fn_t orig_ids_valq_queue_msg = NULL;

static void
hook_ids_valq_queue_msg(
    id self,
    SEL _cmd,
    id message,
    NSInteger subsystem,
    void (^queueCompletion)(BOOL),
    void (^sendBlock)(id))
{
	rw_ids_valq_fn_t orig_fn = __atomic_load_n(&orig_ids_valq_queue_msg, __ATOMIC_ACQUIRE);
	rw_nac_signer_conf_t conf;
	rw_read_cached_nac_conf(&conf);
	SEL setValSel = sel_registerName("setValidationData:");
	bool hasMsg = (message != nil);
	bool respSetVal = hasMsg && [message respondsToSelector:setValSel];
	bool cbOpen = rw_cb_is_open(&g_ids_nac_cb_mu, &g_ids_nac_cb);

	if (!rw_ids_should_bridge_validation(g_is_identityservicesd, conf.bridge_enabled, cbOpen, hasMsg, respSetVal)) {
		if (orig_fn != NULL) {
			orig_fn(self, _cmd, message, subsystem, queueCompletion, sendBlock);
		} else if (queueCompletion != nil) {
			queueCompletion(NO);
		}
		return;
	}

	/* Case A: Pre-warm call from buildValidationCredentialsIfNeededForSubsystem: (message == nil) */
	if (!hasMsg) {
		int64_t now_ms = rw_monotonic_ms();
		int64_t prev_ms = __atomic_load_n(&g_ids_prewarm_ts_ms, __ATOMIC_ACQUIRE);
		if (prev_ms == 0LL || (now_ms - prev_ms) >= RW_IDS_PREWARM_COOLDOWN_MS) {
			if (__atomic_compare_exchange_n(&g_ids_prewarm_ts_ms, &prev_ms, now_ms,
			        false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
				rw_nac_signer_conf_t confCopy = conf;
				dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
					@autoreleasepool {
						rw_ids_nac_reply_t warmRep;
						if (rw_ids_nac_bridge_fetch(&confCopy, &warmRep)) {
							rw_cb_ok(&g_ids_nac_cb_mu, &g_ids_nac_cb);
							rw_ids_diag_line("prewarm OK bytes=%lu model=%s sw=%s",
							    (unsigned long)warmRep.validationData.length,
							    warmRep.hwModel.UTF8String ?: RW_IDS_DEFAULT_HW_MODEL,
							    warmRep.softwareVersion.UTF8String ?: RW_IDS_DEFAULT_SW_VERSION);
						} else {
							rw_cb_fail(&g_ids_nac_cb_mu, &g_ids_nac_cb, 2000LL, 15000LL);
							rw_ids_diag_line("prewarm FAIL (sub=%ld)", (long)subsystem);
						}
					}
				});
			}
		}
		if (queueCompletion != nil) {
			queueCompletion(NO);
		}
		return;
	}

	/* Case B: Real message requiring validation-data */
	if (sendBlock == nil) {
		if (orig_fn != NULL) {
			orig_fn(self, _cmd, message, subsystem, queueCompletion, sendBlock);
		} else if (queueCompletion != nil) {
			queueCompletion(NO);
		}
		return;
	}

	void (^sb)(id) = [sendBlock copy];
	id msgKeep = message;
	id selfKeep = self;
	rw_nac_signer_conf_t confCopy = conf;
	if (queueCompletion != nil) {
		queueCompletion(YES);
	}
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		@autoreleasepool {
			rw_ids_nac_reply_t rep;
			bool ok = rw_ids_nac_bridge_fetch(&confCopy, &rep);
			dispatch_queue_t pq = rw_ids_resolve_primary_queue();
			if (ok && rep.validationData != nil) {
				rw_cb_ok(&g_ids_nac_cb_mu, &g_ids_nac_cb);
				NSData *valKeep = rep.validationData;
				NSString *hwKeep = rep.hwModel;
				NSString *osKeep = rep.osVersion;
				NSString *swKeep = rep.softwareVersion;
				NSString *pvKeep = rep.osProductVersion;
				NSString *duKeep = rep.deviceUuid;
				dispatch_async(pq, ^{
					@autoreleasepool {
						rw_ids_nac_reply_t r2 = {
							.validationData = valKeep,
							.hwModel = hwKeep,
							.osVersion = osKeep,
							.softwareVersion = swKeep,
							.osProductVersion = pvKeep,
							.deviceUuid = duKeep,
						};
						((void (*)(id, SEL, NSData *))objc_msgSend)(msgKeep, setValSel, valKeep);
						int pdd = rw_ids_align_registration_message(msgKeep, &r2);
						const char *hw_s = hwKeep.UTF8String ?: RW_IDS_DEFAULT_HW_MODEL;
						const char *os_s = osKeep.UTF8String ?: RW_IDS_DEFAULT_OS_VERSION;
						const char *sw_s = swKeep.UTF8String ?: RW_IDS_DEFAULT_SW_VERSION;
						rw_ids_diag_line("IDS validation OK sub=%ld bytes=%lu model=%s os=%s sw=%s pdd=%d",
						    (long)subsystem, (unsigned long)valKeep.length, hw_s, os_s, sw_s, pdd);
						rw_ids_diag_outgoing_regmsg(msgKeep);
						rw_log("redwood_store[identityservicesd]: IDS validation-data attached (sub=%ld bytes=%lu model=%s sw=%s pdd=%d)\n",
						    (long)subsystem, (unsigned long)valKeep.length, hw_s, sw_s, pdd);
						sb(msgKeep);
					}
				});
				return;
			}
			rw_cb_fail(&g_ids_nac_cb_mu, &g_ids_nac_cb, 2000LL, 15000LL);
			rw_ids_diag_line("IDS validation FAIL sub=%ld -> fallback orig", (long)subsystem);
			rw_log("redwood_store[identityservicesd]: IDS validation-data bridge failed (sub=%ld) -> fallback orig\n",
			    (long)subsystem);
			dispatch_async(pq, ^{
				@autoreleasepool {
					if (orig_fn != NULL) {
						orig_fn(selfKeep, _cmd, msgKeep, subsystem, nil, sb);
					}
				}
			});
		}
	});
}

static pthread_mutex_t g_ids_pnr_mode_mu = PTHREAD_MUTEX_INITIALIZER;
static int64_t g_ids_pnr_mode_ts_ms = 0LL;
static long g_ids_pnr_mode_cached = RW_IDS_PNR_MODE_PASSTHROUGH;
static uint32_t g_ids_pnr_mode_log_cnt = 0u;

static long
rw_ids_read_cached_pnr_mode(void)
{
	int64_t now_ms = rw_monotonic_ms();
	pthread_mutex_lock(&g_ids_pnr_mode_mu);
	if (rw_cache_is_fresh(g_ids_pnr_mode_ts_ms, now_ms, RW_IDS_PNR_MODE_CACHE_TTL_MS)) {
		long v = g_ids_pnr_mode_cached;
		pthread_mutex_unlock(&g_ids_pnr_mode_mu);
		return v;
	}
	pthread_mutex_unlock(&g_ids_pnr_mode_mu);

	long mode = RW_IDS_PNR_MODE_PASSTHROUGH;
	int fd = rw_open_retry(RW_IDS_PNR_MODE_PATH, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0);
	if (fd >= 0) {
		struct stat st;
		if (fstat(fd, &st) == 0 &&
		    rw_ids_pnr_mode_validate_stat((uint32_t)st.st_mode, (uint32_t)st.st_uid, (int64_t)st.st_size)) {
			char buf[RW_IDS_PNR_MODE_MAX_BYTES + 1];
			ssize_t n;
			do {
				n = read(fd, buf, (size_t)RW_IDS_PNR_MODE_MAX_BYTES);
			} while (n < 0 && errno == EINTR);
			if (n >= 0) {
				buf[n] = '\0';
				mode = rw_ids_pnr_mode_parse(buf, (size_t)n);
			}
		} else {
			mode = RW_IDS_PNR_MODE_PASSTHROUGH;
		}
		close(fd);
	}
	pthread_mutex_lock(&g_ids_pnr_mode_mu);
	g_ids_pnr_mode_cached = mode;
	g_ids_pnr_mode_ts_ms = now_ms;
	pthread_mutex_unlock(&g_ids_pnr_mode_mu);
	return mode;
}

/* Hook 8: -[IDSPhoneNumberValidationModeArbiter validationMode] -> prefer free TS.43 SMSLess (4) */
static long (*orig_ids_pnr_validation_mode)(id, SEL);
static long
hook_ids_pnr_validation_mode(id self, SEL _cmd)
{
	long (*orig_fn)(id, SEL) = __atomic_load_n(&orig_ids_pnr_validation_mode, __ATOMIC_ACQUIRE);
	long orig_mode = orig_fn != NULL ? orig_fn(self, _cmd) : RW_IDS_PNR_MODE_PREFLIGHT;
	long cfg = rw_ids_read_cached_pnr_mode();
	long resolved = rw_ids_pnr_resolve_validation_mode(g_is_identityservicesd, cfg, orig_mode);
	if (g_is_identityservicesd &&
	    __atomic_fetch_add(&g_ids_pnr_mode_log_cnt, 1u, __ATOMIC_RELAXED) < 8u) {
		rw_ids_diag_line("PNR arbiter validationMode orig=%ld cfg=%ld -> %ld",
		    orig_mode, cfg, resolved);
	}
	return resolved;
}

/* Hook 9: -[IDSPhoneNumberValidationStateMachine PNRResponseReceivedWithResponseData:] (strictly zero-PII) */
static void (*orig_ids_pnr_resp_received)(id, SEL, id);
static void
hook_ids_pnr_resp_received(id self, SEL _cmd, id respData)
{
	void (*orig_fn)(id, SEL, id) = __atomic_load_n(&orig_ids_pnr_resp_received, __ATOMIC_ACQUIRE);
	if (orig_fn != NULL) {
		orig_fn(self, _cmd, respData);
	}
	if (!g_is_identityservicesd) {
		return;
	}
	@autoreleasepool {
		int ok = -1;
		unsigned long sigLen = 0u;
		int hasNum = 0;
		int hasPb = 0;
		if (respData != nil) {
			SEL sucSel = sel_registerName("success");
			SEL sigSel = sel_registerName("signature");
			SEL numSel = sel_registerName("phoneNumber");
			SEL pbSel  = sel_registerName("phoneBookNumber");
			if ([respData respondsToSelector:sucSel]) {
				ok = ((BOOL (*)(id, SEL))objc_msgSend)(respData, sucSel) ? 1 : 0;
			}
			if ([respData respondsToSelector:sigSel]) {
				id sigObj = ((id (*)(id, SEL))objc_msgSend)(respData, sigSel);
				if ([sigObj isKindOfClass:[NSData class]]) {
					sigLen = (unsigned long)[(NSData *)sigObj length];
				} else if ([sigObj isKindOfClass:[NSString class]]) {
					sigLen = (unsigned long)[(NSString *)sigObj length];
				}
			}
			if ([respData respondsToSelector:numSel]) {
				id nObj = ((id (*)(id, SEL))objc_msgSend)(respData, numSel);
				hasNum = ([nObj isKindOfClass:[NSString class]] && [(NSString *)nObj length] > 0u) ? 1 : 0;
			}
			if ([respData respondsToSelector:pbSel]) {
				id pObj = ((id (*)(id, SEL))objc_msgSend)(respData, pbSel);
				hasPb = ([pObj isKindOfClass:[NSString class]] && [(NSString *)pObj length] > 0u) ? 1 : 0;
			}
		}
		rw_ids_diag_line("PNR resp ok=%d sig_len=%lu has_num=%d has_pb=%d",
		    ok, sigLen, hasNum, hasPb);
	}
}

/* Hook 10: -[IDSAuthenticateUsersMessage handleResponseDictionary:] (strictly zero-PII) */
static void (*orig_ids_auth_users_handle_resp)(id, SEL, NSDictionary *);
static void
hook_ids_auth_users_handle_resp(id self, SEL _cmd, NSDictionary *response)
{
	void (*orig_fn)(id, SEL, NSDictionary *) =
	    __atomic_load_n(&orig_ids_auth_users_handle_resp, __ATOMIC_ACQUIRE);
	if (orig_fn != NULL) {
		orig_fn(self, _cmd, response);
	}
	if (!g_is_identityservicesd || ![response isKindOfClass:[NSDictionary class]]) {
		return;
	}
	@autoreleasepool {
		long topSt = [response[@"status"] isKindOfClass:[NSNumber class]]
		    ? [(NSNumber *)response[@"status"] longValue] : -1L;
		int rCnt = 0;
		long firstSt = -1L;
		int certCnt = 0;
		id arr = response[@"authentication-responses"];
		if ([arr isKindOfClass:[NSArray class]]) {
			NSArray *resps = (NSArray *)arr;
			rCnt = (int)resps.count;
			for (id item in resps) {
				if (![item isKindOfClass:[NSDictionary class]]) continue;
				NSDictionary *rd = (NSDictionary *)item;
				if (firstSt == -1L && [rd[@"status"] isKindOfClass:[NSNumber class]]) {
					firstSt = [(NSNumber *)rd[@"status"] longValue];
				}
				if ([rd[@"cert"] isKindOfClass:[NSData class]] &&
				    [(NSData *)rd[@"cert"] length] > 0u) {
					certCnt++;
				}
			}
		}
		rw_ids_diag_line("AUTH_USERS resp st=%ld cnt=%d first_st=%ld cert=%d",
		    topSt, rCnt, firstSt, certCnt);
	}
}

/* Hook 11: -[IDSPreflightMessage handleResponseDictionary:] (strictly zero-PII: status + allowlisted mechanism types) */
static void (*orig_ids_preflight_handle_resp)(id, SEL, NSDictionary *);
static void
hook_ids_preflight_handle_resp(id self, SEL _cmd, NSDictionary *response)
{
	void (*orig_fn)(id, SEL, NSDictionary *) =
	    __atomic_load_n(&orig_ids_preflight_handle_resp, __ATOMIC_ACQUIRE);
	if (orig_fn != NULL) {
		orig_fn(self, _cmd, response);
	}
	if (!g_is_identityservicesd || ![response isKindOfClass:[NSDictionary class]]) {
		return;
	}
	@autoreleasepool {
		long topSt = [response[@"status"] isKindOfClass:[NSNumber class]]
		    ? [(NSNumber *)response[@"status"] longValue] : -1L;
		int mCnt = 0;
		char mList[64];
		mList[0] = '\0';
		id arr = response[@"mechanisms"];
		if ([arr isKindOfClass:[NSArray class]]) {
			NSArray *mechs = (NSArray *)arr;
			mCnt = (int)mechs.count;
			for (id item in mechs) {
				if (![item isKindOfClass:[NSDictionary class]]) continue;
				id mObj = ((NSDictionary *)item)[@"mechanism"];
				const char *tag = "other";
				if ([mObj isKindOfClass:[NSString class]]) {
					NSString *ms = (NSString *)mObj;
					if ([ms isEqualToString:@"SMS"]) tag = "SMS";
					else if ([ms isEqualToString:@"SMSLess"]) tag = "SMSLess";
					else if ([ms isEqualToString:@"RCS_PNA"]) tag = "RCS_PNA";
				}
				if (mList[0] != '\0') strlcat(mList, ",", sizeof(mList));
				strlcat(mList, tag, sizeof(mList));
			}
		}
		rw_ids_diag_line("PREFLIGHT resp st=%ld mechs=%d[%s]", topSt, mCnt, mList);
	}
}

static bool
rw_ids_hooks_complete(void)
{
	return __atomic_load_n(&orig_ids_seckey_compact, __ATOMIC_ACQUIRE) != NULL &&
	       __atomic_load_n(&orig_ids_seckey_get_priv, __ATOMIC_ACQUIRE) != NULL &&
	       __atomic_load_n(&orig_ids_val_sess_signing_supported, __ATOMIC_ACQUIRE) != NULL &&
	       __atomic_load_n(&orig_ids_ftids_wants_baa, __ATOMIC_ACQUIRE) != NULL &&
	       __atomic_load_n(&orig_ids_prof_val_wants_baa, __ATOMIC_ACQUIRE) != NULL &&
	       __atomic_load_n(&orig_ids_prof_def_wants_baa, __ATOMIC_ACQUIRE) != NULL &&
	       __atomic_load_n(&orig_ids_auth_msg_wants_baa, __ATOMIC_ACQUIRE) != NULL &&
	       __atomic_load_n(&orig_ids_auth_users_wants_baa, __ATOMIC_ACQUIRE) != NULL &&
	       __atomic_load_n(&orig_ids_ftdev_ua_str, __ATOMIC_ACQUIRE) != NULL &&
	       __atomic_load_n(&orig_ids_valq_queue_msg, __ATOMIC_ACQUIRE) != NULL &&
	       __atomic_load_n(&orig_ids_regmsg_handle_resp, __ATOMIC_ACQUIRE) != NULL &&
	       __atomic_load_n(&orig_ids_pnr_validation_mode, __ATOMIC_ACQUIRE) != NULL &&
	       __atomic_load_n(&orig_ids_pnr_resp_received, __ATOMIC_ACQUIRE) != NULL &&
	       __atomic_load_n(&orig_ids_auth_users_handle_resp, __ATOMIC_ACQUIRE) != NULL &&
	       __atomic_load_n(&orig_ids_preflight_handle_resp, __ATOMIC_ACQUIRE) != NULL;
}

static void
install_ids_hooks(void)
{
	if (!g_is_identityservicesd) {
		return;
	}
	pthread_mutex_lock(&g_ids_hook_mu);
	int cnt = 0;
	if (objc_getClass("SecKeyP256Private") != Nil) {
		cnt += rw_hook_method("SecKeyP256Private", "compactPrivateKeyWithAccessControl:", true,
		    (IMP)hook_ids_seckey_compact, (IMP *)&orig_ids_seckey_compact) ? 1 : 0;
		cnt += rw_hook_method("SecKeyP256Private", "getPrivateKeyRefWithError:", false,
		    (IMP)hook_ids_seckey_get_priv, (IMP *)&orig_ids_seckey_get_priv) ? 1 : 0;
	}
	if (objc_getClass("IDSValidationSession") != Nil) {
		cnt += rw_hook_method("IDSValidationSession", "isSigningSupported", true,
		    (IMP)hook_ids_val_sess_signing_supported,
		    (IMP *)&orig_ids_val_sess_signing_supported) ? 1 : 0;
	}
	if (objc_getClass("FTIDSMessage") != Nil) {
		cnt += rw_hook_method("FTIDSMessage", "wantsBAASigning", false,
		    (IMP)hook_ids_ftids_wants_baa, (IMP *)&orig_ids_ftids_wants_baa) ? 1 : 0;
	}
	if (objc_getClass("IDSProfileValidateInvitationContext") != Nil) {
		cnt += rw_hook_method("IDSProfileValidateInvitationContext", "wantsBAASigning", false,
		    (IMP)hook_ids_prof_val_wants_baa, (IMP *)&orig_ids_prof_val_wants_baa) ? 1 : 0;
	}
	if (objc_getClass("IDSProfileGetDefaultInvitationContext") != Nil) {
		cnt += rw_hook_method("IDSProfileGetDefaultInvitationContext", "wantsBAASigning", false,
		    (IMP)hook_ids_prof_def_wants_baa, (IMP *)&orig_ids_prof_def_wants_baa) ? 1 : 0;
	}
	if (objc_getClass("IDSAuthenticateMessage") != Nil) {
		cnt += rw_hook_method("IDSAuthenticateMessage", "wantsBAASigning", false,
		    (IMP)hook_ids_auth_msg_wants_baa, (IMP *)&orig_ids_auth_msg_wants_baa) ? 1 : 0;
	}
	if (objc_getClass("IDSAuthenticateUsersMessage") != Nil) {
		cnt += rw_hook_method("IDSAuthenticateUsersMessage", "wantsBAASigning", false,
		    (IMP)hook_ids_auth_users_wants_baa, (IMP *)&orig_ids_auth_users_wants_baa) ? 1 : 0;
	}
	if (objc_getClass("FTDeviceSupport") != Nil) {
		cnt += rw_hook_method("FTDeviceSupport", "userAgentString", false,
		    (IMP)hook_ids_ftdev_ua_str, (IMP *)&orig_ids_ftdev_ua_str) ? 1 : 0;
	}
	if (objc_getClass("IDSValidationQueue") != Nil) {
		cnt += rw_hook_method("IDSValidationQueue",
		    "queueBuildingValidationDataIfNecessaryForMessage:subsystem:withQueueCompletion:sendBlock:",
		    false, (IMP)hook_ids_valq_queue_msg, (IMP *)&orig_ids_valq_queue_msg) ? 1 : 0;
	}
	if (objc_getClass("IDSRegistrationMessage") != Nil) {
		cnt += rw_hook_method("IDSRegistrationMessage", "handleResponseDictionary:", false,
		    (IMP)hook_ids_regmsg_handle_resp, (IMP *)&orig_ids_regmsg_handle_resp) ? 1 : 0;
	}
	if (objc_getClass("IDSPhoneNumberValidationModeArbiter") != Nil) {
		cnt += rw_hook_method("IDSPhoneNumberValidationModeArbiter", "validationMode", false,
		    (IMP)hook_ids_pnr_validation_mode, (IMP *)&orig_ids_pnr_validation_mode) ? 1 : 0;
	}
	if (objc_getClass("IDSPhoneNumberValidationStateMachine") != Nil) {
		cnt += rw_hook_method("IDSPhoneNumberValidationStateMachine",
		    "PNRResponseReceivedWithResponseData:", false,
		    (IMP)hook_ids_pnr_resp_received, (IMP *)&orig_ids_pnr_resp_received) ? 1 : 0;
	}
	if (objc_getClass("IDSAuthenticateUsersMessage") != Nil) {
		cnt += rw_hook_method("IDSAuthenticateUsersMessage", "handleResponseDictionary:", false,
		    (IMP)hook_ids_auth_users_handle_resp, (IMP *)&orig_ids_auth_users_handle_resp) ? 1 : 0;
	}
	if (objc_getClass("IDSPreflightMessage") != Nil) {
		cnt += rw_hook_method("IDSPreflightMessage", "handleResponseDictionary:", false,
		    (IMP)hook_ids_preflight_handle_resp, (IMP *)&orig_ids_preflight_handle_resp) ? 1 : 0;
	}
	if (rw_ids_hooks_complete()) {
		__atomic_store_n(&g_ids_all_hooks_done, 1, __ATOMIC_RELEASE);
	}
	pthread_mutex_unlock(&g_ids_hook_mu);
	rw_record_boot_hooks(RW_GRP_AA, cnt);
}

static void
rw_ids_image_added(const struct mach_header *hdr, intptr_t slide)
{
	if (!g_is_identityservicesd ||
	    __atomic_load_n(&g_ids_in_add_image_reg, __ATOMIC_ACQUIRE) != 0) {
		return;
	}
	bool all_done = __atomic_load_n(&g_ids_all_hooks_done, __ATOMIC_ACQUIRE) != 0;
	bool mp_done = __atomic_load_n(&g_ids_mp_text_end, __ATOMIC_ACQUIRE) != 0u;
	if (all_done && mp_done) {
		return;
	}
	if (hdr == NULL || hdr->magic != MH_MAGIC_64) {
		return;
	}
	const struct mach_header_64 *hdr64 = (const struct mach_header_64 *)hdr;
	if (!rw_store_macho_header_valid(hdr64->magic, hdr64->ncmds, hdr64->sizeofcmds)) {
		return;
	}
	const uint8_t *cmds_base = (const uint8_t *)(hdr64 + 1);
	uint32_t cmds_size = hdr64->sizeofcmds;
	uint32_t off = 0u;
	const char *name = NULL;
	for (uint32_t i = 0; i < hdr64->ncmds && off <= cmds_size; i++) {
		if (cmds_size - off < sizeof(struct load_command)) {
			break;
		}
		const struct load_command *cmd = (const struct load_command *)(cmds_base + off);
		if (cmd->cmdsize < sizeof(struct load_command) || cmd->cmdsize > cmds_size - off) {
			break;
		}
		if (cmd->cmd == LC_ID_DYLIB && cmd->cmdsize >= sizeof(struct dylib_command)) {
			uint32_t noff = ((const struct dylib_command *)cmd)->dylib.name.offset;
			if (rw_store_dylib_name_offset_valid(noff, cmd->cmdsize)) {
				const char *cand = (const char *)cmd + noff;
				size_t avail = (size_t)(cmd->cmdsize - noff);
				if (memchr(cand, '\0', avail) != NULL) {
					name = cand;
				}
			}
			break;
		}
		off += cmd->cmdsize;
	}
	if (name == NULL) {
		return;
	}
	const char *base = strrchr(name, '/');
	base = base != NULL ? base + 1 : name;
	if (!mp_done && strcmp(base, "MessageProtection") == 0) {
		rw_ids_record_mp_text_bounds_from_hdr(hdr, slide);
	}
	if (!all_done && rw_ids_image_wants_rehook(base)) {
		install_ids_hooks();
	}
}

static void
rw_ids_register_add_image_if_needed(void)
{
	if (!g_is_identityservicesd ||
	    (__atomic_load_n(&g_ids_all_hooks_done, __ATOMIC_ACQUIRE) != 0 &&
	     __atomic_load_n(&g_ids_mp_text_end, __ATOMIC_ACQUIRE) != 0u)) {
		return;
	}
	__atomic_store_n(&g_ids_in_add_image_reg, 1, __ATOMIC_RELEASE);
	_dyld_register_func_for_add_image(rw_ids_image_added);
	__atomic_store_n(&g_ids_in_add_image_reg, 0, __ATOMIC_RELEASE);
	if (__atomic_load_n(&g_ids_mp_text_end, __ATOMIC_ACQUIRE) == 0u) {
		rw_ids_refresh_mp_text_bounds();
	}
	if (__atomic_load_n(&g_ids_all_hooks_done, __ATOMIC_ACQUIRE) == 0) {
		install_ids_hooks();
	}
}

/* ============================================================================
 * dyld image callback & constructor
 * ============================================================================ */

static pthread_mutex_t g_store_hook_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile uint32_t g_late_image_epoch = 0;
static volatile int g_late_retry_armed = 0;
static _Thread_local int t_in_bundle_rehook = 0;

static void
rw_install_all_objc_hooks(void)
{
	pthread_mutex_lock(&g_store_hook_lock);
	if (g_is_passd) {
		install_passd_hooks();
		install_fp_guard_hooks();
		pthread_mutex_unlock(&g_store_hook_lock);
		return;
	}
	if (g_is_fp_guard_only) {
		install_fp_guard_hooks();
		pthread_mutex_unlock(&g_store_hook_lock);
		return;
	}
	if (g_is_preferences) {
		install_anisette_hooks();
		pthread_mutex_unlock(&g_store_hook_lock);
		return;
	}
	try_hook_pat();
	install_mescal_hooks();
	install_store_hooks();
	install_anisette_hooks();
	install_appstored_download_hooks();
	pthread_mutex_unlock(&g_store_hook_lock);
}

static inline bool
rw_acd_needs_ams_plugin_rehook(void)
{
	if (!g_is_accountsd) {
		return false;
	}
	return (__atomic_load_n(&g_acd_ams_plugin_hooked, __ATOMIC_ACQUIRE) == 0 &&
	        objc_getClass("AMSAccountNotificationPlugin") != Nil) ||
	       (__atomic_load_n(&g_acd_ams_logout_hooked, __ATOMIC_ACQUIRE) == 0 &&
	        objc_getClass("AMSLogoutTask") != Nil);
}

static BOOL (*orig_bundle_load)(id, SEL);
static BOOL
hook_bundle_load(id self, SEL _cmd)
{
	BOOL (*orig_fn)(id, SEL) = __atomic_load_n(&orig_bundle_load, __ATOMIC_ACQUIRE);
	if (orig_fn == NULL) {
		return NO;
	}
	uint32_t before = __atomic_load_n(&g_late_image_epoch, __ATOMIC_ACQUIRE);
	BOOL ok = orig_fn(self, _cmd);
	uint32_t after = __atomic_load_n(&g_late_image_epoch, __ATOMIC_ACQUIRE);
	if ((rw_bundle_load_needs_rehook(ok, before, after) || (ok && rw_acd_needs_ams_plugin_rehook())) &&
	    t_in_bundle_rehook == 0) {
		t_in_bundle_rehook++;
		rw_install_all_objc_hooks();
		t_in_bundle_rehook--;
	}
	return ok;
}

static BOOL (*orig_bundle_load_err)(id, SEL, NSError *__autoreleasing *);
static BOOL
hook_bundle_load_err(id self, SEL _cmd, NSError *__autoreleasing *error)
{
	BOOL (*orig_fn)(id, SEL, NSError *__autoreleasing *) =
	    __atomic_load_n(&orig_bundle_load_err, __ATOMIC_ACQUIRE);
	if (orig_fn == NULL) {
		return NO;
	}
	uint32_t before = __atomic_load_n(&g_late_image_epoch, __ATOMIC_ACQUIRE);
	BOOL ok = orig_fn(self, _cmd, error);
	uint32_t after = __atomic_load_n(&g_late_image_epoch, __ATOMIC_ACQUIRE);
	if ((rw_bundle_load_needs_rehook(ok, before, after) || (ok && rw_acd_needs_ams_plugin_rehook())) &&
	    t_in_bundle_rehook == 0) {
		t_in_bundle_rehook++;
		rw_install_all_objc_hooks();
		t_in_bundle_rehook--;
	}
	return ok;
}

static Class (*orig_bundle_principal_class)(id, SEL);
static Class
hook_bundle_principal_class(id self, SEL _cmd)
{
	Class (*orig_fn)(id, SEL) = __atomic_load_n(&orig_bundle_principal_class, __ATOMIC_ACQUIRE);
	if (orig_fn == NULL) {
		return Nil;
	}
	uint32_t before = __atomic_load_n(&g_late_image_epoch, __ATOMIC_ACQUIRE);
	Class cls = orig_fn(self, _cmd);
	uint32_t after = __atomic_load_n(&g_late_image_epoch, __ATOMIC_ACQUIRE);
	if ((rw_bundle_load_needs_rehook(cls != Nil, before, after) ||
	     (cls != Nil && rw_acd_needs_ams_plugin_rehook())) &&
	    t_in_bundle_rehook == 0) {
		t_in_bundle_rehook++;
		rw_install_all_objc_hooks();
		t_in_bundle_rehook--;
	}
	return cls;
}

static void
install_bundle_rehook(void)
{
	static bool done_bundle = false;
	if (done_bundle || objc_getClass("NSBundle") == Nil) {
		return;
	}
	int cnt = 0;
	cnt += rw_hook_method("NSBundle", "load", false,
	    (IMP)hook_bundle_load, (IMP *)&orig_bundle_load) ? 1 : 0;
	cnt += rw_hook_method("NSBundle", "loadAndReturnError:", false,
	    (IMP)hook_bundle_load_err, (IMP *)&orig_bundle_load_err) ? 1 : 0;
	cnt += rw_hook_method("NSBundle", "principalClass", false,
	    (IMP)hook_bundle_principal_class, (IMP *)&orig_bundle_principal_class) ? 1 : 0;
	if (cnt > 0) {
		done_bundle = true;
	}
}

_Static_assert(RW_STORE_MH_MAGIC_64 == MH_MAGIC_64 &&
    RW_STORE_MIN_DYLIB_NAME_OFF == sizeof(struct dylib_command),
    "Mach-O 64/dylib_command constants mismatch");

static bool
rw_store_hooks_complete_for_proc(void)
{
	return !rw_store_should_register_late_hooks_w22(
	    g_is_passd, g_is_preferences, g_is_akd, g_is_fp_guard_only,
	    __atomic_load_n(&g_passd_all_done, __ATOMIC_ACQUIRE) != 0,
	    __atomic_load_n(&g_pref_all_done, __ATOMIC_ACQUIRE) != 0,
	    __atomic_load_n(&g_akd_all_done, __ATOMIC_ACQUIRE) != 0,
	    __atomic_load_n(&g_fp_guard_only_all_done, __ATOMIC_ACQUIRE) != 0);
}

static volatile int g_in_add_image_register = 0;

static void
rw_image_added(const struct mach_header *hdr, intptr_t slide)
{
	(void)slide;
	if (__atomic_load_n(&g_in_add_image_register, __ATOMIC_ACQUIRE) != 0) {
		return;
	}
	if (hdr == NULL || hdr->magic != MH_MAGIC_64) {
		return;
	}
	const struct mach_header_64 *hdr64 = (const struct mach_header_64 *)hdr;
	if (!rw_store_macho_header_valid(hdr64->magic, hdr64->ncmds, hdr64->sizeofcmds)) {
		return;
	}
	const uint8_t *cmds_base = (const uint8_t *)(hdr64 + 1);
	uint32_t cmds_size = hdr64->sizeofcmds;
	uint32_t off = 0u;
	const char *name = NULL;
	for (uint32_t i = 0; i < hdr64->ncmds && off <= cmds_size; i++) {
		if (cmds_size - off < sizeof(struct load_command)) {
			break;
		}
		const struct load_command *cmd = (const struct load_command *)(cmds_base + off);
		if (cmd->cmdsize < sizeof(struct load_command) || cmd->cmdsize > cmds_size - off) {
			break;
		}
		if (cmd->cmd == LC_ID_DYLIB && cmd->cmdsize >= sizeof(struct dylib_command)) {
			uint32_t noff = ((const struct dylib_command *)cmd)->dylib.name.offset;
			if (rw_store_dylib_name_offset_valid(noff, cmd->cmdsize)) {
				const char *cand = (const char *)cmd + noff;
				size_t avail = (size_t)(cmd->cmdsize - noff);
				if (memchr(cand, '\0', avail) != NULL) {
					name = cand;
				}
			}
			break;
		}
		off += cmd->cmdsize;
	}
	const char *base = NULL;
	if (name != NULL) {
		base = strrchr(name, '/');
		base = base != NULL ? base + 1 : name;
	}
	bool complete = rw_store_hooks_complete_for_proc();
	uint32_t act = rw_store_add_image_decide_v20(
	    false, g_is_passd, g_is_preferences, g_wants_vfx,
	    __atomic_load_n(&g_metal_vfx_hooked, __ATOMIC_ACQUIRE) != 0,
	    complete, hdr64->filetype, base != NULL, base);
	if (!complete && (act & RW_STORE_IMG_ACT_REHOOK) == 0u && base != NULL &&
	    rw_store_image_wants_rehook_w22(g_is_passd, g_is_preferences, g_is_fp_guard_only, base)) {
		act |= RW_STORE_IMG_ACT_REHOOK;
	}
	if ((act & RW_STORE_IMG_ACT_PROBE_VFX) != 0u) {
		/* RedwoodMetal.bundle is MH_BUNDLE (no LC_ID_DYLIB); only UI/VFX processes probe it */
		try_hook_metal_vfx();
	}
	if ((act & RW_STORE_IMG_ACT_REHOOK) != 0u) {
		__atomic_fetch_add(&g_late_image_epoch, 1u, __ATOMIC_ACQ_REL);
		rw_install_all_objc_hooks();
		/* Coalesced delayed fallback for raw dlopen() callers that bypass NSBundle:
		 * dyld4 invokes add_image before libobjc map_images registers newly mapped classes.
		 * Skip scheduling any GCD timer if this daemon's hooks are already 100% complete. */
		if (!rw_store_hooks_complete_for_proc() &&
		    __atomic_exchange_n(&g_late_retry_armed, 1, __ATOMIC_ACQ_REL) == 0) {
			dispatch_queue_t q = dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0);
			dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 30LL * NSEC_PER_MSEC), q, ^{
				if (!rw_store_hooks_complete_for_proc()) {
					rw_install_all_objc_hooks();
				}
			});
			dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 150LL * NSEC_PER_MSEC), q, ^{
				__atomic_store_n(&g_late_retry_armed, 0, __ATOMIC_RELEASE);
				if (!rw_store_hooks_complete_for_proc()) {
					rw_install_all_objc_hooks();
				}
			});
		}
	}
}

static void
rw_register_add_image_cb(void)
{
	/*
	 * _dyld_register_func_for_add_image replays every already-loaded image synchronously
	 * before returning. Suppress that 400-600x replay storm since redwood_store26_init()
	 * just completed the full initial hook pass (eliminating redundant mutex/ObjC lookups
	 * and spurious +30ms/+150ms boot GCD worker wakeups across all 16 daemons).
	 */
	__atomic_store_n(&g_in_add_image_register, 1, __ATOMIC_RELEASE);
	_dyld_register_func_for_add_image(rw_image_added);
	__atomic_store_n(&g_in_add_image_register, 0, __ATOMIC_RELEASE);
	if (!rw_store_hooks_complete_for_proc()) {
		rw_install_all_objc_hooks();
	}
}

static void
rw_load_storefront(void)
{
	static const char *const kSfPaths[2] = {
		"/private/var/mobile/Library/Preferences/com.redwood.storeswitch/storefront.txt",
		"/private/var/hakios_sapd/storefront.txt",
	};
	char buf[64] = "";
	for (size_t i = 0u; i < 2u; i++) {
		int fd = rw_open_retry(kSfPaths[i], O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0);
		if (fd < 0) {
			continue;
		}
		struct stat st;
		if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) {
			ssize_t n;
			do {
				n = read(fd, buf, sizeof(buf) - 1u);
			} while (n < 0 && errno == EINTR);
			if (n > 0) {
				buf[n] = '\0';
				buf[strcspn(buf, "\r\n \t")] = '\0';
			} else {
				buf[0] = '\0';
			}
		}
		close(fd);
		if (rw_store_valid_storefront_str(buf)) {
			break;
		}
		buf[0] = '\0';
	}
	NSString *parsed = buf[0] != '\0' ? [NSString stringWithUTF8String:buf] : nil;
	g_storefront = (parsed != nil && parsed.length > 0) ? parsed : @DEFAULT_STOREFRONT;
}

static volatile int g_icloud_align_in_add_image = 0;
static volatile int g_icloud_align_add_image_registered = 0;

static void
rw_icloud_align_on_add_image(const struct mach_header *mh, intptr_t slide)
{
	(void)mh;
	(void)slide;
	if (__atomic_load_n(&g_icloud_align_in_add_image, __ATOMIC_ACQUIRE) != 0) {
		return;
	}
	if (objc_getClass("AKAppleIDSession") == Nil && objc_getClass("AARequest") == Nil) {
		return;
	}
	if (__atomic_exchange_n(&g_icloud_align_in_add_image, 1, __ATOMIC_ACQ_REL) != 0) {
		return;
	}
	install_anisette_hooks();
	__atomic_store_n(&g_icloud_align_in_add_image, 0, __ATOMIC_RELEASE);
}

static void
rw_icloud_align_register_add_image_if_needed(void)
{
	if (objc_getClass("AKAppleIDSession") != Nil && objc_getClass("AARequest") != Nil) {
		return;
	}
	if (__atomic_exchange_n(&g_icloud_align_add_image_registered, 1, __ATOMIC_ACQ_REL) != 0) {
		return;
	}
	__atomic_store_n(&g_icloud_align_in_add_image, 1, __ATOMIC_RELEASE);
	_dyld_register_func_for_add_image(rw_icloud_align_on_add_image);
	__atomic_store_n(&g_icloud_align_in_add_image, 0, __ATOMIC_RELEASE);
}

__attribute__((constructor))
static void
redwood_store26_init(void)
{
	char hooks_buf[256];
	const char *pn = getprogname();
	if (pn != NULL && *pn != '\0') {
		strlcpy(g_proc, pn, sizeof(g_proc));
	}
	g_store_verbose = rw_store_verbose_enabled(getenv("RW_STORE_VERBOSE"));
	g_fp_force_probe = rw_store_force_fp_probe_enabled(getenv("RW_FAIRPLAYD_FORCE_PROBE"));
	rw_store_boot_summary_init(&g_boot_summary);
	g_storefront = @DEFAULT_STOREFRONT;

	g_is_appstore = (strcmp(g_proc, "AppStore") == 0);
	g_is_appstored = (strcmp(g_proc, "appstored") == 0);
	if (g_is_appstored) {
		rw_store_log_reset_on_boot();
	}
	g_is_accountsd = (strcmp(g_proc, "accountsd") == 0);
	g_is_appleaccountd = (strcmp(g_proc, "appleaccountd") == 0);
	g_is_preferences = rw_proc_is_preferences_only(g_proc);
	g_is_passd = rw_proc_is_passd_only(g_proc);
	g_is_itunescloudd = rw_proc_is_itunescloudd_only(g_proc);
	g_is_fp_guard_only = rw_proc_is_fp_guard_only(g_proc);
	g_is_akd = (strcmp(g_proc, "akd") == 0);
	g_is_mad = (strcmp(g_proc, "mobileactivationd") == 0);
	g_is_installd = (strcmp(g_proc, "installd") == 0 || strcmp(g_proc, "installcoordinationd") == 0);
	g_is_cdpd = (strcmp(g_proc, "cdpd") == 0);
	g_is_cloudd = rw_proc_is_cloudd_only(g_proc);
	g_is_sbd = (strcmp(g_proc, "com.apple.sbd") == 0);
	g_is_icloud_kc_only = rw_proc_is_icloud_kc_only(g_proc);
	g_is_apsd = rw_proc_is_apsd_only(g_proc);
	g_is_identityservicesd = rw_proc_is_identityservicesd_only(g_proc);
	g_wants_vfx = rw_store_proc_wants_vfx(g_proc);
	if (g_is_mad) {
		install_mad_hooks();
		return;
	}
	if (g_is_installd) {
		install_store_compat_mg_hooks();
		return;
	}
	if (g_is_cdpd) {
		g_needs_kc_compat = true;
		install_akd_kc_hooks();
		install_cdpd_hooks();
		install_anisette_hooks();
		rw_icloud_align_register_add_image_if_needed();
		if (rw_store_should_log_boot_banner(false, false, g_store_verbose)) {
			rw_format_boot_hooks(hooks_buf, sizeof(hooks_buf));
			rw_log("redwood_store[cdpd]: loaded (cdpd_guard=1 kc=1 icloud_align=1 hooks=%s)\n", hooks_buf);
		}
		return;
	}
	if (g_is_icloud_kc_only) {
		g_needs_kc_compat = true;
		install_akd_kc_hooks();
		if (g_is_cloudd) {
			install_cloudd_compat_hooks();
			rw_cloudd_register_add_image_if_needed();
		}
		bool icloud_align = rw_proc_wants_icloud_identity_align(g_proc) && !g_is_cloudd;
		if (icloud_align) {
			install_anisette_hooks();
			rw_icloud_align_register_add_image_if_needed();
		}
		if (rw_store_should_log_boot_banner(false, false, g_store_verbose)) {
			rw_format_boot_hooks(hooks_buf, sizeof(hooks_buf));
			rw_log("redwood_store[%s]: loaded (icloud_kc_only=1 kc=1 cloudd_compat=%d icloud_align=%d hooks=%s)\n",
			    g_proc, g_is_cloudd ? 1 : 0, icloud_align ? 1 : 0, hooks_buf);
		}
		return;
	}
	if (g_is_apsd) {
		g_needs_kc_compat = true;
		install_akd_kc_hooks();
		install_apsd_hooks();
		if (rw_store_should_log_boot_banner(false, false, g_store_verbose)) {
			rw_format_boot_hooks(hooks_buf, sizeof(hooks_buf));
			rw_log("redwood_store[apsd]: loaded (apsd_standalone=1 kc=1 hooks=%s)\n", hooks_buf);
		}
		return;
	}
	if (g_is_identityservicesd) {
		g_needs_kc_compat = true;
		install_akd_kc_hooks();
		install_ids_seckey_hooks();
		install_ids_hooks();
		rw_ids_register_add_image_if_needed();
		rw_format_boot_hooks(hooks_buf, sizeof(hooks_buf));
		rw_ids_diag_line("loaded kc=1 hooks=%s", hooks_buf);
		if (rw_store_should_log_boot_banner(false, false, g_store_verbose)) {
			rw_log("redwood_store[identityservicesd]: loaded (ids_imessage=1 kc=1 hooks=%s)\n", hooks_buf);
		}
		return;
	}
	if (g_is_passd) {
		rw_install_all_objc_hooks();
		install_fp_ipc_hooks();
		if (rw_store_should_log_boot_banner(false, false, g_store_verbose)) {
			rw_format_boot_hooks(hooks_buf, sizeof(hooks_buf));
			rw_log("redwood_store[passd]: loaded (passd_finance_cloud_guard=1 hooks=%s)\n", hooks_buf);
		}
		if (!rw_store_hooks_complete_for_proc()) {
			install_bundle_rehook();
			rw_register_add_image_cb();
		}
		return;
	}
	if (g_is_fp_guard_only) {
		rw_install_all_objc_hooks();
		install_fp_ipc_hooks();
		if (rw_store_should_log_boot_banner(false, false, g_store_verbose)) {
			rw_format_boot_hooks(hooks_buf, sizeof(hooks_buf));
			rw_log("redwood_store[%s]: loaded (fp_guard_only=1 hooks=%s)\n", g_proc, hooks_buf);
		}
		if (!rw_store_hooks_complete_for_proc()) {
			install_bundle_rehook();
			rw_register_add_image_cb();
		}
		return;
	}
	if (g_is_preferences) {
		rw_install_all_objc_hooks();
		if (rw_store_should_log_boot_banner(false, false, g_store_verbose)) {
			rw_format_boot_hooks(hooks_buf, sizeof(hooks_buf));
			rw_log("redwood_store[Preferences]: loaded (aa_anisette_only=1 hooks=%s)\n", hooks_buf);
		}
		if (!rw_store_hooks_complete_for_proc()) {
			install_bundle_rehook();
			rw_register_add_image_cb();
		}
		return;
	}
	g_is_store_proc = g_is_appstore || g_is_accountsd ||
	    strcmp(g_proc, "appstored") == 0 ||
	    strcmp(g_proc, "amsaccountsd") == 0 ||
	    strcmp(g_proc, "amsengagementd") == 0 ||
	    strcmp(g_proc, "storekitd") == 0 ||
	    strcmp(g_proc, "StoreKitUIService") == 0 ||
	    strcmp(g_proc, "jetpackassetd") == 0 ||
	    strcmp(g_proc, "itunesstored") == 0;
	if (rw_store_proc_needs_storefront(g_is_store_proc)) {
		rw_load_storefront();
	}
	g_needs_kc_compat = g_is_akd || g_is_accountsd || g_is_appleaccountd ||
	    g_is_appstore ||
	    strcmp(g_proc, "itunesstored") == 0 ||
	    strcmp(g_proc, "appstored") == 0 ||
	    strcmp(g_proc, "amsaccountsd") == 0 ||
	    strcmp(g_proc, "amsengagementd") == 0 ||
	    strcmp(g_proc, "StoreKitUIService") == 0 ||
	    strcmp(g_proc, "storekitd") == 0;

	rw_install_all_objc_hooks();
	if (g_wants_vfx) {
		try_hook_metal_vfx();
	}
	install_akd_kc_hooks();
	install_fp_ipc_hooks();
	install_store_compat_mg_hooks();
	if (rw_store_should_log_boot_banner(g_is_appstored, g_is_appstore, g_store_verbose)) {
		rw_format_boot_hooks(hooks_buf, sizeof(hooks_buf));
		rw_log("redwood_store[%s]: loaded (store=%d appstore=%d akd=%d kc=%d sf=%s hooks=%s)\n",
		    g_proc, g_is_store_proc ? 1 : 0, g_is_appstore ? 1 : 0, g_is_akd ? 1 : 0,
		    g_needs_kc_compat ? 1 : 0, g_storefront != nil ? g_storefront.UTF8String : DEFAULT_STOREFRONT,
		    hooks_buf);
	}
	if (!rw_store_hooks_complete_for_proc() || g_wants_vfx) {
		install_bundle_rehook();
		rw_register_add_image_cb();
	}
}
