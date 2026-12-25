/*
 * libhakios-brightness.dylib: Darwin's brightness slider and its automatic brightness switch, to the kernel's
 * backlight (hw.backlight.*: drivers/board/backlight.c).
 *
 * On an iPhone the slider of Control Center and of Settings, and the switch of Auto-Brightness, are
 * properties of CoreBrightness: a process sets "DisplayBrightness" (0.0 to 1.0) or "DisplayBrightnessAuto"
 * on a BrightnessSystemClient, which hands it to the BrightnessSystem in backboardd, which sets the panel.
 * Here CoreBrightness has no panel it knows (there is no Apple display driver), so the value goes nowhere.
 *
 * This library is put into the processes that set those properties and into backboardd (root26-darwin.sh's
 * inject.conf), and replaces -setProperty:forKey: and -copyPropertyForKey: of both classes, whichever of
 * them the process has:
 *
 *   set DisplayBrightness          hw.backlight.level = value x 1000, then CoreBrightness's own as before
 *   set DisplayBrightnessAuto      hw.backlight.auto
 *   copy DisplayBrightness         the light on the panel now (it moves when the brightness is automatic)
 *   copy DisplayBrightnessAuto     the kernel's switch
 *
 * so the kernel decides, and every process sees the same values. Nothing else is touched. A method that is
 * not there, or whose types are not the expected ones, is left alone and said so on standard error. A class
 * whose framework is loaded later (a Control Center module's) is looked for again once an image is loaded, on the
 * main queue: the Objective-C runtime tells of a new image with its own lock held, and looking a class up takes it.
 *
 * Boot-arg bl_trace=1: every key set or asked for through these methods, with its value, on standard error
 * (to find the keys of a newer Darwin).
 */
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <fcntl.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

typedef signed char (*set_fn)(id, SEL, id, id);
typedef id (*copy_fn)(id, SEL, id);
typedef signed char (*init_bl_fn)(id, SEL, long long);
typedef signed char (*use_sync_fn)(id, SEL, id);

/* the two classes: client (any process) and server (backboardd) */
enum { CLIENT, SERVER, CLASSES };
static const char *const class_names[CLASSES] = { "BrightnessSystemClient", "BrightnessSystem" };
static set_fn original_set[CLASSES];
static copy_fn original_copy[CLASSES];
static init_bl_fn original_init_bl;
static use_sync_fn original_use_sync;
static bool init_bl_hooked;
static bool use_sync_hooked;
static unsigned use_sync_logged;
static bool trace;
static char process[64] = "?";

static void
say(const char *text)
{
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY);

	write(2, text, strlen(text));
	if (fd >= 0) {
		write(fd, text, strlen(text));
		close(fd);
	}
}

static bool
read_value(const char *name, int *value)
{
	size_t size = sizeof(*value);

	return sysctlbyname(name, value, &size, NULL, 0) == 0;
}

static bool
write_value(const char *name, int value)
{
	return sysctlbyname(name, NULL, NULL, &value, sizeof(value)) == 0;
}

/* a number or a boolean, as a double; false if it is neither */
static bool
number_of(CFTypeRef value, double *out)
{
	if (value == NULL) {
		return false;
	}
	if (CFGetTypeID(value) == CFBooleanGetTypeID()) {
		*out = CFBooleanGetValue((CFBooleanRef)value) ? 1.0 : 0.0;
		return true;
	}
	if (CFGetTypeID(value) == CFNumberGetTypeID()) {
		return CFNumberGetValue((CFNumberRef)value, kCFNumberDoubleType, out);
	}
	return false;
}

static bool
key_is(CFTypeRef key, CFStringRef name)
{
	return key != NULL && CFGetTypeID(key) == CFStringGetTypeID() && CFEqual(key, name);
}

static void
trace_key(const char *what, int which, CFTypeRef key, CFTypeRef value)
{
	char k[96] = "?", line[256];
	double number = 0;

	if (!trace) {
		return;
	}
	if (key != NULL && CFGetTypeID(key) == CFStringGetTypeID()) {
		CFStringGetCString((CFStringRef)key, k, sizeof(k), kCFStringEncodingUTF8);
	}
	if (number_of(value, &number)) {
		snprintf(line, sizeof(line), "hakios-brightness: %s: %s %s %s = %g\n", process, class_names[which], what, k, number);
	} else {
		snprintf(line, sizeof(line), "hakios-brightness: %s: %s %s %s%s\n", process, class_names[which], what, k,
		    value != NULL ? " (not a number)" : "");
	}
	say(line);
}

