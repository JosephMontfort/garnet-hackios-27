/*
 * libhakios-backlight.dylib: inside SpringBoard, a display that says it has changed mode.
 *
 * BacklightServicesHost asks CoreBrightness to take the panel to a display mode (on, dimmed, off:
 * -[BLSHOSDisplayInterface transitionToDisplayMode:withDuration:didChangeAlwaysOnBrightnessCurve:])
 * and waits for -[BLSHOSDisplayInterface didCompleteTransitionToDisplayMode:withError:]. That answer
 * comes from the display driver through CoreBrightness, and this phone's panel has no such driver:
 * the panel is on all the time and nothing ever answers. Darwin 27's backlight watchdog then aborts
 * SpringBoard ("BLS CB_DM watchdog: OSDI:...:LCD transitionToDisplayMode:ActiveOn withDuration:0.167400s"),
 * over and over, and the screen stays black.
 *
 * Here the request still goes where it went, and once its ramp is over the interface is told it is
 * done on SpringBoard's main queue, as the driver would. A transition that a newer one replaces before
 * its ramp is over is told done as the newer one begins: each is told in the order it was asked for, and
 * the mode Darwin hears completed last is the one it asked for last (a short "on" after a long "off"
 * would otherwise be completed first, and the stale "off" after it).
 *
 * With display modes that complete, SpringBoard's idle timer does what it does on a phone: the lock
 * screen dims and goes dark some ten seconds after the last touch. On this phone that came seconds after
 * the first frame (the user interface takes minutes to come up), and the panel cannot really dim. Every
 * timeout of -[SBBacklightIdleTimer _effectiveTimeoutForBaseTimeout:] (dim, sleep) is a day longer:
 * the screen stays lit until the side button turns it off.
 *
 * The panel follows the display mode as well, through the kernel's backlight (hw.backlight.power,
 * Documentation/backlight.md): a mode named Off makes the panel dark when its ramp is over, one with Dim in
 * its name dims it, any other lights it at once. The names are Darwin's own (its function that names a mode,
 * the one the watchdog's "ActiveOn" comes from), so no number of Apple's enumeration is assumed; where that
 * function is not found the panel is left as it is. Boot-arg bl_trace=1 logs every mode asked for.
 *
 * Methods are found by name and checked by their type encoding; a build where they differ is left
 * alone and says so.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <notify.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

typedef void (*transition_fn)(id, SEL, long long, double, id);
typedef void (*complete_fn)(id, SEL, long long, id);

typedef double (*timeout_fn)(id, SEL, double);

typedef CFStringRef (*mode_name_fn)(long long);

static transition_fn original_transition;
static mode_name_fn mode_name;
static bool trace;
static timeout_fn original_timeout;
static SEL complete_sel;

static void
say(const char *text)
{
	write(2, text, strlen(text));
}

/*
 * a method's type encoding without the offsets ("v40@0:8q16d24@?32" -> "v@:qd@?"); what is checked:
 * (mode, ramp duration, the block told of a new always-on brightness curve) and (mode, error)
 */
static bool
types_of(Method m, char *out, size_t size)
{
	const char *t = method_getTypeEncoding(m);
	size_t n = 0;

	if (t == NULL) {
		return false;
	}
	for (; *t != '\0' && n + 1 < size; t++) {
		if (*t < '0' || *t > '9') {
			out[n++] = *t;
		}
	}
	out[n] = '\0';
	return true;
}

/* the mode: an integer of either width */
static bool
is_integer(char c)
{
	return c == 'q' || c == 'Q' || c == 'i' || c == 'I';
}

/* the kernel's backlight: 0 dark, 1 lit, 2 dimmed (nothing happens where the kernel has none) */
static void
set_power(int power)
{
	sysctlbyname("hw.backlight.power", NULL, NULL, &power, sizeof(power));
}

