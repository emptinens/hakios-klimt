/*
 * libhakios-iconagent.dylib, put into iconservicesagent and Settings (Preferences) by the kernel (etc/inject.conf): the
 * icons of Settings' rows that CoreUI leaves empty, drawn again. After ios-hyper's components/settings/iconagent.m
 * (24 November), without its probes.
 *
 * Settings' icons are "graphic icons" (an SF Symbol on a coloured tile). At Settings' size, 28x28@2, some come back whole
 * (Airplane Mode, General) and others not at all (Wi-Fi, Camera, Sounds, Privacy, Focus, Battery).
 * Lines on /dev/console: "hakios-iconagent: PROCESS ...".
 */
#import <Foundation/Foundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <string.h>
#include <unistd.h>

/* IconFoundation's IFImage initializer, declared for ARC */
@protocol HKIFImageInit
- (id)initWithCGImage:(CGImageRef)image scale:(CGFloat)scale;
@end

static void
say(const char *format, ...)
{
	static int said;
	char line[420];
	int n = snprintf(line, sizeof(line), "hakios-iconagent: %s ", getprogname());
	va_list ap;

	if (__atomic_fetch_add(&said, 1, __ATOMIC_RELAXED) > 40) {
		return;
	}
	va_start(ap, format);
	n += vsnprintf(line + n, sizeof(line) - (size_t)n, format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 2) n = sizeof(line) - 2;
	line[n++] = '\n';
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK);
	if (fd >= 0) {
		write(fd, line, (size_t)n);
		close(fd);
	}
}

static BOOL
replace(Class cls, SEL sel, IMP mine, IMP *orig, BOOL meta)
{
	Method m = cls == Nil ? NULL : meta ? class_getClassMethod(cls, sel) : class_getInstanceMethod(cls, sel);

	if (m == NULL) {
		return NO;
	}
	Class where = meta ? object_getClass(cls) : cls;
	*orig = method_getImplementation(m);
	if (!class_addMethod(where, sel, mine, method_getTypeEncoding(m))) {
		method_setImplementation(m, mine);
	}
	return YES;
}

static CGImageRef
cg_of(id image)
{
	if (image == nil) {
		return NULL;
	}
	if (CFGetTypeID((__bridge CFTypeRef)image) == CGImageGetTypeID()) {
		return (__bridge CGImageRef)image;
	}
	for (int i = 0; i < 2; i++) {
		SEL sel = sel_registerName(i == 0 ? "CGImage" : "cgImage");
		if ([image respondsToSelector:sel]) {
			return ((CGImageRef (*)(id, SEL))objc_msgSend)(image, sel);
		}
	}
	return NULL;
}

/* "WxH N%" for IMAGE: its pixel size and the share of its pixels that are not transparent; "nil"; "(class)" */
static NSString *
looks(id image)
{
	if (image == nil) {
		return @"nil";
	}
	CGImageRef cg = cg_of(image);
	if (cg == NULL) {
		return [NSString stringWithFormat:@"(%s, no picture)", object_getClassName(image)];
	}
	enum { S = 32 };
	uint8_t px[S * S * 4];
	memset(px, 0, sizeof(px));
	CGColorSpaceRef rgb = CGColorSpaceCreateDeviceRGB();
	CGContextRef c = CGBitmapContextCreate(px, S, S, 8, S * 4, rgb, kCGImageAlphaPremultipliedLast);
	CGColorSpaceRelease(rgb);
	if (c == NULL) {
		return @"(no context)";
	}
	CGContextDrawImage(c, CGRectMake(0, 0, S, S), cg);
	CGContextRelease(c);
	int seen = 0;
	for (int i = 0; i < S * S; i++) {
		seen += px[i * 4 + 3] >= 16;
	}
	return [NSString stringWithFormat:@"%zux%zu %d%%", CGImageGetWidth(cg), CGImageGetHeight(cg), seen * 100 / (S * S)];
}

static id
call_id(id object, const char *name)
{
	SEL sel = sel_registerName(name);
	return object != nil && [object respondsToSelector:sel] ? ((id (*)(id, SEL))objc_msgSend)(object, sel) : nil;
}