/*
 * On iOS 27 DisplayBrightness is a CFDictionary ({ "Brightness": 0..1, "Commit": bool, ... }),
 * not a bare CFNumber (verified in ios-hyper all124 trace and CoreBrightness disassembly).
 * Accept either shape on set; track which shape CoreBrightness uses so copy matches it.
 */
static bool brightness_is_dict;
static unsigned sets_logged, copies_logged;

static bool
brightness_of(CFTypeRef value, double *out, bool *was_dict)
{
	if (value != NULL && CFGetTypeID(value) == CFDictionaryGetTypeID()) {
		CFTypeRef inner = CFDictionaryGetValue((CFDictionaryRef)value, CFSTR("Brightness"));

		if (was_dict != NULL) {
			*was_dict = true;
		}
		if (inner == NULL) {
			inner = CFDictionaryGetValue((CFDictionaryRef)value, CFSTR("DisplayBrightnessSliderPosition"));
		}
		return number_of(inner, out);
	}
	if (was_dict != NULL) {
		*was_dict = false;
	}
	return number_of(value, out);
}

/* What the kernel is told, for a property of ours (any other is not looked at). */
static void
to_kernel(CFTypeRef key, CFTypeRef value)
{
	double number;

	if (key_is(key, CFSTR("DisplayBrightness"))) {
		bool is_dict = false;
		int level, rc;

		if (!brightness_of(value, &number, &is_dict)) {
			if (sets_logged < 8) {
				char line[160];

				sets_logged++;
				snprintf(line, sizeof(line), "hakios-brightness: %s: DisplayBrightness ignored (unreadable %s)\n",
				    process, value == NULL ? "nil" : is_dict ? "dict" : "value");
				say(line);
			}
			return;
		}
		if (is_dict) {
			brightness_is_dict = true;
		}
		/*
		 * (kept to 0..1 as a double, before it is made an integer: one out of an int's range does not convert,
		 * and a NaN, which no comparison keeps out, became level 0 -- a dark panel -- on this processor)
		 */
		if (!(number == number)) {
			return;
		}
		number = number < 0.0 ? 0.0 : number > 1.0 ? 1.0 : number;
		level = (int)(number * 1000.0 + 0.5);
		rc = write_value("hw.backlight.level", level) ? 0 : -1;
		if (sets_logged < 8 || (sets_logged % 20) == 0 || rc != 0) {
			char line[160];

			snprintf(line, sizeof(line), "hakios-brightness: %s: set DisplayBrightness (%s) %.3f -> level=%d rc=%d\n",
			    process, is_dict ? "dict" : "num", number, level, rc);
			say(line);
		}
		sets_logged++;
	} else if (key_is(key, CFSTR("DisplayBrightnessAuto"))) {
		if (!number_of(value, &number)) {
			return;
		}
		write_value("hw.backlight.auto", number != 0.0);
	}
}

/* The kernel's answer for one of ours, retained (a copy); NULL for any other key. */
static CFTypeRef
from_kernel(CFTypeRef key, CFTypeRef theirs)
{
	int value;

	if (key_is(key, CFSTR("DisplayBrightness"))) {
		int automatic = 0;
		float level;
		CFNumberRef num;
		bool want_dict = brightness_is_dict ||
		    (theirs != NULL && CFGetTypeID(theirs) == CFDictionaryGetTypeID());

		if (theirs != NULL && CFGetTypeID(theirs) == CFDictionaryGetTypeID()) {
			brightness_is_dict = true;
		}
		if (!read_value(read_value("hw.backlight.auto", &automatic) && automatic ? "hw.backlight.shown" : "hw.backlight.level",
		    &value)) {
			return NULL;
		}
		level = (float)value / 1000.0f;
		num = CFNumberCreate(kCFAllocatorDefault, kCFNumberFloatType, &level);
		if (num == NULL) {
			return NULL;
		}
		if (copies_logged < 4) {
			char line[160];

			copies_logged++;
			snprintf(line, sizeof(line), "hakios-brightness: %s: copy DisplayBrightness (%s) -> %.3f\n",
			    process, want_dict ? "dict" : "num", (double)level);
			say(line);
		}
		if (want_dict) {
			CFMutableDictionaryRef dict = NULL;

			if (theirs != NULL && CFGetTypeID(theirs) == CFDictionaryGetTypeID()) {
				dict = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, (CFDictionaryRef)theirs);
			}
			if (dict == NULL) {
				dict = CFDictionaryCreateMutable(kCFAllocatorDefault, 2,
				    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
			}
			if (dict != NULL) {
				CFDictionarySetValue(dict, CFSTR("Brightness"), num);
				CFDictionarySetValue(dict, CFSTR("Commit"), kCFBooleanTrue);
				CFRelease(num);
				return dict;
			}
		}
		return num;
	}
	if (key_is(key, CFSTR("DisplayBrightnessAuto"))) {
		if (!read_value("hw.backlight.auto", &value)) {
			return NULL;
		}
		return CFRetain(value ? kCFBooleanTrue : kCFBooleanFalse);
	}
	return NULL;
}

