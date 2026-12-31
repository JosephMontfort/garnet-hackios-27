/*
 * mg_extra (ported from melvincarroz/ios-hyper darwin/userland/mg_extra.c):
 * Set MobileGestalt CacheExtra keys for opt-in Dynamic Island on iOS 27.
 *
 * Without DeviceSupportsDynamicIsland ("YlEtTtHlNesRBMal1CqRaA") = true in
 * com.apple.MobileGestalt.plist CacheExtra, iOS 27 SpringBoard never constructs
 * SBSystemApertureWindow / SBSystemApertureContainerView, leaving libhakios-island's
 * static pill dormant even when artwork-device-subtype is set in the device tree.
 *
 * On Garnet, island= is strictly opt-in: island-boot only enables Dynamic Island
 * when boot-arg island=2556|2622|2796|2868 is present, and preserves the exact
 * requested subtype (fixing ios-hyper's fallback that mapped 2556 -> 2796).
 * When island= is absent or 0, island-boot restores the original subtype if saved.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

#define CACHE "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/Library/Caches/com.apple.MobileGestalt.plist"
#define ISLAND_KEY "oPeik/9e8lQWMszEjbPzng"
#define ISLAND_SUBKEY "ArtworkDeviceSubType"
#define ISLAND_ORIG "/var/tmp/mg_extra.island.orig"
#define HOME_BUTTON_KEY "JwLB44/jEB8aFDpXQ16Tuw"   /* HomeButtonType */
/* base64(MD5("MGCopyAnswerDeviceSupportsDynamicIsland"))[:22] */
#define ISLAND_BOOL_KEY "YlEtTtHlNesRBMal1CqRaA"
/* (iOS 27, Face ID; ported from melvincarroz/ios-hyper) PearlIDCapability, only while the Face ID engine is in the system */
#define PEARL_KEY "8olRm6C1xqr7AJGpLRnpSw"
#define FACEID_ENGINE "/hakios/bin/faceunlockd"

extern Boolean MGGetBoolAnswer(CFStringRef question);
extern CFTypeRef MGCopyAnswer(CFStringRef question, CFDictionaryRef options);

static struct stat st;
static int island_moved;

static CFStringRef
cfstr(const char *s)
{
	return CFStringCreateWithCString(NULL, s, kCFStringEncodingUTF8);
}

static long long
number_of(CFTypeRef v, long long fallback)
{
	long long n = fallback;

	if (v != NULL && CFGetTypeID(v) == CFNumberGetTypeID()) {
		CFNumberGetValue(v, kCFNumberLongLongType, &n);
	} else if (v != NULL && CFGetTypeID(v) == CFBooleanGetTypeID()) {
		n = CFBooleanGetValue(v);
	}
	return n;
}

static long long
boot_arg_island(void)
{
	char args[3072] = "";
	size_t size = sizeof(args) - 1;

	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0) {
		return 0;
	}
	args[sizeof(args) - 1] = '\0';
	for (const char *p = args; (p = strstr(p, "island=")) != NULL; p++) {
		if (p != args && p[-1] != ' ') {
			continue;
		}
		long long v = 0;
		const char *d = p + 7;
		if (*d < '0' || *d > '9') {
			continue;
		}
		while (*d >= '0' && *d <= '9') {
			v = v * 10 + (*d++ - '0');
		}
		if (*d == '\0' || *d == ' ') {
			if (v == 2556 || v == 2622 || v == 2796 || v == 2868) {
				return v;
			}
			return 0;
		}
	}
	return 0;
}

static CFPropertyListRef
load_plist(const char *path)
{
	FILE *f = fopen(path, "rb");
	CFPropertyListRef p = NULL;
	unsigned char *buf;
	long size;

	if (f == NULL) {
		return NULL;
	}
	fseek(f, 0, SEEK_END);
	size = ftell(f);
	fseek(f, 0, SEEK_SET);
	buf = size > 0 ? malloc((size_t)size) : NULL;
	if (buf != NULL && fread(buf, 1, (size_t)size, f) == (size_t)size) {
		CFDataRef data = CFDataCreate(NULL, buf, size);
		p = CFPropertyListCreateWithData(NULL, data, kCFPropertyListMutableContainersAndLeaves, NULL, NULL);
		CFRelease(data);
	}
	free(buf);
	fclose(f);
	if (p != NULL && CFGetTypeID(p) != CFDictionaryGetTypeID()) {
		CFRelease(p);
		p = NULL;
	}
	return p;
}

