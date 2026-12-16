
#import <MetalKit/MetalKit.h>

#import "AVSVideoView.h"
#import "AVSFlowManager.h"

#include "ShaderSource.h"

#include <re.h>
#include <avs.h>

#ifdef error
#undef error
#endif

@implementation AVSVideoView {
	id<MTLDevice> _metalDevice;
	CAMetalLayer *_metalLayer;
	id<MTLFunction> _vertexFunction;
	id<MTLFunction> _fragmentFunction;
	id<MTLCommandQueue> _commandQueue;

	BOOL _running;
	BOOL _paused;
	// The textures hold one latest frame, regardless of how many arrived.
	BOOL _needsDisplay;
	NSUInteger _textureReaders;

	MTLRenderPassDescriptor *_renderPassDescriptor;
	id<MTLRenderPipelineState> _pipelineState;

	// Textures.
	id<MTLTexture> _yTexture;
	id<MTLTexture> _uTexture;
	id<MTLTexture> _vTexture;

	CADisplayLink *_displayLink;

	int _oldRotation;
	int _oldWidth;
	int _oldHeight;

	NSLock *_lock;
	CGSize _viewFrame;
	BOOL _shouldFill;
	CGFloat _fillRatio;
}

+ (Class)layerClass
{
	return [CAMetalLayer class];
}


- (id)init
{
	NSError *err;

	NSLog(@"AVSVideoView_metal: init\n");
	
	self = [super init];
	if (self) {
		_lock = [[NSLock alloc] init];

		
		_metalDevice = MTLCreateSystemDefaultDevice();
		if (_metalDevice == nil) {
			NSLog(@"AVSVideoView_metal: no device");
			return nil;
		}
		[self setupLayer];

	
		NSLog(@"AVSVideoView_metal: compiling source...\n");
		id<MTLLibrary> metalLib = [_metalDevice newLibraryWithSource:g_ShaderSrc options:nil error:&err];
		if (metalLib == nil) {
			NSLog(@"AVSVideoView_metal: failed to compile shaders: %@\n", err.localizedDescription);
			return nil;
		}
		_vertexFunction = [metalLib newFunctionWithName:@"vertexPassthrough"];
		if (_vertexFunction == nil) {
			NSLog(@"AVSVideoView_metal: VertexShader failed\n");
		}
		else {
			NSLog(@"AVSVideoView_metal: VertexShader succeeded\n");
		}
		_fragmentFunction = [metalLib newFunctionWithName:@"fragmentColorConversion"];
		if (_fragmentFunction == nil) {
			NSLog(@"AVSVideoView_metal: FragmentShader failed\n");
		}
		else {
			NSLog(@"AVSVideoView_metal: FragmentShader succeeded\n");
		}

		MTLRenderPipelineDescriptor *pipelineDescriptor = [[MTLRenderPipelineDescriptor alloc] init];
		pipelineDescriptor.label = @"AVSPipeline";
		pipelineDescriptor.vertexFunction = _vertexFunction;
		pipelineDescriptor.fragmentFunction = _fragmentFunction;
		pipelineDescriptor.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
		pipelineDescriptor.depthAttachmentPixelFormat = MTLPixelFormatInvalid;		
		_pipelineState = [_metalDevice newRenderPipelineStateWithDescriptor:pipelineDescriptor error:&err];
		if (!_pipelineState) {
			NSLog(@"AVSVideoView_metal: pipeline state failed: %@\n", err);
		}

		_commandQueue = [_metalDevice newCommandQueue];

		_renderPassDescriptor = [MTLRenderPassDescriptor new];
		_renderPassDescriptor.colorAttachments[0].loadAction = MTLLoadActionClear;
		_renderPassDescriptor.colorAttachments[0].storeAction = MTLStoreActionStore;
		_renderPassDescriptor.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);

		NSLog(@"AVSVideoView-init: source compiled successfully\n");

		self.autoresizingMask =
			UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;

#if TARGET_OS_IPHONE
		[[NSNotificationCenter defaultCenter] addObserver:self
		      selector:@selector(applicationWillResignActive:)
		      name:UIApplicationWillResignActiveNotification 
		      object:NULL];
		[[NSNotificationCenter defaultCenter] addObserver:self
		      selector:@selector(applicationDidBecomeActive:)
		      name:UIApplicationDidBecomeActiveNotification
		      object:NULL];
#endif
		
	}
		
	return self;
}


- (void)setupLayer
{
	_metalLayer = (CAMetalLayer*) self.layer;
	_metalLayer.opaque = YES;
}

- (CALayer *)makeBackingLayer
{
	return [CAMetalLayer layer];
}

