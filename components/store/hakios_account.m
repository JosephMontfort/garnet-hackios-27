/*
 * hakios_account.m -- the App Store's account side, the owner's way (12-04, iOS 27.0, all163).
 *
 * - The round account button at the top right of every tab (Today, Games, Apps, Arcade, Search) is covered by
 *   the signed-in account's initials in a light blue circle (reference\Search.png); tapping it opens our account sheet.
 * - The account sheet is reference\Profile.png: name row, App Updates ... Personalized Recommendations, Add
 *   Money / Redeem Code / Send Gift Card, App Store Settings. Measured from the screenshot (points = px / 2).
 * - The name row opens the sign-in page (the owner's screenshot of Apple's "Apple Account Password" page,
 *   work\agents-1125\shot162c.png): an empty "Email or Phone Number" box above the password, both light.
 *   Continue signs the App Store TOOLS (ipatool, the account the IPAs come from) in through installerd's LOGIN
 *   (the password travels base64 over its socket only: never a command line, never the log).
 * The account shown is the tools' account (installerd ACCOUNT: "name X" + "done EMAIL" or "error needlogin").
 */
#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#import <objc/runtime.h>
#import "hakios_store_ui.h"

#define TAG_AVATAR 0x4b41

static NSString *const AccountChanged = @"HakiosAccountChanged";
static NSString *acct_name, *acct_email;
static BOOL acct_known;

static UIColor *
rgb(unsigned v)
{
	return [UIColor colorWithRed:((v >> 16) & 0xff) / 255.0 green:((v >> 8) & 0xff) / 255.0 blue:(v & 0xff) / 255.0 alpha:1];
}

static NSString *
initials(void)
{
	NSMutableString *s = [NSMutableString string];

	for (NSString *w in [acct_name componentsSeparatedByCharactersInSet:NSCharacterSet.whitespaceCharacterSet]) {
		if (w.length && s.length < 2) {
			[s appendString:[[w substringToIndex:1] uppercaseString]];
		}
	}
	if (s.length == 0 && acct_email.length) {
		[s appendString:[[acct_email substringToIndex:1] uppercaseString]];
	}
	return s.length ? s : nil;
}

static void
account_refresh(void)
{
	__block NSString *name = nil, *email = nil;

	hakios_installer_talk(@"ACCOUNT", ^(NSString *line) {
		if ([line hasPrefix:@"name "]) {
			name = [line substringFromIndex:5];
		} else if ([line hasPrefix:@"done "]) {
			email = [line substringFromIndex:5];
		}
	}, ^(NSString *unreachable) {
		if (unreachable != nil && acct_email != nil) {
			acct_known = NO;        /* (installerd not there: the remembered account stays shown) */
			return;
		}
		acct_name = email != nil ? name : nil;
		acct_email = email;
		acct_known = unreachable == nil;
		[NSUserDefaults.standardUserDefaults setObject:email forKey:@"HakiosAccountEmail"];
		[NSUserDefaults.standardUserDefaults setObject:email != nil ? name : nil forKey:@"HakiosAccountName"];
		hakios_say(@"account: %@", email != nil ? @"signed in" : @"not signed in");
		[NSNotificationCenter.defaultCenter postNotificationName:AccountChanged object:nil];
	});
}

/* ======================================================================== small drawn pieces */

/* the initials in a circle: light blue (the tabs' button) or grey (the sheet's name row) */
@interface HKAvatarView : UIView
@property (nonatomic) BOOL grey;
@end

@implementation HKAvatarView {
	CAGradientLayer *_fill;
	UILabel *_text;
	UIImageView *_person;
}

- (instancetype)initWithFrame:(CGRect)frame
{
	if ((self = [super initWithFrame:frame])) {
		self.userInteractionEnabled = NO;
		_fill = [CAGradientLayer layer];
		[self.layer addSublayer:_fill];
		_text = [[UILabel alloc] init];
		_text.textColor = UIColor.whiteColor;
		_text.textAlignment = NSTextAlignmentCenter;
		[self addSubview:_text];
		_person = [[UIImageView alloc] initWithImage:[UIImage systemImageNamed:@"person.fill"]];
		_person.tintColor = UIColor.whiteColor;
		_person.contentMode = UIViewContentModeScaleAspectFit;
		[self addSubview:_person];
		[NSNotificationCenter.defaultCenter addObserver:self selector:@selector(update) name:AccountChanged object:nil];
		[self update];
	}
	return self;
}

- (void)dealloc
{
	[NSNotificationCenter.defaultCenter removeObserver:self];
}

- (void)setGrey:(BOOL)grey
{
	_grey = grey;
	[self update];
}

- (void)update
{
	NSString *i = initials();

	/* Search.png: #C4D5E6 at the top to #9CB9D4 at the bottom; Profile.png: #A0A3AB to #858992 */
	_fill.colors = _grey ? @[ (id)rgb(0xA3A6AE).CGColor, (id)rgb(0x84888F).CGColor ]
	    : @[ (id)rgb(0xC6D7E8).CGColor, (id)rgb(0x9BB8D3).CGColor ];
	_text.text = i;
	_text.hidden = i == nil;
	_person.hidden = i != nil;
	[self setNeedsLayout];
}

