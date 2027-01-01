# Upstream tests verify the stock drag physics. Keep them and their library
# together in the original source tree, separate from Safarium's motion policy.
set(LG_BUILD_DEMO OFF)
if(LG_BUILD_TESTS)
    # Visual Studio needs the test projects in the top-level solution.
    add_subdirectory("${LG_SOURCE_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/LiquidGlassCPP")
endif()

# Build the app, its platform library and Safarium tests with identical inline
# definitions. Give the private library its own target on every platform.
set(_glass_dir "${CMAKE_CURRENT_BINARY_DIR}/safarium-glass")
file(READ "${LG_SOURCE_DIR}/CMakeLists.txt" source_text)
string(REPLACE "LiquidGlass" "SafariumGlass" source_text "${source_text}")
if(APPLE)
    string(REPLACE "\"-framework QuartzCore\"" "\"-framework QuartzCore\"\n        \"-framework IOSurface\"" source_text "${source_text}")
endif()
file(CONFIGURE OUTPUT "${_glass_dir}/CMakeLists.txt" CONTENT "@source_text@" @ONLY)
file(GLOB _glass_files RELATIVE "${LG_SOURCE_DIR}" "${LG_SOURCE_DIR}/src/*")
foreach(source IN LISTS _glass_files)
    if((APPLE AND (source STREQUAL "src/platform_macos.mm" OR source STREQUAL "src/renderer_metal.mm")) OR
       (UNIX AND NOT APPLE AND source STREQUAL "src/renderer_gl.cpp"))
        continue()
    endif()
    if(NOT source MATCHES "/(control_elements|presentation)[.]inl$" AND NOT source STREQUAL "src/elements.hpp")
        configure_file("${LG_SOURCE_DIR}/${source}" "${_glass_dir}/${source}" COPYONLY)
    endif()
endforeach()

function(safarium_glass_setting original replacement)
    string(REPLACE "${original}" "${replacement}" result "${source_text}")
    if(result STREQUAL source_text)
        message(FATAL_ERROR "Review Safarium overrides for the new LiquidGlassCPP revision: ${original}")
    endif()
    set(source_text "${result}" PARENT_SCOPE)
endfunction()

