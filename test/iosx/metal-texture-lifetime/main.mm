/*
* Wire
* Copyright (C) 2026 Wire Swiss GmbH
*
* This program is free software: you can redistribute it and/or modify
* it under the terms of the GNU General Public License as published by
* the Free Software Foundation, either version 3 of the License, or
* (at your option) any later version.
*
* This program is distributed in the hope that it will be useful,
* but WITHOUT ANY WARRANTY; without even the implied warranty of
* MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
* GNU General Public License for more details.
*
* You should have received a copy of the GNU General Public License
* along with this program. If not, see <http://www.gnu.org/licenses/>.
*/

/*
 * Texture lifetime test for the iOS Metal video renderer.
 *
 * Compiles the production AVSVideoView_Metal.mm against real Metal and a
 * real CAMetalLayer; only the UIKit pieces and AVSFlowManager are stubbed.
 *
 * The device's -setFragmentTexture:atIndex: is hooked so that, while
 * render: binds the U plane, a decoder thread delivers a frame with a new
 * resolution through handleFrame:. The hook runs after render: has picked
 * the texture and before Metal retains it. A weak reference then tells
 * whether the texture handed to Metal is still alive.
 */

#import "AVSVideoView.h"
#import "AVSFlowManager.h"
#include "avs.h"
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <objc/runtime.h>
#include <stdio.h>
#include <unistd.h>


@implementation UIView

- (instancetype)init
{
	self = [super init];
	if (self) {
		CAMetalLayer *layer = [CAMetalLayer layer];

		layer.device = MTLCreateSystemDefaultDevice();
		layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
		_layer = layer;
		_bounds = CGRectMake(0, 0, 64, 48);
		_frame = _bounds;
	}
	return self;
}

@end


@implementation CADisplayLink

+ (instancetype)displayLinkWithTarget:(id)target selector:(SEL)selector
{
	return [self new];
}

- (void)addToRunLoop:(NSRunLoop *)loop forMode:(NSRunLoopMode)mode
{
}

- (void)invalidate
{
}

@end


@implementation UIScreen

+ (instancetype)mainScreen
{
	return [self new];
}

- (CGFloat)scale
{
	return 1;
}

@end


@implementation AVSFlowManager

+ (instancetype)getInstance
{
	return nil;
}

- (void)attachVideoView:(UIView *)view
{
}

- (void)detachVideoView:(UIView *)view
{
}

@end


static uint8_t small_y[64 * 48], small_u[32 * 24], small_v[32 * 24];
static uint8_t large_y[128 * 96], large_u[64 * 48], large_v[64 * 48];
static struct avs_vidframe small_frame, large_frame;

static AVSVideoView *race_view;
static BOOL race_armed;
static BOOL verify_luma;
static unsigned bound_frames;
static uint8_t bound_y[60];
static BOOL race_same_size;
static BOOL race_hit;
static BOOL race_texture_alive;
static dispatch_semaphore_t race_decoder_done;
static IMP orig_set_fragment_texture;

static unsigned failures;


static void check(BOOL ok, const char *name)
{
	printf("%s %s\n", ok ? "PASS" : "FAIL", name);
	if (!ok)
		failures++;
}


static void init_frame(struct avs_vidframe *f, int w, int h,
		       uint8_t *y, uint8_t *u, uint8_t *v)
{
	f->type = AVS_VIDFRAME_I420;
	f->w = w;
	f->h = h;
	f->y = y;
	f->u = u;
	f->v = v;
	f->ys = w;
	f->us = w / 2;
	f->vs = w / 2;
}


static void *texture_ivar(AVSVideoView *view, const char *name)
{
	Ivar ivar = class_getInstanceVariable([AVSVideoView class], name);

	return *(void **)((char *)(__bridge void *)view + ivar_getOffset(ivar));
}


static AVSVideoView *running_view(void)
{
	AVSVideoView *view = [AVSVideoView new];

	[view layoutSubviews];
	[view startRunning];
	[view handleFrame:&small_frame];

	return view;
}


