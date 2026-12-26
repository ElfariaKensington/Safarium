#include "reader_mode.hpp"
#include "reader_scripts.hpp"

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
    std::string js = "(function(){" + fontInstallScript + kReaderFinderHelperJS;
    js += "let prefs={theme:'" + themeTok + "',font:'" + fontTok + "',customTheme:";
    js += initialTheme.empty() ? "false" : "true";
    js += reducedMotion ? ",reduced:true};" : ",reduced:false};";
    js += "const sheetCSS=`";
    js += reader::sheet_css;
    js += "`;";
    js += reader::article_js;
    js += reader::sheet_js;
    js += "})()";
    return js;
}

std::string readerExitScript(bool reducedMotion) {
    return std::string("window.__safariumReader?.hide(") + (reducedMotion ? "true)" : "false)");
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
