#include "touch_discovery.hpp"
#include "json_lite.hpp"

#include <algorithm>
#include <charconv>
#include <cctype>
#include <cstdint>
#include <map>
#include <set>
#include <sstream>
#include <string_view>

namespace safarium {
namespace {

using Attributes = std::map<std::string, std::string>;

std::string lower(std::string value) {
    for (auto& c : value) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return value;
}

std::string trim(std::string_view value) {
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.front()))) value.remove_prefix(1);
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back()))) value.remove_suffix(1);
    return std::string(value);
}

std::string attribute(const Attributes& attrs, const char* key) {
    auto found = attrs.find(key);
    return found == attrs.end() ? std::string{} : found->second;
}

bool attributeNameChar(char ch) {
    return std::isalnum(static_cast<unsigned char>(ch)) || ch == '_' || ch == '-';
}

void appendUTF8(std::string& out, uint32_t cp) {
    if (cp == 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return;
    if (cp < 0x80) {
        out += static_cast<char>(cp);
    } else if (cp < 0x800) {
        out += static_cast<char>(0xC0 | (cp >> 6));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out += static_cast<char>(0xE0 | (cp >> 12));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (cp >> 18));
        out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    }
}

std::string decodeEntities(std::string_view value) {
    std::string output;
    for (size_t i = 0; i < value.size(); ++i) {
        if (value[i] == '&') {
            const size_t end = value.find(';', i + 1);
            if (end != std::string_view::npos && end - i <= 12) {
                const auto entity = value.substr(i + 1, end - i - 1);
                if (entity == "amp") output += '&';
                else if (entity == "quot") output += '"';
                else if (entity == "apos" || entity == "#39") output += '\'';
                else if (entity == "lt") output += '<';
                else if (entity == "gt") output += '>';
                else if (entity == "nbsp") output += ' ';
                else if (entity == "mdash") output += "\xE2\x80\x94";
                else if (entity == "ndash") output += "\xE2\x80\x93";
                else if (entity == "hellip") output += "\xE2\x80\xA6";
                else if (entity == "rsquo") output += "\xE2\x80\x99";
                else if (entity == "lsquo") output += "\xE2\x80\x98";
                else if (entity == "rdquo") output += "\xE2\x80\x9D";
                else if (entity == "ldquo") output += "\xE2\x80\x9C";
                else if (entity.size() >= 2 && entity[0] == '#') {
                    uint32_t cp = 0;
                    const bool hex = entity.size() >= 3 && (entity[1] == 'x' || entity[1] == 'X');
                    const auto num = entity.substr(hex ? 2 : 1);
                    auto res = std::from_chars(num.data(), num.data() + num.size(), cp, hex ? 16 : 10);
                    if (res.ec == std::errc{} && res.ptr == num.data() + num.size() && cp > 0 && cp <= 0x10FFFF) {
                        appendUTF8(output, cp);
                    } else {
                        output += value[i];
                        continue;
                    }
                } else {
                    output += value[i];
                    continue;
                }
                i = end;
                continue;
            }
        }
        output += value[i];
    }
    return output;
}

std::string normalizeDescription(std::string_view raw) {
    std::string out;
    out.reserve(std::min<size_t>(raw.size(), 280));
    bool lastSpace = true;
    for (size_t i = 0; i < raw.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(raw[i]);
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            if (!lastSpace) { out += ' '; lastSpace = true; }
        } else {
            out += static_cast<char>(c);
            lastSpace = false;
        }
        if (out.size() >= 280) break;
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    // Never split a multi-byte UTF-8 sequence when capped.
    while (!out.empty() && (static_cast<unsigned char>(out.back()) & 0xC0) == 0x80) out.pop_back();
    if (!out.empty()) {
        unsigned char lead = static_cast<unsigned char>(out.back());
        if (lead >= 0xC0) out.pop_back();
    }
    return out;
}

