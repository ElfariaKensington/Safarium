import AppKit

/// Pinch to zoom inside HTML video fullscreen. Blink pins the page scale to 1 while an element is fullscreen, so
/// Chromium's own pinch zoom does nothing there. Instead the fullscreen `<video>` itself gets a composited CSS
/// transform (GPU only, no relayout): the picture zooms around the fingers while the player's controls stay
/// unscaled and clickable, and Chromium's hit testing stays exact.
///
/// - Pinch zooms 1x...5x around the pointer; pinching below 1x rubber-bands and springs back.
/// - Two-finger scroll pans while zoomed (at 1x it goes to the page as before).
/// - Two-finger double tap (smart magnify) toggles 1x / 2.5x.
final class FullscreenVideoZoom {
    static let maxScale: CGFloat = 5
    static let smartScale: CGFloat = 2.5

    private weak var tab: BrowserTabEngine?
    /// Scale as the fingers ask for it; `scale` is what is shown (rubber band below 1x).
    private var rawScale: CGFloat = 1
    private(set) var scale: CGFloat = 1

    /// Tracks live indirect trackpad finger count (`NSTouch`) so a premature `.magnify` `.ended`/`.cancelled`
    /// while 2+ fingers are still physically touching the trackpad never snaps the rubber band back to 1x.
    /// When no indirect touch events are delivered (e.g. synthetic tests), falls back to `.magnify` phases.
    private var hasLiveTouchEvents: Bool = false
    private var touchingFingerCount: Int = 0
    private var pendingRubberBandRelease: Bool = false
    private var hasInstalledScriptForCurrentSession: Bool = false
    private var lastFX: CGFloat = 0.5
    private var lastFY: CGFloat = 0.5

    var isZoomed: Bool { scale > 1.001 }
    var isRubberBanding: Bool { scale < 0.999 || rawScale < 0.999 }

    func attach(to tab: BrowserTabEngine?) {
        if tab !== self.tab {
            resetState()
            hasInstalledScriptForCurrentSession = false
        }
        self.tab = tab
    }

    /// Drops the zoom (the page also clears it on `fullscreenchange`).
    func reset(animated: Bool = false) {
        touchingFingerCount = 0
        pendingRubberBandRelease = false
        guard tab != nil, scale != 1 || rawScale != 1 else {
            hasInstalledScriptForCurrentSession = false
            return
        }
        resetState()
        send("z(1,0.5,0.5,\(animated ? 1 : 0))")
        hasInstalledScriptForCurrentSession = false
    }

    /// Updates physical indirect finger contact count from `.gesture` (`NSTouch`) events.
    /// Never swallows events; immediately springs back any held rubber band as soon as fingers lift (`count < 2`).
    func handleTouchEvent(_ event: NSEvent) {
        guard event.type == .gesture else { return }
        let count = event.touches(matching: .touching, in: nil).count
        handleIndirectTouchCount(count)
    }

    func handleIndirectTouchCount(_ count: Int) {
        hasLiveTouchEvents = true
        touchingFingerCount = max(0, count)
        if touchingFingerCount < 2 && pendingRubberBandRelease {
            pendingRubberBandRelease = false
            if tab != nil, scale < 0.999 || rawScale < 0.999 {
                resetState()
                send("z(1,\(lastFX),\(lastFY),1)")
            }
        }
    }

    /// Releases any held sub-1x rubber band when window focus leaves or fullscreen exits.
    func endPhysicalGestureIfNeeded() {
        touchingFingerCount = 0
        pendingRubberBandRelease = false
        guard tab != nil, scale < 0.999 || rawScale < 0.999 else { return }
        resetState()
        send("z(1,\(lastFX),\(lastFY),1)")
    }

    private func resetState() {
        rawScale = 1
        scale = 1
    }

