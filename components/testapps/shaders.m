/*
 * Shaders.app ("Shaders" on the Home Screen): compiles the shaders of the system's drawing libraries on the phone and shows
 * how far it is; what is compiled stays in the driver's cache on the disk (var_store), so an application does not wait for
 * it in the middle of an animation. Before that it asks the GPU to compute five things whose answers are known.
 *
 *   Shaders --test      only those five, without a window, into the log (etc/rc.jobs, once a boot)
 *
 * What a function is compiled as: CoreAnimation's one large shader in every variant seen in the logs (shader_warmup_fcvals.h);
 * every other one with its settings at zero, a fragment function under the test scene's vertex function and the other way
 * round. A variant nobody has recorded is still compiled when it is first needed. Lines: "shaders: ...".
 */
#import <CoreVideo/CoreVideo.h>
#import <IOSurface/IOSurfaceRef.h>
#import <Metal/Metal.h>
#import <UIKit/UIKit.h>
#import <VideoToolbox/VideoToolbox.h>
#include <fcntl.h>
#include <stdarg.h>
#include <unistd.h>
#include "scene_metallib.h"
#include "selftest_metallib.h"
#include "../../userland/userland/src/shader_warmup_fcvals.h"

#define LIBRARIES       @"/System/Library/Frameworks", @"/System/Library/PrivateFrameworks"
#define W               70
#define H               46

static void
say(const char *format, ...)
{
	static int console = -1;
	char line[480];
	int n = snprintf(line, sizeof(line), "shaders: ");
	va_list ap;

	va_start(ap, format);
	vsnprintf(line + n, sizeof(line) - (size_t)n - 1, format, ap);
	va_end(ap);
	strlcat(line, "\n", sizeof(line));
	if (console < 0) {
		console = open("/dev/console", O_WRONLY | O_NOCTTY);
	}
	(void)!write(console >= 0 ? console : 2, line, strlen(line));
}