static void hooked_set_fragment_texture(id encoder, SEL cmd,
					__unsafe_unretained id texture,
					NSUInteger index)
{
	if (verify_luma && index == 0 && bound_frames < sizeof(bound_y)) {
		[(id<MTLTexture>)texture getBytes:bound_y + bound_frames
			bytesPerRow:1 fromRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0];
		bound_frames++;
	}
	if (race_armed && index == 1) {
		__weak id bound = texture;

		race_armed = NO;
		race_hit = YES;

		race_decoder_done = dispatch_semaphore_create(0);
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			[race_view handleFrame:race_same_size ? &small_frame : &large_frame];
			dispatch_semaphore_signal(race_decoder_done);
		});
		/* A renderer holding _lock while binding blocks the decoder;
		 * don't wait for it forever.
		 */
		if (dispatch_semaphore_wait(race_decoder_done,
			dispatch_time(DISPATCH_TIME_NOW, 300 * NSEC_PER_MSEC)) == 0)
			dispatch_semaphore_signal(race_decoder_done);

		race_texture_alive = bound != nil;

		/* Never hand Metal a freed object. */
		if (!race_texture_alive)
			texture = nil;
	}

	((void (*)(id, SEL, id, NSUInteger))orig_set_fragment_texture)
		(encoder, cmd, texture, index);
}


static void hook_encoder(id<MTLDevice> device)
{
	MTLTextureDescriptor *desc;
	MTLRenderPassDescriptor *pass;
	id<MTLCommandBuffer> buffer;
	id<MTLRenderCommandEncoder> encoder;
	Method method;

	desc = [MTLTextureDescriptor
		texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
					     width:4
					    height:4
					 mipmapped:NO];
	desc.usage = MTLTextureUsageRenderTarget;
	pass = [MTLRenderPassDescriptor new];
	pass.colorAttachments[0].texture = [device newTextureWithDescriptor:desc];

	buffer = [[device newCommandQueue] commandBuffer];
	encoder = [buffer renderCommandEncoderWithDescriptor:pass];
	method = class_getInstanceMethod(object_getClass(encoder),
					 @selector(setFragmentTexture:atIndex:));
	[encoder endEncoding];

	orig_set_fragment_texture =
		method_setImplementation(method, (IMP)hooked_set_fragment_texture);
}


static void test_bound_texture_survives_resize(id<MTLDevice> device)
{
	hook_encoder(device);

	race_view = running_view();
	race_armed = YES;
	[race_view render:nil];

	if (race_hit)
		dispatch_semaphore_wait(race_decoder_done, DISPATCH_TIME_FOREVER);

	check(race_hit, "render: binds the U texture");
	check(race_hit && race_texture_alive,
	      "texture bound by render: survives a concurrent resolution change");

	[race_view stopRunning];
	usleep(100 * 1000); /* let the submitted command buffer complete */
}


static void test_same_size_keeps_textures(void)
{
	AVSVideoView *view = running_view();
	void *y = texture_ivar(view, "_yTexture");
	void *u = texture_ivar(view, "_uTexture");
	void *v = texture_ivar(view, "_vTexture");
	BOOL same;

	view.shouldFill = !view.shouldFill;
	[view handleFrame:&small_frame];
	same = texture_ivar(view, "_yTexture") == y
	    && texture_ivar(view, "_uTexture") == u
	    && texture_ivar(view, "_vTexture") == v;
	check(same, "scaling change keeps the textures");

	[view layoutSubviews];
	[view handleFrame:&small_frame];
	same = texture_ivar(view, "_yTexture") == y
	    && texture_ivar(view, "_uTexture") == u
	    && texture_ivar(view, "_vTexture") == v;
	check(same, "layout change keeps the textures");

	[view handleFrame:&large_frame];
	check(texture_ivar(view, "_uTexture") != u,
	      "resolution change replaces the textures");

	[view stopRunning];
}


