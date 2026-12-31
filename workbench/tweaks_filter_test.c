/*
 * Host unit test for components/tweaks/tweaks_filter_core.h:
 * verifies tweaks=0 / notweaks=1 boot-arg kill-switches, env/sentinel gates,
 * process denylist, CoreFoundationVersion half-open intervals, and Filter.Mode All vs Any.
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "../components/tweaks/tweaks_filter_core.h"

static void
test_bootargs_and_killswitches(void)
{
	assert(hakios_bootargs_has_word("tweaks=0", "tweaks=0"));
	assert(hakios_bootargs_has_word("debug=0x14e tweaks=0 var_apfs=1", "tweaks=0"));
	assert(!hakios_bootargs_has_word("notweaks=0", "tweaks=0"));
	assert(!hakios_bootargs_has_word("tweaks=01", "tweaks=0"));
	assert(hakios_bootargs_has_word("notweaks=1 serial=3", "notweaks=1"));

	assert(strcmp(hakios_tweaks_disabled_reason("tweaks=0", NULL, NULL, false), "tweaks=0") == 0);
	assert(strcmp(hakios_tweaks_disabled_reason("foo notweaks=1 bar", NULL, NULL, false), "notweaks=1") == 0);
	assert(strcmp(hakios_tweaks_disabled_reason("serial=3", "1", NULL, false), "HAKIOS_NO_TWEAKS=1") == 0);
	assert(strcmp(hakios_tweaks_disabled_reason("serial=3", NULL, "1", false), "DISABLE_TWEAKS=1") == 0);
	assert(strcmp(hakios_tweaks_disabled_reason("serial=3", NULL, NULL, true), "/var/jb/.tweaks_disabled") == 0);
	assert(hakios_tweaks_disabled_reason("serial=3 tweaks=1", "0", "0", false) == NULL);
}

static void
test_process_denylist(void)
{
	assert(hakios_tweaks_process_denied("init"));
	assert(hakios_tweaks_process_denied("launchd"));
	assert(hakios_tweaks_process_denied("sshd"));
	assert(hakios_tweaks_process_denied("dpkg"));
	assert(hakios_tweaks_process_denied("apt-get"));
	assert(hakios_tweaks_process_denied("giveMeRoot"));
	assert(hakios_tweaks_process_denied("hakios-anisetted"));
	assert(hakios_tweaks_process_denied("hakios-fpdec"));

	assert(!hakios_tweaks_process_denied("SpringBoard"));
	assert(!hakios_tweaks_process_denied("Preferences"));
	assert(!hakios_tweaks_process_denied("Sileo"));
	assert(!hakios_tweaks_process_denied("MobilePhone"));
}

static void
test_cf_version_and_filter_mode(void)
{
	const double min_only[1] = { 2100.0 };
	const double range_ok[2] = { 2100.0, 2300.0 };
	const double range_bad[2] = { 2300.0, 2100.0 };

	/* Half-open [min, max) check */
	assert(hakios_cf_version_matches(2100.0, min_only, 1));
	assert(!hakios_cf_version_matches(2099.9, min_only, 1));
	assert(hakios_cf_version_matches(2100.0, range_ok, 2));
	assert(hakios_cf_version_matches(2299.99, range_ok, 2));
	assert(!hakios_cf_version_matches(2300.0, range_ok, 2));
	assert(!hakios_cf_version_matches(2200.0, range_bad, 2));
	assert(!hakios_cf_version_matches(2200.0, range_ok, 0));

	/* Mode "All" (default): AND across specified keys */
	assert(hakios_filter_eval(true, true, true, true, true, true, false, false, false));
	assert(!hakios_filter_eval(true, true, true, true, true, false, false, false, false));
	assert(!hakios_filter_eval(true, false, true, true, true, true, false, false, false));

	/* Mode "Any": OR across specified keys */
	assert(hakios_filter_eval(true, true, true, true, true, false, false, false, true));
	assert(hakios_filter_eval(false, false, false, false, true, false, true, true, true));
	assert(!hakios_filter_eval(false, false, true, false, true, false, true, false, true));

	/* CoreFoundationVersion-only filter matches all processes of that CF version */
	assert(hakios_filter_eval(true, true, false, false, false, false, false, false, false));
	assert(!hakios_filter_eval(true, false, false, false, false, false, false, false, false));

	/* Empty filter (no known keys) matches nothing */
	assert(!hakios_filter_eval(false, false, false, false, false, false, false, false, false));
}

int
main(void)
{
	test_bootargs_and_killswitches();
	test_process_denylist();
	test_cf_version_and_filter_mode();
	printf("tweaks_filter_test: PASS\n");
	return 0;
}