- (void)layoutSubviews
{
	[super layoutSubviews];
	CGFloat d = MIN(self.bounds.size.width, self.bounds.size.height);
	CGRect c = CGRectMake((self.bounds.size.width - d) / 2, (self.bounds.size.height - d) / 2, d, d);

	[CATransaction begin];
	[CATransaction setDisableActions:YES];
	_fill.frame = c;
	_fill.cornerRadius = d / 2;
	[CATransaction commit];
	/* the initials: 19 pt semibold in a 44 pt circle (Search.png), 24 pt in the sheet's 55 pt one */
	_text.font = [UIFont systemFontOfSize:round(d * 0.435) weight:UIFontWeightSemibold];
	_text.frame = c;
	_person.frame = CGRectInset(c, d * 0.26, d * 0.26);
}
@end

/* the dotted ring round the Apple logo: COLOURFUL (the sheet's title, 28 pt) or blue (the sign-in page, 78 pt) */
@interface HKAppleRing : UIView
- (instancetype)initWithSize:(CGFloat)size colourful:(BOOL)colourful;
@end

@implementation HKAppleRing

- (instancetype)initWithSize:(CGFloat)size colourful:(BOOL)colourful
{
	if ((self = [super initWithFrame:CGRectMake(0, 0, size, size)])) {
		CGFloat c = size / 2;
		int n = 22;

		self.userInteractionEnabled = NO;
		for (int ring = 0; ring < 2; ring++) {
			CGFloat r = size * (ring == 0 ? 0.45 : 0.36);

			for (int k = 0; k < n; k++) {
				CGFloat t = (k + (ring ? 0.5 : 0)) * 2 * M_PI / n - M_PI / 2;
				CGFloat d = size * (ring == 0 ? (k % 2 ? 0.060 : 0.080) : (k % 2 ? 0.045 : 0.058));
				CALayer *dot = [CALayer layer];
				UIColor *col = colourful
				    ? [UIColor colorWithHue:fmod((k / (CGFloat)n) + 0.55, 1.0) saturation:0.65 brightness:0.95 alpha:1]
				    : [rgb(ring == 0 ? 0x9AD0FF : 0x82C2FF) colorWithAlphaComponent:(k % 3 == 0 ? 0.7 : 1.0)];

				dot.frame = CGRectMake(c + r * cos(t) - d / 2, c + r * sin(t) - d / 2, d, d);
				dot.cornerRadius = d / 2;
				dot.backgroundColor = col.CGColor;
				[self.layer addSublayer:dot];
			}
		}
		UIImageSymbolConfiguration *cfg = [UIImageSymbolConfiguration configurationWithPointSize:size * (colourful ? 0.40 : 0.30)
		    weight:UIImageSymbolWeightRegular];
		UIImageView *logo = [[UIImageView alloc] initWithImage:[UIImage systemImageNamed:@"apple.logo" withConfiguration:cfg]];

		logo.tintColor = colourful ? UIColor.blackColor : rgb(0x2A9BFF);
		[logo sizeToFit];
		logo.center = CGPointMake(c, c - size * 0.02);
		[self addSubview:logo];
	}
	return self;
}
@end

/* a round 44-45 pt button with a symbol (the sheet's close and back buttons) */
static UIButton *
round_button(NSString *symbol, CGFloat size)
{
	UIButton *b = [UIButton buttonWithType:UIButtonTypeSystem];
	UIImageSymbolConfiguration *cfg = [UIImageSymbolConfiguration configurationWithPointSize:17 weight:UIImageSymbolWeightMedium];

	b.frame = CGRectMake(0, 0, size, size);
	b.backgroundColor = UIColor.whiteColor;
	b.layer.cornerRadius = size / 2;
	b.layer.borderWidth = 0.5;
	b.layer.borderColor = rgb(0xE2E2E6).CGColor;
	b.layer.shadowColor = UIColor.blackColor.CGColor;
	b.layer.shadowOpacity = 0.08;
	b.layer.shadowRadius = 6;
	b.layer.shadowOffset = CGSizeMake(0, 2);
	b.tintColor = UIColor.blackColor;
	[b setImage:[UIImage systemImageNamed:symbol withConfiguration:cfg] forState:UIControlStateNormal];
	return b;
}

static UIImageView *
chevron(void)
{
	UIImageSymbolConfiguration *cfg = [UIImageSymbolConfiguration configurationWithPointSize:14 weight:UIImageSymbolWeightSemibold];
	UIImageView *v = [[UIImageView alloc] initWithImage:[UIImage systemImageNamed:@"chevron.right" withConfiguration:cfg]];

	v.tintColor = rgb(0xC4C4C7);
	[v sizeToFit];
	return v;
}

/* a white rounded card that highlights while pressed */
@interface HKCard : UIControl
@end

@implementation HKCard
- (instancetype)initWithFrame:(CGRect)frame
{
	if ((self = [super initWithFrame:frame])) {
		self.backgroundColor = UIColor.whiteColor;
		self.layer.cornerRadius = 26;
		self.layer.cornerCurve = kCACornerCurveContinuous;
		self.clipsToBounds = YES;
	}
	return self;
}

