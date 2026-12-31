/*
 * libhakios-calls.dylib: phone calls for iOS from the phone's own modem, built into the system (the kernel puts it into
 * callservicesd: etc/inject.conf). 2026-12-10, iOS 27 (24A437), CALLS route 1 step 2 (the owner's choice 12-09: own pieces
 * now, the real CommCenter later).
 *
 * On a real iPhone, CommCenter is a CallKit provider ("com.apple.coretelephony"): it reports the modem's calls to
 * callservicesd (reportNewIncomingCallWithUUID: -> the ringing screen; the Phone app's dial -> CXStartCallAction to it). There
 * is no CommCenter here, so this library is that provider, IN callservicesd: an in-process call source (CXInProcessCallSource,
 * as callservicesd's own FaceTime one) with the identifier "com.apple.coretelephony", added to callservicesd's call source
 * manager (CXCallSourceManager, caught as it is made), and a CXInProcessProvider on it whose delegate is ours.
 *
 * The modem's side is the kernel's /dev/hakios-voice (drivers/board/mpss.c, "(2026-12-09, ims10)"; needs ims=1):
 *   read  "C <id> <state> <direction> <type> <mode> <number or ->"  state 1 originating 2 incoming 3 conversation
 *         4 cc in progress 5 alerting 6 hold 7 waiting 8 disconnecting 9 end 10 setup; direction 1 out 2 in
 *         "R <message> <result> <error> <id or ->"  the modem's answer to a command (0x20 dial, 0x21 end, 0x22 answer)
 *   write "D <number>" dial, "A <id>" answer, "E <id>" end, "T <id> <digit>" keypad tone on, "U <id>" off
 * read every 150 ms (the device never waits). The call's audio is the kernel's own (the audio DSP's voice graphs).
 *
 * Lines on /dev/console: "hakios-calls: ...". Phone numbers are never logged (digit count only).
 */
#import <Foundation/Foundation.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <errno.h>
#include <execinfo.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <signal.h>
#include <notify.h>
#include <os/log.h>
#include <pthread.h>
#include <stdarg.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

/* CallKit's methods, as the library sends them (CallKit is in callservicesd already; nothing is linked) */
@interface NSObject (HKCallKit)
- (id)initWithIdentifier:(NSString *)identifier bundleIdentifier:(NSString *)bundleIdentifier;
- (id)initWithUniqueIdentifier:(NSString *)identifier name:(NSString *)name;
- (id)initWithConfiguration:(id)configuration callSource:(id)source;
- (void)setDelegate:(id)delegate queue:(dispatch_queue_t)queue;
- (void)addCallSource:(id)source;
- (id)callSourceWithIdentifier:(NSString *)identifier;
- (id)provider;
- (void)setProvider:(id)provider;
- (id)initWithLocalizedName:(NSString *)name;
- (void)setSupportsVideo:(BOOL)v;
- (void)setSupportsVoicemail:(BOOL)v;
- (void)setSupportsEmergency:(BOOL)v;
- (void)setSupportsAudioOnly:(BOOL)v;
- (void)setSupportsRinging:(BOOL)v;
- (void)setIncludesCallsInRecents:(BOOL)v;
- (void)setMaximumCallGroups:(NSUInteger)n;
- (void)setMaximumCallsPerCallGroup:(NSUInteger)n;
- (void)setSupportedHandleTypes:(NSSet *)types;
- (id)initWithType:(NSInteger)type value:(NSString *)value;
- (void)setRemoteHandle:(id)handle;
- (void)setLocalizedCallerName:(NSString *)name;
- (void)setHasVideo:(BOOL)v;
- (void)setSupportsHolding:(BOOL)v;
- (void)setSupportsGrouping:(BOOL)v;
- (void)setSupportsUngrouping:(BOOL)v;
- (void)setSupportsDTMF:(BOOL)v;
- (void)reportNewIncomingCallWithUUID:(NSUUID *)uuid update:(id)update completion:(void (^)(NSError *))completion;
- (void)reportCallWithUUID:(NSUUID *)uuid updated:(id)update;
- (void)reportCallWithUUID:(NSUUID *)uuid endedAtDate:(NSDate *)date reason:(NSInteger)reason;
- (void)reportOutgoingCallWithUUID:(NSUUID *)uuid startedConnectingAtDate:(NSDate *)date;
- (void)reportOutgoingCallWithUUID:(NSUUID *)uuid connectedAtDate:(NSDate *)date;
- (NSUUID *)callUUID;
- (id)handle;
- (NSString *)value;
- (NSString *)digits;
- (void)fulfill;
- (void)fail;
- (id)delegate;
- (dispatch_queue_t)queue;
@end

#define CX_HANDLE_GENERIC       1
#define CX_HANDLE_PHONE_NUMBER  2
#define CX_ENDED_FAILED         1
#define CX_ENDED_REMOTE         2
#define CX_ENDED_UNANSWERED     3

