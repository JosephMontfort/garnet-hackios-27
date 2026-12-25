/*
 * hakios_get.m -- the REAL App Store's Get button, wired to our pipeline (12-04, iOS 27.0).
 *
 * Apple's App Store hands a tapped Get/price button to AppStoreDaemon's client, ASDPurchaseManager (or an
 * ASDPurchaseRequest), which would send it to appstored and on to Apple's buy endpoint. That path cannot work
 * here (no FairPlay) and must NEVER reach Apple: nothing is forwarded. Instead every purchase's bundle ID
 * (looked up from its item ID if missing) goes to our installerd as "GET BUNDLEID", which runs ipatool
 * download (the owner's Apple ID; free apps or apps already owned -- ipatool cannot buy paid apps) ->
 * unfairplay -> install, and answers "progress N text" / "done BUNDLEID" / "error text" lines.
 *
 * The button itself (all163): Apple's AppState framework draws Get / the progress ring / Open from ASDApp
 * objects that ASDAppQuery gets from appstored (a162: queries like 'isAppClip == 0 AND isStoreApp == 1' and
 * per-bundle ones, answered with ASDApps whose status bits are 0x4 installed, 0x80 placeholder, 0x100 store
 * app). appstored never hears of our installs, so we answer for it: every query's answer (and every later
 * snapshot) gets our ASDApps merged in -- a placeholder with an NSProgress while installerd works, an
 * installed store app once it is done, and one for every app installed earlier (item IDs from Apple's public
 * lookup, kept in the App Store's defaults). Open goes to LaunchServices directly.
 *
 * Built as libhakios-storeget.dylib (with hakios_account.m), inserted into AppStore only (inject.conf);
 * libhakios-store.dylib calls hakios_get_install() when HAKIOS_REAL_GET=1.
 */
#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#import <objc/runtime.h>
#import <objc/message.h>
#import <mach-o/dyld.h>
#import <sys/socket.h>
#import <sys/un.h>
#import <dlfcn.h>
#import <fcntl.h>
#import <poll.h>
#import "hakios_store_ui.h"

#define INSTALLER_SOCKET "/var/run/com.ioshyper.installerd.sock"
#define LOOKUP_COUNTRY @"ch"

static void install_retry(void);        /* the 429 retry for the catalog (below, before GET) */
#define ITEMS_KEY @"HakiosStoreItems"      /* App Store defaults: bundle ID -> item ID ("" = not in the store) */

#define STATUS_INSTALLED   0x4ULL
#define STATUS_PLACEHOLDER 0x80ULL
#define STATUS_STORE_APP   0x100ULL

void
hakios_say(NSString *format, ...)
{
	/* inject_store.c's line writer (named, to the console log); found by name, both are inserted libraries */
	static void (*store_say)(const char *);
	va_list ap;

	if (store_say == NULL) {
		store_say = (void (*)(const char *))dlsym(RTLD_DEFAULT, "hakios_store_say");
	}
	va_start(ap, format);
	NSString *s = [[NSString alloc] initWithFormat:format arguments:ap];
	va_end(ap);
	if (s.length > 440) {
		s = [s substringToIndex:440];
	}
	s = [NSString stringWithFormat:@"hakios: store: GET: %@\n", [s stringByReplacingOccurrencesOfString:@"\n"
	    withString:@" "]];
	if (store_say != NULL) {
		store_say(s.UTF8String);
	} else {
		fputs(s.UTF8String, stderr);
	}
}
#define say_get hakios_say

id
hakios_value(id object, NSString *key)
{
	@try {
		return [object valueForKey:key];
	} @catch (NSException *e) {
		return nil;
	}
}
#define value_of hakios_value

static void
set_value(id object, NSString *key, id value)
{
	if (value == nil) {
		return;
	}
	@try {
		[object setValue:value forKey:key];
	} @catch (NSException *e) {
		say_get(@"STATE could not set %@ on %s", key, class_getName(object_getClass(object)));
	}
}

/* ======================================================================== windows and alerts */

UIWindow *
hakios_key_window(void)
{
	UIWindow *any = nil;

	for (UIScene *scene in UIApplication.sharedApplication.connectedScenes) {
		if (![scene isKindOfClass:UIWindowScene.class]) {
			continue;
		}
		for (UIWindow *w in ((UIWindowScene *)scene).windows) {
			if (w.isKeyWindow) {
				return w;
			}
			if (any == nil && !w.hidden) {
				any = w;
			}
		}
	}
	return any;
}

UIViewController *
hakios_top_controller(void)
{
	UIViewController *vc = hakios_key_window().rootViewController;

	while (vc.presentedViewController != nil && !vc.presentedViewController.isBeingDismissed) {
		vc = vc.presentedViewController;
	}
	return vc;
}

void
hakios_alert(NSString *title, NSString *message)
{
	dispatch_async(dispatch_get_main_queue(), ^{
		UIAlertController *a = [UIAlertController alertControllerWithTitle:title message:message
		    preferredStyle:UIAlertControllerStyleAlert];

		[a addAction:[UIAlertAction actionWithTitle:@"OK" style:UIAlertActionStyleDefault handler:nil]];
		[hakios_top_controller() presentViewController:a animated:YES completion:nil];
	});
}

/* ======================================================================== installerd */

/*
 * One request to installerd on a plain thread of its own (a158: a GCD worker was starved), connect limited to
 * 5 s. Every answer line goes to LINE (on that thread); FINISHED gets nil once installerd closed the
 * conversation, else why it could not be had -- on the main queue. Only the request's first word is ever
 * logged: a LOGIN line carries the password.
 */
void
hakios_installer_talk(NSString *request, void (^line)(NSString *), void (^finished)(NSString *))
{
	NSString *verb = [request componentsSeparatedByString:@" "].firstObject;

	[NSThread detachNewThreadWithBlock:^{
		struct sockaddr_un a = { 0 };
		NSString *failure = nil;
		int s = socket(AF_UNIX, SOCK_STREAM, 0), err = 0;

		a.sun_family = AF_UNIX;
		strlcpy(a.sun_path, INSTALLER_SOCKET, sizeof(a.sun_path));
		if (s >= 0) {
			int flags = fcntl(s, F_GETFL, 0);

			fcntl(s, F_SETFL, flags | O_NONBLOCK);
			if (connect(s, (struct sockaddr *)&a, sizeof(a)) != 0) {
				err = errno;
				if (err == EINPROGRESS || err == EAGAIN) {
					struct pollfd p = { .fd = s, .events = POLLOUT };
					socklen_t len = sizeof(err);

					err = poll(&p, 1, 5000) == 1 && getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &len) == 0 ? err
					    : ETIMEDOUT;
				}
			}
			fcntl(s, F_SETFL, flags);
		} else {
			err = errno;
		}
		if (s < 0 || err != 0) {
			failure = [NSString stringWithFormat:@"The installer cannot be reached (%s)", strerror(err)];
			say_get(@"%@: %@", verb, failure);
			if (s >= 0) {
				close(s);
			}
		} else {
			NSData *req = [[request stringByAppendingString:@"\n"] dataUsingEncoding:NSUTF8StringEncoding];
			NSMutableData *buf = [NSMutableData data];
			char c[512];
			ssize_t n;

			write(s, req.bytes, req.length);
			req = nil;
			while ((n = read(s, c, sizeof(c))) > 0) {
				[buf appendBytes:c length:(NSUInteger)n];
				for (;;) {
					const char *b = buf.bytes;
					const char *nl = memchr(b, '\n', buf.length);

					if (nl == NULL) {
						break;
					}
					NSString *l = [[NSString alloc] initWithBytes:b length:(NSUInteger)(nl - b)
					    encoding:NSUTF8StringEncoding] ?: @"";
					[buf replaceBytesInRange:NSMakeRange(0, (NSUInteger)(nl - b) + 1) withBytes:NULL length:0];
					if (line != nil) {
						line(l);
					}
				}
			}
			close(s);
		}
		dispatch_async(dispatch_get_main_queue(), ^{
			if (finished != nil) {
				finished(failure);
			}
		});
	}];
}

/* ======================================================================== the button's state */

static NSMutableDictionary<NSString *, id> *our_apps;     /* bundle ID -> our ASDApp (installing / installed) */
static NSMutableSet<NSString *> *running;                 /* bundle IDs being fetched now */
static NSHashTable *live_queries;                         /* every ASDAppQuery seen (weak) */
static char real_key;                                     /* a query's last answer from appstored */
static char ours_key;                                     /* our ASDApps: "downloading" / "installed" */
static Class item_class;                                  /* what appstored puts in storeItemID */
static int state_lines;

