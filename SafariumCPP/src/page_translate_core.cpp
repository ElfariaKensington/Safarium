#include "page_translate.hpp"
#include "json_lite.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <unordered_set>

#if defined(_WIN32)
#include <windows.h>
#include <shellapi.h>
#endif

namespace safarium {

#if defined(__APPLE__)
std::string macTranslateLanguageDisplayName(const std::string& code);
std::vector<PreferredLanguage> macSystemPreferredLanguages();
#endif

namespace {

std::string percentEncode(const std::string& value) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(value.size() + value.size() / 4);
    for (unsigned char c : value) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(char(c));
        } else if (c == ' ') {
            out.push_back('+');
        } else {
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0x0F]);
            out.push_back(kHex[c & 0x0F]);
        }
    }
    return out;
}

struct LangEntry {
    const char* code;
    const char* name;
};

constexpr std::array<LangEntry, 36> kCommonLanguages{{
    {"en", "English"},
    {"es", "Spanish"},
    {"fr", "French"},
    {"de", "German"},
    {"it", "Italian"},
    {"pt", "Portuguese"},
    {"nl", "Dutch"},
    {"pl", "Polish"},
    {"ru", "Russian"},
    {"uk", "Ukrainian"},
    {"ja", "Japanese"},
    {"ko", "Korean"},
    {"zh-CN", "Chinese (Simplified)"},
    {"zh-TW", "Chinese (Traditional)"},
    {"ar", "Arabic"},
    {"hi", "Hindi"},
    {"sv", "Swedish"},
    {"no", "Norwegian"},
    {"da", "Danish"},
    {"fi", "Finnish"},
    {"cs", "Czech"},
    {"el", "Greek"},
    {"he", "Hebrew"},
    {"hu", "Hungarian"},
    {"ro", "Romanian"},
    {"th", "Thai"},
    {"vi", "Vietnamese"},
    {"id", "Indonesian"},
    {"ms", "Malay"},
    {"bg", "Bulgarian"},
    {"hr", "Croatian"},
    {"sk", "Slovak"},
    {"sl", "Slovenian"},
    {"sr", "Serbian"},
    {"ca", "Catalan"},
    {"fa", "Persian"},
}};

} // namespace

std::string normalizeTranslateLanguageCode(const std::string& raw) {
    std::string s;
    for (char c : raw) {
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
        s.push_back(c == '_' ? '-' : char(std::tolower(static_cast<unsigned char>(c))));
    }
    if (s.empty() || s == "auto" || s == "und" || s == "zxx") return {};

    // Split BCP-47 subtags by '-'
    std::vector<std::string> parts;
    size_t pos = 0;
    while (pos < s.size()) {
        size_t dash = s.find('-', pos);
        if (dash == std::string::npos) {
            parts.push_back(s.substr(pos));
            break;
        }
        if (dash > pos) parts.push_back(s.substr(pos, dash - pos));
        pos = dash + 1;
    }
    if (parts.empty()) return {};

    const std::string& primary = parts[0];
    if (primary.size() < 2 || primary.size() > 3) return {};
    for (char c : primary) {
        if (c < 'a' || c > 'z') return {};
    }

    if (primary == "zh") {
        for (size_t i = 1; i < parts.size(); ++i) {
            if (parts[i] == "hant" || parts[i] == "tw" || parts[i] == "hk" || parts[i] == "mo") {
                return "zh-TW";
            }
        }
        return "zh-CN";
    }
    if (primary == "iw") return "he";
    if (primary == "in") return "id";
    if (primary == "nb" || primary == "nn") return "no";
    return primary;
}

bool sameTranslateLanguage(const std::string& a, const std::string& b) {
    const std::string na = normalizeTranslateLanguageCode(a);
    const std::string nb = normalizeTranslateLanguageCode(b);
    return !na.empty() && na == nb;
}

bool isPreferredPageLanguage(const std::string& tag, const std::vector<PreferredLanguage>& languages) {
    return std::any_of(languages.begin(), languages.end(), [&](const auto& lang) {
        return sameTranslateLanguage(tag, lang.code);
    });
}