static CFMutableDictionaryRef
load_cache(int wait_s)
{
	for (int t = 0;; t++) {
		CFMutableDictionaryRef cache = stat(CACHE, &st) == 0 && st.st_size > 0 ?
		    (CFMutableDictionaryRef)load_plist(CACHE) : NULL;
		if (cache != NULL && CFDictionaryGetValue(cache, CFSTR("CacheData")) != NULL) {
			return cache;
		}
		if (cache != NULL) {
			CFRelease(cache);
		}
		if (t >= wait_s) {
			printf("mg_extra: no MobileGestalt cache (with CacheData) at %s after %d s\n", CACHE, wait_s);
			return NULL;
		}
		sleep(1);
	}
}

static int
save_cache(CFMutableDictionaryRef cache)
{
	CFDataRef out = CFPropertyListCreateData(NULL, cache, kCFPropertyListBinaryFormat_v1_0, 0, NULL);
	char tmp[sizeof(CACHE) + 16];
	FILE *f;

	snprintf(tmp, sizeof(tmp), "%s.mg_extra", CACHE);
	f = out != NULL ? fopen(tmp, "wb") : NULL;
	if (f == NULL || fwrite(CFDataGetBytePtr(out), 1, (size_t)CFDataGetLength(out), f) != (size_t)CFDataGetLength(out) ||
	    fclose(f) != 0) {
		printf("mg_extra: could not write %s: %s\n", tmp, strerror(errno));
		if (out != NULL) {
			CFRelease(out);
		}
		unlink(tmp);
		return 2;
	}
	CFRelease(out);
	chown(tmp, st.st_uid, st.st_gid);
	chmod(tmp, st.st_mode & 07777);
	if (rename(tmp, CACHE) != 0) {
		printf("mg_extra: could not replace the cache: %s\n", strerror(errno));
		unlink(tmp);
		return 2;
	}
	return 0;
}

static CFMutableDictionaryRef
extra_of(CFMutableDictionaryRef cache)
{
	CFMutableDictionaryRef extra = (CFMutableDictionaryRef)CFDictionaryGetValue(cache, CFSTR("CacheExtra"));

	if (extra == NULL || CFGetTypeID(extra) != CFDictionaryGetTypeID()) {
		extra = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
		CFDictionarySetValue(cache, CFSTR("CacheExtra"), extra);
		CFRelease(extra);
	}
	return extra;
}

static int
set_sub(CFMutableDictionaryRef cache, const char *key, const char *subkey, const char *value, long long *old)
{
	CFStringRef k = cfstr(key), sk = cfstr(subkey);
	CFMutableDictionaryRef d = (CFMutableDictionaryRef)CFDictionaryGetValue(extra_of(cache), k);
	long long v = atoll(value);
	int rc = 0;

	*old = -1;
	if (d == NULL || CFGetTypeID(d) != CFDictionaryGetTypeID()) {
		printf("mg_extra: CacheExtra has no dictionary %s: left alone\n", key);
		rc = 2;
		goto out;
	}
	*old = number_of(CFDictionaryGetValue(d, sk), -1);
	if (strcmp(value, "-") == 0) {
		if (CFDictionaryGetValue(d, sk) == NULL) {
			rc = 1;
			goto out;
		}
		CFDictionaryRemoveValue(d, sk);
	} else {
		if (*old == v) {
			rc = 1;
			goto out;
		}
		CFNumberRef n = CFNumberCreate(NULL, kCFNumberLongLongType, &v);
		CFDictionarySetValue(d, sk, n);
		CFRelease(n);
	}
out:
	CFRelease(k);
	CFRelease(sk);
	return rc;
}

/*
 * Cellular capability keys in MobileGestalt CacheExtra so dyld_shared_cache frameworks
 * (Preferences / SettingsFoundation / PreferencesUI / SpringBoard) see cellular-data,
 * personal-hotspot, HasBaseband, CellularTelephonyCapability, telephony, any-telephony, sms.
 */
