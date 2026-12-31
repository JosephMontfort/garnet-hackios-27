#define _POSIX_C_SOURCE 200809L
/*
 * Host unit test for accountsd Store /auth/v1/native SAP-signature stripping,
 * bounded multi-stage HTTP 400/403/429/503 fallback ladder, anti-storm guard,
 * and akd Anisette sync / GsService2 loop breakers and token sanitization.
 */

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>

#include "../components/apple-id/zero-mac/redwood_anisette_util.h"
#define RW_FP26_HOST_TEST 1
#include "../components/apple-id/zero-mac/inject_fp27.c"

static int g_pass = 0;

#define CHECK(cond) do { \
	if (!(cond)) { \
		fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
		return 1; \
	} \
	g_pass++; \
} while (0)

static int
test_strip_sap_sig(void)
{
	CHECK(rw_auth_native_should_strip_sap_sig(RW_AUTH_NATIVE_FAST) == true);
	CHECK(rw_auth_native_should_strip_sap_sig(RW_AUTH_NATIVE_MAC_FAST) == true);
	CHECK(rw_auth_native_should_strip_sap_sig(RW_AUTH_NATIVE_ITUNES_UA) == false);
	CHECK(rw_auth_native_should_strip_sap_sig(RW_AUTH_NATIVE_OFF) == false);
	return 0;
}

static int
test_should_fallback_on_status(void)
{
	CHECK(rw_auth_native_should_fallback_on_status(RW_AUTH_NATIVE_FAST, 400L, false, 0L) == true);
	CHECK(rw_auth_native_should_fallback_on_status(RW_AUTH_NATIVE_FAST, 429L, false, 0L) == true);
	CHECK(rw_auth_native_should_fallback_on_status(RW_AUTH_NATIVE_FAST, 503L, false, 0L) == true);
	CHECK(rw_auth_native_should_fallback_on_status(RW_AUTH_NATIVE_FAST, 200L, false, 0L) == false);
	CHECK(rw_auth_native_should_fallback_on_status(RW_AUTH_NATIVE_FAST, 400L, true, 0L) == false);
	CHECK(rw_auth_native_should_fallback_on_status(RW_AUTH_NATIVE_FAST, 400L, false, 30L) == false);
	CHECK(rw_auth_native_should_fallback_on_status(RW_AUTH_NATIVE_MAC_FAST, 400L, false, 0L) == true);
	CHECK(rw_auth_native_should_fallback_on_status(RW_AUTH_NATIVE_OFF, 400L, false, 0L) == false);
	return 0;
}

static int
test_fallback_ladder_with_sap_sig(void)
{
	/* Primary HTTP 400 with orig_had_sig=true -> ITUNES_SAP first (ios-redfin recipe) */
	rw_auth_native_fallback_stage_t s1 = rw_auth_native_next_fallback_stage_ex(
	    RW_AUTH_NATIVE_FAST, RW_AUTH_FB_NONE, 400L, 0UL, 0L, true);
	CHECK(s1 == RW_AUTH_FB_NATIVE_ITUNES_SAP);

	/* ITUNES_SAP HTTP 200 with 0-byte body (l7services empty-200) -> MAC_FAST_NOSIG */
	rw_auth_native_fallback_stage_t s2 = rw_auth_native_next_fallback_stage_ex(
	    RW_AUTH_NATIVE_FAST, s1, 200L, 0UL, 0L, true);
	CHECK(s2 == RW_AUTH_FB_MAC_FAST_NOSIG);

	/* ITUNES_SAP HTTP 401 also advances to MAC_FAST_NOSIG */
	CHECK(rw_auth_native_next_fallback_stage_ex(
	    RW_AUTH_NATIVE_FAST, s1, 401L, 0UL, 0L, true) == RW_AUTH_FB_MAC_FAST_NOSIG);

	/* ITUNES_SAP HTTP 200 with non-empty body halts immediately (success) */
	CHECK(rw_auth_native_next_fallback_stage_ex(
	    RW_AUTH_NATIVE_FAST, s1, 200L, 512UL, 0L, true) == RW_AUTH_FB_NONE);

	/* MAC_FAST_NOSIG HTTP 400 (or 200 body=0) -> NATIVE_NOSIG */
	rw_auth_native_fallback_stage_t s3 = rw_auth_native_next_fallback_stage_ex(
	    RW_AUTH_NATIVE_FAST, s2, 400L, 0UL, 0L, true);
	CHECK(s3 == RW_AUTH_FB_NATIVE_NOSIG);
	CHECK(rw_auth_native_next_fallback_stage_ex(
	    RW_AUTH_NATIVE_FAST, s2, 200L, 0UL, 0L, true) == RW_AUTH_FB_NATIVE_NOSIG);

	/* NATIVE_NOSIG terminates unconditionally when orig_had_sig=true (strictly acyclic) */
	rw_auth_native_fallback_stage_t s4 = rw_auth_native_next_fallback_stage_ex(
	    RW_AUTH_NATIVE_FAST, s3, 200L, 0UL, 0L, true);
	CHECK(s4 == RW_AUTH_FB_NONE);

	/* MAC_FAST mode with orig_had_sig=true: NONE -> ITUNES_SAP -> NATIVE_NOSIG -> NONE */
	CHECK(rw_auth_native_next_fallback_stage_ex(
	    RW_AUTH_NATIVE_MAC_FAST, RW_AUTH_FB_NONE, 400L, 0UL, 0L, true) == RW_AUTH_FB_NATIVE_ITUNES_SAP);
	CHECK(rw_auth_native_next_fallback_stage_ex(
	    RW_AUTH_NATIVE_MAC_FAST, RW_AUTH_FB_NATIVE_ITUNES_SAP, 400L, 0UL, 0L, true) == RW_AUTH_FB_NATIVE_NOSIG);
	CHECK(rw_auth_native_next_fallback_stage_ex(
	    RW_AUTH_NATIVE_MAC_FAST, RW_AUTH_FB_NATIVE_NOSIG, 200L, 0UL, 0L, true) == RW_AUTH_FB_NONE);

	return 0;
}