static void
say(const char *format, ...)
{
	static int said;
	char line[600];
	int n = snprintf(line, sizeof(line), "hakios-calls: %s[%d]: ", getprogname(), getpid());
	va_list ap;

	if (said++ > 3000) {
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
	line[n - 1] = 0;
	os_log(OS_LOG_DEFAULT, "%{public}s", line);
}

/* ---- the calls: the modem's id <-> CallKit's UUID ---------------------------------------------------------------- */

#define MAX_CALLS 8
static struct hk_call {
	bool used;
	unsigned id;                    /* the modem's (1..); 0 = an outgoing one not yet numbered by the modem */
	__strong NSUUID *uuid;
	int state, direction;
	bool connecting_told, connected, ended_by_us;
	__strong NSString *caller_name;
	__strong NSString *caller_number;
} calls[MAX_CALLS];

static dispatch_queue_t queue;          /* everything of ours, and the provider's delegate, on this one */
static dispatch_queue_t manager_q;
static id manager, source, provider;    /* callservicesd's CXCallSourceManager; our CXInProcessCallSource, CXInProcessProvider */
static int voice = -1;                  /* /dev/hakios-voice */
static dispatch_source_t voice_timer;   /* kept statically so timer never drops */
static void voice_poll(void);

static struct hk_call *
call_by_id(unsigned id)
{
	for (int i = 0; i < MAX_CALLS; i++) {
		if (calls[i].used && calls[i].id == id) {
			return &calls[i];
		}
	}
	return NULL;
}

static struct hk_call *
call_by_uuid(NSUUID *uuid)
{
	for (int i = 0; i < MAX_CALLS; i++) {
		if (calls[i].used && [calls[i].uuid isEqual:uuid]) {
			return &calls[i];
		}
	}
	return NULL;
}

static struct hk_call *
call_new(unsigned id, NSUUID *uuid, int direction)
{
	for (int i = 0; i < MAX_CALLS; i++) {
		if (!calls[i].used) {
			calls[i] = (struct hk_call){ .used = true, .id = id, .direction = direction };
			calls[i].uuid = uuid;
			return &calls[i];
		}
	}
	return NULL;
}

static void
call_forget(struct hk_call *c)
{
	c->uuid = nil;
	c->used = false;
	c->caller_name = nil;
	c->caller_number = nil;
}

/* a command to the kernel (one line) */
static bool
voice_write(const char *format, ...)
{
	char line[80];
	va_list ap;
	int n;

	va_start(ap, format);
	n = vsnprintf(line, sizeof(line) - 1, format, ap);
	va_end(ap);
	if (n <= 0) {
		return false;
	}
	if (voice < 0) {
		voice_poll();
	}
	if (voice < 0) {
		say("command NOT written: /dev/hakios-voice is not open (errno=%d: %s)", errno, strerror(errno));
		return false;
	}
	line[n++] = '\n';
	if (write(voice, line, (size_t)n) != n) {
		say("command %c NOT taken by the kernel: %s", line[0], strerror(errno));
		return false;
	}
	return true;
}

/*
 * Resolve a phone number against the device's Contacts database via runtime Contacts.framework
 * lookup (zero link-time dependency). Returns nil if Contacts is unavailable or has no match.
 */
static void
extract_digits(const char *src, char *dst, size_t dst_sz)
{
	size_t n = 0;
	if (src == NULL || dst_sz == 0) {
		if (dst_sz > 0) dst[0] = 0;
		return;
	}
	for (const char *p = src; *p != 0 && n + 1 < dst_sz; p++) {
		if (*p >= '0' && *p <= '9') {
			dst[n++] = *p;
		}
	}
	dst[n] = 0;
}

static bool
phone_digits_match(const char *a, const char *b)
{
	size_t la = strlen(a), lb = strlen(b);
	if (la == 0 || lb == 0) {
		return false;
	}
	if (la == lb && strcmp(a, b) == 0) {
		return true;
	}
	/* Match last min(10, min(la, lb)) digits when both numbers have at least 7 digits
	 * (handles +91XXXXXXXXXX vs 0XXXXXXXXXX vs XXXXXXXXXX vs formatted numbers). */
	size_t m = la < lb ? la : lb;
	if (m >= 7) {
		size_t tail = m > 10 ? 10 : m;
		if (strcmp(a + (la - tail), b + (lb - tail)) == 0) {
			return true;
		}
	}
	return false;
}

static NSString *
lookup_contact_sqlite(const char *target_digits, int *out_rc, int *out_rows)
{
	typedef int (*fn_open_v2)(const char *, void **, int, const char *);
	typedef int (*fn_close)(void *);
	typedef int (*fn_prepare_v2)(void *, const char *, int, void **, const char **);
	typedef int (*fn_step)(void *);
	typedef int (*fn_finalize)(void *);
	typedef const unsigned char *(*fn_col_text)(void *, int);

	static void *sql_lib;
	static fn_open_v2 s_open;
	static fn_close s_close;
	static fn_prepare_v2 s_prepare;
	static fn_step s_step;
	static fn_finalize s_finalize;
	static fn_col_text s_text;
	static bool tried;

	if (out_rc) *out_rc = -1;
	if (out_rows) *out_rows = 0;
	if (!tried) {
		tried = true;
		sql_lib = dlopen("/usr/lib/libsqlite3.dylib", RTLD_LAZY);
		if (sql_lib != NULL) {
			s_open = (fn_open_v2)dlsym(sql_lib, "sqlite3_open_v2");
			s_close = (fn_close)dlsym(sql_lib, "sqlite3_close");
			s_prepare = (fn_prepare_v2)dlsym(sql_lib, "sqlite3_prepare_v2");
			s_step = (fn_step)dlsym(sql_lib, "sqlite3_step");
			s_finalize = (fn_finalize)dlsym(sql_lib, "sqlite3_finalize");
			s_text = (fn_col_text)dlsym(sql_lib, "sqlite3_column_text");
		}
	}
	if (!s_open || !s_close || !s_prepare || !s_step || !s_finalize || !s_text) {
		return nil;
	}
	void *db = NULL;
	/* SQLITE_OPEN_READONLY = 1 */
	int rc = s_open("/var/mobile/Library/AddressBook/AddressBook.sqlitedb", &db, 1, NULL);
	if (out_rc) *out_rc = rc;
	if (rc != 0 || db == NULL) {
		if (db != NULL) s_close(db);
		return nil;
	}
	void *stmt = NULL;
	const char *sql =
	    "SELECT p.First, p.Last, p.Nickname, p.Organization, mv.value "
	    "FROM ABMultiValue mv JOIN ABPerson p ON p.ROWID = mv.record_id "
	    "WHERE mv.property = 3 AND mv.value IS NOT NULL";
	rc = s_prepare(db, sql, -1, &stmt, NULL);
	if (out_rc) *out_rc = rc;
	if (rc != 0 || stmt == NULL) {
		s_close(db);
		return nil;
	}
	NSString *matched = nil;
	int rows = 0;
	/* SQLITE_ROW = 100 */
	while (s_step(stmt) == 100) {
		const char *val = (const char *)s_text(stmt, 4);
		char cand[64];
		rows++;
		if (val == NULL) continue;
		extract_digits(val, cand, sizeof(cand));
		if (!phone_digits_match(target_digits, cand)) continue;
		const char *first = (const char *)s_text(stmt, 0);
		const char *last = (const char *)s_text(stmt, 1);
		const char *nick = (const char *)s_text(stmt, 2);
		const char *org = (const char *)s_text(stmt, 3);
		if (first && *first && last && *last) {
			matched = [NSString stringWithFormat:@"%s %s", first, last];
		} else if (first && *first) {
			matched = @(first);
		} else if (last && *last) {
			matched = @(last);
		} else if (nick && *nick) {
			matched = @(nick);
		} else if (org && *org) {
			matched = @(org);
		}
		if (matched != nil && matched.length > 0) {
			break;
		}
	}
	if (out_rows) *out_rows = rows;
	s_finalize(stmt);
	s_close(db);
	return matched;
}

static NSString *
lookup_contact_name(NSString *raw_number)
{
	if (raw_number == nil || raw_number.length == 0) {
		return nil;
	}
	char target_digits[64];
	extract_digits(raw_number.UTF8String, target_digits, sizeof(target_digits));
	if (target_digits[0] == 0) {
		return nil;
	}
	long cn_err_code = 0;
	@try {
		static BOOL cn_tried;
		if (!cn_tried) {
			cn_tried = YES;
			(void)dlopen("/System/Library/Frameworks/Contacts.framework/Contacts", RTLD_LAZY);
		}
		Class storeCls = objc_getClass("CNContactStore");
		Class contactCls = objc_getClass("CNContact");
		Class phoneCls = objc_getClass("CNPhoneNumber");
		Class fmtCls = objc_getClass("CNContactFormatter");
		if (storeCls != Nil && contactCls != Nil && phoneCls != Nil && fmtCls != Nil) {
			SEL predSel = sel_registerName("predicateForContactsMatchingPhoneNumber:");
			SEL descSel = sel_registerName("descriptorForRequiredKeysForStyle:");
			SEL fetchSel = sel_registerName("unifiedContactsMatchingPredicate:keysToFetch:error:");
			SEL strSel = sel_registerName("stringFromContact:style:");
			SEL phoneInitSel = sel_registerName("phoneNumberWithStringValue:");
			id store = [[storeCls alloc] init];
			if (store != nil && [contactCls respondsToSelector:predSel] && [fmtCls respondsToSelector:descSel] &&
			    [fmtCls respondsToSelector:strSel] && [phoneCls respondsToSelector:phoneInitSel] &&
			    [store respondsToSelector:fetchSel]) {
				id desc = ((id (*)(id, SEL, NSInteger))objc_msgSend)(fmtCls, descSel, 0);
				NSArray *keys = desc ? [NSArray arrayWithObject:desc] : nil;
				NSMutableArray *cands = [NSMutableArray arrayWithObject:raw_number];
				size_t dlen = strlen(target_digits);
				if (dlen > 10) {
					[cands addObject:@(target_digits + (dlen - 10))];
				}
				for (NSString *cand in cands) {
					id pn = ((id (*)(id, SEL, id))objc_msgSend)(phoneCls, phoneInitSel, cand);
					id pred = pn ? ((id (*)(id, SEL, id))objc_msgSend)(contactCls, predSel, pn) : nil;
					if (pred == nil || keys == nil) continue;
					NSError *err = nil;
					NSArray *matches = ((id (*)(id, SEL, id, id, NSError **))objc_msgSend)(store, fetchSel, pred, keys, &err);
					if (err != nil) {
						cn_err_code = (long)err.code;
					}
					if (matches.count > 0) {
						NSString *name = ((id (*)(id, SEL, id, NSInteger))objc_msgSend)(fmtCls, strSel, matches[0], 0);
						if (name != nil && name.length > 0) {
							say("contacts: resolved via CNContactStore");
							return name;
						}
					}
				}
			}
		}
	} @catch (NSException *ex) {
		say("contacts lookup exception: %s", ex.reason ? ex.reason.UTF8String : "unknown");
	}
	int sql_rc = -1, sql_rows = 0;
	NSString *sql_name = lookup_contact_sqlite(target_digits, &sql_rc, &sql_rows);
	if (sql_name != nil) {
		say("contacts: resolved via AddressBook.sqlitedb (rows=%d, cn_err=%ld)", sql_rows, cn_err_code);
		return sql_name;
	}
	say("contacts: no match (cn_err=%ld, sql_rc=%d, sql_rows=%d)", cn_err_code, sql_rc, sql_rows);
	return nil;
}

static NSString *
lookup_contact_phone_sqlite(NSString *name_query)
{
	typedef int (*fn_open_v2)(const char *, void **, int, const char *);
	typedef int (*fn_close)(void *);
	typedef int (*fn_prepare_v2)(void *, const char *, int, void **, const char **);
	typedef int (*fn_step)(void *);
	typedef int (*fn_finalize)(void *);
	typedef const unsigned char *(*fn_col_text)(void *, int);

	static void *sql_lib;
	static fn_open_v2 s_open;
	static fn_close s_close;
	static fn_prepare_v2 s_prepare;
	static fn_step s_step;
	static fn_finalize s_finalize;
	static fn_col_text s_text;
	static bool tried;

	if (name_query == nil || name_query.length == 0) {
		return nil;
	}
	if (!tried) {
		tried = true;
		sql_lib = dlopen("/usr/lib/libsqlite3.dylib", RTLD_LAZY);
		if (sql_lib != NULL) {
			s_open = (fn_open_v2)dlsym(sql_lib, "sqlite3_open_v2");
			s_close = (fn_close)dlsym(sql_lib, "sqlite3_close");
			s_prepare = (fn_prepare_v2)dlsym(sql_lib, "sqlite3_prepare_v2");
			s_step = (fn_step)dlsym(sql_lib, "sqlite3_step");
			s_finalize = (fn_finalize)dlsym(sql_lib, "sqlite3_finalize");
			s_text = (fn_col_text)dlsym(sql_lib, "sqlite3_column_text");
		}
	}
	if (!s_open || !s_close || !s_prepare || !s_step || !s_finalize || !s_text) {
		return nil;
	}
	void *db = NULL;
	if (s_open("/var/mobile/Library/AddressBook/AddressBook.sqlitedb", &db, 1, NULL) != 0 || db == NULL) {
		if (db != NULL) s_close(db);
		return nil;
	}
	void *stmt = NULL;
	const char *sql =
	    "SELECT p.First, p.Last, p.Nickname, p.Organization, mv.value "
	    "FROM ABMultiValue mv JOIN ABPerson p ON p.ROWID = mv.record_id "
	    "WHERE mv.property = 3 AND mv.value IS NOT NULL";
	if (s_prepare(db, sql, -1, &stmt, NULL) != 0 || stmt == NULL) {
		s_close(db);
		return nil;
	}
	NSString *needle = [name_query stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
	NSString *found = nil;
	while (s_step(stmt) == 100) {
		const char *first = (const char *)s_text(stmt, 0);
		const char *last = (const char *)s_text(stmt, 1);
		const char *nick = (const char *)s_text(stmt, 2);
		const char *org = (const char *)s_text(stmt, 3);
		const char *val = (const char *)s_text(stmt, 4);
		if (val == NULL || *val == 0) continue;
		NSString *full = nil;
		if (first && *first && last && *last) {
			full = [NSString stringWithFormat:@"%s %s", first, last];
		}
		if ((full && [full caseInsensitiveCompare:needle] == NSOrderedSame) ||
		    (first && *first && [@(first) caseInsensitiveCompare:needle] == NSOrderedSame) ||
		    (last && *last && [@(last) caseInsensitiveCompare:needle] == NSOrderedSame) ||
		    (nick && *nick && [@(nick) caseInsensitiveCompare:needle] == NSOrderedSame) ||
		    (org && *org && [@(org) caseInsensitiveCompare:needle] == NSOrderedSame)) {
			found = @(val);
			break;
		}
	}
	s_finalize(stmt);
	s_close(db);
	return found;
}

static NSString *
lookup_contact_phone_by_name(NSString *contact_id, NSString *name_query)
{
	@try {
		static BOOL cn_tried;
		if (!cn_tried) {
			cn_tried = YES;
			(void)dlopen("/System/Library/Frameworks/Contacts.framework/Contacts", RTLD_LAZY);
		}
		Class storeCls = objc_getClass("CNContactStore");
		Class contactCls = objc_getClass("CNContact");
		if (storeCls != Nil && contactCls != Nil) {
			id store = [[storeCls alloc] init];
			NSArray *keys = @[ @"phoneNumbers" ];
			SEL fetchSel = sel_registerName("unifiedContactsMatchingPredicate:keysToFetch:error:");
			if (store != nil && [store respondsToSelector:fetchSel]) {
				id pred = nil;
				if (contact_id != nil && contact_id.length > 0 &&
				    [contactCls respondsToSelector:sel_registerName("predicateForContactsWithIdentifiers:")]) {
					pred = ((id (*)(id, SEL, id))objc_msgSend)(contactCls,
					    sel_registerName("predicateForContactsWithIdentifiers:"), @[ contact_id ]);
				}
				if (pred == nil && name_query != nil && name_query.length > 0 &&
				    [contactCls respondsToSelector:sel_registerName("predicateForContactsMatchingName:")]) {
					pred = ((id (*)(id, SEL, id))objc_msgSend)(contactCls,
					    sel_registerName("predicateForContactsMatchingName:"), name_query);
				}
				if (pred != nil) {
					NSError *err = nil;
					NSArray *matches = ((id (*)(id, SEL, id, id, NSError **))objc_msgSend)(store, fetchSel, pred, keys, &err);
					for (id contact in matches) {
						NSArray *phones = [contact respondsToSelector:sel_registerName("phoneNumbers")] ?
						    ((id (*)(id, SEL))objc_msgSend)(contact, sel_registerName("phoneNumbers")) : nil;
						for (id lv in phones) {
							id pn = [lv respondsToSelector:sel_registerName("value")] ?
							    ((id (*)(id, SEL))objc_msgSend)(lv, sel_registerName("value")) : nil;
							NSString *sv = [pn respondsToSelector:sel_registerName("stringValue")] ?
							    ((id (*)(id, SEL))objc_msgSend)(pn, sel_registerName("stringValue")) : nil;
							if (sv != nil && sv.length > 0) {
								say("contacts: reverse-resolved phone via CNContactStore");
								return sv;
							}
						}
					}
				}
			}
		}
	} @catch (NSException *ex) {
		say("contacts reverse-lookup exception: %s", ex.reason ? ex.reason.UTF8String : "unknown");
	}
	NSString *sql_phone = lookup_contact_phone_sqlite(name_query);
	if (sql_phone != nil && sql_phone.length > 0) {
		say("contacts: reverse-resolved phone via AddressBook.sqlitedb");
		return sql_phone;
	}
	return nil;
}

static size_t
extract_dial_chars(NSString *src, char *out, size_t out_sz)
{
	size_t n = 0;
	if (src == nil || out == NULL || out_sz == 0) {
		return 0;
	}
	for (NSUInteger i = 0; i < src.length && n < out_sz - 1; i++) {
		unichar ch = [src characterAtIndex:i];
		if ((ch >= '0' && ch <= '9') || (ch == '+' && n == 0) || ch == '*' || ch == '#') {
			out[n++] = (char)ch;
		}
	}
	out[n] = 0;
	return n;
}

static void
push_caller_name_update(struct hk_call *c)
{
	if (c == NULL || c->uuid == nil || c->caller_name == nil || c->caller_name.length == 0 || provider == nil) {
		return;
	}
	/*
	 * Always keep remoteHandle as CX_HANDLE_PHONE_NUMBER with the actual phone number so iOS
	 * CallHistory / Recents persists a dialable number (not a 0-digit contact name), while
	 * localizedCallerName supplies the saved contact name for InCallService & Recents display.
	 */
	id update = [[objc_getClass("CXCallUpdate") alloc] init];
	if (c->caller_number != nil && c->caller_number.length > 0) {
		[update setRemoteHandle:[[objc_getClass("CXHandle") alloc] initWithType:CX_HANDLE_PHONE_NUMBER value:c->caller_number]];
	} else {
		[update setRemoteHandle:[[objc_getClass("CXHandle") alloc] initWithType:CX_HANDLE_GENERIC value:c->caller_name]];
	}
	[update setLocalizedCallerName:c->caller_name];
	[provider reportCallWithUUID:c->uuid updated:update];
}

/* ---- what the modem says ------------------------------------------------------------------------------------------- */

static void
call_line(unsigned cid, int state, int direction, const char *number)
{
	struct hk_call *c = call_by_id(cid);

	if (c == NULL && direction == 1) {
		/* a call we dialed: the oldest outgoing one the modem has not numbered yet */
		for (int i = 0; i < MAX_CALLS && c == NULL; i++) {
			if (calls[i].used && calls[i].id == 0 && calls[i].direction == 1) {
				c = &calls[i];
				c->id = cid;
				say("call %u = the one iOS dialed", cid);
				if (c->caller_name == nil && strcmp(number, "-") != 0) {
					c->caller_number = @(number);
					c->caller_name = lookup_contact_name(c->caller_number);
				}
				push_caller_name_update(c);
			}
		}
	}
	if (c == NULL && (state == 2 || state == 7) && direction == 2) {
		/* a new incoming call: to iOS, which rings */
		NSUUID *uuid = [NSUUID UUID];
		id update = [[objc_getClass("CXCallUpdate") alloc] init];
		NSString *value = strcmp(number, "-") ? @(number) : @"";

		c = call_new(cid, uuid, 2);
		if (c == NULL) {
			say("call %u: no room (%d calls)", cid, MAX_CALLS);
			return;
		}
		NSString *cname = lookup_contact_name(value);
		c->caller_number = value;
		c->caller_name = cname;
		if (value.length > 0) {
			[update setRemoteHandle:[[objc_getClass("CXHandle") alloc] initWithType:CX_HANDLE_PHONE_NUMBER value:value]];
		} else if (cname != nil && cname.length > 0) {
			[update setRemoteHandle:[[objc_getClass("CXHandle") alloc] initWithType:CX_HANDLE_GENERIC value:cname]];
		}
		if (cname != nil && cname.length > 0) {
			[update setLocalizedCallerName:cname];
		}
		[update setHasVideo:NO];
		[update setSupportsHolding:NO];
		[update setSupportsGrouping:NO];
		[update setSupportsUngrouping:NO];
		[update setSupportsDTMF:YES];
		say("call %u: INCOMING (%zu digits, contact=%s): reported to iOS", cid, strlen(number), cname ? "matched" : "none");
		[provider reportNewIncomingCallWithUUID:uuid update:update completion:^(NSError *error) {
			if (error != nil) {
				say("call %u: iOS REFUSED the incoming call: %s", cid, error.description.UTF8String);
				dispatch_async(queue, ^{
					struct hk_call *gone = call_by_id(cid);

					if (gone != NULL) {
						gone->ended_by_us = true;
					}
					voice_write("E %u", cid);
				});
			} else {
				say("call %u: iOS took the incoming call (ringing)", cid);
			}
		}];
	}
	if (c == NULL) {
		if (state != 9) {
			say("call %u: state %d, direction %d: not one of ours", cid, state, direction);
		}
		return;
	}
	c->state = state;
	if (c->direction == 1 && !c->connecting_told && (state == 1 || state == 4 || state == 5 || state == 10)) {
		c->connecting_told = true;
		[provider reportOutgoingCallWithUUID:c->uuid startedConnectingAtDate:[NSDate date]];
		push_caller_name_update(c);
		say("call %u: connecting (told iOS)", cid);
	}
	if (state == 3 && !c->connected) {
		c->connected = true;
		if (c->direction == 1) {
			[provider reportOutgoingCallWithUUID:c->uuid connectedAtDate:[NSDate date]];
		}
		push_caller_name_update(c);
		say("call %u: CONNECTED", cid);
	}
	if (state == 9) {
		if (!c->ended_by_us) {
			NSInteger reason = c->connected ? CX_ENDED_REMOTE : c->direction == 2 ? CX_ENDED_UNANSWERED : CX_ENDED_FAILED;

			[provider reportCallWithUUID:c->uuid endedAtDate:[NSDate date] reason:reason];
			say("call %u: ENDED by the other side or the network (told iOS, reason %ld)", cid, (long)reason);
		} else {
			say("call %u: ended (as iOS asked)", cid);
		}
		call_forget(c);
	}
}

static void
answer_line(unsigned message, unsigned result, unsigned error, const char *id_text)
{
	say("the modem answers %#x: result %u, error %u, call %s", message, result, error, id_text);
	if (message == 0x20 && result != 0) {
		/* the dial was refused: the outgoing call the modem never numbered fails */
		for (int i = 0; i < MAX_CALLS; i++) {
			if (calls[i].used && calls[i].id == 0 && calls[i].direction == 1) {
				[provider reportCallWithUUID:calls[i].uuid endedAtDate:[NSDate date] reason:CX_ENDED_FAILED];
				say("the dial FAILED (error %u): told iOS", error);
				call_forget(&calls[i]);
				break;
			}
		}
	}
}

static void
voice_poll(void)
{
	static char pending[2048];
	static size_t have;
	ssize_t n;

	if (voice < 0) {
		voice = open("/dev/hakios-voice", O_RDWR | O_NONBLOCK);
		if (voice < 0) {
			static int last_err = 0;
			int e = errno;

			if (e != last_err) {
				last_err = e;
				say("/dev/hakios-voice cannot be opened (%s, errno=%d): retrying",
				    strerror(e), e);
			}
			return;
		}
		say("/dev/hakios-voice open");
		voice_write("Q");       /* the calls there are now */
	}
	while ((n = read(voice, pending + have, sizeof(pending) - 1 - have)) > 0) {
		char *line, *end;

		have += (size_t)n;
		pending[have] = 0;
		line = pending;
		while ((end = strchr(line, '\n')) != NULL) {
			unsigned id, state, direction, type, mode, message, result, error;
			char number[64], id_text[16];

			*end = 0;
			if (sscanf(line, "C %u %u %u %u %u %63s", &id, &state, &direction, &type, &mode, number) == 6) {
				call_line(id, (int)state, (int)direction, number);
			} else if (sscanf(line, "R %x %u %u %15s", &message, &result, &error, id_text) == 4) {
				answer_line(message, result, error, id_text);
			}
			line = end + 1;
		}
		have = strlen(line);
		memmove(pending, line, have + 1);
		if (have >= sizeof(pending) - 1) {
			have = 0;
		}
	}
}

/* ---- what iOS asks (the provider's delegate) ----------------------------------------------------------------------- */

@interface HKCallsDelegate : NSObject
@end

@implementation HKCallsDelegate

- (void)providerDidReset:(id)p
{
	say("iOS reset the provider: every call forgotten");
	for (int i = 0; i < MAX_CALLS; i++) {
		if (calls[i].used && calls[i].id != 0) {
			voice_write("E %u", calls[i].id);
		}
		call_forget(&calls[i]);
	}
}

- (void)providerDidBegin:(id)p
{
	say("the provider has begun");
}

- (void)provider:(id)p performStartCallAction:(id)action
{
	NSString *value = [[action handle] value];
	char number[49];
	size_t n = extract_dial_chars(value, number, sizeof(number));

	/*
	 * Repair Recents entries previously saved with a contact name (CX_HANDLE_GENERIC, 0 digits)
	 * by resolving the contact's phone number via CNContactStore / AddressBook.sqlitedb.
	 */
	if (n == 0) {
		NSString *cid = [action respondsToSelector:sel_registerName("contactIdentifier")] ?
		    ((id (*)(id, SEL))objc_msgSend)(action, sel_registerName("contactIdentifier")) : nil;
		NSString *resolved = lookup_contact_phone_by_name(cid, value);
		if (resolved != nil && resolved.length > 0) {
			n = extract_dial_chars(resolved, number, sizeof(number));
			if (n > 0) {
				value = resolved;
				say("iOS DIALS: recovered %zu digits from saved contact for non-numeric Recents handle", n);
			}
		}
	}
	int sim_slot = 0;
	if ([action respondsToSelector:sel_registerName("localSenderIdentityUUID")]) {
		NSUUID *suuid = ((id (*)(id, SEL))objc_msgSend)(action, sel_registerName("localSenderIdentityUUID"));
		NSString *us = suuid ? suuid.UUIDString : nil;
		if ([us hasSuffix:@"000000000002"]) {
			sim_slot = 2;
		} else if ([us hasSuffix:@"000000000001"]) {
			sim_slot = 1;
		}
	}
	say("iOS DIALS (%zu digits, sim=%d)", n, sim_slot);
	for (int i = 0; i < MAX_CALLS; i++) {
		if (calls[i].used && calls[i].id == 0 && calls[i].direction == 1) {
			say("cleaning stale unnumbered outgoing call before new dial");
			[provider reportCallWithUUID:calls[i].uuid endedAtDate:[NSDate date] reason:CX_ENDED_FAILED];
			call_forget(&calls[i]);
		}
	}
	if (n == 0 || call_new(0, [action callUUID], 1) == NULL ||
	    !(sim_slot == 2 ? voice_write("D2 %s", number) : sim_slot == 1 ? voice_write("D1 %s", number) : voice_write("D %s", number))) {
		struct hk_call *c = call_by_uuid([action callUUID]);

		if (c != NULL) {
			call_forget(c);
		}
		[action fail];
		return;
	}
	{
		struct hk_call *c = call_by_uuid([action callUUID]);
		NSString *cname = lookup_contact_name(value);
		if (c != NULL) {
			c->caller_number = value;
			c->caller_name = cname;
		}
		if (cname != nil) {
			say("outgoing call: resolved contact name");
		}
	}
	[action fulfill];
	push_caller_name_update(call_by_uuid([action callUUID]));
}

- (void)provider:(id)p performAnswerCallAction:(id)action
{
	struct hk_call *c = call_by_uuid([action callUUID]);

	if (c == NULL || c->id == 0 || !voice_write("A %u", c->id)) {
		say("iOS answers a call that is not there");
		[action fail];
		return;
	}
	say("iOS ANSWERS call %u", c->id);
	[action fulfill];
	push_caller_name_update(c);
}

- (void)provider:(id)p performEndCallAction:(id)action
{
	struct hk_call *c = call_by_uuid([action callUUID]);

	if (c == NULL) {
		say("iOS ends a call that is not there");
		[action fulfill];
		return;
	}
	c->ended_by_us = true;
	if (c->id != 0) {
		say("iOS ENDS call %u (%s)", c->id, c->direction == 2 && !c->connected ? "declined" : "hung up");
		voice_write("E %u", c->id);
	} else {
		say("iOS ends the call it is dialing before the modem numbered it");
		call_forget(c);
	}
	[action fulfill];
}

- (void)provider:(id)p performSetHeldCallAction:(id)action
{
	say("iOS asks to hold a call: not yet");
	[action fail];
}

- (void)provider:(id)p performSetMutedCallAction:(id)action
{
	say("iOS asks to mute: not yet (the microphone stays on)");
	[action fulfill];
}

- (void)provider:(id)p performPlayDTMFCallAction:(id)action
{
	struct hk_call *c = call_by_uuid([action callUUID]);
	NSString *digits = [action digits];

	if (c == NULL || c->id == 0) {
		[action fail];
		return;
	}
	for (NSUInteger i = 0; i < digits.length; i++) {
		unichar ch = [digits characterAtIndex:i];

		if ((ch >= '0' && ch <= '9') || ch == '*' || ch == '#') {
			unsigned id = c->id;

			voice_write("T %u %c", id, (char)ch);
			dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(150 + 200 * i) * NSEC_PER_MSEC), queue, ^{
				voice_write("U %u", id);
			});
		}
	}
	[action fulfill];
}

