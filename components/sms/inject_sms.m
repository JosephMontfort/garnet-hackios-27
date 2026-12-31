/*
 * libhakios-sms.dylib: text messages for the Messages app from the phone's own modem, built into the system (the kernel puts it
 * into imagent and MessagesBlastDoorService: etc/inject.conf). 2026-11-24, for iOS 27 (24A437): 16.5's tweak Enable SMS 2.0
 * (com.ioshyper.sms, work/tweaks-src/EnableSMS) ported -- its receiving, its one-to-one sending and its BlastDoor answer; its
 * log upload to the PC, its traces and its CommCenter path (dead without CommCenter) left out.
 *
 * The kernel (drivers/board/mpss.c, "text messages": the modem's QMI WMS) queues each SMS it receives on /dev/hakios-sms as
 * "R <unix time> <TPDU in hex>" and sends what is written there as "S <TPDU in hex>" (Raw Send, and the network's ack).
 *
 *  - receiving (imagent): /dev/hakios-sms read every 2 s; the GSM 03.40 SMS-DELIVER decoded (sender, time, GSM 7-bit / UCS-2,
 *    long messages put together); a CTMessage made as CommCenter would and passed through the SMS session's own converter
 *    (-[SMSServiceSession _convertCTMessageToDictionary:requiresUpload:]) to its dictionary, which the session takes as
 *    received: iOS 27's -_processReceivedDictionary:storageContext:receivedViaRelay:withCompletionBlock: (16.5's had no
 *    receivedViaRelay:). Messages stores it, threads it and notifies.
 *  - sending (imagent): -sendMessage:toChat:style: (and iOS 27's ...account: form) of the SMS session, for a one-to-one chat
 *    (style '-'): the message's text to the chat's number as SMS-SUBMIT part(s) through /dev/hakios-sms, then the session is
 *    told it went (-didSendMessage:forChat:style:). Group chats ('+') still go Apple's way (and fail without CommCenter).
 *  - MessagesBlastDoorService (the parser of received messages) stops itself when not sandboxed ("BlastDoor cannot run
 *    unsandboxed"), and this port sandboxes nothing: its sandbox_check on itself is answered yes (ElleKit's MSHookFunction).
 *
 * Lines on /dev/console: "hakios-sms: ...". Only with the modem in this boot (cell=1).
 */
#import <Foundation/Foundation.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <stdarg.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

@interface NSObject (HKSMSPrivate)
+ (id)sharedAccountController;
- (id)anySessionForServiceName:(NSString *)name;
@end

