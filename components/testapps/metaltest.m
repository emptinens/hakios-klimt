/*
 * MetalTest.app: the same picture through Metal, as an application uses it: MTLCreateSystemDefaultDevice, a library of two
 * functions (scene_vertex.ll, scene_fragment.ll, packed by build.sh), a CAMetalLayer of the panel's own pixels.
 */
#import <Metal/Metal.h>
#include "app.h"
#include "scene_metallib.h"

@implementation SceneView {
	id<MTLDevice> _device;
	id<MTLCommandQueue> _queue;
	id<MTLRenderPipelineState> _pipeline;
	id<MTLBuffer> _buffer[3];
	dispatch_semaphore_t _free;
	unsigned _turn;
}

+ (Class)layerClass { return [CAMetalLayer class]; }

- (NSString *)prepare
{
	CAMetalLayer *layer = (CAMetalLayer *)self.layer;
	const CGFloat scale = UIScreen.mainScreen.nativeScale;
	MTLRenderPipelineDescriptor *d = [[MTLRenderPipelineDescriptor alloc] init];
	NSError *error = nil;
	id<MTLLibrary> library;
	dispatch_data_t data;

	_pixels = CGSizeMake(round(self.bounds.size.width * scale), round(self.bounds.size.height * scale));
	if ((_device = MTLCreateSystemDefaultDevice()) == nil) {
		return @"no Metal device";
	}
	data = dispatch_data_create(scene_metallib, scene_metallib_len, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
	if ((library = [_device newLibraryWithData:data error:&error]) == nil) {
		NSURL *file = [NSURL fileURLWithPath:[NSTemporaryDirectory() stringByAppendingPathComponent:@"scene.metallib"]];

		say("no library from memory (%s): from a file", error.localizedDescription.UTF8String);
		[[NSData dataWithBytesNoCopy:(void *)scene_metallib length:scene_metallib_len freeWhenDone:NO] writeToURL:file atomically:YES];
		library = [_device newLibraryWithURL:file error:&error];
	}
	if (library == nil) {
		return [NSString stringWithFormat:@"no Metal library: %@", error.localizedDescription];
	}
	d.label = @"testapp";
	d.vertexFunction = [library newFunctionWithName:@"scene_vertex"];
	d.fragmentFunction = [library newFunctionWithName:@"scene_fragment"];
	d.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
	if (d.vertexFunction == nil || d.fragmentFunction == nil) {
		return @"the Metal library has not its two functions";
	}
	if ((_pipeline = [_device newRenderPipelineStateWithDescriptor:d error:&error]) == nil) {
		return [NSString stringWithFormat:@"no Metal pipeline: %@", error.localizedDescription];
	}
	layer.device = _device;
	layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
	layer.framebufferOnly = YES;
	layer.opaque = YES;
	layer.contentsScale = scale;
	layer.drawableSize = _pixels;
	layer.maximumDrawableCount = 3;
	_queue = [_device newCommandQueue];
	for (unsigned i = 0; i < 3; i++) {
		_buffer[i] = [_device newBufferWithLength:SCENE_MOST * sizeof(struct scene_vertex) options:MTLResourceStorageModeShared];
	}
	_free = dispatch_semaphore_create(3);
	_ready = YES;
	return [NSString stringWithFormat:@"Metal\n%@", _device.name];
}

- (BOOL)drawAt:(double)seconds
{
	MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
	dispatch_semaphore_t free = _free;
	id<MTLRenderCommandEncoder> encoder;
	id<MTLCommandBuffer> commands;
	id<CAMetalDrawable> drawable;
	id<MTLBuffer> buffer;
	static BOOL said;
	unsigned n;

	if (dispatch_semaphore_wait(free, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC)) != 0) {
		say("three frames are not done after a second");
		return NO;
	}
	if ((drawable = [(CAMetalLayer *)self.layer nextDrawable]) == nil) {
		dispatch_semaphore_signal(free);
		return NO;
	}
	buffer = _buffer[_turn++ % 3];
	n = scene_make(buffer.contents, seconds, (float)_pixels.width, (float)_pixels.height);
	pass.colorAttachments[0].texture = drawable.texture;
	pass.colorAttachments[0].loadAction = MTLLoadActionClear;
	pass.colorAttachments[0].storeAction = MTLStoreActionStore;
	pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
	commands = [_queue commandBuffer];
	encoder = [commands renderCommandEncoderWithDescriptor:pass];
	[encoder setRenderPipelineState:_pipeline];
	[encoder setVertexBuffer:buffer offset:0 atIndex:0];
	[encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:n];
	[encoder endEncoding];
	[commands addCompletedHandler:^(id<MTLCommandBuffer> done) {
		if (done.error != nil && !said) {
			said = YES;
			say("a frame failed: %s", done.error.localizedDescription.UTF8String);
		}
		dispatch_semaphore_signal(free);
	}];
	[commands presentDrawable:drawable];
	[commands commit];
	return YES;
}
@end