static const char *const cellular_mg_keys[] = {
	"L5al7b+7JATD/izSJeH0aQ",  /* cellular-data */
	"wlxZYdEZITDTzgs/OnnV+Q",  /* personal-hotspot */
	"AJFQheZDyUbvI6RmBMT9Cg",  /* HasBaseband */
	"ebyBs0j3KAquBsgcfrNZIg",  /* CellularTelephonyCapability */
	"ZApuwHXWV8RCz0iVzMnqLw",  /* telephony */
	"NrXe/KHDNhJ4r2SC2bMQyA",  /* any-telephony */
	"OPzhvROZUqCZhgYMyve5BA",  /* sms */
};

static int
cellular_apply_to_cache(CFMutableDictionaryRef cache)
{
	CFMutableDictionaryRef extra = extra_of(cache);
	int changed = 0;

	for (size_t i = 0; i < sizeof(cellular_mg_keys) / sizeof(cellular_mg_keys[0]); i++) {
		CFStringRef k = cfstr(cellular_mg_keys[i]);
		if (CFDictionaryGetValue(extra, k) != kCFBooleanTrue) {
			CFDictionarySetValue(extra, k, kCFBooleanTrue);
			changed++;
		}
		CFRelease(k);
	}
	return changed;
}

static int
pearl_apply_to_cache(CFMutableDictionaryRef cache)
{
	CFMutableDictionaryRef extra = extra_of(cache);
	bool want = access(FACEID_ENGINE, X_OK) == 0;
	CFTypeRef cur = CFDictionaryGetValue(extra, CFSTR(PEARL_KEY));

	if (want) {
		if (cur != kCFBooleanTrue) {
			CFDictionarySetValue(extra, CFSTR(PEARL_KEY), kCFBooleanTrue);
			return 1;
		}
	} else if (cur != NULL) {
		CFDictionaryRemoveValue(extra, CFSTR(PEARL_KEY));
		return 1;
	}
	return 0;
}

static int
cellular_ensure(int wait_s)
{
	CFMutableDictionaryRef cache = load_cache(wait_s);
	int changed;

	if (cache == NULL) {
		return 2;
	}
	changed = cellular_apply_to_cache(cache) + pearl_apply_to_cache(cache);
	if (changed > 0 && save_cache(cache) != 0) {
		CFRelease(cache);
		return 2;
	}
	CFRelease(cache);
	printf("mg_extra: cellular: CacheExtra updated (%d/7 keys) — MG cellular-data=%s HasBaseband=%s\n",
	    changed,
	    MGGetBoolAnswer(CFSTR("cellular-data")) ? "TRUE" : "false",
	    MGGetBoolAnswer(CFSTR("HasBaseband")) ? "TRUE" : "false");
	return changed > 0 ? 0 : 1;
}

static int
island_apply(int wait_s, long long model)
{
	char value[24];
	long long old;
	CFMutableDictionaryRef cache = load_cache(wait_s);

	if (cache == NULL) {
		return 2;
	}
	printf("mg_extra: island: cache %lld bytes, %ld keys in CacheExtra\n",
	    (long long)st.st_size, (long)CFDictionaryGetCount(extra_of(cache)));
	snprintf(value, sizeof(value), "%lld", model);
	int r = set_sub(cache, ISLAND_KEY, ISLAND_SUBKEY, value, &old);
	if (r == 2) {
		CFRelease(cache);
		return 2;
	}
	int stale = CFDictionaryGetValue(extra_of(cache), CFSTR(HOME_BUTTON_KEY)) != NULL;
	if (stale) {
		CFDictionaryRemoveValue(extra_of(cache), CFSTR(HOME_BUTTON_KEY));
	}
	int had_bool = CFDictionaryGetValue(extra_of(cache), CFSTR(ISLAND_BOOL_KEY)) == kCFBooleanTrue;
	if (!had_bool) {
		CFDictionarySetValue(extra_of(cache), CFSTR(ISLAND_BOOL_KEY), kCFBooleanTrue);
	}
	int cell_changed = cellular_apply_to_cache(cache) + pearl_apply_to_cache(cache);
	island_moved = r == 0 || stale || !had_bool || cell_changed > 0;
	if (!island_moved) {
		printf("mg_extra: island: %s is already %lld, DeviceSupportsDynamicIsland already true, cellular keys set\n",
		    ISLAND_SUBKEY, model);
		CFRelease(cache);
		return 1;
	}
	if (save_cache(cache) != 0) {
		CFRelease(cache);
		return 2;
	}
	CFRelease(cache);
	FILE *f = fopen(ISLAND_ORIG, "w");
	if (f != NULL) {
		fprintf(f, "%lld\n", old);
		fclose(f);
	}
	printf("mg_extra: island: %s %lld -> %lld, DeviceSupportsDynamicIsland %s -> true\n",
	    ISLAND_SUBKEY, old, model, had_bool ? "true" : "unset");
	return 0;
}