static id (*old_q_init)(id, SEL, id);
static void (*old_q_execute)(id, SEL, id);
static void (*old_q_changed)(id, SEL, id);
static void (*old_launch)(id, SEL, id);
static void (*old_launch_h)(id, SEL, id, id);

static void
state_say(NSString *fmt, ...)
{
	va_list ap;

	if (state_lines >= 60) {
		return;
	}
	state_lines++;
	va_start(ap, fmt);
	NSString *s = [[NSString alloc] initWithFormat:fmt arguments:ap];
	va_end(ap);
	say_get(@"STATE %@", s);
}

static NSDictionary *
known_items(void)
{
	NSDictionary *d = [NSUserDefaults.standardUserDefaults dictionaryForKey:ITEMS_KEY];

	return d ?: @{};
}

static void
remember_items(NSDictionary *more)
{
	NSMutableDictionary *d = [known_items() mutableCopy];

	[d addEntriesFromDictionary:more];
	[NSUserDefaults.standardUserDefaults setObject:d forKey:ITEMS_KEY];
}

static id
item_value(NSString *item)
{
	if (item.length == 0) {
		return nil;
	}
	if (item_class != Nil && [item_class isSubclassOfClass:NSString.class]) {
		return item;
	}
	return @(item.longLongValue);
}

/* LaunchServices' record of an installed app (nil if not installed) */
static id
app_record(NSString *bid)
{
	Class r = objc_getClass("LSApplicationRecord");
	NSError *e = nil;

	if (r == Nil) {
		return nil;
	}
	return ((id (*)(id, SEL, id, BOOL, NSError **))objc_msgSend)([r alloc],
	    sel_registerName("initWithBundleIdentifier:allowPlaceholder:error:"), bid, NO, &e);
}

static id
make_app(NSString *bid, NSString *item, NSString *name, unsigned long long status, NSProgress *progress)
{
	Class c = objc_getClass("ASDApp");

	if (c == Nil || bid.length == 0) {
		return nil;
	}
	id a = ((id (*)(id, SEL, id))objc_msgSend)([c alloc], sel_registerName("initWithBundleID:"), bid);
	((void (*)(id, SEL, unsigned long long))objc_msgSend)(a, sel_registerName("setStatus:"), status);
	set_value(a, @"storeItemID", item_value(item));
	if (status & STATUS_INSTALLED) {
		id rec = app_record(bid);

		set_value(a, @"bundlePath", [(NSURL *)value_of(rec, @"URL") path]);
		set_value(a, @"executablePath", [(NSURL *)value_of(rec, @"executableURL") path]);
		set_value(a, @"bundleShortVersion", value_of(rec, @"shortVersionString"));
		set_value(a, @"bundleVersion", value_of(rec, @"exactBundleVersion") ?: value_of(rec, @"bundleVersion"));
		if (name.length == 0) {
			name = value_of(rec, @"localizedName");
		}
	}
	set_value(a, @"localizedName", name);
	if (progress != nil) {
		set_value(a, @"progress", progress);
	}
	objc_setAssociatedObject(a, &ours_key, (status & STATUS_INSTALLED) ? @"installed" : @"downloading",
	    OBJC_ASSOCIATION_RETAIN);
	return a;
}

static char text_key;

/* the query's description (its conditions as text), worked out once per query */
/*
 * ---- what Apple's AppState reads from our ASDApps (all166, to learn the button's rules) ----
 * a165: while installerd worked the button showed the grey "waiting" spinner; once installed, the blue ring at
 * ~1%, never Open. So AppState maps our records one step off. Every argument-less ASDApp getter is wrapped:
 * when it is asked of one of OUR records, the getter and its answer are logged (once per getter and kind).
 * And the first real installed app appstored sends is dumped whole (every getter, through KVC), as the model.
 */
static NSDictionary<NSString *, NSValue *> *getter_imps;
static NSArray<NSString *> *getter_names;
static NSMutableSet *asked;
static int asked_lines;

static IMP
getter_orig(SEL s)
{
	return [getter_imps[NSStringFromSelector(s)] pointerValue];
}

static void
note_ask(id self, SEL s, NSString *(^value)(void))
{
	NSString *kind = objc_getAssociatedObject(self, &ours_key);

	if (kind == nil) {
		return;
	}
	NSString *k = [NSString stringWithFormat:@"%@ %s", kind, sel_getName(s)];
	@synchronized (asked) {
		if ([asked containsObject:k] || asked_lines >= 160) {
			return;
		}
		[asked addObject:k];
		asked_lines++;
	}
	NSString *v = value();

	say_get(@"ASKED %@ %@ -> %@ (from %@)", kind, NSStringFromSelector(s), v.length > 160 ? [v substringToIndex:160] : v,
	    [NSThread callStackReturnAddresses].count > 2 ? [NSString stringWithFormat:@"%#lx",
	    (unsigned long)[[NSThread callStackReturnAddresses][2] unsignedLongValue]] : @"?");
}

static id
g_obj(id self, SEL s)
{
	id r = ((id (*)(id, SEL))getter_orig(s))(self, s);

	note_ask(self, s, ^{ return [[r description] stringByReplacingOccurrencesOfString:@"\n" withString:@" "] ?: @"nil"; });
	return r;
}

static uint64_t
g_int(id self, SEL s)
{
	uint64_t r = ((uint64_t (*)(id, SEL))getter_orig(s))(self, s);

	note_ask(self, s, ^{ return [NSString stringWithFormat:@"%#llx", (unsigned long long)r]; });
	return r;
}

static double
g_dbl(id self, SEL s)
{
	double r = ((double (*)(id, SEL))getter_orig(s))(self, s);

	note_ask(self, s, ^{ return [NSString stringWithFormat:@"%g", r]; });
	return r;
}

static void
wrap_getters(void)
{
	Class c = objc_getClass("ASDApp");
	unsigned n = 0;
	Method *list = c != Nil ? class_copyMethodList(c, &n) : NULL;
	NSMutableDictionary *imps = [NSMutableDictionary dictionary];
	NSMutableArray *names = [NSMutableArray array];

	asked = [NSMutableSet set];
	for (unsigned i = 0; i < n; i++) {
		const char *name = sel_getName(method_getName(list[i]));
		char ret[64] = "";
		IMP mine = NULL;

		if (method_getNumberOfArguments(list[i]) != 2 || name[0] == '.' || strncmp(name, "init", 4) == 0 ||
		    strcmp(name, "dealloc") == 0 || strcmp(name, "description") == 0 || strcmp(name, "hash") == 0 ||
		    strstr(name, "loadUpdateMetadata") != NULL) {
			continue;
		}
		method_getReturnType(list[i], ret, sizeof(ret));
		if (ret[0] == '@') {
			mine = (IMP)g_obj;
		} else if (ret[0] == 'd') {
			mine = (IMP)g_dbl;
		} else if (ret[0] != '\0' && strchr("cCsSiIlLqQB", ret[0]) != NULL) {
			mine = (IMP)g_int;
		}
		if (mine == NULL) {
			continue;
		}
		imps[@(name)] = [NSValue valueWithPointer:(const void *)method_getImplementation(list[i])];
		[names addObject:@(name)];
		method_setImplementation(list[i], mine);
	}
	free(list);
	getter_imps = [imps copy];
	getter_names = [names copy];
	say_get(@"ASDApp: %lu getters watched", (unsigned long)names.count);
}

/* the whole of one real installed app, as appstored made it */
static void
dump_real(id a)
{
	static bool done;
	NSMutableArray *parts = [NSMutableArray array];

	if (done) {
		return;
	}
	done = true;
	for (NSString *g in getter_names) {
		id v = value_of(a, g);

		[parts addObject:[NSString stringWithFormat:@"%@=%@", g, [[v description] stringByReplacingOccurrencesOfString:@"\n"
		    withString:@" "] ?: @"nil"]];
	}
	NSString *all = [parts componentsJoinedByString:@" "];
	for (NSUInteger at = 0; at < all.length; at += 380) {
		say_get(@"REAL APP %@", [all substringWithRange:NSMakeRange(at, MIN(380, all.length - at))]);
	}
}

static NSMutableSet *queries_told;