static id<MTLLibrary>
library_of(id<MTLDevice> device, const void *bytes, size_t length, NSString *name)
{
	NSURL *file = [NSURL fileURLWithPath:[NSTemporaryDirectory() stringByAppendingPathComponent:name]];
	dispatch_data_t data = dispatch_data_create(bytes, length, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
	NSError *error = nil;
	id<MTLLibrary> library = [device newLibraryWithData:data error:&error];

	if (library == nil) {
		[[NSData dataWithBytes:bytes length:length] writeToURL:file atomically:YES];
		library = [device newLibraryWithURL:file error:&error];
	}
	if (library == nil) {
		say("%s: %s", name.UTF8String, error.localizedDescription.UTF8String);
	}
	return library;
}

/* ---- five answers that are known ------------------------------------------------------------------------ */

static uint32_t
pixel(unsigned x, unsigned y)
{
	return 0xff000000u | (x * 3 + 5) << 16 | (y * 5 + 7) << 8 | ((x * 7 + y * 3) & 255);
}

static NSString *
judge(NSMutableString *all, const char *what, unsigned wrong, unsigned of, uint32_t got, uint32_t wanted)
{
	NSString *line = wrong == 0 ? [NSString stringWithFormat:@"%s: right", what] :
	    [NSString stringWithFormat:@"%s: WRONG, %u of %u (first %08x, not %08x)", what, wrong, of, got, wanted];

	say("test: %s", line.UTF8String);
	[all appendFormat:@"%@\n", line];
	return line;
}

static CVPixelBufferRef
picture(size_t w, size_t h)
{
	CVPixelBufferRef made = NULL;

	CVPixelBufferCreate(NULL, w, h, kCVPixelFormatType_32BGRA, (__bridge CFDictionaryRef)@{ (id)kCVPixelBufferIOSurfacePropertiesKey: @{},
	    (id)kCVPixelBufferMetalCompatibilityKey: @YES }, &made);
	return made;
}

static void
test_kernel(id<MTLDevice> device, NSMutableString *all)
{
	id<MTLLibrary> library = library_of(device, selftest_metallib, selftest_metallib_len, @"selftest.metallib");
	id<MTLFunction> function = [library newFunctionWithName:@"selftest"];
	NSError *error = nil;
	id<MTLComputePipelineState> pipeline = function ? [device newComputePipelineStateWithFunction:function error:&error] : nil;
	MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:W height:H mipmapped:NO];
	uint32_t *from = malloc(W * H * 4), *back = malloc(W * H * 4), *page = NULL;
	const size_t whole = 16384, row = (W * 4 + 255) & ~255u;
	/* rows of 288 bytes: the GPU cannot take this surface as it is, so it draws into a copy that has to come back */
	NSDictionary *odd = @{ (id)kIOSurfaceWidth: @W, (id)kIOSurfaceHeight: @H, (id)kIOSurfaceBytesPerElement: @4,
	    (id)kIOSurfaceBytesPerRow: @288, (id)kIOSurfacePixelFormat: @((uint32_t)'BGRA') };
	IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)odd);

	if (pipeline == nil) {
		say("test: no kernel: %s", error.localizedDescription.UTF8String);
		[all appendFormat:@"the test's kernel does not compile: %@\n", error.localizedDescription];
		return;
	}
	for (unsigned y = 0; y < H; y++) {
		for (unsigned x = 0; x < W; x++) {
			from[y * W + x] = pixel(x, y);
		}
	}
	d.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
	id<MTLTexture> in = [device newTextureWithDescriptor:d], out = [device newTextureWithDescriptor:d];
	id<MTLTexture> shared = surface ? [device newTextureWithDescriptor:d iosurface:surface plane:0] : nil;
	id<MTLBuffer> numbers = [device newBufferWithLength:W * H * 4 options:MTLResourceStorageModeShared];
	posix_memalign((void **)&page, whole, whole);
	memset(page, 0, whole);
	id<MTLBuffer> own = [device newBufferWithBytesNoCopy:page length:whole options:MTLResourceStorageModeShared deallocator:nil];
	id<MTLCommandBuffer> commands = [[device newCommandQueue] commandBuffer];

	[in replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:from bytesPerRow:W * 4];
	for (unsigned k = 0; k < 2; k++) {
		id<MTLComputeCommandEncoder> e = [commands computeCommandEncoder];

		[e setComputePipelineState:pipeline];
		[e setTexture:in atIndex:0];
		[e setTexture:k == 0 ? out : shared atIndex:1];
		[e setBuffer:numbers offset:0 atIndex:0];
		[e setThreadgroupMemoryLength:64 * 16 atIndex:0];
		if (k == 0 || shared != nil) {
			[e dispatchThreads:MTLSizeMake(W, H, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
		}
		[e endEncoding];
	}
	id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
	[blit copyFromTexture:in sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(W, 16, 1)
		     toBuffer:own destinationOffset:0 destinationBytesPerRow:row destinationBytesPerImage:row * 16];
	[blit endEncoding];
	[commands commit];
	[commands waitUntilCompleted];
	if (commands.error != nil) {
		say("test: the command buffer: %s", commands.error.localizedDescription.UTF8String);
	}

	uint32_t got = 0, wanted = 0, v, w;
	unsigned wrong = 0;
#define COUNT(have, want)       do { v = (have); w = (want); if (v != w && wrong++ == 0) { got = v; wanted = w; } } while (0)
	for (unsigned i = 0; i < W * H; i++) {
		COUNT(((uint32_t *)numbers.contents)[i], i / W * 1000 + i % W + 1);
	}
	judge(all, "a kernel writes a buffer", wrong, W * H, got, wanted);
	wrong = 0;
	[out getBytes:back bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
	for (unsigned i = 0; i < W * H; i++) {
		COUNT(back[i], pixel(i % W ^ 1, i / W));
	}
	judge(all, "a kernel with shared memory writes a texture", wrong, W * H, got, wanted);
	if (shared != nil) {
		wrong = 0;
		IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL);
		for (unsigned i = 0; i < W * H; i++) {
			COUNT(*(uint32_t *)((char *)IOSurfaceGetBaseAddress(surface) + i / W * IOSurfaceGetBytesPerRow(surface) + i % W * 4), pixel(i % W ^ 1, i / W));
		}
		IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL);
		judge(all, "a kernel writes a surface", wrong, W * H, got, wanted);
	}
	wrong = 0;
	for (unsigned i = 0; i < W * 16; i++) {
		COUNT(*(uint32_t *)((char *)page + i / W * row + i % W * 4), pixel(i % W, i / W));
	}
	judge(all, "a copy into a program's own memory", wrong, W * 16, got, wanted);
	/* (the page is left: the buffer may still name it) */
	free(from);
	free(back);
	if (surface != NULL) {
		CFRelease(surface);
	}
}

