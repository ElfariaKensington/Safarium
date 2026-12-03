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

    var isZoomed: Bool { scale > 1.001 }

    func attach(to tab: BrowserTabEngine?) {
        if tab !== self.tab { resetState() }
        self.tab = tab
    }

    /// Drops the zoom (the page also clears it on `fullscreenchange`).
    func reset(animated: Bool = false) {
        guard tab != nil, scale != 1 || rawScale != 1 else { return }
        resetState()
        send("Z.z(1,0.5,0.5,\(animated ? 1 : 0))")
    }

    private func resetState() {
        rawScale = 1
        scale = 1
    }

    /// Returns true when the event was used (it must not reach the page).
    func handle(_ event: NSEvent, in window: NSWindow) -> Bool {
        guard tab != nil, let view = window.contentView, view.bounds.width > 0, view.bounds.height > 0 else { return false }
        let p = view.convert(event.locationInWindow, from: nil)
        let fx = min(1, max(0, p.x / view.bounds.width))
        let fy = min(1, max(0, view.isFlipped ? p.y / view.bounds.height : 1 - p.y / view.bounds.height))
        switch event.type {
        case .magnify:
            if event.phase.contains(.began) || event.phase.contains(.mayBegin) { rawScale = scale }
            rawScale = min(Self.maxScale, max(0.5, rawScale * (1 + event.magnification)))
            // Below 1x the picture follows the fingers at a third of the rate, down to ~0.85x.
            scale = rawScale >= 1 ? rawScale : max(0.85, 1 - (1 - rawScale) / 3)
            let ended = event.phase.contains(.ended) || event.phase.contains(.cancelled)
            if ended && rawScale < 1 {
                resetState()
                send("Z.z(1,\(fx),\(fy),1)")
            } else {
                send("Z.z(\(scale),\(fx),\(fy),0)")
            }
            return true
        case .smartMagnify:
            scale = isZoomed ? 1 : Self.smartScale
            rawScale = scale
            send("Z.z(\(scale),\(fx),\(fy),1)")
            return true
        case .scrollWheel:
            guard isZoomed, event.hasPreciseScrollingDeltas else { return false }
            // Content follows the fingers (the deltas already carry the user's natural-scrolling choice).
            send("Z.pan(\(event.scrollingDeltaX / view.bounds.width),\(event.scrollingDeltaY / view.bounds.height))")
            return true
        default:
            return false
        }
    }

    private func send(_ call: String) {
        tab?.executeJavaScriptInAllFrames("(function(){var Z=window.__sxVZ||(\(Self.pageScript));if(document.fullscreenElement)\(call);})();")
    }

    /// Installed once per frame. Transform origin is the video's top-left corner: shown = base + t + local * s.
    private static let pageScript = """
    (function(){var Z=window.__sxVZ={s:1,tx:0,ty:0,v:null,b:null};
    var st=document.createElement('style');
    st.textContent='video[data-sx-zoom]{transform:translate(var(--sx-tx,0px),var(--sx-ty,0px)) scale(var(--sx-s,1))!important;transform-origin:0 0!important;}';
    (document.head||document.documentElement).appendChild(st);
    Z.pick=function(){var r=document.fullscreenElement;if(!r)return null;if(r.tagName==='VIDEO')return r;var best=null,a=0;
    r.querySelectorAll('video').forEach(function(v){var b=v.getBoundingClientRect(),x=b.width*b.height;if(x>a){a=x;best=v;}});return best;};
    Z.video=function(){var f=document.fullscreenElement;if(Z.v&&Z.v.isConnected&&f&&(f===Z.v||f.contains(Z.v)))return Z.v;
    if(Z.v)Z.clear();Z.v=Z.pick();Z.b=null;return Z.v;};
    Z.base=function(v){if(!Z.b){var had=v.hasAttribute('data-sx-zoom');if(had)v.removeAttribute('data-sx-zoom');
    var b=v.getBoundingClientRect();if(had)v.setAttribute('data-sx-zoom','');Z.b={l:b.left,t:b.top,w:b.width,h:b.height};}return Z.b;};
    Z.clamp=function(b){if(Z.s<1)return;var mx=Math.min(0,b.w*(1-Z.s)),my=Math.min(0,b.h*(1-Z.s));
    Z.tx=Math.min(0,Math.max(mx,Z.tx));Z.ty=Math.min(0,Math.max(my,Z.ty));};
    Z.apply=function(v,anim){v.style.setProperty('transition',anim?'transform .3s cubic-bezier(.2,.8,.2,1)':'none','important');
    v.setAttribute('data-sx-zoom','');v.style.setProperty('--sx-s',String(Z.s));v.style.setProperty('--sx-tx',Z.tx+'px');v.style.setProperty('--sx-ty',Z.ty+'px');};
    Z.z=function(s,fx,fy,anim){var v=Z.video();if(!v)return;var b=Z.base(v);var px=innerWidth*fx-b.l,py=innerHeight*fy-b.t,k=s/Z.s;
    Z.tx=px-(px-Z.tx)*k;Z.ty=py-(py-Z.ty)*k;Z.s=s;if(s===1){Z.tx=0;Z.ty=0;}Z.clamp(b);Z.apply(v,!!anim);};
    Z.pan=function(dx,dy){var v=Z.video();if(!v||Z.s<=1)return;var b=Z.base(v);Z.tx+=dx*innerWidth;Z.ty+=dy*innerHeight;Z.clamp(b);Z.apply(v,false);};
    Z.clear=function(){var v=Z.v;if(v){v.removeAttribute('data-sx-zoom');['--sx-s','--sx-tx','--sx-ty','transition'].forEach(function(p){v.style.removeProperty(p);});}
    Z.s=1;Z.tx=0;Z.ty=0;Z.b=null;};
    document.addEventListener('fullscreenchange',function(){if(!document.fullscreenElement){Z.clear();Z.v=null;}});
    addEventListener('resize',function(){Z.b=null;});
    return Z;})()
    """
}