static int
test_fallback_ladder_without_sap_sig_and_guards(void)
{
	/* When orig_had_sig=false, FAST: NONE -> NATIVE_NOSIG -> MAC_FAST_NOSIG -> NONE */
	rw_auth_native_fallback_stage_t s1 = rw_auth_native_next_fallback_stage_ex(
	    RW_AUTH_NATIVE_FAST, RW_AUTH_FB_NONE, 400L, 0UL, 0L, false);
	CHECK(s1 == RW_AUTH_FB_NATIVE_NOSIG);

	/* NATIVE_NOSIG empty-200 advances to MAC_FAST_NOSIG when orig_had_sig=false */
	rw_auth_native_fallback_stage_t s2 = rw_auth_native_next_fallback_stage_ex(
	    RW_AUTH_NATIVE_FAST, s1, 200L, 0UL, 0L, false);
	CHECK(s2 == RW_AUTH_FB_MAC_FAST_NOSIG);

	/* MAC_FAST_NOSIG terminates when orig_had_sig=false (strictly acyclic) */
	CHECK(rw_auth_native_next_fallback_stage_ex(
	    RW_AUTH_NATIVE_FAST, s2, 400L, 0UL, 0L, false) == RW_AUTH_FB_NONE);

	/* In MAC_FAST mode with orig_had_sig=false, NATIVE_NOSIG terminates rather than retrying mac-fast */
	CHECK(rw_auth_native_next_fallback_stage_ex(
	    RW_AUTH_NATIVE_MAC_FAST, RW_AUTH_FB_NATIVE_NOSIG, 200L, 0UL, 0L, false) == RW_AUTH_FB_NONE);

	/* Retry-After > 0 ALWAYS halts fallback immediately (even on 200 body=0) */
	CHECK(rw_auth_native_next_fallback_stage_ex(
	    RW_AUTH_NATIVE_FAST, RW_AUTH_FB_NONE, 429L, 0UL, 60L, true) == RW_AUTH_FB_NONE);
	CHECK(rw_auth_native_next_fallback_stage_ex(
	    RW_AUTH_NATIVE_FAST, RW_AUTH_FB_NATIVE_NOSIG, 200L, 0UL, 15L, false) == RW_AUTH_FB_NONE);

	/* HTTP 200 with non-empty body or network error (0) halts fallback */
	CHECK(rw_auth_native_next_fallback_stage_ex(
	    RW_AUTH_NATIVE_FAST, RW_AUTH_FB_NONE, 200L, 256UL, 0L, true) == RW_AUTH_FB_NONE);
	CHECK(rw_auth_native_next_fallback_stage(
	    RW_AUTH_NATIVE_FAST, RW_AUTH_FB_NONE, 200L, 0L, true) == RW_AUTH_FB_NONE);
	CHECK(rw_auth_native_next_fallback_stage_ex(
	    RW_AUTH_NATIVE_FAST, RW_AUTH_FB_NONE, 0L, 0UL, 0L, true) == RW_AUTH_FB_NONE);

	/* Non-fast modes never trigger fallback */
	CHECK(rw_auth_native_next_fallback_stage_ex(
	    RW_AUTH_NATIVE_OFF, RW_AUTH_FB_NONE, 400L, 0UL, 0L, true) == RW_AUTH_FB_NONE);
	CHECK(rw_auth_native_next_fallback_stage_ex(
	    RW_AUTH_NATIVE_ITUNES_UA, RW_AUTH_FB_NONE, 400L, 0UL, 0L, true) == RW_AUTH_FB_NONE);

	/* Verify Redfin UA string is defined and non-empty */
	CHECK(strstr(RW_AUTH_NATIVE_REDFIN_UA_STR, "iTunes/12.6.5") != NULL);
	CHECK(strstr(RW_AUTH_NATIVE_CONFIGURATOR_UA_STR, "Configurator/2.21") != NULL);
	return 0;
}