if(APPLE)
    # AppKit uses the original mouse-down to make the hit window key, even
    # after NSApplicationDidBecomeActive. Consuming it earlier can leave the
    # app active with no key window. Decline only delivery to the content view.
    file(READ "${LG_SOURCE_DIR}/src/platform_macos.mm" source_text)
    # AppKit may already have changed keyWindow when it asks acceptsFirstMouse:.
    # Remember only the specific press that started in another browser window.
    safarium_glass_setting([=[@property (strong) NSMutableArray<NSEvent*>* firstClick;]=]
[=[@property (strong) NSMutableArray<NSEvent*>* firstClick;
@property (weak) NSEvent* browserSwitchClick;]=])
    safarium_glass_setting([=[            if (event.type == NSEventTypeLeftMouseDown) {
                auto p = [view ptFromEvent:event];]=]
[=[            if (event.type == NSEventTypeLeftMouseDown) {
                NSWindow* key = NSApp.keyWindow;
                view.browserSwitchClick = NSApp.isActive && key != self &&
                    [key.contentView isKindOfClass:GlassMetalView.class] ? event : nil;
                auto p = [view ptFromEvent:event];]=])
    safarium_glass_setting([=[- (BOOL)acceptsFirstMouse:(NSEvent*)event { return YES; }]=]
[=[- (BOOL)acceptsFirstMouse:(NSEvent*)event {
    if (event.type != NSEventTypeLeftMouseDown || (event.modifierFlags & NSEventModifierFlagControl)) return YES;
    if (event == self.browserSwitchClick) return YES;
    if (!self.app || !self.app->windowConfig().movableByTitlebar) return NO;
    const auto point = [self ptFromEvent:event];
    return self.app->isEmptyTitlebar(point.x, point.y);
}]=])
    # Live web pages use BackdropStyle::BehindWindowBlur solely to keep the top
    # toolbar inset clear in the Metal scene so SXNativeToolbarBackdropView shows
    # through over the opaque CEF underlay. Enabling NSVisualEffectView behind-window
    # blur and window.opaque = NO when hasUnderlay is true defeats WindowServer
    # occlusion culling and blurs the full window over every hidden app behind it.
    safarium_glass_setting([=[- (void)syncBehindWindowBlur:(BOOL)enabled darkMode:(BOOL)dark hasUnderlay:(BOOL)hasUnderlay {
    if (_behindWindowBlurInitialized && _behindWindowBlurActive == enabled &&
        _behindWindowBlurUnderlay == hasUnderlay &&
        ((!enabled && !hasUnderlay) || _behindWindowBlurDark == dark)) {
        return;
    }
    _behindWindowBlurInitialized = YES;
    _behindWindowBlurActive = enabled;
    _behindWindowBlurDark = dark;
    _behindWindowBlurUnderlay = hasUnderlay;
    if (enabled) {]=]
[=[- (void)syncBehindWindowBlur:(BOOL)enabled darkMode:(BOOL)dark hasUnderlay:(BOOL)hasUnderlay {
    const BOOL desktopBlur = enabled && !hasUnderlay;
    if (_behindWindowBlurInitialized && _behindWindowBlurActive == desktopBlur &&
        _behindWindowBlurUnderlay == hasUnderlay &&
        ((!desktopBlur && !hasUnderlay) || _behindWindowBlurDark == dark)) {
        return;
    }
    _behindWindowBlurInitialized = YES;
    _behindWindowBlurActive = desktopBlur;
    _behindWindowBlurDark = dark;
    _behindWindowBlurUnderlay = hasUnderlay;
    if (desktopBlur) {]=])
    safarium_glass_setting([=[    const BOOL behindBlurImmediate = (_drawList.backdrop.style == (uint32_t)lg::BackdropStyle::BehindWindowBlur);
    const BOOL darkImmediate = (_drawList.backdrop.darkMode != 0u);
    const BOOL hasUnderlayImmediate = (_drawList.underlayPunchoutRect.w > 0.f && _drawList.underlayPunchoutRect.h > 0.f);]=]
[=[    const BOOL darkImmediate = (_drawList.backdrop.darkMode != 0u);
    const BOOL hasUnderlayImmediate = (_drawList.underlayPunchoutRect.w > 0.f && _drawList.underlayPunchoutRect.h > 0.f);
    const BOOL behindBlurImmediate = !hasUnderlayImmediate &&
        (_drawList.backdrop.style == (uint32_t)lg::BackdropStyle::BehindWindowBlur);]=])
    safarium_glass_setting([=[    const BOOL behindBlur = (_drawList.backdrop.style == (uint32_t)lg::BackdropStyle::BehindWindowBlur);
    const BOOL darkBackdrop = (_drawList.backdrop.darkMode != 0u);
    const BOOL hasUnderlay = (_drawList.underlayPunchoutRect.w > 0.f && _drawList.underlayPunchoutRect.h > 0.f);]=]
[=[    const BOOL darkBackdrop = (_drawList.backdrop.darkMode != 0u);
    const BOOL hasUnderlay = (_drawList.underlayPunchoutRect.w > 0.f && _drawList.underlayPunchoutRect.h > 0.f);
    const BOOL behindBlur = !hasUnderlay &&
        (_drawList.backdrop.style == (uint32_t)lg::BackdropStyle::BehindWindowBlur);]=])
    safarium_glass_setting([=[@implementation GlassMetalSurfaceView
+ (Class)layerClass { return [CAMetalLayer class]; }
- (instancetype)initWithFrame:(NSRect)frame {
    self = [super initWithFrame:frame];
    if (self) {
        self.wantsLayer = YES;
        CAMetalLayer* ml = [CAMetalLayer layer];
        ml.opaque = YES;
        self.layer = ml;
        _metalLayer = ml;
    }
    return self;
}]=]
[=[@implementation GlassMetalSurfaceView
- (instancetype)initWithFrame:(NSRect)frame {
    self = [super initWithFrame:frame];
    if (self) {
        CALayer* host = [CALayer layer];
        host.opaque = NO;
        host.backgroundColor = nil;
        self.layer = host;
        self.wantsLayer = YES;
        CAMetalLayer* ml = [CAMetalLayer layer];
        ml.opaque = YES;
        ml.frame = self.bounds;
        [host addSublayer:ml];
        _metalLayer = ml;
    }
    return self;
}
- (void)setFrameSize:(NSSize)newSize {
    [super setFrameSize:newSize];
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    for (CALayer* sub in self.layer.sublayers) sub.frame = self.bounds;
    [CATransaction commit];
}
- (void)layout {
    [super layout];
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    for (CALayer* sub in self.layer.sublayers) sub.frame = self.bounds;
    [CATransaction commit];
}]=])
    # Hold native child-view and toolbar-backdrop geometry updates inside one
    # outer CATransaction with the Metal/IOSurface presentation so WindowServer
    # never composites a moved underlay before its matching Metal frame lands.
    safarium_glass_setting([=[    _popupList.clear();
    _drawList.popupTarget = &_popupList;
    _drawList.popupRoom = display ? std::max(0.0, NSMaxX(display.visibleFrame) - NSMaxX(self.window.frame)) : 0.0;
    lg::CursorShape prevCursor = effectiveCursorShape(_drawList);
    self.app->buildDrawList(_drawList, _renderer);]=]
[=[    struct FrameTxScope {
        bool committed = false;
        FrameTxScope() { [CATransaction begin]; }
        void commit() { if (!committed) { committed = true; [CATransaction commit]; } }
        ~FrameTxScope() { commit(); }
    } immediateFrameTx;
    _popupList.clear();
    _drawList.popupTarget = &_popupList;
    _drawList.popupRoom = display ? std::max(0.0, NSMaxX(display.visibleFrame) - NSMaxX(self.window.frame)) : 0.0;
    lg::CursorShape prevCursor = effectiveCursorShape(_drawList);
    self.app->buildDrawList(_drawList, _renderer);]=])
    safarium_glass_setting([=[    if (syncTxImmediate) [CATransaction commit];
    [CATransaction flush];]=]
[=[    if (syncTxImmediate) [CATransaction commit];
    immediateFrameTx.commit();
    [CATransaction flush];]=])
    safarium_glass_setting([=[    _popupList.clear();
    _drawList.popupTarget = &_popupList;
    _drawList.popupRoom = std::max(0.0, NSMaxX(self.window.screen.visibleFrame) - NSMaxX(self.window.frame));
    lg::CursorShape prevCursor = effectiveCursorShape(_drawList);
    self.app->buildDrawList(_drawList, _renderer);]=]
[=[    struct FrameTxScope {
        bool committed = false;
        FrameTxScope() { [CATransaction begin]; }
        void commit() { if (!committed) { committed = true; [CATransaction commit]; } }
        ~FrameTxScope() { commit(); }
    } displayFrameTx;
    _popupList.clear();
    _drawList.popupTarget = &_popupList;
    _drawList.popupRoom = std::max(0.0, NSMaxX(self.window.screen.visibleFrame) - NSMaxX(self.window.frame));
    lg::CursorShape prevCursor = effectiveCursorShape(_drawList);
    self.app->buildDrawList(_drawList, _renderer);]=])
    safarium_glass_setting([=[    if (syncTx) {
        [CATransaction commit];
        [CATransaction flush];
        metalLayer.presentsWithTransaction = prevPresents;
    }]=]
[=[    if (syncTx) [CATransaction commit];
    displayFrameTx.commit();
    if (syncTx) {
        [CATransaction flush];
        metalLayer.presentsWithTransaction = prevPresents;
    }]=])
    string(REPLACE "// Keep our click-through behavior on the actual first responder.\n" "" source_text "${source_text}")
    file(CONFIGURE OUTPUT "${_glass_dir}/src/platform_macos.mm" CONTENT "@source_text@" @ONLY)

    # Present transaction-synchronized frames through a sibling IOSurface CALayer.
    # CAMetalLayer's CAImageQueue can still latch a compositor tick behind sibling
    # NSView geometry updates even with presentsWithTransaction, exposing gaps
    # during sidebar slides and top overshoot.
    file(READ "${LG_SOURCE_DIR}/src/renderer_metal.mm" source_text)
    safarium_glass_setting([=[#import <QuartzCore/CAMetalLayer.h>]=]
[=[#import <QuartzCore/QuartzCore.h>
#import <IOSurface/IOSurface.h>]=])
    safarium_glass_setting([=[    ~Impl() { releaseAtlas(); }]=]
[=[    struct SyncSlot {
        IOSurfaceRef surface = nullptr;
        id<MTLTexture> texture = nil;
    };
    CALayer* syncLayer = nil;
    std::array<SyncSlot, 6> syncRing{};
    int syncW = 0, syncH = 0;
    std::shared_ptr<uint64_t> syncGen = std::make_shared<uint64_t>(0);

    void releaseSyncRing() {
        for (auto& slot : syncRing) {
            slot.texture = nil;
            if (slot.surface) {
                CFRelease(slot.surface);
                slot.surface = nullptr;
            }
        }
        syncW = syncH = 0;
    }

    SyncSlot* nextSyncSlot() {
        if (!device || !layer || !layer.superlayer || pixelW < 2 || pixelH < 2) return nullptr;
        if (syncW != pixelW || syncH != pixelH) releaseSyncRing();
        if (!syncLayer) {
            CALayer* sl = [CALayer layer];
            sl.opaque = layer.opaque;
            sl.contentsScale = scale;
            sl.frame = layer.frame;
            sl.geometryFlipped = layer.geometryFlipped;
            sl.contentsGravity = kCAGravityResize;
            sl.hidden = YES;
            sl.wantsExtendedDynamicRangeContent = YES;
            [layer.superlayer insertSublayer:sl above:layer];
            syncLayer = sl;
        }
        // Never overwrite an IOSurface still referenced by WindowServer or a
        // capture stream; reuse the first idle slot or allocate a new one.
        SyncSlot* empty = nullptr;
        for (auto& slot : syncRing) {
            if (slot.surface && slot.texture) {
                if (!IOSurfaceIsInUse(slot.surface)) return &slot;
            } else if (!empty) {
                empty = &slot;
            }
        }
        if (!empty) return nullptr;
        NSDictionary* props = @{
            (__bridge NSString*)kIOSurfaceWidth: @(pixelW),
            (__bridge NSString*)kIOSurfaceHeight: @(pixelH),
            (__bridge NSString*)kIOSurfaceBytesPerElement: @(8),
            (__bridge NSString*)kIOSurfacePixelFormat: @(0x52476841u) // 'RGhA' (64RGBAHalf)
        };
        IOSurfaceRef surf = IOSurfaceCreate((__bridge CFDictionaryRef)props);
        if (!surf) return nullptr;
        IOSurfaceSetValue(surf, kIOSurfaceColorSpace, kCGColorSpaceExtendedSRGB);
        MTLTextureDescriptor* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float
                                                                                        width:(NSUInteger)pixelW
                                                                                       height:(NSUInteger)pixelH
                                                                                    mipmapped:NO];
        desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> tex = [device newTextureWithDescriptor:desc iosurface:surf plane:0];
        if (!tex) {
            CFRelease(surf);
            return nullptr;
        }
        empty->surface = surf;
        empty->texture = tex;
        syncW = pixelW;
        syncH = pixelH;
        return empty;
    }

    ~Impl() {
        ++(*syncGen);
        releaseSyncRing();
        if (syncLayer) {
            [syncLayer removeFromSuperlayer];
            syncLayer = nil;
        }
        releaseAtlas();
    }]=])
    safarium_glass_setting([=[    void resetTargets(int pw, int ph) {
        pixelW = pw;
        pixelH = ph;
        sceneTex = midSceneTex = nil;
        hasParentSnapshot = false;
        sceneBlur = {};
    }]=]
[=[    void resetTargets(int pw, int ph) {
        pixelW = pw;
        pixelH = ph;
        sceneTex = midSceneTex = nil;
        hasParentSnapshot = false;
        sceneBlur = {};
        releaseSyncRing();
    }]=])
    safarium_glass_setting([=[    impl_->sceneBlur = {};
    impl_->popupBlur = {};
}]=]
[=[    impl_->sceneBlur = {};
    impl_->popupBlur = {};
    if (!impl_->syncLayer || impl_->syncLayer.isHidden) impl_->releaseSyncRing();
}]=])
    safarium_glass_setting([=[        if (impl_->pixelW < 2 || impl_->pixelH < 2) return false;
        id<CAMetalDrawable> drawable = [impl_->layer nextDrawable];
        if (!drawable) return false;

        float vpW = list.backdrop.viewportW;
        float vpH = list.backdrop.viewportH;

        id<MTLCommandBuffer> cb = [impl_->queue commandBuffer];
        if (!cb) return false;

        const bool hasPopup = list.popupTarget && list.popupTarget->popupFrame.w > 0;
        const bool hasPunchout = list.underlayPunchoutRect.w > 0.f && list.underlayPunchoutRect.h > 0.f && impl_->pipePunchout != nil;
        if (!hasPopup && impl_->popupSource) {
            impl_->popupSource = nil;
            impl_->popupBlur = {};
        }
        if ((hasPopup || hasPunchout) && !impl_->ensureTarget(impl_->sceneTex)) return false;
        id<MTLTexture> output = (hasPopup && !hasPunchout) ? impl_->sceneTex : drawable.texture;]=]
[=[        if (impl_->pixelW < 2 || impl_->pixelH < 2) return false;
        const bool needsCapture = !impl_->pendingCapturePath.empty() || bool(impl_->pendingHDRCompletion);
        const bool useSyncSurface = !needsCapture && impl_->layer.presentsWithTransaction && impl_->layer.superlayer != nil;
        id<CAMetalDrawable> drawable = nil;
        IOSurfaceRef syncSurface = nullptr;
        id<MTLTexture> targetTex = nil;
        if (useSyncSurface) {
            if (auto* slot = impl_->nextSyncSlot()) {
                syncSurface = slot->surface;
                targetTex = slot->texture;
            }
        }
        if (!targetTex) {
            drawable = [impl_->layer nextDrawable];
            if (!drawable) return false;
            targetTex = drawable.texture;
        }

        float vpW = list.backdrop.viewportW;
        float vpH = list.backdrop.viewportH;

        id<MTLCommandBuffer> cb = [impl_->queue commandBuffer];
        if (!cb) return false;

        const bool hasPopup = list.popupTarget && list.popupTarget->popupFrame.w > 0;
        const bool hasPunchout = list.underlayPunchoutRect.w > 0.f && list.underlayPunchoutRect.h > 0.f && impl_->pipePunchout != nil;
        if (!hasPopup && impl_->popupSource) {
            impl_->popupSource = nil;
            impl_->popupBlur = {};
        }
        if ((hasPopup || hasPunchout) && !impl_->ensureTarget(impl_->sceneTex)) return false;
        id<MTLTexture> output = (hasPopup && !hasPunchout) ? impl_->sceneTex : targetTex;]=])
    safarium_glass_setting([=[            id<MTLTexture> scratch = hasPopup || (privatePair && !last) ? drawable.texture : impl_->sceneTex;]=]
[=[            id<MTLTexture> scratch = hasPopup || (privatePair && !last) ? targetTex : impl_->sceneTex;]=])
    safarium_glass_setting([=[                auto fgEnc = begin(drawable.texture, MTLLoadActionDontCare);]=]
[=[                auto fgEnc = begin(targetTex, MTLLoadActionDontCare);]=])
    safarium_glass_setting([=[                    auto fgEnc = begin(drawable.texture, MTLLoadActionLoad);]=]
[=[                    auto fgEnc = begin(targetTex, MTLLoadActionLoad);]=])
    safarium_glass_setting([=[                copyScene(impl_->sceneTex, drawable.texture);]=]
[=[                copyScene(impl_->sceneTex, targetTex);]=])
    safarium_glass_setting([=[        const bool needsCapture = !impl_->pendingCapturePath.empty() || bool(impl_->pendingHDRCompletion);
        if (needsCapture) {
            // Read the FP16 scene before giving the drawable to the compositor.
            // Presentation can change the values used for SDR/HDR measurements.
            [cb commit];
        } else if (impl_->layer.presentsWithTransaction) {
            // Present within the transaction that also changed the window
            // geometry. Presenting via the command buffer is asynchronous.
            [cb commit];
            [cb waitUntilScheduled];
            [drawable present];
        } else {
            [cb presentDrawable:drawable];
            [cb commit];
        }

        if (waitForCompletion || needsCapture) {
            [cb waitUntilCompleted];
            bool ok = (cb.status == MTLCommandBufferStatusCompleted);
            if (needsCapture) {
                auto path = std::exchange(impl_->pendingCapturePath, {});
                auto stats = ok ? impl_->captureTexture(drawable.texture, path) : HDRFrameStats{};
                if (ok) [drawable present];
                auto complete = std::exchange(impl_->pendingHDRCompletion, {});
                if (complete) complete(stats);
            }
            if (waitForCompletion && onCompleted) onCompleted(ok);
            return ok;
        }
        return true;]=]
[=[        if (syncSurface) {
            [cb commit];
            [cb waitUntilCompleted];
            const bool ok = (cb.status == MTLCommandBufferStatusCompleted);
            if (ok && impl_->syncLayer) {
                ++(*impl_->syncGen);
                [CATransaction begin];
                [CATransaction setDisableActions:YES];
                impl_->syncLayer.frame = impl_->layer.frame;
                impl_->syncLayer.contentsScale = impl_->scale;
                impl_->syncLayer.opaque = impl_->layer.opaque;
                impl_->syncLayer.geometryFlipped = impl_->layer.geometryFlipped;
                impl_->syncLayer.contents = (__bridge id)syncSurface;
                impl_->syncLayer.hidden = NO;
                impl_->layer.opacity = 0.0f;
                [CATransaction commit];
            }
            if (waitForCompletion && onCompleted) onCompleted(ok);
            return ok;
        }
        if (needsCapture) {
            // Read the FP16 scene before giving the drawable to the compositor.
            // Presentation can change the values used for SDR/HDR measurements.
            [cb commit];
        } else if (impl_->layer.presentsWithTransaction) {
            // Present within the transaction that also changed the window
            // geometry. Presenting via the command buffer is asynchronous.
            [cb commit];
            [cb waitUntilScheduled];
            [drawable present];
        } else {
            if (impl_->syncLayer && !impl_->syncLayer.isHidden) {
                if (impl_->layer.opacity < 0.0005f) {
                    [CATransaction begin];
                    [CATransaction setDisableActions:YES];
                    impl_->layer.opacity = 0.001f;
                    [CATransaction commit];
                }
                const uint64_t expectedGen = *impl_->syncGen;
                auto genPtr = impl_->syncGen;
                __weak CALayer* weakSync = impl_->syncLayer;
                __weak CAMetalLayer* weakMl = impl_->layer;
                [drawable addPresentedHandler:^(id<MTLDrawable>) {
                    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 34 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
                        if (*genPtr != expectedGen) return;
                        CALayer* sl = weakSync;
                        CAMetalLayer* ml = weakMl;
                        if (!sl || !ml || sl.isHidden) return;
                        [CATransaction begin];
                        [CATransaction setDisableActions:YES];
                        ml.opacity = 1.0f;
                        sl.hidden = YES;
                        sl.contents = nil;
                        [CATransaction commit];
                        [CATransaction flush];
                    });
                }];
            }
            [cb presentDrawable:drawable];
            [cb commit];
        }

        if (waitForCompletion || needsCapture) {
            [cb waitUntilCompleted];
            bool ok = (cb.status == MTLCommandBufferStatusCompleted);
            if (needsCapture) {
                auto path = std::exchange(impl_->pendingCapturePath, {});
                auto stats = ok ? impl_->captureTexture(drawable.texture, path) : HDRFrameStats{};
                if (ok) [drawable present];
                auto complete = std::exchange(impl_->pendingHDRCompletion, {});
                if (complete) complete(stats);
            }
            if (waitForCompletion && onCompleted) onCompleted(ok);
            return ok;
        }
        return true;]=])
    file(CONFIGURE OUTPUT "${_glass_dir}/src/renderer_metal.mm" CONTENT "@source_text@" @ONLY)
elseif(UNIX)
    # Match the D3D11 width estimate for layout before renderer initialization.
    # init() clears the metrics cache before loading the actual FreeType faces.
    file(READ "${LG_SOURCE_DIR}/src/renderer_gl.cpp" source_text)
    safarium_glass_setting([=[        return impl_->getOrRasterizeText(text, sizePt, weight).advancePt;]=]
[=[        if (!impl_->ftLib) return float(text.size()) * sizePt * 0.52f;
        return impl_->getOrRasterizeText(text, sizePt, weight).advancePt;]=])
    file(CONFIGURE OUTPUT "${_glass_dir}/src/renderer_gl.cpp" CONTENT "@source_text@" @ONLY)
endif()

file(READ "${LG_SOURCE_DIR}/src/control_elements.inl" source_text)
safarium_glass_setting("liquidPressScale = 1.2f" "liquidPressScale = 1.f")
safarium_glass_setting("return detail::directionalStretch(offset / liquidTravel, .15f, .09f);" "return {1.f, 1.f};")
file(CONFIGURE OUTPUT "${_glass_dir}/src/control_elements.inl" CONTENT "@source_text@" @ONLY)

file(READ "${LG_SOURCE_DIR}/src/presentation.inl" source_text)
safarium_glass_setting("float maxStretch = 0.032f" "float maxStretch = 0.f")
file(CONFIGURE OUTPUT "${_glass_dir}/src/presentation.inl" CONTENT "@source_text@" @ONLY)

# Backport distant shine tracking until the pinned library includes it.
file(READ "${LG_SOURCE_DIR}/src/elements.hpp" source_text)
safarium_glass_setting([=[    } else {
        // The closest point on the inner box is the origin of the rounded cap.]=]
[=[    } else {
        // Keep short drags direct, then ease travel along flat edges with distance.
        const Vec2 center{s.cx, s.cy};
        const Vec2 offset = p - center;
        const float ox = std::max(0.f, std::abs(offset.x) - w);
        const float oy = std::max(0.f, std::abs(offset.y) - h);
        constexpr float direct = 24.f;
        if (ox * ox + oy * oy > direct * direct) {
            const float beyond = std::hypot(ox, oy) - direct;
            // The half-diagonal keeps the shortened ray outside the box.
            const float reach = std::hypot(w, h);
            p = center + offset * (reach / std::hypot(reach, beyond));
        }

        // The closest point on the inner box is the origin of the rounded cap.]=])
file(CONFIGURE OUTPUT "${_glass_dir}/src/elements.hpp" CONTENT "@source_text@" @ONLY)
unset(source_text)

function(safarium_add_private_glass)
    # The original subdirectory above owns the upstream test executables.
    set(LG_BUILD_TESTS OFF)
    set(LG_BUILD_STARTER OFF)
    add_subdirectory("${_glass_dir}" "${CMAKE_CURRENT_BINARY_DIR}/SafariumGlass" EXCLUDE_FROM_ALL)
endfunction()
safarium_add_private_glass()