- (void)provider:(id)p timedOutPerformingAction:(id)action
{
	say("iOS: an action timed out: %s", NSStringFromClass([action class]).UTF8String);
}

- (void)provider:(id)p didActivateAudioSession:(id)session
{
	say("iOS activated the call's audio session");
}

- (void)provider:(id)p didDeactivateAudioSession:(id)session
{
	say("iOS deactivated the call's audio session");
}

@end

static HKCallsDelegate *calls_delegate;

/*
 * ---- trace of callservicesd's way from "answer" to the provider (12-11, all286) ---------------------------------------
 * all285's first incoming call rang on iOS, but the answer tap never reached performAnswerCallAction (nothing logged, the
 * modem never asked). Each step of the way says what it got: class names only (a request or a call can carry the number).
 */
static const char *
trace_what(id a)
{
	static char text[300];

	if (a == nil) {
		return "nil";
	}
	if ([a respondsToSelector:@selector(actions)]) {
		NSMutableArray *names = [NSMutableArray array];

		for (id action in [a performSelector:@selector(actions)]) {
			[names addObject:NSStringFromClass([action class])];
		}
		snprintf(text, sizeof(text), "%s [%s]", object_getClassName(a), [names componentsJoinedByString:@","].UTF8String);
		return text;
	}
	if ([a respondsToSelector:@selector(identifier)] && [a isKindOfClass:objc_getClass("CXCallSource")]) {
		snprintf(text, sizeof(text), "%s \"%s\" connected %d%s", object_getClassName(a),
		    [[a performSelector:@selector(identifier)] description].UTF8String,
		    (int)((BOOL (*)(id, SEL))objc_msgSend)(a, sel_registerName("isConnected")), a == source ? " (OURS)" : "");
		return text;
	}
	if ([a isKindOfClass:[NSString class]]) {
		snprintf(text, sizeof(text), "\"%s\"", [(NSString *)a UTF8String]);
		return text;
	}
	return object_getClassName(a);
}