Attributes parseAttributes(std::string_view raw) {
    Attributes attrs;
    size_t i = 0;
    auto skipWhitespace = [&] {
        while (i < raw.size() && std::isspace(static_cast<unsigned char>(raw[i]))) ++i;
    };
    while (i < raw.size()) {
        if (!attributeNameChar(raw[i])) { ++i; continue; }
        size_t start = i;
        while (i < raw.size() && attributeNameChar(raw[i])) ++i;
        std::string key = lower(std::string(raw.substr(start, i - start)));
        skipWhitespace();
        if (i == raw.size() || raw[i] != '=') continue;
        ++i;
        skipWhitespace();
        if (i == raw.size()) break;
        const char quote = raw[i] == '"' || raw[i] == '\'' ? raw[i++] : 0;
        start = i;
        while (i < raw.size() && (quote ? raw[i] != quote : !std::isspace(static_cast<unsigned char>(raw[i]))))
            ++i;
        attrs[key] = decodeEntities(raw.substr(start, i - start));
        if (quote && i < raw.size()) ++i;
    }
    return attrs;
}

struct Tag {
    std::string name;
    Attributes attrs;
};

std::vector<Tag> headTags(const std::string& html) {
    auto folded = lower(html);
    size_t headEnd = folded.find("</head>");
    const size_t limit = headEnd == std::string::npos ? std::min<size_t>(html.size(), 120000) : headEnd;
    std::vector<Tag> tags;
    size_t pos = 0;
    while ((pos = folded.find('<', pos)) != std::string::npos && pos < limit) {
        if (folded.compare(pos, 4, "<!--") == 0) {
            auto end = folded.find("-->", pos + 4);
            if (end == std::string::npos) break;
            pos = end + 3;
            continue;
        }
        size_t nameStart = ++pos;
        if (nameStart == limit || !std::isalpha(static_cast<unsigned char>(folded[nameStart]))) continue;
        while (pos < limit && attributeNameChar(folded[pos])) ++pos;
        std::string name = folded.substr(nameStart, pos - nameStart);
        size_t attrStart = pos;
        char quote = 0;
        while (pos < limit) {
            const char ch = html[pos];
            if (quote) {
                if (ch == quote) quote = 0;
            } else if (ch == '>') break;
            else if (ch == '\'' || ch == '"') quote = ch;
            ++pos;
        }
        if (pos == limit) break;
        if (name == "base" || name == "link" || name == "meta")
            tags.push_back({name, parseAttributes(std::string_view(html).substr(attrStart, pos - attrStart))});
        ++pos;
        if (name == "script" || name == "style") {
            auto end = folded.find("</" + name, pos);
            if (end == std::string::npos) break;
            pos = end;
        }
    }
    return tags;
}

int64_t declaredSize(const std::string& sizes) {
    int64_t best = 0;
    std::istringstream tokens(lower(sizes));
    std::string token;
    while (tokens >> token) {
        auto x = token.find('x');
        if (x == std::string::npos) continue;
        int64_t w = 0, h = 0;
        auto first = std::from_chars(token.data(), token.data() + x, w);
        auto second = std::from_chars(token.data() + x + 1, token.data() + token.size(), h);
        if (first.ec == std::errc{} && first.ptr == token.data() + x &&
            second.ec == std::errc{} && second.ptr == token.data() + token.size() &&
            w == h && w > best) best = w;
    }
    return best;
}

std::set<std::string> relTokens(const std::string& rel) {
    std::istringstream input(lower(rel));
    std::set<std::string> tokens;
    for (std::string token; input >> token;) tokens.insert(std::move(token));
    return tokens;
}

struct URL {
    std::string scheme, authority, path, suffix;
    std::string absolute() const { return scheme + "://" + authority + path + suffix; }
    std::string origin() const {
        auto at = authority.rfind('@');
        return scheme + "://" + authority.substr(at == std::string::npos ? 0 : at + 1);
    }
};

std::string encodeURLBytes(std::string_view input) {
    static constexpr char hex[] = "0123456789ABCDEF";
    std::string out;
    for (auto ch : input) {
        auto byte = static_cast<unsigned char>(ch);
        if (byte <= 32 || byte >= 127 || ch == '"' || ch == '<' || ch == '>' || ch == '`') {
            out += '%';
            out += hex[byte >> 4];
            out += hex[byte & 15];
        } else out += ch;
    }
    return out;
}