static int
test_configurator_policy_and_front_door(void)
{
	/* Mode parsing and ENOENT default -> RW_AUTH_NATIVE_CONFIGURATOR */
	CHECK(rw_auth_native_parse_mode("configurator\n", 13) == RW_AUTH_NATIVE_CONFIGURATOR);
	CHECK(rw_auth_native_parse_mode("native", 6) == RW_AUTH_NATIVE_CONFIGURATOR);
	CHECK(rw_auth_native_parse_mode("macappstore", 11) == RW_AUTH_NATIVE_MAC_FAST);
	CHECK(rw_auth_native_read_mode_uid("/nonexistent/hakios_auth_mode_xyz.txt", 0) == RW_AUTH_NATIVE_CONFIGURATOR);

	/* Configurator keeps SAP sig and strips X-Apple-I-MD-LU */
	CHECK(rw_auth_native_should_strip_sap_sig(RW_AUTH_NATIVE_CONFIGURATOR) == false);
	CHECK(rw_auth_native_should_strip_lu(RW_AUTH_NATIVE_CONFIGURATOR) == true);
	CHECK(rw_auth_native_should_strip_lu(RW_AUTH_NATIVE_MAC_FAST) == false);
	CHECK(rw_auth_native_should_strip_lu(RW_AUTH_NATIVE_FAST) == false);

	/* Per-program client selection (OneiOS PR #702) */
	CHECK(rw_store_client_is_macappstore("AppStore", "/auth/v1/native", "AppStore/3.0 iOS/27.3.1", RW_AUTH_NATIVE_CONFIGURATOR) == false);
	CHECK(rw_store_client_is_macappstore("appstored", "/WebObjects/MZBuy.woa/wa/buyProduct", NULL, RW_AUTH_NATIVE_CONFIGURATOR) == false);
	CHECK(rw_store_client_is_macappstore("itunesstored", "/x", NULL, RW_AUTH_NATIVE_CONFIGURATOR) == false);
	CHECK(rw_store_client_is_macappstore("amsaccountsd", "/x", NULL, RW_AUTH_NATIVE_CONFIGURATOR) == false);
	CHECK(rw_store_client_is_macappstore("StoreKitUIService", "/x", NULL, RW_AUTH_NATIVE_CONFIGURATOR) == false);
	CHECK(rw_store_client_is_macappstore("accountsd", "/auth/v1/native", "AppStore/3.0 iOS/27.3.1", RW_AUTH_NATIVE_CONFIGURATOR) == false);
	CHECK(rw_store_client_is_macappstore("accountsd", "/auth/v1/native", "MusicRecognition/1.0 iOS/27.3.1", RW_AUTH_NATIVE_CONFIGURATOR) == false);
	CHECK(rw_store_client_is_macappstore("accountsd", "/auth/v1/native", "Music/1.0 iOS/27.3.1", RW_AUTH_NATIVE_CONFIGURATOR) == true);
	CHECK(rw_store_client_is_macappstore("accountsd", "/auth/v1/native", "itunescloudd/1.0", RW_AUTH_NATIVE_CONFIGURATOR) == true);
	CHECK(rw_store_client_is_macappstore("accountsd", "/auth/v1/native/fast", "custom", RW_AUTH_NATIVE_CONFIGURATOR) == true);
	CHECK(rw_store_client_is_macappstore("AppStore", "/x", "AppStore/3.0", RW_AUTH_NATIVE_MAC_FAST) == true);

	/* UA alignment exclusions */
	CHECK(rw_store_should_align_ua("auth.itunes.apple.com", "/auth/v1/native") == true);
	CHECK(rw_store_should_align_ua("buy.itunes.apple.com", "/WebObjects/MZBuy.woa/wa/buyProduct") == true);
	CHECK(rw_store_should_align_ua("p25-buy.itunes.apple.com", "/WebObjects/MZFinance.woa/wa/volumeStoreDownloadProduct") == true);
	CHECK(rw_store_should_align_ua("p25-buy.itunes.apple.com", "/WebObjects/MZFinance.woa/wa/convertWizard") == true);
	CHECK(rw_store_should_align_ua("p25-buy.itunes.apple.com", "/WebObjects/MZFinance.woa/wa/signupWizard") == false);
	CHECK(rw_store_should_align_ua("p25-buy.itunes.apple.com", "/WebObjects/MZFinance.woa/wa/convertAccountFieldsSrv") == false);
	CHECK(rw_store_should_align_ua("bag.itunes.apple.com", "/bag.xml") == false);
	/* OneiOS PR #697: non-STDRDL confirmBuy keeps native iOS UA (STDRDL rewritten beforehand) */
	CHECK(rw_store_should_align_ua("buylite.itunes.apple.com", "/buy/v1/confirmBuy") == false);
	CHECK(rw_store_should_align_ua("p27-buylite.itunes.apple.com", "/buy/v1/confirmBuy") == false);
	CHECK(rw_store_should_align_ua("buylite.itunes.apple.com", "/other/path") == false);
	CHECK(rw_store_should_align_ua("example.com", "/buyProduct") == false);

	/* Zero-PII diagnostic sanitizer */
	{
		char out[64];
		rw_auth_sanitize_diag_str(NULL, out, sizeof(out), true);
		CHECK(strcmp(out, "none") == 0);
		rw_auth_sanitize_diag_str("user@example.com", out, sizeof(out), true);
		CHECK(strcmp(out, "<redacted>") == 0);
		rw_auth_sanitize_diag_str("AMS error:\n 401\tbad!", out, sizeof(out), true);
		CHECK(strcmp(out, "AMS error: 401 bad") == 0);
		rw_auth_sanitize_diag_str("p27-buy.itunes.apple.com/wa", out, sizeof(out), false);
		CHECK(strcmp(out, "p27-buy.itunes.apple.com/wa") == 0);
	}

	/* buylite / confirmBuy / STDRDL / STDQ / volDL classification */
	CHECK(rw_store_host_is_itunes_buylite("buylite.itunes.apple.com") == true);
	CHECK(rw_store_host_is_itunes_buylite("p27-buylite.itunes.apple.com") == true);
	CHECK(rw_store_host_is_itunes_buylite("p27-buy.itunes.apple.com") == false);
	CHECK(rw_store_host_is_itunes_buylite("evil-buylite.itunes.apple.com") == true);
	CHECK(rw_store_host_is_itunes_buylite("a.b-buylite.itunes.apple.com") == false);
	CHECK(rw_store_is_confirm_buy_path("/buy/v1/confirmBuy") == true);
	CHECK(rw_store_is_confirm_buy_path("/WebObjects/MZBuy.woa/wa/buyProduct") == false);

	CHECK(rw_store_should_rewrite_stdrdl_to_vol(
	    "p27-buy.itunes.apple.com", "/WebObjects/MZBuy.woa/wa/buyProduct", "STDRDL", "686449807", "AABBCCDDEEFF") == true);
	CHECK(rw_store_should_rewrite_stdrdl_to_vol(
	    "buylite.itunes.apple.com", "/buy/v1/confirmBuy", "STDRDL", "686449807", "AABBCCDDEEFF") == true);
	CHECK(rw_store_should_rewrite_stdrdl_to_vol(
	    "p17-buylite.itunes.apple.com", "/buy/v1/confirmBuy", "STDRDL", "544007664", "AABBCCDDEEFF") == true);
	CHECK(rw_store_should_rewrite_stdrdl_to_vol(
	    "buylite.itunes.apple.com", "/buy/v1/confirmBuy", "STDQ", "686449807", "AABBCCDDEEFF") == false);
	CHECK(rw_store_should_rewrite_stdrdl_to_vol(
	    "buylite.itunes.apple.com", "/other/path", "STDRDL", "686449807", "AABBCCDDEEFF") == false);
	CHECK(rw_store_should_rewrite_stdrdl_to_vol(
	    "p27-buy.itunes.apple.com", "/WebObjects/MZBuy.woa/wa/buyProduct", "STDQ", "686449807", "AABBCCDDEEFF") == false);
	CHECK(rw_store_should_rewrite_stdrdl_to_vol(
	    "p27-buy.itunes.apple.com", "/WebObjects/MZBuy.woa/wa/buyProduct", "STDRDL", "", "AABBCCDDEEFF") == false);

	CHECK(rw_store_should_auto_download_stdq(false, true, false, false, false, "STDQ") == true);
	CHECK(rw_store_should_auto_download_stdq(false, true, false, false, false, "") == true);
	CHECK(rw_store_should_auto_download_stdq(true, true, false, false, false, "STDQ") == false);
	CHECK(rw_store_should_auto_download_stdq(false, true, true, false, false, "STDQ") == false);
	CHECK(rw_store_should_auto_download_stdq(false, true, false, false, true, "STDQ") == false);

	CHECK(rw_store_failure_is_transient_buy("5002") == true);
	CHECK(rw_store_failure_is_transient_buy("5001") == false);
	CHECK(rw_store_failure_is_signin_req("2071") == true);
	CHECK(rw_store_failure_is_signin_req("2072") == true);
	CHECK(rw_store_failure_is_signin_req("2042") == true);
	CHECK(rw_store_failure_is_signin_req("5002") == false);
	CHECK(rw_store_failure_is_incompatible_buy("5001", "") == true);
	CHECK(rw_store_failure_is_incompatible_buy("", "This app is not compatible with this device.") == true);
	CHECK(rw_store_failure_is_incompatible_buy("", "\xe4\xba\x92\xe6\x8f\x9b\xe6\x80\xa7\xe3\x81\x8c\xe3\x81\x82\xe3\x82\x8a\xe3\x81\xbe\xe3\x81\x9b\xe3\x82\x93") == true);
	CHECK(rw_store_failure_is_incompatible_buy("", "Unable to process your request.") == false);
	CHECK(rw_store_url_is_osxapps("https://osxapps.itunes.apple.com/foo.pkg") == true);
	CHECK(rw_store_url_is_osxapps("https://iosapps.itunes.apple.com/foo.ipa") == false);

	CHECK(rw_store_classify_buy_resp(true, false, false, true, false, false, "STDQ", "", "", NULL) == RW_VOL_DL_STDQ_AUTO);
	CHECK(rw_store_classify_buy_resp(true, false, false, false, false, false, "STDQ", "5002", "", NULL) == RW_VOL_DL_TRANSIENT_RETRY);
	CHECK(rw_store_classify_buy_resp(false, true, false, false, false, false, "", "5002", "", NULL) == RW_VOL_DL_TRANSIENT_RETRY);
	CHECK(rw_store_classify_buy_resp(true, false, false, false, true, false, "STDQ", "", "Requires macOS 15", NULL) == RW_VOL_DL_INCOMPAT_FALLBACK);
	CHECK(rw_store_classify_buy_resp(true, false, false, true, false, true, "STDQ", "", "", "https://osxapps.itunes.apple.com/a.pkg") == RW_VOL_DL_OSXAPPS_FALLBACK);
	CHECK(rw_store_classify_buy_resp(true, false, false, true, false, true, "STDQ", "", "", "https://iosapps.itunes.apple.com/a.ipa") == RW_VOL_DL_NONE);

	/* 204 and empty 200 are fallback-eligible and trigger 30s/50s Configurator repeats */
	CHECK(rw_auth_native_resp_is_fallback_eligible(204L, 0UL, false) == true);
	CHECK(rw_auth_native_resp_is_fallback_eligible(200L, 0UL, false) == true);
	CHECK(rw_auth_native_front_door_repeat_delay_sec(204L, 0UL, 0) == 30);
	CHECK(rw_auth_native_front_door_repeat_delay_sec(200L, 0UL, 1) == 30);
	CHECK(rw_auth_native_front_door_repeat_delay_sec(200L, 0UL, 2) == -1);
	CHECK(rw_auth_native_front_door_repeat_delay_sec(429L, 0UL, 0) == 50);
	CHECK(rw_auth_native_front_door_repeat_delay_sec(503L, 0UL, 0) == 30);
	CHECK(rw_auth_native_front_door_repeat_delay_sec(301L, 0UL, 0) == 30);
	CHECK(rw_auth_native_front_door_repeat_delay_sec(400L, 0UL, 0) == -1);
	CHECK(rw_auth_native_front_door_repeat_delay_sec(200L, 256UL, 0) == -1);

	/* CONFIGURATOR halts fallback on 204/empty-200/429 (uses delayed repeat), falls back on 400 */
	CHECK(rw_auth_native_next_fallback_stage_ex(
	    RW_AUTH_NATIVE_CONFIGURATOR, RW_AUTH_FB_NONE, 204L, 0UL, 0L, true) == RW_AUTH_FB_NONE);
	CHECK(rw_auth_native_next_fallback_stage_ex(
	    RW_AUTH_NATIVE_CONFIGURATOR, RW_AUTH_FB_NONE, 200L, 0UL, 0L, true) == RW_AUTH_FB_NONE);
	CHECK(rw_auth_native_next_fallback_stage_ex(
	    RW_AUTH_NATIVE_CONFIGURATOR, RW_AUTH_FB_NONE, 429L, 0UL, 0L, true) == RW_AUTH_FB_NONE);
	CHECK(rw_auth_native_next_fallback_stage_ex(
	    RW_AUTH_NATIVE_CONFIGURATOR, RW_AUTH_FB_NONE, 400L, 0UL, 0L, true) == RW_AUTH_FB_NATIVE_ITUNES_SAP);
	CHECK(rw_auth_native_next_fallback_stage_ex(
	    RW_AUTH_NATIVE_CONFIGURATOR, RW_AUTH_FB_NONE, 400L, 0UL, 0L, false) == RW_AUTH_FB_MAC_FAST_NOSIG);
	CHECK(rw_auth_native_next_fallback_stage_ex(
	    RW_AUTH_NATIVE_CONFIGURATOR, RW_AUTH_FB_MAC_FAST_NOSIG, 400L, 0UL, 0L, false) == RW_AUTH_FB_NATIVE_NOSIG);
	CHECK(rw_auth_native_next_fallback_stage_ex(
	    RW_AUTH_NATIVE_CONFIGURATOR, RW_AUTH_FB_NATIVE_NOSIG, 400L, 0UL, 0L, false) == RW_AUTH_FB_NONE);
	/* FAST/MAC_FAST advance cleanly on 204 too */
	CHECK(rw_auth_native_next_fallback_stage_ex(
	    RW_AUTH_NATIVE_FAST, RW_AUTH_FB_NATIVE_ITUNES_SAP, 204L, 0UL, 0L, true) == RW_AUTH_FB_MAC_FAST_NOSIG);
	return 0;
}

