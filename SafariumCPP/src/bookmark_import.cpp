#include "bookmark_import.hpp"
#include "json_lite.hpp"
#include "utf8.hpp"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <iterator>
#include <optional>
#include <random>
#include <set>
#include <string_view>
#include <sqlite3.h>
#ifndef _WIN32
#include <pwd.h>
#include <unistd.h>
#endif
#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
#include <CommonCrypto/CommonDigest.h>
#endif

namespace safarium {
namespace {

std::string lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool readScalar(std::string_view s, size_t& pos, uint32_t& value) {
    if (pos >= s.size()) return false;
    unsigned char first = s[pos++];
    if (first < 0x80) { value = first; return true; }
    int count = first >= 0xC2 && first <= 0xDF ? 1 : first >= 0xE0 && first <= 0xEF ? 2 :
                first >= 0xF0 && first <= 0xF4 ? 3 : 0;
    if (!count || pos + count > s.size()) return false;
    value = first & ((1 << (6 - count)) - 1);
    for (int i = 0; i < count; ++i) {
        unsigned char c = s[pos++];
        if ((c & 0xC0) != 0x80) return false;
        value = (value << 6) | (c & 0x3F);
    }
    return value >= (count == 1 ? 0x80u : count == 2 ? 0x800u : 0x10000u) &&
           value <= 0x10FFFF && !(value >= 0xD800 && value <= 0xDFFF);
}

bool whitespace(uint32_t c) {
    return c == 0x20 || (c >= 0x09 && c <= 0x0D) || c == 0x85 || c == 0xA0 || c == 0x1680 ||
        (c >= 0x2000 && c <= 0x200A) || c == 0x2028 || c == 0x2029 || c == 0x202F || c == 0x205F || c == 0x3000;
}

bool validUTF8(std::string_view s) {
    uint32_t scalar;
    for (size_t i = 0; i < s.size();) if (!readScalar(s, i, scalar)) return false;
    return true;
}

std::string trim(std::string_view s) {
    size_t first = s.size(), last = 0;
    for (size_t i = 0; i < s.size();) {
        const size_t start = i;
        uint32_t scalar;
        if (!readScalar(s, i, scalar)) return {};
        if (!whitespace(scalar)) {
            first = std::min(first, start);
            last = i;
        }
    }
    return first == s.size() ? std::string{} : std::string(s.substr(first, last - first));
}

std::string decodeHTML(std::string_view s) {
    std::string output;
    for (size_t i = 0; i < s.size();) {
        if (s[i] != '&') { output += s[i++]; continue; }
        const auto end = s.find(';', i + 1);
        if (end == std::string_view::npos || end - i > 12) { output += s[i++]; continue; }
        const auto name = s.substr(i + 1, end - i - 1);
        bool decoded = true;
        if (name == "amp") output += '&';
        else if (name == "lt") output += '<';
        else if (name == "gt") output += '>';
        else if (name == "quot") output += '"';
        else if (name == "apos") output += '\'';
        else if (name == "nbsp") output += ' ';
        else if (!name.empty() && name.front() == '#') {
            auto digits = name.substr(1);
            int base = 10;
            if (!digits.empty() && (digits.front() == 'x' || digits.front() == 'X')) {
                digits.remove_prefix(1);
                base = 16;
            }
            uint32_t scalar = 0;
            auto parsed = std::from_chars(digits.data(), digits.data() + digits.size(), scalar, base);
            decoded = parsed.ec == std::errc{} && parsed.ptr == digits.data() + digits.size() && appendScalar(output, scalar);
        } else decoded = false;
        if (decoded) i = end + 1;
        else output += s[i++];
    }
    return output;
}

struct WebURL {
    std::string host;
    std::string key;
};

WebURL parseWebURL(const std::string& url) {
    for (size_t i = 0; i < url.size();) {
        uint32_t c;
        if (!readScalar(url, i, c) || whitespace(c) || c < 0x20 || (c >= 0x7F && c <= 0x9F)) return {};
    }
    if (url.find_first_of("\\<>\"") != std::string::npos) return {};
    const auto schemeEnd = url.find("://");
    if (schemeEnd == std::string::npos) return {};
    const auto scheme = lower(url.substr(0, schemeEnd));
    if (scheme != "http" && scheme != "https") return {};
    const auto authorityStart = schemeEnd + 3;
    const auto authorityEnd = url.find_first_of("/?#", authorityStart);
    auto authority = std::string_view(url).substr(authorityStart, authorityEnd - authorityStart);
    // Never carry embedded usernames or passwords into the bookmark store.
    if (authority.empty() || authority.find('@') != std::string_view::npos) return {};
    std::string_view host, port;
    if (authority.front() == '[') {
        auto close = authority.find(']');
        if (close == std::string_view::npos || authority.substr(1, close - 1).find(':') == std::string_view::npos) return {};
        host = authority.substr(0, close + 1);
        if (close + 1 < authority.size()) {
            if (authority[close + 1] != ':') return {};
            port = authority.substr(close + 2);
            if (port.empty()) return {};
        }
    } else {
        const auto colon = authority.find(':');
        host = authority.substr(0, colon);
        if (colon != std::string_view::npos) {
            port = authority.substr(colon + 1);
            if (port.empty()) return {};
        }
        if (host.find_first_of("[]") != std::string_view::npos) return {};
    }
    if (host.empty() || host.find_first_of("%") != std::string_view::npos) return {};
    std::string portKey;
    if (!port.empty()) {
        unsigned number = 0;
        const auto parsed = std::from_chars(port.data(), port.data() + port.size(), number);
        if (parsed.ec != std::errc{} || parsed.ptr != port.data() + port.size() || number > 65535) return {};
        if (!((scheme == "https" && number == 443) || (scheme == "http" && number == 80)))
            portKey = ":" + std::to_string(number);
    }
    WebURL result;
    result.host = lower(std::string(host));
    if (result.host.starts_with("www.") && result.host.size() > 4) result.host.erase(0, 4);
    result.key = result.host + portKey;
    if (authorityEnd == std::string::npos) return result;
    const auto fragment = url.find('#', authorityEnd);
    auto query = url.find('?', authorityEnd);
    if (fragment != std::string::npos && query > fragment) query = std::string::npos;
    auto path = url.substr(authorityEnd, std::min(query, fragment) - authorityEnd);
    while (!path.empty() && path.back() == '/') path.pop_back();
    result.key += path;
    if (query != std::string::npos) {
        auto text = url.substr(query + 1, fragment - query - 1);
        if (!text.empty()) result.key += "?" + text;
    }
    return result;
}

class ImportCollector {
public:
    void add(const std::string& rawTitle, const std::string& rawURL, bool readingList, const std::string& rawDesc = {}) {
        std::string url = trim(rawURL);
        const auto parsed = parseWebURL(url);
        if (parsed.host.empty()) return;
        const std::string folder = readingList ? "Reading List" : "Bookmarks";
        if (!seen_.insert(folder + "|" + parsed.key).second) return;
        auto title = trim(rawTitle);
        BookmarkRecord rec;
        rec.title = title.empty() ? parsed.host : title;
        rec.url = std::move(url);
        rec.folder = folder;
        rec.description = trim(rawDesc);
        result.push_back(std::move(rec));
    }
    std::vector<BookmarkRecord> result;
private:
    std::set<std::string> seen_;
};

std::vector<BookmarkRecord> parseChromium(const std::string& text) {
    Json root;
    Json::Parser parser{text, 0};
    if (!parser.parseValue(root, 0)) return {};
    parser.skipWs();
    if (parser.i != text.size() || !root.get("roots").isObject()) return {};
    ImportCollector out;
    auto walk = [&](auto&& self, const Json& node, bool readingList, int depth) -> void {
        if (depth > 64 || !node.isObject()) return;
        auto name = trim(node.get("name").asString());
        if (node.get("type").asString() == "url") {
            out.add(name, node.get("url").asString(), readingList);
            return;
        }
        const bool childReading = readingList || lower(name) == "reading list";
        if (node.get("children").isArray())
            for (const auto& child : node.get("children").aval) self(self, child, childReading, depth + 1);
    };
    for (auto key : {"bookmark_bar", "other", "synced"}) walk(walk, root.get("roots").get(key), false, 0);
    return std::move(out.result);
}

bool nameChar(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_';
}

std::string hrefAttribute(std::string_view tag) {
    size_t i = 0;
    std::string href;
    auto space = [&] { while (i < tag.size() && std::isspace(static_cast<unsigned char>(tag[i]))) ++i; };
    while (i < tag.size()) {
        if (!nameChar(tag[i])) { ++i; continue; }
        const auto start = i;
        while (i < tag.size() && nameChar(tag[i])) ++i;
        const auto name = lower(std::string(tag.substr(start, i - start)));
        space();
        if (i == tag.size() || tag[i] != '=') continue;
        ++i;
        space();
        if (i == tag.size()) break;
        const char quote = tag[i] == '"' || tag[i] == '\'' ? tag[i++] : 0;
        const auto valueStart = i;
        while (i < tag.size() && (quote ? tag[i] != quote : !std::isspace(static_cast<unsigned char>(tag[i])))) ++i;
        if (name == "href") href = std::string(tag.substr(valueStart, i - valueStart));
        if (quote && i < tag.size()) ++i;
    }
    return href;
}

std::vector<BookmarkRecord> parseHTML(const std::string& text) {
    const auto folded = lower(text);
    ImportCollector out;
    size_t pos = 0;
    // Netscape exports place a folder heading immediately before its child list.
    size_t listDepth = 0, readingDepth = 0;
    bool nextReadingList = false;
    while ((pos = folded.find('<', pos)) != std::string::npos) {
        if (folded.compare(pos, 4, "<!--") == 0) {
            auto end = folded.find("-->", pos + 4);
            if (end == std::string::npos) break;
            pos = end + 3;
            continue;
        }
        ++pos;
        const bool closing = pos < folded.size() && folded[pos] == '/';
        if (closing) ++pos;
        const size_t nameStart = pos;
        while (pos < folded.size() && nameChar(folded[pos])) ++pos;
        const auto name = folded.substr(nameStart, pos - nameStart);
        if (name.empty()) continue;
        const auto attrStart = pos;
        char quote = 0;
        while (pos < text.size()) {
            if (quote) {
                if (text[pos] == quote) quote = 0;
            } else if (text[pos] == '>') break;
            else if (text[pos] == '"' || text[pos] == '\'') quote = text[pos];
            ++pos;
        }
        if (pos == text.size()) break;
        const auto attrEnd = pos++;
        if (name == "dl") {
            if (closing) {
                if (readingDepth == listDepth) readingDepth = 0;
                if (listDepth) --listDepth;
            } else {
                ++listDepth;
                if (nextReadingList && !readingDepth) readingDepth = listDepth;
            }
            nextReadingList = false;
            continue;
        }
        if (closing) continue;
        if (name == "h3") {
            auto end = folded.find('<', pos);
            nextReadingList = end != std::string::npos && folded.compare(end, 5, "</h3>") == 0 &&
                lower(trim(decodeHTML(std::string_view(text).substr(pos, end - pos)))) == "reading list";
            continue;
        }
        if (name == "dt" || name == "a") nextReadingList = false;
        if (name == "script" || name == "style") {
            auto end = folded.find("</" + name, pos);
            if (end == std::string::npos) break;
            pos = end;
            continue;
        }
        if (name != "a") continue;
        auto close = folded.find('<', pos);
        if (close == std::string::npos || folded.compare(close, 4, "</a>") != 0) continue;
        auto href = hrefAttribute(std::string_view(text).substr(attrStart, attrEnd - attrStart));
        out.add(decodeHTML(std::string_view(text).substr(pos, close - pos)), decodeHTML(href), readingDepth != 0);
        pos = close + 4;
    }
    return std::move(out.result);
}

} // namespace

std::vector<BookmarkRecord> readImportedBookmarks(const std::filesystem::path& file) {
    std::ifstream input(file, std::ios::binary | std::ios::ate);
    if (!input) return {};
    const auto size = input.tellg();
    constexpr std::streamoff maxFileSize = 64 * 1024 * 1024;
    if (size <= 0 || size > maxFileSize) return {};
    std::string text(static_cast<size_t>(size), '\0');
    if (!input.seekg(0).read(text.data(), static_cast<std::streamsize>(size))) return {};
    if (text.starts_with("\xEF\xBB\xBF")) text.erase(0, 3);
    auto first = text.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return {};
    if (text[first] == '{') return validUTF8(text) ? parseChromium(text) : std::vector<BookmarkRecord>{};
    if (!validUTF8(text)) {
        std::string decoded;
        decoded.reserve(text.size());
        for (unsigned char c : text) appendScalar(decoded, c);
        text = std::move(decoded);
    }
    return parseHTML(text);
}

namespace {
namespace fs = std::filesystem;

std::string pathText(const fs::path& path) {
    auto utf8 = path.u8string();
    return {utf8.begin(), utf8.end()};
}

bool profileFile(const fs::path& path) {
    std::error_code ec;
    return fs::is_regular_file(path, ec);
}

bool isReadableFile(const fs::path& path) {
    if (!profileFile(path)) return false;
#ifdef _WIN32
    std::ifstream in(path, std::ios::binary);
    return static_cast<bool>(in);
#else
    return ::access(pathText(path).c_str(), R_OK) == 0;
#endif
}

bool isSafariProfile(const fs::path& directory) {
    return profileFile(directory / "Bookmarks.plist") || profileFile(directory / "History.db");
}

bool isProfile(const fs::path& directory) {
    std::error_code ec;
    return profileFile(directory / "Bookmarks") || profileFile(directory / "AccountBookmarks") ||
           profileFile(directory / "History") || profileFile(directory / "places.sqlite") ||
           isSafariProfile(directory) ||
           fs::is_directory(directory / "Extensions", ec);
}

#ifndef _WIN32
std::string userHomeDir() {
    if (const char* env = std::getenv("HOME"); env && *env) return env;
    if (struct passwd* pw = ::getpwuid(::getuid()); pw && pw->pw_dir && *pw->pw_dir) return pw->pw_dir;
    return {};
}
#endif

#ifdef __APPLE__
bool accessDenied(const fs::path& path) {
    return ::access(path.c_str(), R_OK) != 0 && (errno == EACCES || errno == EPERM);
}

bool isMacBrowserAppInstalled(const std::string& browser, const fs::path& home) {
    auto exists = [&](const fs::path& path) {
        std::error_code ec;
        return fs::exists(path, ec);
    };
    auto checkApp = [&](std::initializer_list<const char*> appNames) {
        for (const char* appName : appNames) {
            if (exists(fs::path("/Applications") / appName)) return true;
            if (!home.empty() && exists(home / "Applications" / appName)) return true;
        }
        return false;
    };
    if (browser == "Safari") {
        return exists("/System/Volumes/Preboot/Cryptexes/App/System/Applications/Safari.app") ||
               exists("/Applications/Safari.app");
    }
    if (browser == "Chrome") return checkApp({"Google Chrome.app"});
    if (browser == "Chrome Beta") return checkApp({"Google Chrome Beta.app"});
    if (browser == "Chrome Canary") return checkApp({"Google Chrome Canary.app"});
    if (browser == "Brave") return checkApp({"Brave Browser.app"});
    if (browser == "Edge") return checkApp({"Microsoft Edge.app"});
    if (browser == "Arc") return checkApp({"Arc.app"});
    if (browser == "Vivaldi") return checkApp({"Vivaldi.app"});
    if (browser == "Opera") return checkApp({"Opera.app"});
    if (browser == "Opera GX") return checkApp({"Opera GX.app"});
    if (browser == "Orion") return checkApp({"Orion.app"});
    if (browser == "Firefox") return checkApp({"Firefox.app"});
    if (browser == "Zen") return checkApp({"Zen.app", "Zen Browser.app"});
    return false;
}
#endif

Json readProfileJSON(const fs::path& path) {
    Json result;
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in || in.tellg() < 0 || in.tellg() > 64 * 1024 * 1024) return result;
    std::string text(static_cast<size_t>(in.tellg()), '\0');
    if (in.seekg(0).read(text.data(), static_cast<std::streamsize>(text.size()))) Json::parse(text, result);
    return result;
}

bool validExtensionID(const std::string& id) {
    return id.size() == 32 && std::all_of(id.begin(), id.end(), [](char c) { return c >= 'a' && c <= 'p'; });
}

bool ignoredComponent(const std::string& id) {
    static const std::set<std::string> ignored = {
        "nmmhkkegccagdldgiimedpiccmgmieda", "pkedcjkdefgpdelpbcmbmeomcjbeemfm", "ghbmnnjooekpmoecnnnilnnbdlolhkhi",
        "aohghmighlieiainnegkcijnfilokake", "aapocclcgogkmnckokdopfmhonfmgoek", "felcaaldnbdncclmgdcncolpebgiejap",
        "blpcfgokakmgnkcojhhkbfbldkacnbeo", "pjkljhegncpkpknbcohdijeoejaedia", "mhjfbmdgcfjbbpaeojofohoefgiehjai",
        "kmendfapggjehodndflmmgagdbamhnfd", "neajdppkdcdipfabeoofebfddakdcjhd", "nkeimhogjdpnpccoofpliimaahmaaome",
        "fhbjgbiflinjbdggehcddcbncdddomop", "jmjflgjpcpepeafmmgdpfkogkghcpiha", "mnojpmjdmbbfmejpflffifhffcmidifd"
    };
    return ignored.contains(id);
}

bool versionBefore(const std::string& a, const std::string& b) {
    size_t i = 0, j = 0;
    while (i < a.size() && j < b.size()) {
        if (std::isdigit(static_cast<unsigned char>(a[i])) && std::isdigit(static_cast<unsigned char>(b[j]))) {
            auto startA = i, startB = j;
            while (i < a.size() && std::isdigit(static_cast<unsigned char>(a[i]))) ++i;
            while (j < b.size() && std::isdigit(static_cast<unsigned char>(b[j]))) ++j;
            while (startA < i && a[startA] == '0') ++startA;
            while (startB < j && b[startB] == '0') ++startB;
            if (i - startA != j - startB) return i - startA < j - startB;
            auto cmp = a.compare(startA, i - startA, b, startB, j - startB);
            if (cmp) return cmp < 0;
        } else {
            if (a[i] != b[j]) return a[i] < b[j];
            ++i; ++j;
        }
    }
    return i == a.size() && j < b.size();
}

std::string localizedManifestName(std::string name, const fs::path& directory, const Json& manifest) {
    if (!name.starts_with("__MSG_") || !name.ends_with("__") || name.size() <= 8) return name;
    const auto key = lower(name.substr(6, name.size() - 8));
    for (const auto& locale : {manifest.get("default_locale").asString("en"), std::string("en"), std::string("en_US"), std::string("en_GB")}) {
        if (locale.empty() || locale.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != std::string::npos) continue;
        auto messages = readProfileJSON(directory / "_locales" / locale / "messages.json");
        for (const auto& [id, value] : messages.oval) {
            auto translated = value.get("message").sval;
            if (lower(id) == key && !translated.empty()) return translated;
        }
    }
    return name;
}

std::optional<ImportedExtensionCandidate> extensionCandidate(const std::string& id, const fs::path& dir,
    const std::vector<InstalledExtension>& installed, bool safari) {
    const auto manifest = readProfileJSON(dir / "manifest.json");
    if (!manifest.isObject() || manifest.has("theme")) return std::nullopt;
    ImportedExtensionCandidate candidate;
    candidate.id = id;
    candidate.name = localizedManifestName(manifest.get("name").asString(id), dir, manifest);
    if (candidate.name.empty()) candidate.name = id;
    candidate.version = manifest.get("version").asString("1.0");
    candidate.fromSafariBundle = safari;
    candidate.localDirectory = dir;
    candidate.hasManifestKey = !manifest.get("key").sval.empty();
    candidate.manifestVersion = manifest.get("manifest_version").asInt(3);
    candidate.compatibility = ExtensionCompatibilityConverter::analyze(dir, safari);
    candidate.isAlreadyInstalled = std::any_of(installed.begin(), installed.end(), [&](const auto& entry) {
        return lower(entry.id) == id || lower(trim(entry.name)) == lower(trim(candidate.name));
    });
    auto icon = [](const Json& raw) {
        if (raw.isString()) return raw.sval;
        for (auto key : {"64", "48", "128", "38", "32", "96", "19", "16"})
            if (!raw.get(key).sval.empty()) return raw.get(key).sval;
        for (const auto& [key, value] : raw.oval) if (value.isString() && !value.sval.empty()) return value.sval;
        return std::string{};
    };
    const auto& action = manifest.has("action") ? manifest.get("action") : manifest.get("browser_action");
    auto iconName = icon(action.get("default_icon"));
    if (iconName.empty()) iconName = icon(manifest.get("icons"));
    if (!iconName.empty()) {
        std::error_code ec;
        const auto root = fs::weakly_canonical(dir, ec);
        if (!ec) {
            auto path = fs::weakly_canonical(dir / fs::path(std::u8string(iconName.begin(), iconName.end())).relative_path(), ec);
            auto relative = path.lexically_relative(root);
            if (!ec && !relative.empty() && *relative.begin() != ".." && profileFile(path)) candidate.iconPath = path;
        }
    }
    return candidate;
}

std::vector<ImportedExtensionCandidate> scanChromiumExtensions(const fs::path& directory,
    const std::vector<InstalledExtension>& installed) {
    std::vector<ImportedExtensionCandidate> candidates;
    std::set<std::string> seen;
    const auto extRoot = directory / "Extensions";
    auto add = [&](const std::string& id, const fs::path& dir, bool store) {
        if (!validExtensionID(id) || ignoredComponent(id) || seen.contains(id)) return;
        auto candidate = extensionCandidate(id, dir, installed, false);
        if (!candidate) return;
        if (store) candidate->storeID = id;
        seen.insert(id);
        candidates.push_back(std::move(*candidate));
    };
    std::error_code ec;
    for (fs::directory_iterator it(extRoot, ec), end; !ec && it != end; it.increment(ec)) {
        const auto id = lower(pathText(it->path().filename()));
        if (!validExtensionID(id) || ignoredComponent(id)) continue;
        fs::path latest;
        std::error_code versionError;
        for (fs::directory_iterator ver(it->path(), versionError), finish; !versionError && ver != finish; ver.increment(versionError)) {
            if (!profileFile(ver->path() / "manifest.json")) continue;
            if (latest.empty() || versionBefore(pathText(latest.filename()), pathText(ver->path().filename()))) latest = ver->path();
        }
        if (!latest.empty()) add(id, latest, true);
    }
    for (auto filename : {"Preferences", "Secure Preferences"}) {
        auto preferences = readProfileJSON(directory / filename);
        const auto& settings = preferences.get("extensions").get("settings");
        if (!settings.isObject()) continue;
        for (const auto& [id, item] : settings.oval) {
            auto name = item.get("path").sval;
            if (name.empty()) continue;
            fs::path path{std::u8string(name.begin(), name.end())};
            add(lower(id), path.is_absolute() ? path : extRoot / path, false);
        }
        break;
    }
    std::sort(candidates.begin(), candidates.end(), [](const auto& a, const auto& b) { return lower(a.name) < lower(b.name); });
    return candidates;
}

class ProfileDatabase {
public:
    explicit ProfileDatabase(const fs::path& source) {
        std::error_code ec;
        // Pin a consistent read transaction, including live WAL records, without
        // needing enough temporary space for a second copy of the entire history.
        if (sqlite3_open_v2(pathText(source).c_str(), &db_, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK) {
            sqlite3_busy_timeout(db_, 200);
            if (sqlite3_exec(db_, "PRAGMA temp_store=MEMORY; BEGIN; SELECT count(*) FROM sqlite_master;",
                             nullptr, nullptr, nullptr) == SQLITE_OK) return;
        }
        if (db_) sqlite3_close(db_);
        db_ = nullptr;
        // An exclusively locked browser database may only be readable as a snapshot.
        const auto root = fs::temp_directory_path(ec);
        if (ec) return;
        auto candidate = root / ("safarium-import-" + std::to_string(std::random_device{}()) +
                                  "-" + std::to_string(std::random_device{}()));
        if (!fs::create_directory(candidate, ec)) return;
        directory_ = std::move(candidate);
#ifndef _WIN32
        fs::permissions(directory_, fs::perms::owner_all, fs::perm_options::replace, ec);
        if (ec) return;
#endif
        const auto target = directory_ / "copy.sqlite";
        if (!fs::copy_file(source, target, ec)) return;
        // SQLite rebuilds its transient shared-memory index from the copied WAL.
        auto wal = source; wal += "-wal";
        auto copiedWAL = target; copiedWAL += "-wal";
        if (profileFile(wal) && !fs::copy_file(wal, copiedWAL, ec)) return;
        if (sqlite3_open_v2(pathText(target).c_str(), &db_, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
            if (db_) sqlite3_close(db_);
            db_ = nullptr;
        }
    }
    ~ProfileDatabase() {
        if (db_) sqlite3_close(db_);
        if (!directory_.empty()) { std::error_code ec; fs::remove_all(directory_, ec); }
    }
    bool query(const char* sql, const std::function<void(sqlite3_stmt*)>& row) const {
        if (!db_) return false;
        sqlite3_stmt* statement = nullptr;
        if (sqlite3_prepare_v2(db_, sql, -1, &statement, nullptr) != SQLITE_OK) return false;
        int result;
        while ((result = sqlite3_step(statement)) == SQLITE_ROW) row(statement);
        sqlite3_finalize(statement);
        return result == SQLITE_DONE;
    }
private:
    fs::path directory_;
    sqlite3* db_ = nullptr;
};

std::string columnText(sqlite3_stmt* row, int index) {
    auto* text = sqlite3_column_text(row, index);
    return text ? reinterpret_cast<const char*>(text) : "";
}

bool readHistory(const ProfileDatabase& db, bool gecko, std::vector<HistoryEntry>& history) {
    const char* sql = gecko ?
        "SELECT url, COALESCE(title,''), visit_count, last_visit_date FROM moz_places "
        "WHERE url LIKE 'http%' AND hidden=0 AND visit_count>0 ORDER BY last_visit_date DESC LIMIT 600" :
        "SELECT url,title,visit_count,last_visit_time FROM urls "
        "WHERE url LIKE 'http%' AND hidden=0 ORDER BY last_visit_time DESC LIMIT 600";
    std::vector<HistoryEntry> rows;
    bool success = db.query(sql, [&](sqlite3_stmt* row) {
        auto url = trim(columnText(row, 0));
        auto parsed = parseWebURL(url);
        if (parsed.host.empty()) return;
        auto title = trim(columnText(row, 1));
        double date = double(sqlite3_column_int64(row, 3)) / 1000000.0 - (gecko ? 0.0 : 11644473600.0);
        if ((gecko && date <= 0) || (!gecko && (date <= 946684800 || date >= 4102444800)))
            date = std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
        rows.push_back({std::move(url), title.empty() ? parsed.host : std::move(title),
                        std::max(1, sqlite3_column_int(row, 2)), date});
    });
    if (success) history = std::move(rows);
    return success;
}

#ifdef __APPLE__
std::string cfStringToUTF8(CFStringRef str) {
    if (!str) return {};
    CFIndex len = CFStringGetLength(str);
    CFIndex maxBytes = CFStringGetMaximumSizeForEncoding(len, kCFStringEncodingUTF8) + 1;
    std::string out(static_cast<size_t>(std::max<CFIndex>(1, maxBytes)), '\0');
    if (CFStringGetCString(str, out.data(), maxBytes, kCFStringEncodingUTF8)) {
        out.resize(std::strlen(out.c_str()));
        return out;
    }
    return {};
}

bool parseSafariBookmarksPlist(const fs::path& file, ImportCollector& collector) {
    std::ifstream in(file, std::ios::binary | std::ios::ate);
    if (!in || in.tellg() <= 0 || in.tellg() > 64 * 1024 * 1024) return false;
    const auto size = static_cast<size_t>(in.tellg());
    std::vector<UInt8> bytes(size);
    if (!in.seekg(0).read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(size))) return false;
    CFDataRef data = CFDataCreateWithBytesNoCopy(kCFAllocatorDefault, bytes.data(), static_cast<CFIndex>(size), kCFAllocatorNull);
    if (!data) return false;
    CFPropertyListRef plist = CFPropertyListCreateWithData(kCFAllocatorDefault, data, kCFPropertyListImmutable, nullptr, nullptr);
    CFRelease(data);
    if (!plist || CFGetTypeID(plist) != CFDictionaryGetTypeID()) {
        if (plist) CFRelease(plist);
        return false;
    }
    auto getStr = [](CFDictionaryRef dict, CFStringRef key) -> std::string {
        CFTypeRef val = CFDictionaryGetValue(dict, key);
        if (val && CFGetTypeID(val) == CFStringGetTypeID()) return cfStringToUTF8(static_cast<CFStringRef>(val));
        return {};
    };
    std::function<void(CFDictionaryRef, bool, int)> walk = [&](CFDictionaryRef node, bool inReadingList, int depth) {
        if (!node || depth > 64) return;
        const std::string type = getStr(node, CFSTR("WebBookmarkType"));
        const std::string folderTitle = getStr(node, CFSTR("Title"));
        if (type == "WebBookmarkTypeLeaf") {
            std::string url = trim(getStr(node, CFSTR("URLString")));
            if (url.empty()) return;
            std::string title, desc;
            CFTypeRef uriVal = CFDictionaryGetValue(node, CFSTR("URIDictionary"));
            if (uriVal && CFGetTypeID(uriVal) == CFDictionaryGetTypeID()) {
                auto* uriDict = static_cast<CFDictionaryRef>(uriVal);
                title = trim(getStr(uriDict, CFSTR("title")));
                desc = trim(getStr(uriDict, CFSTR("description")));
            }
            if (desc.empty()) {
                CFTypeRef rlVal = CFDictionaryGetValue(node, CFSTR("ReadingList"));
                if (rlVal && CFGetTypeID(rlVal) == CFDictionaryGetTypeID())
                    desc = trim(getStr(static_cast<CFDictionaryRef>(rlVal), CFSTR("PreviewText")));
            }
            collector.add(title, url, inReadingList, desc);
            return;
        }
        CFTypeRef childrenVal = CFDictionaryGetValue(node, CFSTR("Children"));
        if (childrenVal && CFGetTypeID(childrenVal) == CFArrayGetTypeID()) {
            CFArrayRef children = static_cast<CFArrayRef>(childrenVal);
            const bool nextRL = inReadingList || folderTitle == "com.apple.ReadingList";
            const CFIndex count = CFArrayGetCount(children);
            for (CFIndex i = 0; i < count; ++i) {
                CFTypeRef item = CFArrayGetValueAtIndex(children, i);
                if (item && CFGetTypeID(item) == CFDictionaryGetTypeID())
                    walk(static_cast<CFDictionaryRef>(item), nextRL, depth + 1);
            }
        }
    };
    walk(static_cast<CFDictionaryRef>(plist), false, 0);
    CFRelease(plist);
    return true;
}

bool readSafariHistory(const ProfileDatabase& db, std::vector<HistoryEntry>& history) {
    const char* sql =
        "SELECT hi.url, "
        "COALESCE((SELECT title FROM history_visits hv WHERE hv.history_item = hi.id AND hv.title IS NOT NULL AND hv.title != '' ORDER BY hv.visit_time DESC LIMIT 1), ''), "
        "hi.visit_count, "
        "COALESCE((SELECT MAX(visit_time) FROM history_visits hv WHERE hv.history_item = hi.id), 0) "
        "FROM history_items hi WHERE hi.url LIKE 'http%' ORDER BY 4 DESC LIMIT 600";
    std::vector<HistoryEntry> rows;
    bool success = db.query(sql, [&](sqlite3_stmt* row) {
        auto url = trim(columnText(row, 0));
        auto parsed = parseWebURL(url);
        if (parsed.host.empty()) return;
        auto title = trim(columnText(row, 1));
        const double cocoaTime = sqlite3_column_double(row, 3);
        double date = cocoaTime > 0 ? cocoaTime + 978307200.0 :
            std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
        rows.push_back({std::move(url), title.empty() ? parsed.host : std::move(title),
                        std::max(1, sqlite3_column_int(row, 2)), date});
    });
    if (success) history = std::move(rows);
    return success;
}
#endif
} // namespace

#ifdef __APPLE__
std::vector<ImportedExtensionCandidate> scanSafariWebExtensions(
    const std::vector<fs::path>& applicationRoots, const std::vector<InstalledExtension>& installed) {
    std::vector<ImportedExtensionCandidate> result;
    std::set<std::string> names;
    for (const auto& root : applicationRoots) {
        std::error_code ec;
        for (fs::directory_iterator app(root, ec), end; !ec && app != end; app.increment(ec)) {
            if (app->path().extension() != ".app" || app->path().filename().string().starts_with('.')) continue;
            std::error_code error;
            for (fs::directory_iterator plugin(app->path() / "Contents/PlugIns", error);
                 !error && plugin != end; plugin.increment(error)) {
                if (plugin->path().extension() != ".appex") continue;
                const auto resources = plugin->path() / "Contents/Resources";
                if (!profileFile(resources / "manifest.json")) continue;
                // Use the unpacked installer's path-based package key. Chromium assigns
                // the runtime ID when it loads the managed copy.
                const auto path = pathText(resources);
                unsigned char digest[CC_SHA256_DIGEST_LENGTH];
                CC_SHA256(path.data(), static_cast<CC_LONG>(path.size()), digest);
                std::string id;
                for (int i = 0; i < 16; ++i) {
                    id += 'a' + (digest[i] >> 4);
                    id += 'a' + (digest[i] & 15);
                }
                auto candidate = extensionCandidate(id, resources, installed, true);
                if (candidate && names.insert(lower(trim(candidate->name))).second)
                    result.push_back(std::move(*candidate));
            }
        }
    }
    std::sort(result.begin(), result.end(), [](const auto& a, const auto& b) { return lower(a.name) < lower(b.name); });
    return result;
}
#endif

BrowserImportScan scanImportProfile(const fs::path& directory, const std::vector<InstalledExtension>& installed) {
    BrowserImportScan scan;
    auto failed = [&](std::string name) {
        if (!scan.error.empty()) scan.error += "; ";
        scan.error += "Could not read " + name;
    };
#ifdef __APPLE__
    const bool looksSafari = directory.filename() == "Safari" || isSafariProfile(directory);
    if (looksSafari) {
        std::vector<fs::path> roots{"/Applications"};
        if (auto home = userHomeDir(); !home.empty()) roots.push_back(fs::path(home) / "Applications");
        scan.extensions = scanSafariWebExtensions(roots, installed);
        const auto bookmarksPath = directory / "Bookmarks.plist";
        const auto historyPath = directory / "History.db";
        const bool canReadBookmarks = isReadableFile(bookmarksPath);
        const bool canReadHistory = isReadableFile(historyPath);
        scan.accessBlocked = accessDenied(directory) || accessDenied(bookmarksPath) || accessDenied(historyPath);
        ImportCollector collector;
        if (canReadBookmarks && !parseSafariBookmarksPlist(bookmarksPath, collector))
            failed("Safari bookmarks");
        if (canReadHistory) {
            ProfileDatabase db(historyPath);
            if (!readSafariHistory(db, scan.history)) failed("Safari history");
        }
        scan.bookmarks = std::move(collector.result);
        return scan;
    }
#endif
    if (!isProfile(directory)) {
        std::error_code ec;
        fs::directory_iterator it(directory, ec);
        if (ec == std::errc::permission_denied || ec == std::errc::operation_not_permitted) {
#ifdef __APPLE__
            scan.accessBlocked = true;
#endif
            scan.error = "Access denied. Grant permission or choose the profile folder.";
            return scan;
        }
        scan.error = "Choose a Chromium, Safari, or Firefox profile folder.";
        return scan;
    }
#ifdef __APPLE__
    scan.accessBlocked = accessDenied(directory) || accessDenied(directory / "Bookmarks") ||
        accessDenied(directory / "History") || accessDenied(directory / "Extensions") ||
        accessDenied(directory / "places.sqlite");
#endif
    ImportCollector collector;
    for (auto file : {"Bookmarks", "AccountBookmarks"}) {
        auto path = directory / file;
        if (!profileFile(path)) continue;
        for (const auto& item : readImportedBookmarks(path)) collector.add(item.title, item.url, item.folder == "Reading List");
    }
    if (profileFile(directory / "places.sqlite")) {
        ProfileDatabase db(directory / "places.sqlite");
        ImportCollector gecko;
        if (db.query("SELECT p.url,COALESCE(b.title,p.title,'') FROM moz_bookmarks b "
                     "JOIN moz_places p ON b.fk=p.id WHERE b.type=1 AND p.url LIKE 'http%' "
                     "ORDER BY b.dateAdded DESC LIMIT 800", [&](sqlite3_stmt* row) {
                gecko.add(columnText(row, 1), columnText(row, 0), false);
            })) {
            for (auto& item : gecko.result) collector.add(item.title, item.url, false);
        } else failed("Firefox bookmarks");
        if (!readHistory(db, true, scan.history)) failed("Firefox history");
    } else if (profileFile(directory / "History")) {
        ProfileDatabase db(directory / "History");
        if (!readHistory(db, false, scan.history)) failed("Chromium history");
    }
    if (!profileFile(directory / "places.sqlite")) scan.extensions = scanChromiumExtensions(directory, installed);
    scan.bookmarks = std::move(collector.result);
    return scan;
}

std::vector<BrowserImportProfile> discoverImportProfiles() {
    std::vector<BrowserImportProfile> profiles;
#ifdef __APPLE__
    const fs::path homeDir(userHomeDir());
#endif
    auto discover = [&](const std::string& browser, const fs::path& root, bool gecko = false) {
#ifdef __APPLE__
        if (!isMacBrowserAppInstalled(browser, homeDir)) return;
#endif
        std::error_code ec;
        if (isProfile(root)) {
            profiles.push_back({browser, pathText(root.filename()), root, false});
            return;
        }
        std::map<std::string, std::string> displayNames;
        if (!gecko) {
            Json localState;
            std::ifstream input(root / "Local State");
            if (input && Json::parse(std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()), localState))
                for (const auto& [folder, value] : localState.get("profile").get("info_cache").oval) {
                    auto name = value.get("name").asString();
                    if (!name.empty()) displayNames.emplace(folder, std::move(name));
                }
        }
        std::vector<BrowserImportProfile> found;
        for (fs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
            auto folder = pathText(it->path().filename());
            if (!gecko && folder != "Default" && !folder.starts_with("Profile ")) continue;
            if (it->is_directory(ec) && isProfile(it->path())) {
                auto name = displayNames.find(folder);
                found.push_back({browser, name == displayNames.end() ? folder : name->second, it->path(), false});
            }
        }
        std::sort(found.begin(), found.end(), [](const auto& a, const auto& b) {
            const bool defaultA = a.directory.filename() == "Default", defaultB = b.directory.filename() == "Default";
            if (defaultA != defaultB) return defaultA;
            return lower(a.name) < lower(b.name);
        });
#ifdef __APPLE__
        if (found.empty()) {
            const bool blocked = ec == std::errc::permission_denied || ec == std::errc::operation_not_permitted ||
                accessDenied(root) || accessDenied(root / "Default") || accessDenied(root / "Default/History");
            found.push_back({browser, "Default", root, blocked});
        }
#endif
        profiles.insert(profiles.end(), std::make_move_iterator(found.begin()), std::make_move_iterator(found.end()));
    };
#ifdef _WIN32
    const auto* local = _wgetenv(L"LOCALAPPDATA");
    const auto* roaming = _wgetenv(L"APPDATA");
    if (local && *local) {
        fs::path root(local);
        discover("Chrome", root / "Google/Chrome/User Data");
        discover("Chrome Beta", root / "Google/Chrome Beta/User Data");
        discover("Chrome Canary", root / "Google/Chrome SxS/User Data");
        discover("Edge", root / "Microsoft/Edge/User Data");
        discover("Brave", root / "BraveSoftware/Brave-Browser/User Data");
        discover("Vivaldi", root / "Vivaldi/User Data");
    }
    if (roaming && *roaming) {
        fs::path root(roaming);
        discover("Firefox", root / "Mozilla/Firefox/Profiles", true);
        discover("Zen", root / "zen/Profiles", true);
        discover("Opera", root / "Opera Software/Opera Stable");
        discover("Opera GX", root / "Opera Software/Opera GX Stable");
    }
#else
    const std::string home = userHomeDir();
#ifdef __APPLE__
    const fs::path library = home.empty() ? fs::path{} : fs::path(home) / "Library";
    const fs::path root = library.empty() ? fs::path{} : library / "Application Support";
    {
        const fs::path safariRoot = library.empty() ? fs::path{} : library / "Safari";
        if (isMacBrowserAppInstalled("Safari", homeDir)) {
            const bool blocked = accessDenied(safariRoot) || accessDenied(safariRoot / "Bookmarks.plist") ||
                accessDenied(safariRoot / "History.db");
            profiles.push_back({"Safari", "Default", safariRoot, blocked});
        }
    }
    discover("Chrome", root / "Google/Chrome");
    discover("Chrome Beta", root / "Google/Chrome Beta");
    discover("Chrome Canary", root / "Google/Chrome Canary");
    discover("Edge", root / "Microsoft Edge");
    discover("Brave", root / "BraveSoftware/Brave-Browser");
    discover("Arc", root / "Arc/User Data");
    discover("Vivaldi", root / "Vivaldi");
    discover("Opera", root / "com.operasoftware.Opera");
    discover("Opera GX", root / "com.operasoftware.OperaGX");
    discover("Orion", root / "Orion/Defaults");
    discover("Firefox", root / "Firefox/Profiles", true);
    discover("Zen", root / "zen/Profiles", true);
#elif defined(__linux__)
    if (!home.empty()) {
        const fs::path user(home);
        const char* xdg = std::getenv("XDG_CONFIG_HOME");
        const fs::path config = xdg && *xdg == '/' ? fs::path(xdg) : user / ".config";
        discover("Chrome", config / "google-chrome");
        discover("Chrome Beta", config / "google-chrome-beta");
        discover("Chromium", config / "chromium");
        discover("Edge", config / "microsoft-edge");
        discover("Brave", config / "BraveSoftware/Brave-Browser");
        discover("Vivaldi", config / "vivaldi");
        discover("Opera", config / "opera");
        discover("Firefox", user / ".mozilla/firefox", true);
        std::error_code ec;
        if (!fs::equivalent(config / "mozilla/firefox", user / ".mozilla/firefox", ec))
            discover("Firefox", config / "mozilla/firefox", true);
        discover("Zen", user / ".zen", true);
    }
#else
    if (!home.empty()) {
        fs::path root = fs::path(home) / "Library/Application Support";
        discover("Chrome", root / "Google/Chrome");
        discover("Chrome Beta", root / "Google/Chrome Beta");
        discover("Chrome Canary", root / "Google/Chrome Canary");
        discover("Edge", root / "Microsoft Edge");
        discover("Brave", root / "BraveSoftware/Brave-Browser");
        discover("Arc", root / "Arc/User Data");
        discover("Vivaldi", root / "Vivaldi");
        discover("Opera", root / "com.operasoftware.Opera");
        discover("Opera GX", root / "com.operasoftware.OperaGX");
        discover("Firefox", root / "Firefox/Profiles", true);
        discover("Zen", root / "zen/Profiles", true);
    }
#endif
#endif
    return profiles;
}

} // namespace safarium
