/*
 * Cellular in Settings and Control Center, built into the system (2026-11-24): libhakios-cellular.dylib, put into SpringBoard
 * and Settings (Preferences) by the kernel (etc/inject.conf). It is Enable Cellular 2.7 (com.ioshyper.cellular,
 * ~/port/tweaks27/EnableCellular/Tweak.x) unchanged but for two things: its Logos %ctor is a plain constructor, and
 * ElleKit's MSHookMessageEx is the ObjC runtime's (below: the method replaced on the class itself, added there first when it
 * is only inherited -- what MSHookMessageEx does). The user called Control Center's button done (green, its bars from the
 * kernel), so the package left the tweak list (tweaks-built-in: an installed com.ioshyper.cellular is removed at boot).
 * Compiled without ARC, as the tweak was.
 */
/*
 * Enable Cellular (com.ioshyper.cellular, 2026-11-15, todo #13). This phone's modem works under our kernel (mobile data through
 * en1, bsd/dev/hakios.cell.c) but iOS's own telephony stack -- CommCenter, Apple's baseband -- does not run, so Settings hides
 * its Cellular and Personal Hotspot rows. The plan: show Apple's own rows and panes, and feed them our kernel's data.
 *
 * 1.0 probed (logs/cell-probe-1.0.txt): the root list has no isTelephonyDevice / shouldShowTethering; the rows come from
 * PreferencesUI.framework/Settings.plist with requiredCapabilities ["cellular-data"] (CELLULAR, bundle SettingsCellular) and
 * ["personal-hotspot", "cellular-data"] (PERSONAL_HOTSPOT, bundle WirelessModemSettings).
 *
 * 1.1, in Settings only (lines "hakios-cell: ..." on /dev/console):
 *  - the rows: Preferences.framework checks requiredCapabilities through PSCapabilityManager. Its three checks --
 *    -capabilityBoolAnswer:, -capabilityAnswer:, -hasCapabilities: -- answer YES for the keys in `ours` and ask the original
 *    for everything else. Each key asked is logged once. Hooked only when the method's type encoding is the expected one.
 *  - the panes: a few of the methods Apple's Cellular / Hotspot code decides with are wrapped and their answers logged
 *    (first 6 calls each), not changed -- the input for 1.2, which feeds them the kernel's data.
 * 1.1 on the phone: both rows pass their capability check; Cellular shows but its pane is empty (PSSimStatusCache
 * subscriptionContexts nil -> shouldShowNoSIMsOrActivatePlansUI YES -> 0 specifiers); Hotspot stays hidden by a later check.
 * 1.2: a stand-in for CommCenter in CoreTelephonyClient's proxies (below): a subscription in slot 1, every other request
 * passed on and logged.
 * 1.2 on the phone: the subscription reached the pane, which then asked getSIMStatus:completion: and still showed no SIM
 * (isSimPresent=NO). 1.3: SIM present and good, in use and valid; getSIMStatus answered Ready; shouldShowTethering found.
 * 1.3 on the phone: both rows and panes show; Hotspot's pane is right. 1.4 (user): Settings was white 2-3 s at launch (the
 * class scan) -> direct hook; the per-app CELLULAR DATA section spun forever -> not built; data switch from the kernel.
 * No MobileGestalt C hooks: MGGetBoolAnswer / MGCopyAnswer are short stubs on iOS 16 and patching them can break the code
 * after them.
 */
#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#import <objc/runtime.h>
#import <objc/message.h>
#import <mach-o/dyld.h>
#include <objc/runtime.h>
#include <notify.h>

static void
MSHookMessageEx(Class cls, SEL sel, IMP mine, IMP *orig)
{
	Method m = cls != Nil ? class_getInstanceMethod(cls, sel) : NULL;
	IMP old;

	if (m == NULL) {
		return;
	}
	old = method_getImplementation(m);
	if (!class_addMethod(cls, sel, mine, method_getTypeEncoding(m))) {
		old = method_setImplementation(class_getInstanceMethod(cls, sel), mine);
	}
	if (orig != NULL) {
		*orig = old;
	}
}
#include <errno.h>
#include <fcntl.h>
#include <sys/sysctl.h>
#include <dlfcn.h>
#if __has_include(<ptrauth.h>)
#include <ptrauth.h>
#endif
#include <stdarg.h>
#include <string.h>
#include <unistd.h>
#include "../common/hakios_text.h"

static int said;

static void
say(const char *format, ...)
{
	char line[400];
	int n = snprintf(line, sizeof(line), "hakios-cell: %s[%d]: ", getprogname(), getpid());
	va_list ap;

	if (said++ > 8000) {    /* (12-01: 2500 -> 8000, answers logged on change for as long as Settings is open) */
		return;
	}
	va_start(ap, format);
	n += vsnprintf(line + n, sizeof(line) - (size_t)n, format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 2) n = sizeof(line) - 2;
	line[n++] = '\n';
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK);
	if (fd >= 0) {
		write(fd, line, (size_t)n);
		close(fd);
	}
}

/* ---- the rows: PSCapabilityManager ---- */

static NSSet *ours;          /* the capabilities this phone has but MobileGestalt does not say */
static NSMutableSet *asked;  /* keys already logged */

static void
note(NSString *key, const char *how, BOOL answer)
{
	if (![key isKindOfClass:[NSString class]]) return;
	@synchronized (asked) {
		if ([asked containsObject:key]) return;
		[asked addObject:key];
	}
	say("capability %s %s -> %s%s", key.UTF8String, how, answer ? "YES" : "NO", [ours containsObject:key] ? " (ours)" : "");
}

static BOOL (*orig_bool_answer)(id, SEL, id);
static BOOL
my_bool_answer(id self, SEL _cmd, id key)
{
	if ([ours containsObject:key]) {
		note(key, "bool", YES);
		return YES;
	}
	BOOL answer = orig_bool_answer(self, _cmd, key);
	note(key, "bool", answer);
	return answer;
}

static id (*orig_answer)(id, SEL, id);
static id
my_answer(id self, SEL _cmd, id key)
{
	if ([ours containsObject:key]) {
		note(key, "answer", YES);
		return @YES;
	}
	id answer = orig_answer(self, _cmd, key);
	note(key, "answer", answer != nil && (![answer respondsToSelector:@selector(boolValue)] || [answer boolValue]));
	return answer;
}

/* 1.3: the Hotspot row passes its capability check and still stays hidden. PreferencesUI sends shouldShowTethering
 * and isTetheringEnabled, which PSUIPrefsListController itself does not have: find every class that defines them
 * (not inherited), say which, and answer YES to shouldShowTethering there. Once, when the root list asks about
 * personal-hotspot. */
static BOOL ret_yes(id self, SEL _cmd) { return YES; }
/* 1.4: 1.3's scan of all 77096 classes found it on PSSystemConfigurationDynamicStoreNETRBWatcher (Preferences.framework)
 * -- and cost Settings 2-3 s of white screen at launch. Hooked there directly now (try_hooks). */
static void
noop_arg(id self, SEL _cmd, id arg)
{
}

/* kern.hakios.cellular_data: 1 while the kernel's data session is up (bsd/dev/hakios.mpss.c) */
static BOOL
kernel_data_up(void)
{
	int v = 0;
	size_t n = sizeof(v);

	return sysctlbyname("kern.hakios.cellular_data", &v, &n, NULL, 0) == 0 && v != 0;
}

/*
 * (2026-12-15, a tester: airplane mode left the phone ringing, and the Cellular Data switch did not turn mobile data off --
 * both switches were display-only) kern.hakios.cellular_mode (drivers/board/mpss.c): what iOS's switches ask of the modem,
 * bit 0 mobile data off, bit 1 airplane mode; the kernel's modem thread carries it out (data session stopped; modem in low
 * power). Set here by the Cellular Data switches (Settings, Control Center) and by airplane mode (RadiosPreferences, which
 * Settings' and Control Center's airplane switches set; SpringBoard also follows iOS's own setting when it changes and when it
 * starts, so a restart with airplane mode on stays in airplane mode). Mobile data off is kept by SpringBoard in a file and
 * given back to the kernel when SpringBoard starts (data_off_keep, data_off_restore; the kernel itself starts at 0).
 */
#define MODE_DATA_OFF   1
#define MODE_AIRPLANE   2

static int
kernel_mode(void)
{
	int v = 0;
	size_t n = sizeof(v);

	return sysctlbyname("kern.hakios.cellular_mode", &v, &n, NULL, 0) == 0 ? v : 0;
}

static void
kernel_mode_set(int bit, BOOL on, const char *why)
{
	int was = kernel_mode(), now = on ? (was | bit) : (was & ~bit);

	if (now == was) {
		say("%s: kern.hakios.cellular_mode stays %d", why, was);
		return;
	}
	if (sysctlbyname("kern.hakios.cellular_mode", NULL, NULL, &now, sizeof(now)) != 0) {
		say("%s: kern.hakios.cellular_mode %d -> %d NOT SET (%s)", why, was, now, strerror(errno));
	} else {
		say("%s: kern.hakios.cellular_mode %d -> %d (mobile data %s, airplane mode %s)", why, was, now,
		    (now & MODE_DATA_OFF) ? "off" : "on", (now & MODE_AIRPLANE) ? "on" : "off");
		/* (2026-12-15) the other process (Settings / SpringBoard) shows it again: Control Center's button, the status bar */
		notify_post("com.ioshyper.cellular.mode");
	}
}

/*
 * (2026-12-21, issue 7: mobile data turned off came back on after every restart) SpringBoard keeps the Cellular Data setting in
 * a file of its own and gives it back to the kernel when it starts. A change made in any process reaches SpringBoard as
 * com.ioshyper.cellular.mode (kernel_mode_set). Nothing is kept until the kept setting has been given back, so the start
 * itself (airplane mode followed, the kernel at 0) never overwrites it.
 */
#define DATA_OFF_FILE   @"/var/mobile/Library/Preferences/com.ioshyper.cellular.plist"
static BOOL data_off_restored;

static int
kernel_dds(void)
{
	int v = 1;
	size_t n = sizeof(v);

	if (sysctlbyname("kern.hakios.cellular_dds", &v, &n, NULL, 0) != 0 || (v != 1 && v != 2)) {
		return 1;
	}
	return v;
}

static void
kernel_dds_set(int slot, const char *why)
{
	int was = kernel_dds();

	if (slot != 1 && slot != 2) {
		return;
	}
	if (slot == was) {
		say("%s: kern.hakios.cellular_dds stays %d", why, was);
		return;
	}
	if (sysctlbyname("kern.hakios.cellular_dds", NULL, NULL, &slot, sizeof(slot)) != 0) {
		say("%s: kern.hakios.cellular_dds %d -> %d NOT SET (%s)", why, was, slot, strerror(errno));
	} else {
		say("%s: kern.hakios.cellular_dds %d -> %d", why, was, slot);
		notify_post("com.ioshyper.cellular.mode");
	}
}

static int
kernel_voice_sim(void)
{
	int v = 1;
	size_t n = sizeof(v);

	if (sysctlbyname("kern.hakios.cellular_voice_sim", &v, &n, NULL, 0) != 0 || (v != 1 && v != 2)) {
		return 1;
	}
	return v;
}

static void
kernel_voice_sim_set(int slot, const char *why)
{
	int was = kernel_voice_sim();

	if (slot != 1 && slot != 2) {
		return;
	}
	if (slot == was) {
		say("%s: kern.hakios.cellular_voice_sim stays %d", why, was);
		return;
	}
	if (sysctlbyname("kern.hakios.cellular_voice_sim", NULL, NULL, &slot, sizeof(slot)) != 0) {
		say("%s: kern.hakios.cellular_voice_sim %d -> %d NOT SET (%s)", why, was, slot, strerror(errno));
	} else {
		say("%s: kern.hakios.cellular_voice_sim %d -> %d", why, was, slot);
		notify_post("com.ioshyper.cellular.mode");
	}
}

static int
kernel_5g_mode(void)
{
	int v = 0;
	size_t n = sizeof(v);

	if (sysctlbyname("kern.hakios.cellular_5g_mode", &v, &n, NULL, 0) != 0 || v < 0 || v > 2) {
		return 0;
	}
	return v;
}

static void
kernel_5g_mode_set(int mode, const char *why)
{
	int was = kernel_5g_mode();

	if (mode < 0 || mode > 2) {
		return;
	}
	if (mode == was) {
		say("%s: kern.hakios.cellular_5g_mode stays %d", why, was);
		return;
	}
	if (sysctlbyname("kern.hakios.cellular_5g_mode", NULL, NULL, &mode, sizeof(mode)) != 0) {
		say("%s: kern.hakios.cellular_5g_mode %d -> %d NOT SET (%s)", why, was, mode, strerror(errno));
	} else {
		say("%s: kern.hakios.cellular_5g_mode %d -> %d", why, was, mode);
		notify_post("com.ioshyper.cellular.mode");
	}
}

static NSString *
network_mode_display_name(int mode)
{
	if (mode == 2) return HTEXT(@"仅 4G", @"LTE Only");
	if (mode == 1) return HTEXT(@"自动 5G", @"5G Auto");
	return HTEXT(@"启用 5G", @"5G On");
}

static NSString *
saved_sim_phone(int slot)
{
	NSDictionary *d = [NSDictionary dictionaryWithContentsOfFile:DATA_OFF_FILE];
	NSString *key = (slot == 2) ? @"Sim2Phone" : @"Sim1Phone";
	id v = [d objectForKey:key];

	if ([v isKindOfClass:[NSString class]] && [(NSString *)v length] > 0) {
		return (NSString *)v;
	}
	return @"";
}

static void
save_sim_phone(int slot, NSString *phone)
{
	NSMutableDictionary *d = [[NSDictionary dictionaryWithContentsOfFile:DATA_OFF_FILE] mutableCopy];
	NSString *key = (slot == 2) ? @"Sim2Phone" : @"Sim1Phone";
	NSString *clean = [phone stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]] ?: @"";

	if (d == nil) {
		d = [NSMutableDictionary dictionary];
	}
	if (clean.length > 0) {
		[d setObject:clean forKey:key];
	} else {
		[d removeObjectForKey:key];
	}
	[d writeToFile:DATA_OFF_FILE atomically:YES];
}

static void
data_off_keep(void)
{
	BOOL off = (kernel_mode() & MODE_DATA_OFF) != 0;
	int slot = kernel_dds();
	int vslot = kernel_voice_sim();
	int nmode = kernel_5g_mode();
	NSDictionary *was;

	if (!data_off_restored) {
		return;
	}
	was = [NSDictionary dictionaryWithContentsOfFile:DATA_OFF_FILE];
	if (was != nil && [[was objectForKey:@"MobileDataOff"] boolValue] == off &&
	    [[was objectForKey:@"DataSlot"] intValue] == slot &&
	    [[was objectForKey:@"VoiceSlot"] intValue] == vslot &&
	    [[was objectForKey:@"NetworkMode"] intValue] == nmode) {
		return;
	}
	NSMutableDictionary *next = was ? [was mutableCopy] : [NSMutableDictionary dictionary];
	[next setObject:@(off) forKey:@"MobileDataOff"];
	[next setObject:@(slot) forKey:@"DataSlot"];
	[next setObject:@(vslot) forKey:@"VoiceSlot"];
	[next setObject:@(nmode) forKey:@"NetworkMode"];
	if ([next writeToFile:DATA_OFF_FILE atomically:YES]) {
		say("cellular state kept: mobile data %s, data slot %d, voice slot %d, 5g mode %d",
		    off ? "off" : "on", slot, vslot, nmode);
	} else {
		say("cellular state NOT kept (%s could not be written)", DATA_OFF_FILE.UTF8String);
	}
}

static void
data_off_restore(void)
{
	NSDictionary *kept = [NSDictionary dictionaryWithContentsOfFile:DATA_OFF_FILE];
	int saved_slot = [[kept objectForKey:@"DataSlot"] intValue];
	int saved_vslot = [[kept objectForKey:@"VoiceSlot"] intValue];
	int saved_nmode = [[kept objectForKey:@"NetworkMode"] intValue];

	if ([[kept objectForKey:@"MobileDataOff"] boolValue]) {
		kernel_mode_set(MODE_DATA_OFF, YES, "SpringBoard started: mobile data was off before the restart");
	} else {
		say("SpringBoard started: mobile data on (%s)", kept != nil ? "as kept" : "nothing kept yet");
	}
	if (saved_slot == 2) {
		kernel_dds_set(2, "SpringBoard started: restored saved data slot 2");
	}
	if (saved_vslot == 2) {
		kernel_voice_sim_set(2, "SpringBoard started: restored saved voice slot 2");
	}
	if (saved_nmode == 1 || saved_nmode == 2) {
		kernel_5g_mode_set(saved_nmode, "SpringBoard started: restored saved 5G/4G mode");
	}
	data_off_restored = YES;
}

/* when a Cellular Data switch was turned on in this process: shown on for 30 s while the kernel starts the session again */
static CFAbsoluteTime data_on_asked;

/*
 * What the Cellular Data switches show. (2026-12-15, owner's test) the SETTING, as on an iPhone: on unless mobile data was
 * turned off (or airplane mode is on) -- not whether the session is up yet, which made Control Center's button stay off
 * after Settings turned mobile data back on (the session takes a few seconds, and the other process never asked again).
 */
static BOOL
data_switch_on(void)
{
	int mode = kernel_mode();

	(void)data_on_asked;
	(void)kernel_data_up;
	return (mode & (MODE_DATA_OFF | MODE_AIRPLANE)) == 0;
}

static void
data_switch_set(BOOL on, const char *how)
{
	if (on) {
		data_on_asked = CFAbsoluteTimeGetCurrent();
	}
	kernel_mode_set(MODE_DATA_OFF, !on, how);
}

static BOOL (*orig_data_enabled_cache)(id, SEL);
static BOOL
my_data_enabled_cache(id self, SEL _cmd)
{
	return data_switch_on();
}

static BOOL (*orig_data_enabled_list)(id, SEL);
static BOOL
my_data_enabled_list(id self, SEL _cmd)
{
	return data_switch_on();
}

/* An array of keys (strings) and dictionaries ({key: wanted value}): ours are dropped, the rest go to the original. */
static BOOL (*orig_has)(id, SEL, id);
static BOOL
my_has(id self, SEL _cmd, id caps)
{
	if (![caps isKindOfClass:[NSArray class]]) {
		return orig_has(self, _cmd, caps);
	}
	NSMutableArray *rest = [NSMutableArray array];
	BOOL dropped = NO;

	for (id c in (NSArray *)caps) {
		if ([ours containsObject:c]) {
			dropped = YES;
		} else {
			[rest addObject:c];
		}
	}
	if (!dropped) {
		return orig_has(self, _cmd, caps);
	}
	BOOL answer = rest.count == 0 ? YES : orig_has(self, _cmd, rest);
	say("hasCapabilities: %s -> %s", [[caps description] stringByReplacingOccurrencesOfString:@"\n" withString:@" "].UTF8String,
	    answer ? "YES" : "NO");
	return answer;
}

static BOOL done_caps;

static void
hook_one(Class cls, const char *name, const char *want, IMP mine, IMP *orig)
{
	SEL sel = sel_registerName(name);
	Method m = class_getInstanceMethod(cls, sel);
	const char *types = m ? method_getTypeEncoding(m) : NULL;

	if (m == NULL) {
		say("-[%s %s] missing", class_getName(cls), name);
	} else if (types == NULL || strcmp(types, want) != 0) {
		say("-[%s %s] is %s, not %s: left alone", class_getName(cls), name, types ?: "?", want);
	} else {
		MSHookMessageEx(cls, sel, mine, orig);
		say("-[%s %s] hooked", class_getName(cls), name);
	}
}

static void
hook_caps(Class cls)
{
	hook_one(cls, "capabilityBoolAnswer:", "B24@0:8@16", (IMP)my_bool_answer, (IMP *)&orig_bool_answer);
	hook_one(cls, "capabilityAnswer:", "@24@0:8@16", (IMP)my_answer, (IMP *)&orig_answer);
	hook_one(cls, "hasCapabilities:", "B24@0:8@16", (IMP)my_has, (IMP *)&orig_has);
}

/* ---- the panes: log what Apple's code decides ---- */

enum kind { K_BOOL, K_OBJ, K_OBJ_ARG };

/* (12-01) logged: the first 6 calls, and after them every call whose answer is not the one before -- the rows go grey
 * in a Settings that has been open a while (a fresh launch has them right), so the first answers alone never showed it */
struct watch {
	const char *cls, *sel;
	enum kind kind;
	BOOL done;
	IMP orig;
	int calls;
	NSUInteger last;        /* the last answer: the BOOL, or the hash of its description */
	int changes;
};

static BOOL
should_say(struct watch *w, NSUInteger answer)
{
	BOOL first = w->calls++ < 6, changed = w->calls > 1 && answer != w->last;

	w->last = answer;
	if (changed && !first && w->changes++ < 200) {
		return YES;
	}
	return first;
}

/*
 * (2026-12-15) YES when the code at return address ra belongs to Settings' About page (AboutSettings.bundle):
 * the stand-ins below change what that page sees only, never the Cellular pane or anything else.
 */
static BOOL
from_about(void *ra)
{
	Dl_info info;

#if __has_feature(ptrauth_calls)
	ra = ptrauth_strip(ra, ptrauth_key_return_address);
#endif
	return dladdr(ra, &info) != 0 && info.dli_fname != NULL && strstr(info.dli_fname, "AboutSettings") != NULL;
}

static void hook_about_page(void);

static BOOL
sim2_active(void)
{
	int reg2 = 0;
	size_t k = sizeof(reg2);

	return sysctlbyname("kern.hakios.cellular2_registered", &reg2, &k, NULL, 0) == 0 && reg2 != 0;
}

/* the phone's second SIM line (slot 2): active when DSDS secondary SIM is registered, else empty */
static id
second_context(void)
{
	static id ctx;
	Class cls = objc_getClass("CTXPCServiceSubscriptionContext");
	BOOL active = sim2_active();

	if (ctx == nil && cls != Nil && [cls respondsToSelector:@selector(contextWithSlot:)]) {
		ctx = [((id (*)(id, SEL, long))objc_msgSend)(cls, @selector(contextWithSlot:), 2) retain];
		if ([ctx respondsToSelector:@selector(setLabelID:)]) {
			@try { [ctx setValue:@"hakios-sim-2" forKey:@"labelID"]; } @catch (NSException *e) {}
		}
		if ([ctx respondsToSelector:@selector(setLabel:)]) {
			@try { [ctx setValue:HTEXT(@"副号", @"Secondary") forKey:@"label"]; } @catch (NSException *e) {}
		}
	}
	if (ctx != nil) {
		if ([ctx respondsToSelector:@selector(setIsSimPresent:)]) {
			((void (*)(id, SEL, BOOL))objc_msgSend)(ctx, @selector(setIsSimPresent:), active);
		}
		if ([ctx respondsToSelector:@selector(setIsSimGood:)]) {
			((void (*)(id, SEL, BOOL))objc_msgSend)(ctx, @selector(setIsSimGood:), active);
		}
	}
	return ctx;
}