@interface AVSVideoView (LifecycleTest)
- (void)applicationWillResignActive:(NSNotification *)notification;
- (void)applicationDidBecomeActive:(NSNotification *)notification;
@end

static unsigned presentations;
static IMP original_present;

static void count_present(id buffer, SEL cmd, id drawable)
{
	presentations++;
	((void (*)(id, SEL, id))original_present)(buffer, cmd, drawable);
}

static void install_counter(id<MTLDevice> device)
{
	id buffer = [[device newCommandQueue] commandBuffer];
	Method method = class_getInstanceMethod(object_getClass(buffer),
						@selector(presentDrawable:));
	original_present = method_setImplementation(method, (IMP)count_present);
}

static void drain(AVSVideoView *view)
{
	id<MTLCommandQueue> queue = [view valueForKey:@"commandQueue"];
	id<MTLCommandBuffer> fence = [queue commandBuffer];
	[fence commit];
	[fence waitUntilCompleted];
}

static void tick(AVSVideoView *view)
{
	@autoreleasepool {
		[view render:nil];
	}
}

static void test_resume(void)
{
	static uint8_t y[320 * 180], u[160 * 90], v[160 * 90];
	struct avs_vidframe frame = {};
	init_frame(&frame, 320, 180, y, u, v);
	AVSVideoView *views[6];
	for (int i = 0; i < 6; i++) {
		views[i] = [AVSVideoView new];
		views[i].bounds = CGRectMake(0, 0, 240, 240);
		[views[i] layoutSubviews];
		[views[i] startRunning];
		[views[i] handleFrame:&frame];
		tick(views[i]);
		drain(views[i]);
		[views[i] applicationWillResignActive:nil];
	}
	unsigned initial = presentations;
	for (int n = 0; n < 48; n++) {
		memset(y, n, sizeof(y));
		for (AVSVideoView *view : views) {
			[view handleFrame:&frame];
			tick(view);
		}
	}
	check(presentations == initial, "no background submission");
	for (AVSVideoView *view : views)
		[view applicationDidBecomeActive:nil];

	// Simulate 60 display ticks and three new frames per view after activation.
	uint64_t cpu = 0;
	uint64_t start = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
	for (int n = 0; n < 60; n++) {
		uint64_t before = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
		for (AVSVideoView *view : views) {
			if (n % 20 == 10) {
				memset(y, 48 + n, sizeof(y));
				[view handleFrame:&frame];
			}
			tick(view);
		}
		cpu += clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) - before;
		int64_t delay = (int64_t)(start + (n + 1) * 1000000000LL / 60) -
				(int64_t)clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
		if (delay > 0) usleep((useconds_t)(delay / 1000));
	}
	printf("RESUME requests=%u main_ms=%.3f elapsed_ms=%.3f\n",
		presentations - initial, cpu / 1e6,
		(clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - start) / 1e6);
	check(presentations - initial == 24, "one resume plus three fresh frames per view");
	for (AVSVideoView *view : views) {
		drain(view);
		[view stopRunning];
	}
}

static void test_layout(void)
{
	AVSVideoView *view = running_view();
	tick(view);
	drain(view);
	unsigned initial = presentations;
	view.bounds = CGRectMake(0, 0, 80, 48);
	[view layoutSubviews];
	for (int i = 0; i < 6; i++) {
		tick(view);
		drain(view);
	}
	printf("LAYOUT requests=%u\n", presentations - initial);
	check(presentations == initial + 1, "resize redraws the current frame once");
	initial = presentations;
	[view layoutSubviews];
	tick(view);
	check(presentations == initial, "unchanged bounds stay idle");
	[view stopRunning];
}


