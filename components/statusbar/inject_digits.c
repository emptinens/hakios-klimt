/*
 * The timer's digits change in one step (libhakios-digits.dylib, into ClockAngel by etc/inject.conf).
 *
 * The stopwatch and the timer in the island are ClockAngel's. SwiftUI rolls a digit that changes (contentTransition
 * numericText): a RenderBox interpolator makes every picture between the old number and the new one, and the layer grows
 * upwards for the digit on its way, its top going from 10 points to -2 and back (fetch97). On this port the whole number was
 * then seen 9 to 13 points too low for the first half of each roll, minutes and seconds together: the new picture at the
 * layer's old place. Which side keeps the old place is not known. Until it is, every step of a roll is its last one: the
 * number is right and stays where it is, and does not roll.
 */
#include <CoreGraphics/CoreGraphics.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static id (*contents_f)(id, SEL, float);
static id (*contents_d)(id, SEL, double);
static CGRect (*bounds_f)(id, SEL, float);
static CGRect (*bounds_d)(id, SEL, double);

static void
say(const char *text)
{
	char line[160];
	int n = snprintf(line, sizeof(line), "digits: %s\n", text), fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK);

	if (fd >= 0) {
		(void)!write(fd, line, (size_t)n);
		close(fd);
	}
}

static void
once(void)
{
	static int said;

	if (!said) {
		said = 1;
		say("a number changed: its last step is shown at once");
	}
}

static id my_contents_f(id self, SEL s, float p) { (void)p; once(); return contents_f(self, s, 1.0f); }
static id my_contents_d(id self, SEL s, double p) { (void)p; once(); return contents_d(self, s, 1.0); }
static CGRect my_bounds_f(id self, SEL s, float p) { (void)p; return bounds_f(self, s, 1.0f); }
static CGRect my_bounds_d(id self, SEL s, double p) { (void)p; return bounds_d(self, s, 1.0); }

static void
install(void)
{
	static int done;
	Class class = done ? Nil : objc_getClass("RBDisplayListInterpolator");
	Method contents, bounds;
	char a[16] = "", b[16] = "";

	if (class == Nil) {
		return;
	}
	done = 1;
	contents = class_getInstanceMethod(class, sel_registerName("copyContentsWithProgress:"));
	bounds = class_getInstanceMethod(class, sel_registerName("boundingRectWithProgress:"));
	if (contents == NULL || bounds == NULL) {
		say("RenderBox's interpolator has other methods: nothing is changed");
		return;
	}
	method_getArgumentType(contents, 2, a, sizeof(a));
	method_getArgumentType(bounds, 2, b, sizeof(b));
	if ((a[0] != 'f' && a[0] != 'd') || (b[0] != 'f' && b[0] != 'd')) {
		say("RenderBox's interpolator takes other arguments: nothing is changed");
		return;
	}
	if (a[0] == 'f') {
		contents_f = (id (*)(id, SEL, float))method_setImplementation(contents, (IMP)my_contents_f);
	} else {
		contents_d = (id (*)(id, SEL, double))method_setImplementation(contents, (IMP)my_contents_d);
	}
	if (b[0] == 'f') {
		bounds_f = (CGRect (*)(id, SEL, float))method_setImplementation(bounds, (IMP)my_bounds_f);
	} else {
		bounds_d = (CGRect (*)(id, SEL, double))method_setImplementation(bounds, (IMP)my_bounds_d);
	}
	say("a timer's digits change without rolling");
}

static void
image_added(const struct mach_header *header, intptr_t slide)
{
	(void)header;
	(void)slide;
	install();
}

__attribute__((constructor)) static void
start(void)
{
	_dyld_register_func_for_add_image(image_added);
}