    /// Returns true when the event was used (it must not reach the page).
    func handle(_ event: NSEvent, in window: NSWindow) -> Bool {
        guard tab != nil, let view = window.contentView, view.bounds.width > 0, view.bounds.height > 0 else { return false }
        if event.type == .gesture {
            handleTouchEvent(event)
            return false
        }
        let p = view.convert(event.locationInWindow, from: nil)
        let fx = min(1, max(0, p.x / view.bounds.width))
        let fy = min(1, max(0, view.isFlipped ? p.y / view.bounds.height : 1 - p.y / view.bounds.height))
        switch event.type {
        case .magnify:
            lastFX = fx
            lastFY = fy
            let began = event.phase.contains(.began) || event.phase.contains(.mayBegin)
            let ended = event.phase.contains(.ended) || event.phase.contains(.cancelled)
            let twoFingersHeld = hasLiveTouchEvents && touchingFingerCount >= 2
            if began {
                if pendingRubberBandRelease && twoFingersHeld && rawScale < 1 {
                    // Resumed pinch while physical fingers never left the trackpad: preserve `rawScale`.
                    pendingRubberBandRelease = false
                } else {
                    pendingRubberBandRelease = false
                    rawScale = scale
                }
            }
            if !ended || abs(event.magnification) > 0.0001 {
                rawScale = min(Self.maxScale, max(0.5, rawScale * (1 + event.magnification)))
                // Below 1x follow Safari's smooth hyperbolic rubber-band curve down to ~0.85x.
                if rawScale >= 1 {
                    scale = rawScale
                } else {
                    scale = max(0.82, 1 - PinchGestureCoordinator.rubberBand(1 - rawScale, dimension: 0.22))
                }
            }
            if ended {
                if rawScale < 1 {
                    if twoFingersHeld {
                        // Fingers are still touching the trackpad: hold rubber band until fingers lift.
                        pendingRubberBandRelease = true
                    } else {
                        pendingRubberBandRelease = false
                        resetState()
                        send("z(1,\(fx),\(fy),1)")
                    }
                } else if abs(event.magnification) > 0.0001 {
                    send("z(\(scale),\(fx),\(fy),0)")
                }
            } else {
                send("z(\(scale),\(fx),\(fy),0)", ensureScript: began || !hasInstalledScriptForCurrentSession)
            }
            return true
        case .smartMagnify:
            lastFX = fx
            lastFY = fy
            pendingRubberBandRelease = false
            scale = isZoomed ? 1 : Self.smartScale
            rawScale = scale
            send("z(\(scale),\(fx),\(fy),1)", ensureScript: true)
            return true
        case .scrollWheel:
            if scale < 0.999 || pendingRubberBandRelease {
                // Swallow accidental two-finger drift while holding a sub-1x rubber band.
                return true
            }
            guard isZoomed, event.hasPreciseScrollingDeltas else { return false }
            // Content follows the fingers (the deltas already carry the user's natural-scrolling choice).
            send("pan(\(event.scrollingDeltaX / view.bounds.width),\(event.scrollingDeltaY / view.bounds.height))")
            return true
        default:
            return false
        }
    }

    private func send(_ call: String, ensureScript: Bool = false) {
        if ensureScript || !hasInstalledScriptForCurrentSession {
            hasInstalledScriptForCurrentSession = true
            tab?.executeJavaScriptInAllFrames("(function(){var Z=(window.__sxVZ&&window.__sxVZ.v3)?window.__sxVZ:(\(Self.pageScript));if(document.fullscreenElement)Z.\(call);})();")
        } else {
            tab?.executeJavaScriptInAllFrames("if(window.__sxVZ&&document.fullscreenElement)window.__sxVZ.\(call);")
        }
    }