static void
tell_query(id q, NSUInteger real, int ours)
{
	NSString *t = [q description] ?: @"?";
	NSString *k = [NSString stringWithFormat:@"%@ %d", t, ours > 0];

	@synchronized (queries_told) {
		if ([queries_told containsObject:k] || queries_told.count >= 30) {
			return;
		}
		[queries_told addObject:k];
	}
	say_get(@"QUERY %@: appstored %lu, ours %d", t.length > 300 ? [t substringToIndex:300] : t, (unsigned long)real, ours);
}

static NSString *
query_text(id q)
{
	NSString *d = objc_getAssociatedObject(q, &text_key);

	if (d == nil) {
		d = [q description] ?: @"";
		objc_setAssociatedObject(q, &text_key, d, OBJC_ASSOCIATION_RETAIN);
	}
	return d;
}

/* does query Q's answer include our app A? */
static BOOL
wants(id q, NSString *text, id a)
{
	NSString *bid = value_of(a, @"bundleID");
	NSString *item = [value_of(a, @"storeItemID") description];

	(void)q;
	if ((bid.length && [text containsString:bid]) || (item.length && [text containsString:item])) {
		return YES;
	}
	if (![text containsString:@"isStoreApp == 1"]) {
		return NO;
	}
	for (NSString *no in @[ @"isUpdateAvailable", @"isBetaApp", @"isAppClip == 1", @"isSystemApp == 1", @"isManaged",
	    @"isFamilyShared", @"isPlaceholder", @"isOcelot", @"isWrapped", @"bundleID", @"storeItemID", @"isArcade" ]) {
		if ([text containsString:no]) {
			return NO;
		}
	}
	return YES;
}

static NSArray *
merge(NSArray *real, id q, int *added)
{
	NSString *text = query_text(q);
	NSDictionary *ours;
	NSMutableArray *out = [NSMutableArray array];
	NSMutableSet *done = [NSMutableSet set];

	@synchronized (our_apps) {
		ours = [our_apps copy];
	}
	*added = 0;
	for (id a in real) {
		NSString *bid = value_of(a, @"bundleID");
		id mine = bid != nil ? ours[bid] : nil;

		if (item_class == Nil && value_of(a, @"storeItemID") != nil) {
			item_class = [value_of(a, @"storeItemID") class];
		}
		if (mine == nil && objc_getAssociatedObject(a, &ours_key) == nil &&
		    ([value_of(a, @"status") unsignedLongLongValue] & STATUS_INSTALLED)) {
			dump_real(a);
		}
		if (mine != nil && wants(q, text, mine)) {
			[out addObject:mine];
			[done addObject:bid];
			(*added)++;
		} else {
			[out addObject:a];
		}
	}
	for (NSString *bid in ours) {
		if (![done containsObject:bid] && wants(q, text, ours[bid])) {
			[out addObject:ours[bid]];
			(*added)++;
		}
	}
	return out;
}

static void
note_query(id q)
{
	@synchronized (live_queries) {
		[live_queries addObject:q];
	}
}

/*
 * every live query gets a fresh snapshot: our apps merged into what appstored last said. NOT on the main
 * thread (a163 hung there at launch, 0x8badf00d): appstored's snapshots come on a queue of the query's own,
 * and an observer may well wait for the main thread -- so ours come from a serial queue of our own.
 */
static dispatch_queue_t
state_queue(void)
{
	static dispatch_queue_t q;
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		q = dispatch_queue_create("hakios.store.state", DISPATCH_QUEUE_SERIAL);
	});
	return q;
}

/*
 * (a167) "pushed" was NEVER logged, not even once: the push block never finished, so AppState never heard of a
 * download's progress or its end. Where it stands is kept here; watch_main() reports a push stuck 5+ s (the step,
 * then every thread's stack).
 */
static volatile const char *push_step;
static volatile uint64_t push_since;
static volatile int push_query_no;

/*
 * (a168: "no _sendResultsChangedWithResults: to call") on iOS 27 that method is objc_direct -- called with a plain
 * branch, not in the runtime -- so it was never hooked and nothing could be pushed. What it does at its end is
 * -[observer appQuery:resultsDidChange:] (the query's weak observer: AppState's QueryObservation). So THAT is
 * taken, on whatever class the observer is: appstored's own snapshots get our apps merged in there, and our
 * pushes call the original directly with the merged list.
 */
static NSMutableDictionary<NSValue *, NSValue *> *observer_imps;   /* Method -> its original IMP */
static int observers_hooked;

static IMP
observer_original(id observer, SEL s)
{
	Method m = class_getInstanceMethod(object_getClass(observer), s);
	NSValue *old;

	if (m == NULL) {
		return NULL;
	}
	@synchronized (observer_imps) {
		old = observer_imps[[NSValue valueWithPointer:m]];
	}
	return old != nil ? (IMP)[old pointerValue] : method_getImplementation(m);
}

static void
w_obs_changed(id self, SEL cmd, id q, id results)
{
	IMP old = observer_original(self, cmd);
	NSArray *real = [results isKindOfClass:NSArray.class] ? results : @[];
	int added = 0;

	note_query(q);
	objc_setAssociatedObject(q, &real_key, real, OBJC_ASSOCIATION_RETAIN);
	NSArray *m = merge(real, q, &added);
	tell_query(q, real.count, added);
	if (old != NULL && old != (IMP)w_obs_changed) {
		((void (*)(id, SEL, id, id))old)(self, cmd, q, m);
	}
}

static id
observer_of(id q)
{
	@try {
		return [q respondsToSelector:@selector(observer)] ? ((id (*)(id, SEL))objc_msgSend)(q, @selector(observer)) : nil;
	} @catch (id e) {
		return nil;
	}
}

static void
hook_observer(id q)
{
	id obs = observer_of(q);
	SEL s = sel_registerName("appQuery:resultsDidChange:");
	Method m = obs != nil ? class_getInstanceMethod(object_getClass(obs), s) : NULL;

	if (m == NULL) {
		return;
	}
	@synchronized (observer_imps) {
		NSValue *k = [NSValue valueWithPointer:m];

		if (observer_imps[k] != nil || method_getImplementation(m) == (IMP)w_obs_changed) {
			return;
		}
		observer_imps[k] = [NSValue valueWithPointer:(const void *)method_setImplementation(m, (IMP)w_obs_changed)];
		observers_hooked++;
	}
	say_get(@"observer %s: appQuery:resultsDidChange: taken (%d)", class_getName(object_getClass(obs)), observers_hooked);
}

static void
push_state(NSString *why)
{
	if (![why isEqualToString:@"progress"]) {
		say_get(@"push asked (%@)", why);
	}
	dispatch_async(state_queue(), ^{
		NSArray *queries;
		int sent = 0, ours = 0;

		SEL s = sel_registerName("appQuery:resultsDidChange:");
		int no_observer = 0;

		push_since = clock_gettime_nsec_np(CLOCK_MONOTONIC);
		push_step = "live_queries lock";
		@synchronized (live_queries) {
			queries = live_queries.allObjects;
		}
		for (id q in queries) {
			push_query_no = sent;
			push_step = "observer";
			hook_observer(q);
			id obs = observer_of(q);
			IMP old = obs != nil ? observer_original(obs, s) : NULL;

			if (old == NULL || old == (IMP)w_obs_changed) {
				no_observer++;
				continue;
			}
			push_step = "merge";
			NSArray *real = objc_getAssociatedObject(q, &real_key) ?: @[];
			int added = 0;
			NSArray *m = merge(real, q, &added);

			if (added == 0 && ![why isEqualToString:@"get failed"]) {
				continue;       /* (nothing of ours in this one: appstored's own answer stands) */
			}
			push_step = "appQuery:resultsDidChange:";
			((void (*)(id, SEL, id, id))old)(obs, s, q, m);
			sent++;
			ours += added;
		}
		push_step = NULL;
		static int progress_lines;

		if (![why isEqualToString:@"progress"] || progress_lines++ < 6) {
			say_get(@"STATE pushed (%@): %d queries told, %d of our apps in them; %lu queries, %d without observer", why, sent,
			    ours, (unsigned long)queries.count, no_observer);
		}
	});
}

static id
w_q_init(id self, SEL cmd, id data)
{
	id q = old_q_init(self, cmd, data);

	if (q != nil) {
		note_query(q);
	}
	return q;
}