- (void)getVertexData:(float *)buffer
{
	CGSize frame = _viewFrame; //self.frame;
	float dw = (float)frame.width;
	float dh = (float)frame.height;
	
	float vw = _oldWidth;
	float vh = _oldHeight;

	float xscale = 1.0f;
	float yscale = 1.0f;

	if (dw == 0.0f || dh == 0.0f ||
	    vw == 0 || vh == 0) {
		return;
	}

	float da = dw / dh;
	float va = vw / vh;

	BOOL fill = _shouldFill;

	// 180 & 270 are double-flipped 0 & 90
	if (_oldRotation == 180 || _oldRotation == 270) {
		xscale = -1.0f;
		yscale = -1.0f;
	}

	// for 90 & 270 we should match width to height & vice versa
	if (_oldRotation == 90 || _oldRotation == 270) {
		va = 1.0f / va;
	}

	if (da / va < _fillRatio &&
	    va / da < _fillRatio) {
		fill = YES;
	}
	
	if (fill == (da > va)) {
		yscale *= da / va;
	}
	else {
		xscale *= va / da;
	}

	switch (_oldRotation) {
	case 0:
	case 180: {
		float values[16] = {
			-xscale,  yscale, 0.0f, 0.0f,
			 xscale,  yscale, 1.0f, 0.0f,
			-xscale, -yscale, 0.0f, 1.0f,
			 xscale, -yscale, 1.0f, 1.0f,
		};
		memcpy(buffer, values, sizeof(values));
	}
		break;

	case 90:
	case 270: {
		float values[16] = {
			 xscale,  yscale, 0.0f, 0.0f,
			 xscale, -yscale, 1.0f, 0.0f,
			-xscale,  yscale, 0.0f, 1.0f,
			-xscale, -yscale, 1.0f, 1.0f,
		};
		memcpy(buffer, values, sizeof(values));
	}
		break;
	
	default:
		break;
	}
}


- (BOOL)setupTexturesForFrame:(struct avs_vidframe *)frame
{
	if (frame->w < 2 || frame->h < 2)
		return NO;

	// An encoded draw owns the current planes until its GPU work completes.
	// Keep them immutable and allocate replacements only on overlap or resize.
	if (!_yTexture || _textureReaders || frame->w != _oldWidth || frame->h != _oldHeight) {
		MTLTextureDescriptor *desc = [MTLTextureDescriptor
			texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm
			width:frame->w height:frame->h mipmapped:NO];
		desc.usage = MTLTextureUsageShaderRead;
		id<MTLTexture> y = [_metalDevice newTextureWithDescriptor:desc];
		desc.width = frame->w / 2;
		desc.height = frame->h / 2;
		id<MTLTexture> u = [_metalDevice newTextureWithDescriptor:desc];
		id<MTLTexture> v = [_metalDevice newTextureWithDescriptor:desc];
		if (!y || !u || !v)
			return NO;
		_yTexture = y;
		_uTexture = u;
		_vTexture = v;
		_textureReaders = 0;
	}

	MTLRegion luma = MTLRegionMake2D(0, 0, frame->w, frame->h);
	MTLRegion chroma = MTLRegionMake2D(0, 0, frame->w / 2, frame->h / 2);
	[_yTexture replaceRegion:luma mipmapLevel:0 withBytes:frame->y bytesPerRow:frame->ys];
	[_uTexture replaceRegion:chroma mipmapLevel:0 withBytes:frame->u bytesPerRow:frame->us];
	[_vTexture replaceRegion:chroma mipmapLevel:0 withBytes:frame->v bytesPerRow:frame->vs];
	_oldWidth = frame->w;
	_oldHeight = frame->h;
	_oldRotation = frame->rotation;
	return YES;
}

// Called with _lock held.
- (BOOL)canRender
{
	return _running && !_paused && _needsDisplay && _yTexture &&
		_viewFrame.width > 0 && _viewFrame.height > 0;
}