    /// Installed once per gesture/fullscreen session (high-frequency 120 Hz frames send a tiny ~60-byte call).
    /// Prefers transforming a pure video wrapper container (such as YouTube's `.html5-video-container`, which
    /// wraps `<video>` + sibling WebGPU/HDR `<canvas>` overlays while keeping player controls outside) so:
    /// - `<video>`'s style attribute is never mutated (0 `MutationObserver` triggers, 0 4K WebGPU swapchain reallocs),
    /// - both `<video>` and any sibling overlay canvas zoom locked together on the GPU at 120 FPS, and
    /// - release/smart-zoom spring-back runs on Chromium's compositor thread via WAAPI (`Element.animate`).
    /// Falls back cleanly to transforming `<video>` directly (with rAF spring) when no pure container exists.
    private static let pageScript = """
    (function(){var Z=window.__sxVZ={v3:1,s:1,tx:0,ty:0,v:null,t:null,vb:null,tb:null,raf:0,praf:0,anim:null,hSet:false,sh:'',shp:''};
    var st=document.getElementById('sx-vz-style');if(!st){st=document.createElement('style');st.id='sx-vz-style';(document.head||document.documentElement).appendChild(st);}
    st.textContent='[data-sx-zoom="1"]{transform:translate3d(var(--sx-tx,0px),var(--sx-ty,0px),0) scale3d(var(--sx-s,1),var(--sx-s,1),1)!important;transform-origin:0 0!important;will-change:transform!important;}[data-sx-zoom="anim"]{transform-origin:0 0!important;will-change:transform!important;}';
    Z.stop=function(){if(Z.raf){cancelAnimationFrame(Z.raf);Z.raf=0;}if(Z.praf){cancelAnimationFrame(Z.praf);Z.praf=0;}
    if(Z.anim){var t=Z.t;if(t){try{var m=new DOMMatrixReadOnly(getComputedStyle(t).transform);if(isFinite(m.a)&&m.a>0.1){Z.s=m.a;Z.tx=m.e;Z.ty=m.f;}}catch(_){}}
    try{Z.anim.onfinish=null;Z.anim.cancel();}catch(_){}Z.anim=null;}};
    Z.pick=function(){var r=document.fullscreenElement;if(!r)return null;if(r.tagName==='VIDEO')return r;var best=null,a=0;
    r.querySelectorAll('video').forEach(function(v){var b=v.getBoundingClientRect(),x=b.width*b.height;if(x>a){a=x;best=v;}});return best;};
    Z.pickTarget=function(v){var f=document.fullscreenElement,p=v.parentElement;
    if(p&&p!==f&&p!==document.body&&p!==document.documentElement&&p.offsetWidth>0){
    if(p.querySelectorAll('video').length===1&&!p.querySelector('button,input,select,textarea,a,[role="button"],[role="slider"],[role="menu"]')){
    if(p.offsetHeight>0)return p;
    try{if(getComputedStyle(v).position==='absolute')return p;}catch(_){}}}
    return v;};
    Z.video=function(){var f=document.fullscreenElement;if(Z.v&&Z.v.isConnected&&f&&(f===Z.v||f.contains(Z.v))){if(!Z.t||!Z.t.isConnected)Z.t=Z.pickTarget(Z.v);return Z.v;}
    if(Z.v)Z.clear();Z.v=Z.pick();Z.t=Z.v?Z.pickTarget(Z.v):null;Z.vb=null;Z.tb=null;return Z.v;};
    Z.base=function(v,t){if(!Z.vb||!Z.tb){if(t!==v&&t.offsetHeight===0&&!Z.hSet){Z.sh=t.style.getPropertyValue('height');Z.shp=t.style.getPropertyPriority('height');t.style.setProperty('height','100%','important');Z.hSet=true;}
    var had=t.getAttribute('data-sx-zoom');if(had)t.removeAttribute('data-sx-zoom');
    var vb=v.getBoundingClientRect(),tb=t.getBoundingClientRect();
    if(had)t.setAttribute('data-sx-zoom',had);
    Z.vb={l:vb.left,t:vb.top,w:vb.width,h:vb.height};Z.tb={l:tb.left,t:tb.top,w:tb.width,h:tb.height};}
    return {vb:Z.vb,tb:Z.tb};};
    Z.clampXY=function(bs,s,tx,ty){if(s<1)return [tx,ty];var dx=bs.vb.l-bs.tb.l,dy=bs.vb.t-bs.tb.t;
    var minX=(dx+bs.vb.w)*(1-s),maxX=dx*(1-s),minY=(dy+bs.vb.h)*(1-s),maxY=dy*(1-s);
    return [Math.min(maxX,Math.max(minX,tx)),Math.min(maxY,Math.max(minY,ty))];};
    Z.applyNow=function(t){t.style.setProperty('transition','none','important');t.setAttribute('data-sx-zoom','1');
    t.style.setProperty('--sx-s',Z.s.toFixed(5));t.style.setProperty('--sx-tx',Z.tx.toFixed(2)+'px');t.style.setProperty('--sx-ty',Z.ty.toFixed(2)+'px');};
    Z.schedApply=function(t){if(t.getAttribute('data-sx-zoom')!=='1'){Z.applyNow(t);return;}
    if(!Z.praf){Z.praf=requestAnimationFrame(function(){Z.praf=0;if(Z.t&&Z.t.isConnected&&document.fullscreenElement)Z.applyNow(Z.t);});}};
    Z.animTo=function(v,t,ts,ttx,tty){Z.stop();var s0=Z.s,tx0=Z.tx,ty0=Z.ty;
    if(Math.abs(ts-s0)<0.0005&&Math.abs(ttx-tx0)<0.5&&Math.abs(tty-ty0)<0.5){if(ts===1&&ttx===0&&tty===0){Z.clear();}else{Z.s=ts;Z.tx=ttx;Z.ty=tty;Z.applyNow(t);}return;}
    if(t!==v&&typeof t.animate==='function'){t.style.setProperty('transition','none','important');t.setAttribute('data-sx-zoom','anim');var steps=16,dur=360,kf=[];
    for(var i=0;i<=steps;i++){var f=i/steps,dt=(f*dur)/1000,d=i===steps?0:(1+16*dt)*Math.exp(-16*dt),e=1-d;
    var cs=(s0+(ts-s0)*e).toFixed(5),cx=(tx0+(ttx-tx0)*e).toFixed(2),cy=(ty0+(tty-ty0)*e).toFixed(2);
    kf.push({transform:'translate3d('+cx+'px,'+cy+'px,0) scale3d('+cs+','+cs+',1)',offset:f});}
    try{var a=t.animate(kf,{duration:dur,easing:'linear',fill:'forwards'});Z.anim=a;
    a.onfinish=function(){if(Z.anim!==a)return;Z.anim=null;try{a.cancel();}catch(_){}
    if(ts===1&&ttx===0&&tty===0){Z.clear();}else{Z.s=ts;Z.tx=ttx;Z.ty=tty;Z.applyNow(t);}};return;}catch(_){}}
    var t0=performance.now(),w=16.0;
    var step=function(now){Z.raf=0;if(!v.isConnected||!document.fullscreenElement){Z.clear();return;}
    var dt=Math.max(0,(now-t0)/1000.0),decay=(1+w*dt)*Math.exp(-w*dt);
    if(decay<0.002||dt>0.55){if(ts===1&&ttx===0&&tty===0){Z.clear();}else{Z.s=ts;Z.tx=ttx;Z.ty=tty;Z.applyNow(t);}return;}
    var e=1-decay;Z.s=s0+(ts-s0)*e;Z.tx=tx0+(ttx-tx0)*e;Z.ty=ty0+(tty-ty0)*e;Z.applyNow(t);Z.raf=requestAnimationFrame(step);};
    Z.raf=requestAnimationFrame(step);};
    Z.z=function(s,fx,fy,anim){var v=Z.video();if(!v)return;var t=Z.t||v;Z.stop();var bs=Z.base(v,t);var prev=Z.s>0.01?Z.s:1;
    var px=innerWidth*fx-bs.tb.l,py=innerHeight*fy-bs.tb.t,k=s/prev;
    var ttx=px-(px-Z.tx)*k,tty=py-(py-Z.ty)*k;if(s===1){ttx=0;tty=0;}
    var c=Z.clampXY(bs,s,ttx,tty);ttx=c[0];tty=c[1];
    if(anim){Z.animTo(v,t,s,ttx,tty);}else if(Math.abs(s-1)<0.0005&&Math.abs(ttx)<0.5&&Math.abs(tty)<0.5){Z.clear();}
    else{Z.s=s;Z.tx=ttx;Z.ty=tty;Z.schedApply(t);}};
    Z.pan=function(dx,dy){var v=Z.video();if(!v||Z.s<=1)return;var t=Z.t||v;Z.stop();var bs=Z.base(v,t);
    var c=Z.clampXY(bs,Z.s,Z.tx+dx*innerWidth,Z.ty+dy*innerHeight);Z.tx=c[0];Z.ty=c[1];Z.schedApply(t);};
    Z.clear=function(){Z.stop();var t=Z.t||Z.v;if(t){t.removeAttribute('data-sx-zoom');['--sx-s','--sx-tx','--sx-ty','transition'].forEach(function(p){t.style.removeProperty(p);});
    if(Z.hSet){if(Z.sh){t.style.setProperty('height',Z.sh,Z.shp||'');}else{t.style.removeProperty('height');}Z.hSet=false;}}
    Z.s=1;Z.tx=0;Z.ty=0;Z.vb=null;Z.tb=null;};
    document.addEventListener('fullscreenchange',function(){if(!document.fullscreenElement){Z.clear();Z.v=null;Z.t=null;}});
    addEventListener('resize',function(){Z.vb=null;Z.tb=null;});
    return Z;})()
    """
}