static int
test_guard_invariants(void)
{
	rw_auth_native_guard_t g;
	memset(&g, 0, sizeof(g));
	int64_t t = 100000LL;

	/* 3 silent requests allowed in 30s, 4th blocked */
	CHECK(rw_auth_native_guard_allow_ex(&g, t, false) == true);
	CHECK(rw_auth_native_guard_allow_ex(&g, t + 1000LL, false) == true);
	CHECK(rw_auth_native_guard_allow_ex(&g, t + 2000LL, false) == true);
	CHECK(rw_auth_native_guard_allow_ex(&g, t + 3000LL, false) == false);

	/* Interactive request still allowed during local silent cooldown */
	CHECK(rw_auth_native_guard_allow_ex(&g, t + 3500LL, true) == true);

	/* Server 429 blocks both silent and interactive */
	rw_auth_native_guard_record(&g, t + 4000LL, 429L, 0UL, 45L, false);
	CHECK(rw_auth_native_guard_allow_ex(&g, t + 5000LL, true) == false);
	CHECK(rw_auth_native_guard_allow_ex(&g, t + 5000LL, false) == false);
	return 0;
}

static int
test_anisette_sync_loop_breaker(void)
{
	rw_anisette_sync_tracker_t tr;
	memset(&tr, 0, sizeof(tr));

	CHECK(rw_anisette_sync_decide(NULL, 1000LL, 30000LL) == RW_SYNC_ACTION_NOOP_OK);

	/* 1st -> noop_ok, 2nd -> reprov_ok, 3rd/4th -> fail_break */
	CHECK(rw_anisette_sync_decide(&tr, 10000LL, 30000LL) == RW_SYNC_ACTION_NOOP_OK);
	CHECK(tr.count == 1u);
	CHECK(rw_anisette_sync_decide(&tr, 12000LL, 30000LL) == RW_SYNC_ACTION_REPROVISION_OK);
	CHECK(tr.count == 2u);
	CHECK(rw_anisette_sync_decide(&tr, 14000LL, 30000LL) == RW_SYNC_ACTION_FAIL_BREAK);
	CHECK(rw_anisette_sync_decide(&tr, 20000LL, 30000LL) == RW_SYNC_ACTION_FAIL_BREAK);

	/* Window expiry (>30s) resets cleanly */
	CHECK(rw_anisette_sync_decide(&tr, 45000LL, 30000LL) == RW_SYNC_ACTION_NOOP_OK);
	CHECK(tr.count == 1u);
	CHECK(rw_anisette_sync_decide(&tr, 46000LL, 30000LL) == RW_SYNC_ACTION_REPROVISION_OK);

	/* Clock rollback resets safely */
	CHECK(rw_anisette_sync_decide(&tr, 1000LL, 30000LL) == RW_SYNC_ACTION_NOOP_OK);
	CHECK(tr.count == 1u);

	/* Concurrent-434 in-place /sync coalescing (prevents MID rotation & spurious 2FA) */
	memset(&tr, 0, sizeof(tr));
	bool coal = false;
	CHECK(rw_anisette_sync_decide_coalesced(&tr, 20000LL, 30000LL, 5000LL, &coal) == RW_SYNC_ACTION_NOOP_OK);
	CHECK(coal == false && tr.count == 1u);
	rw_anisette_sync_record_inplace_ok(&tr, 20150LL);
	/* Second concurrent 434 within 5000ms coalesces without bumping count or reprovisioning */
	CHECK(rw_anisette_sync_decide_coalesced(&tr, 20400LL, 30000LL, 5000LL, &coal) == RW_SYNC_ACTION_NOOP_OK);
	CHECK(coal == true && tr.count == 1u);
	CHECK(rw_anisette_sync_decide_coalesced(&tr, 25150LL, 30000LL, 5000LL, &coal) == RW_SYNC_ACTION_NOOP_OK);
	CHECK(coal == true && tr.count == 1u);
	/* Genuine repeat 434 after 5000ms coalesce window still escalates to 1-shot reprovision */
	CHECK(rw_anisette_sync_decide_coalesced(&tr, 25200LL, 30000LL, 5000LL, &coal) == RW_SYNC_ACTION_REPROVISION_OK);
	CHECK(coal == false && tr.count == 2u);
	/* 3rd repeat within 30s window breaks loop */
	CHECK(rw_anisette_sync_decide_coalesced(&tr, 26000LL, 30000LL, 5000LL, &coal) == RW_SYNC_ACTION_FAIL_BREAK);
	CHECK(coal == false && tr.count == 3u);
	return 0;
}