static void
w_q_execute(id self, SEL cmd, id handler)
{
	const char *(*sig)(id) = (const char *(*)(id))dlsym(RTLD_DEFAULT, "_Block_signature");
	const char *s = handler != nil && sig != NULL ? sig(handler) : NULL;

	note_query(self);
	hook_observer(self);
	/*
	 * (12-12 all328) the Open button runs a query first (AppStore.app "ActionDispatcher[ASDAppQuery]:handleOpenAppAction",
	 * {... storeItemID IN {N}}) and launches only on its answer. appstored answers broad queries in ~50 ms but never these:
	 * the old 15 s Open, and nothing after KICKSTORE's restart. A query naming apps of ours is answered here at once; any
	 * other one with our apps in it that appstored leaves silent 2 s is answered from our records. First answer wins; a
	 * late real one only refreshes the cache.
	 */
	if (s != NULL && strcmp(s, "v24@?0@\"NSArray\"8@\"NSError\"16") == 0) {
		void (^orig)(id, id) = handler;
		id q = self;
		NSString *text = query_text(q);
		__block int answered = 0;

		if ([text containsString:@"storeItemID IN"] || [text containsString:@"bundleID IN"]) {
			int added = 0;
			NSArray *m = merge(@[], q, &added);

			if (added > 0) {
				answered = 1;
				orig(m, nil);
			}
		}
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
			int added = 0;
			NSArray *m;

			if (answered) {
				return;
			}
			m = merge(@[], q, &added);
			if (added > 0 && !__sync_lock_test_and_set(&answered, 1)) {
				orig(m, nil);
			}
		});
		old_q_execute(self, cmd, ^(id apps, id error) {
			NSArray *real = [apps isKindOfClass:NSArray.class] ? apps : @[];
			int added = 0;
			NSArray *m;

			hook_observer(q);
			objc_setAssociatedObject(q, &real_key, real, OBJC_ASSOCIATION_RETAIN);
			m = merge(real, q, &added);
			tell_query(q, real.count, added);
			if (__sync_lock_test_and_set(&answered, 1)) {
				return;
			}
			if (added > 0) {
				orig(m, nil);
			} else {
				orig(apps, error);
			}
		});
		return;
	}
	old_q_execute(self, cmd, handler);
}

static void
w_q_changed(id self, SEL cmd, id results)
{
	NSArray *real = [results isKindOfClass:NSArray.class] ? results : @[];
	int added = 0;

	note_query(self);
	objc_setAssociatedObject(self, &real_key, real, OBJC_ASSOCIATION_RETAIN);
	NSArray *m = merge(real, self, &added);
	tell_query(self, real.count, added);
	old_q_changed(self, cmd, m);
}

/* ---- Open: our apps are launched by LaunchServices here, not by appstored */

static NSString *
bundle_of(id app)
{
	return [app isKindOfClass:NSString.class] ? app : value_of(app, @"bundleID");
}

static BOOL
is_ours(NSString *bid)
{
	@synchronized (our_apps) {
		return bid != nil && our_apps[bid] != nil;
	}
}

static BOOL
open_app(NSString *bid)
{
	Class ws = objc_getClass("LSApplicationWorkspace");
	id w = ws != Nil ? ((id (*)(id, SEL))objc_msgSend)(ws, sel_registerName("defaultWorkspace")) : nil;
	BOOL ok = w != nil && ((BOOL (*)(id, SEL, id))objc_msgSend)(w, sel_registerName("openApplicationWithBundleID:"), bid);

	say_get(@"Open %@: %@", bid, ok ? @"launched" : @"LaunchServices said no");
	if (!ok) {
		/* (12-12) FrontBoard's open service, as appstored would ask it */
		dlopen("/System/Library/PrivateFrameworks/FrontBoardServices.framework/FrontBoardServices", RTLD_LAZY);
		Class fbs = objc_getClass("FBSOpenApplicationService");
		id svc = fbs != Nil && [fbs respondsToSelector:sel_registerName("serviceWithDefaultShellEndpoint")]
		    ? ((id (*)(id, SEL))objc_msgSend)(fbs, sel_registerName("serviceWithDefaultShellEndpoint")) : nil;
		SEL open = sel_registerName("openApplication:withOptions:completion:");

		if (svc != nil && [svc respondsToSelector:open]) {
			((void (*)(id, SEL, id, id, id))objc_msgSend)(svc, open, bid, nil, ^(id process, NSError *error) {
				say_get(@"Open %@ through FrontBoard: %@", bid, error != nil ? error.localizedDescription : @"launched");
			});
			ok = YES;
		}
	}
	return ok;
}

/* (12-12) any installed app LaunchServices knows is opened here, even when not in our records: appstored can't */
static BOOL
open_here(NSString *bid)
{
	return bid != nil && (is_ours(bid) || app_record(bid) != nil);
}

static void
w_launch(id self, SEL cmd, id app)
{
	NSString *bid = bundle_of(app);

	if (open_here(bid)) {
		open_app(bid);
		return;
	}
	old_launch(self, cmd, app);
}

static void
w_launch_h(id self, SEL cmd, id app, id handler)
{
	NSString *bid = bundle_of(app);
	const char *(*sig)(id) = (const char *(*)(id))dlsym(RTLD_DEFAULT, "_Block_signature");
	const char *s = handler != nil && sig != NULL ? sig(handler) : NULL;

	if (!open_here(bid)) {
		old_launch_h(self, cmd, app, handler);
		return;
	}
	BOOL ok = open_app(bid);
	NSError *e = ok ? nil : [NSError errorWithDomain:NSCocoaErrorDomain code:NSFeatureUnsupportedError userInfo:nil];

	if (s != NULL && strcmp(s, "v20@?0B8@\"NSError\"12") == 0) {
		((void (^)(BOOL, NSError *))handler)(ok, e);
	} else if (s != NULL && strcmp(s, "v16@?0@\"NSError\"8") == 0) {
		((void (^)(NSError *))handler)(e);
	}
}

/* ---- the apps installed before: which of them are store apps, and their item IDs */

static void
lookup_items(NSArray<NSString *> *bids, void (^done)(NSDictionary *found))
{
	NSString *list = [bids componentsJoinedByString:@","];
	NSURL *u = [NSURL URLWithString:[NSString stringWithFormat:@"https://itunes.apple.com/lookup?bundleId=%@&country=%@",
	    [list stringByAddingPercentEncodingWithAllowedCharacters:NSCharacterSet.URLQueryAllowedCharacterSet], LOOKUP_COUNTRY]];

	[[NSURLSession.sharedSession dataTaskWithURL:u completionHandler:^(NSData *data, NSURLResponse *r, NSError *e) {
		NSDictionary *j = data != nil ? [NSJSONSerialization JSONObjectWithData:data options:0 error:nil] : nil;
		NSArray *results = [j isKindOfClass:NSDictionary.class] ? j[@"results"] : nil;
		NSMutableDictionary *found = [NSMutableDictionary dictionary];

		if (![results isKindOfClass:NSArray.class]) {
			say_get(@"lookup of %lu bundle(s) failed: %@", (unsigned long)bids.count, e.localizedDescription ?: @"no answer");
			done(nil);
			return;
		}
		for (NSDictionary *one in results) {
			if ([one isKindOfClass:NSDictionary.class] && [one[@"bundleId"] isKindOfClass:NSString.class] && one[@"trackId"]) {
				found[one[@"bundleId"]] = [one[@"trackId"] description];
			}
		}
		for (NSString *bid in bids) {
			if (found[bid] == nil) {
				found[bid] = @"";       /* not in the store (TrollStore, Sileo...): not asked again */
			}
		}
		done(found);
	}] resume];
}