std::string translateLanguageDisplayName(const std::string& code) {
    const std::string norm = normalizeTranslateLanguageCode(code);
    if (norm.empty()) return {};
#if defined(__APPLE__)
    if (auto localized = macTranslateLanguageDisplayName(norm); !localized.empty()) {
        return localized;
    }
#endif
    for (const auto& entry : kCommonLanguages) {
        if (norm == entry.code) return entry.name;
    }
    std::string fallback = norm;
    fallback[0] = char(std::toupper(static_cast<unsigned char>(fallback[0])));
    return fallback;
}

std::vector<PreferredLanguage> systemPreferredLanguages() {
#if defined(__APPLE__)
    auto list = macSystemPreferredLanguages();
    if (!list.empty()) return list;
#elif defined(_WIN32)
    ULONG numLangs = 0;
    ULONG bufSize = 0;
    if (GetUserPreferredUILanguages(MUI_LANGUAGE_NAME, &numLangs, nullptr, &bufSize) && bufSize > 0) {
        std::vector<wchar_t> buf(bufSize);
        if (GetUserPreferredUILanguages(MUI_LANGUAGE_NAME, &numLangs, buf.data(), &bufSize)) {
            std::vector<PreferredLanguage> list;
            std::unordered_set<std::string> seen;
            const wchar_t* p = buf.data();
            while (*p) {
                std::string utf8;
                for (const wchar_t* q = p; *q; ++q) {
                    if (*q < 128) utf8.push_back(char(*q));
                }
                const std::string code = normalizeTranslateLanguageCode(utf8);
                if (!code.empty() && seen.insert(code).second) {
                    list.push_back({code, translateLanguageDisplayName(code)});
                }
                while (*p) ++p;
                ++p;
            }
            if (!list.empty()) return list;
        }
    }
#else
    std::vector<PreferredLanguage> list;
    std::unordered_set<std::string> seen;
    auto parseEnvList = [&](const char* envVal) {
        if (!envVal || !*envVal) return;
        std::string s(envVal);
        size_t pos = 0;
        while (pos < s.size()) {
            size_t sep = s.find(':', pos);
            std::string tok = sep == std::string::npos ? s.substr(pos) : s.substr(pos, sep - pos);
            if (auto dot = tok.find('.'); dot != std::string::npos) tok.resize(dot);
            if (auto at = tok.find('@'); at != std::string::npos) tok.resize(at);
            const std::string code = normalizeTranslateLanguageCode(tok);
            if (!code.empty() && seen.insert(code).second) {
                list.push_back({code, translateLanguageDisplayName(code)});
            }
            if (sep == std::string::npos) break;
            pos = sep + 1;
        }
    };
    parseEnvList(std::getenv("LANGUAGE"));
    parseEnvList(std::getenv("LC_ALL"));
    parseEnvList(std::getenv("LANG"));
    if (!list.empty()) return list;
#endif
    return {{"en", "English"}};
}

#ifndef __APPLE__
void openSystemPreferredLanguages() {
#if defined(_WIN32)
    ShellExecuteA(nullptr, "open", "ms-settings:regionlanguage", nullptr, nullptr, SW_SHOWNORMAL);
#endif
}
#endif

std::string encodeGoogleTranslateBatchBody(const std::vector<std::string>& texts) {
    std::string body;
    size_t approx = 0;
    for (const auto& t : texts) approx += t.size() + 8;
    body.reserve(approx);
    for (size_t i = 0; i < texts.size(); ++i) {
        if (i > 0) body.push_back('&');
        body.append("q=");
        body.append(percentEncode(texts[i]));
    }
    return body;
}

