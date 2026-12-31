/*
 * The port's own texts in the phone's language: Chinese on a phone set to Chinese, English on any other.
 * HTEXT(@"取消", @"Cancel") for an NSString, HTEXTC("...", "...") for a C string.
 */
#ifndef HAKIOS_TEXT_H
#define HAKIOS_TEXT_H

#import <Foundation/Foundation.h>
#include <unistd.h>

static inline BOOL
hakios_text_chinese(void)
{
	static dispatch_once_t once;
	static BOOL chinese;

	dispatch_once(&once, ^{
		NSArray *languages = nil;

		if (geteuid() == 0) {   /* a daemon of root's has no language of its own: the user's */
			languages = [NSDictionary dictionaryWithContentsOfFile:
			    @"/var/mobile/Library/Preferences/.GlobalPreferences.plist"][@"AppleLanguages"];
		}
		if (![languages isKindOfClass:[NSArray class]] || languages.count == 0) {
			languages = NSLocale.preferredLanguages;
		}
		chinese = [[languages.firstObject description] hasPrefix:@"zh"];
	});
	return chinese;
}

#define HTEXT(zh, en)   (hakios_text_chinese() ? (zh) : (en))
#define HTEXTC(zh, en)  (hakios_text_chinese() ? (zh) : (en))

#endif