/* what a display mode means for the panel, by Darwin's name for it: -1 when it cannot be told */
static int
power_for(long long mode)
{
	char name[64] = "";
	CFStringRef text = mode_name ? mode_name(mode) : NULL;
	int power = -1;

	if (text != NULL && CFGetTypeID(text) == CFStringGetTypeID()) {
		CFStringGetCString(text, name, sizeof(name), kCFStringEncodingUTF8);
		power = strstr(name, "Off") != NULL ? 0 : strstr(name, "Dim") != NULL ? 2 : 1;
	}
	static uint32_t power_logged;

	if (trace || power_logged < 24) {
		char line[128];

		power_logged++;
		snprintf(line, sizeof(line), "hakios: SpringBoard: display mode %lld (%s): panel %s\n", mode, name[0] ? name : "?",
		    power == 0 ? "dark" : power == 2 ? "dimmed" : power == 1 ? "lit" : "left alone");
		say(line);
	}
	return power;
}

static bool mode_is_32;                 /* the methods take the mode as a 32-bit integer (their type says i or I) */
static volatile long transitions;       /* how many have begun: a ramp's end acts only if no other began since */
static volatile long last_display_mode = -1;
static volatile int last_display_power = 1;
static volatile long completed_count;
static uint32_t complete_logged;

/*
 * The transition whose completion has not been told yet: at most one, the newest; touched on the main queue only.
 * Its interface is kept (retained) until it is told.
 */
static struct {
	id interface;
	long long mode;
	long number;                    /* its place in `transitions`; 0: none */
} pending;
static long begun;                      /* the newest transition the main queue has taken in */

static void
complete(id interface, long long mode)
{
	long done = __atomic_add_fetch(&completed_count, 1, __ATOMIC_SEQ_CST);

	if (trace || complete_logged < 24) {
		char line[128];

		complete_logged++;
		snprintf(line, sizeof(line), "hakios: SpringBoard: display mode %lld completed (#%ld)\n", mode, done);
		say(line);
	}
	((complete_fn)objc_msgSend)(interface, complete_sel, mode, nil);
	CFRelease((CFTypeRef)interface);
}

/* (cleared before the interface is told: what it does then may begin the next transition) */
static void
complete_pending(void)
{
	id interface = pending.interface;

	if (pending.number == 0) {
		return;
	}
	pending.number = 0;
	pending.interface = nil;
	complete(interface, pending.mode);
}

static void
transition(id self, SEL selector, long long mode, double duration, id curve_changed)
{
	int power;
	long mine;

	if (mode_is_32) {
		mode = (int)mode;               /* (the upper half of the register is not the method's to read) */
	}
	power = power_for(mode);
	__atomic_store_n(&last_display_mode, (long)mode, __ATOMIC_SEQ_CST);
	if (power >= 0) {
		__atomic_store_n(&last_display_power, power, __ATOMIC_SEQ_CST);
	}
	mine = __atomic_add_fetch(&transitions, 1, __ATOMIC_SEQ_CST);
	if (power > 0) {
		set_power(power);               /* lit or dimmed from the start of the ramp */
	}
	original_transition(self, selector, mode, duration, curve_changed);
	/* (the object kept until its transition has been told complete: a block of C does not keep it) */
	CFRetain((CFTypeRef)self);
	/*
	 * The one this replaces is told now, ahead of this one: the main queue runs this before the end of this one's
	 * ramp, which is put on it after. One that comes in behind a newer one (begun on another thread) is told at once.
	 */
	dispatch_async(dispatch_get_main_queue(), ^{
		if (mine < begun) {
			complete(self, mode);
			return;
		}
		begun = mine;
		complete_pending();
		pending.interface = self;
		pending.mode = mode;
		pending.number = mine;
	});
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(duration * 1e9)),
	    dispatch_get_main_queue(), ^{
		if (pending.number != mine) {
			return;                 /* replaced, and told so when the next one began */
		}
		/*
		 * (dark once the ramp is over -- unless the display was turned on again meanwhile: an "off" whose ramp ends after
		 * an "on" would leave the panel dark with Darwin believing it lit)
		 */
		if (power == 0 && __atomic_load_n(&transitions, __ATOMIC_SEQ_CST) == mine) {
			set_power(0);
		}
		complete_pending();
	});
}