- (void)setHighlighted:(BOOL)highlighted
{
	[super setHighlighted:highlighted];
	self.backgroundColor = highlighted ? rgb(0xE5E5EA) : UIColor.whiteColor;
}
@end

/* the "Redeem Code" glyph: an Apple logo in a rounded card outline (no such SF Symbol) */
static UIImage *
redeem_image(void)
{
	UIGraphicsImageRenderer *r = [[UIGraphicsImageRenderer alloc] initWithSize:CGSizeMake(19, 14)];

	return [[r imageWithActions:^(UIGraphicsImageRendererContext *ctx) {
		UIBezierPath *p = [UIBezierPath bezierPathWithRoundedRect:CGRectMake(1, 1, 17, 12) cornerRadius:2.5];
		UIImageSymbolConfiguration *cfg = [UIImageSymbolConfiguration configurationWithPointSize:7.5 weight:UIImageSymbolWeightBold];
		UIImage *logo = [[UIImage systemImageNamed:@"apple.logo" withConfiguration:cfg]
		    imageWithTintColor:UIColor.blackColor renderingMode:UIImageRenderingModeAlwaysOriginal];

		p.lineWidth = 1.8;
		[UIColor.blackColor setStroke];
		[p stroke];
		[logo drawInRect:CGRectMake(9.5 - logo.size.width / 2, 7 - logo.size.height / 2, logo.size.width, logo.size.height)];
	}] imageWithRenderingMode:UIImageRenderingModeAlwaysTemplate];
}

/* ======================================================================== the sign-in page */

@interface HKSignInController : UIViewController <UITextFieldDelegate>
@end

@implementation HKSignInController {
	UIScrollView *_scroll;
	UIButton *_back;
	HKAppleRing *_ring;
	UILabel *_title, *_subtitle;
	UIView *_fields, *_line;
	UITextField *_email, *_password, *_code;
	UIButton *_forgot, *_continue;
	UIActivityIndicatorView *_spin;
	BOOL _asksCode, _busy;
	NSString *_keptEmail, *_keptPassword;
}

- (UITextField *)field:(NSString *)placeholder
{
	UITextField *f = [[UITextField alloc] init];

	f.font = [UIFont systemFontOfSize:17];
	f.textColor = UIColor.labelColor;
	f.attributedPlaceholder = [[NSAttributedString alloc] initWithString:placeholder
	    attributes:@{ NSForegroundColorAttributeName: rgb(0xA5A5AA) }];
	f.autocorrectionType = UITextAutocorrectionTypeNo;
	f.autocapitalizationType = UITextAutocapitalizationTypeNone;
	f.delegate = self;
	return f;
}

- (void)viewDidLoad
{
	[super viewDidLoad];
	self.view.backgroundColor = UIColor.whiteColor;
	_scroll = [[UIScrollView alloc] init];
	_scroll.alwaysBounceVertical = YES;
	_scroll.keyboardDismissMode = UIScrollViewKeyboardDismissModeInteractive;
	[self.view addSubview:_scroll];

	_back = round_button(@"chevron.left", 44);
	[_back addTarget:self action:@selector(goBack) forControlEvents:UIControlEventTouchUpInside];
	_ring = [[HKAppleRing alloc] initWithSize:78 colourful:NO];
	_title = [[UILabel alloc] init];
	_title.font = [UIFont systemFontOfSize:22 weight:UIFontWeightBold];
	_title.textColor = UIColor.labelColor;
	_subtitle = [[UILabel alloc] init];
	_subtitle.font = [UIFont systemFontOfSize:22];
	_subtitle.textColor = rgb(0x8A8A8E);
	_subtitle.numberOfLines = 0;

	/* the two boxes, both light (#F2F2F7) as the owner asked; a hairline between them */
	_fields = [[UIView alloc] init];
	_fields.backgroundColor = rgb(0xF2F2F7);
	_fields.layer.cornerRadius = 12;
	_fields.layer.cornerCurve = kCACornerCurveContinuous;
	_fields.clipsToBounds = YES;
	_email = [self field:@"Email or Phone Number"];
	_email.keyboardType = UIKeyboardTypeEmailAddress;
	_email.textContentType = UITextContentTypeUsername;
	_email.returnKeyType = UIReturnKeyNext;
	_password = [self field:@"Password"];
	_password.secureTextEntry = YES;
	_password.textContentType = UITextContentTypePassword;
	_password.returnKeyType = UIReturnKeyGo;
	_code = [self field:@"Verification Code"];
	_code.keyboardType = UIKeyboardTypeNumberPad;
	_code.textContentType = UITextContentTypeOneTimeCode;
	_code.hidden = YES;
	_line = [[UIView alloc] init];
	_line.backgroundColor = rgb(0xDCDCE1);
	for (UIView *v in @[ _email, _password, _code, _line ]) {
		[_fields addSubview:v];
	}

	_forgot = [UIButton buttonWithType:UIButtonTypeSystem];
	_forgot.titleLabel.font = [UIFont systemFontOfSize:17];
	_forgot.tintColor = rgb(0x0088FE);
	[_forgot setTitle:@"Forgot Password" forState:UIControlStateNormal];
	[_forgot addTarget:self action:@selector(forgot) forControlEvents:UIControlEventTouchUpInside];

	_continue = [UIButton buttonWithType:UIButtonTypeCustom];
	_continue.backgroundColor = rgb(0x0088FE);
	_continue.titleLabel.font = [UIFont systemFontOfSize:17 weight:UIFontWeightSemibold];
	[_continue setTitleColor:UIColor.whiteColor forState:UIControlStateNormal];
	[_continue setTitleColor:[UIColor colorWithWhite:1 alpha:0.6] forState:UIControlStateHighlighted];
	[_continue setTitle:@"Continue" forState:UIControlStateNormal];
	[_continue addTarget:self action:@selector(go) forControlEvents:UIControlEventTouchUpInside];
	_spin = [[UIActivityIndicatorView alloc] initWithActivityIndicatorStyle:UIActivityIndicatorViewStyleMedium];
	_spin.color = UIColor.whiteColor;
	_spin.hidesWhenStopped = YES;
	[_continue addSubview:_spin];

	for (UIView *v in @[ _back, _ring, _title, _subtitle, _fields, _forgot, _continue ]) {
		[_scroll addSubview:v];
	}
	[self showTexts];
}