#define TRACE0(tag, cls, sel)                                                                                             \
	static IMP tag##_was;                                                                                             \
	static void tag##_fn(id self, SEL _cmd)                                                                           \
	{                                                                                                                 \
		say("trace: -[%s %s]", cls, sel);                                                                         \
		((void (*)(id, SEL))tag##_was)(self, _cmd);                                                               \
	}
#define TRACE1(tag, cls, sel)                                                                                             \
	static IMP tag##_was;                                                                                             \
	static void tag##_fn(id self, SEL _cmd, id a)                                                                     \
	{                                                                                                                 \
		say("trace: -[%s %s] self %s, arg %s", cls, sel, object_getClassName(self), trace_what(a));               \
		((void (*)(id, SEL, id))tag##_was)(self, _cmd, a);                                                        \
	}
#define TRACE2(tag, cls, sel)                                                                                             \
	static IMP tag##_was;                                                                                             \
	static void tag##_fn(id self, SEL _cmd, id a, id b)                                                               \
	{                                                                                                                 \
		char first[300];                                                                                          \
		strlcpy(first, trace_what(a), sizeof(first));                                                             \
		say("trace: -[%s %s] %s / %s", cls, sel, first, trace_what(b));                                           \
		((void (*)(id, SEL, id, id))tag##_was)(self, _cmd, a, b);                                                 \
	}
#define TRACE3(tag, cls, sel)                                                                                             \
	static IMP tag##_was;                                                                                             \
	static void tag##_fn(id self, SEL _cmd, id a, id b, id c)                                                         \
	{                                                                                                                 \
		char first[300];                                                                                          \
		strlcpy(first, trace_what(a), sizeof(first));                                                             \
		say("trace: -[%s %s] %s / %s", cls, sel, first, trace_what(b));                                           \
		((void (*)(id, SEL, id, id, id))tag##_was)(self, _cmd, a, b, c);                                          \
	}
#define TRACE4(tag, cls, sel)                                                                                             \
	static IMP tag##_was;                                                                                             \
	static void tag##_fn(id self, SEL _cmd, id a, id b, id c, id d)                                                   \
	{                                                                                                                 \
		char first[300];                                                                                          \
		strlcpy(first, trace_what(a), sizeof(first));                                                             \
		say("trace: -[%s %s] %s / %s", cls, sel, first, trace_what(b));                                           \
		((void (*)(id, SEL, id, id, id, id))tag##_was)(self, _cmd, a, b, c, d);                                   \
	}

TRACE1(t_csc_answer, "CSDCallStateController", "answerCallWithRequest:")
TRACE1(t_call_answer, "CSDProviderCall", "answerWithRequest:")
TRACE4(t_pds_answer, "CSDProviderCallDataSource", "answerCall:withRequest:whileDisconnectingCalls:andHoldingCalls:")
TRACE2(t_pds_perform, "CSDProviderCallDataSource", "_performRequestedTransaction:onCallSource:")
TRACE3(t_pds_process, "CSDProviderCallDataSource", "_processRequestedTransaction:fromCallSource:completion:")
TRACE2(t_m_add, "CXCallSourceManager", "addAction:toUncommittedTransactionForCallSourceWithIdentifier:")
TRACE0(t_m_commit, "CXCallSourceManager", "commitUncommittedTransactions")
TRACE1(t_src_commit, "CXCallSource", "commitTransaction:")
TRACE1(t_ipsrc_commit, "CXInProcessCallSource", "commitTransaction:")
TRACE1(t_prov_commit, "CXProvider", "commitTransaction:")
/*
 * (12-11, all287) all286: the answer reached -[CXProvider performAction:] on OUR provider, but our delegate's
 * performAnswerCallAction never ran. Here: what delegate the provider has, whether it answers to the selector, and -- for
 * our provider -- if the action is still not done 500 ms later, our delegate is given it directly.
 */
static IMP t_prov_perform_was;
static void
t_prov_perform_fn(id self, SEL _cmd, id action)
{
	id delegate = [self respondsToSelector:@selector(delegate)] ? [self valueForKey:@"delegate"] : nil;
	const char *name = object_getClassName(action);
	SEL wanted = NULL;

	if (strcmp(name, "CXAnswerCallAction") == 0) {
		wanted = sel_registerName("provider:performAnswerCallAction:");
	} else if (strcmp(name, "CXEndCallAction") == 0) {
		wanted = sel_registerName("provider:performEndCallAction:");
	} else if (strcmp(name, "CXStartCallAction") == 0) {
		wanted = sel_registerName("provider:performStartCallAction:");
	} else if (strcmp(name, "CXPlayDTMFCallAction") == 0) {
		wanted = sel_registerName("provider:performPlayDTMFCallAction:");
	} else if (strcmp(name, "CXSetMutedCallAction") == 0) {
		wanted = sel_registerName("provider:performSetMutedCallAction:");
	} else if (strcmp(name, "CXSetHeldCallAction") == 0) {
		wanted = sel_registerName("provider:performSetHeldCallAction:");
	}
	if (self == provider) {
		say("iOS asks %s (CallKit sees delegate %s)", name, delegate ? object_getClassName(delegate) : "nil");
	}
	((void (*)(id, SEL, id))t_prov_perform_was)(self, _cmd, action);
	/*
	 * (all288) all287 proved it: CallKit's performAction: finds NO delegate on our in-process provider (nil, though
	 * providerDidBegin reached ours), so the action is never performed; given to our delegate, answer and dial work
	 * (owner 12-11 ~03:37: incoming answered, outgoing from the Phone app, hang-up both ways). No wait any more: at once,
	 * on our queue, if CallKit's own has not completed it.
	 */
	if (self == provider && wanted != NULL) {
		dispatch_async(queue, ^{
			if (((BOOL (*)(id, SEL))objc_msgSend)(action, sel_registerName("isComplete"))) {
				return;
			}
			((void (*)(id, SEL, id, id))objc_msgSend)(calls_delegate, wanted, self, action);
		});
	}
}
TRACE3(t_m_timeout, "CXCallSourceManager", "transactionManager:actionTimedOut:forCallSource:")

/*
 * ---- the speaker button (12-11, all290 + kernel sip9) -----------------------------------------------------------------
 * all288: answer and dial work, but the speaker button did nothing (the kernel kept the earpiece). The in-call screen's
 * audio button picks a route in callservicesd: -[CSDRouteController pickRouteWithUniqueIdentifier:...]. The picked route
 * (TURoute) is the loudspeaker (isSpeaker) or the receiver (isReceiver): told to the kernel, "S 1" / "S 0", which switches
 * the top amplifier's output. Any other route (Bluetooth, ...): the earpiece, said in the log. What iOS's own audio session
 * reports as its route is only logged (AVAudioSessionRouteChangeNotification), to compare.
 */
static IMP route_pick_was;

static void
route_pick_fn(id self, SEL _cmd, id identifier, BOOL wait, long long provenance)
{
	id route = nil;
	BOOL speaker = NO, receiver = NO;

	/*
	 * (all291) the in-call screen's pick comes over XPC to -[CSDCallStateController pickLocalRouteWithUniqueIdentifier:...]
	 * (all290 hooked CSDRouteController's pick: a Swift class called from Swift, never through objc_msgSend -- not one line)
	 */
	@try {
		route = [[[self valueForKey:@"localRouteController"] valueForKey:@"routesByUniqueIdentifier"] objectForKey:identifier];
	} @catch (NSException *e) {
		say("the route list could not be read: %s", e.reason.UTF8String ?: "?");
		route = nil;
	}
	if (route != nil && [route respondsToSelector:sel_registerName("isSpeaker")]) {
		speaker = ((BOOL (*)(id, SEL))objc_msgSend)(route, sel_registerName("isSpeaker"));
	}
	if (route != nil && [route respondsToSelector:sel_registerName("isReceiver")]) {
		receiver = ((BOOL (*)(id, SEL))objc_msgSend)(route, sel_registerName("isReceiver"));
	}
	say("iOS picks the audio route \"%s\" (%s, provenance %lld)", [[identifier description] UTF8String],
	    route == nil ? "not in the route list" : speaker ? "THE LOUDSPEAKER" : receiver ? "the receiver" : "another route",
	    provenance);
	if (route == nil && [identifier isKindOfClass:[NSString class]]) {
		/* (all291) not in the list (read failed): by its name, as the log shows it */
		speaker = [(NSString *)identifier rangeOfString:@"speaker" options:NSCaseInsensitiveSearch].location != NSNotFound;
		route = identifier;
	}
	if (route != nil) {
		BOOL on = speaker;

		dispatch_async(queue, ^{
			voice_write("S %d", on ? 1 : 0);
		});
	}
	((void (*)(id, SEL, id, BOOL, long long))route_pick_was)(self, _cmd, identifier, wait, provenance);
}

/* (all292, on our queue) the route iOS's audio system has picked: told to the kernel when it changes */
static int route_last = -1;     /* what the kernel was last told (-1: nothing this call; each call begins on the earpiece) */

static void
route_follow(bool say_it)
{
	int last = route_last;
	static int asked;
	Class avsc = objc_getClass("AVSystemController");
	id controller, picked;
	NSString *text;
	int speaker;

	if (avsc == Nil) {
		if (asked++ == 0) {
			say("no AVSystemController here: the speaker cannot be followed");
		}
		return;
	}
	controller = [avsc performSelector:sel_registerName("sharedAVSystemController")];
	picked = [controller respondsToSelector:sel_registerName("attributeForKey:")] ?
	    [controller performSelector:sel_registerName("attributeForKey:") withObject:@"AVSystemController_PickedRouteAttribute"] : nil;
	text = picked == nil ? @"" : [picked description];
	speaker = [text rangeOfString:@"Speaker" options:NSCaseInsensitiveSearch].location != NSNotFound ? 1 :
	    [text rangeOfString:@"Receiver" options:NSCaseInsensitiveSearch].location != NSNotFound ? 0 : -1;
	if (say_it || speaker != last) {
		NSString *flat = [[text componentsSeparatedByCharactersInSet:[NSCharacterSet newlineCharacterSet]]
		    componentsJoinedByString:@" "];

		say("iOS's picked route: %s -> %s", flat.length > 300 ? [[flat substringToIndex:300] UTF8String] : flat.UTF8String,
		    speaker == 1 ? "THE LOUDSPEAKER" : speaker == 0 ? "the earpiece" : "neither (left as it is)");
	}
	if (speaker >= 0 && speaker != last) {
		route_last = speaker;
		voice_write("S %d", speaker);
	}
}

/* (all292) every second: while one of our calls is there, iOS's picked route followed; between calls forgotten */
static void
route_tick(void)
{
	static bool told_this_call;
	bool any = false;

	for (int i = 0; i < MAX_CALLS; i++) {
		any = any || calls[i].used;
	}
	if (!any) {
		if (told_this_call) {
			notify_post("org.hakios.calls.idle");   /* (all294: the in-call screen's own routes back to the earpiece) */
		}
		route_last = -1;
		told_this_call = false;
		return;
	}
	/*
	 * (all295 cleanup) the audio system's PickedRoute answered nothing in every call of all292-294 (it offers calls no
	 * routes here): no longer asked. The speaker comes from the in-call screen's picks (speaker_notes).
	 */
	told_this_call = true;
}

static void
route_watch(void)
{
	Class class = objc_getClass("CSDCallStateController");
	Method m = class ? class_getInstanceMethod(class,
	    sel_registerName("pickLocalRouteWithUniqueIdentifier:shouldWaitUntilAvailable:routeSelectionProvenance:")) : NULL;

	if (m == NULL) {
		say("no -[CSDCallStateController pickLocalRouteWithUniqueIdentifier:...]: the speaker button stays without effect");
	} else {
		route_pick_was = method_setImplementation(m, (IMP)route_pick_fn);
	}
	/*
	 * (all292) all291: not one pick reached callservicesd either -- the in-call screen picks its route with iOS's audio
	 * system itself (MediaExperience). So the picked route is ASKED: AVSystemController's PickedRoute attribute, every
	 * second while a call has audio and at each route notification; "Speaker" -> "S 1", "Receiver" -> "S 0".
	 */
	static const char *const route_notes[] = { "AVSystemController_ActiveAudioRouteDidChangeNotification",
		"AVSystemController_PickableRoutesDidChangeNotification", "AVSystemController_PickedRouteDidChangeNotification" };

	for (unsigned i = 0; i < sizeof(route_notes) / sizeof(route_notes[0]); i++) {
		const char *name = route_notes[i];

		[[NSNotificationCenter defaultCenter] addObserverForName:@(name) object:nil queue:nil usingBlock:^(NSNotification *note) {
			say("iOS's audio system: %s", name + 19);
			dispatch_async(queue, ^{
				route_tick();
			});
		}];
	}
	[[NSNotificationCenter defaultCenter] addObserverForName:@"AVAudioSessionRouteChangeNotification" object:nil queue:nil
	    usingBlock:^(NSNotification *note) {
		id session = [objc_getClass("AVAudioSession") performSelector:sel_registerName("sharedInstance")];
		id outputs = [[session valueForKey:@"currentRoute"] valueForKey:@"outputs"];
		NSArray *types = [outputs valueForKey:@"portType"];

		say("iOS's audio session: route now %s (reason %s)", [[types componentsJoinedByString:@","] UTF8String],
		    [[[note.userInfo objectForKey:@"AVAudioSessionRouteChangeReasonKey"] description] UTF8String]);
	}];
}

static void
trace_one(const char *cls, const char *sel, IMP fn, IMP *was)
{
	Class class = objc_getClass(cls);
	Method m = class ? class_getInstanceMethod(class, sel_registerName(sel)) : NULL;

	/* only a method the class itself has (a subclass hook must not replace its superclass's method) */
	if (m != NULL) {
		unsigned count = 0;
		Method *own = class_copyMethodList(class, &count);
		bool mine = false;

		for (unsigned i = 0; i < count; i++) {
			if (own[i] == m) {
				mine = true;
			}
		}
		free(own);
		if (!mine) {
			say("trace: %s has no %s of its own", cls, sel);
			return;
		}
		*was = method_setImplementation(m, fn);
	} else {
		say("trace: NO -[%s %s]", cls, sel);
	}
}

static void
trace_install(void)
{
#define T(tag, cls, sel) trace_one(cls, sel, (IMP)tag##_fn, &tag##_was)
	/* (all288) the action hand-over is needed always; the step-by-step trace only with /hakios/etc/calls-trace present */
	T(t_prov_perform, "CXProvider", "performAction:");
	if (access("/hakios/etc/calls-trace", F_OK) != 0) {
		return;
	}
	T(t_csc_answer, "CSDCallStateController", "answerCallWithRequest:");
	T(t_call_answer, "CSDProviderCall", "answerWithRequest:");
	T(t_pds_answer, "CSDProviderCallDataSource", "answerCall:withRequest:whileDisconnectingCalls:andHoldingCalls:");
	T(t_pds_perform, "CSDProviderCallDataSource", "_performRequestedTransaction:onCallSource:");
	T(t_pds_process, "CSDProviderCallDataSource", "_processRequestedTransaction:fromCallSource:completion:");
	T(t_m_add, "CXCallSourceManager", "addAction:toUncommittedTransactionForCallSourceWithIdentifier:");
	T(t_m_commit, "CXCallSourceManager", "commitUncommittedTransactions");
	T(t_src_commit, "CXCallSource", "commitTransaction:");
	T(t_ipsrc_commit, "CXInProcessCallSource", "commitTransaction:");
	T(t_prov_commit, "CXProvider", "commitTransaction:");
	T(t_m_timeout, "CXCallSourceManager", "transactionManager:actionTimedOut:forCallSource:");
#undef T
}

/* ---- our call source, in callservicesd's manager ------------------------------------------------------------------- */

static void
calls_start(void)
{
	Class source_class = objc_getClass("CXInProcessCallSource"), provider_class = objc_getClass("CXInProcessProvider");
	id configuration;

	say("calls_start: starting (source_class=%p provider_class=%p)", source_class, provider_class);
	if (source_class == Nil || provider_class == Nil || objc_getClass("CXProviderConfiguration") == Nil) {
		say("no in-process CallKit classes: nothing done");
		return;
	}
	if ([manager callSourceWithIdentifier:@"com.apple.coretelephony"] != nil) {
		say("a com.apple.coretelephony call source is there already (CommCenter?): ours not added");
		return;
	}
	configuration = [[objc_getClass("CXProviderConfiguration") alloc] initWithLocalizedName:@"Phone"];
	[configuration setSupportsVideo:NO];
	[configuration setSupportsVoicemail:YES];
	[configuration setSupportsEmergency:YES];
	[configuration setSupportsAudioOnly:YES];
	[configuration setSupportsRinging:YES];
	[configuration setIncludesCallsInRecents:YES];
	[configuration setMaximumCallGroups:2];
	[configuration setMaximumCallsPerCallGroup:1];
	[configuration setSupportedHandleTypes:[NSSet setWithObjects:@(CX_HANDLE_GENERIC), @(CX_HANDLE_PHONE_NUMBER), nil]];
	source = [[source_class alloc] initWithIdentifier:@"com.apple.coretelephony" bundleIdentifier:@"com.apple.CommCenter"];
	@try {
		if ([source valueForKey:@"queue"] == nil) {
			dispatch_queue_t mq = manager_q;
			if (mq == nil && [manager respondsToSelector:sel_registerName("queue")]) {
				mq = ((id (*)(id, SEL))objc_msgSend)(manager, sel_registerName("queue"));
			}
			if (mq != nil) {
				[source setValue:mq forKey:@"queue"];
			}
		}
	} @catch (NSException *e) {
		say("calls_start: queue set skipped (%s)", e.reason.UTF8String ?: "?");
	}
	[manager addCallSource:source];
	provider = [[provider_class alloc] initWithConfiguration:configuration callSource:source];
	if ([source provider] == nil) {
		[source setProvider:provider];
	}
	calls_delegate = [[HKCallsDelegate alloc] init];
	[provider setDelegate:calls_delegate queue:queue];
	/*
	 * (12-11, all286) "connected", as an XPC source is once its app has come (callSourceConnectionStarted:); all285's
	 * answer never reached us. callservicesd's own FaceTime source is said next to ours, to compare.
	 */
	@try {
		id owner = [manager respondsToSelector:sel_registerName("delegate")] ?
		    ((id (*)(id, SEL))objc_msgSend)(manager, sel_registerName("delegate")) : nil;
		id facetime = [owner respondsToSelector:sel_registerName("faceTimeCallSource")] ?
		    ((id (*)(id, SEL))objc_msgSend)(owner, sel_registerName("faceTimeCallSource")) : nil;
		char ours[300];

		strlcpy(ours, trace_what(source), sizeof(ours));
		say("before: ours %s; FaceTime's %s", ours, trace_what(facetime));
		((void (*)(id, SEL, BOOL))objc_msgSend)(source, sel_registerName("setConnected:"), YES);
		say("now: ours %s", trace_what(source));
	} @catch (NSException *e) {
		say("calls_start: setConnected/diag exception (%s)", e.reason.UTF8String ?: "?");
	}
	say("our call source \"com.apple.coretelephony\" is in callservicesd's manager (%s): sources now %s",
	    [manager callSourceWithIdentifier:@"com.apple.coretelephony"] == source ? "found again" : "NOT FOUND AGAIN",
	    [[[manager valueForKey:@"callSources"] valueForKey:@"identifier"] description].UTF8String);
	dispatch_source_t timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, queue);
	dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, 0), 150 * NSEC_PER_MSEC, 20 * NSEC_PER_MSEC);
	dispatch_source_set_event_handler(timer, ^{
		voice_poll();
	});
	dispatch_resume(timer);
	voice_timer = timer;
	objc_setAssociatedObject(provider, "hk-timer", timer, OBJC_ASSOCIATION_RETAIN);
	/* (all292) iOS's picked route (speaker / earpiece), once a second during a call */
	dispatch_source_t route_timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, queue);
	dispatch_source_set_timer(route_timer, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), NSEC_PER_SEC, NSEC_PER_SEC / 10);
	dispatch_source_set_event_handler(route_timer, ^{
		@autoreleasepool {
			route_tick();
		}
	});
	dispatch_resume(route_timer);
	objc_setAssociatedObject(provider, "hk-route-timer", route_timer, OBJC_ASSOCIATION_RETAIN);
}

static void speaker_notes(void);

static void *
calls_start_thread(void *arg)
{
	(void)arg;
	sleep(2);
	say("calls_thread: invoking calls_start()");
	@autoreleasepool {
		@try {
			calls_start();
			speaker_notes();
		} @catch (NSException *e) {
			say("calls_start: uncaught exception %s: %s", e.name.UTF8String ?: "?", e.reason.UTF8String ?: "?");
		}
	}
	return NULL;
}

