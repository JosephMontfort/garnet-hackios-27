/* hakios_store_ui.h -- shared by hakios_get.m (Get button, its state) and hakios_account.m (account sheet, sign-in) */
#import <UIKit/UIKit.h>

__attribute__((visibility("hidden"))) void hakios_say(NSString *format, ...) NS_FORMAT_FUNCTION(1, 2);
__attribute__((visibility("hidden"))) id hakios_value(id object, NSString *key);
__attribute__((visibility("hidden"))) UIWindow *hakios_key_window(void);
__attribute__((visibility("hidden"))) UIViewController *hakios_top_controller(void);
__attribute__((visibility("hidden"))) void hakios_alert(NSString *title, NSString *message);
/* one request to installerd; LINE per answer line (its own thread), FINISHED(nil | why unreachable) on main */
__attribute__((visibility("hidden"))) void hakios_installer_talk(NSString *request, void (^line)(NSString *),
    void (^finished)(NSString *));

/* hakios_account.m */
__attribute__((visibility("hidden"))) void hakios_account_install(void);
__attribute__((visibility("hidden"))) void hakios_account_present_signin(void);