- (void)showTexts
{
	NSMutableParagraphStyle *ps = [[NSMutableParagraphStyle alloc] init];

	ps.lineSpacing = 1.25;
	_title.text = _asksCode ? @"Two-Factor Authentication" : @"Apple Account Password";
	_subtitle.attributedText = [[NSAttributedString alloc] initWithString:_asksCode
	    ? @"Enter the verification code sent to your other Apple devices."
	    : @"Enter your Apple Account password to continue." attributes:@{ NSParagraphStyleAttributeName: ps }];
	_email.hidden = _password.hidden = _asksCode;
	_line.hidden = _asksCode;
	_code.hidden = !_asksCode;
	_forgot.hidden = _asksCode;
	[self.view setNeedsLayout];
}

/*
 * Measured on the owner's screenshot (1200 px = 440 pt), from the sheet's top: back button 44 pt; ring 78 pt
 * centred 141 pt down; title (22 pt bold) cap top at 231; subtitle (22 pt, grey) cap top at 255.6; boxes
 * 38 pt from both sides, 334.8 pt down, 2 x 51.9 pt; "Forgot Password" centred at 470; Continue 504.6 pt down,
 * 53 pt high, a capsule.
 */
- (void)viewDidLayoutSubviews
{
	[super viewDidLayoutSubviews];
	CGFloat W = self.view.bounds.size.width, side = 38, w = W - 2 * side;
	UIFont *tf = _title.font;

	_scroll.frame = self.view.bounds;
	_back.center = CGPointMake(20 + 22, 40);
	_ring.center = CGPointMake(W / 2, 141);
	_title.frame = CGRectMake(side, 231 + tf.capHeight - tf.ascender, w, ceil(tf.lineHeight));
	CGSize ss = [_subtitle sizeThatFits:CGSizeMake(w, 400)];
	_subtitle.frame = CGRectMake(side, 255.6 + _subtitle.font.capHeight - _subtitle.font.ascender, w, ceil(ss.height));
	CGFloat shift = MAX(0, CGRectGetMaxY(_subtitle.frame) - 310.0);      /* a third subtitle line pushes the rest down */
	CGFloat row = 51.9, rows = _asksCode ? 1 : 2;

	_fields.frame = CGRectMake(side, 334.8 + shift, w, row * rows);
	_email.frame = CGRectMake(16, 0, w - 32, row);
	_password.frame = CGRectMake(16, row, w - 32, row);
	_code.frame = CGRectMake(16, 0, w - 32, row);
	_line.frame = CGRectMake(16, row - 0.25, w - 16, 0.5);
	CGFloat below = CGRectGetMaxY(_fields.frame) - (334.8 + shift + 2 * row);
	[_forgot sizeToFit];
	_forgot.frame = CGRectMake(side, 470 + shift + below - _forgot.bounds.size.height / 2, _forgot.bounds.size.width,
	    _forgot.bounds.size.height);
	_continue.frame = CGRectMake(side, 504.6 + shift + below, w, 53);
	_continue.layer.cornerRadius = 26.5;
	_spin.center = CGPointMake(w - 30, 26.5);
	_scroll.contentSize = CGSizeMake(W, CGRectGetMaxY(_continue.frame) + 40);
}

- (void)viewDidAppear:(BOOL)animated
{
	[super viewDidAppear:animated];
	[(_asksCode ? _code : _email) becomeFirstResponder];
}

- (void)goBack
{
	if (_asksCode) {
		_asksCode = NO;
		_code.text = @"";
		[self showTexts];
		return;
	}
	[self.navigationController popViewControllerAnimated:YES];
}

- (void)forgot
{
	[UIApplication.sharedApplication openURL:[NSURL URLWithString:@"https://iforgot.apple.com"] options:@{}
	    completionHandler:nil];
}

- (BOOL)textFieldShouldReturn:(UITextField *)f
{
	if (f == _email) {
		[_password becomeFirstResponder];
	} else {
		[self go];
	}
	return NO;
}

- (void)setBusy:(BOOL)busy
{
	_busy = busy;
	_continue.enabled = !busy;
	_continue.alpha = busy ? 0.75 : 1;
	if (busy) {
		[_spin startAnimating];
	} else {
		[_spin stopAnimating];
	}
}