static struct watch watches[] = {
	{ "PSUIPrefsListController", "cellularDataStatusForSpecifier:", K_OBJ_ARG },
	{ "PSUIPrefsListController", "getTetheringStatus:", K_OBJ_ARG },
	{ "PSUICellularController", "specifiers", K_OBJ },
	{ "PSUICellularController", "isCellularDisabled", K_BOOL },
	{ "PSUICellularController", "shouldShowNoSIMsOrActivatePlansUI", K_BOOL },
	{ "PSUICellularController", "shouldShowDataPlans", K_BOOL },
	{ "PSUICellularController", "showDataPlanOnly", K_BOOL },
	{ "PSUICellularController", "createPersonalHotspotSpecifier", K_OBJ },
	{ "PSUICellularController", "_deadTelephonySpecifiers", K_OBJ },
	{ "PSUICoreTelephonyDataCache", "isAirplaneModeEnabled", K_BOOL },
	{ "PSSimStatusCache", "isDualSimCapable", K_BOOL },
	{ "PSSimStatusCache", "subscriptionInfo", K_OBJ },
	{ "PSSimStatusCache", "subscriptionContexts", K_OBJ },
	{ "PSSimStatusCache", "isAnySimPresent", K_BOOL },
	{ "WirelessModemController", "specifiers", K_OBJ },
};
#define NWATCH (sizeof(watches) / sizeof(watches[0]))

static struct watch *
find_watch(id self, SEL _cmd)
{
	for (unsigned i = 0; i < NWATCH; i++) {
		struct watch *w = &watches[i];
		if (w->done && w->orig != NULL && sel_isEqual(sel_registerName(w->sel), _cmd) &&
		    [self isKindOfClass:objc_getClass(w->cls)]) {
			return w;
		}
	}
	return NULL;
}

static NSString *
describe(id o)
{
	if (o == nil) return @"nil";
	if ([o isKindOfClass:[NSArray class]]) {
		NSMutableArray *ids = [NSMutableArray array];
		for (id e in (NSArray *)o) {
			id ident = [e respondsToSelector:@selector(identifier)] ? [e performSelector:@selector(identifier)] : nil;
			[ids addObject:ident ? [ident description] : NSStringFromClass([e class])];
		}
		return [NSString stringWithFormat:@"%lu: %@", (unsigned long)[(NSArray *)o count], [ids componentsJoinedByString:@","]];
	}
	return [[o description] stringByReplacingOccurrencesOfString:@"\n" withString:@" "];
}

static NSString *
sim_slot_display_name(int slot)
{
	char op[64] = "";
	size_t n = sizeof(op) - 1;
	const char *key = (slot == 2) ? "kern.hakios.cellular2_operator" : "kern.hakios.cellular_operator";

	if (sysctlbyname(key, op, &n, NULL, 0) == 0 && op[0] != 0) {
		NSString *opStr = [NSString stringWithUTF8String:op];
		if (opStr.length > 0) {
			return [NSString stringWithFormat:HTEXT(@"卡 %d · %@", @"SIM %d · %@"), slot, opStr];
		}
	}
	return (slot == 2) ? HTEXT(@"卡 2 · 副号", @"SIM 2 · Secondary") : HTEXT(@"卡 1 · 主号", @"SIM 1 · Primary");
}

static UIViewController *
hakios_top_vc(void)
{
	UIWindow *win = nil;
	UIApplication *app = [UIApplication sharedApplication];

	if ([app respondsToSelector:@selector(connectedScenes)]) {
		for (id scene in [app connectedScenes]) {
			if ([scene respondsToSelector:@selector(windows)]) {
				for (UIWindow *w in [scene windows]) {
					if (!w.hidden && w.rootViewController != nil) {
						if (w.isKeyWindow || win == nil) win = w;
					}
				}
			}
		}
	}
	if (win == nil) {
		win = [app keyWindow];
	}
	UIViewController *vc = win.rootViewController;
	while (vc.presentedViewController != nil) {
		vc = vc.presentedViewController;
	}
	return vc;
}

static void
reload_cellular_row(id host, id spec)
{
	if (host == nil) return;
	void (^doReload)(void) = ^{
		if (spec != nil && [host respondsToSelector:sel_registerName("reloadSpecifier:animated:")]) {
			((void (*)(id, SEL, id, BOOL))objc_msgSend)(host, sel_registerName("reloadSpecifier:animated:"), spec, YES);
		} else if (spec != nil && [host respondsToSelector:sel_registerName("reloadSpecifier:")]) {
			((void (*)(id, SEL, id))objc_msgSend)(host, sel_registerName("reloadSpecifier:"), spec);
		}
		if ([host respondsToSelector:sel_registerName("reloadSpecifiers")]) {
			((void (*)(id, SEL))objc_msgSend)(host, sel_registerName("reloadSpecifiers"));
		}
	};
	dispatch_async(dispatch_get_main_queue(), doReload);
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 800 * NSEC_PER_MSEC), dispatch_get_main_queue(), doReload);
}

static IMP orig_psui_view_will_appear;
static void
my_psui_view_will_appear(id self, SEL _cmd, BOOL animated)
{
	if (orig_psui_view_will_appear != NULL) {
		((void (*)(id, SEL, BOOL))orig_psui_view_will_appear)(self, _cmd, animated);
	}
	if ([self respondsToSelector:sel_registerName("reloadSpecifiers")]) {
		dispatch_async(dispatch_get_main_queue(), ^{
			((void (*)(id, SEL))objc_msgSend)(self, sel_registerName("reloadSpecifiers"));
		});
	}
}

static void cellular_mode_changed(void);

@interface HakiosDDSSwitcher : NSObject
+ (instancetype)shared;
- (id)currentDataSimValue:(id)specifier;
- (id)currentVoiceSimValue:(id)specifier;
- (id)current5GModeValue:(id)specifier;
- (id)currentSim1LineValue:(id)specifier;
- (id)currentSim2LineValue:(id)specifier;
- (void)openDataSimPickerFromSpecifier:(id)specifier;
- (void)openVoiceSimPickerFromSpecifier:(id)specifier;
- (void)open5GModePickerFromSpecifier:(id)specifier;
- (void)openSim1PhoneEditorFromSpecifier:(id)specifier;
- (void)openSim2PhoneEditorFromSpecifier:(id)specifier;
- (void)handleCCLongPress:(UILongPressGestureRecognizer *)gr;
- (void)handleCCTapMenu:(id)sender;
@end

@implementation HakiosDDSSwitcher
+ (instancetype)shared
{
	static HakiosDDSSwitcher *inst;
	if (inst == nil) inst = [[self alloc] init];
	return inst;
}

- (id)currentDataSimValue:(id)specifier
{
	(void)specifier;
	if (!data_switch_on()) return HTEXT(@"已关闭", @"Off");
	return sim_slot_display_name(kernel_dds());
}

- (id)currentVoiceSimValue:(id)specifier
{
	(void)specifier;
	return sim_slot_display_name(kernel_voice_sim());
}

- (id)current5GModeValue:(id)specifier
{
	(void)specifier;
	return network_mode_display_name(kernel_5g_mode());
}

- (id)currentSim1LineValue:(id)specifier
{
	(void)specifier;
	NSString *p = saved_sim_phone(1);
	return p.length > 0 ? p : HTEXT(@"轻点设置本机号码", @"Tap to set number");
}

- (id)currentSim2LineValue:(id)specifier
{
	(void)specifier;
	NSString *p = saved_sim_phone(2);
	return p.length > 0 ? p : HTEXT(@"轻点设置本机号码", @"Tap to set number");
}

static void
add_sheet_action(UIAlertController *sheet, NSString *title, UIAlertActionStyle style, BOOL checked, void (^handler)(UIAlertAction *))
{
	UIAlertAction *act = [UIAlertAction actionWithTitle:title style:style handler:handler];
	if (checked) {
		@try {
			[act setValue:@YES forKey:@"checked"];
		} @catch (NSException *e) {
			(void)e;
		}
	}
	[sheet addAction:act];
}

- (void)present5GModePickerWithHost:(id)host specifier:(id)spec
{
	UIViewController *presenter = [host isKindOfClass:[UIViewController class]] ? (UIViewController *)host : hakios_top_vc();
	if (presenter == nil) return;
	int cur = kernel_5g_mode();
	NSString *msg = [NSString stringWithFormat:HTEXT(@"当前：%@", @"Current: %@"), network_mode_display_name(cur)];
	UIAlertController *sheet = [UIAlertController alertControllerWithTitle:HTEXT(@"语音与数据", @"Voice & Data")
	                                                               message:msg
	                                                        preferredStyle:UIAlertControllerStyleActionSheet];
	void (^pickMode)(int) = ^(int mode) {
		kernel_5g_mode_set(mode, "Settings: 5G/4G mode picker");
		reload_cellular_row(host, spec);
	};
	add_sheet_action(sheet, HTEXT(@"启用 5G (SA+NSA)", @"5G On (SA+NSA)"), UIAlertActionStyleDefault, cur == 0, ^(UIAlertAction *a) {
		(void)a; pickMode(0);
	});
	add_sheet_action(sheet, HTEXT(@"自动 5G (NSA+4G)", @"5G Auto (NSA+4G)"), UIAlertActionStyleDefault, cur == 1, ^(UIAlertAction *a) {
		(void)a; pickMode(1);
	});
	add_sheet_action(sheet, HTEXT(@"仅 4G (LTE)", @"LTE Only"), UIAlertActionStyleDefault, cur == 2, ^(UIAlertAction *a) {
		(void)a; pickMode(2);
	});
	[sheet addAction:[UIAlertAction actionWithTitle:HTEXT(@"取消", @"Cancel") style:UIAlertActionStyleCancel handler:nil]];
	if (sheet.popoverPresentationController != nil && presenter.view != nil) {
		sheet.popoverPresentationController.sourceView = presenter.view;
		sheet.popoverPresentationController.sourceRect = CGRectMake(presenter.view.bounds.size.width / 2.0,
		    presenter.view.bounds.size.height / 2.0, 1, 1);
	}
	[presenter presentViewController:sheet animated:YES completion:nil];
}

- (void)presentPhoneEditorForSlot:(int)slot host:(id)host specifier:(id)spec
{
	UIViewController *presenter = [host isKindOfClass:[UIViewController class]] ? (UIViewController *)host : hakios_top_vc();
	if (presenter == nil) return;
	NSString *title = sim_slot_display_name(slot);
	NSString *cur = saved_sim_phone(slot);
	UIAlertController *alert = [UIAlertController alertControllerWithTitle:title
	                                                               message:HTEXT(@"输入或修改该卡的本机号码（仅本地展示）", @"Enter phone number for this SIM")
	                                                        preferredStyle:UIAlertControllerStyleAlert];
	[alert addTextFieldWithConfigurationHandler:^(UITextField *tf) {
		tf.placeholder = HTEXT(@"例如 13800138000", @"Phone number");
		tf.text = cur;
		tf.keyboardType = UIKeyboardTypePhonePad;
		tf.clearButtonMode = UITextFieldViewModeWhileEditing;
	}];
	[alert addAction:[UIAlertAction actionWithTitle:HTEXT(@"保存", @"Save") style:UIAlertActionStyleDefault handler:^(UIAlertAction *a) {
		(void)a;
		save_sim_phone(slot, alert.textFields.firstObject.text ?: @"");
		reload_cellular_row(host, spec);
	}]];
	[alert addAction:[UIAlertAction actionWithTitle:HTEXT(@"取消", @"Cancel") style:UIAlertActionStyleCancel handler:nil]];
	[presenter presentViewController:alert animated:YES completion:nil];
}

- (void)presentVoicePickerWithHost:(id)host specifier:(id)spec
{
	UIViewController *presenter = [host isKindOfClass:[UIViewController class]] ? (UIViewController *)host : hakios_top_vc();
	if (presenter == nil) {
		say("Voice SIM picker: no presenter view controller");
		return;
	}
	int curV = kernel_voice_sim();
	NSString *msg = [NSString stringWithFormat:HTEXT(@"当前：%@", @"Current: %@"), sim_slot_display_name(curV)];
	UIAlertController *sheet = [UIAlertController alertControllerWithTitle:HTEXT(@"默认语音号码", @"Default Voice Number")
	                                                               message:msg
	                                                        preferredStyle:UIAlertControllerStyleActionSheet];
	void (^pickVoice)(int) = ^(int slot) {
		kernel_voice_sim_set(slot, "Settings: Voice SIM picker");
		reload_cellular_row(host, spec);
	};
	add_sheet_action(sheet, sim_slot_display_name(1), UIAlertActionStyleDefault, curV == 1, ^(UIAlertAction *a) {
		(void)a; pickVoice(1);
	});
	add_sheet_action(sheet, sim_slot_display_name(2), UIAlertActionStyleDefault, curV == 2, ^(UIAlertAction *a) {
		(void)a; pickVoice(2);
	});
	[sheet addAction:[UIAlertAction actionWithTitle:HTEXT(@"取消", @"Cancel") style:UIAlertActionStyleCancel handler:nil]];
	if (sheet.popoverPresentationController != nil && presenter.view != nil) {
		sheet.popoverPresentationController.sourceView = presenter.view;
		sheet.popoverPresentationController.sourceRect = CGRectMake(presenter.view.bounds.size.width / 2.0,
		    presenter.view.bounds.size.height / 2.0, 1, 1);
	}
	[presenter presentViewController:sheet animated:YES completion:nil];
}

- (void)presentPickerWithHost:(id)host specifier:(id)spec fromCC:(BOOL)fromCC
{
	UIViewController *presenter = [host isKindOfClass:[UIViewController class]] ? (UIViewController *)host : hakios_top_vc();
	if (presenter == nil) {
		say("DDS picker: no presenter view controller");
		return;
	}
	int cur = kernel_dds();
	BOOL on = data_switch_on();
	NSString *msg = on ? [NSString stringWithFormat:HTEXT(@"当前：%@", @"Current: %@"), sim_slot_display_name(cur)] : HTEXT(@"蜂窝数据当前已关闭", @"Cellular data is off");
	UIAlertController *sheet = [UIAlertController alertControllerWithTitle:HTEXT(@"切换蜂窝数据卡", @"Cellular Data SIM")
	                                                               message:msg
	                                                        preferredStyle:UIAlertControllerStyleActionSheet];
	void (^pickSlot)(int) = ^(int slot) {
		if (!data_switch_on()) {
			data_switch_set(YES, fromCC ? "Control Center: enable data on slot switch" : "Settings: enable data on slot switch");
		}
		kernel_dds_set(slot, fromCC ? "Control Center: DDS picker" : "Settings: DDS picker");
		reload_cellular_row(host, spec);
		if (fromCC) {
			cellular_mode_changed();
		}
	};
	NSString *t1 = sim_slot_display_name(1);
	NSString *t2 = sim_slot_display_name(2);
	add_sheet_action(sheet, t1, UIAlertActionStyleDefault, on && cur == 1, ^(UIAlertAction *a) {
		(void)a; pickSlot(1);
	});
	add_sheet_action(sheet, t2, UIAlertActionStyleDefault, on && cur == 2, ^(UIAlertAction *a) {
		(void)a; pickSlot(2);
	});
	if (fromCC) {
		NSString *toggleTitle = on ? HTEXT(@"关闭蜂窝数据", @"Turn Off Cellular Data") : HTEXT(@"开启蜂窝数据", @"Turn On Cellular Data");
		[sheet addAction:[UIAlertAction actionWithTitle:toggleTitle
		                                          style:on ? UIAlertActionStyleDestructive : UIAlertActionStyleDefault
		                                        handler:^(UIAlertAction *a) {
			(void)a;
			data_switch_set(!on, "Control Center: DDS picker toggle");
			cellular_mode_changed();
		}]];
	}
	[sheet addAction:[UIAlertAction actionWithTitle:HTEXT(@"取消", @"Cancel") style:UIAlertActionStyleCancel handler:nil]];
	if (sheet.popoverPresentationController != nil && presenter.view != nil) {
		sheet.popoverPresentationController.sourceView = presenter.view;
		sheet.popoverPresentationController.sourceRect = CGRectMake(presenter.view.bounds.size.width / 2.0,
		    presenter.view.bounds.size.height / 2.0, 1, 1);
	}
	[presenter presentViewController:sheet animated:YES completion:nil];
}

- (void)openDataSimPickerFromSpecifier:(id)specifier
{
	id host = [specifier respondsToSelector:sel_registerName("propertyForKey:")] ?
	    ((id (*)(id, SEL, id))objc_msgSend)(specifier, sel_registerName("propertyForKey:"), @"hakiosHost") : nil;
	[self presentPickerWithHost:host specifier:specifier fromCC:NO];
}

- (void)openVoiceSimPickerFromSpecifier:(id)specifier
{
	id host = [specifier respondsToSelector:sel_registerName("propertyForKey:")] ?
	    ((id (*)(id, SEL, id))objc_msgSend)(specifier, sel_registerName("propertyForKey:"), @"hakiosHost") : nil;
	[self presentVoicePickerWithHost:host specifier:specifier];
}

- (void)open5GModePickerFromSpecifier:(id)specifier
{
	id host = [specifier respondsToSelector:sel_registerName("propertyForKey:")] ?
	    ((id (*)(id, SEL, id))objc_msgSend)(specifier, sel_registerName("propertyForKey:"), @"hakiosHost") : nil;
	[self present5GModePickerWithHost:host specifier:specifier];
}

- (void)openSim1PhoneEditorFromSpecifier:(id)specifier
{
	id host = [specifier respondsToSelector:sel_registerName("propertyForKey:")] ?
	    ((id (*)(id, SEL, id))objc_msgSend)(specifier, sel_registerName("propertyForKey:"), @"hakiosHost") : nil;
	[self presentPhoneEditorForSlot:1 host:host specifier:specifier];
}

- (void)openSim2PhoneEditorFromSpecifier:(id)specifier
{
	id host = [specifier respondsToSelector:sel_registerName("propertyForKey:")] ?
	    ((id (*)(id, SEL, id))objc_msgSend)(specifier, sel_registerName("propertyForKey:"), @"hakiosHost") : nil;
	[self presentPhoneEditorForSlot:2 host:host specifier:specifier];
}

- (void)handleCCLongPress:(UILongPressGestureRecognizer *)gr
{
	if (gr.state != UIGestureRecognizerStateBegan) return;
	if (!sim2_active()) return;
	say("Control Center: long-press DDS switcher triggered");
	[self presentPickerWithHost:nil specifier:nil fromCC:YES];
}

- (void)handleCCTapMenu:(id)sender
{
	(void)sender;
	if (!sim2_active()) return;
	say("Control Center: right-side tap DDS switcher triggered");
	[self presentPickerWithHost:nil specifier:nil fromCC:YES];
}
@end

static BOOL
w_bool(id self, SEL _cmd)
{
	struct watch *w = find_watch(self, _cmd);
	BOOL r = w ? ((BOOL (*)(id, SEL))w->orig)(self, _cmd) : NO;
	if (w != NULL && strcmp(w->sel, "isDualSimCapable") == 0 && sim2_active()) {
		r = YES;
	}
	if (w && should_say(w, r ? 1 : 0)) say("-[%s %s] -> %s (call %d)", w->cls, w->sel, r ? "YES" : "NO", w->calls);
	return r;
}

