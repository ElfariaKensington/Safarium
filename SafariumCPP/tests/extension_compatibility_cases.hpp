#pragma once
#include "extension_compatibility.hpp"
#include "json_lite.hpp"
#include <filesystem>
#include <fstream>
#include <random>
#include <stdexcept>

inline void runExtensionCompatibilityTests() {
    using namespace safarium;
    namespace fs = std::filesystem;
    using Kind = ExtensionCompatibility::Kind;
    using Converter = ExtensionCompatibilityConverter;
    auto check = [](bool condition, const char* message) { if (!condition) throw std::runtime_error(message); };
    const auto root = fs::temp_directory_path() / ("safarium-converter-" + std::to_string(std::random_device{}()));
    check(fs::create_directory(root), "Create extension conversion fixture");
    struct Cleanup { fs::path path; ~Cleanup() { std::error_code ec; fs::remove_all(path, ec); } } cleanup{root};
    auto write = [&](const fs::path& path, const std::string& text) {
        fs::create_directories(path.parent_path());
        std::ofstream file(path, std::ios::binary | std::ios::trunc); file << text;
        file.close(); check(bool(file), "Write extension fixture");
    };
    auto read = [](const fs::path& path) {
        std::ifstream file(path, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    };
    auto manifest = [&](const std::string& text) { write(root / "source/manifest.json", text); };
    auto source = root / "source";
    auto stage = root / "staging";
    check(Converter::analyze(source, false).kind == Kind::Incompatible, "Missing manifest must fail compatibility");
    manifest(R"({"manifest_version":3,"name":"Native","permissions":["storage"]})");
    check(Converter::analyze(source, false).kind == Kind::NativeMV3, "Native MV3 manifest compatibility");
    manifest(R"({"manifest_version":2,"permissions":["webRequestBlocking"]})");
    check(!Converter::analyze(source, false).isImportable(), "Blocking webRequest without DNR is incompatible");
    manifest(R"({"manifest_version":3,"permissions":["nativeMessaging"]})");
    check(!Converter::analyze(source, true).isImportable() && Converter::analyze(source, false).isImportable(), "Safari native host compatibility");
    manifest(R"({"manifest_version":3,"content_scripts":[{"js":["../outside.js"]}]})");
    write(root / "outside.js", "browser.runtime.id");
    check(Converter::analyze(source, true).kind == Kind::NativeMV3, "Analyzer does not read escaping script paths");
    manifest(R"({"manifest_version":3,"content_scripts":[{"js":["content.js"]}]})");
    write(source / "content.js", "browser.runtime.id");
    check(Converter::analyze(source, true).shortBadgeText() == "Auto-Convert", "Safari browser namespace needs compatibility shim");
    const auto original = R"JSON({"manifest_version":2,"name":"Full","version":"2.1","browser_specific_settings":{"gecko":{"id":"fixture@example.test"}},"browser_action":{"default_popup":"pop.html"},"permissions":["tabs","https://example.test/*","tabs","background"],"optional_permissions":["storage","https://optional.example.test/*"],"web_accessible_resources":["image.png"],"content_security_policy":"script-src 'self' 'unsafe-inline' 'unsafe-eval'","background":{"page":"background/index.html","persistent":true},"content_scripts":[{"matches":["https://example.test/*"],"js":["content.js"]},{"world":"MAIN","js":["main.js"]}]})JSON";
    manifest(original);
    write(source / "background/index.html", "<script src=\"worker.js\"></script><script src=\"/util.js\"></script>");
    write(source / "pop.html", "<html><head></head><body>Popup</body></html>");
    write(source / "nested/settings.html", "<script src=\"settings.js\"></script>");
    const auto compatibility = Converter::analyze(source, false);
    check(compatibility.kind == Kind::Convertible && compatibility.reasons.size() == 8 &&
          compatibility.reasons[0] == "MV2 → MV3", "Stable manifest conversion reasons");
    const auto dest = Converter::convertToChromiumMV3(source, "..", stage);
    check(dest.parent_path() == fs::weakly_canonical(stage) && dest.filename() == "ext-2", "Conversion staging contains sanitized ID");
    Json converted;
    check(Json::parse(read(dest / "manifest.json"), converted) && converted.get("manifest_version").asInt() == 3 &&
          !converted.has("browser_action") && !converted.has("browser_specific_settings") &&
          converted.get("action").get("default_popup").sval == "pop.html", "Manifest and action migrated");
    check(converted.get("permissions").aval.size() == 1 && converted.get("host_permissions").aval[0].sval == "https://example.test/*" &&
          converted.get("optional_host_permissions").aval[0].sval == "https://optional.example.test/*", "Separate host permissions and deduplicate API permissions");
    check(converted.get("content_security_policy").get("extension_pages").sval == "script-src 'self'  'wasm-unsafe-eval'" &&
          converted.get("web_accessible_resources").aval[0].get("matches").aval[0].sval == "<all_urls>", "MV3 CSP and WAR format");
    check(read(dest / "sx-mv3-sw.js") == "importScripts(\"/sx-mv3-polyfill.js\", \"/background/worker.js\", \"/util.js\");\n" &&
          converted.get("content_scripts").aval[0].get("js").aval[0].sval == "sx-mv3-polyfill.js" &&
          converted.get("content_scripts").aval[1].get("js").aval[0].sval == "main.js", "Service worker and isolated-world conversion");
    check(read(dest / "pop.html").find("<head>\n  <script src=\"/sx-mv3-polyfill.js\"></script>") != std::string::npos &&
          read(dest / "nested/settings.html").starts_with("<script src=\"/sx-mv3-polyfill.js\"></script>") &&
          read(source / "manifest.json") == original && !fs::exists(source / "sx-mv3-polyfill.js"), "All HTML pages patched without touching source");
    write(dest / "obsolete.txt", "Previous conversion");
    check(Converter::convertToChromiumMV3(source, "..", stage) == dest && !fs::exists(dest / "obsolete.txt"), "Reconversion replaces old staging output");
    manifest(R"({"manifest_version":2,"background":{"scripts":["a\"b.js"],"type":"module"}})");
    auto module = Converter::convertToChromiumMV3(source, "module", stage);
    check(read(module / "sx-mv3-sw.js") == "import \"/sx-mv3-polyfill.js\";\nimport \"/a\\\"b.js\";\n", "Module background script filename is escaped");
}
