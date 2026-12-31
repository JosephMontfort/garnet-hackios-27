/*
 * The status bar's cellular entry -- signal bars, the carrier's name, LTE / 5G -- built into SpringBoard (libhakios-sb.dylib;
 * 2026-11-24: was the tweak Enable Status Bar 2.2, com.ioshyper.statusbar, whose other part, the items' offsets, is gone: the
 * loader's island=2868 screen gets Apple's own layout). On a real iPhone CommCenter fills this entry; it cannot run here,
 * and the kernel's modem driver answers instead (drivers/board/mpss.c + nas.c: kern.hakios.cellular_up, _registered, _bars,
 * _operator, _radio, _dbm). Every 5 s, when that changed, the entry is published through SystemStatus's status bar
 * OVERRIDES (STStatusBarOverridesStatusDomainPublisher, what simctl's "status_bar override" uses), so every status bar shows
 * it: home screen, lock screen (the carrier at the top left), applications.
 *
 * SystemStatus (24A437): the data's key is "cellularEntry" (STStatusBarData's property; "mainCellularEntry" throws
 * NSUnknownKeyException and kills SpringBoard); +[STStatusBarDataCellularEntry entryWithType:...]: type 3 Edge-ish GSM,
 * 4 UMTS, 6 LTE, 10 5G; status 3 searching, 5 connected.
 * Only with the modem in this boot (cell=1, kern.hakios.cellular_up). Lines on /dev/console: "statusbar: cellular: ...".
 */
#include <Block.h>
#include <dispatch/dispatch.h>
#include <fcntl.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include <CoreFoundation/CoreFoundation.h>

static void
sc_say(const char *format, ...)
{
	static int said;
	char line[300];
	int n = snprintf(line, sizeof(line), "statusbar: cellular: ");
	va_list ap;

	if (said++ > 60) {
		return;
	}
	va_start(ap, format);
	n += vsnprintf(line + n, sizeof(line) - (size_t)n, format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 2) {
		n = sizeof(line) - 2;
	}
	line[n++] = '\n';
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK);
	if (fd >= 0) {
		write(fd, line, (size_t)n);
		close(fd);
	}
}

static int
kint(const char *name)
{
	int v = 0;
	size_t n = sizeof(v);

	return sysctlbyname(name, &v, &n, NULL, 0) == 0 ? v : 0;
}

static void
kstring(const char *name, char *buf, size_t size)
{
	size_t n = size - 1;

	memset(buf, 0, size);
	if (sysctlbyname(name, buf, &n, NULL, 0) != 0) {
		buf[0] = 0;
	}
}

typedef id (*entry_fn)(Class, SEL, long long, id, id, id, BOOL, BOOL, BOOL, BOOL, BOOL, long long, BOOL, long long, long long,
    BOOL);

static id publisher;
static char last_published[360];