- (void)go
{
	NSString *email = _asksCode ? _keptEmail : [_email.text stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet];
	NSString *password = _asksCode ? _keptPassword : _password.text;
	NSString *code = _asksCode ? [_code.text stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet] : @"";

	if (_busy) {
		return;
	}
	if (email.length == 0) {
		[_email becomeFirstResponder];
		return;
	}
	if (password.length == 0) {
		[_password becomeFirstResponder];
		return;
	}
	if (_asksCode && code.length == 0) {
		[_code becomeFirstResponder];
		return;
	}
	[self setBusy:YES];
	/* LOGIN BASE64("EMAIL\nPASSWORD\n[CODE]"): installerd hands it to ipatool on standard input */
	NSString *secret = [NSString stringWithFormat:@"%@\n%@\n%@", email, password, code];
	NSString *b64 = [[secret dataUsingEncoding:NSUTF8StringEncoding] base64EncodedStringWithOptions:0];
	__block NSString *answer = nil;
	__weak HKSignInController *me = self;

	secret = nil;
	hakios_installer_talk([@"LOGIN " stringByAppendingString:b64], ^(NSString *line) {
		if ([line hasPrefix:@"done"] || [line hasPrefix:@"need2fa"] || [line hasPrefix:@"error "]) {
			answer = line;
		}
	}, ^(NSString *unreachable) {
		[me finished:unreachable != nil ? [@"error " stringByAppendingString:unreachable] : answer email:email
		    password:password];
	});
}

- (void)finished:(NSString *)answer email:(NSString *)email password:(NSString *)password
{
	[self setBusy:NO];
	if ([answer hasPrefix:@"done"]) {
		hakios_say(@"account: signed in");
		_keptEmail = _keptPassword = nil;
		account_refresh();
		[self.view endEditing:YES];
		[self.navigationController popViewControllerAnimated:YES];
	} else if ([answer hasPrefix:@"need2fa"]) {
		_keptEmail = email;
		_keptPassword = password;
		_asksCode = YES;
		[self showTexts];
		[_code becomeFirstResponder];
	} else {
		NSString *why = answer.length > 6 ? [answer substringFromIndex:6] : @"The installer gave no answer.";

		hakios_say(@"account: sign-in failed");
		hakios_alert(@"Couldn’t Sign In", why);
	}
}
@end

/* ======================================================================== the account sheet */

@interface HKProfileController : UIViewController
@end

@implementation HKProfileController {
	UIScrollView *_scroll;
	HKAppleRing *_ring;
	UILabel *_header, *_name, *_detail, *_settingsText;
	UIButton *_close;
	HKCard *_nameCard, *_list, *_settings;
	HKAvatarView *_avatar;
	UIImageView *_nameChevron, *_gear;
	NSMutableArray<UIView *> *_rowViews;
	NSMutableArray<HKCard *> *_buttons;
}

static NSArray<NSString *> *
list_rows(void)
{
	return @[ @"App Updates", @"Apps & Purchase History", @"Notifications", @"Ratings & Reviews",
	    @"Personalized Recommendations" ];
}

- (UILabel *)label:(CGFloat)size weight:(UIFontWeight)weight color:(UIColor *)color
{
	UILabel *l = [[UILabel alloc] init];

	l.font = [UIFont systemFontOfSize:size weight:weight];
	l.textColor = color;
	return l;
}