/* the current name of an SF Symbol that NAME is an old alias of (CoreGlyphs' name_aliases.strings), or nil */
static NSString *
current_name(NSString *name)
{
	static NSDictionary *aliases;
	static dispatch_once_t once;
	dispatch_once(&once, ^{
		aliases = [NSDictionary dictionaryWithContentsOfFile:
		    @"/System/Library/PrivateFrameworks/SFSymbols.framework/CoreGlyphs.bundle/name_aliases.strings"];
	});
	id to = name != nil ? aliases[name] : nil;
	return [to isKindOfClass:[NSString class]] ? to : nil;
}

/* the first colour of the array ANSWER of DESC (IFColor objects, -cgColor), or nil */
static CGColorRef
first_color(id desc, const char *answer, int index)
{
	id colors = call_id(desc, answer);
	if (![colors isKindOfClass:[NSArray class]] || (NSInteger)[colors count] <= index) {
		return NULL;
	}
	id color = colors[index];
	SEL sel = sel_registerName("cgColor");
	return [color respondsToSelector:sel] ? ((CGColorRef (*)(id, SEL))objc_msgSend)(color, sel) : NULL;
}

/*
 * A symbol's container recipe (CoreGlyphsPrivate.bundle/container_recipes.plist, what CoreUI sizes a symbol in its tile
 * by): symbols.NAME.shapes.rounded_rect.SIDE = { pointsize_to_shape_mul, symbol_weight, symbol_size, y_offset } for the
 * sides in its enclosure_sizes (14, 20, 26, 29): the point size is the tile's side / the multiplier. The side nearest the
 * tile's is taken; a symbol without a recipe gets 1.6, Regular, Medium.
 */
struct recipe {
	CGFloat mul, y_offset;
	NSInteger weight, scale;
};

static struct recipe
recipe_for(NSString *name, CGFloat side)
{
	static NSDictionary *symbols;
	static dispatch_once_t once;
	dispatch_once(&once, ^{
		NSDictionary *all = [NSDictionary dictionaryWithContentsOfFile:
		    @"/System/Library/PrivateFrameworks/SFSymbols.framework/CoreGlyphsPrivate.bundle/container_recipes.plist"];
		symbols = [all[@"symbols"] isKindOfClass:[NSDictionary class]] ? all[@"symbols"] : nil;
	});
	struct recipe r = { 1.6, 0, 4 /* regular */, 2 /* medium */ };
	NSDictionary *sym = name != nil ? symbols[name] : nil;
	if (sym == nil && current_name(name) != nil) {
		sym = symbols[current_name(name)];
	}
	NSDictionary *rect = [sym isKindOfClass:[NSDictionary class]] ? sym[@"shapes"][@"rounded_rect"] : nil;
	if (![rect isKindOfClass:[NSDictionary class]]) {
		return r;
	}
	NSDictionary *best = nil;
	CGFloat gap = 1e9;
	for (NSString *key in rect) {
		CGFloat k = key.doubleValue;
		if (k <= 0 || ![rect[key] isKindOfClass:[NSDictionary class]]) continue;
		if (fabs(k - side) < gap) {
			gap = fabs(k - side);
			best = rect[key];
		}
	}
	if (best == nil) {
		return r;
	}
	CGFloat mul = [best[@"pointsize_to_shape_mul"] doubleValue];
	if (mul > 0.5 && mul < 4) r.mul = mul;
	r.y_offset = [best[@"y_offset"] doubleValue];
	NSDictionary *weights = @{ @"Ultralight": @1, @"Thin": @2, @"Light": @3, @"Regular": @4, @"Medium": @5, @"Semibold": @6,
	    @"Bold": @7, @"Heavy": @8, @"Black": @9 };
	NSDictionary *scales = @{ @"Small": @1, @"Medium": @2, @"Large": @3 };
	if (weights[best[@"symbol_weight"]] != nil) r.weight = [weights[best[@"symbol_weight"]] integerValue];
	if (scales[best[@"symbol_size"]] != nil) r.scale = [scales[best[@"symbol_size"]] integerValue];
	return r;
}

