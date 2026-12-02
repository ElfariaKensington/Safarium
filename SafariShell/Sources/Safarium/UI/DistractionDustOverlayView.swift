import AppKit
import Metal
import QuartzCore
import simd

/// Native AppKit Metal-backed HDR white sand-cloud disintegration overlay for Safari's
/// "Hide Distracting Items". Mounted in `mainPaneView` directly above web content and below
/// the floating Liquid Glass toolbar so luminous HDR white sand billows naturally behind the glass.
final class DistractionDustOverlayView: NSView {
    private struct GPUParticle {
        var origin: SIMD2<Float>     // start position in view points (top-left origin)
        var velocity: SIMD2<Float>   // base drift velocity (pt/s)
        var seed: SIMD4<Float>       // x: delay, y: life, z: phase, w: pointSize (pt)
        var style: SIMD4<Float>      // x: peakAlpha, y: exposure, z: softness (0=crisp grain, 1=mist puff), w: kind (0=HDR white, 1=frosted silver-white, 2=mist puff, 3=sky rim)
    }

    private struct Uniforms {
        var viewportSize: SIMD2<Float>
        var elapsed: Float
        var backingScale: Float
        var seedOffset: Float
        var pad0: Float
        var pad1: Float
        var pad2: Float
    }

    private struct Burst {
        let startTime: CFTimeInterval
        let buffer: MTLBuffer
        let particleCount: Int
        let maxDuration: Double
        let seedOffset: Float
    }

    /// Ultra-fast deterministic PRNG so spawning 60,000–80,000 particles takes < 2ms on the main thread.
    private struct FastRNG {
        var state: UInt64

        init() {
            var s = UInt64.random(in: 1...UInt64.max)
            if s == 0 { s = 0x9E3779B97F4A7C15 }
            self.state = s
        }

        mutating func nextUInt64() -> UInt64 {
            state ^= state >> 12
            state ^= state << 25
            state ^= state >> 27
            return state &* 0x2545F4914F6CDD1D
        }

        mutating func nextUnit() -> Float {
            Float(nextUInt64() >> 40) * (1.0 / 16777216.0)
        }

        mutating func range(_ lo: Float, _ hi: Float) -> Float {
            lo + (hi - lo) * nextUnit()
        }
    }

    private var metalDevice: MTLDevice?
    private var commandQueue: MTLCommandQueue?
    private var pipelineState: MTLRenderPipelineState?
    private var metalLayerRef: CAMetalLayer?

    private var bursts: [Burst] = []
    private var animationTimer: Timer?
    private var currentHeadroom: CGFloat = 1.85

    override var isFlipped: Bool { true }
    override var isOpaque: Bool { false }
    override func hitTest(_ point: NSPoint) -> NSView? { nil }