static void
adopt_manager(id made, dispatch_queue_t q, const char *how)
{
	if (made == nil || manager != nil) {
		return;
	}
	manager = made;
	if (q != nil) {
		manager_q = q;
	}
	say("a call source manager is captured via %s (mq=%p)", how, q);
	trace_install();
	pthread_t tid;
	if (pthread_create(&tid, NULL, calls_start_thread, NULL) == 0) {
		pthread_detach(tid);
		say("adopt_manager: spawned calls_start_thread");
	} else {
		say("adopt_manager: pthread_create failed (%d)", errno);
	}
}

/* callservicesd's CXCallSourceManager, caught as it is made (its delegate: CSDProviderCallDataSource) */
static IMP manager_init_was;
static IMP manager_init3_was;
static IMP manager_add_was;
static IMP manager_sources_was;

static id
manager_init(id self, SEL _cmd, id delegate, dispatch_queue_t q)
{
	id made = ((id (*)(id, SEL, id, dispatch_queue_t))manager_init_was)(self, _cmd, delegate, q);

	say("a call source manager is made (delegate %s)", delegate ? object_getClassName(delegate) : "none");
	adopt_manager(made, q, "initWithDelegate:queue:");
	return made;
}

static id
manager_init3(id self, SEL _cmd, id delegate, dispatch_queue_t q, id extra)
{
	id made = ((id (*)(id, SEL, id, dispatch_queue_t, id))manager_init3_was)(self, _cmd, delegate, q, extra);

	say("a call source manager is made (3-arg, delegate %s)", delegate ? object_getClassName(delegate) : "none");
	adopt_manager(made, q, "initWithDelegate:queue:featureFlags:");
	return made;
}

static void
manager_add(id self, SEL _cmd, id callSource)
{
	adopt_manager(self, nil, "addCallSource:");
	((void (*)(id, SEL, id))manager_add_was)(self, _cmd, callSource);
}

static id
manager_sources(id self, SEL _cmd)
{
	adopt_manager(self, nil, "callSources");
	return ((id (*)(id, SEL))manager_sources_was)(self, _cmd);
}

/*
 * ---- the speaker button, in the in-call screen (12-11, all293) --------------------------------------------------------
 * all290-292: no pick ever reached callservicesd and iOS's audio system never named a picked route there. So the library
 * is also in InCallService (etc/inject.conf): the screen's TURouteController picks are logged with the routes it offers,
 * and a pick of the speaker / receiver is posted as a notification ("org.hakios.calls.speaker.1" / ".0") that callservicesd
 * turns into "S 1" / "S 0" for the kernel (a notification passes the in-call screen's sandbox; the device might not).
 */
#define SPEAKER_ON_NOTE  "org.hakios.calls.speaker.1"
#define SPEAKER_OFF_NOTE "org.hakios.calls.speaker.0"
static bool ics_speaker;        /* (the in-call screen: the loudspeaker is picked) */

static void
ics_route_text(id route, char *text, size_t size)
{
	BOOL speaker = [route respondsToSelector:sel_registerName("isSpeaker")] &&
	    ((BOOL (*)(id, SEL))objc_msgSend)(route, sel_registerName("isSpeaker"));
	BOOL receiver = [route respondsToSelector:sel_registerName("isReceiver")] &&
	    ((BOOL (*)(id, SEL))objc_msgSend)(route, sel_registerName("isReceiver"));
	NSString *ident = [route respondsToSelector:sel_registerName("uniqueIdentifier")] ? [route valueForKey:@"uniqueIdentifier"] : nil;

	snprintf(text, size, "\"%s\"%s%s", ident ? ident.UTF8String : "?", speaker ? " SPEAKER" : "", receiver ? " RECEIVER" : "");
}

static void
ics_pick(id controller, id route, const char *how)
{
	char text[200];

	if (route == nil) {
		say("the screen picks %s: NO ROUTE", how);
		return;
	}
	ics_route_text(route, text, sizeof(text));
	say("the screen picks %s: %s", how, text);
	if ([route respondsToSelector:sel_registerName("isSpeaker")] &&
	    ((BOOL (*)(id, SEL))objc_msgSend)(route, sel_registerName("isSpeaker"))) {
		ics_speaker = true;
		notify_post(SPEAKER_ON_NOTE);
	} else if ([route respondsToSelector:sel_registerName("isReceiver")] &&
	    ((BOOL (*)(id, SEL))objc_msgSend)(route, sel_registerName("isReceiver"))) {
		ics_speaker = false;
		notify_post(SPEAKER_OFF_NOTE);
	}
}

static void
ics_routes(id controller)
{
	static int told;
	NSMutableArray *names = [NSMutableArray array];

	if (told++ >= 12) {
		return;
	}
	@try {
		for (id route in [controller valueForKey:@"routes"]) {
			char text[200];

			ics_route_text(route, text, sizeof(text));
			[names addObject:@(text)];
		}
	} @catch (NSException *e) {
		[names addObject:@"(unreadable)"];
	}
	say("the screen's routes: %s", [[names componentsJoinedByString:@", "] UTF8String]);
}

static IMP ics_pick1_was, ics_pick2_was, ics_pick3_was, ics_pick4_was;

/*
 * (all294) all293 found it: the screen's TURouteController has NO routes ("Forcing speaker/audioRoute button to be selected=1
 * due to 0 audio routes" in InCallService): iOS's audio system offers none here, so the button shows on and does nothing.
 * When its list is empty, the screen is given two: "hakios.receiver" (the earpiece) and "hakios.speaker"; a pick of one of
 * them is ours (the state, the screen told through handleRoutesByUniqueIdentifierUpdated:, callservicesd -> the kernel).
 * Every call begins on the earpiece (callservicesd posts org.hakios.calls.idle between calls).
 */
#define CALLS_IDLE_NOTE "org.hakios.calls.idle"
static IMP ics_rbu_was, ics_routes_was, ics_picked_was, ics_spk_was, ics_rcv_was, ics_handle_was;
static __weak id ics_controller;

static id
ics_route(bool speaker)
{
	Class class = objc_getClass("TURoute");
	id route = [[class alloc] initWithUniqueIdentifier:speaker ? @"hakios.speaker" : @"hakios.receiver"
	    name:speaker ? @"Speaker" : @"iPhone"];

	((void (*)(id, SEL, BOOL))objc_msgSend)(route, sel_registerName(speaker ? "setSpeaker:" : "setReceiver:"), YES);
	((void (*)(id, SEL, BOOL))objc_msgSend)(route, sel_registerName("setCurrentlyPicked:"), speaker == ics_speaker);
	if (!speaker) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(route, sel_registerName("setDefaultRoute:"), YES);
	}
	return route;
}

/*
 * (all296) all295's first call: speaker on, then NOT back. audiomxd crashed right after the switch (FigUserCrashWithMessage,
 * CoreMedia +0x10c; also on calls10/11, never on all294's good call); once it was back, the screen's list was evidently no
 * longer empty, so all294/295 (ours only for an EMPTY list) gave the screen the real list -- no earpiece to go back to.
 * Now the screen ALWAYS has ours: real built-in speaker/receiver routes are replaced by ours, any other real route (Bluetooth,
 * AirPods, car, wired) is kept and then ours are not picked if it is. The real routes are said the first times they differ.
 */
static bool
ics_flag(id route, const char *what)
{
	SEL sel = sel_registerName(what);

	return [route respondsToSelector:sel] && ((BOOL (*)(id, SEL))objc_msgSend)(route, sel);
}

static bool
ics_builtin(id route)
{
	NSString *ident = [route respondsToSelector:sel_registerName("uniqueIdentifier")] ? [route valueForKey:@"uniqueIdentifier"] : nil;

	return ics_flag(route, "isSpeaker") || ics_flag(route, "isReceiver") ||
	    ([ident isKindOfClass:[NSString class]] && [ident hasPrefix:@"hakios."]);
}

static void
ics_tell_real(id real)
{
	static int told;
	static NSUInteger last_count = ~0ul;
	NSUInteger count = [real respondsToSelector:@selector(count)] ? [real count] : 0;
	NSMutableArray *names = [NSMutableArray array];

	if (count == last_count || told >= 8) {
		return;
	}
	last_count = count;
	told++;
	for (id route in ([real isKindOfClass:[NSDictionary class]] ? [real allValues] : real)) {
		char text[200];

		ics_route_text(route, text, sizeof(text));
		[names addObject:@(text)];
	}
	say("the screen's REAL routes now (%lu): %s", (unsigned long)count, [[names componentsJoinedByString:@", "] UTF8String]);
}

/* the real routes as a list: ours instead of the built-in ones; *other_picked = a kept (other) route is the picked one */
static NSArray *
ics_merged_list(id real, bool *other_picked)
{
	NSMutableArray *list = [NSMutableArray array];
	bool other = false;

	if (real != nil && [real respondsToSelector:@selector(count)] && [real count] != 0) {
		ics_tell_real(real);
		for (id route in ([real isKindOfClass:[NSDictionary class]] ? [real allValues] : real)) {
			if (ics_builtin(route)) {
				continue;
			}
			[list addObject:route];
			other = other || ics_flag(route, "isCurrentlyPicked");
		}
	}
	if (other_picked != NULL) {
		*other_picked = other;
	}
	return list;
}

static id
ics_route_picked(bool speaker, bool other_picked)
{
	id route = ics_route(speaker);

	if (other_picked) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(route, sel_registerName("setCurrentlyPicked:"), NO);
	}
	return route;
}

static NSArray *
ics_merge_array(id real)
{
	bool other;
	NSMutableArray *list = [ics_merged_list(real, &other) mutableCopy];

	[list insertObject:ics_route_picked(true, other) atIndex:0];
	[list insertObject:ics_route_picked(false, other) atIndex:0];
	return list;
}

static NSDictionary *
ics_merge_dict(id real)
{
	bool other;
	NSMutableDictionary *dict = [NSMutableDictionary dictionary];

	for (id route in ics_merged_list(real, &other)) {
		id ident = [route valueForKey:@"uniqueIdentifier"];

		if (ident != nil) {
			dict[ident] = route;
		}
	}
	dict[@"hakios.receiver"] = ics_route_picked(false, other);
	dict[@"hakios.speaker"] = ics_route_picked(true, other);
	return dict;
}

static id
ics_rbu_fn(id self, SEL _cmd)
{
	id real = ((id (*)(id, SEL))ics_rbu_was)(self, _cmd);

	ics_controller = self;
	return ics_merge_dict(real);
}

static id
ics_routes_fn(id self, SEL _cmd)
{
	id real = ((id (*)(id, SEL))ics_routes_was)(self, _cmd);

	ics_controller = self;
	return ics_merge_array(real);
}

static id
ics_picked_fn(id self, SEL _cmd)
{
	id real = ((id (*)(id, SEL))ics_picked_was)(self, _cmd);

	/* a picked Bluetooth/car/wired route stays; a real built-in one (or none) = ours */
	return real != nil && !ics_builtin(real) ? real : ics_route(ics_speaker);
}

static id
ics_spk_fn(id self, SEL _cmd)
{
	(void)((id (*)(id, SEL))ics_spk_was)(self, _cmd);
	return ics_route(true);
}

static id
ics_rcv_fn(id self, SEL _cmd)
{
	(void)((id (*)(id, SEL))ics_rcv_was)(self, _cmd);
	return ics_route(false);
}

static void
ics_handle_fn(id self, SEL _cmd, id updated)
{
	ics_controller = self;
	((void (*)(id, SEL, id))ics_handle_was)(self, _cmd, ics_merge_dict(updated));
}

/* a pick of one of our two routes: true when it was ours (the real pick is then not made: callservicesd has no such route) */
static bool
ics_pick_ours(id controller, id route)
{
	NSString *ident = [route respondsToSelector:sel_registerName("uniqueIdentifier")] ? [route valueForKey:@"uniqueIdentifier"] : nil;

	if (![ident isKindOfClass:[NSString class]] || ![ident hasPrefix:@"hakios."]) {
		return false;
	}
	ics_speaker = [ident isEqualToString:@"hakios.speaker"];
	say("the screen picks OUR route %s", ics_speaker ? "THE LOUDSPEAKER" : "the earpiece");
	notify_post(ics_speaker ? SPEAKER_ON_NOTE : SPEAKER_OFF_NOTE);
	if (ics_handle_was != NULL) {
		id real = ics_rbu_was != NULL ? ((id (*)(id, SEL))ics_rbu_was)(controller, sel_registerName("routesByUniqueIdentifier")) : nil;

		((void (*)(id, SEL, id))ics_handle_was)(controller, sel_registerName("handleRoutesByUniqueIdentifierUpdated:"),
		    ics_merge_dict(real));
	}
	return true;
}

static void
ics_pick1_fn(id self, SEL _cmd, id route)
{
	ics_routes(self);
	if (ics_pick_ours(self, route)) {
		return;
	}
	ics_pick(self, route, "pickRoute:");
	((void (*)(id, SEL, id))ics_pick1_was)(self, _cmd, route);
}

static void
ics_pick2_fn(id self, SEL _cmd, id route, long long provenance)
{
	ics_routes(self);
	if (ics_pick_ours(self, route)) {
		return;
	}
	ics_pick(self, route, "pickRoute:routeSelectionProvenance:");
	((void (*)(id, SEL, id, long long))ics_pick2_was)(self, _cmd, route, provenance);
}

static void
ics_pick3_fn(id self, SEL _cmd, id identifier)
{
	id route = nil;

	@try {
		route = [[self valueForKey:@"routesByUniqueIdentifier"] objectForKey:identifier];
	} @catch (NSException *e) {
	}
	ics_routes(self);
	if (ics_pick_ours(self, route)) {
		return;
	}
	ics_pick(self, route, "pickRouteWithUniqueIdentifier:");
	((void (*)(id, SEL, id))ics_pick3_was)(self, _cmd, identifier);
}

static void
ics_pick4_fn(id self, SEL _cmd, id identifier, long long provenance)
{
	id route = nil;

	@try {
		route = [[self valueForKey:@"routesByUniqueIdentifier"] objectForKey:identifier];
	} @catch (NSException *e) {
	}
	ics_routes(self);
	if (ics_pick_ours(self, route)) {
		return;
	}
	ics_pick(self, route, "pickRouteWithUniqueIdentifier:routeSelectionProvenance:");
	((void (*)(id, SEL, id, long long))ics_pick4_was)(self, _cmd, identifier, provenance);
}