static void
say(const char *format, ...)
{
	static int said;
	char line[1000];
	int n = snprintf(line, sizeof(line), "hakios-sms: %s[%d]: ", getprogname(), getpid());
	va_list ap;

	if (said++ > 400) {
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

/* an object-returning getter of a private class, nil if it has none */
static id
get(id object, const char *name)
{
	SEL sel = sel_registerName(name);

	return [object respondsToSelector:sel] ? ((id (*)(id, SEL))objc_msgSend)(object, sel) : nil;
}

static id
sms_session(void)
{
	Class controller = objc_getClass("IMDAccountController");

	return controller ? [[controller sharedAccountController] anySessionForServiceName:@"SMS"] : nil;
}

/* ---- GSM 03.40 ---------------------------------------------------------------------------------------------------- */

static NSString *const gsm7_basic = @"@£$¥èéùìòÇ\nØø\rÅåΔ_ΦΓΛΩΠΨΣΘΞ\x1bÆæßÉ !\"#¤%&'()*+,-./0123456789:;<=>?"
    "¡ABCDEFGHIJKLMNOPQRSTUVWXYZÄÖÑÜ§¿abcdefghijklmnopqrstuvwxyzäöñüà";

static unichar
gsm7_ext(unsigned c)
{
	switch (c) {
	case 0x0a: return '\f';
	case 0x14: return '^';
	case 0x28: return '{';
	case 0x29: return '}';
	case 0x2f: return '\\';
	case 0x3c: return '[';
	case 0x3d: return '~';
	case 0x3e: return ']';
	case 0x40: return '|';
	case 0x65: return 0x20ac;      /* € */
	}
	return '?';
}

/* count septets from data, the first one skip_bits into it */
static NSString *
gsm7(const uint8_t *data, size_t size, unsigned count, unsigned skip_bits)
{
	NSMutableString *out = [NSMutableString string];
	BOOL escape = NO;

	for (unsigned i = 0; i < count; i++) {
		unsigned bit = skip_bits + 7 * i, byte = bit / 8, shift = bit % 8;
		unsigned v;

		if (byte >= size) {
			break;
		}
		v = data[byte] >> shift;
		if (shift > 1 && byte + 1 < size) {
			v |= (unsigned)data[byte + 1] << (8 - shift);
		}
		v &= 0x7f;
		if (escape) {
			unichar u = gsm7_ext(v);
			[out appendString:[NSString stringWithCharacters:&u length:1]];
			escape = NO;
		} else if (v == 0x1b) {
			escape = YES;
		} else if (v < gsm7_basic.length) {
			unichar u = [gsm7_basic characterAtIndex:v];
			[out appendString:[NSString stringWithCharacters:&u length:1]];
		}
	}
	return out;
}

static NSString *
semi_octets(const uint8_t *data, size_t bytes, unsigned digits)
{
	NSMutableString *s = [NSMutableString string];

	for (size_t i = 0; i < bytes && s.length < digits; i++) {
		unsigned lo = data[i] & 15, hi = data[i] >> 4;

		if (lo < 10) [s appendFormat:@"%u", lo];
		if (s.length < digits && hi < 10) [s appendFormat:@"%u", hi];
	}
	return s;
}

static unsigned
bcd(uint8_t b)
{
	return (b & 15) * 10 + (b >> 4);
}

@interface HKSMS : NSObject
@property (copy) NSString *sender, *text;
@property (strong) NSDate *date;
@property BOOL alphanumeric;
@property unsigned ref, part, parts;
@end
@implementation HKSMS
@end

static HKSMS *
decode(NSData *pdu_data)
{
	const uint8_t *p = pdu_data.bytes;
	size_t size = pdu_data.length, at = 0;
	HKSMS *m = [HKSMS new];

	if (size < 13) return nil;
	uint8_t first = p[at++];
	if ((first & 3) != 0) return nil;              /* SMS-DELIVER only */
	unsigned digits = p[at], ton = p[at + 1], bytes = (digits + 1) / 2;
	if (at + 2 + bytes > size) return nil;
	if (((ton >> 4) & 7) == 5) {
		m.sender = gsm7(p + at + 2, bytes, digits * 4 / 7, 0);
		m.alphanumeric = YES;
	} else {
		m.sender = [(((ton >> 4) & 7) == 1 ? @"+" : @"") stringByAppendingString:semi_octets(p + at + 2, bytes, digits)];
	}
	at += 2 + bytes;
	if (at + 2 + 7 + 1 > size) return nil;
	uint8_t dcs = p[at + 1];
	const uint8_t *ts = p + at + 2;
	{
		NSDateComponents *c = [NSDateComponents new];
		int quarters = (int)bcd(ts[6] & 0xf7);

		c.year = 2000 + bcd(ts[0]); c.month = bcd(ts[1]); c.day = bcd(ts[2]);
		c.hour = bcd(ts[3]); c.minute = bcd(ts[4]); c.second = bcd(ts[5]);
		c.timeZone = [NSTimeZone timeZoneForSecondsFromGMT:(ts[6] & 8 ? -1 : 1) * quarters * 15 * 60];
		m.date = [[NSCalendar calendarWithIdentifier:NSCalendarIdentifierGregorian] dateFromComponents:c] ?: [NSDate date];
	}
	at += 9;
	unsigned udl = p[at++];
	const uint8_t *ud = p + at;
	size_t ud_size = size - at;
	unsigned header = 0;
	if ((first & 0x40) && ud_size > 0) {
		header = ud[0] + 1u;
		for (unsigned i = 1; i + 1 < header && i + 1 < ud_size;) {
			unsigned iei = ud[i], n = ud[i + 1];

			if (iei == 0 && n == 3 && i + 4 < ud_size) {
				m.ref = ud[i + 2]; m.parts = ud[i + 3]; m.part = ud[i + 4];
			} else if (iei == 8 && n == 4 && i + 5 < ud_size) {
				m.ref = (unsigned)ud[i + 2] << 8 | ud[i + 3]; m.parts = ud[i + 4]; m.part = ud[i + 5];
			}
			i += 2 + n;
		}
	}
	unsigned alphabet = (dcs & 0xc0) == 0 || (dcs & 0xc0) == 0x40 ? (dcs >> 2) & 3 : ((dcs & 0xf0) == 0xf0 ? (dcs >> 2) & 1 : 0);
	if (alphabet == 0) {
		unsigned skip = header ? (header * 8 + 6) / 7 : 0;      /* septets the header takes */
		m.text = gsm7(ud, ud_size, udl > skip ? udl - skip : 0, skip * 7);
	} else if (alphabet == 2) {
		size_t end = MIN((size_t)udl, ud_size);
		m.text = end > header ? [[NSString alloc] initWithBytes:ud + header length:(end - header) & ~1u
		    encoding:NSUTF16BigEndianStringEncoding] : @"";
	} else {
		m.text = @"(data message)";
	}
	return m;
}

/* the parts of long messages, kept until all are there */
static NSMutableDictionary<NSString *, NSMutableDictionary<NSNumber *, HKSMS *> *> *pending;

static HKSMS *
assemble(HKSMS *m)
{
	if (m.parts <= 1) return m;
	NSString *key = [NSString stringWithFormat:@"%@/%u/%u", m.sender, m.ref, m.parts];
	NSMutableDictionary *have = pending[key] ?: (pending[key] = [NSMutableDictionary dictionary]);
	have[@(m.part)] = m;
	if (have.count < m.parts) return nil;
	NSMutableString *text = [NSMutableString string];
	for (unsigned i = 1; i <= m.parts; i++) {
		[text appendString:((HKSMS *)have[@(i)]).text ?: @""];
	}
	HKSMS *whole = have[@1] ?: m;
	whole.text = text;
	whole.parts = 1;
	[pending removeObjectForKey:key];
	return whole;
}

/* ---- receiving: to the SMS service ------------------------------------------------------------------------------- */

static unsigned next_id = 900000;

static void
deliver(HKSMS *m)
{
	id session = sms_session();
	Class ctmessage = objc_getClass("CTMessage"), ctnumber = objc_getClass("CTPhoneNumber");
	SEL convert = sel_registerName("_convertCTMessageToDictionary:requiresUpload:");
	SEL process27 = sel_registerName("_processReceivedDictionary:storageContext:receivedViaRelay:withCompletionBlock:");
	SEL process16 = sel_registerName("_processReceivedDictionary:storageContext:withCompletionBlock:");
	BOOL has27 = [session respondsToSelector:process27], has16 = [session respondsToSelector:process16];

	say("received from %s (%lu characters)", m.sender.UTF8String, (unsigned long)m.text.length);
	if (session == nil || ctmessage == Nil || ctnumber == Nil || !(has27 || has16) || ![session respondsToSelector:convert]) {
		say("NOT DELIVERED: session %s (%s), CTMessage %s, CTPhoneNumber %s, receive %s", session ? "there" : "MISSING",
		    session ? class_getName(object_getClass(session)) : "-", ctmessage ? "there" : "MISSING", ctnumber ? "there" : "MISSING",
		    has27 ? "27" : has16 ? "16" : "MISSING");
		return;
	}
	@try {
		NSString *country = [[NSLocale currentLocale] countryCode].lowercaseString;
		if (country.length != 2) {
			country = @"in";
		}
		id number = ((id (*)(id, SEL, id, id))objc_msgSend)(ctnumber, sel_registerName("phoneNumberWithDigits:countryCode:"), m.sender, country);
		id message = ((id (*)(id, SEL, id))objc_msgSend)([ctmessage alloc], sel_registerName("initWithDate:"), m.date);

		if (m.alphanumeric) {
			((void (*)(id, SEL, BOOL))objc_msgSend)(number, sel_registerName("setIsShortCode:"), YES);
		}
		((void (*)(id, SEL, id))objc_msgSend)(message, sel_registerName("setSender:"), number);
		((void (*)(id, SEL, id))objc_msgSend)(message, sel_registerName("addText:"), m.text);
		((void (*)(id, SEL, unsigned))objc_msgSend)(message, sel_registerName("setMessageId:"), next_id++);
		bool upload = false;
		NSDictionary *dictionary = ((id (*)(id, SEL, id, bool *))objc_msgSend)(session, convert, message, &upload);
		if (dictionary == nil) {
			say("NOT DELIVERED: the session made no dictionary of it");
			return;
		}
		unsigned handed = next_id - 1;
		void (^done)(void) = ^{ say("the SMS service is done with message %u", handed); };
		if (has27) {
			((void (*)(id, SEL, id, id, BOOL, id))objc_msgSend)(session, process27, dictionary, nil, NO, done);
		} else {
			((void (*)(id, SEL, id, id, id))objc_msgSend)(session, process16, dictionary, nil, done);
		}
		say("handed to %s as received", class_getName(object_getClass(session)));
	} @catch (NSException *e) {
		say("EXCEPTION %s: %s", e.name.UTF8String, e.reason.UTF8String);
	}
}

/* ---- sending: SMS-SUBMIT ----------------------------------------------------------------------------------------- */

/* the GSM 7-bit code of a character (basic table, or 0x1b + extension), -1 if it has none */
static int
gsm7_code(unichar u, BOOL *extended)
{
	static const unichar ext_chars[] = { '\f', '^', '{', '}', '\\', '[', '~', ']', '|', 0x20ac };
	static const unsigned ext_codes[] = { 0x0a, 0x14, 0x28, 0x29, 0x2f, 0x3c, 0x3d, 0x3e, 0x40, 0x65 };

	*extended = NO;
	for (unsigned i = 0; i < gsm7_basic.length; i++) {
		if ([gsm7_basic characterAtIndex:i] == u && i != 0x1b) return (int)i;
	}
	for (unsigned i = 0; i < sizeof(ext_chars) / sizeof(ext_chars[0]); i++) {
		if (ext_chars[i] == u) {
			*extended = YES;
			return (int)ext_codes[i];
		}
	}
	return -1;
}

/* septets (each 0..127) packed LSB first after `fill` bits of padding */
static NSData *
pack7(NSData *septets, unsigned fill)
{
	const uint8_t *s = septets.bytes;
	NSUInteger n = septets.length, bits = fill + 7 * n;
	NSMutableData *out = [NSMutableData dataWithLength:(bits + 7) / 8];
	uint8_t *o = out.mutableBytes;

	for (NSUInteger i = 0; i < n; i++) {
		NSUInteger bit = fill + 7 * i;

		o[bit / 8] |= (uint8_t)(s[i] << (bit % 8));
		if (bit % 8 > 1) {
			o[bit / 8 + 1] |= (uint8_t)(s[i] >> (8 - bit % 8));
		}
	}
	return out;
}

/*
 * the destination address field: digit count, type (0x91 international, 0x81 as dialled), semi-octets; nil if a text cannot be
 * sent to it (2026-11-25: a name, an e-mail address; its digits alone would be another number). Other marks are skipped.
 */
static NSData *
address_field(NSString *number)
{
	uint8_t digits[24];
	NSUInteger n = 0;
	BOOL international = NO;

	for (NSUInteger i = 0; i < number.length; i++) {
		unichar c = [number characterAtIndex:i];

		if (c == '+' && n == 0) {
			international = YES;
		} else if ((c >= '0' && c <= '9') || c == '*' || c == '#') {
			if (n == sizeof(digits)) return nil;
			digits[n++] = c == '*' ? 10 : c == '#' ? 11 : (uint8_t)(c - '0');
		} else if ((c | 32) >= 'a' && (c | 32) <= 'z') {
			return nil;
		} else if (c == '@' || c == ':' || c == ',' ||
		    (c > 127 && [[NSCharacterSet decimalDigitCharacterSet] characterIsMember:c])) {
			return nil;
		}
	}
	const uint8_t *from = digits;
	if (!international && n > 4 && digits[0] == 0 && digits[1] == 0) {
		international = YES;
		from += 2;
		n -= 2;
	}
	if (n < 3 || n > 20) return nil;
	NSMutableData *a = [NSMutableData data];
	uint8_t head[2] = { (uint8_t)n, international ? 0x91 : 0x81 };
	[a appendBytes:head length:2];
	for (NSUInteger i = 0; i < n; i += 2) {
		uint8_t b = (uint8_t)((i + 1 < n ? from[i + 1] : 15) << 4 | from[i]);
		[a appendBytes:&b length:1];
	}
	return a;
}

/* the SMS-SUBMIT TPDUs (hex) for a text to a number: one, or several parts with a concatenation header */
static NSArray<NSString *> *
encode_submit(NSString *to, NSString *text)
{
	static uint8_t reference;
	static BOOL seeded;
	NSMutableData *septets = [NSMutableData data];
	BOOL gsm = YES;

	for (NSUInteger i = 0; i < text.length && gsm; i++) {
		BOOL ext;
		int code = gsm7_code([text characterAtIndex:i], &ext);

		if (code < 0) {
			gsm = NO;
			break;
		}
		if (ext) {
			uint8_t esc = 0x1b;
			[septets appendBytes:&esc length:1];
		}
		uint8_t c = (uint8_t)code;
		[septets appendBytes:&c length:1];
	}
	NSData *ucs2 = gsm ? nil : [text dataUsingEncoding:NSUTF16BigEndianStringEncoding];
	NSUInteger single = gsm ? 160 : 140, per_part = gsm ? 153 : 134;      /* septets, or UCS-2 bytes */
	NSUInteger total = gsm ? septets.length : ucs2.length;
	NSUInteger starts[256], parts = 0;
	NSData *address = address_field(to);
	NSMutableArray *out = [NSMutableArray array];

	if (address == nil || total == 0) return out;
	for (NSUInteger at = 0; at < total; parts++) {
		NSUInteger size = MIN(total <= single ? single : per_part, total - at);

		if (parts == 255) return out;
		if (at + size < total && gsm && ((const uint8_t *)septets.bytes)[at + size - 1] == 0x1b) {
			size--;         /* (an escape stays with its character) */
		} else if (at + size < total && !gsm && (((const uint8_t *)ucs2.bytes)[at + size - 2] & 0xfc) == 0xd8) {
			size -= 2;      /* (so do the halves of an emoji) */
		}
		starts[parts] = at;
		at += size;
	}
	starts[parts] = total;
	if (!seeded) {
		reference = (uint8_t)arc4random();      /* (not 1 after every start: a phone may still hold parts of an older "1") */
		seeded = YES;
	}
	reference++;
	for (NSUInteger p = 0; p < parts; p++) {
		NSUInteger from = starts[p], size = starts[p + 1] - from;
		NSMutableData *pdu = [NSMutableData data];
		uint8_t first = parts > 1 ? 0x41 : 0x01, mr = 0, pid = 0, dcs = gsm ? 0x00 : 0x08;

		if (p + 1 == parts) first |= 0x20;      /* (2026-11-25) a delivery report asked for, of the last part */
		[pdu appendBytes:&first length:1];
		[pdu appendBytes:&mr length:1];
		[pdu appendData:address];
		[pdu appendBytes:&pid length:1];
		[pdu appendBytes:&dcs length:1];
		uint8_t udh[6] = { 5, 0, 3, reference, (uint8_t)parts, (uint8_t)(p + 1) };
		if (gsm) {
			NSData *chunk = [septets subdataWithRange:NSMakeRange(from, size)];
			uint8_t udl = (uint8_t)(size + (parts > 1 ? 7 : 0));
			[pdu appendBytes:&udl length:1];
			if (parts > 1) [pdu appendBytes:udh length:6];
			[pdu appendData:pack7(chunk, parts > 1 ? 1 : 0)];
		} else {
			uint8_t udl = (uint8_t)(size + (parts > 1 ? 6 : 0));
			[pdu appendBytes:&udl length:1];
			if (parts > 1) [pdu appendBytes:udh length:6];
			[pdu appendData:[ucs2 subdataWithRange:NSMakeRange(from, size)]];
		}
		NSMutableString *hex = [NSMutableString string];
		for (NSUInteger i = 0; i < pdu.length; i++) [hex appendFormat:@"%02x", ((const uint8_t *)pdu.bytes)[i]];
		[out addObject:hex];
	}
	return out;
}

/* the kernel's counts of what the network took / refused (kern.hakios.sms_sent, sms_send_failed) */
static uint32_t
sms_count(const char *name)
{
	uint32_t value = 0;
	size_t size = sizeof(value);

	return sysctlbyname(name, &value, &size, NULL, 0) == 0 ? value : 0;
}

/*
 * a text to one number: its SMS-SUBMIT parts, each written to the kernel and waited for (2026-11-25: all at once, the modem had
 * several in hand, and one lost part is a text the other phone never shows). YES if the network took every one. A refused one,
 * or no answer in 4 minutes (the modem gives up after ~70 s, the kernel then tries once more), ends it.
 */
static BOOL
send_parts(NSArray<NSString *> *pdus)
{
	int fd = open("/dev/hakios-sms", O_WRONLY);
	NSUInteger went = 0;
	const char *why = "";

	if (fd < 0) {
		say("SEND: /dev/hakios-sms: %s", strerror(errno));
		return NO;
	}
	for (NSString *hex in pdus) {
		uint32_t sent0 = sms_count("kern.hakios.sms_sent"), failed0 = sms_count("kern.hakios.sms_send_failed");
		NSString *line = [NSString stringWithFormat:@"S %@\n", hex];
		BOOL taken = NO;

		if (write(fd, line.UTF8String, strlen(line.UTF8String)) <= 0) {
			why = strerror(errno);
			break;
		}
		why = "no answer";
		for (int waited = 0; waited < 4 * 240; waited++) {
			if (sms_count("kern.hakios.sms_sent") != sent0) { taken = YES; break; }
			if (sms_count("kern.hakios.sms_send_failed") != failed0) { why = "refused, or no word from the network"; break; }
			usleep(250000);
		}
		if (!taken) break;
		went++;
	}
	close(fd);
	say("SEND: %lu of %lu part(s) taken%s%s", (unsigned long)went, (unsigned long)pdus.count, went == pdus.count ? "" : ": ",
	    went == pdus.count ? "" : why);
	return went > 0 && went == pdus.count;
}

/*
 * Delivery reports (2026-11-25): the message centre's word that a text reached the other phone. "The network took it" only
 * means the message centre has it; a green bubble without "Delivered" looks the same either way. All on the main queue.
 */
static NSMutableArray<NSDictionary *> *awaiting;        /* texts taken: ref, number, guid, session */
static NSMutableArray<NSDictionary *> *early;           /* reports read before their text was noted here */

static NSString *
number_tail(NSString *number)
{
	NSMutableString *digits = [NSMutableString string];

	for (NSUInteger i = 0; i < number.length; i++) {
		unichar c = [number characterAtIndex:i];
		if (c >= '0' && c <= '9') [digits appendFormat:@"%C", c];
	}
	return digits.length > 8 ? [digits substringFromIndex:digits.length - 8] : digits;
}

static BOOL
same_text(NSDictionary *a, NSDictionary *b)
{
	return [a[@"ref"] isEqual:b[@"ref"]] && [a[@"number"] isEqual:b[@"number"]];
}

static void
tell_report(NSDictionary *text, NSDictionary *report)
{
	unsigned status = [report[@"status"] unsignedIntValue];
	id session = text[@"session"];
	SEL receipt = sel_registerName("didReceiveMessageDeliveryReceiptForMessageID:date:");

	if (status >= 0x20 || ![session respondsToSelector:receipt]) {
		say("REPORT: reference %u, status %#x: %s", [report[@"ref"] unsignedIntValue], status, status < 0x20 ?
		    "delivered, but the session cannot be told" : status < 0x40 ? "not yet, the message centre keeps trying" : "NOT DELIVERED");
		return;
	}
	@try {
		BOOL ok = ((BOOL (*)(id, SEL, id, id))objc_msgSend)(session, receipt, text[@"guid"], [NSDate date]);

		say("REPORT: reference %u: DELIVERED to the other phone (the session was told: %s)", [report[@"ref"] unsignedIntValue],
		    ok ? "yes" : "no");
	} @catch (NSException *e) {
		say("REPORT: delivered, not told: %s", e.reason.UTF8String);
	}
}

/* a text the network took, noted for its report */
static void
note_sent(id session, id guid, NSString *to, uint32_t ref)
{
	if (guid == nil || session == nil) return;
	NSDictionary *text = @{ @"ref": @(ref & 0xff), @"number": number_tail(to), @"guid": guid, @"session": session };

	for (NSDictionary *report in early) {
		if (same_text(text, report)) {
			tell_report(text, report);
			if ([report[@"status"] unsignedIntValue] >= 0x20) break;
			[early removeObject:report];
			return;
		}
	}
	if (awaiting == nil) awaiting = [NSMutableArray array];
	if (awaiting.count >= 50) [awaiting removeObjectAtIndex:0];
	[awaiting addObject:text];
}

/* SMS-STATUS-REPORT (GSM 03.40 9.2.2.3): type, reference, the other number, two times, status; NO if it is none */
static BOOL
status_report(NSData *pdu)
{
	const uint8_t *p = pdu.bytes;
	size_t bytes;

	if (pdu.length < 19 || (p[0] & 3) != 2) return NO;
	bytes = (p[2] + 1u) / 2;
	if (4 + bytes + 14 >= pdu.length) return NO;
	NSDictionary *report = @{ @"ref": @(p[1]), @"number": number_tail(semi_octets(p + 4, bytes, p[2])),
		                  @"status": @(p[4 + bytes + 14]) };
	for (NSDictionary *text in awaiting) {
		if (same_text(text, report)) {
			tell_report(text, report);
			if (p[4 + bytes + 14] < 0x20) [awaiting removeObject:text];
			return YES;
		}
	}
	say("REPORT: reference %u, status %#x, for no text known here (yet)", p[1], p[4 + bytes + 14]);
	if (early == nil) early = [NSMutableArray array];
	if (early.count >= 20) [early removeObjectAtIndex:0];
	[early addObject:report];
	return YES;
}

/* the number a chat is with: iOS 16.5 passed its identifier (a string); an object's identifier otherwise */
static NSString *
chat_number(id chat)
{
	id v = [chat isKindOfClass:[NSString class]] ? chat : (get(chat, "chatIdentifier") ?: get(chat, "identifier"));
	return [v isKindOfClass:[NSString class]] ? [v componentsSeparatedByString:@";"].lastObject : nil;
}

static IMP orig_send3, orig_send4;

/* the session told (main queue): the message went, or "Not Delivered" */
static void
tell_session(id self, id message, id chat, unsigned char style, BOOL went)
{
	SEL did = sel_registerName("didSendMessage:forChat:style:"), set = sel_registerName("setErrorCode:");
	SEL error = sel_registerName("didReceiveError:forMessageID:forceError:");
	id guid = get(message, "guid");

	@try {
		if ([self respondsToSelector:did] && (went || [message respondsToSelector:set])) {
			/*
			 * (2026-11-24) didReceiveError:forMessageID:forceError: left the bubble's bar running on 27; Apple's own failures are
			 * the item with an error code, handed back as finished: "Not Delivered". (2026-11-25) And none when it went: "Try Again"
			 * can bring the item back with the old one, which didSendMessage would store with the "sent".
			 */
			if ([message respondsToSelector:set]) {
				((void (*)(id, SEL, unsigned int))objc_msgSend)(message, set, went ? 0 : 4);
			}
			((void (*)(id, SEL, id, id, unsigned char))objc_msgSend)(self, did, message, chat, style);
			say("SEND: %s", went ? "THE NETWORK TOOK IT -- the session was told it went" :
			    "FAILED -- the message got error 4 and was handed back (Not Delivered)");
		} else if (!went && guid != nil && [self respondsToSelector:error]) {
			((void (*)(id, SEL, unsigned int, id, BOOL))objc_msgSend)(self, error, 4, guid, YES);
			say("SEND: FAILED -- no setErrorCode: on %s: told by didReceiveError instead", object_getClassName(message));
		} else {
			say("SEND: %s, and the session could not be told", went ? "went" : "failed");
		}
	} @catch (NSException *e) {
		say("SEND: %s, not told: %s", went ? "went" : "failed", e.reason.UTF8String);
	}
}

/* YES if the message was taken care of here; NO to leave it to the service (whose own way is dead without CommCenter) */
static BOOL
our_send(id self, id message, id chat, unsigned char style)
{
	NSString *text = get(message, "plainBody");
	NSString *to = chat_number(chat);

	if (text == nil) {
		id body = get(message, "body");
		text = [body isKindOfClass:[NSAttributedString class]] ? [(NSAttributedString *)body string] : nil;
	}
	BOOL attachment = [text rangeOfString:@"\uFFFC"].location != NSNotFound;
	text = [text stringByReplacingOccurrencesOfString:@"\uFFFC" withString:@""];
	NSData *address = address_field(to);
	say("SEND (Messages) style %c, %lu characters%s, to %s (%u digits, type %#x)", style, (unsigned long)text.length,
	    attachment ? " and an attachment" : "", address ? "a number" : to.length ? "NO NUMBER" : "?",
	    address ? ((const uint8_t *)address.bytes)[0] : 0, address ? ((const uint8_t *)address.bytes)[1] : 0);
	if (text.length == 0 && !attachment) {
		return NO;
	}
	/*
	 * (2026-11-25) A group's, a picture (MMS) or one to an e-mail address cannot go as a text: "Not Delivered" at once. The service's
	 * own way leaves the bar running for ever; a picture went as a text with an empty box and looked sent.
	 */
	if (style != '-' || attachment || address == nil) {
		say("SEND: not possible as a text (%s)", style != '-' ? "a group" : attachment ? "an attachment" : "no number");
		dispatch_async(dispatch_get_main_queue(), ^{ tell_session(self, message, chat, style, NO); });
		return YES;
	}
	/* The session is told only once the network answered (send_parts). One text at a time, so the kernel's counts are its. */
	static dispatch_queue_t queue;
	static dispatch_once_t once;
	dispatch_once(&once, ^{ queue = dispatch_queue_create("hakios-sms.send", DISPATCH_QUEUE_SERIAL); });

	dispatch_async(queue, ^{
		BOOL went = send_parts(encode_submit(to, text));
		uint32_t ref = sms_count("kern.hakios.sms_reference");

		dispatch_async(dispatch_get_main_queue(), ^{
			tell_session(self, message, chat, style, went);
			if (went) note_sent(self, get(message, "guid"), to, ref);
		});
	});
	return YES;
}

static void
my_send3(id self, SEL cmd, id message, id chat, unsigned char style)
{
	if (!our_send(self, message, chat, style)) {
		((void (*)(id, SEL, id, id, unsigned char))orig_send3)(self, cmd, message, chat, style);
	}
}

static void
my_send4(id self, SEL cmd, id message, id chat, unsigned char style, id account)
{
	if (!our_send(self, message, chat, style)) {
		((void (*)(id, SEL, id, id, unsigned char, id))orig_send4)(self, cmd, message, chat, style, account);
	}
}

/* iOS 27 (2026-11-24): a green-bubble text never reached sendMessage:toChat:style:(account:) -- the daemon comes in
 * another way (IMDTelephonyServiceSession, new in 27, shared by SMS and RCS). Every other way in is taken as well;
 * the deeper steps are only traced, to see the path if none of these is used. */
static IMP orig_send_id4, orig_send_id5, orig_send_item, orig_process, orig_make_sender;

static void
my_send_id4(id self, SEL cmd, id message, id chatID, id identifier, unsigned char style)
{
	say("way in: sendMessage:toChatID:identifier:style:");
	if (!our_send(self, message, identifier ?: chatID, style)) {
		((void (*)(id, SEL, id, id, id, unsigned char))orig_send_id4)(self, cmd, message, chatID, identifier, style);
	}
}

static void
my_send_id5(id self, SEL cmd, id message, id chatID, id identifier, unsigned char style, id account)
{
	say("way in: sendMessage:toChatID:identifier:style:account:");
	if (!our_send(self, message, identifier ?: chatID, style)) {
		((void (*)(id, SEL, id, id, id, unsigned char, id))orig_send_id5)(self, cmd, message, chatID, identifier, style,
		                                                                  account);
	}
}

static void
my_send_item(id self, SEL cmd, id item, id forChat, id chat, unsigned char style)
{
	say("way in: sendMessageFromIMMessageItem:forChat:chat:style: (%s, %s)", forChat ? object_getClassName(forChat) : "nil",
	    chat ? object_getClassName(chat) : "nil");
	if (!our_send(self, item, chat_number(forChat) ? forChat : chat, style)) {
		((void (*)(id, SEL, id, id, id, unsigned char))orig_send_item)(self, cmd, item, forChat, chat, style);
	}
}

static void
my_process(id self, SEL cmd, id message, id chat, unsigned char style, BOOL watchdog, id block)
{
	say("traced: processMessageForSending:toChat:style:allowWatchdog:completionBlock: (%s, chat %s, style %c) -- NOT ours",
	    message ? object_getClassName(message) : "nil", chat ? object_getClassName(chat) : "nil", style);
	((void (*)(id, SEL, id, id, unsigned char, BOOL, id))orig_process)(self, cmd, message, chat, style, watchdog, block);
}

static id
my_make_sender(id self, SEL cmd, id item, id chat, unsigned char style, id recipients)
{
	id sender = ((id (*)(id, SEL, id, id, unsigned char, id))orig_make_sender)(self, cmd, item, chat, style, recipients);

	say("traced: makeSenderFor:forChat:chatStyle:recipients: -> %s -- NOT ours", sender ? object_getClassName(sender) : "nil");
	return sender;
}

/* a method of `cls` itself replaced (added first when it is only inherited: the base class stays as it is) */
static BOOL
replace(Class cls, const char *name, IMP mine, IMP *orig)
{
	SEL sel = sel_registerName(name);
	Method m = cls != Nil ? class_getInstanceMethod(cls, sel) : NULL;

	if (m == NULL) {
		return NO;
	}
	*orig = method_getImplementation(m);
	if (!class_addMethod(cls, sel, mine, method_getTypeEncoding(m))) {
		method_setImplementation(class_getInstanceMethod(cls, sel), mine);
	}
	return YES;
}

/* ---- /dev/hakios-sms --------------------------------------------------------------------------------------------- */

static int sms_fd = -1;
static NSMutableData *carry;

static void
poll_device(void)
{
	char buffer[4096];
	ssize_t n;

	if (sms_fd < 0) {
		static BOOL told;

		sms_fd = open("/dev/hakios-sms", O_RDONLY | O_NONBLOCK);
		if (sms_fd < 0) {
			if (!told) say("/dev/hakios-sms cannot be opened: %s", strerror(errno));
			told = YES;
			return;
		}
		say("/dev/hakios-sms open: texts are received");
	}
	while ((n = read(sms_fd, buffer, sizeof(buffer))) > 0) {
		[carry appendBytes:buffer length:(NSUInteger)n];
	}
	for (;;) {
		const char *bytes = carry.bytes;
		const char *nl = memchr(bytes, '\n', carry.length);
		if (nl == NULL) break;
		NSString *line = [[NSString alloc] initWithBytes:bytes length:(NSUInteger)(nl - bytes) encoding:NSASCIIStringEncoding];
		[carry replaceBytesInRange:NSMakeRange(0, (NSUInteger)(nl - bytes) + 1) withBytes:NULL length:0];
		NSArray *f = [line componentsSeparatedByString:@" "];
		if (f.count < 3 || ![f[0] isEqualToString:@"R"]) continue;
		NSString *hex = f[2];
		NSMutableData *pdu = [NSMutableData data];
		for (NSUInteger i = 0; i + 1 < hex.length; i += 2) {
			unsigned b = 0;
			sscanf([hex substringWithRange:NSMakeRange(i, 2)].UTF8String, "%2x", &b);
			uint8_t c = (uint8_t)b;
			[pdu appendBytes:&c length:1];
		}
		if (status_report(pdu)) continue;
		HKSMS *m = decode(pdu);
		if (m == nil) {
			say("a message that is not an SMS-DELIVER, or broken (%lu bytes)", (unsigned long)pdu.length);
			continue;
		}
		if ((m = assemble(m)) != nil) {
			deliver(m);
		}
	}
}

/* ---- MessagesBlastDoorService: "am I sandboxed?" ----------------------------------------------------------------- */

extern int sandbox_check(pid_t pid, const char *operation, int type, ...);

static int (*orig_sandbox_check)(pid_t, const char *, int, ...);

static int
my_sandbox_check(pid_t pid, const char *operation, int type, ...)
{
	if (operation == NULL && (pid == getpid() || pid == 0)) {
		return 1;
	}
	/* (a check of an operation has at most one argument after the type; variadic arguments are on the stack on arm64) */
	va_list ap;
	va_start(ap, type);
	void *argument = (type & 0xffff) != 0 ? va_arg(ap, void *) : NULL;
	va_end(ap);
	return (type & 0xffff) != 0 ? orig_sandbox_check(pid, operation, type, argument) : orig_sandbox_check(pid, operation, type);
}

static BOOL
modem_this_boot(void)
{
	char args[1024] = "";
	size_t size = sizeof(args) - 1;

	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0) {
		return NO;
	}
	if (strstr(args, "modem_sms_off") != NULL) {
		return NO;
	}
	return strstr(args, "modem=1") != NULL || strstr(args, "cell=1") != NULL;
}

/* ---- MobileSMS: "Shared with You" app icons ------------------------------------------------------------------------
 * 2026-11-24: Messages crashed at every launch: -[CKSyndicationSharedWithYouViewController collectionView:cellForItem...]
 * -> CKAppIconLinkView setUpViewsForApp: -> -[LPImage initWithData:MIMEType:] with nil data (an app icon this system does
 * not hand out) -> NSInvalidArgumentException "Trying to create an LPImage with nil data". A nil icon now becomes a
 * transparent 1x1 PNG (an empty tile), not an abort. */

static IMP orig_lpimage_init;

static id
our_lpimage_init(id self, SEL _cmd, NSData *data, NSString *mime, id properties)
{
	if (data == nil || data.length == 0) {
		static const unsigned char png[] = {
			0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d, 0x49, 0x48, 0x44, 0x52, 0x00, 0x00,
			0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x06, 0x00, 0x00, 0x00, 0x1f, 0x15, 0xc4, 0x89, 0x00, 0x00, 0x00,
			0x0b, 0x49, 0x44, 0x41, 0x54, 0x78, 0xda, 0x63, 0x60, 0x00, 0x02, 0x00, 0x00, 0x05, 0x00, 0x01, 0xe9, 0xfa,
			0xdc, 0xd8, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4e, 0x44, 0xae, 0x42, 0x60, 0x82,
		};
		static int told;

		if (told++ < 3) say("Messages: an image without data (an app icon) -> an empty tile");
		data = [NSData dataWithBytes:png length:sizeof(png)];
		mime = @"image/png";
	}
	return ((id (*)(id, SEL, NSData *, NSString *, id))orig_lpimage_init)(self, _cmd, data, mime, properties);
}

static void
messages_app(void)
{
	dlopen("/System/Library/Frameworks/LinkPresentation.framework/LinkPresentation", RTLD_NOW);
	Class cls = objc_getClass("LPImage");

	if (cls != Nil && class_getInstanceMethod(cls, sel_registerName("initWithData:MIMEType:properties:")) != NULL) {
		replace(cls, "initWithData:MIMEType:properties:", (IMP)our_lpimage_init, &orig_lpimage_init);
		say("Messages: app icons without data are drawn empty, not a crash");
	} else {
		say("Messages: no -[LPImage initWithData:MIMEType:properties:] here");
	}
}

static bool sms_ids_unblock_done;
static unsigned sms_ids_unblock_said;

static void
sms_ids_unblock_try(void)
{
	Class cls;
	SEL sel;
	Method method;
	const char *types;

	if (sms_ids_unblock_done) {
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
	sms_ids_unblock_done = true;
	void (^nonblocking)(id) = ^void (__unused id self) {
		if (sms_ids_unblock_said++ < 4) {
			say("ids-unblock: skipped blocking -[IDSDaemonController blockUntilConnected]");
		}
	};
	method_setImplementation(method, imp_implementationWithBlock(nonblocking));
	say("ids-unblock: hooked -[IDSDaemonController blockUntilConnected] (%s)", types);
}

static void
sms_image_added(__unused const struct mach_header *mh, __unused intptr_t slide)
{
	if (!sms_ids_unblock_done) {
		sms_ids_unblock_try();
	}
}

__attribute__((constructor))
static void
hakios_sms_init(void)
{
	static dispatch_source_t timer;

	if (strcmp(getprogname(), "MobileSMS") == 0) {
		sms_ids_unblock_try();
		_dyld_register_func_for_add_image(sms_image_added);
		messages_app();
		return;
	}
	if (!modem_this_boot()) {
		return;
	}
	/* iOS 27 adds UnknownSendersBlastDoorService (texts from senders not in the contacts, e.g. a sign-in code): the same
	 * check, else it traps in a loop and Messages hangs on it (watchdog 0x8badf00d, white screen). */
	if (strstr(getprogname(), "BlastDoorService") != NULL) {
		if (sandbox_check(getpid(), NULL, 0) == 1) {
			say("BlastDoor already sandboxed in kernel (sandbox_blastdoor=1)");
			return;
		}
		void *ellekit = dlopen("/var/jb/usr/lib/libellekit.dylib", RTLD_NOW);
		void (*hook)(void *, void *, void **) = ellekit ? (void (*)(void *, void *, void **))dlsym(ellekit, "MSHookFunction") : NULL;

		if (hook == NULL) {
			say("no ElleKit: BlastDoor will refuse to run unsandboxed, and received texts are lost");
			return;
		}
		hook((void *)sandbox_check, (void *)my_sandbox_check, (void **)&orig_sandbox_check);
		say("BlastDoor told it is sandboxed");
		return;
	}
	if (strcmp(getprogname(), "imagent") != 0) {
		return;
	}
	/* Prevent imagent main thread from deadlocking in -[IDSDaemonController blockUntilConnected] after Apple ID sign-in */
	sms_ids_unblock_try();
	_dyld_register_func_for_add_image(sms_image_added);
	pending = [NSMutableDictionary dictionary];
	carry = [NSMutableData data];
	timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
	dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC), 2 * NSEC_PER_SEC, NSEC_PER_SEC / 2);
	dispatch_source_set_event_handler(timer, ^{
		static BOOL hooked;
		static unsigned ticks;
		Class sms = objc_getClass("SMSServiceSession");

		/* (the SMS plug-in loads late: looked for during the first three minutes) */
		if (!hooked && sms != Nil && ticks++ < 90) {
			BOOL a = replace(sms, "sendMessage:toChat:style:", (IMP)my_send3, &orig_send3);
			BOOL b = replace(sms, "sendMessage:toChat:style:account:", (IMP)my_send4, &orig_send4);

			BOOL c = replace(sms, "sendMessage:toChatID:identifier:style:", (IMP)my_send_id4, &orig_send_id4);
			BOOL d = replace(sms, "sendMessage:toChatID:identifier:style:account:", (IMP)my_send_id5, &orig_send_id5);
			BOOL e = replace(sms, "sendMessageFromIMMessageItem:forChat:chat:style:", (IMP)my_send_item, &orig_send_item);
			BOOL f = replace(sms, "processMessageForSending:toChat:style:allowWatchdog:completionBlock:", (IMP)my_process,
			                 &orig_process);
			BOOL g = replace(sms, "makeSenderFor:forChat:chatStyle:recipients:", (IMP)my_make_sender, &orig_make_sender);

			hooked = a || b || c || d || e;
			say("sending through the kernel: sendMessage:toChat:style: %s, ...account: %s, toChatID:identifier: %s/%s, "
			    "FromIMMessageItem: %s; traced: processMessageForSending %s, makeSenderFor %s",
			    a ? "taken" : "-", b ? "taken" : "-", c ? "taken" : "-", d ? "taken" : "-", e ? "taken" : "-",
			    f ? "yes" : "-", g ? "yes" : "-");
		}
		poll_device();
	});
	dispatch_resume(timer);
	say("built in (libhakios-sms): texts from and to the modem");
}