/* Darwin's function that names a display mode, by the names it has had */
static void
mode_name_init(void)
{
	static const char *const names[] = {
		"NSStringFromBLSBacklightDisplayMode", "NSStringFromBLSDisplayMode", "NSStringFromBLSHDisplayMode",
		"BLSBacklightDisplayModeDescription",
	};
	char arguments[3072], line[160];
	size_t size = sizeof(arguments) - 1;

	memset(arguments, 0, sizeof(arguments));
	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0) {
		arguments[sizeof(arguments) - 1] = '\0';
		trace = strstr(arguments, "bl_trace=1") != NULL;
	}
	for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]) && mode_name == NULL; i++) {
		mode_name = (mode_name_fn)dlsym(RTLD_DEFAULT, names[i]);
		if (mode_name != NULL) {
			snprintf(line, sizeof(line), "hakios: SpringBoard: display modes named by %s: the panel follows them\n", names[i]);
			say(line);
		}
	}
	if (mode_name == NULL) {
		say("hakios: SpringBoard: no function that names a display mode: the panel does not follow them\n");
	}
}

static id
shared_of(const char *cls_name, const char *sel1, const char *sel2)
{
	Class c = objc_getClass(cls_name);
	SEL s;

	if (c == NULL) {
		return nil;
	}
	if (sel1 != NULL && (s = sel_registerName(sel1)) != NULL && class_getClassMethod(c, s) != NULL) {
		id obj = ((id (*)(Class, SEL))objc_msgSend)(c, s);
		if (obj != nil) {
			return obj;
		}
	}
	if (sel2 != NULL && (s = sel_registerName(sel2)) != NULL && class_getClassMethod(c, s) != NULL) {
		return ((id (*)(Class, SEL))objc_msgSend)(c, s);
	}
	return nil;
}

static long long
call_ll(id obj, const char *sel_name, long long fallback)
{
	SEL s = sel_registerName(sel_name);
	Method m;
	char t[16] = "";

	if (obj == nil) {
		return fallback;
	}
	m = class_getInstanceMethod(object_getClass(obj), s);
	if (m == NULL || !types_of(m, t, sizeof(t)) || t[1] != '@' || t[2] != ':') {
		return fallback;
	}
	if (t[0] == 'B' || t[0] == 'c') {
		return ((bool (*)(id, SEL))objc_msgSend)(obj, s) ? 1 : 0;
	}
	if (is_integer(t[0])) {
		return ((long long (*)(id, SEL))objc_msgSend)(obj, s);
	}
	return fallback;
}

static void
log_wake_methods(const char *cls_name)
{
	Class c = objc_getClass(cls_name);
	unsigned int count = 0;
	Method *list;
	char line[256];
	int pos;

	if (c == NULL) {
		snprintf(line, sizeof(line), "hakios: SpringBoard: wake-diag: class %s missing\n", cls_name);
		say(line);
		return;
	}
	list = class_copyMethodList(c, &count);
	pos = snprintf(line, sizeof(line), "hakios: SpringBoard: wake-diag: %s:", cls_name);
	for (unsigned int i = 0; i < count && pos < (int)sizeof(line) - 2; i++) {
		const char *n = sel_getName(method_getName(list[i]));

		if (n != NULL && (strstr(n, "turnOn") != NULL || strstr(n, "BacklightState") != NULL ||
		    strstr(n, "Wake") != NULL || strstr(n, "wake") != NULL || strstr(n, "Unblank") != NULL ||
		    strstr(n, "Active") != NULL || strstr(n, "ScreenOn") != NULL)) {
			int rem = (int)sizeof(line) - pos - 2;
			int w = snprintf(line + pos, (size_t)rem + 1, " %s", n);
			if (w <= 0) {
				break;
			}
			pos += w < rem ? w : rem;
		}
	}
	if (list != NULL) {
		free(list);
	}
	snprintf(line + pos, sizeof(line) - (size_t)pos, "\n");
	say(line);
}