/* ---- the fix, for -[ISGraphicSymbolResource imageForSize:scale:] answering nil ----
 * Its symbol made into a tile by CoreUI (-[CUINamedVectorGlyph graphicVariantWithOptions:], reached from -[IFSymbol
 * imageForGraphicSymbolDescriptor:] by the icon stack and the plain glyph alike) comes back nil here for some symbols at
 * Settings' size, 28x28@2 -- wifi, camera.fill, speaker.wave.3.fill, hand.raised.fill, moon.fill ... -- and always for
 * battery.100 (an old name, now battery.100percent); asked again at 40 points or under the current name from inside
 * the same request, nil the same (11-24: the request's own descriptor holds the size). So such an icon is drawn here:
 * the tile in its enclosure colour (two: a gradient from top to bottom), corners of 22.5 % of its side, and the symbol
 * in its symbol colour (white when none), drawn by UIKit (+[UIImage systemImageNamed:withConfiguration:], which
 * follows old names) at the size the container recipes give (side / ~1.6). Icons CoreUI draws are left as they are. */
static id
draw_tile(id self, CGSize size, CGFloat scale)
{
	static Class uiimage, uiconfig, uicolor;
	static dispatch_once_t once;
	dispatch_once(&once, ^{
		dlopen("/System/Library/Frameworks/UIKit.framework/UIKit", RTLD_NOW);
		uiimage = objc_getClass("UIImage");
		uiconfig = objc_getClass("UIImageSymbolConfiguration");
		uicolor = objc_getClass("UIColor");
	});
	NSString *name = call_id(self, "symbolName");
	id desc = call_id(self, "descriptor");
	size_t w = (size_t)(size.width * scale + 0.5), h = (size_t)(size.height * scale + 0.5);
	if (name == nil || w == 0 || h == 0 || uiimage == Nil || uiconfig == Nil || uicolor == Nil) {
		return nil;
	}
	CGColorSpaceRef rgb = CGColorSpaceCreateDeviceRGB();
	CGContextRef c = CGBitmapContextCreate(NULL, w, h, 8, 0, rgb, kCGImageAlphaPremultipliedLast);
	if (c == NULL) {
		CGColorSpaceRelease(rgb);
		return nil;
	}
	/* the tile */
	CGFloat side = MIN(w, h), r = side * 0.225;
	CGRect box = CGRectMake((w - side) / 2, (h - side) / 2, side, side);
	CGPathRef tile = CGPathCreateWithRoundedRect(box, r, r, NULL);
	CGColorRef top = first_color(desc, "resolvedEnclosureColors", 0);
	CGColorRef bottom = first_color(desc, "resolvedEnclosureColors", 1);
	CGContextSaveGState(c);
	CGContextAddPath(c, tile);
	CGContextClip(c);
	if (top != NULL && bottom != NULL) {
		CGColorRef pair[2] = { bottom, top };
		CFArrayRef colors = CFArrayCreate(NULL, (const void **)pair, 2, &kCFTypeArrayCallBacks);
		CGGradientRef g = CGGradientCreateWithColors(rgb, colors, NULL);
		CGContextDrawLinearGradient(c, g, CGPointMake(0, box.origin.y), CGPointMake(0, CGRectGetMaxY(box)), 0);
		CGGradientRelease(g);
		CFRelease(colors);
	} else if (top != NULL) {
		CGContextSetFillColorWithColor(c, top);
		CGContextFillRect(c, box);
	} else {
		CGContextSetRGBFillColor(c, 0.56, 0.56, 0.58, 1);
		CGContextFillRect(c, box);
	}
	CGContextRestoreGState(c);
	CGPathRelease(tile);
	/* the symbol, by UIKit, in points with the origin top left, at the size, weight and offset of its container recipe
	 * (11-24: one size for all, side / 1.6 medium, made some symbols too big and others too small -- the user) */
	struct recipe rc = recipe_for(name, size.width);
	CGFloat points = size.width / rc.mul;
	id config = ((id (*)(id, SEL, CGFloat, NSInteger, NSInteger))objc_msgSend)(uiconfig,
	    sel_registerName("configurationWithPointSize:weight:scale:"), points, rc.weight, rc.scale);
	id symbol = nil;
	/* public symbols, then Apple's private ones (_systemImageNamed:: bluetooth's is one of those), each also under its
	 * current name where NAME is an old one */
	const char *lookups[] = { "systemImageNamed:withConfiguration:", "_systemImageNamed:withConfiguration:" };
	for (int i = 0; i < 2 && symbol == nil; i++) {
		SEL sel = sel_registerName(lookups[i]);
		if (![uiimage respondsToSelector:sel]) continue;
		symbol = ((id (*)(id, SEL, id, id))objc_msgSend)(uiimage, sel, name, config);
		if (symbol == nil && current_name(name) != nil) {
			symbol = ((id (*)(id, SEL, id, id))objc_msgSend)(uiimage, sel, current_name(name), config);
		}
	}
	CGColorRef ink = first_color(desc, "resolvedSymbolColors", 0);
	id tint = ink != NULL ? ((id (*)(id, SEL, CGColorRef))objc_msgSend)(uicolor, sel_registerName("colorWithCGColor:"), ink)
	                      : ((id (*)(id, SEL))objc_msgSend)(uicolor, sel_registerName("whiteColor"));
	if (symbol != nil) {
		symbol = ((id (*)(id, SEL, id, NSInteger))objc_msgSend)(symbol, sel_registerName("imageWithTintColor:renderingMode:"),
		    tint, 1 /* always original */);
		CGSize s = ((CGSize (*)(id, SEL))objc_msgSend)(symbol, sel_registerName("size"));
		CGContextSaveGState(c);
		CGContextTranslateCTM(c, 0, h);
		CGContextScaleCTM(c, scale, -scale);
		void (*push)(CGContextRef) = (void (*)(CGContextRef))dlsym(RTLD_DEFAULT, "UIGraphicsPushContext");
		void (*pop)(void) = (void (*)(void))dlsym(RTLD_DEFAULT, "UIGraphicsPopContext");
		if (push != NULL && pop != NULL) {
			push(c);
			CGRect at = CGRectMake((size.width - s.width) / 2, (size.height - s.height) / 2 - rc.y_offset * size.height,
			    s.width, s.height);
			((void (*)(id, SEL, CGRect))objc_msgSend)(symbol, sel_registerName("drawInRect:"), at);
			pop();
		}
		CGContextRestoreGState(c);
	}
	CGImageRef cg = CGBitmapContextCreateImage(c);
	CGContextRelease(c);
	CGColorSpaceRelease(rgb);
	if (cg == NULL) {
		return nil;
	}
	/* (declared, so ARC sees an init: through a cast objc_msgSend it released the new object at once -- 11-24, the agent
	 * crashed on the freed IFImage right after each icon drawn here) */
	id out = [(id<HKIFImageInit>)[objc_getClass("IFImage") alloc] initWithCGImage:cg scale:scale];
	CGImageRelease(cg);
	say("graphic symbol %s: CoreUI drew nothing at %.0f; drawn here (%s): %s", name.UTF8String, size.width,
	    symbol != nil ? "tile and symbol" : "TILE ONLY, no symbol", looks(out).UTF8String);
	return out;
}