std::string removeDotSegments(const std::string& path) {
    std::vector<std::string> parts;
    size_t start = 1;
    while (start <= path.size()) {
        size_t end = path.find('/', start);
        if (end == std::string::npos) end = path.size();
        const auto piece = path.substr(start, end - start);
        if (piece == "..") {
            if (!parts.empty()) parts.pop_back();
            if (end == path.size()) parts.emplace_back();
        } else if (piece == ".") {
            if (end == path.size()) parts.emplace_back();
        } else parts.push_back(piece);
        if (end == path.size()) break;
        start = end + 1;
    }
    std::string result;
    for (const auto& part : parts) result += "/" + part;
    return result.empty() ? "/" : result;
}

bool validAuthority(std::string_view authority) {
    if (authority.empty() || authority.find_first_of(" \t\n\r<>\"") != std::string_view::npos) return false;
    const auto hostStart = authority.rfind('@');
    const auto host = authority.substr(hostStart == std::string_view::npos ? 0 : hostStart + 1);
    if (host.empty()) return false;
    if (host.front() == '[') return host.find(']') != std::string_view::npos;
    return host.find_first_of("[]") == std::string_view::npos && host.front() != ':';
}

URL parseURL(std::string_view input) {
    URL result;
    size_t sep = input.find("://");
    if (sep == std::string_view::npos) return {};
    result.scheme = lower(std::string(input.substr(0, sep)));
    if (result.scheme != "http" && result.scheme != "https") return {};
    input.remove_prefix(sep + 3);
    size_t tail = input.find_first_of("/?#");
    result.authority = std::string(input.substr(0, tail));
    if (!validAuthority(result.authority)) return {};
    if (tail == std::string_view::npos) return result;
    input.remove_prefix(tail);
    size_t suffix = input.find_first_of("?#");
    result.path = std::string(input.substr(0, suffix));
    if (suffix != std::string_view::npos) result.suffix = std::string(input.substr(suffix));
    return result;
}

std::string resolveURL(const std::string& raw, const std::string& baseURL) {
    std::string href = trim(raw);
    if (href.empty()) return {};
    URL base = parseURL(baseURL);
    size_t scheme = href.find(':');
    size_t firstDelimiter = href.find_first_of("/?#");
    if (scheme != std::string::npos && scheme < firstDelimiter) {
        auto absolute = parseURL(href);
        if (absolute.scheme.empty()) return {};
        if (!absolute.path.empty()) absolute.path = removeDotSegments(absolute.path);
        return encodeURLBytes(absolute.absolute());
    }
    if (base.scheme.empty()) return {};
    if (href.starts_with("//")) return resolveURL(base.scheme + ":" + href, baseURL);
    if (href.front() == '#') {
        auto hash = base.suffix.find('#');
        base.suffix = base.suffix.substr(0, hash) + href;
        return encodeURLBytes(base.absolute());
    }
    if (href.front() == '?') {
        base.suffix = href;
        return encodeURLBytes(base.absolute());
    }

    auto delimiter = href.find_first_of("?#");
    std::string path = href.substr(0, delimiter);
    base.suffix = delimiter == std::string::npos ? std::string{} : href.substr(delimiter);
    if (!path.starts_with('/')) {
        auto slash = base.path.rfind('/');
        path = (slash == std::string::npos ? "/" : base.path.substr(0, slash + 1)) + path;
    }
    base.path = removeDotSegments(path);
    return encodeURLBytes(base.absolute());
}

struct Ranked {
    int64_t size = 0;
    bool precomposed = false;
    std::string url;
};

void sortBySize(std::vector<Ranked>& icons) {
    std::stable_sort(icons.begin(), icons.end(), [](const Ranked& a, const Ranked& b) {
        if (a.size != b.size) return a.size > b.size;
        return a.precomposed > b.precomposed;
    });
}

void appendUnique(std::vector<TouchCandidate>& probes, std::set<std::string>& seen,
                  std::string url, bool strict = false) {
    if (!url.empty() && seen.insert(url).second) probes.push_back({std::move(url), strict});
}
} // namespace

