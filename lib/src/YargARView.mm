// license:GPLv3+
// YARG + VPX integration: ARKit camera, placement and buttons of the AR show mode. Compiled with ARC.

#import <ARKit/ARKit.h>
#import <AVFoundation/AVFoundation.h>
#import <UIKit/UIKit.h>
#include <mach/mach.h>

#include "YargARView.h"

#pragma mark - Camera image

// Shows ARKit's camera frames under the game's (transparent) Metal layer
@interface YargCameraView : UIView
- (void)show:(CVPixelBufferRef)image orientation:(UIInterfaceOrientation)orientation;
@end

@implementation YargCameraView
{
   AVSampleBufferDisplayLayer* _layer;
   CVPixelBufferRef _pending; // Held one frame, as the game's image reaches the screen later than the camera's
}

- (instancetype)initWithFrame:(CGRect)frame
{
   self = [super initWithFrame:frame];
   self.backgroundColor = UIColor.blackColor;
   self.clipsToBounds = YES;
   self.userInteractionEnabled = NO;
   _layer = [AVSampleBufferDisplayLayer layer];
   _layer.videoGravity = AVLayerVideoGravityResizeAspectFill;
   [self.layer addSublayer:_layer];
   return self;
}

- (void)dealloc
{
   if (_pending)
      CVPixelBufferRelease(_pending);
}

- (void)show:(CVPixelBufferRef)image orientation:(UIInterfaceOrientation)orientation
{
   // The sensor image is upright in landscape right
   CGFloat angle = 0;
   switch (orientation)
   {
   case UIInterfaceOrientationPortrait: angle = M_PI_2; break;
   case UIInterfaceOrientationPortraitUpsideDown: angle = -M_PI_2; break;
   case UIInterfaceOrientationLandscapeLeft: angle = M_PI; break;
   default: break;
   }
   const CGSize size = self.bounds.size;
   const BOOL sideways = UIInterfaceOrientationIsPortrait(orientation);
   [CATransaction begin];
   [CATransaction setDisableActions:YES];
   _layer.affineTransform = CGAffineTransformIdentity;
   _layer.bounds = sideways ? CGRectMake(0, 0, size.height, size.width) : CGRectMake(0, 0, size.width, size.height);
   _layer.position = CGPointMake(size.width / 2, size.height / 2);
   _layer.affineTransform = CGAffineTransformMakeRotation(angle);
   [CATransaction commit];

   CVPixelBufferRef shown = _pending;
   _pending = CVPixelBufferRetain(image);
   if (shown == nullptr)
      return;
   CMVideoFormatDescriptionRef format = nullptr;
   CMSampleBufferRef sample = nullptr;
   if (CMVideoFormatDescriptionCreateForImageBuffer(kCFAllocatorDefault, shown, &format) == noErr)
   {
      CMSampleTimingInfo timing = { kCMTimeInvalid, kCMTimeZero, kCMTimeInvalid };
      if (CMSampleBufferCreateReadyWithImageBuffer(kCFAllocatorDefault, shown, format, &timing, &sample) == noErr)
      {
         CFArrayRef attachments = CMSampleBufferGetSampleAttachmentsArray(sample, true);
         if (attachments && CFArrayGetCount(attachments) > 0)
            CFDictionarySetValue((CFMutableDictionaryRef)CFArrayGetValueAtIndex(attachments, 0), kCMSampleAttachmentKey_DisplayImmediately, kCFBooleanTrue);
         AVSampleBufferVideoRenderer* const renderer = _layer.sampleBufferRenderer;
         if (renderer.status == AVQueuedSampleBufferRenderingStatusFailed || renderer.requiresFlushToResumeDecoding)
            [renderer flush];
         [renderer enqueueSampleBuffer:sample];
         CFRelease(sample);
      }
      CFRelease(format);
   }
   CVPixelBufferRelease(shown);
}

@end

#pragma mark - Buttons

// Lets touches through to the game, except on its buttons, or everywhere while AR is on
@interface YargAROverlay : UIView
@property(nonatomic) BOOL capturesTouches;
@end