static int
island_undo(void)
{
	FILE *f = fopen(ISLAND_ORIG, "r");
	char value[24] = "";
	long long old;

	if (f == NULL || fgets(value, sizeof(value), f) == NULL) {
		if (f != NULL) {
			fclose(f);
		}
		return 1;
	}
	fclose(f);
	value[strcspn(value, "\n")] = 0;
	if (atoll(value) < 0) {
		strcpy(value, "-");
	}
	CFMutableDictionaryRef cache = load_cache(0);
	if (cache == NULL) {
		return 2;
	}
	int r = set_sub(cache, ISLAND_KEY, ISLAND_SUBKEY, value, &old);
	if (CFDictionaryGetValue(extra_of(cache), CFSTR(ISLAND_BOOL_KEY)) != NULL) {
		CFDictionaryRemoveValue(extra_of(cache), CFSTR(ISLAND_BOOL_KEY));
		r = r == 2 ? 2 : 0;
	}
	if (CFDictionaryGetValue(extra_of(cache), CFSTR(HOME_BUTTON_KEY)) != NULL) {
		CFDictionaryRemoveValue(extra_of(cache), CFSTR(HOME_BUTTON_KEY));
		r = r == 2 ? 2 : 0;
	}
	if (r == 0 && save_cache(cache) == 0) {
		printf("mg_extra: island-undo: %s %lld -> %s\n", ISLAND_SUBKEY, old, value);
		CFRelease(cache);
		return 0;
	}
	CFRelease(cache);
	return r;
}

static void
respring(void)
{
	int mib[3] = { CTL_KERN, KERN_PROC, KERN_PROC_ALL };
	size_t size = 0;
	struct kinfo_proc *procs;

	if (sysctl(mib, 3, NULL, &size, NULL, 0) != 0 || (procs = malloc(size + 64 * sizeof(*procs))) == NULL) {
		return;
	}
	size += 64 * sizeof(*procs);
	if (sysctl(mib, 3, procs, &size, NULL, 0) == 0) {
		for (size_t k = 0; k < size / sizeof(*procs); k++) {
			if (strcmp(procs[k].kp_proc.p_comm, "SpringBoard") == 0) {
				unlink("/var/mobile/tmp/tweaks-starting");
				printf("mg_extra: island-boot: SpringBoard[%d] ended, to start again with the island\n",
				    procs[k].kp_proc.p_pid);
				kill(procs[k].kp_proc.p_pid, SIGTERM);
			}
		}
	}
	free(procs);
}

static int
reapply_cache(long long model)
{
	CFMutableDictionaryRef cache = load_cache(0);
	int changed = 0;

	if (cache == NULL) {
		return -1;
	}
	if (model != 0) {
		char value[24];
		long long old;

		snprintf(value, sizeof(value), "%lld", model);
		if (set_sub(cache, ISLAND_KEY, ISLAND_SUBKEY, value, &old) == 0) {
			changed++;
		}
		if (CFDictionaryGetValue(extra_of(cache), CFSTR(HOME_BUTTON_KEY)) != NULL) {
			CFDictionaryRemoveValue(extra_of(cache), CFSTR(HOME_BUTTON_KEY));
			changed++;
		}
		if (CFDictionaryGetValue(extra_of(cache), CFSTR(ISLAND_BOOL_KEY)) != kCFBooleanTrue) {
			CFDictionarySetValue(extra_of(cache), CFSTR(ISLAND_BOOL_KEY), kCFBooleanTrue);
			changed++;
		}
	}
	changed += cellular_apply_to_cache(cache) + pearl_apply_to_cache(cache);
	if (changed > 0) {
		if (save_cache(cache) != 0) {
			CFRelease(cache);
			return -1;
		}
		printf("mg_extra: watch: restored %d CacheExtra key(s) — MG PearlID=%s cellular-data=%s HasBaseband=%s\n",
		    changed,
		    MGGetBoolAnswer(CFSTR("PearlIDCapability")) ? "TRUE" : "false",
		    MGGetBoolAnswer(CFSTR("cellular-data")) ? "TRUE" : "false",
		    MGGetBoolAnswer(CFSTR("HasBaseband")) ? "TRUE" : "false");
	}
	CFRelease(cache);
	return changed;
}