static IMP orig_symbol;

static id
my_symbol(id self, SEL sel, CGSize size, CGFloat scale)
{
	static int asked, empty;
	id image = ((id (*)(id, SEL, CGSize, CGFloat))orig_symbol)(self, sel, size, scale);
	int n = __atomic_add_fetch(&asked, 1, __ATOMIC_RELAXED);

	if (image == nil && size.width > 0) {
		int e = __atomic_add_fetch(&empty, 1, __ATOMIC_RELAXED);

		image = draw_tile(self, size, scale);
		if (e == 1 || e % 20 == 0) {
			say("%d of %d graphic symbols empty so far", e, n);
		}
	}
	return image;
}

/* ---- the fix, for a graphic icon whose definition the type database does not give ----
 * A row's icon names a type and no more (its configuration has ISTypeIdentifier, "com.apple.graphic-icon.wifi"), and
 * -[ISGraphicIconConfigurationParser aliasedConfigurationDictionary] asks LaunchServices for that type's definition: the
 * symbol and the colours. Without an answer the symbol is questionmark.app.dashed on blue, and every row had that one
 * (fetch87). The definitions are in the system's own list of types, which LaunchServices reads as well: what is missing
 * is taken from there. The first ones are said, with what the database had. */
#define TYPES "/System/Library/CoreServices/MobileCoreTypes.bundle/Info.plist"