static int
test_anisette_repeat_breaker(void)
{
	rw_anisette_sync_tracker_t tr;
	memset(&tr, 0, sizeof(tr));

	CHECK(rw_anisette_repeat_should_break(NULL, 1000LL, 30000LL, 2u) == false);

	/* max_ok=2: calls 1 & 2 pass, call 3 breaks */
	CHECK(rw_anisette_repeat_should_break(&tr, 10000LL, 30000LL, 2u) == false);
	CHECK(rw_anisette_repeat_should_break(&tr, 11000LL, 30000LL, 2u) == false);
	CHECK(rw_anisette_repeat_should_break(&tr, 12000LL, 30000LL, 2u) == true);
	CHECK(rw_anisette_repeat_should_break(&tr, 13000LL, 30000LL, 2u) == true);

	/* Window expiry resets */
	CHECK(rw_anisette_repeat_should_break(&tr, 45000LL, 30000LL, 2u) == false);
	CHECK(tr.count == 1u);
	return 0;
}

static int
test_gsa_aias_loop_detector(void)
{
	rw_gsa_aias_loop_tracker_t tr;
	memset(&tr, 0, sizeof(tr));
	int64_t t = 50000LL;

	CHECK(rw_gsa_aias_loop_decide(NULL, "init", t, 20000LL) == RW_AIAS_LOOP_ALLOW);

	/* Calls 1..5 allow, 6 triggers 1-shot reprov, 7..9 allow, 10+ stuck */
	for (int i = 1; i <= 5; i++) {
		CHECK(rw_gsa_aias_loop_decide(&tr, "init", t + i * 1000LL, 20000LL) == RW_AIAS_LOOP_ALLOW);
	}
	CHECK(rw_gsa_aias_loop_decide(&tr, "init", t + 6000LL, 20000LL) == RW_AIAS_LOOP_REPROVISION);
	for (int i = 7; i <= 9; i++) {
		CHECK(rw_gsa_aias_loop_decide(&tr, "init", t + i * 1000LL, 20000LL) == RW_AIAS_LOOP_ALLOW);
	}
	CHECK(rw_gsa_aias_loop_decide(&tr, "init", t + 10000LL, 20000LL) == RW_AIAS_LOOP_STUCK);
	CHECK(rw_gsa_aias_loop_decide(&tr, "init", t + 11000LL, 20000LL) == RW_AIAS_LOOP_STUCK);

	/* Different op resets immediately */
	CHECK(rw_gsa_aias_loop_decide(&tr, "complete", t + 12000LL, 20000LL) == RW_AIAS_LOOP_ALLOW);
	CHECK(tr.count == 1u);
	CHECK(strcmp(tr.last_op, "complete") == 0);

	/* NULL op normalizes to "none" and resets */
	CHECK(rw_gsa_aias_loop_decide(&tr, NULL, t + 13000LL, 20000LL) == RW_AIAS_LOOP_ALLOW);
	CHECK(strcmp(tr.last_op, "none") == 0);
	return 0;
}