static id
w_obj(id self, SEL _cmd)
{
	struct watch *w = find_watch(self, _cmd);
	id r = w ? ((id (*)(id, SEL))w->orig)(self, _cmd) : nil;
	if (w) {
		NSString *d = describe(r);
		if (should_say(w, d.hash)) say("-[%s %s] -> %.300s (call %d)", w->cls, w->sel, d.UTF8String, w->calls);
	}
	/* expose second SIM line to Settings > Cellular whenever SIM2 is registered (and to About always) */
	if (w != NULL && [r isKindOfClass:[NSArray class]] && [(NSArray *)r count] == 1 && strcmp(w->sel, "subscriptionContexts") == 0 &&
	    (sim2_active() || from_about(__builtin_return_address(0))) && second_context() != nil) {
		static int said;

		if (from_about(__builtin_return_address(0))) {
			hook_about_page();      /* the About page's class is loaded by now: its hook goes in before its SIM count */
		}
		if (said++ < 2) say("DSDS: second SIM line added to subscriptionContexts (sim2_active=%d)", sim2_active());
		r = [(NSArray *)r arrayByAddingObject:second_context()];
	}
	/* In Settings > Cellular, add 5G/4G switch, dual-SIM rows & editable phone numbers, and remove redundant stock My Number row */
	if (w != NULL && strcmp(w->cls, "PSUICellularController") == 0 && strcmp(w->sel, "specifiers") == 0 &&
	    [r isKindOfClass:[NSArray class]]) {
		static BOOL psui_appear_hooked;
		if (!psui_appear_hooked) {
			psui_appear_hooked = YES;
			hook_one([self class], "viewWillAppear:", "v20@0:8B16",
			    (IMP)my_psui_view_will_appear, &orig_psui_view_will_appear);
		}
		BOOL has_dds = NO, has_voice = NO, has_5g = NO, has_sim_grp = NO;
		BOOL dsds = sim2_active();
		NSUInteger insertIdx = NSNotFound;
		NSUInteger simInsertIdx = NSNotFound;
		NSInteger myNumberIdx = -1;
		NSArray *arr = (NSArray *)r;
		for (NSUInteger i = 0; i < arr.count; i++) {
			id s = arr[i];
			id ident = [s respondsToSelector:@selector(identifier)] ? [s performSelector:@selector(identifier)] : nil;
			NSString *sname = [s respondsToSelector:@selector(name)] ? [s performSelector:@selector(name)] : nil;
			if ([ident isEqual:@"HAKIOS_DDS_PICKER"]) has_dds = YES;
			if ([ident isEqual:@"HAKIOS_VOICE_PICKER"]) has_voice = YES;
			if ([ident isEqual:@"HAKIOS_5G_MODE_PICKER"]) has_5g = YES;
			if ([ident isEqual:@"HAKIOS_SIM_LINES_GROUP"]) has_sim_grp = YES;
			if ([ident isEqual:@"MOBILE_DATA_SETTINGS"]) {
				insertIdx = i + 1;
			}
			if ([ident isEqual:@"MY_NUMBER"] || ([sname isKindOfClass:[NSString class]] &&
			    ([sname isEqualToString:@"本机号码"] || [sname isEqualToString:@"My Number"]))) {
				myNumberIdx = (NSInteger)i;
				simInsertIdx = i + 1;
			}
		}
		Class psSpec = objc_getClass("PSSpecifier");
		SEL mk = sel_registerName("preferenceSpecifierNamed:target:set:get:detail:cell:edit:");
		SEL mkGrp = sel_registerName("groupSpecifierWithID:name:");
		if ((!has_5g || (dsds && (!has_sim_grp || !has_dds || !has_voice))) && psSpec != Nil && [psSpec respondsToSelector:mk]) {
			if (insertIdx == NSNotFound || insertIdx > arr.count) {
				insertIdx = arr.count > 2 ? 2 : arr.count;
			}
			NSMutableArray *toAdd = [NSMutableArray array];
			if (dsds && !has_dds) {
				id spec = ((id (*)(id, SEL, id, id, SEL, SEL, Class, long long, Class))objc_msgSend)(
				    psSpec, mk, HTEXT(@"蜂窝数据卡", @"Cellular Data SIM"), [HakiosDDSSwitcher shared], NULL,
				    @selector(currentDataSimValue:), Nil, 2 /* PSLinkListCell */, Nil);
				if (spec != nil) {
					if ([spec respondsToSelector:sel_registerName("setIdentifier:")]) {
						((void (*)(id, SEL, id))objc_msgSend)(spec, sel_registerName("setIdentifier:"), @"HAKIOS_DDS_PICKER");
					}
					if ([spec respondsToSelector:sel_registerName("setButtonAction:")]) {
						((void (*)(id, SEL, SEL))objc_msgSend)(spec, sel_registerName("setButtonAction:"),
						    @selector(openDataSimPickerFromSpecifier:));
					}
					if ([spec respondsToSelector:sel_registerName("setProperty:forKey:")]) {
						((void (*)(id, SEL, id, id))objc_msgSend)(spec, sel_registerName("setProperty:forKey:"), self, @"hakiosHost");
						((void (*)(id, SEL, id, id))objc_msgSend)(spec, sel_registerName("setProperty:forKey:"), @YES, @"enabled");
					}
					[toAdd addObject:spec];
				}
			}
			if (dsds && !has_voice) {
				id vspec = ((id (*)(id, SEL, id, id, SEL, SEL, Class, long long, Class))objc_msgSend)(
				    psSpec, mk, HTEXT(@"默认语音号码", @"Default Voice Number"), [HakiosDDSSwitcher shared], NULL,
				    @selector(currentVoiceSimValue:), Nil, 2 /* PSLinkListCell */, Nil);
				if (vspec != nil) {
					if ([vspec respondsToSelector:sel_registerName("setIdentifier:")]) {
						((void (*)(id, SEL, id))objc_msgSend)(vspec, sel_registerName("setIdentifier:"), @"HAKIOS_VOICE_PICKER");
					}
					if ([vspec respondsToSelector:sel_registerName("setButtonAction:")]) {
						((void (*)(id, SEL, SEL))objc_msgSend)(vspec, sel_registerName("setButtonAction:"),
						    @selector(openVoiceSimPickerFromSpecifier:));
					}
					if ([vspec respondsToSelector:sel_registerName("setProperty:forKey:")]) {
						((void (*)(id, SEL, id, id))objc_msgSend)(vspec, sel_registerName("setProperty:forKey:"), self, @"hakiosHost");
						((void (*)(id, SEL, id, id))objc_msgSend)(vspec, sel_registerName("setProperty:forKey:"), @YES, @"enabled");
					}
					[toAdd addObject:vspec];
				}
			}
			if (!has_5g) {
				id mspec = ((id (*)(id, SEL, id, id, SEL, SEL, Class, long long, Class))objc_msgSend)(
				    psSpec, mk, HTEXT(@"语音与数据", @"Voice & Data"), [HakiosDDSSwitcher shared], NULL,
				    @selector(current5GModeValue:), Nil, 2 /* PSLinkListCell */, Nil);
				if (mspec != nil) {
					if ([mspec respondsToSelector:sel_registerName("setIdentifier:")]) {
						((void (*)(id, SEL, id))objc_msgSend)(mspec, sel_registerName("setIdentifier:"), @"HAKIOS_5G_MODE_PICKER");
					}
					if ([mspec respondsToSelector:sel_registerName("setButtonAction:")]) {
						((void (*)(id, SEL, SEL))objc_msgSend)(mspec, sel_registerName("setButtonAction:"),
						    @selector(open5GModePickerFromSpecifier:));
					}
					if ([mspec respondsToSelector:sel_registerName("setProperty:forKey:")]) {
						((void (*)(id, SEL, id, id))objc_msgSend)(mspec, sel_registerName("setProperty:forKey:"), self, @"hakiosHost");
						((void (*)(id, SEL, id, id))objc_msgSend)(mspec, sel_registerName("setProperty:forKey:"), @YES, @"enabled");
					}
					[toAdd addObject:mspec];
				}
			}
			NSMutableArray *mut = [r isKindOfClass:[NSMutableArray class]] ? (NSMutableArray *)r : [NSMutableArray arrayWithArray:arr];
			if (toAdd.count > 0) {
				NSUInteger pos = insertIdx;
				for (id sp in toAdd) {
					[mut insertObject:sp atIndex:pos++];
					if (simInsertIdx != NSNotFound && simInsertIdx >= insertIdx) simInsertIdx++;
				}
			}
			if (dsds && !has_sim_grp) {
				NSMutableArray *simSpecs = [NSMutableArray array];
				id grp = [psSpec respondsToSelector:mkGrp] ?
				    ((id (*)(id, SEL, id, id))objc_msgSend)(psSpec, mkGrp, @"HAKIOS_SIM_LINES_GROUP", HTEXT(@"SIM 卡与本机号码", @"SIMs & Numbers")) : nil;
				if (grp != nil) [simSpecs addObject:grp];
				id s1 = ((id (*)(id, SEL, id, id, SEL, SEL, Class, long long, Class))objc_msgSend)(
				    psSpec, mk, sim_slot_display_name(1), [HakiosDDSSwitcher shared], NULL,
				    @selector(currentSim1LineValue:), Nil, 2 /* PSLinkListCell */, Nil);
				if (s1 != nil) {
					if ([s1 respondsToSelector:sel_registerName("setIdentifier:")]) {
						((void (*)(id, SEL, id))objc_msgSend)(s1, sel_registerName("setIdentifier:"), @"HAKIOS_SIM1_LINE");
					}
					if ([s1 respondsToSelector:sel_registerName("setButtonAction:")]) {
						((void (*)(id, SEL, SEL))objc_msgSend)(s1, sel_registerName("setButtonAction:"),
						    @selector(openSim1PhoneEditorFromSpecifier:));
					}
					if ([s1 respondsToSelector:sel_registerName("setProperty:forKey:")]) {
						((void (*)(id, SEL, id, id))objc_msgSend)(s1, sel_registerName("setProperty:forKey:"), self, @"hakiosHost");
						((void (*)(id, SEL, id, id))objc_msgSend)(s1, sel_registerName("setProperty:forKey:"), @YES, @"enabled");
					}
					[simSpecs addObject:s1];
				}
				if (dsds) {
					id s2 = ((id (*)(id, SEL, id, id, SEL, SEL, Class, long long, Class))objc_msgSend)(
					    psSpec, mk, sim_slot_display_name(2), [HakiosDDSSwitcher shared], NULL,
					    @selector(currentSim2LineValue:), Nil, 2 /* PSLinkListCell */, Nil);
					if (s2 != nil) {
						if ([s2 respondsToSelector:sel_registerName("setIdentifier:")]) {
							((void (*)(id, SEL, id))objc_msgSend)(s2, sel_registerName("setIdentifier:"), @"HAKIOS_SIM2_LINE");
						}
						if ([s2 respondsToSelector:sel_registerName("setButtonAction:")]) {
							((void (*)(id, SEL, SEL))objc_msgSend)(s2, sel_registerName("setButtonAction:"),
							    @selector(openSim2PhoneEditorFromSpecifier:));
						}
						if ([s2 respondsToSelector:sel_registerName("setProperty:forKey:")]) {
							((void (*)(id, SEL, id, id))objc_msgSend)(s2, sel_registerName("setProperty:forKey:"), self, @"hakiosHost");
							((void (*)(id, SEL, id, id))objc_msgSend)(s2, sel_registerName("setProperty:forKey:"), @YES, @"enabled");
						}
						[simSpecs addObject:s2];
					}
				}
				NSUInteger spos = (simInsertIdx != NSNotFound && simInsertIdx <= mut.count) ?
				    simInsertIdx : (insertIdx + toAdd.count);
				for (id sp in simSpecs) {
					[mut insertObject:sp atIndex:spos++];
				}
			}
			if (dsds && myNumberIdx >= 0) {
				NSInteger delIdx = -1;
				for (NSInteger j = 0; j < (NSInteger)mut.count; j++) {
					id sp = mut[(NSUInteger)j];
					id ident = [sp respondsToSelector:@selector(identifier)] ? [sp performSelector:@selector(identifier)] : nil;
					NSString *sname = [sp respondsToSelector:@selector(name)] ? [sp performSelector:@selector(name)] : nil;
					if ([ident isEqual:@"MY_NUMBER"] || ([sname isKindOfClass:[NSString class]] &&
					    ([sname isEqualToString:@"本机号码"] || [sname isEqualToString:@"My Number"]))) {
						delIdx = j;
						break;
					}
				}
				if (delIdx >= 0) {
					[mut removeObjectAtIndex:(NSUInteger)delIdx];
					if (delIdx > 0) {
						id prevSp = mut[(NSUInteger)(delIdx - 1)];
						long long cellType = [prevSp respondsToSelector:@selector(cellType)] ?
						    ((long long (*)(id, SEL))objc_msgSend)(prevSp, @selector(cellType)) : -1;
						if (cellType == 0) {
							[mut removeObjectAtIndex:(NSUInteger)(delIdx - 1)];
						}
					}
				}
			}
			if (mut != r) {
				Ivar iv = class_getInstanceVariable([self class], "_specifiers");
				if (iv != NULL) {
					id prev = object_getIvar(self, iv);
					[mut retain];
					object_setIvar(self, iv, mut);
					[prev release];
				}
				r = mut;
			}
		}
	}
	return r;
}

static id
w_obj_arg(id self, SEL _cmd, id arg)
{
	struct watch *w = find_watch(self, _cmd);
	id r = w ? ((id (*)(id, SEL, id))w->orig)(self, _cmd, arg) : nil;
	if (w) {
		NSString *d = describe(r);
		if (should_say(w, d.hash)) say("-[%s %s] -> %.300s (call %d)", w->cls, w->sel, d.UTF8String, w->calls);
	}
	return r;
}

static void
hook_watches(void)
{
	static const char *const want[] = { [K_BOOL] = "B16@0:8", [K_OBJ] = "@16@0:8", [K_OBJ_ARG] = "@24@0:8@16" };
	static const IMP mine[] = { [K_BOOL] = (IMP)w_bool, [K_OBJ] = (IMP)w_obj, [K_OBJ_ARG] = (IMP)w_obj_arg };

	for (unsigned i = 0; i < NWATCH; i++) {
		struct watch *w = &watches[i];
		Class cls;

		if (w->done || (cls = objc_getClass(w->cls)) == Nil) continue;
		w->done = YES;
		/* only a method the class itself has (not inherited): the hook goes on the class that defines it */
		SEL sel = sel_registerName(w->sel);
		Method m = NULL;
		unsigned count = 0;
		Method *list = class_copyMethodList(cls, &count);
		for (unsigned k = 0; k < count; k++) {
			if (sel_isEqual(method_getName(list[k]), sel)) m = list[k];
		}
		free(list);
		if (m == NULL) {
			say("watch -[%s %s] missing", w->cls, w->sel);
		} else if (strcmp(method_getTypeEncoding(m) ?: "", want[w->kind]) != 0) {
			say("watch -[%s %s] is %s: left alone", w->cls, w->sel, method_getTypeEncoding(m) ?: "?");
		} else {
			MSHookMessageEx(cls, sel, mine[w->kind], &w->orig);
		}
	}
}

/* ---- 1.2: a stand-in for CommCenter inside CoreTelephonyClient ----
 *
 * Every request CoreTelephonyClient makes goes through an NSXPC proxy to CommCenter, which does not run here, so
 * each one ends in its error handler and the panes see no SIM. The proxy getters below are wrapped: requests we can
 * answer are answered here (a subscription in slot 1), every other one goes on to the real proxy as before and is
 * logged once -- the list of what the panes ask for. */

static id the_context;       /* CTXPCServiceSubscriptionContext, slot 1 */
static id the_info;          /* CTXPCServiceSubscriptionInfo holding it */
static NSMutableSet *ct_seen;

/* Every method (instance and class) of cls with its types, and its instance variables. */
static void
list_methods(Class cls, const char *unused)
{
	for (int meta = 0; meta < 2; meta++) {
		unsigned count = 0;
		Method *methods = class_copyMethodList(meta ? object_getClass(cls) : cls, &count);

		for (unsigned i = 0; i < count; i++) {
			say("%c[%s %s] %s", meta ? '+' : '-', class_getName(cls), sel_getName(method_getName(methods[i])),
			    method_getTypeEncoding(methods[i]) ?: "?");
		}
		free(methods);
	}
	unsigned nivars = 0;
	Ivar *ivars = class_copyIvarList(cls, &nivars);
	for (unsigned i = 0; i < nivars; i++) {
		say("  ivar %s.%s %s", class_getName(cls), ivar_getName(ivars[i]), ivar_getTypeEncoding(ivars[i]) ?: "?");
	}
	free(ivars);
}

/* list_methods() for classes that only show up later (CoreTelephony's), once each */
static void
list_once(const char *name)
{
	static NSMutableSet *done;
	Class cls = objc_getClass(name);

	if (done == nil) done = [[NSMutableSet alloc] init];
	if (cls == Nil || [done containsObject:@(name)]) return;
	[done addObject:@(name)];
	say("== %s (superclass %s)", name, class_getName(class_getSuperclass(cls)));
	list_methods(cls, NULL);
}

static void
kvc_try(id obj, NSString *key, id value)
{
	@try {
		[obj setValue:value forKey:key];
		say("  %s.%s set", object_getClassName(obj), key.UTF8String);
	} @catch (NSException *e) {
		say("  %s.%s: %s", object_getClassName(obj), key.UTF8String, e.name.UTF8String);
	}
}

/*
 * (12-01, all54) -[CoreTelephonyClient getActiveContexts:] answered too: Settings asks it at launch, it went to CommCenter
 * (not running) and ended in error 4099 -- Settings then knew of no active SIM, and the next refresh of its main list drew
 * Cellular and Personal Hotspot disabled (dimmed, not tappable) until Settings was started again. The answer: a CTXPCContexts
 * with our one subscription (CTXPCContextInfo: the context's UUID, slot 1), preferred for voice and data. Each property is
 * set only when its instance variable's type is the one given (an NSUUID, the info, an array), else left out and logged.
 */
static id the_active;        /* CTXPCContexts */

static void
set_typed(id obj, const char *ivar_name, NSString *key, id value)
{
	Ivar iv = class_getInstanceVariable(object_getClass(obj), ivar_name);
	const char *type = iv != NULL ? ivar_getTypeEncoding(iv) : NULL;
	const char *want = [value isKindOfClass:[NSUUID class]] ? "NSUUID" : [value isKindOfClass:[NSArray class]] ? "NSArray" :
	    object_getClassName(value);

	if (type == NULL || strstr(type, want) == NULL) {
		say("  %s.%s is %s, not %s: left out", object_getClassName(obj), ivar_name, type ?: "missing", want);
		return;
	}
	kvc_try(obj, key, value);
}

static void
make_active_contexts(void)
{
	Class cx = objc_getClass("CTXPCContexts"), ci = objc_getClass("CTXPCContextInfo");
	SEL init3 = sel_registerName("initWithUUID:andAccountID:andSlot:");

	if (the_active != nil || cx == Nil || ci == Nil || the_context == nil) return;
	list_once("CTXPCContexts");
	list_once("CTXPCContextInfo");
	id uuid = [the_context respondsToSelector:@selector(uuid)] ? [the_context performSelector:@selector(uuid)] : nil;
	if (![uuid isKindOfClass:[NSUUID class]] || ![ci instancesRespondToSelector:init3]) {
		say("active contexts: no UUID or no initializer: not answered");
		return;
	}
	id info = ((id (*)(id, SEL, id, id, long))objc_msgSend)([ci alloc], init3, uuid, @"hakios-sim-1", 1);
	if (info == nil) return;
	if ([info respondsToSelector:@selector(setLabelID:)]) kvc_try(info, @"labelID", @"hakios-sim-1");
	if ([info respondsToSelector:@selector(setLabel:)]) kvc_try(info, @"label", HTEXT(@"主号", @"Primary"));
	NSMutableArray *subs = [NSMutableArray arrayWithObject:info];
	the_active = [[cx alloc] init];
	set_typed(the_active, "_subscriptions", @"subscriptions", subs);
	set_typed(the_active, "_existingUserSubscriptions", @"existingUserSubscriptions", subs);
	set_typed(the_active, "_voicePreferred", @"voicePreferred", uuid);
	set_typed(the_active, "_dataPreferred", @"dataPreferred", uuid);
	say("active contexts: %.300s", [[the_active description] stringByReplacingOccurrencesOfString:@"\n" withString:@" "].UTF8String);
}

static void
make_subscription(void)
{
	Class ctx_cls = objc_getClass("CTXPCServiceSubscriptionContext");
	Class info_cls = objc_getClass("CTXPCServiceSubscriptionInfo");

	if (the_info != nil || ctx_cls == Nil || info_cls == Nil) return;
	list_once("CTXPCServiceSubscriptionContext");
	list_once("CTXPCServiceSubscriptionInfo");
	if (![ctx_cls respondsToSelector:@selector(contextWithSlot:)]) {
		say("no +contextWithSlot:");
		return;
	}
	the_context = [((id (*)(id, SEL, long))objc_msgSend)(ctx_cls, @selector(contextWithSlot:), 1) retain];
	/* 1.3: a SIM that is there and good (1.2's said isSimPresent=NO: the pane then showed "no SIM", 0 rows) */
	if ([the_context respondsToSelector:@selector(setIsSimPresent:)]) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(the_context, @selector(setIsSimPresent:), YES);
	}
	if ([the_context respondsToSelector:@selector(setIsSimGood:)]) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(the_context, @selector(setIsSimGood:), YES);
	}
	if ([the_context respondsToSelector:@selector(setLabelID:)]) kvc_try(the_context, @"labelID", @"hakios-sim-1");
	if ([the_context respondsToSelector:@selector(setUserDataPreferred:)]) kvc_try(the_context, @"userDataPreferred", @YES);
	if ([the_context respondsToSelector:@selector(setUserDefaultVoice:)]) kvc_try(the_context, @"userDefaultVoice", @YES);
	if ([the_context respondsToSelector:@selector(setLabel:)]) kvc_try(the_context, @"label", HTEXT(@"主号", @"Primary"));
	NSMutableArray *all_ctx = [NSMutableArray arrayWithObject:the_context];
	the_info = [[info_cls alloc] init];
	kvc_try(the_info, @"subscriptions", all_ctx);
	kvc_try(the_info, @"subscriptionsInUse", all_ctx);
	kvc_try(the_info, @"subscriptionsValid", all_ctx);
	say("subscription: %.300s", [[the_info description] stringByReplacingOccurrencesOfString:@"\n" withString:@" "].UTF8String);
	make_active_contexts();
}

/*
 * (2026-12-15) Settings > General > About's "Carrier Lock" row: -[CoreTelephonyClient getActivationPolicyState:] answered
 * with a CTActivationPolicyState whose carrierLock is CTActivationPolicyCarrierUnlocked ("No SIM restrictions" on an
 * iPhone). The enum's number is not known here: each of 0..3 tried, kept the one the object's own description calls
 * ...CarrierUnlocked. nil (not answered) when none does.
 */
static id
make_policy_state(void)
{
	static id state;
	static BOOL tried;
	Class cls = objc_getClass("CTActivationPolicyState");

	if (tried || cls == Nil) {
		return state;
	}
	tried = YES;
	for (long v = 0; v < 4 && state == nil; v++) {
		id o = [[cls alloc] init];

		@try {
			[o setValue:@(v) forKey:@"carrierLock"];
		} @catch (NSException *e) {
			say("About: CTActivationPolicyState.carrierLock: %s", e.name.UTF8String);
			[o release];
			break;
		}
		NSString *d = [[o description] stringByReplacingOccurrencesOfString:@"\n" withString:@" "];
		if ([d rangeOfString:@"CarrierUnlocked"].location != NSNotFound) {
			say("About: Carrier Lock answered with carrierLock %ld: %.200s", v, d.UTF8String);
			state = o;
		} else {
			[o release];
		}
	}
	if (state == nil) {
		say("About: no carrierLock value reads as unlocked: Carrier Lock not answered");
	}
	return state;
}

static NSString *about_carrier_name_for_slot(int slot);       /* (at the end: the carrier bundle's name, or the modem's network) */

/* (2026-12-15) a kern.hakios string (the IMEI, ICCID and EID: readable by Settings only), nil when empty or refused */
static NSString *
kernel_string(const char *name)
{
	char buf[256] = "";
	size_t n = sizeof(buf) - 1;

	if (sysctlbyname(name, buf, &n, NULL, 0) != 0 || buf[0] == 0) {
		return nil;
	}
	buf[sizeof(buf) - 1] = 0;
	return [NSString stringWithUTF8String:buf];
}

/*
 * (2026-12-15) the instance variables of obj set by what their names say: IMEI, ICCID, the EID (Apple's CSN), the carrier's
 * name, the modem firmware, the slot (1). Strings only into string variables, numbers into number ones. How many were set.
 */
static unsigned
fill_by_names_slot(id obj, unsigned slot, NSString *imei, NSString *iccid, NSString *eid, NSString *fw)
{
	unsigned count = 0, set = 0;
	Ivar *ivars = class_copyIvarList(object_getClass(obj), &count);

	for (unsigned i = 0; i < count; i++) {
		const char *raw = ivar_getName(ivars[i]), *type = ivar_getTypeEncoding(ivars[i]) ?: "";
		NSString *key = [@(raw) hasPrefix:@"_"] ? [@(raw) substringFromIndex:1] : @(raw);
		NSString *low = key.lowercaseString;
		id value = nil;

		if (strncmp(type, "@\"NSString\"", 11) == 0) {
			if ([low isEqualToString:@"imei"]) value = imei;
			else if ([low isEqualToString:@"iccid"] || [low isEqualToString:@"effectiveiccid"]) value = iccid;
			else if ([low isEqualToString:@"csn"] || [low isEqualToString:@"displaycsn"] || [low isEqualToString:@"eid"]) value = eid;
			else if ([low containsString:@"carriername"]) value = about_carrier_name_for_slot((int)slot);
			else if ([low containsString:@"firmware"]) value = fw;
		} else if (strchr("qQiIlL", type[0]) != NULL && type[1] == 0 && [low hasPrefix:@"slot"]) {
			value = @(slot);
		}
		if (value != nil) {
			@try {
				[obj setValue:value forKey:key];
				set++;
			} @catch (NSException *e) {
				say("About: %s.%s: %s", object_getClassName(obj), raw, e.name.UTF8String);
			}
		}
	}
	free(ivars);
	return set;
}

/*
 * (2026-12-15) About's "Available SIMs" (IMEI) and EID: -[CoreTelephonyClient sendRequest:completionHandler:] with a
 * CTXPCMobileEquipmentInfoRequest, answered with the request's response class holding a CTMobileEquipmentInfoList of one
 * CTMobileEquipmentInfo (slot 1). The classes are looked up by name; answered only when all of it could be made (nil: not).
 */
