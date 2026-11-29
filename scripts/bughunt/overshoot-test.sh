#!/bin/bash
# scripts/bughunt/overshoot-test.sh <urlSubstr> <startY> "<fling1 spec>" <gapSec> "<gesture2 spec>"
# Test instance must run with SAFARIUM_SCROLL_DEBUG=1 and CDP :9222. Fling 1 drives the page into an edge overshoot;
# gesture 2 starts gapSec later (mid-bounce). Prints scrollY before gesture 2 and after it: if gesture 2 scrolls the
# page, scrolling during overshoot is NOT blocked.
D=$(cd "$(dirname "$0")/../flicker" && pwd); M=$1; Y=$2; F1=$3; GAP=$4; F2=$5
"$D/order.sh" front; sleep 0.4
node "$D/cdp.mjs" "$M" "(()=>{scrollTo(0,$Y);window.__s=[];const t0=performance.now();(function f(){__s.push([Math.round(performance.now()-t0),Math.round(scrollY)]);if(performance.now()-t0<4000)requestAnimationFrame(f)})();return scrollY})()" >/dev/null
sleep 1.5; : > /tmp/safarium-scroll.log
"$D/fling.sh" "$F1"; sleep "$GAP"
node "$D/cdp.mjs" "$M" "window.__mark=__s.length; Math.round(scrollY)" | tr -d '\n'; echo " <- scrollY when gesture 2 starts"
"$D/fling.sh" "$F2"; sleep 1.6
node "$D/cdp.mjs" "$M" "(()=>{const a=__s.slice(__mark);const ys=a.map(x=>x[1]);return 'after gesture 2: min '+Math.min(...ys)+' max '+Math.max(...ys)+' end '+Math.round(scrollY)})()"
"$D/order.sh" back
echo "engine log lines: $(grep -c . /tmp/safarium-scroll.log)"