/* a picture of the whole screen made half as large by VideoToolbox: how the pictures of the wallpapers in Settings are made */
static void
test_scaler(NSMutableString *all)
{
	static const uint32_t colors[4] = { 0xffc02040, 0xff20c040, 0xff2040c0, 0xffc0c020 };
	CVPixelBufferRef from = picture(1280, 2772), to = picture(640, 1386);
	VTPixelTransferSessionRef session = NULL;
	uint32_t got = 0, wanted = 0;
	unsigned wrong = 0;
	OSStatus status;

	if (from == NULL || to == NULL || VTPixelTransferSessionCreate(NULL, &session) != noErr) {
		[all appendString:@"no scaler\n"];
		say("test: no scaler");
		return;
	}
	CVPixelBufferLockBaseAddress(from, 0);
	for (unsigned y = 0; y < 2772; y++) {
		uint32_t *line = (uint32_t *)((char *)CVPixelBufferGetBaseAddress(from) + y * CVPixelBufferGetBytesPerRow(from));
		for (unsigned x = 0; x < 1280; x++) {
			line[x] = colors[(x >= 640) + 2 * (y >= 1386)];
		}
	}
	CVPixelBufferUnlockBaseAddress(from, 0);
	/* (a mark, so that a scaler that writes nothing is told from one that writes zeros) */
	CVPixelBufferLockBaseAddress(to, 0);
	memset_pattern4(CVPixelBufferGetBaseAddress(to), &(uint32_t){ 0x11223344 }, CVPixelBufferGetBytesPerRow(to) * 1386);
	CVPixelBufferUnlockBaseAddress(to, 0);
	status = VTPixelTransferSessionTransferImage(session, from, to);
	CVPixelBufferLockBaseAddress(to, kCVPixelBufferLock_ReadOnly);
	for (unsigned k = 0; k < 4; k++) {
		uint32_t have = *(uint32_t *)((char *)CVPixelBufferGetBaseAddress(to) + (k / 2 * 693 + 346) * CVPixelBufferGetBytesPerRow(to) + (k % 2 * 320 + 160) * 4);
		BOOL near = YES;

		for (unsigned b = 0; b < 32; b += 8) {
			near &= abs((int)(have >> b & 255) - (int)(colors[k] >> b & 255)) <= 6;
		}
		if (!near && wrong++ == 0) {
			got = have;
			wanted = colors[k];
		}
	}
	CVPixelBufferUnlockBaseAddress(to, kCVPixelBufferLock_ReadOnly);
	say("test: the scaler answered %d", (int)status);
	judge(all, "VideoToolbox scales a picture", wrong, 4, got, wanted);
	CFRelease(session);
	CFRelease(from);
	CFRelease(to);
}

static NSString *
self_test(id<MTLDevice> device)
{
	NSMutableString *all = [NSMutableString string];

	if (device == nil) {
		say("test: no Metal device");
		return @"no Metal device";
	}
	@try {
		test_kernel(device, all);
		test_scaler(all);
	} @catch (NSException *e) {
		say("test: %s", e.description.UTF8String);
		[all appendFormat:@"%@\n", e.reason];
	}
	return all;
}

