#include "extension_compatibility.hpp"
#include "json_lite.hpp"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <optional>
#include <random>
#include <regex>
#include <stdexcept>

namespace safarium {
namespace {
namespace fs = std::filesystem;
constexpr auto polyfillName = "sx-mv3-polyfill.js";
constexpr auto workerName = "sx-mv3-sw.js";

std::string lower(std::string value) {
    for (char& ch : value) ch = char(std::tolower(static_cast<unsigned char>(ch)));
    return value;
}

std::string trim(std::string value) {
    const auto first = value.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return {};
    return value.substr(first, value.find_last_not_of(" \t\r\n") - first + 1);
}

std::string stripSlashes(std::string value) {
    auto first = value.find_first_not_of('/');
    if (first == std::string::npos) return {};
    return value.substr(first, value.find_last_not_of('/') - first + 1);
}

std::optional<std::string> readText(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) return std::nullopt;
    return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}

void writeText(const fs::path& path, const std::string& text) {
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file.write(text.data(), static_cast<std::streamsize>(text.size()));
    file.close();
    if (!file) throw std::runtime_error("Could not write converted extension file");
}

std::optional<std::vector<std::string>> stringArray(const Json& value) {
    if (!value.isArray()) return std::nullopt;
    std::vector<std::string> result;
    for (const auto& entry : value.aval) {
        if (!entry.isString()) return std::nullopt;
        result.push_back(entry.sval);
    }
    return result;
}

Json toArray(const std::vector<std::string>& values) {
    auto result = Json::array();
    for (const auto& value : values) result.push(Json(value));
    return result;
}

bool contains(const std::vector<std::string>& values, const std::string& value) {
    return std::find(values.begin(), values.end(), value) != values.end();
}

bool isWithin(const fs::path& candidate, const fs::path& root) {
    auto relative = candidate.lexically_relative(root);
    return !relative.empty() && relative != "." && *relative.begin() != ".." && !relative.is_absolute();
}

std::optional<fs::path> containedFile(const std::string& name, const fs::path& directory) {
    std::error_code ec;
    auto root = fs::weakly_canonical(directory, ec);
    if (ec) return std::nullopt;
    auto clean = stripSlashes(name);
    auto relative = fs::path(std::u8string(clean.begin(), clean.end()));
    if (relative.has_root_path()) return std::nullopt;
    auto candidate = fs::weakly_canonical(root / relative, ec);
    if (ec || !isWithin(candidate, root)) return std::nullopt;
    return candidate;
}

bool usesBrowserNamespace(const fs::path& directory, const Json& manifest) {
    std::vector<std::string> paths;
    const auto& background = manifest.get("background");
    if (background.get("service_worker").isString()) paths.push_back(background.get("service_worker").sval);
    if (auto scripts = stringArray(background.get("scripts"))) paths.insert(paths.end(), scripts->begin(), scripts->end());
    for (const auto& entry : manifest.get("content_scripts").aval)
        if (auto scripts = stringArray(entry.get("js"))) paths.insert(paths.end(), scripts->begin(), scripts->end());
    for (size_t i = 0; i < std::min<size_t>(1024, paths.size()); ++i) {
        auto path = containedFile(paths[i], directory);
        if (!path) continue;
        auto text = readText(*path);
        if (text && text->find("browser.") != std::string::npos) return true;
    }
    return false;
}

std::vector<std::string> extractScriptsFromHTML(const std::string& relativePath, const fs::path& directory) {
    auto path = containedFile(relativePath, directory);
    if (!path) return {};
    auto html = readText(*path);
    if (!html) return {};
    auto clean = stripSlashes(relativePath);
    auto slash = clean.find_last_of('/');
    auto base = slash == std::string::npos ? std::string{} : clean.substr(0, slash + 1);
    const std::regex pattern(R"(<script[^>]+src=["']([^"']+)["'])", std::regex::icase);
    std::vector<std::string> scripts;
    for (std::sregex_iterator i(html->begin(), html->end(), pattern), end; i != end; ++i) {
        auto src = trim((*i)[1]);
        if (src.empty() || src.starts_with("http://") || src.starts_with("https://")) continue;
        scripts.push_back(src.starts_with('/') ? src.substr(1) : base + src);
    }
    return scripts;
}

void injectPolyfill(const fs::path& path) {
    auto html = readText(path);
    if (!html || html->find(polyfillName) != std::string::npos) return;
    auto folded = lower(*html);
    const std::string tag = std::string("<script src=\"/") + polyfillName + "\"></script>";
    const auto head = folded.find("<head>");
    const auto script = folded.find("<script");
    if (head != std::string::npos) html->insert(head + 6, "\n  " + tag);
    else if (script != std::string::npos) html->insert(script, tag + "\n");
    else html->insert(0, tag + "\n");
    writeText(path, *html);
}