bool parseGoogleTranslateBatchResponse(const std::string& responseJson,
                                       size_t expectedCount,
                                       std::vector<std::string>& outTranslations,
                                       std::string& outDetectedSourceLang) {
    outTranslations.clear();
    outDetectedSourceLang.clear();
    if (expectedCount == 0) return true;

    Json root;
    if (!Json::parse(responseJson, root) || !root.isArray()) return false;
    if (root.aval.size() < expectedCount) return false;

    outTranslations.reserve(expectedCount);
    for (size_t i = 0; i < expectedCount; ++i) {
        const Json& entry = root.aval[i];
        if (entry.isString()) {
            outTranslations.push_back(entry.sval);
        } else if (entry.isArray() && !entry.aval.empty() && entry.aval[0].isString()) {
            outTranslations.push_back(entry.aval[0].sval);
            if (outDetectedSourceLang.empty() && entry.aval.size() >= 2 && entry.aval[1].isString()) {
                outDetectedSourceLang = normalizeTranslateLanguageCode(entry.aval[1].sval);
            }
        } else {
            return false;
        }
    }
    return true;
}

const char* pageTranslateScript() {
    return R"JS(
(function() {
  if (window.__sxTranslate) return true;

  const SKIP_TAGS = new Set([
    'SCRIPT','STYLE','NOSCRIPT','CODE','PRE','KBD','SAMP','VAR',
    'SVG','MATH','CANVAS','IFRAME','OBJECT','EMBED','TEXTAREA','INPUT','SELECT','OPTION'
  ]);

  let activeTarget = '';
  let nodeCounter = 1;
  const nodeMap = new Map();       // id -> { node, orig, lead, core, trail }
  const nodeIdByRef = new WeakMap();
  const translatedNodes = new WeakSet();
  const pendingBatches = new Map(); // batchId -> { titleWanted, groups: [ [nodeId, ...], ... ] }
  let nextBatchId = 1;
  let originalTitle = null;
  let titleTranslated = false;
  let observer = null;
  let dirtyNodes = new Set();
  let hasDynamicPending = false;

  function isSkippedElement(el) {
    let cur = el;
    while (cur && cur.nodeType === 1) {
      if (SKIP_TAGS.has(cur.tagName)) return true;
      if (cur.isContentEditable) return true;
      const tr = cur.getAttribute && cur.getAttribute('translate');
      if (tr === 'no' || tr === 'false') return true;
      if (cur.classList && (cur.classList.contains('notranslate') || cur.classList.contains('skiptranslate'))) return true;
      if (cur.id === 'safarium-reader-overlay') return false;
      cur = cur.parentElement;
    }
    return false;
  }

  function hasTranslatableLetters(str) {
    if (!str || str.length > 2400) return false;
    // Skip pure numbers, punctuation, URLs, or single-symbol controls
    if (/^(https?:\/\/|www\.|[0-9.,:%+\-\/\s()[\]{}|•·—–]+)$/i.test(str)) return false;
    return /[\p{L}]/u.test(str);
  }

  function splitWhitespace(raw) {
    const m = raw.match(/^(\s*)([\s\S]*?)(\s*)$/);
    return m ? [m[1], m[2], m[3]] : ['', raw, ''];
  }

  function detectLanguage() {
    let lang = '';
    try {
      const htmlLang = (document.documentElement && document.documentElement.lang) || '';
      if (htmlLang) lang = htmlLang.trim();
      if (!lang) {
        const meta = document.querySelector('meta[http-equiv="content-language" i], meta[name="language" i]');
        if (meta && meta.content) lang = meta.content.split(',')[0].trim();
      }
      if (!lang) {
        const og = document.querySelector('meta[property="og:locale"]');
        if (og && og.content) lang = og.content.trim();
      }
      if (!lang) {
        const host = (location && location.hostname) || '';
        const wm = host.match(/^([a-z]{2,3})\.(wikipedia|wiktionary|wikiquote|wikisource|wikinews)\.org$/i);
        if (wm) lang = wm[1].toLowerCase();
      }
    } catch (_) {}

    let sample = '';
    try {
      if (document.body) {
        const walker = document.createTreeWalker(document.body, NodeFilter.SHOW_TEXT);
        let n;
        while ((n = walker.nextNode()) && sample.length < 900) {
          const t = (n.nodeValue || '').trim();
          if (t.length >= 2 && !isSkippedElement(n.parentElement)) {
            sample += t + ' ';
          }
        }
      }
    } catch (_) {}

    if (!lang && sample.length >= 12) {
      if (/[\u3040-\u30ff]/.test(sample)) lang = 'ja';
      else if (/[\uac00-\ud7af]/.test(sample)) lang = 'ko';
      else if (/[\u4e00-\u9fff]/.test(sample)) lang = 'zh-CN';
      else if (/[\u0400-\u04ff]/.test(sample)) lang = 'ru';
      else if (/[\u0600-\u06ff]/.test(sample)) lang = 'ar';
      else if (/[\u0370-\u03ff]/.test(sample)) lang = 'el';
      else if (/[\u0590-\u05ff]/.test(sample)) lang = 'he';
      else if (/[\u0900-\u097f]/.test(sample)) lang = 'hi';
      else if (/[\u0e00-\u0e7f]/.test(sample)) lang = 'th';
    }

    return {
      lang: lang,
      hasText: sample.trim().length >= 8 || (document.title || '').trim().length >= 4
    };
  }

  function startObserver() {
    if (observer || !document.body) return;
    try {
      observer = new MutationObserver(function(mutations) {
        if (!activeTarget) return;
        for (let i = 0; i < mutations.length; i++) {
          const m = mutations[i];
          if (m.type === 'childList' && m.addedNodes && m.addedNodes.length) {
            for (let j = 0; j < m.addedNodes.length; j++) {
              dirtyNodes.add(m.addedNodes[j]);
            }
            hasDynamicPending = true;
          }
        }
      });
      observer.observe(document.body, { childList: true, subtree: true });
    } catch (_) {}
  }

  function stopObserver() {
    if (observer) {
      try { observer.disconnect(); } catch (_) {}
      observer = null;
    }
    dirtyNodes.clear();
    hasDynamicPending = false;
  }

  function restoreOriginal() {
    activeTarget = '';
    stopObserver();
    pendingBatches.clear();
    nodeMap.forEach(function(rec) {
      // The same DOM nodes can be translated again after restore or a
      // language switch. Their old IDs no longer have entries in nodeMap.
      nodeIdByRef.delete(rec.node);
      translatedNodes.delete(rec.node);
      try {
        if (rec.node && rec.node.isConnected !== false) {
          rec.node.nodeValue = rec.orig;
        }
      } catch (_) {}
    });
    nodeMap.clear();
    if (originalTitle !== null) {
      try { document.title = originalTitle; } catch (_) {}
      originalTitle = null;
    }
    titleTranslated = false;
    return true;
  }

  function beginTranslation(targetLang) {
    if (activeTarget && activeTarget !== targetLang) {
      restoreOriginal();
    }
    activeTarget = targetLang || '';
    if (!activeTarget) return false;
    if (originalTitle === null) {
      originalTitle = document.title || '';
    }
    titleTranslated = false;
    startObserver();
    return true;
  }

  function collectBatch(maxUnique, maxChars) {
    if (!activeTarget || !document.body) {
      return { batchId: 0, strings: [], hasMore: false };
    }
    maxUnique = maxUnique || 36;
    maxChars = maxChars || 2400;

    const inView = [];
    const offView = [];
    const vh = window.innerHeight || 900;

    const visitRoot = function(root) {
      if (!root) return;
      if (root.nodeType === 3) {
        if (translatedNodes.has(root)) return;
        const parent = root.parentElement;
        if (!parent || isSkippedElement(parent)) return;
        const raw = root.nodeValue || '';
        const parts = splitWhitespace(raw);
        if (!hasTranslatableLetters(parts[1])) return;
        let visible = false;
        try {
          const r = parent.getBoundingClientRect();
          visible = (r.width > 0 || r.height > 0) && r.bottom >= -180 && r.top <= vh + 500;
        } catch (_) {}
        (visible ? inView : offView).push([root, raw, parts[0], parts[1], parts[2]]);
        return;
      }
      if (root.nodeType !== 1) return;
      const walker = document.createTreeWalker(root, NodeFilter.SHOW_TEXT);
      let n;
      while ((n = walker.nextNode())) {
        if (translatedNodes.has(n)) continue;
        const parent = n.parentElement;
        if (!parent || isSkippedElement(parent)) continue;
        const raw = n.nodeValue || '';
        const parts = splitWhitespace(raw);
        if (!hasTranslatableLetters(parts[1])) continue;
        let visible = false;
        try {
          const r = parent.getBoundingClientRect();
          visible = (r.width > 0 || r.height > 0) && r.bottom >= -180 && r.top <= vh + 500;
        } catch (_) {}
        (visible ? inView : offView).push([n, raw, parts[0], parts[1], parts[2]]);
      }
    };

    if (dirtyNodes.size > 0 && nodeMap.size > 0) {
      const roots = Array.from(dirtyNodes);
      dirtyNodes.clear();
      hasDynamicPending = false;
      for (let i = 0; i < roots.length; i++) visitRoot(roots[i]);
    } else {
      hasDynamicPending = false;
      visitRoot(document.body);
    }

    const ordered = inView.concat(offView);
    const strings = [];
    const groups = [];
    const strToGroup = new Map();
    let totalChars = 0;
    let titleWanted = false;

    if (!titleTranslated && originalTitle && hasTranslatableLetters(originalTitle.trim())) {
      const tCore = originalTitle.trim();
      titleWanted = true;
      titleTranslated = true;
      strToGroup.set(tCore, 0);
      strings.push(tCore);
      groups.push([]);
      totalChars += tCore.length;
    }

    let consumedAll = true;
    for (let i = 0; i < ordered.length; i++) {
      const item = ordered[i];
      const node = item[0], raw = item[1], lead = item[2], core = item[3], trail = item[4];
      const existingGroup = strToGroup.get(core);
      if (existingGroup === undefined) {
        if (strings.length >= maxUnique || (strings.length > 0 && totalChars + core.length > maxChars)) {
          consumedAll = false;
          break;
        }
        strToGroup.set(core, strings.length);
        strings.push(core);
        groups.push([]);
        totalChars += core.length;
      }
      const gIdx = strToGroup.get(core);
      let id = nodeIdByRef.get(node);
      if (!id) {
        id = nodeCounter++;
        nodeIdByRef.set(node, id);
        nodeMap.set(id, { node: node, orig: raw, lead: lead, core: core, trail: trail });
      }
      translatedNodes.add(node);
      groups[gIdx].push(id);
    }

    if (strings.length === 0) {
      return { batchId: 0, strings: [], hasMore: false };
    }

    const batchId = nextBatchId++;
    pendingBatches.set(batchId, { titleWanted: titleWanted, groups: groups });
    return { batchId: batchId, strings: strings, hasMore: !consumedAll };
  }

  function applyBatch(batchId, translations) {
    const batch = pendingBatches.get(batchId);
    pendingBatches.delete(batchId);
    if (!batch || !Array.isArray(translations)) return false;
    if (!activeTarget) return false;

    if (batch.titleWanted && typeof translations[0] === 'string' && translations[0].length > 0) {
      try { document.title = translations[0]; } catch (_) {}
    }

    for (let g = 0; g < batch.groups.length && g < translations.length; g++) {
      const translated = translations[g];
      if (typeof translated !== 'string' || !translated.length) continue;
      const ids = batch.groups[g];
      for (let k = 0; k < ids.length; k++) {
        const rec = nodeMap.get(ids[k]);
        if (!rec || !rec.node) continue;
        try {
          if (rec.node.isConnected !== false) {
            rec.node.nodeValue = rec.lead + translated + rec.trail;
          }
        } catch (_) {}
      }
    }
    return true;
  }

  window.__sxTranslate = {
    detectLanguage: detectLanguage,
    beginTranslation: beginTranslation,
    collectBatch: collectBatch,
    applyBatch: applyBatch,
    restoreOriginal: restoreOriginal,
    hasDynamicPending: function() { return !!activeTarget && hasDynamicPending; },
    activeTarget: function() { return activeTarget; }
  };
  return true;
})();
)JS";
}

} // namespace safarium
