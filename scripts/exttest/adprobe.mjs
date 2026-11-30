// node adprobe.mjs <port> <targetPrefix> : visible ad-ish iframes/elements + cookie banner on the current page
import { evalIn } from './cdp.mjs';
const [port, tid] = process.argv.slice(2);
console.log(JSON.stringify(await evalIn(port, tid, `(() => {
  const vis = (e) => { const r = e.getBoundingClientRect(); const s = getComputedStyle(e); return r.width > 20 && r.height > 20 && s.display !== 'none' && s.visibility !== 'hidden'; };
  const ifr = [...document.querySelectorAll('iframe')].filter(vis).map(f => (f.src || f.id || f.name || '').slice(0, 70));
  const adsel = '[id*="google_ads"],[id^="div-gpt"],ins.adsbygoogle,[class*="banner-ad"],[id*="ad-slot"],[class*="adslot"],[data-ad],[class*=" ad-"],[class^="ad-"]';
  const ads = [...document.querySelectorAll(adsel)].filter(vis).map(e => e.tagName + '#' + e.id + '.' + String(e.className).slice(0, 40));
  const txt = document.body.innerText;
  return { iframes: ifr, ads: ads.slice(0, 15), cookieBanner: /Reject All|cookie/i.test(txt), sponsored: (txt.match(/Sponsored|Ad/g) || []).length };
})()`), null, 1));