static id
make_equipment_response(void)
{
	static BOOL listed;
	Class infoC = objc_getClass("CTMobileEquipmentInfo"), listC = objc_getClass("CTMobileEquipmentInfoList");
	Class respC = Nil;
	NSString *imei = kernel_string("kern.hakios.cellular_imei"), *iccid = kernel_string("kern.hakios.cellular_iccid");
	NSString *imei2 = kernel_string("kern.hakios.cellular_imei2"), *iccid2 = kernel_string("kern.hakios.cellular_iccid2");
	NSString *eid = kernel_string("kern.hakios.cellular_eid"), *fw = kernel_string("kern.hakios.cellular_fw");

	if (!listed) {
		listed = YES;
		say("About: kernel values: IMEI %s, ICCID %s, IMEI2 %s, ICCID2 %s, EID %s, firmware %s", imei ? "known" : "NONE",
		    iccid ? "known" : "NONE", imei2 ? "known" : "NONE", iccid2 ? "known" : "NONE", eid ? "known" : "NONE", fw ? "known" : "NONE");
	}
	respC = objc_getClass("CTXPCMobileEquipmentInfoResponse");
	if (infoC == Nil || listC == Nil || imei == nil) {
		return nil;
	}
	id info = [[[infoC alloc] init] autorelease];
	unsigned set = fill_by_names_slot(info, 1, imei, iccid, eid, fw);
	id list = [[[listC alloc] init] autorelease];
	NSMutableArray *lines = [NSMutableArray arrayWithObject:info];
	BOOL dual = sim2_active() || iccid2 != nil;

	/* slot 2: its own IMEI, and when SIM 2 is active, its own ICCID and firmware */
	if (imei2 != nil) {
		id info2 = [[[infoC alloc] init] autorelease];

		fill_by_names_slot(info2, 2, imei2, iccid2, nil, dual ? fw : nil);
		@try {
			[info2 setValue:@2 forKey:@"slotId"];
			[lines addObject:info2];
		} @catch (NSException *e) {
			say("About: line 2 slotId: %s", e.name.UTF8String);
		}
	}
	@try {
		[list setValue:lines forKey:@"meInfoList"];
	} @catch (NSException *e) {
		say("About: CTMobileEquipmentInfoList.meInfoList: %s", e.name.UTF8String);
		return nil;
	}
	if (respC == Nil) {
		static int told;
		if (told++ == 0) say("About: no CTXPCMobileEquipmentInfoResponse: not answered (%u values set in the info)", set);
		return nil;
	}
	SEL init_list = sel_registerName("initWithEquipmentInfoList:");
	id resp = nil;
	BOOL placed = NO;

	if ([respC instancesRespondToSelector:init_list]) {
		@try {
			resp = [((id (*)(id, SEL, id))objc_msgSend)([respC alloc], init_list, list) autorelease];
			placed = resp != nil && [resp respondsToSelector:sel_registerName("infoList")] &&
			    ((id (*)(id, SEL))objc_msgSend)(resp, sel_registerName("infoList")) == list;
		} @catch (NSException *e) {
			say("About: -[%s initWithEquipmentInfoList:]: %s", class_getName(respC), e.name.UTF8String);
		}
	}
	static int said;
	if (said++ == 0) say("About: equipment info %s (%u values in line 1, %lu line(s))", placed ? "ANSWERED here" : "NOT answered", set,
	    (unsigned long)lines.count);
	return placed ? resp : nil;
}

static BOOL is_slot2_ctx(id context);

@interface HakiosFakeCommCenter : NSProxy {
@public
	id real;
	BOOL sync;           /* from a synchronous proxy getter: the caller waits for the completion inline */
}
@end

@implementation HakiosFakeCommCenter

- (NSMethodSignature *)methodSignatureForSelector:(SEL)sel
{
	return [real methodSignatureForSelector:sel];
}

/* the last argument is a completion block taking (value, NSError *): call it with (value, nil) */
static BOOL
answer_with(NSInvocation *inv, id value, BOOL sync)
{
	NSMethodSignature *sig = inv.methodSignature;
	NSUInteger last = sig.numberOfArguments - 1;

	if (value == nil || last < 2 || strncmp([sig getArgumentTypeAtIndex:last], "@?", 2) != 0) {
		return NO;
	}
	void (^done)(id, id) = nil;
	[inv getArgument:&done atIndex:(NSInteger)last];
	if (done == nil) {
		return YES;
	}
	if (sync) {
		done(value, nil);
	} else {
		void (^later)(id, id) = [done copy];
		id kept = [value retain];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			later(kept, nil);
			[later release];
			[kept release];
		});
	}
	return YES;
}

static BOOL the_dual_built;
static int the_dds_built = -1;
static int the_voice_built = -1;

static void
refresh_subscription_state(void)
{
	BOOL dual = sim2_active();
	int dds = (dual && kernel_dds() == 2) ? 2 : 1;
	int vsim = (dual && kernel_voice_sim() == 2) ? 2 : 1;

	if (the_context == nil) return;
	if (the_dual_built == dual && the_dds_built == dds && the_voice_built == vsim && the_info != nil && the_active != nil) {
		return;
	}
	if ([the_context respondsToSelector:@selector(setUserDataPreferred:)]) {
		kvc_try(the_context, @"userDataPreferred", @(dds == 1));
	}
	if ([the_context respondsToSelector:@selector(setUserDefaultVoice:)]) {
		kvc_try(the_context, @"userDefaultVoice", @(vsim == 1));
	}
	id ctx2 = dual ? second_context() : nil;
	if (ctx2 != nil && [ctx2 respondsToSelector:@selector(setUserDataPreferred:)]) {
		kvc_try(ctx2, @"userDataPreferred", @(dds == 2));
	}
	if (ctx2 != nil && [ctx2 respondsToSelector:@selector(setUserDefaultVoice:)]) {
		kvc_try(ctx2, @"userDefaultVoice", @(vsim == 2));
	}
	the_dual_built = dual;
	the_dds_built = dds;
	the_voice_built = vsim;
	NSMutableArray *all_ctx = [NSMutableArray arrayWithObject:the_context];
	if (ctx2 != nil) [all_ctx addObject:ctx2];
	if (the_info != nil) {
		kvc_try(the_info, @"subscriptions", all_ctx);
		kvc_try(the_info, @"subscriptionsInUse", all_ctx);
		kvc_try(the_info, @"subscriptionsValid", all_ctx);
	}
	Class cx = objc_getClass("CTXPCContexts"), ci = objc_getClass("CTXPCContextInfo");
	SEL init3 = sel_registerName("initWithUUID:andAccountID:andSlot:");
	if (cx != Nil && ci != Nil && [ci instancesRespondToSelector:init3]) {
		id uuid1 = [the_context respondsToSelector:@selector(uuid)] ? [the_context performSelector:@selector(uuid)] : nil;
		id uuid2 = (ctx2 != nil && [ctx2 respondsToSelector:@selector(uuid)]) ? [ctx2 performSelector:@selector(uuid)] : nil;
		if ([uuid1 isKindOfClass:[NSUUID class]]) {
			id info1 = [((id (*)(id, SEL, id, id, long))objc_msgSend)([ci alloc], init3, uuid1, @"hakios-sim-1", 1) autorelease];
			if (info1 != nil) {
				if ([info1 respondsToSelector:@selector(setLabelID:)]) kvc_try(info1, @"labelID", @"hakios-sim-1");
				if ([info1 respondsToSelector:@selector(setLabel:)]) kvc_try(info1, @"label", HTEXT(@"主号", @"Primary"));
				NSMutableArray *subs = [NSMutableArray arrayWithObject:info1];
				if ([uuid2 isKindOfClass:[NSUUID class]]) {
					id info2 = [((id (*)(id, SEL, id, id, long))objc_msgSend)([ci alloc], init3, uuid2, @"hakios-sim-2", 2) autorelease];
					if (info2 != nil) {
						if ([info2 respondsToSelector:@selector(setLabelID:)]) kvc_try(info2, @"labelID", @"hakios-sim-2");
						if ([info2 respondsToSelector:@selector(setLabel:)]) kvc_try(info2, @"label", HTEXT(@"副号", @"Secondary"));
						[subs addObject:info2];
					}
				}
				id next_active = [[cx alloc] init];
				set_typed(next_active, "_subscriptions", @"subscriptions", subs);
				set_typed(next_active, "_existingUserSubscriptions", @"existingUserSubscriptions", subs);
				set_typed(next_active, "_voicePreferred", @"voicePreferred", (vsim == 2 && [uuid2 isKindOfClass:[NSUUID class]]) ? uuid2 : uuid1);
				set_typed(next_active, "_dataPreferred", @"dataPreferred", (dds == 2 && [uuid2 isKindOfClass:[NSUUID class]]) ? uuid2 : uuid1);
				[the_active release];
				the_active = next_active;
			}
		}
	}
}

static BOOL
answer_error_only(NSInvocation *inv, BOOL sync)
{
	NSMethodSignature *sig = inv.methodSignature;
	NSUInteger last = sig.numberOfArguments - 1;

	if (last < 2 || strncmp([sig getArgumentTypeAtIndex:last], "@?", 2) != 0) {
		return NO;
	}
	void (^done)(id) = nil;
	[inv getArgument:&done atIndex:(NSInteger)last];
	if (done == nil) {
		return YES;
	}
	if (sync) {
		done(nil);
	} else {
		void (^later)(id) = [done copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			later(nil);
			[later release];
		});
	}
	return YES;
}

- (void)forwardInvocation:(NSInvocation *)inv
{
	const char *name = sel_getName(inv.selector);
	BOOL answered = NO;

	make_subscription();
	refresh_subscription_state();
	if (strcmp(name, "getSubscriptionInfo:") == 0) {
		answered = answer_with(inv, the_info, sync);
	} else if (strcmp(name, "getCurrentDataSubscriptionContext:") == 0 ||
	    strcmp(name, "getPreferredDataSubscriptionContext:") == 0) {
		id dds_ctx = (sim2_active() && kernel_dds() == 2 && second_context() != nil) ? second_context() : the_context;
		answered = answer_with(inv, dds_ctx, sync);
	} else if (strcmp(name, "getActiveContexts:") == 0) {
		answered = the_active != nil && answer_with(inv, the_active, sync);
	} else if (strcmp(name, "getSIMStatus:completion:") == 0) {
		__unsafe_unretained id ctx = nil;
		if (inv.methodSignature.numberOfArguments > 2) [inv getArgument:&ctx atIndex:2];
		NSString *st = (ctx != nil && is_slot2_ctx(ctx) && !sim2_active()) ?
		    @"kCTSIMSupportSIMStatusNotInserted" : @"kCTSIMSupportSIMStatusReady";
		answered = answer_with(inv, st, sync);
	} else if (strstr(name, "setActiveUserDataSelection:") != NULL ||
	    strstr(name, "setPreferredDataSubscriptionContext:") != NULL ||
	    strstr(name, "setDataPreferred:") != NULL) {
		__unsafe_unretained id ctx = nil;
		if (inv.methodSignature.numberOfArguments > 2) [inv getArgument:&ctx atIndex:2];
		if (ctx == nil) {
			data_switch_set(NO, name);
		} else {
			int slot = is_slot2_ctx(ctx) ? 2 : 1;
			if (!data_switch_on()) data_switch_set(YES, name);
			kernel_dds_set(slot, name);
		}
		refresh_subscription_state();
		answered = answer_error_only(inv, sync);
	} else if (strcmp(name, "getActivationPolicyState:") == 0) {
		answered = answer_with(inv, make_policy_state(), sync);
	} else if (strcmp(name, "sendRequest:completionHandler:") == 0 && inv.methodSignature.numberOfArguments > 2) {
		/* (2026-12-15) About's EID: which request About sends (its class and contents), the first 12 */
		static int told;
		__unsafe_unretained id request = nil;

		[inv getArgument:&request atIndex:2];
		if (request != nil && strcmp(object_getClassName(request), "CTXPCMobileEquipmentInfoRequest") == 0) {
			answered = answer_with(inv, make_equipment_response(), sync);
		}
		if (told < 12 && !answered) {
			told++;
			say("CommCenter request %d: %s %.300s", told, request != nil ? object_getClassName(request) : "nil",
			    [[request description] stringByReplacingOccurrencesOfString:@"\n" withString:@" "].UTF8String ?: "");
		}
	}
	@synchronized (ct_seen) {
		NSString *key = @(name);
		if (![ct_seen containsObject:key]) {
			[ct_seen addObject:key];
			say("CommCenter asked %s (%s)%s", name, inv.methodSignature ? "signature" : "?", answered ? ": ANSWERED here" : "");
		}
	}
	if (!answered) {
		[inv invokeWithTarget:real];
	}
}

- (BOOL)respondsToSelector:(SEL)sel
{
	return [real respondsToSelector:sel];
}

- (void)dealloc
{
	[real release];
	[super dealloc];
}

@end

static id
wrap_proxy(id proxy, BOOL sync)
{
	if (proxy == nil) return nil;
	HakiosFakeCommCenter *f = [HakiosFakeCommCenter alloc];
	f->real = [proxy retain];
	f->sync = sync;
	return [f autorelease];
}

/*
 * (12-01) the error handlers of CommCenter's proxies, logged: a request not answered above goes to CommCenter, which does
 * not run here, and ends in the caller's error handler -- the suspect for the rows going grey in a Settings open a while.
 * The first 5 errors, then each one whose domain/code differs from the one before, then every 100th.
 */
static void
ct_error_seen(NSError *e)
{
	static int count;
	static NSInteger last_code;
	static NSUInteger last_domain;
	int n;
	BOOL changed;

	@synchronized ([NSObject class]) {
		n = ++count;
		changed = e.code != last_code || e.domain.hash != last_domain;
		last_code = e.code;
		last_domain = e.domain.hash;
	}
	if (n <= 5 || changed || n % 100 == 0) {
		say("CommCenter error #%d: %s %ld %.160s", n, e.domain.UTF8String ?: "?", (long)e.code,
		    [e.localizedDescription stringByReplacingOccurrencesOfString:@"\n" withString:@" "].UTF8String ?: "");
	}
}

static id
wrap_handler(id handler)
{
	if (handler == nil) return nil;
	void (^theirs)(NSError *) = [handler copy];
	void (^mine)(NSError *) = [^(NSError *e) { ct_error_seen(e); theirs(e); } copy];
	[theirs release];       /* (the block copied above keeps it) */
	return [mine autorelease];
}

static id (*orig_proxy1)(id, SEL, id);
static id my_proxy1(id self, SEL _cmd, id handler) { return wrap_proxy(orig_proxy1(self, _cmd, wrap_handler(handler)), NO); }
static id (*orig_proxy2)(id, SEL, id);
static id my_proxy2(id self, SEL _cmd, id handler) { return wrap_proxy(orig_proxy2(self, _cmd, wrap_handler(handler)), YES); }
static id (*orig_proxy3)(id, SEL, id);
static id my_proxy3(id self, SEL _cmd, id handler) { return wrap_proxy(orig_proxy3(self, _cmd, wrap_handler(handler)), YES); }
static id (*orig_proxy4)(id, SEL, id, id);
static id my_proxy4(id self, SEL _cmd, id queue, id handler) { return wrap_proxy(orig_proxy4(self, _cmd, queue, wrap_handler(handler)), NO); }

static BOOL done_ct;

static void
hook_ct(Class cls)
{
	hook_one(cls, "proxyWithErrorHandler:", "@24@0:8@?16", (IMP)my_proxy1, (IMP *)&orig_proxy1);
	hook_one(cls, "synchronousProxyWithErrorHandler:", "@24@0:8@?16", (IMP)my_proxy2, (IMP *)&orig_proxy2);
	hook_one(cls, "proxyWithErrorHandler_sync:", "@24@0:8@?16", (IMP)my_proxy3, (IMP *)&orig_proxy3);
	hook_one(cls, "proxyWithQueue:errorHandler:", "@32@0:8@16@?24", (IMP)my_proxy4, (IMP *)&orig_proxy4);
}

static BOOL done_tether, done_usage, done_cache, done_list, done_spec, done_detail, done_pref;

/*
 * (12-01, iOS 27) the rows' state. 27 has no PSUIPrefsListController (the 16.5 hooks above never attach), and the Cellular /
 * Personal Hotspot rows went grey at random in a Settings open a while -- right at launch, grey after the main list was
 * rebuilt (seen when a follow-up arrived). Preferences.framework's helpers for those rows ask MobileGestalt, which says this
 * phone has neither: +[PSCellularDataSettingsDetail deviceSupportsCellularData], +[PSHotspotModeSettingsDetail
 * deviceSupportsPersonalHotspot] -> YES here; +[PSCellularDataSettingsDetail isEnabled] -> the kernel's data session (as the
 * Cellular Data switch). Each answer logged when it changes.
 */
static BOOL
my_supports(id self, SEL _cmd)
{
	static int told;
	if (told++ < 4) say("+[%s %s] -> YES (ours)", class_getName(self), sel_getName(_cmd));
	return YES;
}

/*
 * (12-01, all53) the helpers above were never even called while the rows went grey. So the greying itself is caught: a row
 * is disabled by its specifier's "enabled" property (-[PSSpecifier setProperty:forKey:]) or its cell's -setCellEnabled:.
 * For the rows CELLULAR and PERSONAL_HOTSPOT only (both work on this phone: mobile data and the kernel's hotspot), a NO is
 * turned into YES, and each such attempt is logged with the caller's stack (image + offset, for work/syms27.txt).
 */
static BOOL
ours_row(id specifier)
{
	id ident = [specifier respondsToSelector:@selector(identifier)] ? [specifier performSelector:@selector(identifier)] : nil;
	return [ident isKindOfClass:[NSString class]] &&
	    ([ident isEqualToString:@"CELLULAR"] || [ident isEqualToString:@"PERSONAL_HOTSPOT"]);
}

static void
say_stack(const char *what, id specifier)
{
	static int told;
	if (told++ >= 12) return;
	id ident = [specifier performSelector:@selector(identifier)];
	say("%s for %s: turned into YES; called from:", what, [ident UTF8String]);
	NSArray *frames = [NSThread callStackSymbols];
	for (NSUInteger i = 2; i < frames.count && i < 16; i++) {
		say("   %s", [[frames objectAtIndex:i] UTF8String]);
	}
}

static void (*orig_set_property)(id, SEL, id, id);

static void
my_set_property(id self, SEL _cmd, id value, id key)
{
	if ([key isKindOfClass:[NSString class]] && [(NSString *)key length] == 7 && [key isEqualToString:@"enabled"] &&
	    [value respondsToSelector:@selector(boolValue)] && ![value boolValue] && ours_row(self)) {
		say_stack("specifier enabled=NO", self);
		value = [NSNumber numberWithBool:YES];
	}
	orig_set_property(self, _cmd, value, key);
}

static void (*orig_cell_enabled)(id, SEL, BOOL);
static void
my_cell_enabled(id self, SEL _cmd, BOOL enabled)
{
	if (!enabled) {
		id spec = [self respondsToSelector:@selector(specifier)] ? [self performSelector:@selector(specifier)] : nil;
		if (spec != nil && ours_row(spec)) {
			say_stack("cell setCellEnabled:NO", spec);
			enabled = YES;
		}
	}
	orig_cell_enabled(self, _cmd, enabled);
}

/*
 * (12-01, all55) a watcher of the rows themselves: they still went dim (not tappable) with Settings open the whole time,
 * and none of the hooks above saw it. Every 3 s, on the main thread, the cells on screen whose text says Cellular or
 * Personal Hotspot are described -- the cell's class, userInteractionEnabled, alpha, its labels' enabled, and its
 * specifier's class, identifier and properties -- and the description is logged whenever it changes.
 */
/* (all57) the first label under V whose text is Cellular or Personal Hotspot: 27's list cells keep their text in a content
 * configuration's own label views, not in textLabel (all56's watcher found no row at all) */
static UILabel *
row_label(UIView *v, int depth)
{
	if (depth > 12) return nil;
	if ([v isKindOfClass:[UILabel class]]) {
		NSString *t = ((UILabel *)v).text;
		if ([t isEqualToString:@"Cellular"] || [t isEqualToString:@"Mobile Service"] || [t isEqualToString:@"Mobile Data"] || [t isEqualToString:@"Personal Hotspot"]) return (UILabel *)v;
	}
	for (UIView *s in v.subviews) {
		UILabel *l = row_label(s, depth + 1);
		if (l != nil) return l;
	}
	return nil;
}

static void
find_rows(UIView *v, NSMutableArray *out, int depth)
{
	if (depth > 40) return;
	if (([v isKindOfClass:[UITableViewCell class]] || [v isKindOfClass:[UICollectionViewCell class]]) && row_label(v, 0) != nil) {
		[out addObject:v];
		return;
	}
	for (UIView *s in v.subviews) find_rows(s, out, depth + 1);
}

static NSString *
short_props(id spec)
{
	if (![spec respondsToSelector:@selector(properties)]) return @"-";
	NSDictionary *p = [spec performSelector:@selector(properties)];
	if (![p isKindOfClass:[NSDictionary class]]) return @"-";
	NSMutableArray *parts = [NSMutableArray array];
	for (id k in [[p allKeys] sortedArrayUsingSelector:@selector(compare:)]) {
		id v = [p objectForKey:k];
		NSString *d = [v isKindOfClass:[NSString class]] || [v isKindOfClass:[NSNumber class]] ? [v description] :
		    NSStringFromClass([v class]);
		[parts addObject:[NSString stringWithFormat:@"%@=%@", k, d.length > 40 ? [d substringToIndex:40] : d]];
	}
	return [parts componentsJoinedByString:@" "];
}

static void
watch_rows(void)
{
	static NSMutableDictionary *last;
	if (last == nil) last = [[NSMutableDictionary alloc] init];
	NSMutableArray *rows = [NSMutableArray array];
	/* (12-09) a scene app's windows are its scenes' ([UIApplication windows] is empty in Settings 27: nothing was ever seen) */
	NSMutableArray *windows = [NSMutableArray array];
	for (UIScene *scene in [UIApplication sharedApplication].connectedScenes) {
		if ([scene isKindOfClass:[UIWindowScene class]]) [windows addObjectsFromArray:((UIWindowScene *)scene).windows];
	}
	if (windows.count == 0) [windows addObjectsFromArray:[UIApplication sharedApplication].windows];
	for (UIWindow *w in windows) find_rows(w, rows, 0);
	static int saidRows;
	static NSUInteger lastOurs = (NSUInteger)-1;
	NSUInteger oursNow = 0;
	for (UIView *cell in rows) {
		id sp = [cell respondsToSelector:@selector(specifier)] ? [cell performSelector:@selector(specifier)] : nil;
		NSString *t = row_label(cell, 0).text;
		if ((sp != nil && ours_row(sp)) || [t isEqualToString:@"Cellular"] || [t isEqualToString:@"Personal Hotspot"] ||
		    [t isEqualToString:@"Mobile Data"]) oursNow++;
	}
	if (saidRows < 3 || oursNow != lastOurs) {
		saidRows++;
		lastOurs = oursNow;
		say("row watch: %lu windows, %lu rows, %lu ours", (unsigned long)windows.count, (unsigned long)rows.count,
		    (unsigned long)oursNow);
	}
	for (UIView *cell in rows) {
		UILabel *label = row_label(cell, 0);
		NSString *text = label.text;
		id spec = [cell respondsToSelector:@selector(specifier)] ? [cell performSelector:@selector(specifier)] : nil;
		/* (12-09) only our two rows: as written the keeper would have re-enabled any disabled row of Settings */
		if (!((spec != nil && ours_row(spec)) || [text isEqualToString:@"Cellular"] || [text isEqualToString:@"Personal Hotspot"] ||
		    [text isEqualToString:@"Mobile Data"])) continue;
		id disabled = @"-";
		if ([cell respondsToSelector:@selector(configurationState)]) {
			@try { disabled = [cell valueForKeyPath:@"configurationState.disabled"]; } @catch (NSException *e) { disabled = @"?"; }
		}
		NSString *d = [NSString stringWithFormat:@"%@ uie=%d alpha=%.2f content.alpha=%.2f label.enabled=%d label.alpha=%.2f "
		    "label.color=%@ notEnabledTrait=%d cell.notEnabledTrait=%d state.disabled=%@ cellEnabled=%@ spec=%@(%@) %@",
		    NSStringFromClass([cell class]), cell.userInteractionEnabled, cell.alpha,
		    [cell isKindOfClass:[UITableViewCell class]] || [cell isKindOfClass:[UICollectionViewCell class]] ?
		        [(id)cell contentView].alpha : -1.0,
		    label.enabled, label.alpha, [label.textColor description],
		    (label.accessibilityTraits & UIAccessibilityTraitNotEnabled) != 0, (cell.accessibilityTraits & UIAccessibilityTraitNotEnabled) != 0,
		    disabled, [cell respondsToSelector:@selector(cellEnabled)] ? [cell valueForKey:@"cellEnabled"] : @"-",
		    spec ? NSStringFromClass([spec class]) : @"nil",
		    [spec respondsToSelector:@selector(identifier)] ? [spec performSelector:@selector(identifier)] : @"-",
		    short_props(spec)];
		NSString *key = text ?: @"?";
		if (![[last objectForKey:key] isEqualToString:d]) {
			[last setObject:d forKey:key];
			say("row \"%s\": %.900s", key.UTF8String, d.UTF8String);
		}
		/*
		 * (12-01, owner: these two rows are OURS -- added for this phone, both work -- keep them usable.) Whatever made the
		 * row dim, it is undone here, each part that was off named once: the cell, its content, its label, its specifier.
		 */
		NSMutableArray *fixed = [NSMutableArray array];
		if (!cell.userInteractionEnabled) { cell.userInteractionEnabled = YES; [fixed addObject:@"interaction"]; }
		if (cell.alpha < 0.99) { cell.alpha = 1; [fixed addObject:@"alpha"]; }
		if ([cell isKindOfClass:[UITableViewCell class]] || [cell isKindOfClass:[UICollectionViewCell class]]) {
			UIView *content = [(id)cell contentView];
			if (content.alpha < 0.99) { content.alpha = 1; [fixed addObject:@"content alpha"]; }
		}
		if (!label.enabled) { label.enabled = YES; [fixed addObject:@"label"]; }
		if (label.alpha < 0.99) { label.alpha = 1; [fixed addObject:@"label alpha"]; }
		if ([cell respondsToSelector:@selector(cellEnabled)] && ![[cell valueForKey:@"cellEnabled"] boolValue] &&
		    [cell respondsToSelector:@selector(setCellEnabled:)]) {
			((void (*)(id, SEL, BOOL))objc_msgSend)(cell, @selector(setCellEnabled:), YES);
			[fixed addObject:@"cellEnabled"];
		}
		if (spec != nil && ours_row(spec) && [spec respondsToSelector:@selector(propertyForKey:)]) {
			id en = [spec performSelector:@selector(propertyForKey:) withObject:@"enabled"];
			if (en != nil && [en respondsToSelector:@selector(boolValue)] && ![en boolValue]) {
				((void (*)(id, SEL, id, id))objc_msgSend)(spec, @selector(setProperty:forKey:), @YES, @"enabled");
				[fixed addObject:@"specifier"];
			}
		}
		if (fixed.count > 0) {
			static int told;
			if ([cell respondsToSelector:@selector(setNeedsUpdateConfiguration)]) {
				[(id)cell setNeedsUpdateConfiguration];
			}
			if (told++ < 20) say("row \"%s\" was dim (%s): made usable again", key.UTF8String,
			    [[fixed componentsJoinedByString:@", "] UTF8String]);
		}
	}
}