static signed char
set_property(int which, id self, SEL selector, id value, id key)
{
	trace_key("set", which, (CFTypeRef)key, (CFTypeRef)value);
	to_kernel((CFTypeRef)key, (CFTypeRef)value);
	return original_set[which](self, selector, value, key);
}

static id
copy_property(int which, id self, SEL selector, id key)
{
	bool is_brightness = key_is((CFTypeRef)key, CFSTR("DisplayBrightness"));
	id theirs = NULL;
	CFTypeRef ours;

	if (is_brightness && !brightness_is_dict && original_copy[which] != NULL) {
		/* Peek CoreBrightness's shape once (dict on iOS 27) so we return the matching type. */
		theirs = original_copy[which](self, selector, key);
	}
	ours = from_kernel((CFTypeRef)key, (CFTypeRef)theirs);
	if (ours != NULL) {
		if (theirs != NULL) {
			CFRelease((CFTypeRef)theirs);
		}
		trace_key("copy (ours)", which, (CFTypeRef)key, ours);
		return (id)ours;
	}
	if (!is_brightness) {
		theirs = original_copy[which](self, selector, key);
	}
	trace_key("copy", which, (CFTypeRef)key, (CFTypeRef)theirs);
	return theirs;
}

static signed char client_set(id s, SEL c, id v, id k) { return set_property(CLIENT, s, c, v, k); }
static signed char server_set(id s, SEL c, id v, id k) { return set_property(SERVER, s, c, v, k); }
static id client_copy(id s, SEL c, id k) { return copy_property(CLIENT, s, c, k); }
static id server_copy(id s, SEL c, id k) { return copy_property(SERVER, s, c, k); }
static const IMP set_imps[CLASSES] = { (IMP)client_set, (IMP)server_set };
static const IMP copy_imps[CLASSES] = { (IMP)client_copy, (IMP)server_copy };

/* a method's type encoding without the offsets ("B32@0:8@16@24" -> "B@:@@") */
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

static bool looked[CLASSES];           /* (written on the main queue, or in the constructor before anything else runs) */

static void
hook(int which)
{
	Class cls = __atomic_load_n(&looked[which], __ATOMIC_ACQUIRE) ? NULL : objc_getClass(class_names[which]);
	Method set = cls ? class_getInstanceMethod(cls, sel_registerName("setProperty:forKey:")) : NULL;
	Method copy = cls ? class_getInstanceMethod(cls, sel_registerName("copyPropertyForKey:")) : NULL;
	char set_types[32] = "?", copy_types[32] = "?", line[256];

	if (cls == NULL) {
		return;                 /* (this process has not got that half, or not yet) */
	}
	__atomic_store_n(&looked[which], true, __ATOMIC_RELEASE);
	if (set != NULL && types_of(set, set_types, sizeof(set_types)) &&
	    (strcmp(set_types, "B@:@@") == 0 || strcmp(set_types, "c@:@@") == 0)) {
		/* (the original kept before ours is in: another thread may call it the moment it is) */
		original_set[which] = (set_fn)method_getImplementation(set);
		method_setImplementation(set, set_imps[which]);
	}
	if (copy != NULL && types_of(copy, copy_types, sizeof(copy_types)) && strcmp(copy_types, "@@:@") == 0) {
		original_copy[which] = (copy_fn)method_getImplementation(copy);
		method_setImplementation(copy, copy_imps[which]);
	}
	snprintf(line, sizeof(line), "hakios-brightness: %s: %s: setProperty:forKey: %s (%s), copyPropertyForKey: %s (%s)\n",
	    process, class_names[which], original_set[which] ? "ours" : "LEFT ALONE", set_types,
	    original_copy[which] ? "ours" : "LEFT ALONE", copy_types);
	say(line);
}