static void
ics_request_fullscreen_if_needed(void)
{
	id appCls = objc_getClass("UIApplication");
	id app = appCls ? [appCls performSelector:sel_registerName("sharedApplication")] : nil;
	id del = app ? [app performSelector:sel_registerName("delegate")] : nil;
	if (del == nil) {
		return;
	}
	if ([del respondsToSelector:sel_registerName("isPresentingFullScreenCallUI")] &&
	    ((BOOL (*)(id, SEL))objc_msgSend)(del, sel_registerName("isPresentingFullScreenCallUI"))) {
		return;
	}
	/*
	 * (2026-12-25) One of the two, not both. The second one's completion must be a real block: InCallService calls it without
	 * looking (24A437), and with nil the call page crashed at the start of each call, leaving a call that could not be ended (#26).
	 */
	if ([del respondsToSelector:sel_registerName("bannerPresentationManagerShowFullscreenUI")]) {
		say("ics: requesting fullscreen call UI via bannerPresentationManagerShowFullscreenUI");
		((void (*)(id, SEL))objc_msgSend)(del, sel_registerName("bannerPresentationManagerShowFullscreenUI"));
	} else if ([del respondsToSelector:sel_registerName("requestFullScreenSpringBoardPresentationWithCompletion:")]) {
		say("ics: requesting fullscreen call UI via requestFullScreenSpringBoardPresentationWithCompletion:");
		((void (*)(id, SEL, id))objc_msgSend)(del,
		    sel_registerName("requestFullScreenSpringBoardPresentationWithCompletion:"), ^(__unused BOOL done) { });
	}
}

static void
ics_init(void)
{
	Class class = objc_getClass("TURouteController");
	struct {
		const char *sel;
		IMP fn;
		IMP *was;
	} hooks[] = {
		{ "pickRoute:", (IMP)ics_pick1_fn, &ics_pick1_was },
		{ "pickRoute:routeSelectionProvenance:", (IMP)ics_pick2_fn, &ics_pick2_was },
		{ "pickRouteWithUniqueIdentifier:", (IMP)ics_pick3_fn, &ics_pick3_was },
		{ "pickRouteWithUniqueIdentifier:routeSelectionProvenance:", (IMP)ics_pick4_fn, &ics_pick4_was },
	};
	unsigned done = 0;

	for (unsigned i = 0; class != Nil && i < sizeof(hooks) / sizeof(hooks[0]); i++) {
		Method m = class_getInstanceMethod(class, sel_registerName(hooks[i].sel));

		if (m != NULL) {
			*hooks[i].was = method_setImplementation(m, hooks[i].fn);
			done++;
		}
	}
	say("in the in-call screen: %u of 4 TURouteController picks watched", done);
	{
		struct {
			const char *sel;
			IMP fn;
			IMP *was;
		} lists[] = {
			{ "routesByUniqueIdentifier", (IMP)ics_rbu_fn, &ics_rbu_was },
			{ "routes", (IMP)ics_routes_fn, &ics_routes_was },
			{ "pickedRoute", (IMP)ics_picked_fn, &ics_picked_was },
			{ "speakerRoute", (IMP)ics_spk_fn, &ics_spk_was },
			{ "receiverRoute", (IMP)ics_rcv_fn, &ics_rcv_was },
			{ "handleRoutesByUniqueIdentifierUpdated:", (IMP)ics_handle_fn, &ics_handle_was },
		};
		unsigned got = 0;

		for (unsigned i = 0; class != Nil && i < sizeof(lists) / sizeof(lists[0]); i++) {
			Method m = class_getInstanceMethod(class, sel_registerName(lists[i].sel));

			if (m != NULL) {
				*lists[i].was = method_setImplementation(m, lists[i].fn);
				got++;
			}
		}
		/* ics_picked_fn needs the real list: without it, no own routes at all */
		if (ics_rbu_was == NULL) {
			say("in the in-call screen: no routesByUniqueIdentifier: no own routes");
		}
		say("in the in-call screen: %u of 6 route list methods given our earpiece + speaker when empty", got);
	}
	{
		int token;

		notify_register_dispatch(CALLS_IDLE_NOTE, &token, dispatch_get_main_queue(), ^(int t) {
			id controller = ics_controller;

			if (!ics_speaker) {
				return;
			}
			ics_speaker = false;        /* (the next call begins on the earpiece, as the kernel's) */
			if (controller != nil && ics_handle_was != NULL && ics_rbu_was != NULL) {
				id real = ((id (*)(id, SEL))ics_rbu_was)(controller, sel_registerName("routesByUniqueIdentifier"));

				((void (*)(id, SEL, id))ics_handle_was)(controller, sel_registerName("handleRoutesByUniqueIdentifierUpdated:"),
				    ics_merge_dict(real));
			}
		});
	}
	[[NSNotificationCenter defaultCenter] addObserverForName:@"TUCallCenterCallStatusChangedNotification"
	                                                  object:nil
	                                                   queue:[NSOperationQueue mainQueue]
	                                              usingBlock:^(NSNotification *note) {
		id call = note.object;
		if (call == nil || ![call respondsToSelector:sel_registerName("status")]) {
			return;
		}
		int st = ((int (*)(id, SEL))objc_msgSend)(call, sel_registerName("status"));
		/* TUCallStatusSending=3, TUCallStatusReceiving=4 */
		if (st == 3 || st == 4) {
			ics_request_fullscreen_if_needed();
			dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 180 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
				if ([call respondsToSelector:sel_registerName("status")] &&
				    ((int (*)(id, SEL))objc_msgSend)(call, sel_registerName("status")) == st) {
					ics_request_fullscreen_if_needed();
				}
			});
		}
	}];
}

/* (callservicesd) the in-call screen's speaker picks, for the kernel */
static void
speaker_notes(void)
{
	int token;

	notify_register_dispatch(SPEAKER_ON_NOTE, &token, queue, ^(int t) {
		say("the in-call screen picked THE LOUDSPEAKER");
		route_last = 1;
		voice_write("S 1");
	});
	notify_register_dispatch(SPEAKER_OFF_NOTE, &token, queue, ^(int t) {
		say("the in-call screen picked the receiver");
		route_last = 0;
		voice_write("S 0");
	});
}

static bool calls_ids_unblock_done;
static unsigned calls_ids_unblock_said;

static void
calls_ids_unblock_try(void)
{
	Class cls;
	SEL sel;
	Method method;
	const char *types;

	if (calls_ids_unblock_done) {
		return;
	}
	cls = objc_getClass("IDSDaemonController");
	if (cls == Nil) {
		return;
	}
	sel = sel_registerName("blockUntilConnected");
	method = class_getInstanceMethod(cls, sel);
	types = method ? method_getTypeEncoding(method) : NULL;
	if (method == NULL || types == NULL || types[0] != 'v') {
		return;
	}
	calls_ids_unblock_done = true;
	void (^nonblocking)(id) = ^void (__unused id self) {
		if (calls_ids_unblock_said++ < 4) {
			say("ids-unblock: skipped blocking -[IDSDaemonController blockUntilConnected]");
		}
	};
	method_setImplementation(method, imp_implementationWithBlock(nonblocking));
	say("ids-unblock: hooked -[IDSDaemonController blockUntilConnected] (%s)", types);
}

static bool calls_manager_hook_done;
static bool calls_tu_hook_done;

static BOOL
tu_yes(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return YES;
}

static IMP tu_dial1_was, tu_dial2_was;
static unsigned tu_dials;       /* dials that went through TUCallCenter in this app */

static int active_voice_slot(void);
static id sender_identity_for_slot(int slot);
static void set_voice_sim_slot(int slot);

static id
tu_fix_request(id req)
{
	if (req == nil) return nil;
	@try {
		id prov = [req respondsToSelector:sel_registerName("provider")] ? [req valueForKey:@"provider"] : nil;
		if (prov == nil) {
			Class pmCls = objc_getClass("TUCallProviderManager");
			id pm = pmCls ? [[pmCls alloc] init] : nil;
			id tel = [pm respondsToSelector:sel_registerName("telephonyProvider")] ?
			    [pm performSelector:sel_registerName("telephonyProvider")] : nil;
			if (tel != nil && [req respondsToSelector:sel_registerName("setProvider:")]) {
				((void (*)(id, SEL, id))objc_msgSend)(req, sel_registerName("setProvider:"), tel);
				say("tu-dial: attached telephonyProvider to dial request");
			}
		}
		if ([req respondsToSelector:sel_registerName("setShouldSuppressInCallUI:")]) {
			((void (*)(id, SEL, BOOL))objc_msgSend)(req, sel_registerName("setShouldSuppressInCallUI:"), NO);
		}
		if ([req respondsToSelector:sel_registerName("setPerformDialAssist:")]) {
			((void (*)(id, SEL, BOOL))objc_msgSend)(req, sel_registerName("setPerformDialAssist:"), NO);
		}
		if ([req respondsToSelector:sel_registerName("originatingUIType")] &&
		    [req respondsToSelector:sel_registerName("setOriginatingUIType:")]) {
			long long ut = ((long long (*)(id, SEL))objc_msgSend)(req, sel_registerName("originatingUIType"));
			if (ut == 0) {
				((void (*)(id, SEL, long long))objc_msgSend)(req, sel_registerName("setOriginatingUIType:"), 1);
			}
		}
		int slot = 0;
		if ([req respondsToSelector:sel_registerName("localSenderIdentityUUID")]) {
			NSUUID *u = ((id (*)(id, SEL))objc_msgSend)(req, sel_registerName("localSenderIdentityUUID"));
			if ([u.UUIDString hasSuffix:@"000000000002"]) slot = 2;
			else if ([u.UUIDString hasSuffix:@"000000000001"]) slot = 1;
		}
		if (slot == 0) {
			slot = active_voice_slot();
			id si = sender_identity_for_slot(slot);
			NSUUID *u = [si respondsToSelector:sel_registerName("UUID")] ?
			    ((id (*)(id, SEL))objc_msgSend)(si, sel_registerName("UUID")) : nil;
			if (u && [req respondsToSelector:sel_registerName("setLocalSenderIdentityUUID:")]) {
				((void (*)(id, SEL, id))objc_msgSend)(req, sel_registerName("setLocalSenderIdentityUUID:"), u);
			}
		}
		set_voice_sim_slot(slot);
	} @catch (NSException *e) {
		say("tu-dial: exception %s", e.reason.UTF8String ?: "?");
	}
	return req;
}

static id
tu_dial1_fn(id self, SEL _cmd, id req)
{
	tu_dials++;
	say("tu-dial: -[TUCallCenter dialWithRequest:] (%s)", req ? object_getClassName(req) : "nil");
	tu_fix_request(req);
	return ((id (*)(id, SEL, id))tu_dial1_was)(self, _cmd, req);
}

static void
tu_dial2_fn(id self, SEL _cmd, id req, id completion)
{
	tu_dials++;
	say("tu-dial: -[TUCallCenter dialWithRequest:completion:] (%s)", req ? object_getClassName(req) : "nil");
	tu_fix_request(req);
	((void (*)(id, SEL, id, id))tu_dial2_was)(self, _cmd, req, completion);
}

static int
kernel_int(const char *name, int otherwise)
{
	int v = 0;
	size_t n = sizeof(v);

	return sysctlbyname(name, &v, &n, NULL, 0) == 0 ? v : otherwise;
}

static bool
kernel_has_str(const char *name)
{
	char buf[64];
	size_t n = sizeof(buf);

	return sysctlbyname(name, buf, &n, NULL, 0) == 0 && buf[0] != 0;
}

static void
set_voice_sim_slot(int slot)
{
	if (slot != 1 && slot != 2) return;
	sysctlbyname("kern.hakios.cellular_voice_sim", NULL, NULL, &slot, sizeof(slot));
}

static int mp_selected_slot = 0; /* 0 = follow kern.hakios.cellular_voice_sim */

static bool
dual_sim_present(void)
{
	return kernel_int("kern.hakios.cellular2_registered", 0) != 0 ||
	       kernel_has_str("kern.hakios.cellular_iccid2") ||
	       kernel_has_str("kern.hakios.cellular2_operator");
}

static id
sender_identity_for_slot(int slot)
{
	static id kept[2];
	if (slot != 1 && slot != 2) slot = 1;
	id cached = kept[slot - 1];
	if (cached != nil) return cached;

	Class siCls = objc_getClass("TUSenderIdentity");
	Class hCls = objc_getClass("TUHandle");
	if (siCls == Nil) return nil;
	NSString *country = [[[NSLocale currentLocale] objectForKey:NSLocaleCountryCode] lowercaseString] ?: @"us";
	NSString *name = slot == 2 ? @"SIM 2" : @"SIM 1";
	NSString *small = slot == 2 ? @"2" : @"1";
	NSUUID *u = [[NSUUID alloc] initWithUUIDString:slot == 2 ? @"00000000-0000-0000-0000-000000000002" : @"00000000-0000-0000-0000-000000000001"];
	id handle = hCls ? ((id (*)(id, SEL, NSInteger, id))objc_msgSend)([hCls alloc],
	    sel_registerName("initWithType:value:"), 2, @"") : nil;
	SEL s4 = sel_registerName("initWithUUID:accountUUID:localizedName:localizedShortName:handle:");
	SEL s5 = sel_registerName("initWithUUID:accountUUID:ISOCountryCode:localizedName:localizedShortName:localizedServiceName:handle:");
	if ([siCls instancesRespondToSelector:s5]) {
		cached = ((id (*)(id, SEL, id, id, id, id, id, id, id))objc_msgSend)([siCls alloc], s5,
		    u, u, country, name, small, @"Cellular", handle);
	} else if ([siCls instancesRespondToSelector:s4]) {
		cached = ((id (*)(id, SEL, id, id, id, id, id))objc_msgSend)([siCls alloc], s4,
		    u, u, name, small, handle);
	}
	kept[slot - 1] = cached;
	return cached;
}

static NSArray *
make_all_sender_identities(void)
{
	NSMutableArray *arr = [NSMutableArray array];
	id s1 = sender_identity_for_slot(1);
	if (s1) [arr addObject:s1];
	if (dual_sim_present()) {
		id s2 = sender_identity_for_slot(2);
		if (s2) [arr addObject:s2];
	}
	return arr;
}

static int
active_voice_slot(void)
{
	if (mp_selected_slot == 1 || mp_selected_slot == 2) {
		return mp_selected_slot;
	}
	return kernel_int("kern.hakios.cellular_voice_sim", 1) == 2 ? 2 : 1;
}

static IMP tu_prioritized_si_was, tu_si_was;

static id
tu_prioritized_si_fn(id self, SEL _cmd)
{
	id r = tu_prioritized_si_was ? ((id (*)(id, SEL))tu_prioritized_si_was)(self, _cmd) : nil;
	if (([r respondsToSelector:@selector(count)] && [r count] == 0) || r == nil) {
		BOOL isTel = [self respondsToSelector:@selector(isTelephonyProvider)] &&
		    ((BOOL (*)(id, SEL))objc_msgSend)(self, sel_registerName("isTelephonyProvider"));
		if (isTel) {
			NSArray *list = make_all_sender_identities();
			if (list.count > 0) return [NSOrderedSet orderedSetWithArray:list];
		}
	}
	return r;
}