- (void)render:(CADisplayLink*)displayLink
{
	[_lock lock];
	BOOL ready = [self canRender];
	[_lock unlock];
	if (!ready || !_pipelineState)
		return;

	// Acquiring a drawable can block. Leave uploads and dirty state alone
	// until the encoder is ready, so a failed attempt is retried next tick.
	id<CAMetalDrawable> drawable = [_metalLayer nextDrawable];
	if (!drawable)
		return;
	id<MTLCommandBuffer> commandBuffer = [_commandQueue commandBuffer];
	commandBuffer.label = @"AVSCommandBuffer";
	_renderPassDescriptor.colorAttachments[0].texture = drawable.texture;
	id<MTLRenderCommandEncoder> encoder =
		[commandBuffer renderCommandEncoderWithDescriptor:_renderPassDescriptor];
	_renderPassDescriptor.colorAttachments[0].texture = nil;
	if (!encoder)
		return;

	float vertices[16] = {};
	[_lock lock];
	if (![self canRender]) {
		[_lock unlock];
		[encoder endEncoding];
		return;
	}
	id<MTLTexture> y = _yTexture, u = _uTexture, v = _vTexture;
	[self getVertexData:vertices];
	_textureReaders++;
	_needsDisplay = NO;
	[_lock unlock];

	[commandBuffer addCompletedHandler:^(id<MTLCommandBuffer> buffer) {
		[_lock lock];
		// An old completion must never consume a newer upload or layout.
		if (self->_yTexture == y) {
			self->_textureReaders--;
			if (buffer.status == MTLCommandBufferStatusError)
				self->_needsDisplay = YES;
		}
		[_lock unlock];
	}];

	encoder.label = @"AVSEncoder";
	[encoder setRenderPipelineState:_pipelineState];
	[encoder setVertexBytes:vertices length:sizeof(vertices) atIndex:0];
	[encoder setFragmentTexture:y atIndex:0];
	[encoder setFragmentTexture:u atIndex:1];
	[encoder setFragmentTexture:v atIndex:2];
	[encoder drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
	[encoder endEncoding];
	[commandBuffer presentDrawable:drawable];
	[commandBuffer commit];
}

- (BOOL)handleFrame:(struct avs_vidframe *)frame
{
	@autoreleasepool {
		[_lock lock];
		if ([self setupTexturesForFrame:frame])
			_needsDisplay = YES;
		[_lock unlock];
	}
	return NO;
}


- (void)startRunning
{
	info("AVSVideoView_metal: startRunning on view: %p\n", self);
	
	[_lock lock];
	_needsDisplay = YES;
	if (_running) {
		[_lock unlock];
		return;
	}
	_running = YES;
	[_lock unlock];

	_displayLink =
		[CADisplayLink displayLinkWithTarget:self selector:@selector(render:)];
	[_displayLink addToRunLoop:[NSRunLoop currentRunLoop] forMode:NSDefaultRunLoopMode];
}

- (void)stopRunning
{
	[_lock lock];
	_running = NO;
	[_lock unlock];
	[_displayLink invalidate];
	_displayLink = nil;
}

- (void)applicationWillResignActive:(NSNotification *)notification
{
	[_lock lock];
	_paused = YES;
	[_lock unlock];
}

- (void)applicationDidBecomeActive:(NSNotification *)notification;
{
	[_lock lock];
	if (_paused)
		_needsDisplay = YES;
	_paused = NO;
	[_lock unlock];
}

- (void)didMoveToWindow
{
	AVSFlowManager *fm = [AVSFlowManager getInstance];

	info("didMoveToWindow self: %p window: %p flowmgr %p\n", self, self.window, fm);
	if (fm) {
		if (self.window) {
			[fm attachVideoView: self];
		}
		else {
			[fm detachVideoView: self];
		}
	}

	if (self.window) {
		[self startRunning];
	}
	else {
		[self stopRunning];
	}

}

- (BOOL)shouldAutorotateToInterfaceOrientation:(UIInterfaceOrientation)interfaceOrientation
{
	return YES;
}

- (void) setShouldFill:(BOOL)fill
{
	[_lock lock];
	if (_shouldFill != fill) {
		_shouldFill = fill;
		_needsDisplay = YES;
	}
	[_lock unlock];
}

- (BOOL)shouldFill
{
	[_lock lock];
	BOOL fill = _shouldFill;
	[_lock unlock];
	return fill;
}

- (void)setFillRatio:(CGFloat)ratio
{
	[_lock lock];
	if (_fillRatio != ratio) {
		_fillRatio = ratio;
		_needsDisplay = YES;
	}
	[_lock unlock];
}

- (CGFloat)fillRatio
{
	[_lock lock];
	CGFloat ratio = _fillRatio;
	[_lock unlock];
	return ratio;
}

- (void)layoutSubviews
{
	CGFloat scale = [UIScreen mainScreen].scale;
	CGSize size = self.bounds.size;
	CGSize pixels = CGSizeMake(size.width * scale, size.height * scale);
	[_lock lock];
	if (!CGSizeEqualToSize(_viewFrame, size) ||
	    !CGSizeEqualToSize(_metalLayer.drawableSize, pixels)) {
		_metalLayer.drawableSize = pixels;
		_viewFrame = size;
		_needsDisplay = YES;
	}
	[_lock unlock];

	info("layoutSubviews: bounds=%dx%d frame=%dx%d drawable=%dx%d scale=%f\n",
	     (int)self.bounds.size.width, (int)self.bounds.size.height,
	     (int)self.frame.size.width, (int)self.frame.size.height,
	     (int)_metalLayer.drawableSize.width, (int)_metalLayer.drawableSize.height,
	     scale);
}

-(void)dealloc
{
#if TARGET_OS_IPHONE
	[[NSNotificationCenter defaultCenter] removeObserver:self
	      name:UIApplicationWillResignActiveNotification 
	      object:NULL];
	[[NSNotificationCenter defaultCenter] removeObserver:self
	      name:UIApplicationDidBecomeActiveNotification
	      object:NULL];
#endif

	[[AVSFlowManager getInstance] detachVideoView: self];
}


@end