static void test_lifecycle_and_retry(void)
{
	AVSVideoView *view = [AVSVideoView new];
	unsigned initial = presentations;
	[view startRunning];
	[view layoutSubviews];
	tick(view);
	check(presentations == initial, "a view without video stays idle");
	[view handleFrame:&small_frame];
	CAMetalLayer *layer = [view valueForKey:@"metalLayer"];
	[view setValue:nil forKey:@"metalLayer"];
	tick(view);
	[view setValue:layer forKey:@"metalLayer"];
	tick(view);
	drain(view);
	tick(view);
	check(presentations == initial + 1, "failed drawable retries the pending frame exactly once");

	initial = presentations;
	view.bounds = CGRectMake(0, 0, 0, 0);
	[view layoutSubviews];
	[view handleFrame:&small_frame];
	tick(view);
	check(presentations == initial, "zero-size view keeps its pending frame");
	view.bounds = CGRectMake(0, 0, 64, 48);
	[view layoutSubviews];
	tick(view);
	drain(view);
	tick(view);
	check(presentations == initial + 1, "a valid surface redraws the retained frame");
	initial = presentations;
	[view stopRunning];
	tick(view);
	[view startRunning];
	tick(view);
	drain(view);
	tick(view);
	check(presentations == initial + 1, "reattachment presents the retained frame once");
	initial = presentations;
	view.fillRatio = 1.1;
	tick(view);
	drain(view);
	view.fillRatio = 1.1;
	tick(view);
	check(presentations == initial + 1, "fill ratio invalidates geometry only when changed");
	[view stopRunning];
}

static void test_same_size_upload_in_flight(void)
{
	race_view = running_view();
	// Trigger the existing upload hook during binding, without a resize.
	void *first = texture_ivar(race_view, "_yTexture");
	race_same_size = YES;
	race_armed = YES;
	race_hit = NO;
	unsigned initial = presentations;
	tick(race_view);
	if (race_hit)
		dispatch_semaphore_wait(race_decoder_done, DISPATCH_TIME_FOREVER);
	drain(race_view);
	check(race_hit && first != texture_ivar(race_view, "_yTexture"),
	      "concurrent upload leaves in-flight textures untouched");
	tick(race_view);
	drain(race_view);
	tick(race_view);
	check(presentations == initial + 2, "old completion preserves the newer frame");
	[race_view stopRunning];
}


static void test_latest_pixels(void)
{
	AVSVideoView *view = running_view();
	tick(view);
	drain(view);
	[view applicationWillResignActive:nil];
	for (int n = 0; n < 48; n++) {
		memset(small_y, n, sizeof(small_y));
		[view handleFrame:&small_frame];
	}
	verify_luma = YES;
	[view applicationDidBecomeActive:nil];
	for (int n = 0; n < 60; n++) {
		if (n % 20 == 10) {
			memset(small_y, 48 + n, sizeof(small_y));
			[view handleFrame:&small_frame];
		}
		tick(view);
		drain(view);
	}
	verify_luma = NO;
	const uint8_t expected[] = {47, 58, 78, 98};
	check(bound_frames == sizeof(expected) &&
	      !memcmp(bound_y, expected, sizeof(expected)),
	      "Metal binds the latest paused image and every fresh frame, in order");
	[view stopRunning];
}


int main(int argc, char **argv)
{
	@autoreleasepool {
		id<MTLDevice> device = MTLCreateSystemDefaultDevice();

		if (!device) {
			printf("SKIP no Metal device\n");
			return 0;
		}

		init_frame(&small_frame, 64, 48, small_y, small_u, small_v);
		init_frame(&large_frame, 128, 96, large_y, large_u, large_v);

		install_counter(device);
		test_resume();
		if (argc == 2 && !strcmp(argv[1], "--benchmark"))
			return failures ? 1 : 0;
		test_layout();
		test_same_size_keeps_textures();
		test_bound_texture_survives_resize(device);
		test_same_size_upload_in_flight();
		test_lifecycle_and_retry();
		test_latest_pixels();
	}

	printf("RESULT %u failure(s)\n", failures);

	return failures ? 1 : 0;
}