static id
tu_si_fn(id self, SEL _cmd)
{
	id r = tu_si_was ? ((id (*)(id, SEL))tu_si_was)(self, _cmd) : nil;
	if (([r respondsToSelector:@selector(count)] && [r count] == 0) || r == nil) {
		BOOL isTel = [self respondsToSelector:@selector(isTelephonyProvider)] &&
		    ((BOOL (*)(id, SEL))objc_msgSend)(self, sel_registerName("isTelephonyProvider"));
		if (isTel) {
			NSArray *list = make_all_sender_identities();
			if (list.count > 0) return [NSSet setWithArray:list];
		}
	}
	return r;
}

static void
calls_tu_hook_try(void)
{
	if (calls_tu_hook_done) return;
	Class cap = objc_getClass("TUCallCapabilities");
	if (cap == Nil) return;
	calls_tu_hook_done = true;

	const char *yes_sels[] = {
		"supportsTelephonyCalls",
		"supportsPrimaryCalling",
		"isDirectTelephonyCallingCurrentlyAvailable",
		"canAttemptTelephonyCallsWithoutCellularConnection",
		"supportsRelayCalling",
		"areCTCapabilitiesValid"
	};
	int hooked = 0;
	for (unsigned i = 0; i < sizeof(yes_sels) / sizeof(yes_sels[0]); i++) {
		Method m = class_getClassMethod(cap, sel_registerName(yes_sels[i]));
		if (m != NULL) {
			method_setImplementation(m, (IMP)tu_yes);
			hooked++;
		}
	}
	Class cc = objc_getClass("TUCallCenter");
	if (cc != Nil) {
		Method m1 = class_getInstanceMethod(cc, sel_registerName("dialWithRequest:"));
		if (m1 != NULL) tu_dial1_was = method_setImplementation(m1, (IMP)tu_dial1_fn);
		Method m2 = class_getInstanceMethod(cc, sel_registerName("dialWithRequest:completion:"));
		if (m2 != NULL) tu_dial2_was = method_setImplementation(m2, (IMP)tu_dial2_fn);
	}
	Class dr = objc_getClass("TUDialRequest");
	if (dr != Nil) {
		Method mv = class_getInstanceMethod(dr, sel_registerName("isValid"));
		if (mv != NULL) method_setImplementation(mv, (IMP)tu_yes);
	}
	Class cp = objc_getClass("TUCallProvider");
	if (cp != Nil) {
		Method mp = class_getInstanceMethod(cp, sel_registerName("prioritizedSenderIdentities"));
		if (mp != NULL) tu_prioritized_si_was = method_setImplementation(mp, (IMP)tu_prioritized_si_fn);
		Method ms = class_getInstanceMethod(cp, sel_registerName("senderIdentities"));
		if (ms != NULL) tu_si_was = method_setImplementation(ms, (IMP)tu_si_fn);
	}
	say("tu-hooks: hooked %d TUCallCapabilities methods (dial1=%d dial2=%d si=%d)",
	    hooked, tu_dial1_was != NULL, tu_dial2_was != NULL, tu_prioritized_si_was != NULL || tu_si_was != NULL);
}

static void
calls_manager_hook_try(void)
{
	Class class;
	Method m;

	if (calls_manager_hook_done) {
		return;
	}
	class = objc_getClass("CXCallSourceManager");
	if (class == Nil) {
		return;
	}
	calls_manager_hook_done = true;
	m = class_getInstanceMethod(class, sel_registerName("initWithDelegate:queue:"));
	if (m != NULL) {
		manager_init_was = method_setImplementation(m, (IMP)manager_init);
	}
	m = class_getInstanceMethod(class, sel_registerName("initWithDelegate:queue:featureFlags:"));
	if (m != NULL) {
		manager_init3_was = method_setImplementation(m, (IMP)manager_init3);
	}
	m = class_getInstanceMethod(class, sel_registerName("addCallSource:"));
	if (m != NULL) {
		manager_add_was = method_setImplementation(m, (IMP)manager_add);
	}
	m = class_getInstanceMethod(class, sel_registerName("callSources"));
	if (m != NULL) {
		manager_sources_was = method_setImplementation(m, (IMP)manager_sources);
	}
	say("loaded: waiting for callservicesd's call source manager (init2=%d init3=%d add=%d sources=%d)",
	    manager_init_was != NULL, manager_init3_was != NULL, manager_add_was != NULL, manager_sources_was != NULL);
}

static void mp_ui_hooks_try(void);

static bool mp_mps_hook_done;

static id
mp_mps_init_with_device_nil(__unused id self, __unused SEL _cmd, __unused id device)
{
	static bool logged;
	if (!logged) {
		logged = true;
		say("mp-mps: disabled MPSKernel initWithDevice: in %s (MPSDevice::GetLibrary aborts on non-Apple GPU)", getprogname());
	}
	return nil;
}

static void
mp_mps_hooks_try(void)
{
	if (mp_mps_hook_done) {
		return;
	}
	Class mps_kernel = objc_getClass("MPSKernel");
	if (mps_kernel == Nil) {
		return;
	}
	mp_mps_hook_done = true;
	Method m = class_getInstanceMethod(mps_kernel, sel_registerName("initWithDevice:"));
	if (m != NULL && strcmp(method_getTypeEncoding(m), "@24@0:8@16") == 0) {
		method_setImplementation(m, (IMP)mp_mps_init_with_device_nil);
		say("mp-mps: hooked -[MPSKernel initWithDevice:] in %s", getprogname());
	} else {
		say("mp-mps: -[MPSKernel initWithDevice:] in %s %s (enc=%s)", getprogname(),
		    m ? "unexpected encoding" : "missing", m ? method_getTypeEncoding(m) : "none");
	}
}

static IMP nsurl_init_file_path_was;
static IMP nsurl_init_file_path_isdir_was;
static IMP nsurl_init_file_path_rel_was;
static IMP nsurl_init_file_path_isdir_rel_was;
static bool spotlight_url_hook_done;

static id
sp_init_file_url_path(id self, SEL _cmd, id path)
{
	if (path == nil || ![path isKindOfClass:[NSString class]]) {
		static int logged;
		if (logged++ < 5) {
			say("spotlight-url: blocked nil/non-string -[NSURL initFileURLWithPath:]");
		}
		return nil;
	}
	return ((id (*)(id, SEL, id))nsurl_init_file_path_was)(self, _cmd, path);
}

static id
sp_init_file_url_path_isdir(id self, SEL _cmd, id path, BOOL isDir)
{
	if (path == nil || ![path isKindOfClass:[NSString class]]) {
		static int logged;
		if (logged++ < 5) {
			say("spotlight-url: blocked nil/non-string -[NSURL initFileURLWithPath:isDirectory:]");
		}
		return nil;
	}
	return ((id (*)(id, SEL, id, BOOL))nsurl_init_file_path_isdir_was)(self, _cmd, path, isDir);
}

static id
sp_init_file_url_path_rel(id self, SEL _cmd, id path, id rel)
{
	if (path == nil || ![path isKindOfClass:[NSString class]]) {
		static int logged;
		if (logged++ < 5) {
			say("spotlight-url: blocked nil/non-string -[NSURL initFileURLWithPath:relativeToURL:]");
		}
		return nil;
	}
	return ((id (*)(id, SEL, id, id))nsurl_init_file_path_rel_was)(self, _cmd, path, rel);
}

static id
sp_init_file_url_path_isdir_rel(id self, SEL _cmd, id path, BOOL isDir, id rel)
{
	if (path == nil || ![path isKindOfClass:[NSString class]]) {
		static int logged;
		if (logged++ < 5) {
			say("spotlight-url: blocked nil/non-string -[NSURL initFileURLWithPath:isDirectory:relativeToURL:]");
		}
		return nil;
	}
	return ((id (*)(id, SEL, id, BOOL, id))nsurl_init_file_path_isdir_rel_was)(self, _cmd, path, isDir, rel);
}

static void
spotlight_url_hooks_try(void)
{
	if (spotlight_url_hook_done || strcmp(getprogname(), "Spotlight") != 0) {
		return;
	}
	Class urlCls = objc_getClass("NSURL");
	if (urlCls == Nil) {
		return;
	}
	spotlight_url_hook_done = true;
	Method m1 = class_getInstanceMethod(urlCls, sel_registerName("initFileURLWithPath:"));
	if (m1 != NULL) nsurl_init_file_path_was = method_setImplementation(m1, (IMP)sp_init_file_url_path);
	Method m2 = class_getInstanceMethod(urlCls, sel_registerName("initFileURLWithPath:isDirectory:"));
	if (m2 != NULL) nsurl_init_file_path_isdir_was = method_setImplementation(m2, (IMP)sp_init_file_url_path_isdir);
	Method m3 = class_getInstanceMethod(urlCls, sel_registerName("initFileURLWithPath:relativeToURL:"));
	if (m3 != NULL) nsurl_init_file_path_rel_was = method_setImplementation(m3, (IMP)sp_init_file_url_path_rel);
	Method m4 = class_getInstanceMethod(urlCls, sel_registerName("initFileURLWithPath:isDirectory:relativeToURL:"));
	if (m4 != NULL) nsurl_init_file_path_isdir_rel_was = method_setImplementation(m4, (IMP)sp_init_file_url_path_isdir_rel);
	say("spotlight-url: hooked NSURL initFileURLWithPath* (%d%d%d%d)",
	    nsurl_init_file_path_was != NULL, nsurl_init_file_path_isdir_was != NULL,
	    nsurl_init_file_path_rel_was != NULL, nsurl_init_file_path_isdir_rel_was != NULL);
}

static bool
is_mps_guard_only_app(void)
{
	const char *n = getprogname();
	return n != NULL && (strcmp(n, "Spotlight") == 0 || strcmp(n, "Photos") == 0 || strcmp(n, "Camera") == 0);
}

static void
calls_image_added(__unused const struct mach_header *mh, __unused intptr_t slide)
{
	if (is_mps_guard_only_app()) {
		mp_mps_hooks_try();
		spotlight_url_hooks_try();
		return;
	}
	if (!calls_ids_unblock_done) {
		calls_ids_unblock_try();
	}
	if (!calls_manager_hook_done) {
		calls_manager_hook_try();
	}
	if (!calls_tu_hook_done) {
		calls_tu_hook_try();
	}
	if (strcmp(getprogname(), "MobilePhone") == 0) {
		mp_ui_hooks_try();
		mp_mps_hooks_try();
	}
}

static IMP ui_send_action_was;
static __weak id mp_dialer_view;
static __weak id mp_lcd_view;

static NSString *
mp_current_digits(void)
{
	id lcd = mp_lcd_view;
	if (lcd == nil && mp_dialer_view != nil && [mp_dialer_view respondsToSelector:sel_registerName("lcdView")]) {
		lcd = ((id (*)(id, SEL))objc_msgSend)(mp_dialer_view, sel_registerName("lcdView"));
	}
	if (lcd != nil) {
		if ([lcd respondsToSelector:sel_registerName("text")]) {
			id t = ((id (*)(id, SEL))objc_msgSend)(lcd, sel_registerName("text"));
			if ([t isKindOfClass:[NSString class]]) return (NSString *)t;
		}
		if ([lcd respondsToSelector:sel_registerName("unformattedText")]) {
			id t = ((id (*)(id, SEL))objc_msgSend)(lcd, sel_registerName("unformattedText"));
			if ([t isKindOfClass:[NSString class]]) return (NSString *)t;
		}
	}
	return nil;
}

static void
mp_ensure_delete_button(id dialer)
{
	if (dialer == nil) return;
	mp_dialer_view = dialer;
	if ([dialer respondsToSelector:sel_registerName("lcdView")]) {
		mp_lcd_view = ((id (*)(id, SEL))objc_msgSend)(dialer, sel_registerName("lcdView"));
	}
	if ([dialer respondsToSelector:sel_registerName("deleteButton")]) {
		id db = ((id (*)(id, SEL))objc_msgSend)(dialer, sel_registerName("deleteButton"));
		Class uiViewCls = objc_getClass("UIView");
		Class uiBtnCls = objc_getClass("UIButton");
		if (uiViewCls && [db isKindOfClass:uiViewCls]) {
			BOOL hidden = ((BOOL (*)(id, SEL))objc_msgSend)(db, sel_registerName("isHidden"));
			double alpha = ((double (*)(id, SEL))objc_msgSend)(db, sel_registerName("alpha"));
			if (hidden || alpha < 0.1) {
				((void (*)(id, SEL, BOOL))objc_msgSend)(db, sel_registerName("setHidden:"), NO);
				((void (*)(id, SEL, double))objc_msgSend)(db, sel_registerName("setAlpha:"), 1.0);
			}
			if (uiBtnCls && [db isKindOfClass:uiBtnCls]) {
				((void (*)(id, SEL, BOOL))objc_msgSend)(db, sel_registerName("setEnabled:"), YES);
				id curImg = ((id (*)(id, SEL, NSUInteger))objc_msgSend)(db, sel_registerName("imageForState:"), 0);
				NSString *curTitle = ((id (*)(id, SEL, NSUInteger))objc_msgSend)(db, sel_registerName("titleForState:"), 0);
				if (curImg == nil && curTitle.length == 0) {
					Class uiImgCls = objc_getClass("UIImage");
					Class uiColCls = objc_getClass("UIColor");
					id img = (uiImgCls && [uiImgCls respondsToSelector:sel_registerName("systemImageNamed:")]) ?
					    ((id (*)(id, SEL, id))objc_msgSend)(uiImgCls, sel_registerName("systemImageNamed:"), @"delete.left.fill") : nil;
					id col = (uiColCls && [uiColCls respondsToSelector:sel_registerName("labelColor")]) ?
					    ((id (*)(id, SEL))objc_msgSend)(uiColCls, sel_registerName("labelColor")) : nil;
					if (img != nil) {
						((void (*)(id, SEL, id, NSUInteger))objc_msgSend)(db, sel_registerName("setImage:forState:"), img, 0);
						if (col) ((void (*)(id, SEL, id))objc_msgSend)(db, sel_registerName("setTintColor:"), col);
					} else {
						((void (*)(id, SEL, id, NSUInteger))objc_msgSend)(db, sel_registerName("setTitle:forState:"), @"⌫", 0);
						if (col) ((void (*)(id, SEL, id, NSUInteger))objc_msgSend)(db, sel_registerName("setTitleColor:forState:"), col, 0);
					}
				}
			}
		}
	}
}