@implementation YargAROverlay
- (UIView*)hitTest:(CGPoint)point withEvent:(UIEvent*)event
{
   UIView* const hit = [super hitTest:point withEvent:event];
   return (hit == self && !self.capturesTouches) ? nil : hit;
}
@end

@interface YargARController : NSObject <ARSessionDelegate>
@end

@implementation YargARController
{
   CAMetalLayer* _metalLayer;
   UIView* _metalView;
   UIColor* _savedBackground;
   BOOL _savedViewOpaque;
   BOOL _savedLayerOpaque;

   YargAROverlay* _overlay;
   YargCameraView* _camera;
   UIButton* _arButton;
   UIButton* _modeButton;
   UIStackView* _bar;
   UILabel* _demoLabel;
   UILabel* _hint;
   UIButton* _placeButton;
   UIButton* _sizeButton;
   NSArray<UIButton*>* _toggles;

   ARSession* _session;
   NSTimeInterval _lastTimestamp;
   CFTimeInterval _lastFrameTime;
   BOOL _on;
   BOOL _play;
   BOOL _placed;
   BOOL _foundFloor;
   simd_float3 _position;
   float _yaw;
   float _yawOffset;
   float _scale;
   YargARPose _pose;
   BOOL _hasPose;
}

static NSArray<NSString*>* ToggleNames() { return @[ @"Lights", @"Sound", @"Coils", @"Cabinet" ]; }

- (UIButton*)buttonWithTitle:(NSString*)title action:(SEL)action
{
   UIButtonConfiguration* const config = [UIButtonConfiguration grayButtonConfiguration];
   config.title = title;
   config.baseForegroundColor = UIColor.whiteColor;
   config.background.backgroundColor = [UIColor colorWithWhite:0 alpha:0.55];
   config.contentInsets = NSDirectionalEdgeInsetsMake(9, 11, 9, 11);
   UIButton* const button = [UIButton buttonWithConfiguration:config primaryAction:nil];
   [button addTarget:self action:action forControlEvents:UIControlEventTouchUpInside];
   button.titleLabel.adjustsFontSizeToFitWidth = YES;
   return button;
}

- (void)setTitle:(NSString*)title of:(UIButton*)button
{
   UIButtonConfiguration* const config = button.configuration;
   config.title = title;
   button.configuration = config;
}

