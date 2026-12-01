// SXHelperMain.mm
// macOS Chromium subprocess helper (Renderer, GPU, Plugin, Alerts).
// Implements zero-fingerprint visualViewport.scale telemetry and Safarium-grade
// Safari rubber-band overscroll + pull-to-refresh + momentum bounce physics.

#include "include/cef_app.h"
#include "include/cef_load_handler.h"
#include "include/cef_render_process_handler.h"
#include "include/cef_sandbox_mac.h"
#include "include/cef_v8.h"
#include "include/wrapper/cef_library_loader.h"

#import <CoreFoundation/CoreFoundation.h>
#import <Foundation/Foundation.h>
#include <dlfcn.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

// -----------------------------------------------------------------------------
// Safari-style Activity Monitor process naming via macOS LaunchServices.
// Registers each subprocess as a lightweight UIElement (!cgsConnection, no Dock
// icon, no Cmd+Tab entry) BEFORE Seatbelt sandbox initialization, then updates
// _kLSDisplayNameKey dynamically as tabs navigate (e.g. "https://www.reddit.com",
// "https://www.google.com", "Bitwarden Web Extension", "Safarium Graphics and Media").
// -----------------------------------------------------------------------------
struct SXLaunchServicesBridge {
  using CheckInFn = CFTypeRef (*)(int32_t, CFDictionaryRef);
  using GetCurrentASNFn = CFTypeRef (*)(void);
  using SetInfoItemFn = OSStatus (*)(int32_t, CFTypeRef, CFStringRef, CFTypeRef, CFTypeRef*);
  using SetConnStatusFn = void (*)(uint64_t, bool (^)(CFDictionaryRef));

  std::mutex mu;
  bool initialized = false;
  bool is_extension_process = false;
  std::string default_name = "Safarium Web Content";
  std::string current_name;
  std::string pending_user_data_dir;
  std::unordered_map<std::string, std::string> extension_names;

  CheckInFn check_in = nullptr;
  GetCurrentASNFn get_asn = nullptr;
  SetInfoItemFn set_info_item = nullptr;
  SetConnStatusFn set_conn_status = nullptr;
  CFStringRef display_name_key = nullptr;
  CFTypeRef current_asn = nullptr;
};

SXLaunchServicesBridge& SXLS() {
  static SXLaunchServicesBridge* bridge = new SXLaunchServicesBridge();
  return *bridge;
}

std::string SXResolveLocalizedExtName(NSString* dir, NSDictionary* manifest, NSString* rawName) {
  if (![rawName isKindOfClass:[NSString class]] || rawName.length == 0) return "";
  NSString* resolved = rawName;
  if ([rawName hasPrefix:@"__MSG_"] && [rawName hasSuffix:@"__"] && rawName.length > 8) {
    NSString* key = [rawName substringWithRange:NSMakeRange(6, rawName.length - 8)];
    NSString* defLocale = [manifest[@"default_locale"] isKindOfClass:[NSString class]]
                              ? manifest[@"default_locale"]
                              : @"en";
    NSArray<NSString*>* locales = @[ defLocale, @"en", @"en_US" ];
    for (NSString* loc in locales) {
      NSString* msgPath = [[dir stringByAppendingPathComponent:@"_locales"]
          stringByAppendingPathComponent:[loc stringByAppendingPathComponent:@"messages.json"]];
      NSData* data = [NSData dataWithContentsOfFile:msgPath];
      if (!data) continue;
      id parsed = [NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
      if (![parsed isKindOfClass:[NSDictionary class]]) continue;
      NSDictionary* dict = (NSDictionary*)parsed;
      NSDictionary* entry = [dict[key] isKindOfClass:[NSDictionary class]] ? dict[key] : nil;
      if (!entry) {
        NSString* lowerKey = [key lowercaseString];
        for (NSString* k in dict) {
          if ([[k lowercaseString] isEqualToString:lowerKey] &&
              [dict[k] isKindOfClass:[NSDictionary class]]) {
            entry = dict[k];
            break;
          }
        }
      }
      if ([entry[@"message"] isKindOfClass:[NSString class]] && [(NSString*)entry[@"message"] length] > 0) {
        resolved = entry[@"message"];
        break;
      }
    }
  }
  return resolved.UTF8String ? std::string(resolved.UTF8String) : "";
}

void SXLoadExtensionNameMapFromUserDataDir(const std::string& userDataDir) {
  if (userDataDir.empty()) return;
  @autoreleasepool {
    NSString* root = [NSString stringWithUTF8String:userDataDir.c_str()];
    NSString* regPath = [[root stringByAppendingPathComponent:@"SafariumExtensions"]
        stringByAppendingPathComponent:@"registry.json"];
    NSData* data = [NSData dataWithContentsOfFile:regPath];
    if (!data) return;
    id parsed = [NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
    if (![parsed isKindOfClass:[NSArray class]]) return;

    auto& ls = SXLS();
    for (id obj in (NSArray*)parsed) {
      if (![obj isKindOfClass:[NSDictionary class]]) continue;
      NSString* extId = [obj[@"extensionID"] isKindOfClass:[NSString class]]
                            ? [(NSString*)obj[@"extensionID"] lowercaseString]
                            : nil;
      NSString* extPath = [obj[@"path"] isKindOfClass:[NSString class]] ? obj[@"path"] : nil;
      if (!extId.length || !extPath.length) continue;
      NSData* mData = [NSData dataWithContentsOfFile:[extPath stringByAppendingPathComponent:@"manifest.json"]];
      if (!mData) continue;
      id mParsed = [NSJSONSerialization JSONObjectWithData:mData options:0 error:nil];
      if (![mParsed isKindOfClass:[NSDictionary class]]) continue;
      NSDictionary* manifest = (NSDictionary*)mParsed;
      NSString* rawName = [manifest[@"short_name"] isKindOfClass:[NSString class]]
                              ? manifest[@"short_name"]
                              : ([manifest[@"name"] isKindOfClass:[NSString class]] ? manifest[@"name"] : nil);
      std::string name = SXResolveLocalizedExtName(extPath, manifest, rawName);
      if (!name.empty()) {
        ls.extension_names[extId.UTF8String] = name;
      }
    }
  }
}

void SXSetProcessDisplayName(const std::string& name) {
  if (name.empty()) return;
  auto& ls = SXLS();
  std::lock_guard<std::mutex> lock(ls.mu);
  if (!ls.initialized || !ls.set_info_item || !ls.current_asn || !ls.display_name_key) return;
  if (ls.current_name == name) return;
  CFStringRef cfName = CFStringCreateWithCString(kCFAllocatorDefault, name.c_str(), kCFStringEncodingUTF8);
  if (!cfName) return;
  OSStatus st = ls.set_info_item(-2, ls.current_asn, ls.display_name_key, cfName, nullptr);
  if (st != noErr && ls.set_conn_status) {
    // Chromium's RendererMain calls sandbox::DisableLaunchServices() right after Seatbelt init,
    // installing a deny-all connection predicate. Re-enable CoreServices IPC so renderer.sb's
    // explicit launchservicesd rule lets each sandboxed tab report its live origin name.
    ls.set_conn_status(0, ^bool(CFDictionaryRef) { return true; });
    st = ls.set_info_item(-2, ls.current_asn, ls.display_name_key, cfName, nullptr);
  }
  CFRelease(cfName);
  if (st == noErr) {
    ls.current_name = name;
  } else if (getenv("SAFARIUM_CEF_DEBUG")) {
    fprintf(stderr, "[SXLS] SetInfoItem('%s') failed OSStatus=%d\n", name.c_str(), (int)st);
    fflush(stderr);
  }
}

void SXParseExtensionNamesSwitch(const std::string& raw) {
  auto& ls = SXLS();
  size_t pos = 0;
  while (pos < raw.size()) {
    size_t semi = raw.find(';', pos);
    std::string item = (semi == std::string::npos) ? raw.substr(pos) : raw.substr(pos, semi - pos);
    size_t eq = item.find('=');
    if (eq != std::string::npos && eq > 0 && eq + 1 < item.size()) {
      std::string extId = item.substr(0, eq);
      std::transform(extId.begin(), extId.end(), extId.begin(),
                     [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
      std::string extName = item.substr(eq + 1);
      if (!extId.empty() && !extName.empty()) {
        ls.extension_names[std::move(extId)] = std::move(extName);
      }
    }
    if (semi == std::string::npos) break;
    pos = semi + 1;
  }
}

void SXInitLaunchServicesForSubprocess(int argc, char* argv[]) {
  std::string procType;
  std::string utilitySubType;
  std::string userDataDir;
  std::string extNamesSwitch;
  bool isExtProcess = false;

  for (int i = 1; i < argc; ++i) {
    if (!argv[i]) continue;
    std::string arg(argv[i]);
    if (arg.rfind("--type=", 0) == 0) {
      procType = arg.substr(7);
    } else if (arg.rfind("--utility-sub-type=", 0) == 0) {
      utilitySubType = arg.substr(19);
    } else if (arg.rfind("--user-data-dir=", 0) == 0) {
      userDataDir = arg.substr(16);
    } else if (arg.rfind("--sx-ext-names=", 0) == 0) {
      extNamesSwitch = arg.substr(15);
    } else if (arg == "--extension-process") {
      isExtProcess = true;
    }
  }

  std::string initialName = "Safarium Helper";
  std::string bundleId = "com.safarium.browser.helper";

  if (procType == "renderer") {
    if (isExtProcess) {
      initialName = "Safarium Web Extension";
      bundleId = "com.safarium.browser.webextension";
    } else {
      initialName = "Safarium Web Content";
      bundleId = "com.safarium.browser.webcontent";
    }
  } else if (procType == "gpu-process") {
    initialName = "Safarium Graphics and Media";
    bundleId = "com.safarium.browser.gpu";
  } else if (procType == "utility") {
    if (utilitySubType.find("NetworkService") != std::string::npos) {
      initialName = "Safarium Networking";
      bundleId = "com.safarium.browser.networking";
    } else if (utilitySubType.find("StorageService") != std::string::npos) {
      initialName = "Safarium Storage";
      bundleId = "com.safarium.browser.storage";
    } else if (utilitySubType.find("AudioService") != std::string::npos) {
      initialName = "Safarium Audio";
      bundleId = "com.safarium.browser.audio";
    } else if (utilitySubType.find("VideoCapture") != std::string::npos) {
      initialName = "Safarium Media Capture";
      bundleId = "com.safarium.browser.mediacapture";
    } else {
      initialName = "Safarium Helper Service";
      bundleId = "com.safarium.browser.service";
    }
  }

  auto& ls = SXLS();
  ls.is_extension_process = isExtProcess;
  ls.default_name = initialName;

  // Load extension display names: prefer browser-supplied --sx-ext-names (works inside Seatbelt
  // renderer sandbox where reading registry.json is blocked), with disk fallback.
  if (!extNamesSwitch.empty()) {
    SXParseExtensionNamesSwitch(extNamesSwitch);
  }
  if (procType == "renderer" && ls.extension_names.empty() && !userDataDir.empty()) {
    SXLoadExtensionNameMapFromUserDataDir(userDataDir);
  }

  void* cs = dlopen("/System/Library/Frameworks/CoreServices.framework/CoreServices", RTLD_LAZY);
  if (!cs) return;

  ls.check_in = reinterpret_cast<SXLaunchServicesBridge::CheckInFn>(dlsym(cs, "_LSApplicationCheckIn"));
  ls.get_asn = reinterpret_cast<SXLaunchServicesBridge::GetCurrentASNFn>(dlsym(cs, "_LSGetCurrentApplicationASN"));
  ls.set_info_item = reinterpret_cast<SXLaunchServicesBridge::SetInfoItemFn>(dlsym(cs, "_LSSetApplicationInformationItem"));
  ls.set_conn_status = reinterpret_cast<SXLaunchServicesBridge::SetConnStatusFn>(
      dlsym(cs, "_LSSetApplicationLaunchServicesServerConnectionStatus"));
  auto* keyPtr = reinterpret_cast<CFStringRef*>(dlsym(cs, "_kLSDisplayNameKey"));
  if (keyPtr) {
    ls.display_name_key = *keyPtr;
  }
  if (!ls.check_in || !ls.get_asn || !ls.set_info_item || !ls.display_name_key) {
    return;
  }

  CFMutableDictionaryRef dict = CFDictionaryCreateMutable(
      kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
  if (!dict) return;

  CFStringRef cfBundleId = CFStringCreateWithCString(kCFAllocatorDefault, bundleId.c_str(), kCFStringEncodingUTF8);
  CFStringRef cfName = CFStringCreateWithCString(kCFAllocatorDefault, initialName.c_str(), kCFStringEncodingUTF8);
  CFDictionarySetValue(dict, CFSTR("LSUIElement"), kCFBooleanTrue);
  CFDictionarySetValue(dict, CFSTR("ApplicationType"), CFSTR("UIElement"));
  if (cfBundleId) {
    CFDictionarySetValue(dict, CFSTR("CFBundleIdentifier"), cfBundleId);
  }
  if (cfName) {
    CFDictionarySetValue(dict, CFSTR("CFBundleName"), cfName);
    CFDictionarySetValue(dict, CFSTR("CFBundleDisplayName"), cfName);
  }

  // Intentionally retain pre-CEF CF objects (~200B once per subprocess) rather than calling CFRelease before
  // PartitionAlloc installs its malloc zone during cef_load_library, avoiding cross-zone free traps on GCD threads.
  (void)ls.check_in(-2, dict);

  ls.current_asn = ls.get_asn();
  if (ls.current_asn) {
    CFRetain(ls.current_asn);
    ls.initialized = true;
    if (cfName) {
      if (ls.set_info_item(-2, ls.current_asn, ls.display_name_key, cfName, nullptr) == noErr) {
        ls.current_name = initialName;
      }
    }
  }
}

std::string SXFormatDisplayNameForURL(const std::string& urlStr) {
  if (urlStr.empty()) return "";
  @autoreleasepool {
    NSString* nsUrl = [NSString stringWithUTF8String:urlStr.c_str()];
    if (!nsUrl.length) return "";
    NSURL* u = [NSURL URLWithString:nsUrl];
    NSString* scheme = [u.scheme lowercaseString];
    NSString* host = [u.host lowercaseString];
    if (!scheme.length) return "";

    if ([scheme isEqualToString:@"http"] || [scheme isEqualToString:@"https"]) {
      if (!host.length) return "";
      NSNumber* port = u.port;
      BOOL isDefaultPort = !port ||
                           ([scheme isEqualToString:@"https"] && port.intValue == 443) ||
                           ([scheme isEqualToString:@"http"] && port.intValue == 80);
      NSString* formatted = isDefaultPort
                                ? [NSString stringWithFormat:@"%@://%@", scheme, host]
                                : [NSString stringWithFormat:@"%@://%@:%@", scheme, host, port];
      return formatted.UTF8String ? std::string(formatted.UTF8String) : "";
    }

    if ([scheme isEqualToString:@"chrome-extension"] && host.length > 0) {
      std::string extId(host.UTF8String);
      auto& ls = SXLS();
      auto it = ls.extension_names.find(extId);
      if (it != ls.extension_names.end() && !it->second.empty()) {
        return it->second + " Web Extension";
      }
      return "Safarium Web Extension";
    }

    if ([scheme isEqualToString:@"chrome"] && host.length > 0) {
      NSString* formatted = [NSString stringWithFormat:@"Safarium (%@)", host];
      return formatted.UTF8String ? std::string(formatted.UTF8String) : "";
    }
  }
  return "";
}

std::string SXDefaultSessionSalt() {
  static const std::string salt = []() {
    uint64_t buf[2] = {0, 0};
    arc4random_buf(buf, sizeof(buf));
    char hex[33];
    std::snprintf(hex, sizeof(hex), "%016llx%016llx",
                  static_cast<unsigned long long>(buf[0]),
                  static_cast<unsigned long long>(buf[1]));
    return std::string(hex);
  }();
  return salt;
}

std::string SXGenerateNavNonce() {
  uint64_t val = 0;
  arc4random_buf(&val, sizeof(val));
  char hex[17];
  std::snprintf(hex, sizeof(hex), "%016llx", static_cast<unsigned long long>(val));
  return std::string(hex);
}

std::string SXNormalizeHost(std::string host) {
  std::transform(host.begin(), host.end(), host.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  while (!host.empty() && host.back() == '.') {
    host.pop_back();
  }
  if (host.rfind("www.", 0) == 0 && host.size() > 4) {
    host.erase(0, 4);
  }
  return host;
}

std::string SXRegistrableDomain(std::string host) {
  host = SXNormalizeHost(std::move(host));
  if (host.empty()) return "";
  if (host.front() == '[' && host.back() == ']' && host.size() > 2) {
    return host.substr(1, host.size() - 2);
  }
  if (host.find(':') != std::string::npos) return host;
  bool allDigitsOrDots = true;
  for (char c : host) {
    if (!std::isdigit(static_cast<unsigned char>(c)) && c != '.') {
      allDigitsOrDots = false;
      break;
    }
  }
  if (allDigitsOrDots) return host;

  std::vector<std::string> labels;
  size_t start = 0;
  while (start <= host.size()) {
    size_t dot = host.find('.', start);
    if (dot == std::string::npos) {
      if (start < host.size()) labels.push_back(host.substr(start));
      break;
    }
    if (dot > start) labels.push_back(host.substr(start, dot - start));
    start = dot + 1;
  }
  if (labels.size() <= 2) return host;
  static const std::unordered_set<std::string> kMultiPartTlds = {
      "co.uk", "org.uk", "ac.uk", "gov.uk", "net.uk",
      "com.au", "net.au", "org.au", "edu.au", "gov.au",
      "co.jp", "ne.jp", "or.jp", "ac.jp", "go.jp",
      "com.br", "net.br", "org.br", "gov.br",
      "com.cn", "net.cn", "org.cn", "gov.cn",
      "com.tr", "net.tr", "org.tr", "gov.tr", "edu.tr",
      "co.in", "net.in", "org.in", "ac.in", "gov.in",
      "co.kr", "or.kr", "ne.kr", "go.kr",
      "co.nz", "net.nz", "org.nz", "govt.nz",
      "co.za", "org.za", "gov.za", "com.mx", "com.sg", "com.hk", "com.tw",
      "com.ar", "com.co", "com.pl", "com.ua", "com.my", "com.ph", "co.id", "co.il", "co.th"
  };
  std::string lastTwo = labels[labels.size() - 2] + "." + labels.back();
  if (kMultiPartTlds.count(lastTwo) > 0 && labels.size() >= 3) {
    return labels[labels.size() - 3] + "." + lastTwo;
  }
  return lastTwo;
}

void SXParseCommaHosts(const std::string& csv, std::unordered_set<std::string>& out) {
  out.clear();
  size_t start = 0;
  while (start < csv.size()) {
    size_t comma = csv.find(',', start);
    std::string item = (comma == std::string::npos) ? csv.substr(start) : csv.substr(start, comma - start);
    std::string norm = SXNormalizeHost(std::move(item));
    if (!norm.empty()) {
      out.insert(std::move(norm));
    }
    if (comma == std::string::npos) break;
    start = comma + 1;
  }
}

std::string SXExtractHostFromURL(const std::string& urlStr) {
  if (urlStr.empty()) return "";
  size_t schemePos = urlStr.find("://");
  if (schemePos == std::string::npos) return "";
  size_t hostStart = schemePos + 3;
  // Skip optional userinfo (user:pass@) before first '/', '?', or '#'.
  size_t pathStart = urlStr.find_first_of("/?#", hostStart);
  size_t authEnd = (pathStart == std::string::npos) ? urlStr.size() : pathStart;
  size_t atPos = urlStr.rfind('@', authEnd > 0 ? authEnd - 1 : 0);
  if (atPos != std::string::npos && atPos >= hostStart && atPos < authEnd) {
    hostStart = atPos + 1;
  }
  if (hostStart >= authEnd) return "";
  size_t hostEnd = authEnd;
  if (urlStr[hostStart] == '[') {
    size_t closeBracket = urlStr.find(']', hostStart);
    if (closeBracket != std::string::npos && closeBracket < authEnd) {
      hostEnd = closeBracket + 1;
    }
  } else {
    size_t colonPos = urlStr.find(':', hostStart);
    if (colonPos != std::string::npos && colonPos < authEnd) {
      hostEnd = colonPos;
    }
  }
  if (hostEnd <= hostStart) return "";
  return SXNormalizeHost(urlStr.substr(hostStart, hostEnd - hostStart));
}

bool SXStartsWithCaseInsensitive(const std::string& str, const char* prefix) {
  if (!prefix) return false;
  size_t len = std::strlen(prefix);
  if (str.size() < len) return false;
  for (size_t i = 0; i < len; ++i) {
    if (std::tolower(static_cast<unsigned char>(str[i])) !=
        std::tolower(static_cast<unsigned char>(prefix[i]))) {
      return false;
    }
  }
  return true;
}

bool SXIsInternalScheme(const std::string& url) {
  return SXStartsWithCaseInsensitive(url, "chrome://") ||
         SXStartsWithCaseInsensitive(url, "chrome-extension://") ||
         SXStartsWithCaseInsensitive(url, "devtools://") ||
         SXStartsWithCaseInsensitive(url, "safarium://") ||
         SXStartsWithCaseInsensitive(url, "view-source:");
}

bool SXIsHttpScheme(const std::string& url) {
  return SXStartsWithCaseInsensitive(url, "http://") ||
         SXStartsWithCaseInsensitive(url, "https://");
}

class SXTelemetryV8Handler : public CefV8Handler {
 public:
  SXTelemetryV8Handler(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame)
      : browser_(browser), frame_(frame) {}

  bool Execute(const CefString& name,
               CefRefPtr<CefV8Value> object,
               const CefV8ValueList& arguments,
               CefRefPtr<CefV8Value>& retval,
               CefString& exception) override {
    if (!frame_ || !frame_->IsValid()) {
      return false;
    }
    if (name == "reportMetrics" && arguments.size() >= 4) {
      CefRefPtr<CefProcessMessage> msg = CefProcessMessage::Create("sx.telemetry");
      CefRefPtr<CefListValue> args = msg->GetArgumentList();
      args->SetDouble(0, arguments[0]->GetDoubleValue());
      args->SetDouble(1, arguments[1]->GetDoubleValue());
      args->SetDouble(2, arguments[2]->GetDoubleValue());
      args->SetBool(3, arguments[3]->GetBoolValue());
      args->SetDouble(4, arguments.size() >= 5 ? arguments[4]->GetDoubleValue() : 0.0);
      args->SetBool(5, arguments.size() >= 6 ? arguments[5]->GetBoolValue() : false);
      args->SetBool(6, arguments.size() >= 7 ? arguments[6]->GetBoolValue() : false);
      args->SetBool(7, arguments.size() >= 8 ? arguments[7]->GetBoolValue() : false);
      args->SetBool(8, arguments.size() >= 9 ? arguments[8]->GetBoolValue() : false);
      args->SetBool(9, arguments.size() >= 10 ? arguments[9]->GetBoolValue() : false);
      frame_->SendProcessMessage(PID_BROWSER, msg);
      return true;
    }
    if (name == "reportNavReady" && arguments.size() >= 1) {
      CefRefPtr<CefProcessMessage> msg = CefProcessMessage::Create("sx.nav_ready");
      msg->GetArgumentList()->SetBool(0, arguments[0]->GetBoolValue());
      frame_->SendProcessMessage(PID_BROWSER, msg);
      return true;
    }
    if (name == "reportNavTraverse") {
      CefRefPtr<CefProcessMessage> msg = CefProcessMessage::Create("sx.nav_traverse");
      frame_->SendProcessMessage(PID_BROWSER, msg);
      return true;
    }
    if (name == "reportOverscroll" || name == "triggerPullRefresh") {
      return true;
    }
    if (name == "cwsAction" && arguments.size() >= 2) {
      std::string action = arguments[0]->GetStringValue().ToString();
      std::string storeId = arguments[1]->GetStringValue().ToString();
      if (action == "query" || action == "install" || action == "uninstall") {
        CefRefPtr<CefProcessMessage> msg = CefProcessMessage::Create("sx.cws_" + action);
        msg->GetArgumentList()->SetString(0, storeId);
        frame_->SendProcessMessage(PID_BROWSER, msg);
        return true;
      }
    }
    if (name == "extPopupSize" && arguments.size() >= 2) {
      CefRefPtr<CefProcessMessage> msg = CefProcessMessage::Create("sx.ext_popup_size");
      CefRefPtr<CefListValue> args = msg->GetArgumentList();
      args->SetDouble(0, arguments[0]->GetDoubleValue());
      args->SetDouble(1, arguments[1]->GetDoubleValue());
      frame_->SendProcessMessage(PID_BROWSER, msg);
      return true;
    }
    if (name == "extTabReload") {
      CefRefPtr<CefProcessMessage> msg = CefProcessMessage::Create("sx.ext_tab_reload");
      frame_->SendProcessMessage(PID_BROWSER, msg);
      return true;
    }
    if (name == "extTabCreate" && arguments.size() >= 1) {
      CefRefPtr<CefProcessMessage> msg = CefProcessMessage::Create("sx.ext_tab_create");
      msg->GetArgumentList()->SetString(0, arguments[0]->GetStringValue());
      frame_->SendProcessMessage(PID_BROWSER, msg);
      return true;
    }
    if (name == "extWindowCreate" && arguments.size() >= 1) {
      CefRefPtr<CefProcessMessage> msg = CefProcessMessage::Create("sx.ext_window_create");
      CefRefPtr<CefListValue> args = msg->GetArgumentList();
      args->SetString(0, arguments[0]->GetStringValue());
      args->SetDouble(1, arguments.size() >= 2 ? arguments[1]->GetDoubleValue() : 380.0);
      args->SetDouble(2, arguments.size() >= 3 ? arguments[2]->GetDoubleValue() : 630.0);
      args->SetDouble(3, arguments.size() >= 4 ? arguments[3]->GetDoubleValue() : -1.0);
      args->SetDouble(4, arguments.size() >= 5 ? arguments[4]->GetDoubleValue() : -1.0);
      frame_->SendProcessMessage(PID_BROWSER, msg);
      return true;
    }
    if (name == "extWindowClose") {
      CefRefPtr<CefProcessMessage> msg = CefProcessMessage::Create("sx.ext_window_close");
      frame_->SendProcessMessage(PID_BROWSER, msg);
      return true;
    }
    if (name == "spaceScroll" && arguments.size() >= 1) {
      CefRefPtr<CefProcessMessage> msg = CefProcessMessage::Create("sx.space_scroll");
      CefRefPtr<CefListValue> args = msg->GetArgumentList();
      args->SetInt(0, arguments[0]->GetIntValue());
      args->SetBool(1, arguments.size() >= 2 ? arguments[1]->GetBoolValue() : false);
      // Optional glide delivery point as viewport fractions (-1 = centre of the view).
      args->SetDouble(2, arguments.size() >= 3 && arguments[2]->IsDouble() ? arguments[2]->GetDoubleValue() : -1.0);
      args->SetDouble(3, arguments.size() >= 4 && arguments[3]->IsDouble() ? arguments[3]->GetDoubleValue() : -1.0);
      frame_->SendProcessMessage(PID_BROWSER, msg);
      return true;
    }
    if (name == "reportFixedHeader" && arguments.size() >= 4) {
      CefRefPtr<CefProcessMessage> msg = CefProcessMessage::Create("sx.fixed_header");
      CefRefPtr<CefListValue> args = msg->GetArgumentList();
      args->SetBool(0, arguments[0]->GetBoolValue());
      args->SetDouble(1, arguments[1]->GetDoubleValue());
      args->SetDouble(2, arguments[2]->GetDoubleValue());
      args->SetDouble(3, arguments[3]->GetDoubleValue());
      args->SetDouble(4, arguments.size() >= 5 ? arguments[4]->GetDoubleValue() : 1.0);
      frame_->SendProcessMessage(PID_BROWSER, msg);
      return true;
    }
    if (name == "reportPageBg" && arguments.size() >= 3) {
      CefRefPtr<CefProcessMessage> msg = CefProcessMessage::Create("sx.page_bg");
      CefRefPtr<CefListValue> args = msg->GetArgumentList();
      args->SetDouble(0, arguments[0]->GetDoubleValue());
      args->SetDouble(1, arguments[1]->GetDoubleValue());
      args->SetDouble(2, arguments[2]->GetDoubleValue());
      frame_->SendProcessMessage(PID_BROWSER, msg);
      return true;
    }
    if (name == "reportNativeVideo" && arguments.size() >= 8) {
      CefRefPtr<CefProcessMessage> msg = CefProcessMessage::Create("sx.native_video");
      CefRefPtr<CefListValue> args = msg->GetArgumentList();
      args->SetString(0, arguments[0]->GetStringValue()); // videoId
      args->SetString(1, arguments[1]->GetStringValue()); // srcURL
      args->SetDouble(2, arguments[2]->GetDoubleValue()); // x
      args->SetDouble(3, arguments[3]->GetDoubleValue()); // y
      args->SetDouble(4, arguments[4]->GetDoubleValue()); // width
      args->SetDouble(5, arguments[5]->GetDoubleValue()); // height
      args->SetBool(6, arguments[6]->GetBoolValue());     // visible
      args->SetBool(7, arguments[7]->GetBoolValue());     // autoplay
      frame_->SendProcessMessage(PID_BROWSER, msg);
      return true;
    }
    if (name == "sendCopyImageData" && arguments.size() >= 1) {
      CefRefPtr<CefProcessMessage> msg = CefProcessMessage::Create("sx.copy_image_data");
      CefRefPtr<CefListValue> args = msg->GetArgumentList();
      args->SetString(0, arguments[0]->GetStringValue());
      frame_->SendProcessMessage(PID_BROWSER, msg);
      return true;
    }
    if (name == "reportAuthEvent" && arguments.size() >= 1) {
      CefRefPtr<CefProcessMessage> msg = CefProcessMessage::Create("sx.auth_event");
      CefRefPtr<CefListValue> args = msg->GetArgumentList();
      args->SetString(0, arguments[0]->GetStringValue());
      frame_->SendProcessMessage(PID_BROWSER, msg);
      return true;
    }
    if (name == "reportPrivacyFpEvent" && arguments.size() >= 1) {
      CefRefPtr<CefProcessMessage> msg = CefProcessMessage::Create("sx_privacy_fp_event");
      CefRefPtr<CefListValue> args = msg->GetArgumentList();
      args->SetString(0, arguments[0]->GetStringValue());
      frame_->SendProcessMessage(PID_BROWSER, msg);
      return true;
    }
    if (name == "reportDragImageInfo" && arguments.size() >= 5) {
      CefRefPtr<CefProcessMessage> msg = CefProcessMessage::Create("sx.drag_img_info");
      CefRefPtr<CefListValue> args = msg->GetArgumentList();
      args->SetDouble(0, arguments[0]->GetDoubleValue());
      args->SetDouble(1, arguments[1]->GetDoubleValue());
      args->SetDouble(2, arguments[2]->GetDoubleValue());
      args->SetDouble(3, arguments[3]->GetDoubleValue());
      args->SetString(4, arguments[4]->GetStringValue());
      frame_->SendProcessMessage(PID_BROWSER, msg);
      return true;
    }
    return false;
  }

 private:
  CefRefPtr<CefBrowser> browser_;
  CefRefPtr<CefFrame> frame_;
  IMPLEMENT_REFCOUNTING(SXTelemetryV8Handler);
};

struct SXFrameHooks {
  int browserId = 0;
  CefRefPtr<CefV8Context> context;
  CefRefPtr<CefV8Value> onScrollPhaseFn;
  CefRefPtr<CefV8Value> onResetOverscrollFn;
  CefRefPtr<CefV8Value> onCwsStateFn;
  CefRefPtr<CefV8Value> onProbePointFn;
  CefRefPtr<CefV8Value> onScrollToFn;
};

struct SXPrivacyRealmCache {
  CefRefPtr<CefV8Context> mainContext;
  CefRefPtr<CefV8Value> installIntoRealmFn;
  std::string key;
};

struct SXPopupContextInfo {
  std::string extId;
  std::string activeUrl;
  std::string activeTitle;
  int activeTabId = 1;
  bool activeIncognito = false;
  bool activeLoading = false;
  bool isPopout = false;
  int hostWinLeft = 120;
  int hostWinTop = 80;
  int hostWinWidth = 1200;
  int hostWinHeight = 800;
};

struct SXPrivacyRenderConfig {
  int ref_count = 0;
  int top_inset = 0;   // px the page is inset below Safarium's toolbar (0 = not a toolbar tab, e.g. sign-in popup)
  bool glass_mode = false;
  bool defer_media = false;
  bool is_private = false;
  bool fp_enabled = true;
  int fp_scope = 1;    // 0 = Private Only, 1 = All Browsing
  bool gpc_enabled = false;
  int level = 0;       // 0 = Standard, 1 = Strict
  int cb_default = 0;  // 0 = On, 1 = Off
  int mic_default = 0; // 0 = Ask, 1 = Deny, 2 = Allow
  int cam_default = 0; // 0 = Ask, 1 = Deny, 2 = Allow
  std::string session_salt;
  std::unordered_set<std::string> disabled_hosts;
  std::unordered_set<std::string> enabled_hosts;
  std::unordered_set<std::string> mic_allowed_hosts;
  std::unordered_set<std::string> cam_allowed_hosts;
};

SXPrivacyRenderConfig& SXLaunchPrivacyConfig() {
  static SXPrivacyRenderConfig* cfg = new SXPrivacyRenderConfig();
  return *cfg;
}

void SXInitLaunchPrivacyConfig(int argc, char* argv[]) {
  auto& cfg = SXLaunchPrivacyConfig();
  for (int i = 1; i < argc; ++i) {
    if (!argv[i]) continue;
    std::string arg(argv[i]);
    if (arg.rfind("--sx-privacy-fp=", 0) == 0) {
      cfg.fp_enabled = (arg.substr(16) != "0");
    } else if (arg.rfind("--sx-privacy-scope=", 0) == 0) {
      cfg.fp_scope = std::atoi(arg.substr(19).c_str());
    } else if (arg.rfind("--sx-privacy-gpc=", 0) == 0) {
      cfg.gpc_enabled = (arg.substr(17) == "1");
    } else if (arg.rfind("--sx-privacy-level=", 0) == 0) {
      cfg.level = std::atoi(arg.substr(19).c_str());
    } else if (arg.rfind("--sx-privacy-cb-default=", 0) == 0) {
      cfg.cb_default = std::atoi(arg.substr(24).c_str());
    } else if (arg.rfind("--sx-privacy-mic-default=", 0) == 0) {
      cfg.mic_default = std::atoi(arg.substr(25).c_str());
    } else if (arg.rfind("--sx-privacy-cam-default=", 0) == 0) {
      cfg.cam_default = std::atoi(arg.substr(25).c_str());
    } else if (arg.rfind("--sx-privacy-salt=", 0) == 0) {
      cfg.session_salt = arg.substr(18);
    } else if (arg.rfind("--sx-privacy-disabled-hosts=", 0) == 0) {
      SXParseCommaHosts(arg.substr(28), cfg.disabled_hosts);
    } else if (arg.rfind("--sx-privacy-enabled-hosts=", 0) == 0) {
      SXParseCommaHosts(arg.substr(27), cfg.enabled_hosts);
    } else if (arg.rfind("--sx-privacy-mic-allowed-hosts=", 0) == 0) {
      SXParseCommaHosts(arg.substr(31), cfg.mic_allowed_hosts);
    } else if (arg.rfind("--sx-privacy-cam-allowed-hosts=", 0) == 0) {
      SXParseCommaHosts(arg.substr(31), cfg.cam_allowed_hosts);
    }
  }
  if (cfg.session_salt.empty()) {
    cfg.session_salt = SXDefaultSessionSalt();
  }
}

class SXHelperApp : public CefApp,
                    public CefRenderProcessHandler,
                    public CefLoadHandler {
 public:
  SXHelperApp() = default;

  CefRefPtr<CefRenderProcessHandler> GetRenderProcessHandler() override {
    return this;
  }

  CefRefPtr<CefLoadHandler> GetLoadHandler() override {
    return this;
  }

  void OnLoadStart(CefRefPtr<CefBrowser> browser,
                   CefRefPtr<CefFrame> frame,
                   TransitionType transition_type) override {
    UpdateProcessNameForFrame(browser, frame);
  }

  void OnBrowserCreated(CefRefPtr<CefBrowser> browser,
                        CefRefPtr<CefDictionaryValue> extra_info) override {
    if (!browser) return;

    const int bid = browser->GetIdentifier();
    auto existingIt = privacy_configs_.find(bid);
    if (existingIt == privacy_configs_.end()) {
      SXPrivacyRenderConfig initial = SXLaunchPrivacyConfig();
      initial.ref_count = 0;
      existingIt = privacy_configs_.emplace(bid, std::move(initial)).first;
    }
    SXPrivacyRenderConfig& pcfg = existingIt->second;
    pcfg.ref_count += 1;
    if (extra_info) {
      if (extra_info->HasKey("sx_top_inset") && extra_info->GetType("sx_top_inset") == VTYPE_INT) {
        pcfg.top_inset = std::max(0, extra_info->GetInt("sx_top_inset"));
      }
      if (extra_info->HasKey("sx_glass_mode") && extra_info->GetType("sx_glass_mode") == VTYPE_BOOL) {
        pcfg.glass_mode = extra_info->GetBool("sx_glass_mode");
      }
      if (extra_info->HasKey("sx_defer_media") && extra_info->GetType("sx_defer_media") == VTYPE_BOOL) {
        pcfg.defer_media = extra_info->GetBool("sx_defer_media");
      }
      if (extra_info->HasKey("sx_privacy_is_private") &&
          extra_info->GetType("sx_privacy_is_private") == VTYPE_BOOL) {
        pcfg.is_private = extra_info->GetBool("sx_privacy_is_private");
      }
      if (extra_info->HasKey("sx_privacy_fp_enabled") &&
          extra_info->GetType("sx_privacy_fp_enabled") == VTYPE_BOOL) {
        pcfg.fp_enabled = extra_info->GetBool("sx_privacy_fp_enabled");
      }
      if (extra_info->HasKey("sx_privacy_fp_scope") &&
          extra_info->GetType("sx_privacy_fp_scope") == VTYPE_INT) {
        pcfg.fp_scope = extra_info->GetInt("sx_privacy_fp_scope");
      }
      if (extra_info->HasKey("sx_privacy_gpc_enabled") &&
          extra_info->GetType("sx_privacy_gpc_enabled") == VTYPE_BOOL) {
        pcfg.gpc_enabled = extra_info->GetBool("sx_privacy_gpc_enabled");
      }
      if (extra_info->HasKey("sx_privacy_level") &&
          extra_info->GetType("sx_privacy_level") == VTYPE_INT) {
        pcfg.level = extra_info->GetInt("sx_privacy_level");
      }
      if (extra_info->HasKey("sx_privacy_cb_default") &&
          extra_info->GetType("sx_privacy_cb_default") == VTYPE_INT) {
        pcfg.cb_default = extra_info->GetInt("sx_privacy_cb_default");
      }
      if (extra_info->HasKey("sx_privacy_mic_default") &&
          extra_info->GetType("sx_privacy_mic_default") == VTYPE_INT) {
        pcfg.mic_default = extra_info->GetInt("sx_privacy_mic_default");
      }
      if (extra_info->HasKey("sx_privacy_cam_default") &&
          extra_info->GetType("sx_privacy_cam_default") == VTYPE_INT) {
        pcfg.cam_default = extra_info->GetInt("sx_privacy_cam_default");
      }
      if (extra_info->HasKey("sx_privacy_session_salt") &&
          extra_info->GetType("sx_privacy_session_salt") == VTYPE_STRING) {
        pcfg.session_salt = extra_info->GetString("sx_privacy_session_salt").ToString();
      }
      auto loadHostList = [&](const char* key, std::unordered_set<std::string>& dest) {
        if (extra_info->HasKey(key) && extra_info->GetType(key) == VTYPE_LIST) {
          dest.clear();
          CefRefPtr<CefListValue> list = extra_info->GetList(key);
          if (list) {
            size_t count = list->GetSize();
            for (size_t i = 0; i < count; ++i) {
              if (list->GetType(i) == VTYPE_STRING) {
                std::string h = SXNormalizeHost(list->GetString(i).ToString());
                if (!h.empty()) dest.insert(std::move(h));
              }
            }
          }
        }
      };
      loadHostList("sx_privacy_disabled_hosts", pcfg.disabled_hosts);
      loadHostList("sx_privacy_enabled_hosts", pcfg.enabled_hosts);
      loadHostList("sx_privacy_mic_allowed_hosts", pcfg.mic_allowed_hosts);
      loadHostList("sx_privacy_cam_allowed_hosts", pcfg.cam_allowed_hosts);
    }
    if (pcfg.session_salt.empty()) {
      pcfg.session_salt = SXDefaultSessionSalt();
    }

    if (CefRefPtr<CefFrame> mainFrame = browser->GetMainFrame()) {
      if (mainFrame->IsValid()) {
        mainFrame->SendProcessMessage(PID_BROWSER,
                                      CefProcessMessage::Create("sx_privacy_request_config"));
      }
    }

    if (extra_info && extra_info->HasKey("sx_is_ext_popup") && extra_info->GetBool("sx_is_ext_popup")) {
      SXPopupContextInfo info;
      if (extra_info->HasKey("sx_ext_id"))
        info.extId = extra_info->GetString("sx_ext_id").ToString();
      if (extra_info->HasKey("sx_active_tab_url"))
        info.activeUrl = extra_info->GetString("sx_active_tab_url").ToString();
      if (extra_info->HasKey("sx_active_tab_title"))
        info.activeTitle = extra_info->GetString("sx_active_tab_title").ToString();
      if (extra_info->HasKey("sx_active_tab_id"))
        info.activeTabId = extra_info->GetInt("sx_active_tab_id");
      if (extra_info->HasKey("sx_active_tab_incognito"))
        info.activeIncognito = extra_info->GetBool("sx_active_tab_incognito");
      if (extra_info->HasKey("sx_active_tab_loading"))
        info.activeLoading = extra_info->GetBool("sx_active_tab_loading");
      if (extra_info->HasKey("sx_is_ext_popout"))
        info.isPopout = extra_info->GetBool("sx_is_ext_popout");
      if (extra_info->HasKey("sx_host_win_left"))
        info.hostWinLeft = extra_info->GetInt("sx_host_win_left");
      if (extra_info->HasKey("sx_host_win_top"))
        info.hostWinTop = extra_info->GetInt("sx_host_win_top");
      if (extra_info->HasKey("sx_host_win_width"))
        info.hostWinWidth = extra_info->GetInt("sx_host_win_width");
      if (extra_info->HasKey("sx_host_win_height"))
        info.hostWinHeight = extra_info->GetInt("sx_host_win_height");
      if (!info.extId.empty()) {
        std::string label = SXFormatDisplayNameForURL("chrome-extension://" + info.extId + "/");
        if (!label.empty()) {
          main_frame_names_[browser->GetIdentifier()] = label;
          RefreshProcessDisplayName();
        }
      }
      popup_contexts_[browser->GetIdentifier()] = std::move(info);
    }
  }

  void OnBrowserDestroyed(CefRefPtr<CefBrowser> browser) override {
    if (!browser) return;
    int bid = browser->GetIdentifier();
    popup_contexts_.erase(bid);
    auto pit = privacy_configs_.find(bid);
    if (pit != privacy_configs_.end()) {
      pit->second.ref_count -= 1;
      if (pit->second.ref_count <= 0) {
        privacy_configs_.erase(pit);
        main_frame_nav_nonces_.erase(bid);
      }
    }
    for (auto it = frame_hooks_.begin(); it != frame_hooks_.end(); ) {
      if (it->second.browserId == bid) {
        it = frame_hooks_.erase(it);
      } else {
        ++it;
      }
    }
    privacy_realm_caches_.erase(bid);
    main_frame_names_.erase(bid);
    subframe_names_.erase(bid);
    RefreshProcessDisplayName();
  }

  void InstallBackgroundTabMediaGateIfNeeded(CefRefPtr<CefBrowser> browser,
                                             CefRefPtr<CefFrame> frame,
                                             CefRefPtr<CefV8Context> context) {
    if (!browser || !frame || !context) return;
    std::string url = frame->GetURL().ToString();
    if (url.rfind("chrome-extension://", 0) == 0 || url.rfind("devtools://", 0) == 0) {
      return;
    }
    bool initialDeferMedia = false;
    auto pit = privacy_configs_.find(browser->GetIdentifier());
    if (pit != privacy_configs_.end()) {
      initialDeferMedia = pit->second.defer_media;
    }
    if (!context->Enter()) return;
    CefRefPtr<CefV8Value> installer;
    CefRefPtr<CefV8Exception> ex;
    const char* kMediaGateJS = R"JS(
      (function(initialDeferMedia) {
        if (window.__sxMediaGateInstalled) {
          if (typeof window.__sxSetDeferMedia === 'function') {
            window.__sxSetDeferMedia(!!initialDeferMedia);
          }
          return;
        }
        window.__sxMediaGateInstalled = true;
        let sxDeferMedia = !!initialDeferMedia;
        const deferredMedia = new Set();
        const deferredAutoplay = new Set();
        const pendingPlayResolvers = new Map();
        const origPlay = (typeof HTMLMediaElement !== 'undefined' && HTMLMediaElement.prototype &&
                          typeof HTMLMediaElement.prototype.play === 'function')
                         ? HTMLMediaElement.prototype.play : null;
        const origPause = (typeof HTMLMediaElement !== 'undefined' && HTMLMediaElement.prototype &&
                           typeof HTMLMediaElement.prototype.pause === 'function')
                          ? HTMLMediaElement.prototype.pause : null;
        const origAutoplayDesc = (typeof HTMLMediaElement !== 'undefined' && HTMLMediaElement.prototype)
                                 ? Object.getOwnPropertyDescriptor(HTMLMediaElement.prototype, 'autoplay') : null;
        const origSetAttr = (typeof Element !== 'undefined' && Element.prototype)
                            ? Element.prototype.setAttribute : null;

        function isMediaEl(el) {
          return !!(el && (el.tagName === 'VIDEO' || el.tagName === 'AUDIO'));
        }

        function suppressMedia(el, forceRecord) {
          if (!isMediaEl(el)) return;
          let hadAutoplay = false;
          try {
            if (el.hasAttribute && el.hasAttribute('autoplay')) {
              hadAutoplay = true;
              el.removeAttribute('autoplay');
            }
          } catch (_) {}
          try {
            if (origAutoplayDesc && origAutoplayDesc.get && origAutoplayDesc.get.call(el)) {
              hadAutoplay = true;
              if (origAutoplayDesc.set) origAutoplayDesc.set.call(el, false);
            }
          } catch (_) {}
          if (hadAutoplay) {
            try { deferredAutoplay.add(el); } catch (_) {}
          }
          let wasPlaying = false;
          try { wasPlaying = !el.paused; } catch (_) {}
          if (forceRecord || hadAutoplay || wasPlaying) {
            try { deferredMedia.add(el); } catch (_) {}
          }
          if (wasPlaying || forceRecord || hadAutoplay) {
            try {
              if (origPause) origPause.call(el);
              else el.pause();
            } catch (_) {}
          }
        }

        function scanDocumentMedia() {
          if (!sxDeferMedia || typeof document === 'undefined' || !document.querySelectorAll) return;
          try {
            const list = document.querySelectorAll('video, audio');
            for (let i = 0; i < list.length; i++) {
              suppressMedia(list[i], false);
            }
          } catch (_) {}
        }

        if (origPlay) {
          const gatedPlay = function() {
            if (sxDeferMedia) {
              suppressMedia(this, true);
              const selfEl = this;
              return new Promise(function(resolve, reject) {
                let list = pendingPlayResolvers.get(selfEl);
                if (!list) {
                  list = [];
                  pendingPlayResolvers.set(selfEl, list);
                }
                list.push([resolve, reject]);
              });
            }
            return origPlay.apply(this, arguments);
          };
          try {
            Object.defineProperty(HTMLMediaElement.prototype, 'play', {
              value: gatedPlay, configurable: true, writable: true
            });
          } catch (_) {
            HTMLMediaElement.prototype.play = gatedPlay;
          }
        }

        if (origAutoplayDesc && origAutoplayDesc.set && origAutoplayDesc.get) {
          try {
            Object.defineProperty(HTMLMediaElement.prototype, 'autoplay', {
              configurable: true,
              enumerable: origAutoplayDesc.enumerable,
              get: function() {
                if (sxDeferMedia && deferredAutoplay.has(this)) return true;
                return origAutoplayDesc.get.call(this);
              },
              set: function(v) {
                if (sxDeferMedia && v) {
                  try { deferredAutoplay.add(this); deferredMedia.add(this); } catch (_) {}
                  return origAutoplayDesc.set.call(this, false);
                }
                return origAutoplayDesc.set.call(this, v);
              }
            });
          } catch (_) {}
        }

        if (origSetAttr) {
          try {
            Element.prototype.setAttribute = function(name, value) {
              if (sxDeferMedia && isMediaEl(this) && String(name).toLowerCase() === 'autoplay') {
                try { deferredAutoplay.add(this); deferredMedia.add(this); } catch (_) {}
                return;
              }
              return origSetAttr.apply(this, arguments);
            };
          } catch (_) {}
        }

        const onMediaEvent = function(ev) {
          if (!sxDeferMedia) return;
          const t = ev && ev.target;
          if (!isMediaEl(t)) return;
          const force = (ev.type === 'play' || ev.type === 'playing');
          suppressMedia(t, force);
        };
        document.addEventListener('play', onMediaEvent, true);
        document.addEventListener('playing', onMediaEvent, true);
        document.addEventListener('loadedmetadata', onMediaEvent, true);
        document.addEventListener('canplay', onMediaEvent, true);

        let observer = null;
        function syncObserver() {
          if (sxDeferMedia) {
            if (!observer && typeof MutationObserver !== 'undefined' && document) {
              try {
                observer = new MutationObserver(function(mutations) {
                  if (!sxDeferMedia) return;
                  for (let i = 0; i < mutations.length; i++) {
                    const m = mutations[i];
                    if (m.type === 'attributes') {
                      suppressMedia(m.target, false);
                      continue;
                    }
                    const added = m.addedNodes;
                    if (!added) continue;
                    for (let j = 0; j < added.length; j++) {
                      const n = added[j];
                      if (!n || n.nodeType !== 1) continue;
                      if (isMediaEl(n)) suppressMedia(n, false);
                      if (n.querySelectorAll) {
                        const sub = n.querySelectorAll('video, audio');
                        for (let k = 0; k < sub.length; k++) suppressMedia(sub[k], false);
                      }
                    }
                  }
                });
                observer.observe(document, {
                  childList: true, subtree: true, attributes: true, attributeFilter: ['autoplay']
                });
              } catch (_) {}
            }
            scanDocumentMedia();
          } else if (observer) {
            try { observer.disconnect(); } catch (_) {}
            observer = null;
          }
        }
        syncObserver();

        window.__sxSetDeferMedia = function(defer) {
          const next = !!defer;
          if (sxDeferMedia === next) {
            if (sxDeferMedia) scanDocumentMedia();
            return;
          }
          sxDeferMedia = next;
          syncObserver();
          if (!sxDeferMedia) {
            const autoList = Array.from(deferredAutoplay);
            deferredAutoplay.clear();
            for (let i = 0; i < autoList.length; i++) {
              const el = autoList[i];
              if (!el || !el.isConnected) continue;
              try {
                if (origAutoplayDesc && origAutoplayDesc.set) {
                  origAutoplayDesc.set.call(el, true);
                }
              } catch (_) {}
            }
            const list = Array.from(deferredMedia);
            deferredMedia.clear();
            for (let i = 0; i < list.length; i++) {
              const el = list[i];
              const waiters = pendingPlayResolvers.get(el);
              pendingPlayResolvers.delete(el);
              if (!el || !el.isConnected) {
                if (waiters) waiters.forEach(w => { try { w[0](); } catch (_) {} });
                continue;
              }
              try {
                const p = origPlay ? origPlay.call(el) : el.play();
                if (p && typeof p.then === 'function') {
                  p.then(
                    function(val) { if (waiters) waiters.forEach(w => { try { w[0](val); } catch (_) {} }); },
                    function(err) { if (waiters) waiters.forEach(w => { try { w[1](err); } catch (_) {} }); }
                  );
                } else if (waiters) {
                  waiters.forEach(w => { try { w[0](p); } catch (_) {} });
                }
              } catch (err) {
                if (waiters) waiters.forEach(w => { try { w[1](err); } catch (_) {} });
              }
            }
            pendingPlayResolvers.forEach((waiters) => {
              waiters.forEach(w => { try { w[0](); } catch (_) {} });
            });
            pendingPlayResolvers.clear();
          }
        };
      })
    )JS";
    if (context->Eval(kMediaGateJS, CefString(), 0, installer, ex) &&
        installer && installer->IsFunction()) {
      CefV8ValueList args;
      args.push_back(CefV8Value::CreateBool(initialDeferMedia));
      installer->ExecuteFunction(nullptr, args);
    }
    context->Exit();
  }

  void OnContextCreated(CefRefPtr<CefBrowser> browser,
                        CefRefPtr<CefFrame> frame,
                        CefRefPtr<CefV8Context> context) override {
    if (!browser || !frame || !context) {
      return;
    }

    UpdateProcessNameForFrame(browser, frame);

    // Install document-start GPC and anti-fingerprinting protections synchronously
    // on the frame's main V8 world (main frames and eligible subframes) before any
    // webpage script executes. Never inject into isolated MV3 extension worlds.
    CefRefPtr<CefV8Context> frameMainCtx = frame->GetV8Context();
    if (!frameMainCtx || frameMainCtx->IsSame(context)) {
      InstallPrivacyProtectionsIfNeeded(browser, frame, context);
      InstallBackgroundTabMediaGateIfNeeded(browser, frame, context);
    }

    if (!frame->IsMain()) {
      // Keep wheel scrolling inside chrome-extension:// overlay iframes (e.g. Bitwarden inline autofill list)
      // from chaining out to the host page while still letting the list itself scroll freely.
      const std::string subURL = frame->GetURL().ToString();
      if (subURL.rfind("chrome-extension://", 0) == 0 &&
          (!frameMainCtx || frameMainCtx->IsSame(context)) &&
          context->Enter()) {
        CefRefPtr<CefV8Value> subRes;
        CefRefPtr<CefV8Exception> subEx;
        context->Eval(
            "(function(){try{"
            "if(window.__sxExtSubScrollGuard)return;window.__sxExtSubScrollGuard=true;"
            "const addCss=()=>{"
            "  if(document.getElementById('__sx_ext_sub_ob'))return;"
            "  const st=document.createElement('style');st.id='__sx_ext_sub_ob';"
            "  st.textContent='html,body{overscroll-behavior:contain !important;}';"
            "  (document.head||document.documentElement).appendChild(st);"
            "};"
            "if(document.documentElement)addCss();else document.addEventListener('DOMContentLoaded',addCss,{once:true});"
            "window.addEventListener('wheel',function(e){"
            "  const path=e.composedPath?e.composedPath():[e.target];"
            "  for(let i=0;i<path.length;i++){"
            "    const n=path[i];"
            "    if(!n||n.nodeType!==1)continue;"
            "    const cs=getComputedStyle(n);"
            "    if(cs&&(cs.overflowY==='auto'||cs.overflowY==='scroll'||cs.overflowY==='overlay')){"
            "      if(cs.overscrollBehaviorY==='auto')try{n.style.setProperty('overscroll-behavior-y','contain','important');}catch(_){}"
            "      break;"
            "    }"
            "  }"
            "},{passive:true,capture:true});"
            "}catch(_){}})();",
            CefString(), 0, subRes, subEx);
        context->Exit();
      }
      return;
    }

    // Ignore isolated V8 worlds (e.g. MV3 extension content scripts injected by Bitwarden,
    // Google Translate, etc.) so they NEVER overwrite main-world `frame_hooks_` or hijack
    // `sx.cws_state` / `sx.scroll_phase` IPC!
    CefRefPtr<CefV8Context> mainCtx = frame->GetV8Context();
    if (mainCtx && !mainCtx->IsSame(context)) {
      return;
    }

    // Extension popup context: bridge chrome.tabs.query/get/reload/create to the
    // real active SXBrowserTab AND report exact DOM content dimensions for popover sizing.
    auto pit = popup_contexts_.find(browser->GetIdentifier());
    if (pit != popup_contexts_.end()) {
      if (context->Enter()) {
        CefRefPtr<CefV8Value> popupInstaller;
        CefRefPtr<CefV8Exception> pEx;
        const char* kPopupBridgeJS = R"JS(
          (function(activeUrl, activeTitle, activeTabId, activeLoading, isPopout, hostWinLeft, hostWinTop, hostWinWidth, hostWinHeight, reportSize, doReload, doCreate, doCreateWindow, doCloseWindow, activeIncognito) {
            const isIncog = !!activeIncognito;
            const tabObj = {
              id: activeTabId > 0 ? activeTabId : 1,
              index: 0,
              windowId: 1,
              active: true,
              highlighted: true,
              selected: true,
              pinned: false,
              incognito: isIncog,
              status: activeLoading ? 'loading' : 'complete',
              url: activeUrl || 'about:blank',
              pendingUrl: activeUrl || 'about:blank',
              title: activeTitle || '',
              width: hostWinWidth || 1200,
              height: hostWinHeight || 748
            };
            const hostWinObj = {
              id: isPopout ? 2 : 1,
              focused: true,
              top: Number.isFinite(hostWinTop) ? hostWinTop : 80,
              left: Number.isFinite(hostWinLeft) ? hostWinLeft : 120,
              width: hostWinWidth > 200 ? hostWinWidth : 1200,
              height: hostWinHeight > 200 ? hostWinHeight : 800,
              incognito: isIncog,
              type: isPopout ? 'popup' : 'normal',
              state: 'normal',
              alwaysOnTop: false,
              tabs: [Object.assign({}, tabObj)]
            };

            // Route window.close() cleanly to close our native popup panel or popout window,
            // waiting briefly if an extension just fired chrome.scripting.* right before self.close()
            // (e.g. uBO Lite element picker/zapper/unpicker) so Mojo IPC flushes first.
            let pendingScriptingOps = 0;
            let deferredCloseRequested = false;
            let deferredCloseTimer = 0;
            const origWinClose = typeof window.close === 'function' ? window.close.bind(window) : null;
            const performCloseWindow = () => {
              if (deferredCloseTimer) { clearTimeout(deferredCloseTimer); deferredCloseTimer = 0; }
              deferredCloseRequested = false;
              try { doCloseWindow(); } catch (_) {}
              if (origWinClose) { try { origWinClose(); } catch (_) {} }
            };
            try {
              window.close = function() {
                if (pendingScriptingOps > 0) {
                  deferredCloseRequested = true;
                  if (!deferredCloseTimer) {
                    deferredCloseTimer = setTimeout(performCloseWindow, 180);
                  }
                  return;
                }
                performCloseWindow();
              };
            } catch (_) {}

            function patchExtensionAPIs(ns) {
              if (!ns) return;
              if (ns.__sxPatched) return;
              if (!ns.tabs) ns.tabs = {};
              const rawTabs = ns.tabs;
              const origQuery = typeof rawTabs.query === 'function' ? rawTabs.query.bind(rawTabs) : null;
              const origGet = typeof rawTabs.get === 'function' ? rawTabs.get.bind(rawTabs) : null;
              const origUpdate = typeof rawTabs.update === 'function' ? rawTabs.update.bind(rawTabs) : null;

              const normUrl = (u) => String(u || '').replace(/\/+$/, '');
              const hostOf = (u) => { try { return new URL(u).host.toLowerCase(); } catch (_) { return ''; } };
              const targetNorm = normUrl(activeUrl);
              const targetHost = hostOf(activeUrl);

              const resolveActiveTab = () => {
                const synth = Object.assign({}, tabObj);
                const tryOrigGet = () => new Promise(resolve => {
                  if (!origGet || !(activeTabId > 0)) return resolve(null);
                  try {
                    origGet(activeTabId, t => {
                      if (ns.runtime && ns.runtime.lastError) return resolve(null);
                      if (t && !!t.incognito === isIncog) {
                        return resolve(Object.assign({}, t, {
                          url: activeUrl || t.url,
                          title: activeTitle || t.title || '',
                          incognito: isIncog,
                          active: true,
                          highlighted: true,
                          selected: true
                        }));
                      }
                      resolve(null);
                    });
                  } catch (_) { resolve(null); }
                });
                return tryOrigGet().then(direct => {
                  if (direct) return direct;
                  if (origQuery) {
                    try {
                      const p = origQuery({});
                      if (p && typeof p.then === 'function') {
                        return p.then(allTabs => {
                          if (Array.isArray(allTabs)) {
                            const sameMode = allTabs.filter(t => t && !!t.incognito === isIncog);
                            const exact = sameMode.find(t => normUrl(t.url) === targetNorm);
                            const sameHost = !exact && targetHost
                              ? sameMode.find(t => hostOf(t.url) === targetHost)
                              : null;
                            const match = exact || sameHost;
                            if (match) {
                              return Object.assign({}, match, {
                                url: activeUrl || match.url,
                                title: activeTitle || match.title || '',
                                incognito: isIncog,
                                active: true,
                                highlighted: true,
                                selected: true
                              });
                            }
                          }
                          return synth;
                        }).catch(() => synth);
                      }
                    } catch (_) {}
                  }
                  return synth;
                });
              };

              const wrappedQuery = function(queryInfo, cb) {
                const q = queryInfo || {};
                const wantsActive = !queryInfo || q.active === true || q.currentWindow === true || q.lastFocusedWindow === true;
                if (wantsActive && activeUrl && /^https?:\/\//i.test(activeUrl)) {
                  const p = resolveActiveTab().then(t => [t]);
                  if (typeof cb === 'function') {
                    p.then(res => cb(res));
                    return;
                  }
                  return p;
                }
                if (origQuery) return origQuery(queryInfo, cb);
                const fallback = [Object.assign({}, tabObj)];
                if (typeof cb === 'function') {
                  Promise.resolve().then(() => cb(fallback));
                  return;
                }
                return Promise.resolve(fallback);
              };

              const wrappedGet = function(id, cb) {
                if (id === tabObj.id && activeUrl && /^https?:\/\//i.test(activeUrl)) {
                  const p = resolveActiveTab();
                  if (typeof cb === 'function') {
                    p.then(res => cb(res));
                    return;
                  }
                  return p;
                }
                if (origGet) return origGet(id, cb);
                return Promise.resolve(Object.assign({}, tabObj));
              };

              const wrappedReload = function(id, props, cb) {
                doReload();
                const fn = typeof id === 'function' ? id : (typeof props === 'function' ? props : cb);
                if (typeof fn === 'function') {
                  Promise.resolve().then(() => fn());
                  return;
                }
                return Promise.resolve();
              };

              const wrappedCreate = function(props, cb) {
                let targetUrl = (props && props.url) ? String(props.url) : '';
                if (targetUrl && !/^[a-zA-Z][a-zA-Z0-9+.-]*:/.test(targetUrl)) {
                  try {
                    if (ns.runtime && typeof ns.runtime.getURL === 'function') {
                      targetUrl = ns.runtime.getURL(targetUrl.replace(/^\/+/, ''));
                    }
                  } catch (_) {}
                }
                if (targetUrl) doCreate(targetUrl);
                const created = Object.assign({}, tabObj, { id: tabObj.id + 100, url: targetUrl });
                if (typeof cb === 'function') {
                  Promise.resolve().then(() => cb(created));
                  return;
                }
                return Promise.resolve(created);
              };

              const wrappedUpdate = function(id, props, cb) {
                let targetId = id;
                let updateProps = props;
                let callback = cb;
                if (typeof id === 'object' && id !== null) {
                  callback = typeof props === 'function' ? props : undefined;
                  updateProps = id;
                  targetId = tabObj.id;
                }
                const finish = (val) => {
                  if (typeof callback === 'function') {
                    Promise.resolve().then(() => callback(val));
                    return;
                  }
                  return Promise.resolve(val);
                };
                if (origUpdate && typeof targetId === 'number' && targetId >= 100000) {
                  try {
                    const r = callback ? origUpdate(targetId, updateProps, callback) : origUpdate(targetId, updateProps);
                    if (r && typeof r.catch === 'function') {
                      return r.catch(() => {
                        if (updateProps && updateProps.url) doCreate(String(updateProps.url));
                        else doReload();
                        return Object.assign({}, tabObj, updateProps || {});
                      });
                    }
                    return r;
                  } catch (_) {}
                }
                if (updateProps && updateProps.url) doCreate(String(updateProps.url));
                else doReload();
                return finish(Object.assign({}, tabObj, updateProps || {}));
              };

              try {
                Object.defineProperty(rawTabs, 'query', { value: wrappedQuery, configurable: true, writable: true });
                Object.defineProperty(rawTabs, 'get', { value: wrappedGet, configurable: true, writable: true });
                Object.defineProperty(rawTabs, 'reload', { value: wrappedReload, configurable: true, writable: true });
                Object.defineProperty(rawTabs, 'create', { value: wrappedCreate, configurable: true, writable: true });
                Object.defineProperty(rawTabs, 'update', { value: wrappedUpdate, configurable: true, writable: true });
              } catch (_) {
                try {
                  rawTabs.query = wrappedQuery;
                  rawTabs.get = wrappedGet;
                  rawTabs.reload = wrappedReload;
                  rawTabs.create = wrappedCreate;
                  rawTabs.update = wrappedUpdate;
                } catch (_2) {}
              }
              if (rawTabs.query !== wrappedQuery || rawTabs.create !== wrappedCreate || rawTabs.update !== wrappedUpdate) {
                const tabsProxy = new Proxy(rawTabs, {
                  get(target, prop) {
                    if (prop === 'query') return wrappedQuery;
                    if (prop === 'get') return wrappedGet;
                    if (prop === 'reload') return wrappedReload;
                    if (prop === 'create') return wrappedCreate;
                    if (prop === 'update') return wrappedUpdate;
                    const v = Reflect.get(target, prop, target);
                    return typeof v === 'function' ? v.bind(target) : v;
                  }
                });
                try {
                  Object.defineProperty(ns, 'tabs', { value: tabsProxy, configurable: true, writable: true });
                } catch (_) {}
              }

              // Track in-flight chrome.scripting.* calls so window.close() doesn't destroy the popup before Mojo flushes.
              if (ns.scripting && !ns.scripting.__sxPopupTracked) {
                const rawSc = ns.scripting;
                const onScDone = () => {
                  pendingScriptingOps = Math.max(0, pendingScriptingOps - 1);
                  if (pendingScriptingOps === 0 && deferredCloseRequested) {
                    setTimeout(performCloseWindow, 16);
                  }
                };
                const wrappedSc = {};
                for (const fnName of ['executeScript', 'insertCSS', 'removeCSS']) {
                  if (typeof rawSc[fnName] !== 'function') continue;
                  const origSc = rawSc[fnName].bind(rawSc);
                  const wFn = function(inj, cb) {
                    pendingScriptingOps += 1;
                    if (typeof cb === 'function') {
                      try {
                        return origSc(inj, (...args) => { onScDone(); try { cb(...args); } catch (_) {} });
                      } catch (e) { onScDone(); throw e; }
                    }
                    try {
                      const p = origSc(inj);
                      if (p && typeof p.finally === 'function') return p.finally(onScDone);
                      onScDone();
                      return p;
                    } catch (e) { onScDone(); throw e; }
                  };
                  wrappedSc[fnName] = wFn;
                  try { Object.defineProperty(rawSc, fnName, { value: wFn, configurable: true, writable: true }); }
                  catch (_) { try { rawSc[fnName] = wFn; } catch (_2) {} }
                }
                const needsScProxy = Object.keys(wrappedSc).some(k => rawSc[k] !== wrappedSc[k]);
                if (needsScProxy) {
                  try {
                    const scProxy = new Proxy(rawSc, {
                      get(t, p) {
                        if (p === '__sxPopupTracked') return true;
                        if (wrappedSc[p]) return wrappedSc[p];
                        const v = Reflect.get(t, p, t);
                        return typeof v === 'function' ? v.bind(t) : v;
                      }
                    });
                    Object.defineProperty(ns, 'scripting', { value: scProxy, configurable: true, writable: true });
                  } catch (_) {}
                } else {
                  try { rawSc.__sxPopupTracked = true; } catch (_) {}
                }
              }

              // Polyfill & intercept chrome.windows.* so Bitwarden "Pop out to a new window"
              // and extension popout flows work seamlessly inside Safarium's native windows.
              if (!ns.windows) {
                try { ns.windows = {}; } catch (_) {}
              }
              if (ns.windows) {
                const rawWin = ns.windows;
                const makeWinCopy = (overrideId, overrideType) => Object.assign({}, hostWinObj, {
                  id: typeof overrideId === 'number' ? overrideId : hostWinObj.id,
                  type: overrideType || hostWinObj.type,
                  tabs: [Object.assign({}, tabObj)]
                });
                const respond = (val, cb) => {
                  if (typeof cb === 'function') {
                    Promise.resolve().then(() => cb(val));
                    return;
                  }
                  return Promise.resolve(val);
                };

                const wrappedWinGetCurrent = function(getInfo, cb) {
                  const fn = typeof getInfo === 'function' ? getInfo : cb;
                  return respond(makeWinCopy(), fn);
                };
                const wrappedWinGetLastFocused = function(getInfo, cb) {
                  const fn = typeof getInfo === 'function' ? getInfo : cb;
                  return respond(makeWinCopy(1, 'normal'), fn);
                };
                const wrappedWinGet = function(windowId, getInfo, cb) {
                  const fn = typeof getInfo === 'function' ? getInfo : cb;
                  return respond(makeWinCopy(typeof windowId === 'number' ? windowId : hostWinObj.id), fn);
                };
                const wrappedWinGetAll = function(getInfo, cb) {
                  const fn = typeof getInfo === 'function' ? getInfo : cb;
                  const info = (getInfo && typeof getInfo === 'object') ? getInfo : {};
                  const types = Array.isArray(info.windowTypes) ? info.windowTypes : null;
                  const cur = makeWinCopy();
                  const list = (!types || types.includes(cur.type)) ? [cur] : [];
                  return respond(list, fn);
                };
                const wrappedWinUpdate = function(windowId, updateInfo, cb) {
                  const fn = typeof updateInfo === 'function' ? updateInfo : cb;
                  return respond(makeWinCopy(typeof windowId === 'number' ? windowId : hostWinObj.id), fn);
                };
                const wrappedWinRemove = function(windowId, cb) {
                  try { doCloseWindow(); } catch (_) {}
                  return respond(undefined, cb);
                };
                const wrappedWinCreate = function(createData, cb) {
                  const data = (createData && typeof createData === 'object') ? createData : {};
                  let targetUrl = '';
                  if (data.url) {
                    targetUrl = Array.isArray(data.url) ? String(data.url[0] || '') : String(data.url);
                  }
                  if (targetUrl && !/^[a-zA-Z][a-zA-Z0-9+.-]*:/.test(targetUrl)) {
                    try {
                      if (ns.runtime && typeof ns.runtime.getURL === 'function') {
                        targetUrl = ns.runtime.getURL(targetUrl.replace(/^\/+/, ''));
                      }
                    } catch (_) {}
                  }
                  const winType = data.type ? String(data.type) : 'normal';
                  const reqW = Number.isFinite(Number(data.width)) ? Number(data.width) : 380;
                  const reqH = Number.isFinite(Number(data.height)) ? Number(data.height) : 630;
                  const reqL = Number.isFinite(Number(data.left)) ? Number(data.left) : -1;
                  const reqT = Number.isFinite(Number(data.top)) ? Number(data.top) : -1;
                  const wantsPopoutWin =
                    winType === 'popup' ||
                    winType === 'panel' ||
                    targetUrl.indexOf('uilocation=popout') !== -1;

                  if (targetUrl) {
                    if (wantsPopoutWin) {
                      doCreateWindow(targetUrl, reqW, reqH, reqL, reqT);
                    } else {
                      doCreate(targetUrl);
                    }
                  }
                  const createdWin = {
                    id: Math.floor(Math.random() * 10000) + 100,
                    focused: true,
                    top: reqT >= 0 ? reqT : hostWinObj.top + 60,
                    left: reqL >= 0 ? reqL : hostWinObj.left + Math.max(0, hostWinObj.width - reqW - 20),
                    width: reqW,
                    height: reqH,
                    incognito: false,
                    state: 'normal',
                    type: winType,
                    alwaysOnTop: false,
                    tabs: [Object.assign({}, tabObj, { id: tabObj.id + 100, url: targetUrl })]
                  };
                  return respond(createdWin, cb);
                };

                const winOverrides = {
                  create: wrappedWinCreate,
                  getCurrent: wrappedWinGetCurrent,
                  getLastFocused: wrappedWinGetLastFocused,
                  get: wrappedWinGet,
                  getAll: wrappedWinGetAll,
                  update: wrappedWinUpdate,
                  remove: wrappedWinRemove
                };
                let allDefined = true;
                for (const [k, fn] of Object.entries(winOverrides)) {
                  try {
                    Object.defineProperty(rawWin, k, { value: fn, configurable: true, writable: true });
                  } catch (_) {
                    try { rawWin[k] = fn; } catch (_2) {}
                  }
                  if (rawWin[k] !== fn) allDefined = false;
                }
                if (!allDefined) {
                  const winProxy = new Proxy(rawWin, {
                    get(target, prop) {
                      if (Object.prototype.hasOwnProperty.call(winOverrides, prop)) {
                        return winOverrides[prop];
                      }
                      const v = Reflect.get(target, prop, target);
                      return typeof v === 'function' ? v.bind(target) : v;
                    }
                  });
                  try {
                    Object.defineProperty(ns, 'windows', { value: winProxy, configurable: true, writable: true });
                  } catch (_) {}
                }
              }

              // Intercept chrome.runtime.openOptionsPage() so clicking extension settings/gear
              // opens dashboard/options in a native Safarium tab (NEVER a raw Chrome window).
              if (ns.runtime) {
                const rawRuntime = ns.runtime;
                const wrappedOpenOptions = function(cb) {
                  let page = '';
                  try {
                    const m = typeof rawRuntime.getManifest === 'function' ? rawRuntime.getManifest() : null;
                    if (m) {
                      page = (m.options_ui && m.options_ui.page) || m.options_page || '';
                    }
                  } catch (_) {}
                  if (page && typeof rawRuntime.getURL === 'function') {
                    const optUrl = rawRuntime.getURL(page.replace(/^\/+/, ''));
                    if (optUrl) doCreate(optUrl);
                  }
                  if (typeof cb === 'function') {
                    Promise.resolve().then(() => cb());
                    return;
                  }
                  return Promise.resolve();
                };
                try {
                  Object.defineProperty(rawRuntime, 'openOptionsPage', {
                    value: wrappedOpenOptions, configurable: true, writable: true
                  });
                } catch (_) {
                  try { rawRuntime.openOptionsPage = wrappedOpenOptions; } catch (_2) {}
                }
                if (rawRuntime.openOptionsPage !== wrappedOpenOptions) {
                  const runtimeProxy = new Proxy(rawRuntime, {
                    get(target, prop) {
                      if (prop === 'openOptionsPage') return wrappedOpenOptions;
                      const v = Reflect.get(target, prop, target);
                      return typeof v === 'function' ? v.bind(target) : v;
                    }
                  });
                  try {
                    Object.defineProperty(ns, 'runtime', { value: runtimeProxy, configurable: true, writable: true });
                  } catch (_) {}
                }
              }

              try { ns.__sxPatched = true; } catch (_) {}
            }

            function tryPatchAll() {
              let patched = false;
              if (typeof chrome !== 'undefined') { patchExtensionAPIs(chrome); patched = true; }
              if (typeof browser !== 'undefined') { patchExtensionAPIs(browser); patched = true; }
              return patched;
            }
            // In CEF + Chromium 156, OnContextCreated runs just before Chromium's
            // ExtensionsRendererClient::DidCreateScriptContext installs window.chrome/window.browser.
            // Hook immediately + microtask + early document MutationObserver so both namespaces are
            // patched BEFORE any <script> or <script type="module"> in popup.html executes!
            if (!tryPatchAll()) {
              if (typeof queueMicrotask === 'function') {
                queueMicrotask(() => { tryPatchAll(); });
              }
              if (typeof MutationObserver !== 'undefined') {
                const earlyMo = new MutationObserver(() => {
                  if (tryPatchAll()) {
                    earlyMo.disconnect();
                  }
                });
                earlyMo.observe(document, { childList: true, subtree: true });
              }
              document.addEventListener('readystatechange', tryPatchAll, { passive: true });
            }

            // Dynamic popup content sizing -> SXExtensionPopupPreferredSizeDidChangeNotification
            let lastW = 0, lastH = 0, prevW = 0, prevH = 0;
            let raf = 0, debounceTimer = 0, resizeCount = 0;
            let observersAttached = false;
            let lastReportTs = 0;
            const MAX_RESIZES = 10;

            function measureAndReport() {
              raf = 0;
              if (isPopout || resizeCount >= MAX_RESIZES) return;
              const docEl = document.documentElement;
              const body = document.body;
              if (!docEl || !body) return;

              // Wait until real UI content has mounted (avoid collapsing Angular/React
              // loading spinners like Bitwarden's `#loading` into a narrow column).
              const hasRealContent =
                ((body.innerText || '').trim().length > 0) ||
                !!document.querySelector('input, button, textarea, select, form, main');
              if (!hasRealContent) return;

              const bStyle = getComputedStyle(body);
              const dStyle = getComputedStyle(docEl);
              const minW = Math.max(
                parseFloat(bStyle.minWidth) || 0,
                parseFloat(dStyle.minWidth) || 0
              );
              let maxRight = 0;
              let maxBottom = 0;
              const inspectEl = (el) => {
                const cs = getComputedStyle(el);
                if (cs.display === 'none' || cs.visibility === 'hidden') return;
                if (cs.position === 'fixed' || cs.position === 'absolute') return;
                const r = el.getBoundingClientRect();
                if (r.height > 0 && r.bottom > maxBottom) maxBottom = r.bottom;
                if (r.width > 0 && r.right > maxRight && r.right <= 600) maxRight = r.right;
                // Custom root elements (e.g. Angular <app-root>) may be display:inline with a
                // sized inner block container (e.g. Bitwarden `.tw-w-[380px]`).
                if ((cs.display === 'inline' || r.width < 40) && el.children && el.children.length > 0) {
                  for (const sub of el.children) {
                    const scs = getComputedStyle(sub);
                    if (scs.display === 'none' || scs.visibility === 'hidden') continue;
                    const sr = sub.getBoundingClientRect();
                    if (sr.height > 0 && sr.bottom > maxBottom) maxBottom = sr.bottom;
                    if (sr.width > 0 && sr.right > maxRight && sr.right <= 600) maxRight = sr.right;
                  }
                }
              };
              for (const child of body.children) {
                inspectEl(child);
              }
              const padRight = parseFloat(bStyle.paddingRight) || 0;
              const padBottom = parseFloat(bStyle.paddingBottom) || 0;
              const minH = Math.max(parseFloat(bStyle.minHeight) || 0, parseFloat(dStyle.minHeight) || 0);
              let w = 0;
              if (body.scrollWidth > window.innerWidth + 2) {
                w = body.scrollWidth;
              } else if (minW >= 200 && minW <= window.innerWidth && body.scrollWidth <= minW + 2) {
                w = minW;
              } else {
                w = Math.max(minW, maxRight > 0 ? (maxRight + padRight) : 0, body.scrollWidth || 0);
              }
              if (w < 40) w = body.scrollWidth || docEl.scrollWidth || 380;
              let h = Math.max(
                minH,
                maxBottom > 40 ? Math.ceil(maxBottom + padBottom) : Math.ceil(Math.max(body.scrollHeight, docEl.scrollHeight))
              );
              if (h < 600 && (dStyle.overflowY === 'hidden' || bStyle.overflowY === 'hidden')) {
                let extraScroll = 0;
                const scrollers = body.querySelectorAll('main, section, div');
                for (let i = 0; i < scrollers.length && i < 60; i++) {
                  const s = scrollers[i];
                  if (s.clientHeight > 80 && s.scrollHeight > s.clientHeight + 6) {
                    const diff = s.scrollHeight - s.clientHeight;
                    if (diff > extraScroll) extraScroll = diff;
                  }
                }
                if (extraScroll > 0) h = Math.min(600, Math.max(h, lastH, h + extraScroll));
              }
              w = Math.max(240, Math.min(600, Math.ceil(w)));
              h = Math.max(120, Math.min(600, Math.ceil(h)));

              // Prevent A <-> B size oscillation loops
              if (Math.abs(w - prevW) <= 4 && Math.abs(h - prevH) <= 4 && resizeCount >= 2) {
                return;
              }
              if (Math.abs(w - lastW) < 4 && Math.abs(h - lastH) < 4) {
                return;
              }
              const now = performance.now();
              if (lastReportTs > 0 && (now - lastReportTs) < 120) {
                if (!debounceTimer) {
                  debounceTimer = setTimeout(() => {
                    debounceTimer = 0;
                    measureAndReport();
                  }, 140);
                }
                return;
              }

              prevW = lastW;
              prevH = lastH;
              lastW = w;
              lastH = h;
              lastReportTs = now;
              resizeCount++;
              reportSize(w, h);
            }
            function scheduleMeasure() {
              if (resizeCount >= MAX_RESIZES || raf || debounceTimer) return;
              debounceTimer = setTimeout(() => {
                debounceTimer = 0;
                if (!raf) raf = requestAnimationFrame(measureAndReport);
              }, 80);
            }
            function attachObservers() {
              tryPatchAll();
              if (observersAttached) return;
              observersAttached = true;
              scheduleMeasure();
              setTimeout(measureAndReport, 120);
              setTimeout(measureAndReport, 350);
              setTimeout(measureAndReport, 750);
              if (typeof MutationObserver !== 'undefined' && document.body) {
                const mo = new MutationObserver(scheduleMeasure);
                mo.observe(document.body, { childList: true, subtree: true });
              }
            }
            if (document.readyState === 'loading') {
              document.addEventListener('DOMContentLoaded', attachObservers, { once: true, passive: true });
            } else {
              attachObservers();
            }
            window.addEventListener('load', () => {
              tryPatchAll();
              scheduleMeasure();
            }, { once: true, passive: true });
          })
        )JS";

        if (context->Eval(kPopupBridgeJS, CefString(), 0, popupInstaller, pEx) &&
            popupInstaller && popupInstaller->IsFunction()) {
          CefRefPtr<CefV8Handler> handler = new SXTelemetryV8Handler(browser, frame);
          CefV8ValueList args;
          args.push_back(CefV8Value::CreateString(pit->second.activeUrl));
          args.push_back(CefV8Value::CreateString(pit->second.activeTitle));
          args.push_back(CefV8Value::CreateInt(pit->second.activeTabId));
          args.push_back(CefV8Value::CreateBool(pit->second.activeLoading));
          args.push_back(CefV8Value::CreateBool(pit->second.isPopout));
          args.push_back(CefV8Value::CreateInt(pit->second.hostWinLeft));
          args.push_back(CefV8Value::CreateInt(pit->second.hostWinTop));
          args.push_back(CefV8Value::CreateInt(pit->second.hostWinWidth));
          args.push_back(CefV8Value::CreateInt(pit->second.hostWinHeight));
          args.push_back(CefV8Value::CreateFunction("extPopupSize", handler));
          args.push_back(CefV8Value::CreateFunction("extTabReload", handler));
          args.push_back(CefV8Value::CreateFunction("extTabCreate", handler));
          args.push_back(CefV8Value::CreateFunction("extWindowCreate", handler));
          args.push_back(CefV8Value::CreateFunction("extWindowClose", handler));
          args.push_back(CefV8Value::CreateBool(pit->second.activeIncognito));
          popupInstaller->ExecuteFunction(nullptr, args);
        }
        context->Exit();
      }
      return;
    }

    // Extension pages opened in regular Safarium tabs (e.g. options.html, dashboard.html, settings):
    // bridge chrome.tabs.create / chrome.windows.* / chrome.runtime.openOptionsPage so calls like
    // `browser.tabs.create({ url })` open a native Safarium tab instead of throwing "No current window".
    const std::string frameURL = frame->GetURL().ToString();
    if (frameURL.rfind("chrome-extension://", 0) == 0) {
      if (context->Enter()) {
        CefRefPtr<CefV8Value> extTabInstaller;
        CefRefPtr<CefV8Exception> extTabEx;
        const char* kExtTabBridgeJS = R"JS(
          (function(currentUrl, currentTabId, doReload, doCreate, doCreateWindow) {
            const selfTabObj = () => ({
              id: currentTabId > 0 ? currentTabId : 1,
              index: 0,
              windowId: 1,
              active: true,
              highlighted: true,
              selected: true,
              pinned: false,
              incognito: false,
              status: 'complete',
              url: window.location.href || currentUrl || 'about:blank',
              pendingUrl: window.location.href || currentUrl || 'about:blank',
              title: document.title || '',
              width: window.innerWidth || 1200,
              height: window.innerHeight || 800
            });
            const makeWinObj = (overrideId, overrideType) => ({
              id: typeof overrideId === 'number' ? overrideId : 1,
              focused: true,
              top: 80,
              left: 120,
              width: window.outerWidth > 200 ? window.outerWidth : 1200,
              height: window.outerHeight > 200 ? window.outerHeight : 800,
              incognito: false,
              type: overrideType || 'normal',
              state: 'normal',
              alwaysOnTop: false,
              tabs: [selfTabObj()]
            });
            const respond = (val, cb) => {
              if (typeof cb === 'function') {
                Promise.resolve().then(() => cb(val));
                return;
              }
              return Promise.resolve(val);
            };
            const resolveExtUrl = (ns, raw) => {
              let u = raw ? String(raw) : '';
              if (u && !/^[a-zA-Z][a-zA-Z0-9+.-]*:/.test(u)) {
                try {
                  if (ns.runtime && typeof ns.runtime.getURL === 'function') {
                    u = ns.runtime.getURL(u.replace(/^\/+/, ''));
                  }
                } catch (_) {}
              }
              return u;
            };

            function patchExtTabAPIs(ns) {
              if (!ns || ns.__sxTabPatched) return;
              if (!ns.tabs) { try { ns.tabs = {}; } catch (_) {} }
              if (ns.tabs) {
                const rawTabs = ns.tabs;
                const origQuery = typeof rawTabs.query === 'function' ? rawTabs.query.bind(rawTabs) : null;
                const origGetCurrent = typeof rawTabs.getCurrent === 'function' ? rawTabs.getCurrent.bind(rawTabs) : null;
                const wrappedCreate = function(props, cb) {
                  const targetUrl = resolveExtUrl(ns, props && props.url);
                  if (targetUrl) doCreate(targetUrl);
                  const created = Object.assign(selfTabObj(), {
                    id: Math.floor(Math.random() * 100000) + 1000,
                    url: targetUrl || 'about:blank',
                    pendingUrl: targetUrl || 'about:blank'
                  });
                  return respond(created, cb);
                };
                const wrappedReload = function(id, props, cb) {
                  doReload();
                  const fn = typeof id === 'function' ? id : (typeof props === 'function' ? props : cb);
                  return respond(undefined, fn);
                };
                const wrappedGetCurrent = function(cb) {
                  if (origGetCurrent) {
                    try {
                      const p = new Promise((resolve) => {
                        try {
                          origGetCurrent((t) => {
                            if ((ns.runtime && ns.runtime.lastError) || !t) return resolve(selfTabObj());
                            resolve(t);
                          });
                        } catch (_) { resolve(selfTabObj()); }
                      });
                      if (typeof cb === 'function') { p.then(cb); return; }
                      return p;
                    } catch (_) {}
                  }
                  return respond(selfTabObj(), cb);
                };
                const wrappedQuery = function(queryInfo, cb) {
                  const q = (queryInfo && typeof queryInfo === 'object') ? queryInfo : {};
                  if (!origQuery) return respond([selfTabObj()], cb);
                  const p = new Promise((resolve) => {
                    try {
                      origQuery(q, (tabs) => {
                        if (ns.runtime && ns.runtime.lastError) {
                          return resolve([selfTabObj()]);
                        }
                        if (Array.isArray(tabs) && tabs.length > 0) {
                          return resolve(tabs);
                        }
                        if (q.active === true || q.currentWindow === true || q.lastFocusedWindow === true || Object.keys(q).length === 0) {
                          return resolve([selfTabObj()]);
                        }
                        resolve([]);
                      });
                    } catch (_) { resolve([selfTabObj()]); }
                  });
                  if (typeof cb === 'function') { p.then(cb); return; }
                  return p;
                };
                const tabOverrides = {
                  create: wrappedCreate,
                  reload: wrappedReload,
                  getCurrent: wrappedGetCurrent,
                  query: wrappedQuery
                };
                let tabsOk = true;
                for (const [k, fn] of Object.entries(tabOverrides)) {
                  try { Object.defineProperty(rawTabs, k, { value: fn, configurable: true, writable: true }); }
                  catch (_) { try { rawTabs[k] = fn; } catch (_2) {} }
                  if (rawTabs[k] !== fn) tabsOk = false;
                }
                if (!tabsOk) {
                  const tabsProxy = new Proxy(rawTabs, {
                    get(target, prop) {
                      if (Object.prototype.hasOwnProperty.call(tabOverrides, prop)) return tabOverrides[prop];
                      const v = Reflect.get(target, prop, target);
                      return typeof v === 'function' ? v.bind(target) : v;
                    }
                  });
                  try { Object.defineProperty(ns, 'tabs', { value: tabsProxy, configurable: true, writable: true }); } catch (_) {}
                }
              }

              if (!ns.windows) { try { ns.windows = {}; } catch (_) {} }
              if (ns.windows) {
                const rawWin = ns.windows;
                const winOverrides = {
                  getCurrent: (info, cb) => respond(makeWinObj(), typeof info === 'function' ? info : cb),
                  getLastFocused: (info, cb) => respond(makeWinObj(1, 'normal'), typeof info === 'function' ? info : cb),
                  get: (id, info, cb) => respond(makeWinObj(typeof id === 'number' ? id : 1), typeof info === 'function' ? info : cb),
                  getAll: (info, cb) => respond([makeWinObj()], typeof info === 'function' ? info : cb),
                  update: (id, info, cb) => respond(makeWinObj(typeof id === 'number' ? id : 1), typeof info === 'function' ? info : cb),
                  create: (data, cb) => {
                    const d = (data && typeof data === 'object') ? data : {};
                    const rawUrl = Array.isArray(d.url) ? d.url[0] : d.url;
                    const u = resolveExtUrl(ns, rawUrl);
                    if (u) doCreateWindow(u, Number(d.width) || 380, Number(d.height) || 630, -1, -1);
                    return respond(makeWinObj(Math.floor(Math.random() * 10000) + 100, d.type || 'normal'), cb);
                  }
                };
                let winOk = true;
                for (const [k, fn] of Object.entries(winOverrides)) {
                  try { Object.defineProperty(rawWin, k, { value: fn, configurable: true, writable: true }); }
                  catch (_) { try { rawWin[k] = fn; } catch (_2) {} }
                  if (rawWin[k] !== fn) winOk = false;
                }
                if (!winOk) {
                  const winProxy = new Proxy(rawWin, {
                    get(target, prop) {
                      if (Object.prototype.hasOwnProperty.call(winOverrides, prop)) return winOverrides[prop];
                      const v = Reflect.get(target, prop, target);
                      return typeof v === 'function' ? v.bind(target) : v;
                    }
                  });
                  try { Object.defineProperty(ns, 'windows', { value: winProxy, configurable: true, writable: true }); } catch (_) {}
                }
              }

              if (ns.runtime) {
                const rawRuntime = ns.runtime;
                const wrappedOpenOptions = function(cb) {
                  let page = '';
                  try {
                    const m = typeof rawRuntime.getManifest === 'function' ? rawRuntime.getManifest() : null;
                    if (m) page = (m.options_ui && m.options_ui.page) || m.options_page || '';
                  } catch (_) {}
                  const optUrl = resolveExtUrl(ns, page);
                  if (optUrl) doCreate(optUrl);
                  return respond(undefined, cb);
                };
                try { Object.defineProperty(rawRuntime, 'openOptionsPage', { value: wrappedOpenOptions, configurable: true, writable: true }); }
                catch (_) { try { rawRuntime.openOptionsPage = wrappedOpenOptions; } catch (_2) {} }
                if (rawRuntime.openOptionsPage !== wrappedOpenOptions) {
                  const rtProxy = new Proxy(rawRuntime, {
                    get(target, prop) {
                      if (prop === 'openOptionsPage') return wrappedOpenOptions;
                      const v = Reflect.get(target, prop, target);
                      return typeof v === 'function' ? v.bind(target) : v;
                    }
                  });
                  try { Object.defineProperty(ns, 'runtime', { value: rtProxy, configurable: true, writable: true }); } catch (_) {}
                }
              }

              try { ns.__sxTabPatched = true; } catch (_) {}
            }

            function tryPatchExtTab() {
              let ok = false;
              if (typeof chrome !== 'undefined') { patchExtTabAPIs(chrome); ok = true; }
              if (typeof browser !== 'undefined') { patchExtTabAPIs(browser); ok = true; }
              return ok;
            }
            if (!tryPatchExtTab()) {
              if (typeof queueMicrotask === 'function') queueMicrotask(tryPatchExtTab);
              if (typeof MutationObserver !== 'undefined') {
                const mo = new MutationObserver(() => {
                  if (tryPatchExtTab()) mo.disconnect();
                });
                mo.observe(document, { childList: true, subtree: true });
              }
              document.addEventListener('readystatechange', tryPatchExtTab, { passive: true });
            }
          })
        )JS";
        if (context->Eval(kExtTabBridgeJS, CefString(), 0, extTabInstaller, extTabEx) &&
            extTabInstaller && extTabInstaller->IsFunction()) {
          CefRefPtr<CefV8Handler> handler = new SXTelemetryV8Handler(browser, frame);
          CefV8ValueList args;
          args.push_back(CefV8Value::CreateString(frameURL));
          args.push_back(CefV8Value::CreateInt(browser->GetIdentifier()));
          args.push_back(CefV8Value::CreateFunction("extTabReload", handler));
          args.push_back(CefV8Value::CreateFunction("extTabCreate", handler));
          args.push_back(CefV8Value::CreateFunction("extWindowCreate", handler));
          extTabInstaller->ExecuteFunction(nullptr, args);
        }
        context->Exit();
      }
    }

    // Install lightweight read-only scroll & visualViewport telemetry (no JS overscroll;
    // all elastic scrolling, momentum overshoot, and pull-to-refresh run natively in AppKit at 120Hz).
    if (!context->Enter()) {
      return;
    }
    CefRefPtr<CefV8Value> installer;
    CefRefPtr<CefV8Exception> exception;
    const char* kInstallerJS = R"JS(
      (function(reportMetrics, _unusedOverscroll, _unusedPullRefresh, cwsAction, spaceScroll, reportFixedHeader, reportPageBg, reportNativeVideo, reportAuthEvent, mediaProxyPort, mediaProxyToken, reportNavReady, initialTopInset, reportNavTraverse, reportDragImageInfo, initialGlassMode, _unusedDeferMedia) {
        // Shared hook so calling `video.requestFullscreen()` directly (even on a `<video>` without `controls`)
        // promotes Safarium's Liquid Glass `.sx-vp-host` wrapper into fullscreen instead of showing Chromium's gray controls.
        let sxEnsureVideoFullscreenHost = null;
        // Fullscreen source rect: report the element's on-screen rect right before the page asks for
        // fullscreen, so the shell zooms from (and back into) the real player, not the whole page area.
        // Only the top frame: an iframe's client rect isn't in the tab's viewport space.
        if (typeof reportNativeVideo === 'function' && window.top === window && typeof Element !== 'undefined' &&
            !window.__sxFsSourceHooked) {
          window.__sxFsSourceHooked = true;
          // Still of the video's current picture (JPEG data URL, <=960 px wide) so the shell's browser-window
          // placeholder shows the frame the user just saw, not a minutes-old page copy. Tainted/DRM video throws
          // or draws black: skipped / harmless.
          let sxStillCanvas = null, sxStillLastTime = -1;
          const sxGrabVideoFrame = function(video, tag) {
            try {
              const iw = video && video.videoWidth, ih = video && video.videoHeight;
              if (!iw || !ih || video.readyState < 2) return;
              if (tag === 'stream' && video.currentTime === sxStillLastTime) return;  // no new picture
              sxStillLastTime = video.currentTime;
              const s = Math.min(1, 960 / iw);  // toDataURL is a sync GPU readback + encode: ~25-70 ms at 4K HDR
              const c = sxStillCanvas || (sxStillCanvas = document.createElement('canvas'));
              const cw = Math.max(1, Math.round(iw * s)), ch = Math.max(1, Math.round(ih * s));
              if (c.width !== cw || c.height !== ch) { c.width = cw; c.height = ch; }
              c.getContext('2d').drawImage(video, 0, 0, cw, ch);
              reportNativeVideo('fullscreen-frame', c.toDataURL('image/jpeg', 0.8), 0, 0, cw, ch, true, false);
            } catch (_) {}
          };
          // Streams stills (~8/s, only new pictures) during the exit, while the shell shows them in place of the live
          // view. Each one blocks this page's main thread ~25-70 ms (4K HDR), so never faster: at ~30/s it starved
          // YouTube's own exit relayout and the stills themselves arrived >1 s late.
          let sxStillVideo = null, sxStillUntil = 0, sxStillTimer = 0;
          const sxStillTick = function() {
            sxStillTimer = 0;
            if (!sxStillVideo || !sxStillVideo.isConnected || performance.now() > sxStillUntil) { sxStillVideo = null; return; }
            sxGrabVideoFrame(sxStillVideo, 'stream');
            sxStillTimer = setTimeout(sxStillTick, 125);
          };
          const sxStartStillStream = function(video, ms) {
            sxStillVideo = video;
            sxStillUntil = performance.now() + ms;
            sxStillLastTime = -1;
            if (sxStillTimer) clearTimeout(sxStillTimer);
            sxStillTick();
          };
          const sxLargestVideo = function(root) {
            const vw = window.innerWidth, vh = window.innerHeight;
            let best = null, bestArea = 0;
            const vids = root.tagName === 'VIDEO' ? [root] : (root.getElementsByTagName ? root.getElementsByTagName('video') : []);
            for (let i = 0; i < vids.length; i++) {
              const r = vids[i].getBoundingClientRect();
              const a = Math.max(0, Math.min(vw, r.right) - Math.max(0, r.left)) * Math.max(0, Math.min(vh, r.bottom) - Math.max(0, r.top));
              if (a > bestArea) { bestArea = a; best = vids[i]; }
            }
            return bestArea > 1600 ? best : null;
          };
          Object.defineProperty(window, '__sxFsFrameGrab', { value: function(ms) {
            const v = sxLargestVideo(document.fullscreenElement || document.webkitFullscreenElement || document.documentElement);
            if (v) sxStartStillStream(v, ms || 2500);
          }, configurable: true });
          // Exit hand-back paint signal: two rAFs after the page is back at its windowed size (rAF only runs while
          // the view is visible and compositing), so the shell can drop its placeholder without a slow surface copy.
          Object.defineProperty(window, '__sxFsNotifyPainted', { value: function(expectW) {
            const t0 = performance.now();
            const check = function() {
              if (performance.now() - t0 > 3000) return;
              if (Math.abs(window.innerWidth - expectW) > 2 || document.fullscreenElement) { setTimeout(check, 16); return; }
              requestAnimationFrame(function() { requestAnimationFrame(function() {
                reportNativeVideo('fullscreen-painted', '', 0, 0, window.innerWidth, window.innerHeight, true, false);
              }); });
            };
            check();
          }, configurable: true });
          // While in the shell's video fullscreen: keep a recent still (~4/s, new pictures only) so the exit can cover
          // the live view at once. YouTube re-lays out its watch page ~1 frame after an exit starts, long before an
          // on-demand still can come back (the page's main thread is busy with that relayout for ~0.3-0.4 s).
          let sxPeriodicTimer = 0;
          Object.defineProperty(window, '__sxFsStillPeriodic', { value: function(on) {
            if (sxPeriodicTimer) { clearInterval(sxPeriodicTimer); sxPeriodicTimer = 0; }
            if (!on) return;
            sxPeriodicTimer = setInterval(function() {
              const fsEl = document.fullscreenElement || document.webkitFullscreenElement;
              if (!fsEl) { clearInterval(sxPeriodicTimer); sxPeriodicTimer = 0; return; }
              if (sxStillVideo) return;  // the exit stream is running
              const v = sxLargestVideo(fsEl);
              if (v) sxGrabVideoFrame(v, 'stream');
            }, 250);
          }, configurable: true });
          Object.defineProperty(window, '__sxFsStillStop', { value: function() {
            sxStillVideo = null;
            if (sxStillTimer) { clearTimeout(sxStillTimer); sxStillTimer = 0; }
          }, configurable: true });
          // Reports the largest visible <video>'s displayed picture rect (object-fit applied) inside the element
          // ('video'), else the element's own rect ('element'); YouTube asks for fullscreen on <html>.
          const sxReportFsSource = function(el) {
            try {
              if (!el || document.fullscreenElement || document.webkitFullscreenElement) return;
              const vw = window.innerWidth, vh = window.innerHeight;
              const best = sxLargestVideo(el);
              let kind = 'element', r = el.getBoundingClientRect();
              let x = r.left, y = r.top, w = r.width, h = r.height;
              if (best) {
                kind = 'video';
                const b = best.getBoundingClientRect();
                x = b.left; y = b.top; w = b.width; h = b.height;
                const iw = best.videoWidth, ih = best.videoHeight, fit = getComputedStyle(best).objectFit;
                if (iw > 0 && ih > 0 && w > 0 && h > 0 && fit !== 'fill') {
                  const s = (fit === 'cover') ? Math.max(w / iw, h / ih) : Math.min(w / iw, h / ih);
                  const cw = iw * s, ch = ih * s;
                  if (fit !== 'cover') { x += (w - cw) / 2; y += (h - ch) / 2; w = cw; h = ch; }
                }
              } else if (el === document.documentElement || el === document.body) {
                return;
              }
              const cx = Math.max(0, x), cy = Math.max(0, y);
              const cw2 = Math.min(vw, x + w) - cx, ch2 = Math.min(vh, y + h) - cy;
              // Small rect message first, then the still: the shell waits (<=80 ms) for both before reparenting.
              if (cw2 > 40 && ch2 > 40) reportNativeVideo('fullscreen-source', kind, cx, cy, cw2, ch2, true, false);
              if (best) { sxStillLastTime = -1; sxGrabVideoFrame(best, 'enter'); }  // one still for the enter prep
            } catch (_) {}
          };
          let origRequestFullscreen = null;
          ['requestFullscreen', 'webkitRequestFullscreen', 'webkitRequestFullScreen'].forEach(function(name) {
            const orig = Element.prototype[name];
            if (typeof orig !== 'function') return;
            if (!origRequestFullscreen) origRequestFullscreen = orig;
            const wrapped = ({ [name](...args) {
              let target = this;
              try {
                if (target && target.tagName === 'VIDEO' && typeof sxEnsureVideoFullscreenHost === 'function') {
                  const host = sxEnsureVideoFullscreenHost(target);
                  if (host && host.isConnected) target = host;
                }
              } catch (_) {}
              sxReportFsSource(target);
              return orig.apply(target, args);
            } })[name];
            try {
              Object.defineProperty(Element.prototype, name, { value: wrapped, writable: true, configurable: true, enumerable: true });
            } catch (_) {}
          });
          if (typeof HTMLVideoElement !== 'undefined' && origRequestFullscreen) {
            ['webkitEnterFullscreen', 'webkitEnterFullScreen'].forEach(function(name) {
              const orig = HTMLVideoElement.prototype[name];
              if (typeof orig !== 'function') return;
              const wrapped = ({ [name](...args) {
                try {
                  if (this && this.tagName === 'VIDEO' && typeof sxEnsureVideoFullscreenHost === 'function') {
                    const host = sxEnsureVideoFullscreenHost(this);
                    if (host && host.isConnected) {
                      sxReportFsSource(host);
                      return origRequestFullscreen.apply(host, []);
                    }
                  }
                } catch (_) {}
                sxReportFsSource(this);
                return orig.apply(this, args);
              } })[name];
              try {
                Object.defineProperty(HTMLVideoElement.prototype, name, { value: wrapped, writable: true, configurable: true, enumerable: true });
              } catch (_) {}
            });
          }
        }
        if (typeof reportDragImageInfo === 'function') {
          window.addEventListener('dragstart', function(ev) {
            try {
              let img = null;
              if (ev && typeof ev.composedPath === 'function') {
                const path = ev.composedPath();
                for (let i = 0; i < path.length; i++) {
                  const node = path[i];
                  if (node && node.tagName === 'IMG') {
                    img = node;
                    break;
                  }
                }
              }
              const t = ev && ev.target;
              if (!img) {
                if (t && t.tagName === 'IMG') {
                  img = t;
                } else if (t && t.querySelector) {
                  img = t.querySelector('img') || (t.shadowRoot ? t.shadowRoot.querySelector('img') : null);
                }
              }
              if (img && img.naturalWidth > 0 && img.naturalHeight > 0) {
                const r = img.getBoundingClientRect();
                const cs = window.getComputedStyle ? window.getComputedStyle(img) : null;
                const fit = (cs && cs.objectFit) ? String(cs.objectFit) : 'fill';
                if (r.width > 0 && r.height > 0) {
                  reportDragImageInfo(img.naturalWidth, img.naturalHeight, r.width, r.height, fit);
                  return;
                }
              }
              reportDragImageInfo(0, 0, 0, 0, '');
            } catch (_) {}
          }, { capture: true, passive: true });
        }
        const onScrollPhase = function() {};
        const settle = function() {};

        // Chromium's PropagateOverscrollBehaviorFromRoot disables macOS compositor ElasticOverscrollController on ALL
        // scrollers whenever documentElement has overscroll-behavior-y: none. Keep root overscroll-behavior-y: none
        // while over the main document (so Safarium's AppKit engine owns root rubber-band & Pull-to-Refresh), and
        // switch documentElement to auto whenever the pointer is over an inner scroller so non-root scrollers get
        // full 120Hz native elastic rubber-banding.
        let rootAllowInnerElasticity = null;
        let sxSuppressRootAttr = 0;
        function syncRootBlinkOverscroll(allowInner) {
          const want = !!allowInner;
          if (rootAllowInnerElasticity === want) return;
          try {
            const root = document.documentElement;
            if (!root) return;
            rootAllowInnerElasticity = want;
            sxSuppressRootAttr++;
            try {
              root.style.setProperty('overscroll-behavior-y', want ? 'auto' : 'none', 'important');
            } finally {
              sxSuppressRootAttr--;
            }
          } catch (_) {}
        }
        function disableRootBlinkOverscroll() {
          rootAllowInnerElasticity = null;
          syncRootBlinkOverscroll(false);
        }
        disableRootBlinkOverscroll();
        if (document.readyState === 'loading') {
          document.addEventListener('DOMContentLoaded', disableRootBlinkOverscroll, { once: true, passive: true });
        }

        // Page under the toolbar (Safari's obscured top inset). Safarium's web view runs behind its translucent
        // toolbar, so the page gets a top inset of the toolbar's height: nothing is hidden at the top, and scrolled
        // content slides under the glass. The band above the page is painted in the colour of whatever sits right
        // below it (the glass blurs it). Fixed/sticky bars pinned near the top, and full-width app chrome placed
        // absolutely on the initial containing block (which ignores the inset), move down by the same amount.
        // The inset comes from native per tab (0 for sign-in popups); __sxSetTopInset(px) updates it.
        const sxTopInset = {
          px: Math.max(0, Math.round(Number(initialTopInset) || 0)),
          glassMode: !!initialGlassMode,
          lastScrollAt: -1e9,
          noteScroll: function() { this.lastScrollAt = performance.now(); },
          isScrolling: function() { return (performance.now() - this.lastScrollAt) < 100; },
          setFixedEdgeColor: null, onInsetChanged: null, onShiftedChanged: null, fixedBars: new Set()
        };
        // Viewport-rooted IntersectionObservers: the visible viewport starts at the toolbar line, not at y=0
        // (that band is the inset under the glass). Sites decide "header is stuck" or "section in view" with
        // observers against the viewport top -- apple.com's local nav only turns on its frosted background
        // when its observer (rootMargin -navHeight) stops intersecting, which never happened with the nav
        // re-pinned at top:inset, so page text showed through it. Moving the implicit root's top edge down by
        // the inset restores those semantics. A Proxy keeps name/length/prototype and [native code] intact.
        (function adjustViewportIntersectionObservers() {
          const NativeIO = window.IntersectionObserver;
          if (typeof NativeIO !== 'function' || typeof Proxy !== 'function') return;
          const KEYS = ['root', 'rootMargin', 'threshold', 'scrollMargin', 'trackVisibility', 'delay'];
          function adjusted(opts) {
            const h = sxTopInset.px;
            if (h <= 0 || window.top !== window) return null;
            const src = (opts && typeof opts === 'object') ? opts : {};
            const root = src.root;
            if (root !== undefined && root !== null && root !== document) return null;
            const parts = String(src.rootMargin === undefined ? '0px' : src.rootMargin).trim().split(/\s+/);
            if (parts.length < 1 || parts.length > 4 || parts[0] === '') return null;
            const m = /^(-?\d*\.?\d+)(px|%)?$/.exec(parts[0]);
            if (!m || (!m[2] && parseFloat(m[1]) !== 0)) return null;
            const topPx = m[2] === '%' ? parseFloat(m[1]) * (window.innerHeight || 0) / 100 : parseFloat(m[1]);
            const right = parts[1] || parts[0];
            const bottom = parts[2] || parts[0];
            const left = parts[3] || right;
            const out = {};
            for (const k of KEYS) { if (src[k] !== undefined) out[k] = src[k]; }
            out.rootMargin = (topPx - h) + 'px ' + right + ' ' + bottom + ' ' + left;
            return out;
          }
          const proxy = new Proxy(NativeIO, {
            construct(target, args, newTarget) {
              const nt = newTarget === proxy ? target : newTarget;
              let next = null;
              try { next = adjusted(args[1]); } catch (_) { next = null; }
              if (next) {
                try { return Reflect.construct(target, [args[0], next], nt); } catch (_) {}
              }
              return Reflect.construct(target, args, nt);
            }
          });
          try {
            Object.defineProperty(NativeIO.prototype, 'constructor', {
              value: proxy, writable: true, enumerable: false, configurable: true
            });
            Object.defineProperty(window, 'IntersectionObserver', {
              value: proxy, writable: true, enumerable: false, configurable: true
            });
          } catch (_) {}
        })();

        (function installUnderToolbarInset() {
          const MAX_SHIFTED_TOP = 160;          // bars pinned lower than this (dialogs, toasts) are left alone
          const PROBE_XS = [0.02, 0.08, 0.16, 0.35, 0.5, 0.65, 0.84, 0.92, 0.98];
          const SCROLL_PROBE_XS = [0.2, 0.5, 0.8];
          let sheet = null;
          let styleEl = null;
          let shelfEl = null;
          let lastSheetText = null;
          let edgeColor = 'transparent';
          let fixedEdgeColor = null;
          const shifted = new Map();            // element -> { base, pos, inline, prio, selfMaxH, clamped }
          // Hosts whose ::before/::after is a fixed layer at the top of the viewport (header backgrounds drawn as
          // a pseudo-element, e.g. a store header's `#hdr::before { position: fixed; top: 0; height: 72px }`). A pseudo
          // cannot take an inline `top`, so the host gets a `data-sx-pshift` token and the sheet translates that
          // pseudo down by the inset. Without this the bar's content moved below the toolbar while its background
          // stayed under it, and the page scrolled visibly through a "transparent" header.
          const pseudoShifted = new Map();      // host element -> 'b' | 'a' | 'b a'
          const dirtyShifted = new Set();
          const watchedUnshifted = new Set();   // previously-shifted elements that switched to relative/static
          const watchedAttrNodes = new WeakSet();
          let selfMutating = 0;
          let observer = null;
          let rootAttrObserver = null;
          let shiftedAttrObserver = null;
          // Observe childList only across subtrees (never attributes:true on whole subtree, which forces
          // Blink to allocate MutationRecords for every class/style change on every DOM element).
          // Shifted elements + ancestors are watched directly by shiftedAttrObserver, and html/body
          // attributes are watched directly without subtree by rootAttrObserver.
          const OBSERVE_OPTS = { childList: true, subtree: true };
          const observedRoots = new WeakSet();
          // Mutations inside a shadow root never reach the document observer; watch each root the probe enters.
          function observeRoot(root) {
            if (!observer || observedRoots.has(root)) return;
            observedRoots.add(root);
            try { observer.observe(root, OBSERVE_OPTS); } catch (_) {}
          }

          function rememberUnshifted(el) {
            if (!el || !el.isConnected) return;
            watchedUnshifted.add(el);
            if (watchedUnshifted.size > 24) {
              const first = watchedUnshifted.values().next().value;
              if (first) watchedUnshifted.delete(first);
            }
          }

          // Watch all attributes (no subtree) directly on a shifted element and its close ancestors so
          // framework state attributes like YouTube's `ytd-feed-filter-chip-bar-renderer[not-sticky]`
          // unshift/reshift in the same frame's microtask before Chromium paints.
          function watchElementChain(el) {
            if (!shiftedAttrObserver || !el) return;
            for (let p = el, hop = 0; p && p !== document.body && p !== document.documentElement && hop < 5;
                 p = p.parentElement || (p.parentNode && p.parentNode.host) || null, hop++) {
              if (watchedAttrNodes.has(p)) continue;
              watchedAttrNodes.add(p);
              try { shiftedAttrObserver.observe(p, { attributes: true }); } catch (_) {}
            }
          }

          sxTopInset.setFixedEdgeColor = function(rgb) {
            const next = (rgb && rgb.length >= 3)
              ? ('rgb(' + Math.round(rgb[0]) + ', ' + Math.round(rgb[1]) + ', ' + Math.round(rgb[2]) + ')')
              : null;
            if (next !== fixedEdgeColor) {
              fixedEdgeColor = next;
              // In Liquid Glass mode, ToolbarGlassView draws the clear-glass -> opaque fixed bar gradient
              // natively; never paint an opaque DOM shelf behind the glass or invalidate page stylesheets.
              if (!sxTopInset.glassMode) {
                writeSheet();
              }
            }
          };

          window.__sxSetGlassMode = function(on) {
            const next = !!on;
            if (next === sxTopInset.glassMode) return;
            sxTopInset.glassMode = next;
            writeSheet();
          };

          function isFullscreenActive() {
            return !!(document.fullscreenElement || document.webkitFullscreenElement);
          }

          function css() {
            const obRule = '[data-sx-oby]{overscroll-behavior-y:contain !important;}' +
                           '[data-sx-obx]{overscroll-behavior-x:contain !important;}';
            const h = sxTopInset.px;
            if (h <= 0 || isFullscreenActive()) {
              return '@media screen{' + obRule + '[data-sx-fixed-shelf]{display:none !important;}}';
            }
            const showShelf = !sxTopInset.glassMode && !!fixedEdgeColor;
            const shelfRule = showShelf
              ? ('[data-sx-fixed-shelf]{display:block !important;position:fixed !important;top:0 !important;' +
                 'left:0 !important;right:0 !important;height:' + h + 'px !important;background:' + fixedEdgeColor +
                 ' !important;pointer-events:none !important;z-index:2147483645 !important;margin:0 !important;padding:0 !important;border:0 !important;}')
              : '[data-sx-fixed-shelf]{display:none !important;}';
            const pseudoRule = '[data-sx-pshift~="b"]::before{translate:0 ' + h + 'px !important;}' +
                               '[data-sx-pshift~="a"]::after{translate:0 ' + h + 'px !important;}';
            return '@media screen{' + obRule + pseudoRule +
                   'html{border-top:' + h + 'px solid ' + edgeColor + ' !important;' +
                   'scroll-padding-top:' + h + 'px !important;box-sizing:border-box !important;' +
                   'scrollbar-width:none !important;}' +
                   shelfRule + '}';
          }
          // Both an adopted sheet (works before <html> exists) and a <style> under <html> (survives pages that
          // reassign document.adoptedStyleSheets). Never call sheet.replaceSync when text is unchanged: replacing
          // an adopted stylesheet invalidates style across the entire document and every shadow root.
          function writeSheet() {
            const text = css();
            if (text !== lastSheetText) {
              lastSheetText = text;
              try {
                if (!sheet) sheet = new CSSStyleSheet();
                sheet.replaceSync(text);
              } catch (_) {}
            }
            try {
              if (sheet) {
                const list = document.adoptedStyleSheets || [];
                if (list.indexOf(sheet) === -1) document.adoptedStyleSheets = list.concat([sheet]);
              }
            } catch (_) {}
            try {
              const root = document.documentElement;
              if (root) {
                if (!styleEl) { styleEl = document.createElement('style'); styleEl.setAttribute('data-sx-inset', ''); }
                if (styleEl.textContent !== text) styleEl.textContent = text;
                if (styleEl.parentNode !== root) root.appendChild(styleEl);
                if (!sxTopInset.glassMode && fixedEdgeColor && sxTopInset.px > 0 && !isFullscreenActive()) {
                  if (!shelfEl) {
                    shelfEl = document.createElement('div');
                    shelfEl.setAttribute('data-sx-fixed-shelf', '');
                    shelfEl.setAttribute('aria-hidden', 'true');
                  }
                  if (shelfEl.parentNode !== root) root.appendChild(shelfEl);
                } else if (shelfEl && shelfEl.parentNode) {
                  shelfEl.parentNode.removeChild(shelfEl);
                }
              }
            } catch (_) {}
          }

          function pxTop(cs) {
            const t = cs.top;
            if (!t || !/px$/.test(t)) return null;
            const v = parseFloat(t);
            return isFinite(v) ? v : null;
          }

          // Our own writes must never animate (a page's `transition: all` would slide the bar down).
          function writeTop(el, value, prio) {
            selfMutating++;
            try {
              const prevTransition = el.style.getPropertyValue('transition');
              const prevTransitionPrio = el.style.getPropertyPriority('transition');
              let needsSuppress = false;
              if (el.isConnected) {
                if (prevTransition && prevTransition !== 'none') {
                  needsSuppress = true;
                } else {
                  try {
                    const td = window.getComputedStyle(el).transitionDuration;
                    needsSuppress = !!(td && td !== '0s' && td !== '0ms');
                  } catch (_) {}
                }
              }
              if (needsSuppress) el.style.setProperty('transition', 'none', 'important');
              if (value) el.style.setProperty('top', value, prio || ''); else el.style.removeProperty('top');
              if (needsSuppress) {
                void el.offsetTop;
                if (prevTransition) el.style.setProperty('transition', prevTransition, prevTransitionPrio);
                else el.style.removeProperty('transition');
              }
            } finally {
              selfMutating--;
            }
          }

          function encodeShiftMeta(base, applied, prio, inline) {
            return String(base) + '|' + String(applied) + '|' + (prio || '') + '|' + (inline || '');
          }

          function decodeShiftMeta(raw) {
            if (!raw) return null;
            const p1 = raw.indexOf('|');
            if (p1 < 0) return null;
            const p2 = raw.indexOf('|', p1 + 1);
            if (p2 < 0) return null;
            const p3 = raw.indexOf('|', p2 + 1);
            if (p3 < 0) return null;
            const base = parseFloat(raw.slice(0, p1));
            const applied = parseFloat(raw.slice(p1 + 1, p2));
            if (!isFinite(base) || !isFinite(applied)) return null;
            return { base: base, applied: applied, prio: raw.slice(p2 + 1, p3), inline: raw.slice(p3 + 1) };
          }

          function onInitialContainingBlock(el) {
            for (let p = el.parentElement || (el.parentNode && el.parentNode.host) || null; p;
                 p = p.parentElement || (p.parentNode && p.parentNode.host) || null) {
              const cs = window.getComputedStyle(p);
              if (cs.position !== 'static' || cs.transform !== 'none' || cs.filter !== 'none' ||
                  cs.contain === 'paint' || cs.contain === 'strict' || cs.contain === 'content') return false;
            }
            return true;
          }

          // For `position: fixed`, only transform/filter/perspective/contain(layout|paint|strict|content)
          // or backdrop-filter create a local containing block instead of the viewport.
          function onFixedContainingBlock(el) {
            for (let p = el.parentElement || (el.parentNode && el.parentNode.host) || null;
                 p && p !== document.documentElement;
                 p = p.parentElement || (p.parentNode && p.parentNode.host) || null) {
              const cs = window.getComputedStyle(p);
              if (cs.transform !== 'none' || cs.filter !== 'none' || cs.perspective !== 'none' ||
                  cs.backdropFilter !== 'none' ||
                  cs.contain === 'layout' || cs.contain === 'paint' ||
                  cs.contain === 'strict' || cs.contain === 'content') {
                return false;
              }
            }
            return true;
          }

          function hasAutoTop(el) {
            try {
              if (el.computedStyleMap) {
                const topVal = el.computedStyleMap().get('top');
                if (topVal && String(topVal) === 'auto') return true;
              }
            } catch (_) {}
            return false;
          }

          // A sticky element sticks to its nearest scroll container. Only one that sticks to the viewport, or to an
          // inner scroller whose natural document-space top sits under the toolbar, needs the inset. ChatGPT's
          // `#page-header` sticks inside the thread scroller, which already starts below `html { border-top }`:
          // even if the document temporarily scrolls by a few pixels, shifting `#page-header` by `+h` drops it
          // directly over scrolled conversation text.
          function stickyNeedsInset(el) {
            const h = sxTopInset.px;
            const sy = window.scrollY || 0;
            for (let n = el.assignedSlot || el.parentElement || (el.parentNode && el.parentNode.host) || null, hop = 0;
                 n && n !== document.body && n !== document.documentElement && hop < 48;
                 n = n.assignedSlot || n.parentElement || (n.parentNode && n.parentNode.host) || null, hop++) {
              let ncs;
              try { ncs = window.getComputedStyle(n); } catch (_) { return true; }
              const ox = ncs.overflowX, oy = ncs.overflowY;
              if ((ox === 'visible' || ox === 'clip') && (oy === 'visible' || oy === 'clip')) continue;
              const top = n.getBoundingClientRect().top + (parseFloat(ncs.borderTopWidth) || 0);
              const docTop = top + sy;
              if (docTop >= h - 1) return false;
              return top >= -1 && top < h - 1;
            }
            return true;
          }

          function hasPositionAnchor(cs) {
            return !!(cs.positionAnchor && cs.positionAnchor !== 'none' && cs.positionAnchor !== 'normal');
          }

          // True when the element's own transform or a non-viewport containing block (not our inline top) put it
          // at least 1px past its authored top and at/below the toolbar. `isShifted`: rect includes our offset.
          function selfPlacedBelowToolbar(el, cs, base, isShifted) {
            const h = sxTopInset.px;
            const u = el.getBoundingClientRect().top - (isShifted ? h : 0);
            if (u < h - 1 || u - base <= 1) return false;
            return cs.transform !== 'none' || (cs.position === 'fixed' && !onFixedContainingBlock(el));
          }

          function qualifies(el, cs) {
            const pos = cs.position;
            if (pos !== 'fixed' && pos !== 'sticky' && pos !== 'absolute') return null;
            // Anchor-positioned and top-layer popover overlays (including extension autofill menus like Bitwarden)
            // compute placement directly from their anchor's getBoundingClientRect() which already includes the inset.
            if (hasPositionAnchor(cs)) return null;
            if (el.hasAttribute && el.hasAttribute('popover')) return null;
            if (pos === 'fixed' && el.tagName && el.tagName.indexOf('-') > 0 && !el.shadowRoot &&
                (parseInt(cs.zIndex, 10) || 0) >= 2000000000) return null;
            // A fixed/absolute/sticky element with authored `top: auto` already inherits its static flow position
            // below `html { border-top }`; `getComputedStyle(el).top` resolves that static offset to px, so shifting
            // it would double-offset elements like Reddit's `#flex-left-nav-container`.
            if (hasAutoTop(el)) return null;
            const top = pxTop(cs);
            if (top === null || top < -1 || top > MAX_SHIFTED_TOP) return null;
            if (pos === 'sticky' && !stickyNeedsInset(el)) return null;
            const r = el.getBoundingClientRect();
            if (r.width < 1 || r.height < 1) return null;
            // Elements a transform (Floating UI / Radix poppers) or a local containing block (an already-shifted
            // `contain: layout` portal) already placed below the toolbar must not be shifted a second time. Plain
            // fixed bars whose authored top is merely >= the inset (YouTube's chips bar at top: 56px under the
            // masthead) still shift with the bars above them.
            if (selfPlacedBelowToolbar(el, cs, top, false)) return null;
            if (pos === 'absolute') {
              // Only full-width app chrome: tooltips/menus placed from getBoundingClientRect already include it.
              if (r.width < (window.innerWidth || 1) * 0.6 || !onInitialContainingBlock(el)) return null;
            }
            return top;
          }

          // A fixed ::before/::after drawn under the toolbar. `top` must be authored (an auto top resolves to its
          // static position, which html's border-top already keeps below the toolbar, so it is never < inset), the
          // host must not give it a local containing block, and it must not use `translate` itself.
          function pseudoQualifies(el, which, ours) {
            let pcs;
            try { pcs = window.getComputedStyle(el, which); } catch (_) { return false; }
            if (!pcs || pcs.content === 'none' || pcs.content === 'normal' || pcs.display === 'none') return false;
            if (pcs.position !== 'fixed') return false;
            if (!ours && pcs.translate && pcs.translate !== 'none') return false;
            const top = pxTop(pcs);
            if (top === null || top < -1 || top >= sxTopInset.px - 1) return false;
            if ((parseFloat(pcs.height) || 0) < 1 || (parseFloat(pcs.width) || 0) < 1) return false;
            let hcs;
            try { hcs = window.getComputedStyle(el); } catch (_) { return false; }
            if (hcs.transform !== 'none' || hcs.filter !== 'none' || hcs.perspective !== 'none' ||
                hcs.backdropFilter !== 'none' || hcs.contain === 'layout' || hcs.contain === 'paint' ||
                hcs.contain === 'strict' || hcs.contain === 'content') return false;
            return onFixedContainingBlock(el);
          }

          function writePseudoToken(el, token) {
            selfMutating++;
            try {
              if (token) el.setAttribute('data-sx-pshift', token); else el.removeAttribute('data-sx-pshift');
            } catch (_) {} finally { selfMutating--; }
          }

          function updatePseudoShift(el) {
            if (!el || el === document.documentElement || !el.getAttribute) return;
            const cur = pseudoShifted.get(el) || '';
            if (!el.isConnected) {
              if (cur) { pseudoShifted.delete(el); writePseudoToken(el, null); }
              return;
            }
            const parts = [];
            if (pseudoQualifies(el, '::before', cur.indexOf('b') >= 0)) parts.push('b');
            if (pseudoQualifies(el, '::after', cur.indexOf('a') >= 0)) parts.push('a');
            const next = parts.join(' ');
            if (next === cur) return;
            if (next) { pseudoShifted.set(el, next); watchElementChain(el); } else pseudoShifted.delete(el);
            writePseudoToken(el, next || null);
          }

          function reconcilePseudoShifted() {
            for (const el of Array.from(pseudoShifted.keys())) updatePseudoShift(el);
          }

          function shift(el) {
            if (el !== document.body) updatePseudoShift(el);
            if (shifted.has(el) || el === document.documentElement || el === document.body) return;
            let cs;
            try { cs = window.getComputedStyle(el); } catch (_) { return; }
            let baseTop = null;
            let origInline = el.style.getPropertyValue('top');
            let origPrio = el.style.getPropertyPriority('top');
            // Guard against cloned or re-attached nodes that already carry our shifted inline `top`:
            // recover the original base/inline instead of adding sxTopInset.px a second time.
            const meta = decodeShiftMeta(el.getAttribute && el.getAttribute('data-sx-shifted-top'));
            if (meta) {
              const curNum = parseFloat(origInline);
              if (origPrio === 'important' && isFinite(curNum) && Math.abs(curNum - meta.applied) < 0.15) {
                const pos = cs.position;
                if ((pos !== 'fixed' && pos !== 'sticky' && pos !== 'absolute') ||
                    (pos === 'absolute' && !onInitialContainingBlock(el))) {
                  writeTop(el, meta.inline, meta.prio);
                  selfMutating++;
                  try { el.removeAttribute('data-sx-shifted-top'); } catch (_) {} finally { selfMutating--; }
                  return;
                }
                baseTop = meta.base;
                origInline = meta.inline;
                origPrio = meta.prio;
              } else {
                selfMutating++;
                try { el.removeAttribute('data-sx-shifted-top'); } catch (_) {} finally { selfMutating--; }
              }
            }
            if (baseTop === null) {
              baseTop = qualifies(el, cs);
              if (baseTop === null) return;
            }
            const vh = window.innerHeight || 1;
            const preRect = el.getBoundingClientRect();
            const wasViewportHeightFixed = (cs.position === 'fixed' &&
                                            preRect.bottom >= vh - 2 && preRect.height >= vh * 0.5);
            const appliedTop = baseTop + sxTopInset.px;
            const rec = { base: baseTop, pos: cs.position, inline: origInline, prio: origPrio,
                          selfMaxH: null, clamped: null };
            shifted.set(el, rec);
            watchedUnshifted.delete(el);
            watchElementChain(el);
            writeTop(el, appliedTop + 'px', 'important');
            selfMutating++;
            try { el.setAttribute('data-sx-shifted-top', encodeShiftMeta(baseTop, appliedTop, origPrio, origInline)); } catch (_) {} finally { selfMutating--; }
            if (wasViewportHeightFixed && el.getBoundingClientRect().bottom > vh + 1) {
              // Fixed 100vh/100dvh modals, <dialog> top-layer sheets, and full-height drawers lack bottom:0, so
              // shifting top down by the toolbar inset would push their bottom controls off-screen.
              rec.selfMaxH = { value: el.style.getPropertyValue('max-height'),
                               prio: el.style.getPropertyPriority('max-height') };
              el.style.setProperty('max-height', 'calc(100dvh - ' + appliedTop + 'px)', 'important');
            }
            if (cs.position === 'fixed') {
              clampViewportTallChildren(el, rec, baseTop);
            }
          }

          // A full-viewport fixed overlay or fixed sidebar (top 0, inset 0) shrinks once its top moves below the
          // toolbar, but descendants inside it sized to `100vh`/`100dvh` (e.g. ChatGPT's `#ds-sidebar > div` or
          // Reddit's lightbox `.dialog-panel`) still evaluate to the full window height and clip their bottom footer
          // off-screen. Only ever run on `position: fixed` viewport-bounded containers (NEVER `position: absolute`
          // document roots like YouTube's `<ytd-app>`) and only clamp true `100vh`/`100dvh` boxes (never taller
          // scrolling feeds); restored on `unshift`.
          function clampViewportTallChildren(el, rec, top) {
            if (top > 1 || rec.pos !== 'fixed') return;
            const h = sxTopInset.px;
            const vh = window.innerHeight || 1;
            const er = el.getBoundingClientRect();
            if (er.height > vh + 2) return;
            const capExpr = 'calc(100dvh - ' + h + 'px)';
            let queue = [];
            try {
              if (el.shadowRoot) {
                for (let i = 0; i < el.shadowRoot.children.length && i < 24; i++) queue.push(el.shadowRoot.children[i]);
              }
              for (let i = 0; i < el.children.length && i < 24; i++) queue.push(el.children[i]);
            } catch (_) { return; }
            let visited = 0;
            for (let depth = 0; depth < 5 && queue.length && visited < 80; depth++) {
              const next = [];
              for (let i = 0; i < queue.length && visited < 80; i++) {
                const kid = queue[i];
                visited++;
                if (!kid || kid.nodeType !== 1) continue;
                let kcs;
                try { kcs = window.getComputedStyle(kid); } catch (_) { continue; }
                if (kcs.display === 'none' || kcs.position === 'fixed') continue;
                if (kcs.display === 'contents') {
                  for (let j = 0; j < kid.children.length && j < 16; j++) next.push(kid.children[j]);
                  continue;
                }
                const kr = kid.getBoundingClientRect();
                if (kcs.position === 'absolute') {
                  // Full-height inset-0 absolute wrappers (like ChatGPT `#ds-sidebar`) host 100dvh inner flex columns.
                  if (kr.height >= vh - h - 4 && kr.height <= vh + 4 && kr.top <= h + 4) {
                    for (let j = 0; j < kid.children.length && j < 16; j++) next.push(kid.children[j]);
                  }
                  continue;
                }
                if (kr.height >= vh - 2 && kr.height <= vh + 4 && kr.bottom > vh + 1) {
                  if (!rec.clamped || !rec.clamped.some(function(c) { return c.el === kid; })) {
                    if (!rec.clamped) rec.clamped = [];
                    const isExactVh = Math.abs(kr.height - vh) <= 2;
                    rec.clamped.push({
                      el: kid,
                      value: kid.style.getPropertyValue('max-height'),
                      prio: kid.style.getPropertyPriority('max-height'),
                      hVal: isExactVh ? kid.style.getPropertyValue('height') : null,
                      hPrio: isExactVh ? kid.style.getPropertyPriority('height') : null
                    });
                    selfMutating++;
                    try {
                      kid.style.setProperty('max-height', capExpr, 'important');
                      if (isExactVh) kid.style.setProperty('height', capExpr, 'important');
                    } catch (_) {} finally { selfMutating--; }
                  }
                  for (let j = 0; j < kid.children.length && j < 16; j++) next.push(kid.children[j]);
                } else if (kr.height >= vh - h - 4 && kr.height <= vh + 4 && kr.top <= h + 4) {
                  for (let j = 0; j < kid.children.length && j < 16; j++) next.push(kid.children[j]);
                }
              }
              queue = next;
            }
          }

          function unshift(el) {
            const rec = shifted.get(el);
            if (!rec) return;
            shifted.delete(el);
            dirtyShifted.delete(el);
            // Restore inline styles even when `!el.isConnected`: SPA routers (Reddit Shreddit, Vue KeepAlive,
            // Turbo) cache detached DOM trees in memory and re-attach them on Back/Forward. Leaving our shifted
            // `top: Npx !important` on a detached node caused `shift()` to add `sxTopInset.px` a second time.
            selfMutating++;
            try {
              writeTop(el, rec.inline, rec.prio);
              if (el.removeAttribute) el.removeAttribute('data-sx-shifted-top');
              if (rec.selfMaxH) {
                if (rec.selfMaxH.value) el.style.setProperty('max-height', rec.selfMaxH.value, rec.selfMaxH.prio);
                else el.style.removeProperty('max-height');
              }
            } catch (_) {} finally { selfMutating--; }
            if (rec.clamped) {
              selfMutating++;
              try {
                for (const c of rec.clamped) {
                  if (!c.el) continue;
                  try {
                    if (c.value) c.el.style.setProperty('max-height', c.value, c.prio); else c.el.style.removeProperty('max-height');
                    if (c.hVal !== null && c.hVal !== undefined) {
                      if (c.hVal) c.el.style.setProperty('height', c.hVal, c.hPrio || '');
                      else c.el.style.removeProperty('height');
                    }
                  } catch (_) {}
                }
              } finally { selfMutating--; }
            }
          }

          function matchesOurShift(el, rec) {
            const expectedNum = rec.base + sxTopInset.px;
            const cur = el.style.getPropertyValue('top');
            const curNum = parseFloat(cur);
            return (el.style.getPropertyPriority('top') === 'important' &&
                    isFinite(curNum) && Math.abs(curNum - expectedNum) < 0.15);
          }

          // Re-read a shifted element from the page's own styles (its class/attribute/style changed).
          function refresh(el) {
            const rec = shifted.get(el);
            if (!rec) return;
            if (!matchesOurShift(el, rec)) {
              rec.inline = el.style.getPropertyValue('top');  // the page wrote its own inline top: keep it as the base
              rec.prio = el.style.getPropertyPriority('top');
            }
            unshift(el);
            shift(el);
            if (!shifted.has(el) && el.isConnected) {
              rememberUnshifted(el);
            }
          }

          // Lightweight validation of already-shifted and recently-unshifted elements so elements switching
          // between fixed/sticky and relative/static (e.g. YouTube `#chips-wrapper` toggling `[not-sticky]`
          // at scrollY = 0) never keep a stale `top: Npx !important` offset.
          function reconcileShifted(allowClampChildren) {
            reconcilePseudoShifted();
            for (const [el, rec] of Array.from(shifted.entries())) {
              if (!el.isConnected) { unshift(el); continue; }
              let cs;
              try { cs = window.getComputedStyle(el); } catch (_) { continue; }
              const pos = cs.position;
              if ((pos !== 'fixed' && pos !== 'sticky' && pos !== 'absolute') ||
                  hasPositionAnchor(cs) ||
                  (pos === 'absolute' && !onInitialContainingBlock(el)) ||
                  (pos === 'sticky' && !stickyNeedsInset(el)) ||
                  selfPlacedBelowToolbar(el, cs, rec.base, true)) {
                unshift(el);
                rememberUnshifted(el);
                continue;
              }
              if (pos !== rec.pos || !matchesOurShift(el, rec)) {
                refresh(el);
                continue;
              }
              if (allowClampChildren && rec.pos === 'fixed' && rec.base <= 1) {
                clampViewportTallChildren(el, rec, rec.base);
              }
            }
            for (const el of Array.from(watchedUnshifted)) {
              if (!el.isConnected) { watchedUnshifted.delete(el); continue; }
              if (shifted.has(el)) { watchedUnshifted.delete(el); continue; }
              let cs;
              try { cs = window.getComputedStyle(el); } catch (_) { continue; }
              if (qualifies(el, cs) !== null) {
                watchedUnshifted.delete(el);
                shift(el);
              }
            }
          }

          function parseRgba(bg) {
            if (!bg || bg === 'transparent') return null;
            const m = bg.match(/rgba?\(([^)]+)\)/);
            if (!m) return null;
            const parts = m[1].split(/[\s,\/]+/).filter(Boolean);
            if (parts.length < 3) return null;
            const r = parseFloat(parts[0]), g = parseFloat(parts[1]), b = parseFloat(parts[2]);
            const a = parts.length > 3 ? parseFloat(parts[3]) : 1;
            if (!isFinite(r) || !isFinite(g) || !isFinite(b) || !isFinite(a) || a <= 0.005) return null;
            return [r, g, b, Math.min(1, Math.max(0, a))];
          }

          function updateEdgeColor() {
            let c = null;
            try {
              const vw = window.innerWidth || 1;
              const stack = document.elementsFromPoint(vw * 0.5, sxTopInset.px + 2) || [];
              let accR = 0, accG = 0, accB = 0, remA = 1.0;
              const candidates = [];
              for (let i = 0; i < stack.length && i < 16; i++) {
                const el = stack[i];
                if (!el || el === document.documentElement || el === shelfEl) continue;
                candidates.push(el);
              }
              if (document.body && candidates.indexOf(document.body) === -1) candidates.push(document.body);
              if (document.documentElement) candidates.push(document.documentElement);

              for (let i = 0; i < candidates.length && remA > 0.015; i++) {
                const el = candidates[i];
                const elCS = window.getComputedStyle(el);
                if (elCS.visibility === 'hidden' || parseFloat(elCS.opacity) <= 0.01) continue;
                const isRoot = (el === document.body || el === document.documentElement);
                if (!isRoot) {
                  // Only let full-width, non-transformed, solid-colored wrappers color `html { border-top }`.
                  // Centered navbars/cards (e.g. `.topnav` animating into place) must not paint a full-width
                  // solid bar over a gradient/canvas background.
                  if (elCS.transform !== 'none' || (elCS.backgroundImage && elCS.backgroundImage !== 'none')) continue;
                  const er = el.getBoundingClientRect();
                  if (er.left > 2 || er.right < vw - 2) continue;
                } else if (remA > 0.99 && elCS.backgroundImage && elCS.backgroundImage !== 'none') {
                  // Root/body canvas gradient or image paints cleanly through `border-top: solid transparent`.
                  accR = 0; accG = 0; accB = 0; remA = 1.0;
                  break;
                }
                const rgba = parseRgba(elCS.backgroundColor);
                if (!rgba) continue;
                const effA = remA * rgba[3];
                accR += rgba[0] * effA;
                accG += rgba[1] * effA;
                accB += rgba[2] * effA;
                remA *= (1.0 - rgba[3]);
              }
              if (remA < 0.995) {
                if (remA > 0.001) {
                  const rootCS = document.documentElement ? window.getComputedStyle(document.documentElement) : null;
                  const prefersDark = window.matchMedia && window.matchMedia('(prefers-color-scheme: dark)').matches;
                  const scheme = (rootCS && rootCS.colorScheme) || '';
                  const darkCanvas = prefersDark && scheme.indexOf('dark') !== -1;
                  const baseVal = darkCanvas ? 28 : 255;
                  accR += baseVal * remA;
                  accG += baseVal * remA;
                  accB += (darkCanvas ? 30 : 255) * remA;
                }
                c = 'rgb(' + Math.round(accR) + ', ' + Math.round(accG) + ', ' + Math.round(accB) + ')';
              }
            } catch (_) {}
            c = c || 'transparent';
            if (c !== edgeColor) { edgeColor = c; writeSheet(); }
          }

          // Viewport-tall app shells (ChatGPT: `body`/`#web-mobile-root`/`div` { height: 100svh/100dvh },
          // the document never scrolls in Chrome) start below `html { border-top }`, so their bottom inset-high
          // strip (composer, sidebar footer) sat below the window and the document scrolled by the inset. When
          // the document overflows by exactly the inset, shrink the shell's viewport-tall boxes (including `body`
          // and `calc(100dvh - headerH)` main containers) to the visible height and stop document scroll; keep the
          // fit only while the shell ends at the viewport bottom without clipping normal document content.
          let appShell = null;   // { h, els: [{ el, height:[v,prio], minHeight:[v,prio], maxHeight:[v,prio] }], overflow:[v,prio], ro }
          function restoreAppShell() {
            if (!appShell) return;
            const s = appShell; appShell = null;
            if (s.ro) { try { s.ro.disconnect(); } catch (_) {} }
            selfMutating++;
            try {
              for (const r of s.els) {
                if (r.height[0]) r.el.style.setProperty('height', r.height[0], r.height[1]);
                else r.el.style.removeProperty('height');
                if (r.minHeight[0]) r.el.style.setProperty('min-height', r.minHeight[0], r.minHeight[1]);
                else r.el.style.removeProperty('min-height');
                if (r.maxHeight[0]) r.el.style.setProperty('max-height', r.maxHeight[0], r.maxHeight[1]);
                else r.el.style.removeProperty('max-height');
              }
              if (s.overflow[0]) document.documentElement.style.setProperty('overflow', s.overflow[0], s.overflow[1]);
              else document.documentElement.style.removeProperty('overflow');
            } catch (_) {} finally { selfMutating--; }
          }
          function appShellOverflowsViewport(s, vh) {
            try {
              const de = document.documentElement;
              const se = document.scrollingElement || de;
              if (se && se.scrollHeight > vh + 2) return true;
              if (document.body && document.body.scrollHeight > vh + 2) return true;
              for (let i = 0; i < s.els.length; i++) {
                const el = s.els[i].el;
                if (!el || !el.isConnected) return true;
                const cs = window.getComputedStyle(el);
                if (!cs) continue;
                const oy = cs.overflowY || 'visible';
                if (oy === 'visible' && el.scrollHeight > el.clientHeight + 2) return true;
              }
            } catch (_) {}
            return false;
          }
          function fitAppShell() {
            const h = sxTopInset.px;
            const vh = window.innerHeight || 0;
            if (appShell && (appShell.h !== h || !appShell.els.every(r => r.el.isConnected) ||
                             vh <= h || appShellOverflowsViewport(appShell, vh))) {
              restoreAppShell();
            }
            if (appShell || h <= 0 || !document.body) return;
            // Never lock a partially-loaded document (e.g. Google Search before results populate).
            if (document.readyState !== 'complete') return;
            const de = document.documentElement;
            const se = document.scrollingElement || de;
            const over = se.scrollHeight - vh;
            if (vh <= h || over < h - 2 || over > h + 2) return;
            // Every in-flow, viewport-tall box in the shell's top levels (display:contents wrappers are see-through),
            // plus `body` itself and header-offset `main`/`div` shells ending at `vh + h`.
            const found = [];      // [{ el, targetExpr }]
            const foundSet = new Set();
            let hasAppShellSignal = false;
            let hasViewportRoot = false;
            try {
              const deOy = window.getComputedStyle(de).overflowY;
              const bodyCs = window.getComputedStyle(document.body);
              const bodyOy = bodyCs.overflowY;
              // Pages that explicitly opt into document scrolling (`body { overflow-y: scroll }` on YouTube)
              // are never viewport-locked app shells.
              if (deOy === 'scroll' || bodyOy === 'scroll') return;
              if (deOy === 'hidden' || deOy === 'clip' || bodyOy === 'hidden' || bodyOy === 'clip') {
                hasAppShellSignal = true;
              }
              const br = document.body.getBoundingClientRect();
              if (Math.abs(br.top - h) <= 2 && Math.abs(br.height - vh) <= 2) {
                found.push({ el: document.body, targetExpr: 'calc(100dvh - ' + h + 'px)' });
                foundSet.add(document.body);
                hasViewportRoot = true;
              }
            } catch (_) {}
            let level = Array.from(document.body.children), visited = 0;
            for (let depth = 0; depth < 10 && level.length && visited < 600; depth++) {
              const next = [];
              for (const el of level) {
                if (++visited > 600) break;
                const cs = window.getComputedStyle(el);
                if (cs.display === 'contents') { for (const c of el.children) next.push(c); continue; }
                const r = el.getBoundingClientRect();
                if (r.height < vh * 0.45) continue;
                const isClippedOrScroll = (cs.overflowY === 'hidden' || cs.overflowY === 'clip' ||
                                           cs.overflowY === 'auto' || cs.overflowY === 'scroll');
                // Only treat a full-height fixed clipped pane (e.g. ChatGPT's fixed sidebar) as an app-shell
                // signal when an in-flow `100vh`/`100dvh` root (`body` / `#web-mobile-root`) was already matched.
                // Document-scrolling sites with fixed sidebars (YouTube `ytd-mini-guide-renderer`) have no such root.
                if (cs.position === 'fixed') {
                  if (hasViewportRoot && isClippedOrScroll && r.height >= vh - h - 8) {
                    hasAppShellSignal = true;
                  }
                  continue;
                }
                if (cs.overflowY === 'hidden' || cs.overflowY === 'clip' ||
                    ((cs.overflowY === 'auto' || cs.overflowY === 'scroll') && r.height >= vh * 0.55)) {
                  hasAppShellSignal = true;
                }
                if (cs.position === 'static' || cs.position === 'relative' || cs.position === 'sticky' ||
                    (cs.position === 'absolute' && (hasViewportRoot || isClippedOrScroll))) {
                  if (Math.abs(r.top - h) <= 2 && Math.abs(r.height - vh) <= 2) {
                    if (!foundSet.has(el)) {
                      found.push({ el: el, targetExpr: 'calc(100dvh - ' + h + 'px)' });
                      foundSet.add(el);
                      if (cs.position !== 'absolute') hasViewportRoot = true;
                    }
                  } else if (hasViewportRoot && cs.position !== 'absolute' &&
                             r.top > h + 2 && r.top < h + 160 && Math.abs(r.bottom - (vh + h)) <= 2) {
                    // Header-offset shell pane (`height: calc(100dvh - headerH)` inside an already-matched in-flow
                    // 100dvh shell root like ChatGPT): shrink by `h` so its bottom aligns with `vh`.
                    const extraTop = Math.round(r.top);
                    if (!foundSet.has(el)) {
                      found.push({ el: el, targetExpr: 'calc(100dvh - ' + extraTop + 'px)' });
                      foundSet.add(el);
                    }
                  }
                }
                if (r.bottom >= vh - 2) {
                  for (const c of el.children) next.push(c);
                }
              }
              level = next;
            }
            // Genuine viewport-locked app shells clip or host an inner scroller; ordinary overflow:visible
            // page wrappers (e.g. YouTube `<ytd-page-manager>`, Google Search `#main`/`#cnt`) must never get locked.
            if (!found.length || !hasAppShellSignal) return;
            appShell = { h: h, els: [], overflow: [de.style.getPropertyValue('overflow'), de.style.getPropertyPriority('overflow')], ro: null };
            selfMutating++;
            try {
              for (const item of found) {
                const el = item.el;
                const v = item.targetExpr;
                appShell.els.push({
                  el: el,
                  height: [el.style.getPropertyValue('height'), el.style.getPropertyPriority('height')],
                  minHeight: [el.style.getPropertyValue('min-height'), el.style.getPropertyPriority('min-height')],
                  maxHeight: [el.style.getPropertyValue('max-height'), el.style.getPropertyPriority('max-height')]
                });
                el.style.setProperty('height', v, 'important');
                el.style.setProperty('min-height', '0px', 'important');
                el.style.setProperty('max-height', v, 'important');
              }
              de.style.setProperty('overflow', 'hidden', 'important');
            } catch (_) {} finally { selfMutating--; }
            if (found[0].el.getBoundingClientRect().bottom > vh + 1 || appShellOverflowsViewport(appShell, vh)) {
              restoreAppShell();
            } else {
              if (window.scrollY) window.scrollTo(0, 0);
              if (typeof ResizeObserver !== 'undefined') {
                try {
                  const ro = new ResizeObserver(() => {
                    if (appShell && appShellOverflowsViewport(appShell, window.innerHeight || 0)) {
                      restoreAppShell();
                    }
                  });
                  ro.observe(document.body);
                  if (found[0].el && found[0].el !== document.body) ro.observe(found[0].el);
                  if (found[0].el && found[0].el.firstElementChild) ro.observe(found[0].el.firstElementChild);
                  appShell.ro = ro;
                } catch (_) {}
              }
            }
          }
          sxTopInset.recheckAppShell = function() {
            if (appShell && appShellOverflowsViewport(appShell, window.innerHeight || 0)) {
              restoreAppShell();
            }
          };

          function probe(compactTopOnly) {
            if (observer) observer.takeRecords();
            if (shiftedAttrObserver) shiftedAttrObserver.takeRecords();
            if (isFullscreenActive()) {
              restoreAppShell();
              restoreAllAnchorFlips();
              if (shifted.size > 0) {
                for (const el of Array.from(shifted.keys())) unshift(el);
              }
              watchedUnshifted.clear();
              writeSheet();
              if (observer) observer.takeRecords();
              if (shiftedAttrObserver) shiftedAttrObserver.takeRecords();
              return;
            }
            writeSheet();
            const h = sxTopInset.px;
            if (h <= 0 || !document.body || !document.elementsFromPoint) { restoreAppShell(); return; }
            if (!compactTopOnly) fitAppShell();
            const preShiftedCount = shifted.size;
            if (dirtyShifted.size > 0) {
              const toRefresh = Array.from(dirtyShifted);
              dirtyShifted.clear();
              for (let i = 0; i < toRefresh.length; i++) {
                if (toRefresh[i] && toRefresh[i].isConnected) refresh(toRefresh[i]);
              }
            }
            reconcileShifted(!compactTopOnly);
            const vw = window.innerWidth || 1;
            const vh = window.innerHeight || 1;
            const seen = new Set();
            const xs = compactTopOnly ? SCROLL_PROBE_XS : PROBE_XS;
            const ys = compactTopOnly
              ? [2, h + 12]
              : [1, h * 0.5, h - 1, h + 24, h + 60, h + 110, vh * 0.35, vh * 0.65, vh * 0.92];
            const TOP_BAND_YS = compactTopOnly ? 2 : 6;
            const maxShadowDepth = compactTopOnly ? 1 : 2;
            // document.elementsFromPoint stops at shadow hosts, so bars and overlays inside a shadow root (Reddit's
            // image lightbox: a fixed inset:0 div in #shreddit-media-lightbox's shadow root) were never shifted and
            // their controls sat under the toolbar. In the top band, hit-test the shadow roots of the front-most hits
            // too (each root once per point; a root's own result repeats the outer elements, hence the visited set).
            const visit = function(stack, x, y, depth, roots, intoShadow) {
              for (let j = 0; j < stack.length && j < 32; j++) {
                const hit = stack[j];
                const chain = [];
                for (let n = hit, hop = 0; n && n !== document.body && n !== document.documentElement && hop < 12;
                     n = n.parentElement || (n.parentNode && n.parentNode.host) || null, hop++) {
                  if (!seen.has(n)) {
                    seen.add(n);
                    chain.push(n);
                  }
                }
                for (let ci = chain.length - 1; ci >= 0; ci--) {
                  shift(chain[ci]);
                }
                const root = hit && hit.shadowRoot;
                if (intoShadow && root && j < 4 && depth < maxShadowDepth && !roots.has(root) && root.elementsFromPoint) {
                  roots.add(root);
                  const preShadowShifted = shifted.size;
                  let inner;
                  try { inner = root.elementsFromPoint(x, y); } catch (_) { inner = null; }
                  if (inner) visit(inner, x, y, depth + 1, roots, true);
                  if (y <= MAX_SHIFTED_TOP && shifted.size > preShadowShifted) {
                    observeRoot(root);
                  }
                }
              }
            };
            for (let xi = 0; xi < xs.length; xi++) {
              const x = Math.min(vw - 1, Math.max(0, vw * xs[xi]));
              for (let yi = 0; yi < ys.length; yi++) {
                let stack;
                try { stack = document.elementsFromPoint(x, ys[yi]); } catch (_) { continue; }
                visit(stack, x, ys[yi], 0, new Set(), yi < TOP_BAND_YS);
              }
            }
            if (!compactTopOnly && vw > 140) {
              // Fixed corner controls (e.g. `top: 18px; right: 32px` account/menu buttons) can fall between
              // fractional columns at arbitrary window widths; probe fixed pixel offsets along the top band.
              const cornerXs = [24, 64, vw - 64, vw - 24];
              const cornerYs = [Math.min(h - 1, 16), h * 0.5, h - 1];
              for (let ci = 0; ci < cornerXs.length; ci++) {
                const cx = Math.min(vw - 1, Math.max(0, cornerXs[ci]));
                for (let cyi = 0; cyi < cornerYs.length; cyi++) {
                  let stack;
                  try { stack = document.elementsFromPoint(cx, cornerYs[cyi]); } catch (_) { continue; }
                  visit(stack, cx, cornerYs[cyi], 0, new Set(), true);
                }
              }
            }
            // Hit-testing skips `pointer-events: none` layers, so a click-through title bar whose own controls miss
            // the probe columns (ChatGPT's fixed `header.shell-header-controls`: chat title, Share, menu) stayed at
            // top 0 under the toolbar. Offer page header landmarks to shift() directly; it applies the same rules.
            if (!compactTopOnly) {
              let landmarks = null;
              try { landmarks = document.querySelectorAll('header, [role="banner"]'); } catch (_) {}
              for (let i = 0; landmarks && i < landmarks.length && i < 40; i++) {
                const el = landmarks[i];
                if (seen.has(el)) continue;
                seen.add(el);
                shift(el);
              }
            }
            if ((window.scrollY || 0) < h + 2) updateEdgeColor();
            if (observer) observer.takeRecords();  // drop records of our own writes
            if (shiftedAttrObserver) shiftedAttrObserver.takeRecords();
            if (shifted.size !== preShiftedCount && typeof sxTopInset.onShiftedChanged === 'function') {
              sxTopInset.onShiftedChanged();
            }
          }

          // Lightweight light-DOM check during active scroll so sticky bars (e.g. Apple's localnav) shift down
          // near the top of the page without burning Blink main-thread frames on deep infinite-scroll feeds.
          function fastStickyDockCheck() {
            const h = sxTopInset.px;
            if (h <= 0 || !document.body || !document.elementFromPoint || isFullscreenActive()) return;
            const sy = window.scrollY || 0;
            if (sy >= 400 && shifted.size > 0) return;
            const preCount = shifted.size;
            if (shifted.size > 0 || watchedUnshifted.size > 0) {
              reconcileShifted(false);
            }
            // Sticky headers dock/undock near the top of the document; avoid hit-testing deep feed scrolls
            // when a top bar is already shifted.
            if (sy < 400 || shifted.size === 0) {
              const vw = window.innerWidth || 1;
              const x = Math.min(vw - 1, Math.max(0, vw * 0.5));
              const seen = new Set();
              const hit = document.elementFromPoint(x, 4);
              for (let n = hit, hop = 0; n && n !== document.body && n !== document.documentElement && hop < 8;
                   n = n.parentElement || (n.parentNode && n.parentNode.host) || null, hop++) {
                if (seen.has(n)) continue;
                seen.add(n);
                shift(n);
              }
            }
            if (observer) observer.takeRecords();
            if (shiftedAttrObserver) shiftedAttrObserver.takeRecords();
            if (shifted.size !== preCount && typeof sxTopInset.onShiftedChanged === 'function') {
              sxTopInset.onShiftedChanged();
            }
          }

          // Probe in a frame callback (before paint) so a bar never shows under the toolbar first.
          // During active scrolling run only a minimal throttled sticky check (>=350ms near top) and defer
          // the full sweep until scrolling settles so 120 Hz flings keep full main-thread budget.
          let queued = false;
          let pendingFullProbe = false;
          let lastProbe = 0;
          let lastFastScrollCheck = 0;
          let scrollSettleId = 0;
          function schedule(fromScroll) {
            if (fromScroll) {
              sxTopInset.noteScroll();
              const sy = window.scrollY || 0;
              const now = performance.now();
              if (sy < 400 && (now - lastFastScrollCheck >= 350)) {
                lastFastScrollCheck = now;
                requestAnimationFrame(fastStickyDockCheck);
              }
            } else {
              pendingFullProbe = true;
            }
            if (fromScroll || sxTopInset.isScrolling()) {
              if (scrollSettleId) clearTimeout(scrollSettleId);
              scrollSettleId = setTimeout(function() {
                scrollSettleId = 0;
                if (sxTopInset.isScrolling()) {
                  schedule(true);
                  return;
                }
                const compact = !pendingFullProbe;
                pendingFullProbe = false;
                requestAnimationFrame(function() {
                  lastProbe = performance.now();
                  probe(compact);
                });
              }, 140);
              return;
            }
            if (queued) return;
            queued = true;
            const now = performance.now();
            const settled = document.readyState !== 'loading' && (now > 1500);
            const minInterval = settled ? 420 : 0;
            const wait = minInterval > 0 ? Math.max(0, minInterval - (now - lastProbe)) : 0;
            const run = function() {
              requestAnimationFrame(function() {
                queued = false;
                if (sxTopInset.isScrolling()) {
                  schedule(true);
                  return;
                }
                const compact = !pendingFullProbe;
                pendingFullProbe = false;
                lastProbe = performance.now();
                probe(compact);
              });
            };
            if (wait > 0) setTimeout(run, wait); else run();
          }

          window.__sxSetTopInset = function(px) {
            const v = Math.max(0, Math.round(Number(px) || 0));
            if (v === sxTopInset.px) return;
            sxTopInset.px = v;
            for (const el of Array.from(shifted.keys())) unshift(el);
            restoreAppShell();
            restoreAllAnchorFlips();
            watchedUnshifted.clear();
            writeSheet();
            probe(false);
            if (typeof sxTopInset.onInsetChanged === 'function') sxTopInset.onInsetChanged();
          };
          sxTopInset.shiftNow = function() {
            pendingFullProbe = false;
            lastProbe = performance.now();
            probe(false);
          };

          writeSheet();
          try {
            shiftedAttrObserver = new MutationObserver(function(records) {
              if (selfMutating > 0 || sxTopInset.px <= 0 || isFullscreenActive()) return;
              const preCount = shifted.size;
              const toRefresh = new Set();
              const toCheckUnshifted = new Set();
              for (let i = 0; i < records.length; i++) {
                const rec = records[i];
                const t = rec.target;
                if (!t || t === styleEl || t === shelfEl || rec.attributeName === 'data-sx-shifted-top' || rec.attributeName === 'data-sx-pshift') continue;
                for (const [el, srec] of shifted.entries()) {
                  if (el !== t && !(t.contains && t.contains(el))) continue;
                  if (el === t && rec.attributeName === 'style') {
                    // Skip reflow on per-frame inline style animations (opacity/transform) when position & top are unchanged,
                    // unless a transform update placed the element at or below the toolbar on its own.
                    let cs;
                    try { cs = window.getComputedStyle(el); } catch (_) { continue; }
                    const selfBelowToolbar = cs.transform !== 'none' && selfPlacedBelowToolbar(el, cs, srec.base, true);
                    if (!selfBelowToolbar && cs.position === srec.pos && matchesOurShift(el, srec)) continue;
                  }
                  toRefresh.add(el);
                }
                for (const el of watchedUnshifted) {
                  if (!el.isConnected) { watchedUnshifted.delete(el); continue; }
                  if (el === t || (t.contains && t.contains(el))) toCheckUnshifted.add(el);
                }
                for (const el of Array.from(pseudoShifted.keys())) {
                  if (el === t || (t.contains && t.contains(el))) updatePseudoShift(el);
                }
              }
              for (const el of toRefresh) {
                if (el.isConnected) refresh(el); else unshift(el);
              }
              for (const el of toCheckUnshifted) {
                if (!el.isConnected) { watchedUnshifted.delete(el); continue; }
                if (shifted.has(el)) { watchedUnshifted.delete(el); continue; }
                let cs;
                try { cs = window.getComputedStyle(el); } catch (_) { continue; }
                if (qualifies(el, cs) !== null) {
                  watchedUnshifted.delete(el);
                  shift(el);
                }
              }
              if (observer) observer.takeRecords();
              if (shiftedAttrObserver) shiftedAttrObserver.takeRecords();
              if (shifted.size !== preCount && typeof sxTopInset.onShiftedChanged === 'function') {
                sxTopInset.onShiftedChanged();
              }
            });
          } catch (_) {}
          try {
            rootAttrObserver = new MutationObserver(function(records) {
              if (selfMutating > 0 || sxSuppressRootAttr > 0) return;
              for (let i = 0; i < records.length; i++) {
                const t = records[i].target;
                if (t === document.documentElement || t === document.body) {
                  schedule(false);
                  return;
                }
              }
            });
            if (document.documentElement) {
              rootAttrObserver.observe(document.documentElement, { attributes: true, attributeFilter: ['class', 'style'] });
            }
            const watchBodyAttrs = function() {
              if (document.body && rootAttrObserver) {
                try { rootAttrObserver.observe(document.body, { attributes: true, attributeFilter: ['class', 'style'] }); } catch (_) {}
              }
            };
            if (document.body) watchBodyAttrs();
            else document.addEventListener('DOMContentLoaded', watchBodyAttrs, { once: true, passive: true });
          } catch (_) {}
          try {
            observer = new MutationObserver(function(records) {
              if (sxTopInset.isScrolling()) {
                if (observer) observer.takeRecords();
                return;
              }
              let dirty = false;
              const onMediaCheck = sxTopInset.onDomChildMutation;
              for (let r = 0; r < records.length; r++) {
                const rec = records[r];
                const t = rec.target;
                if (!t || rec.type !== 'childList' || !rec.addedNodes || rec.addedNodes.length === 0) continue;
                if (onMediaCheck) onMediaCheck(rec.addedNodes);
                if (dirty) continue;
                // Ignore infinite-scroll feed item insertions deep inside the page while scrolling.
                if (sxTopInset.isScrolling() && t !== document.body && t !== document.documentElement) continue;
                const isRootTarget = (t === document.body || t === document.documentElement);
                for (let i = 0; i < rec.addedNodes.length; i++) {
                  const n = rec.addedNodes[i];
                  if (n && n.nodeType === 1 && n !== styleEl && n !== shelfEl) {
                    const tag = n.tagName;
                    if (tag === 'IFRAME' || tag === 'SCRIPT' || tag === 'STYLE' || tag === 'LINK' || tag === 'META' || tag === 'NOSCRIPT') {
                      continue;
                    }
                    if (isRootTarget ||
                        tag === 'HEADER' || tag === 'NAV' || tag === 'DIALOG' ||
                        (n.style && (n.style.position === 'fixed' || n.style.position === 'sticky'))) {
                      dirty = true;
                      break;
                    }
                  }
                }
              }
              if (observer) observer.takeRecords();
              if (dirty) schedule(false);
            });
            observer.observe(document, OBSERVE_OPTS);
          } catch (_) {}
          // Anchor-positioned popovers (e.g. `popover="hint"` tooltips with `position-area: block-start` / `top`)
          // evaluate available space against the full viewport (`y >= 0`) rather than `y >= sxTopInset.px`,
          // so items anchored just below the toolbar place their popup into `0..sxTopInset.px` instead of
          // flipping to the opposite side. When a popover opens overlapping the toolbar band, flip its
          // `position-area` to the opposite block side and mirror any anchor gap margin; restore on close.
          const flippedPopoverAnchors = new WeakMap();
          const activeFlippedPopovers = new Set();

          function restoreAnchorFlip(s) {
            const rec = flippedPopoverAnchors.get(s);
            if (!rec) return;
            flippedPopoverAnchors.delete(s);
            activeFlippedPopovers.delete(s);
            selfMutating++;
            try {
              if (rec.area[0]) s.style.setProperty('position-area', rec.area[0], rec.area[1]);
              else s.style.removeProperty('position-area');
              if (rec.fallbacks[0]) s.style.setProperty('position-try-fallbacks', rec.fallbacks[0], rec.fallbacks[1]);
              else s.style.removeProperty('position-try-fallbacks');
              if (rec.mt[0]) s.style.setProperty('margin-top', rec.mt[0], rec.mt[1]);
              else s.style.removeProperty('margin-top');
              if (rec.mb[0]) s.style.setProperty('margin-bottom', rec.mb[0], rec.mb[1]);
              else s.style.removeProperty('margin-bottom');
            } catch (_) {} finally { selfMutating--; }
          }

          function restoreAllAnchorFlips() {
            for (const s of Array.from(activeFlippedPopovers)) {
              restoreAnchorFlip(s);
            }
          }

          function restorePopoverTree(root) {
            if (!root || root.nodeType !== 1) return;
            restoreAnchorFlip(root);
            const kids = root.children;
            for (let i = 0; kids && i < kids.length && i < 6; i++) {
              restoreAnchorFlip(kids[i]);
            }
          }

          function flipTopAreaToken(area) {
            return area
              .replace(/\bblock-start\b/g, 'block-end')
              .replace(/\btop\b/g, 'bottom')
              .replace(/\by-start\b/g, 'y-end');
          }

          function adjustPopoverElement(root) {
            if (!root || root.nodeType !== 1) return;
            const h = sxTopInset.px;
            if (h <= 0 || isFullscreenActive()) {
              restorePopoverTree(root);
              return;
            }
            const vh = window.innerHeight || 1;
            const cands = [root];
            const kids = root.children;
            for (let i = 0; kids && i < kids.length && i < 6; i++) cands.push(kids[i]);
            for (let i = 0; i < cands.length; i++) {
              const s = cands[i];
              restoreAnchorFlip(s);
              let cs;
              try { cs = window.getComputedStyle(s); } catch (_) { continue; }
              if (cs.position !== 'fixed') continue;
              if (!hasPositionAnchor(cs)) continue;
              const r = s.getBoundingClientRect();
              if (r.width < 1 || r.height < 1 || r.height > vh * 0.45 || r.top >= h) continue;
              const area = cs.positionArea || '';
              const nextArea = flipTopAreaToken(area);
              if (!nextArea || nextArea === area) continue;
              const rec = {
                area: [s.style.getPropertyValue('position-area'), s.style.getPropertyPriority('position-area')],
                fallbacks: [s.style.getPropertyValue('position-try-fallbacks'), s.style.getPropertyPriority('position-try-fallbacks')],
                mt: [s.style.getPropertyValue('margin-top'), s.style.getPropertyPriority('margin-top')],
                mb: [s.style.getPropertyValue('margin-bottom'), s.style.getPropertyPriority('margin-bottom')]
              };
              flippedPopoverAnchors.set(s, rec);
              activeFlippedPopovers.add(s);
              selfMutating++;
              try {
                s.style.setProperty('position-area', nextArea, 'important');
                s.style.setProperty('position-try-fallbacks', 'none', 'important');
                const mb = parseFloat(cs.marginBottom) || 0;
                const mt = parseFloat(cs.marginTop) || 0;
                if (mb > 0 && mt === 0) {
                  s.style.setProperty('margin-top', cs.marginBottom, 'important');
                  s.style.setProperty('margin-bottom', '0px', 'important');
                }
              } catch (_) {} finally { selfMutating--; }
              const r2 = s.getBoundingClientRect();
              if (r2.top < h || r2.bottom > vh) {
                restoreAnchorFlip(s);
              }
            }
          }

          document.addEventListener('beforetoggle', function(e) {
            const t = e && e.target;
            if (!t || t.nodeType !== 1) return;
            if (e.newState === 'open') {
              requestAnimationFrame(function() {
                try {
                  if (t.isConnected && t.matches && t.matches(':popover-open')) adjustPopoverElement(t);
                } catch (_) {}
              });
            }
          }, true);
          document.addEventListener('toggle', function(e) {
            const t = e && e.target;
            if (!t || t.nodeType !== 1) return;
            if (e.newState === 'open') adjustPopoverElement(t);
            else if (e.newState === 'closed') restorePopoverTree(t);
          }, true);

          window.addEventListener('scroll', function() { schedule(true); }, { passive: true, capture: true });
          window.addEventListener('resize', function() { schedule(false); }, { passive: true });
          window.addEventListener('load', function() { schedule(false); }, { passive: true });
          window.addEventListener('pageshow', function() { schedule(false); }, { passive: true });
          document.addEventListener('animationend', function() { schedule(false); }, { passive: true, capture: true });
          document.addEventListener('fullscreenchange', function() { schedule(false); }, { passive: true });
          document.addEventListener('webkitfullscreenchange', function() { schedule(false); }, { passive: true });
        })();

        // Read-only detector: checks if the webpage has an opaque fixed/sticky bar docked at y=0
        // and reports its RGB color so Safarium can switch the toolbar gradient to that fixed bar color.
        (function installReadOnlyFixedHeaderDetector() {
          let lastKey = '';
          let lastPageBgKey = '';
          function notify(hasFixed, rgb) {
            const a = (rgb && rgb.length > 3) ? rgb[3] : 1;
            const key = hasFixed && rgb ? ('1:' + rgb[0] + ',' + rgb[1] + ',' + rgb[2] + ',' + a.toFixed(2)) : '0';
            if (key === lastKey) return;
            lastKey = key;
            if (typeof reportFixedHeader === 'function') {
              if (hasFixed && rgb) {
                reportFixedHeader(true, rgb[0] / 255, rgb[1] / 255, rgb[2] / 255, a);
              } else {
                reportFixedHeader(false, 0, 0, 0, 0);
              }
            }
          }

          let colorProbeCtx = null;
          function parseBgRGBA(bgStr) {
            if (!bgStr || bgStr === 'transparent' || bgStr === 'none') return null;
            const m = bgStr.match(/rgba?\(\s*([\d.]+)\s*,\s*([\d.]+)\s*,\s*([\d.]+)(?:\s*,\s*([\d.]+))?\s*\)/i);
            if (m) {
              const a = m[4] !== undefined ? parseFloat(m[4]) : 1;
              if (a <= 0.05) return null;
              return [Math.round(parseFloat(m[1])), Math.round(parseFloat(m[2])), Math.round(parseFloat(m[3])), a];
            }
            const m2 = bgStr.match(/rgba?\(\s*([\d.]+)\s+([\d.]+)\s+([\d.]+)(?:\s*\/\s*([\d.]+%?))?\s*\)/i);
            if (m2) {
              let a = 1;
              if (m2[4] !== undefined) {
                a = m2[4].endsWith('%') ? parseFloat(m2[4]) / 100 : parseFloat(m2[4]);
              }
              if (a <= 0.05) return null;
              return [Math.round(parseFloat(m2[1])), Math.round(parseFloat(m2[2])), Math.round(parseFloat(m2[3])), a];
            }
            // Universal fallback for CSS Color 4 (`color(srgb ...)`, `oklch(...)`, `lab(...)`, etc.)
            try {
              if (!colorProbeCtx) {
                const c = document.createElement('canvas');
                c.width = 1; c.height = 1;
                colorProbeCtx = c.getContext('2d', { willReadFrequently: true });
              }
              if (colorProbeCtx) {
                colorProbeCtx.clearRect(0, 0, 1, 1);
                colorProbeCtx.fillStyle = 'rgba(0,0,0,0)';
                colorProbeCtx.fillStyle = bgStr;
                colorProbeCtx.fillRect(0, 0, 1, 1);
                const d = colorProbeCtx.getImageData(0, 0, 1, 1).data;
                const a = d[3] / 255;
                if (a > 0.05) return [d[0], d[1], d[2], a];
              }
            } catch (_) {}
            return null;
          }

          function hasUnclippedVisualBox(cs) {
            if (!cs) return false;
            if (cs.display === 'none' || cs.visibility === 'hidden' || cs.visibility === 'collapse') return false;
            if (parseFloat(cs.opacity || '1') < 0.85) return false;
            if (cs.clipPath && cs.clipPath !== 'none') return false;
            if ((cs.maskImage && cs.maskImage !== 'none') || (cs.webkitMaskImage && cs.webkitMaskImage !== 'none')) return false;
            if (cs.clip && cs.clip !== 'auto') return false;
            if (cs.mixBlendMode && cs.mixBlendMode !== 'normal') return false;
            if (cs.filter && /opacity\s*\(\s*0(?:\.[0-7]\d*)?\s*\)/i.test(cs.filter)) return false;
            return true;
          }

          function isEffectivelyVisible(el, vw, barTop) {
            let cur = el;
            let hops = 0;
            while (cur && cur.nodeType === 1 && cur !== document.documentElement && hops < 16) {
              let cs;
              try { cs = window.getComputedStyle(cur); } catch (_) { return false; }
              if (!hasUnclippedVisualBox(cs)) return false;
              if (cur !== el) {
                if (cs.overflowY === 'hidden' || cs.overflowY === 'clip') {
                  const ar = cur.getBoundingClientRect();
                  if (ar.height < 24 || ar.bottom <= barTop + 24 || ar.top > barTop + 2) {
                    return false;
                  }
                }
                if (cs.overflowX === 'hidden' || cs.overflowX === 'clip') {
                  const ar = cur.getBoundingClientRect();
                  if (ar.left > 2 || ar.right < vw - 2) {
                    return false;
                  }
                }
              }
              cur = cur.parentElement || (cur.getRootNode && cur.getRootNode().host) || null;
              hops++;
            }
            return true;
          }

          function hasSquareTopCorners(cs) {
            if (!cs) return false;
            const tl = parseFloat(cs.borderTopLeftRadius || '0') || 0;
            const tr = parseFloat(cs.borderTopRightRadius || '0') || 0;
            return tl <= 1.5 && tr <= 1.5;
          }

          function hasFullEdgeBackgroundBox(cs) {
            if (!cs) return false;
            const clip = cs.backgroundClip || 'border-box';
            if (clip === 'text') return false;
            if (clip === 'content-box') {
              if ((parseFloat(cs.paddingTop || '0') || 0) > 1.5) return false;
              if ((parseFloat(cs.paddingLeft || '0') || 0) > 1.5) return false;
              if ((parseFloat(cs.paddingRight || '0') || 0) > 1.5) return false;
            } else if (clip === 'padding-box') {
              if ((parseFloat(cs.borderTopWidth || '0') || 0) > 1.5) return false;
              if ((parseFloat(cs.borderLeftWidth || '0') || 0) > 1.5) return false;
              if ((parseFloat(cs.borderRightWidth || '0') || 0) > 1.5) return false;
            }
            return true;
          }

          function isFlushFullWidthRect(rect, vw, vh, barTop) {
            if (!rect) return false;
            const maxBarH = Math.min(136, Math.max(64, vh * 0.25));
            return rect.left <= 1.5 &&
                   rect.right >= vw - 1.5 &&
                   rect.height >= 26 &&
                   rect.height <= maxBarH &&
                   rect.top <= barTop + 1.5 &&
                   rect.top >= barTop - 2.0 &&
                   rect.bottom >= barTop + 26;
          }

          function isActuallyStickyToViewportTop(node, rect, vw, vh, barTop) {
            let p = node.parentElement;
            let hops = 0;
            let foundInnerScroller = false;
            while (p && p.nodeType === 1 && p !== document.documentElement && hops < 16) {
              let pcs;
              try { pcs = window.getComputedStyle(p); } catch (_) { return false; }
              const oy = pcs ? (pcs.overflowY || 'visible') : 'visible';
              if (p !== document.body) {
                if (oy === 'hidden') {
                  // CSS spec: overflow:hidden ancestor breaks position:sticky completely.
                  return false;
                }
                if (oy === 'auto' || oy === 'scroll' || oy === 'overlay') {
                  const pr = p.getBoundingClientRect();
                  if (pr.left > 2 || pr.right < vw - 2 || pr.top > barTop + 2) return false;
                  if (pr.height < Math.max(rect.height + 120, vh * 0.5)) return false;
                  if (p.scrollHeight <= p.clientHeight + 4) return false;
                  foundInnerScroller = true;
                  break;
                }
              }
              p = p.parentElement;
              hops++;
            }
            if (!foundInnerScroller) {
              const parent = node.parentElement;
              if (parent && parent !== document.body && parent !== document.documentElement) {
                const pr = parent.getBoundingClientRect();
                if (pr.height < Math.max(rect.height + 120, vh * 0.5)) return false;
              }
              const se = document.scrollingElement || document.documentElement;
              if (se && se.scrollHeight <= se.clientHeight + 4 && (window.scrollY || 0) <= 0.5) {
                return false;
              }
            }
            return true;
          }

          function isFullWidthBackdropPseudo(ps, vw) {
            if (!ps || ps.content === 'none' || ps.content === 'normal') return false;
            if (!hasUnclippedVisualBox(ps) || !hasSquareTopCorners(ps)) return false;
            if (ps.position !== 'absolute' && ps.position !== 'fixed') return false;
            const pw = parseFloat(ps.width || '0') || 0;
            const ph = parseFloat(ps.height || '0') || 0;
            const pt = parseFloat(ps.top || '0');
            const pl = parseFloat(ps.left || '0');
            if (pw < vw - 4 || ph < 24) return false;
            if (!isNaN(pt) && pt > 2) return false;
            if (!isNaN(pl) && pl > 2) return false;
            return true;
          }

          function extractOpaqueColorDeep(el, vw, barTop, depth) {
            if (!el || depth > 5) return null;
            let cs;
            try { cs = window.getComputedStyle(el); } catch (_) { return null; }
            if (!hasUnclippedVisualBox(cs) || !hasSquareTopCorners(cs)) return null;
            const checkStyle = function(st) {
              if (!st || !hasFullEdgeBackgroundBox(st)) return null;
              if (st.backgroundImage && st.backgroundImage !== 'none') return null;
              const bf = (st.backdropFilter && st.backdropFilter !== 'none') ||
                         (st.webkitBackdropFilter && st.webkitBackdropFilter !== 'none');
              const rgba = parseBgRGBA(st.backgroundColor);
              if (rgba && bf && rgba[3] >= 0.72) {
                // Mark backdrop-filter bars with alpha <= 0.94 so native preserves translucent compositing
                // and never pixel-vetoes them when colorful content scrolls behind the frosted header.
                return [rgba[0], rgba[1], rgba[2], Math.min(rgba[3], 0.94)];
              }
              if (rgba && rgba[3] >= 0.90) return rgba;
              return null;
            };
            const selfHit = checkStyle(cs);
            if (selfHit) return selfHit;
            try {
              const beforeSt = window.getComputedStyle(el, '::before');
              if (isFullWidthBackdropPseudo(beforeSt, vw)) {
                const beforeHit = checkStyle(beforeSt);
                if (beforeHit) return beforeHit;
              }
              const afterSt = window.getComputedStyle(el, '::after');
              if (isFullWidthBackdropPseudo(afterSt, vw)) {
                const afterHit = checkStyle(afterSt);
                if (afterHit) return afterHit;
              }
            } catch (_) {}
            const scanKids = function(list) {
              if (!list) return null;
              for (let i = 0; i < list.length && i < 16; i++) {
                const k = list[i];
                if (!k || k.nodeType !== 1) continue;
                let kcs;
                try { kcs = window.getComputedStyle(k); } catch (_) { kcs = null; }
                const isContents = kcs && kcs.display === 'contents';
                if (!isContents) {
                  const kr = k.getBoundingClientRect();
                  if (kr.left > 1.5 || kr.right < vw - 1.5 || kr.height < 24 || kr.top > barTop + 1.5 || kr.bottom < barTop + 26) continue;
                }
                const found = extractOpaqueColorDeep(k, vw, barTop, depth + 1);
                if (found) return found;
              }
              return null;
            };
            return scanKids(el.children) || (el.shadowRoot ? scanKids(el.shadowRoot.children) : null);
          }

          function isQualifyingFixedBar(node, vw, vh, barTop) {
            if (!node || node === document.body || node === document.documentElement) return null;
            const tag = node.tagName;
            if (tag === 'THEAD' || tag === 'TR' || tag === 'TH' || tag === 'TD') return null;
            const rect = node.getBoundingClientRect();
            if (!isFlushFullWidthRect(rect, vw, vh, barTop)) return null;
            let cs;
            try { cs = window.getComputedStyle(node); } catch (_) { return null; }
            if (!cs || (cs.position !== 'fixed' && cs.position !== 'sticky')) return null;
            if (cs.position === 'sticky') {
              if (!cs.top || cs.top === 'auto') return null;
              const stickyTop = parseFloat(cs.top);
              if (isNaN(stickyTop) || stickyTop > barTop + 1.5 || stickyTop < -2) return null;
              if (!isActuallyStickyToViewportTop(node, rect, vw, vh, barTop)) return null;
            }
            if (!isEffectivelyVisible(node, vw, barTop)) return null;
            return extractOpaqueColorDeep(node, vw, barTop, 0);
          }

          function colorDiffMax(a, b) {
            return Math.max(Math.abs(a[0] - b[0]), Math.abs(a[1] - b[1]), Math.abs(a[2] - b[2]));
          }

          function hasConflictingTopChildPaint(topEl, barNode, barRGB, vw, barTop) {
            let cur = topEl;
            let hops = 0;
            while (cur && cur !== barNode && cur !== document.body && cur !== document.documentElement && hops < 10) {
              const r = cur.getBoundingClientRect();
              if (r.top <= barTop + 4 && r.width >= vw * 0.14 && r.height >= 16) {
                const tag = cur.tagName;
                if (tag === 'IMG' || tag === 'VIDEO' || tag === 'CANVAS') return true;
                let cs;
                try { cs = window.getComputedStyle(cur); } catch (_) { cs = null; }
                if (cs) {
                  if (cs.backgroundImage && cs.backgroundImage !== 'none') return true;
                  const bg = parseBgRGBA(cs.backgroundColor);
                  if (bg && bg[3] >= 0.85 && colorDiffMax(bg, barRGB) > 18) return true;
                }
              }
              cur = cur.parentElement || (cur.getRootNode && cur.getRootNode().host) || null;
              hops++;
            }
            return false;
          }

          function probeFixedHeader(fastLightDomOnly) {
            try {
              if (!document.body || !document.elementsFromPoint) {
                notify(false, null);
                return;
              }
              if (document.fullscreenElement || document.webkitFullscreenElement) {
                notify(false, null);
                return;
              }
              // Pinch-zoomed: layout says the sticky bar is at the top, but on screen it is scaled/offset away
              // from the toolbar, so treating it as a docked header produced a hard unfeathered edge.
              if (window.visualViewport && (window.visualViewport.scale > 1.01 || window.visualViewport.offsetTop > 1)) {
                notify(false, null);
                return;
              }
              const vw = (document.documentElement && document.documentElement.clientWidth) || window.innerWidth || 1200;
              const vh = window.innerHeight || 800;
              const barTop = sxTopInset.px;
              // Probe center first so pages without a full-width docked bar bail after 1 hit-test instead of hitting
              // nested left/right shadow-DOM sidebars first.
              const probeXs = fastLightDomOnly ? [vw * 0.50, vw * 0.04, vw * 0.96] : [vw * 0.50, vw * 0.22, vw * 0.78, vw * 0.02, vw * 0.98];
              // Probe strictly along the bar's top seam (`+2..+6px`) so interior controls like YouTube's
              // Search input (`top = barTop + 8px`) never trigger false occlusion against sibling `#frosted-glass`.
              const probeYs = fastLightDomOnly ? [barTop + 4] : [barTop + 2, barTop + 6];
              const maxShadowDepth = fastLightDomOnly ? 0 : 2;
              let matchedRGB = null;

              // A shadow root's elementsFromPoint also returns the outer tree's elements (its own host and every
              // other host above it), so without the visited set each host's shadow root was hit-tested again from
              // every nested level: ~hosts^4 hit tests per point, every scroll frame. On Reddit's nested shadow DOM
              // that blocked the main thread for most of each fling (no scroll telemetry -> no fling overshoot).
              const collectStack = function(root, x, y, depth, out, visited) {
                if (!root || depth > maxShadowDepth || !root.elementsFromPoint || visited.has(root)) return;
                visited.add(root);
                let hits;
                try { hits = root.elementsFromPoint(x, y); } catch (_) { return; }
                for (let a = 0; a < hits.length && a < 20; a++) {
                  const el = hits[a];
                  if (!el || visited.has(el)) continue;
                  visited.add(el);
                  out.push(el);
                  if (el.shadowRoot) {
                    collectStack(el.shadowRoot, x, y, depth + 1, out, visited);
                  }
                }
              };

              // Probe a 5x2 grid across the top edge and verify:
              // 1. No opaque non-descendant surface (e.g. sidebar, drawer, modal, hero) occludes the bar.
              // 2. No wide child inside the bar overpaints the top edge with media, gradients, or a different color.
              // 3. Every probe point confirms a flush, full-width, opaque fixed/sticky bar with consistent RGB.
              const probeMatches = [];
              let failed = false;
              for (let yi = 0; yi < probeYs.length && !failed; yi++) {
                for (let xi = 0; xi < probeXs.length && !failed; xi++) {
                  const stack = [];
                  collectStack(document, probeXs[xi], probeYs[yi], 0, stack, new Set());
                  let hitRGB = null;
                  const seen = new Set();
                  for (let j = 0; j < stack.length && j < 40; j++) {
                    const topEl = stack[j];
                    if (!topEl || topEl === document.body || topEl === document.documentElement) continue;
                    let node = topEl;
                    let foundBar = null;
                    let foundRGB = null;
                    for (let hop = 0; hop < 16 && node && node !== document.body && node !== document.documentElement; hop++) {
                      if (!seen.has(node)) {
                        seen.add(node);
                        const rgba = isQualifyingFixedBar(node, vw, vh, barTop);
                        if (rgba) {
                          foundBar = node;
                          foundRGB = rgba;
                          break;
                        }
                      }
                      node = node.parentElement || (node.getRootNode && node.getRootNode().host) || null;
                    }
                    if (foundBar && foundRGB) {
                      if (hasConflictingTopChildPaint(topEl, foundBar, foundRGB, vw, barTop)) {
                        break;
                      }
                      hitRGB = foundRGB;
                      break;
                    }
                    // Front-to-back occlusion guard: only an opaque non-bar surface actually touching the bar's
                    // top seam (`tr.top <= barTop + 2`) occludes the top edge; interior header controls sit lower.
                    const tr = topEl.getBoundingClientRect();
                    if (tr.width >= 24 && tr.height >= 12 && tr.top <= barTop + 2) {
                      const tag = topEl.tagName;
                      if (tag === 'IMG' || tag === 'VIDEO' || tag === 'CANVAS') {
                        break;
                      }
                      let tcs;
                      try { tcs = window.getComputedStyle(topEl); } catch (_) { tcs = null; }
                      if (tcs) {
                        const tbg = parseBgRGBA(tcs.backgroundColor);
                        if ((tbg && tbg[3] >= 0.45) || (tcs.backgroundImage && tcs.backgroundImage !== 'none')) {
                          break;
                        }
                      }
                    }
                  }
                  if (!hitRGB) {
                    failed = true;
                    break;
                  }
                  probeMatches.push(hitRGB);
                }
              }

              if (!failed && probeMatches.length === probeXs.length * probeYs.length) {
                const ref = probeMatches[2];
                let consistent = true;
                for (let i = 0; i < probeMatches.length; i++) {
                  if (colorDiffMax(probeMatches[i], ref) > 10) {
                    consistent = false;
                    break;
                  }
                }
                if (consistent) {
                  matchedRGB = ref;
                }
              }

              let effectiveFixedRGB = matchedRGB;
              if (matchedRGB && matchedRGB.length > 3 && matchedRGB[3] < 0.99) {
                let baseBg = [255, 255, 255];
                for (const bgEl of [document.body, document.documentElement]) {
                  if (!bgEl) continue;
                  try {
                    const bgRGBA = parseBgRGBA(window.getComputedStyle(bgEl).backgroundColor);
                    if (bgRGBA && bgRGBA[3] >= 0.85) {
                      baseBg = [bgRGBA[0], bgRGBA[1], bgRGBA[2]];
                      break;
                    }
                  } catch (_) {}
                }
                const a = matchedRGB[3];
                effectiveFixedRGB = [
                  Math.round(matchedRGB[0] * a + baseBg[0] * (1 - a)),
                  Math.round(matchedRGB[1] * a + baseBg[1] * (1 - a)),
                  Math.round(matchedRGB[2] * a + baseBg[2] * (1 - a)),
                  1
                ];
              }
              notify(!!matchedRGB, matchedRGB);
              if (typeof sxTopInset.setFixedEdgeColor === 'function') {
                sxTopInset.setFixedEdgeColor(effectiveFixedRGB || null);
              }

              // Always report true page canvas background (from body/html, never skipping when a fixed
              // header exists and never sampling a hero banner image) so zoom-out overshoot & backdrop
              // reveal always match the page canvas instead of flashing a sampled hero/header color.
              if (typeof reportPageBg === 'function') {
                const checkBg = function(el) {
                  if (!el) return null;
                  let cs;
                  try { cs = window.getComputedStyle(el); } catch (_) { return null; }
                  if (!cs) return null;
                  const rgba = parseBgRGBA(cs.backgroundColor);
                  return (rgba && rgba[3] >= 0.85) ? rgba : null;
                };
                let bgRGB = checkBg(document.body) || checkBg(document.documentElement);
                if (!bgRGB) {
                  let csRoot = null;
                  try { csRoot = document.documentElement ? window.getComputedStyle(document.documentElement) : null; } catch (_) {}
                  const isDarkScheme = csRoot && typeof csRoot.colorScheme === 'string' &&
                      csRoot.colorScheme.indexOf('dark') !== -1 && csRoot.colorScheme.indexOf('light') === -1;
                  bgRGB = isDarkScheme ? [18, 18, 18, 1] : [255, 255, 255, 1];
                }
                if (bgRGB) {
                  const bgKey = bgRGB[0] + ',' + bgRGB[1] + ',' + bgRGB[2];
                  if (bgKey !== lastPageBgKey) {
                    lastPageBgKey = bgKey;
                    reportPageBg(bgRGB[0] / 255, bgRGB[1] / 255, bgRGB[2] / 255);
                  }
                }
              }
            } catch (_) {}
          }

          let rafPending = false;
          let scrollSettleTimer = 0;
          let mutDebounceTimer = 0;
          let lastScrollProbeAt = 0;
          function scheduleProbe() {
            const vv = window.visualViewport;
            if (vv && vv.scale > 1.01) return;
            if (rafPending) return;
            rafPending = true;
            requestAnimationFrame(function() {
              rafPending = false;
              probeFixedHeader(sxTopInset.isScrolling());
            });
          }
          // Run a fast light-DOM check throttled at >=300ms near top of scroll so docking sticky bars
          // (like Apple's localnav) update promptly, while skipping expensive hit-tests during deep feed flings.
          function scheduleScrollProbe() {
            sxTopInset.noteScroll();
            const now = performance.now();
            const sy = window.scrollY || 0;
            if ((sy < 400 || lastKey === '0') && (now - lastScrollProbeAt >= 300)) {
              lastScrollProbeAt = now;
              requestAnimationFrame(function() { probeFixedHeader(true); });
            }
            if (scrollSettleTimer) clearTimeout(scrollSettleTimer);
            scrollSettleTimer = setTimeout(function() {
              scrollSettleTimer = 0;
              requestAnimationFrame(function() { probeFixedHeader(false); });
            }, 140);
          }
          function scheduleMutationProbe() {
            if (sxTopInset.isScrolling()) return;
            if (mutDebounceTimer) return;
            mutDebounceTimer = setTimeout(function() {
              mutDebounceTimer = 0;
              if (!sxTopInset.isScrolling()) scheduleProbe();
            }, 300);
          }

          sxTopInset.onInsetChanged = scheduleProbe;
          sxTopInset.onShiftedChanged = function() {
            probeFixedHeader(false);
          };
          sxTopInset.probeNow = function() { probeFixedHeader(false); };
          // A page restored from the back/forward cache keeps this closure's dedupe state, but the toolbar has
          // shown other pages since: report its colours again.
          sxTopInset.forgetReported = function() { lastKey = ''; lastPageBgKey = ''; };
          window.addEventListener('load', scheduleProbe, { passive: true });
          window.addEventListener('pageshow', function() {
            // Always re-sync with browser on BFCache restore so stale fixedHeaderColor never persists.
            lastKey = '';
            scheduleProbe();
          }, { passive: true });
          window.addEventListener('scroll', scheduleScrollProbe, { passive: true });
          window.addEventListener('resize', scheduleProbe, { passive: true });
          window.addEventListener('popstate', scheduleProbe, { passive: true });
          window.addEventListener('hashchange', scheduleProbe, { passive: true });
          if (window.visualViewport) {
            window.visualViewport.addEventListener('resize', scheduleProbe, { passive: true });
            window.visualViewport.addEventListener('scroll', scheduleProbe, { passive: true });
          }
          window.addEventListener('yt-navigate-finish', scheduleProbe, { passive: true });
          const attachHeaderObserver = function() {
            if (!document.body || typeof MutationObserver === 'undefined') return;
            try {
              const mo = new MutationObserver(function(records) {
                if (sxTopInset.isScrolling()) return;
                for (let i = 0; i < records.length; i++) {
                  const rec = records[i];
                  const t = rec.target;
                  if (!t) continue;
                  if (rec.type === 'childList') {
                    if (rec.addedNodes && rec.addedNodes.length > 0) {
                      for (let j = 0; j < rec.addedNodes.length; j++) {
                        const n = rec.addedNodes[j];
                        if (n && n.nodeType === 1) {
                          const tag = n.tagName;
                          if (tag !== 'IFRAME' && tag !== 'SCRIPT' && tag !== 'STYLE' && tag !== 'LINK' && tag !== 'META' && tag !== 'NOSCRIPT') {
                            scheduleMutationProbe();
                            return;
                          }
                        }
                      }
                    }
                  } else if (rec.type === 'attributes') {
                    scheduleMutationProbe();
                    return;
                  }
                }
              });
              // Observe direct children & attributes of body/documentElement and top-level header/nav
              // elements only (zero subtree:true, avoiding Blink MutationRecord churn across the full DOM).
              mo.observe(document.body, {
                childList: true,
                subtree: false,
                attributes: true,
                attributeFilter: ['class', 'style', 'hidden']
              });
              if (document.documentElement) {
                mo.observe(document.documentElement, {
                  attributes: true,
                  attributeFilter: ['class', 'style', 'hidden']
                });
              }
              const topBars = document.querySelectorAll('header, nav');
              for (let k = 0; k < topBars.length && k < 8; k++) {
                mo.observe(topBars[k], {
                  attributes: true,
                  attributeFilter: ['class', 'style', 'hidden']
                });
              }
            } catch (_) {}
          };
          if (document.readyState === 'loading') {
            document.addEventListener('DOMContentLoaded', function() {
              attachHeaderObserver();
              scheduleProbe();
            }, { once: true, passive: true });
          } else {
            attachHeaderObserver();
          }
          setTimeout(scheduleProbe, 200);
          setTimeout(scheduleProbe, 800);
        })();

        // Native macOS Safari web form controls (zero-specificity `:where(...)` so site CSS always wins)
        // + Safari macOS 27 Liquid Glass floating HUD for standard HTML5 `<video controls>` elements.
        (function installNativeMacWebElements() {
          const proto = (window.location && window.location.protocol) || '';
          if (proto === 'devtools:' || proto === 'chrome:' || proto === 'chrome-extension:') return;

          const STYLE_ID = '__sx_native_mac_controls_style__';
          function injectNativeControlStyles() {
            try {
              const parent = document.head || document.documentElement;
              if (!parent) return;
              let style = document.getElementById(STYLE_ID);
              if (!style) {
                style = document.createElement('style');
                style.id = STYLE_ID;
                style.textContent = `
                @layer __sx_ua_controls__ {
                  :where(html) {
                    accent-color: #007AFF;
                  }
                  @media (prefers-color-scheme: dark) {
                    :where(html) { accent-color: #0A84FF; }
                  }

                  /* Native macOS 27 Safari Borderless Soft-Gray Push Buttons
                     Declared in lowest-priority @layer + 0-specificity :where(...) so all site CSS (including @layer systems like Primer/Tailwind) wins cleanly */
                  :where(button, input[type="button"], input[type="reset"]) {
                    font-family: -apple-system, BlinkMacSystemFont, "SF Pro Text", sans-serif;
                    font-size: 12px;
                    font-weight: 400;
                    line-height: 1.25;
                    color: rgba(0, 0, 0, 0.85);
                    background-color: rgba(0, 0, 0, 0.08);
                    border: 0;
                    border-radius: 5.5px;
                    padding: 2.5px 9px;
                    box-shadow: none;
                    cursor: default;
                  }
                  :where(button:active:not(:disabled), input[type="button"]:active:not(:disabled), input[type="reset"]:active:not(:disabled)) {
                    background-color: rgba(0, 0, 0, 0.14);
                  }
                  :where(button:disabled, input[type="button"]:disabled, input[type="reset"]:disabled) {
                    background-color: rgba(0, 0, 0, 0.045);
                    color: rgba(0, 0, 0, 0.30);
                  }
                  :where(input[type="submit"], button[type="submit"]) {
                    font-family: -apple-system, BlinkMacSystemFont, "SF Pro Text", sans-serif;
                    font-size: 12px;
                    font-weight: 500;
                    line-height: 1.25;
                    color: #FFFFFF;
                    background-color: #007AFF;
                    border: 0;
                    border-radius: 5.5px;
                    padding: 2.5px 10px;
                    box-shadow: none;
                    cursor: default;
                  }
                  :where(input[type="submit"]:active:not(:disabled), button[type="submit"]:active:not(:disabled)) {
                    background-color: #0066D6;
                  }
                  :where(input[type="submit"]:disabled, button[type="submit"]:disabled) {
                    background-color: rgba(0, 122, 255, 0.35);
                    color: rgba(255, 255, 255, 0.72);
                  }

                  /* Native macOS Checkboxes */
                  :where(input[type="checkbox"]) {
                    -webkit-appearance: none;
                    appearance: none;
                    width: 14px;
                    height: 14px;
                    vertical-align: -2px;
                    border-radius: 3.5px;
                    border: 0.5px solid rgba(0, 0, 0, 0.28);
                    background: linear-gradient(180deg, #FFFFFF 0%, #F4F4F6 100%);
                    box-shadow: inset 0 0.5px 1px rgba(0, 0, 0, 0.08);
                    display: inline-grid;
                    place-content: center;
                    margin: 0 4px 0 0;
                    cursor: default;
                  }
                  :where(input[type="checkbox"]:checked) {
                    border-color: #007AFF;
                    background: #007AFF url("data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 12 12'%3E%3Cpath d='M2.4 6.2l2.3 2.4 4.9-5.1' fill='none' stroke='%23ffffff' stroke-width='1.85' stroke-linecap='round' stroke-linejoin='round'/%3E%3C/svg%3E") center/10px 10px no-repeat;
                    box-shadow: none;
                  }
                  :where(input[type="checkbox"]:indeterminate) {
                    border-color: #007AFF;
                    background: #007AFF url("data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 12 12'%3E%3Cpath d='M2.8 6h6.4' stroke='%23ffffff' stroke-width='1.9' stroke-linecap='round'/%3E%3C/svg%3E") center/10px 10px no-repeat;
                    box-shadow: none;
                  }
                  :where(input[type="checkbox"]:focus-visible) {
                    outline: 3px solid rgba(0, 122, 255, 0.45);
                    outline-offset: 0px;
                  }

                  /* Native macOS Radio Buttons */
                  :where(input[type="radio"]) {
                    -webkit-appearance: none;
                    appearance: none;
                    width: 14px;
                    height: 14px;
                    vertical-align: -2px;
                    border-radius: 50%;
                    border: 0.5px solid rgba(0, 0, 0, 0.28);
                    background: linear-gradient(180deg, #FFFFFF 0%, #F4F4F6 100%);
                    box-shadow: inset 0 0.5px 1px rgba(0, 0, 0, 0.08);
                    margin: 0 4px 0 0;
                    cursor: default;
                  }
                  :where(input[type="radio"]:checked) {
                    border: 4.5px solid #007AFF;
                    background: #FFFFFF;
                    box-shadow: none;
                  }
                  :where(input[type="radio"]:focus-visible) {
                    outline: 3px solid rgba(0, 122, 255, 0.45);
                    outline-offset: 0px;
                  }
                  :where(input[type="checkbox"]:disabled, input[type="radio"]:disabled) {
                    opacity: 0.45;
                  }

                  /* Native macOS 27 Tahoe Pill Popup Dropdown Lists (preserves native NSMenu popup!) */
                  :where(select:not([multiple]):not([size])) {
                    -webkit-appearance: none;
                    appearance: none;
                    font-family: -apple-system, BlinkMacSystemFont, "SF Pro Text", sans-serif;
                    font-size: 13px;
                    line-height: 1.3;
                    height: auto;
                    color: rgba(0, 0, 0, 0.85);
                    background-color: rgba(0, 0, 0, 0.08);
                    background-image: url("data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='10' height='12' viewBox='0 0 10 12'%3E%3Cpath d='M2.5 4.4L5 1.9l2.5 2.5M2.5 7.6L5 10.1l2.5-2.5' fill='none' stroke='%231d1d1f' stroke-width='1.45' stroke-linecap='round' stroke-linejoin='round'/%3E%3C/svg%3E");
                    background-repeat: no-repeat;
                    background-position: right 8px center;
                    background-size: 9px 11px;
                    border: 0;
                    border-radius: 9999px;
                    padding: 3.5px 26px 3.5px 10px;
                    box-sizing: border-box;
                    box-shadow: none;
                    cursor: default;
                  }
                  :where(select:not([multiple]):not([size]):active:not(:disabled)) {
                    background-color: rgba(0, 0, 0, 0.14);
                  }
                  :where(select:not([multiple]):not([size]):disabled) {
                    background-color: rgba(0, 0, 0, 0.045);
                    color: rgba(0, 0, 0, 0.30);
                  }
                  :where(select:not([multiple]):not([size]):focus-visible) {
                    outline: 2.5px solid rgba(0, 122, 255, 0.55);
                    outline-offset: 0px;
                  }

                  /* Native macOS Text Inputs & Textareas */
                  :where(input[type="text"], input[type="search"], input[type="email"], input[type="password"], input[type="url"], input[type="number"], input[type="tel"], input:not([type]), textarea) {
                    font-family: -apple-system, BlinkMacSystemFont, "SF Pro Text", sans-serif;
                    font-size: 13px;
                    border: 0.5px solid rgba(0, 0, 0, 0.24);
                    border-top-color: rgba(0, 0, 0, 0.30);
                    border-radius: 5px;
                    padding: 1px 6px;
                  }
                  :where(textarea) {
                    padding: 4px 6px;
                  }
                  /* Strictly 0-specificity focus rings (pseudo-classes INSIDE :where) so site CSS always wins */
                  :where(input:focus-visible, textarea:focus-visible, select:focus-visible) {
                    outline: 2.5px solid rgba(0, 122, 255, 0.55);
                    outline-offset: -1px;
                  }
                  :where(button:focus:not(:focus-visible), input[type="button"]:focus:not(:focus-visible), input[type="submit"]:focus:not(:focus-visible), input[type="reset"]:focus:not(:focus-visible)) {
                    outline: none;
                  }
                  :where(button:focus-visible, input[type="button"]:focus-visible, input[type="submit"]:focus-visible, input[type="reset"]:focus-visible) {
                    outline: 2.5px solid rgba(0, 122, 255, 0.55);
                    outline-offset: 0px;
                  }

                  /* Native macOS Sliders & Progress Bars */
                  :where(input[type="range"]) {
                    -webkit-appearance: none;
                    appearance: none;
                    background: transparent;
                    height: 18px;
                  }
                  :where(input[type="range"])::-webkit-slider-runnable-track {
                    height: 4px;
                    border-radius: 2px;
                    background: rgba(0, 0, 0, 0.14);
                  }
                  :where(input[type="range"])::-webkit-slider-thumb {
                    -webkit-appearance: none;
                    width: 16px;
                    height: 16px;
                    border-radius: 50%;
                    background: #FFFFFF;
                    border: 0.5px solid rgba(0, 0, 0, 0.22);
                    box-shadow: 0 1px 2.5px rgba(0, 0, 0, 0.22);
                    margin-top: -6px;
                  }
                  :where(progress) {
                    -webkit-appearance: none;
                    appearance: none;
                    height: 6px;
                    border-radius: 3px;
                    overflow: hidden;
                  }
                  :where(progress)::-webkit-progress-bar {
                    background: rgba(0, 0, 0, 0.12);
                    border-radius: 3px;
                  }
                  :where(progress)::-webkit-progress-value {
                    background: #007AFF;
                    border-radius: 3px;
                  }

                  @media (prefers-color-scheme: dark) {
                    :where(button, input[type="button"], input[type="reset"]) {
                      color: rgba(255, 255, 255, 0.90);
                      background-color: rgba(255, 255, 255, 0.14);
                    }
                    :where(button:active:not(:disabled), input[type="button"]:active:not(:disabled), input[type="reset"]:active:not(:disabled)) {
                      background-color: rgba(255, 255, 255, 0.22);
                    }
                    :where(button:disabled, input[type="button"]:disabled, input[type="reset"]:disabled) {
                      background-color: rgba(255, 255, 255, 0.07);
                      color: rgba(255, 255, 255, 0.32);
                    }
                    :where(input[type="submit"], button[type="submit"]) {
                      background-color: #0A84FF;
                      color: #FFFFFF;
                    }
                    :where(input[type="submit"]:active:not(:disabled), button[type="submit"]:active:not(:disabled)) {
                      background-color: #0070E0;
                    }
                    :where(input[type="submit"]:disabled, button[type="submit"]:disabled) {
                      background-color: rgba(10, 132, 255, 0.35);
                      color: rgba(255, 255, 255, 0.55);
                    }
                    :where(input[type="checkbox"]:not(:checked):not(:indeterminate), input[type="radio"]:not(:checked)) {
                      background: #2C2C2E;
                      border-color: rgba(255, 255, 255, 0.24);
                      box-shadow: none;
                    }
                    :where(input[type="checkbox"]:checked) {
                      border-color: #0A84FF;
                      background: #0A84FF url("data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 12 12'%3E%3Cpath d='M2.4 6.2l2.3 2.4 4.9-5.1' fill='none' stroke='%23ffffff' stroke-width='1.85' stroke-linecap='round' stroke-linejoin='round'/%3E%3C/svg%3E") center/10px 10px no-repeat;
                      box-shadow: none;
                    }
                    :where(input[type="checkbox"]:indeterminate) {
                      border-color: #0A84FF;
                      background: #0A84FF url("data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 12 12'%3E%3Cpath d='M2.8 6h6.4' stroke='%23ffffff' stroke-width='1.9' stroke-linecap='round'/%3E%3C/svg%3E") center/10px 10px no-repeat;
                      box-shadow: none;
                    }
                    :where(input[type="radio"]:checked) {
                      border-color: #0A84FF;
                      background: #FFFFFF;
                    }
                    :where(select:not([multiple]):not([size])) {
                      color: rgba(255, 255, 255, 0.90);
                      background-color: rgba(255, 255, 255, 0.14);
                      background-image: url("data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='10' height='12' viewBox='0 0 10 12'%3E%3Cpath d='M2.5 4.4L5 1.9l2.5 2.5M2.5 7.6L5 10.1l2.5-2.5' fill='none' stroke='%23f5f5f7' stroke-width='1.45' stroke-linecap='round' stroke-linejoin='round'/%3E%3C/svg%3E");
                    }
                    :where(select:not([multiple]):not([size]):active:not(:disabled)) {
                      background-color: rgba(255, 255, 255, 0.22);
                    }
                    :where(select:not([multiple]):not([size]):disabled) {
                      background-color: rgba(255, 255, 255, 0.07);
                      color: rgba(255, 255, 255, 0.32);
                    }
                    :where(input[type="text"], input[type="search"], input[type="email"], input[type="password"], input[type="url"], input[type="number"], input[type="tel"], input:not([type]), textarea) {
                      border-color: rgba(255, 255, 255, 0.20);
                    }
                    :where(input[type="range"])::-webkit-slider-runnable-track,
                    :where(progress)::-webkit-progress-bar {
                      background: rgba(255, 255, 255, 0.18);
                    }
                    :where(progress)::-webkit-progress-value {
                      background: #0A84FF;
                    }
                  }
                }

                /* Hide Chromium's default gray <video controls> bar; embedded Shadow DOM Liquid Glass controls render inside static DOM host */
                video[data-sx-vp="1"]::-webkit-media-controls,
                video[data-sx-vp="1"]::-webkit-media-controls-enclosure,
                video[data-sx-vp="1"]::-webkit-media-controls-panel {
                  display: none !important;
                  opacity: 0 !important;
                  pointer-events: none !important;
                }
                .sx-vp-host {
                  position: relative !important;
                  line-height: 0 !important;
                  overflow: hidden !important;
                  box-sizing: border-box !important;
                  vertical-align: top;
                  max-width: 100%;
                }
                .sx-vp-host > video[data-sx-vp="1"] {
                  display: block !important;
                  margin: 0 !important;
                  max-width: 100%;
                }
                .sx-vp-host:fullscreen,
                .sx-vp-host:-webkit-full-screen {
                  width: 100vw !important;
                  height: 100vh !important;
                  max-width: 100vw !important;
                  max-height: 100vh !important;
                  margin: 0 !important;
                  border-radius: 0 !important;
                  background: #000 !important;
                  display: flex !important;
                  align-items: center !important;
                  justify-content: center !important;
                }
                .sx-vp-host:fullscreen > video[data-sx-vp="1"],
                .sx-vp-host:-webkit-full-screen > video[data-sx-vp="1"] {
                  width: 100% !important;
                  height: 100% !important;
                  max-width: 100% !important;
                  max-height: 100% !important;
                  object-fit: contain !important;
                  background: #000 !important;
                }
              `;
              }
              if (style.parentNode !== parent || parent.firstChild !== style) {
                parent.insertBefore(style, parent.firstChild);
              }
            } catch (_) {}
          }

          // === Embedded Static-Position DOM macOS Safari Video Player + Same-Origin MP4/H.264 Fallback ===
          const supportsH264 = (function() {
            try {
              const tv = document.createElement("video");
              const res = tv.canPlayType && tv.canPlayType('video/mp4; codecs="avc1.42E01E, mp4a.40.2"');
              return res === "probably" || res === "maybe";
            } catch (_) { return false; }
          })();

          function isStandaloneMediaDoc(video) {
            try {
              if (document.contentType && document.contentType.indexOf("video/") === 0) return true;
              if (document.body && document.body.children.length === 1 &&
                  (document.body.children[0] === video ||
                   (video.parentElement && video.parentElement.hasAttribute("data-sx-vp-host") && document.body.children[0] === video.parentElement))) {
                return true;
              }
            } catch (_) {}
            return false;
          }

          function stripSXParams(url) {
            if (!url || typeof url !== "string") return url;
            try {
              const abs = new URL(url, document.baseURI).href;
              const qIdx = abs.indexOf("?");
              if (qIdx < 0) return abs;
              const hIdx = abs.indexOf("#", qIdx);
              const base = abs.slice(0, qIdx);
              const query = hIdx >= 0 ? abs.slice(qIdx + 1, hIdx) : abs.slice(qIdx + 1);
              const hash = hIdx >= 0 ? abs.slice(hIdx) : "";
              const kept = query.split("&").filter(function(p) {
                return p && p !== "__sx_tc=1" && p !== "__sx_meta=1" && p.indexOf("__sx_t=") !== 0 && p.indexOf("__sx_dur=") !== 0;
              });
              return base + (kept.length ? "?" + kept.join("&") : "") + hash;
            } catch (_) { return url; }
          }

          function withSXParams(url, pairs) {
            const clean = stripSXParams(url);
            const hIdx = clean.indexOf("#");
            const base = hIdx >= 0 ? clean.slice(0, hIdx) : clean;
            const hash = hIdx >= 0 ? clean.slice(hIdx) : "";
            const extra = [];
            for (const k in pairs) {
              if (pairs[k] !== null && pairs[k] !== undefined) {
                extra.push(encodeURIComponent(k) + "=" + encodeURIComponent(String(pairs[k])));
              }
            }
            if (!extra.length) return clean;
            return base + (base.indexOf("?") >= 0 ? "&" : "?") + extra.join("&") + hash;
          }

          function resolveOriginalMediaURL(video) {
            if (video.dataset && video.dataset.sxOrigSrc) return video.dataset.sxOrigSrc;
            let raw = video.getAttribute("src") || "";
            if (!raw) {
              const srcEl = video.querySelector("source[src]");
              if (srcEl) raw = srcEl.getAttribute("src") || srcEl.src || "";
            }
            if (!raw) raw = video.currentSrc || "";
            if (!raw && document.contentType && document.contentType.indexOf("video/") === 0) {
              raw = window.location.href;
            }
            if (!raw) return "";
            return stripSXParams(raw);
          }

          function isLikelyUnsupportedFormat(url) {
            if (!url) return false;
            if (url.indexOf("http://") !== 0 && url.indexOf("https://") !== 0) return false;
            if (supportsH264) return false;
            return /\.(mp4|m4v|mov|m4a|m3u8|mpd)(\?|#|$)/i.test(url) || /[?&]format=mp4(&|#|$)/i.test(url) || /\/\/v\.redd\.it\//i.test(url);
          }

          function formatTime(sec) {
            if (!isFinite(sec) || sec < 0) return "00:00";
            const total = Math.floor(sec);
            const h = Math.floor(total / 3600);
            const m = Math.floor((total % 3600) / 60);
            const s = total % 60;
            const mm = m < 10 ? "0" + m : "" + m;
            const ss = s < 10 ? "0" + s : "" + s;
            if (h > 0) return h + ":" + mm + ":" + ss;
            return mm + ":" + ss;
          }

          const SHADOW_CSS = `
            :host {
              position: relative;
              box-sizing: border-box;
            }
            :host(.sx-vp-fs-only:not(:fullscreen):not(:-webkit-full-screen)) .hud {
              display: none !important;
            }
            .hud {
              position: absolute;
              inset: 0;
              z-index: 2;
              pointer-events: none;
              user-select: none;
              -webkit-user-select: none;
              font-family: -apple-system, BlinkMacSystemFont, "SF Pro Text", sans-serif;
            }
            .backdrop {
              position: absolute;
              inset: 0;
              pointer-events: auto;
              cursor: pointer;
            }
            .chrome {
              position: absolute;
              inset: 0;
              pointer-events: none;
              opacity: 1;
              transition: opacity 0.2s ease;
            }
            .hud.hidden .chrome {
              opacity: 0;
            }
            .hud.hidden .chrome * {
              pointer-events: none !important;
            }
            .glass {
              background: rgba(68, 68, 72, 0.34);
              backdrop-filter: blur(28px) saturate(165%);
              -webkit-backdrop-filter: blur(28px) saturate(165%);
              border: none;
              box-shadow: none;
              color: #fff;
            }
            .icon-btn {
              border: 0;
              background: transparent;
              color: #fff;
              display: inline-flex;
              align-items: center;
              justify-content: center;
              padding: 0;
              margin: 0;
              width: 32px;
              height: 32px;
              border-radius: 9999px;
              cursor: pointer;
              pointer-events: auto;
              outline: none;
              flex: 0 0 auto;
            }
            .icon-btn svg {
              display: block;
              pointer-events: none;
            }
            /* Top-left pill: Fullscreen + PiP */
            .tl-pill {
              position: absolute;
              top: 16px;
              left: 16px;
              height: 44px;
              padding: 0 11px;
              gap: 6px;
              border-radius: 22px;
              display: inline-flex;
              align-items: center;
              pointer-events: auto;
              box-sizing: border-box;
            }
            /* Top-right pill: horizontal volume slider + speaker icon */
            .tr-pill {
              position: absolute;
              top: 16px;
              right: 16px;
              height: 44px;
              width: 215px;
              padding: 0 12px 0 18px;
              gap: 10px;
              border-radius: 22px;
              display: inline-flex;
              align-items: center;
              pointer-events: auto;
              box-sizing: border-box;
            }
            /* Bottom-center full Safari pill */
            .bot-pill {
              position: absolute;
              left: 50%;
              transform: translateX(-50%);
              bottom: 16px;
              width: min(calc(100% - 36px), 840px);
              height: 48px;
              padding: 0 16px;
              gap: 10px;
              border-radius: 24px;
              display: flex;
              align-items: center;
              pointer-events: auto;
              box-sizing: border-box;
            }
            .time {
              font-size: 13.5px;
              font-weight: 500;
              font-variant-numeric: tabular-nums;
              color: rgba(255, 255, 255, 0.96);
              white-space: nowrap;
              flex: 0 0 auto;
              min-width: 42px;
              text-align: center;
            }
            .slider-wrap {
              position: relative;
              flex: 1 1 auto;
              height: 28px;
              display: flex;
              align-items: center;
              cursor: pointer;
              min-width: 48px;
              pointer-events: auto;
            }
            .slider-track {
              position: relative;
              width: 100%;
              height: 7px;
              border-radius: 9999px;
              background: rgba(255, 255, 255, 0.28);
            }
            .slider-fill {
              position: absolute;
              left: 0;
              top: 0;
              bottom: 0;
              width: 0%;
              border-radius: 9999px;
              background: #fff;
            }
            .slider-knob {
              position: absolute;
              top: 50%;
              left: 0%;
              width: 18px;
              height: 18px;
              border-radius: 50%;
              background: #fff;
              transform: translate(-50%, -50%);
              box-shadow: 0 1px 4px rgba(0, 0, 0, 0.25);
              pointer-events: none;
            }
            .tr-pill .slider-track {
              height: 6.5px;
            }
            .tr-pill .slider-knob {
              width: 17px;
              height: 17px;
            }
            .stats-box {
              display: none;
              position: absolute;
              top: 50%;
              left: 50%;
              transform: translate(-50%, -50%);
              padding: 13px 18px;
              border-radius: 14px;
              background: rgba(58, 58, 66, 0.44);
              -webkit-backdrop-filter: blur(22px) saturate(160%);
              backdrop-filter: blur(22px) saturate(160%);
              border: none;
              box-shadow: 0 10px 28px rgba(0, 0, 0, 0.28);
              color: #FFFFFF;
              font-size: 12.5px;
              line-height: 1.48;
              font-variant-numeric: tabular-nums;
              pointer-events: none;
              z-index: 25;
              min-width: 220px;
              max-width: 340px;
            }
            .stats-table {
              border-collapse: collapse;
              width: 100%;
            }
            .stats-k {
              font-weight: 700;
              text-align: right;
              padding: 1px 10px 1px 0;
              color: rgba(255, 255, 255, 0.96);
              white-space: nowrap;
            }
            .stats-v {
              font-weight: 400;
              text-align: left;
              padding: 1px 0;
              color: rgba(255, 255, 255, 0.94);
              white-space: nowrap;
            }
            .stats-box.open {
              display: block;
            }
            /* Compact bottom-left rounded-square Play/Pause button (matches Safari thumbnail player) */
            .compact-play {
              display: none;
              position: absolute;
              left: 8px;
              bottom: 8px;
              width: 50px;
              height: 50px;
              border-radius: 15px;
              align-items: center;
              justify-content: center;
              padding: 0;
              cursor: pointer;
              pointer-events: auto;
              outline: none;
              transform-origin: bottom left;
            }
            .hud.compact .tl-pill {
              top: 8px;
              left: 8px;
              height: 44px;
              padding: 0 12px;
              gap: 10px;
              border-radius: 22px;
              transform-origin: top left;
            }
            .hud.compact .tl-pill .icon-btn {
              width: 32px;
              height: 32px;
            }
            .hud.compact .tr-pill,
            .hud.compact .bot-pill {
              display: none !important;
            }
            .hud.compact .compact-play {
              display: flex;
            }
            .hud.narrow .time,
            .hud.narrow .btn-back,
            .hud.narrow .btn-fwd {
              display: none !important;
            }
            .spinner {
              position: absolute;
              left: 50%;
              top: 50%;
              width: 34px;
              height: 34px;
              margin: -17px 0 0 -17px;
              border-radius: 50%;
              border: 3px solid rgba(255, 255, 255, 0.28);
              border-top-color: #fff;
              animation: sxspin 0.75s linear infinite;
              opacity: 0;
              pointer-events: none;
              z-index: 3;
              transition: opacity 0.15s ease;
            }
            .hud.loading .spinner {
              opacity: 1;
            }
            @keyframes sxspin {
              to { transform: rotate(360deg); }
            }
          `;

          const ICON_PLAY = '<svg width="19" height="19" viewBox="0 0 24 24" fill="currentColor"><path d="M7.5 4.8v14.4c0 .8.88 1.3 1.56.86l11.2-7.2a1 1 0 0 0 0-1.72l-11.2-7.2A1 1 0 0 0 7.5 4.8z"/></svg>';
          const ICON_PAUSE = '<svg width="19" height="19" viewBox="0 0 24 24" fill="currentColor"><rect x="6" y="4.5" width="4.4" height="15" rx="1.4"/><rect x="13.6" y="4.5" width="4.4" height="15" rx="1.4"/></svg>';
          const ICON_BACK15 = '<svg width="21" height="21" viewBox="0 0 24 24"><path fill="none" stroke="currentColor" stroke-width="1.8" stroke-linecap="round" stroke-linejoin="round" d="M12 5a7 7 0 1 1-6.32 4M12 5V2.2L8.8 5.1 12 7.8"/><text x="12" y="15.3" text-anchor="middle" font-size="7.4" font-weight="700" fill="currentColor">15</text></svg>';
          const ICON_FWD15 = '<svg width="21" height="21" viewBox="0 0 24 24"><path fill="none" stroke="currentColor" stroke-width="1.8" stroke-linecap="round" stroke-linejoin="round" d="M12 5a7 7 0 1 0 6.32 4M12 5V2.2l3.2 2.9L12 7.8"/><text x="12" y="15.3" text-anchor="middle" font-size="7.4" font-weight="700" fill="currentColor">15</text></svg>';
          const ICON_FS = '<svg width="20" height="20" viewBox="0 0 24 24"><path fill="none" stroke="currentColor" stroke-width="2.1" stroke-linecap="round" stroke-linejoin="round" d="M10 4H4v6M4 4l6.5 6.5M14 20h6v-6M20 20l-6.5-6.5"/></svg>';
          const ICON_PIP = '<svg width="21" height="21" viewBox="0 0 24 24"><rect x="2.5" y="4.5" width="19" height="14.5" rx="2.6" fill="none" stroke="currentColor" stroke-width="1.9"/><rect x="11.5" y="11" width="7.8" height="5.6" rx="1.3" fill="currentColor"/><path fill="none" stroke="currentColor" stroke-width="1.7" stroke-linecap="round" stroke-linejoin="round" d="M6.5 8.2l3 3M9.5 8.2v3h-3"/></svg>';
          const ICON_VOL = '<svg width="19" height="19" viewBox="0 0 24 24"><path fill="currentColor" d="M11 5.5L6.5 9.2H3.5v5.6h3L11 18.5v-13z"/><path fill="none" stroke="currentColor" stroke-width="1.9" stroke-linecap="round" d="M15 8.8a4.6 4.6 0 0 1 0 6.4M17.8 6.2a8.2 8.2 0 0 1 0 11.6"/></svg>';
          const ICON_MUTE = '<svg width="19" height="19" viewBox="0 0 24 24"><path fill="currentColor" d="M11 5.5L6.5 9.2H3.5v5.6h3L11 18.5v-13z"/><path fill="none" stroke="currentColor" stroke-width="1.9" stroke-linecap="round" d="M15.5 9.2l5 5.6M20.5 9.2l-5 5.6"/></svg>';
          const ICON_MORE = '<svg width="18" height="18" viewBox="0 0 24 24"><path fill="none" stroke="currentColor" stroke-width="1.9" stroke-linecap="round" stroke-linejoin="round" d="M6 7l5 5-5 5M13 7l5 5-5 5"/></svg>';

          const embeddedVideos = new WeakSet();
          const bareFallbackVideos = new WeakSet();

          // Videos WITHOUT the `controls` attribute (autoplay/background video, custom-control players) get no HUD, but
          // they must still fall back to the same-origin transcode when the engine cannot decode their H.264/AAC.
          function installBareTranscodeFallback(video) {
            if (!video || bareFallbackVideos.has(video) || supportsH264) return;
            bareFallbackVideos.add(video);
            const fallback = function(force) {
              try {
                if (!force) {
                  const err = video.error;
                  if (!err || (err.code !== 3 && err.code !== 4)) return;
                }
                const orig = resolveOriginalMediaURL(video);
                if (!orig || (orig.indexOf("http://") !== 0 && orig.indexOf("https://") !== 0)) return;
                if ((video.currentSrc || video.src || "").indexOf("__sx_tc=1") >= 0) return;  // already the transcode
                const wasPlaying = !video.paused || video.autoplay;
                video.dataset.sxOrigSrc = orig;
                try {
                  const sources = video.querySelectorAll("source");
                  for (let i = 0; i < sources.length; i++) sources[i].remove();
                } catch (_) {}
                video.src = withSXParams(orig, { __sx_tc: 1 });
                video.load();
                if (wasPlaying) {
                  const p = video.play();
                  if (p && p.catch) p.catch(function() {});
                }
              } catch (_) {}
            };
            const checkNoVideoTrack = function() {
              if (video.readyState >= 1 && video.videoWidth === 0 && isLikelyUnsupportedFormat(resolveOriginalMediaURL(video))) {
                fallback(true);
              }
            };
            video.addEventListener("error", function() { fallback(false); });
            video.addEventListener("loadedmetadata", checkNoVideoTrack);
            if (video.error) fallback(false);
            else checkNoVideoTrack();
          }

          function embedVideoPlayer(video, forceForFullscreen) {
            if (!video || !video.isConnected) return null;
            if (embeddedVideos.has(video)) {
              const existingHost = (video.parentElement && video.parentElement.classList && video.parentElement.classList.contains("sx-vp-host"))
                ? video.parentElement : null;
              if (existingHost && video.hasAttribute("controls")) {
                existingHost.classList.remove("sx-vp-fs-only");
              }
              return existingHost;
            }
            if (!forceForFullscreen && !video.hasAttribute("controls")) { installBareTranscodeFallback(video); return null; }
            if (!video.parentNode) return null;
            injectNativeControlStyles();
            embeddedVideos.add(video);

            const cs = window.getComputedStyle ? window.getComputedStyle(video) : null;
            const standalone = isStandaloneMediaDoc(video);

            const host = document.createElement("div");
            host.className = video.hasAttribute("controls") ? "sx-vp-host" : "sx-vp-host sx-vp-fs-only";
            host.setAttribute("data-sx-vp-host", "1");

            if (standalone) {
              host.style.position = "fixed";
              host.style.inset = "0";
              host.style.display = "flex";
              host.style.alignItems = "center";
              host.style.justifyContent = "center";
              host.style.width = "100vw";
              host.style.height = "100vh";
              host.style.background = "#000";
              video.style.width = "100%";
              video.style.height = "100%";
              video.style.objectFit = "contain";
              video.style.background = "#000";
              if (document.body) {
                document.body.style.margin = "0";
                document.body.style.background = "#000";
                document.body.style.overflow = "hidden";
              }
            } else if (cs) {
              const disp = cs.display || "inline-block";
              host.style.display = (disp === "block" || disp === "flex" || disp === "grid") ? "block" : "inline-block";
              if (cs.marginTop && cs.marginTop !== "0px") host.style.marginTop = cs.marginTop;
              if (cs.marginRight && cs.marginRight !== "0px") host.style.marginRight = cs.marginRight;
              if (cs.marginBottom && cs.marginBottom !== "0px") host.style.marginBottom = cs.marginBottom;
              if (cs.marginLeft && cs.marginLeft !== "0px") host.style.marginLeft = cs.marginLeft;
              if (cs.borderRadius && cs.borderRadius !== "0px") host.style.borderRadius = cs.borderRadius;
              if (cs.float && cs.float !== "none") host.style.cssFloat = cs.float;
            } else {
              host.style.display = "inline-block";
            }

            video.setAttribute("data-sx-vp", "1");
            video.parentNode.insertBefore(host, video);
            host.appendChild(video);

            const shadow = host.attachShadow({ mode: "closed" });
            shadow.innerHTML =
              "<style>" + SHADOW_CSS + "</style>" +
              "<slot></slot>" +
              '<div class="hud">' +
                '<div class="backdrop"></div>' +
                '<div class="spinner"></div>' +
                '<div class="chrome">' +
                  '<div class="tl-pill glass">' +
                    '<button class="icon-btn btn-fs" type="button" aria-label="Fullscreen">' + ICON_FS + '</button>' +
                    '<button class="icon-btn btn-pip" type="button" aria-label="Picture in Picture">' + ICON_PIP + '</button>' +
                  '</div>' +
                  '<div class="tr-pill glass">' +
                    '<div class="slider-wrap vol-slider">' +
                      '<div class="slider-track"><div class="slider-fill vol-fill"></div><div class="slider-knob vol-knob"></div></div>' +
                    '</div>' +
                    '<button class="icon-btn vol-btn" type="button" aria-label="Mute">' + ICON_VOL + '</button>' +
                  '</div>' +
                  '<button class="compact-play glass" type="button" aria-label="Play">' + ICON_PLAY + '</button>' +
                  '<div class="bot-pill glass">' +
                    '<button class="icon-btn btn-back" type="button" aria-label="Back 15 seconds">' + ICON_BACK15 + '</button>' +
                    '<button class="icon-btn btn-play" type="button" aria-label="Play">' + ICON_PLAY + '</button>' +
                    '<button class="icon-btn btn-fwd" type="button" aria-label="Forward 15 seconds">' + ICON_FWD15 + '</button>' +
                    '<span class="time t-cur">00:00</span>' +
                    '<div class="slider-wrap scrub-slider">' +
                      '<div class="slider-track"><div class="slider-fill scrub-fill"></div><div class="slider-knob scrub-knob"></div></div>' +
                    '</div>' +
                    '<span class="time t-dur">00:00</span>' +
                    '<button class="icon-btn speed-btn" type="button" aria-label="More Options">' + ICON_MORE + '</button>' +
                  '</div>' +
                  '<div class="stats-box glass"></div>' +
                '</div>' +
              '</div>';

            const hud = shadow.querySelector(".hud");
            if (standalone) hud.classList.add("standalone");
            const backdrop = shadow.querySelector(".backdrop");
            const btnFs = shadow.querySelector(".btn-fs");
            const btnPip = shadow.querySelector(".btn-pip");
            const btnBack = shadow.querySelector(".btn-back");
            const btnPlay = shadow.querySelector(".btn-play");
            const btnCompactPlay = shadow.querySelector(".compact-play");
            const btnFwd = shadow.querySelector(".btn-fwd");
            const btnSpeed = shadow.querySelector(".speed-btn");
            const statsBox = shadow.querySelector(".stats-box");
            const tCur = shadow.querySelector(".t-cur");
            const tDur = shadow.querySelector(".t-dur");
            const scrubSlider = shadow.querySelector(".scrub-slider");
            const scrubFill = shadow.querySelector(".scrub-fill");
            const scrubKnob = shadow.querySelector(".scrub-knob");
            const volSlider = shadow.querySelector(".vol-slider");
            const volFill = shadow.querySelector(".vol-fill");
            const volKnob = shadow.querySelector(".vol-knob");
            const volBtn = shadow.querySelector(".vol-btn");

            let isScrubbing = false;
            let isDraggingVol = false;
            let isMenuOpen = false;
            let showStats = false;
            let autoHideTimer = 0;

            let transcoded = false;
            let transcodeInFlight = false;
            let seekOffset = 0;
            let knownDuration = 0;
            let metaFetched = false;

            let scrubPendingSec = null;

            function getEffectiveDuration() {
              if (knownDuration > 0) return knownDuration;
              if (isFinite(video.duration) && video.duration > 0) return seekOffset + video.duration;
              return 0;
            }

            function getEffectiveTime() {
              if (scrubPendingSec !== null) return scrubPendingSec;
              const ct = isFinite(video.currentTime) ? video.currentTime : 0;
              if (transcoded && seekOffset > 0) {
                return seekOffset + ct;
              }
              return ct;
            }

            function isInSeekableRange(localSec) {
              if (!isFinite(localSec) || localSec < 0) return false;
              try {
                for (let i = 0; i < video.seekable.length; i++) {
                  const s = video.seekable.start(i);
                  const e = video.seekable.end(i);
                  if (isFinite(e) && localSec >= s - 0.05 && localSec <= e + 0.05) {
                    return true;
                  }
                }
              } catch (_) {}
              return false;
            }

            function fetchMetaDuration(origUrl) {
              if (metaFetched) return;
              metaFetched = true;
              const metaUrl = withSXParams(origUrl, { __sx_meta: 1 });
              fetch(metaUrl).then(function(r) { return r.json(); }).then(function(data) {
                if (data && isFinite(data.duration) && data.duration > 0) {
                  knownDuration = data.duration;
                  syncUI();
                }
              }).catch(function() {});
            }

            function startTranscode(startSec, autoPlay) {
              const origUrl = resolveOriginalMediaURL(video);
              if (!origUrl || (origUrl.indexOf("http://") !== 0 && origUrl.indexOf("https://") !== 0)) return false;
              video.dataset.sxOrigSrc = origUrl;
              transcoded = true;
              transcodeInFlight = true;
              seekOffset = Math.max(0, startSec || 0);
              hud.classList.add("loading");
              fetchMetaDuration(origUrl);

              const params = { __sx_tc: 1 };
              if (seekOffset > 0.05) params.__sx_t = seekOffset.toFixed(2);
              const proxyUrl = withSXParams(origUrl, params);

              try {
                const sources = video.querySelectorAll("source");
                for (let i = 0; i < sources.length; i++) sources[i].remove();
              } catch (_) {}
              video.src = proxyUrl;
              video.load();
              if (autoPlay) {
                const p = video.play();
                if (p && p.catch) p.catch(function() {});
              }
              return true;
            }

            function cancelAutoHide() {
              if (autoHideTimer) { clearTimeout(autoHideTimer); autoHideTimer = 0; }
            }

            function scheduleAutoHide(ms) {
              cancelAutoHide();
              if (video.paused || video.ended || isScrubbing || isDraggingVol || isMenuOpen) {
                hud.classList.remove("hidden");
                return;
              }
              autoHideTimer = setTimeout(function() {
                if (!video.paused && !video.ended && !isScrubbing && !isDraggingVol && !isMenuOpen) {
                  hud.classList.add("hidden");
                }
              }, ms || 2200);
            }

            function updateLayoutMetrics() {
              const r = host.getBoundingClientRect();
              const w = r.width || 0;
              const h = r.height || 0;
              if (w < 10 || h < 10) return;
              const compact = (w < 360 || h < 180);
              hud.classList.toggle("compact", compact);
              hud.classList.toggle("narrow", !compact && w < 520);
              const tlPill = shadow.querySelector(".tl-pill");
              if (compact) {
                const s = Math.min(1, Math.max(0.65, (h - 20) / 100));
                if (tlPill) tlPill.style.transform = s < 0.99 ? ("scale(" + s.toFixed(3) + ")") : "";
                btnCompactPlay.style.transform = s < 0.99 ? ("scale(" + s.toFixed(3) + ")") : "";
              } else {
                if (tlPill) tlPill.style.transform = "";
                btnCompactPlay.style.transform = "";
              }
            }

            function syncUI() {
              const paused = !!(video.paused || video.ended);
              const icon = paused ? ICON_PLAY : ICON_PAUSE;
              btnPlay.innerHTML = icon;
              btnCompactPlay.innerHTML = icon;
              btnPlay.setAttribute("aria-label", paused ? "Play" : "Pause");
              btnCompactPlay.setAttribute("aria-label", paused ? "Play" : "Pause");

              const dur = getEffectiveDuration();
              const cur = Math.min(dur > 0 ? dur : Infinity, getEffectiveTime());
              tCur.textContent = formatTime(cur);
              tDur.textContent = formatTime(dur);
              const pct = (dur > 0) ? Math.max(0, Math.min(100, (cur / dur) * 100)) : 0;
              scrubFill.style.width = pct.toFixed(2) + "%";
              scrubKnob.style.left = pct.toFixed(2) + "%";

              const effVol = video.muted ? 0 : (isFinite(video.volume) ? video.volume : 1);
              const vpct = Math.round(effVol * 100);
              volBtn.innerHTML = (video.muted || effVol <= 0.001) ? ICON_MUTE : ICON_VOL;
              volFill.style.width = vpct + "%";
              volKnob.style.left = vpct + "%";

              if (showStats) {
                const srcUrl = resolveOriginalMediaURL(video) || "";
                const isBlobOrMse = srcUrl.startsWith("blob:") || srcUrl.startsWith("data:") || (!srcUrl && video.srcObject != null);
                const sourceType = isBlobOrMse ? "MediaSource" : "File";

                const rect = video.getBoundingClientRect();
                const vwCss = Math.round(rect.width || video.clientWidth || 0);
                const vhCss = Math.round(rect.height || video.clientHeight || 0);
                const dpr = Math.max(1, Math.round((window.devicePixelRatio || 1) * 100) / 100);
                const viewportText = (vwCss && vhCss)
                  ? (vwCss + "\u00d7" + vhCss + " (" + dpr + "\u00d7)")
                  : "\u2014";

                let totalFrames = 0;
                let droppedFrames = 0;
                if (typeof video.getVideoPlaybackQuality === "function") {
                  try {
                    const q = video.getVideoPlaybackQuality();
                    if (q) {
                      totalFrames = q.totalVideoFrames || 0;
                      droppedFrames = q.droppedVideoFrames || 0;
                    }
                  } catch (_) {}
                } else {
                  totalFrames = video.webkitDecodedFrameCount || 0;
                  droppedFrames = video.webkitDroppedFrameCount || 0;
                }
                const framesText = droppedFrames + " dropped of " + totalFrames;

                const natW = video.videoWidth || 0;
                const natH = video.videoHeight || 0;
                let fps = 30;
                if (typeof video.getVideoPlaybackQuality === "function") {
                  try {
                    const q = video.getVideoPlaybackQuality();
                    const nowMs = performance.now();
                    if (q && typeof q.totalVideoFrames === "number") {
                      if (!video.__sxFpsSample) {
                        video.__sxFpsSample = { t: nowMs, f: q.totalVideoFrames, fps: 30 };
                      } else {
                        const dtSec = (nowMs - video.__sxFpsSample.t) / 1000;
                        const df = q.totalVideoFrames - video.__sxFpsSample.f;
                        if (dtSec >= 0.4 && df >= 0) {
                          const measured = Math.round(df / dtSec);
                          if (measured >= 1 && measured <= 240) {
                            video.__sxFpsSample.fps = measured;
                          }
                          video.__sxFpsSample.t = nowMs;
                          video.__sxFpsSample.f = q.totalVideoFrames;
                        }
                      }
                      fps = video.__sxFpsSample.fps || 30;
                    }
                  } catch (_) {}
                }
                const resolutionText = (natW && natH)
                  ? (natW + "\u00d7" + natH + " (" + fps + "fps)")
                  : "\u2014";

                let codecText = "";
                try {
                  const sEl = video.querySelector("source[type]");
                  if (sEl) {
                    const tAttr = sEl.getAttribute("type") || "";
                    const m = tAttr.match(/codecs\s*=\s*["']?([^"';]+)/i);
                    if (m && m[1]) codecText = m[1].trim();
                  }
                } catch (_) {}
                if (!codecText) {
                  const low = srcUrl.toLowerCase();
                  if (low.includes(".mp4") || low.includes(".m4v") || low.includes(".mov")) codecText = "avc1.640033";
                  else if (low.includes(".webm")) codecText = "vp9";
                  else if (low.includes(".ogg") || low.includes(".ogv")) codecText = "theora";
                  else codecText = "avc1.640033";
                }

                const colorText = "bt709 / bt709 / bt709";

                const esc = function(x) {
                  return String(x)
                    .replace(/&/g, "&amp;")
                    .replace(/</g, "&lt;")
                    .replace(/>/g, "&gt;")
                    .replace(/"/g, "&quot;");
                };
                const rows = [
                  ["Source", sourceType],
                  ["Viewport", viewportText],
                  ["Frames", framesText],
                  ["Resolution", resolutionText],
                  ["Codecs", codecText],
                  ["Color", colorText]
                ];
                let html = '<table class="stats-table">';
                for (let i = 0; i < rows.length; i++) {
                  html += '<tr><td class="stats-k">' + esc(rows[i][0]) + '</td><td class="stats-v">' + esc(rows[i][1]) + '</td></tr>';
                }
                html += '</table>';
                statsBox.innerHTML = html;
              }
            }

            function togglePlay() {
              hud.classList.remove("hidden");
              if (video.paused || video.ended) {
                if (!transcoded && isLikelyUnsupportedFormat(resolveOriginalMediaURL(video))) {
                  startTranscode(0, true);
                  return;
                }
                const p = video.play();
                if (p && p.catch) {
                  p.catch(function() {
                    if (!transcoded) startTranscode(0, true);
                  });
                }
              } else {
                video.pause();
              }
            }

            function seekToSeconds(targetSec) {
              const dur = getEffectiveDuration();
              const clamped = Math.max(0, dur > 0 ? Math.min(dur, targetSec) : Math.max(0, targetSec));
              if (transcoded) {
                const localTarget = clamped - seekOffset;
                if (localTarget >= 0 && isInSeekableRange(localTarget)) {
                  try { video.currentTime = localTarget; } catch (_) {}
                  syncUI();
                  return;
                }
                startTranscode(clamped, !video.paused);
                syncUI();
                return;
              }
              try { video.currentTime = clamped; } catch (_) {}
              syncUI();
            }

            btnPlay.addEventListener("click", function(e) { e.stopPropagation(); togglePlay(); scheduleAutoHide(2200); });
            btnCompactPlay.addEventListener("click", function(e) { e.stopPropagation(); togglePlay(); scheduleAutoHide(2200); });
            btnBack.addEventListener("click", function(e) { e.stopPropagation(); seekToSeconds(getEffectiveTime() - 15); scheduleAutoHide(2200); });
            btnFwd.addEventListener("click", function(e) { e.stopPropagation(); seekToSeconds(getEffectiveTime() + 15); scheduleAutoHide(2200); });
            btnFs.addEventListener("click", function(e) {
              e.stopPropagation();
              if (document.fullscreenElement) {
                document.exitFullscreen().catch(function() {});
              } else if (host.requestFullscreen) {
                host.requestFullscreen().catch(function() {
                  if (video.requestFullscreen) video.requestFullscreen().catch(function() {});
                });
              }
            });
            btnPip.addEventListener("click", function(e) {
              e.stopPropagation();
              if (document.pictureInPictureElement === video) {
                document.exitPictureInPicture().catch(function() {});
              } else if (video.requestPictureInPicture) {
                video.requestPictureInPicture().catch(function() {});
              }
            });
            btnSpeed.addEventListener("click", function(e) {
              e.stopPropagation();
              window.__sxActiveVideoMenu = {
                setRate: function(r) {
                  video.playbackRate = r;
                  syncUI();
                },
                toggleStats: function() {
                  showStats = !showStats;
                  statsBox.classList.toggle("open", showStats);
                  syncUI();
                }
              };
              const r = btnSpeed.getBoundingClientRect();
              if (typeof reportNativeVideo === "function") {
                reportNativeVideo("menu", JSON.stringify({ rate: video.playbackRate || 1, showStats: showStats }), r.right, r.top, r.width, r.height, true, false);
              }
              scheduleAutoHide(2200);
            });
            volBtn.addEventListener("click", function(e) {
              e.stopPropagation();
              video.muted = !video.muted;
              if (!video.muted && video.volume === 0) video.volume = 0.7;
              syncUI();
              scheduleAutoHide(2200);
            });

            backdrop.addEventListener("click", function(e) {
              e.stopPropagation();
              togglePlay();
              scheduleAutoHide(2200);
            });
            backdrop.addEventListener("dblclick", function(e) {
              e.stopPropagation();
              if (document.fullscreenElement) {
                document.exitFullscreen().catch(function() {});
              } else if (host.requestFullscreen) {
                host.requestFullscreen().catch(function() {});
              }
            });

            function applyScrubEvent(e, commit) {
              const r = scrubSlider.getBoundingClientRect();
              if (r.width <= 0) return;
              const frac = Math.max(0, Math.min(1, (e.clientX - r.left) / r.width));
              const dur = getEffectiveDuration();
              if (dur > 0) {
                const target = frac * dur;
                const localTarget = target - seekOffset;
                const canNativeSeek = !transcoded || (localTarget >= 0 && isInSeekableRange(localTarget));
                if (commit === false && !canNativeSeek) {
                  scrubPendingSec = target;
                  syncUI();
                  return;
                }
                scrubPendingSec = null;
                seekToSeconds(target);
              }
            }
            scrubSlider.addEventListener("pointerdown", function(e) {
              e.stopPropagation();
              isScrubbing = true;
              cancelAutoHide();
              try { scrubSlider.setPointerCapture(e.pointerId); } catch (_) {}
              applyScrubEvent(e, false);
            });
            scrubSlider.addEventListener("pointermove", function(e) {
              if (!isScrubbing) return;
              e.stopPropagation();
              applyScrubEvent(e, false);
            });
            scrubSlider.addEventListener("pointerup", function(e) {
              if (!isScrubbing) return;
              e.stopPropagation();
              isScrubbing = false;
              if (scrubPendingSec !== null) {
                const t = scrubPendingSec;
                scrubPendingSec = null;
                seekToSeconds(t);
              }
              scheduleAutoHide(2000);
            });

            function applyVolEvent(e) {
              const r = volSlider.getBoundingClientRect();
              if (r.width <= 0) return;
              const v = Math.max(0, Math.min(1, (e.clientX - r.left) / r.width));
              video.muted = v <= 0.001;
              video.volume = v;
              syncUI();
            }
            volSlider.addEventListener("pointerdown", function(e) {
              e.stopPropagation();
              isDraggingVol = true;
              cancelAutoHide();
              try { volSlider.setPointerCapture(e.pointerId); } catch (_) {}
              applyVolEvent(e);
            });
            volSlider.addEventListener("pointermove", function(e) {
              if (!isDraggingVol) return;
              e.stopPropagation();
              applyVolEvent(e);
            });
            volSlider.addEventListener("pointerup", function(e) {
              if (!isDraggingVol) return;
              e.stopPropagation();
              isDraggingVol = false;
              scheduleAutoHide(2000);
            });

            host.addEventListener("mouseenter", function() {
              hud.classList.remove("hidden");
              scheduleAutoHide(2200);
            });
            host.addEventListener("mousemove", function() {
              hud.classList.remove("hidden");
              scheduleAutoHide(2200);
            });
            host.addEventListener("mouseleave", function() {
              if (!video.paused && !video.ended && !isScrubbing && !isDraggingVol) {
                scheduleAutoHide(400);
              }
            });

            const checkNoVideoTrack = function() {
              if (!transcoded && video.readyState >= 1 && video.videoWidth === 0 && isLikelyUnsupportedFormat(resolveOriginalMediaURL(video))) {
                startTranscode(0, !video.paused || video.autoplay);
              }
            };
            video.addEventListener("play", function() {
              checkNoVideoTrack();
              syncUI();
              scheduleAutoHide(2200);
            }, { passive: true });
            video.addEventListener("playing", function() {
              transcodeInFlight = false;
              hud.classList.remove("loading");
              syncUI();
              scheduleAutoHide(2200);
            }, { passive: true });
            video.addEventListener("loadeddata", function() {
              transcodeInFlight = false;
              hud.classList.remove("loading");
              syncUI();
            }, { passive: true });
            video.addEventListener("waiting", function() {
              if (transcodeInFlight) hud.classList.add("loading");
            }, { passive: true });
            video.addEventListener("pause", function() {
              cancelAutoHide();
              hud.classList.remove("hidden");
              syncUI();
            }, { passive: true });
            video.addEventListener("ended", function() {
              cancelAutoHide();
              hud.classList.remove("hidden");
              hud.classList.remove("loading");
              syncUI();
            }, { passive: true });
            ["timeupdate", "durationchange", "volumechange", "loadedmetadata"].forEach(function(ev) {
              video.addEventListener(ev, syncUI, { passive: true });
            });
            video.addEventListener("loadedmetadata", checkNoVideoTrack, { passive: true });
            checkNoVideoTrack();
            video.addEventListener("error", function() {
              hud.classList.remove("loading");
              if (!transcoded && video.error && (video.error.code === 3 || video.error.code === 4)) {
                startTranscode(0, !video.paused || video.autoplay || standalone);
              }
            }, { passive: true });

            if (typeof ResizeObserver !== "undefined") {
              try {
                new ResizeObserver(updateLayoutMetrics).observe(host);
              } catch (_) {}
            }
            updateLayoutMetrics();
            syncUI();

            // On standalone MP4 media documents, proactively start same-origin transcode immediately.
            if (standalone && isLikelyUnsupportedFormat(resolveOriginalMediaURL(video))) {
              startTranscode(0, true);
            }
            return host;
          }

          sxEnsureVideoFullscreenHost = function(video) {
            if (!video || video.tagName !== "VIDEO" || !video.isConnected) return null;
            return embedVideoPlayer(video, true);
          };

          function pickPackagedMediaInfo(host) {
            try {
              const raw = host.getAttribute("packaged-media-json");
              let duration = Number(host.getAttribute("duration")) || 0;
              if (!raw) return { url: "", duration: duration };
              const pm = JSON.parse(raw);
              if (pm && pm.playbackMp4s && isFinite(Number(pm.playbackMp4s.duration)) && Number(pm.playbackMp4s.duration) > 0) {
                duration = Number(pm.playbackMp4s.duration);
              }
              const perms = (pm && pm.playbackMp4s && pm.playbackMp4s.permutations) || [];
              let best = "", bestH = 0;
              for (let i = 0; i < perms.length; i++) {
                const src = perms[i] && perms[i].source;
                const u = src && src.url;
                if (!u || (u.indexOf("http://") !== 0 && u.indexOf("https://") !== 0)) continue;
                const h = (src.dimensions && src.dimensions.height) || 0;
                if (h <= 1080 && (h > bestH || !best)) { best = u; bestH = h; }
              }
              return { url: best, duration: duration };
            } catch (_) { return { url: "", duration: 0 }; }
          }

          function hookShadowMediaHost(host) {
            if (!host || supportsH264) return;
            const video = (host.shadowRoot && host.shadowRoot.querySelector("video")) || host.querySelector("video");
            if (!video) return;
            const pmInfo = pickPackagedMediaInfo(host);
            const rawSrc = pmInfo.url || host.getAttribute("src") || video.getAttribute("src") || video.currentSrc || "";
            if (!rawSrc || (rawSrc.indexOf("http://") !== 0 && rawSrc.indexOf("https://") !== 0)) return;
            const cleanSrc = stripSXParams(rawSrc);
            if (!isLikelyUnsupportedFormat(cleanSrc)) return;
            const tcParams = { __sx_tc: 1 };
            if (pmInfo.duration > 0 && isFinite(pmInfo.duration)) {
              tcParams.__sx_dur = pmInfo.duration.toFixed(2);
            }
            const tcURL = withSXParams(cleanSrc, tcParams);
            if (video.dataset.sxTcBound === tcURL) return;
            video.dataset.sxTcBound = tcURL;
            const clearErrorOverlay = function() {
              try {
                const errEl = host.shadowRoot && host.shadowRoot.querySelector("shreddit-error-overlay");
                if (errEl) errEl.remove();
              } catch (_) {}
            };
            const swap = function(autoPlay) {
              if ((video.getAttribute("src") || "").indexOf("__sx_tc=1") >= 0) return;
              clearErrorOverlay();
              video.removeAttribute("crossorigin");
              video.src = tcURL;
              video.load();
              if (autoPlay) { const p = video.play(); if (p && p.catch) p.catch(function() {}); }
            };
            video.addEventListener("play", function() { swap(true); }, { passive: true });
            video.addEventListener("error", function() {
              if (video.error && (video.error.code === 3 || video.error.code === 4)) swap(video.autoplay || !video.paused || video.loop);
            }, { passive: true });
            const r = host.getBoundingClientRect();
            const inView = r.width > 0 && r.height > 0 && r.bottom >= -200 && r.top <= (window.innerHeight || 900) + 200;
            if (video.error || inView) {
              const cur = video.getAttribute("src") || video.currentSrc || "";
              if (video.error || !cur || cur.indexOf("blob:") === 0 || video.readyState === 0) {
                swap(video.autoplay || !video.paused || video.loop);
              }
            }
          }

          let scanRaf = 0;
          const pendingMediaNodes = new Set();
          function processMediaNode(node) {
            if (!node || node.nodeType !== 1) return;
            const tag = node.tagName;
            if (tag === "VIDEO") {
              embedVideoPlayer(node);
              return;
            }
            if (!supportsH264 && (tag === "SHREDDIT-PLAYER" || tag === "SHREDDIT-PLAYER-2")) {
              hookShadowMediaHost(node);
              return;
            }
            if (node.querySelectorAll) {
              const vids = node.querySelectorAll("video");
              for (let i = 0; i < vids.length; i++) embedVideoPlayer(vids[i]);
              if (!supportsH264) {
                const hosts = node.querySelectorAll("shreddit-player, shreddit-player-2");
                for (let j = 0; j < hosts.length; j++) hookShadowMediaHost(hosts[j]);
              }
            }
          }
          function flushPendingMediaNodes() {
            scanRaf = 0;
            try {
              if (pendingMediaNodes.size === 0) return;
              const batch = Array.from(pendingMediaNodes);
              pendingMediaNodes.clear();
              for (let i = 0; i < batch.length; i++) {
                processMediaNode(batch[i]);
              }
            } catch (_) {}
          }
          function scanVideos() {
            try {
              const vids = document.querySelectorAll("video");  // embedVideoPlayer decides: HUD for [controls], bare transcode fallback otherwise
              for (let i = 0; i < vids.length; i++) {
                embedVideoPlayer(vids[i]);
              }
              if (!supportsH264) {
                const hosts = document.querySelectorAll("shreddit-player, shreddit-player-2");
                for (let j = 0; j < hosts.length; j++) hookShadowMediaHost(hosts[j]);
              }
            } catch (_) {}
          }
          function queueMediaNode(node) {
            if (!node || node.nodeType !== 1) return;
            pendingMediaNodes.add(node);
            if (!scanRaf) scanRaf = requestAnimationFrame(flushPendingMediaNodes);
          }

          injectNativeControlStyles();
          if (document.readyState === "loading") {
            document.addEventListener("DOMContentLoaded", function() {
              injectNativeControlStyles();
              scanVideos();
            }, { once: true, passive: true });
          } else {
            scanVideos();
          }
          window.addEventListener("load", scanVideos, { passive: true });
          try {
            // Reuse sxTopInset's single childList observer with O(1) live HTMLCollection length guards
            // so pages without <video> elements pay zero extra MutationObserver or subtree scan cost.
            const liveVideos = document.getElementsByTagName("video");
            const liveShreddit1 = !supportsH264 ? document.getElementsByTagName("shreddit-player") : null;
            const liveShreddit2 = !supportsH264 ? document.getElementsByTagName("shreddit-player-2") : null;
            let lastVideoCount = liveVideos.length;
            let lastShredditCount = liveShreddit1 ? (liveShreddit1.length + liveShreddit2.length) : 0;
            let videoAttrObserver = null;
            const observedVideos = new WeakSet();
            const watchVideoAttrs = function(v) {
              if (!v || observedVideos.has(v)) return;
              observedVideos.add(v);
              if (!videoAttrObserver && typeof MutationObserver !== "undefined") {
                videoAttrObserver = new MutationObserver(function(muts) {
                  for (let i = 0; i < muts.length; i++) {
                    if (muts[i].target) queueMediaNode(muts[i].target);
                  }
                });
              }
              if (videoAttrObserver) {
                try { videoAttrObserver.observe(v, { attributes: true, attributeFilter: ["controls", "src"] }); } catch (_) {}
              }
            };
            const syncObservedVideos = function() {
              const vc = liveVideos.length;
              for (let i = 0; i < vc; i++) watchVideoAttrs(liveVideos[i]);
            };
            syncObservedVideos();
            sxTopInset.onDomChildMutation = function(addedNodes) {
              const vc = liveVideos.length;
              const sc = liveShreddit1 ? (liveShreddit1.length + liveShreddit2.length) : 0;
              if (vc === 0 && sc === 0 && lastVideoCount === 0 && lastShredditCount === 0) return;
              if (vc !== lastVideoCount || sc !== lastShredditCount) {
                lastVideoCount = vc;
                lastShredditCount = sc;
                syncObservedVideos();
                if (!scanRaf) scanRaf = requestAnimationFrame(function() { scanRaf = 0; scanVideos(); });
                return;
              }
              for (let k = 0; k < addedNodes.length; k++) {
                const n = addedNodes[k];
                if (!n || n.nodeType !== 1) continue;
                const tag = n.tagName;
                if (tag === "VIDEO") {
                  watchVideoAttrs(n);
                  queueMediaNode(n);
                } else if (!supportsH264 && (tag === "SHREDDIT-PLAYER" || tag === "SHREDDIT-PLAYER-2")) {
                  queueMediaNode(n);
                }
              }
            };
          } catch (_) {}
        })();

        let lastPtrX = -1, lastPtrY = -1;
        let lastCanUp = false, lastCanDown = false, lastCanInnerLeft = false, lastCanInnerRight = false;
        let lastInnerCheck = 0;

        function deepEventTarget(e) {
          if (e && typeof e.composedPath === 'function') {
            try {
              const p = e.composedPath();
              for (let i = 0; i < p.length; i++) {
                if (p[i] && p[i].nodeType === 1) return p[i];
              }
            } catch (_) {}
          }
          return (e && e.target && e.target.nodeType === 1) ? e.target : null;
        }

        function deepElementFromPoint(x, y) {
          let el = null;
          try { el = document.elementFromPoint(x, y); } catch (_) { return null; }
          let guard = 0;
          while (el && el.shadowRoot && el.shadowRoot.elementFromPoint && guard++ < 6) {
            let inner = null;
            try { inner = el.shadowRoot.elementFromPoint(x, y); } catch (_) { inner = null; }
            if (!inner || inner === el) break;
            el = inner;
          }
          return el;
        }

        function parentOrShadowHost(el) {
          if (!el) return null;
          if (el.parentElement) return el.parentElement;
          const rn = el.getRootNode ? el.getRootNode() : null;
          return (rn && rn.host) ? rn.host : null;
        }

        let sxShadowObSheet = null;
        const sxStyledShadowRoots = new WeakSet();
        const managedObElements = new Set();

        function ensureShadowOverscrollSheet(node) {
          try {
            const rn = node && node.getRootNode ? node.getRootNode() : null;
            if (!rn || rn === document || !rn.host || sxStyledShadowRoots.has(rn)) return;
            sxStyledShadowRoots.add(rn);
            if (!sxShadowObSheet) {
              sxShadowObSheet = new CSSStyleSheet();
              sxShadowObSheet.replaceSync(
                '[data-sx-oby]{overscroll-behavior-y:contain !important;}' +
                '[data-sx-obx]{overscroll-behavior-x:contain !important;}'
              );
            }
            const list = rn.adoptedStyleSheets || [];
            if (list.indexOf(sxShadowObSheet) === -1) {
              rn.adoptedStyleSheets = list.concat([sxShadowObSheet]);
            }
          } catch (_) {}
        }

        function setManagedObAttr(node, attr, enabled) {
          if (enabled) {
            if (!node.hasAttribute(attr)) {
              ensureShadowOverscrollSheet(node);
              node.setAttribute(attr, '');
            }
            managedObElements.add(node);
          } else if (node.hasAttribute(attr)) {
            node.removeAttribute(attr);
            if (!node.hasAttribute('data-sx-oby') && !node.hasAttribute('data-sx-obx')) {
              managedObElements.delete(node);
            }
          }
        }

        // Gives inner overflow scrollers native 120Hz compositor rubber-band elasticity whenever they have scroll room
        // in both directions or no scrollable ancestor can accept chaining in their pinned direction(s), while
        // immediately releasing containment at rest on a boundary that can chain to an ancestor (and whenever an
        // element shrinks to non-scrollable dimensions).
        function syncInnerScrollerOverscroll(targetEl) {
          try {
            if (managedObElements.size > 0) {
              managedObElements.forEach(function(m) {
                if (!m || !m.isConnected) {
                  managedObElements.delete(m);
                  return;
                }
                if ((m.scrollHeight || 0) <= (m.clientHeight || 0) + 2 && m.hasAttribute('data-sx-oby')) {
                  m.removeAttribute('data-sx-oby');
                }
                if ((m.scrollWidth || 0) <= (m.clientWidth || 0) + 2 && m.hasAttribute('data-sx-obx')) {
                  m.removeAttribute('data-sx-obx');
                }
                if (!m.hasAttribute('data-sx-oby') && !m.hasAttribute('data-sx-obx')) {
                  managedObElements.delete(m);
                }
              });
            }

            let el = targetEl;
            if (!el && lastPtrX >= 0 && lastPtrY >= 0 && document.elementFromPoint) {
              el = deepElementFromPoint(lastPtrX, lastPtrY);
            } else if (el && el.shadowRoot && lastPtrX >= 0 && lastPtrY >= 0) {
              const inner = deepElementFromPoint(lastPtrX, lastPtrY);
              if (inner) el = inner;
            }
            if (!el) return;

            const root = document.scrollingElement || document.documentElement;
            const sc = (pageScroller && pageScroller.isConnected) ? pageScroller : root;
            const body = document.body;
            const chain = [];
            let cur = el;
            let hops = 0;
            while (cur && cur !== root && cur !== sc && cur !== body && cur !== document.documentElement && hops++ < 48) {
              if (cur.nodeType === 1) chain.push(cur);
              cur = parentOrShadowHost(cur);
            }
            if (chain.length === 0) return;

            const rootCS = root && window.getComputedStyle ? window.getComputedStyle(root) : null;
            const bodyCS = body && window.getComputedStyle ? window.getComputedStyle(body) : null;
            const rootOY = rootCS ? rootCS.overflowY : 'auto';
            const bodyOY = bodyCS ? bodyCS.overflowY : 'auto';
            const rootOX = rootCS ? rootCS.overflowX : 'auto';
            const bodyOX = bodyCS ? bodyCS.overflowX : 'auto';

            const vh = (sc && sc === pageScroller)
              ? (sc.clientHeight || window.innerHeight || 1)
              : (window.innerHeight || (root ? root.clientHeight : 0) || 1);
            const vw = window.innerWidth || (root ? root.clientWidth : 0) || 1;
            const rootAllowsY = (sc && sc === pageScroller)
              ? ((sc.scrollHeight || 0) > vh + 2)
              : !!(root && rootOY !== 'hidden' && rootOY !== 'clip' &&
                   bodyOY !== 'hidden' && bodyOY !== 'clip' &&
                   (root.scrollHeight || 0) > vh + 2);
            const rootAllowsX = !!(root && rootOX !== 'hidden' && rootOX !== 'clip' &&
                                   bodyOX !== 'hidden' && bodyOX !== 'clip' &&
                                   (root.scrollWidth || 0) > vw + 2);

            const rootScrollY = Math.max(0, window.scrollY || (sc ? sc.scrollTop : 0) || 0);
            const rootMaxY = rootAllowsY ? Math.max(0, (sc ? sc.scrollHeight : 0) - vh) : 0;
            let ancCanUp = rootAllowsY && rootScrollY > 0.5;
            let ancCanDown = rootAllowsY && rootScrollY < rootMaxY - 0.5;

            const rootScrollX = Math.max(0, window.scrollX || (root ? root.scrollLeft : 0) || 0);
            const rootMaxX = rootAllowsX ? Math.max(0, (root.scrollWidth || 0) - vw) : 0;
            let ancCanLeft = rootAllowsX && rootScrollX > 0.5;
            let ancCanRight = rootAllowsX && rootScrollX < rootMaxX - 0.5;

            for (let i = chain.length - 1; i >= 0; i--) {
              const node = chain[i];
              const cs = window.getComputedStyle ? window.getComputedStyle(node) : null;
              if (!cs) continue;

              const role = node.getAttribute ? (node.getAttribute('role') || '') : '';
              if (node.tagName === 'DIALOG' ||
                  (node.getAttribute && node.getAttribute('aria-modal') === 'true') ||
                  role === 'dialog' || role === 'alertdialog') {
                ancCanUp = false;
                ancCanDown = false;
                ancCanLeft = false;
                ancCanRight = false;
              }

              const sh = node.scrollHeight || 0;
              const ch = node.clientHeight || 0;
              const sw = node.scrollWidth || 0;
              const cw = node.clientWidth || 0;
              const oy = cs.overflowY || '';
              const ox = cs.overflowX || '';
              const isScrollY = sh > ch + 2 && (oy === 'auto' || oy === 'scroll' || oy === 'overlay');
              const isScrollX = sw > cw + 2 && (ox === 'auto' || ox === 'scroll' || ox === 'overlay');

              if (isScrollY) {
                const managedY = node.hasAttribute('data-sx-oby');
                const authorAutoY = managedY || cs.overscrollBehaviorY === 'auto';
                const nodeUp = node.scrollTop > 0.5;
                const nodeDown = node.scrollTop + ch < sh - 0.5;
                if (authorAutoY) {
                  const chainsUp = !nodeUp && ancCanUp;
                  const chainsDown = !nodeDown && ancCanDown;
                  const wantContainY = !chainsUp && !chainsDown;
                  setManagedObAttr(node, 'data-sx-oby', wantContainY);
                  if (wantContainY) {
                    ancCanUp = nodeUp;
                    ancCanDown = nodeDown;
                  } else {
                    ancCanUp = ancCanUp || nodeUp;
                    ancCanDown = ancCanDown || nodeDown;
                  }
                } else {
                  ancCanUp = nodeUp;
                  ancCanDown = nodeDown;
                }
              } else if (node.hasAttribute('data-sx-oby')) {
                setManagedObAttr(node, 'data-sx-oby', false);
              }

              if (isScrollX) {
                const managedX = node.hasAttribute('data-sx-obx');
                const authorAutoX = managedX || cs.overscrollBehaviorX === 'auto';
                const nodeLeft = node.scrollLeft > 0.5;
                const nodeRight = node.scrollLeft + cw < sw - 0.5;
                if (authorAutoX) {
                  const chainsLeft = !nodeLeft && ancCanLeft;
                  const chainsRight = !nodeRight && ancCanRight;
                  const wantContainX = !chainsLeft && !chainsRight;
                  setManagedObAttr(node, 'data-sx-obx', wantContainX);
                  if (wantContainX) {
                    ancCanLeft = nodeLeft;
                    ancCanRight = nodeRight;
                  } else {
                    ancCanLeft = ancCanLeft || nodeLeft;
                    ancCanRight = ancCanRight || nodeRight;
                  }
                } else {
                  ancCanLeft = nodeLeft;
                  ancCanRight = nodeRight;
                }
              } else if (node.hasAttribute('data-sx-obx')) {
                setManagedObAttr(node, 'data-sx-obx', false);
              }
            }
          } catch (_) {}
        }

        let activeInnerScrollers = [];

        function isOpaqueInnerScrollSurface(el) {
          if (!el || el.nodeType !== 1) return false;
          const tag = el.tagName || '';
          if (tag === 'IFRAME') return true;
          // Closed shadow-DOM overlay hosts (e.g. Bitwarden inline autofill menu host) hide an internal
          // scrollable chrome-extension:// iframe that elementFromPoint cannot pierce.
          if (tag.indexOf('-') > 0 && !el.shadowRoot) {
            if (el.hasAttribute && el.hasAttribute('popover')) return true;
            try {
              const cs = window.getComputedStyle ? window.getComputedStyle(el) : null;
              if (cs && (cs.position === 'fixed' || (parseInt(cs.zIndex, 10) || 0) >= 100000)) {
                return true;
              }
            } catch (_) {}
          }
          return false;
        }

        function refreshCachedInnerScrollState() {
          if (activeInnerScrollers.length === 0) {
            lastCanUp = false;
            lastCanDown = false;
            lastCanInnerLeft = false;
            lastCanInnerRight = false;
            syncRootBlinkOverscroll(managedObElements.size > 0);
            return;
          }
          let canUp = false, canDown = false, canLeft = false, canRight = false;
          for (let i = 0; i < activeInnerScrollers.length; i++) {
            const rec = activeInnerScrollers[i];
            const el = rec.el;
            if (!el || !el.isConnected) continue;
            if (rec.opaqueInner) {
              canUp = true; canDown = true; canLeft = true; canRight = true;
              break;
            }
            if (rec.scrollY) {
              const ch = el.clientHeight || 0;
              const sh = el.scrollHeight || 0;
              if (rec.containY || (sh > ch + 2 && el.hasAttribute('data-sx-oby'))) {
                canUp = true;
                canDown = true;
              } else if (sh > ch + 2) {
                if (el.scrollTop > 0.5) canUp = true;
                if (el.scrollTop + ch < sh - 0.5) canDown = true;
              }
            }
            if (rec.scrollX) {
              const cw = el.clientWidth || 0;
              const sw = el.scrollWidth || 0;
              if (rec.containX || (sw > cw + 2 && el.hasAttribute('data-sx-obx'))) {
                canLeft = true;
                canRight = true;
              } else if (sw > cw + 2) {
                if (el.scrollLeft > 0.5) canLeft = true;
                if (el.scrollLeft + cw < sw - 0.5) canRight = true;
              }
            }
            if (canUp && canDown && canLeft && canRight) break;
          }
          lastCanUp = canUp;
          lastCanDown = canDown;
          lastCanInnerLeft = canLeft;
          lastCanInnerRight = canRight;
          syncRootBlinkOverscroll(true);
        }

        function computeInnerScrollState(targetEl, allowHitTest) {
          let el = targetEl;
          if (allowHitTest !== false) {
            if (!el && lastPtrX >= 0 && lastPtrY >= 0 && document.elementFromPoint) {
              el = deepElementFromPoint(lastPtrX, lastPtrY);
            } else if (el && el.shadowRoot && lastPtrX >= 0 && lastPtrY >= 0 && el.shadowRoot.elementFromPoint) {
              // If event target was retargeted or closed-shadow-bounded, pierce any open shadow roots under pointer.
              let inner = deepElementFromPoint(lastPtrX, lastPtrY);
              if (inner) el = inner;
            }
          }
          const nextScrollers = [];
          let canUp = false;
          let canDown = false;
          let canLeft = false;
          let canRight = false;
          const root = document.scrollingElement || document.documentElement;
          let hops = 0;
          while (el && el !== root && el !== document.body && el !== document.documentElement && hops++ < 48) {
            if (el.nodeType === 1) {
              if (isOpaqueInnerScrollSurface(el)) {
                canUp = true;
                canDown = true;
                canLeft = true;
                canRight = true;
                nextScrollers.push({ el: el, opaqueInner: true, scrollY: true, scrollX: true, containY: true, containX: true, authorAutoY: false, authorAutoX: false });
                break;
              }
              const cs = window.getComputedStyle ? window.getComputedStyle(el) : null;
              if (cs) {
                const oy = cs.overflowY || '';
                const ox = cs.overflowX || '';
                const isScrollBoxY = (oy === 'auto' || oy === 'scroll' || oy === 'overlay');
                const isScrollBoxX = (ox === 'auto' || ox === 'scroll' || ox === 'overlay');
                if (isScrollBoxY || isScrollBoxX) {
                  const sh = el.scrollHeight || 0;
                  const ch = el.clientHeight || 0;
                  const sw = el.scrollWidth || 0;
                  const cw = el.clientWidth || 0;
                  let hasY = false, hasX = false, containY = false, containX = false, authorAutoY = false, authorAutoX = false;
                  if (isScrollBoxY) {
                    const managedY = el.hasAttribute('data-sx-oby');
                    const obY = cs.overscrollBehaviorY || 'auto';
                    authorAutoY = managedY || obY === 'auto';
                    const authorContainY = !managedY && (obY === 'contain' || obY === 'none');
                    if (authorContainY) {
                      hasY = true;
                      containY = true;
                      canUp = true;
                      canDown = true;
                    } else if (sh > ch + 2) {
                      hasY = true;
                      if (managedY) {
                        canUp = true;
                        canDown = true;
                      } else {
                        if (el.scrollTop > 0.5) canUp = true;
                        if (el.scrollTop + ch < sh - 0.5) canDown = true;
                      }
                    }
                  }
                  if (isScrollBoxX) {
                    const managedX = el.hasAttribute('data-sx-obx');
                    const obX = cs.overscrollBehaviorX || 'auto';
                    authorAutoX = managedX || obX === 'auto';
                    const authorContainX = !managedX && (obX === 'contain' || obX === 'none');
                    if (authorContainX) {
                      hasX = true;
                      containX = true;
                      canLeft = true;
                      canRight = true;
                    } else if (sw > cw + 2) {
                      hasX = true;
                      if (managedX) {
                        canLeft = true;
                        canRight = true;
                      } else {
                        if (el.scrollLeft > 0.5) canLeft = true;
                        if (el.scrollLeft + cw < sw - 0.5) canRight = true;
                      }
                    }
                  }
                  if (hasY || hasX) {
                    nextScrollers.push({ el: el, scrollY: hasY, scrollX: hasX, containY: containY, containX: containX, authorAutoY: authorAutoY, authorAutoX: authorAutoX });
                  }
                  if (canUp && canDown && canLeft && canRight) break;
                }
              }
            }
            el = parentOrShadowHost(el);
          }
          activeInnerScrollers = nextScrollers;
          lastCanUp = canUp;
          lastCanDown = canDown;
          lastCanInnerLeft = canLeft;
          lastCanInnerRight = canRight;
          syncRootBlinkOverscroll(nextScrollers.length > 0 || managedObElements.size > 0);
        }

        let lastY = -1, lastH = -1, lastVH = -1, lastS = -1, lastPinch = false;
        let pageScroller = null;
        function maybeAdoptPageScroller(el) {
          try {
            if (!el || el.nodeType !== 1) return;
            const se = document.scrollingElement || document.documentElement;
            if (el === se) return;
            const r = el.getBoundingClientRect();
            const vw = window.innerWidth || 1;
            const vh = window.innerHeight || 1;
            if (r.top <= 2 && r.width >= vw * 0.6 && r.height >= vh * 0.6 && el.scrollHeight > el.clientHeight + 4) {
              pageScroller = el;
            }
          } catch (_) {}
        }
        let lastSentCanUp = false, lastSentCanDown = false, lastSentCanLeft = false, lastSentCanRight = false;
        let pinchEndTimer = null;
        let cachedDocScrollH = 0, cachedDocScrollW = 0, docDimensionsDirty = true;
        if (typeof ResizeObserver !== 'undefined') {
          try {
            const ro = new ResizeObserver(function() {
              docDimensionsDirty = true;
              scheduleMetrics();
            });
            const attachRO = function() {
              try {
                if (document.documentElement) ro.observe(document.documentElement);
                if (document.body) ro.observe(document.body);
              } catch (_) {}
            };
            attachRO();
            if (document.readyState === 'loading') {
              document.addEventListener('DOMContentLoaded', attachRO, { once: true, passive: true });
            }
          } catch (_) {}
        }
        // SPAs with `body { height: 0 }` and `position: absolute` app roots (e.g. YouTube `<ytd-app>`) grow
        // `documentElement.scrollHeight` asynchronously without resizing `html`/`body` boxes; re-check once
        // DOM mutations settle whenever the last reported height was non-scrollable (`<= vh + 2`).
        let dimGrowthTimer = 0;
        const prevDomMut = sxTopInset.onDomChildMutation;
        sxTopInset.onDomChildMutation = function(nodes) {
          if (prevDomMut) { try { prevDomMut(nodes); } catch (_) {} }
          const vhNow = window.innerHeight || 1;
          if (cachedDocScrollH <= vhNow + 2 && !dimGrowthTimer) {
            dimGrowthTimer = setTimeout(function() {
              dimGrowthTimer = 0;
              if (sxTopInset.recheckAppShell) sxTopInset.recheckAppShell();
              docDimensionsDirty = true;
              scheduleMetrics();
            }, 120);
          }
        };

        function emitMetrics(isPinching, force) {
          const se = document.scrollingElement || document.documentElement || document.body;
          const vv = window.visualViewport;
          const vvScale = (vv && vv.scale) ? vv.scale : 1.0;
          // Pinch-zoom pans the visual viewport without changing scrollY; count that pan too, or a zoomed page
          // that has slid under the toolbar is reported as "at the top" and gets no scroll-edge treatment.
          const vvPan = (vv && vvScale > 1.001)
            ? Math.max(0, vv.offsetTop || 0) : 0;
          // Pages that scroll <body> or a full-width app container keep window.scrollY at 0; use that
          // scroller's offset so the toolbar knows the content has moved under it.
          let pageScrollerTop = 0;
          if (pageScroller && pageScroller.isConnected) {
            pageScrollerTop = pageScroller.scrollTop || 0;
          } else {
            pageScroller = null;
          }
          const y = Math.max(0, Math.max(window.scrollY || (se ? se.scrollTop : 0) || 0, pageScrollerTop) + vvPan);
          const vh = Math.max(1, window.innerHeight || (se ? se.clientHeight : 0) || 1);
          const layoutW = Math.max(1, window.innerWidth || (se ? se.clientWidth : 0) || 1);
          const docScrollLeft = Math.max(0, window.scrollX || (se ? se.scrollLeft : 0) || 0);

          // Trust ResizeObserver (`docDimensionsDirty`) to avoid forcing synchronous Blink layout on
          // middle-page scroll frames, but refresh near the bottom edge in case dynamic page content
          // changed `scrollHeight` without changing `<html>`/`<body>` CSS box dimensions.
          if (force || docDimensionsDirty || cachedDocScrollH <= 0 || y >= cachedDocScrollH - vh - 200) {
            cachedDocScrollH = Math.max(vh, (se ? se.scrollHeight : 0) || (document.body ? document.body.scrollHeight : 0) || vh);
            cachedDocScrollW = Math.max(layoutW, (se ? se.scrollWidth : 0) || (document.body ? document.body.scrollWidth : 0) || layoutW);
            docDimensionsDirty = false;
          }
          const h = Math.max(vh, cachedDocScrollH);
          const docScrollWidth = Math.max(layoutW, cachedDocScrollW);
          const s = Math.round(vvScale * 1000) / 1000;
          const docMaxLeft = Math.max(0, docScrollWidth - layoutW);
          const vvOffsetLeft = (vv && vvScale > 1.001) ? Math.max(0, vv.offsetLeft || 0) : 0;
          const vvWidth = (vv && vv.width) ? vv.width : layoutW;
          const vvMaxLeft = (vv && vvScale > 1.001) ? Math.max(0, layoutW - vvWidth) : 0;
          const canLeft = lastCanInnerLeft || docScrollLeft > 1.0 || vvOffsetLeft > 1.0;
          const canRight = lastCanInnerRight || (docScrollLeft < docMaxLeft - 1.0) || (vvScale > 1.001 && vvOffsetLeft < vvMaxLeft - 1.0);
          const consumesPinch = lastSurfaceConsumesPinch || ((performance.now() - lastCtrlWheelPreventedAt) < 30000);

          if (!force &&
              Math.abs(y - lastY) < 0.25 &&
              Math.abs(h - lastH) < 0.5 &&
              Math.abs(vh - lastVH) < 0.5 &&
              Math.abs(s - lastS) < 0.0005 &&
              !!isPinching === lastPinch &&
              lastCanUp === lastSentCanUp &&
              lastCanDown === lastSentCanDown &&
              canLeft === lastSentCanLeft &&
              canRight === lastSentCanRight &&
              consumesPinch === lastSentConsumesPinch) {
            return;
          }
          lastY = y; lastH = h; lastVH = vh; lastS = s; lastPinch = !!isPinching;
          lastSentCanUp = lastCanUp; lastSentCanDown = lastCanDown;
          lastSentCanLeft = canLeft; lastSentCanRight = canRight;
          lastSentConsumesPinch = consumesPinch;
          reportMetrics(y, h, s, !!isPinching, vh, lastCanUp, lastCanDown, canLeft, canRight, consumesPinch);
        }

        let lastCtrlWheelPreventedAt = -1e9;
        let lastSurfaceConsumesPinch = false;
        let lastSentConsumesPinch = false;

        // Catch `wheel` + `ctrlKey` `preventDefault()` even when custom image lightboxes or Shadow DOM
        // viewers (e.g. Reddit `#shreddit-media-lightbox`, Google Photos, ChatGPT) call `e.stopPropagation()`
        // before the event bubbles to `window`.
        try {
          const origPreventDefault = Event.prototype.preventDefault;
          if (typeof origPreventDefault === 'function' && !origPreventDefault.__sxPinchWrapped) {
            const wrappedPD = function() {
              try {
                if (this && this.type === 'wheel' && this.ctrlKey) {
                  lastCtrlWheelPreventedAt = performance.now();
                  emitMetrics(false, false);
                }
              } catch (_) {}
              return origPreventDefault.apply(this, arguments);
            };
            wrappedPD.__sxPinchWrapped = true;
            Event.prototype.preventDefault = wrappedPD;
          }
        } catch (_) {}

        function hasZoomedTransform(cs) {
          if (!cs) return false;
          const tr = cs.transform;
          if (!tr || tr === 'none') return false;
          if (tr.indexOf('matrix(') === 0) {
            const parts = tr.slice(7, -1).split(',');
            if (parts.length >= 4) {
              const a = parseFloat(parts[0]) || 0;
              const b = parseFloat(parts[1]) || 0;
              const c = parseFloat(parts[2]) || 0;
              const d = parseFloat(parts[3]) || 0;
              const sx = Math.hypot(a, b);
              const sy = Math.hypot(c, d);
              return sx > 1.015 || sy > 1.015;
            }
          } else if (tr.indexOf('matrix3d(') === 0) {
            const parts = tr.slice(9, -1).split(',');
            if (parts.length >= 6) {
              const sx = Math.hypot(parseFloat(parts[0]) || 0, parseFloat(parts[1]) || 0, parseFloat(parts[2]) || 0);
              const sy = Math.hypot(parseFloat(parts[4]) || 0, parseFloat(parts[5]) || 0, parseFloat(parts[6]) || 0);
              return sx > 1.015 || sy > 1.015;
            }
          }
          return false;
        }

        function updatePinchSurface(target) {
          let el = (target && target.nodeType === 1) ? target : null;
          let consumes = false;
          let sawMedia = false;
          let hops = 0;
          while (el && hops < 12) {
            const tag = el.tagName;
            if (tag === 'IMG' || tag === 'PICTURE' || tag === 'SVG' || tag === 'VIDEO') {
              sawMedia = true;
            }
            if (tag === 'CANVAS' || tag === 'PDF-VIEWER' || (tag === 'EMBED' && (el.type || '').indexOf('pdf') !== -1)) {
              const r = el.getBoundingClientRect();
              if (r.width >= 160 && r.height >= 120) { consumes = true; break; }
            }
            const cs = window.getComputedStyle(el);
            if (cs && (cs.touchAction === 'none' || cs.touchAction === 'pinch-zoom')) {
              const r = el.getBoundingClientRect();
              if (r.width >= 160 && r.height >= 120) { consumes = true; break; }
            }
            if (cs && hasZoomedTransform(cs) && (sawMedia || (el.querySelector && el.querySelector('img, svg, canvas, video')))) {
              consumes = true;
              break;
            }
            el = parentOrShadowHost(el);
            hops++;
          }
          lastSurfaceConsumesPinch = consumes;
        }

        let metricsRafPending = false;
        function scheduleMetrics() {
          if (metricsRafPending) return;
          metricsRafPending = true;
          requestAnimationFrame(function() {
            metricsRafPending = false;
            emitMetrics(false, false);
          });
        }

        let lastOverscrollTarget = null;
        let innerOverscrollSettleTimer = 0;

        function scheduleInnerOverscrollSettle() {
          if (innerOverscrollSettleTimer) clearTimeout(innerOverscrollSettleTimer);
          innerOverscrollSettleTimer = setTimeout(function() {
            innerOverscrollSettleTimer = 0;
            if (managedObElements.size > 0) {
              const snapshot = Array.from(managedObElements);
              for (let i = 0; i < snapshot.length; i++) {
                if (snapshot[i] && snapshot[i].isConnected) {
                  syncInnerScrollerOverscroll(snapshot[i]);
                } else {
                  managedObElements.delete(snapshot[i]);
                }
              }
            }
            const target = (lastOverscrollTarget && lastOverscrollTarget.isConnected)
              ? lastOverscrollTarget
              : ((lastPtrX >= 0 && lastPtrY >= 0 && document.elementFromPoint) ? deepElementFromPoint(lastPtrX, lastPtrY) : null);
            lastOverscrollTarget = target;
            if (target) {
              syncInnerScrollerOverscroll(target);
              computeInnerScrollState(target, false);
            } else {
              refreshCachedInnerScrollState();
            }
            emitMetrics(false, false);
          }, 120);
        }

        function onProbePoint(x, y) {
          if (sxTopInset.recheckAppShell) sxTopInset.recheckAppShell();
          const nx = Number(x);
          const ny = Number(y);
          if (isFinite(nx) && isFinite(ny) && nx >= 0 && ny >= 0) {
            lastPtrX = nx;
            lastPtrY = ny;
            const hit = deepElementFromPoint(lastPtrX, lastPtrY);
            lastOverscrollTarget = hit;
            // Always sync before computing state at gesture start (never skip due to recent scrolling),
            // so an inner scroller that just reached its boundary immediately releases containment to chain.
            syncInnerScrollerOverscroll(hit);
            computeInnerScrollState(hit, false);
            updatePinchSurface(hit);
          }
          docDimensionsDirty = true;
          // Force telemetry send at gesture start / BFCache navigation commit so cached renderer closures
          // (whose `lastH`/`lastY` still match before leaving) immediately re-sync `SXBrowserTab.contentHeight`
          // and `ElasticScrollEngine` instead of leaving the previous short page's height cached.
          emitMetrics(false, true);
        }

        window.addEventListener('pointerover', function(e) {
          if (sxTopInset.isScrolling()) return;
          lastPtrX = e.clientX;
          lastPtrY = e.clientY;
          const t = deepEventTarget(e);
          if (t !== lastOverscrollTarget) {
            lastOverscrollTarget = t;
            syncInnerScrollerOverscroll(t);
            computeInnerScrollState(t, false);
            scheduleMetrics();
          }
        }, { passive: true, capture: true });

        window.addEventListener('pointermove', function(e) {
          lastPtrX = e.clientX;
          lastPtrY = e.clientY;
          if (sxTopInset.isScrolling()) return;
          const now = performance.now();
          if (now - lastInnerCheck > 150) {
            lastInnerCheck = now;
            const t = deepEventTarget(e);
            lastOverscrollTarget = t;
            syncInnerScrollerOverscroll(t);
            computeInnerScrollState(t, true);
            updatePinchSurface(t);
            scheduleMetrics();
          }
        }, { passive: true, capture: true });

        window.addEventListener('wheel', function(e) {
          lastPtrX = e.clientX;
          lastPtrY = e.clientY;
          if (e.ctrlKey) {
            const t = deepEventTarget(e);
            updatePinchSurface(t);
            emitMetrics(false, false);
            return;
          }
          sxTopInset.noteScroll();
          if (sxTopInset.recheckAppShell) sxTopInset.recheckAppShell();
          // Fast O(1) check against the cached inner scroller chain probed at gesture start (`sx.probe_point`),
          // avoiding 120 Hz Shadow-DOM elementFromPoint / getComputedStyle walks during flings.
          refreshCachedInnerScrollState();
          if (activeInnerScrollers.length > 0 || managedObElements.size > 0) {
            scheduleInnerOverscrollSettle();
          }
          scheduleMetrics();
        }, { passive: true, capture: true });

        window.addEventListener('wheel', function(e) {
          if (e.ctrlKey && e.defaultPrevented) {
            lastCtrlWheelPreventedAt = performance.now();
            emitMetrics(false, false);
          }
        }, { passive: true, capture: false });

        if (window.visualViewport) {
          window.visualViewport.addEventListener('scroll', function() { scheduleMetrics(); }, { passive: true });
        }

        window.addEventListener('scroll', function(e) {
          sxTopInset.noteScroll();
          if (e.target && e.target !== document && e.target !== window && e.target.nodeType === 1) {
            maybeAdoptPageScroller(e.target);
            let matchedRec = null;
            for (let i = 0; i < activeInnerScrollers.length; i++) {
              if (activeInnerScrollers[i].el === e.target) { matchedRec = activeInnerScrollers[i]; break; }
            }
            if (matchedRec) {
              const el = matchedRec.el;
              if (matchedRec.scrollY && matchedRec.authorAutoY) {
                const ch = el.clientHeight || 0;
                const sh = el.scrollHeight || 0;
                if (sh > ch + 2 && el.scrollTop > 0.5 && el.scrollTop + ch < sh - 0.5) {
                  setManagedObAttr(el, 'data-sx-oby', true);
                }
              }
              if (matchedRec.scrollX && matchedRec.authorAutoX) {
                const cw = el.clientWidth || 0;
                const sw = el.scrollWidth || 0;
                if (sw > cw + 2 && el.scrollLeft > 0.5 && el.scrollLeft + cw < sw - 0.5) {
                  setManagedObAttr(el, 'data-sx-obx', true);
                }
              }
              refreshCachedInnerScrollState();
              scheduleInnerOverscrollSettle();
            } else {
              syncInnerScrollerOverscroll(e.target);
              computeInnerScrollState(e.target, false);
              scheduleInnerOverscrollSettle();
            }
          } else if (managedObElements.size > 0 || activeInnerScrollers.length > 0) {
            scheduleInnerOverscrollSettle();
          }
          scheduleMetrics();
        }, { passive: true, capture: true });

        window.addEventListener('resize', function() {
          docDimensionsDirty = true;
          scheduleMetrics();
          // Report again once the first frame at the new size has been produced (second rAF): the browser's
          // fullscreen transition waits for this before it shows Chromium's layer at the new size.
          requestAnimationFrame(function() {
            requestAnimationFrame(function() { emitMetrics(false, true); });
          });
        }, { passive: true });

        if (window.visualViewport) {
          window.visualViewport.addEventListener('resize', function() {
            const s = window.visualViewport.scale || 1.0;
            const pinching = Math.abs(s - lastS) > 0.001;
            emitMetrics(pinching, false);
            if (pinching) {
              clearTimeout(pinchEndTimer);
              pinchEndTimer = setTimeout(function() { emitMetrics(false, true); }, 140);
            }
          }, { passive: true });
        }

        window.addEventListener('load', function() {
          disableRootBlinkOverscroll();
          docDimensionsDirty = true;
          emitMetrics(false, true);
        }, { passive: true });
        // BFCache restores (`history.back()` / swipe back) fire `pageshow`, NOT `load`, while keeping
        // this closure's `lastH`/`lastY` from before the user left the page. Always clear the dedupe cache
        // and force-emit fresh metrics so `ElasticScrollEngine` never stays stuck with the departed page's
        // `contentHeight` (e.g. returning from a short page back to Google Search).
        window.addEventListener('pageshow', function() {
          disableRootBlinkOverscroll();
          docDimensionsDirty = true;
          lastY = -1; lastH = -1; lastVH = -1; lastS = -1;
          emitMetrics(false, true);
          requestAnimationFrame(function() {
            docDimensionsDirty = true;
            emitMetrics(false, true);
          });
        }, { passive: true });
        document.addEventListener('visibilitychange', function() {
          if (document.visibilityState === 'visible' && !document.prerendering) {
            docDimensionsDirty = true;
            emitMetrics(false, true);
          }
        }, { passive: true });
        setTimeout(function() { emitMetrics(false, true); }, 60);

        // Explicit visual-readiness signals for zero-flicker navigation handoff (sx.nav_ready v2):
        // 1. BFCache restore (`pageshow` with `event.persisted === true`) & Speculation Rules prerender
        //    activation (`prerenderingchange` / `activationStart > 0`) fire on first compositor frame.
        // 2. Cross-Document View Transitions (`pagereveal` with `event.viewTransition`) align with
        //    `viewTransition.ready` (120ms cap) so native CSS dissolves start cleanly as the shell veil lifts.
        // 3. Fresh document loads wait for `<head>` render-blocking stylesheets (180ms cap), cached web
        //    fonts (60ms cap), and First Contentful Paint / non-empty layout inside a 380ms ceiling.
        if (typeof reportNavReady === 'function') {
          let reportedReady = false;
          function emitNavReadyOnce(instantFastPath) {
            if (reportedReady) return;
            if (document.prerendering) return;
            reportedReady = true;
            // Report the page's top colour first so the toolbar retints in the same frame the page is revealed.
            try { if (typeof sxTopInset.probeNow === 'function') sxTopInset.probeNow(); } catch (_) {}
            try { reportNavReady(!!instantFastPath); } catch (_) {}
          }

          function wasPrerenderActivated() {
            try {
              const nav = performance && performance.getEntriesByType
                ? performance.getEntriesByType('navigation')[0]
                : null;
              return !!(nav && nav.activationStart > 0);
            } catch (_) {
              return false;
            }
          }

          // Ready means the new document's first contentful paint is on screen: paint-timing entries are only
          // reported after that frame was presented. Safarium keeps the previous page frozen over the web view until
          // then (like Safari), so this must not fire early. A page that never paints anything contentful is
          // released shortly after load, and everything after 2.5 s.
          let freshPipelineStarted = false;
          let freshLoadTimer = 0;
          let freshCeilingTimer = 0;
          let freshObs = null;
          function cancelFreshReadyTimers() {
            if (freshObs) { try { freshObs.disconnect(); } catch (_) {} freshObs = null; }
            if (freshLoadTimer) { clearTimeout(freshLoadTimer); freshLoadTimer = 0; }
            if (freshCeilingTimer) { clearTimeout(freshCeilingTimer); freshCeilingTimer = 0; }
          }
          function startFreshReadyPipeline() {
            if (reportedReady || freshPipelineStarted || document.prerendering) return;
            freshPipelineStarted = true;
            if (wasPrerenderActivated()) {
              requestAnimationFrame(function() { emitNavReadyOnce(true); });
              return;
            }
            const done = function() {
              cancelFreshReadyTimers();
              emitNavReadyOnce(false);
            };
            try {
              if (performance.getEntriesByName('first-contentful-paint').length > 0) { done(); return; }
              freshObs = new PerformanceObserver(function(list) {
                const entries = list.getEntries();
                for (let i = 0; i < entries.length; i++) {
                  if (entries[i].name === 'first-contentful-paint') { done(); return; }
                }
              });
              freshObs.observe({ type: 'paint', buffered: true });
            } catch (_) {}
            if (document.readyState === 'complete') {
              freshLoadTimer = setTimeout(done, 250);
            } else {
              window.addEventListener('load', function() {
                if (!reportedReady && !freshLoadTimer) {
                  freshLoadTimer = setTimeout(done, 250);
                }
              }, { once: true, passive: true });
            }
            freshCeilingTimer = setTimeout(done, 2500);
          }

          if (document.prerendering) {
            document.addEventListener('prerenderingchange', function() {
              requestAnimationFrame(function() { emitNavReadyOnce(true); });
            }, { once: true });
          }

          window.addEventListener('pagereveal', function(ev) {
            if (reportedReady || document.prerendering) return;
            if (ev && ev.viewTransition && ev.viewTransition.ready &&
                typeof ev.viewTransition.ready.then === 'function') {
              let vtDone = false;
              const finishVT = function() {
                if (vtDone) return;
                vtDone = true;
                requestAnimationFrame(function() { emitNavReadyOnce(true); });
              };
              ev.viewTransition.ready.then(finishVT, finishVT);
              setTimeout(finishVT, 120);
            }
          }, { passive: true });

          let lastBFCachePageshowAt = -1e9;
          let lastTraverseSentAt = -1e9;
          let pendingSameDocTraverse = false;
          function notifyTraverseOnce() {
            if (typeof reportNavTraverse !== 'function') return;
            const now = performance.now();
            if (now - lastTraverseSentAt < 120) return;
            lastTraverseSentAt = now;
            try { reportNavTraverse(); } catch (_) {}
          }
          function finishSameDocTraverseReady() {
            const wasTraverse = pendingSameDocTraverse;
            pendingSameDocTraverse = false;
            if (!wasTraverse) return;
            // Shift newly attached/restored fixed headers on the very first frame (even when scroll
            // restoration fired a scroll event), then signal readiness on the following frame after
            // Blink paints the shifted layout.
            requestAnimationFrame(function() {
              try { if (typeof sxTopInset.shiftNow === 'function') sxTopInset.shiftNow(); } catch (_) {}
              requestAnimationFrame(function() {
                try { if (typeof sxTopInset.forgetReported === 'function') sxTopInset.forgetReported(); } catch (_) {}
                reportedReady = false;
                emitNavReadyOnce(true);
              });
            });
          }
          try {
            if (window.navigation && typeof window.navigation.addEventListener === 'function') {
              window.navigation.addEventListener('navigate', function(ev) {
                if (!ev || ev.defaultPrevented) return;
                if (ev.navigationType === 'traverse') {
                  pendingSameDocTraverse = true;
                  if (!ev.hashChange) {
                    notifyTraverseOnce();
                  }
                }
              }, { passive: true });
              window.navigation.addEventListener('navigatesuccess', finishSameDocTraverseReady, { passive: true });
              window.navigation.addEventListener('navigateerror', finishSameDocTraverseReady, { passive: true });
            } else {
              window.addEventListener('popstate', function() {
                pendingSameDocTraverse = true;
                finishSameDocTraverseReady();
              }, { passive: true });
            }
          } catch (_) {}
          window.addEventListener('pagehide', function(ev) {
            if (ev && ev.persisted) {
              notifyTraverseOnce();
            }
          }, { passive: true });

          window.addEventListener('pageshow', function(ev) {
            if (ev && ev.persisted) {
              cancelFreshReadyTimers();
              lastBFCachePageshowAt = performance.now();
              reportedReady = false;
              try { if (typeof sxTopInset.forgetReported === 'function') sxTopInset.forgetReported(); } catch (_) {}
              // Wait two animation frames so the thawed BFCache document has shifted any fixed headers,
              // painted, and submitted its composited IOSurface to Viz before lifting the freeze overlay.
              requestAnimationFrame(function() {
                try { if (typeof sxTopInset.shiftNow === 'function') sxTopInset.shiftNow(); } catch (_) {}
                requestAnimationFrame(function() {
                  emitNavReadyOnce(true);
                });
              });
            } else {
              startFreshReadyPipeline();
            }
          }, { passive: true });

          startFreshReadyPipeline();

          // A tab brought back to the front repaints from scratch (Chromium dropped its surface while hidden);
          // Safarium covers it until this reports that a fresh frame is on screen.
          document.addEventListener('visibilitychange', function() {
            if (document.visibilityState !== 'visible' || document.prerendering) return;
            // BFCache pageshow fires right alongside visibilitychange and already schedules a double-rAF ready.
            if (performance.now() - lastBFCachePageshowAt < 250) return;
            requestAnimationFrame(function() {
              requestAnimationFrame(function() {
                reportedReady = false;
                emitNavReadyOnce(true);
              });
            });
          }, { passive: true });
        }

        // 3b. Touchpad-grade Space / Shift+Space smooth scrolling:
        //     Runs in bubble phase so page handlers (YouTube play/pause, games, modals) that call
        //     preventDefault() or focus editable/interactive controls always take precedence.
        (function installSpaceTouchpadScroll() {
          if (typeof spaceScroll !== 'function') return;
          const INTERACTIVE_TAGS = new Set([
            'INPUT', 'TEXTAREA', 'SELECT', 'OPTION', 'BUTTON', 'SUMMARY', 'VIDEO', 'AUDIO'
          ]);
          const INTERACTIVE_ROLES = new Set([
            'textbox', 'searchbox', 'combobox', 'listbox', 'option', 'button',
            'checkbox', 'radio', 'switch', 'menuitem', 'menuitemcheckbox', 'menuitemradio',
            'slider', 'spinbutton', 'tab', 'treeitem'
          ]);
          function deepActiveElement() {
            let el = document.activeElement;
            try {
              while (el && el.shadowRoot && el.shadowRoot.activeElement) {
                el = el.shadowRoot.activeElement;
              }
            } catch (_) {}
            return el;
          }
          function isInteractiveOrEditable(el) {
            if (!el || el === document.body || el === document.documentElement) return false;
            if (el.isContentEditable) return true;
            const tag = (el.tagName || '').toUpperCase();
            if (INTERACTIVE_TAGS.has(tag)) return true;
            const role = (el.getAttribute && el.getAttribute('role') || '').toLowerCase();
            if (role && INTERACTIVE_ROLES.has(role)) return true;
            if (el.closest) {
              try {
                if (el.closest('[contenteditable="true"], [contenteditable=""], [role="textbox"], [role="searchbox"], input, textarea, select')) {
                  return true;
                }
              } catch (_) {}
            }
            return false;
          }
          // dir: -1 = down (Space), +1 = up (Shift+Space).
          function boxHasRoom(el, dir) {
            const sh = el.scrollHeight || 0, ch = el.clientHeight || 0;
            if (sh <= ch + 2) return false;
            return dir > 0 ? el.scrollTop > 0.5 : el.scrollTop + ch < sh - 0.5;
          }
          function isScrollBoxY(el) {
            const oy = (window.getComputedStyle(el).overflowY) || '';
            return oy === 'auto' || oy === 'scroll' || oy === 'overlay';
          }
          // Nearest vertical scroll box with room in `dir` on el's ancestor chain (stops at the root scroller).
          function scrollerWithRoom(el, dir) {
            for (let n = el, hops = 0; n && n.nodeType === 1 && hops < 48; n = parentOrShadowHost(n), hops++) {
              if (n === document.body || n === document.documentElement) break;
              if (boxHasRoom(n, dir) && isScrollBoxY(n)) return n;
            }
            return null;
          }
          function rootHasRoom(dir) {
            const se = document.scrollingElement || document.documentElement;
            if (!se) return false;
            const top = Math.max(window.scrollY || 0, se.scrollTop || 0);
            const vh = window.innerHeight || se.clientHeight || 1;
            return dir > 0 ? top > 0.5 : top + vh < Math.max(se.scrollHeight || 0, document.body ? document.body.scrollHeight || 0 : 0) - 0.5;
          }
          function insideDeep(ancestor, el) {
            for (let n = el, hops = 0; n && hops < 64; n = parentOrShadowHost(n), hops++) {
              if (n === ancestor) return true;
            }
            return false;
          }
          // Picks where the native glide's wheel events land: the view centre, unless the element there scrolls
          // nothing (a fixed overlay over an inner app scroller) — then a visible point over the scroller beneath.
          // Returns { el, fx, fy } (viewport fractions) or { el, fx: -1 } when no point reaches the scroller.
          function pickSpaceTarget(dir) {
            const vw = window.innerWidth || 0, vh = window.innerHeight || 0;
            if (vw <= 0 || vh <= 0) return null;
            const cx = vw / 2, cy = vh / 2;
            const hit = deepElementFromPoint(cx, cy);
            if (!hit || scrollerWithRoom(hit, dir) || rootHasRoom(dir)) return { el: hit, fx: 0.5, fy: 0.5 };
            let scroller = null;
            try {
              const stack = document.elementsFromPoint(cx, cy) || [];
              for (let i = 0; i < stack.length && i < 24 && !scroller; i++) scroller = scrollerWithRoom(stack[i], dir);
            } catch (_) {}
            if (!scroller && pageScroller && pageScroller.isConnected && boxHasRoom(pageScroller, dir)) scroller = pageScroller;
            if (!scroller) return { el: hit, fx: 0.5, fy: 0.5 };
            const r = scroller.getBoundingClientRect();
            const top = Math.max(r.top, sxTopInset.px || 0), bottom = Math.min(r.bottom, vh);
            const left = Math.max(r.left, 0), right = Math.min(r.right, vw);
            if (bottom - top > 4 && right - left > 4) {
              const ys = [0.5, 0.3, 0.7, 0.15, 0.85], xs = [0.5, 0.25, 0.75, 0.08, 0.92];
              for (const fy of ys) {
                for (const fx of xs) {
                  const x = left + (right - left) * fx, y = top + (bottom - top) * fy;
                  const h = deepElementFromPoint(x, y);
                  if (h && insideDeep(scroller, h)) return { el: h, fx: x / vw, fy: y / vh };
                }
              }
            }
            return { el: scroller, fx: -1, fy: -1 };
          }
          function probeSpaceScrollTarget(hitOverride) {
            try {
              const vw = window.innerWidth || 0, vh = window.innerHeight || 0;
              if (vw <= 0 || vh <= 0) return;
              const hit = hitOverride || deepElementFromPoint(vw / 2, vh / 2);
              if (!hit) return;
              for (let el = hit, hops = 0; el && el.nodeType === 1 && hops < 48; el = parentOrShadowHost(el), hops++) {
                if (el === document.body || el === document.documentElement) break;
                maybeAdoptPageScroller(el);
                if (pageScroller === el) break;
              }
              syncInnerScrollerOverscroll(hit);
              computeInnerScrollState(hit, false);
              docDimensionsDirty = true;
            } catch (_) {}
          }
          function canRepeatSpaceInDirection(dir) {
            let el = deepActiveElement();
            const root = document.scrollingElement || document.documentElement;
            let hops = 0;
            while (el && el !== root && el !== document.body && el !== document.documentElement && hops++ < 48) {
              if (el.nodeType === 1) {
                const sh = el.scrollHeight || 0;
                const ch = el.clientHeight || 0;
                if (sh > ch + 2 && window.getComputedStyle) {
                  const cs = window.getComputedStyle(el);
                  const oy = (cs && cs.overflowY) || '';
                  if (oy === 'auto' || oy === 'scroll' || oy === 'overlay') {
                    const hasRoom = dir > 0 ? (el.scrollTop > 0.5) : (el.scrollTop + ch < sh - 0.5);
                    if (hasRoom) return true;
                    const obY = (cs && cs.overscrollBehaviorY) || 'auto';
                    if (obY === 'contain' || obY === 'none') {
                      return false;
                    }
                  }
                }
              }
              el = parentOrShadowHost(el);
            }
            const sc = (pageScroller && pageScroller.isConnected) ? pageScroller : root;
            const curTop = Math.max(window.scrollY || 0, sc ? (sc.scrollTop || 0) : 0);
            const viewH = (sc && sc === pageScroller)
              ? (sc.clientHeight || window.innerHeight || 1)
              : (window.innerHeight || (sc ? sc.clientHeight : 1) || 1);
            const totalH = Math.max(
              viewH,
              sc ? (sc.scrollHeight || 0) : 0,
              (sc !== pageScroller && document.body) ? (document.body.scrollHeight || 0) : 0
            );
            return dir > 0 ? (curTop > 0.5) : (curTop + viewH < totalH - 0.5);
          }
          window.addEventListener('keydown', function(e) {
            if (!e || e.defaultPrevented) return;
            if (e.code !== 'Space' && e.key !== ' ') return;
            if (e.metaKey || e.ctrlKey || e.altKey) return;
            if (isInteractiveOrEditable(deepActiveElement()) || isInteractiveOrEditable(e.target)) return;
            e.preventDefault();
            // The native glide lands at the centre of the view. Measure THAT scroller now: the cached inner-scroll
            // state belongs to whatever was last under the cursor, so on pages whose real scroller is an inner
            // element (web apps) Space looked "pinned at the edge" and only bounced until the user hovered or
            // clicked the list.
            const dir = e.shiftKey ? 1 : -1;
            let target = null;
            try { target = pickSpaceTarget(dir); } catch (_) {}
            if (target && target.fx < 0) {
              // Nothing visible reaches the scroller (fully covered): scroll it directly.
              try { target.el.scrollBy({ top: -dir * Math.max(40, target.el.clientHeight * 0.85), behavior: 'smooth' }); } catch (_) {}
              return;
            }
            probeSpaceScrollTarget(target && target.el);
            emitMetrics(false, true);
            if (e.repeat && !canRepeatSpaceInDirection(dir)) return;
            if (target) spaceScroll(dir, !!e.repeat, target.fx, target.fy);
            else spaceScroll(dir, !!e.repeat);
          }, false);
        })();

        // 4. Chrome Web Store 1-click native installer (ONLY on chromewebstore.google.com).
        let onCwsState = function() {};
        const host = (window.location && window.location.hostname) || '';
        const isCws = host === 'chromewebstore.google.com' ||
          (host === 'chrome.google.com' && (window.location.pathname || '').startsWith('/webstore'));
        if (isCws) {
          const EXT_RE = /\/detail\/(?:[^/]+\/)?([a-p]{32})(?:\/|$|\?)/i;
          const CWS_BTN_RE = /^(add to chrome|available on chrome|switch to chrome|remove from chrome|add to safarium|remove from safarium|installing…|installing\.\.\.|removing…|removing\.\.\.)$/i;
          let curId = '';
          let st = { installed: false, busy: false, busyAction: '', busySince: 0, error: '' };
          let lastBusyPoll = 0;
          function readId() {
            const m = EXT_RE.exec(window.location.pathname || '');
            return m ? m[1].toLowerCase() : '';
          }
          function triggerCws() {
            if (!curId || st.busy) return;
            st.busy = true;
            st.busyAction = st.installed ? 'uninstall' : 'install';
            st.busySince = Date.now();
            lastBusyPoll = Date.now();
            st.error = '';
            patchButtons();
            cwsAction(st.busyAction, curId);
          }
          function setButtonLabel(b, desired) {
            const walker = document.createTreeWalker(b, NodeFilter.SHOW_TEXT);
            let done = false, node;
            while ((node = walker.nextNode())) {
              if (node.nodeValue && node.nodeValue.trim().length > 2) {
                if (node.nodeValue !== desired) node.nodeValue = desired;
                done = true;
                break;
              }
            }
            if (!done && b.textContent !== desired) b.textContent = desired;
          }
          function patchButtons() {
            if (!curId) return;
            const desired = st.busy
              ? (st.busyAction === 'uninstall' ? 'Removing…' : 'Installing…')
              : (st.installed ? 'Remove from Safarium' : 'Add to Safarium');
            const btns = document.querySelectorAll('button, [role="button"], a');
            for (const b of btns) {
              const txt = (b.textContent || '').trim();
              const isBound = b.dataset && b.dataset.sxCwsBound === '1';
              if (isBound || CWS_BTN_RE.test(txt)) {
                if (b.hasAttribute('disabled')) b.removeAttribute('disabled');
                if (b.getAttribute('aria-disabled') !== 'false') b.setAttribute('aria-disabled', 'false');
                if (b.style.pointerEvents !== 'auto') b.style.pointerEvents = 'auto';
                if (b.style.cursor !== 'pointer') b.style.cursor = 'pointer';
                if (b.style.opacity !== '1') b.style.opacity = '1';
                if (txt !== desired) {
                  setButtonLabel(b, desired);
                }
                if (!isBound) {
                  b.dataset.sxCwsBound = '1';
                  b.addEventListener('click', function(ev) {
                    ev.preventDefault();
                    ev.stopImmediatePropagation();
                    triggerCws();
                  }, true);
                }
              }
            }
          }
          onCwsState = function(storeId, installed, busy, err) {
            if (storeId && curId && storeId.toLowerCase() !== curId) return;
            const nextInstalled = !!installed;
            // If we are polling during an active install/uninstall, keep busy until
            // the expected state flips OR the explicit completion arrives (busy=false & state matched or error).
            if (st.busy && !busy) {
              st.busy = false;
              st.busyAction = '';
            }
            st.installed = nextInstalled;
            st.error = err || '';
            patchButtons();
          };
          setInterval(function() {
            const nextId = readId();
            if (nextId !== curId) {
              curId = nextId;
              st = { installed: false, busy: false, busyAction: '', busySince: 0, error: '' };
              if (curId) cwsAction('query', curId);
            }
            if (curId) {
              const now = Date.now();
              if (st.busy && now - st.busySince > 35000) {
                st.busy = false;
                st.busyAction = '';
                cwsAction('query', curId);
              } else if (st.busy && now - lastBusyPoll > 1500) {
                lastBusyPoll = now;
                cwsAction('query', curId);
              }
              patchButtons();
            }
          }, 400);
        }


        const onScrollTo = function(targetY) {
          const ny = Math.max(0, Number(targetY) || 0);
          sxTopInset.noteScroll();
          if (pageScroller && pageScroller.isConnected) {
            pageScroller.scrollTop = ny;
          } else {
            window.scrollTo(window.scrollX || 0, ny);
          }
          scheduleMetrics();
        };

        return [onScrollPhase, settle, onCwsState, onProbePoint, onScrollTo];
      })
    )JS";

    if (context->Eval(kInstallerJS, CefString(), 0, installer, exception) &&
        installer && installer->IsFunction()) {
      CefRefPtr<CefV8Handler> handler = new SXTelemetryV8Handler(browser, frame);
      CefV8ValueList args;
      args.push_back(CefV8Value::CreateFunction("reportMetrics", handler));
      args.push_back(CefV8Value::CreateFunction("reportOverscroll", handler));
      args.push_back(CefV8Value::CreateFunction("triggerPullRefresh", handler));
      args.push_back(CefV8Value::CreateFunction("cwsAction", handler));
      args.push_back(CefV8Value::CreateFunction("spaceScroll", handler));
      args.push_back(CefV8Value::CreateFunction("reportFixedHeader", handler));
      args.push_back(CefV8Value::CreateFunction("reportPageBg", handler));
      args.push_back(CefV8Value::CreateFunction("reportNativeVideo", handler));
      args.push_back(CefV8Value::CreateFunction("reportAuthEvent", handler));
      CefRefPtr<CefCommandLine> cmdLine = CefCommandLine::GetGlobalCommandLine();
      std::string proxyPort = cmdLine ? cmdLine->GetSwitchValue("sx-media-proxy-port").ToString() : "";
      std::string proxyToken = cmdLine ? cmdLine->GetSwitchValue("sx-media-proxy-token").ToString() : "";
      args.push_back(CefV8Value::CreateString(proxyPort));
      args.push_back(CefV8Value::CreateString(proxyToken));
      args.push_back(CefV8Value::CreateFunction("reportNavReady", handler));
      {
        int topInset = 0;
        bool glassMode = false;
        bool deferMedia = false;
        auto pit = privacy_configs_.find(browser->GetIdentifier());
        if (pit != privacy_configs_.end()) {
          topInset = pit->second.top_inset;
          glassMode = pit->second.glass_mode;
          // The DevTools frontend (docked or detached) never sits under the toolbar; giving it the tab's inset
          // made installUnderToolbarInset add `html { border-top: 52px }`, a blank band above its tab row.
          if (SXStartsWithCaseInsensitive(frame->GetURL().ToString(), "devtools://")) topInset = 0;
          deferMedia = pit->second.defer_media;
        }
        args.push_back(CefV8Value::CreateInt(topInset));
        args.push_back(CefV8Value::CreateFunction("reportNavTraverse", handler));
        args.push_back(CefV8Value::CreateFunction("reportDragImageInfo", handler));
        args.push_back(CefV8Value::CreateBool(glassMode));
        args.push_back(CefV8Value::CreateBool(deferMedia));
      }
      CefRefPtr<CefV8Value> ret = installer->ExecuteFunction(nullptr, args);
      if (ret && ret->IsArray() && ret->GetArrayLength() >= 3) {
        SXFrameHooks hooks;
        hooks.browserId = browser->GetIdentifier();
        hooks.context = context;
        hooks.onScrollPhaseFn = ret->GetValue(0);
        hooks.onResetOverscrollFn = ret->GetValue(1);
        hooks.onCwsStateFn = ret->GetValue(2);
        if (ret->GetArrayLength() >= 4) {
          hooks.onProbePointFn = ret->GetValue(3);
        }
        if (ret->GetArrayLength() >= 5) {
          hooks.onScrollToFn = ret->GetValue(4);
        }
        frame_hooks_[frame->GetIdentifier().ToString()] = std::move(hooks);
      }

    }

    context->Exit();
  }

  void OnContextReleased(CefRefPtr<CefBrowser> browser,
                         CefRefPtr<CefFrame> frame,
                         CefRefPtr<CefV8Context> context) override {
    if (!browser || !frame || !frame->IsMain()) {
      return;
    }
    auto it = frame_hooks_.find(frame->GetIdentifier().ToString());
    if (it != frame_hooks_.end() && it->second.context &&
        it->second.context->IsSame(context)) {
      frame_hooks_.erase(it);
    }
    auto cit = privacy_realm_caches_.find(browser->GetIdentifier());
    if (cit != privacy_realm_caches_.end() && cit->second.mainContext &&
        cit->second.mainContext->IsSame(context)) {
      privacy_realm_caches_.erase(cit);
    }
  }

  bool OnProcessMessageReceived(CefRefPtr<CefBrowser> browser,
                                CefRefPtr<CefFrame> frame,
                                CefProcessId source_process,
                                CefRefPtr<CefProcessMessage> message) override {
    if (!browser || !message) {
      return false;
    }
    const std::string name = message->GetName().ToString();
    if (name == "sx.copy_image_at") {
      CefRefPtr<CefListValue> args = message->GetArgumentList();
      CefRefPtr<CefFrame> targetFrame = (frame && frame->IsValid()) ? frame : browser->GetMainFrame();
      if (args && args->GetSize() >= 3 && targetFrame && targetFrame->IsValid()) {
        int clickX = args->GetInt(0);
        int clickY = args->GetInt(1);
        std::string srcUrl = args->GetString(2).ToString();
        CefRefPtr<CefV8Context> ctx = targetFrame->GetV8Context();
        if (ctx && ctx->Enter()) {
          CefRefPtr<CefV8Value> fn;
          CefRefPtr<CefV8Exception> ex;
          const char* kCopyImgJS = R"JS(
            (function(x, y, srcUrl, sendData) {
              function deepHit(px, py) {
                let el = null;
                try { el = document.elementFromPoint(px, py); } catch (_) { return null; }
                let guard = 0;
                while (el && el.shadowRoot && el.shadowRoot.elementFromPoint && guard++ < 6) {
                  let inner = null;
                  try { inner = el.shadowRoot.elementFromPoint(px, py); } catch (_) {}
                  if (!inner || inner === el) break;
                  el = inner;
                }
                return el;
              }
              function drawToPng(imgEl) {
                const w = imgEl.naturalWidth || imgEl.width || 0;
                const h = imgEl.naturalHeight || imgEl.height || 0;
                if (w <= 0 || h <= 0) return null;
                const c = document.createElement('canvas');
                c.width = w; c.height = h;
                const g = c.getContext('2d');
                if (!g) return null;
                g.drawImage(imgEl, 0, 0, w, h);
                return c.toDataURL('image/png');
              }
              try {
                let target = deepHit(x, y);
                if (target && target.tagName !== 'IMG' && target.tagName !== 'CANVAS') {
                  const imgs = document.querySelectorAll('img');
                  for (let i = 0; i < imgs.length; i++) {
                    if (imgs[i].currentSrc === srcUrl || imgs[i].src === srcUrl) { target = imgs[i]; break; }
                  }
                }
                if (target && target.tagName === 'CANVAS') {
                  try { const d = target.toDataURL('image/png'); if (d) { sendData(d); return; } } catch (_) {}
                }
                if (target && target.tagName === 'IMG' && target.complete) {
                  try { const d = drawToPng(target); if (d) { sendData(d); return; } } catch (_) {}
                }
              } catch (_) {}
              if (srcUrl) {
                fetch(srcUrl, { credentials: 'include' }).then(r => r.ok ? r.blob() : null).then(blob => {
                  if (!blob) return;
                  if (blob.type === 'image/svg+xml') {
                    const objUrl = URL.createObjectURL(blob);
                    const im = new Image();
                    im.onload = () => {
                      try { const d = drawToPng(im); if (d) sendData(d); } catch (_) {}
                      URL.revokeObjectURL(objUrl);
                    };
                    im.onerror = () => URL.revokeObjectURL(objUrl);
                    im.src = objUrl;
                    return;
                  }
                  const fr = new FileReader();
                  fr.onloadend = () => { if (typeof fr.result === 'string') sendData(fr.result); };
                  fr.readAsDataURL(blob);
                }).catch(() => {});
              }
            })
          )JS";
          if (ctx->Eval(kCopyImgJS, CefString(), 0, fn, ex) && fn && fn->IsFunction()) {
            CefRefPtr<CefV8Handler> handler = new SXTelemetryV8Handler(browser, targetFrame);
            CefV8ValueList vargs;
            vargs.push_back(CefV8Value::CreateInt(clickX));
            vargs.push_back(CefV8Value::CreateInt(clickY));
            vargs.push_back(CefV8Value::CreateString(srcUrl));
            vargs.push_back(CefV8Value::CreateFunction("sendCopyImageData", handler));
            fn->ExecuteFunction(nullptr, vargs);
          }
          ctx->Exit();
        }
      }
      return true;
    }
    if (name == "sx.bg_media_gate") {
      CefRefPtr<CefListValue> args = message->GetArgumentList();
      if (args && args->GetSize() >= 1) {
        bool deferMedia = args->GetBool(0);
        int bid = browser->GetIdentifier();
        auto pit = privacy_configs_.find(bid);
        if (pit == privacy_configs_.end()) {
          SXPrivacyRenderConfig initial = SXLaunchPrivacyConfig();
          initial.ref_count = 0;
          pit = privacy_configs_.emplace(bid, std::move(initial)).first;
        }
        pit->second.defer_media = deferMedia;
        std::string js = std::string("window.__sxSetDeferMedia && window.__sxSetDeferMedia(") +
                         (deferMedia ? "true" : "false") + ");";
        std::vector<CefString> frameIDs;
        browser->GetFrameIdentifiers(frameIDs);
        if (frameIDs.empty()) {
          CefRefPtr<CefFrame> target = frame ? frame : browser->GetMainFrame();
          if (target && target->IsValid()) {
            target->ExecuteJavaScript(js, CefString(), 0);
          }
        } else {
          for (const CefString& fid : frameIDs) {
            CefRefPtr<CefFrame> f = browser->GetFrameByIdentifier(fid);
            if (f && f->IsValid()) {
              f->ExecuteJavaScript(js, CefString(), 0);
            }
          }
        }
      }
      return true;
    }
    if (name == "sx.top_inset") {
      CefRefPtr<CefListValue> args = message->GetArgumentList();
      if (args && args->GetSize() >= 1) {
        int inset = std::max(0, args->GetInt(0));
        bool hasGlass = (args->GetSize() >= 2 && args->GetType(1) == VTYPE_BOOL);
        bool glassMode = hasGlass ? args->GetBool(1) : false;
        auto pit = privacy_configs_.find(browser->GetIdentifier());
        if (pit != privacy_configs_.end()) {
          pit->second.top_inset = inset;
          if (hasGlass) pit->second.glass_mode = glassMode;
        }
        CefRefPtr<CefFrame> main = browser->GetMainFrame();
        if (main && SXStartsWithCaseInsensitive(main->GetURL().ToString(), "devtools://")) inset = 0;
        if (main) {
          std::string js = "window.__sxSetTopInset && window.__sxSetTopInset(" + std::to_string(inset) + ");";
          if (hasGlass) {
            js += std::string("window.__sxSetGlassMode && window.__sxSetGlassMode(") + (glassMode ? "true" : "false") + ");";
          }
          main->ExecuteJavaScript(js, CefString(), 0);
        }
      }
      return true;
    }
    if (name == "sx_privacy_config_update") {
      CefRefPtr<CefListValue> args = message->GetArgumentList();
      if (args && args->GetSize() >= 1 && args->GetType(0) == VTYPE_DICTIONARY) {
        CefRefPtr<CefDictionaryValue> dict = args->GetDictionary(0);
        if (dict) {
          int bid = browser->GetIdentifier();
          auto pit = privacy_configs_.find(bid);
          if (pit == privacy_configs_.end()) {
            SXPrivacyRenderConfig initial = SXLaunchPrivacyConfig();
            initial.ref_count = 1;
            pit = privacy_configs_.emplace(bid, std::move(initial)).first;
          }
          SXPrivacyRenderConfig& pcfg = pit->second;
          if (dict->HasKey("is_private") && dict->GetType("is_private") == VTYPE_BOOL) {
            pcfg.is_private = dict->GetBool("is_private");
          }
          if (dict->HasKey("session_salt") && dict->GetType("session_salt") == VTYPE_STRING) {
            std::string s = dict->GetString("session_salt").ToString();
            if (!s.empty()) pcfg.session_salt = std::move(s);
          }
          if (pcfg.session_salt.empty()) {
            pcfg.session_salt = SXDefaultSessionSalt();
          }
          if (dict->HasKey("fp_enabled") && dict->GetType("fp_enabled") == VTYPE_BOOL) {
            pcfg.fp_enabled = dict->GetBool("fp_enabled");
          }
          if (dict->HasKey("fp_scope") && dict->GetType("fp_scope") == VTYPE_INT) {
            pcfg.fp_scope = dict->GetInt("fp_scope");
          }
          if (dict->HasKey("gpc_enabled") && dict->GetType("gpc_enabled") == VTYPE_BOOL) {
            pcfg.gpc_enabled = dict->GetBool("gpc_enabled");
          }
          if (dict->HasKey("level") && dict->GetType("level") == VTYPE_INT) {
            pcfg.level = dict->GetInt("level");
          }
          if (dict->HasKey("cb_default") && dict->GetType("cb_default") == VTYPE_INT) {
            pcfg.cb_default = dict->GetInt("cb_default");
          }
          if (dict->HasKey("mic_default") && dict->GetType("mic_default") == VTYPE_INT) {
            pcfg.mic_default = dict->GetInt("mic_default");
          }
          if (dict->HasKey("cam_default") && dict->GetType("cam_default") == VTYPE_INT) {
            pcfg.cam_default = dict->GetInt("cam_default");
          }
          auto loadHostList = [&](const char* key, std::unordered_set<std::string>& dest) {
            if (dict->HasKey(key) && dict->GetType(key) == VTYPE_LIST) {
              dest.clear();
              CefRefPtr<CefListValue> list = dict->GetList(key);
              if (list) {
                size_t count = list->GetSize();
                for (size_t i = 0; i < count; ++i) {
                  if (list->GetType(i) == VTYPE_STRING) {
                    std::string h = SXNormalizeHost(list->GetString(i).ToString());
                    if (!h.empty()) dest.insert(std::move(h));
                  }
                }
              }
            }
          };
          loadHostList("disabled_hosts", pcfg.disabled_hosts);
          loadHostList("enabled_hosts", pcfg.enabled_hosts);
          loadHostList("mic_allowed_hosts", pcfg.mic_allowed_hosts);
          loadHostList("cam_allowed_hosts", pcfg.cam_allowed_hosts);
        }
      }
      return true;
    }
    if (name != "sx.scroll_phase" && name != "sx.reset_overscroll" &&
        name != "sx.cws_state" && name != "sx.probe_point" && name != "sx.scroll_to") {
      return false;
    }
    auto it = frame ? frame_hooks_.find(frame->GetIdentifier().ToString()) : frame_hooks_.end();
    if (it == frame_hooks_.end() && browser && browser->GetMainFrame()) {
      it = frame_hooks_.find(browser->GetMainFrame()->GetIdentifier().ToString());
    }
    if (it == frame_hooks_.end() || !it->second.context) {
      return true;
    }
    CefRefPtr<CefV8Context> ctx = it->second.context;
    if (!ctx->Enter()) {
      return true;
    }
    if (name == "sx.scroll_phase" && it->second.onScrollPhaseFn &&
        it->second.onScrollPhaseFn->IsFunction()) {
      CefRefPtr<CefListValue> args = message->GetArgumentList();
      if (args && args->GetSize() >= 1) {
        CefV8ValueList v8Args;
        v8Args.push_back(CefV8Value::CreateString(args->GetString(0)));
        it->second.onScrollPhaseFn->ExecuteFunction(nullptr, v8Args);
      }
    } else if (name == "sx.reset_overscroll" && it->second.onResetOverscrollFn &&
               it->second.onResetOverscrollFn->IsFunction()) {
      CefV8ValueList v8Args;
      it->second.onResetOverscrollFn->ExecuteFunction(nullptr, v8Args);
    } else if (name == "sx.cws_state" && it->second.onCwsStateFn &&
               it->second.onCwsStateFn->IsFunction()) {
      CefRefPtr<CefListValue> args = message->GetArgumentList();
      if (args && args->GetSize() >= 4) {
        CefV8ValueList v8Args;
        v8Args.push_back(CefV8Value::CreateString(args->GetString(0)));
        v8Args.push_back(CefV8Value::CreateBool(args->GetBool(1)));
        v8Args.push_back(CefV8Value::CreateBool(args->GetBool(2)));
        v8Args.push_back(CefV8Value::CreateString(args->GetString(3)));
        it->second.onCwsStateFn->ExecuteFunction(nullptr, v8Args);
      }
    } else if (name == "sx.probe_point" && it->second.onProbePointFn &&
               it->second.onProbePointFn->IsFunction()) {
      CefRefPtr<CefListValue> args = message->GetArgumentList();
      if (args && args->GetSize() >= 2) {
        CefV8ValueList v8Args;
        v8Args.push_back(CefV8Value::CreateInt(args->GetInt(0)));
        v8Args.push_back(CefV8Value::CreateInt(args->GetInt(1)));
        it->second.onProbePointFn->ExecuteFunction(nullptr, v8Args);
      }
    } else if (name == "sx.scroll_to" && it->second.onScrollToFn &&
               it->second.onScrollToFn->IsFunction()) {
      CefRefPtr<CefListValue> args = message->GetArgumentList();
      if (args && args->GetSize() >= 1) {
        CefV8ValueList v8Args;
        v8Args.push_back(CefV8Value::CreateDouble(args->GetDouble(0)));
        it->second.onScrollToFn->ExecuteFunction(nullptr, v8Args);
      }
    }
    ctx->Exit();
    return true;
  }

 private:
  void InstallPrivacyProtectionsIfNeeded(CefRefPtr<CefBrowser> browser,
                                         CefRefPtr<CefFrame> frame,
                                         CefRefPtr<CefV8Context> context) {
    if (!browser || !frame || !context) return;
    const int bid = browser->GetIdentifier();
    if (popup_contexts_.find(bid) != popup_contexts_.end()) {
      return;
    }

    const std::string frameURL = frame->GetURL().ToString();
    if (SXIsInternalScheme(frameURL)) {
      return;
    }

    CefRefPtr<CefFrame> mainFrame = browser->GetMainFrame();
    const std::string topURL =
        (frame->IsMain() || !mainFrame) ? frameURL : mainFrame->GetURL().ToString();
    if (SXIsInternalScheme(topURL)) {
      return;
    }

    if (frame->IsMain()) {
      if (frameURL.empty() || SXStartsWithCaseInsensitive(frameURL, "about:") ||
          !SXIsHttpScheme(frameURL)) {
        return;
      }
    } else {
      if (!SXIsHttpScheme(topURL)) {
        return;
      }
      if (!SXIsHttpScheme(frameURL) &&
          !frameURL.empty() &&
          !SXStartsWithCaseInsensitive(frameURL, "about:blank") &&
          !SXStartsWithCaseInsensitive(frameURL, "about:srcdoc") &&
          !SXStartsWithCaseInsensitive(frameURL, "blob:") &&
          !SXStartsWithCaseInsensitive(frameURL, "data:")) {
        return;
      }
    }

    auto cfgIt = privacy_configs_.find(bid);
    const SXPrivacyRenderConfig& cfg =
        (cfgIt != privacy_configs_.end()) ? cfgIt->second : SXLaunchPrivacyConfig();
    const std::string& sessionSalt =
        cfg.session_salt.empty() ? SXDefaultSessionSalt() : cfg.session_salt;

    const std::string topHost = SXExtractHostFromURL(topURL);
    const std::string frameHost = SXExtractHostFromURL(frameURL);
    bool siteProtectionsActive = (cfg.cb_default == 0);
    if (!topHost.empty()) {
      if (cfg.disabled_hosts.find(topHost) != cfg.disabled_hosts.end()) {
        siteProtectionsActive = false;
      } else if (cfg.enabled_hosts.find(topHost) != cfg.enabled_hosts.end()) {
        siteProtectionsActive = true;
      }
    }
    const bool applyGpc = cfg.gpc_enabled;
    const bool applyFp =
        cfg.fp_enabled && (cfg.fp_scope == 1 || cfg.is_private) && siteProtectionsActive;
    if (!applyGpc && !applyFp) {
      return;
    }

    std::string navNonce;
    if (frame->IsMain()) {
      navNonce = SXGenerateNavNonce();
      main_frame_nav_nonces_[bid] = navNonce;
    } else {
      auto nit = main_frame_nav_nonces_.find(bid);
      if (nit != main_frame_nav_nonces_.end() && !nit->second.empty()) {
        navNonce = nit->second;
      } else {
        navNonce = SXGenerateNavNonce();
        main_frame_nav_nonces_[bid] = navNonce;
      }
    }

    const std::string siteHost = !topHost.empty() ? topHost : (!frameHost.empty() ? frameHost : "local");
    const std::string siteReg = SXRegistrableDomain(siteHost);
    const std::string siteKey = !siteReg.empty() ? siteReg : siteHost;
    const std::string siteSeedStr = sessionSalt + "|" + siteKey;
    const std::string docSeedStr = siteSeedStr + "|" + navNonce;
    const bool mediaAllowedAudio =
        (cfg.mic_default == 2) || (!topHost.empty() && cfg.mic_allowed_hosts.count(topHost) > 0);
    const bool mediaAllowedVideo =
        (cfg.cam_default == 2) || (!topHost.empty() && cfg.cam_allowed_hosts.count(topHost) > 0);

    static const char* const kPrivacyJS = R"JS(
      (function(applyGpc, applyFp, fpLevel, siteSeedStr, docSeedStr, pageHost, frameHost, mediaAllowedAudio, mediaAllowedVideo, reportFpEvent) {
        'use strict';

        // --- Deterministic PRNG helpers ---
        function hashSeed32(str) {
          let h = 0x811c9dc5;
          for (let i = 0; i < str.length; i++) {
            h ^= str.charCodeAt(i);
            h = Math.imul(h, 0x01000193);
          }
          h ^= h >>> 16;
          h = Math.imul(h, 0x85ebca6b);
          h ^= h >>> 13;
          h = Math.imul(h, 0xc2b2ae35);
          h ^= h >>> 16;
          return (h >>> 0) || 0x9e3779b9;
        }

        function mulberry32(seed) {
          let a = seed >>> 0;
          return function() {
            a = (a + 0x6D2B79F5) >>> 0;
            let t = Math.imul(a ^ (a >>> 15), 1 | a);
            t = (t + Math.imul(t ^ (t >>> 7), 61 | t)) ^ t;
            return ((t ^ (t >>> 14)) >>> 0) / 4294967296;
          };
        }

        const siteSeed = hashSeed32(siteSeedStr || 'default');
        const docSeed = hashSeed32(docSeedStr || siteSeedStr || 'default');

        // Shared across parent document & all same-origin iframe realms.
        const reportedApis = new Set();
        function reportFp(api) {
          if (typeof reportFpEvent !== 'function') return;
          if (reportedApis.has(api)) return;
          reportedApis.add(api);
          try {
            reportFpEvent(JSON.stringify({
              api: api,
              pageHost: pageHost || '',
              frameHost: frameHost || ''
            }));
          } catch (_) {}
        }

        const mediaGrantState = {
          audio: !!mediaAllowedAudio,
          video: !!mediaAllowedVideo
        };

        const patchedRealms = new WeakSet();
        // Single shared WeakMap across top window and all patched same-origin iframe realms
        // so cross-realm Function.prototype.toString.call(...) always sees [native code].
        const nativeStrings = new WeakMap();

        function farblePixels(data, width, height) {
          const total = (width | 0) * (height | 0);
          if (!data || total < 16 || data.length < total * 4) return false;
          const prng = mulberry32(
            (docSeed ^ Math.imul(width | 0, 0x9e3779b1) ^ Math.imul(height | 0, 0x85ebca6b)) >>> 0
          );
          const targetNudges = Math.min(8, Math.max(2, total >> 8));
          let nudged = 0;
          const visited = new Set();
          const maxProbes = Math.min(total, 128);
          for (let i = 0; i < maxProbes && nudged < targetNudges; i++) {
            const px = Math.floor(prng() * total);
            if (visited.has(px)) continue;
            visited.add(px);
            const off = px * 4;
            if (data[off + 3] > 0) {
              const ch = Math.floor(prng() * 3);
              const dir = prng() < 0.5 ? -1 : 1;
              const v = data[off + ch];
              data[off + ch] = (v + dir >= 0 && v + dir <= 255) ? (v + dir) : (v - dir);
              nudged++;
            }
          }
          if (nudged === 0) {
            const stride = Math.max(1, Math.floor(total / 128));
            const start = Math.floor(prng() * stride);
            for (let px = start; px < total && nudged < targetNudges; px += stride) {
              const off = px * 4;
              if (data[off + 3] > 0) {
                const ch = Math.floor(prng() * 3);
                const dir = prng() < 0.5 ? -1 : 1;
                const v = data[off + ch];
                data[off + ch] = (v + dir >= 0 && v + dir <= 255) ? (v + dir) : (v - dir);
                nudged++;
              }
            }
          }
          if (nudged === 0 && total <= 131072) {
            for (let px = 0; px < total && nudged < 2; px++) {
              const off = px * 4;
              if (data[off + 3] > 0) {
                const ch = Math.floor(prng() * 3);
                const dir = prng() < 0.5 ? -1 : 1;
                const v = data[off + ch];
                data[off + ch] = (v + dir >= 0 && v + dir <= 255) ? (v + dir) : (v - dir);
                nudged++;
              }
            }
          }
          return nudged > 0;
        }

        function audioDeltaAt(channelSeed, idx) {
          let h = (channelSeed ^ Math.imul(idx | 0, 0x9e3779b1)) >>> 0;
          h ^= h >>> 16;
          h = Math.imul(h, 0x85ebca6b);
          h ^= h >>> 13;
          h = Math.imul(h, 0xc2b2ae35);
          h ^= h >>> 16;
          return (((h >>> 0) / 4294967296) - 0.5) * 2e-7;
        }

        function audioChannelParams(bufLen, ch) {
          const channelSeed = (docSeed ^ Math.imul(bufLen | 0, 0x9e3779b1) ^ Math.imul((ch | 0) + 1, 0x85ebca6b)) >>> 0;
          const stride = Math.max(1, Math.min(16, (bufLen | 0) >> 4));
          const start = (channelSeed >>> 0) % stride;
          return { channelSeed, stride, start };
        }

        function hasNonZeroSamples(arr) {
          const checkStep = Math.max(1, Math.floor(arr.length / 256));
          for (let i = 0; i < arr.length; i += checkStep) {
            if (arr[i] !== 0) return true;
          }
          return false;
        }

        // Deterministic site-scoped benign plugin metadata (prevents cross-site plugin correlation
        // while keeping native PDF viewers and PluginArray WebIDL semantics 100% intact).
        const kPluginWordsA = [
          'WebKit', 'Core', 'Quartz', 'Apple', 'Document', 'Media', 'Graphic', 'Vector',
          'Standard', 'Portable', 'Universal', 'System', 'Native', 'Open', 'Modern', 'Secure',
          'Digital', 'Rich', 'Smart', 'Adaptive', 'Clean', 'Unified', 'Classic', 'Dynamic',
          'Compact', 'Trusted', 'Direct', 'Modular', 'Express', 'Quick', 'Lite', 'Pro'
        ];
        const kPluginWordsB = [
          'Document', 'Content', 'Layout', 'Format', 'Display', 'Render', 'Canvas', 'Stream',
          'Asset', 'Page', 'Print', 'Sheet', 'Frame', 'Text', 'Font', 'Vector',
          'Codec', 'Buffer', 'Surface', 'Bridge', 'Engine', 'Handler', 'Module', 'Service',
          'Viewer', 'Reader', 'Helper', 'Support', 'Runtime', 'Adapter', 'Filter', 'Loader'
        ];
        function buildSitePluginDescriptor() {
          const p = mulberry32((siteSeed ^ 0x504c5547) >>> 0);
          const w1 = kPluginWordsA[Math.floor(p() * kPluginWordsA.length)];
          const w2 = kPluginWordsB[Math.floor(p() * kPluginWordsB.length)];
          const tag = Math.floor(p() * 900 + 100);
          const name = w1 + ' ' + w2 + ' Viewer ' + tag;
          const description = w1 + ' ' + w2 + ' Document Handler';
          const filename = ('internal-' + w1 + '-' + w2 + '-' + tag).toLowerCase();
          return { name, description, filename };
        }
        const sitePluginMeta = buildSitePluginDescriptor();

        function installIntoRealm(win) {
          if (!win) return;
          let realmObject = null;
          let realmFunction = null;
          try {
            realmObject = win.Object;
            realmFunction = win.Function;
            if (!realmObject || !realmFunction) return;
            if (patchedRealms.has(realmObject)) return;
            patchedRealms.add(realmObject);
          } catch (_) {
            return;
          }

          const origFnToString = realmFunction.prototype.toString;

          function maskAsNative(fn, name, length) {
            try {
              realmObject.defineProperty(fn, 'name', {
                value: name,
                writable: false,
                enumerable: false,
                configurable: true
              });
            } catch (_) {}
            if (typeof length === 'number') {
              try {
                realmObject.defineProperty(fn, 'length', {
                  value: length,
                  writable: false,
                  enumerable: false,
                  configurable: true
                });
              } catch (_) {}
            }
            nativeStrings.set(fn, 'function ' + name + '() { [native code] }');
            return fn;
          }

          const wrappedToString = ({
            toString() {
              if (typeof this === 'function' && nativeStrings.has(this)) {
                return nativeStrings.get(this);
              }
              return origFnToString.call(this);
            }
          }).toString;
          maskAsNative(wrappedToString, 'toString', 0);

          try {
            realmObject.defineProperty(realmFunction.prototype, 'toString', {
              value: wrappedToString,
              writable: true,
              enumerable: false,
              configurable: true
            });
          } catch (_) {}

          function wrapMethod(proto, prop, impl) {
            if (!proto) return null;
            const desc = realmObject.getOwnPropertyDescriptor(proto, prop);
            if (!desc || typeof desc.value !== 'function') return null;
            const orig = desc.value;
            const wrapped = ({
              [prop]() {
                return impl.call(this, orig, arguments);
              }
            })[prop];
            maskAsNative(wrapped, prop, orig.length);
            try {
              realmObject.defineProperty(proto, prop, {
                value: wrapped,
                writable: desc.writable,
                enumerable: desc.enumerable,
                configurable: desc.configurable
              });
            } catch (_) {}
            return orig;
          }

          function wrapGetter(proto, prop, impl) {
            if (!proto) return null;
            const desc = realmObject.getOwnPropertyDescriptor(proto, prop);
            if (!desc || typeof desc.get !== 'function') return null;
            const origGet = desc.get;
            const getterName = 'get ' + prop;
            const wrappedGet = ({
              [getterName]() {
                return impl.call(this, origGet);
              }
            })[getterName];
            maskAsNative(wrappedGet, getterName, 0);
            try {
              realmObject.defineProperty(proto, prop, {
                get: wrappedGet,
                set: desc.set,
                enumerable: desc.enumerable,
                configurable: desc.configurable
              });
            } catch (_) {}
            return origGet;
          }

          // --- Synchronously protect same-origin iframes (closes #canvas-iframe / #rtc-iframe escapes) ---
          function hookFrameElement(ctor) {
            const proto = ctor && ctor.prototype;
            if (!proto) return;
            wrapGetter(proto, 'contentWindow', function(origGet) {
              const cw = origGet.call(this);
              try {
                if (cw && cw !== win) installIntoRealm(cw);
              } catch (_) {}
              return cw;
            });
            wrapGetter(proto, 'contentDocument', function(origGet) {
              const cd = origGet.call(this);
              try {
                const cw = cd && cd.defaultView;
                if (cw && cw !== win) installIntoRealm(cw);
              } catch (_) {}
              return cd;
            });
          }
          hookFrameElement(win.HTMLIFrameElement);
          hookFrameElement(win.HTMLFrameElement);
          hookFrameElement(win.HTMLObjectElement);

          // --- Early Document-Start Global Privacy Control (GPC) ---
          const navCtor = win.Navigator;
          const navProto = navCtor ? navCtor.prototype : null;
          if (applyGpc && navProto) {
            const existingGpc = realmObject.getOwnPropertyDescriptor(navProto, 'globalPrivacyControl');
            const gpcGet = ({
              ['get globalPrivacyControl']() {
                if (!this || (!(this instanceof navCtor) &&
                    realmObject.prototype.toString.call(this) !== '[object Navigator]')) {
                  throw new win.TypeError('Illegal invocation');
                }
                return true;
              }
            })['get globalPrivacyControl'];
            maskAsNative(gpcGet, 'get globalPrivacyControl', 0);
            try {
              realmObject.defineProperty(navProto, 'globalPrivacyControl', {
                get: gpcGet,
                set: existingGpc ? existingGpc.set : undefined,
                enumerable: true,
                configurable: true
              });
            } catch (_) {}
          }

          if (!applyFp) return;

          // --- 1. Canvas 2D & OffscreenCanvas Readback Farbling ---
          const MAX_FARBLE_PIXELS = 2048 * 2048;
          const htmlCanvasProto = win.HTMLCanvasElement ? win.HTMLCanvasElement.prototype : null;
          const ctx2dProto = win.CanvasRenderingContext2D ? win.CanvasRenderingContext2D.prototype : null;
          const canvasColorSpaces = new WeakMap();
          const origGetContext = wrapMethod(htmlCanvasProto, 'getContext', function(orig, args) {
            const ctx = orig.apply(this, args);
            if (ctx && args[0] === '2d' && typeof ctx.getContextAttributes === 'function') {
              try {
                const attrs = ctx.getContextAttributes();
                if (attrs && attrs.colorSpace) {
                  canvasColorSpaces.set(this, attrs.colorSpace);
                }
              } catch (_) {}
            }
            return ctx;
          });
          const origDrawImage = ctx2dProto && typeof ctx2dProto.drawImage === 'function'
            ? ctx2dProto.drawImage
            : null;
          const origPutImageData = ctx2dProto && typeof ctx2dProto.putImageData === 'function'
            ? ctx2dProto.putImageData
            : null;
          const origGetImageData = wrapMethod(ctx2dProto, 'getImageData', function(orig, args) {
            const img = orig.apply(this, args);
            if (img && img.data && (img.width | 0) * (img.height | 0) >= 16) {
              if (farblePixels(img.data, img.width, img.height)) {
                reportFp('canvas');
              }
            }
            return img;
          });

          function createCloneContext2d(clone, origGetCtx, colorSpace) {
            if (colorSpace) {
              try {
                const csCtx = origGetCtx.call(clone, '2d', { willReadFrequently: true, colorSpace: colorSpace });
                if (csCtx) return csCtx;
              } catch (_) {}
            }
            return origGetCtx.call(clone, '2d', { willReadFrequently: true });
          }

          function cloneAndFarbleCanvas(canvas, w, h) {
            const doc = canvas.ownerDocument || win.document;
            if (!doc || typeof doc.createElement !== 'function') return null;
            const clone = doc.createElement('canvas');
            clone.width = w;
            clone.height = h;
            const ctx = createCloneContext2d(clone, origGetContext, canvasColorSpaces.get(canvas));
            if (!ctx) return null;
            origDrawImage.call(ctx, canvas, 0, 0);
            const img = origGetImageData.call(ctx, 0, 0, w, h);
            if (!farblePixels(img.data, w, h)) return null;
            origPutImageData.call(ctx, img, 0, 0);
            return clone;
          }

          wrapMethod(htmlCanvasProto, 'toDataURL', function(orig, args) {
            let w = 0, h = 0;
            try {
              w = this.width | 0;
              h = this.height | 0;
            } catch (_) {
              return orig.apply(this, args);
            }
            const pxCount = w * h;
            if (w <= 0 || h <= 0 || pxCount < 16 || pxCount > MAX_FARBLE_PIXELS ||
                !origGetContext || !origDrawImage || !origGetImageData || !origPutImageData) {
              return orig.apply(this, args);
            }
            try {
              const clone = cloneAndFarbleCanvas(this, w, h);
              if (!clone) return orig.apply(this, args);
              reportFp('canvas');
              return orig.apply(clone, args);
            } catch (_) {
              return orig.apply(this, args);
            }
          });

          wrapMethod(htmlCanvasProto, 'toBlob', function(orig, args) {
            let w = 0, h = 0;
            try {
              w = this.width | 0;
              h = this.height | 0;
            } catch (_) {
              return orig.apply(this, args);
            }
            const pxCount = w * h;
            if (w <= 0 || h <= 0 || pxCount < 16 || pxCount > MAX_FARBLE_PIXELS ||
                !origGetContext || !origDrawImage || !origGetImageData || !origPutImageData) {
              return orig.apply(this, args);
            }
            try {
              const clone = cloneAndFarbleCanvas(this, w, h);
              if (!clone) return orig.apply(this, args);
              reportFp('canvas');
              return orig.apply(clone, args);
            } catch (_) {
              return orig.apply(this, args);
            }
          });

          const OrigOffscreenCanvas = win.OffscreenCanvas || null;
          if (OrigOffscreenCanvas) {
            const offProto = OrigOffscreenCanvas.prototype;
            const offCtxProto = win.OffscreenCanvasRenderingContext2D
              ? win.OffscreenCanvasRenderingContext2D.prototype
              : null;
            const offColorSpaces = new WeakMap();
            const origOffGetContext = wrapMethod(offProto, 'getContext', function(orig, args) {
              const ctx = orig.apply(this, args);
              if (ctx && args[0] === '2d' && typeof ctx.getContextAttributes === 'function') {
                try {
                  const attrs = ctx.getContextAttributes();
                  if (attrs && attrs.colorSpace) {
                    offColorSpaces.set(this, attrs.colorSpace);
                  }
                } catch (_) {}
              }
              return ctx;
            });
            const origOffDrawImage = offCtxProto && typeof offCtxProto.drawImage === 'function'
              ? offCtxProto.drawImage
              : null;
            const origOffPutImageData = offCtxProto && typeof offCtxProto.putImageData === 'function'
              ? offCtxProto.putImageData
              : null;
            const origOffGetImageData = wrapMethod(offCtxProto, 'getImageData', function(orig, args) {
              const img = orig.apply(this, args);
              if (img && img.data && (img.width | 0) * (img.height | 0) >= 16) {
                if (farblePixels(img.data, img.width, img.height)) {
                  reportFp('canvas');
                }
              }
              return img;
            });
            wrapMethod(offProto, 'convertToBlob', function(orig, args) {
              let w = 0, h = 0;
              try {
                w = this.width | 0;
                h = this.height | 0;
              } catch (_) {
                return orig.apply(this, args);
              }
              const pxCount = w * h;
              if (w <= 0 || h <= 0 || pxCount < 16 || pxCount > MAX_FARBLE_PIXELS ||
                  !origOffGetContext || !origOffDrawImage || !origOffGetImageData || !origOffPutImageData) {
                return orig.apply(this, args);
              }
              try {
                const clone = new OrigOffscreenCanvas(w, h);
                const ctx = createCloneContext2d(clone, origOffGetContext, offColorSpaces.get(this));
                if (!ctx) return orig.apply(this, args);
                origOffDrawImage.call(ctx, this, 0, 0);
                const img = origOffGetImageData.call(ctx, 0, 0, w, h);
                if (!farblePixels(img.data, w, h)) return orig.apply(this, args);
                origOffPutImageData.call(ctx, img, 0, 0);
                reportFp('canvas');
                return orig.apply(clone, args);
              } catch (_) {
                return orig.apply(this, args);
              }
            });
          }

          // --- 2. WebGL / WebGL2 Mitigation ---
          function wrapWebGL(proto) {
            if (!proto) return;
            wrapMethod(proto, 'getParameter', function(orig, args) {
              const pname = args[0];
              const val = orig.apply(this, args);
              if (pname === 0x9245) {
                if (val !== null && val !== undefined) {
                  reportFp('webgl');
                  return 'Google Inc. (Apple)';
                }
                return val;
              }
              if (pname === 0x9246) {
                if (val !== null && val !== undefined) {
                  reportFp('webgl');
                  return 'ANGLE (Apple, ANGLE Metal Renderer: Apple GPU, Unspecified Version)';
                }
                return val;
              }
              if (fpLevel === 1 && val !== null && val !== undefined) {
                if (typeof val === 'number') {
                  switch (pname) {
                    case 0x0D33: return Math.min(val, 16384);
                    case 0x851C: return Math.min(val, 8192);
                    case 0x84E8: return Math.min(val, 8192);
                    case 0x8872: return Math.min(val, 16);
                    case 0x8B4C: return Math.min(val, 16);
                    case 0x8B4D: return Math.min(val, 32);
                    case 0x8869: return Math.min(val, 16);
                    case 0x8DFC: return Math.min(val, 30);
                    case 0x8DFB: return Math.min(val, 1024);
                    case 0x8DFD: return Math.min(val, 1024);
                    case 0x8D57: return Math.min(val, 4);
                    default: break;
                  }
                } else if (pname === 0x0D3A && typeof val.length === 'number' && val.length >= 2) {
                  val[0] = Math.min(val[0], 16384);
                  val[1] = Math.min(val[1], 16384);
                }
              }
              return val;
            });

            wrapMethod(proto, 'getSupportedExtensions', function(orig, args) {
              const exts = orig.apply(this, args);
              if (!Array.isArray(exts) || exts.length <= 1) return exts;
              const out = exts.slice();
              const prng = mulberry32((siteSeed ^ 0x57474c45) >>> 0);
              for (let i = out.length - 1; i > 0; i--) {
                const j = Math.floor(prng() * (i + 1));
                const tmp = out[i];
                out[i] = out[j];
                out[j] = tmp;
              }
              reportFp('webgl');
              return out;
            });

            wrapMethod(proto, 'readPixels', function(orig, args) {
              const res = orig.apply(this, args);
              const width = args[2] | 0;
              const height = args[3] | 0;
              const pixels = args[6];
              const dstOffset = args.length >= 8 ? (args[7] >>> 0) : 0;
              const isByteView = pixels && ArrayBuffer.isView(pixels) && pixels.BYTES_PER_ELEMENT === 1;
              if (isByteView && width > 0 && height > 0 &&
                  width * height >= 16 && dstOffset < pixels.length) {
                const view = dstOffset > 0 ? pixels.subarray(dstOffset) : pixels;
                if (view.length >= width * height * 4) {
                  if (farblePixels(view, width, height)) {
                    reportFp('webgl');
                  }
                } else if (view.length >= 16) {
                  const prng = mulberry32(
                    (docSeed ^ Math.imul(width, 0x9e3779b1) ^ Math.imul(height, 0x85ebca6b)) >>> 0
                  );
                  const nudges = Math.min(8, Math.max(2, view.length >> 8));
                  for (let i = 0; i < nudges; i++) {
                    const idx = Math.floor(prng() * view.length);
                    const dir = prng() < 0.5 ? -1 : 1;
                    const v = view[idx];
                    view[idx] = (v + dir >= 0 && v + dir <= 255) ? (v + dir) : (v - dir);
                  }
                  reportFp('webgl');
                }
              }
              return res;
            });
          }

          if (win.WebGLRenderingContext) {
            wrapWebGL(win.WebGLRenderingContext.prototype);
          }
          if (win.WebGL2RenderingContext) {
            wrapWebGL(win.WebGL2RenderingContext.prototype);
          }

          // --- 3. AudioContext Fingerprint Mitigation ---
          const farbledAudioBuffers = new WeakMap();
          const audioBufProto = win.AudioBuffer ? win.AudioBuffer.prototype : null;
          wrapMethod(audioBufProto, 'getChannelData', function(orig, args) {
            const buf = orig.apply(this, args);
            if (buf && buf.length >= 16) {
              const ch = args[0] | 0;
              let chSet = farbledAudioBuffers.get(this);
              if ((!chSet || !chSet.has(ch)) && hasNonZeroSamples(buf)) {
                const p = audioChannelParams(buf.length, ch);
                for (let i = p.start; i < buf.length; i += p.stride) {
                  buf[i] += audioDeltaAt(p.channelSeed, i);
                }
                if (!chSet) {
                  chSet = new Set();
                  farbledAudioBuffers.set(this, chSet);
                }
                chSet.add(ch);
                reportFp('audio');
              }
            }
            return buf;
          });

          wrapMethod(audioBufProto, 'copyFromChannel', function(orig, args) {
            orig.apply(this, args);
            const dst = args[0];
            const ch = args[1] | 0;
            const bufferOffset = args.length >= 3 ? (args[2] >>> 0) : 0;
            const bufLen = this && typeof this.length === 'number' ? (this.length | 0) : 0;
            const isFloatView = dst && ArrayBuffer.isView(dst) && dst.BYTES_PER_ELEMENT === 4;
            if (isFloatView && dst.length > 0 && bufLen >= 16) {
              const chSet = farbledAudioBuffers.get(this);
              if ((!chSet || !chSet.has(ch)) && hasNonZeroSamples(dst)) {
                const p = audioChannelParams(bufLen, ch);
                const end = Math.min(bufLen, bufferOffset + dst.length);
                if (end > bufferOffset) {
                  let first = p.start;
                  if (first < bufferOffset) {
                    const rem = (bufferOffset - first) % p.stride;
                    first = rem === 0 ? bufferOffset : (bufferOffset + p.stride - rem);
                  }
                  for (let i = first; i < end; i += p.stride) {
                    dst[i - bufferOffset] += audioDeltaAt(p.channelSeed, i);
                  }
                  reportFp('audio');
                }
              }
            }
          });

          const analyserProto = win.AnalyserNode ? win.AnalyserNode.prototype : null;
          wrapMethod(analyserProto, 'getFloatFrequencyData', function(orig, args) {
            orig.apply(this, args);
            const arr = args[0];
            if (arr && ArrayBuffer.isView(arr) && arr.BYTES_PER_ELEMENT === 4 && arr.length > 0) {
              const prng = mulberry32((docSeed ^ Math.imul(arr.length, 0xc2b2ae35)) >>> 0);
              const stride = Math.max(1, Math.min(8, arr.length >> 4));
              const start = Math.floor(prng() * stride);
              for (let i = start; i < arr.length; i += stride) {
                if (Number.isFinite(arr[i])) {
                  arr[i] += (prng() - 0.5) * 2e-7;
                }
              }
              reportFp('audio');
            }
          });

          wrapMethod(analyserProto, 'getByteFrequencyData', function(orig, args) {
            orig.apply(this, args);
            const arr = args[0];
            if (arr && ArrayBuffer.isView(arr) && arr.BYTES_PER_ELEMENT === 1 && arr.length > 0) {
              const prng = mulberry32((docSeed ^ Math.imul(arr.length, 0x85ebca6b)) >>> 0);
              const stride = Math.max(1, Math.min(8, arr.length >> 4));
              const start = Math.floor(prng() * stride);
              let touched = false;
              for (let i = start; i < arr.length; i += stride) {
                const v = arr[i];
                if (v > 0) {
                  const dir = prng() < 0.5 ? -1 : 1;
                  arr[i] = (v + dir >= 0 && v + dir <= 255) ? (v + dir) : (v - dir);
                  touched = true;
                }
              }
              if (touched) reportFp('audio');
            }
          });

          // --- 4. WebRTC MediaDevices Enumeration Scrubbing (zero mic label / groupId leak) ---
          const mediaDevicesProto = win.MediaDevices ? win.MediaDevices.prototype : null;
          if (mediaDevicesProto) {
            wrapMethod(mediaDevicesProto, 'getUserMedia', function(orig, args) {
              const constraints = args[0];
              const promise = orig.apply(this, args);
              if (promise && typeof promise.then === 'function') {
                return promise.then(function(stream) {
                  try {
                    if (constraints && constraints.audio) mediaGrantState.audio = true;
                    if (constraints && constraints.video) mediaGrantState.video = true;
                    if (stream && typeof stream.getAudioTracks === 'function' && stream.getAudioTracks().length > 0) {
                      mediaGrantState.audio = true;
                    }
                    if (stream && typeof stream.getVideoTracks === 'function' && stream.getVideoTracks().length > 0) {
                      mediaGrantState.video = true;
                    }
                  } catch (_) {}
                  return stream;
                });
              }
              return promise;
            });

            const mdiProto = win.MediaDeviceInfo ? win.MediaDeviceInfo.prototype : realmObject.prototype;
            function makeScrubbedDevice(kind) {
              const dev = realmObject.create(mdiProto);
              const defRO = function(k, v) {
                realmObject.defineProperty(dev, k, {
                  value: v,
                  writable: false,
                  enumerable: true,
                  configurable: true
                });
              };
              defRO('deviceId', '');
              defRO('groupId', '');
              defRO('kind', kind);
              defRO('label', '');
              const toJsonFn = maskAsNative(({
                toJSON() {
                  return { deviceId: '', kind: kind, label: '', groupId: '' };
                }
              }).toJSON, 'toJSON', 0);
              realmObject.defineProperty(dev, 'toJSON', {
                value: toJsonFn,
                writable: true,
                enumerable: false,
                configurable: true
              });
              return dev;
            }

            wrapMethod(mediaDevicesProto, 'enumerateDevices', function(orig, args) {
              const promise = orig.apply(this, args);
              if (!promise || typeof promise.then !== 'function') return promise;
              return promise.then(function(devices) {
                if (!Array.isArray(devices)) return devices;
                if (mediaGrantState.audio && mediaGrantState.video) return devices;
                const out = [];
                let sawAudioIn = false;
                let sawVideoIn = false;
                let scrubbed = false;
                for (let i = 0; i < devices.length; i++) {
                  const d = devices[i];
                  if (!d) continue;
                  const kind = d.kind;
                  if (kind === 'audioinput') {
                    if (mediaGrantState.audio) {
                      out.push(d);
                    } else {
                      if (d.label || d.deviceId || d.groupId || sawAudioIn) scrubbed = true;
                      if (!sawAudioIn) {
                        sawAudioIn = true;
                        out.push(makeScrubbedDevice('audioinput'));
                      }
                    }
                  } else if (kind === 'videoinput') {
                    if (mediaGrantState.video) {
                      out.push(d);
                    } else {
                      if (d.label || d.deviceId || d.groupId || sawVideoIn) scrubbed = true;
                      if (!sawVideoIn) {
                        sawVideoIn = true;
                        out.push(makeScrubbedDevice('videoinput'));
                      }
                    }
                  } else if (kind === 'audiooutput') {
                    if (mediaGrantState.audio) {
                      out.push(d);
                    } else {
                      scrubbed = true;
                    }
                  }
                }
                if (scrubbed) reportFp('mediaDevices');
                return out;
              });
            });
          }

          // --- 5. Hardware, Plugins, Battery & Timing Hardening ---
          if (navProto) {
            if (typeof navProto.getBattery === 'function') {
              const addL = maskAsNative(({ addEventListener() {} }).addEventListener, 'addEventListener', 2);
              const remL = maskAsNative(({ removeEventListener() {} }).removeEventListener, 'removeEventListener', 2);
              const dispE = maskAsNative(({ dispatchEvent() { return true; } }).dispatchEvent, 'dispatchEvent', 1);
              wrapMethod(navProto, 'getBattery', function(orig, args) {
                if (!this || (!(this instanceof navCtor) &&
                    realmObject.prototype.toString.call(this) !== '[object Navigator]')) {
                  return orig.apply(this, args);
                }
                reportFp('battery');
                return Promise.resolve({
                  charging: true,
                  chargingTime: 0,
                  dischargingTime: Infinity,
                  level: 1.0,
                  onchargingchange: null,
                  onchargingtimechange: null,
                  ondischargingtimechange: null,
                  onlevelchange: null,
                  addEventListener: addL,
                  removeEventListener: remL,
                  dispatchEvent: dispE
                });
              });
            }

            wrapGetter(navProto, 'hardwareConcurrency', function(origGet) {
              const val = origGet.call(this);
              reportFp('hardware');
              const real = (typeof val === 'number' && val >= 2) ? val : 8;
              const basePool = fpLevel === 1 ? [2, 4] : [2, 4, 6, 8];
              const pool = basePool.filter(function(c) { return c <= Math.max(4, real); });
              const choices = pool.length > 0 ? pool : [4];
              const prng = mulberry32((siteSeed ^ 0x48574343) >>> 0);
              return choices[Math.floor(prng() * choices.length)];
            });

            wrapGetter(navProto, 'deviceMemory', function(origGet) {
              origGet.call(this);
              reportFp('hardware');
              return 8;
            });

            // Preserve genuine native Chromium PDF PluginArray (5 uniform standard entries, zero hardware
            // entropy) without wrapping navigator.plugins in a Proxy or injecting fabricated plugins that
            // trigger Google BotGuard / Incognito CAPTCHAs.

            if (fpLevel === 1) {
              const addConnL = maskAsNative(({ addEventListener() {} }).addEventListener, 'addEventListener', 2);
              const remConnL = maskAsNative(({ removeEventListener() {} }).removeEventListener, 'removeEventListener', 2);
              const dispConnE = maskAsNative(({ dispatchEvent() { return true; } }).dispatchEvent, 'dispatchEvent', 1);
              const neutralConnection = {
                effectiveType: '4g',
                rtt: 50,
                downlink: 10,
                saveData: false,
                onchange: null,
                addEventListener: addConnL,
                removeEventListener: remConnL,
                dispatchEvent: dispConnE
              };
              wrapGetter(navProto, 'connection', function(origGet) {
                origGet.call(this);
                reportFp('hardware');
                return neutralConnection;
              });
            }
          }

          const perfProto = win.Performance ? win.Performance.prototype : null;
          if (perfProto) {
            const pDesc = realmObject.getOwnPropertyDescriptor(perfProto, 'now');
            if (pDesc && typeof pDesc.value === 'function') {
              const origPerfNow = pDesc.value;
              const wrappedPerfNow = ({
                now() {
                  return Math.round(origPerfNow.call(this) * 10) / 10;
                }
              }).now;
              maskAsNative(wrappedPerfNow, 'now', 0);
              try {
                realmObject.defineProperty(perfProto, 'now', {
                  value: wrappedPerfNow,
                  writable: pDesc.writable,
                  enumerable: pDesc.enumerable,
                  configurable: pDesc.configurable
                });
              } catch (_) {}
            }
          }
        }

        installIntoRealm(window);
        return installIntoRealm;
      })
    )JS";

    const std::string cacheKey = siteKey + "|" + navNonce + "|" +
                                 (applyGpc ? "1" : "0") + "|" +
                                 (applyFp ? "1" : "0") + "|" +
                                 std::to_string(cfg.level) + "|" +
                                 (mediaAllowedAudio ? "1" : "0") + "|" +
                                 (mediaAllowedVideo ? "1" : "0");

    // Fast path for same-origin/about/blob/data subframes: invoke the main frame's already-compiled
    // `installIntoRealm(subframeWindow)` directly instead of re-parsing/compiling 900 lines of JS
    // and double-wrapping prototypes on every iframe creation.
    if (!frame->IsMain() && (frameHost.empty() || frameHost == topHost)) {
      auto cit = privacy_realm_caches_.find(bid);
      if (cit != privacy_realm_caches_.end() &&
          cit->second.key == cacheKey &&
          cit->second.mainContext &&
          cit->second.mainContext->IsValid() &&
          cit->second.installIntoRealmFn &&
          cit->second.installIntoRealmFn->IsFunction()) {
        CefRefPtr<CefV8Value> subGlobal;
        if (context->Enter()) {
          subGlobal = context->GetGlobal();
          context->Exit();
        }
        if (subGlobal && cit->second.mainContext->Enter()) {
          CefV8ValueList callArgs;
          callArgs.push_back(subGlobal);
          cit->second.installIntoRealmFn->ExecuteFunction(nullptr, callArgs);
          bool ok = !cit->second.installIntoRealmFn->HasException();
          if (!ok) {
            cit->second.installIntoRealmFn->ClearException();
          }
          cit->second.mainContext->Exit();
          if (ok) {
            return;
          }
        }
      }
    }

    if (context->Enter()) {
      CefRefPtr<CefV8Value> privacyInstaller;
      CefRefPtr<CefV8Exception> privacyEx;
      if (context->Eval(kPrivacyJS, CefString(), 0, privacyInstaller, privacyEx) &&
          privacyInstaller && privacyInstaller->IsFunction()) {
        CefRefPtr<CefV8Handler> handler = new SXTelemetryV8Handler(browser, frame);
        CefV8ValueList args;
        args.push_back(CefV8Value::CreateBool(applyGpc));
        args.push_back(CefV8Value::CreateBool(applyFp));
        args.push_back(CefV8Value::CreateInt(cfg.level));
        args.push_back(CefV8Value::CreateString(siteSeedStr));
        args.push_back(CefV8Value::CreateString(docSeedStr));
        args.push_back(CefV8Value::CreateString(topHost));
        args.push_back(CefV8Value::CreateString(frameHost));
        args.push_back(CefV8Value::CreateBool(mediaAllowedAudio));
        args.push_back(CefV8Value::CreateBool(mediaAllowedVideo));
        args.push_back(CefV8Value::CreateFunction("reportPrivacyFpEvent", handler));
        CefRefPtr<CefV8Value> installIntoRealmFn = privacyInstaller->ExecuteFunction(nullptr, args);
        if (frame->IsMain() && installIntoRealmFn && installIntoRealmFn->IsFunction()) {
          privacy_realm_caches_[bid] = SXPrivacyRealmCache{context, installIntoRealmFn, cacheKey};
        }
      }
      context->Exit();
    }
  }

  void UpdateProcessNameForFrame(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame) {
    if (!browser || !frame) return;
    int bid = browser->GetIdentifier();
    if (!frame->IsMain() && main_frame_names_.find(bid) != main_frame_names_.end()) {
      return;
    }
    std::string url = frame->GetURL().ToString();
    std::string label = SXFormatDisplayNameForURL(url);
    if (label.empty()) return;
    if (frame->IsMain()) {
      main_frame_names_[bid] = label;
    } else {
      subframe_names_[bid] = label;
    }
    RefreshProcessDisplayName();
  }

  void RefreshProcessDisplayName() {
    if (!main_frame_names_.empty()) {
      SXSetProcessDisplayName(main_frame_names_.begin()->second);
      return;
    }
    if (!subframe_names_.empty()) {
      SXSetProcessDisplayName(subframe_names_.begin()->second);
      return;
    }
    SXSetProcessDisplayName(SXLS().default_name);
  }

  std::unordered_map<std::string, SXFrameHooks> frame_hooks_;
  std::unordered_map<int, SXPrivacyRealmCache> privacy_realm_caches_;
  std::unordered_map<int, SXPopupContextInfo> popup_contexts_;
  std::unordered_map<int, SXPrivacyRenderConfig> privacy_configs_;
  std::unordered_map<int, std::string> main_frame_nav_nonces_;
  std::unordered_map<int, std::string> main_frame_names_;
  std::unordered_map<int, std::string> subframe_names_;
  IMPLEMENT_REFCOUNTING(SXHelperApp);
};

}  // namespace

int main(int argc, char* argv[]) {
  // Parse live privacy switches synchronously (pure C++ — zero ObjC/CF/GCD calls)
  // before V8 contexts can ever initialize.
  SXInitLaunchPrivacyConfig(argc, argv);

  // 1. Initialize macOS Chromium Seatbelt sandbox FIRST while single-threaded (required by CEF macOS sandbox).
  bool noSandbox = false;
  for (int i = 1; i < argc; ++i) {
    if (argv[i] && strcmp(argv[i], "--no-sandbox") == 0) {
      noSandbox = true;
      break;
    }
  }
  CefScopedSandboxContext sandbox_context;
  if (!noSandbox) {
    if (!sandbox_context.Initialize(argc, argv)) {
      return 1;
    }
  }

  // 2. Load Chromium Embedded Framework dynamically while still single-threaded so PartitionAlloc
  //    installs its malloc zone cleanly before any CoreFoundation/GCD threads exist.
  CefScopedLibraryLoader library_loader;
  if (!library_loader.LoadInHelper()) {
    const char* overridePath = std::getenv("SAFARIUM_CEF_FRAMEWORK_BINARY");
    std::string fallbackPath;
    if (!overridePath || overridePath[0] == '\0') {
      for (int i = 1; i < argc; ++i) {
        if (argv[i] && std::strncmp(argv[i], "--framework-dir-path=", 21) == 0) {
          fallbackPath = std::string(argv[i] + 21) + "/Chromium Embedded Framework";
          overridePath = fallbackPath.c_str();
          break;
        }
      }
    }
    if (!overridePath || !cef_load_library(overridePath)) {
      return 1;
    }
  }

  // 3. Check in with LaunchServices after PartitionAlloc is installed (works for GPU/Network/Storage
  //    and whenever --no-sandbox / SAFARIUM_DISABLE_SANDBOX=1 is active).
  SXInitLaunchServicesForSubprocess(argc, argv);

  CefMainArgs main_args(argc, argv);
  CefRefPtr<SXHelperApp> app(new SXHelperApp());
  return CefExecuteProcess(main_args, app, nullptr);
}