void migratePermissions(Json& manifest, const char* permissions, const char* hostPermissions) {
    auto original = stringArray(manifest.get(permissions));
    if (!original) return;
    auto hosts = stringArray(manifest.get(hostPermissions)).value_or(std::vector<std::string>{});
    std::vector<std::string> clean;
    for (const auto& p : *original) {
        if (ExtensionCompatibilityConverter::isHostPattern(p)) {
            if (!contains(hosts, p)) hosts.push_back(p);
        } else if (p != "webRequestBlocking" && p != "background" && p != "nativeMessaging" && !contains(clean, p))
            clean.push_back(p);
    }
    manifest[permissions] = toArray(clean);
    if (!hosts.empty()) manifest[hostPermissions] = toArray(hosts);
}

void migrateBackground(Json& manifest, const fs::path& directory) {
    auto bg = manifest.get("background");
    if (!bg.isObject()) return;
    auto scripts = stringArray(bg.get("scripts")).value_or(std::vector<std::string>{});
    const bool module = lower(bg.get("type").sval) == "module";
    if (scripts.empty()) {
        auto page = bg.get("page").sval;
        if (!page.empty()) scripts = extractScriptsFromHTML(page, directory);
        else if (!module && !bg.get("service_worker").sval.empty()) scripts.push_back(bg.get("service_worker").sval);
    }
    if (!scripts.empty()) {
        scripts.insert(scripts.begin(), polyfillName);
        std::string worker = module ? "" : "importScripts(";
        for (size_t i = 0; i < scripts.size(); ++i) {
            if (module) worker += "import ";
            else if (i) worker += ", ";
            worker += Json::escape("/" + stripSlashes(scripts[i]), true);
            if (module) worker += ";\n";
        }
        if (!module) worker += ");\n";
        writeText(directory / workerName, worker);
        bg = Json::object();
        bg["service_worker"] = Json(workerName);
        if (module) bg["type"] = Json("module");
    } else {
        for (auto key : {"persistent", "scripts", "page"}) bg.oval.erase(key);
        if (!bg.has("service_worker")) { manifest.oval.erase("background"); return; }
    }
    manifest["background"] = std::move(bg);
}

constexpr auto polyfill = R"JS((function() {
  if (globalThis.__sxMv3PolyfillInstalled) return;
  globalThis.__sxMv3PolyfillInstalled = true;
  if (typeof chrome === 'undefined' || !chrome) return;

  // Alias MV2 browserAction / pageAction onto MV3 chrome.action
  try {
    if (chrome.action) {
      if (!chrome.browserAction) {
        Object.defineProperty(chrome, 'browserAction', { value: chrome.action, configurable: true, writable: true });
      }
      if (!chrome.pageAction) {
        Object.defineProperty(chrome, 'pageAction', { value: chrome.action, configurable: true, writable: true });
      }
    }
  } catch (_) {}

  // Expose WebExtension `browser` namespace backed by Chromium's Promise-capable MV3 `chrome` API
  if (typeof globalThis.browser === 'undefined') {
    try {
      Object.defineProperty(globalThis, 'browser', { value: chrome, configurable: true, writable: true });
    } catch (_) {
      globalThis.browser = chrome;
    }
  }

  // Shim MV2 tabs.executeScript -> MV3 scripting.executeScript when available
  try {
    if (chrome.tabs && !chrome.tabs.executeScript && chrome.scripting && chrome.scripting.executeScript) {
      chrome.tabs.executeScript = function(tabIdOrDetails, maybeDetails, cb) {
        let tabId = typeof tabIdOrDetails === 'number' ? tabIdOrDetails : null;
        let details = typeof tabIdOrDetails === 'number' ? maybeDetails : tabIdOrDetails;
        let callback = typeof maybeDetails === 'function' ? maybeDetails : cb;
        const runWithTab = (tid) => {
          const req = { target: { tabId: tid, allFrames: !!(details && details.allFrames) } };
          if (details && details.file) req.files = [details.file];
          const p = req.files ? chrome.scripting.executeScript(req) : Promise.resolve([]);
          if (typeof callback === 'function') { p.then((r) => callback(r)); return; }
          return p;
        };
        if (tabId !== null) return runWithTab(tabId);
        const qp = chrome.tabs.query({ active: true, currentWindow: true }).then((tabs) => {
          const t = tabs && tabs[0];
          return t && typeof t.id === 'number' ? runWithTab(t.id) : [];
        });
        if (typeof callback === 'function') { qp.then((r) => callback(r)); return; }
        return qp;
      };
    }
  } catch (_) {}
})();)JS";
}