- (void)viewDidLoad
{
	[super viewDidLoad];
	self.view.backgroundColor = rgb(0xF2F2F6);
	_scroll = [[UIScrollView alloc] init];
	_scroll.alwaysBounceVertical = YES;
	[self.view addSubview:_scroll];

	_ring = [[HKAppleRing alloc] initWithSize:28 colourful:YES];
	_header = [self label:17 weight:UIFontWeightMedium color:UIColor.labelColor];
	_header.text = @"Apple Account";
	_close = round_button(@"xmark", 45);
	[_close addTarget:self action:@selector(close) forControlEvents:UIControlEventTouchUpInside];

	_nameCard = [[HKCard alloc] init];
	[_nameCard addTarget:self action:@selector(openSignIn) forControlEvents:UIControlEventTouchUpInside];
	_avatar = [[HKAvatarView alloc] init];
	_avatar.grey = YES;
	_name = [self label:17 weight:UIFontWeightSemibold color:UIColor.labelColor];
	_detail = [self label:13 weight:UIFontWeightRegular color:rgb(0x8A8A8E)];
	_nameChevron = chevron();
	for (UIView *v in @[ _avatar, _name, _detail, _nameChevron ]) {
		v.userInteractionEnabled = NO;
		[_nameCard addSubview:v];
	}

	_list = [[HKCard alloc] init];
	_list.userInteractionEnabled = YES;
	_rowViews = [NSMutableArray array];
	for (NSUInteger i = 0; i < list_rows().count; i++) {
		HKCard *row = [[HKCard alloc] init];
		UILabel *t = [self label:17 weight:UIFontWeightRegular color:UIColor.labelColor];
		UIImageView *ch = chevron();

		row.layer.cornerRadius = 0;
		t.text = list_rows()[i];
		t.tag = 1;
		ch.tag = 2;
		[row addSubview:t];
		[row addSubview:ch];
		[_list addSubview:row];
		[_rowViews addObject:row];
		if (i + 1 < list_rows().count) {
			UIView *sep = [[UIView alloc] init];

			sep.backgroundColor = rgb(0xE5E5EA);
			sep.tag = 100 + (NSInteger)i;
			[_list addSubview:sep];
		}
	}

	_buttons = [NSMutableArray array];
	UIImageSymbolConfiguration *cfg = [UIImageSymbolConfiguration configurationWithPointSize:17 weight:UIImageSymbolWeightSemibold];
	NSArray *icons = @[ [UIImage systemImageNamed:@"dollarsign" withConfiguration:cfg], redeem_image(),
	    [UIImage systemImageNamed:@"giftcard" withConfiguration:cfg] ?: [UIImage systemImageNamed:@"gift" withConfiguration:cfg] ];
	NSArray *titles = @[ @"Add Money", @"Redeem Code", @"Send Gift Card" ];
	for (NSUInteger i = 0; i < 3; i++) {
		HKCard *b = [[HKCard alloc] init];
		UIImageView *icon = [[UIImageView alloc] initWithImage:icons[i]];
		UILabel *t = [self label:13 weight:UIFontWeightRegular color:UIColor.systemBlueColor];

		b.layer.cornerRadius = 29.5;
		icon.tintColor = UIColor.systemBlueColor;
		icon.contentMode = UIViewContentModeCenter;
		icon.tag = 1;
		t.text = titles[i];
		t.textAlignment = NSTextAlignmentCenter;
		t.tag = 2;
		[b addSubview:icon];
		[b addSubview:t];
		[_buttons addObject:b];
	}

	_settings = [[HKCard alloc] init];
	[_settings addTarget:self action:@selector(openSettings) forControlEvents:UIControlEventTouchUpInside];
	_gear = [[UIImageView alloc] initWithImage:[UIImage systemImageNamed:@"gear"
	    withConfiguration:[UIImageSymbolConfiguration configurationWithPointSize:22 weight:UIImageSymbolWeightRegular]]];
	_gear.tintColor = UIColor.systemBlueColor;
	_settingsText = [self label:17 weight:UIFontWeightRegular color:UIColor.systemBlueColor];
	_settingsText.text = @"App Store Settings";
	[_settings addSubview:_gear];
	[_settings addSubview:_settingsText];

	for (UIView *v in @[ _ring, _header, _close, _nameCard, _list, _buttons[0], _buttons[1], _buttons[2], _settings ]) {
		[_scroll addSubview:v];
	}
	[NSNotificationCenter.defaultCenter addObserver:self selector:@selector(showAccount) name:AccountChanged object:nil];
	[self showAccount];
	account_refresh();
}

- (void)dealloc
{
	[NSNotificationCenter.defaultCenter removeObserver:self];
}

- (void)viewWillAppear:(BOOL)animated
{
	[super viewWillAppear:animated];
	[self.navigationController setNavigationBarHidden:YES animated:animated];
}

- (void)showAccount
{
	if (acct_email != nil) {
		_name.text = acct_name.length ? acct_name : acct_email;
		_detail.text = @"Account info, payments and settings";
	} else {
		_name.text = @"Sign In";
		_detail.text = acct_known ? @"Sign in to get apps" : @"Account info, payments and settings";
	}
	[self.view setNeedsLayout];
}

/*
 * Profile.png (828 px = 414 pt), from the sheet's top: header centred 42 pt down (Apple ring 28 pt at 20,
 * "Apple Account" at 56.5; close button 45 pt, centred 42.5 pt from the right); name card 109 pt down, 85 high
 * (avatar 55 pt, 20 pt in; name 17 pt semibold, the line under it 13 pt grey); list 229 pt down, 5 rows of 52
 * (text 20 pt in, hairlines 20 pt in on both sides); the three buttons 528 pt down, 59 high, 8.5 pt apart;
 * App Store Settings 626 pt down, 52 high (gear 20 pt in, text at 61). Cards 20 pt from both sides, corners 26.
 */