static NSDictionary *
graphic_configuration(NSString *type)
{
	static NSDictionary *all;
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:@TYPES];
		NSMutableDictionary *found = [NSMutableDictionary dictionary];

		for (NSString *list in @[ @"UTImportedTypeDeclarations", @"UTExportedTypeDeclarations" ]) {
			for (NSDictionary *one in info[list]) {
				NSString *name = one[@"UTTypeIdentifier"];
				NSDictionary *icons = one[@"UTTypeIcons"];
				NSDictionary *own = [icons isKindOfClass:[NSDictionary class]] ? icons[@"ISGraphicIconConfiguration"] : nil;

				if ([name isKindOfClass:[NSString class]] && [own isKindOfClass:[NSDictionary class]] &&
				    own[@"ISSymbolName"] != nil) {
					found[name] = own;
				}
			}
		}
		say("%lu graphic icons in the system's list of types", (unsigned long)found.count);
		all = found;
	});
	return [type isKindOfClass:[NSString class]] ? all[type] : nil;
}

static IMP orig_icons;           /* -[UTTypeRecord iconDictionary] */

/* what the type database says about TYPE, for the log */
static NSString *
database_says(NSString *type)
{
	Class records = objc_getClass("UTTypeRecord");
	SEL with = sel_registerName("typeRecordWithIdentifier:"), declared = sel_registerName("isDeclared");

	if (records == Nil || ![records respondsToSelector:with]) {
		return @"no UTTypeRecord";
	}
	id record = ((id (*)(id, SEL, id))objc_msgSend)(records, with, type);
	if (record == nil) {
		return @"no record";
	}
	BOOL is = [record respondsToSelector:declared] && ((BOOL (*)(id, SEL))objc_msgSend)(record, declared);
	id icons = orig_icons != NULL ? ((id (*)(id, SEL))orig_icons)(record, sel_registerName("iconDictionary")) :
	    call_id(record, "iconDictionary");
	return [NSString stringWithFormat:@"a record, %s, icon keys %@", is ? "declared" : "NOT declared",
	    [icons isKindOfClass:[NSDictionary class]] ? [[icons allKeys] componentsJoinedByString:@" "] : icons == nil ? @"none" :
	    NSStringFromClass([icons class])];
}

static IMP orig_aliased, orig_name;

/* -[UTTypeRecord iconDictionary], for those who ask the type itself and not by a row's configuration */
static id
my_icons(id self, SEL sel)
{
	static int said;
	id got = ((id (*)(id, SEL))orig_icons)(self, sel);
	NSString *type = call_id(self, "identifier");

	if (![type isKindOfClass:[NSString class]] || ![type hasPrefix:@"com.apple.graphic-icon"]) {
		return got;
	}
	/* (one that is there and says nothing is as good as none: "a graphic icon still without a symbol: { }", fetch90) */
	id own = [got isKindOfClass:[NSDictionary class]] ? got[@"ISGraphicIconConfiguration"] : nil;
	if ([own isKindOfClass:[NSDictionary class]] && (own[@"ISSymbolName"] != nil || own[@"ISTypeIdentifier"] != nil)) {
		return got;
	}
	NSDictionary *mine = graphic_configuration(type);
	if (__atomic_fetch_add(&said, 1, __ATOMIC_RELAXED) < 6) {
		say("%s: the type's own icon is %s; %s", type.UTF8String, own == nil ? "none" : "empty",
		    mine != nil ? "taken from the system's list" : "NOT in the system's list either");
	}
	return mine != nil ? @{ @"ISGraphicIconConfiguration" : mine } : got;
}