static void
sync_installed(NSString *why)
{
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
		Class ws = objc_getClass("LSApplicationWorkspace");
		id w = ws != Nil ? ((id (*)(id, SEL))objc_msgSend)(ws, sel_registerName("defaultWorkspace")) : nil;
		NSArray *all = w != nil ? ((id (*)(id, SEL))objc_msgSend)(w, sel_registerName("allInstalledApplications")) : nil;
		NSMutableDictionary<NSString *, NSString *> *user = [NSMutableDictionary dictionary];   /* bid -> name */

		for (id p in all) {
			NSString *bid = value_of(p, @"bundleIdentifier");

			if (bid.length && [value_of(p, @"applicationType") isEqual:@"User"]) {
				user[bid] = value_of(p, @"localizedName") ?: bid;
			}
		}
		NSDictionary *items = known_items();
		NSMutableArray *unknown = [NSMutableArray array];

		for (NSString *bid in user) {
			if (items[bid] == nil) {
				[unknown addObject:bid];
			}
		}
		state_say(@"sync (%@): %lu user apps, %lu not looked up yet", why, (unsigned long)user.count,
		    (unsigned long)unknown.count);
		void (^apply)(NSDictionary *) = ^(NSDictionary *it) {
			NSMutableDictionary *made = [NSMutableDictionary dictionary];
			NSSet *busy;
			int n = 0;

			/* the ASDApps are made (LaunchServices asked) with no lock held; then swapped in */
			for (NSString *bid in user) {
				NSString *item = it[bid];
				id a = item.length ? make_app(bid, item, user[bid], STATUS_INSTALLED | STATUS_STORE_APP, nil) : nil;

				if (a != nil) {
					made[bid] = a;
				}
			}
			@synchronized (running) {
				busy = [running copy];
			}
			@synchronized (our_apps) {
				for (NSString *bid in our_apps.allKeys) {
					if (![busy containsObject:bid] && made[bid] == nil) {
						[our_apps removeObjectForKey:bid];      /* deleted since */
					}
				}
				for (NSString *bid in made) {
					if (![busy containsObject:bid]) {
						our_apps[bid] = made[bid];
						n++;
					}
				}
			}
			state_say(@"installed store apps (%@): %d of %lu user apps", why, n, (unsigned long)user.count);
			push_state(why);
		};
		if (unknown.count == 0) {
			apply(items);
			return;
		}
		lookup_items(unknown, ^(NSDictionary *found) {
			if (found != nil) {
				remember_items(found);
			}
			apply(known_items());
		});
	});
}

static void
install_state_hooks(void)
{
	Class q = objc_getClass("ASDAppQuery"), lib = objc_getClass("ASDAppLibrary");
	struct { Class cls; bool meta; const char *sel; IMP imp; IMP *old; } m[] = {
		{ q, false, "initWithConditionsData:", (IMP)w_q_init, (IMP *)&old_q_init },
		{ q, false, "executeQueryWithResultHandler:", (IMP)w_q_execute, (IMP *)&old_q_execute },
		{ q, false, "_sendResultsChangedWithResults:", (IMP)w_q_changed, (IMP *)&old_q_changed },
		{ lib, true, "launchApp:", (IMP)w_launch, (IMP *)&old_launch },
		{ lib, true, "launchApp:withResultHandler:", (IMP)w_launch_h, (IMP *)&old_launch_h },
	};
	int done = 0;

	queries_told = [NSMutableSet set];
	wrap_getters();
	install_retry();
	for (size_t i = 0; i < sizeof(m) / sizeof(m[0]); i++) {
		if (m[i].cls == Nil) {
			continue;
		}
		Method method = m[i].meta ? class_getClassMethod(m[i].cls, sel_registerName(m[i].sel))
		    : class_getInstanceMethod(m[i].cls, sel_registerName(m[i].sel));

		if (method != NULL) {
			*m[i].old = method_setImplementation(method, m[i].imp);
			done++;
		}
	}
	say_get(@"button state: %d of %zu ASDAppQuery/ASDAppLibrary methods taken", done, sizeof(m) / sizeof(m[0]));
	/*
	 * NOTHING is started here: this runs inside dyld's initializers (libhakios-store's constructor), with the
	 * loader's lock held by the main thread. a163/a164 started the LaunchServices scan on a background queue
	 * from here; it needed the loader (classes, frameworks) while the main thread waited on it -- the store
	 * stayed white and was killed (0x8badf00d), and even the watchdog's thread dump stalled on dyld's lock.
	 * The scan runs when the app becomes active (that is also the first launch) -- the main queue only drains
	 * once launching is over.
	 */
	[NSNotificationCenter.defaultCenter addObserverForName:UIApplicationDidBecomeActiveNotification object:nil
	    queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *n) {
		sync_installed(@"active");
	}];
}

/* ======================================================================== "Cannot Connect": 429, retried */

/*
 * (a168, owner: "Cannot connect, the page couldn't be loaded" -- Retry a dozen times) Apple's catalog server
 * (amp-api*.apps.apple.com) answers some page requests with 429 Too Many Requests: a real iPhone's media token is
 * backed by a Private Access Token (device attestation), which this phone cannot make (libhakios-mescal refuses
 * the fetch), so AMS uses the anonymous storefront token, which Apple throttles. The App Store shows a 429 as
 * "Cannot Connect". Retry is what the owner did by hand; this does it in the request itself: every GET to an
 * amp-api host goes through HKRetryProtocol (added to every session configuration of the App Store), which
 * sends it again after a short wait while the answer is 429/503 (up to 5 tries, Retry-After honoured up to 4 s),
 * and hands the App Store only the last answer.
 */
static NSString *const HKRetryMark = @"HakiosRetryInner";
static int retry_lines;
static int auth_diag_lines;

@interface HKRetryProtocol : NSURLProtocol
@end

@implementation HKRetryProtocol {
	NSURLSessionDataTask *_inner;
	NSThread *_thread;
	NSArray *_modes;
	int _tries;
	BOOL _stopped;
	BOOL _holdsSlot;
}

+ (NSURLSession *)session
{
	static NSURLSession *s;
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		NSURLSessionConfiguration *c = [NSURLSessionConfiguration defaultSessionConfiguration];

		c.HTTPCookieStorage = NSHTTPCookieStorage.sharedHTTPCookieStorage;
		s = [NSURLSession sessionWithConfiguration:c];
	});
	return s;
}

+ (BOOL)canInitWithRequest:(NSURLRequest *)r
{
	if ([NSURLProtocol propertyForKey:HKRetryMark inRequest:r] != nil || ![r.HTTPMethod isEqualToString:@"GET"]) {
		return NO;
	}
	NSString *host = r.URL.host;

	return host != nil && [host hasPrefix:@"amp-api"] && [host hasSuffix:@".apple.com"];
}

+ (NSURLRequest *)canonicalRequestForRequest:(NSURLRequest *)r
{
	return r;
}

/* amp-api 429s on bursts (>~10 at once); gate to AMP_GATE in flight, the rest queue here */
+ (dispatch_semaphore_t)gate
{
	static dispatch_semaphore_t g;
	static dispatch_once_t once;
	dispatch_once(&once, ^{ g = dispatch_semaphore_create(4); });
	return g;
}

- (void)releaseSlot
{
	@synchronized (self) {
		if (_holdsSlot) {
			_holdsSlot = NO;
			dispatch_semaphore_signal([HKRetryProtocol gate]);
		}
	}
}

- (void)startLoading
{
	_thread = NSThread.currentThread;
	_modes = @[ NSRunLoop.currentRunLoop.currentMode ?: NSDefaultRunLoopMode ];
	[self attempt];   /* concurrency is gated at the task-resume hook in inject_store.c (covers all sessions) */
}

- (void)attempt
{
	NSMutableURLRequest *m = [self.request mutableCopy];

	[NSURLProtocol setProperty:@YES forKey:HKRetryMark inRequest:m];
	/* the App Store session's own extra headers (User-Agent and the like), which a session adds by itself */
	@try {
		id session = [self.task valueForKey:@"session"];
		NSDictionary *extra = [[session configuration] HTTPAdditionalHeaders];

		for (NSString *k in extra) {
			if ([k isKindOfClass:NSString.class] && [m valueForHTTPHeaderField:k] == nil && [extra[k] isKindOfClass:NSString.class]) {
				[m setValue:extra[k] forHTTPHeaderField:k];
			}
		}
	} @catch (id e) {
	}
	if (_tries == 0 && auth_diag_lines < 40) {
		auth_diag_lines++;
		NSString *auth = [m valueForHTTPHeaderField:@"Authorization"];
		if (auth == nil) {
			say_get(@"authdiag: %@ -- NO Authorization header", self.request.URL.path);
		} else {
			NSString *tok = [auth hasPrefix:@"Bearer "] ? [auth substringFromIndex:7] : auth;
			NSArray *ps = [tok componentsSeparatedByString:@"."];
			NSString *shown = ps.count >= 2 ? [NSString stringWithFormat:@"%@.%@.<sig>", ps[0], ps[1]] : @"(not-jwt)";
			say_get(@"authdiag: %@ -- len %lu jwt %@ hdrs [%@]", self.request.URL.path,
			    (unsigned long)tok.length, shown, [[m.allHTTPHeaderFields allKeys] componentsJoinedByString:@","]);
		}
	}
	_tries++;
	__weak HKRetryProtocol *weak = self;
	_inner = [[HKRetryProtocol session] dataTaskWithRequest:m completionHandler:^(NSData *data, NSURLResponse *resp, NSError *e) {
		HKRetryProtocol *me = weak;

		if (me != nil) {
			[me finished:data response:resp error:e];
		}
	}];
	[_inner resume];
}