- (void)viewDidLayoutSubviews
{
	[super viewDidLayoutSubviews];
	CGFloat W = self.view.bounds.size.width, x = 20, w = W - 40;

	_scroll.frame = self.view.bounds;
	_ring.center = CGPointMake(20 + 14, 42);
	[_header sizeToFit];
	_header.frame = CGRectMake(56.5, 42 - _header.bounds.size.height / 2, _header.bounds.size.width, _header.bounds.size.height);
	_close.center = CGPointMake(W - 42.5, 42);

	_nameCard.frame = CGRectMake(x, 109, w, 85);
	_avatar.frame = CGRectMake(20, 15, 55, 55);
	CGFloat tx = 20 + 55 + 8.5, tw = w - tx - 40;
	_name.frame = CGRectMake(tx, 22.5, tw, 21);
	_detail.frame = CGRectMake(tx, 46, tw, 17);
	_nameChevron.center = CGPointMake(w - 26, 42.5);

	_list.frame = CGRectMake(x, 229, w, 52 * list_rows().count);
	for (NSUInteger i = 0; i < _rowViews.count; i++) {
		UIView *row = _rowViews[i];

		row.frame = CGRectMake(0, 52 * i, w, 52);
		[row viewWithTag:1].frame = CGRectMake(20, 0, w - 60, 52);
		[row viewWithTag:2].center = CGPointMake(w - 26, 26);
		[_list viewWithTag:100 + (NSInteger)i].frame = CGRectMake(20, 52 * (i + 1) - 0.25, w - 40, 0.5);
	}

	CGFloat bw = (w - 17) / 3;
	for (NSUInteger i = 0; i < 3; i++) {
		HKCard *b = _buttons[i];

		b.frame = CGRectMake(x + i * (bw + 8.5), 528, bw, 59);
		[b viewWithTag:1].frame = CGRectMake(0, 19.5 - 12, bw, 24);
		[b viewWithTag:2].frame = CGRectMake(4, 40.5 - 9, bw - 8, 18);
	}

	_settings.frame = CGRectMake(x, 626, w, 52);
	[_gear sizeToFit];
	_gear.center = CGPointMake(20 + 11.75, 26);
	_settingsText.frame = CGRectMake(61, 0, w - 80, 52);
	_scroll.contentSize = CGSizeMake(W, 626 + 52 + 40);
}

- (void)close
{
	[self.navigationController dismissViewControllerAnimated:YES completion:nil];
}

- (void)openSignIn
{
	[self.navigationController pushViewController:[[HKSignInController alloc] init] animated:YES];
}

- (void)openSettings
{
	[UIApplication.sharedApplication openURL:[NSURL URLWithString:@"App-prefs:STORE"] options:@{} completionHandler:nil];
}
@end

static void
present_sheet(BOOL signin)
{
	UIViewController *top = hakios_top_controller();
	UINavigationController *nav;

	if (top == nil) {
		return;
	}
	if ([top isKindOfClass:UINavigationController.class] &&
	    [((UINavigationController *)top).viewControllers.firstObject isKindOfClass:HKProfileController.class]) {
		nav = (UINavigationController *)top;         /* already open: just go to the sign-in page */
		if (signin && ![nav.topViewController isKindOfClass:HKSignInController.class]) {
			[nav pushViewController:[[HKSignInController alloc] init] animated:YES];
		}
		return;
	}
	nav = [[UINavigationController alloc] initWithRootViewController:[[HKProfileController alloc] init]];
	nav.navigationBarHidden = YES;
	nav.modalPresentationStyle = UIModalPresentationPageSheet;
	if (signin) {
		[nav pushViewController:[[HKSignInController alloc] init] animated:NO];
	}
	[top presentViewController:nav animated:YES completion:nil];
}

void
hakios_account_present_signin(void)
{
	dispatch_async(dispatch_get_main_queue(), ^{
		present_sheet(YES);
	});
}

/* ======================================================================== the account button on every tab */

@interface HKAvatarButton : UIControl
@end

@implementation HKAvatarButton
- (void)tapped
{
	present_sheet(NO);
}
@end

static int found_lines, dumps;
static NSHashTable *covered;
static void cover_view(UIView *v);

/* where the button can be: 26-64 pt, at the top right */
static BOOL
in_corner(CGRect f, CGFloat W)
{
	return f.size.width >= 26 && f.size.width <= 64 && f.size.height >= 26 && f.size.height <= 64 &&
	    CGRectGetMaxX(f) >= W - 110 && f.origin.y <= 220;
}

/*
 * Only views already in the corner are asked for their accessibility label: a163 asked every view on screen
 * every 0.8 s, and asking a SwiftUI host builds its whole accessibility tree -- the main thread hung at launch.
 */
static BOOL
looks_like_account(UIView *v, CGRect f, CGFloat W)
{
	NSString *cls = NSStringFromClass(v.class);

	if (!in_corner(f, W)) {
		return NO;
	}
	if ([cls containsString:@"Account"] || [cls containsString:@"Avatar"]) {
		return YES;
	}
	NSString *label = v.accessibilityLabel ?: @"", *ident = v.accessibilityIdentifier ?: @"";

	return [label.lowercaseString containsString:@"account"] || [ident.lowercaseString containsString:@"account"];
}

static void
scan_view(UIView *v, UIWindow *w, CGFloat W, int depth, NSMutableArray *dump)
{
	if (v.hidden || v.alpha < 0.01 || depth > 40 || [v isKindOfClass:HKAvatarButton.class]) {
		return;
	}
	CGRect f = [v convertRect:v.bounds toView:w];

	if (f.origin.y > 260 && depth > 3) {
		return;                       /* below the large title: none of it is the button */
	}
	if (looks_like_account(v, f, W)) {
		if ([v viewWithTag:TAG_AVATAR] == nil) {
			cover_view(v);
			if (found_lines < 12) {
				found_lines++;
				hakios_say(@"account button covered: %@ label \"%@\" id \"%@\" at %.0f,%.0f %.0fx%.0f",
				    NSStringFromClass(v.class), v.accessibilityLabel ?: @"", v.accessibilityIdentifier ?: @"",
				    f.origin.x, f.origin.y, f.size.width, f.size.height);
			}
		} else {
			[v bringSubviewToFront:[v viewWithTag:TAG_AVATAR]];
		}
		return;
	}
	if (dump != nil && in_corner(f, W)) {
		[dump addObject:[NSString stringWithFormat:@"%@ \"%@\" %.0f,%.0f %.0fx%.0f", NSStringFromClass(v.class),
		    v.accessibilityLabel ?: @"", f.origin.x, f.origin.y, f.size.width, f.size.height]];
	}
	for (UIView *s in v.subviews) {
		scan_view(s, w, W, depth + 1, dump);
	}
}

