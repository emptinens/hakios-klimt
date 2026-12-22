/*
 * What the two test applications share: a window with one full-screen view that draws a frame per refresh of the panel (up to
 * 120 a second), and a line of text over it -- which library drew, on what, at how many pixels, how many frames came in the
 * last second and how long one took. The same line goes to the log every five seconds ("testapp: ...").
 * A tap stops and starts the drawing.
 */
#import <UIKit/UIKit.h>
#import <QuartzCore/QuartzCore.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "scene.h"

static void
say(const char *format, ...)
{
	static int console = -1;
	char line[600];
	int n = snprintf(line, sizeof(line), "testapp: %s: ", getprogname());
	va_list ap;

	va_start(ap, format);
	vsnprintf(line + n, sizeof(line) - (size_t)n, format, ap);
	va_end(ap);
	strlcat(line, "\n", sizeof(line));
	if (console < 0) {
		console = open("/dev/console", O_WRONLY | O_NOCTTY);
	}
	(void)!write(console >= 0 ? console : 2, line, strlen(line));
}

/* the application's own half: gltest.m, metaltest.m */
@interface SceneView : UIView
- (NSString *)prepare;                          /* once, the view in its window at its size: what draws, or why nothing can */
- (BOOL)drawAt:(double)seconds;                 /* a frame, to the screen; NO: none this time */
@property (nonatomic, readonly) CGSize pixels;
@property (nonatomic, readonly) BOOL ready;
@end

@interface TestController : UIViewController
@end

@implementation TestController {
	SceneView *_view;
	UILabel *_label;
	CADisplayLink *_link;
	NSString *_what;
	CFTimeInterval _began, _window, _spent, _slowest;
	unsigned _frames, _windows, _all;
	BOOL _stopped;
}

- (void)loadView
{
	self.view = _view = [[SceneView alloc] initWithFrame:UIScreen.mainScreen.bounds];
	_view.backgroundColor = UIColor.blackColor;
	_label = [[UILabel alloc] init];
	_label.numberOfLines = 0;
	_label.textColor = UIColor.whiteColor;
	_label.font = [UIFont monospacedDigitSystemFontOfSize:17 weight:UIFontWeightSemibold];
	_label.textAlignment = NSTextAlignmentCenter;
	_label.text = @"starting";
	[_view addSubview:_label];
	[_view addGestureRecognizer:[[UITapGestureRecognizer alloc] initWithTarget:self action:@selector(tapped)]];
}

- (BOOL)prefersStatusBarHidden { return YES; }
- (BOOL)prefersHomeIndicatorAutoHidden { return YES; }

- (void)viewDidLayoutSubviews
{
	const CGRect b = self.view.bounds;

	_label.frame = CGRectMake(16, b.size.height - 190, b.size.width - 32, 130);
}

- (void)viewDidAppear:(BOOL)animated
{
	[super viewDidAppear:animated];
	if (_link != nil) {
		return;
	}
	_what = [_view prepare];
	_label.text = _what;
	say("%s; %.0f x %.0f pixels; %s", _what.UTF8String, _view.pixels.width, _view.pixels.height, _view.ready ? "drawing" : "NOT drawing");
	if (!_view.ready) {
		return;
	}
	_began = _window = CACurrentMediaTime();
	_link = [CADisplayLink displayLinkWithTarget:self selector:@selector(frame:)];
	_link.preferredFrameRateRange = CAFrameRateRangeMake(60, 120, 120);
	[_link addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
}

- (void)tapped
{
	_stopped = !_stopped;
	_link.paused = _stopped;
	_window = CACurrentMediaTime();
	_frames = 0;
	_spent = _slowest = 0;
	say("%s by a tap", _stopped ? "stopped" : "started");
}

- (void)frame:(CADisplayLink *)link
{
	const CFTimeInterval before = CACurrentMediaTime();
	CFTimeInterval after, took;

	if (![_view drawAt:before - _began]) {
		return;
	}
	after = CACurrentMediaTime();
	took = after - before;
	_frames++;
	_spent += took;
	_slowest = MAX(_slowest, took);
	if (after - _window >= 1.0) {
		const double rate = _frames / (after - _window), each = _spent / _frames * 1000;

		_label.text = [NSString stringWithFormat:@"%@\n%.0f x %.0f\n%.0f frames a second\n%.1f ms a frame, slowest %.1f", _what,
		    _view.pixels.width, _view.pixels.height, rate, each, _slowest * 1000];
		_all += _frames;
		if (_windows++ % 5 == 0) {
			say("%.1f frames a second, %.2f ms of this thread each, slowest %.1f; %u in all", rate, each, _slowest * 1000, _all);
		}
		_window = after;
		_frames = 0;
		_spent = _slowest = 0;
	}
}
@end

@interface TestDelegate : UIResponder <UIApplicationDelegate>
@property (strong, nonatomic) UIWindow *window;
@end

@implementation TestDelegate
- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)options
{
	(void)options;
	application.idleTimerDisabled = YES;
	self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
	self.window.rootViewController = [[TestController alloc] init];
	[self.window makeKeyAndVisible];
	say("launched, a window of %.0f x %.0f points at %.0fx", self.window.bounds.size.width, self.window.bounds.size.height,
	    UIScreen.mainScreen.scale);
	return YES;
}
@end

int
main(int argc, char *argv[])
{
	@autoreleasepool {
		return UIApplicationMain(argc, argv, nil, NSStringFromClass([TestDelegate class]));
	}
}
