#include "reader_mode.hpp"

#include <algorithm>
#include <cctype>
#include <string_view>

namespace safarium {

namespace {

std::string sanitizeReaderToken(const std::string& token, const char* fallback) {
    std::string out;
    out.reserve(token.size());
    for (unsigned char c : token) {
        if (std::isalnum(c)) out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out.empty() ? std::string(fallback) : out;
}

// Shared DOM article-finder IIFE body used by both availability checks and article extraction
// so Reader availability always matches what Reader actually extracts.
constexpr const char* kReaderFinderHelperJS = R"READERFIND(
function findReaderCandidate(){
  var existing=document.getElementById('safarium-reader-overlay');
  if(existing&&!existing.classList.contains('sr-exiting')){
    return {available:true,root:document.getElementById('safarium-reader-article')||document.body};
  }
  if(!document.body) return {available:false,root:null};
  var ct=(document.contentType||'').toLowerCase();
  if(ct&&ct.indexOf('html')<0&&ct.indexOf('xml')<0) return {available:false,root:null};
  var proto=(location&&location.protocol)||'';
  if(proto!=='http:'&&proto!=='https:') return {available:false,root:null};

  var host=(location.hostname||'').toLowerCase();
  var path=(location.pathname||'/');
  var search=(location.search||'');
  var isRootPath=(path==='/'||/^\/index\.[a-z0-9]+$/i.test(path));
  var isSearchPath=/^\/(search|results|find|explore|discover)(\/|$)/i.test(path)||
    (/[?&](q|query|search_query|p)=/i.test(search)&&/(google|bing|duckduckgo|yahoo|yandex|baidu|ecosia|kagi|brave)\./i.test(host));

  function isVisible(el){
    if(!el||el.nodeType!==1) return false;
    if(el.hidden||el.getAttribute('aria-hidden')==='true') return false;
    var cs=window.getComputedStyle?window.getComputedStyle(el):null;
    if(cs&&(cs.display==='none'||cs.visibility==='hidden'||parseFloat(cs.opacity)===0)) return false;
    if(el.getBoundingClientRect){
      var r=el.getBoundingClientRect();
      if(r.width===0&&r.height===0) return false;
    }
    return true;
  }

  var vw=Math.max(window.innerWidth||0,document.documentElement?document.documentElement.clientWidth:0,1);
  var vh=Math.max(window.innerHeight||0,document.documentElement?document.documentElement.clientHeight:0,1);
  var hasLargeVideo=false;
  var vids=document.querySelectorAll('video');
  for(var vi=0;vi<vids.length;vi++){
    if(!isVisible(vids[vi])) continue;
    var vr=vids[vi].getBoundingClientRect();
    if(vr.width>=320&&vr.height>=180&&(vr.width*vr.height)/(vw*vh)>=0.20){hasLargeVideo=true;break;}
  }

  var hasPasswordInput=false;
  var pws=document.querySelectorAll('input[type="password"]');
  for(var pi=0;pi<pws.length;pi++){if(isVisible(pws[pi])){hasPasswordInput=true;break;}}

  var EXCLUDE='nav,header,footer,aside,menu,dialog,script,style,noscript,template,svg,canvas,iframe,select,button,'+
    '[role="navigation"],[role="banner"],[role="contentinfo"],[role="complementary"],[role="search"],[role="dialog"],[role="menu"],[aria-hidden="true"],'+
    '.navbox,.infobox,.reflist,.sidebar,.comments,#comments,.comment,.cookie,.modal,.popup,.breadcrumb,.toc,#toc';
  var SEMANTIC='article,#mw-content-text .mw-parser-output,.mw-parser-output,[itemprop="articleBody"],.post-content,.article-body,.entry-content,.story-body,[role="article"]';
  var BLOCK_TAGS=/^(P|DIV|UL|OL|TABLE|SECTION|ARTICLE|ASIDE|HEADER|FOOTER|NAV|MAIN|FORM|BLOCKQUOTE|PRE|H1|H2|H3|H4|H5|H6)$/;

  function insideSmallOrAuthForm(el){
    var f=el.closest('form');
    if(!f) return false;
    if(f.querySelector('input[type="password"],input[type="search"],[role="search"]')) return true;
    var ft=(f.innerText||'').replace(/\s+/g,' ').trim();
    return ft.length<900;
  }

  function hasBlockChild(el){
    for(var c=el.firstElementChild;c;c=c.nextElementSibling){
      if(BLOCK_TAGS.test(c.tagName)) return true;
    }
    return false;
  }

  var stats=new Map();
  function addStat(container,len,linkLen,sents,isSemantic){
    if(!container||container===document.documentElement) return;
    var s=stats.get(container);
    if(!s){s={el:container,chars:0,linkChars:0,paras:0,longParas:0,sentences:0,score:0,semantic:!!isSemantic};stats.set(container,s);}
    s.chars+=len;
    s.linkChars+=linkLen;
    s.paras+=1;
    if(len>=100) s.longParas+=1;
    s.sentences+=sents;
    s.score+=Math.sqrt(Math.max(0,len-55));
    if(isSemantic) s.semantic=true;
  }

  var nodes=document.querySelectorAll('p,blockquote,div,section');
  var visited=0;
  for(var i=0;i<nodes.length&&visited<1200;i++){
    var el=nodes[i];
    if(el.id==='safarium-reader-overlay'||el.closest('#safarium-reader-overlay')) continue;
    var tg=el.tagName;
    var isDivLike=(tg==='DIV'||tg==='SECTION');
    if(isDivLike&&hasBlockChild(el)) continue;
    visited++;
    if(!isVisible(el)) continue;
    if(el.closest(EXCLUDE)) continue;
    if(insideSmallOrAuthForm(el)) continue;
    var raw=(el.innerText||el.textContent||'').replace(/\s+/g,' ').trim();
    var len=raw.length;
    if(len<(isDivLike?120:55)) continue;
    if(el.closest('table,thead,tbody,tr')&&len<180) continue;
    if(tg==='P'&&el.closest('blockquote')) continue;

    var linkLen=0;
    var anchors=el.querySelectorAll('a');
    for(var ai=0;ai<anchors.length;ai++){
      linkLen+=((anchors[ai].innerText||'').replace(/\s+/g,' ').trim().length);
    }
    if(linkLen/len>0.65) continue;

    var sentenceMatches=raw.match(/[.!?\u3002\uFF01\uFF1F](?:\s|$|["'\u201D\u2019\)\]])/g);
    var sents=sentenceMatches?sentenceMatches.length:0;
    var words=raw.split(/\s+/).length;
    if(words<8&&sents===0) continue;
    var effectiveSents=Math.max(sents,len>=140&&words>=20?1:0);

    var owner=el.closest(SEMANTIC);
    var semantic=!!owner;
    if(!owner) owner=el.closest('main,[role="main"]');
    if(!owner){
      owner=el.parentElement;
      if(owner&&owner!==document.body&&owner.children.length===1&&owner.parentElement&&owner.parentElement!==document.body){
        owner=owner.parentElement;
      }
    }
    addStat(owner,len,linkLen,effectiveSents,semantic);
  }

  var best=null;
  stats.forEach(function(s){
    if(s.chars<380||s.paras<2||s.sentences<3) return;
    if(s.linkChars/s.chars>0.55) return;
    var rank=s.score+(s.semantic?8:0);
    if(!best||rank>best.rank){best={stat:s,rank:rank};}
  });
  if(!best) return {available:false,root:null};
  var b=best.stat;
  if(isSearchPath&&!(b.semantic&&b.chars>=700)) return {available:false,root:null};
  if(hasPasswordInput&&!(b.semantic&&b.chars>=750&&b.paras>=3)) return {available:false,root:null};
  if(hasLargeVideo&&!(b.chars>=750&&b.paras>=3)) return {available:false,root:null};

  var ok=false;
  if(isRootPath){
    ok=(b.semantic&&b.chars>=500&&b.paras>=2&&b.longParas>=1)||
       (b.chars>=750&&b.paras>=3&&b.longParas>=2&&b.score>=28);
  }else{
    ok=(b.semantic&&b.chars>=380&&b.paras>=2&&b.longParas>=1)||
       (b.score>=20&&b.chars>=450&&b.paras>=2&&b.longParas>=1)||
       (b.chars>=650&&b.paras>=3);
  }
  return {available:ok,root:ok?b.el:null};
}
)READERFIND";

} // namespace

bool readerEligibleUrl(const std::string& url) {
    if (!url.starts_with("http://") && !url.starts_with("https://")) return false;
    const size_t hostStart = url.find("://") + 3;
    if (hostStart >= url.size()) return false;
    const size_t hostEnd = url.find_first_of("/?#", hostStart);
    const std::string_view host(url.data() + hostStart,
                                (hostEnd == std::string::npos ? url.size() : hostEnd) - hostStart);
    return !host.empty();
}

std::string readerDocumentUrlKey(const std::string& url) {
    const size_t hash = url.find('#');
    return hash == std::string::npos ? url : url.substr(0, hash);
}

std::string readerAvailabilityScript() {
    return std::string("(function(){") + kReaderFinderHelperJS +
           "try{return !!findReaderCandidate().available;}catch(e){return false;}})()";
}

std::string readerEnterScript(const std::string& fontInstallScript, bool darkMode, bool reducedMotion,
                              const std::string& initialTheme, const std::string& initialFont) {
    const std::string themeTok = initialTheme.empty()
        ? std::string(darkMode ? "black" : "white")
        : sanitizeReaderToken(initialTheme, darkMode ? "black" : "white");
    const std::string fontTok = sanitizeReaderToken(initialFont, "sf");
    const char* customThemeFlag = initialTheme.empty() ? "false" : "true";
    const char* reducedFlag = reducedMotion ? "true" : "false";
    std::string js = "(function(){" + fontInstallScript + kReaderFinderHelperJS;
    js += std::string(R"READERJS(
var REDUCED=)READERJS") + reducedFlag + R"READERJS(||(window.matchMedia&&window.matchMedia('(prefers-reduced-motion: reduce)').matches);
var seq=(window.__safariumReaderSeq||0)+1;
window.__safariumReaderSeq=seq;
if(window.__safariumReaderExitTimer){clearTimeout(window.__safariumReaderExitTimer);window.__safariumReaderExitTimer=0;}

var existingOv=document.getElementById('safarium-reader-overlay');
if(existingOv&&existingOv.classList.contains('sr-exiting')){
  existingOv.classList.remove('sr-exiting');
  existingOv.classList.toggle('sr-reduced',!!REDUCED);
  existingOv.style.pointerEvents='auto';
  existingOv.style.visibility='visible';
  existingOv.dataset.srState=REDUCED?'open':'entering';
  if(document.documentElement&&existingOv.dataset.srPrevHtmlOverflow!==undefined){
    document.documentElement.style.overflow='hidden';
  }
  void existingOv.offsetHeight;
  requestAnimationFrame(function(){
    if(window.__safariumReaderSeq!==seq) return;
    existingOv.classList.add('sr-open');
  });
  return;
}
if(existingOv) existingOv.remove();
var oldS=document.getElementById('safarium-reader-style');
if(oldS) oldS.remove();

var THEMES={
  white:{surround:'#EBEBEF',bg:'#FFFFFF',fg:'#1D1D1F',hd:'#000000',muted:'#6E6E73',link:'#0066CC',div:'#E5E5EA',codeBg:'#F5F5F7',sheetBorder:'rgba(0,0,0,0.06)'},
  sepia:{surround:'#ECE1CB',bg:'#F8F1E3',fg:'#4F321C',hd:'#3B2412',muted:'#856B52',link:'#9B5B13',div:'#E2D6BE',codeBg:'#EFE5D0',sheetBorder:'rgba(79,50,28,0.09)'},
  gray:{surround:'#3A3A3D',bg:'#4A4A4D',fg:'#E5E5E7',hd:'#FFFFFF',muted:'#B0B0B5',link:'#66B2FF',div:'#636366',codeBg:'#3A3A3D',sheetBorder:'rgba(255,255,255,0.08)'},
  black:{surround:'#08080A',bg:'#141416',fg:'#D8D8DC',hd:'#FFFFFF',muted:'#8E8E93',link:'#5AC8FA',div:'#2C2C2E',codeBg:'#1C1C1E',sheetBorder:'rgba(255,255,255,0.08)'}
};
var FONTS=[
  {id:'athelas',name:'Athelas',css:'Athelas, Georgia, serif'},
  {id:'charter',name:'Charter',css:'Charter, "New York", SafariumReader, Georgia, serif'},
  {id:'georgia',name:'Georgia',css:'Georgia, serif'},
  {id:'iowan',name:'Iowan',css:'"Iowan Old Style", Georgia, serif'},
  {id:'newyork',name:'New York',css:'"New York", ui-serif, Georgia, serif'},
  {id:'palatino',name:'Palatino',css:'Palatino, "Palatino Linotype", serif'},
  {id:'sf',name:'San Francisco',css:'-apple-system, BlinkMacSystemFont, "SF Pro Text", "Helvetica Neue", sans-serif'},
  {id:'seravek',name:'Seravek',css:'Seravek, -apple-system, sans-serif'},
  {id:'times',name:'Times New Roman',css:'"Times New Roman", Times, serif'}
];
var prefs={theme:')READERJS" + themeTok + R"READERJS(',font:')READERJS" + fontTok + R"READERJS(',size:19,customTheme:)READERJS" + customThemeFlag + R"READERJS(};

var css=
'#safarium-reader-overlay{position:fixed;inset:0;z-index:2147483647;overflow:hidden;-webkit-font-smoothing:antialiased;pointer-events:auto;}'
+'#safarium-reader-overlay *{box-sizing:border-box;}'
+'#safarium-reader-backdrop{position:fixed;inset:0;pointer-events:none;opacity:0;will-change:opacity;transition:opacity 280ms cubic-bezier(0.22,1,0.36,1),background 200ms ease;}'
+'#safarium-reader-overlay.sr-open #safarium-reader-backdrop{opacity:1;}'
+'#safarium-reader-overlay.sr-exiting #safarium-reader-backdrop{opacity:0;transition:opacity 180ms ease-out;}'
+'#safarium-reader-scroll{position:fixed;inset:0;overflow-y:auto;overflow-x:hidden;-webkit-overflow-scrolling:touch;transform:translate3d(0,calc(100vh + 48px),0);will-change:transform,opacity;transition:transform 340ms cubic-bezier(0.22,1,0.36,1),opacity 200ms ease;}'
+'#safarium-reader-overlay.sr-open #safarium-reader-scroll{transform:translate3d(0,0,0);}'
+'#safarium-reader-overlay.sr-exiting #safarium-reader-scroll{overflow:hidden;transform:translate3d(0,calc(100vh + 48px),0);transition:transform 280ms cubic-bezier(0.38,0,0.25,1);}'
+'#safarium-reader-sheet{max-width:780px;min-height:100%;margin:0 auto;position:relative;border-radius:14px 14px 0 0;box-shadow:0 -8px 34px rgba(0,0,0,0.18),0 0 0 1px var(--sr-sheet-border);transition:border-radius 340ms ease,box-shadow 340ms ease,background 200ms ease,color 200ms ease;}'
+'#safarium-reader-overlay.sr-open #safarium-reader-sheet{border-radius:0;box-shadow:0 0 24px rgba(0,0,0,0.06),0 0 0 1px var(--sr-sheet-border);}'
+'#safarium-reader-overlay.sr-exiting #safarium-reader-sheet{border-radius:14px 14px 0 0;box-shadow:0 -8px 34px rgba(0,0,0,0.18),0 0 0 1px var(--sr-sheet-border);transition:border-radius 120ms ease,box-shadow 120ms ease;}'
+'#safarium-reader-overlay.sr-reduced #safarium-reader-backdrop{transition:opacity 150ms ease,background 200ms ease;}'
+'#safarium-reader-overlay.sr-reduced #safarium-reader-scroll{transform:none;opacity:0;transition:opacity 160ms ease;}'
+'#safarium-reader-overlay.sr-reduced.sr-open #safarium-reader-scroll{transform:none;opacity:1;}'
+'#safarium-reader-overlay.sr-reduced.sr-exiting #safarium-reader-scroll{transform:none;opacity:0;transition:opacity 140ms ease;}'
+'#safarium-reader-overlay.sr-reduced #safarium-reader-sheet{border-radius:0;box-shadow:0 0 0 1px var(--sr-sheet-border);}'
+'#safarium-reader-article{max-width:688px;margin:0 auto;padding:56px 40px 128px 40px;}'
+'#safarium-reader-domain{font-family:-apple-system,BlinkMacSystemFont,"SF Pro Text",sans-serif;font-size:12px;font-weight:600;letter-spacing:0.06em;text-transform:uppercase;margin:0 0 10px 0;}'
+'#safarium-reader-article h1{font-size:1.85em;line-height:1.2;font-weight:700;margin:0 0 14px 0;letter-spacing:-0.015em;}'
+'#safarium-reader-byline{font-family:-apple-system,BlinkMacSystemFont,"SF Pro Text",sans-serif;font-size:13.5px;line-height:1.4;margin:0 0 24px 0;padding-bottom:18px;border-bottom:1px solid var(--sr-div);}'
+'#safarium-reader-article h2{font-size:1.32em;line-height:1.3;font-weight:700;margin:1.7em 0 0.6em 0;}'
+'#safarium-reader-article h3,#safarium-reader-article h4{font-size:1.12em;line-height:1.35;font-weight:600;margin:1.4em 0 0.5em 0;}'
+'#safarium-reader-article p{margin:0 0 1.05em 0;line-height:1.68;}'
+'#safarium-reader-article ul,#safarium-reader-article ol{margin:0 0 1.1em 0;padding-left:1.5em;line-height:1.66;}'
+'#safarium-reader-article li{margin:0 0 0.45em 0;}'
+'#safarium-reader-article a{color:var(--sr-link);text-decoration:underline;text-underline-offset:2px;}'
+'#safarium-reader-article blockquote{margin:1.2em 0;padding:2px 0 2px 18px;border-left:3px solid var(--sr-div);font-style:italic;opacity:0.9;}'
+'#safarium-reader-article pre{margin:1.1em 0;padding:14px 16px;border-radius:10px;background:var(--sr-code);overflow-x:auto;font-family:ui-monospace,SFMono-Regular,Menlo,monospace;font-size:0.84em;line-height:1.5;}'
+'#safarium-reader-article code{font-family:ui-monospace,SFMono-Regular,Menlo,monospace;font-size:0.88em;padding:1px 4px;border-radius:4px;background:var(--sr-code);}'
+'#safarium-reader-article pre code{padding:0;background:transparent;}'
+'#safarium-reader-article figure{margin:1.5em 0;text-align:center;}'
+'#safarium-reader-article img{max-width:100%;height:auto;border-radius:8px;display:block;margin:1.3em auto;}'
+'#safarium-reader-article figcaption{font-family:-apple-system,sans-serif;font-size:13px;color:var(--sr-muted);margin-top:8px;}'
+'#safarium-reader-article hr{border:0;border-top:1px solid var(--sr-div);margin:1.8em 0;}';

var st=document.createElement('style'); st.id='safarium-reader-style'; st.textContent=css;
(document.head||document.documentElement).appendChild(st);

var found=findReaderCandidate();
var root=(found&&found.root)||document.querySelector('article, [role="main"], #mw-content-text .mw-parser-output, main, .post-content, .article-body, .entry-content')||document.body;
var titleEl=document.querySelector('article h1, main h1, h1');
var titleTxt=(titleEl&&titleEl.innerText.trim())||document.title||'Reader';
var authorMeta=document.querySelector('meta[name="author"], meta[property="article:author"]');
var timeEl=document.querySelector('article time, time[datetime], .byline');
var bylineParts=[];
if(authorMeta&&authorMeta.content) bylineParts.push(authorMeta.content.trim());
if(timeEl&&timeEl.innerText&&timeEl.innerText.trim().length<60){var tt=timeEl.innerText.trim(); if(bylineParts.indexOf(tt)<0) bylineParts.push(tt);}

var ov=document.createElement('div'); ov.id='safarium-reader-overlay';
if(REDUCED) ov.classList.add('sr-reduced');
ov.dataset.srState=REDUCED?'open':'entering';
if(document.documentElement){
  ov.dataset.srPrevHtmlOverflow=document.documentElement.style.overflow||'';
  document.documentElement.style.overflow='hidden';
}

var backdrop=document.createElement('div'); backdrop.id='safarium-reader-backdrop';
var scroller=document.createElement('div'); scroller.id='safarium-reader-scroll';
var sheet=document.createElement('div'); sheet.id='safarium-reader-sheet';

var art=document.createElement('article'); art.id='safarium-reader-article';
var dom=document.createElement('div'); dom.id='safarium-reader-domain'; dom.textContent=(location.hostname||'').replace(/^www\./,'');
if(dom.textContent) art.appendChild(dom);
var h1=document.createElement('h1'); h1.textContent=titleTxt; art.appendChild(h1);
if(bylineParts.length){var by=document.createElement('div'); by.id='safarium-reader-byline'; by.textContent=bylineParts.join(' \u00B7 '); art.appendChild(by);}
else{var hr0=document.createElement('hr'); hr0.style.margin='0 0 24px 0'; art.appendChild(hr0);}

var seen=new Set([titleTxt.toLowerCase()]);
function cleanInline(src,dst){
  for(var i=0;i<src.childNodes.length;i++){
    var n=src.childNodes[i];
    if(n.nodeType===3){dst.appendChild(document.createTextNode(n.nodeValue));}
    else if(n.nodeType===1){
      var t=n.tagName.toLowerCase();
      if(t==='script'||t==='style'||t==='noscript'||t==='svg') continue;
      if(t==='a'&&n.href){var a=document.createElement('a'); a.href=n.href; a.textContent=n.innerText; dst.appendChild(a);}
      else if(t==='strong'||t==='b'||t==='em'||t==='i'||t==='code'){var el=document.createElement(t); el.textContent=n.innerText; dst.appendChild(el);}
      else{cleanInline(n,dst);}
    }
  }
}
var nodes=root.querySelectorAll('h2,h3,h4,p,blockquote,ul,ol,pre,figure,img');
var count=0;
for(var i=0;i<nodes.length&&count<180;i++){
  var el=nodes[i];
  if(el.closest('nav,header,footer,aside,.navbox,.infobox,.reflist,.sidebar,.comments,[role="navigation"],[aria-hidden="true"]')) continue;
  var tg=el.tagName.toLowerCase();
  if(tg==='img'){
    if(el.closest('figure')) continue;
    var r=el.getBoundingClientRect();
    if((el.naturalWidth||r.width)<160||(el.naturalHeight||r.height)<100) continue;
    var im=document.createElement('img'); im.src=el.currentSrc||el.src; im.alt=el.alt||'';
    art.appendChild(im); count++; continue;
  }
  if(tg==='figure'){
    var img=el.querySelector('img'); if(!img) continue;
    var fg=document.createElement('figure');
    var im2=document.createElement('img'); im2.src=img.currentSrc||img.src; im2.alt=img.alt||''; fg.appendChild(im2);
    var fc=el.querySelector('figcaption'); if(fc&&fc.innerText.trim()){var cap=document.createElement('figcaption'); cap.textContent=fc.innerText.trim(); fg.appendChild(cap);}
    art.appendChild(fg); count++; continue;
  }
  if((tg==='p'||tg==='li')&&el.closest('blockquote,ul,ol')) continue;
  var txt=(el.innerText||'').replace(/\[edit\]/g,'').replace(/\s+/g,' ').trim();
  if(!txt||txt.length<3||/^[\u2022\u00B7|\-*\u2014]+$/.test(txt)) continue;
  var key=txt.toLowerCase(); if(seen.has(key)) continue; seen.add(key);
  var outEl=document.createElement(tg);
  if(tg==='ul'||tg==='ol'){
    var lis=el.querySelectorAll(':scope > li');
    for(var li=0;li<lis.length;li++){var tli=(lis[li].innerText||'').trim(); if(!tli) continue; var liEl=document.createElement('li'); cleanInline(lis[li],liEl); outEl.appendChild(liEl);}
    if(!outEl.childNodes.length) continue;
  }else if(tg==='pre'){
    outEl.textContent=el.innerText;
  }else{
    cleanInline(el,outEl);
  }
  art.appendChild(outEl); count++;
}
if(count<2){
  var raw=(root.innerText||'').split(/\n+/);
  for(var j=0;j<raw.length&&count<80;j++){
    var t=raw[j].replace(/\s+/g,' ').trim();
    if(!t||t.length<3) continue;
    var k=t.toLowerCase(); if(seen.has(k)) continue; seen.add(k);
    var p=document.createElement('p'); p.textContent=t; art.appendChild(p); count++;
  }
}
function applyPrefs(){
  var th=THEMES[prefs.theme]||THEMES.white;
  var fn=FONTS.find(function(x){return x.id===prefs.font;})||FONTS[6];
  backdrop.style.background=th.surround;
  sheet.style.background=th.bg;
  sheet.style.color=th.fg;
  ov.dataset.srTheme=prefs.theme;
  ov.dataset.srFont=fn.id;
  ov.style.setProperty('--sr-link',th.link);
  ov.style.setProperty('--sr-div',th.div);
  ov.style.setProperty('--sr-muted',th.muted);
  ov.style.setProperty('--sr-code',th.codeBg);
  ov.style.setProperty('--sr-sheet-border',th.sheetBorder);
  art.style.fontFamily=fn.css; art.style.fontSize=prefs.size+'px';
  dom.style.color=th.muted; h1.style.color=th.hd;
  var by=document.getElementById('safarium-reader-byline'); if(by) by.style.color=th.muted;
}
window.__safariumReaderSetTheme=function(themeId){
  if(THEMES[themeId]){
    prefs.theme=themeId;
    prefs.customTheme=true;
    applyPrefs();
  }
};
window.__safariumReaderSetFont=function(fontId){
  if(FONTS.some(function(x){return x.id===fontId;})){
    prefs.font=fontId;
    applyPrefs();
  }
};
window.__safariumReaderSetDark=function(isDark){
  if(!prefs.customTheme){
    prefs.theme=isDark?'black':'white';
    applyPrefs();
  }
};
applyPrefs();
sheet.appendChild(art);
scroller.appendChild(sheet);
ov.appendChild(backdrop);
ov.appendChild(scroller);
document.body.appendChild(ov);

scroller.addEventListener('transitionend',function(e){
  if(e.target!==scroller) return;
  if(window.__safariumReaderSeq!==seq) return;
  if(ov.classList.contains('sr-open')&&!ov.classList.contains('sr-exiting')){
    ov.dataset.srState='open';
  }
});

// Flush initial off-screen layout before triggering the Safari slide-up transition.
void ov.offsetHeight;
requestAnimationFrame(function(){
  if(window.__safariumReaderSeq!==seq) return;
  ov.classList.add('sr-open');
});
setTimeout(function(){
  if(window.__safariumReaderSeq===seq&&ov.classList.contains('sr-open')&&!ov.classList.contains('sr-exiting')){
    ov.dataset.srState='open';
  }
},420);
})();)READERJS";
    return js;
}

std::string readerExitScript(bool reducedMotion) {
    const char* reducedFlag = reducedMotion ? "true" : "false";
    return std::string(R"READEREXIT((function(){
var REDUCED=)READEREXIT") + reducedFlag + R"READEREXIT(||(window.matchMedia&&window.matchMedia('(prefers-reduced-motion: reduce)').matches);
var ov=document.getElementById('safarium-reader-overlay');
var st=document.getElementById('safarium-reader-style');
if(!ov){if(st) st.remove(); return;}
var seq=(window.__safariumReaderSeq||0)+1;
window.__safariumReaderSeq=seq;
if(window.__safariumReaderExitTimer){clearTimeout(window.__safariumReaderExitTimer);window.__safariumReaderExitTimer=0;}
if(document.documentElement&&ov.dataset.srPrevHtmlOverflow!==undefined){
  document.documentElement.style.overflow=ov.dataset.srPrevHtmlOverflow;
}
ov.style.pointerEvents='none';
ov.classList.toggle('sr-reduced',!!REDUCED);
ov.dataset.srState='exiting';

function cleanup(){
  if(window.__safariumReaderSeq!==seq) return;
  if(window.__safariumReaderExitTimer){clearTimeout(window.__safariumReaderExitTimer);window.__safariumReaderExitTimer=0;}
  var cur=document.getElementById('safarium-reader-overlay');
  if(cur){cur.style.visibility='hidden'; cur.remove();}
  var curS=document.getElementById('safarium-reader-style'); if(curS) curS.remove();
  try{delete window.__safariumReaderSetDark; delete window.__safariumReaderSetTheme; delete window.__safariumReaderSetFont;}catch(e){}
}

var scroller=document.getElementById('safarium-reader-scroll');
if(scroller){
  scroller.addEventListener('transitionend',function(e){
    if(e.target===scroller&&(e.propertyName==='transform'||e.propertyName==='opacity')) cleanup();
  });
}
void ov.offsetHeight;
ov.classList.remove('sr-open');
ov.classList.add('sr-exiting');
window.__safariumReaderExitTimer=setTimeout(cleanup,REDUCED?200:360);
})();)READEREXIT";
}

std::string readerSetThemeScript(const std::string& themeId) {
    return "(function(){if(window.__safariumReaderSetTheme)window.__safariumReaderSetTheme('" +
           sanitizeReaderToken(themeId, "white") + "');})();";
}

std::string readerSetFontScript(const std::string& fontId) {
    return "(function(){if(window.__safariumReaderSetFont)window.__safariumReaderSetFont('" +
           sanitizeReaderToken(fontId, "sf") + "');})();";
}

std::string readerDarkModeSyncScript(bool darkMode) {
    return std::string("(function(){if(window.__safariumReaderSetDark)window.__safariumReaderSetDark(") +
           (darkMode ? "true" : "false") + ");})();";
}

} // namespace safarium
