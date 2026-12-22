/*
 * Where the timer's rolling digits are put (libhakios-digits.dylib, into ClockAngel by etc/inject.conf). Measures, changes
 * nothing.
 *
 * The stopwatch and the timer in the island are ClockAngel's; while a digit rolls, the whole number is drawn 9 to 13 points
 * too low, and level again after it (screen pictures of fetch96). The drawing is CoreGraphics' on this phone and on Apple's,
 * so the picture in the layer should be right, and its place wrong: SwiftUI's CGDrawingLayer grows for the blur of a digit
 * on its way, and the drawing, its bounds and its position must agree on where that room is.
 *
 * Said for every drawing whose numbers are new, "digits: ...": the layer's bounds, position, anchor and scale, what the
 * context is set to when the drawing begins (its matrix, its clip), the display list's own rectangle, and the layer again
 * once the main thread is through with it. A timer's first seconds are enough; it stops after LINES.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <dispatch/dispatch.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <mach/mach_time.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define LINES   260

static _Atomic int lines;

static void
say(const char *format, ...)
{
	static mach_timebase_info_data_t tb;
	char line[420];
	va_list ap;
	int n, fd;

	if (atomic_fetch_add(&lines, 1) >= LINES) {
		return;
	}
	if (tb.denom == 0) {
		mach_timebase_info(&tb);
	}
	n = snprintf(line, sizeof(line), "digits: %.1f ", (double)mach_absolute_time() * tb.numer / tb.denom / 1e6);
	va_start(ap, format);
	n += vsnprintf(line + n, sizeof(line) - (size_t)n, format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 2) {
		n = sizeof(line) - 2;
	}
	line[n++] = '\n';
	if ((fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK)) >= 0) {
		(void)!write(fd, line, (size_t)n);
		close(fd);
	}
}

/* what is where, in few letters: bounds, position, anchor, scale; a transform that moves; the layer it is in */
static void
layer_text(id layer, char *out, size_t size)
{
	CGRect b = ((CGRect (*)(id, SEL))objc_msgSend)(layer, sel_registerName("bounds"));
	CGPoint p = ((CGPoint (*)(id, SEL))objc_msgSend)(layer, sel_registerName("position"));
	CGPoint a = ((CGPoint (*)(id, SEL))objc_msgSend)(layer, sel_registerName("anchorPoint"));
	double scale = ((double (*)(id, SEL))objc_msgSend)(layer, sel_registerName("contentsScale"));
	CGAffineTransform t = ((CGAffineTransform (*)(id, SEL))objc_msgSend)(layer, sel_registerName("affineTransform"));
	id gravity = ((id (*)(id, SEL))objc_msgSend)(layer, sel_registerName("contentsGravity"));
	char g[24] = "?";

	if (gravity != nil) {
		CFStringGetCString((CFStringRef)gravity, g, sizeof(g), kCFStringEncodingUTF8);
	}
	snprintf(out, size, "b %.1f,%.1f %.1fx%.1f p %.1f,%.1f a %.2f,%.2f s %.1f %s t %.2f %.1f,%.1f", b.origin.x, b.origin.y, b.size.width,
	    b.size.height, p.x, p.y, a.x, a.y, scale, g, t.d, t.tx, t.ty);
}

static CGRect drawn;            /* (the display list's own rectangle, of the drawing going on) */
static void (*draw_before[2])(id, SEL, CGContextRef);
static Class draw_class[2];
static void (*render_before)(id, SEL, CGContextRef, id);

static void
my_render(id self, SEL selector, CGContextRef context, id options)
{
	drawn = ((CGRect (*)(id, SEL))objc_msgSend)(self, sel_registerName("boundingRect"));
	render_before(self, selector, context, options);
}

