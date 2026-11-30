/*
 * Gives the status bar of the phone's own panel a visual provider class by name, through the default
 * UIKit reads for that: UIStatusBarVisualProviderClassName. In UIKitCore, __UIStatusBarGetVisualProviderClassForScreen
 * (0x1891a16b0) reads that default first for an embedded screen, takes the class it names when that class responds
 * to the selector the function checks (the Split providers do, through _UIStatusBarVisualProvider_Split's
 * visualProviderSubclassForScreen:visualProviderInfo:), and only otherwise matches the screen's width, scale, idiom
 * and corner radius. With no match it logs "No status bar visual provider for screen ... rdar://45025538".
 *
 * The defaults UIKit reads are those of [[NSUserDefaults alloc] initWithSuiteName:@"com.apple.UIKit"] (the
 * __UIKitUserDefaults singleton, 0x1891a6550; its block at 0x1891c989c). The same default is registered on that
 * suite and on the standard instance, so whichever one a process reads sees it. A user's own value still wins.
 *
 * Only on the klimt board (/chosen/darwin-board, as components/statusbar/inject_statusbar.c reads it), and only when
 * the class exists in the process. No UIKit call is made here: the constructor runs before UIApplicationMain.
 * Linked into SpringBoard (libhakios-sb.dylib) and into applications (libhakios-statusbar.dylib).
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <fcntl.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define HK_BOARD		"klimt"
#define HK_PROVIDER_CLASS	"_UIStatusBarVisualProvider_Split1284"	/* 1284 px = 428 pt; its superclass is _Split */
#define HK_DEFAULTS_KEY		"UIStatusBarVisualProviderClassName"
#define HK_UIKIT_SUITE		"com.apple.UIKit"

/* The board the loader named: /chosen/darwin-board, a string with its end (as inject_statusbar.c reads it). */
static int
board_is_klimt(void)
{
	io_registry_entry_t chosen = IORegistryEntryFromPath(MACH_PORT_NULL, "IODeviceTree:/chosen");
	int same = 0;

	if (chosen) {
		CFTypeRef board = IORegistryEntryCreateCFProperty(chosen, CFSTR("darwin-board"), kCFAllocatorDefault, 0);

		if (board && CFGetTypeID(board) == CFDataGetTypeID()) {
			CFIndex n = CFDataGetLength((CFDataRef)board);
			const UInt8 *p = CFDataGetBytePtr((CFDataRef)board);

			if (n > 0 && p[n - 1] == 0) n--;
			same = (size_t)n == strlen(HK_BOARD) && memcmp(p, HK_BOARD, (size_t)n) == 0;
		}
		if (board) CFRelease(board);
		IOObjectRelease(chosen);
	}
	return same;
}

static void
provider_say(const char *fmt, const char *arg)
{
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY);

	if (fd >= 0) {
		dprintf(fd, fmt, getprogname(), getpid(), arg);
		close(fd);
	}
}

/* [defaults registerDefaults: {HK_DEFAULTS_KEY: HK_PROVIDER_CLASS}] */
static void
register_provider(id defaults)
{
	id dict, value, key;

	if (defaults == nil) return;
	value = (id)CFSTR(HK_PROVIDER_CLASS);
	key = (id)CFSTR(HK_DEFAULTS_KEY);
	dict = ((id (*)(id, SEL, id, id))objc_msgSend)((id)objc_getClass("NSDictionary"),
	    sel_registerName("dictionaryWithObject:forKey:"), value, key);
	if (dict != nil) ((void (*)(id, SEL, id))objc_msgSend)(defaults, sel_registerName("registerDefaults:"), dict);
}

__attribute__((constructor))
static void
statusbar_provider_init(void)
{
	Class defaults_class = objc_getClass("NSUserDefaults");
	id standard, suite, name;

	/* (objc_getClass finds a class only once UIKit is loaded; a process without UIKit gets nothing) */
	if (defaults_class == NULL || objc_getClass("NSDictionary") == NULL) return;
	if (objc_getClass(HK_PROVIDER_CLASS) == NULL) return;
	if (!board_is_klimt()) return;

	standard = ((id (*)(id, SEL))objc_msgSend)((id)defaults_class, sel_registerName("standardUserDefaults"));
	register_provider(standard);

	/* UIKit's own instance: [[NSUserDefaults alloc] initWithSuiteName:@"com.apple.UIKit"] */
	name = (id)CFSTR(HK_UIKIT_SUITE);
	suite = ((id (*)(id, SEL))objc_msgSend)((id)defaults_class, sel_registerName("alloc"));
	suite = ((id (*)(id, SEL, id))objc_msgSend)(suite, sel_registerName("initWithSuiteName:"), name);
	register_provider(suite);

	provider_say("hakios: status bar of %s[%d]: visual provider %s (the default)\n", HK_PROVIDER_CLASS);
}