static void
start_row_watch(void)
{
	static dispatch_source_t t;
	if (t != NULL) return;
	t = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
	dispatch_source_set_timer(t, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC), 1 * NSEC_PER_SEC, NSEC_PER_SEC / 4);
	dispatch_source_set_event_handler(t, ^{
		@autoreleasepool {
			@try {
				watch_rows();
			} @catch (NSException *e) {
				say("row watch: %s", e.reason.UTF8String ?: "?");
			}
		}
	});
	dispatch_resume(t);
}

static BOOL
my_detail_enabled(id self, SEL _cmd)
{
	static int last = -1;
	BOOL up = data_switch_on();
	if (last != up) say("+[PSCellularDataSettingsDetail isEnabled] -> %s (the kernel's data session)", up ? "YES" : "NO");
	last = up;
	return up;
}

/* (2026-12-15) +[PSCellularDataSettingsDetail setEnabled:]: mobile data on / off (kern.hakios.cellular_mode) */
static void
my_detail_set(id self, SEL _cmd, BOOL on)
{
	data_switch_set(on, "+[PSCellularDataSettingsDetail setEnabled:]");
}

/*
 * (2.2) the pane's switch: on while the kernel's data session is up. (2026-12-15) a flip turns mobile data on or off
 * (kern.hakios.cellular_mode: the kernel stops the data session or starts it again), and the switch shows it.
 */
static id my_spec_enabled(id self, SEL _cmd, id specifier) { return @(data_switch_on()); }

/*
 * (2026-12-15, owner's test of the airplane build) Settings' Cellular Data switch did nothing: on iOS 27 its flip no longer
 * reaches -_setCellularDataEnabled:specifier: (hooked, never called). Every switch of a Settings pane goes through
 * -[PSListController setPreferenceValue:specifier:] (the flip) and -readPreferenceValue: (what it shows), with the
 * specifier's setter/getter selectors: the ones named ...CellularDataEnabled... (not the per-app ones) are answered here as
 * Control Center's button is -- the flip turns mobile data off or on (kern.hakios.cellular_mode), and the switch shows the
 * kernel's state, so it follows a change made in Control Center when the pane is shown again.
 */
static SEL
spec_selector(id specifier, const char *name)
{
	Ivar iv;
	SEL sel = NULL;

	char under[32];

	if (specifier == nil) {
		return NULL;
	}
	snprintf(under, sizeof(under), "_%s", name);
	if ((iv = class_getInstanceVariable(object_getClass(specifier), name)) == NULL &&
	    (iv = class_getInstanceVariable(object_getClass(specifier), under)) == NULL) {
		return NULL;
	}
	memcpy(&sel, (char *)(void *)specifier + ivar_getOffset(iv), sizeof(sel));
	return sel;
}

static BOOL
is_data_switch(SEL sel)
{
	const char *name = sel != NULL ? sel_getName(sel) : NULL;

	return name != NULL && strstr(name, "CellularDataEnabled") != NULL && strstr(name, "App") == NULL &&
	    strstr(name, "Bundle") == NULL;
}

static void (*orig_set_pref)(id, SEL, id, id);
static void
my_set_pref(id self, SEL _cmd, id value, id specifier)
{
	SEL setter = spec_selector(specifier, "setter");
	static unsigned told;

	if (told < 12) {        /* (which switch was flipped: the first few, for the log) */
		told++;
		say("Settings: a switch flipped: setter %s", setter != NULL ? sel_getName(setter) : "(none found)");
	}
	if (is_data_switch(setter) && [value respondsToSelector:@selector(boolValue)]) {
		BOOL on = [value boolValue];

		say("Settings' Cellular Data switch (%s): %s", sel_getName(setter), on ? "on" : "off");
		data_switch_set(on, on ? "Settings' Cellular Data switch: on" : "Settings' Cellular Data switch: off");
		return;         /* (CoreTelephony's own setter has no CommCenter to talk to here) */
	}
	orig_set_pref(self, _cmd, value, specifier);
}

/*
 * (2026-12-15, menu50) not even setPreferenceValue: saw the flip. One step lower, every switch's specifier runs
 * -[PSSpecifier performSetterWithValue:] and -performGetter: the same test on its setter/getter there. And the cellular
 * pane's own classes (SettingsCellularUI, loaded when the pane opens) may take the flip themselves: once the pane asks
 * for the switch's value, every class named ...Cellular... that defines -setCellularDataEnabled:specifier:,
 * -_setCellularDataSwitch: or -setCellularDataSwitch: is answered too.
 */
static void hook_cellular_classes(void);

static void (*orig_perform_setter)(id, SEL, id);
static void
my_perform_setter(id self, SEL _cmd, id value)
{
	SEL setter = spec_selector(self, "setter");
	static unsigned told;

	if (told < 12) {
		told++;
		say("Settings: a specifier's setter ran: %s", setter != NULL ? sel_getName(setter) : "(none found)");
	}
	if (is_data_switch(setter) && [value respondsToSelector:@selector(boolValue)]) {
		BOOL on = [value boolValue];

		data_switch_set(on, on ? "Settings' Cellular Data switch (performSetterWithValue:): on" :
		    "Settings' Cellular Data switch (performSetterWithValue:): off");
		return;
	}
	orig_perform_setter(self, _cmd, value);
}

static id (*orig_perform_getter)(id, SEL);
static id
my_perform_getter(id self, SEL _cmd)
{
	if (is_data_switch(spec_selector(self, "getter"))) {
		hook_cellular_classes();
		return @(data_switch_on());
	}
	return orig_perform_getter(self, _cmd);
}

static BOOL
sender_on(id sender, BOOL *known)
{
	*known = YES;
	if ([sender respondsToSelector:sel_registerName("isOn")]) {
		return ((BOOL (*)(id, SEL))objc_msgSend)(sender, sel_registerName("isOn"));
	}
	if ([sender respondsToSelector:@selector(boolValue)]) {
		return [sender boolValue];
	}
	*known = NO;
	return NO;
}

static void
my_cell_set_spec(id self, SEL _cmd, id value, id specifier)
{
	BOOL known, on = sender_on(value, &known);

	if (!known) {
		return;
	}
	say("Settings: -[%s %s]: %s", class_getName(object_getClass(self)), sel_getName(_cmd), on ? "on" : "off");
	data_switch_set(on, on ? "Settings' Cellular Data switch: on" : "Settings' Cellular Data switch: off");
}

static void
hook_cellular_classes(void)
{
	static BOOL done;
	unsigned count = 0, hooked = 0;
	Class *classes;

	if (done) {
		return;
	}
	done = YES;
	classes = objc_copyClassList(&count);
	for (unsigned i = 0; classes != NULL && i < count; i++) {
		const char *name = class_getName(classes[i]);
		unsigned n = 0;
		Method *methods;

		if (name == NULL || strstr(name, "Cellular") == NULL || (methods = class_copyMethodList(classes[i], &n)) == NULL) {
			continue;
		}
		for (unsigned j = 0; j < n; j++) {
			const char *sel = sel_getName(method_getName(methods[j]));

			if (strcmp(sel, "setCellularDataEnabled:specifier:") == 0) {
				method_setImplementation(methods[j], (IMP)my_cell_set_spec);
			} else if (strcmp(sel, "_setCellularDataSwitch:") == 0 || strcmp(sel, "setCellularDataSwitch:") == 0) {
				/* (a setter of a switch PROPERTY takes the switch view itself, not a flip: left alone) */
				continue;
			} else {
				continue;
			}
			hooked++;
			say("Settings: -[%s %s] answered here", name, sel);
		}
		free(methods);
	}
	free(classes);
	say("Settings: the cellular pane's classes looked at: %u method(s) answered here", hooked);
}

static id (*orig_read_pref)(id, SEL, id);
static id
my_read_pref(id self, SEL _cmd, id specifier)
{
	if (is_data_switch(spec_selector(specifier, "getter"))) {
		return @(data_switch_on());
	}
	return orig_read_pref(self, _cmd, specifier);
}
static void
my_spec_set(id self, SEL _cmd, id value, id specifier)
{
	if (![value respondsToSelector:@selector(boolValue)]) {
		say("Settings' Cellular Data switch: flipped to %s: not a yes or no, nothing changed", [[value description] UTF8String] ?: "nil");
	} else {
		BOOL on = [value boolValue];

		data_switch_set(on, on ? "Settings' Cellular Data switch: on" : "Settings' Cellular Data switch: off");
	}
	id host = [self respondsToSelector:sel_registerName("hostController")] ?
	    ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("hostController")) : nil;
	if (host != nil && [host respondsToSelector:sel_registerName("reloadSpecifier:")]) {
		dispatch_async(dispatch_get_main_queue(), ^{
			((void (*)(id, SEL, id))objc_msgSend)(host, sel_registerName("reloadSpecifier:"), self);
		});
	}
}

/*
 * (2026-11-24, user: Settings > About said "Carrier: Not Available" -- "can it actually detect my carrier? I don't wanna just
 * replace the text") The operator's name as the MODEM gives it: the kernel asks it (QMI NAS Get PLMN Name: the SIM's service
 * provider name, else the network's) for the network it is registered on, and publishes it as kern.hakios.cellular_operator.
 * CoreTelephonyClient's operator-name questions (which go to CommCenter, absent here) are answered with it; with no name
 * yet (not registered), the original asks as before.
 */
static BOOL
is_slot2_ctx(id context)
{
	if (context == nil) return NO;
	if (context == second_context()) return YES;
	if ([context respondsToSelector:@selector(slotID)]) {
		return ((long (*)(id, SEL))objc_msgSend)(context, @selector(slotID)) == 2;
	}
	return NO;
}

static NSString *
modem_operator_for_slot(int slot)
{
	char name[64] = "";
	size_t n = sizeof(name) - 1;
	const char *key = (slot == 2) ? "kern.hakios.cellular2_operator" : "kern.hakios.cellular_operator";

	if (sysctlbyname(key, name, &n, NULL, 0) != 0 || name[0] == 0) {
		return nil;
	}
	return [NSString stringWithUTF8String:name];
}

static NSString *
modem_operator_for(id context)
{
	return modem_operator_for_slot(is_slot2_ctx(context) ? 2 : 1);
}

static NSString *
modem_operator(void)
{
	return modem_operator_for(nil);
}

static void (*orig_copy_operator)(id, SEL, id, id);
static void (*orig_copy_localized_operator)(id, SEL, id, id);
static void (*orig_copy_abbreviated_operator)(id, SEL, id, id);
static id (*orig_get_operator)(id, SEL, id, id *);
static id (*orig_get_localized_operator)(id, SEL, id, id *);

static void
answer_operator(SEL _cmd, void (*orig)(id, SEL, id, id), id self, id context, void (^completion)(id, id))
{
	NSString *name = modem_operator_for(context);
	static int said_op;

	if (said_op++ < 8) {
		say("%s -> %s", sel_getName(_cmd), name ? name.UTF8String : "(none: CommCenter asked)");
	}
	if (name == nil || completion == nil) {
		orig(self, _cmd, context, completion);
		return;
	}
	void (^later)(id, id) = [completion copy];
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		later(name, nil);
		[later release];
	});
}

static void my_copy_operator(id self, SEL _cmd, id c, id done) { answer_operator(_cmd, orig_copy_operator, self, c, done); }
static void my_copy_localized_operator(id self, SEL _cmd, id c, id done) { answer_operator(_cmd, orig_copy_localized_operator, self, c, done); }
static void my_copy_abbreviated_operator(id self, SEL _cmd, id c, id done) { answer_operator(_cmd, orig_copy_abbreviated_operator, self, c, done); }

static id
my_get_operator(id self, SEL _cmd, id c, id *error)
{
	NSString *name = modem_operator_for(c);

	say("%s -> %s", sel_getName(_cmd), name ? name.UTF8String : "(none: CommCenter asked)");
	if (name == nil) return orig_get_operator(self, _cmd, c, error);
	if (error) *error = nil;
	return name;
}

static id
my_get_localized_operator(id self, SEL _cmd, id c, id *error)
{
	NSString *name = modem_operator_for(c);

	say("%s -> %s", sel_getName(_cmd), name ? name.UTF8String : "(none: CommCenter asked)");
	if (name == nil) return orig_get_localized_operator(self, _cmd, c, error);
	if (error) *error = nil;
	return name;
}

/*
 * (2026-11-24) Settings > About's "Carrier" (AboutSettings.bundle) reads PSUICoreTelephonyCarrierBundleCache's carrierName: /
 * carrierBundleVersion: and PSUICoreTelephonyRegistrationCache's localizedOperatorName: (SettingsCellularUI), filled by
 * CommCenter -- absent: "Not Available". Found here as CommCenter finds it: the carrier bundle of the network the modem is
 * registered on (kern.hakios.cellular_mcc/mnc) -- /System/Library/Carrier Bundles/iPhone/<x>.bundle whose carrier.plist
 * SupportedSIMs has "MCCMNC"; of several (an MVNO shares its network's code: Swisscom_Wingo_ch, ...) the one whose CarrierName
 * is the SIM's own name (kern.hakios.cellular_operator, from the modem), else the shortest bundle name. Its CarrierName and
 * Info.plist CFBundleVersion (Swisscom_ch: "Swisscom" 72.0.1) are the answers. Looked up once, in the background.
 */
struct slot_bundle {
	NSString *name;
	NSString *version;
};
static struct slot_bundle slot_bundles[2];

static int
kernel_int(const char *name)
{
	int v = 0;
	size_t n = sizeof(v);

	return sysctlbyname(name, &v, &n, NULL, 0) == 0 ? v : 0;
}

static void
find_carrier_bundle_for_slot(int slot)
{
	NSString *root = @"/System/Library/Carrier Bundles/iPhone";
	int idx = (slot == 2) ? 1 : 0;
	const char *mcc_key = (slot == 2) ? "kern.hakios.cellular2_mcc" : "kern.hakios.cellular_mcc";
	const char *mnc_key = (slot == 2) ? "kern.hakios.cellular2_mnc" : "kern.hakios.cellular_mnc";
	int mcc = 0, mnc = 0;

	for (int tries = 0; tries < 60 && (mcc = kernel_int(mcc_key)) == 0 && (slot == 1 || sim2_active() || tries < 5); tries++) {
		sleep(2);       /* (not registered yet) */
	}
	mnc = kernel_int(mnc_key);
	if (mcc == 0) {
		say("carrier bundle (slot %d): no network from the modem", slot);
		return;
	}
	/* (2026-12-24) Use the SIM's home MCC/MNC for Chinese SIMs so visited/shared PLMN (e.g. 460-11) does not pick the wrong carrier bundle */
	NSString *iccid = kernel_string(slot == 2 ? "kern.hakios.cellular_iccid2" : "kern.hakios.cellular_iccid");
	if (mcc == 460 && iccid.length >= 6 && [iccid hasPrefix:@"8986"]) {
		NSString *op = [iccid substringWithRange:NSMakeRange(4, 2)];
		if ([op isEqual:@"00"] || [op isEqual:@"02"] || [op isEqual:@"04"] || [op isEqual:@"07"] || [op isEqual:@"08"]) {
			mnc = 0;
		} else if ([op isEqual:@"01"] || [op isEqual:@"06"] || [op isEqual:@"09"]) {
			mnc = 1;
		} else if ([op isEqual:@"03"] || [op isEqual:@"05"] || [op isEqual:@"11"]) {
			mnc = 11;
		} else if ([op isEqual:@"15"]) {
			mnc = 15;
		}
	}
	NSArray *codes = @[ [NSString stringWithFormat:@"%03d%02d", mcc, mnc], [NSString stringWithFormat:@"%03d%03d", mcc, mnc] ];
	NSString *sim = modem_operator_for_slot(slot);
	/* (the answer kept for the next launch: About asked before the scan of 671 bundles was through, 11-24) */
	NSString *cache = (slot == 2) ? @"/var/mobile/Library/Caches/com.hakios.carrier-bundle-2.plist"
	                              : @"/var/mobile/Library/Caches/com.hakios.carrier-bundle.plist";
	NSString *key = [NSString stringWithFormat:@"v2 %@ %@", codes[0], sim ?: @""];
	NSDictionary *kept = [NSDictionary dictionaryWithContentsOfFile:cache];
	if ([kept[@"key"] isEqual:key] && [kept[@"name"] isKindOfClass:[NSString class]]) {
		slot_bundles[idx].version = [kept[@"version"] copy];
		slot_bundles[idx].name = [kept[@"name"] copy];
		say("carrier bundle (slot %d) for %s: kept from the last launch -- \"%s\" %s", slot, [codes[0] UTF8String],
		    slot_bundles[idx].name.UTF8String, slot_bundles[idx].version ? slot_bundles[idx].version.UTF8String : "");
		return;
	}
	NSString *best = nil, *best_name = nil;
	unsigned seen = 0;

	for (NSString *b in [[NSFileManager defaultManager] contentsOfDirectoryAtPath:root error:NULL]) @autoreleasepool {
		if (![b hasSuffix:@".bundle"]) continue;
		NSDictionary *c = [NSDictionary dictionaryWithContentsOfFile:[NSString stringWithFormat:@"%@/%@/carrier.plist", root, b]];
		NSArray *sims = [c[@"SupportedSIMs"] isKindOfClass:[NSArray class]] ? c[@"SupportedSIMs"] : nil;
		BOOL ours = NO;

		seen += c != nil;
		for (NSString *code in codes) ours = ours || [sims containsObject:code];
		if (!ours) continue;
		NSString *name = [c[@"CarrierName"] isKindOfClass:[NSArray class]] ? nil : ([c[@"CarrierName"] isKindOfClass:[NSString class]] ? c[@"CarrierName"] : nil);
		BOOL named = sim != nil && name != nil && [name caseInsensitiveCompare:sim] == NSOrderedSame;
		BOOL best_named = sim != nil && best_name != nil && [best_name caseInsensitiveCompare:sim] == NSOrderedSame;

		if (best == nil || (named && !best_named) || (named == best_named && b.length < best.length)) {
			best = b;               /* (the directory listing outlives this pool) */
			[best_name release];    /* (the plist does not: kept by hand, no ARC here) */
			best_name = [name retain];
		}
	}
	[best_name autorelease];
	if (best == nil) {
		say("carrier bundle (slot %d): none of %u lists %s (SIM \"%s\")", slot, seen, [codes[0] UTF8String], sim ? sim.UTF8String : "");
		return;
	}
	NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:[NSString stringWithFormat:@"%@/%@/Info.plist", root, best]];
	slot_bundles[idx].version = [info[@"CFBundleVersion"] copy];
	slot_bundles[idx].name = [(best_name ?: sim) copy];
	[@{ @"key": key, @"name": slot_bundles[idx].name, @"version": slot_bundles[idx].version ?: @"", @"bundle": best }
	    writeToFile:cache atomically:YES];
	say("carrier bundle (slot %d) for %s (SIM \"%s\"): %s -- \"%s\" %s", slot, [codes[0] UTF8String], sim ? sim.UTF8String : "",
	    best.UTF8String, slot_bundles[idx].name ? slot_bundles[idx].name.UTF8String : "",
	    slot_bundles[idx].version ? slot_bundles[idx].version.UTF8String : "");
}

static void
find_carrier_bundle(void)
{
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		@autoreleasepool { find_carrier_bundle_for_slot(2); }
	});
	find_carrier_bundle_for_slot(1);
}

static id (*orig_cache_carrier_name)(id, SEL, id);
static id (*orig_cache_bundle_version)(id, SEL, id);
static id (*orig_reg_operator_name)(id, SEL, id);

static id
my_cache_carrier_name(id self, SEL _cmd, id context)
{
	id theirs = orig_cache_carrier_name(self, _cmd, context);
	int slot = is_slot2_ctx(context) ? 2 : 1;
	NSString *mine = about_carrier_name_for_slot(slot);
	static int said_cn;

	if (said_cn++ < 6) say("About: carrierName (slot %d): CommCenter's %s, ours %s", slot,
	    theirs ? [[theirs description] UTF8String] : "nil", mine ? mine.UTF8String : "nil");
	return mine ?: theirs;
}

static id
my_cache_bundle_version(id self, SEL _cmd, id context)
{
	id theirs = orig_cache_bundle_version(self, _cmd, context);
	int idx = is_slot2_ctx(context) ? 1 : 0;
	NSString *mine = slot_bundles[idx].version;
	static int said_bv;

	if (said_bv++ < 6) say("About: carrierBundleVersion (slot %d): CommCenter's %s, ours %s", idx + 1,
	    theirs ? [[theirs description] UTF8String] : "nil", mine ? mine.UTF8String : "nil");
	return mine ?: theirs;
}

static id
my_reg_operator_name(id self, SEL _cmd, id context)
{
	id theirs = orig_reg_operator_name(self, _cmd, context);
	NSString *mine = modem_operator_for(context);

	return mine ?: theirs;
}

static BOOL done_about;

static id (*orig_sim_status)(id, SEL, id);
static BOOL (*orig_should_show_sim)(id, SEL, id);