- (void)attach:(CAMetalLayer*)metalLayer
{
   if (_overlay != nil && _metalLayer == metalLayer && _overlay.superview != nil)
      return;
   if (![metalLayer.delegate isKindOfClass:UIView.class])
      return;
   UIView* const metalView = (UIView*)metalLayer.delegate;
   UIView* const host = metalView.window.rootViewController.view;
   if (host == nil || !ARWorldTrackingConfiguration.isSupported)
      return;
   _metalLayer = metalLayer;
   _metalView = metalView;
   _scale = 1.f;

   _overlay = [[YargAROverlay alloc] initWithFrame:host.bounds];
   _overlay.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
   _overlay.multipleTouchEnabled = YES;
   [host addSubview:_overlay];

   _arButton = [self buttonWithTitle:@"AR" action:@selector(toggleAR)];
   _arButton.alpha = 0.6;
   _arButton.translatesAutoresizingMaskIntoConstraints = NO;
   [_overlay addSubview:_arButton];
   _modeButton = [self buttonWithTitle:@"Play" action:@selector(toggleMode)];
   _modeButton.translatesAutoresizingMaskIntoConstraints = NO;
   [_overlay addSubview:_modeButton];

   _demoLabel = [[UILabel alloc] init];
   _demoLabel.textColor = UIColor.whiteColor;
   _demoLabel.font = [UIFont boldSystemFontOfSize:17];
   _demoLabel.textAlignment = NSTextAlignmentCenter;
   _demoLabel.adjustsFontSizeToFitWidth = YES;
   UIStackView* const demos = [[UIStackView alloc] initWithArrangedSubviews:@[ [self buttonWithTitle:@"◀" action:@selector(previousDemo)], _demoLabel, [self buttonWithTitle:@"▶" action:@selector(nextDemo)] ]];
   demos.spacing = 8;
   [demos.arrangedSubviews.firstObject.widthAnchor constraintEqualToConstant:60].active = YES;
   [demos.arrangedSubviews.lastObject.widthAnchor constraintEqualToConstant:60].active = YES;

   NSMutableArray<UIButton*>* const toggles = [NSMutableArray array];
   for (NSString* name in ToggleNames())
   {
      UIButton* const button = [self buttonWithTitle:name action:@selector(toggle:)];
      button.tag = (NSInteger)toggles.count;
      [toggles addObject:button];
   }
   _toggles = toggles;
   UIStackView* const toggleRow = [[UIStackView alloc] initWithArrangedSubviews:toggles];
   toggleRow.spacing = 6;
   toggleRow.distribution = UIStackViewDistributionFillProportionally;

   _placeButton = [self buttonWithTitle:@"Place here" action:@selector(place)];
   _sizeButton = [self buttonWithTitle:@"Life size" action:@selector(changeSize)];
   UIStackView* const placeRow = [[UIStackView alloc] initWithArrangedSubviews:@[ _placeButton, _sizeButton ]];
   placeRow.spacing = 6;
   placeRow.distribution = UIStackViewDistributionFillEqually;

   _hint = [[UILabel alloc] init];
   _hint.textColor = UIColor.whiteColor;
   _hint.font = [UIFont systemFontOfSize:14];
   _hint.numberOfLines = 0;
   _hint.textAlignment = NSTextAlignmentCenter;
   _hint.shadowColor = UIColor.blackColor;

   _bar = [[UIStackView alloc] initWithArrangedSubviews:@[ _hint, demos, toggleRow, placeRow ]];
   _bar.axis = UILayoutConstraintAxisVertical;
   _bar.spacing = 8;
   _bar.hidden = YES;
   _bar.translatesAutoresizingMaskIntoConstraints = NO;
   [_overlay addSubview:_bar];

   UILayoutGuide* const safe = _overlay.safeAreaLayoutGuide;
   NSLayoutConstraint* const wide = [_bar.widthAnchor constraintEqualToAnchor:safe.widthAnchor constant:-24];
   wide.priority = UILayoutPriorityDefaultHigh;
   [NSLayoutConstraint activateConstraints:@[
      [_arButton.topAnchor constraintEqualToAnchor:safe.topAnchor constant:4],
      [_arButton.trailingAnchor constraintEqualToAnchor:safe.trailingAnchor constant:-8],
      [_modeButton.topAnchor constraintEqualToAnchor:_arButton.topAnchor],
      [_modeButton.trailingAnchor constraintEqualToAnchor:_arButton.leadingAnchor constant:-8],
      [_bar.bottomAnchor constraintEqualToAnchor:safe.bottomAnchor constant:-10],
      [_bar.centerXAnchor constraintEqualToAnchor:safe.centerXAnchor],
      [_bar.widthAnchor constraintLessThanOrEqualToConstant:480], wide,
   ]];

   [_overlay addGestureRecognizer:[[UIRotationGestureRecognizer alloc] initWithTarget:self action:@selector(rotate:)]];
   [self refresh];
}

- (void)detach
{
   [self setOn:NO];
   [_overlay removeFromSuperview];
   _overlay = nil;
   _metalLayer = nil;
   _metalView = nil;
}

- (void)refresh
{
   _demoLabel.text = @(YargAR_DemoName());
   [self setTitle:_on ? @"Exit AR" : @"AR" of:_arButton];
   [self setTitle:_placed ? @"Move" : @"Place here" of:_placeButton];
   [self setTitle:_scale == 1.f ? @"Life size" : @"Tabletop size" of:_sizeButton];
   _arButton.alpha = _on ? 1.0 : 0.6;
   [self setTitle:_play ? @"AR tools" : @"Play" of:_modeButton];
   _modeButton.hidden = !_on;
   _modeButton.alpha = _play ? 0.6 : 1.0;
   if (_play)
      _arButton.alpha = 0.6;
   _bar.hidden = !_on || _play;
   _overlay.capturesTouches = _on && !_play; // While playing, touches go to VPX's own zones
}