static void
try_wake_fallback(void)
{
	static uint32_t diag_logged;
	id bl = shared_of("SBBacklightController", "sharedInstanceIfExists", "sharedInstance");
	SEL turn_on = sel_registerName("turnOnScreenFullyWithBacklightSource:");
	SEL set_state = sel_registerName("setBacklightState:source:animated:completion:");
	Method m;
	char t[32] = "";

	if (bl != nil && (m = class_getInstanceMethod(object_getClass(bl), turn_on)) != NULL &&
	    types_of(m, t, sizeof(t)) && strncmp(t, "v@:", 3) == 0 && is_integer(t[3]) && t[4] == '\0') {
		char line[160];

		snprintf(line, sizeof(line),
		    "hakios: SpringBoard: wake-fallback: calling -[SBBacklightController turnOnScreenFullyWithBacklightSource:1] (%s)\n", t);
		say(line);
		((void (*)(id, SEL, long))objc_msgSend)(bl, turn_on, 1);
		return;
	}
	if (bl != nil && (m = class_getInstanceMethod(object_getClass(bl), set_state)) != NULL &&
	    types_of(m, t, sizeof(t)) && strncmp(t, "v@:", 3) == 0 && is_integer(t[3]) && is_integer(t[4]) &&
	    (t[5] == 'B' || t[5] == 'c') && (t[6] == '@' || t[6] == '?')) {
		char line[160];

		snprintf(line, sizeof(line),
		    "hakios: SpringBoard: wake-fallback: calling -[SBBacklightController setBacklightState:1 source:1 animated:YES completion:nil] (%s)\n", t);
		say(line);
		((void (*)(id, SEL, long, long, BOOL, id))objc_msgSend)(bl, set_state, 1, 1, YES, nil);
		return;
	}
	if (diag_logged < 2) {
		diag_logged++;
		log_wake_methods("SBBacklightController");
		log_wake_methods("BLSBacklight");
		log_wake_methods("SBLockHardwareButton");
	}
}

/*
 * (2026-12-27) On iOS 27.3.1 with fresh /private/var (and without bt=2/camera=4/speaker_probe=2),
 * all 7 boots from pre-16 through pre-19 entered display mode 0 (Off) / touch mode 0x1ff and then
 * ignored every subsequent HID_USAGE_POWER press even though backboardd dispatched all of them.
 * When backboardd posts com.hakios.button.lock.wake on a physical lock press while the screen is off,
 * log the SpringBoard backlight state immediately and, if no display mode transition started within
 * 450 ms, wake the display through SBBacklightController.
 */
static void
wake_fallback_init(void)
{
	static int token = -1;
	static uint32_t wake_logged;

	notify_register_dispatch("com.hakios.button.lock.wake", &token, dispatch_get_main_queue(), ^(__unused int tok) {
		long seen = __atomic_load_n(&transitions, __ATOMIC_SEQ_CST);
		long mode = __atomic_load_n(&last_display_mode, __ATOMIC_SEQ_CST);
		int pwr = __atomic_load_n(&last_display_power, __ATOMIC_SEQ_CST);
		id bl = shared_of("SBBacklightController", "sharedInstanceIfExists", "sharedInstance");
		id ls = shared_of("SBLockScreenManager", "sharedInstanceIfExists", "sharedInstance");
		id bls = shared_of("BLSBacklight", "sharedBacklight", NULL);

		if (wake_logged < 16) {
			char line[256];

			wake_logged++;
			snprintf(line, sizeof(line),
			    "hakios: SpringBoard: lock-wake notify: mode=%ld pwr=%d tr=%ld done=%ld pending=%ld "
			    "screenIsOn=%lld blState=%lld blsState=%lld locked=%lld\n",
			    mode, pwr, seen, __atomic_load_n(&completed_count, __ATOMIC_SEQ_CST), pending.number,
			    call_ll(bl, "screenIsOn", -1), call_ll(bl, "backlightState", -1),
			    call_ll(bls, "backlightState", -1), call_ll(ls, "isUILocked", -1));
			say(line);
		}
		if (pwr != 0) {
			return;
		}
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 450 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
			if (__atomic_load_n(&transitions, __ATOMIC_SEQ_CST) != seen ||
			    __atomic_load_n(&last_display_power, __ATOMIC_SEQ_CST) != 0) {
				return;
			}
			try_wake_fallback();
			dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 450 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
				if (__atomic_load_n(&transitions, __ATOMIC_SEQ_CST) == seen &&
				    __atomic_load_n(&last_display_power, __ATOMIC_SEQ_CST) == 0) {
					log_wake_methods("SBBacklightController");
					log_wake_methods("BLSBacklight");
					log_wake_methods("SBLockHardwareButton");
				}
			});
		});
	});
	say("hakios: SpringBoard: lock-button wake guard armed (com.hakios.button.lock.wake)\n");
}