/*
 * -[ISRecordResourceProvider resolveResources] looks for the picture in the record's bundle. For a graphic icon whose bundle
 * gives none it makes a symbol of an empty configuration, which is the question mark, and the record is not asked again
 * (fetch92: every row of Settings, with "{ }" and no type in it). So the record is remembered for as long as that runs, and
 * an empty configuration made meanwhile is its type's.
 */
static IMP orig_resolve;
static pthread_key_t resolving;         /* the provider, not retained: it is running */

static void
my_resolve(id self, SEL sel)
{
	void *before = pthread_getspecific(resolving);

	pthread_setspecific(resolving, (__bridge void *)self);
	((void (*)(id, SEL))orig_resolve)(self, sel);
	pthread_setspecific(resolving, before);
}

/* the configuration of the type whose provider is looking for its picture on this thread, or nil */
static NSDictionary *
resolving_configuration(void)
{
	static int said;
	void *provider = orig_resolve != NULL ? pthread_getspecific(resolving) : NULL;
	id record = provider != NULL ? call_id((__bridge id)provider, "record") : nil;
	id type = call_id(record, "identifier"), icons = call_id(record, "iconDictionary");
	id own = [icons isKindOfClass:[NSDictionary class]] ? icons[@"ISGraphicIconConfiguration"] : nil;
	BOOL whole = [own isKindOfClass:[NSDictionary class]] && own[@"ISSymbolName"] != nil;
	NSDictionary *mine = whole ? own : graphic_configuration(type);

	if (__atomic_fetch_add(&said, 1, __ATOMIC_RELAXED) < 12) {
		say("an empty configuration while %s %s is resolved, bundle %s: %s", record != nil ? object_getClassName(record) : "no record",
		    [type isKindOfClass:[NSString class]] ? [type UTF8String] : "(no type)",
		    [[call_id(record, "iconResourceBundleURL") description] UTF8String] ?: "none",
		    whole ? "the record's own taken" : mine != nil ? "the system's list's taken" : "NOTHING to take");
	}
	return mine;
}

static id
my_aliased(id self, SEL sel)
{
	static int said;
	NSDictionary *got = ((id (*)(id, SEL))orig_aliased)(self, sel);
	NSDictionary *own = call_id(self, "configDict");
	NSString *type = [own isKindOfClass:[NSDictionary class]] ? own[@"ISTypeIdentifier"] : nil;

	if (type == nil && !([own isKindOfClass:[NSDictionary class]] && own[@"ISSymbolName"] != nil) &&
	    !([got isKindOfClass:[NSDictionary class]] && got[@"ISSymbolName"] != nil)) {
		NSDictionary *its = resolving_configuration();
		return its != nil ? its : got;
	}
	if (type == nil || ([got isKindOfClass:[NSDictionary class]] && got[@"ISSymbolName"] != nil)) {
		return got;
	}
	NSDictionary *mine = graphic_configuration(type);
	if (__atomic_fetch_add(&said, 1, __ATOMIC_RELAXED) < 6) {
		say("%s: the database has %s; %s", type.UTF8String, database_says(type).UTF8String,
		    mine != nil ? "taken from the system's list" : "NOT in the system's list either");
	}
	return mine != nil ? mine : got;
}

static id
my_name(id self, SEL sel)
{
	static int said;
	NSString *name = ((id (*)(id, SEL))orig_name)(self, sel);

	if ([name isEqual:@"questionmark.app.dashed"] && __atomic_fetch_add(&said, 1, __ATOMIC_RELAXED) < 6) {
		NSString *own = [[call_id(self, "configDict") description] stringByReplacingOccurrencesOfString:@"\n" withString:@" "];

		say("a graphic icon still without a symbol: %.140s", own != nil ? own.UTF8String : "no configuration");
		/* who made it so: the callers, as addresses in the shared cache */
		NSMutableString *from = [NSMutableString string];
		for (NSNumber *one in [[NSThread callStackReturnAddresses] subarrayWithRange:
		    NSMakeRange(1, MIN((NSUInteger)14, [NSThread callStackReturnAddresses].count - 1))]) {
			[from appendFormat:@" %#llx", one.unsignedLongLongValue];
		}
		say("  asked by%s", from.UTF8String);
	}
	return name;
}