/* the second line's SIM status: "not inserted" (CoreTelephony's own constant) */
static id
my_sim_status(id self, SEL _cmd, id context)
{
	static int said;
	id r;

	if (context != nil && is_slot2_ctx(context)) {
		if (sim2_active()) {
			NSString **ready = (NSString **)dlsym(RTLD_DEFAULT, "kCTSIMSupportSIMStatusReady");
			r = ready != NULL ? *ready : @"kCTSIMSupportSIMStatusReady";
		} else {
			NSString **not_in = (NSString **)dlsym(RTLD_DEFAULT, "kCTSIMSupportSIMStatusNotInserted");
			r = not_in != NULL ? *not_in : @"kCTSIMSupportSIMStatusNotInserted";
		}
		if (said++ < 4) say("About: SIM status of the second line: %s", [r UTF8String]);
		return r;
	}
	r = orig_sim_status(self, _cmd, context);
	if (said++ < 4) say("About: SIM status of line 1: %s", r ? [[r description] UTF8String] : "nil");
	return r;
}

static BOOL
my_should_show_sim(id self, SEL _cmd, id context)
{
	static int said;
	BOOL r = orig_should_show_sim(self, _cmd, context);

	if (said++ < 8) say("About: shouldShowSIMSpecifier: for %s -> %s%s", context == second_context() ? "line 2" : "line 1",
	    r ? "YES" : "NO", !r && context != nil ? " (answered YES)" : "");
	return r || context != nil;
}

/* the empty second line's SIM hardware, for the About page: type 2, so its box is titled "Available SIM" */
static id (*orig_sim_hw)(id, SEL, id, id *);

static id
my_sim_hw(id self, SEL _cmd, id context, id *error)
{
	static int said;
	Class cls;

	if (context != nil && is_slot2_ctx(context) && from_about(__builtin_return_address(0)) &&
	    (cls = objc_getClass("CTSimHardwareInfo")) != Nil) {
		id info = [[[cls alloc] init] autorelease];
		int hw = (sim2_active() || kernel_string("kern.hakios.cellular_iccid2") != nil) ? 1 : 2;

		@try {
			[info setValue:@(hw) forKey:@"hardwareType"];
		} @catch (NSException *e) {
			if (said++ < 2) say("About: CTSimHardwareInfo.hardwareType: %s", e.name.UTF8String);
			return orig_sim_hw(self, _cmd, context, error);
		}
		if (error != NULL) *error = nil;
		if (said++ < 4) say("About: SIM hardware of the second line answered (type %d)", hw);
		return info;
	}
	return orig_sim_hw(self, _cmd, context, error);
}

/* the equipment-info cache's line count, as the About page asks it: 2 when the second IMEI is known */
static unsigned long (*orig_me_length)(id, SEL);

static unsigned long
my_me_length(id self, SEL _cmd)
{
	static int said;
	unsigned long r = orig_me_length(self, _cmd);
	BOOL mine = r < 2 && from_about(__builtin_return_address(0)) && kernel_string("kern.hakios.cellular_imei2") != nil;

	if (said++ < 6) say("About: -[%s mobileEquipmentInfoLength] -> %lu%s", object_getClassName(self), r, mine ? " (answered 2)" : "");
	return mine ? 2 : r;
}

static void
hook_about_page(void)
{
	static BOOL done_cache, done_page;
	Class cache = objc_getClass("PSSimStatusCache"), page = objc_getClass("PSGAboutDataSource");

	if (!done_cache && cache != Nil) {
		done_cache = YES;
		hook_one(cache, "simStatus:", "@24@0:8@16", (IMP)my_sim_status, (IMP *)&orig_sim_status);
	}
	static BOOL done_hw;
	Class ctc = objc_getClass("CoreTelephonyClient");
	if (!done_hw && ctc != Nil) {
		done_hw = YES;
		hook_one(ctc, "getSimHardwareInfo:error:", "@32@0:8@16^@24", (IMP)my_sim_hw, (IMP *)&orig_sim_hw);
	}
	if (!done_page && page != Nil) {
		done_page = YES;
		hook_one(page, "shouldShowSIMSpecifier:", "B24@0:8@16", (IMP)my_should_show_sim, (IMP *)&orig_should_show_sim);
	}
	/* whichever Settings cache class has the equipment-info line count (found by name, hooked once) */
	static BOOL done_len;
	static const char *const caches[] = { "PSUICoreTelephonySubscriberCache", "PSUICoreTelephonyCarrierBundleCache",
	    "PSUICoreTelephonyRegistrationCache", "PSSimStatusCache", "PSUICoreTelephonyCallCache" };
	for (unsigned i = 0; !done_len && i < sizeof(caches) / sizeof(caches[0]); i++) {
		Class c = objc_getClass(caches[i]);
		Method m = c != Nil ? class_getInstanceMethod(c, sel_registerName("mobileEquipmentInfoLength")) : NULL;

		if (m != NULL && strchr("QqLl", (method_getTypeEncoding(m) ?: "@")[0]) != NULL) {
			done_len = YES;
			say("About: mobileEquipmentInfoLength is in %s (%s)", caches[i], method_getTypeEncoding(m) ?: "?");
			hook_one(c, "mobileEquipmentInfoLength", method_getTypeEncoding(m) ?: "Q16@0:8", (IMP)my_me_length,
			    (IMP *)&orig_me_length);
		}
	}
}

static void
hook_about_caches(void)
{
	Class bundle = objc_getClass("PSUICoreTelephonyCarrierBundleCache");
	Class reg = objc_getClass("PSUICoreTelephonyRegistrationCache");

	if (done_about || bundle == Nil || reg == Nil) {
		return;
	}
	done_about = YES;
	hook_one(bundle, "carrierName:", "@24@0:8@16", (IMP)my_cache_carrier_name, (IMP *)&orig_cache_carrier_name);
	hook_one(bundle, "carrierBundleVersion:", "@24@0:8@16", (IMP)my_cache_bundle_version, (IMP *)&orig_cache_bundle_version);
	hook_one(reg, "localizedOperatorName:", "@24@0:8@16", (IMP)my_reg_operator_name, (IMP *)&orig_reg_operator_name);
}

static void
hook_operator_name(Class cls)
{
	hook_one(cls, "copyOperatorName:completion:", "v32@0:8@16@?24", (IMP)my_copy_operator, (IMP *)&orig_copy_operator);
	hook_one(cls, "copyLocalizedOperatorName:completion:", "v32@0:8@16@?24", (IMP)my_copy_localized_operator,
	    (IMP *)&orig_copy_localized_operator);
	hook_one(cls, "copyAbbreviatedOperatorName:completion:", "v32@0:8@16@?24", (IMP)my_copy_abbreviated_operator,
	    (IMP *)&orig_copy_abbreviated_operator);
	hook_one(cls, "getOperatorName:error:", "@32@0:8@16^@24", (IMP)my_get_operator, (IMP *)&orig_get_operator);
	hook_one(cls, "getLocalizedOperatorName:error:", "@32@0:8@16^@24", (IMP)my_get_localized_operator,
	    (IMP *)&orig_get_localized_operator);
}

static void (*orig_list_did_select)(id, SEL, id, id);
static void
my_list_did_select(id self, SEL _cmd, id tableView, id indexPath)
{
	if (sim2_active() && indexPath != nil && [self respondsToSelector:sel_registerName("specifierAtIndexPath:")]) {
		id spec = ((id (*)(id, SEL, id))objc_msgSend)(self, sel_registerName("specifierAtIndexPath:"), indexPath);
		id ident = [spec respondsToSelector:@selector(identifier)] ? [spec performSelector:@selector(identifier)] : nil;
		if ([ident isEqual:@"HAKIOS_DDS_PICKER"] || [ident isEqual:@"HAKIOS_VOICE_PICKER"]) {
			if ([tableView respondsToSelector:sel_registerName("deselectRowAtIndexPath:animated:")]) {
				((void (*)(id, SEL, id, BOOL))objc_msgSend)(tableView,
				    sel_registerName("deselectRowAtIndexPath:animated:"), indexPath, YES);
			}
			if ([ident isEqual:@"HAKIOS_VOICE_PICKER"]) {
				[[HakiosDDSSwitcher shared] openVoiceSimPickerFromSpecifier:spec];
			} else {
				[[HakiosDDSSwitcher shared] openDataSimPickerFromSpecifier:spec];
			}
			return;
		}
	}
	if (orig_list_did_select != NULL) {
		orig_list_did_select(self, _cmd, tableView, indexPath);
	}
}


/*
 * Personal Hotspot UI un-dim + NETRB toggle state (Settings -> Personal Hotspot & Control Center).
 * Note: WCN6750 drivers/board/wifi.c currently implements STA mode only (no SoftAP WMI_VDEV_TYPE_AP yet),
 * so this un-dims the Settings/Control Center controls and maintains NETRB state cleanly.
 */
static BOOL hk_hotspot_on = NO;

static BOOL
my_hotspot_enabled(id self, SEL _cmd)
{
	(void)self; (void)_cmd;
	return hk_hotspot_on;
}

static void
my_hotspot_set_enabled(id self, SEL _cmd, BOOL on)
{
	(void)self; (void)_cmd;
	hk_hotspot_on = on;
	say("hotspot: PSHotspotModeSettingsDetail setEnabled:%d", (int)on);
	notify_post("com.ioshyper.hotspot.mode");
}

static id (*orig_wms_specifiers)(id, SEL);
static id
my_wms_specifiers(id self, SEL _cmd)
{
	id specs = orig_wms_specifiers ? orig_wms_specifiers(self, _cmd) : nil;
	if ([specs isKindOfClass:[NSArray class]]) {
		for (id sp in (NSArray *)specs) {
			if ([sp respondsToSelector:@selector(setProperty:forKey:)]) {
				id ident = [sp respondsToSelector:@selector(identifier)] ? [sp performSelector:@selector(identifier)] : nil;
				if ([ident isKindOfClass:[NSString class]] &&
				    ([(NSString *)ident isEqualToString:@"INTERNET_TETHERING"] ||
				     [(NSString *)ident rangeOfString:@"TETHER" options:NSCaseInsensitiveSearch].location != NSNotFound ||
				     [(NSString *)ident rangeOfString:@"HOTSPOT" options:NSCaseInsensitiveSearch].location != NSNotFound)) {
					[sp performSelector:@selector(setProperty:forKey:) withObject:@YES withObject:@"enabled"];
				}
			}
		}
	}
	return specs;
}

static id
my_wms_get_tether(id self, SEL _cmd, id spec)
{
	(void)self; (void)_cmd; (void)spec;
	return @(hk_hotspot_on);
}

static void
my_wms_set_tether(id self, SEL _cmd, id val, id spec)
{
	(void)self; (void)_cmd; (void)spec;
	hk_hotspot_on = [val respondsToSelector:@selector(boolValue)] ? [val boolValue] : NO;
	say("hotspot: WirelessModemController setInternetTethering:%d", (int)hk_hotspot_on);
	notify_post("com.ioshyper.hotspot.mode");
}

static void
try_hooks(void)
{
	Class cls;

	if (!done_detail && objc_getClass("PSCellularDataSettingsDetail") != Nil && objc_getClass("PSHotspotModeSettingsDetail") != Nil) {
		Class cell = object_getClass(objc_getClass("PSCellularDataSettingsDetail"));
		Class spot = object_getClass(objc_getClass("PSHotspotModeSettingsDetail"));
		done_detail = YES;
		hook_one(cell, "deviceSupportsCellularData", "B16@0:8", (IMP)my_supports, NULL);
		hook_one(spot, "deviceSupportsPersonalHotspot", "B16@0:8", (IMP)my_supports, NULL);
		hook_one(spot, "isEnabled", "B16@0:8", (IMP)my_hotspot_enabled, NULL);
		hook_one(spot, "setEnabled:", "v20@0:8B16", (IMP)my_hotspot_set_enabled, NULL);
		hook_one(cell, "isEnabled", "B16@0:8", (IMP)my_detail_enabled, NULL);
		hook_one(cell, "setEnabled:", "v20@0:8B16", (IMP)my_detail_set, NULL);
	}
	static BOOL done_force;
	if (!done_force && objc_getClass("PSSpecifier") != Nil && objc_getClass("PSTableCell") != Nil) {
		done_force = YES;
		hook_one(objc_getClass("PSSpecifier"), "setProperty:forKey:", "v32@0:8@16@24", (IMP)my_set_property,
		    (IMP *)&orig_set_property);
		hook_one(objc_getClass("PSTableCell"), "setCellEnabled:", "v20@0:8B16", (IMP)my_cell_enabled, (IMP *)&orig_cell_enabled);
	}
	if (!done_tether && (cls = objc_getClass("PSSystemConfigurationDynamicStoreNETRBWatcher")) != Nil) {
		done_tether = YES;
		hook_one(cls, "shouldShowTethering", "B16@0:8", (IMP)ret_yes, NULL);
		hook_one(cls, "isTetheringEnabled", "B16@0:8", (IMP)my_hotspot_enabled, NULL);
	}
	static BOOL done_wms;
	if (!done_wms && (cls = objc_getClass("WirelessModemController")) != Nil) {
		done_wms = YES;
		hook_one(cls, "specifiers", "@16@0:8", (IMP)my_wms_specifiers, (IMP *)&orig_wms_specifiers);
		hook_one(cls, "internetTethering:", "@24@0:8@16", (IMP)my_wms_get_tether, NULL);
		hook_one(cls, "setInternetTethering:specifier:", "v32@0:8@16@24", (IMP)my_wms_set_tether, NULL);
	}
	/* the "CELLULAR DATA" section of per-app usage: it waits on dataUsageForLastPeriods:completion:, which nothing
	 * answers, and spins forever (user, 1.3) -- not built at all now */
	if (!done_usage && (cls = objc_getClass("PSUICellularController")) != Nil) {
		done_usage = YES;
		hook_one(cls, "setUpAppUsageGroup:", "v24@0:8@16", (IMP)noop_arg, NULL);
	}
	/* the Cellular Data switch and the root row: the kernel's session, not CommCenter's (absent: always NO) */
	if (!done_cache && (cls = objc_getClass("PSUICoreTelephonyDataCache")) != Nil) {
		done_cache = YES;
		hook_one(cls, "isCellularDataEnabled", "B16@0:8", (IMP)my_data_enabled_cache, (IMP *)&orig_data_enabled_cache);
	}
	/*
	 * (2.2, iOS 27) the pane's Cellular Data switch is PSUICellularDataSpecifier (SettingsCellularUI): its getter
	 * -_isCellularDataEnabled: answers the kernel's session; a flip (-_setCellularDataEnabled:specifier:) changed nothing --
	 * display-only as on 16.5 (mobile data was the phone's only internet while Wi-Fi was parked) -- and the switch shows
	 * again. (2026-12-15) a flip now turns mobile data on or off: my_spec_set.
	 */
	if (!done_spec && (cls = objc_getClass("PSUICellularDataSpecifier")) != Nil) {
		done_spec = YES;
		hook_one(cls, "_isCellularDataEnabled:", "@24@0:8@16", (IMP)my_spec_enabled, NULL);
		hook_one(cls, "_setCellularDataEnabled:specifier:", "v32@0:8@16@24", (IMP)my_spec_set, NULL);
	}
	if (!done_pref && (cls = objc_getClass("PSListController")) != Nil) {
		done_pref = YES;
		hook_one(cls, "setPreferenceValue:specifier:", "v32@0:8@16@24", (IMP)my_set_pref, (IMP *)&orig_set_pref);
		hook_one(cls, "readPreferenceValue:", "@24@0:8@16", (IMP)my_read_pref, (IMP *)&orig_read_pref);
		hook_one(cls, "tableView:didSelectRowAtIndexPath:", "v32@0:8@16@24", (IMP)my_list_did_select,
		    (IMP *)&orig_list_did_select);
		hook_one(objc_getClass("PSSpecifier"), "performSetterWithValue:", "v24@0:8@16", (IMP)my_perform_setter,
		    (IMP *)&orig_perform_setter);
		hook_one(objc_getClass("PSSpecifier"), "performGetter", "@16@0:8", (IMP)my_perform_getter, (IMP *)&orig_perform_getter);
	}
	if (!done_list && (cls = objc_getClass("PSUIPrefsListController")) != Nil) {
		done_list = YES;
		hook_one(cls, "isCellularDataEnabled", "B16@0:8", (IMP)my_data_enabled_list, (IMP *)&orig_data_enabled_list);
	}
	if (!done_ct) {
		Class cls = objc_getClass("CoreTelephonyClient");
		if (cls != Nil) {
			done_ct = YES;
			hook_ct(cls);
			hook_operator_name(cls);
		}
	}
	if (!done_caps) {
		Class cls = objc_getClass("PSCapabilityManager");
		if (cls != Nil) {
			done_caps = YES;
			hook_caps(cls);
		}
	}
	hook_about_caches();
	hook_about_page();
	hook_watches();
}

/*
 * 1.5 (2026-11-16, user: "there's no cellular toggle in Control Center"), in SpringBoard only: Control Center's Connectivity
 * module makes its Cellular Data button only if +[CCUIConnectivityCellularDataViewController isSupported] -- MobileGestalt's
 * "cellular-data", NO here. Answered YES, and the button shows the kernel's data session (setEnabled:, as -_updateState does
 * from CommCenter); a tap shows it again rather than switching anything (-_toggleState goes to CommCenter, which does not
 * run here, and mobile data is the phone's only internet while Wi-Fi is parked) -- display-only, as the Settings switch.
 * Nothing of the Settings stand-ins above is hooked in SpringBoard. (2026-12-15: a tap now turns mobile data on or off.)
 */
static void
cc_show_state(id self)
{
	((void (*)(id, SEL, BOOL))objc_msgSend)(self, sel_registerName("setEnabled:"), data_switch_on());
	if ([self respondsToSelector:sel_registerName("setInoperative:")]) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(self, sel_registerName("setInoperative:"), NO);
	}
}

static void my_cc_update_state(id self, SEL _cmd) { cc_show_state(self); }
static BOOL
my_cc_toggle_state(id self, SEL _cmd)
{
	data_switch_set(!data_switch_on(), "Control Center's Cellular Data button");      /* (2026-12-15: no longer display-only) */
	cc_show_state(self);
	return data_switch_on();
}

static BOOL done_cc;

/*
 * 2.0 (2026-11-23, iOS 27): Control Center's cellular button is a module of its own, CCUICellularDataModuleViewController
 * (ControlCenterUI): +isSupported, -updateStateAnimated:, -buttonTapped:forEvent: and the control template's primary action.
 * Same deal as 1.5: supported, it shows the kernel's data session (selected = up), and a tap shows it again (display-only).
 * (2026-12-15) a tap now turns mobile data on or off (cc27_toggle, below: kern.hakios.cellular_mode).
 */
static void
cc27_show_state(id self)
{
	BOOL up = data_switch_on();

	/* (2.1) never greyed: enabled (the grey was the module's own enabled state, from CommCenter), selected = data up */
	if ([self respondsToSelector:sel_registerName("setEnabled:")]) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(self, sel_registerName("setEnabled:"), YES);
	}
	if ([self respondsToSelector:sel_registerName("setSelected:")]) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(self, sel_registerName("setSelected:"), up);
	}
}

/*
 * (2.3) the Connectivity platter does not draw the module's own button: it shows a CCUIRoundButton
 * (-buttonViewForCollapsedConnectivityModule) and, expanded, a CCUIControlTemplateView
 * (-templateViewForExpandedConnectivityModule), each a control with its own enabled / selected state, left at "unavailable"
 * while 2.2 replaced Apple's update. Now Apple's update runs (with _isEnabled answered YES), then both views are set too.
 */
static void
cc27_attach_dds_gesture(id view)
{
	static char kGestureKey;
	static char kMenuBtnKey;
	static char kChevKey;

	if (![view isKindOfClass:[UIView class]]) return;
	UIView *v = (UIView *)view;
	if (objc_getAssociatedObject(v, &kGestureKey) == nil) {
		UILongPressGestureRecognizer *lp = [[[UILongPressGestureRecognizer alloc]
		    initWithTarget:[HakiosDDSSwitcher shared] action:@selector(handleCCLongPress:)] autorelease];
		lp.minimumPressDuration = 0.45;
		[v addGestureRecognizer:lp];
		objc_setAssociatedObject(v, &kGestureKey, lp, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	}
	if (strstr(object_getClassName(v), "ControlTemplateView") != NULL && objc_getAssociatedObject(v, &kMenuBtnKey) == nil) {
		UIButton *btn = [UIButton buttonWithType:UIButtonTypeCustom];
		btn.translatesAutoresizingMaskIntoConstraints = NO;
		[btn addTarget:[HakiosDDSSwitcher shared] action:@selector(handleCCTapMenu:) forControlEvents:UIControlEventTouchUpInside];
		[v addSubview:btn];
		[NSLayoutConstraint activateConstraints:@[
			[btn.leadingAnchor constraintEqualToAnchor:v.leadingAnchor],
			[btn.trailingAnchor constraintEqualToAnchor:v.trailingAnchor],
			[btn.bottomAnchor constraintEqualToAnchor:v.bottomAnchor],
			[btn.heightAnchor constraintEqualToAnchor:v.heightAnchor multiplier:0.52]
		]];
		objc_setAssociatedObject(v, &kMenuBtnKey, btn, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	}
	if (strstr(object_getClassName(v), "ControlTemplateView") != NULL && objc_getAssociatedObject(v, &kChevKey) == nil) {
		UIImage *chev = [UIImage respondsToSelector:@selector(systemImageNamed:)] ?
		    [UIImage systemImageNamed:@"chevron.up.chevron.down"] : nil;
		if (chev != nil) {
			if ([chev respondsToSelector:@selector(imageWithRenderingMode:)]) {
				chev = [chev imageWithRenderingMode:UIImageRenderingModeAlwaysTemplate];
			}
			UIImageView *iv = [[[UIImageView alloc] initWithImage:chev] autorelease];
			iv.translatesAutoresizingMaskIntoConstraints = NO;
			iv.tintColor = [UIColor colorWithWhite:1.0 alpha:0.65];
			iv.contentMode = UIViewContentModeScaleAspectFit;
			iv.userInteractionEnabled = NO;
			[v addSubview:iv];
			[NSLayoutConstraint activateConstraints:@[
				[iv.leadingAnchor constraintEqualToAnchor:v.leadingAnchor constant:51.0],
				[iv.bottomAnchor constraintEqualToAnchor:v.bottomAnchor constant:-21.5],
				[iv.widthAnchor constraintEqualToConstant:11.0],
				[iv.heightAnchor constraintEqualToConstant:12.0]
			]];
			objc_setAssociatedObject(v, &kChevKey, iv, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
		}
	}
}

static void
cc27_set_view(id view, BOOL up)
{
	if (view == nil) {
		return;
	}
	if ([view respondsToSelector:sel_registerName("setEnabled:")]) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(view, sel_registerName("setEnabled:"), YES);
	}
	if ([view respondsToSelector:sel_registerName("setSelected:")]) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(view, sel_registerName("setSelected:"), up);
	}
	cc27_attach_dds_gesture(view);
}

static void
cc27_show_all(id self)
{
	BOOL up = data_switch_on();
	static int said_views;

	cc27_show_state(self);
	for (const char *getter = "buttonViewForCollapsedConnectivityModule"; getter != NULL;
	     getter = strcmp(getter, "buttonViewForCollapsedConnectivityModule") == 0 ? "templateViewForExpandedConnectivityModule" : NULL) {
		id view = [self respondsToSelector:sel_registerName(getter)] ? ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName(getter)) : nil;

		cc27_set_view(view, up);
		if (said_views++ < 6) {
			/* (2.5) and its glyph state: the grey may be a named state ("disabled"?), not enabled / selected */
			id glyph = view && [view respondsToSelector:sel_registerName("glyphState")] ?
			    ((id (*)(id, SEL))objc_msgSend)(view, sel_registerName("glyphState")) : nil;
			id own = [self respondsToSelector:sel_registerName("glyphState")] ?
			    ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("glyphState")) : nil;
			say("control center: %s = %s: enabled, selected %d; its glyph state %s, the module's %s", getter,
			    view ? object_getClassName(view) : "(none)", up, glyph ? [[glyph description] UTF8String] : "nil",
			    own ? [[own description] UTF8String] : "nil");
		}
	}
}