static double
timeout(id self, SEL selector, double base)
{
	double t = original_timeout(self, selector, base);

	return t > 0 ? t + 24 * 60 * 60 : t;
}

static void
idle_timer_init(void)
{
	Class timer = objc_getClass("SBBacklightIdleTimer");
	Method m = timer ? class_getInstanceMethod(timer, sel_registerName("_effectiveTimeoutForBaseTimeout:")) : NULL;
	char types[32] = "?", line[160];

	if (m == NULL || !types_of(m, types, sizeof(types)) || strcmp(types, "d@:d") != 0) {
		snprintf(line, sizeof(line), "hakios: SpringBoard: no -[SBBacklightIdleTimer _effectiveTimeoutForBaseTimeout:] (%s); idle timer left alone\n", types);
		say(line);
		return;
	}
	original_timeout = (timeout_fn)method_getImplementation(m);     /* (kept before ours can be called) */
	method_setImplementation(m, (IMP)timeout);
	say("hakios: SpringBoard: the idle timer dims and sleeps a day later\n");
}

__attribute__((constructor)) static void
backlight_init(void)
{
	Class interface = objc_getClass("BLSHOSDisplayInterface");
	SEL transition_sel = sel_registerName("transitionToDisplayMode:withDuration:didChangeAlwaysOnBrightnessCurve:");
	Method m = interface ? class_getInstanceMethod(interface, transition_sel) : NULL;
	Method done;
	char types[32] = "?", done_types[32] = "?", line[256];

	idle_timer_init();
	mode_name_init();
	wake_fallback_init();
	complete_sel = sel_registerName("didCompleteTransitionToDisplayMode:withError:");
	done = interface ? class_getInstanceMethod(interface, complete_sel) : NULL;
	if (m == NULL || done == NULL) {
		say("hakios: SpringBoard: no BLSHOSDisplayInterface display mode methods; backlight left alone\n");
		return;
	}
	if (!types_of(m, types, sizeof(types)) || !types_of(done, done_types, sizeof(done_types)) ||
	    strcmp(types + 4, "d@?") != 0 || strncmp(types, "v@:", 3) != 0 || !is_integer(types[3]) ||
	    strlen(done_types) != 5 || strncmp(done_types, "v@:", 3) != 0 || !is_integer(done_types[3]) || done_types[4] != '@') {
		snprintf(line, sizeof(line), "hakios: SpringBoard: display mode methods are %s / %s; backlight left alone\n",
		    types, done_types);
		say(line);
		return;
	}
	mode_is_32 = types[3] == 'i' || types[3] == 'I';
	original_transition = (transition_fn)method_getImplementation(m);
	method_setImplementation(m, (IMP)transition);
	snprintf(line, sizeof(line), "hakios: SpringBoard: display mode changes complete after their ramp (%s)\n", types);
	say(line);
}