/* ---- the shaders ---------------------------------------------------------------------------------------- */

@interface ShadersController : UIViewController
@end

@implementation ShadersController {
	UILabel *_title, *_now, *_tests, *_failed;
	UIProgressView *_bar;
	unsigned _done, _all, _good, _bad;
	NSMutableDictionary<NSString *, NSNumber *> *_why;
	id<MTLFunction> _vertex, _fragment;
	id<MTLDevice> _device;
	CFTimeInterval _began;
}

- (UILabel *)label:(CGFloat)size weight:(UIFontWeight)weight
{
	UILabel *l = [[UILabel alloc] init];

	l.font = [UIFont monospacedDigitSystemFontOfSize:size weight:weight];
	l.textColor = UIColor.labelColor;
	l.numberOfLines = 0;
	[self.view addSubview:l];
	return l;
}

- (void)viewDidLoad
{
	[super viewDidLoad];
	self.view.backgroundColor = UIColor.systemBackgroundColor;
	_title = [self label:28 weight:UIFontWeightBold];
	_now = [self label:15 weight:UIFontWeightRegular];
	_tests = [self label:13 weight:UIFontWeightRegular];
	_failed = [self label:11 weight:UIFontWeightRegular];
	_bar = [[UIProgressView alloc] initWithProgressViewStyle:UIProgressViewStyleDefault];
	[self.view addSubview:_bar];
	_title.text = @"Shaders";
	_now.text = @"asking the GPU";
	_why = [NSMutableDictionary dictionary];
}

- (void)viewDidLayoutSubviews
{
	const CGRect b = self.view.bounds;
	const CGFloat w = b.size.width - 40;

	_title.frame = CGRectMake(20, 80, w, 40);
	_bar.frame = CGRectMake(20, 135, w, 8);
	_now.frame = CGRectMake(20, 150, w, 110);
	_tests.frame = CGRectMake(20, 270, w, 150);
	_failed.frame = CGRectMake(20, 430, w, b.size.height - 470);
}

- (void)viewDidAppear:(BOOL)animated
{
	[super viewDidAppear:animated];
	if (_began == 0) {
		_began = CACurrentMediaTime();
		[NSThread detachNewThreadSelector:@selector(work) toTarget:self withObject:nil];
	}
}

- (void)show:(NSString *)name end:(BOOL)end
{
	static CFTimeInterval last;
	const CFTimeInterval at = CACurrentMediaTime();

	if (!end && at - last < 0.1) {
		return;
	}
	last = at;
	NSString *now = [NSString stringWithFormat:@"%u of %u\n%u compiled, %u not, %.0f s\n%@", _done, _all, _good, _bad, at - _began, name];
	const float part = _all ? (float)_done / _all : 0;
	NSMutableString *failed = [NSMutableString string];
	for (NSString *why in [_why keysSortedByValueUsingComparator:^(NSNumber *a, NSNumber *b) { return [b compare:a]; }]) {
		[failed appendFormat:@"%@ × %@\n", _why[why], why];
	}
	dispatch_async(dispatch_get_main_queue(), ^{
		self->_now.text = now;
		self->_bar.progress = part;
		self->_failed.text = failed;
	});
}

/* `text`: "INDEX=HEXBYTES ..."; what it does not name is zero */
- (MTLFunctionConstantValues *)values:(id<MTLFunction>)function of:(const char *)text
{
	MTLFunctionConstantValues *values = [[MTLFunctionConstantValues alloc] init];
	NSDictionary<NSString *, MTLFunctionConstant *> *all = function.functionConstantsDictionary;

	for (NSString *name in all) {
		MTLFunctionConstant *c = all[name];
		uint8_t bytes[64] = { 0 };
		char want[16];
		const char *at = text;
		size_t n = (size_t)snprintf(want, sizeof(want), "%lu=", (unsigned long)c.index);

		while (at != NULL && *at != 0) {
			if (strncmp(at, want, n) == 0) {
				at += n;
				for (unsigned k = 0; k < sizeof(bytes) && at[0] > ' ' && at[1] > ' '; k++, at += 2) {
					char hex[3] = { at[0], at[1], 0 };
					bytes[k] = (uint8_t)strtoul(hex, NULL, 16);
				}
				break;
			}
			at = strchr(at, ' ');
			at = at != NULL ? at + 1 : NULL;
		}
		[values setConstantValue:bytes type:c.type atIndex:c.index];
	}
	return values;
}