static void
my_draw(id self, SEL selector, CGContextRef context)
{
	unsigned k = draw_class[1] != Nil && object_getClass(self) == draw_class[1] ? 1 : 0;
	CGAffineTransform m = CGContextGetCTM(context);
	CGRect clip = CGContextGetClipBoundingBox(context);
	static char last[8][160];
	char now[160];
	unsigned at = (unsigned)((uintptr_t)self >> 5) & 7;

	layer_text(self, now, sizeof(now));
	drawn = CGRectNull;
	draw_before[k](self, selector, context);
	if (atomic_load(&lines) >= LINES || strcmp(now, last[at]) == 0) {
		return;
	}
	strlcpy(last[at], now, sizeof(last[at]));
	say("%04x %u draw %s | ctm %.2f %.2f %.1f,%.1f clip %.1f,%.1f %.1fx%.1f | list %.1f,%.1f %.1fx%.1f | %zux%zu", (unsigned)(uintptr_t)self & 0xffff,
	    k, now, m.a, m.d, m.tx, m.ty, clip.origin.x, clip.origin.y, clip.size.width, clip.size.height, drawn.origin.x, drawn.origin.y,
	    drawn.size.width, drawn.size.height, CGBitmapContextGetWidth(context), CGBitmapContextGetHeight(context));
	CFRetain((CFTypeRef)self);
	struct { char text[160]; } was;

	strlcpy(was.text, now, sizeof(was.text));
	dispatch_async(dispatch_get_main_queue(), ^{
		id up = self;
		char text[160];

		layer_text(self, text, sizeof(text));
		say("%04x after %s%s", (unsigned)(uintptr_t)self & 0xffff, strcmp(text, was.text) == 0 ? "the same " : "OTHER ", text);
		for (unsigned i = 0; i < 3 && (up = ((id (*)(id, SEL))objc_msgSend)(up, sel_registerName("superlayer"))) != nil; i++) {
			layer_text(up, text, sizeof(text));
			say("%04x   in %.40s %s", (unsigned)(uintptr_t)self & 0xffff, class_getName(object_getClass(up)), text);
		}
		CFRelease((CFTypeRef)self);
	});
}

static void
install(void)
{
	static const char *const names[2] = {
		"_TtC7SwiftUIP33_863CCF9D49B535DAEB1C7D61BEE53B5914CGDrawingLayer",
		"_TtC7SwiftUIP33_65A81BD07F0108B0485D2E15DE104A7514CGDrawingLayer",
	};
	Class list;

	for (unsigned i = 0; i < 2; i++) {
		SEL selector = sel_registerName("drawInContext:");
		Class class = draw_class[i] == Nil ? objc_getClass(names[i]) : Nil;
		Method method = class != Nil ? class_getInstanceMethod(class, selector) : NULL;

		if (method == NULL) {
			continue;
		}
		draw_class[i] = class;
		draw_before[i] = (void (*)(id, SEL, CGContextRef))method_getImplementation(method);
		if (!class_addMethod(class, selector, (IMP)my_draw, method_getTypeEncoding(method))) {
			method_setImplementation(method, (IMP)my_draw);
		}
		say("class %u found", i);
	}
	if (render_before == NULL && (list = objc_getClass("RBMovedDisplayListContents")) != Nil) {
		Method method = class_getInstanceMethod(list, sel_registerName("renderInContext:options:"));

		if (method != NULL) {
			render_before = (void (*)(id, SEL, CGContextRef, id))method_getImplementation(method);
			method_setImplementation(method, (IMP)my_render);
			say("RenderBox's list found");
		}
	}
}

static void
image_added(const struct mach_header *header, intptr_t slide)
{
	(void)header;
	(void)slide;
	if (draw_class[0] == Nil || draw_class[1] == Nil || render_before == NULL) {
		install();
	}
}

__attribute__((constructor)) static void
start(void)
{
	install();
	if (draw_class[0] == Nil || draw_class[1] == Nil || render_before == NULL) {
		_dyld_register_func_for_add_image(image_added);
	}
}