static int
test_gsa_sanitize_token(void)
{
	char buf[16];

	rw_gsa_sanitize_token(NULL, buf, sizeof(buf), false);
	CHECK(strcmp(buf, "none") == 0);

	rw_gsa_sanitize_token("", buf, sizeof(buf), true);
	CHECK(strcmp(buf, "none") == 0);

	rw_gsa_sanitize_token("resync\r\nnow", buf, sizeof(buf), false);
	CHECK(strcmp(buf, "resync__now") == 0);

	rw_gsa_sanitize_token("Bad\tmsg\nhere  ", buf, sizeof(buf), true);
	CHECK(strcmp(buf, "Bad msg here") == 0);

	/* Truncation respects cap and NUL-terminates */
	rw_gsa_sanitize_token("0123456789abcdefXYZ", buf, sizeof(buf), false);
	CHECK(strlen(buf) == 15u);
	CHECK(strcmp(buf, "0123456789abcde") == 0);

	/* Control-only input falls back to "none" */
	rw_gsa_sanitize_token("\x01\x02\x7f", buf, sizeof(buf), false);
	CHECK(strcmp(buf, "none") == 0);
	return 0;
}

static int
test_configurator_acquire_helpers(void)
{
	CHECK(strcmp(rw_store_country_code_for_storefront("143467-2,29"), "in") == 0);
	CHECK(strcmp(rw_store_country_code_for_storefront("143465-19,29"), "cn") == 0);
	CHECK(strcmp(rw_store_country_code_for_storefront("143441-1,29"), "us") == 0);
	CHECK(strcmp(rw_store_country_code_for_storefront("143462-9,29"), "jp") == 0);
	CHECK(strcmp(rw_store_country_code_for_storefront(""), "us") == 0);
	CHECK(strcmp(rw_store_country_code_for_storefront(NULL), "us") == 0);
	CHECK(strcmp(rw_store_country_code_for_storefront("999999-1,29"), "us") == 0);

	CHECK(rw_store_is_apple_download_host("iosapps.itunes.apple.com"));
	CHECK(rw_store_is_apple_download_host("a123.phobos.apple.com"));
	CHECK(rw_store_is_apple_download_host("is1-ssl.mzstatic.com"));
	CHECK(!rw_store_is_apple_download_host("osxapps.itunes.apple.com"));
	CHECK(!rw_store_is_apple_download_host("evil.example.com"));
	CHECK(!rw_store_is_apple_download_host("apple.com"));
	CHECK(!rw_store_is_apple_download_host(NULL));

	/* Exact Garnet pre-79 L69050 dialog (no failureType, British spelling, storefront 143467) */
	CHECK(rw_store_failure_is_password_prompt_dialog(
	    "Sign in with AppleAccount Sign in with AppleAccount Enter the password for appleId to authorise this transaction."));
	CHECK(rw_store_failure_is_password_prompt_dialog(
	    "Enter your password to authorize this download."));
	CHECK(rw_store_failure_is_password_prompt_dialog("Sign-In Required"));
	CHECK(!rw_store_failure_is_password_prompt_dialog("This app is not compatible with this device."));
	CHECK(!rw_store_failure_is_password_prompt_dialog("Enter the verification code sent to your device."));
	CHECK(!rw_store_failure_is_password_prompt_dialog("Please accept the new terms and conditions."));
	CHECK(!rw_store_failure_is_password_prompt_dialog("Your billing information has a problem."));
	CHECK(!rw_store_failure_is_password_prompt_dialog(NULL));

	/* auto_purchase strictly requires known free or STDRDL */
	CHECK(rw_store_should_auto_purchase(true, true, "STDQ"));
	CHECK(!rw_store_should_auto_purchase(true, false, "STDQ"));
	CHECK(!rw_store_should_auto_purchase(true, false, "STDRDL"));
	CHECK(rw_store_should_auto_purchase(false, false, "STDRDL"));
	CHECK(!rw_store_should_auto_purchase(false, false, "STDQ"));
	CHECK(!rw_store_should_auto_purchase(false, false, NULL));

	/* cfg_acquire reason classification */
	const char *r = NULL;
	r = rw_store_cfg_acquire_reason(true, false, false, false, false, true, false,
	    "none",
	    "Sign in with AppleAccount Enter the password for appleId to authorise this transaction.",
	    NULL);
	CHECK(r != NULL && strcmp(r, "password_dlg") == 0);

	r = rw_store_cfg_acquire_reason(false, true, false, false, false, true, false,
	    "2071", "Sign-In Required", NULL);
	CHECK(r != NULL && strcmp(r, "signin_req") == 0);

	r = rw_store_cfg_acquire_reason(true, false, false, false, false, false, false,
	    "2072", "Sign-In Required", NULL);
	CHECK(r != NULL && strcmp(r, "signin_req") == 0);

	r = rw_store_cfg_acquire_reason(true, false, false, false, false, false, true,
	    "none", "", "https://osxapps.itunes.apple.com/pkg/foo.pkg");
	CHECK(r != NULL && strcmp(r, "mac_build") == 0);

	r = rw_store_cfg_acquire_reason(true, false, false, false, false, true, false,
	    "none", "This app requires macOS 15.0 or later.", NULL);
	CHECK(r != NULL && strcmp(r, "incompat") == 0);

	r = rw_store_cfg_acquire_reason(true, false, false, false, true, false, false,
	    "none", "", NULL);
	CHECK(r != NULL && strcmp(r, "empty") == 0);

	r = rw_store_cfg_acquire_reason(false, false, true, false, false, false, false,
	    "5002", "error", NULL);
	CHECK(r != NULL && strcmp(r, "transient") == 0);

	/* Garnet pre-80 STDRDL confirmBuy "Unable to process your request." fallback */
	CHECK(rw_store_failure_is_unable_to_process("Unable to process your request. Please try again later.") == true);
	CHECK(rw_store_failure_is_unable_to_process("Something else") == false);
	r = rw_store_cfg_acquire_reason_ex(false, true, false, false, false, true, false, true,
	    "none", "Unable to process your request. Please try again later.", NULL);
	CHECK(r != NULL && strcmp(r, "confirm_fail") == 0);
	r = rw_store_cfg_acquire_reason_ex(false, true, false, false, false, true, false, false,
	    "none", "Unable to process your request. Please try again later.", NULL);
	CHECK(r != NULL && strcmp(r, "confirm_fail") == 0);
	r = rw_store_cfg_acquire_reason_ex(true, false, false, false, false, true, false, true,
	    "none", "Sign in to continue", NULL);
	CHECK(r != NULL && strcmp(r, "stdrdl_dlg") == 0);

	/* IAP and already-valid non-osxapps responses are never intercepted */
	CHECK(rw_store_cfg_acquire_reason(true, false, false, true, false, true, false,
	    "2072", "Sign-In Required", NULL) == NULL);
	CHECK(rw_store_cfg_acquire_reason(true, false, false, false, true, false, true,
	    "none", "", "https://iosapps.itunes.apple.com/pkg/app.ipa") == NULL);
	CHECK(rw_store_cfg_acquire_reason(true, false, false, false, false, true, false,
	    "none", "Enter your verification code", NULL) == NULL);
	return 0;
}