TouchDiscovery discoverTouchIcons(const std::string& html, const std::string& finalURL,
                                  const std::string& requestedURL) {
    auto tags = headTags(html);
    std::string base = finalURL;
    for (const auto& tag : tags) {
        if (tag.name != "base") continue;
        auto resolved = resolveURL(attribute(tag.attrs, "href"), finalURL);
        if (!resolved.empty()) base = std::move(resolved);
        break;
    }

    TouchDiscovery result;
    std::vector<Ranked> apple, standard;
    std::vector<std::string> squareMeta;
    for (const auto& tag : tags) {
        const auto& attrs = tag.attrs;
        if (tag.name == "link") {
            auto tokens = relTokens(attribute(attrs, "rel"));
            auto url = resolveURL(attribute(attrs, "href"), base);
            if (url.empty()) continue;
            if (tokens.contains("manifest") && result.manifestURL.empty()) {
                result.manifestURL = url;
                continue;
            }
            if (tokens.contains("mask-icon")) continue;
            int64_t size = declaredSize(attribute(attrs, "sizes"));
            if (tokens.contains("apple-touch-icon") || tokens.contains("apple-touch-icon-precomposed")) {
                apple.push_back({size, tokens.contains("apple-touch-icon-precomposed"), std::move(url)});
            } else if (tokens.contains("fluid-icon")) {
                standard.push_back({std::max<int64_t>(256, size), false, std::move(url)});
            } else if (tokens.contains("icon")) {
                standard.push_back({size, false, std::move(url)});
            }
        } else if (tag.name == "meta") {
            auto content = attribute(attrs, "content");
            auto name = lower(attribute(attrs, "name"));
            auto itemprop = lower(attribute(attrs, "itemprop"));
            if (content.empty()) continue;
            if (name == "theme-color" && result.themeColorHex.empty()) {
                result.themeColorHex = content;
            } else if (name == "msapplication-tileimage" || itemprop == "image") {
                auto url = resolveURL(content, base);
                if (!url.empty()) squareMeta.push_back(std::move(url));
            }
        }
    }
    result.description = discoverPageDescription(html);

    sortBySize(apple);
    sortBySize(standard);
    std::set<std::string> seen;
    for (size_t i = 0; i < std::min<size_t>(5, apple.size()); ++i)
        appendUnique(result.probes, seen, apple[i].url);

    const char* paths[] = {
        "/apple-touch-icon-precomposed.png", "/apple-touch-icon.png",
        "/apple-touch-icon-180x180.png", "/apple-touch-icon-152x152.png", "/apple-touch-icon-120x120.png"
    };
    for (const auto& url : {finalURL, requestedURL}) {
        const auto parsed = parseURL(url);
        if (parsed.scheme.empty()) continue;
        for (auto path : paths) appendUnique(result.probes, seen, parsed.origin() + path);
    }

    for (size_t i = 0; i < std::min<size_t>(5, standard.size()); ++i)
        appendUnique(result.probes, seen, standard[i].url);
    for (size_t i = 0; i < std::min<size_t>(2, squareMeta.size()); ++i)
        appendUnique(result.probes, seen, squareMeta[i], true);
    if (!apple.empty()) result.manifestURL.clear();
    return result;
}

std::string discoverPageDescription(const std::string& html) {
    const auto tags = headTags(html);
    std::string primary, og, tw;
    for (const auto& tag : tags) {
        if (tag.name != "meta") continue;
        auto content = normalizeDescription(attribute(tag.attrs, "content"));
        if (content.empty()) continue;
        const auto name = lower(attribute(tag.attrs, "name"));
        const auto prop = lower(attribute(tag.attrs, "property"));
        if (name == "description" && primary.empty()) primary = std::move(content);
        else if ((prop == "og:description" || name == "og:description") && og.empty()) og = std::move(content);
        else if ((name == "twitter:description" || prop == "twitter:description") && tw.empty()) tw = std::move(content);
    }
    if (!primary.empty()) return primary;
    if (!og.empty()) return og;
    return tw;
}