    override func makeBackingLayer() -> CALayer {
        if let device = MTLCreateSystemDefaultDevice() {
            let layer = CAMetalLayer()
            layer.device = device
            layer.pixelFormat = .rgba16Float
            layer.colorspace = CGColorSpace(name: CGColorSpace.extendedLinearSRGB)
            layer.wantsExtendedDynamicRangeContent = true
            layer.isOpaque = false
            layer.backgroundColor = NSColor.clear.cgColor
            layer.masksToBounds = false
            layer.framebufferOnly = true
            layer.presentsWithTransaction = false
            layer.allowsNextDrawableTimeout = true
            if #available(macOS 26.0, *) {
                layer.preferredDynamicRange = .constrainedHigh
            }
            self.metalDevice = device
            self.metalLayerRef = layer
            return layer
        }
        let fallback = CALayer()
        fallback.backgroundColor = NSColor.clear.cgColor
        fallback.masksToBounds = false
        return fallback
    }

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        wantsLayer = true
        layerContentsRedrawPolicy = .duringViewResize
        isHidden = true
    }

    required init?(coder: NSCoder) {
        fatalError("init(coder:) has not been implemented")
    }

    deinit {
        animationTimer?.invalidate()
    }

    override func layout() {
        super.layout()
        updateDrawableMetrics()
    }

    override func viewDidChangeBackingProperties() {
        super.viewDidChangeBackingProperties()
        updateDrawableMetrics()
    }

    private func updateDrawableMetrics() {
        guard let metalLayer = metalLayerRef else { return }
        let scale = window?.backingScaleFactor ?? NSScreen.main?.backingScaleFactor ?? 2.0
        if metalLayer.contentsScale != scale {
            metalLayer.contentsScale = scale
        }
        let targetW = max(1, Int((bounds.width * scale).rounded()))
        let targetH = max(1, Int((bounds.height * scale).rounded()))
        if Int(metalLayer.drawableSize.width) != targetW || Int(metalLayer.drawableSize.height) != targetH {
            metalLayer.drawableSize = CGSize(width: targetW, height: targetH)
        }
    }

    private func ensureMetalPipeline() -> Bool {
        if pipelineState != nil && commandQueue != nil { return true }
        guard let device = metalDevice ?? (layer as? CAMetalLayer)?.device ?? MTLCreateSystemDefaultDevice() else {
            return false
        }
        metalDevice = device
        if commandQueue == nil {
            commandQueue = device.makeCommandQueue()
        }
        guard commandQueue != nil else { return false }

        do {
            let library = try device.makeLibrary(source: Self.metalShaderSource, options: nil)
            guard let vertexFn = library.makeFunction(name: "dustVertex"),
                  let fragmentFn = library.makeFunction(name: "dustFragment") else {
                return false
            }

            let desc = MTLRenderPipelineDescriptor()
            desc.vertexFunction = vertexFn
            desc.fragmentFunction = fragmentFn
            desc.colorAttachments[0].pixelFormat = .rgba16Float
            desc.colorAttachments[0].isBlendingEnabled = true
            desc.colorAttachments[0].rgbBlendOperation = .add
            desc.colorAttachments[0].alphaBlendOperation = .add
            desc.colorAttachments[0].sourceRGBBlendFactor = .one
            desc.colorAttachments[0].destinationRGBBlendFactor = .oneMinusSourceAlpha
            desc.colorAttachments[0].sourceAlphaBlendFactor = .one
            desc.colorAttachments[0].destinationAlphaBlendFactor = .oneMinusSourceAlpha

            pipelineState = try device.makeRenderPipelineState(descriptor: desc)
            return true
        } catch {
            NSLog("DistractionDustOverlayView Metal pipeline error: %@", "\(error)")
            return false
        }
    }

    /// Spawns a dense, billowing native HDR white sand-cloud disintegration burst over `rectInView`
    /// (flipped coordinates). Uses three ordered GPU particle layers (frosted cloud puffs, crisp
    /// frosted silver-white sand grains, and blazing HDR pure-white sparkles) so the dissolve reads
    /// vividly on BOTH pure white pages (`google.com`) and dark pages with zero dark/black dots.
    func spawnBurst(in rectInView: NSRect, surface: IOSurface? = nil, surfaceSize: NSSize = .zero) {
        guard rectInView.width >= 4, rectInView.height >= 4 else { return }
        guard ensureMetalPipeline(), let device = metalDevice else { return }

        let headroom: CGFloat
        if let screen = window?.screen ?? NSScreen.main {
            let maxEDR = max(1.0, screen.maximumExtendedDynamicRangeColorComponentValue)
            headroom = min(2.4, max(1.6, maxEDR * 0.92))
        } else {
            headroom = 1.85
        }
        currentHeadroom = headroom

        if #available(macOS 26.0, *) {
            metalLayerRef?.preferredDynamicRange = .constrainedHigh
        }

        // High-density continuous sand wall: up to 78,000 particles so even large cards and full-width
        // headers are >85% blanketed in billowing sand grains at peak, trivial for Metal at 120fps.
        let perim = 2.0 * (rectInView.width + rectInView.height)
        let area = rectInView.width * rectInView.height
        let bodyCount = min(66_000, max(5_500, Int(area / 1.4)))
        let borderCount = min(12_000, max(1_800, Int(perim * 3.8)))
        let totalCount = bodyCount + borderCount

        // Split into 3 ordered draw layers:
        // 1) Frosted mist puffs (back) -> continuous billowing cloud volume
        // 2) Crisp frosted silver-white sand grains (middle) -> vivid granular texture on white & dark pages
        // 3) Blazing HDR pure-white & sky-white rim sparkles (front) -> luminous HDR sand shimmer
        let mistCapacity = totalCount / 5 + 64
        let silverCapacity = (totalCount * 2) / 5 + 64
        let hdrCapacity = totalCount - mistCapacity - silverCapacity + 128

        var mistLayer: [GPUParticle] = []
        var silverLayer: [GPUParticle] = []
        var hdrLayer: [GPUParticle] = []
        mistLayer.reserveCapacity(mistCapacity)
        silverLayer.reserveCapacity(silverCapacity)
        hdrLayer.reserveCapacity(hdrCapacity)

        var rng = FastRNG()
        let hdrExp = Float(headroom)
        let w = Float(rectInView.width)
        let h = Float(rectInView.height)
        let minX = Float(rectInView.minX)
        let minY = Float(rectInView.minY)
        let perimF = max(1.0, Float(perim))

        // 1. Perimeter ridge: ragged billowing frosted border expanding outward past all 4 edges at t=0,
        //    then swept diagonally UP-RIGHT by the wind (matches Safari f_08 -> f_09 -> f_10).
        for _ in 0..<borderCount {
            let u = rng.range(0.0, perimF)
            let px: Float
            let py: Float
            let outX: Float
            let outY: Float
            if u < w {
                px = minX + u
                py = minY
                outX = rng.range(-0.30, 0.55)
                outY = rng.range(-1.35, -0.45)
            } else if u < w + h {
                px = minX + w
                py = minY + (u - w)
                outX = rng.range(0.45, 1.45)
                outY = rng.range(-1.05, -0.15)
            } else if u < 2.0 * w + h {
                px = minX + (u - w - h)
                py = minY + h
                outX = rng.range(-0.20, 0.65)
                outY = rng.range(-0.45, 0.25)
            } else {
                px = minX
                py = minY + (u - 2.0 * w - h)
                outX = rng.range(-0.85, 0.20)
                outY = rng.range(-0.95, -0.15)
            }

            let uX = max(0.0, min(1.0, (px - minX) / max(1.0, w)))
            let uY = max(0.0, min(1.0, (py - minY) / max(1.0, h)))
            // Bottom-left (uX=0, uY=1) releases first; top-right (uX=1, uY=0) releases ~0.16s later
            let windDelay = (0.65 * uX + 0.35 * (1.0 - uY)) * 0.16 + rng.range(0.0, 0.04)

            let speed = rng.range(28.0, 72.0)
            let origin = SIMD2<Float>(px + rng.range(-8.0, 8.0), py + rng.range(-8.0, 8.0))
            // Outward border puff + diagonal UP-RIGHT wind drift
            let vel = SIMD2<Float>(
                outX * speed + rng.range(45.0, 125.0),
                outY * speed + rng.range(-75.0, -25.0)
            )
            let phase = rng.nextUnit()
            let roll = rng.nextUnit()

            if roll < 0.22 {
                mistLayer.append(GPUParticle(
                    origin: origin,
                    velocity: vel * 0.92,
                    seed: SIMD4<Float>(windDelay, rng.range(0.58, 0.88), phase, rng.range(5.2, 9.8)),
                    style: SIMD4<Float>(rng.range(0.46, 0.68), rng.range(0.48, 0.68), 1.0, 2.0)
                ))
            } else if roll < 0.60 {
                silverLayer.append(GPUParticle(
                    origin: origin,
                    velocity: vel,
                    seed: SIMD4<Float>(windDelay, rng.range(0.76, 1.15), phase, rng.range(1.7, 3.3)),
                    style: SIMD4<Float>(rng.range(0.80, 1.0), rng.range(0.38, 0.64), 0.0, 1.0)
                ))
            } else {
                let isSkyRim = roll > 0.88
                hdrLayer.append(GPUParticle(
                    origin: origin,
                    velocity: vel * 1.06,
                    seed: SIMD4<Float>(windDelay, rng.range(0.78, 1.18), phase, rng.range(1.6, 3.2)),
                    style: SIMD4<Float>(
                        rng.range(0.86, 1.0),
                        hdrExp * rng.range(0.92, 1.12),
                        0.0,
                        isSkyRim ? 3.0 : 0.0
                    )
                ))
            }
        }

        // 2. Interior opaque-at-t=0 frosted sand sheet swept diagonally UP-RIGHT (bottom-left clears first)
        for _ in 0..<bodyCount {
            let rx = rng.range(0.0, w)
            let ry = rng.range(0.0, h)
            let px = minX + rx
            let py = minY + ry
            let uX = rx / max(1.0, w)
            let uY = ry / max(1.0, h)
            let normX = uX - 0.5
            let normY = uY - 0.5

            // Diagonal sweep from bottom-left (0) to top-right (1)
            let windDelay = (0.65 * uX + 0.35 * (1.0 - uY)) * 0.17 + rng.range(0.0, 0.05)

            // Strong diagonal UP-RIGHT wind + gentle outward expansion past bounds
            let vx = rng.range(65.0, 175.0) + normX * rng.range(24.0, 64.0)
            let vy = rng.range(-125.0, -45.0) + normY * rng.range(-16.0, 14.0)
            let origin = SIMD2<Float>(px, py)
            let vel = SIMD2<Float>(vx, vy)
            let phase = rng.nextUnit()
            let roll = rng.nextUnit()

            if roll < 0.22 {
                // Thick billowing frosted cloud base at t=0 (f_08), thinning as wind sweeps up-right (f_09 -> f_10)
                mistLayer.append(GPUParticle(
                    origin: origin,
                    velocity: vel * 0.90,
                    seed: SIMD4<Float>(windDelay, rng.range(0.55, 0.86), phase, rng.range(5.4, 10.4)),
                    style: SIMD4<Float>(rng.range(0.46, 0.70), rng.range(0.46, 0.66), 1.0, 2.0)
                ))
            } else if roll < 0.62 {
                // Crisp frosted silver-white sand grains (linear 0.38–0.65 -> bright frosted silver, never black)
                silverLayer.append(GPUParticle(
                    origin: origin,
                    velocity: vel,
                    seed: SIMD4<Float>(windDelay, rng.range(0.74, 1.14), phase, rng.range(1.7, 3.3)),
                    style: SIMD4<Float>(rng.range(0.78, 1.0), rng.range(0.38, 0.65), 0.0, 1.0)
                ))
            } else {
                // Blazing luminous HDR pure-white sand sparkles on top
                hdrLayer.append(GPUParticle(
                    origin: origin,
                    velocity: vel * 1.06,
                    seed: SIMD4<Float>(windDelay, rng.range(0.76, 1.18), phase, rng.range(1.6, 3.1)),
                    style: SIMD4<Float>(rng.range(0.84, 1.0), hdrExp * rng.range(0.90, 1.12), 0.0, 0.0)
                ))
            }
        }

        // Concatenate in back-to-front draw order: mist puffs -> frosted silver grains -> HDR white sparkles
        var particles: [GPUParticle] = []
        particles.reserveCapacity(mistLayer.count + silverLayer.count + hdrLayer.count)
        particles.append(contentsOf: mistLayer)
        particles.append(contentsOf: silverLayer)
        particles.append(contentsOf: hdrLayer)

        let byteLength = particles.count * MemoryLayout<GPUParticle>.stride
        guard let buffer = device.makeBuffer(bytes: particles, length: byteLength, options: .storageModeShared) else {
            return
        }

        bursts.append(Burst(
            startTime: CACurrentMediaTime(),
            buffer: buffer,
            particleCount: particles.count,
            maxDuration: 1.44,
            seedOffset: rng.range(0.0, 100.0)
        ))

        isHidden = false
        updateDrawableMetrics()
        startAnimationIfNeeded()
        renderFrame()
    }

    func clearAll() {
        bursts.removeAll()
        animationTimer?.invalidate()
        animationTimer = nil
        renderClearFrame()
        isHidden = true
    }

    private func startAnimationIfNeeded() {
        guard animationTimer == nil else { return }
        let timer = Timer(timeInterval: 1.0 / 120.0, repeats: true) { [weak self] _ in
            self?.tick()
        }
        RunLoop.main.add(timer, forMode: .common)
        animationTimer = timer
    }

    private func tick() {
        let now = CACurrentMediaTime()
        bursts.removeAll { (now - $0.startTime) >= $0.maxDuration }
        if bursts.isEmpty {
            animationTimer?.invalidate()
            animationTimer = nil
            renderClearFrame()
            isHidden = true
            return
        }
        renderFrame()
    }

    private func renderClearFrame() {
        guard let metalLayer = metalLayerRef,
              let queue = commandQueue,
              bounds.width > 0, bounds.height > 0,
              let drawable = metalLayer.nextDrawable(),
              let cmdBuf = queue.makeCommandBuffer() else {
            return
        }
        let pass = MTLRenderPassDescriptor()
        pass.colorAttachments[0].texture = drawable.texture
        pass.colorAttachments[0].loadAction = .clear
        pass.colorAttachments[0].storeAction = .store
        pass.colorAttachments[0].clearColor = MTLClearColor(red: 0, green: 0, blue: 0, alpha: 0)
        if let encoder = cmdBuf.makeRenderCommandEncoder(descriptor: pass) {
            encoder.endEncoding()
        }
        cmdBuf.present(drawable)
        cmdBuf.commit()
    }

    private func renderFrame() {
        guard !bursts.isEmpty,
              let metalLayer = metalLayerRef,
              let queue = commandQueue,
              let pipeline = pipelineState,
              bounds.width > 0, bounds.height > 0 else {
            return
        }
        updateDrawableMetrics()

        guard let drawable = metalLayer.nextDrawable(),
              let cmdBuf = queue.makeCommandBuffer() else {
            return
        }

        let pass = MTLRenderPassDescriptor()
        pass.colorAttachments[0].texture = drawable.texture
        pass.colorAttachments[0].loadAction = .clear
        pass.colorAttachments[0].storeAction = .store
        pass.colorAttachments[0].clearColor = MTLClearColor(red: 0, green: 0, blue: 0, alpha: 0)

        guard let encoder = cmdBuf.makeRenderCommandEncoder(descriptor: pass) else { return }
        encoder.setRenderPipelineState(pipeline)

        let now = CACurrentMediaTime()
        let scale = Float(metalLayer.contentsScale)
        let vpW = Float(bounds.width)
        let vpH = Float(bounds.height)

        for burst in bursts {
            let elapsed = Float(max(0.0, now - burst.startTime))
            var uniforms = Uniforms(
                viewportSize: SIMD2<Float>(vpW, vpH),
                elapsed: elapsed,
                backingScale: scale,
                seedOffset: burst.seedOffset,
                pad0: 0,
                pad1: 0,
                pad2: 0
            )
            encoder.setVertexBuffer(burst.buffer, offset: 0, index: 0)
            encoder.setVertexBytes(&uniforms, length: MemoryLayout<Uniforms>.stride, index: 1)
            encoder.drawPrimitives(type: .point, vertexStart: 0, vertexCount: burst.particleCount)
        }

        encoder.endEncoding()
        cmdBuf.present(drawable)
        cmdBuf.commit()
    }

    // MARK: - Embedded Metal Shaders

    private static let metalShaderSource = """
    #include <metal_stdlib>
    using namespace metal;

    struct GPUParticle {
        float2 origin;
        float2 velocity;
        float4 seed;   // x: delay, y: life, z: phase, w: pointSize
        float4 style;  // x: peakAlpha, y: exposure/luminance, z: softness, w: kind
    };

    struct Uniforms {
        float2 viewportSize;
        float elapsed;
        float backingScale;
        float seedOffset;
        float pad0;
        float pad1;
        float pad2;
    };

    struct VertexOut {
        float4 position [[position]];
        float pointSize [[point_size]];
        float4 color;      // linear HDR RGB + alpha
        float softness;
    };

    static inline float hash21(float2 p) {
        p = fract(p * float2(123.34, 456.21));
        p += dot(p, p + 45.32);
        return fract(p.x * p.y);
    }

    static inline float noise2D(float2 p) {
        float2 i = floor(p);
        float2 f = fract(p);
        float2 u = f * f * (3.0 - 2.0 * f);
        float a = hash21(i);
        float b = hash21(i + float2(1.0, 0.0));
        float c = hash21(i + float2(0.0, 1.0));
        float d = hash21(i + float2(1.0, 1.0));
        return mix(mix(a, b, u.x), mix(c, d, u.x), u.y);
    }

    static inline float2 curl2D(float2 p) {
        const float eps = 0.08;
        float n1 = noise2D(p + float2(0.0, eps));
        float n2 = noise2D(p - float2(0.0, eps));
        float n3 = noise2D(p + float2(eps, 0.0));
        float n4 = noise2D(p - float2(eps, 0.0));
        float dy = (n1 - n2) / (2.0 * eps);
        float dx = (n3 - n4) / (2.0 * eps);
        return float2(dy, -dx);
    }

    vertex VertexOut dustVertex(
        const device GPUParticle *particles [[buffer(0)]],
        constant Uniforms &u [[buffer(1)]],
        uint vid [[vertex_id]]
    ) {
        VertexOut out;
        GPUParticle p = particles[vid];

        // All particles materialize IMMEDIATELY at t=0 as a thick frosted sand sheet (f_08),
        // while wind release sweeps diagonally from bottom-left (windDelay=0) to top-right (windDelay=0.22).
        float windDelay = p.seed.x;
        float life = max(0.05, p.seed.y);
        float moveT = max(0.0, u.elapsed - windDelay);
        float moveProg = moveT / life;

        if (moveProg >= 1.0) {
            out.position = float4(-2.0, -2.0, 0.0, 1.0);
            out.pointSize = 0.0;
            out.color = float4(0.0);
            out.softness = 0.0;
            return out;
        }

        // Smooth wind sweep acceleration: initially expands into scalloped sheet, then sweeps UP-RIGHT
        float ease = 1.0 - pow(1.0 - moveProg, 1.85);
        float t = u.elapsed;

        // Two-octave curl-noise turbulence for ragged billowing plumes (matches Safari f_08 -> f_09 -> f_10)
        float2 macroCurl = curl2D(p.origin * 0.019 + float2(u.seedOffset, t * 0.50));
        float2 microCurl = curl2D(p.origin * 0.062 + float2(t * 0.95, -u.seedOffset * 0.7));
        float phaseRad = p.seed.z * 6.2831853;
        float2 flutter = float2(
            sin(t * 8.5 + phaseRad) * 3.0,
            cos(t * 7.0 + phaseRad * 1.3) * 2.5
        ) * moveProg;

        // Subtle initial edge puff at t=0..0.06 so f_08 has the ragged border immediately, plus diagonal UP-RIGHT wind
        float initialPuff = smoothstep(0.0, 0.06, t);
        float2 pos = p.origin
            + p.velocity * ease
            + float2(70.0, -58.0) * (moveProg * moveProg)
            + macroCurl * (8.0 * initialPuff + 36.0 * ease)
            + microCurl * (4.0 * initialPuff + 15.0 * ease)
            + flutter;

        // Convert top-left view coordinates to Metal NDC
        float ndcX = (pos.x / max(1.0, u.viewportSize.x)) * 2.0 - 1.0;
        float ndcY = 1.0 - (pos.y / max(1.0, u.viewportSize.y)) * 2.0;

        // Instant materialization across entire rect at t=0 (0.025s), then smooth diagonal fade as wind sweeps away
        float fadeIn = smoothstep(0.0, 0.025, t);
        float fadeOut = pow(max(0.0, 1.0 - smoothstep(0.14, 1.0, moveProg)), 1.45);
        float twinkle = 0.84 + 0.16 * sin(t * 21.0 + phaseRad);
        float alpha = p.style.x * fadeIn * fadeOut * twinkle;

        float kind = p.style.w;
        float lum = p.style.y;
        float3 rgb;
        if (kind < 0.5) {
            // Blazing luminous HDR pure white sparkle grains
            rgb = float3(1.0, 1.0, 1.0) * lum;
        } else if (kind < 1.5) {
            // Frosted silver-white depth grains (linear 0.38–0.65 -> sRGB ~#A6B0BC–#D4DCE5, never black)
            // Pops vividly on pure white pages while reading as bright luminous silver-white on dark pages
            rgb = float3(0.92, 0.96, 1.02) * lum;
        } else if (kind < 2.5) {
            // Billowing frosted cloud puff base (slightly brighter frosted ice-silver)
            rgb = float3(0.94, 0.97, 1.02) * lum;
        } else {
            // Crisp sky-blue-to-HDR-white perimeter shimmer as the #2885FF outline shatters
            float shift = smoothstep(0.0, 0.28, t);
            float3 rimTint = mix(float3(0.30, 0.62, 1.0), float3(1.0, 1.0, 1.0), shift);
            rgb = rimTint * mix(1.05, lum, shift);
        }

        // Mist puffs expand slightly as they billow; crisp sand grains stay sharp and taper gently
        float sizeScale = (p.style.z > 0.5)
            ? (1.0 + moveProg * 0.35)
            : (1.0 - moveProg * 0.30);

        out.position = float4(ndcX, ndcY, 0.0, 1.0);
        out.pointSize = max(1.5, p.seed.w * sizeScale * u.backingScale);
        out.color = float4(rgb, alpha);
        out.softness = p.style.z;
        return out;
    }

    fragment float4 dustFragment(
        VertexOut in [[stage_in]],
        float2 pointCoord [[point_coord]]
    ) {
        if (in.color.a <= 0.004) {
            discard_fragment();
        }
        float2 centered = pointCoord * 2.0 - 1.0;
        float r2 = dot(centered, centered);
        if (r2 > 1.0) {
            discard_fragment();
        }
        float r = sqrt(r2);

        // Crisp solid sand-grain core vs soft overlapping frosted cloud puff
        float shape = (in.softness > 0.5)
            ? smoothstep(1.0, 0.12, r)
            : smoothstep(1.0, 0.32, r);

        float a = in.color.a * shape;
        return float4(in.color.rgb * a, a);
    }
    """
}