int
main(void)
{
	if (test_strip_sap_sig() != 0) return 1;
	if (test_should_fallback_on_status() != 0) return 1;
	if (test_fallback_ladder_with_sap_sig() != 0) return 1;
	if (test_fallback_ladder_without_sap_sig_and_guards() != 0) return 1;
	if (test_configurator_policy_and_front_door() != 0) return 1;
	if (test_guard_invariants() != 0) return 1;
	if (test_anisette_sync_loop_breaker() != 0) return 1;
	if (test_anisette_repeat_breaker() != 0) return 1;
	if (test_gsa_aias_loop_detector() != 0) return 1;
	if (test_gsa_sanitize_token() != 0) return 1;
	if (test_configurator_acquire_helpers() != 0) return 1;
		/* purchaseSuccess normalization gate (volumeStoreDownloadProduct / confirmBuy) */
	CHECK(rw_store_purchase_needs_normalization(true, false, false, NULL, false, false, false, false, 12345ULL) == true);
	CHECK(rw_store_purchase_needs_normalization(true, false, true, NULL, false, false, false, true, 12345ULL) == true);
	CHECK(rw_store_purchase_needs_normalization(true, false, true, "purchaseSuccess", false, false, false, false, 12345ULL) == true);
	CHECK(rw_store_purchase_needs_normalization(true, false, true, "purchaseSuccess", true, false, false, true, 12345ULL) == true);
	CHECK(rw_store_purchase_needs_normalization(true, false, true, "purchaseSuccess", false, true, false, true, 12345ULL) == true);
	CHECK(rw_store_purchase_needs_normalization(true, false, true, "purchaseSuccess", false, false, true, true, 12345ULL) == true);
	CHECK(rw_store_purchase_needs_normalization(true, false, true, "purchaseSuccess", false, false, false, true, 12345ULL) == false);
	CHECK(rw_store_purchase_needs_normalization(true, false, true, "purchaseSuccess", false, false, false, false, 0ULL) == false);
	CHECK(rw_store_purchase_needs_normalization(false, false, false, NULL, false, false, false, false, 12345ULL) == false);
	CHECK(rw_store_purchase_needs_normalization(true, true, false, NULL, false, false, false, false, 12345ULL) == false);

	/* ObjC runtime type-encoding pattern matcher (guards against AppInstallQueue q-vs-@ SIGSEGV) */
	CHECK(rw_objc_type_matches_pat("@", '@') == true);
	CHECK(rw_objc_type_matches_pat("q", '@') == false);
	CHECK(rw_objc_type_matches_pat("Q", '@') == false);
	CHECK(rw_objc_type_matches_pat("q", 'q') == true);
	CHECK(rw_objc_type_matches_pat("Q", 'q') == true);
	CHECK(rw_objc_type_matches_pat("i", 'q') == true);
	CHECK(rw_objc_type_matches_pat("@", 'q') == false);
	CHECK(rw_objc_type_matches_pat("B", 'B') == true);
	CHECK(rw_objc_type_matches_pat("c", 'B') == true);
	CHECK(rw_objc_type_matches_pat("^@", '^') == true);
	CHECK(rw_objc_type_matches_pat("r*", '^') == true);
	CHECK(rw_objc_type_matches_pat("v", 'v') == true);
	CHECK(rw_objc_type_matches_pat("r@", '@') == true);
	CHECK(rw_objc_type_matches_pat("{CGRect=dddd}", '?') == false);

	/* inject_fp27.c IXS* class discovery & server-side NSErrorTrap domain filters */
	CHECK(rw_fp_is_ixs_class_name("IXSCoordinatedAppInstall") == true);
	CHECK(rw_fp_is_ixs_class_name("IXSDataPromise") == true);
	CHECK(rw_fp_is_ixs_class_name("IXAppInstallCoordinator") == false);
	CHECK(rw_fp_is_ixs_class_name(NULL) == false);
	CHECK(rw_fp_mi_is_interesting_error_domain("IXErrorDomain") == true);
	CHECK(rw_fp_mi_is_interesting_error_domain("IXUserPresentableErrorDomain") == true);
	CHECK(rw_fp_mi_is_interesting_error_domain("MIInstallerErrorDomain") == true);
	CHECK(rw_fp_mi_is_interesting_error_domain("SZExtractorErrorDomain") == true);
	CHECK(rw_fp_mi_is_interesting_error_domain("NSPOSIXErrorDomain") == true);
	CHECK(rw_fp_mi_is_interesting_error_domain("NSCocoaErrorDomain") == false);
	CHECK(rw_fp_mi_is_interesting_error_domain(NULL) == false);

	/* inject_fp27.c NSErrorTrap per-bucket noise throttling */
	{
		uint32_t b = 99u;
		CHECK(rw_fp_nserr_bucket_cap("NSPOSIXErrorDomain", 2L, &b) == 4u && b == 0u);
		CHECK(rw_fp_nserr_bucket_cap("MIInstallerErrorDomain", 131L, &b) == 6u && b == 1u);
		CHECK(rw_fp_nserr_bucket_cap("MIInstallerErrorDomain", 35L, &b) == 6u && b == 2u);
		CHECK(rw_fp_nserr_bucket_cap("MIInstallerErrorDomain", 26L, &b) == 8u && b == 3u);
		CHECK(rw_fp_nserr_bucket_cap("IXErrorDomain", 18L, &b) == 10u && b == 4u);
		CHECK(rw_fp_nserr_bucket_cap("IXErrorDomain", 23L, &b) == 12u && b == 5u);
		/* Real install/promise/extractor failures remain uncapped up to RW_FP_NSERR_GLOBAL_CAP */
		CHECK(rw_fp_nserr_bucket_cap("IXErrorDomain", 3L, &b) == 0u);
		CHECK(rw_fp_nserr_bucket_cap("IXErrorDomain", 6L, &b) == 0u);
		CHECK(rw_fp_nserr_bucket_cap("IXErrorDomain", 33L, &b) == 0u);
		CHECK(rw_fp_nserr_bucket_cap("IXUserPresentableErrorDomain", 1L, &b) == 0u);
		CHECK(rw_fp_nserr_bucket_cap("SZExtractorErrorDomain", 1L, &b) == 0u);
		CHECK(rw_fp_nserr_bucket_cap("MIInstallerErrorDomain", 13L, &b) == 0u);
		CHECK(rw_fp_nserr_bucket_cap(NULL, 1L, &b) == 0u);
	}

	/* inject_fp27.c IXS cancel log depth/cap gate (prevents nested [super ...] log spam) */
	CHECK(rw_fp_ixs_cancel_should_log(1, 0u) == true);
	CHECK(rw_fp_ixs_cancel_should_log(1, RW_FP_IXS_CANCEL_LOG_CAP - 1u) == true);
	CHECK(rw_fp_ixs_cancel_should_log(1, RW_FP_IXS_CANCEL_LOG_CAP) == false);
	CHECK(rw_fp_ixs_cancel_should_log(2, 0u) == false);
	CHECK(rw_fp_ixs_cancel_should_log(0, 0u) == false);

	/* inject_store27.m appstored NSErrorTrap per-bucket noise throttling */
	{
		uint32_t b = 99u;
		CHECK(rw_store_nserr_bucket_cap("NSURLErrorDomain", -999L, &b) == 10u && b == 0u);
		CHECK(rw_store_nserr_bucket_cap("NSURLErrorDomain", -1009L, &b) == 4u && b == 1u);
		CHECK(rw_store_nserr_bucket_cap("ASDServerErrorDomain", 3027L, &b) == 6u && b == 2u);
		CHECK(rw_store_nserr_bucket_cap("AMSErrorDomain", 4L, &b) == 10u && b == 3u);
		CHECK(rw_store_nserr_bucket_cap("AMSErrorDomain", 102L, &b) == 10u && b == 3u);
		CHECK(rw_store_nserr_bucket_cap("AMSErrorDomain", 600L, &b) == 10u && b == 3u);
		CHECK(rw_store_nserr_bucket_cap("MIInstallerErrorDomain", 131L, &b) == 6u && b == 4u);
		/* Real download/install errors remain uncapped up to RW_STORE_NSERR_GLOBAL_CAP */
		CHECK(rw_store_nserr_bucket_cap("NSURLErrorDomain", -1001L, &b) == 0u);
		CHECK(rw_store_nserr_bucket_cap("ASDErrorDomain", 500L, &b) == 0u);
		CHECK(rw_store_nserr_bucket_cap("IXErrorDomain", 3L, &b) == 0u);
		CHECK(rw_store_nserr_bucket_cap("IXUserPresentableErrorDomain", 11L, &b) == 0u);
		CHECK(rw_store_nserr_bucket_cap("SZExtractorErrorDomain", 1L, &b) == 0u);
		CHECK(rw_store_nserr_bucket_cap(NULL, 0L, &b) == 0u);
	}

	printf("store_auth_native_test: %d/%d checks PASS\n", g_pass, g_pass);
	return 0;
}
