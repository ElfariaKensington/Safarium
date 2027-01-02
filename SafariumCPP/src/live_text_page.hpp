#pragma once

namespace safarium {

// Run in an isolated world. The page never supplies a fetch URL or sees
// the captured pixels or recognized text.
inline constexpr auto liveTextPage = R"JS(
((x, y) => {
    globalThis.safariumMedia?.dispose();
    const lifetime = new AbortController();
    const listen = (source, type, fn) =>
        source?.addEventListener(type, fn, {capture:true, passive:true, signal:lifetime.signal});
    const viewport = window.visualViewport;
    let waiting, queued, timer, active, pointer, rect;
    function emit(value) {
        if (waiting) {
            const resolve = waiting;
            waiting = null;
            resolve(value);
        } else queued = value;
    }
    function next() {
        return new Promise(resolve => {
            if (queued) { const value = queued; queued = null; resolve(value); }
            else waiting = resolve;
        });
    }
    const image = node => node instanceof HTMLImageElement;
    const video = node => node instanceof HTMLVideoElement;
    const media = node => image(node) || video(node);
    const control = 'button, input, select, textarea, [role=button], [role=slider], [contenteditable=true]';
    function atPoint() {
        let node = document.elementFromPoint(x, y);
        while (node?.shadowRoot) {
            const child = node.shadowRoot.elementFromPoint(x, y);
            if (!child || child === node) break;
            node = child;
        }
        if (!node || node.isContentEditable || node.closest(control)) return;
        if (media(node)) return node;
        // A site's transparent player surface can sit above the paused video.
        if (node.closest('a, [role=dialog]')) return;
        const movie = document.elementsFromPoint(x, y).find(video);
        if (movie && movie.parentElement !== document.body && movie.parentElement?.contains(node))
            return movie;
    }
    function geometry(node) {
        if (!node?.isConnected || document.hidden || !node.checkVisibility({opacityProperty:true, visibilityProperty:true})) return;
        const v = video(node);
        if (v ? !node.paused || node.seeking || node.readyState < 2 || node.mediaKeys || !node.videoWidth
              : !node.complete || !node.naturalWidth) return;
        const box = node.getBoundingClientRect();
        if (box.width < 40 || box.height < 24) return;
        const scale = devicePixelRatio * (viewport?.scale || 1);
        const left = box.left - (viewport?.offsetLeft || 0);
        const top = box.top - (viewport?.offsetTop || 0);
        // Keep the native video controls out of the selectable region.
        const height = box.height - (v && node.controls ? Math.min(52, box.height / 3) : 0);
        return {left, top, width:box.width, height, scale};
    }
    function clear() {
        if (active && !lifetime.signal.aborted) emit({clear:true});
        active = rect = null;
        resize.disconnect();
        intersection.disconnect();
        attributes.disconnect();
    }
    // A page screenshot temporarily flattens the native HDR video layer.
    // Read the paused frame offscreen so hovering doesn't change its brightness.
    async function hdrStill(node, box) {
        let frame;
        try {
            frame = new VideoFrame(node);
            if (!['pq', 'hlg'].includes(frame.colorSpace.transfer)) return;
            const style = getComputedStyle(node);
            const fit = style.objectFit;
            if (!['contain', 'cover', 'fill'].includes(fit) || style.objectPosition !== '50% 50%' ||
                style.transform !== 'none' || style.padding !== '0px' || style.borderWidth !== '0px') return;
            // Match the displayed image, including letterboxing or cropping.
            // The controls strip is excluded from the output, not the fit.
            const w = box.width, h = node.getBoundingClientRect().height;
            const scale = Math.min(box.scale, 2048 / Math.max(w, h));
            const canvas = new OffscreenCanvas(Math.round(w * scale), Math.round(box.height * scale));
            const ctx = canvas.getContext('2d', {alpha:false});
            ctx.scale(scale, scale);
            let dw = w, dh = h;
            if (fit !== 'fill') {
                const ratio = (fit === 'cover' ? Math.max : Math.min)(w / frame.displayWidth, h / frame.displayHeight);
                dw = frame.displayWidth * ratio;
                dh = frame.displayHeight * ratio;
            }
            ctx.drawImage(frame, (w - dw) / 2, (h - dh) / 2, dw, dh);
            const blob = await canvas.convertToBlob({type:'image/jpeg', quality:0.94});
            return new Uint8Array(await blob.arrayBuffer()).toBase64();
        } finally {
            frame?.close();
        }
    }
    function inspect() {
        if (lifetime.signal.aborted) return;
        const node = atPoint();
        const box = geometry(node);
        if (!box || node === active) return;
        pointer = node;
        clear();
        active = node;
        rect = box;
        resize.observe(node);
        intersection.observe(node);
        attributes.observe(node, {attributes:true, attributeFilter:['src','srcset','sizes','poster','controls']});
        if (video(node) && matchMedia('(video-dynamic-range: high)').matches) {
            // Cross-origin frames may be unreadable. Keep the normal capture
            // for those, and discard any result invalidated by a seek or resize.
            hdrStill(node, box).catch(() => null).then(still => {
                if (rect === box) emit(still ? {...box, still} : box);
            });
        } else emit(box);
    }
    function schedule() {
        clearTimeout(timer);
        timer = setTimeout(inspect, 180);
    }
    function invalidate() {
        clear();
        schedule();
    }
    function checkPosition() {
        if (!active) return;
        const box = geometry(active);
        if (!box || Object.keys(rect).some(k => Math.abs(rect[k] - box[k]) > 0.25)) invalidate();
    }
    function move(event) {
        if (!event.isTrusted || event.buttons) return;
        x = event.clientX;
        y = event.clientY;
        const node = event.composedPath()[0];
        if (active === node) { checkPosition(); return; }
        if (node === pointer) return;
        pointer = node;
        if (active && rect && x >= rect.left && x <= rect.left + rect.width &&
            y >= rect.top && y <= rect.top + rect.height && atPoint() !== active) clear();
        schedule();
    }
    const resize = new ResizeObserver(checkPosition);
    const intersection = new IntersectionObserver(checkPosition);
    const attributes = new MutationObserver(invalidate);
    const shifts = new PerformanceObserver(checkPosition);
    shifts.observe({type:'layout-shift'});
    function dispose() {
        lifetime.abort();
        clearTimeout(timer);
        shifts.disconnect();
        clear();
        emit({stop:true});
    }
    listen(document, 'pointermove', move);
    listen(document, 'pointerover', move);
    for (const type of ['play','playing','seeking','seeked','pause','emptied','load','error','loadeddata']) {
        listen(document, type, e => {
            if (!e.isTrusted || !media(e.target)) return;
            if (active === e.target) invalidate();
            else if ((e.target === pointer || video(e.target)) &&
                     ['pause','seeked','loadeddata','load'].includes(type)) schedule();
        });
    }
    listen(document, 'scroll', () => {
        if (active || media(pointer)) invalidate();
    });
    listen(window, 'resize', invalidate);
    listen(viewport, 'scroll', invalidate);
    listen(viewport, 'resize', invalidate);
    listen(document, 'fullscreenchange', invalidate);
    listen(document, 'visibilitychange', dispose);
    listen(window, 'pagehide', dispose);
    globalThis.safariumMedia = {next, dispose};
    schedule();
    return next();
})
)JS";

} // namespace safarium