- (void)refreshHint
{
   NSString* text = @"";
   if (!_hasPose)
      text = @"Starting the camera…";
   else if (!_placed)
      text = _foundFloor ? @"Aim where the machine should stand, then tap Place here. Two fingers turn it." : @"Point at the floor and move the phone slowly.";
   if (![_hint.text isEqualToString:text])
      _hint.text = text;
}

#pragma mark Actions

- (void)toggleAR { [self setOn:!_on]; }

- (void)toggleMode
{
   _play = !_play;
   if (_play)
      _placed = YES; // Stop following the phone
   YargAR_OnPlay(_play);
   [self refresh];
}

- (void)previousDemo
{
   YargAR_OnStepDemo(-1);
   [self refresh];
}

- (void)nextDemo
{
   YargAR_OnStepDemo(1);
   [self refresh];
}

- (void)toggle:(UIButton*)button { button.alpha = YargAR_OnToggle((int)button.tag) ? 1.0 : 0.45; }

- (void)place
{
   _placed = !_placed && _foundFloor;
   [self refresh];
}

- (void)changeSize
{
   _scale = _scale == 1.f ? 0.25f : 1.f;
   [self refresh];
}

- (void)rotate:(UIRotationGestureRecognizer*)gesture
{
   if (!_on)
      return;
   if (_placed)
      _yaw -= (float)gesture.rotation;
   else
      _yawOffset -= (float)gesture.rotation;
   gesture.rotation = 0;
}

#pragma mark Session

- (void)setOn:(BOOL)on
{
   if (on == _on)
      return;
   _on = on;
   _hasPose = NO;
   _lastTimestamp = 0;
   if (on)
   {
      _placed = NO;
      _foundFloor = NO;
      _yawOffset = 0;
      _savedLayerOpaque = _metalLayer.opaque;
      _savedViewOpaque = _metalView.opaque;
      _savedBackground = _metalView.backgroundColor;
      _camera = [[YargCameraView alloc] initWithFrame:_metalView.frame];
      _camera.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
      if (_metalView.superview != nil)
         [_metalView.superview insertSubview:_camera belowSubview:_metalView];
      _session = [[ARSession alloc] init];
      _session.delegate = self;
      ARWorldTrackingConfiguration* const config = [[ARWorldTrackingConfiguration alloc] init];
      config.planeDetection = ARPlaneDetectionHorizontal;
      [_session runWithConfiguration:config];
   }
   else
   {
      [_session pause];
      _session = nil;
      [_camera removeFromSuperview];
      _camera = nil;
      _metalLayer.opaque = _savedLayerOpaque;
      _metalView.opaque = _savedViewOpaque;
      _metalView.backgroundColor = _savedBackground;
   }
   _play = NO;
   YargAR_OnPlay(NO);
   YargAR_OnActive(on);
   [self refresh];
   [self refreshHint];
}

- (void)session:(ARSession*)session didFailWithError:(NSError*)error
{
   NSLog(@"[ar] session failed: %@", error);
   dispatch_async(dispatch_get_main_queue(), ^{
      if (!self->_on)
         return;
      [self setOn:NO];
      NSString* const message = error.code == ARErrorCodeCameraUnauthorized ? @"Allow the camera for this app in the iPhone's Settings, then try again." : error.localizedDescription;
      UIAlertController* const alert = [UIAlertController alertControllerWithTitle:@"AR could not start" message:message preferredStyle:UIAlertControllerStyleAlert];
      [alert addAction:[UIAlertAction actionWithTitle:@"OK" style:UIAlertActionStyleDefault handler:nil]];
      [self->_overlay.window.rootViewController presentViewController:alert animated:YES completion:nil];
   });
}