- (void)finished:(NSData *)data response:(NSURLResponse *)resp error:(NSError *)e
{
	NSInteger status = [resp isKindOfClass:NSHTTPURLResponse.class] ? ((NSHTTPURLResponse *)resp).statusCode : 0;

	if (_stopped) {
		return;
	}
	if ((status == 429 || status == 503) && _tries < 5) {
		NSString *after = ((NSHTTPURLResponse *)resp).allHeaderFields[@"Retry-After"];
		double wait = after.doubleValue > 0 ? MIN(after.doubleValue, 4.0) : 0.4 * (1 << (_tries - 1));

		if (retry_lines++ < 60) {
			say_get(@"net: %ld on %@ -- try %d again in %.1f s", (long)status, self.request.URL.path, _tries + 1, wait);
		}
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(wait * NSEC_PER_SEC)),
		    dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			if (!self->_stopped) {
				[self attempt];
			}
		});
		return;
	}
	if ((status >= 400 || e != nil) && retry_lines++ < 60) {
		say_get(@"net: %@ after %d tries: %ld %@", self.request.URL.path, _tries, (long)status,
		    e != nil ? e.localizedDescription : @"");
	}
	[self releaseSlot];
	NSMutableDictionary *out = [NSMutableDictionary dictionary];

	if (data != nil) out[@"data"] = data;
	if (resp != nil) out[@"resp"] = resp;
	if (e != nil) out[@"error"] = e;
	[self performSelector:@selector(deliver:) onThread:_thread withObject:out waitUntilDone:NO modes:_modes];
}

- (void)deliver:(NSDictionary *)out
{
	id<NSURLProtocolClient> c = self.client;

	if (_stopped) {
		return;
	}
	if (out[@"error"] != nil) {
		[c URLProtocol:self didFailWithError:out[@"error"]];
		return;
	}
	[c URLProtocol:self didReceiveResponse:out[@"resp"] cacheStoragePolicy:NSURLCacheStorageNotAllowed];
	if (out[@"data"] != nil) {
		[c URLProtocol:self didLoadData:out[@"data"]];
	}
	[c URLProtocolDidFinishLoading:self];
}

- (void)stopLoading
{
	_stopped = YES;
	[self releaseSlot];
	[_inner cancel];
}

@end

/* every session the App Store makes gets HKRetryProtocol first in its configuration's protocol list */
static id (*old_session_make)(id, SEL, id, id, id);
static int sessions_told;

static id
w_session_make(id self, SEL cmd, NSURLSessionConfiguration *config, id delegate, id queue)
{
	if (config != nil) {
		@try {
			NSArray *list = config.protocolClasses ?: @[];

			if (![list containsObject:HKRetryProtocol.class]) {
				config.protocolClasses = [@[ HKRetryProtocol.class ] arrayByAddingObjectsFromArray:list];
			}
			if (sessions_told++ < 8) {
				say_get(@"net: session for %s gets the 429 retry", delegate != nil ? object_getClassName(delegate) : "(no delegate)");
			}
		} @catch (id e) {
		}
	}
	return old_session_make(self, cmd, config, delegate, queue);
}

static void
install_retry(void)
{
	Method m = class_getClassMethod(NSURLSession.class, @selector(sessionWithConfiguration:delegate:delegateQueue:));

	if (m != NULL) {
		old_session_make = (id (*)(id, SEL, id, id, id))method_setImplementation(m, (IMP)w_session_make);
	}
	say_get(@"429 retry for the catalog: %s", m != NULL ? "on" : "NOT POSSIBLE");
}

/* ======================================================================== GET */

static void
run_get(NSString *bid, NSString *item, NSString *name)
{
	@synchronized (running) {
		if ([running containsObject:bid]) {
			say_get(@"%@ is already being fetched: tap ignored", bid);
			return;
		}
		[running addObject:bid];
	}
	NSString *label = name.length ? name : bid;
	NSProgress *progress = [NSProgress progressWithTotalUnitCount:100];
	__block NSString *failure = @"The installer stopped without an answer";
	__block int last = -1;

	@synchronized (our_apps) {
		id a = make_app(bid, item, name, STATUS_PLACEHOLDER | STATUS_STORE_APP, progress);

		if (a != nil) {
			our_apps[bid] = a;
		}
	}
	push_state(@"get started");
	/*
	 * (a167) the size first: without it installerd's download part stays at 5 % ("GET BID 0"), and the ring with it.
	 * Apple's public lookup has fileSizeBytes; no answer within 6 s = go without.
	 */
	NSURL *lookup = [NSURL URLWithString:item.length
	    ? [NSString stringWithFormat:@"https://itunes.apple.com/lookup?id=%@&country=%@", item, LOOKUP_COUNTRY]
	    : [NSString stringWithFormat:@"https://itunes.apple.com/lookup?bundleId=%@&country=%@", bid, LOOKUP_COUNTRY]];
	NSURLSessionConfiguration *cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];

	cfg.timeoutIntervalForRequest = 6;
	cfg.timeoutIntervalForResource = 6;
	[[[NSURLSession sessionWithConfiguration:cfg] dataTaskWithURL:lookup completionHandler:^(NSData *data, NSURLResponse *r, NSError *e) {
		NSDictionary *j = data != nil ? [NSJSONSerialization JSONObjectWithData:data options:0 error:nil] : nil;
		NSArray *results = [j isKindOfClass:NSDictionary.class] ? j[@"results"] : nil;
		NSDictionary *first = [results isKindOfClass:NSArray.class] && results.count ? results[0] : nil;
		id bytes = [first isKindOfClass:NSDictionary.class] ? first[@"fileSizeBytes"] : nil;
		long long size = [bytes respondsToSelector:@selector(longLongValue)] ? [bytes longLongValue] : 0;

		(void)r;
		say_get(@"%@ (%@, item %@, %lld bytes%@) -> installerd", bid, label, item ?: @"-", size,
		    e != nil ? @", size lookup failed" : @"");
		hakios_installer_talk([NSString stringWithFormat:@"GET %@ %lld", bid, size], ^(NSString *line) {
		if ([line hasPrefix:@"progress "]) {
			int p = [line substringFromIndex:9].intValue;

			if (p != last) {
				last = p;
				dispatch_async(dispatch_get_main_queue(), ^{
					progress.completedUnitCount = MIN(MAX(p, 0), 99);
					/*
					 * (a168) AppState read our record's progress once (4 %) and never again: a fresh record
					 * per step, pushed, the way appstored sends a new snapshot as a download moves.
					 */
					@synchronized (our_apps) {
						id a = make_app(bid, item, name, STATUS_PLACEHOLDER | STATUS_STORE_APP, progress);

						/* (not over the installed record, should this step come after the end) */
						if (a != nil && our_apps[bid] != nil &&
						    ([value_of(our_apps[bid], @"status") unsignedLongLongValue] & STATUS_INSTALLED) == 0) {
							our_apps[bid] = a;
						}
					}
					push_state(@"progress");
				});
			}
		} else if ([line hasPrefix:@"done"]) {
			failure = nil;
		} else if ([line hasPrefix:@"error "]) {
			failure = [line substringFromIndex:6];
		}
	}, ^(NSString *unreachable) {
		NSString *why = unreachable ?: failure;

		@synchronized (running) {
			[running removeObject:bid];
		}
		say_get(@"%@: %@", bid, why ?: @"installed");
		@synchronized (our_apps) {
			if (why == nil) {
				progress.completedUnitCount = 100;
				id a = make_app(bid, item, name, STATUS_INSTALLED | STATUS_STORE_APP, nil);

				if (a != nil) {
					our_apps[bid] = a;
				}
			} else {
				[our_apps removeObjectForKey:bid];
			}
		}
		if (why == nil && item.length) {
			remember_items(@{ bid: item });
		}
		push_state(why == nil ? @"installed" : @"get failed");
		/*
		 * (12-12, owner: the grey spinner instead of Open after an install) the App Store's AppState only leaves its
		 * "installing" step when appstored restarts (its crash loop did that until 12-07 = Open "worked before"); no
		 * in-process notice was enough (all316-321). So installerd restarts appstored 1.5 s after an install (KICKSTORE).
		 */
		if (why == nil) {
			dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 1500 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
				hakios_installer_talk(@"KICKSTORE", ^(NSString *answer) {
					say_get(@"%@: KICKSTORE: %@", bid, answer);
				}, ^(NSString *unreachable) {
					if (unreachable != nil) {
						say_get(@"%@: KICKSTORE: installerd unreachable: %@", bid, unreachable);
					}
				});
			});
		}
		if ([why isEqualToString:@"needlogin"]) {
			hakios_account_present_signin();
		} else if (why != nil) {
			hakios_alert([NSString stringWithFormat:@"Couldn’t get “%@”", label], why);
		}
	});
	}] resume];
}