static void
mp_send_action_fn(id self, SEL _cmd, SEL action, id target, id event)
{
	static int said;
	const char *cls = object_getClassName(self);
	const char *tcls = target ? object_getClassName(target) : "nil";
	const char *act = action ? sel_getName(action) : "null";

	if (said++ < 40) {
		say("mp-action: %s -> [%s %s]", cls, tcls, act);
	}
	Class uiViewCls = objc_getClass("UIView");
	for (id p = (uiViewCls && [self isKindOfClass:uiViewCls]) ? self : nil;
	    p != nil;
	    p = [p respondsToSelector:sel_registerName("superview")] ? ((id (*)(id, SEL))objc_msgSend)(p, sel_registerName("superview")) : nil) {
		const char *pcls = object_getClassName(p);
		if (strstr(pcls, "DialerView") != NULL) {
			mp_ensure_delete_button(p);
			break;
		}
	}
	int dials_before = kernel_int("kern.hakios.voice_dials", -1);
	unsigned tu_before = tu_dials;

	((void (*)(id, SEL, SEL, id, id))ui_send_action_was)(self, _cmd, action, target, event);

	if (strstr(act, "callButtonPressed") != NULL || strstr(cls, "CallButton") != NULL) {
		NSString *digits = mp_current_digits();
		say("mp-dial-tap: act=%s digits_len=%lu", act, (unsigned long)(digits ? digits.length : 0));
		if (digits.length > 0 && dials_before >= 0) {
			static bool waiting;

			if (waiting) return;
			waiting = true;
			/* only a tap that led to nothing is helped: no dial in this app, none at the modem, no call */
			dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
				Class ccCls = objc_getClass("TUCallCenter");
				id center = ccCls ? [ccCls performSelector:sel_registerName("sharedInstance")] : nil;
				id now = [center respondsToSelector:sel_registerName("currentCalls")] ?
				    ((id (*)(id, SEL))objc_msgSend)(center, sel_registerName("currentCalls")) : nil;

				waiting = false;
				if (tu_dials != tu_before || kernel_int("kern.hakios.voice_dials", -1) != dials_before || [now count] != 0) {
					say("mp-dial-fallback: not needed, the call is on its way");
					return;
				}
				Class drCls = objc_getClass("TUDialRequest");
				Class pmCls = objc_getClass("TUCallProviderManager");
				Class hCls = objc_getClass("TUHandle");
				if (ccCls && drCls && pmCls && hCls) {
					id pm = [[pmCls alloc] init];
					id prov = [pm respondsToSelector:sel_registerName("telephonyProvider")] ?
					    [pm performSelector:sel_registerName("telephonyProvider")] : nil;
					id req = prov ? ((id (*)(id, SEL, id))objc_msgSend)([drCls alloc],
					    sel_registerName("initWithProvider:"), prov) : nil;
					id handle = ((id (*)(id, SEL, NSInteger, id))objc_msgSend)([hCls alloc],
					    sel_registerName("initWithType:value:"), 2, digits);
					if (req && handle && [req respondsToSelector:sel_registerName("setHandle:")]) {
						((void (*)(id, SEL, id))objc_msgSend)(req, sel_registerName("setHandle:"), handle);
						if ([req respondsToSelector:sel_registerName("setShouldSuppressInCallUI:")]) {
							((void (*)(id, SEL, BOOL))objc_msgSend)(req, sel_registerName("setShouldSuppressInCallUI:"), NO);
						}
						if ([req respondsToSelector:sel_registerName("setPerformDialAssist:")]) {
							((void (*)(id, SEL, BOOL))objc_msgSend)(req, sel_registerName("setPerformDialAssist:"), NO);
						}
						id cc = [ccCls performSelector:sel_registerName("sharedInstance")];
						if (cc && [cc respondsToSelector:sel_registerName("dialWithRequest:")]) {
							say("mp-dial-fallback: calling -[TUCallCenter dialWithRequest:]");
							id call = ((id (*)(id, SEL, id))objc_msgSend)(cc, sel_registerName("dialWithRequest:"), req);
							say("mp-dial-fallback: dialWithRequest: returned %s", call ? object_getClassName(call) : "nil");
						}
					}
				}
			});
		}
	}
}

static BOOL mp_dial_with_tu_request(id req)
{
	Class ccCls = objc_getClass("TUCallCenter");
	if (req == nil || ccCls == Nil) return NO;
	tu_fix_request(req);
	id cc = [ccCls performSelector:sel_registerName("sharedInstance")];
	if (cc != nil && [cc respondsToSelector:sel_registerName("dialWithRequest:")]) {
		tu_dials++;
		say("mp-dial: direct -[TUCallCenter dialWithRequest:] (slot=%d)", active_voice_slot());
		id call = ((id (*)(id, SEL, id))objc_msgSend)(cc, sel_registerName("dialWithRequest:"), req);
		say("mp-dial: direct dialWithRequest returned %s", call ? object_getClassName(call) : "nil");
		return YES;
	}
	return NO;
}

static IMP dialer_dial_req_was, uiapp_open_url_was;
static IMP dialer_multi_sim_was, dialer_enable_sim_was, dialer_sel_si_was;
static IMP keypad_handle_si_was;

static void
mp_dialer_dial_req_fn(id self, SEL _cmd, id req)
{
	if (mp_dial_with_tu_request(req)) {
		return;
	}
	if (dialer_dial_req_was) {
		((void (*)(id, SEL, id))dialer_dial_req_was)(self, _cmd, req);
	}
}

static void
mp_open_url_fn(id self, SEL _cmd, NSURL *url, NSDictionary *options, void (^completion)(BOOL))
{
	NSString *scheme = url.scheme.lowercaseString;
	if ([scheme isEqualToString:@"tel"] || [scheme isEqualToString:@"telprompt"]) {
		Class drCls = objc_getClass("TUDialRequest");
		id req = (drCls && [drCls instancesRespondToSelector:sel_registerName("initWithURL:")]) ?
		    ((id (*)(id, SEL, id))objc_msgSend)([drCls alloc], sel_registerName("initWithURL:"), url) : nil;
		if (req != nil && mp_dial_with_tu_request(req)) {
			if (completion) completion(YES);
			return;
		}
	}
	if (uiapp_open_url_was) {
		((void (*)(id, SEL, id, id, id))uiapp_open_url_was)(self, _cmd, url, options, completion);
	}
}

static BOOL
mp_device_has_multi_sim_fn(id self, SEL _cmd)
{
	if (dual_sim_present()) return YES;
	return dialer_multi_sim_was ? ((BOOL (*)(id, SEL))dialer_multi_sim_was)(self, _cmd) : NO;
}

static BOOL
mp_enable_dual_sim_menu_fn(id self, SEL _cmd)
{
	if (dual_sim_present()) return YES;
	return dialer_enable_sim_was ? ((BOOL (*)(id, SEL))dialer_enable_sim_was)(self, _cmd) : NO;
}

static id
mp_selected_sender_identity_fn(id self, SEL _cmd)
{
	id r = dialer_sel_si_was ? ((id (*)(id, SEL))dialer_sel_si_was)(self, _cmd) : nil;
	if (r != nil) return r;
	return sender_identity_for_slot(active_voice_slot());
}

static BOOL
mp_hide_delete_no_fn(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return NO;
}

static void
mp_keypad_handle_si_fn(id self, SEL _cmd, id si)
{
	if (si != nil && [si respondsToSelector:sel_registerName("UUID")]) {
		NSUUID *u = ((id (*)(id, SEL))objc_msgSend)(si, sel_registerName("UUID"));
		int slot = [u.UUIDString hasSuffix:@"000000000002"] ? 2 : 1;
		mp_selected_slot = slot;
		set_voice_sim_slot(slot);
		say("mp-sim: user picked slot %d via keypad menu", slot);
	}
	if (keypad_handle_si_was) {
		((void (*)(id, SEL, id))keypad_handle_si_was)(self, _cmd, si);
	}
}

static void
mp_ui_hooks_try(void)
{
	static bool did_dialer, did_keypad, did_app;
	if (!did_dialer) {
		Class c = objc_getClass("DialerController");
		if (c != Nil) {
			Method m1 = class_getInstanceMethod(c, sel_registerName("_dialWithRequest:"));
			if (m1) dialer_dial_req_was = method_setImplementation(m1, (IMP)mp_dialer_dial_req_fn);
			Method m2 = class_getInstanceMethod(c, sel_registerName("deviceHasMultipleSIM"));
			if (m2) dialer_multi_sim_was = method_setImplementation(m2, (IMP)mp_device_has_multi_sim_fn);
			Method m3 = class_getInstanceMethod(c, sel_registerName("enableDualSimMenu"));
			if (m3) dialer_enable_sim_was = method_setImplementation(m3, (IMP)mp_enable_dual_sim_menu_fn);
			Method m4 = class_getInstanceMethod(c, sel_registerName("selectedSenderIdentity"));
			if (m4) dialer_sel_si_was = method_setImplementation(m4, (IMP)mp_selected_sender_identity_fn);
			Method m5 = class_getInstanceMethod(c, sel_registerName("shouldHideDeleteButtonWhenEmpty"));
			if (m5) method_setImplementation(m5, (IMP)mp_hide_delete_no_fn);
			did_dialer = true;
			say("mp-ui: hooked DialerController (dial=%d multi=%d menu=%d sel=%d)",
			    dialer_dial_req_was != NULL, dialer_multi_sim_was != NULL,
			    dialer_enable_sim_was != NULL, dialer_sel_si_was != NULL);
		}
	}
	if (!did_keypad) {
		Class c = objc_getClass("MPKeypadViewController");
		if (c != Nil) {
			Method m = class_getInstanceMethod(c, sel_registerName("handleSelectedSenderIdentity:"));
			if (m) {
				keypad_handle_si_was = method_setImplementation(m, (IMP)mp_keypad_handle_si_fn);
				did_keypad = true;
				say("mp-ui: hooked -[MPKeypadViewController handleSelectedSenderIdentity:]");
			}
		}
	}
	if (!did_app) {
		Class c = objc_getClass("UIApplication");
		if (c != Nil) {
			Method m = class_getInstanceMethod(c, sel_registerName("openURL:options:completionHandler:"));
			if (m) {
				uiapp_open_url_was = method_setImplementation(m, (IMP)mp_open_url_fn);
				did_app = true;
				say("mp-ui: hooked -[UIApplication openURL:options:completionHandler:] (tel:)");
			}
		}
	}
}

static void
mp_hook_install(void)
{
	Class uc = objc_getClass("UIControl");
	if (uc != Nil && ui_send_action_was == NULL) {
		Method m = class_getInstanceMethod(uc, sel_registerName("sendAction:to:forEvent:"));
		if (m != NULL) {
			ui_send_action_was = method_setImplementation(m, (IMP)mp_send_action_fn);
			say("mp-hooks: hooked -[UIControl sendAction:to:forEvent:]");
		}
	}
	mp_ui_hooks_try();
	mp_mps_hooks_try();
}

static void
mp_sigabrt_handler(int sig, siginfo_t *info, void *uctx)
{
	(void)info;
	(void)uctx;
	void *frames[24];
	int n = backtrace(frames, 24);
	int fd = open("/dev/console", O_WRONLY | O_NONBLOCK);
	if (fd < 0) {
		fd = STDERR_FILENO;
	}
	char line[384];
	int len = snprintf(line, sizeof(line),
	    "hakios-calls: MobilePhone SIGABRT (%d frames) — symbolized stack:\n", n);
	if (len > 0) {
		(void)write(fd, line, (size_t)len);
	}
	for (int i = 0; i < n; i++) {
		Dl_info dl;
		bzero(&dl, sizeof(dl));
		if (dladdr(frames[i], &dl) && dl.dli_fname) {
			uintptr_t img_off = (uintptr_t)frames[i] - (uintptr_t)dl.dli_fbase;
			uintptr_t sym_off = dl.dli_saddr ? ((uintptr_t)frames[i] - (uintptr_t)dl.dli_saddr) : 0;
			len = snprintf(line, sizeof(line), "hakios-calls:   #%02d %p %s+0x%lx (%s+0x%lx)\n",
			    i, frames[i], dl.dli_fname, (unsigned long)img_off,
			    dl.dli_sname ? dl.dli_sname : "?", (unsigned long)sym_off);
		} else {
			len = snprintf(line, sizeof(line), "hakios-calls:   #%02d %p <unknown>\n", i, frames[i]);
		}
		if (len > 0) {
			(void)write(fd, line, (size_t)len);
		}
	}
	if (fd != STDERR_FILENO) {
		close(fd);
	}
	signal(sig, SIG_DFL);
	raise(sig);
}

static void
mp_uncaught_exception(NSException *e)
{
	say("MobilePhone UNCAUGHT EXCEPTION %s: %s",
	    e.name ? e.name.UTF8String : "?", e.reason ? e.reason.UTF8String : "?");
	NSArray<NSString *> *syms = e.callStackSymbols;
	for (NSUInteger i = 0; i < syms.count && i < 16; i++) {
		say("  exc #%lu: %s", (unsigned long)i, syms[i].UTF8String);
	}
}

static void
mp_install_abort_diag(void)
{
	struct sigaction sa;
	bzero(&sa, sizeof(sa));
	sa.sa_sigaction = mp_sigabrt_handler;
	sa.sa_flags = SA_SIGINFO | SA_RESETHAND;
	sigaction(SIGABRT, &sa, NULL);
	NSSetUncaughtExceptionHandler(mp_uncaught_exception);
}

__attribute__((constructor)) static void
calls_init(void)
{
	if (strcmp(getprogname(), "InCallService") == 0) {
		ics_init();
		return;
	}
	if (strcmp(getprogname(), "SpringBoard") == 0) {
		calls_tu_hook_try();
		_dyld_register_func_for_add_image(calls_image_added);
		say("SpringBoard loaded: TUCallCapabilities/TUDialRequest hooks active");
		return;
	}
	if (is_mps_guard_only_app()) {
		mp_install_abort_diag();
		mp_mps_hooks_try();
		spotlight_url_hooks_try();
		_dyld_register_func_for_add_image(calls_image_added);
		say("%s loaded: MPSKernel initWithDevice: guard + abort/exception symbolizer active", getprogname());
		return;
	}
	if (strcmp(getprogname(), "MobilePhone") == 0) {
		mp_install_abort_diag();
		calls_tu_hook_try();
		mp_hook_install();
		_dyld_register_func_for_add_image(calls_image_added);
		say("MobilePhone loaded: TUCallCapabilities/TUCallCenter/Dialer UI hooks + abort symbolizer active");
		return;
	}

	if (strcmp(getprogname(), "callservicesd") != 0) {
		return;
	}
	calls_ids_unblock_try();
	calls_tu_hook_try();
	queue = dispatch_queue_create("hakios.calls", DISPATCH_QUEUE_SERIAL);
	calls_manager_hook_try();
	_dyld_register_func_for_add_image(calls_image_added);
}