/* (2.4) the platter's views get our state the moment the module is handed them (the getters were nil at every update) */
static void (*orig_set_button_view)(id, SEL, id);
static void (*orig_set_template_view)(id, SEL, id);
static void
my_set_button_view(id self, SEL _cmd, id view)
{
	orig_set_button_view(self, _cmd, view);
	cc27_set_view(view, data_switch_on());
	say("control center: the platter's round button handed over (%s): enabled, selected %d", view ? object_getClassName(view) : "nil",
	    data_switch_on());
}
static void
my_set_template_view(id self, SEL _cmd, id view)
{
	orig_set_template_view(self, _cmd, view);
	cc27_set_view(view, data_switch_on());
}

static void (*orig_cc27_update)(id, SEL, BOOL);
static void (*orig_cc27_private_update)(id, SEL, BOOL);

/*
 * (2.6, 2026-11-24) WHY IT STAYED GREY: -[CCUICellularDataModuleViewController _applyStateWithCapable:enabled:airplaneMode:
 * animated:] (disassembled, 24A437) lights the button only for capable == 1 && enabled == 1 && airplaneMode == 0 and draws
 * "not capable" its own way; its values come from CoreTelephony on a serial queue (_updateStateAnimated:'s block), which
 * answers "not capable" without CommCenter -- after 2.1-2.5 had set the views. Now that method gets capable 1, enabled =
 * the kernel's data session, airplane 0, and is also called directly at every update (no wait for CoreTelephony).
 * (2026-12-15) airplane = airplane mode as the kernel was told it (kern.hakios.cellular_mode), no longer always 0.
 */
static unsigned char
cc27_airplane(void)
{
	return (kernel_mode() & MODE_AIRPLANE) ? 1 : 0;
}

static void (*orig_cc27_apply)(id, SEL, unsigned char, unsigned char, unsigned char, BOOL);
static void
my_cc27_apply(id self, SEL _cmd, unsigned char capable, unsigned char enabled, unsigned char airplane, BOOL animated)
{
	static int said_apply;
	unsigned char up = data_switch_on() ? 1 : 0, ours = cc27_airplane();

	if (said_apply++ < 6) {
		say("control center: state from iOS capable %d enabled %d airplane %d -> ours capable 1 enabled %d airplane %d",
		    capable, enabled, airplane, up, ours);
	}
	orig_cc27_apply(self, _cmd, 1, up, ours, animated);
}

/*
 * (2.7, 2026-11-24, user: "the symbol inside is greyed out ... showing like 0 bars") -_glyphImageForSignalStrength: makes the
 * SF Symbol "cellularbars" filled to the strength CoreTelephony reports -- none here, so 0 bars. Now the same symbol, with
 * Apple's configuration, filled to the kernel's bars (kern.hakios.cellular_bars, 0..4, as the status bar shows them).
 */
static int
kernel_bars(void)
{
	int v = 0;
	size_t n = sizeof(v);

	if (sysctlbyname("kern.hakios.cellular_bars", &v, &n, NULL, 0) != 0) {
		return 0;
	}
	return v < 0 ? 0 : v > 4 ? 4 : v;
}

static id (*orig_cc27_glyph)(id, SEL, id);
static id
my_cc27_glyph(id self, SEL _cmd, id strength)
{
	UIImage *apple = orig_cc27_glyph(self, _cmd, strength);
	SEL make = sel_registerName("systemImageNamed:variableValue:withConfiguration:");
	UIImage *mine = nil;
	static int said_glyph;

	if ([UIImage respondsToSelector:make]) {
		mine = ((id (*)(id, SEL, id, double, id))objc_msgSend)([UIImage class], make, @"cellularbars", kernel_bars() / 4.0,
		    [apple respondsToSelector:@selector(symbolConfiguration)] ? apple.symbolConfiguration : nil);
	}
	if (said_glyph++ < 4) {
		say("control center: glyph: %d bars (%s)", kernel_bars(), mine != nil ? "ours" : "Apple's: no symbol made");
	}
	return mine ?: apple;
}

static void
cc27_apply_now(id self, BOOL animated)
{
	SEL apply = sel_registerName("_applyStateWithCapable:enabled:airplaneMode:animated:");
	SEL glyphs = sel_registerName("_updateGlyphImagesWithSignalStrength:");

	if (orig_cc27_apply != NULL && [self respondsToSelector:apply]) {
		((void (*)(id, SEL, unsigned char, unsigned char, unsigned char, BOOL))objc_msgSend)(self, apply, 1,
		    data_switch_on() ? 1 : 0, cc27_airplane(), animated);
	}
	if (orig_cc27_glyph != NULL && [self respondsToSelector:glyphs]) {
		((void (*)(id, SEL, id))objc_msgSend)(self, glyphs, nil);      /* (our glyph above ignores the strength) */
	}
}

static BOOL ret_no(id self, SEL _cmd) { return NO; }

/*
 * (2026-12-15) a tap on the button turns mobile data on or off. Each way in (the module's toggle, the round button, the
 * expanded tile and its glyph) comes here; one tap may come by two of them, so a second within half a second is not a
 * second toggle.
 */
static void
cc27_toggle(id self, const char *how)
{
	static CFAbsoluteTime last;
	CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();

	if (now - last >= 0.5) {
		last = now;
		data_switch_set(!data_switch_on(), how);
	}
	cc27_apply_now(self, YES);
	cc27_show_all(self);
}

/*
 * (2026-12-15, owner's test) a change made in Settings: Control Center's button showed the old state and the status bar kept
 * "LTE". SpringBoard keeps the last cellular module it drew (weakly) and, on com.ioshyper.cellular.mode, draws it again and
 * publishes the status bar's cellular entry again; the entry's network type is hidden (type 0) while mobile data is off,
 * as an iPhone shows it (bars and carrier stay: calls and texts go on).
 */
static id cc27_last_weak;
static void cc27_remember(id vc) { objc_storeWeak(&cc27_last_weak, vc); }

/* no SIM in any slot, or the modem crashed (drivers/board/mpss.c) */
static bool
no_service(void)
{
	int v = 0;
	size_t n = sizeof(v);

	return sysctlbyname("kern.hakios.cellular_no_service", &v, &n, NULL, 0) == 0 && v != 0;
}

typedef id (*cell_entry_fn)(Class, SEL, long long, id, id, id, BOOL, BOOL, BOOL, BOOL, BOOL, long long, BOOL, long long,
    long long, BOOL);
static cell_entry_fn orig_cell_entry;
static SEL cell_entry_sel;

static id
my_cell_entry(Class cls, SEL _cmd, long long type, id string, id crossfade, id badge, BOOL wifi_calling, BOOL forwarding,
    BOOL sos_disabled, BOOL sos, BOOL bootstrap, long long status, BOOL low_data, long long raw, long long display,
    BOOL display_raw)
{
	if (!data_switch_on()) {
		type = 0;       /* (no network type while mobile data is off) */
	}
	if (status == 3) {
		type = 0;       /* (2026-12-16, issue #7: searching, the bar said LTE -- there is no network to name) */
		if (no_service()) {
			status = 5;     /* without a SIM nothing is searched for: the bars stand still, empty */
			display = 0;
		}
	}
	return orig_cell_entry(cls, _cmd, type, string, crossfade, badge, wifi_calling, forwarding, sos_disabled, sos, bootstrap,
	    status, low_data, raw, display, display_raw);
}

static void
hook_cell_entry(void)
{
	Class cls = objc_getClass("STStatusBarDataCellularEntry");
	Method m;

	if (orig_cell_entry != NULL || cls == Nil) {
		return;
	}
	cell_entry_sel = sel_registerName("entryWithType:stringValue:crossfadeStringValue:badgeStringValue:wifiCalling:"
	    "callForwarding:showsSOSWhenDisabled:sosAvailable:isBootstrapCellular:status:lowDataMode:rawValue:displayValue:"
	    "displayRawValue:");
	if ((m = class_getClassMethod(cls, cell_entry_sel)) == NULL) {
		say("status bar: +[STStatusBarDataCellularEntry entryWithType:...] missing: the network type stays shown");
		return;
	}
	orig_cell_entry = (cell_entry_fn)method_setImplementation(m, (IMP)my_cell_entry);
	say("status bar: +[STStatusBarDataCellularEntry entryWithType:...] hooked (no network type while mobile data is off)");
}

/* the status bar's cellular entry published again now (as components/statusbar/sb_cellular.c does every 5 s on a change) */
static void
statusbar_republish(void)
{
	static id publisher;
	Class pub_cls = objc_getClass("STStatusBarOverridesStatusDomainPublisher");
	Class entry_cls = objc_getClass("STStatusBarDataCellularEntry");
	char op[128] = "";
	size_t n = sizeof(op) - 1;
	int registered = 0, bars = 0, radio = 0, dbm = 0, up = 0;
	size_t k = sizeof(int);

	if (pub_cls == Nil || entry_cls == Nil || orig_cell_entry == NULL) {
		return;
	}
	sysctlbyname("kern.hakios.cellular_up", &up, &k, NULL, 0);
	if (!up) {
		return;
	}
	k = sizeof(int); sysctlbyname("kern.hakios.cellular_registered", &registered, &k, NULL, 0);
	k = sizeof(int); sysctlbyname("kern.hakios.cellular_bars", &bars, &k, NULL, 0);
	k = sizeof(int); sysctlbyname("kern.hakios.cellular_radio", &radio, &k, NULL, 0);
	k = sizeof(int); sysctlbyname("kern.hakios.cellular_dbm", &dbm, &k, NULL, 0);
	sysctlbyname("kern.hakios.cellular_operator", op, &n, NULL, 0);
	long long type = radio == 12 ? 10 : radio == 8 ? 6 : radio == 5 ? 4 : radio == 4 ? 3 : 6;
	bars = bars < 0 ? 0 : bars > 4 ? 4 : bars;
	if (publisher == nil) {
		publisher = [[pub_cls alloc] init];
		if (publisher == nil) {
			return;
		}
	}
	NSString *name = registered && op[0] != 0 ? [NSString stringWithUTF8String:op] : nil;
	int reg2 = 0, bars2 = 0, radio2 = 0, dbm2 = 0;
	char op2[128] = "";
	k = sizeof(int); sysctlbyname("kern.hakios.cellular2_registered", &reg2, &k, NULL, 0);
	if (reg2) {
		k = sizeof(int); sysctlbyname("kern.hakios.cellular2_bars", &bars2, &k, NULL, 0);
		k = sizeof(int); sysctlbyname("kern.hakios.cellular2_radio", &radio2, &k, NULL, 0);
		k = sizeof(int); sysctlbyname("kern.hakios.cellular2_dbm", &dbm2, &k, NULL, 0);
		size_t n2 = sizeof(op2) - 1; sysctlbyname("kern.hakios.cellular2_operator", op2, &n2, NULL, 0);
		bars2 = bars2 < 0 ? 0 : bars2 > 4 ? 4 : bars2;
	}
	int dds = kernel_dds();
	long long shown_type1 = (reg2 && dds == 2) ? 0 : type;
	id entry = my_cell_entry(entry_cls, cell_entry_sel, shown_type1, name, nil, reg2 ? @"1" : nil, NO, NO, NO, NO, NO, registered ? 5 : 3, NO,
	    (long long)dbm, (long long)bars, NO);
	if (entry == nil) {
		return;
	}
	id entry2 = nil;
	if (reg2) {
		long long type2 = radio2 == 12 ? 10 : radio2 == 8 ? 6 : radio2 == 5 ? 4 : radio2 == 4 ? 3 : 6;
		long long shown_type2 = (dds == 2) ? type2 : 0;
		NSString *name2 = op2[0] != 0 ? [NSString stringWithUTF8String:op2] : nil;
		entry2 = my_cell_entry(entry_cls, cell_entry_sel, shown_type2, name2, nil, @"2", NO, NO, NO, NO, NO, 5, NO,
		    (long long)dbm2, (long long)bars2, NO);
	}
	Class data_cls = objc_getClass("STStatusBarData");
	BOOL has_sec = data_cls != Nil && class_respondsToSelector(data_cls, sel_registerName("secondaryCellularEntry"));
	[entry retain];
	if (entry2 != nil) [entry2 retain];
	id update = [[^(id data) {
		SEL set = sel_registerName("setEntry:forKey:");

		if (data != nil && [data respondsToSelector:set]) {
			((void (*)(id, SEL, id, id))objc_msgSend)(data, set, entry, @"cellularEntry");
			if (entry2 != nil && has_sec) {
				((void (*)(id, SEL, id, id))objc_msgSend)(data, set, entry2, @"secondaryCellularEntry");
			}
		}
		[entry release];
		if (entry2 != nil) [entry2 release];
	} copy] autorelease];
	((void (*)(id, SEL, id))objc_msgSend)(publisher, sel_registerName("updateDataWithBlock:"), update);
	say("status bar: cellular entry published again (network type %s)", data_switch_on() ? "shown" : "hidden");
}

static void
cellular_mode_changed(void)
{
	id vc = objc_loadWeak(&cc27_last_weak);

	hook_cell_entry();
	if (vc != nil) {
		cc27_apply_now(vc, YES);
		cc27_show_all(vc);
	}
	statusbar_republish();
	data_off_keep();
}

static BOOL my_cc27_toggle(id self, SEL _cmd) { cc27_toggle(self, "Control Center: _toggleState"); return data_switch_on(); }
static void
my_cc27_update(id self, SEL _cmd, BOOL animated)
{
	cc27_remember(self);
	if (orig_cc27_update != NULL) {
		orig_cc27_update(self, _cmd, animated);
	}
	cc27_apply_now(self, animated);
	cc27_show_all(self);
}
static void
my_cc27_private_update(id self, SEL _cmd, BOOL animated)
{
	cc27_remember(self);
	if (orig_cc27_private_update != NULL) {
		orig_cc27_private_update(self, _cmd, animated);
	}
	cc27_apply_now(self, animated);
	cc27_show_all(self);
}
static void my_cc27_tapped(id self, SEL _cmd, id button, id event) { cc27_toggle(self, "Control Center: button tapped"); }
static void my_cc27_primary(id self, SEL _cmd, id view) { cc27_toggle(self, "Control Center: primary action"); }
static void my_cc27_glyph_action(id self, SEL _cmd, id view) { cc27_toggle(self, "Control Center: glyph action"); }
static void my_cc27_round_tapped(id self, SEL _cmd) { cc27_toggle(self, "Control Center: round button tapped"); }

static void
try_cc_hooks(void)
{
	Class cls;

	if (done_cc) {
		return;
	}
	if ((cls = objc_getClass("CCUICellularDataModuleViewController")) != Nil) {         /* iOS 27 */
		done_cc = YES;
		hook_one(object_getClass(cls), "isSupported", "B16@0:8", (IMP)ret_yes, NULL);
		hook_one(cls, "updateStateAnimated:", "v20@0:8B16", (IMP)my_cc27_update, (IMP *)&orig_cc27_update);
		/* (2.1) the private updater (called directly by its observers), its enabled / restricted checks, its toggle */
		hook_one(cls, "_updateStateAnimated:", "v20@0:8B16", (IMP)my_cc27_private_update, (IMP *)&orig_cc27_private_update);
		hook_one(cls, "_isEnabled", "B16@0:8", (IMP)ret_yes, NULL);
		hook_one(cls, "_applyStateWithCapable:enabled:airplaneMode:animated:", "v32@0:8C16C20C24B28", (IMP)my_cc27_apply,
		    (IMP *)&orig_cc27_apply);
		hook_one(cls, "_glyphImageForSignalStrength:", "@24@0:8@16", (IMP)my_cc27_glyph, (IMP *)&orig_cc27_glyph);
		hook_one(cls, "setButtonViewForCollapsedConnectivityModule:", "v24@0:8@16", (IMP)my_set_button_view,
		    (IMP *)&orig_set_button_view);
		hook_one(cls, "setTemplateViewForExpandedConnectivityModule:", "v24@0:8@16", (IMP)my_set_template_view,
		    (IMP *)&orig_set_template_view);
		hook_one(cls, "_isCellularDataRestricted", "B16@0:8", (IMP)ret_no, NULL);
		hook_one(cls, "_toggleState", "B16@0:8", (IMP)my_cc27_toggle, NULL);
		hook_one(cls, "buttonTapped:forEvent:", "v32@0:8@16@24", (IMP)my_cc27_tapped, NULL);
		hook_one(cls, "performPrimaryActionForControlTemplateView:", "v24@0:8@16", (IMP)my_cc27_primary, NULL);
		/* (2026-12-15) the other two ways a tap comes in (24A437 has both): turned into the same toggle */
		hook_one(cls, "performGlyphButtonActionForControlTemplateView:", "v24@0:8@16", (IMP)my_cc27_glyph_action, NULL);
		hook_one(cls, "_buttonViewForCollapsedConnectivityModuleTapped", "v16@0:8", (IMP)my_cc27_round_tapped, NULL);

	static BOOL done_cc_hotspot;
	if (!done_cc_hotspot) {
		static const char *const hs_classes[] = {
			"CCUIConnectivityHotspotViewController",
			"CCUIHotspotModuleViewController",
			"CCUIPersonalHotspotModuleViewController",
		};
		for (size_t i = 0; i < sizeof(hs_classes) / sizeof(hs_classes[0]); i++) {
			Class hcls = objc_getClass(hs_classes[i]);
			if (hcls != Nil) {
				done_cc_hotspot = YES;
				hook_one(object_getClass(hcls), "isSupported", "B16@0:8", (IMP)ret_yes, NULL);
				hook_one(hcls, "_isEnabled", "B16@0:8", (IMP)ret_yes, NULL);
				hook_one(hcls, "isEnabled", "B16@0:8", (IMP)ret_yes, NULL);
				hook_one(hcls, "isDiscoverable", "B16@0:8", (IMP)my_hotspot_enabled, NULL);
				hook_one(hcls, "setDiscoverable:", "v20@0:8B16", (IMP)my_hotspot_set_enabled, NULL);
				say("hotspot: Control Center hooked %s", hs_classes[i]);
				break;
			}
		}
	}
		return;
	}
	if ((cls = objc_getClass("CCUIConnectivityCellularDataViewController")) == Nil) {     /* iOS 16 */
		return;
	}
	done_cc = YES;
	hook_one(object_getClass(cls), "isSupported", "B16@0:8", (IMP)ret_yes, NULL);
	hook_one(cls, "_updateState", "v16@0:8", (IMP)my_cc_update_state, NULL);
	hook_one(cls, "_toggleState", "B16@0:8", (IMP)my_cc_toggle_state, NULL);
}

/*
 * (2026-12-15) Airplane mode to the modem (kern.hakios.cellular_mode bit 1). Settings' and Control Center's airplane switches
 * set it through -[RadiosPreferences setAirplaneMode:] (AppSupport): hooked in both processes, the kernel told after iOS has
 * kept it. In SpringBoard also -[SBAirplaneModeController airplaneModeChanged] (RadiosPreferences' delegate: any change, by
 * any process -- Siri, Shortcuts), and once at its start: iOS's own setting read anew and the kernel told, so a restart
 * with airplane mode on comes up in airplane mode.
 */
static int
ios_airplane(void)
{
	Class cls = objc_getClass("RadiosPreferences");
	SEL get = sel_registerName("airplaneMode");
	id prefs;
	BOOL on;

	if (cls == Nil || ![cls instancesRespondToSelector:get]) {
		return -1;
	}
	prefs = [[cls alloc] init];
	if (prefs == nil) {
		return -1;
	}
	on = ((BOOL (*)(id, SEL))objc_msgSend)(prefs, get);
	[prefs release];
	return on ? 1 : 0;
}

static void
airplane_follow_ios(const char *why)
{
	int on = ios_airplane();

	if (on < 0) {
		say("%s: RadiosPreferences not there: airplane mode not read", why);
		return;
	}
	kernel_mode_set(MODE_AIRPLANE, on == 1, why);
}

static void (*orig_set_airplane)(id, SEL, BOOL);
static void
my_set_airplane(id self, SEL _cmd, BOOL on)
{
	orig_set_airplane(self, _cmd, on);
	kernel_mode_set(MODE_AIRPLANE, on, on ? "airplane mode on (setAirplaneMode:)" : "airplane mode off (setAirplaneMode:)");
}

static void (*orig_set_airplane_nm)(id, SEL, BOOL);
static void
my_set_airplane_nm(id self, SEL _cmd, BOOL on)
{
	orig_set_airplane_nm(self, _cmd, on);
	kernel_mode_set(MODE_AIRPLANE, on, on ? "airplane mode on (setAirplaneModeWithoutMirroring:)" :
	    "airplane mode off (setAirplaneModeWithoutMirroring:)");
}

static void (*orig_sb_airplane_changed)(id, SEL);
static void
my_sb_airplane_changed(id self, SEL _cmd)
{
	orig_sb_airplane_changed(self, _cmd);
	dispatch_async(dispatch_get_main_queue(), ^{
		@autoreleasepool {
			airplane_follow_ios("airplane mode changed (SpringBoard)");
		}
	});
}

/* a BOOL setter hooked whether the runtime spells its BOOL B or c */
static void
hook_bool_setter(Class cls, const char *name, IMP mine, IMP *orig)
{
	Method m = class_getInstanceMethod(cls, sel_registerName(name));
	const char *types = m ? method_getTypeEncoding(m) : NULL;

	hook_one(cls, name, types != NULL && strcmp(types, "v20@0:8c16") == 0 ? "v20@0:8c16" : "v20@0:8B16", mine, orig);
}

static void
try_airplane_hooks(void)
{
	static BOOL done_radios, done_sb;
	Class cls;

	if (!done_radios && (cls = objc_getClass("RadiosPreferences")) != Nil) {
		done_radios = YES;
		hook_bool_setter(cls, "setAirplaneMode:", (IMP)my_set_airplane, (IMP *)&orig_set_airplane);
		hook_bool_setter(cls, "setAirplaneModeWithoutMirroring:", (IMP)my_set_airplane_nm, (IMP *)&orig_set_airplane_nm);
	}
	if (!done_sb && strcmp(getprogname(), "SpringBoard") == 0 && (cls = objc_getClass("SBAirplaneModeController")) != Nil) {
		done_sb = YES;
		hook_one(cls, "airplaneModeChanged", "v16@0:8", (IMP)my_sb_airplane_changed, (IMP *)&orig_sb_airplane_changed);
	}
}

static BOOL in_springboard;
static BOOL in_preferences;

static void
image_added(const struct mach_header *mh, intptr_t slide)
{
	try_airplane_hooks();
	if (in_springboard) {
		try_cc_hooks();
	} else {
		try_hooks();
	}
}