/*
 * (12-07, owner: "the custom profile icon still takes a second instead of replacing the current button") Apple's button
 * (AppStore.AccountButton, a172 log) gets ours the moment it joins a window, before it is ever drawn: its -didMoveToWindow
 * is replaced. The 0.25 s scan drew Apple's for up to a few frames per tab, and the scan itself took up to 150 ms of the
 * main thread every time; it stays as a slow fallback (cover_view() is shared).
 */
static void
cover_view(UIView *v)
{
	if (v.window == nil || [v viewWithTag:TAG_AVATAR] != nil) {
		return;
	}
	HKAvatarButton *b = [[HKAvatarButton alloc] initWithFrame:v.bounds];
	HKAvatarView *a = [[HKAvatarView alloc] initWithFrame:b.bounds];

	b.tag = TAG_AVATAR;
	b.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
	a.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
	[b addSubview:a];
	[b addTarget:b action:@selector(tapped) forControlEvents:UIControlEventTouchUpInside];
	[v addSubview:b];
	[covered addObject:v];
}

static Class account_class;
static unsigned hooked_covers;
static void (*old_did_move_to_window)(id, SEL);

static void
new_did_move_to_window(UIView *self, SEL cmd)
{
	old_did_move_to_window(self, cmd);
	if (self.window != nil && [self viewWithTag:TAG_AVATAR] == nil) {
		cover_view(self);
		if (hooked_covers++ < 4) {
			hakios_say(@"account button covered as it appeared (%@)", NSStringFromClass(self.class));
		}
	}
}

static void
hook_account_class(void)
{
	account_class = objc_getClass("AppStore.AccountButton");
	if (account_class == Nil) {
		hakios_say(@"account button: no class AppStore.AccountButton, the scan alone");
		return;
	}
	/* (added to the class itself if it only inherits -didMoveToWindow, so UIView's is not replaced for every view) */
	Method m = class_getInstanceMethod(account_class, @selector(didMoveToWindow));
	IMP inherited = method_getImplementation(m);

	if (!class_addMethod(account_class, @selector(didMoveToWindow), (IMP)new_did_move_to_window, method_getTypeEncoding(m))) {
		old_did_move_to_window = (void (*)(id, SEL))method_setImplementation(class_getInstanceMethod(account_class,
		    @selector(didMoveToWindow)), (IMP)new_did_move_to_window);
	} else {
		old_did_move_to_window = (void (*)(id, SEL))inherited;
	}
	hakios_say(@"account button: AppStore.AccountButton hooked (ours as it appears)");
}

static void
scan_all(void)
{
	static int quiet;
	UIWindow *w = hakios_key_window();
	NSUInteger before = covered.count;
	NSMutableArray *dump = (dumps < 3 && quiet >= 6) ? [NSMutableArray array] : nil;

	if (w == nil) {
		return;
	}
	scan_view(w, w, w.bounds.size.width, 0, dump);
	if (covered.count > before) {
		quiet = 0;
	} else if (++quiet >= 6 && covered.count == 0 && dump != nil) {
		dumps++;
		hakios_say(@"account button not found; top-right views: %@", [dump componentsJoinedByString:@" | "]);
	}
}

void
hakios_account_install(void)
{
	covered = [NSHashTable weakObjectsHashTable];
	/*
	 * (a168: Apple's button showed for 1-2 s before ours) not 3 s after launch and once a second, but as soon as the
	 * main queue runs (after dyld's initializers: nothing here runs inside them) and 4 times a second, with the
	 * last known name at once (installerd's answer replaces it when it comes).
	 */
	dispatch_async(dispatch_get_main_queue(), ^{
		NSUserDefaults *d = NSUserDefaults.standardUserDefaults;
		static unsigned ticks;

		if (acct_email == nil && [d stringForKey:@"HakiosAccountEmail"].length) {
			acct_email = [d stringForKey:@"HakiosAccountEmail"];
			acct_name = [d stringForKey:@"HakiosAccountName"];
		}
		hook_account_class();
		scan_all();             /* (a button already on screen before the hook) */
		account_refresh();
		/* (12-07) the scan only as a fallback: every 2 s when the class is hooked (it took up to 150 ms of the main thread) */
		[NSTimer scheduledTimerWithTimeInterval:account_class != Nil ? 2.0 : 0.25 repeats:YES block:^(NSTimer *t) {
			CFAbsoluteTime t0 = CFAbsoluteTimeGetCurrent();
			static int slow;

			ticks++;
			scan_all();
			if (CFAbsoluteTimeGetCurrent() - t0 > 0.1 && slow < 5) {
				slow++;
				hakios_say(@"account button scan took %.0f ms", (CFAbsoluteTimeGetCurrent() - t0) * 1000);
			}
		}];
	});
}