/* every attribute the function reads, sixteen bytes each, out of buffer 30 */
- (MTLVertexDescriptor *)layout:(id<MTLFunction>)function
{
	MTLVertexDescriptor *d = nil;

	for (MTLVertexAttribute *a in function.vertexAttributes) {
		MTLVertexFormat format = MTLVertexFormatFloat4;

		if (!a.active) {
			continue;
		}
		switch (a.attributeType) {
		case MTLDataTypeFloat: format = MTLVertexFormatFloat; break;
		case MTLDataTypeFloat2: format = MTLVertexFormatFloat2; break;
		case MTLDataTypeFloat3: format = MTLVertexFormatFloat3; break;
		case MTLDataTypeHalf2: format = MTLVertexFormatHalf2; break;
		case MTLDataTypeHalf4: format = MTLVertexFormatHalf4; break;
		case MTLDataTypeUInt: format = MTLVertexFormatUInt; break;
		case MTLDataTypeUInt2: format = MTLVertexFormatUInt2; break;
		case MTLDataTypeUInt4: format = MTLVertexFormatUInt4; break;
		case MTLDataTypeInt: format = MTLVertexFormatInt; break;
		case MTLDataTypeInt4: format = MTLVertexFormatInt4; break;
		default: break;
		}
		d = d ?: [MTLVertexDescriptor vertexDescriptor];
		d.attributes[a.attributeIndex].format = format;
		d.attributes[a.attributeIndex].offset = a.attributeIndex * 16;
		d.attributes[a.attributeIndex].bufferIndex = 30;
		d.layouts[30].stride = MAX(d.layouts[30].stride, (a.attributeIndex + 1) * 16);
	}
	return d;
}

- (void)count:(BOOL)good name:(NSString *)name why:(NSError *)error
{
	_done++;
	if (good) {
		_good++;
	} else {
		NSString *why = error.localizedDescription ?: @"no reason given";

		why = [[why componentsSeparatedByString:@"\n"].firstObject stringByReplacingOccurrencesOfString:name.lastPathComponent withString:@"…"];
		why = why.length > 120 ? [why substringToIndex:120] : why;
		if (_why[why] == nil) {
			say("%s: %s", name.UTF8String, why.UTF8String);
		}
		_why[why] = @(_why[why].unsignedIntValue + 1);
		_bad++;
	}
	[self show:name end:NO];
}

- (void)compile:(id<MTLLibrary>)library name:(NSString *)name of:(NSString *)framework with:(const char *)text
{
	NSError *error = nil;
	NSString *full = [framework stringByAppendingPathComponent:name];
	id<MTLFunction> function = [library newFunctionWithName:name];

	if (function.functionConstantsDictionary.count != 0) {
		function = [library newFunctionWithName:name constantValues:[self values:function of:text] error:&error];
	}
	if (function == nil) {
		[self count:NO name:full why:error];
		return;
	}
	if (function.functionType == MTLFunctionTypeKernel) {
		[self count:[_device newComputePipelineStateWithFunction:function error:&error] != nil name:full why:error];
		return;
	}
	MTLRenderPipelineDescriptor *d = [[MTLRenderPipelineDescriptor alloc] init];
	if (function.functionType == MTLFunctionTypeVertex) {
		d.vertexFunction = function;
		d.fragmentFunction = _fragment;
		d.vertexDescriptor = [self layout:function];
	} else {
		d.vertexFunction = _vertex;
		d.fragmentFunction = function;
	}
	d.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
	[self count:[_device newRenderPipelineStateWithDescriptor:d error:&error] != nil name:full why:error];
}