/*
 * (12-11, all299) the Cellular / Personal Hotspot rows still went GREY a few minutes in (owner: at Settings' list refresh),
 * after all274 answered the CommCenter calls. Settings 27's SettingsApp.CellularTelephonyStateSnapshot (Preferences
 * +0x3b118, returned packed in x0) = airplaneModeEnabled (byte 0, from data settings), simIsMissing (byte 1, provider byte
 * +0x78), simIsRequired (2), basebandRadioModuleIsDead (3), cellularDataEnabled (4), simNotSupported (byte 5 = none of
 * provider bytes +0x48/+0x58/+0x68 set), personalHotspotState (6). The two SIM fields come from subscription state that
 * never arrives here (no CommCenter): at the refresh they say "SIM missing / not supported" -> rows grey. The SIM is real
 * and works (calls, SMS, data), so those two are fixed to false IN PLACE (two instructions, each checked first; iOS 27.0
 * 24A437's Preferences only). Airplane mode, the data switch and the hotspot state stay as Settings computes them.
 */
#include <mach/mach.h>
#include <mach-o/loader.h>
#include <libkern/OSCacheControl.h>

static void
keep_sim_fields(void)
{
	struct { uint32_t off, was, now; const char *what; } patch[] = {
		{ 0x3b25c, 0x9a8913f8u, 0xaa1f03f8u, "simNotSupported (csel x24 -> mov x24, xzr)" },
		{ 0x3b2cc, 0x9a9f116bu, 0xaa1f03ebu, "simIsMissing (csel x11 -> mov x11, xzr)" },
	};
	const struct mach_header *mh = NULL;

	for (uint32_t i = 0; i < _dyld_image_count(); i++) {
		const char *n = _dyld_get_image_name(i);
		size_t l = n ? strlen(n) : 0;

		if (l > 28 && strcmp(n + l - 28, "/Preferences.app/Preferences") == 0) {
			mh = _dyld_get_image_header(i);
			break;
		}
	}
	if (mh == NULL) {
		say("sim fields: Settings' executable not found: left alone");
		return;
	}
	BOOL matched = (*(const uint32_t *)((uintptr_t)mh + patch[0].off) == patch[0].was &&
	    *(const uint32_t *)((uintptr_t)mh + patch[1].off) == patch[1].was);
	if (!matched && mh->magic == MH_MAGIC_64) {
		/* iOS 27.3.1 (24C101)+: scan __TEXT,__text for the exact instruction pair within 0x100 bytes. */
		const struct mach_header_64 *mh64 = (const struct mach_header_64 *)mh;
		const uint8_t *lc = (const uint8_t *)(mh64 + 1);
		uint32_t found0 = 0, found1 = 0, hits = 0;

		for (uint32_t i = 0; i < mh64->ncmds; i++) {
			const struct load_command *cmd = (const struct load_command *)lc;
			if (cmd->cmd == LC_SEGMENT_64) {
				const struct segment_command_64 *seg = (const struct segment_command_64 *)lc;
				if (strcmp(seg->segname, "__TEXT") == 0) {
					const struct section_64 *sec = (const struct section_64 *)(seg + 1);
					for (uint32_t s = 0; s < seg->nsects; s++) {
						if (strcmp(sec[s].sectname, "__text") == 0 && sec[s].size >= 8) {
							uint32_t start = sec[s].offset;
							uint32_t end = start + (uint32_t)sec[s].size;
							for (uint32_t off = start; off + 4 <= end; off += 4) {
								if (*(const uint32_t *)((uintptr_t)mh + off) == patch[0].was) {
									uint32_t lim = (off + 0x100u < end) ? off + 0x100u : end;
									for (uint32_t off2 = off + 4; off2 + 4 <= lim; off2 += 4) {
										if (*(const uint32_t *)((uintptr_t)mh + off2) == patch[1].was) {
											found0 = off;
											found1 = off2;
											hits++;
											break;
										}
									}
								}
							}
						}
					}
				}
			}
			lc += cmd->cmdsize;
		}
		if (hits == 1) {
			patch[0].off = found0;
			patch[1].off = found1;
			matched = YES;
			say("sim fields: located 24A437 pair in __TEXT,__text at +0x%x / +0x%x", found0, found1);
		} else {
			say("sim fields: +0x%x is not 24A437 (%08x) and __TEXT,__text scan found %u matches: NOTHING patched",
			    patch[0].off, *(const uint32_t *)((uintptr_t)mh + patch[0].off), hits);
			return;
		}
	}
	if (!matched) {
		return;
	}
	for (size_t k = 0; k < sizeof(patch) / sizeof(patch[0]); k++) {
		uintptr_t a = (uintptr_t)mh + patch[k].off;
		vm_address_t page = (vm_address_t)a & ~(vm_address_t)(vm_page_size - 1);
		kern_return_t kr = vm_protect(mach_task_self(), page, vm_page_size, false, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);

		if (kr != KERN_SUCCESS) {
			say("sim fields: %s: page not writable (%d)", patch[k].what, kr);
			continue;
		}
		*(volatile uint32_t *)a = patch[k].now;
		kr = vm_protect(mach_task_self(), page, vm_page_size, false, VM_PROT_READ | VM_PROT_EXECUTE);
		sys_icache_invalidate((void *)a, 4);
		say("sim fields: %s: patched%s", patch[k].what, kr == KERN_SUCCESS ? "" : " (protection not put back)");
	}
}

__attribute__((constructor)) static void
hakios_cellular_init(void)
{
	in_springboard = strcmp(getprogname(), "SpringBoard") == 0;
	if (in_springboard) {
		try_cc_hooks();
		try_airplane_hooks();
		_dyld_register_func_for_add_image(image_added);
		say("built in (libhakios-cellular) in SpringBoard (Control Center's cellular button %s)", done_cc ? "hooked" : "later");
		{
			/* (2026-12-15) a change of mobile data / airplane mode made in Settings: Control Center and the status bar follow */
			int token;

			notify_register_dispatch("com.ioshyper.cellular.mode", &token, dispatch_get_main_queue(), ^(int t) {
				@autoreleasepool {
					cellular_mode_changed();
				}
			});
			dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
				@autoreleasepool {
					hook_cell_entry();
				}
			});
			/*
			 * (2026-12-16) the SIM taken out or put in: sb_cellular.c publishes when bars, name or type change, and the
			 * modem may have said "not registered" before the empty slot was seen
			 */
			static dispatch_source_t watch;

			watch = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
			dispatch_source_set_timer(watch, dispatch_time(DISPATCH_TIME_NOW, 12 * (int64_t)NSEC_PER_SEC), 5 * NSEC_PER_SEC,
			    NSEC_PER_SEC);
			dispatch_source_set_event_handler(watch, ^{
				static bool was;
				bool now = no_service();

				if (now != was) {
					was = now;
					@autoreleasepool {
						statusbar_republish();
					}
				}
			});
			dispatch_resume(watch);
		}
		/*
		 * (2026-12-15) airplane mode as iOS kept it, to the kernel (a restart with it on stays in airplane mode); (2026-12-21)
		 * and mobile data off, as SpringBoard kept it
		 */
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
			@autoreleasepool {
				data_off_restore();
				airplane_follow_ios("SpringBoard started");
			}
		});
		return;
	}
	in_preferences = strcmp(getprogname(), "Preferences") == 0;
	/* owned (no ARC here): they live as long as the process */
	ours = [[NSSet alloc] initWithObjects:@"cellular-data", @"personal-hotspot", nil];
	asked = [[NSMutableSet alloc] init];
	ct_seen = [[NSMutableSet alloc] init];
	/* (the carrier bundle looked up from the start: About's first question comes early) */
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ @autoreleasepool { find_carrier_bundle(); } });
	try_hooks();
	try_airplane_hooks();
	_dyld_register_func_for_add_image(image_added);
	say("built in (libhakios-cellular) in %s (capabilities %s)", getprogname(), done_caps ? "hooked" : "later");
	/* (12-01) the Cellular / Personal Hotspot rows, described when they change and kept usable -- Settings only */
	if (in_preferences) {
		start_row_watch();
		keep_sim_fields();
	}
}


/*
 * (12-09, all274) Settings 27 asks CommCenter through CoreTelephony's C calls (CTServerConnection), not CoreTelephonyClient:
 * its CellularTelephonyStateSnapshot comes from the bytes these three fill. With no CommCenter each one errs, the bytes stay 0,
 * and the snapshot says "not available": the Cellular and Personal Hotspot rows go at Settings' next refresh. Interposed by
 * dyld (this library is inserted): the real call first, and when it errs, success with what a working phone answers.
 */
typedef struct { int32_t domain; int32_t error; } hk_ct_error_t;
extern hk_ct_error_t _CTServerConnectionGetCellularDataSettings(void *, uint8_t *, uint8_t *, uint8_t *) __attribute__((weak_import));
extern hk_ct_error_t _CTServerConnectionGetRadioModuleIsDead(void *, uint8_t *) __attribute__((weak_import));
extern hk_ct_error_t _CTServerConnectionIsUserIdentityModuleRequired(void *, uint8_t *) __attribute__((weak_import));

static void
hk_ct_said(const char *call, hk_ct_error_t real, const char *answer)
{
	static int told[3];
	static int32_t last[3] = { -1, -1, -1 };
	int i = call[0] == 'd' ? 0 : call[0] == 'r' ? 1 : 2;

	if (told[i] < 3 || real.domain != last[i]) {
		told[i]++;
		last[i] = real.domain;
		say("CT: %s -> err %d/%d: %s", call, real.domain, real.error, answer);
	}
}

static hk_ct_error_t
hk_ct_data_settings(void *conn, uint8_t *a, uint8_t *b, uint8_t *c)
{
	hk_ct_error_t r = _CTServerConnectionGetCellularDataSettings(conn, a, b, c);

	if (r.domain == 0) {
		hk_ct_said("data settings", r, "CommCenter's own answer");
		return r;
	}
	/*
	 * (2026-12-15) b = mobile data on, c = airplane mode (Settings' snapshot, Preferences +0x3b27c..0x3b2e8: byte 4
	 * cellularDataEnabled from b, byte 0 airplaneModeEnabled from c): from kern.hakios.cellular_mode, no longer fixed at 1 / 0
	 */
	int mode = kernel_mode();
	uint8_t on = (mode & MODE_DATA_OFF) ? 0 : 1, airplane = (mode & MODE_AIRPLANE) ? 1 : 0;

	if (a != NULL) *a = 1;
	if (b != NULL) *b = on;
	if (c != NULL) *c = airplane;
	hk_ct_said("data settings", r, on && !airplane ? "answered here (1 1 0)" : !on && !airplane ? "answered here (1 0 0)" :
	    on ? "answered here (1 1 1)" : "answered here (1 0 1)");
	return (hk_ct_error_t){ 0, 0 };
}

static hk_ct_error_t
hk_ct_radio_dead(void *conn, uint8_t *dead)
{
	hk_ct_error_t r = _CTServerConnectionGetRadioModuleIsDead(conn, dead);

	if (r.domain == 0) {
		hk_ct_said("radio dead", r, "CommCenter's own answer");
		return r;
	}
	if (dead != NULL) *dead = 0;
	hk_ct_said("radio dead", r, "answered here (alive)");
	return (hk_ct_error_t){ 0, 0 };
}

static hk_ct_error_t
hk_ct_sim_required(void *conn, uint8_t *required)
{
	hk_ct_error_t r = _CTServerConnectionIsUserIdentityModuleRequired(conn, required);

	if (r.domain == 0) {
		hk_ct_said("sim required", r, "CommCenter's own answer");
		return r;
	}
	if (required != NULL) *required = 1;
	hk_ct_said("sim required", r, "answered here (yes)");
	return (hk_ct_error_t){ 0, 0 };
}

/*
 * (12-11, all300) with all299 Cellular stays, Personal Hotspot alone still goes grey (owner). Its snapshot field
 * (personalHotspotState) = unavailable when Netrb's global service state (first word) is below 1022 or its second word
 * is 4; 1022 = off, 1023 = on (Preferences +0x3b20c..0x3b2ac). Netrb answers "unavailable" here (no CommCenter behind
 * it). The real answer first; when it says unavailable, "off" instead (the Hotspot pane is our own, display-only).
 */
extern int _NETRBClientGetGlobalServiceState(void *, uint32_t *, uint32_t *) __attribute__((weak_import));
extern int _NETRBClientSetGlobalServiceState(void *, uint32_t) __attribute__((weak_import));

static int
hk_netrb_state(void *client, uint32_t *state, uint32_t *detail)
{
	static int told;
	static uint32_t last_state = 0xffffffffu, last_detail = 0xffffffffu;
	int r = _NETRBClientGetGlobalServiceState(client, state, detail);
	uint32_t s = state != NULL ? *state : 0, d = detail != NULL ? *detail : 0;
	bool fix = state != NULL && (s < 1022 || (detail != NULL && d == 4));

	if (fix) {
		*state = hk_hotspot_on ? 1023u : 1022u;
		if (detail != NULL && d == 4) {
			*detail = 0;
		}
	}
	if (told < 3 || s != last_state || d != last_detail) {
		told++;
		last_state = s;
		last_detail = d;
		say("NETRB: hotspot state %u/%u (ret %d): %s", s, d, r,
		    fix ? (hk_hotspot_on ? "answered here (on)" : "answered here (off)") : "Netrb's own answer");
	}
	return r;
}

static int
hk_netrb_set_state(void *client, uint32_t state)
{
	int r = _NETRBClientSetGlobalServiceState ? _NETRBClientSetGlobalServiceState(client, state) : 0;

	if (state == 1022u || state == 1023u) {
		hk_hotspot_on = (state == 1023u);
		say("NETRB: set hotspot state %u (orig ret %d) -> %s", state, r, hk_hotspot_on ? "on" : "off");
		notify_post("com.ioshyper.hotspot.mode");
		return 1;
	}
	return r;
}

/*
 * (2026-12-15) About's "Modem Firmware" row is MobileGestalt's BasebandFirmwareVersion: nil here (no baseband daemon). When
 * the real answer is nil, the modem's own revision instead (kern.hakios.cellular_fw, read by the kernel from the modem).
 * Asked by name or by its hidden key, base64(MD5("MGCopyAnswer" + name))[:22].
 */
extern CFTypeRef MGCopyAnswer(CFStringRef, CFDictionaryRef) __attribute__((weak_import));
extern CFTypeRef MGCopyAnswerWithError(CFStringRef, CFDictionaryRef, int *) __attribute__((weak_import));

static CFTypeRef
hk_mg_firmware(CFStringRef question)
{
	static int told;
	char fw[256] = "";
	size_t n = sizeof(fw) - 1;

	if (question == NULL || (CFStringCompare(question, CFSTR("BasebandFirmwareVersion"), 0) != kCFCompareEqualTo &&
	    CFStringCompare(question, CFSTR("PQzmRjKVMistuIVsqs6QXA"), 0) != kCFCompareEqualTo)) {
		return NULL;
	}
	if (sysctlbyname("kern.hakios.cellular_fw", fw, &n, NULL, 0) != 0 || fw[0] == 0) {
		if (told++ < 3) say("About: Modem Firmware asked, the modem's revision not known yet");
		return NULL;
	}
	if (told++ < 3) say("About: Modem Firmware answered here: %s", fw);
	return CFStringCreateWithCString(kCFAllocatorDefault, fw, kCFStringEncodingUTF8);
}

/* the modem's revision as About shows it: its last part ("MPSS.DE.9.0-01805.10") when there is one */
static CFStringRef
hk_fw_short(void)
{
	char fw[256] = "";
	size_t n = sizeof(fw) - 1;
	const char *last;

	if (sysctlbyname("kern.hakios.cellular_fw", fw, &n, NULL, 0) != 0 || fw[0] == 0) {
		return NULL;
	}
	last = strrchr(fw, ':');
	if (last != NULL && strncmp(last + 1, "MPSS", 4) == 0) {
		return CFStringCreateWithCString(kCFAllocatorDefault, last + 1, kCFStringEncodingUTF8);
	}
	return CFStringCreateWithCString(kCFAllocatorDefault, fw, kCFStringEncodingUTF8);
}

/*
 * About's "Modem Firmware" is _CTServerConnectionCopyFirmwareVersion (AboutSettings looks it up by name): CommCenter's
 * answer first; when it errs or gives nothing, the modem's own revision (short form)
 */
extern hk_ct_error_t _CTServerConnectionCopyFirmwareVersion(void *, CFStringRef *) __attribute__((weak_import));

static hk_ct_error_t
hk_ct_firmware(void *conn, CFStringRef *version)
{
	static int told;
	hk_ct_error_t r = _CTServerConnectionCopyFirmwareVersion(conn, version);
	CFStringRef mine;

	if (r.domain == 0 && version != NULL && *version != NULL && CFStringGetLength(*version) > 0) {
		if (told++ < 2) say("About: Modem Firmware: CommCenter's own answer");
		return r;
	}
	if (version == NULL || (mine = hk_fw_short()) == NULL) {
		if (told++ < 2) say("About: Modem Firmware asked (err %d/%d): the modem's revision not known", r.domain, r.error);
		return r;
	}
	if (*version != NULL) CFRelease(*version);
	*version = mine;
	if (told++ < 2) say("About: Modem Firmware answered here (CommCenter err %d/%d)", r.domain, r.error);
	return (hk_ct_error_t){ 0, 0 };
}

/* an empty string counts as no answer (BasebandFirmwareVersion may be "" with no baseband daemon) */
static CFTypeRef
hk_mg_or_firmware(CFTypeRef r, CFStringRef question)
{
	if (r != NULL && CFGetTypeID(r) == CFStringGetTypeID() && CFStringGetLength((CFStringRef)r) == 0) {
		CFTypeRef mine = hk_mg_firmware(question);

		if (mine != NULL) {
			CFRelease(r);
			return mine;
		}
	}
	return r;
}

/*
 * Settings on iOS 27.3.1 (24C101) checks cellular/baseband availability directly via MobileGestalt
 * (both plain capability names and their obfuscated base64(MD5("MGCopyAnswer"+name))[:22] keys)
 * rather than only through PSCapabilityManager. Answer YES in Preferences for cellular capabilities.
 */
static BOOL
hk_mg_is_cellular_cap(CFStringRef q)
{
	if (q == NULL) {
		return NO;
	}
	static CFStringRef keys[14];
	static dispatch_once_t once;
	dispatch_once(&once, ^{
		keys[0] = CFSTR("cellular-data");
		keys[1] = CFSTR("L5al7b+7JATD/izSJeH0aQ");   /* cellular-data */
		keys[2] = CFSTR("personal-hotspot");
		keys[3] = CFSTR("wlxZYdEZITDTzgs/OnnV+Q");   /* personal-hotspot */
		keys[4] = CFSTR("HasBaseband");
		keys[5] = CFSTR("AJFQheZDyUbvI6RmBMT9Cg");   /* HasBaseband */
		keys[6] = CFSTR("CellularTelephonyCapability");
		keys[7] = CFSTR("ebyBs0j3KAquBsgcfrNZIg");   /* CellularTelephonyCapability */
		keys[8] = CFSTR("telephony");
		keys[9] = CFSTR("ZApuwHXWV8RCz0iVzMnqLw");   /* telephony */
		keys[10] = CFSTR("any-telephony");
		keys[11] = CFSTR("NrXe/KHDNhJ4r2SC2bMQyA");  /* any-telephony */
		keys[12] = CFSTR("sms");
		keys[13] = CFSTR("OPzhvROZUqCZhgYMyve5BA");  /* sms */
	});
	for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
		if (CFEqual(q, keys[i])) {
			return YES;
		}
	}
	return NO;
}

static void
hk_mg_log_cellular_yes(const char *fn, CFStringRef q)
{
	static int said;
	if (said++ < 12) {
		char buf[64];
		if (!CFStringGetCString(q, buf, sizeof(buf), kCFStringEncodingUTF8)) {
			strlcpy(buf, "?", sizeof(buf));
		}
		say("Preferences MG %s(%s) -> YES", fn, buf);
	}
}

static CFTypeRef
hk_mg_copy_answer(CFStringRef question, CFDictionaryRef options)
{
	CFTypeRef r = MGCopyAnswer(question, options);

	if (in_preferences && hk_mg_is_cellular_cap(question) && (r == NULL || r == kCFBooleanFalse)) {
		if (r != NULL) CFRelease(r);
		hk_mg_log_cellular_yes("CopyAnswer", question);
		return CFRetain(kCFBooleanTrue);
	}
	if (r == NULL) r = hk_mg_firmware(question);
	return hk_mg_or_firmware(r, question);
}

static CFTypeRef
hk_mg_copy_answer_err(CFStringRef question, CFDictionaryRef options, int *error)
{
	CFTypeRef r = MGCopyAnswerWithError(question, options, error);

	if (in_preferences && hk_mg_is_cellular_cap(question) && (r == NULL || r == kCFBooleanFalse)) {
		if (r != NULL) CFRelease(r);
		if (error != NULL) *error = 0;
		hk_mg_log_cellular_yes("CopyAnswerWithError", question);
		return CFRetain(kCFBooleanTrue);
	}
	if (r == NULL && (r = hk_mg_firmware(question)) != NULL && error != NULL) {
		*error = 0;
	}
	return hk_mg_or_firmware(r, question);
}

/*
 * About adds its SEID row when MobileGestalt says the phone has a
 * secure element (Apple Pay's chip). Answered YES for the About page's own question only: no number is made up (the row's
 * detail page asks the NFC daemon, which is not here, and stays empty), and nothing else (Wallet) is told there is one.
 */
extern bool MGGetBoolAnswer(CFStringRef) __attribute__((weak_import));

static bool
hk_mg_bool(CFStringRef question)
{
	bool r = MGGetBoolAnswer(question);

	if (!r && in_preferences) {
		if (hk_mg_is_cellular_cap(question)) {
			hk_mg_log_cellular_yes("GetBoolAnswer", question);
			return true;
		}
		static int false_logged;
		if (question != NULL && false_logged++ < 24) {
			char buf[64];
			if (CFStringGetCString(question, buf, sizeof(buf), kCFStringEncodingUTF8)) {
				say("Preferences MG GetBoolAnswer(%s) -> false", buf);
			}
		}
	}
	if (!r && question != NULL && CFEqual(question, CFSTR("SecureElement")) && from_about(__builtin_return_address(0))) {
		static int said;

		if (said++ < 2) say("About: SecureElement answered YES for the About page (the SEID row)");
		return true;
	}
	return r;
}

__attribute__((used)) static struct { const void *replacement, *replacee; } hk_ct_interpose[] __attribute__((section("__DATA,__interpose"))) = {
	{ (const void *)hk_ct_data_settings, (const void *)_CTServerConnectionGetCellularDataSettings },
	{ (const void *)hk_ct_radio_dead, (const void *)_CTServerConnectionGetRadioModuleIsDead },
	{ (const void *)hk_ct_sim_required, (const void *)_CTServerConnectionIsUserIdentityModuleRequired },
	{ (const void *)hk_netrb_state, (const void *)_NETRBClientGetGlobalServiceState },
	{ (const void *)hk_netrb_set_state, (const void *)_NETRBClientSetGlobalServiceState },
	{ (const void *)hk_ct_firmware, (const void *)_CTServerConnectionCopyFirmwareVersion },
	{ (const void *)hk_mg_bool, (const void *)MGGetBoolAnswer },
	{ (const void *)hk_mg_copy_answer, (const void *)MGCopyAnswer },
	{ (const void *)hk_mg_copy_answer_err, (const void *)MGCopyAnswerWithError },
};

/* (2026-12-15) the carrier name for Abouts equipment info: as the About pages own carrier row */
static NSString *
about_carrier_name_for_slot(int slot)
{
	int idx = (slot == 2) ? 1 : 0;

	return slot_bundles[idx].name ?: modem_operator_for_slot(slot);
}