static void
watch_cache(long long model)
{
	static const char cache_dir[] = "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/Library/Caches";
	int kq = kqueue();

	printf("mg_extra: watch: keeping MobileGestalt CacheExtra keys persistent (island=%lld)\n", model);
	for (;;) {
		int dir_fd = open(cache_dir, O_EVTONLY);
		int file_fd = open(CACHE, O_EVTONLY);

		if (kq >= 0 && (dir_fd >= 0 || file_fd >= 0)) {
			struct kevent ch[2], ev[2];
			int n = 0;

			if (dir_fd >= 0) {
				EV_SET(&ch[n++], dir_fd, EVFILT_VNODE, EV_ADD | EV_CLEAR,
				    NOTE_WRITE | NOTE_RENAME | NOTE_DELETE, 0, NULL);
			}
			if (file_fd >= 0) {
				EV_SET(&ch[n++], file_fd, EVFILT_VNODE, EV_ADD | EV_CLEAR,
				    NOTE_WRITE | NOTE_RENAME | NOTE_DELETE | NOTE_ATTRIB, 0, NULL);
			}
			struct timespec ts = { 5, 0 };
			(void)kevent(kq, ch, n, ev, 2, &ts);
		} else {
			sleep(5);
		}
		if (file_fd >= 0) {
			close(file_fd);
		}
		if (dir_fd >= 0) {
			close(dir_fd);
		}
		(void)reapply_cache(model);
	}
}

static int
island_boot(int wait_s)
{
	long long model = boot_arg_island();
	int r;

	if (model == 0) {
		(void)island_undo();
		r = cellular_ensure(wait_s);
		watch_cache(0);
		return r;
	}
	r = island_apply(wait_s, model);
	if (r == 0 && island_moved) {
		sleep(2);
		respring();
	}
	CFTypeRef sub = MGCopyAnswer(CFSTR("ArtworkDeviceSubType"), NULL);
	long long n = number_of(sub, -1);
	printf("mg_extra: island-boot: MobileGestalt answers DeviceSupportsDynamicIsland %s, ArtworkDeviceSubType %lld, cellular-data %s, HasBaseband %s\n",
	    MGGetBoolAnswer(CFSTR("DeviceSupportsDynamicIsland")) ? "TRUE" : "false", n,
	    MGGetBoolAnswer(CFSTR("cellular-data")) ? "TRUE" : "false",
	    MGGetBoolAnswer(CFSTR("HasBaseband")) ? "TRUE" : "false");
	if (sub != NULL) {
		CFRelease(sub);
	}
	watch_cache(model);
	return r;
}

int
main(int argc, char **argv)
{
	int wait_s = 0, i = 1;

	if (argc > 2 && strcmp(argv[1], "-w") == 0) {
		wait_s = atoi(argv[2]);
		i = 3;
	}
	if (argc - i >= 1 && strcmp(argv[i], "island-boot") == 0) {
		int console = open("/dev/console", O_WRONLY | O_APPEND | O_NOCTTY | O_NONBLOCK);
		if (console >= 0) {
			dup2(console, 1);
			close(console);
		}
		setvbuf(stdout, NULL, _IOLBF, 0);
		return island_boot(wait_s ? wait_s : 300);
	}
	if (argc - i >= 1 && strcmp(argv[i], "island-undo") == 0) {
		return island_undo();
	}
	fprintf(stderr, "usage: mg_extra [-w SECONDS] island-boot | island-undo\n");
	return 2;
}