std::string ExtensionCompatibility::shortBadgeText() const {
    if (kind == Kind::Convertible) return "Auto-Convert";
    if (kind == Kind::Incompatible) return "Incompatible";
    return {};
}

std::string ExtensionCompatibility::detailTooltip() const {
    if (kind == Kind::NativeMV3) return "Native Chromium Manifest V3 extension.";
    if (kind == Kind::Incompatible) return reasons.empty() ? std::string{} : reasons.front();
    std::string text = "Will be converted for Chromium MV3: ";
    for (size_t i = 0; i < reasons.size(); ++i) {
        if (i) text += ", ";
        text += reasons[i];
    }
    return text;
}

bool ExtensionCompatibilityConverter::isHostPattern(const std::string& permission) {
    return permission == "<all_urls>" || permission.find("://") != std::string::npos;
}

std::string ExtensionCompatibilityConverter::sanitizeMV3CSP(std::string raw) {
    auto replace = [&](const std::string& from, const std::string& to) {
        for (size_t at = 0; (at = raw.find(from, at)) != std::string::npos; at += to.size())
            raw.replace(at, from.size(), to);
    };
    replace("'unsafe-inline'", "");
    replace("'unsafe-eval'", "'wasm-unsafe-eval'");
    raw = trim(raw);
    return raw.empty() ? "script-src 'self'; object-src 'self'" : raw;
}

ExtensionCompatibility ExtensionCompatibilityConverter::analyze(const fs::path& directory, bool safari) {
    using Kind = ExtensionCompatibility::Kind;
    auto incompatible = [](std::string reason) { return ExtensionCompatibility{Kind::Incompatible, {std::move(reason)}}; };
    Json manifest;
    auto manifestPath = containedFile("manifest.json", directory);
    auto content = manifestPath ? readText(*manifestPath) : std::nullopt;
    if (!content || !Json::parse(*content, manifest) || !manifest.isObject()) return incompatible("Missing or invalid manifest.json");
    if (manifest.has("theme")) return incompatible("Browser themes are not supported");
    const int version = manifest.get("manifest_version").asInt();
    if (version != 2 && version != 3) return incompatible("Unsupported manifest version (" + std::to_string(version) + ")");
    auto permissions = stringArray(manifest.get("permissions")).value_or(std::vector<std::string>{});
    auto all = permissions;
    if (auto optional = stringArray(manifest.get("optional_permissions"))) all.insert(all.end(), optional->begin(), optional->end());
    if (contains(all, "webRequestBlocking") && !contains(all, "declarativeNetRequest") && !contains(all, "declarativeNetRequestWithHostAccess"))
        return incompatible("Uses MV2 webRequestBlocking (unsupported in Chromium MV3)");
    if (safari && contains(permissions, "nativeMessaging")) return incompatible("Requires native Safari host app bridge");
    std::vector<std::string> reasons;
    if (version == 2) reasons.push_back("MV2 → MV3");
    const auto& bg = manifest.get("background");
    if (bg.isObject()) {
        auto scripts = stringArray(bg.get("scripts"));
        auto page = bg.get("page").sval;
        if (scripts && !scripts->empty() && !bg.has("service_worker")) reasons.push_back("background.scripts → Service Worker");
        else if (!page.empty() && !bg.has("service_worker")) {
            auto local = containedFile(page, directory);
            std::error_code ec;
            if (!local || !fs::is_regular_file(*local, ec)) return incompatible("Background page '" + page + "' not found");
            reasons.push_back("background.page → Service Worker");
        }
        if (bg.has("persistent")) reasons.push_back("strip background.persistent");
    }
    if (manifest.has("browser_action") || manifest.has("page_action")) reasons.push_back("browser_action → action");
    if (std::any_of(permissions.begin(), permissions.end(), isHostPattern)) reasons.push_back("move host patterns → host_permissions");
    if (auto war = stringArray(manifest.get("web_accessible_resources")); war && !war->empty()) reasons.push_back("upgrade web_accessible_resources");
    if (manifest.get("content_security_policy").isString()) reasons.push_back("upgrade CSP format");
    if (manifest.has("browser_specific_settings") || manifest.has("applications")) reasons.push_back("strip Safari/Firefox manifest keys");
    if (safari && usesBrowserNamespace(directory, manifest)) reasons.push_back("inject browser.* API polyfill");
    return {reasons.empty() ? Kind::NativeMV3 : Kind::Convertible, std::move(reasons)};
}