/* the item ID or the bundle ID may be missing: Apple's public lookup has the other */
static void
get_item(NSString *item, NSString *name)
{
	NSURL *u = [NSURL URLWithString:[NSString stringWithFormat:@"https://itunes.apple.com/lookup?id=%@&country=%@",
	    item, LOOKUP_COUNTRY]];

	[[NSURLSession.sharedSession dataTaskWithURL:u completionHandler:^(NSData *data, NSURLResponse *r, NSError *e) {
		NSDictionary *j = data != nil ? [NSJSONSerialization JSONObjectWithData:data options:0 error:nil] : nil;
		NSArray *results = [j isKindOfClass:NSDictionary.class] ? j[@"results"] : nil;
		NSDictionary *first = [results isKindOfClass:NSArray.class] && results.count ? results[0] : nil;
		NSString *bid = [first isKindOfClass:NSDictionary.class] ? first[@"bundleId"] : nil;

		if (![bid isKindOfClass:NSString.class] || bid.length == 0) {
			say_get(@"item %@: no bundle ID from the lookup (%@)", item, e.localizedDescription ?: @"empty answer");
			hakios_alert([NSString stringWithFormat:@"Couldn’t get “%@”", name.length ? name : item],
			    @"This app was not found in the store.");
			return;
		}
		run_get(bid, item, name.length ? name : first[@"trackName"]);
	}] resume];
}

static void
get_bundle(NSString *bid, NSString *name)
{
	lookup_items(@[ bid ], ^(NSDictionary *found) {
		NSString *item = found[bid];

		dispatch_async(dispatch_get_main_queue(), ^{
			run_get(bid, item.length ? item : nil, name);
		});
	});
}

/* ======================================================================== the purchase calls */

static NSString *
string_of(id object, NSArray<NSString *> *keys)
{
	for (NSString *k in keys) {
		id v = value_of(object, k);

		if (v != nil && v != NSNull.null) {
			NSString *s = [v description];

			if (s.length && ![s isEqualToString:@"0"]) {
				return s;
			}
		}
	}
	return nil;
}

static void
take_one(id purchase)
{
	NSString *bid = string_of(purchase, @[ @"bundleID", @"bundleIdentifier" ]);
	NSString *item = string_of(purchase, @[ @"itemID", @"itemIdentifier", @"adamID" ]);
	NSString *name = string_of(purchase, @[ @"itemName", @"name", @"title" ]);

	say_get(@"purchase taken: bundle %@ item %@ name %@ (%@)", bid ?: @"-", item ?: @"-", name ?: @"-",
	    NSStringFromClass([purchase class]));
	if (bid.length && item.length) {
		run_get(bid, item, name);
	} else if (bid.length) {
		get_bundle(bid, name);
	} else if (item.length) {
		get_item(item, name);
	} else {
		say_get(@"nothing to get from %@", [purchase description]);
		hakios_alert(@"Couldn’t get this app", @"The App Store did not say which app it is.");
	}
}

static void
take_all(id what, const char *where, id handler)
{
	const char *(*block_signature)(void *) = (const char *(*)(void *))dlsym(RTLD_DEFAULT, "_Block_signature");
	const char *sig = handler != nil && block_signature != NULL ? block_signature((__bridge void *)handler) : NULL;

	say_get(@"%s: NOT sent to appstored; handler %s", where, sig ?: "(none)");
	if ([what isKindOfClass:NSArray.class]) {
		for (id one in (NSArray *)what) {
			take_one(one);
		}
	} else if (what != nil) {
		id inner = value_of(what, @"purchases");     /* a request or its options */

		if ([inner isKindOfClass:NSArray.class]) {
			for (id one in (NSArray *)inner) {
				take_one(one);
			}
		} else {
			take_one(what);
		}
	}
	/*
	 * The handler: startPurchase:withResultHandler:'s is v24@?0@"ASDPurchaseResult"8@"NSError"16. Answered
	 * with no result and NSUserCancelledError, the error Apple's UI takes silently; the button's ring then
	 * comes from our ASDApp (above). Only handlers of exactly that shape (or a lone NSError) are answered: a
	 * nil where Swift expects a value is a crash.
	 */
	if (handler != nil && sig != NULL) {
		NSError *cancelled = [NSError errorWithDomain:NSCocoaErrorDomain code:NSUserCancelledError userInfo:nil];
		bool pair = strcmp(sig, "v24@?0@\"ASDPurchaseResult\"8@\"NSError\"16") == 0;
		bool lone = strcmp(sig, "v16@?0@\"NSError\"8") == 0;
		id h = handler;

		if (pair || lone) {
			dispatch_async(dispatch_get_main_queue(), ^{
				if (pair) {
					((void (^)(id, NSError *))h)(nil, cancelled);
				} else {
					((void (^)(NSError *))h)(cancelled);
				}
			});
		} else {
			say_get(@"handler of this shape is not answered");
		}
	}
}

static void
m_process_many(id self, SEL cmd, id purchases, id handler)
{
	take_all(purchases, "processPurchases:withResponseHandler:", handler);
}

static void
m_process_one(id self, SEL cmd, id purchase, id handler)
{
	take_all(purchase, "processPurchase:withResponseHandler:", handler);
}

static void
m_start(id self, SEL cmd, id purchase, id handler)
{
	take_all(purchase, "startPurchase:withResultHandler:", handler);
}

static void
m_batch(id self, SEL cmd, id batch, id params, id handler)
{
	take_all(batch, "purchaseBatch:additionalBuyParams:withResultHandler:", handler);
}

static void
m_batch_meta(id self, SEL cmd, id items, id params, id handler)
{
	take_all(items, "purchaseBatchWithItemMetadata:additionalBuyParams:withResultHandler:", handler);
}

static void
m_request_start(id self, SEL cmd, id handler)
{
	id options = value_of(self, @"options") ?: value_of(self, @"requestOptions");

	take_all(options ?: self, "-[ASDPurchaseRequest startWithCompletionBlock:]", handler);
}

/*
 * a main-thread watchdog (a163 died of 0x8badf00d with no clue left): every 2 s the main thread is asked to
 * answer; 5 s without an answer and every thread's stack is written to the log (libhakios-store's dump), at
 * most 3 times.
 */
static void
watch_main(void)
{
	[NSThread detachNewThreadWithBlock:^{
		void (*dump)(void) = (void (*)(void))dlsym(RTLD_DEFAULT, "hakios_store_threads");
		__block volatile long answered = 0;
		long asked = 0;
		int dumps = 0;

		int push_dumps = 0;

		for (;;) {
			asked++;
			long mine = asked;
			dispatch_async(dispatch_get_main_queue(), ^{
				answered = mine;
			});
			sleep(5);
			const char *step = (const char *)push_step;
			if (step != NULL && clock_gettime_nsec_np(CLOCK_MONOTONIC) - push_since > 5000000000ull && push_dumps < 2) {
				push_dumps++;
				say_get(@"STATE PUSH STUCK 5+ s at \"%s\" (query %d; dump %d)", step, push_query_no, push_dumps);
				if (dump != NULL) {
					dump();
				}
			}
			if (answered < mine && dumps < 3) {
				dumps++;
				say_get(@"MAIN THREAD STUCK for 5+ s (dump %d)", dumps);
				if (dump != NULL) {
					dump();
				}
			}
			while (answered < mine) {
				sleep(1);
			}
			sleep(2);
		}
	}];
}