static void
cellular_look(void)
{
	Class pub_cls = objc_getClass("STStatusBarOverridesStatusDomainPublisher");
	Class entry_cls = objc_getClass("STStatusBarDataCellularEntry");
	SEL make = sel_registerName("entryWithType:stringValue:crossfadeStringValue:badgeStringValue:wifiCalling:callForwarding:"
	    "showsSOSWhenDisabled:sosAvailable:isBootstrapCellular:status:lowDataMode:rawValue:displayValue:displayRawValue:");
	char op[128], op2[128] = "", key[360];
	id name = nil, name2 = nil, entry, entry2 = nil;

	if (pub_cls == Nil || entry_cls == Nil || !class_respondsToSelector(object_getClass((id)entry_cls), make)) {
		static bool told;

		if (!told) {
			told = true;
			sc_say("no overrides publisher (%p) or cellular entry (%p): nothing published", pub_cls, entry_cls);
		}
		return;
	}
	if (kint("kern.hakios.cellular_up") == 0) {
		return;
	}
	int registered = kint("kern.hakios.cellular_registered"), bars = kint("kern.hakios.cellular_bars");
	int radio = kint("kern.hakios.cellular_radio"), dbm = kint("kern.hakios.cellular_dbm");
	long long type = radio == 12 ? 10 : radio == 8 ? 6 : radio == 5 ? 4 : radio == 4 ? 3 : 6;
	long long status = registered ? 5 : 3;

	int up2 = kint("kern.hakios.cellular2_up");
	int reg2 = up2 ? kint("kern.hakios.cellular2_registered") : 0;
	int bars2 = reg2 ? kint("kern.hakios.cellular2_bars") : 0;
	int radio2 = reg2 ? kint("kern.hakios.cellular2_radio") : 0;
	int dbm2 = reg2 ? kint("kern.hakios.cellular2_dbm") : 0;
	int dds = kint("kern.hakios.cellular_dds");
	if (dds != 2) {
		dds = 1;
	}
	long long type2 = radio2 == 12 ? 10 : radio2 == 8 ? 6 : radio2 == 5 ? 4 : radio2 == 4 ? 3 : 6;
	long long shown_type1 = (reg2 && dds == 2) ? 0 : type;
	long long shown_type2 = (reg2 && dds == 2) ? type2 : 0;

	kstring("kern.hakios.cellular_operator", op, sizeof(op));
	if (reg2) {
		kstring("kern.hakios.cellular2_operator", op2, sizeof(op2));
	}
	bars = bars < 0 ? 0 : bars > 4 ? 4 : bars;
	bars2 = bars2 < 0 ? 0 : bars2 > 4 ? 4 : bars2;
	snprintf(key, sizeof(key), "%d %d %d %lld %s | %d %d %lld %s", dds, registered, bars, shown_type1, op, reg2, bars2, shown_type2, op2);
	if (strcmp(key, last_published) == 0) {
		return;
	}
	if (publisher == nil) {
		publisher = ((id (*)(id, SEL))objc_msgSend)(((id (*)(Class, SEL))objc_msgSend)(pub_cls, sel_registerName("alloc")),
		    sel_registerName("init"));
		sc_say("overrides publisher made: %p", publisher);
		if (publisher == nil) {
			return;
		}
	}
	if (registered && op[0] != 0) {
		name = (id)CFStringCreateWithCString(kCFAllocatorDefault, op, kCFStringEncodingUTF8);
	}
	id badge1 = reg2 ? (id)CFSTR("1") : nil;
	entry = ((entry_fn)objc_msgSend)(entry_cls, make, shown_type1, name, nil, badge1, NO, NO, NO, NO, NO, status, NO, (long long)dbm,
	    (long long)bars, NO);
	if (name != nil) {
		CFRelease((CFTypeRef)name);
	}
	if (entry == nil) {
		sc_say("no entry made");
		return;
	}
	if (reg2) {
		if (op2[0] != 0) {
			name2 = (id)CFStringCreateWithCString(kCFAllocatorDefault, op2, kCFStringEncodingUTF8);
		}
		entry2 = ((entry_fn)objc_msgSend)(entry_cls, make, shown_type2, name2, nil, (id)CFSTR("2"), NO, NO, NO, NO, NO, 5, NO,
		    (long long)dbm2, (long long)bars2, NO);
		if (name2 != nil) {
			CFRelease((CFTypeRef)name2);
		}
	}
	Class data_cls = objc_getClass("STStatusBarData");
	bool has_sec = data_cls != Nil && class_respondsToSelector(data_cls, sel_registerName("secondaryCellularEntry"));
	((id (*)(id, SEL))objc_msgSend)(entry, sel_registerName("retain"));      /* (kept until the block has run) */
	if (entry2 != nil) {
		((id (*)(id, SEL))objc_msgSend)(entry2, sel_registerName("retain"));
	}
	strlcpy(last_published, key, sizeof(last_published));
	void (^update)(id) = Block_copy(^(id data) {
		SEL set = sel_registerName("setEntry:forKey:");

		if (data != nil && class_respondsToSelector(object_getClass(data), set)) {
			((void (*)(id, SEL, id, id))objc_msgSend)(data, set, entry, (id)CFSTR("cellularEntry"));
			if (has_sec) {
				((void (*)(id, SEL, id, id))objc_msgSend)(data, set, entry2, (id)CFSTR("secondaryCellularEntry"));
			}
		}
		((void (*)(id, SEL))objc_msgSend)(entry, sel_registerName("release"));
		if (entry2 != nil) {
			((void (*)(id, SEL))objc_msgSend)(entry2, sel_registerName("release"));
		}
	});
	((void (*)(id, SEL, id))objc_msgSend)(publisher, sel_registerName("updateDataWithBlock:"), (id)(void *)update);
	sc_say("published %s, %d bars, %s (radio %d, %d dBm); SIM2 %s, %d bars, %s (radio %d, %d dBm, has_sec=%d)",
	    registered ? "registered" : "searching", bars, op[0] ? op : "(no name)", radio, dbm,
	    reg2 ? "registered" : "off", bars2, op2[0] ? op2 : "(no name)", radio2, dbm2, has_sec);
}

__attribute__((constructor))
static void
hakios_sb_cellular_init(void)
{
	static dispatch_source_t timer;

	if (strcmp(getprogname(), "SpringBoard") != 0) {
		return;
	}
	timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
	dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, 10 * (int64_t)NSEC_PER_SEC), 5 * NSEC_PER_SEC,
	    NSEC_PER_SEC);
	dispatch_source_set_event_handler(timer, ^{
		cellular_look();
	});
	dispatch_resume(timer);
	sc_say("built in (libhakios-sb): signal, carrier and network type from the kernel's modem, every 5 s");
}