std::vector<TouchCandidate> discoverPagePreviewImages(const std::string& html, const std::string& finalURL) {
    const auto tags = headTags(html);
    std::string base = finalURL;
    for (const auto& tag : tags) {
        if (tag.name != "base") continue;
        auto resolved = resolveURL(attribute(tag.attrs, "href"), finalURL);
        if (!resolved.empty()) base = std::move(resolved);
        break;
    }
    std::vector<std::string> ogSecure, og, tw;
    for (const auto& tag : tags) {
        if (tag.name != "meta") continue;
        const auto name = lower(attribute(tag.attrs, "name"));
        const auto prop = lower(attribute(tag.attrs, "property"));
        const auto content = attribute(tag.attrs, "content");
        if (content.empty()) continue;
        auto url = resolveURL(content, base);
        if (url.empty()) continue;
        if (prop == "og:image:secure_url") ogSecure.push_back(std::move(url));
        else if (prop == "og:image" || name == "og:image") og.push_back(std::move(url));
        else if (name == "twitter:image" || prop == "twitter:image" || name == "twitter:image:src") tw.push_back(std::move(url));
    }
    std::vector<TouchCandidate> out;
    std::set<std::string> seen;
    for (auto* list : {&ogSecure, &og, &tw}) {
        for (const auto& u : *list) {
            if (seen.insert(u).second) out.push_back({u, false});
            if (out.size() >= 4) return out;
        }
    }
    return out;
}

std::vector<TouchCandidate> discoverTabFavicons(const std::string& html, const std::string& finalURL,
                                               const std::string& rootURL, bool* hasDeclared) {
    const auto tags = headTags(html);
    std::string base = finalURL;
    for (const auto& tag : tags) {
        if (tag.name != "base") continue;
        auto resolved = resolveURL(attribute(tag.attrs, "href"), finalURL);
        if (!resolved.empty()) base = std::move(resolved);
        break;
    }
    std::vector<std::pair<int,std::string>> scored;
    std::vector<std::string> touch;
    for (const auto& tag : tags) {
        if (tag.name != "link") continue;
        auto tokens = relTokens(attribute(tag.attrs, "rel"));
        auto url = resolveURL(attribute(tag.attrs, "href"), base);
        if (url.empty() || tokens.contains("mask-icon")) continue;
        if (tokens.contains("apple-touch-icon") || tokens.contains("apple-touch-icon-precomposed")) {
            touch.push_back(std::move(url));
            continue;
        }
        if (!tokens.contains("icon") && !tokens.contains("shortcut")) continue;
        const auto type = lower(attribute(tag.attrs, "type"));
        const auto key = lower(url);
        const auto size = declaredSize(attribute(tag.attrs, "sizes"));
        int score = 40;
        if (type.find("png") != std::string::npos || key.ends_with(".png")) score += 24;
        else if (type.find("x-icon") != std::string::npos || type.find("vnd.microsoft.icon") != std::string::npos || key.ends_with(".ico")) score += 18;
        else if (type.find("svg") != std::string::npos || key.ends_with(".svg")) score -= 25;
        if (size >= 32 && size <= 96) score += 16;
        else if (size > 96) score += 8;
        scored.emplace_back(score, std::move(url));
    }
    if (hasDeclared) *hasDeclared = !scored.empty();
    std::stable_sort(scored.begin(), scored.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    std::vector<TouchCandidate> result;
    std::set<std::string> seen;
    for (const auto& candidate : scored) appendUnique(result, seen, candidate.second);
    const auto root = parseURL(rootURL);
    if (!root.scheme.empty()) appendUnique(result, seen, root.origin() + "/favicon.ico");
    for (const auto& url : touch) appendUnique(result, seen, url);
    if (!root.scheme.empty()) {
        appendUnique(result, seen, root.origin() + "/apple-touch-icon.png");
        appendUnique(result, seen, root.origin() + "/apple-touch-icon-precomposed.png");
    }
    return result;
}

std::vector<TouchCandidate> manifestTouchIcons(const std::string& json, const std::string& manifestURL) {
    Json root;
    Json::Parser parser{json, 0};
    if (!parser.parseValue(root, 0)) return {};
    parser.skipWs();
    if (parser.i != json.size() || !root.get("icons").isArray()) return {};
    std::vector<Ranked> icons;
    for (const auto& entry : root.get("icons").aval) {
        std::string url = resolveURL(entry.get("src").asString(), manifestURL);
        int64_t size = declaredSize(entry.get("sizes").asString());
        if (!url.empty() && (size == 0 || size >= 72))
            icons.push_back({size, false, std::move(url)});
    }
    sortBySize(icons);
    std::vector<TouchCandidate> result;
    std::set<std::string> seen;
    for (size_t i = 0; i < std::min<size_t>(3, icons.size()); ++i)
        appendUnique(result, seen, icons[i].url);
    return result;
}

} // namespace safarium