- (void)work
{
	@autoreleasepool {
		/* what draws the system's own screens, first; then every other library with ordinary shaders */
		NSArray<NSString *> *first = @[ @"QuartzCore", @"RenderBox", @"VideoToolbox", @"PencilKit", @"CoreImage" ];
		NSMutableArray<NSString *> *files = [NSMutableArray array];
		NSMutableArray *work = [NSMutableArray array];
		NSFileManager *manager = NSFileManager.defaultManager;

		_device = MTLCreateSystemDefaultDevice();
		NSString *tests = self_test(_device);
		dispatch_async(dispatch_get_main_queue(), ^{ self->_tests.text = tests; });
		if (_device == nil) {
			return;
		}
		id<MTLLibrary> scene = library_of(_device, scene_metallib, scene_metallib_len, @"scene.metallib");
		_vertex = [scene newFunctionWithName:@"scene_vertex"];
		_fragment = [scene newFunctionWithName:@"scene_fragment"];
		for (NSString *name in first) {
			for (NSString *root in @[ LIBRARIES ]) {
				NSString *file = [NSString stringWithFormat:@"%@/%@.framework/default.metallib", root, name];
				if ([manager fileExistsAtPath:file]) {
					[files addObject:file];
				}
			}
		}
		for (NSString *file in files) {
			NSError *error = nil;
			id<MTLLibrary> library = [_device newLibraryWithURL:[NSURL fileURLWithPath:file] error:&error];
			NSString *framework = file.stringByDeletingLastPathComponent.lastPathComponent.stringByDeletingPathExtension;

			if (library == nil) {
				say("%s: %s", framework.UTF8String, error.localizedDescription.UTF8String);
				continue;
			}
			for (NSString *name in library.functionNames) {
				if ([name isEqualToString:@"fixed_frag_lph_cph"]) {
					for (unsigned i = 0; i < sizeof(kFragFcvals) / sizeof(kFragFcvals[0]); i++) {
						[work addObject:@[ library, name, framework, [NSValue valueWithPointer:kFragFcvals[i]] ]];
					}
				} else {
					[work addObject:@[ library, name, framework, [NSValue valueWithPointer:""] ]];
				}
			}
			say("%s: %lu functions", framework.UTF8String, (unsigned long)library.functionNames.count);
		}
		_all = (unsigned)work.count;
		for (NSArray *one in work) {
			@autoreleasepool {
				@try {
					[self compile:one[0] name:one[1] of:one[2] with:[one[3] pointerValue]];
				} @catch (NSException *e) {
					[self count:NO name:one[1] why:[NSError errorWithDomain:@"shaders" code:1
									   userInfo:@{ NSLocalizedDescriptionKey: e.reason ?: @"an exception" }]];
				}
			}
			if (_done % 50 == 0) {
				say("%u of %u, %u not compiled, %.0f s", _done, _all, _bad, CACurrentMediaTime() - _began);
			}
		}
		[self show:@"done" end:YES];
		say("done: %u compiled, %u not, %.0f s", _good, _bad, CACurrentMediaTime() - _began);
	}
}
@end

@interface ShadersDelegate : UIResponder <UIApplicationDelegate>
@property (strong, nonatomic) UIWindow *window;
@end

@implementation ShadersDelegate
- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)options
{
	(void)options;
	application.idleTimerDisabled = YES;
	self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
	self.window.rootViewController = [[ShadersController alloc] init];
	[self.window makeKeyAndVisible];
	return YES;
}
@end

int
main(int argc, char *argv[])
{
	@autoreleasepool {
		if (argc > 1 && strcmp(argv[1], "--test") == 0) {
			sleep(argc > 2 ? (unsigned)atoi(argv[2]) : 0);
			(void)self_test(MTLCreateSystemDefaultDevice());
			return 0;
		}
		return UIApplicationMain(argc, argv, nil, NSStringFromClass([ShadersDelegate class]));
	}
}