- (void)followFloor:(ARFrame*)frame
{
   // Middle of the screen, a bit low so that a whole machine fits above it
   const simd_float4x4 camera = simd_inverse([frame.camera viewMatrixForOrientation:_overlay.window.windowScene.interfaceOrientation]);
   const simd_float3 origin = camera.columns[3].xyz;
   const simd_float3 direction = simd_normalize(simd_mul(camera, simd_make_float4(0.f, -0.15f, -1.f, 0.f)).xyz);
   ARRaycastQuery* const query = [[ARRaycastQuery alloc] initWithOrigin:origin direction:direction allowingTarget:ARRaycastTargetEstimatedPlane alignment:ARRaycastTargetAlignmentHorizontal];
   ARRaycastResult* const hit = [_session raycast:query].firstObject;
   if (hit != nil)
   {
      _position = hit.worldTransform.columns[3].xyz;
      _foundFloor = YES;
   }
   else if (!_foundFloor)
   {
      // Nothing yet: guess a floor 1.4 m under the phone, 2 m ahead
      simd_float3 ahead = simd_make_float3(direction.x, 0.f, direction.z);
      ahead = simd_length(ahead) > 0.01f ? simd_normalize(ahead) : simd_make_float3(0.f, 0.f, -1.f);
      _position = simd_make_float3(origin.x, origin.y - 1.4f, origin.z) + 2.f * ahead;
   }
   _yaw = atan2f(origin.x - _position.x, origin.z - _position.z) + _yawOffset; // Player side toward the phone
}

- (BOOL)hasNewFrame
{
   if (CACurrentMediaTime() - _lastFrameTime > 0.05)
      return YES; // Camera late or interrupted: keep drawing
   ARFrame* const frame = _session.currentFrame;
   return frame == nil || frame.timestamp != _lastTimestamp;
}

- (BOOL)getPose:(YargARPose*)pose
{
   if (!_on)
      return NO;
   // The renderer may recreate its swapchain: keep it see-through
   _metalLayer.opaque = NO;
   _metalView.opaque = NO;
   _metalView.backgroundColor = UIColor.clearColor;

   ARFrame* const frame = _session.currentFrame;
   if (frame != nil && frame.timestamp != _lastTimestamp)
   {
      _lastTimestamp = frame.timestamp;
      _lastFrameTime = CACurrentMediaTime();
      const UIInterfaceOrientation orientation = _overlay.window.windowScene.interfaceOrientation;
      if (!_placed)
         [self followFloor:frame];
      const simd_float4x4 view = [frame.camera viewMatrixForOrientation:orientation];
      const simd_float4x4 proj = [frame.camera projectionMatrixForOrientation:orientation viewportSize:_metalView.bounds.size zNear:0.05 zFar:15.0];
      memcpy(_pose.view, &view, sizeof(_pose.view));
      _pose.focalX = proj.columns[0][0];
      _pose.focalY = proj.columns[1][1];
      _pose.offsetX = proj.columns[2][0];
      _pose.offsetY = proj.columns[2][1];
      [_camera show:frame.capturedImage orientation:orientation];
      _hasPose = YES;
   }
   [self refreshHint];
   if (!_hasPose)
      return NO;
   _pose.position[0] = _position.x;
   _pose.position[1] = _position.y;
   _pose.position[2] = _position.z;
   _pose.yaw = _yaw;
   _pose.scale = _scale;
   *pose = _pose;
   return YES;
}

@end

#pragma mark - C interface

static YargARController* s_controller = nil;

extern "C" void YargARView_Attach(void* metalLayer)
{
   if (metalLayer == nullptr)
      return;
   if (s_controller == nil)
      s_controller = [[YargARController alloc] init];
   [s_controller attach:(__bridge CAMetalLayer*)metalLayer];
}

extern "C" void YargARView_Detach()
{
   [s_controller detach];
   s_controller = nil;
}

extern "C" int YargARView_HasNewFrame()
{
   @autoreleasepool
   {
      return s_controller == nil || [s_controller hasNewFrame] ? 1 : 0;
   }
}

extern "C" void YargARView_GetStats(YargARStats* stats)
{
   task_vm_info_data_t info = {};
   mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
   const kern_return_t result = task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &count);
   stats->memoryMB = result == KERN_SUCCESS ? (float)((double)info.phys_footprint / (1024. * 1024.)) : 0.f;
   stats->thermalState = (int)NSProcessInfo.processInfo.thermalState;
}

extern "C" int YargARView_GetPose(YargARPose* pose)
{
   @autoreleasepool
   {
      return [s_controller getPose:pose] ? 1 : 0;
   }
}