/*
 * The Arcade tab (2026-12-20, iOS 27.0). Before it asks for its page, AppStoreKit (ArcadeSubscriptionManager) asks
 * AppStoreDaemon for the account's subscriptions -- the ones saved, and if they are old the ones Apple has -- and for the
 * introductory offers it has used. appstored would get them from Apple with a request it cannot sign here, has none saved,
 * and answers with an error; on an error in any of them the state is "Unknown (Failed Fetch)" and the tab says "Cannot
 * Connect" (SubscriptionStateFetchError). So an error without an answer, or no answer in time, becomes what is known:
 *   saved ones    none, and old (so that Apple's are still asked for)
 *   Apple's       none
 *   offers        not known
 * The tab then shows the page of somebody who has not subscribed. An answer of appstored's is never changed, and no
 * subscription is ever made up. (The blocks' types are those in AppStoreKit's own block signatures: v32@?0@"NSArray"8B16B20
 * @"NSError"24 and v28@?0@"NSArray"8B16@"NSError"20.)
 */
#define ARCADE_WAIT_MS          1500    /* for appstored's answer (one from its own file takes a few ms); the tab itself gives
                                         * up after 6 to 12 s in all (menu131, where this was 6 s for each question) */
#define ARCADE_WAIT_AGAIN_MS    200     /* an appstored that has left one question unanswered leaves the next ones too */

#define ARCADE_NO_ANSWER        @"no answer in time"

typedef void (^fetched_done)(NSArray *list, BOOL cached, BOOL expired, NSError *error);
typedef void (^saved_done)(NSArray *list, BOOL expired, NSError *error);
static void (*old_fetch)(id, SEL, unsigned long, BOOL, BOOL, id, fetched_done);
static void (*old_fetch_by)(id, SEL, unsigned long, BOOL, id, fetched_done);
static void (*old_saved)(id, SEL, unsigned long, saved_done);
static void (*old_offers)(id, SEL, saved_done);

/* ONE answer reaches DONE: appstored's, or what is known when that is an error or late. WITHOUT: the list then (nil: not
 * known), OLD: whether it counts as old. */
static saved_done
answer_once(NSString *what, NSArray *without, BOOL old, saved_done done)
{
	static _Atomic bool silent;             /* appstored has left a question unanswered */
	int64_t wait_ms = silent ? ARCADE_WAIT_AGAIN_MS : ARCADE_WAIT_MS;
	__block BOOL answered = NO;
	NSObject *lock = [NSObject new];
	saved_done once = ^(NSArray *list, BOOL expired, NSError *error) {
		@synchronized (lock) {
			if (answered) {
				return;
			}
			answered = YES;
			if ([error.domain isEqualToString:ARCADE_NO_ANSWER]) {
				silent = true;
			}
		}
		if (list == nil && error != nil) {
			say_get(@"Arcade: %@: not to be had (%@ %ld)", what, error.domain, (long)error.code);
			done(without, old, nil);
		} else {
			say_get(@"Arcade: %@: %@ from appstored%s%s", what, list == nil ? @"nothing" : @(list.count),
			    expired ? ", old" : "", error != nil ? ", and an error" : "");
			done(list, expired, error);
		}
	};

	say_get(@"Arcade: %@: asked", what);
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, wait_ms * (int64_t)NSEC_PER_MSEC),
	    dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		once(nil, NO, [NSError errorWithDomain:ARCADE_NO_ANSWER code:(NSInteger)wait_ms userInfo:nil]);
	});
	return once;
}

static fetched_done
fetched_once(unsigned long segment, fetched_done done)
{
	__block BOOL was_cached = NO;
	saved_done once = answer_once([NSString stringWithFormat:@"subscriptions (segment %lu)", segment], @[], NO,
	    ^(NSArray *list, BOOL expired, NSError *error) {
		done(list, was_cached, expired, error);
	});

	return ^(NSArray *list, BOOL cached, BOOL expired, NSError *error) {
		was_cached = list != nil && cached;
		once(list, expired, error);
	};
}

static void
m_fetch(id self, SEL _cmd, unsigned long segment, BOOL ignore_caches, BOOL background, id bundle_id, fetched_done done)
{
	old_fetch(self, _cmd, segment, ignore_caches, background, bundle_id, done == nil ? nil : fetched_once(segment, done));
}

static void
m_fetch_by(id self, SEL _cmd, unsigned long segment, BOOL ignore_caches, id bundle_id, fetched_done done)
{
	old_fetch_by(self, _cmd, segment, ignore_caches, bundle_id, done == nil ? nil : fetched_once(segment, done));
}

static void
m_saved(id self, SEL _cmd, unsigned long segment, saved_done done)
{
	old_saved(self, _cmd, segment, done == nil ? nil :
	    answer_once([NSString stringWithFormat:@"saved subscriptions (segment %lu)", segment], @[], YES, done));
}

static void
m_offers(id self, SEL _cmd, saved_done done)
{
	old_offers(self, _cmd, done == nil ? nil : answer_once(@"offers used", nil, NO, done));
}

static int
install_arcade(void)
{
	Class c = objc_getClass("ASDSubscriptionEntitlements");
	struct { const char *sel; IMP imp; IMP *old; } m[] = {
		{ "getSubscriptionEntitlementsForSegment:ignoreCaches:isBackground:requestingBundleId:withCacheInfoResultHandler:",
		  (IMP)m_fetch, (IMP *)&old_fetch },
		{ "getSubscriptionEntitlementsForSegment:ignoreCaches:requestingBundleId:withCacheInfoResultHandler:",
		  (IMP)m_fetch_by, (IMP *)&old_fetch_by },
		{ "getCachedSubscriptionEntitlementsForSegment:withResultHandler:", (IMP)m_saved, (IMP *)&old_saved },
		{ "getAppStoreConsumedIntroOfferFamilyIdsWithResultHandler:", (IMP)m_offers, (IMP *)&old_offers },
	};
	int done = 0;

	for (size_t i = 0; c != Nil && i < sizeof(m) / sizeof(m[0]); i++) {
		Method method = class_getInstanceMethod(c, sel_registerName(m[i].sel));

		if (method != NULL) {
			*m[i].old = method_getImplementation(method);   /* (there before ours can be called) */
			method_setImplementation(method, m[i].imp);
			done++;
		}
	}
	return done;
}

static bool installed;

static void
try_install(void)
{
	Class manager = objc_getClass("ASDPurchaseManager");
	Class request = objc_getClass("ASDPurchaseRequest");
	struct { const char *sel; IMP imp; } m[] = {
		{ "processPurchases:withResponseHandler:", (IMP)m_process_many },
		{ "processPurchase:withResponseHandler:", (IMP)m_process_one },
		{ "startPurchase:withResultHandler:", (IMP)m_start },
		{ "purchaseBatch:additionalBuyParams:withResultHandler:", (IMP)m_batch },
		{ "purchaseBatchWithItemMetadata:additionalBuyParams:withResultHandler:", (IMP)m_batch_meta },
	};
	int done = 0;

	if (installed || manager == Nil) {
		return;
	}
	installed = true;
	install_state_hooks();
	say_get(@"Arcade: %d of 4 questions about subscriptions taken", install_arcade());
	for (size_t i = 0; i < sizeof(m) / sizeof(m[0]); i++) {
		Method method = class_getInstanceMethod(manager, sel_registerName(m[i].sel));

		if (method != NULL) {
			method_setImplementation(method, m[i].imp);
			done++;
		}
	}
	if (request != Nil) {
		Method method = class_getInstanceMethod(request, sel_registerName("startWithCompletionBlock:"));

		if (method != NULL) {
			method_setImplementation(method, (IMP)m_request_start);
			done++;
		}
	}
	say_get(@"the Get button goes to installerd now (%d purchase entry points taken; none reaches appstored)", done);
}

static void
image_added(const struct mach_header *mh, intptr_t slide)
{
	try_install();
}

void
hakios_get_install(void)
{
	our_apps = [NSMutableDictionary dictionary];
	running = [NSMutableSet set];
	live_queries = [NSHashTable weakObjectsHashTable];
	observer_imps = [NSMutableDictionary dictionary];
	/* (the watchdog's thread starts once launching is over: see install_state_hooks) */
	dispatch_async(dispatch_get_main_queue(), ^{
		watch_main();
	});
	try_install();
	if (!installed) {
		_dyld_register_func_for_add_image(image_added);
	}
	hakios_account_install();
}