static signed char
hooked_init_bl(id self, SEL selector, long long mode)
{
	char line[160];

	snprintf(line, sizeof(line), "hakios-brightness: %s: initBLControl: mode %lld -> %lld\n",
	    process, mode, mode == 3 ? 1LL : mode);
	say(line);
	return original_init_bl(self, selector, mode == 3 ? 1 : mode);
}

static void
hook_bl_mode(void)
{
	Class cls;
	Method m;
	char types[32] = "?";

	if (init_bl_hooked) {
		return;
	}
	cls = objc_getClass("BrightnessSystemInternal");
	if (cls == NULL) {
		return;
	}
	init_bl_hooked = true;
	m = class_getInstanceMethod(cls, sel_registerName("initBLControl:"));
	if (m != NULL && types_of(m, types, sizeof(types)) && (strcmp(types, "B@:q") == 0 || strcmp(types, "c@:q") == 0)) {
		original_init_bl = (init_bl_fn)method_getImplementation(m);
		method_setImplementation(m, (IMP)hooked_init_bl);
		say("hakios-brightness: BrightnessSystemInternal: initBLControl: mode 3->1 armed\n");
	}
}

static signed char
hooked_use_sync(id self, SEL selector, id display)
{
	signed char ios = original_use_sync(self, selector, display);

	if (ios && use_sync_logged++ < 8) {
		char line[160];

		snprintf(line, sizeof(line), "hakios-brightness: %s: useSyncBrightnessTransactionForDisplay: YES->NO\n", process);
		say(line);
	}
	return 0;
}

static void
hook_use_sync(void)
{
	Class cls;
	Method m;
	char types[32] = "?";

	if (use_sync_hooked) {
		return;
	}
	cls = objc_getClass("BLControl");
	if (cls == NULL) {
		return;
	}
	use_sync_hooked = true;
	m = class_getInstanceMethod(cls, sel_registerName("useSyncBrightnessTransactionForDisplay:"));
	if (m != NULL && types_of(m, types, sizeof(types)) && (strcmp(types, "B@:@") == 0 || strcmp(types, "c@:@") == 0)) {
		original_use_sync = (use_sync_fn)method_getImplementation(m);
		method_setImplementation(m, (IMP)hooked_use_sync);
		say("hakios-brightness: BLControl: useSyncBrightnessTransactionForDisplay: -> NO armed\n");
	}
}

static bool hook_queued;                /* a look on the main queue is asked for and has not begun */

static void
hook_late(void *context __attribute__((unused)))
{
	__atomic_store_n(&hook_queued, false, __ATOMIC_SEQ_CST);
	for (int which = 0; which < CLASSES; which++) {
		hook(which);
	}
	hook_bl_mode();
	hook_use_sync();
}

/*
 * (the Objective-C runtime has read an image's classes: those of a framework loaded only now). It calls this with
 * its lock held, and objc_getClass and the method functions take that lock again, which aborts the process: so
 * here only whether a class is still to be found is asked, and the looking is done on the main queue, outside it.
 */
static void
image_loaded(const struct mach_header *header __attribute__((unused)))
{
	bool wanted = !init_bl_hooked || !use_sync_hooked;

	for (int which = 0; which < CLASSES; which++) {
		wanted = wanted || !__atomic_load_n(&looked[which], __ATOMIC_ACQUIRE);
	}
	if (wanted && !__atomic_exchange_n(&hook_queued, true, __ATOMIC_SEQ_CST)) {
		dispatch_async_f(dispatch_get_main_queue(), NULL, hook_late);
	}
}

__attribute__((constructor)) static void
brightness_init(void)
{
	char arguments[1024];
	size_t size = sizeof(arguments);
	int backend_ok;
	char backend[16] = "?";
	size_t backend_size = sizeof(backend);

	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0) {
		arguments[sizeof(arguments) - 1] = '\0';
		trace = strstr(arguments, "bl_trace=1") != NULL;
	}
	{
		const char *name = getprogname();

		if (name != NULL) {
			strlcpy(process, name, sizeof(process));
		}
	}
	backend_ok = sysctlbyname("hw.backlight.backend", backend, &backend_size, NULL, 0) == 0;
	if (!backend_ok || strcmp(backend, "none") == 0) {
		char line[160];

		snprintf(line, sizeof(line), "hakios-brightness: %s: the kernel has no backlight (%s): CoreBrightness left alone\n",
		    process, backend_ok ? backend : "no hw.backlight");
		say(line);
		return;
	}
	for (int which = 0; which < CLASSES; which++) {
		hook(which);
	}
	hook_bl_mode();
	hook_use_sync();
	objc_addLoadImageFunc(image_loaded);
}