fs::path ExtensionCompatibilityConverter::convertToChromiumMV3(const fs::path& source,
    const std::string& extensionID, const fs::path& stagingRoot) {
    auto manifestPath = containedFile("manifest.json", source);
    auto content = manifestPath ? readText(*manifestPath) : std::nullopt;
    Json manifest;
    if (!content || !Json::parse(*content, manifest) || !manifest.isObject()) throw std::runtime_error("Invalid manifest.json");
    auto id = lower(extensionID);
    for (auto& ch : id) if (!(ch >= 'a' && ch <= 'z') && !(ch >= '0' && ch <= '9') && ch != '.' && ch != '_' && ch != '-') ch = '-';
    if (id.empty() || id.find_first_not_of('.') == std::string::npos) id = "ext-" + std::to_string(id.size());
    // Windows reserves DOS device names and trims trailing dots, even when a directory is requested.
    auto tail = id.find_last_not_of('.');
    if (tail != std::string::npos) id.resize(tail + 1);
    const auto baseName = id.substr(0, id.find('.'));
    if (baseName == "con" || baseName == "prn" || baseName == "aux" || baseName == "nul" ||
        (baseName.size() == 4 && (baseName.starts_with("com") || baseName.starts_with("lpt")) && baseName.back() >= '1' && baseName.back() <= '9')) id = "ext-" + id;
    auto sourceRoot = fs::canonical(source);
    auto root = fs::weakly_canonical(stagingRoot);
    if (sourceRoot == root || isWithin(root, sourceRoot)) throw std::runtime_error("Extension staging must be outside the source directory");
    fs::create_directories(root);
    auto dest = root / id;
    if (sourceRoot == dest || isWithin(sourceRoot, dest)) throw std::runtime_error("Extension staging overlaps source directory");
    const auto temp = root / (".conversion-" + std::to_string(std::random_device{}()) + "-" + std::to_string(std::random_device{}()));
    if (!fs::create_directory(temp)) throw std::runtime_error("Could not create extension staging directory");
    struct Cleanup { fs::path path; ~Cleanup() { std::error_code ec; fs::remove_all(path, ec); } } cleanup{temp};
    auto tree = temp / "converted";
    fs::copy(sourceRoot, tree, fs::copy_options::recursive | fs::copy_options::copy_symlinks);
    // Generated output names must not resolve through source-controlled symlinks.
    for (auto name : {polyfillName, workerName, "manifest.json"}) {
        std::error_code ec;
        if (fs::is_symlink(fs::symlink_status(tree / name, ec))) fs::remove(tree / name);
    }
    writeText(tree / polyfillName, polyfill);
    manifest["manifest_version"] = Json(3);
    for (auto key : {"browser_specific_settings", "applications", "minimum_safari_version"}) manifest.oval.erase(key);
    if (!manifest.has("action")) {
        if (manifest.has("browser_action")) manifest["action"] = manifest.get("browser_action");
        else if (manifest.has("page_action")) manifest["action"] = manifest.get("page_action");
    }
    manifest.oval.erase("browser_action"); manifest.oval.erase("page_action");
    migratePermissions(manifest, "permissions", "host_permissions");
    migratePermissions(manifest, "optional_permissions", "optional_host_permissions");
    if (auto war = stringArray(manifest.get("web_accessible_resources"))) {
        auto item = Json::object();
        item["resources"] = toArray(*war); item["matches"] = toArray({"<all_urls>"});
        auto list = Json::array(); list.push(std::move(item)); manifest["web_accessible_resources"] = std::move(list);
    }
    if (manifest.get("content_security_policy").isString()) {
        auto csp = Json::object(); csp["extension_pages"] = Json(sanitizeMV3CSP(manifest.get("content_security_policy").sval));
        manifest["content_security_policy"] = std::move(csp);
    }
    migrateBackground(manifest, tree);
    if (manifest.get("content_scripts").isArray()) for (auto& entry : manifest["content_scripts"].aval) {
        if (!entry.isObject() || lower(entry.get("world").sval) == "main") continue;
        auto js = stringArray(entry.get("js"));
        if (js && !js->empty() && !contains(*js, polyfillName)) {
            js->insert(js->begin(), polyfillName);
            entry["js"] = toArray(*js);
        }
    }
    for (const auto& item : fs::recursive_directory_iterator(tree)) {
        auto ext = lower(item.path().extension().string());
        if (ext != ".html" && ext != ".htm") continue;
        auto relative = item.path().lexically_relative(tree).generic_u8string();
        auto path = containedFile(std::string(relative.begin(), relative.end()), tree);
        if (path && fs::is_regular_file(*path)) injectPolyfill(*path);
    }
    writeText(tree / "manifest.json", manifest.dump(2) + "\n");
    auto backup = temp / "previous";
    const bool exists = fs::exists(fs::symlink_status(dest));
    if (exists) fs::rename(dest, backup);
    try { fs::rename(tree, dest); }
    catch (...) {
        if (exists) fs::rename(backup, dest);
        throw;
    }
    return dest;
}
} // namespace safarium
