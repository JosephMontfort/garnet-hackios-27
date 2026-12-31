/*
 * Pure-C tweak loader filter, kill-switch, and process denylist logic.
 * Shared between components/tweaks/inject_tweaks.c (iOS 27.3.1 arm64e target)
 * and workbench/tweaks_filter_test.c (host unit test).
 */
#ifndef HAKIOS_TWEAKS_FILTER_CORE_H
#define HAKIOS_TWEAKS_FILTER_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

/*
 * Check whether `word` appears as a standalone whitespace-delimited token
 * inside `bootargs` (e.g., "tweaks=0" or "notweaks=1").
 */
static inline bool
hakios_bootargs_has_word(const char *bootargs, const char *word)
{
	size_t wlen;
	const char *at;

	if (bootargs == NULL || word == NULL || word[0] == '\0') {
		return false;
	}
	wlen = strlen(word);
	for (at = strstr(bootargs, word); at != NULL; at = strstr(at + 1, word)) {
		bool left_ok = (at == bootargs || at[-1] == ' ' || at[-1] == '\t');
		char next = at[wlen];
		bool right_ok = (next == '\0' || next == ' ' || next == '\t');
		if (left_ok && right_ok) {
			return true;
		}
	}
	return false;
}

/*
 * Return a non-NULL reason string if tweak loading is disabled by boot-args,
 * environment variables, or the on-disk kill-switch sentinel.
 */
static inline const char *
hakios_tweaks_disabled_reason(const char *bootargs, const char *env_hakios_no_tweaks,
    const char *env_disable_tweaks, bool sentinel_exists)
{
	if (hakios_bootargs_has_word(bootargs, "tweaks=0")) {
		return "tweaks=0";
	}
	if (hakios_bootargs_has_word(bootargs, "notweaks=1")) {
		return "notweaks=1";
	}
	if (env_hakios_no_tweaks != NULL && strcmp(env_hakios_no_tweaks, "1") == 0) {
		return "HAKIOS_NO_TWEAKS=1";
	}
	if (env_disable_tweaks != NULL && strcmp(env_disable_tweaks, "1") == 0) {
		return "DISABLE_TWEAKS=1";
	}
	if (sentinel_exists) {
		return "/var/jb/.tweaks_disabled";
	}
	return NULL;
}

/*
 * Critical system, bootstrap, package-manager, and FairPlay daemons into which
 * user tweaks must never be injected, even if a tweak has a wildcard Filter.
 */
static inline bool
hakios_tweaks_process_denied(const char *exec_name)
{
	static const char *const denied[] = {
		"init",
		"stage0",
		"launchd",
		"var_store",
		"sshd",
		"dpkg",
		"apt",
		"apt-get",
		"apt-cache",
		"giveMeRoot",
		"pwd_mkdb",
		"uicache",
		"ldid",
		"hakios-anisetted",
		"hakios-fpdec",
		NULL,
	};

	if (exec_name == NULL || exec_name[0] == '\0') {
		return false;
	}
	for (size_t i = 0; denied[i] != NULL; i++) {
		if (strcmp(exec_name, denied[i]) == 0) {
			return true;
		}
	}
	return false;
}

/*
 * Evaluate CoreFoundationVersion range [min] or [min, max) against `cf_version`.
 * Returns false if count is not 1 or 2, or if min > max when count == 2.
 */
static inline bool
hakios_cf_version_matches(double cf_version, const double *bounds, size_t count)
{
	if (bounds == NULL || count < 1 || count > 2) {
		return false;
	}
	if (count == 2 && bounds[0] > bounds[1]) {
		return false;
	}
	if (cf_version < bounds[0]) {
		return false;
	}
	if (count == 2 && cf_version >= bounds[1]) {
		return false;
	}
	return true;
}

/*
 * Evaluate Substrate/ElleKit Filter matching semantics:
 * - Default / Mode "All": every present criterion (Bundles, Executables, Classes) must match (AND).
 * - Mode "Any": at least one present criterion must match (OR).
 * - If none of Bundles/Executables/Classes is present: matches iff CoreFoundationVersion was present.
 */
static inline bool
hakios_filter_eval(bool has_cf_version, bool cf_version_ok,
    bool has_bundles, bool bundles_hit,
    bool has_executables, bool executables_hit,
    bool has_classes, bool classes_hit,
    bool mode_any)
{
	int used;

	if (has_cf_version && !cf_version_ok) {
		return false;
	}
	used = (has_bundles ? 1 : 0) + (has_executables ? 1 : 0) + (has_classes ? 1 : 0);
	if (used == 0) {
		return has_cf_version;
	}
	if (mode_any) {
		return (has_bundles && bundles_hit) ||
		       (has_executables && executables_hit) ||
		       (has_classes && classes_hit);
	}
	return (!has_bundles || bundles_hit) &&
	       (!has_executables || executables_hit) &&
	       (!has_classes || classes_hit);
}

#endif /* HAKIOS_TWEAKS_FILTER_CORE_H */