/*
 * The icons drawn before the fix are kept: iconservicesagent's store is on the storage (var_flash=ufs keeps /private/var
 * from boot to boot), and a request it has answered once is answered from there -- with the empty picture of an
 * earlier boot, the fix never asked. So once per version of the fix (ICON_FIX), before the agent opens its store, the
 * store is emptied; every icon is then drawn again, the graphic ones through the fix. (11-24: this boot's Settings got
 * its empty Wi-Fi, Battery ... icons in 0 ms, from the store.)
 */
#define ICON_FIX 4
#define ICON_STORE "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.lsd.iconscache/Library/Caches/com.apple.IconsCache"
/* (beside the store, where the agent writes: in its own Caches directory the stamp was never written, 11-24, and the
 * store was emptied at every start of the agent) */
#define ICON_STAMP "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.lsd.iconscache/Library/Caches/hakios-icon-fix"

static void
empty_icon_store_once(void)
{
	char want[16], have[16] = "";
	snprintf(want, sizeof(want), "%d\n", ICON_FIX);
	int fd = open(ICON_STAMP, O_RDONLY);
	if (fd >= 0) {
		ssize_t n = read(fd, have, sizeof(have) - 1);
		have[n > 0 ? n : 0] = 0;
		close(fd);
	}
	if (strcmp(have, want) == 0) {
		return;
	}
	NSFileManager *fm = [NSFileManager defaultManager];
	NSArray *items = [fm contentsOfDirectoryAtPath:@ICON_STORE error:NULL];
	int removed = 0, failed = 0;
	for (NSString *item in items) {
		if ([fm removeItemAtPath:[@ICON_STORE stringByAppendingPathComponent:item] error:NULL]) {
			removed++;
		} else {
			failed++;
		}
	}
	[fm createDirectoryAtPath:[@ICON_STAMP stringByDeletingLastPathComponent] withIntermediateDirectories:YES
	    attributes:nil error:NULL];
	fd = open(ICON_STAMP, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd >= 0) {
		write(fd, want, strlen(want));
		close(fd);
	}
	say("icon store emptied for fix %d: %d items removed, %d not (%s)", ICON_FIX, removed, failed,
	    items != nil ? "store found" : "no store yet");
}

__attribute__((constructor)) static void
hakios_iconagent_init(void)
{
	const char *me = getprogname();
	BOOL agent = strcmp(me, "iconservicesagent") == 0;

	if (!agent && strcmp(me, "Preferences") != 0) {
		return;
	}
	if (agent) {
		empty_icon_store_once();
	}
	BOOL hooked = replace(objc_getClass("ISGraphicSymbolResource"), sel_registerName("imageForSize:scale:"), (IMP)my_symbol,
	    &orig_symbol, NO);
	Class parser = objc_getClass("ISGraphicIconConfigurationParser");
	BOOL aliased = replace(parser, sel_registerName("aliasedConfigurationDictionary"), (IMP)my_aliased, &orig_aliased, NO);
	BOOL named = replace(parser, sel_registerName("symbolName"), (IMP)my_name, &orig_name, NO);
	Class record = objc_getClass("UTTypeRecord");
	SEL icons = sel_registerName("iconDictionary");
	/* (its own method only: an inherited one is every record's) */
	BOOL typed = record != Nil && class_getInstanceMethod(record, icons) != class_getInstanceMethod(class_getSuperclass(record), icons)
	    && replace(record, icons, (IMP)my_icons, &orig_icons, NO);
	BOOL resolved = pthread_key_create(&resolving, NULL) == 0 && replace(objc_getClass("ISRecordResourceProvider"), sel_registerName("resolveResources"), (IMP)my_resolve,
	    &orig_resolve, NO);
	say("empty configurations by their record: %s", resolved ? "yes" : "NOT FOUND");
	say("empty graphic symbols drawn again: %s; missing definitions from the system's list: %s, for the types themselves: %s",
	    hooked ? "yes" : "NOT FOUND", aliased && named ? "yes" : "NOT FOUND", typed ? "yes" : "NOT FOUND");
}
