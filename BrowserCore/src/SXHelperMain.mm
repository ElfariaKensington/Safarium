// SXHelperMain.mm
// macOS Chromium subprocess helper (Renderer, GPU, Plugin, Alerts).
// Implements zero-fingerprint visualViewport.scale telemetry and Safarium-grade
// Safari rubber-band overscroll + pull-to-refresh + momentum bounce physics.

#include "include/cef_app.h"
#include "include/cef_dom.h"
#include "include/cef_load_handler.h"
#include "include/cef_render_process_handler.h"
#include "include/cef_sandbox_mac.h"
#include "include/cef_shared_process_message_builder.h"
#include "include/cef_v8.h"
#include "include/wrapper/cef_library_loader.h"
#if __has_include("pip_page_script.hpp")
#include "pip_page_script.hpp"
#define SX_HAS_PIP_SCRIPT 1
#endif

#import <CoreFoundation/CoreFoundation.h>
#import <Foundation/Foundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <dlfcn.h>
#include <fcntl.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <os/lock.h>
#include <pthread/qos.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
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
    if (name == "reportMetrics" && arguments.size() >= 12) {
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
      args->SetDouble(10, arguments[10]->GetDoubleValue());
      args->SetBool(11, arguments[11]->GetBoolValue());
      if (arguments.size() >= 13) {
        args->SetBool(12, arguments[12]->GetBoolValue());
      }
      if (arguments.size() >= 15) {
        args->SetDouble(13, arguments[13]->GetDoubleValue());
        args->SetDouble(14, arguments[14]->GetDoubleValue());
      }
      if (arguments.size() >= 16) {
        args->SetDouble(15, arguments[15]->GetDoubleValue());
      }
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
      // Optional line-step flag (true for ArrowUp/ArrowDown, false for Space/Shift+Space).
      args->SetBool(4, arguments.size() >= 5 ? arguments[4]->GetBoolValue() : false);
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
      args->SetBool(5, arguments.size() >= 6 && arguments[5]->GetBoolValue());
      args->SetBool(6, arguments.size() >= 7 && arguments[6]->GetBoolValue());
      args->SetBool(7, arguments.size() >= 8 && arguments[7]->GetBoolValue());
      frame_->SendProcessMessage(PID_BROWSER, msg);
      return true;
    }
    if (name == "reportAudible" && arguments.size() >= 1) {
      CefRefPtr<CefProcessMessage> msg = CefProcessMessage::Create("sx.audible");
      msg->GetArgumentList()->SetBool(0, arguments[0]->GetBoolValue());
      frame_->SendProcessMessage(PID_BROWSER, msg);
      return true;
    }
    if (name == "reportPageBg" && arguments.size() >= 3) {
      // 4th argument 1: the colour of the content under the toolbar seam (r < 0: unknown) instead of the canvas.
      const bool edge = arguments.size() >= 4 && arguments[3]->IsInt() && arguments[3]->GetIntValue() == 1;
      CefRefPtr<CefProcessMessage> msg = CefProcessMessage::Create(edge ? "sx.edge_bg" : "sx.page_bg");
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
#if defined(SX_HAS_PIP_SCRIPT)
    if (name == "reportPipEvent" && arguments.size() >= 2) {
      CefRefPtr<CefProcessMessage> msg = CefProcessMessage::Create("sx.pip_event");
      CefRefPtr<CefListValue> args = msg->GetArgumentList();
      args->SetString(0, arguments[0]->GetStringValue());
      args->SetString(1, arguments[1]->GetStringValue());
      args->SetString(2, frame_->GetIdentifier());
      frame_->SendProcessMessage(PID_BROWSER, msg);
      return true;
    }
    if (name == "pushPipFrame" && arguments.size() >= 4 && arguments[0]->IsArrayBuffer()) {
      const int w = arguments[1]->GetIntValue();
      const int h = arguments[2]->GetIntValue();
      const uint64_t seq = static_cast<uint64_t>(std::max(0.0, arguments[3]->GetDoubleValue()));
      const size_t byteLen = arguments[0]->GetArrayBufferByteLength();
      const void* src = arguments[0]->GetArrayBufferData();
      if (src && w > 0 && h > 0 && w <= 1920 && h <= 1080) {
        const size_t expected = size_t(w) * size_t(h) * 4u;
        if (byteLen >= expected) {
          const size_t total = sizeof(safarium::PipFramePacketHeader) + expected;
          CefRefPtr<CefSharedProcessMessageBuilder> builder =
              CefSharedProcessMessageBuilder::Create("sx.pip_frame", total);
          if (builder && builder->IsValid()) {
            uint8_t* dst = static_cast<uint8_t*>(builder->Memory());
            safarium::PipFramePacketHeader hdr{};
            hdr.magic = safarium::kPipFrameMagic;
            hdr.width = static_cast<uint32_t>(w);
            hdr.height = static_cast<uint32_t>(h);
            hdr.flags = 0u;
            hdr.seq = seq;
            std::memcpy(dst, &hdr, sizeof(hdr));
            std::memcpy(dst + sizeof(hdr), src, expected);
            frame_->SendProcessMessage(PID_BROWSER, builder->Build());
          }
        }
      }
      return true;
    }
#endif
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
  bool offscreen_shell = false;
  int top_inset = 0;   // px the page is inset below Safarium's toolbar (0 = not a toolbar tab, e.g. sign-in popup)
  int native_top_inset_px = 0;  // obscured Chromium top inset in DIPs when native inset is active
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

  void OnFocusedNodeChanged(CefRefPtr<CefBrowser> browser,
                            CefRefPtr<CefFrame> frame,
                            CefRefPtr<CefDOMNode> node) override {
    if (!browser) return;
    auto targetFrame = (frame && frame->IsValid()) ? frame : browser->GetMainFrame();
    if (!targetFrame || !targetFrame->IsValid()) return;
    bool editable = false;
    if (node) {
      if (node->IsEditable()) {
        editable = true;
      } else if (node->IsElement()) {
        std::string tag = node->GetElementTagName().ToString();
        std::transform(tag.begin(), tag.end(), tag.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (tag == "textarea") {
          editable = true;
        } else if (tag == "input") {
          std::string type = node->GetElementAttribute("type").ToString();
          std::transform(type.begin(), type.end(), type.begin(),
                         [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
          editable = type.empty() || type == "text" || type == "search" || type == "url" ||
                     type == "tel" || type == "email" || type == "password" || type == "number";
        }
      }
    }
    auto msg = CefProcessMessage::Create("sx.editable_focus");
    msg->GetArgumentList()->SetBool(0, editable);
    targetFrame->SendProcessMessage(PID_BROWSER, msg);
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
      pcfg.offscreen_shell = extra_info->GetBool("sx_offscreen_shell");
      if (extra_info->HasKey("sx_top_inset") && extra_info->GetType("sx_top_inset") == VTYPE_INT) {
        pcfg.top_inset = std::max(0, extra_info->GetInt("sx_top_inset"));
      }
      if (extra_info->HasKey("sx_native_top_inset_px") && extra_info->GetType("sx_native_top_inset_px") == VTYPE_INT) {
        pcfg.native_top_inset_px = std::max(0, extra_info->GetInt("sx_native_top_inset_px"));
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

  // Per-tab "playing audio" indicator. CEF exposes no audible-state callback, so each frame reports whether one
  // of its <video>/<audio> elements is playing sound (unmuted, volume > 0, audio actually decoded). The browser
  // side ORs the frames. Turning off is debounced so a track change or a short buffering stall doesn't blink.
  void InstallAudibleTrackerIfNeeded(CefRefPtr<CefBrowser> browser,
                                     CefRefPtr<CefFrame> frame,
                                     CefRefPtr<CefV8Context> context) {
    if (!browser || !frame || !context) return;
    std::string url = frame->GetURL().ToString();
    if (url.rfind("chrome-extension://", 0) == 0 || url.rfind("devtools://", 0) == 0) return;
    if (!context->Enter()) return;
    CefRefPtr<CefV8Value> installer;
    CefRefPtr<CefV8Exception> ex;
    const char* kAudibleJS = R"JS(
      (function(report) {
        if (window.__sxAudibleInstalled) return;
        window.__sxAudibleInstalled = true;
        const els = new Set();
        const roots = new Set();
        const audioCtxs = new Set();
        let shown = false, offTimer = 0, poll = 0;
        function hasAudioTrackOrDecoded(el) {
          try {
            if (typeof el.webkitAudioDecodedByteCount === 'number' && el.webkitAudioDecodedByteCount > 0) return true;
            if (el.audioTracks && typeof el.audioTracks.length === 'number') return el.audioTracks.length > 0;
            if (typeof el.mozHasAudio === 'boolean') return el.mozHasAudio;
            if (el.tagName === 'AUDIO') return el.readyState >= 2;
            if (el.srcObject && typeof el.srcObject.getAudioTracks === 'function')
              return el.srcObject.getAudioTracks().some(function(t) { return t.enabled && t.readyState === 'live'; });
            return false;
          } catch (_) { return false; }
        }
        function sounds(el) {
          try {
            if (el.paused || el.ended || el.muted || !(el.volume > 0)) return false;
            if (el.tagName === 'VIDEO' && !el.isConnected && !el.srcObject) return false;
            return hasAudioTrackOrDecoded(el);
          } catch (_) { return false; }
        }
        function scanRoot(root) {
          try {
            if (!root || !root.querySelectorAll) return;
            const list = root.querySelectorAll('video, audio');
            for (let i = 0; i < list.length; i++) els.add(list[i]);
          } catch (_) {}
        }
        function anySound() {
          scanRoot(document);
          roots.forEach(function(r) {
            if (r && r.host && r.host.isConnected) scanRoot(r);
            else if (r && r.host && !r.host.isConnected) roots.delete(r);
          });
          let a = false;
          els.forEach(function(el) {
            if (sounds(el)) a = true;
            else if (el.ended) els.delete(el);
          });
          if (!a && audioCtxs.size) {
            audioCtxs.forEach(function(entry) {
              try {
                if (entry.ctx.state === 'closed') { audioCtxs.delete(entry); return; }
                if (entry.ctx.state === 'running' && entry.sources > 0) a = true;
              } catch (_) {}
            });
          }
          return a;
        }
        function ensurePoll() {
          if (!poll && (els.size || audioCtxs.size || shown)) {
            poll = setInterval(function() {
              sync();
              if (!els.size && !audioCtxs.size && !shown) { clearInterval(poll); poll = 0; }
            }, 650);
          }
        }
        function sync() {
          const a = anySound();
          if (a) {
            if (offTimer) { clearTimeout(offTimer); offTimer = 0; }
            if (!shown) { shown = true; report(true); }
          } else if (shown && !offTimer) {
            offTimer = setTimeout(function() {
              offTimer = 0;
              if (shown && !anySound()) { shown = false; report(false); }
            }, 1500);
          }
          ensurePoll();
        }
        function trackMedia(el) {
          if (!el || (el.tagName !== 'VIDEO' && el.tagName !== 'AUDIO')) return;
          if (!els.has(el)) {
            els.add(el);
            ['playing', 'timeupdate', 'pause', 'ended', 'volumechange', 'emptied'].forEach(function(ev) {
              try { el.addEventListener(ev, sync, { passive: true }); } catch (_) {}
            });
          }
          sync();
        }
        function onMedia(e) { trackMedia(e && e.target); }
        ['play', 'playing', 'pause', 'ended', 'emptied', 'volumechange', 'abort'].forEach(function(n) {
          window.addEventListener(n, onMedia, true);
        });
        try {
          if (window.HTMLMediaElement && HTMLMediaElement.prototype && HTMLMediaElement.prototype.play) {
            const origPlay = HTMLMediaElement.prototype.play;
            HTMLMediaElement.prototype.play = function() {
              trackMedia(this);
              const p = origPlay.apply(this, arguments);
              if (p && typeof p.then === 'function') p.then(sync, sync);
              setTimeout(sync, 120);
              return p;
            };
          }
        } catch (_) {}
        try {
          if (window.Element && Element.prototype && Element.prototype.attachShadow) {
            const origAttach = Element.prototype.attachShadow;
            Element.prototype.attachShadow = function() {
              const sr = origAttach.apply(this, arguments);
              if (sr) {
                roots.add(sr);
                ['play', 'playing', 'pause', 'ended', 'volumechange'].forEach(function(n) {
                  try { sr.addEventListener(n, onMedia, true); } catch (_) {}
                });
              }
              return sr;
            };
          }
        } catch (_) {}
        try {
          const AC = window.AudioContext || window.webkitAudioContext;
          if (AC && AC.prototype) {
            const map = new WeakMap();
            function getEntry(ctx) {
              let e = map.get(ctx);
              if (!e) {
                e = { ctx: ctx, sources: 0 };
                map.set(ctx, e);
                audioCtxs.add(e);
                try { ctx.addEventListener('statechange', sync); } catch (_) {}
              }
              return e;
            }
            ['createBufferSource', 'createOscillator', 'createMediaStreamSource', 'createMediaElementSource'].forEach(function(fn) {
              if (typeof AC.prototype[fn] !== 'function') return;
              const orig = AC.prototype[fn];
              AC.prototype[fn] = function() {
                const node = orig.apply(this, arguments);
                const entry = getEntry(this);
                if (fn === 'createMediaStreamSource' || fn === 'createMediaElementSource') {
                  entry.sources++;
                  setTimeout(sync, 80);
                } else if (node && typeof node.start === 'function') {
                  const origStart = node.start;
                  node.start = function() {
                    entry.sources++;
                    try { node.addEventListener('ended', function() { entry.sources = Math.max(0, entry.sources - 1); sync(); }, { once: true }); } catch (_) {}
                    const r = origStart.apply(this, arguments);
                    sync();
                    return r;
                  };
                }
                return node;
              };
            });
          }
        } catch (_) {}
        if (document.readyState === 'loading') {
          document.addEventListener('DOMContentLoaded', sync, { once: true });
        } else {
          setTimeout(sync, 60);
        }
        window.addEventListener('pagehide', function() {
          if (shown) { shown = false; report(false); }
        }, true);
      })
    )JS";
    if (context->Eval(kAudibleJS, CefString(), 0, installer, ex) && installer && installer->IsFunction()) {
      CefV8ValueList args;
      args.push_back(CefV8Value::CreateFunction("reportAudible", new SXTelemetryV8Handler(browser, frame)));
      installer->ExecuteFunction(nullptr, args);
    }
    context->Exit();
  }

  // Fullscreen enter/exit source-rect, still-capture, gate, and paint-settle hooks.
  // Installed on BOTH main frames and subframes (including cross-origin OOPIFs like YouTube embeds
  // inside Reddit <shreddit-embed>) and pierces open/closed Shadow DOM + same-origin iframes so
  // every embedded or web-component video zooms smoothly out of and back into its exact page rect.
  void InstallFullscreenHooksIfNeeded(CefRefPtr<CefBrowser> browser,
                                      CefRefPtr<CefFrame> frame,
                                      CefRefPtr<CefV8Context> context) {
    if (!browser || !frame || !context) return;
    if (popup_contexts_.find(browser->GetIdentifier()) != popup_contexts_.end()) return;
    std::string url = frame->GetURL().ToString();
    if (url.rfind("chrome-extension://", 0) == 0 || url.rfind("devtools://", 0) == 0) return;
    if (!context->Enter()) return;
    CefRefPtr<CefV8Value> installer;
    CefRefPtr<CefV8Exception> ex;
    const char* kFullscreenHookJS = R"JS(
      (function(reportNativeVideo, capturePlayer) {
        if (typeof reportNativeVideo !== 'function' || typeof Element === 'undefined' ||
            window.__sxFsSourceHooked) return;
        window.__sxFsSourceHooked = true;
        const isTopFrame = (window.top === window);
        const sxClosedShadows = new WeakMap();
        try {
          const origAttachShadow = Element.prototype.attachShadow;
          if (typeof origAttachShadow === 'function') {
            const wrappedAttach = ({ attachShadow(init) {
              const sr = origAttachShadow.apply(this, arguments);
              if (sr) { try { sxClosedShadows.set(this, sr); } catch (_) {} }
              return sr;
            } }).attachShadow;
            Object.defineProperty(Element.prototype, 'attachShadow', {
              value: wrappedAttach, writable: true, configurable: true, enumerable: true
            });
          }
        } catch (_) {}
        const sxShadowOf = function(el) {
          return (el && (el.shadowRoot || sxClosedShadows.get(el))) || null;
        };
        const sxIframeContentBox = function(ifr) {
          const r = ifr.getBoundingClientRect();
          const cs = getComputedStyle(ifr);
          const bl = parseFloat(cs.borderLeftWidth) || 0, pl = parseFloat(cs.paddingLeft) || 0;
          const bt = parseFloat(cs.borderTopWidth) || 0, pt = parseFloat(cs.paddingTop) || 0;
          const br = parseFloat(cs.borderRightWidth) || 0, pr = parseFloat(cs.paddingRight) || 0;
          const bb = parseFloat(cs.borderBottomWidth) || 0, pb = parseFloat(cs.paddingBottom) || 0;
          return {
            left: r.left + bl + pl,
            top: r.top + bt + pt,
            width: Math.max(1, r.width - bl - pl - br - pr),
            height: Math.max(1, r.height - bt - pt - bb - pb)
          };
        };
        const sxFindIframeByWindow = function(root, win) {
          if (!root || !win) return null;
          const seen = new WeakSet();
          const stack = [root];
          seen.add(root);
          const push = function(el) {
            if (!el || seen.has(el)) return;
            seen.add(el);
            stack.push(el);
          };
          while (stack.length) {
            const cur = stack.pop();
            if (!cur) continue;
            if (cur.tagName === 'IFRAME') {
              try { if (cur.contentWindow === win) return cur; } catch (_) {}
            }
            if (cur.tagName === 'SLOT' && typeof cur.assignedElements === 'function') {
              try { cur.assignedElements({ flatten: true }).forEach(push); } catch (_) {}
            }
            const sr = sxShadowOf(cur);
            if (sr) push(sr);
            try {
              const doc = cur.ownerDocument || (cur.nodeType === 9 ? cur : document);
              const tw = doc.createTreeWalker(cur, 1);
              let n;
              while ((n = tw.nextNode())) {
                if (n.tagName === 'IFRAME') {
                  try { if (n.contentWindow === win) return n; } catch (_) {}
                }
                if (n.tagName === 'SLOT' && typeof n.assignedElements === 'function') {
                  try { n.assignedElements({ flatten: true }).forEach(push); } catch (_) {}
                }
                const nsr = sxShadowOf(n);
                if (nsr) push(nsr);
              }
            } catch (_) {}
          }
          return null;
        };
        let sxStillCanvas = null, sxStillLastTime = -1;
        const sxPosterImage = function(video) {
          try {
            const url = video && video.poster;
            if (!url) return null;
            const img = new Image();
            img.src = url;
            if (img.complete && img.naturalWidth > 0 && img.naturalHeight > 0) return img;
          } catch (_) {}
          return null;
        };
        const sxGrabVideoFrame = function(video, tag, suppressTaintedReport) {
          try {
            let src = null, iw = 0, ih = 0;
            if (video && video.readyState >= 2 && video.videoWidth > 0 && video.videoHeight > 0) {
              if (tag === 'stream' && video.currentTime === sxStillLastTime) return true;
              sxStillLastTime = video.currentTime;
              src = video; iw = video.videoWidth; ih = video.videoHeight;
            } else {
              const poster = sxPosterImage(video);
              if (poster) { src = poster; iw = poster.naturalWidth; ih = poster.naturalHeight; }
            }
            if (!src || !iw || !ih) {
              if (!suppressTaintedReport) reportNativeVideo('fullscreen-frame', 'tainted', 0, 0, 0, 0, true, false);
              return false;
            }
            const s = Math.min(1, 1440 / iw);
            const c = sxStillCanvas || (sxStillCanvas = document.createElement('canvas'));
            const cw = Math.max(1, Math.round(iw * s)), ch = Math.max(1, Math.round(ih * s));
            if (c.width !== cw || c.height !== ch) { c.width = cw; c.height = ch; }
            (c.getContext('2d', { colorSpace: 'display-p3' }) || c.getContext('2d')).drawImage(src, 0, 0, cw, ch);
            reportNativeVideo('fullscreen-frame', c.toDataURL('image/jpeg', 0.88), 0, 0, cw, ch, true, false);
            return true;
          } catch (_) {
            if (!suppressTaintedReport) {
              try { reportNativeVideo('fullscreen-frame', 'tainted', 0, 0, 0, 0, true, false); } catch (__) {}
            }
            return false;
          }
        };
        let sxStillVideo = null, sxStillTimer = 0;
        const sxStartStillStream = function(video) {
          sxStillLastTime = -1;
          sxGrabVideoFrame(video, 'single', false);
        };
        const sxLargestVideoInfo = function(root) {
          if (!root) return null;
          const vw = window.innerWidth, vh = window.innerHeight;
          let best = null, bestArea = 0;
          let rootClipL = 0, rootClipT = 0, rootClipR = vw, rootClipB = vh;
          try {
            if (root.nodeType === 1 && root !== document.documentElement && root !== document.body) {
              const rcs = getComputedStyle(root);
              const rr = root.getBoundingClientRect();
              if (rr.width > 1 && rr.height > 1) {
                if (rcs.overflowX === 'hidden' || rcs.overflowX === 'clip' || rcs.overflowX === 'scroll' || rcs.overflowX === 'auto') {
                  rootClipL = Math.max(rootClipL, rr.left);
                  rootClipR = Math.min(rootClipR, rr.right);
                }
                if (rcs.overflowY === 'hidden' || rcs.overflowY === 'clip' || rcs.overflowY === 'scroll' || rcs.overflowY === 'auto') {
                  rootClipT = Math.max(rootClipT, rr.top);
                  rootClipB = Math.min(rootClipB, rr.bottom);
                }
              }
            }
          } catch (_) {}
          const visitVideo = function(v, offX, offY, sx, sy, clipL, clipT, clipR, clipB) {
            try {
              const b = v.getBoundingClientRect();
              const x = offX + b.left * sx, y = offY + b.top * sy;
              const w = b.width * sx, h = b.height * sy;
              const a = Math.max(0, Math.min(clipR, x + w) - Math.max(clipL, x)) *
                        Math.max(0, Math.min(clipB, y + h) - Math.max(clipT, y));
              if (a > bestArea) {
                bestArea = a;
                best = { video: v, x: x, y: y, w: w, h: h, clipL: clipL, clipT: clipT, clipR: clipR, clipB: clipB };
              }
            } catch (_) {}
          };
          const seen = new WeakSet();
          const stack = [];
          const pushItem = function(node, offX, offY, sx, sy, clipL, clipT, clipR, clipB) {
            if (!node || seen.has(node)) return;
            seen.add(node);
            stack.push({ node: node, offX: offX, offY: offY, sx: sx, sy: sy, clipL: clipL, clipT: clipT, clipR: clipR, clipB: clipB });
          };
          const pushSlot = function(sl, cur) {
            if (!sl || sl.tagName !== 'SLOT' || typeof sl.assignedElements !== 'function') return;
            try {
              const assigned = sl.assignedElements({ flatten: true });
              for (let i = 0; i < assigned.length; i++) {
                pushItem(assigned[i], cur.offX, cur.offY, cur.sx, cur.sy, cur.clipL, cur.clipT, cur.clipR, cur.clipB);
              }
            } catch (_) {}
          };
          pushItem(root, 0, 0, 1, 1, rootClipL, rootClipT, rootClipR, rootClipB);
          while (stack.length) {
            const cur = stack.pop();
            const node = cur.node;
            if (!node) continue;
            if (node.tagName === 'VIDEO') {
              visitVideo(node, cur.offX, cur.offY, cur.sx, cur.sy, cur.clipL, cur.clipT, cur.clipR, cur.clipB);
            }
            pushSlot(node, cur);
            const sr0 = sxShadowOf(node);
            if (sr0) pushItem(sr0, cur.offX, cur.offY, cur.sx, cur.sy, cur.clipL, cur.clipT, cur.clipR, cur.clipB);
            const pushIframe = function(ifr) {
              try {
                const cdoc = ifr.contentDocument;
                if (!cdoc || !cdoc.documentElement) return;
                const box = sxIframeContentBox(ifr);
                const cwin = ifr.contentWindow;
                const isx = (cwin && cwin.innerWidth > 0) ? (box.width / cwin.innerWidth) : 1;
                const isy = (cwin && cwin.innerHeight > 0) ? (box.height / cwin.innerHeight) : 1;
                const nx = cur.offX + box.left * cur.sx;
                const ny = cur.offY + box.top * cur.sy;
                const nw = box.width * cur.sx;
                const nh = box.height * cur.sy;
                const ncl = Math.max(cur.clipL, nx), nct = Math.max(cur.clipT, ny);
                const ncr = Math.min(cur.clipR, nx + nw), ncb = Math.min(cur.clipB, ny + nh);
                if (ncr > ncl && ncb > nct) {
                  pushItem(cdoc.documentElement, nx, ny, cur.sx * isx, cur.sy * isy, ncl, nct, ncr, ncb);
                }
              } catch (_) {}
            };
            if (node.tagName === 'IFRAME') pushIframe(node);
            try {
              const doc = node.ownerDocument || (node.nodeType === 9 ? node : document);
              const tw = doc.createTreeWalker(node, 1);
              let n;
              while ((n = tw.nextNode())) {
                if (n.tagName === 'VIDEO') {
                  visitVideo(n, cur.offX, cur.offY, cur.sx, cur.sy, cur.clipL, cur.clipT, cur.clipR, cur.clipB);
                }
                pushSlot(n, cur);
                const nsr = sxShadowOf(n);
                if (nsr) pushItem(nsr, cur.offX, cur.offY, cur.sx, cur.sy, cur.clipL, cur.clipT, cur.clipR, cur.clipB);
                if (n.tagName === 'IFRAME') pushIframe(n);
              }
            } catch (_) {}
          }
          return bestArea > 1600 ? best : null;
        };
        const sxLargestVideo = function(root) {
          const info = sxLargestVideoInfo(root);
          return info ? info.video : null;
        };
        Object.defineProperty(window, '__sxFsFrameGrab', { value: function(ms) {
          const fs = document.fullscreenElement || document.webkitFullscreenElement;
          const target = fs || (isTopFrame ? document.documentElement : null);
          if (!target) return;
          const v = sxLargestVideo(target);
          if (v) {
            sxStartStillStream(v, ms || 2500);
          } else if (isTopFrame && fs && fs.tagName !== 'IFRAME') {
            try { reportNativeVideo('fullscreen-frame', 'tainted', 0, 0, 0, 0, true, false); } catch (_) {}
          }
        }, configurable: true });
        let sxPreFs = null;
        let sxPreFsVideo = null;
        let sxFsChildWin = null;
        let sxPaintReplyToken = 0;
        let sxPendingPaintReply = null;
        const sxInFs = function() { return !!(document.fullscreenElement || document.webkitFullscreenElement); };
        const sxSnapPreFs = function(targetEl) {
          if (!isTopFrame || sxInFs()) return;
          const v = (targetEl && targetEl.isConnected)
            ? targetEl : sxLargestVideo(document.documentElement);
          const r = v ? v.getBoundingClientRect() : null;
          sxPreFsVideo = v || null;
          sxPreFs = { x: window.scrollX, y: window.scrollY, w: window.innerWidth,
                      r: r ? [r.left, r.top, r.width, r.height] : null };
        };
        if (isTopFrame) {
          window.addEventListener('pointerdown', function() { sxSnapPreFs(null); }, true);
          window.addEventListener('keydown', function() { sxSnapPreFs(null); }, true);
        }
        const sxWaitChildPaint = function(msgType, expectW, timeoutMs, done) {
          const child = sxFsChildWin;
          if (!child) { done(); return; }
          const tok = ++sxPaintReplyToken;
          let finished = false;
          const finish = function() {
            if (finished) return;
            finished = true;
            if (sxPendingPaintReply && sxPendingPaintReply.tok === tok) sxPendingPaintReply = null;
            done();
          };
          const timer = setTimeout(finish, timeoutMs);
          sxPendingPaintReply = { tok: tok, fn: function() { clearTimeout(timer); finish(); } };
          try {
            child.postMessage({ __sxFsMsg: msgType, expectW: expectW || 0, tok: tok }, '*');
          } catch (_) {
            clearTimeout(timer);
            finish();
          }
        };
        Object.defineProperty(window, '__sxFsNotifyPainted', { value: function(expectW, fs) {
          if (!isTopFrame) return;
          const t0 = performance.now();
          const report = function() {
            reportNativeVideo('fullscreen-painted', fs ? 'fs' : '', 0, 0, window.innerWidth, window.innerHeight, true, false);
          };
          const settle = function(pre, preVid) {
            const t1 = performance.now();
            let last = '', since = t1, frames = 0;
            const tick = function() {
              const now = performance.now();
              const v = (preVid && preVid.isConnected) ? preVid : sxLargestVideo(document.documentElement);
              const r = v ? v.getBoundingClientRect() : null;
              const rr = r ? [r.left, r.top, r.width, r.height] : null;
              const sig = Math.round(window.scrollY) + ':' + (rr ? rr.map(Math.round).join(',') : '-');
              if (sig !== last) { last = sig; since = now; frames = 0; } else { frames++; }
              const expected = pre && pre.w === window.innerWidth && pre.r;
              const matches = expected && rr && rr.every(function(x, i) { return Math.abs(x - expected[i]) <= 2.5; });
              // A player can keep its fullscreen dimensions for several stable frames after resize.
              // Give it the full settle window to shrink before revealing the page.
              const enlarged = expected && rr && (rr[2] > expected[2] + 2.5 || rr[3] > expected[3] + 2.5);
              if ((matches && frames >= 2) || (!enlarged && frames >= 4 && now - since >= 80) || now - t1 > 450) {
                sxWaitChildPaint('paint-win', 0, 260, function() {
                  sxFsChildWin = null;
                  report();
                });
                return;
              }
              requestAnimationFrame(tick);
            };
            requestAnimationFrame(tick);
          };
          const check = function() {
            if (performance.now() - t0 > 3000) return;
            const inFs = sxInFs();
            if (Math.abs(window.innerWidth - expectW) > 2 || inFs !== !!fs) { setTimeout(check, 16); return; }
            if (fs) {
              if (sxFsChildWin) {
                sxWaitChildPaint('paint-fs', expectW, 380, function() {
                  requestAnimationFrame(report);
                });
              } else {
                requestAnimationFrame(function() { requestAnimationFrame(report); });
              }
              return;
            }
            const pre = sxPreFs;
            const preVid = sxPreFsVideo;
            sxPreFs = null;
            sxPreFsVideo = null;
            if (pre && pre.w === window.innerWidth && (Math.abs(window.scrollY - pre.y) > 1 || Math.abs(window.scrollX - pre.x) > 1)) {
              window.scrollTo({ left: pre.x, top: pre.y, behavior: 'instant' });
            }
            settle(pre, preVid);
          };
          check();
        }, configurable: true });
        Object.defineProperty(window, '__sxFsStillPeriodic', { value: function() {}, configurable: true });
        let sxBlurTimer = 0, sxBlurCanvas = null, sxBlurLastTime = -1;
        const sxStopBlurPreview = function() {
          if (sxBlurTimer) { clearInterval(sxBlurTimer); sxBlurTimer = 0; }
          sxBlurLastTime = -1;
        };
        const sxGrabBlurFrame = function(force) {
          const fs = document.fullscreenElement || document.webkitFullscreenElement;
          if (!fs) { sxStopBlurPreview(); return; }
          const v = sxLargestVideo(fs);
          if (!v || v.readyState < 2 || !v.videoWidth || !v.videoHeight) return;
          if (!force && v.currentTime === sxBlurLastTime) return;
          sxBlurLastTime = v.currentTime;
          try {
            const cw = 160;
            const ch = Math.max(1, Math.round(cw * (v.videoHeight / v.videoWidth)));
            const c = sxBlurCanvas || (sxBlurCanvas = document.createElement('canvas'));
            if (c.width !== cw || c.height !== ch) { c.width = cw; c.height = ch; }
            const ctx = c.getContext('2d');
            if (!ctx) return;
            ctx.drawImage(v, 0, 0, cw, ch);
            reportNativeVideo('fullscreen-blur-frame', c.toDataURL('image/jpeg', 0.65), 0, 0, cw, ch, true, false);
          } catch (_) {
            sxStopBlurPreview();
          }
        };
        Object.defineProperty(window, '__sxFsBlurPreview', { value: function(active) {
          if (!active) { sxStopBlurPreview(); return; }
          const fs = document.fullscreenElement || document.webkitFullscreenElement;
          if (!fs || !sxLargestVideo(fs)) return;
          if (sxBlurTimer) return;
          sxBlurLastTime = -1;
          sxGrabBlurFrame(true);
          sxBlurTimer = setInterval(function() { sxGrabBlurFrame(false); }, 80);
        }, configurable: true });
        const sxOnFsChange = function() {
          if (!document.fullscreenElement && !document.webkitFullscreenElement) {
            sxStopBlurPreview();
            // Restore pre-fullscreen scroll immediately on exit so scrolled feed players (e.g. Reddit)
            // never transiently observe isIntersecting=false and auto-pause before the Space exit finishes.
            if (isTopFrame && sxPreFs &&
                (Math.abs(window.scrollY - sxPreFs.y) > 1 || Math.abs(window.scrollX - sxPreFs.x) > 1)) {
              try { window.scrollTo({ left: sxPreFs.x, top: sxPreFs.y, behavior: 'instant' }); } catch (_) {}
            }
          }
        };
        document.addEventListener('fullscreenchange', sxOnFsChange, true);
        document.addEventListener('webkitfullscreenchange', sxOnFsChange, true);
        Object.defineProperty(window, '__sxFsStillStop', { value: function() {
          sxStillVideo = null;
          if (sxStillTimer) { clearTimeout(sxStillTimer); sxStillTimer = 0; }
          sxStopBlurPreview();
        }, configurable: true });
        // Cross-frame relay for subframe fullscreen source rects and OOPIF paint synchronization.
        window.addEventListener('message', function(ev) {
          const d = ev && ev.data;
          if (!d || typeof d !== 'object' || typeof d.__sxFsMsg !== 'string') return;
          try { ev.stopImmediatePropagation(); } catch (_) {}
          const type = d.__sxFsMsg;
          if (type === 'source') {
            sxFsChildWin = ev.source || null;
            const ifr = sxFindIframeByWindow(document.documentElement || document, ev.source);
            let cx = 0, cy = 0, cw2 = 0, ch2 = 0;
            if (ifr) {
              const box = sxIframeContentBox(ifr);
              const sx = (d.iw > 0) ? (box.width / d.iw) : 1;
              const sy = (d.ih > 0) ? (box.height / d.ih) : 1;
              const mx = box.left + (d.x || 0) * sx;
              const my = box.top + (d.y || 0) * sy;
              const mw = (d.w || 0) * sx;
              const mh = (d.h || 0) * sy;
              const minX = Math.max(0, box.left), minY = Math.max(0, box.top);
              const maxX = Math.min(window.innerWidth, box.left + box.width);
              const maxY = Math.min(window.innerHeight, box.top + box.height);
              cx = Math.max(minX, mx); cy = Math.max(minY, my);
              cw2 = Math.min(maxX, mx + mw) - cx; ch2 = Math.min(maxY, my + mh) - cy;
            }
            if (!isTopFrame) {
              try {
                window.parent.postMessage({
                  __sxFsMsg: 'source',
                  kind: d.kind || 'element',
                  x: cx, y: cy, w: Math.max(0, cw2), h: Math.max(0, ch2),
                  iw: window.innerWidth, ih: window.innerHeight,
                  natW: d.natW || 0, natH: d.natH || 0,
                  stillSent: !!d.stillSent
                }, '*');
              } catch (_) {}
              return;
            }
            if (ifr) sxSnapPreFs(ifr);
            if (d.natW > 1 && d.natH > 1) {
              reportNativeVideo('fullscreen-aspect', '', 0, 0, d.natW, d.natH, true, false);
            }
            if (cw2 > 40 && ch2 > 40) {
              reportNativeVideo('fullscreen-source', d.kind || 'video', cx, cy, cw2, ch2, true, false);
            }
            const stillReady = capturePlayer || !!d.stillSent;
            const willCaptureTainted = !stillReady && cw2 > 40 && ch2 > 40;
            reportNativeVideo('fullscreen-gate', willCaptureTainted ? 'tainted' : 'ready', window.scrollY || 0, 0, 0, 0, true, false);
            if (willCaptureTainted) {
              reportNativeVideo('fullscreen-frame', 'tainted', 0, 0, 0, 0, true, false);
            }
            return;
          }
          if (type === 'paint-fs-done' || type === 'paint-win-done') {
            if (sxPendingPaintReply && sxPendingPaintReply.tok === d.tok) {
              sxPendingPaintReply.fn();
            }
            return;
          }
          if (type === 'paint-fs' || type === 'paint-win') {
            const replyType = (type === 'paint-fs') ? 'paint-fs-done' : 'paint-win-done';
            const replyTo = ev.source;
            const tok = d.tok;
            const sendDone = function() {
              try { if (replyTo) replyTo.postMessage({ __sxFsMsg: replyType, tok: tok }, '*'); } catch (_) {}
            };
            if (sxFsChildWin) {
              sxWaitChildPaint(type, d.expectW || 0, type === 'paint-fs' ? 320 : 220, function() {
                if (type === 'paint-win') sxFsChildWin = null;
                requestAnimationFrame(sendDone);
              });
              return;
            }
            const started = performance.now();
            const expectFs = (type === 'paint-fs');
            const expectW = d.expectW || 0;
            const waitLocal = function() {
              const ready = (sxInFs() === expectFs) &&
                            (!expectFs || !expectW || Math.abs(window.innerWidth - expectW) <= 2);
              if (ready || performance.now() - started > (expectFs ? 280 : 180)) {
                requestAnimationFrame(function() { requestAnimationFrame(sendDone); });
                return;
              }
              setTimeout(waitLocal, 16);
            };
            waitLocal();
          }
        }, true);
        let sxPendingExitProceed = null;
        let sxPendingExitTimer = 0;
        Object.defineProperty(window, '__sxProceedExitFullscreen', { value: function() {
          if (sxPendingExitTimer) { clearTimeout(sxPendingExitTimer); sxPendingExitTimer = 0; }
          const fn = sxPendingExitProceed;
          sxPendingExitProceed = null;
          if (fn) fn();
        }, configurable: true });
        ['exitFullscreen', 'webkitExitFullscreen', 'webkitCancelFullScreen'].forEach(function(name) {
          const orig = Document.prototype[name];
          if (typeof orig !== 'function') return;
          const wrapped = ({ [name](...args) {
            const fsEl = document.fullscreenElement || document.webkitFullscreenElement;
            if (!fsEl) return orig.apply(this, args);
            const doc = this;
            const v = sxLargestVideo(fsEl);
            const poster = (v && (!v.videoWidth || !v.videoHeight)) ? sxPosterImage(v) : null;
            const vw = (v && v.videoWidth) ? v.videoWidth : (poster ? poster.naturalWidth : 0);
            const vh = (v && v.videoHeight) ? v.videoHeight : (poster ? poster.naturalHeight : 0);
            if (sxPendingExitProceed) {
              return orig.apply(doc, args);
            }
            return new Promise(function(resolve, reject) {
              let done = false;
              const finish = function() {
                if (done) return;
                done = true;
                if (sxPendingExitTimer) { clearTimeout(sxPendingExitTimer); sxPendingExitTimer = 0; }
                if (sxPendingExitProceed === finish) sxPendingExitProceed = null;
                try {
                  const res = orig.apply(doc, args);
                  if (res && typeof res.then === 'function') res.then(resolve, reject);
                  else resolve(res);
                } catch (e) { reject(e); }
              };
              sxPendingExitProceed = finish;
              sxPendingExitTimer = setTimeout(finish, 420);
              try { reportNativeVideo('fullscreen-will-exit', '', 0, 0, vw, vh, true, false); } catch (_) { finish(); }
            });
          } })[name];
          try {
            Object.defineProperty(Document.prototype, name, { value: wrapped, writable: true, configurable: true, enumerable: true });
          } catch (_) {}
        });
        let sxPendingEnterProceed = null;
        let sxPendingEnterTimer = 0;
        Object.defineProperty(window, '__sxProceedEnterFullscreen', { value: function() {
          if (sxPendingEnterTimer) { clearTimeout(sxPendingEnterTimer); sxPendingEnterTimer = 0; }
          const fn = sxPendingEnterProceed;
          sxPendingEnterProceed = null;
          if (fn) fn();
        }, configurable: true });
        const sxReportFsSource = function(el) {
          try {
            if (!el || document.fullscreenElement || document.webkitFullscreenElement) return true;
            const vw = window.innerWidth, vh = window.innerHeight;
            const info = sxLargestVideoInfo(el);
            const best = info ? info.video : null;
            if (isTopFrame) {
              sxFsChildWin = null;
              sxSnapPreFs(best);
            }
            // The fullscreen element owns the controls and overlays. The OSR
            // shell captures its composited frame before releasing the gate.
            let kind = best ? 'video' : 'element', r = el.getBoundingClientRect();
            let x = r.left, y = r.top, w = r.width, h = r.height;
            let natW = 0, natH = 0;
            if (best && !capturePlayer) {
              x = info.x; y = info.y; w = info.w; h = info.h;
              const poster = (!best.videoWidth || !best.videoHeight) ? sxPosterImage(best) : null;
              natW = best.videoWidth || (poster ? poster.naturalWidth : 0);
              natH = best.videoHeight || (poster ? poster.naturalHeight : 0);
              const vWin = (best.ownerDocument && best.ownerDocument.defaultView) || window;
              const fit = vWin.getComputedStyle(best).objectFit;
              if (natW > 0 && natH > 0 && w > 0 && h > 0 && fit !== 'fill') {
                const s = (fit === 'cover') ? Math.max(w / natW, h / natH) : Math.min(w / natW, h / natH);
                const cw = natW * s, ch = natH * s;
                if (fit !== 'cover') { x += (w - cw) / 2; y += (h - ch) / 2; w = cw; h = ch; }
              }
            } else if (!best && isTopFrame && (el === document.documentElement || el === document.body)) {
              return true;
            }
            const clipL = (!capturePlayer && info && isFinite(info.clipL)) ? info.clipL : 0;
            const clipT = (!capturePlayer && info && isFinite(info.clipT)) ? info.clipT : 0;
            const clipR = (!capturePlayer && info && isFinite(info.clipR)) ? info.clipR : vw;
            const clipB = (!capturePlayer && info && isFinite(info.clipB)) ? info.clipB : vh;
            const cx = Math.max(clipL, x), cy = Math.max(clipT, y);
            const cw2 = Math.min(clipR, x + w) - cx, ch2 = Math.min(clipB, y + h) - cy;
            if (!(cw2 > 40 && ch2 > 40)) return best && !capturePlayer ? (sxStillLastTime = -1, sxGrabVideoFrame(best, 'enter', false)) : true;
            if (!isTopFrame) {
              const stillSent = best && !capturePlayer ? (sxStillLastTime = -1, sxGrabVideoFrame(best, 'enter', true)) : true;
              try {
                window.parent.postMessage({
                  __sxFsMsg: 'source',
                  kind: kind,
                  x: cx, y: cy, w: cw2, h: ch2,
                  iw: vw, ih: vh,
                  natW: natW, natH: natH,
                  stillSent: !!stillSent
                }, '*');
                return false;
              } catch (_) {
                return true;
              }
            }
            if (natW > 1 && natH > 1) {
              reportNativeVideo('fullscreen-aspect', '', 0, 0, natW, natH, true, false);
            }
            reportNativeVideo('fullscreen-source', kind, cx, cy, cw2, ch2, true, false);
            const stillSent = best && !capturePlayer ? (sxStillLastTime = -1, sxGrabVideoFrame(best, 'enter', false)) : true;
            reportNativeVideo('fullscreen-gate', stillSent ? 'ready' : 'tainted', window.scrollY || 0, 0, 0, 0, true, false);
            return false;
          } catch (_) {}
          return true;
        };
        let sxRestorePlayerCorners = null;
        let sxRestorePlayerCornersTimer = 0;
        const sxClearPlayerCorners = function() {
          if (sxRestorePlayerCornersTimer) clearTimeout(sxRestorePlayerCornersTimer);
          sxRestorePlayerCornersTimer = 0;
          const restore = sxRestorePlayerCorners;
          sxRestorePlayerCorners = null;
          if (restore) restore();
        };
        Object.defineProperty(window, '__sxRestorePlayerCorners', { value: sxClearPlayerCorners, configurable: true });
        document.addEventListener('fullscreenerror', sxClearPlayerCorners, true);
        document.addEventListener('fullscreenchange', function() {
          if (!capturePlayer || !sxRestorePlayerCorners || sxInFs()) return;
          // The exit animation also needs a square windowed player while Blink settles.
          if (sxRestorePlayerCornersTimer) clearTimeout(sxRestorePlayerCornersTimer);
          sxRestorePlayerCornersTimer = setTimeout(sxClearPlayerCorners, 550);
        }, true);
        const sxSquarePlayerForCapture = function(player) {
          if (!capturePlayer || !player || sxInFs()) return false;
          sxClearPlayerCorners();
          const corners = ['border-top-left-radius', 'border-top-right-radius',
                           'border-bottom-right-radius', 'border-bottom-left-radius'];
          const nodes = new Set([player]);
          const video = sxLargestVideo(player);
          let node = video;
          while (node && node !== player && node.ownerDocument === player.ownerDocument) {
            nodes.add(node);
            const root = node.getRootNode();
            node = node.parentElement || (root && root.host);
          }
          const playerRect = player.getBoundingClientRect();
          node = player.parentElement;
          for (let i = 0; node && node !== document.body && i < 4; ++i, node = node.parentElement) {
            const r = node.getBoundingClientRect();
            if (Math.abs(r.left - playerRect.left) > 2 || Math.abs(r.top - playerRect.top) > 2 ||
                Math.abs(r.width - playerRect.width) > 2 || Math.abs(r.height - playerRect.height) > 2) break;
            nodes.add(node);
          }
          const changes = [];
          nodes.forEach(function(el) {
            if (!el.style || el === document.body || el === document.documentElement) return;
            const css = getComputedStyle(el);
            if (!corners.some(function(prop) { return parseFloat(css.getPropertyValue(prop)) > 0; })) return;
            ['transition-property'].concat(corners).forEach(function(prop) {
              const applied = prop === 'transition-property' ? 'none' : '0px';
              changes.push([el, prop, el.style.getPropertyValue(prop), el.style.getPropertyPriority(prop), applied]);
              el.style.setProperty(prop, applied, 'important');
            });
          });
          if (!changes.length) return false;
          sxRestorePlayerCorners = function() {
            changes.reverse().forEach(function([el, prop, value, priority, applied]) {
              if (el.style.getPropertyValue(prop) !== applied || el.style.getPropertyPriority(prop) !== 'important') return;
              if (value) el.style.setProperty(prop, value, priority);
              else el.style.removeProperty(prop);
            });
          };
          return true;
        };
        const sxEnterAfterPlayerPaint = function(origFn, target, args) {
          const proceedNow = sxReportFsSource(target);
          if (proceedNow || sxPendingEnterProceed) {
            return origFn.apply(target, args);
          }
          return new Promise(function(resolve, reject) {
            let done = false;
            const finish = function() {
              if (done) return;
              done = true;
              if (sxPendingEnterTimer) { clearTimeout(sxPendingEnterTimer); sxPendingEnterTimer = 0; }
              if (sxPendingEnterProceed === finish) sxPendingEnterProceed = null;
              try {
                const res = origFn.apply(target, args);
                if (res && typeof res.then === 'function') res.then(resolve, reject);
                else resolve(res);
              } catch (e) { sxClearPlayerCorners(); reject(e); }
            };
            sxPendingEnterProceed = finish;
            sxPendingEnterTimer = setTimeout(finish, 700);
          });
        };
        const sxInvokeEnterFullscreen = function(origFn, target, args) {
          if (!sxSquarePlayerForCapture(target)) return sxEnterAfterPlayerPaint(origFn, target, args);
          return new Promise(function(resolve, reject) {
            let finished = false;
            const ready = function() {
              if (finished) return;
              finished = true;
              clearTimeout(timer);
              Promise.resolve().then(function() {
                return sxEnterAfterPlayerPaint(origFn, target, args);
              }).then(resolve, function(error) {
                sxClearPlayerCorners();
                reject(error);
              });
            };
            const timer = setTimeout(ready, 100);
            requestAnimationFrame(function() { requestAnimationFrame(ready); });
          });
        };
        let origRequestFullscreen = null;
        ['requestFullscreen', 'webkitRequestFullscreen', 'webkitRequestFullScreen'].forEach(function(name) {
          const orig = Element.prototype[name];
          if (typeof orig !== 'function') return;
          if (!origRequestFullscreen) origRequestFullscreen = orig;
          const wrapped = ({ [name](...args) {
            let target = this;
            try {
              const ensureHost = window.__sxEnsureVideoFullscreenHost;
              if (target && target.tagName === 'VIDEO' && typeof ensureHost === 'function') {
                const host = ensureHost(target);
                if (host && host.isConnected) target = host;
              }
            } catch (_) {}
            return sxInvokeEnterFullscreen(orig, target, args);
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
                const ensureHost = window.__sxEnsureVideoFullscreenHost;
                if (this && this.tagName === 'VIDEO' && typeof ensureHost === 'function') {
                  const host = ensureHost(this);
                  if (host && host.isConnected) {
                    return sxInvokeEnterFullscreen(origRequestFullscreen, host, []);
                  }
                }
              } catch (_) {}
              return sxInvokeEnterFullscreen(orig, this, args);
            } })[name];
            try {
              Object.defineProperty(HTMLVideoElement.prototype, name, { value: wrapped, writable: true, configurable: true, enumerable: true });
            } catch (_) {}
          });
        }
      })
    )JS";
    if (context->Eval(kFullscreenHookJS, CefString(), 0, installer, ex) && installer && installer->IsFunction()) {
      CefV8ValueList args;
      args.push_back(CefV8Value::CreateFunction("reportNativeVideo", new SXTelemetryV8Handler(browser, frame)));
      const auto it = privacy_configs_.find(browser->GetIdentifier());
      args.push_back(CefV8Value::CreateBool(it != privacy_configs_.end() && it->second.offscreen_shell));
      installer->ExecuteFunction(nullptr, args);
    }
    context->Exit();
  }

  void InstallPictureInPictureHooksIfNeeded(CefRefPtr<CefBrowser> browser,
                                            CefRefPtr<CefFrame> frame,
                                            CefRefPtr<CefV8Context> context) {
#if defined(SX_HAS_PIP_SCRIPT)
    if (!browser || !frame || !context) return;
    if (popup_contexts_.find(browser->GetIdentifier()) != popup_contexts_.end()) return;
    const std::string url = frame->GetURL().ToString();
    if (url.rfind("chrome://", 0) == 0 || url.rfind("devtools://", 0) == 0 ||
        url.rfind("chrome-extension://", 0) == 0) {
      return;
    }
    if (!context->Enter()) return;
    CefRefPtr<CefV8Value> installer;
    CefRefPtr<CefV8Exception> ex;
    if (context->Eval(safarium::pipPageControllerScript(), CefString(), 0, installer, ex) &&
        installer && installer->IsFunction()) {
      CefRefPtr<SXTelemetryV8Handler> handler = new SXTelemetryV8Handler(browser, frame);
      CefV8ValueList args;
      args.push_back(CefV8Value::CreateFunction("reportPipEvent", handler));
      args.push_back(CefV8Value::CreateFunction("pushPipFrame", handler));
      installer->ExecuteFunction(nullptr, args);
    }
    context->Exit();
#else
    (void)browser; (void)frame; (void)context;
#endif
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
    // webpage script executes. Never inject into isolated MV3 extension worlds — even when
    // an extension content script creates an isolated world before the main world exists.
    CefRefPtr<CefV8Context> frameMainCtx = frame->GetV8Context();
    const bool isMainWorld = (frameMainCtx != nullptr) && frameMainCtx->IsSame(context);
    if (isMainWorld) {
      InstallPrivacyProtectionsIfNeeded(browser, frame, context);
      InstallBackgroundTabMediaGateIfNeeded(browser, frame, context);
      InstallAudibleTrackerIfNeeded(browser, frame, context);
      InstallFullscreenHooksIfNeeded(browser, frame, context);
      InstallPictureInPictureHooksIfNeeded(browser, frame, context);
    }

    if (!frame->IsMain()) {
      // Keep wheel scrolling inside chrome-extension:// overlay iframes (e.g. Bitwarden inline autofill list)
      // from chaining out to the host page while still letting the list itself scroll freely.
      const std::string subURL = frame->GetURL().ToString();
      if (subURL.rfind("chrome-extension://", 0) == 0 &&
          isMainWorld &&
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
    if (!isMainWorld) {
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
                const finish = (list) => {
                  if (typeof cb === 'function') {
                    Promise.resolve().then(() => cb(list));
                    return;
                  }
                  return Promise.resolve(list);
                };
                if (typeof q.incognito === 'boolean' && q.incognito !== isIncog) {
                  return finish([]);
                }
                const wantsActive = !queryInfo || q.active === true || q.currentWindow === true || q.lastFocusedWindow === true;
                if (wantsActive) {
                  if (activeUrl && /^https?:\/\//i.test(activeUrl)) {
                    const p = resolveActiveTab().then(t => [t]);
                    if (typeof cb === 'function') {
                      p.then(res => cb(res));
                      return;
                    }
                    return p;
                  }
                  // Native page (e.g. Private Start Page): return the synthetic active tab with the
                  // true incognito flag instead of falling through to regular-profile Chromium tabs.
                  if (!q.url) {
                    return finish([Object.assign({}, tabObj)]);
                  }
                }
                if (origQuery) {
                  if (typeof cb === 'function') {
                    origQuery(queryInfo, (tabs) => {
                      const filtered = Array.isArray(tabs) ? tabs.filter(t => t && !!t.incognito === isIncog) : [];
                      cb(filtered);
                    });
                    return;
                  }
                  const r = origQuery(queryInfo);
                  if (r && typeof r.then === 'function') {
                    return r.then(tabs => Array.isArray(tabs) ? tabs.filter(t => t && !!t.incognito === isIncog) : []);
                  }
                  return r;
                }
                return finish([Object.assign({}, tabObj)]);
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
                    incognito: typeof data.incognito === 'boolean' ? data.incognito : isIncog,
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

              // Expose accurate Private Browsing / Incognito context on chrome.extension.*
              // (spanning-mode popups run in Chromium's global context where inIncognitoContext defaults to false).
              if (isIncog) {
                if (!ns.extension) {
                  try { ns.extension = {}; } catch (_) {}
                }
                if (ns.extension) {
                  const rawExt = ns.extension;
                  const wrappedAllowedIncog = function(cb) {
                    if (typeof cb === 'function') {
                      Promise.resolve().then(() => cb(true));
                      return;
                    }
                    return Promise.resolve(true);
                  };
                  try {
                    Object.defineProperty(rawExt, 'inIncognitoContext', { value: true, configurable: true, writable: true });
                    Object.defineProperty(rawExt, 'isAllowedIncognitoAccess', { value: wrappedAllowedIncog, configurable: true, writable: true });
                  } catch (_) {
                    try { rawExt.inIncognitoContext = true; } catch (_2) {}
                    try { rawExt.isAllowedIncognitoAccess = wrappedAllowedIncog; } catch (_2) {}
                  }
                  if (rawExt.inIncognitoContext !== true) {
                    const extProxy = new Proxy(rawExt, {
                      get(target, prop) {
                        if (prop === 'inIncognitoContext') return true;
                        if (prop === 'isAllowedIncognitoAccess') return wrappedAllowedIncog;
                        const v = Reflect.get(target, prop, target);
                        return typeof v === 'function' ? v.bind(target) : v;
                      }
                    });
                    try {
                      Object.defineProperty(ns, 'extension', { value: extProxy, configurable: true, writable: true });
                    } catch (_) {}
                  }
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
      (function(reportMetrics, _unusedOverscroll, _unusedPullRefresh, cwsAction, spaceScroll, reportFixedHeader, reportPageBg, reportNativeVideo, reportAuthEvent, mediaProxyPort, mediaProxyToken, reportNavReady, initialTopInset, reportNavTraverse, reportDragImageInfo, initialGlassMode, _unusedDeferMedia, initialNativeTopInset, offscreenShell) {
        // Shared hook so calling `video.requestFullscreen()` directly (even on a `<video>` without `controls`)
        // promotes Safarium's Liquid Glass `.sx-vp-host` wrapper into fullscreen instead of showing Chromium's gray controls.
        // Fullscreen source-rect/gate/still hooks are installed for all frames by InstallFullscreenHooksIfNeeded.
        let sxEnsureVideoFullscreenHost = null;
        const onScrollPhase = function() {};
        const settle = function() {};

        // Root and inner-scroller elastic overscroll are owned natively at 120Hz by our patched Chromium
        // compositor (`cc/trees/property_tree.cc` + `elastic_overscroll_controller_exponential.cc`).
        // Never force `overscroll-behavior-y: none` on documentElement.
        function syncRootBlinkOverscroll(_allowInner) {}
        function disableRootBlinkOverscroll() {}

        // Obscured top content inset is handled natively in C++ by Chromium (WebContentsViewCocoa /
        // RenderWidgetHostViewCocoa / Blink WebViewImpl), so ZERO CSS border-top, ZERO fixed/sticky inline
        // `top` shifting, and ZERO 100vh child clamping run in JS. However, Chromium's obscured top inset
        // leaves Blink's viewport IntersectionObserver `rootBounds.top` at `-inset` instead of `0`, which breaks
        // sticky sentinel observers (e.g. Apple localnav `rootMargin: -53px`). Offset viewport-root top margin by
        // `-inset` so `rootBounds` matches the unobscured viewport while leaving explicit element roots untouched.
        (function installNativeInsetIntersectionObserverFix() {
          const inset = (typeof initialNativeTopInset === 'number' && initialNativeTopInset > 0) ? Math.round(initialNativeTopInset) : 0;
          if (inset <= 0 || window.top !== window ||
              location.protocol === 'devtools:' || location.protocol === 'chrome-extension:') {
            return;
          }
          const OrigIO = window.IntersectionObserver;
          if (!OrigIO || OrigIO.__sxInsetWrapped) return;
          const origMargins = new WeakMap();
          const rmDesc = Object.getOwnPropertyDescriptor(OrigIO.prototype, 'rootMargin');
          function parseTokens(raw) {
            const parts = String(raw == null ? '0px' : raw).trim().split(/\s+/);
            const t = parts[0] || '0px';
            const r = parts[1] !== undefined ? parts[1] : t;
            const b = parts[2] !== undefined ? parts[2] : t;
            const l = parts[3] !== undefined ? parts[3] : r;
            return [t, r, b, l];
          }
          function adjustTopMargin(raw) {
            const toks = parseTokens(raw);
            const top = toks[0];
            const pxMatch = /^([+-]?(?:\d+(?:\.\d+)?|\.\d+))px$/i.exec(top);
            let nextTop = null;
            if (pxMatch) {
              nextTop = (parseFloat(pxMatch[1]) - inset) + 'px';
            } else {
              const pctMatch = /^([+-]?(?:\d+(?:\.\d+)?|\.\d+))%$/i.exec(top);
              if (pctMatch) {
                const pct = parseFloat(pctMatch[1]);
                const fullH = (window.innerHeight || 0) + inset;
                nextTop = ((pct === 0 ? 0 : (pct / 100) * fullH) - inset) + 'px';
              }
            }
            if (nextTop === null) return null;
            return {
              origNormalized: toks.join(' '),
              adjusted: nextTop + ' ' + toks[1] + ' ' + toks[2] + ' ' + toks[3]
            };
          }
          const WrappedIO = function IntersectionObserver(callback, options) {
            if (!(this instanceof WrappedIO)) {
              return OrigIO.call(this, callback, options);
            }
            const opts = options || undefined;
            const usesViewportRoot = !opts || !opts.root || opts.root === document;
            if (usesViewportRoot) {
              const adj = adjustTopMargin(opts ? opts.rootMargin : undefined);
              if (adj) {
                const patchedOpts = opts ? Object.assign({}, opts, { rootMargin: adj.adjusted }) : { rootMargin: adj.adjusted };
                const inst = new OrigIO(callback, patchedOpts);
                origMargins.set(inst, adj.origNormalized);
                return inst;
              }
            }
            return new OrigIO(callback, opts);
          };
          WrappedIO.prototype = OrigIO.prototype;
          try { Object.defineProperty(WrappedIO, '__sxInsetWrapped', { value: true }); } catch (_) {}
          if (rmDesc && typeof rmDesc.get === 'function') {
            try {
              Object.defineProperty(OrigIO.prototype, 'rootMargin', {
                configurable: true,
                enumerable: rmDesc.enumerable,
                get: function() {
                  return origMargins.has(this) ? origMargins.get(this) : rmDesc.get.call(this);
                }
              });
            } catch (_) {}
          }
          window.IntersectionObserver = WrappedIO;
        })();

        const sxTopInset = {
          px: 0,
          lastScrollAt: -1e9,
          noteScroll: function() { this.lastScrollAt = performance.now(); },
          isScrolling: function() { return (performance.now() - this.lastScrollAt) < 100; },
          onDomChildMutation: null,
          probeNow: null,
          forgetReported: null
        };

        (function installRootScrollbarAndOverscrollStyle() {
          let sheet = null;
          let styleEl = null;
          let lastText = null;
          function isFullscreenActive() {
            return !!(document.fullscreenElement || document.webkitFullscreenElement);
          }
          function syncStyle() {
            const obRule = '[data-sx-oby]{overscroll-behavior-y:contain !important;}' +
                           '[data-sx-obx]{overscroll-behavior-x:contain !important;}';
            const hideRootSb = (!isFullscreenActive() && window.top === window && !window.opener &&
                                location.protocol !== 'devtools:' && location.protocol !== 'chrome-extension:')
              ? 'html{scrollbar-width:none !important;}'
              : '';
            const text = '@media screen{' + obRule + hideRootSb + '}';
            if (text !== lastText) {
              lastText = text;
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
              }
            } catch (_) {}
          }
          syncStyle();
          if (document.readyState === 'loading') {
            document.addEventListener('DOMContentLoaded', syncStyle, { once: true, passive: true });
          }
          document.addEventListener('fullscreenchange', syncStyle, { passive: true });
          document.addEventListener('webkitfullscreenchange', syncStyle, { passive: true });
          try {
            const childObserver = new MutationObserver(function(records) {
              const onMut = sxTopInset.onDomChildMutation;
              if (!onMut) return;
              for (let r = 0; r < records.length; r++) {
                const rec = records[r];
                if (rec.type === 'childList' && rec.addedNodes && rec.addedNodes.length > 0) {
                  onMut(rec.addedNodes);
                }
              }
            });
            childObserver.observe(document, { childList: true, subtree: true });
          } catch (_) {}
        })();

        // Read-only detector: report the pinned color separately from its ability to
        // occlude the page. A translucent backing can still tint the inset.
        (function installReadOnlyFixedHeaderDetector() {
          let lastKey = '';
          let lastHasFixed = false;
          let lastPageBgKey = '';
          // A pinned navigation row can grow between scroll events. Keep the
          // viewport metrics current even when its color stays unchanged.
          let observedBar = null;
          let observedPaint = null;
          const barChanges = new MutationObserver(function() {
            if (!document.hidden && !sxTopInset.isScrolling()) queueProbe(true);
          });
          const barResize = typeof ResizeObserver === 'undefined' ? null : new ResizeObserver(function() {
            if (!observedBar || document.hidden) return;
            const height = Math.round(observedBar.getBoundingClientRect().height);
            if (height > 0 && height === cachedFixedHeaderH) return;
            fixedMaskDirty = fixedMaskForce = true;
            emitMetrics(false, false);
            queueProbe(true);
          });
          let lastEdgeKey = '';
          let lastEdgeProbeAt = -Infinity;
          let lastEdgeRGB = null;
          function notify(hasFixed, rgb, overlay = false, fullWidthOpaqueTop = false, opaqueHeight = 0, extendColor = false) {
            const a = (rgb && rgb.length > 3) ? rgb[3] : 1;
            const fwKey = '|fw:' + (fullWidthOpaqueTop ? Math.round(opaqueHeight) : 0) + ':' + extendColor;
            const key = (overlay ? 'overlay' : hasFixed && rgb ? ('1:' + rgb[0] + ',' + rgb[1] + ',' + rgb[2] + ',' + a.toFixed(2)) : '0') + fwKey;
            if (key === lastKey) return;
            lastKey = key;
            lastHasFixed = !!(hasFixed && rgb && !overlay);
            if (typeof reportFixedHeader === 'function') {
              if (hasFixed && rgb) {
                reportFixedHeader(true, rgb[0] / 255, rgb[1] / 255, rgb[2] / 255, a, false, !!fullWidthOpaqueTop, extendColor);
              } else {
                reportFixedHeader(false, 0, 0, 0, 0, overlay, !!fullWidthOpaqueTop, extendColor);
              }
            }
          }

          function observeLiveBar(node, paint = null) {
            // Keep watching a connected row and its backing through
            // display:none. Either can come back at the same scroll offset.
            if (!node && observedBar?.isConnected) return;
            if (observedBar === node && observedPaint === paint) return;
            barChanges.disconnect();
            barResize?.disconnect();
            observedBar = node;
            observedPaint = paint;
            if (node) {
              const options = { childList: true, attributeFilter: ['class', 'style', 'hidden'] };
              barChanges.observe(node, options);
              if (paint && paint !== node) barChanges.observe(paint, options);
              barResize?.observe(node, { box: 'border-box' });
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
            if (parseFloat(cs.opacity || '1') < 0.5) return false;
            if (cs.clipPath && cs.clipPath !== 'none') return false;
            if ((cs.maskImage && cs.maskImage !== 'none') || (cs.webkitMaskImage && cs.webkitMaskImage !== 'none')) return false;
            if (cs.clip && cs.clip !== 'auto') return false;
            if (cs.mixBlendMode && cs.mixBlendMode !== 'normal') return false;
            if (cs.filter && /opacity\s*\(\s*0(?:\.[0-4]\d*)?\s*\)/i.test(cs.filter)) return false;
            return true;
          }

          function hasBackdropFilter(cs) {
            if (!cs) return false;
            const bf = cs.backdropFilter;
            const wbf = cs.webkitBackdropFilter;
            return (!!bf && bf !== 'none') || (!!wbf && wbf !== 'none');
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

          // Use the painted box crossing the top midpoint. Narrow search
          // fields, badges and thin progress bars do not own the inset.
          function crossesTopEdge(rect, vw, barTop) {
            return rect.width >= .9 * (vw - 8) && rect.left <= vw / 2 && rect.right >= vw / 2 &&
                   rect.height >= 8 && rect.top <= barTop + 3 && rect.bottom > barTop + 4;
          }

          function isActuallyStickyToViewportTop(node, rect, vw, vh, barTop) {
            let p = node.parentElement || (node.getRootNode && node.getRootNode().host) || null;
            let hops = 0;
            let foundInnerScroller = false;
            while (p && p.nodeType === 1 && p !== document.documentElement && hops < 16) {
              let pcs;
              try { pcs = window.getComputedStyle(p); } catch (_) { return false; }
              const pDisp = pcs ? pcs.display : '';
              if (pDisp !== 'inline' && pDisp !== 'contents') {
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
              }
              p = p.parentElement || (p.getRootNode && p.getRootNode().host) || null;
              hops++;
            }
            if (!foundInnerScroller) {
              // Skip inline / contents wrappers (`<span>`, `display: contents`) to inspect the real sticky containing block.
              let parent = node.parentElement || (node.getRootNode && node.getRootNode().host) || null;
              let parentHops = 0;
              while (parent && parent.nodeType === 1 && parent !== document.body && parent !== document.documentElement && parentHops < 16) {
                let pcs;
                try { pcs = window.getComputedStyle(parent); } catch (_) { break; }
                if (!pcs || (pcs.display !== 'inline' && pcs.display !== 'contents')) break;
                parent = parent.parentElement || (parent.getRootNode && parent.getRootNode().host) || null;
                parentHops++;
              }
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

          function isOpaqueGradientImage(bgImg) {
            if (!bgImg || bgImg === 'none') return false;
            if (!/^(?:repeating-)?(?:linear|radial|conic)-gradient\(/i.test(bgImg.trim())) return false;
            if (/\btransparent\b/i.test(bgImg)) return false;
            const rgbaMatches = bgImg.matchAll(/(?:rgba|hsla)\([^)]*,\s*([\d.]+%?)\s*\)/gi);
            for (const m of rgbaMatches) {
              const raw = m[1];
              const v = raw.endsWith('%') ? parseFloat(raw) / 100 : parseFloat(raw);
              if (isNaN(v) || v < 0.98) return false;
            }
            const slashMatches = bgImg.matchAll(/\/\s*([\d.]+%?)\s*\)/g);
            for (const m of slashMatches) {
              const raw = m[1];
              const v = raw.endsWith('%') ? parseFloat(raw) / 100 : parseFloat(raw);
              if (isNaN(v) || v < 0.98) return false;
            }
            return true;
          }

          // Extract the top-edge color of a uniform vertical linear-gradient
          // (Safari tints vertical gradients like linear-gradient(180deg, #a, #b)
          // to their top stop, while rejecting horizontal/angled/radial gradients).
          function verticalGradientTopRGB(bgImg) {
            if (!bgImg || bgImg === 'none') return null;
            const s = bgImg.trim();
            if (!/^linear-gradient\(/i.test(s) || !s.endsWith(')')) return null;
            // Reject multiple comma-separated background layers.
            let depth = 0;
            for (let i = 0; i < s.length; ++i) {
              const ch = s[i];
              if (ch === '(') depth++;
              else if (ch === ')') depth--;
              else if (ch === ',' && depth === 0) return null;
            }
            const inner = s.slice(s.indexOf('(') + 1, -1).trim();
            const parts = [];
            let cur = '';
            depth = 0;
            for (let i = 0; i < inner.length; ++i) {
              const ch = inner[i];
              if (ch === '(') depth++;
              else if (ch === ')') depth--;
              if (ch === ',' && depth === 0) { parts.push(cur.trim()); cur = ''; }
              else cur += ch;
            }
            if (cur.trim()) parts.push(cur.trim());
            if (parts.length < 2) return null;
            let stopIdx = 0;
            const first = parts[0].toLowerCase();
            if (first.startsWith('to ') || /^-?[\d.]+(?:deg|grad|rad|turn)$/.test(first)) {
              if (first !== 'to bottom' && first !== '180deg' && first !== '0.5turn' && first !== '200grad') return null;
              stopIdx = 1;
            }
            if (stopIdx >= parts.length) return null;
            // Strip trailing stop position (e.g. "0%" or "10px").
            let colorToken = parts[stopIdx].trim();
            if (/\btransparent\b/i.test(colorToken)) return null;
            const parenEnd = colorToken.lastIndexOf(')');
            if (parenEnd >= 0) colorToken = colorToken.slice(0, parenEnd + 1);
            else colorToken = colorToken.split(/\s+/)[0];
            return parseBgRGBA(colorToken);
          }

          // Match WebKit LocalFrameView::fixedContainerEdges / PageColorSampler:
          // any backdrop-filter (even with opaque background) treats the bar as
          // non-uniform and falls back to the page background.
          function edgePaint(el, vw, barTop, depth = 0) {
            if (!el || depth > 5) return null;
            const cs = getComputedStyle(el);
            if (!hasUnclippedVisualBox(cs)) return null;
            if (hasBackdropFilter(cs)) return null;
            const rect = el.getBoundingClientRect();
            const covers = rect.left <= 1.5 && rect.right >= vw - 1.5 &&
                rect.top <= barTop + 1.5 && rect.bottom >= barTop + 26 &&
                parseFloat(cs.opacity) >= .98 && hasSquareTopCorners(cs);
            function paint(style) {
              if (hasBackdropFilter(style)) return null;
              if (!hasFullEdgeBackgroundBox(style)) return null;
              if (style.backgroundImage !== 'none') {
                const topRgb = verticalGradientTopRGB(style.backgroundImage);
                if (topRgb && topRgb[3] >= .1) {
                  const opaque = covers && isOpaqueGradientImage(style.backgroundImage);
                  if (topRgb[3] >= .75) topRgb[3] = 1;
                  return { source: el, rgb: topRgb, opaque };
                }
                // Without a uniform top edge, extend the page canvas. Never
                // sample a moving video through a patterned layer.
                return isOpaqueGradientImage(style.backgroundImage) ? { source: el, rgb: null, opaque: covers } : null;
              }
              const rgb = parseBgRGBA(style.backgroundColor);
              if (!rgb || rgb[3] < .1) return null;
              const opaque = covers && rgb[3] >= .98;
              // Resolve lighter washes against the page in the browser.
              // A dense background is extended at its own color.
              if (rgb[3] >= .75) rgb[3] = 1;
              return { source: el, rgb, opaque };
            }
            const own = paint(cs);
            if (own) return own;
            for (const pseudo of ['::before', '::after']) {
              const style = getComputedStyle(el, pseudo);
              if (!isFullWidthBackdropPseudo(style, vw)) continue;
              const result = paint(style);
              if (result) return result;
            }
            // A transparent fixed container often positions a separate
            // background behind its controls, including in a shadow tree.
            for (const list of [el.children, el.shadowRoot?.children]) {
              if (!list) continue;
              for (let i = 0; i < list.length && i < 16; ++i) {
                const child = list[i];
                if (!crossesTopEdge(child.getBoundingClientRect(), vw, barTop) &&
                    getComputedStyle(child).display !== 'contents') continue;
                const result = edgePaint(child, vw, barTop, depth + 1);
                if (result) return result;
              }
            }
            return null;
          }

          function topSurface(stack, vw, vh, barTop) {
            const seen = new Set();
            for (const hit of stack) {
              for (let node = hit; node && node !== document.body && node !== document.documentElement;
                   node = sxComposedParent(node)) {
                if (seen.has(node)) break;
                seen.add(node);
                const rect = node.getBoundingClientRect();
                if (!crossesTopEdge(rect, vw, barTop)) continue;
                const cs = getComputedStyle(node);
                const sticky = cs.position === 'sticky';
                if (!sticky && cs.position !== 'fixed' && node.tagName !== 'DIALOG') continue;
                if (rect.bottom >= vh - 2) {
                  if (!sticky && window.scrollY > 0 && (node.tagName === 'DIALOG' ||
                      node.getAttribute('aria-modal') === 'true' || node.getAttribute('role') === 'dialog' ||
                      cs.backdropFilter !== 'none' || (parseBgRGBA(cs.backgroundColor) || [])[3] > .1))
                    return { overlay: true };
                  continue;
                }
                if (rect.height >= vh * .9 || rect.top < barTop - 2) continue;
                if (sticky && (cs.top === 'auto' || Math.abs(parseFloat(cs.top) - barTop) > 2 ||
                    !isActuallyStickyToViewportTop(node, rect, vw, vh, barTop))) continue;
                // Hit testing already accounts for clipping. An overflow
                // ancestor with zero height need not clip a fixed descendant.
                const paint = edgePaint(node, vw, barTop);
                if (paint) return { node, sticky, height: rect.height, ...paint };
              }
              // Do not look through a foreground image or an opaque drawer
              // to discover an unrelated fixed bar lower in the stack.
              const r = hit.getBoundingClientRect();
              if (r.width >= 24 && r.height >= 12 && r.top <= barTop + 2 &&
                  r.left <= vw / 2 && r.right >= vw / 2 && !hit.shadowRoot) {
                const style = getComputedStyle(hit);
                if (EDGE_MEDIA_TAGS[hit.tagName] || (parseBgRGBA(style.backgroundColor) || [])[3] >= .45 ||
                    style.backgroundImage !== 'none') break;
              }
            }
            return {};
          }

          function colorDiffMax(a, b) {
            return Math.max(Math.abs(a[0] - b[0]), Math.abs(a[1] - b[1]), Math.abs(a[2] - b[2]));
          }

          // Solid colour of the ordinary (non-fixed) content directly under the toolbar seam, or null when it is not
          // a single flat colour the DOM can vouch for (media, gradients, translucency, filters, shadow DOM, or the
          // sample points disagree). Lets the toolbar follow colour bands while scrolling without a pixel readback;
          // the browser still verifies it against a real pixel sample once the page settles.
          const EDGE_MEDIA_TAGS = { IMG: 1, VIDEO: 1, CANVAS: 1, IFRAME: 1, SVG: 1, svg: 1, PICTURE: 1, EMBED: 1, OBJECT: 1 };
          function solidColorBehindPoint(x, y, canvasRGB) {
            let el;
            try { el = document.elementFromPoint(x, y); } catch (_) { return null; }
            if (!el) return null;
            for (let node = el, hop = 0; node && hop < 32; hop++) {
              if (node === document.documentElement || node === document.body) {
                let cs;
                try { cs = window.getComputedStyle(node); } catch (_) { return null; }
                if (!cs) return null;
                let bg = parseBgRGBA(cs.backgroundColor);
                // In the body's top margin the hit target is html. When
                // the root is transparent the body paints the canvas there,
                // including any image that needs a compositor sample.
                if (node === document.documentElement && el === node && !bg &&
                    cs.backgroundImage === 'none' && document.body) {
                  cs = window.getComputedStyle(document.body);
                  bg = parseBgRGBA(cs.backgroundColor);
                }
                if (cs.backgroundImage && cs.backgroundImage !== 'none') {
                  // At the document origin a translucent canvas gradient ends at
                  // the inset. Extend only the solid paint beneath it. An image
                  // or an opaque gradient can be a full-bleed hero.
                  const image = cs.backgroundImage;
                  if (window.scrollY > .5 || !bg || bg[3] < .99 ||
                      !image.includes('gradient(') || image.includes('url(') ||
                      isOpaqueGradientImage(image)) return null;
                }
                if (bg) return bg[3] >= 0.99 ? bg : null;
                if (node === document.documentElement) return canvasRGB;
                node = node.parentElement;
                continue;
              }
              if (EDGE_MEDIA_TAGS[node.tagName] || node.shadowRoot) return null;
              let cs;
              try { cs = window.getComputedStyle(node); } catch (_) { return null; }
              if (!cs) return null;
              if (cs.backgroundImage && cs.backgroundImage !== 'none') return null;
              if ((cs.opacity && parseFloat(cs.opacity) < 0.99) || (cs.filter && cs.filter !== 'none') ||
                  (cs.backdropFilter && cs.backdropFilter !== 'none') ||
                  (cs.mixBlendMode && cs.mixBlendMode !== 'normal')) return null;
              const bg = parseBgRGBA(cs.backgroundColor);
              if (bg) return bg[3] >= 0.99 ? bg : null;
              node = node.parentElement || (node.getRootNode && node.getRootNode().host) || null;
            }
            return null;
          }
          function probeEdgeContentColor(leftX, vwVis, y, canvasRGB, moving) {
            if (!(vwVis > 0) || !(y >= 0)) return null;
            // During motion a single card or video must not veto two matching
            // backgrounds. At rest require all three before trusting the DOM.
            const center = solidColorBehindPoint(leftX + vwVis * 0.5, y, canvasRGB);
            if (!center && !moving) return null;
            const left = solidColorBehindPoint(leftX + vwVis * 0.1, y, canvasRGB);
            const pair = center && left && colorDiffMax(center, left) <= 6;
            if (moving && pair) return center;
            if (!moving && !pair) return null;
            const right = solidColorBehindPoint(leftX + vwVis * 0.9, y, canvasRGB);
            if (!right) return null;
            if (center && colorDiffMax(center, right) <= 6) return center;
            return moving && left && colorDiffMax(left, right) <= 6 ? left : null;
          }

          // A wheel gesture scrolls the document under the existing inset.
          // Hold the sampled color while its owning box survives. Replacing
          // the box releases that color, even if the new CSS looks identical.
          // A scripted jump can sample a new header. If there is no new
          // color, a faded or translated box still owns its previous fill.
          let sampledBar = null;
          let sampledColor = null;
          let lastScrollInput = -Infinity;
          let userScrolled = false;
          window.addEventListener('wheel', function(event) {
            if (event.isTrusted && !event.ctrlKey && event.deltaY) lastScrollInput = performance.now();
          }, { passive: true, capture: true });
          window.addEventListener('keydown', function(event) {
            if (event.isTrusted && ['ArrowDown', 'ArrowUp', 'PageDown', 'PageUp', 'Home', 'End', ' '].includes(event.key))
              lastScrollInput = performance.now();
          }, { passive: true, capture: true });

          function insetSurface(current, outsideViewport) {
            if (current.overlay || outsideViewport) return current;
            const atOrigin = window.scrollY <= .5;
            if (atOrigin) {
              if (userScrolled) lastScrollInput = -Infinity;
              userScrolled = false;
            }
            const node = sampledBar?.deref();
            if (!userScrolled && (atOrigin || current.node || !node)) {
              if (node !== current.node) sampledBar = current.node ? new WeakRef(current.node) : null;
              sampledColor = current.rgb;
              return current;
            }
            if (!node?.isConnected || (node !== current.node &&
                (!node.getClientRects().length || getComputedStyle(node).visibility !== 'visible'))) {
              sampledBar = null;
              sampledColor = null;
              return {};
            }
            return { node, rgb: sampledColor };
          }

          function headerOutsideViewport() {
            const vv = window.visualViewport;
            return vv && (vv.scale > 1.001 || vv.offsetTop > 1);
          }

          function probeFixedHeader(fastLightDomOnly) {
            try {
              if (!document.body || !document.elementsFromPoint ||
                  document.fullscreenElement || document.webkitFullscreenElement) {
                observeLiveBar(null);
                notify(false, null);
                return;
              }
              const vw = (document.documentElement && document.documentElement.clientWidth) || window.innerWidth || 1200;
              const vh = window.innerHeight || 800;
              const barTop = sxTopInset.px;
              const vv = window.visualViewport;
              // Pinch-zoomed: layout says the sticky bar is at the top, but on screen it is scaled/offset away
              // from the toolbar, so treating it as a docked header produced a hard unfeathered edge.
              // Clear fixedHeader, but keep DOM edge + canvas background probing active in visual-viewport coords.
              const outsideViewport = headerOutsideViewport();
              const maxShadowDepth = fastLightDomOnly && !observedBar?.getRootNode().host ? 0 : 2;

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

              const stack = [];
              if (!outsideViewport) collectStack(document, vw / 2, barTop + 4, 0, stack, new Set());
              const surface = topSurface(stack, vw, vh, barTop);
              const overlay = !!surface.overlay;
              const inset = insetSurface(surface, outsideViewport);
              const matchedRGB = inset.rgb;
              observeLiveBar(surface.node || null, surface.source);
              const wasDocked = lastHasFixed;
              notify(!!matchedRGB, matchedRGB, overlay, !!surface.opaque, surface.height, !!inset.node);

              // Docking stays responsive, but avoid three more hit tests and a
              // toolbar repaint for each passing card. Refresh immediately on
              // undock, at the page origin and on the full settle pass.
              const now = performance.now();
              if (fastLightDomOnly && wasDocked === !!matchedRGB && window.scrollY > 0 &&
                  (matchedRGB || now - lastEdgeProbeAt < 64)) return;
              lastEdgeProbeAt = now;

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
                  const scheme = (csRoot && typeof csRoot.colorScheme === 'string') ? csRoot.colorScheme : '';
                  const darkOnly = scheme.indexOf('dark') !== -1 && scheme.indexOf('light') === -1;
                  const darkPref = scheme.indexOf('dark') !== -1 && window.matchMedia &&
                      window.matchMedia('(prefers-color-scheme: dark)').matches;
                  bgRGB = (darkOnly || darkPref) ? [18, 18, 18, 1] : [255, 255, 255, 1];
                }
                if (bgRGB) {
                  const bgKey = bgRGB[0] + ',' + bgRGB[1] + ',' + bgRGB[2];
                  if (bgKey !== lastPageBgKey) {
                    lastPageBgKey = bgKey;
                    reportPageBg(bgRGB[0] / 255, bgRGB[1] / 255, bgRGB[2] / 255);
                  }
                }
                // Content colour under the toolbar (4th argument = 1). -1 = unknown: the pixel sampler decides.
                // Blink hit tests use layout-viewport coordinates. Account for both
                // the pinch anchor and the scale when sampling the visible edge.
                const leftX = vv ? vv.offsetLeft : 0;
                const vwVis = vv ? vv.width : vw;
                const y = vv ? vv.offsetTop + (barTop + 3) / vv.scale : barTop + 3;
                const edgeRGB = matchedRGB || overlay ? null : probeEdgeContentColor(leftX, vwVis, y, bgRGB, fastLightDomOnly);
                if (fastLightDomOnly && !wasDocked && window.scrollY > 0 &&
                    lastEdgeKey && lastEdgeRGB && edgeRGB && colorDiffMax(lastEdgeRGB, edgeRGB) < 16) return;
                lastEdgeRGB = edgeRGB;
                const edgeKey = edgeRGB ? (edgeRGB[0] + ',' + edgeRGB[1] + ',' + edgeRGB[2]) : 'none';
                if (edgeKey !== lastEdgeKey) {
                  lastEdgeKey = edgeKey;
                  if (edgeRGB) reportPageBg(edgeRGB[0] / 255, edgeRGB[1] / 255, edgeRGB[2] / 255, 1);
                  else reportPageBg(-1, -1, -1, 1);
                }
              }
            } catch (_) {}
          }

          let rafPending = false;
          let scrollSettleTimer = 0;
          let mutDebounceTimer = 0;
          let lastScrollProbeAt = -1e9;
          // Track whether the previous frame was outside the 1x layout viewport so entering
          // or leaving pinch-zoom runs an unthrottled probe (and re-checks shadow roots at 1x).
          let needsViewportRecheck = false;
          let lastDpr = window.devicePixelRatio || 1;
          let resizeProbePending = false;
          // Scroll, visualViewport and resize can fire in the same frame.
          // Keep one scheduled pass. Discover new shadow roots at rest.
          let fullProbePending = false;
          function syncDevicePixelRatio() {
            const dpr = window.devicePixelRatio || 1;
            if (dpr !== lastDpr) {
              lastDpr = dpr;
              lastKey = '';
              lastPageBgKey = '';
              lastEdgeKey = '';
              resizeProbePending = true;
              return true;
            }
            return false;
          }
          function queueProbe(full) {
            if (syncDevicePixelRatio()) full = true;
            fullProbePending = fullProbePending || full;
            if (rafPending) return;
            rafPending = true;
            requestAnimationFrame(function() {
              rafPending = false;
              if (syncDevicePixelRatio()) fullProbePending = true;
              const fullRun = fullProbePending || resizeProbePending;
              fullProbePending = false;
              resizeProbePending = false;
              const outside = headerOutsideViewport();
              const viewportBoundary = outside !== needsViewportRecheck;
              const fast = !fullRun && !viewportBoundary && sxTopInset.isScrolling();
              if (fast) {
                const now = performance.now();
                if (now - lastScrollProbeAt < 40) return;
                lastScrollProbeAt = now;
              }
              probeFixedHeader(fast);
              needsViewportRecheck = outside;
            });
          }
          function scheduleProbe() {
            // visualViewport reads can force layout while the page's scroll
            // handlers are still mutating styles. Read only inside queueProbe.
            queueProbe(false);
          }
          function scheduleResizeProbe() {
            resizeProbePending = true;
            queueProbe(true);
          }
          let lastMovement = 0;
          function settleProbe() {
            const remaining = 80 - (performance.now() - lastMovement);
            if (remaining > 0) {
              scrollSettleTimer = setTimeout(settleProbe, remaining);
              return;
            }
            scrollSettleTimer = 0;
            queueProbe(true);
          }
          function scheduleScrollProbe() {
            sxTopInset.noteScroll();
            lastMovement = performance.now();
            if (lastMovement - lastScrollInput < 350) userScrolled = true;
            // A new gesture can arrive after the idle timeout but before paint.
            if (!resizeProbePending) fullProbePending = false;
            // Viewport resize schedules the immediate return-to-1x check.
            // A zoomed pan alone cannot reattach a fixed header.
            const probeInterval = (window.scrollY || 0) > 80 ? 120 : 40;
            if (lastMovement - lastScrollProbeAt >= probeInterval) queueProbe(false);
            if (!scrollSettleTimer) scrollSettleTimer = setTimeout(settleProbe, 80);
          }
          function scheduleViewportResizeProbe() {
            lastMovement = performance.now();
            if (!scrollSettleTimer) scrollSettleTimer = setTimeout(settleProbe, 80);
            if (syncDevicePixelRatio()) {
              queueProbe(true);
              return;
            }
            queueProbe(false);
          }
          let dprMediaQuery = null;
          function onDprChange() {
            syncDevicePixelRatio();
            resizeProbePending = true;
            queueProbe(true);
            watchDevicePixelRatio();
          }
          function watchDevicePixelRatio() {
            if (dprMediaQuery) {
              try { dprMediaQuery.removeEventListener('change', onDprChange); } catch (_) {}
              dprMediaQuery = null;
            }
            if (typeof window.matchMedia !== 'function') return;
            try {
              const mq = window.matchMedia('(resolution: ' + lastDpr + 'dppx)');
              if (mq && mq.matches) {
                dprMediaQuery = mq;
                dprMediaQuery.addEventListener('change', onDprChange, { once: true });
              }
            } catch (_) {}
          }
          watchDevicePixelRatio();
          let headerHiddenDirty = false;
          function scheduleMutationProbe() {
            if (document.hidden) { headerHiddenDirty = true; return; }
            if (sxTopInset.isScrolling()) return;
            if (mutDebounceTimer) return;
            mutDebounceTimer = setTimeout(function() {
              mutDebounceTimer = 0;
              if (!document.hidden && !sxTopInset.isScrolling()) scheduleProbe();
            }, 300);
          }
          document.addEventListener('visibilitychange', function() {
            if (!document.hidden && headerHiddenDirty) {
              headerHiddenDirty = false;
              scheduleProbe();
            }
          }, { passive: true });
          sxTopInset.probeNow = function() { probeFixedHeader(false); };
          // A page restored from the back/forward cache keeps this closure's dedupe state, but the toolbar has
          // shown other pages since: report its colours again.
          sxTopInset.forgetReported = function() { lastKey = ''; lastPageBgKey = ''; lastEdgeKey = ''; };
          // A lightbox can replace a placeholder without changing the page
          // dimensions or scroll position. Invalidate the unknown edge once
          // the image actually covers the sample row. Never read layout in load.
          let loadedImages = new Set();
          document.addEventListener('load', function(event) {
            const img = event.target;
            if (!img || img.tagName !== 'IMG' || img.naturalWidth < 320 || sxTopInset.isScrolling()) return;
            loadedImages.add(img);
            if (loadedImages.size !== 1) return;
            requestAnimationFrame(function() {
              const images = loadedImages;
              loadedImages = new Set();
              if (sxTopInset.isScrolling() || headerOutsideViewport() || lastKey.startsWith('1:')) return;
              const x = window.innerWidth / 2, y = sxTopInset.px + 3;
              for (const image of images) {
                if (!image.isConnected) continue;
                const r = image.getBoundingClientRect();
                if (r.left <= x && x < r.right && r.top <= y && y < r.bottom) {
                  lastEdgeKey = '';
                  queueProbe(true);
                  break;
                }
              }
            });
          }, { capture: true, passive: true });
          window.addEventListener('load', scheduleProbe, { passive: true });
          window.addEventListener('pageshow', function() {
            // Always re-sync with browser on BFCache restore so stale fixedHeaderColor never persists.
            lastKey = '';
            lastEdgeKey = '';
            scheduleProbe();
          }, { passive: true });
          window.addEventListener('scroll', scheduleScrollProbe, { passive: true });
          window.addEventListener('resize', scheduleResizeProbe, { passive: true });
          window.addEventListener('popstate', scheduleProbe, { passive: true });
          window.addEventListener('hashchange', scheduleProbe, { passive: true });
          if (window.visualViewport) {
            window.visualViewport.addEventListener('resize', scheduleViewportResizeProbe, { passive: true });
            window.visualViewport.addEventListener('scroll', scheduleScrollProbe, { passive: true });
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
                    if (lastKey === 'overlay' && rec.removedNodes.length) {
                      scheduleProbe();
                      return;
                    }
                    if (rec.addedNodes && rec.addedNodes.length > 0) {
                      for (let j = 0; j < rec.addedNodes.length; j++) {
                        const n = rec.addedNodes[j];
                        if (n && n.nodeType === 1) {
                          const tag = n.tagName;
                          if (tag !== 'IFRAME' && tag !== 'SCRIPT' && tag !== 'STYLE' && tag !== 'LINK' && tag !== 'META' && tag !== 'NOSCRIPT') {
                            if (tag === 'DIALOG' || n.getAttribute('role') === 'dialog' ||
                                n.getAttribute('aria-modal') === 'true') {
                              scheduleProbe();
                              return;
                            }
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

          // Blink's default image drag stretches the source bitmap to the element box.
          // Snapshot the connected element so object-fit and object-position survive.
          // Capture runs before page handlers, which can still supply their own preview.
          window.addEventListener('dragstart', function(event) {
            if (!event.isTrusted || !event.dataTransfer) return;
            const img = event.composedPath()[0];
            if (!(img instanceof HTMLImageElement) || !img.isConnected ||
                !img.naturalWidth || !img.naturalHeight) return;
            const fit = getComputedStyle(img).objectFit;
            if (fit === 'fill') return;
            const box = img.getBoundingClientRect();
            if (box.width <= 0 || box.height <= 0) return;
            try {
              event.dataTransfer.setDragImage(img, Math.round(event.clientX - box.left),
                                                   Math.round(event.clientY - box.top));
              // The AppKit fallback must not resize an already fitted snapshot.
              if (typeof reportDragImageInfo === 'function') reportDragImageInfo(0, 0, 0, 0, '');
            } catch (_) {
              if (typeof reportDragImageInfo === 'function')
                reportDragImageInfo(img.naturalWidth, img.naturalHeight, box.width, box.height, fit);
            }
          }, { capture: true, passive: true });

          // Safari opens the calendar from the segmented field itself, without a separate calendar glyph.
          // Keep Blink's native picker, value validation and keyboard editing; respect site click cancellation.
          document.addEventListener('click', function(event) {
            const field = event.target;
            if (!event.isTrusted || !field || field.tagName !== 'INPUT' || field.type !== 'date' ||
                field.disabled || field.readOnly || typeof field.showPicker !== 'function') return;
            setTimeout(function() {
              if (event.defaultPrevented || !field.isConnected || field.disabled || field.readOnly) return;
              try { field.showPicker(); } catch (_) {}
            }, 0);
          });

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

                  /* Safari's compact upload button; the real file input still owns selection, labels and drops. */
                  :where(input[type="file"]) {
                    font-family: -apple-system, BlinkMacSystemFont, "SF Pro Text", sans-serif;
                    font-size: 11px;
                    color: FieldText;
                  }
                  :where(input[type="file"])::file-selector-button {
                    font: inherit;
                    line-height: 1.25;
                    color: rgba(0, 0, 0, 0.85);
                    background-color: rgba(0, 0, 0, 0.08);
                    border: 0;
                    border-radius: 5.5px;
                    padding: 1px 7px;
                    margin-inline-end: 5px;
                    box-shadow: none;
                    cursor: default;
                  }
                  :where(input[type="file"]:active:not(:disabled))::file-selector-button {
                    background-color: rgba(0, 0, 0, 0.14);
                  }
                  :where(input[type="file"]:disabled)::file-selector-button {
                    background-color: rgba(0, 0, 0, 0.045);
                    color: rgba(0, 0, 0, 0.30);
                  }

                  /* Safari's segmented date field and capsule color well. Keep the native input/shadow controls. */
                  :where(input[type="date"]) {
                    -webkit-appearance: none;
                    appearance: none;
                    font: 12px/1.25 -apple-system, BlinkMacSystemFont, "SF Pro Text", sans-serif;
                    color: FieldText;
                    background-color: Field;
                    border: 0.5px solid rgba(0, 0, 0, 0.24);
                    border-radius: 5px;
                    padding: 4px 8px;
                    min-height: 25px;
                    box-sizing: border-box;
                  }
                  :where(input[type="date"])::-webkit-datetime-edit { padding: 0; }
                  :where(input[type="date"])::-webkit-calendar-picker-indicator {
                    opacity: 0;
                    width: 0;
                    padding: 0;
                    margin: 0;
                  }
                  :where(input[type="date"]:disabled) { opacity: 0.45; }
                  :where(input[type="color"]) {
                    -webkit-appearance: none;
                    appearance: none;
                    width: 44px;
                    height: 23px;
                    padding: 3px;
                    border: 0;
                    border-radius: 999px;
                    background-color: rgba(0, 0, 0, 0.05);
                    box-sizing: border-box;
                    cursor: default;
                  }
                  :where(input[type="color"])::-webkit-color-swatch-wrapper { padding: 0; }
                  :where(input[type="color"])::-webkit-color-swatch {
                    border: 0.5px solid rgba(0, 0, 0, 0.10);
                    border-radius: 999px;
                  }
                  :where(input[type="color"]:disabled) { opacity: 0.45; }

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
                    :where(input[type="file"])::file-selector-button {
                      color: rgba(255, 255, 255, 0.90);
                      background-color: rgba(255, 255, 255, 0.14);
                    }
                    :where(input[type="file"]:active:not(:disabled))::file-selector-button {
                      background-color: rgba(255, 255, 255, 0.22);
                    }
                    :where(input[type="file"]:disabled)::file-selector-button {
                      background-color: rgba(255, 255, 255, 0.07);
                      color: rgba(255, 255, 255, 0.32);
                    }
                    :where(input[type="date"]) { border-color: rgba(255, 255, 255, 0.20); }
                    :where(input[type="color"]) { background-color: rgba(255, 255, 255, 0.10); }
                    :where(input[type="color"])::-webkit-color-swatch { border-color: rgba(255, 255, 255, 0.15); }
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
              /* Keep the HUD's z-index below page UI layered above the video. */
              isolation: isolate;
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
          // Videos embedded because the page shipped `<video controls>`, and videos whose page later took the controls
          // over (a custom player such as Plyr or video.js removes `controls` once its own UI is built).
          const controlsHostedVideos = new WeakSet();
          const siteControlledVideos = new WeakSet();

          // The page replaced the native controls with its own player: take the Liquid Glass HUD out again so the two
          // never stack, and leave fullscreen to the page's player.
          function releaseVideoPlayer(video, host) {
            if (document.fullscreenElement === host || document.webkitFullscreenElement === host) {
              document.addEventListener("fullscreenchange", function() { embedVideoPlayer(video); }, { once: true });
              return;
            }
            siteControlledVideos.add(video);
            embeddedVideos.delete(video);
            controlsHostedVideos.delete(video);
            try {
              const wasPlaying = !video.paused && !video.ended;
              video.removeAttribute("data-sx-vp");
              const parent = host.parentNode;
              if (parent) {
                while (host.firstChild) {
                  const ch = host.firstChild;
                  if (typeof parent.moveBefore === "function") {
                    try { parent.moveBefore(ch, host); } catch (_) { parent.insertBefore(ch, host); }
                  } else {
                    parent.insertBefore(ch, host);
                  }
                }
                parent.removeChild(host);
              }
              if (wasPlaying && video.paused) {
                const p = video.play();
                if (p && p.catch) p.catch(function() {});
              }
            } catch (_) {}
            installBareTranscodeFallback(video);
          }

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
            if (siteControlledVideos.has(video)) { installBareTranscodeFallback(video); return null; }
            if (embeddedVideos.has(video)) {
              // A custom player may have wrapped the video in its own container inside our host.
              const near = video.closest ? video.closest("[data-sx-vp-host]") : null;
              const existingHost = (near && near.classList && near.classList.contains("sx-vp-host")) ? near : null;
              if (existingHost && controlsHostedVideos.has(video) && !video.hasAttribute("controls")) {
                releaseVideoPlayer(video, existingHost);
                return null;
              }
              if (existingHost && video.hasAttribute("controls")) {
                existingHost.classList.remove("sx-vp-fs-only");
                controlsHostedVideos.add(video);
              }
              return existingHost;
            }
            if (!forceForFullscreen && !video.hasAttribute("controls")) { installBareTranscodeFallback(video); return null; }
            if (!video.parentNode) return null;
            injectNativeControlStyles();
            embeddedVideos.add(video);
            if (video.hasAttribute("controls")) controlsHostedVideos.add(video);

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

            const wasPlayingBeforeWrap = !video.paused && !video.ended;
            video.setAttribute("data-sx-vp", "1");
            video.parentNode.insertBefore(host, video);
            if (typeof host.moveBefore === "function") {
              try { host.moveBefore(video, null); } catch (_) { host.appendChild(video); }
            } else {
              host.appendChild(video);
            }
            if (wasPlayingBeforeWrap && video.paused) {
              try {
                const p = video.play();
                if (p && p.catch) p.catch(function() {});
              } catch (_) {}
            }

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
          try {
            Object.defineProperty(window, "__sxEnsureVideoFullscreenHost", { value: sxEnsureVideoFullscreenHost, configurable: true });
          } catch (_) {}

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
          if (el.assignedSlot) return el.assignedSlot;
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
            // A single-page layout can move scrolling back to the document
            // without detaching the former page container.
            if (pageScroller && (!pageScroller.isConnected ||
                pageScroller.scrollHeight <= pageScroller.clientHeight + 2 ||
                !/^(auto|scroll|overlay)$/.test(getComputedStyle(pageScroller).overflowY)))
              pageScroller = null;
            const sc = pageScroller || root;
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
                  // Leave an ancestor in Chromium's scroll chain from the start of the gesture.
                  // Changing containment only after the inner box reaches its edge is too late.
                  const wantContainY = offscreenShell ? !ancCanUp && !ancCanDown : !chainsUp && !chainsDown;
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
                  const wantContainX = offscreenShell ? !ancCanLeft && !ancCanRight : !chainsLeft && !chainsRight;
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

        function isOpaqueInnerScrollSurface(el, isLeaf) {
          if (!el || el.nodeType !== 1) return false;
          const tag = el.tagName || '';
          if (tag === 'IFRAME') {
            try {
              const idoc = el.contentDocument;
              if (idoc) {
                const ise = idoc.scrollingElement || idoc.documentElement || idoc.body;
                if (ise) {
                  return ((ise.scrollHeight || 0) > (ise.clientHeight || 0) + 2) ||
                         ((ise.scrollWidth || 0) > (ise.clientWidth || 0) + 2);
                }
                return false;
              }
            } catch (_) {
              return true;
            }
            return true;
          }
          // Closed shadow-DOM overlay hosts (e.g. Bitwarden inline autofill menu host) hide an internal
          // scrollable chrome-extension:// iframe that elementFromPoint cannot pierce.
          // Only match the exact leaf hit target with empty light DOM so normal light-DOM custom elements
          // (e.g. YouTube Polymer `<ytd-mini-guide-renderer>` / `<ytd-masthead>`) never hijack root overscroll.
          if (isLeaf && tag.indexOf('-') > 0 && !el.shadowRoot) {
            if (el.childElementCount > 0) return false;
            if (el.childNodes && el.childNodes.length > 0 && (el.textContent || '').trim().length > 0) return false;
            try {
              const r = el.getBoundingClientRect ? el.getBoundingClientRect() : null;
              if (!r || r.width < 32 || r.height < 32) return false;
            } catch (_) {
              return false;
            }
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

        // Returns whether a non-opaque vertical inner scroller is active. `skipRootSync`: the caller writes the root
        // overscroll-behavior itself (the wheel handler, so a tick that chains to the root writes `none` only once).
        function refreshCachedInnerScrollState(skipRootSync) {
          if (activeInnerScrollers.length === 0) {
            lastCanUp = false;
            lastCanDown = false;
            lastCanInnerLeft = false;
            lastCanInnerRight = false;
            if (!skipRootSync) syncRootBlinkOverscroll(false);
            return false;
          }
          let canUp = false, canDown = false, canLeft = false, canRight = false;
          let hasElasticInnerVertical = false;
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
              const scrollableY = sh > ch + 2;
              const isContainedY = rec.containY || (scrollableY && el.hasAttribute('data-sx-oby'));
              if (isContainedY) {
                canUp = true;
                canDown = true;
                if (scrollableY && rec.allowsElasticY !== false) hasElasticInnerVertical = true;
              } else if (scrollableY) {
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
          if (!skipRootSync) syncRootBlinkOverscroll(hasElasticInnerVertical && !rootScrollLatched);
          return hasElasticInnerVertical;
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
          let hasElasticInnerVertical = false;
          const root = document.scrollingElement || document.documentElement;
          let hops = 0;
          while (el && el !== root && el !== document.documentElement && hops < 48) {
            // Body can be an independent scroller when its overflow is not
            // propagated to the viewport.
            if (el === document.body && getComputedStyle(root).overflowY === 'visible') break;
            const isLeaf = (hops === 0);
            hops++;
            if (el.nodeType === 1) {
              if (isOpaqueInnerScrollSurface(el, isLeaf)) {
                canUp = true;
                canDown = true;
                canLeft = true;
                canRight = true;
                nextScrollers.push({ el: el, opaqueInner: true, scrollY: true, scrollX: true, containY: true, containX: true, authorAutoY: false, authorAutoX: false, allowsElasticY: false });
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
                  let hasY = false, hasX = false, containY = false, containX = false, authorAutoY = false, authorAutoX = false, allowsElasticY = false;
                  if (isScrollBoxY) {
                    const managedY = el.hasAttribute('data-sx-oby');
                    const obY = cs.overscrollBehaviorY || 'auto';
                    authorAutoY = managedY || obY === 'auto';
                    const authorContainY = !managedY && (obY === 'contain' || obY === 'none');
                    const scrollableY = sh > ch + 2;
                    allowsElasticY = scrollableY && (managedY || obY !== 'none');
                    if (authorContainY) {
                      hasY = true;
                      containY = true;
                      canUp = true;
                      canDown = true;
                      if (allowsElasticY) hasElasticInnerVertical = true;
                    } else if (scrollableY) {
                      hasY = true;
                      if (managedY) {
                        canUp = true;
                        canDown = true;
                        hasElasticInnerVertical = true;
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
                    nextScrollers.push({ el: el, scrollY: hasY, scrollX: hasX, containY: containY, containX: containX, authorAutoY: authorAutoY, authorAutoX: authorAutoX, allowsElasticY: allowsElasticY });
                  }
                  if (canUp && canDown && canLeft && canRight) break;
                }
              }
            }
            el = parentOrShadowHost(el);
          }
          // Scroll does not cross a shadow boundary. Only listen on the
          // active chain, and let the normal capture listener handle light DOM.
          for (const rec of activeInnerScrollers) rec.el.removeEventListener('scroll', onShadowScroll);
          for (const rec of nextScrollers) {
            if (rec.el.getRootNode() !== document)
              rec.el.addEventListener('scroll', onShadowScroll, {passive:true});
          }
          activeInnerScrollers = nextScrollers;
          lastCanUp = canUp;
          lastCanDown = canDown;
          lastCanInnerLeft = canLeft;
          lastCanInnerRight = canRight;
          syncRootBlinkOverscroll(hasElasticInnerVertical && !rootScrollLatched);
        }

        let lastX = -1, lastY = -1, lastH = -1, lastVH = -1, lastS = -1, lastPinch = false;
        let pageScroller = null;
        function independentBodyScroller(el) {
          return el === document.body && el !== document.scrollingElement &&
            getComputedStyle(document.documentElement).overflowY !== 'visible' &&
            /^(auto|scroll|overlay)$/.test(getComputedStyle(el).overflowY);
        }
        function maybeAdoptPageScroller(el) {
          try {
            if (!el || el.nodeType !== 1) return;
            const se = document.scrollingElement || document.documentElement;
            if (el === se || (el === document.body && !independentBodyScroller(el))) return;
            const r = el.getBoundingClientRect();
            const vw = window.innerWidth || 1;
            const vh = window.innerHeight || 1;
            // A full-height wrapper can overflow visibly into its parent
            // without owning any scroll offset.
            if (r.top <= 2 && r.width >= vw * 0.6 && r.height >= vh * 0.6 && el.scrollHeight > el.clientHeight + 4 &&
                /^(auto|scroll|overlay)$/.test(getComputedStyle(el).overflowY)) {
              pageScroller = el;
            }
          } catch (_) {}
        }
        let lastSentCanUp = false, lastSentCanDown = false, lastSentCanLeft = false, lastSentCanRight = false;
        let lastSentViewportOverlay = false, cachedViewportOverlay = false, overlayDirty = true, activeOverlayEl = null;
        // Read scale from the same viewport that emits the scroll and resize
        // events, even if a page later replaces window.visualViewport.
        const sxVisualViewport = window.visualViewport;
        const sxModalHintRe = /(lightbox|modal|viewer|gallery|fancybox|pswp|dialog|backdrop|scrim|overlay)/i;
        function sxParseBgAlpha(bg) {
          if (!bg || bg === 'transparent' || bg === 'rgba(0, 0, 0, 0)') return 0;
          const slash = bg.match(/\/\s*([0-9.]+%?)\s*\)/);
          if (slash) {
            const v = parseFloat(slash[1]);
            return Number.isFinite(v) ? (slash[1].endsWith('%') ? v / 100 : v) : 1;
          }
          const m = bg.match(/rgba?\(([^)]+)\)/i);
          if (m) {
            const parts = m[1].trim().split(/[\s,]+/).filter(Boolean);
            if (parts.length >= 4) {
              const a = parseFloat(parts[3]);
              return Number.isFinite(a) ? a : 1;
            }
            return 1;
          }
          return bg !== 'none' ? 1 : 0;
        }
        function sxComposedParent(node) {
          if (!node) return null;
          if (node.parentElement) return node.parentElement;
          const root = node.getRootNode && node.getRootNode();
          return (root && root.host && root.host.nodeType === 1) ? root.host : null;
        }
        function sxComposedContains(container, node) {
          if (!container || !node) return false;
          let cur = node;
          let hops = 0;
          while (cur && hops++ < 64) {
            if (cur === container) return true;
            if (container.contains && container.contains(cur)) return true;
            cur = sxComposedParent(cur);
          }
          return false;
        }
        function sxIsOverlayStillOpen(el) {
          if (!el || !el.isConnected) return false;
          if (el.tagName === 'DIALOG' && !el.open) return false;
          if (el.hasAttribute('hidden') || el.getAttribute('aria-hidden') === 'true') return false;
          const cs = window.getComputedStyle ? window.getComputedStyle(el) : null;
          if (!cs || cs.display === 'none' || cs.visibility === 'hidden' || parseFloat(cs.opacity || '1') <= 0.05) return false;
          const r = el.getBoundingClientRect();
          return r.width >= 60 && r.height >= 60;
        }
        function sxCollectHitChain(x, y) {
          const out = [];
          const seen = new Set();
          function walk(root) {
            if (!root || typeof root.elementsFromPoint !== 'function') return;
            let list;
            try { list = root.elementsFromPoint(x, y); } catch (_) { return; }
            for (let i = 0; i < list.length; i++) {
              const el = list[i];
              if (!el || seen.has(el)) continue;
              seen.add(el);
              out.push(el);
              if (el.shadowRoot) walk(el.shadowRoot);
            }
          }
          walk(document);
          return out;
        }
        function sxHasContentBehindInChain(layer, chain) {
          let seenLayer = false;
          for (let i = 0; i < chain.length; i++) {
            const item = chain[i];
            if (!item || item === document.documentElement || item === document.body) continue;
            if (!seenLayer) {
              if (item === layer || sxComposedContains(layer, item) || sxComposedContains(item, layer)) {
                seenLayer = true;
              }
              continue;
            }
            if (!sxComposedContains(layer, item) && !sxComposedContains(item, layer)) {
              const ir = item.getBoundingClientRect();
              if (ir.width >= 80 && ir.height >= 40) return true;
            }
          }
          return false;
        }
        function sxHasSiblingPageContent(layer, allowGeneralSibling) {
          let cur = layer;
          let hops = 0;
          while (cur && cur !== document.body && cur !== document.documentElement && hops++ < 12) {
            const parent = cur.parentNode;
            const children = parent && parent.children;
            if (children && children.length > 1) {
              for (let i = 0; i < children.length; i++) {
                const sib = children[i];
                if (!sib || sib === cur) continue;
                const tag = sib.tagName;
                if (tag === 'SCRIPT' || tag === 'STYLE' || tag === 'LINK' || tag === 'NOSCRIPT' || tag === 'TEMPLATE') continue;
                const sr = sib.getBoundingClientRect();
                if (sr.width < 160 || sr.height < 100) continue;
                if (allowGeneralSibling) return true;
                if (sib.hasAttribute('inert') || sib.getAttribute('aria-hidden') === 'true') return true;
                const scs = window.getComputedStyle ? window.getComputedStyle(sib) : null;
                if (scs && scs.pointerEvents === 'none') return true;
              }
            }
            const next = sxComposedParent(cur);
            if (!next || next === document.body || next === document.documentElement) break;
            const nr = next.getBoundingClientRect();
            const ncs = window.getComputedStyle ? window.getComputedStyle(next) : null;
            const nextIsWrapper = (nr.width === 0 && nr.height === 0) ||
              (ncs && (ncs.display === 'contents' || ncs.position === 'fixed')) ||
              (children && children.length <= 2);
            if (!nextIsWrapper) break;
            cur = next;
          }
          return false;
        }
        function detectViewportOverlay(scale) {
          if (activeOverlayEl) {
            if (sxIsOverlayStillOpen(activeOverlayEl)) {
              cachedViewportOverlay = true;
              overlayDirty = false;
              return true;
            }
            activeOverlayEl = null;
            cachedViewportOverlay = false;
            overlayDirty = true;
          }
          if (!overlayDirty) return cachedViewportOverlay;
          overlayDirty = false;
          const vv = sxVisualViewport;
          const vw = Math.max(1, (vv && vv.width) || window.innerWidth || 1);
          const vh = Math.max(1, (vv && vv.height) || window.innerHeight || 1);
          const topChain = sxCollectHitChain(vw * 0.5, Math.min(12, vh * 0.05));
          const midChain = sxCollectHitChain(vw * 0.5, vh * 0.5);
          const sideChain = sxCollectHitChain(Math.min(120, vw * 0.2), Math.min(180, vh * 0.3));
          const seenCandidates = new Set();
          function checkHitList(chain) {
            for (let i = 0; i < chain.length; i++) {
              const hitEl = chain[i];
              if (!hitEl || hitEl.nodeType !== 1 || hitEl === document.documentElement || hitEl === document.body) continue;
              let cur = hitEl;
              let childPaints = false;
              let childModalHint = false;
              for (let hop = 0; cur && cur.nodeType === 1 && cur !== document.documentElement && cur !== document.body && hop < 16; hop++) {
                const cs = window.getComputedStyle ? window.getComputedStyle(cur) : null;
                if (!cs || cs.display === 'none' || cs.visibility === 'hidden' || parseFloat(cs.opacity || '1') <= 0.05) break;
                const r = cur.getBoundingClientRect();
                const bgA = sxParseBgAlpha(cs.backgroundColor);
                const hasBF = (cs.backdropFilter && cs.backdropFilter !== 'none') ||
                              (cs.webkitBackdropFilter && cs.webkitBackdropFilter !== 'none');
                const hasBgImg = !!(cs.backgroundImage && cs.backgroundImage !== 'none');
                const isMediaBackdrop = /^(IMG|VIDEO|CANVAS)$/.test(cur.tagName || '') &&
                                        (r.width >= vw * 0.40 || r.height >= vh * 0.40);
                if (bgA > 0.08 || hasBF || hasBgImg || isMediaBackdrop) childPaints = true;
                const ident = cur.tagName + ' ' + (cur.id || '') + ' ' + (typeof cur.className === 'string' ? cur.className : '');
                if (sxModalHintRe.test(ident)) childModalHint = true;
                if (!seenCandidates.has(cur)) {
                  const isOpenDialogEl = (cur.tagName === 'DIALOG' && cur.open);
                  let dialogBackdropTinted = false;
                  if (isOpenDialogEl && window.getComputedStyle) {
                    try {
                      const bcs = window.getComputedStyle(cur, '::backdrop');
                      if (bcs) {
                        dialogBackdropTinted = sxParseBgAlpha(bcs.backgroundColor) > 0.08 ||
                          (bcs.backdropFilter && bcs.backdropFilter !== 'none') ||
                          (bcs.webkitBackdropFilter && bcs.webkitBackdropFilter !== 'none');
                      }
                    } catch (_) {}
                  }
                  const role = String(cur.getAttribute('role') || '').toLowerCase();
                  const ariaModal = cur.getAttribute('aria-modal') === 'true';
                  const isDialog = isOpenDialogEl || role === 'dialog' || role === 'alertdialog' || ariaModal;
                  const isFixedLayer = cs.position === 'fixed' || isDialog;
                  if (isFixedLayer) {
                    seenCandidates.add(cur);
                    const coversViewport = (r.top <= 24 && r.left <= 36 && r.width >= vw * 0.72 && r.height >= vh * 0.65);
                    if ((coversViewport || (isOpenDialogEl && dialogBackdropTinted)) &&
                        (childPaints || dialogBackdropTinted || isDialog || childModalHint)) {
                      const behindInHits = sxHasContentBehindInChain(cur, topChain) ||
                                           sxHasContentBehindInChain(cur, midChain) ||
                                           sxHasContentBehindInChain(cur, sideChain);
                      const behindInDom = sxHasSiblingPageContent(cur, isDialog || childModalHint);
                      if (behindInHits || behindInDom) {
                        activeOverlayEl = cur;
                        cachedViewportOverlay = true;
                        return true;
                      }
                    }
                  }
                }
                cur = sxComposedParent(cur);
              }
            }
            return false;
          }
          if (checkHitList(topChain) || checkHitList(midChain)) return true;
          cachedViewportOverlay = false;
          return false;
        }
        let pinchEndTimer = null;
        let lastScaleChangeAt = 0;
        function finishPinch() {
          const remaining = 140 - (performance.now() - lastScaleChangeAt);
          if (remaining > 0) {
            pinchEndTimer = setTimeout(finishPinch, remaining);
            return;
          }
          pinchEndTimer = null;
          scheduleMetrics();
        }
        let cachedDocScrollH = 0, cachedDocScrollW = 0, docDimensionsDirty = true, lastBottomDimCheckAt = 0;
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
          overlayDirty = true;
          scheduleMetrics();
          const vhNow = window.innerHeight || 1;
          if (cachedDocScrollH <= vhNow + 2 && !dimGrowthTimer) {
            dimGrowthTimer = setTimeout(function() {
              dimGrowthTimer = 0;
              docDimensionsDirty = true;
              overlayDirty = true;
              scheduleMetrics();
            }, 120);
          }
        };

        function sxElementPaints(el, cs) {
          if (!el || !cs) return false;
          if (sxParseBgAlpha(cs.backgroundColor) > 0.04) return true;
          if (cs.backgroundImage && cs.backgroundImage !== 'none') return true;
          if ((cs.backdropFilter && cs.backdropFilter !== 'none') ||
              (cs.webkitBackdropFilter && cs.webkitBackdropFilter !== 'none')) return true;
          if (parseFloat(cs.borderBottomWidth || '0') > 0 && sxParseBgAlpha(cs.borderBottomColor) > 0.04) return true;
          if (parseFloat(cs.borderTopWidth || '0') > 0 && sxParseBgAlpha(cs.borderTopColor) > 0.04) return true;
          if (cs.boxShadow && cs.boxShadow !== 'none') return true;
          const tag = el.tagName || '';
          if (/^(IMG|SVG|PATH|USE|CANVAS|VIDEO|INPUT|BUTTON|SELECT|TEXTAREA|A|IFRAME|HR)$/.test(tag)) return true;
          if (tag.indexOf('-') !== -1 && !el.shadowRoot && el.childElementCount === 0) return true;
          for (let n = el.firstChild; n; n = n.nextSibling) {
            if (n.nodeType === 3 && n.nodeValue && /\S/.test(n.nodeValue)) return true;
          }
          return false;
        }
        function sxIsFixedOrPinnedHeader(el, cs, vw, vh, maxTop) {
          if (!el || !cs) return false;
          const pos = cs.position;
          if (pos !== 'fixed' && pos !== 'sticky') return false;
          if (cs.display === 'none' || cs.visibility === 'hidden' || parseFloat(cs.opacity || '1') <= 0.05) return false;
          const r = el.getBoundingClientRect();
          if (r.width < 12 || r.height < 12 || r.bottom <= 4 || r.top > maxTop) return false;
          if (r.width >= vw * 0.85 && r.height >= vh * 0.72) return false;
          if (pos === 'fixed') return true;
          const stTop = parseFloat(cs.top);
          if (!Number.isFinite(stTop) || stTop < -2 || stTop > maxTop) return false;
          if (r.top < stTop - 3 || r.top > stTop + 3) return false;
          let container = sxComposedParent(el);
          while (container && container !== document.body && container !== document.documentElement) {
            const pcs = window.getComputedStyle ? window.getComputedStyle(container) : null;
            if (pcs && pcs.display !== 'contents' && pcs.display !== 'inline') {
              const pr = container.getBoundingClientRect();
              if (pr.bottom <= r.bottom + 3 && pr.height <= r.height + 6) return false;
              break;
            }
            container = sxComposedParent(container);
          }
          return true;
        }
        function sxFixedMaskInfo(el, cache) {
          let info = cache.get(el);
          if (!info) {
            const cs = window.getComputedStyle ? window.getComputedStyle(el) : null;
            const hidden = !cs || cs.display === 'none' || cs.visibility === 'hidden' || parseFloat(cs.opacity || '1') <= 0.05;
            const pos = hidden ? null : cs.position;
            info = {cs, hidden, parent: sxComposedParent(el),
                    pinned: pos === 'fixed' || pos === 'sticky', paints: !hidden && sxElementPaints(el, cs)};
            cache.set(el, info);
          }
          return info;
        }
        function sxFindFixedRectFromNode(el, vw, vh, cache, maxTop) {
          let cur = el, hops = 0, paintEl = null;
          while (cur && cur !== document.body && cur !== document.documentElement && hops++ < 28) {
            const info = sxFixedMaskInfo(cur, cache);
            if (info.hidden) return null;
            if (info.paints) paintEl = cur;
            if (info.pinned && sxIsFixedOrPinnedHeader(cur, info.cs, vw, vh, maxTop)) {
              return paintEl ? paintEl.getBoundingClientRect() : null;
            }
            cur = info.parent;
          }
          return null;
        }
        function sxHitTestFixedRect(root, x, y, vw, vh, seen, cache, maxTop = 46) {
          if (!root || typeof root.elementsFromPoint !== 'function') return {state: 0};
          let list;
          try { list = root.elementsFromPoint(x, y); } catch (_) { return {state: 0}; }
          for (let i = 0; i < list.length; i++) {
            const el = list[i];
            if (!el || seen.has(el) || el === document.documentElement || el === document.body) continue;
            seen.add(el);
            const info = sxFixedMaskInfo(el, cache);
            if (info.hidden) continue;
            if (el.shadowRoot) {
              const sub = sxHitTestFixedRect(el.shadowRoot, x, y, vw, vh, seen, cache, maxTop);
              if (sub.state !== 0) return sub;
            }
            const fixedRect = sxFindFixedRectFromNode(el, vw, vh, cache, maxTop);
            if (fixedRect) return {state: 1, rect: fixedRect};
            if (info.paints) return {state: -1};
          }
          return {state: 0};
        }
        function detectFixedTopMask() {
          const vw = Math.max(1, window.innerWidth || 1);
          const vh = Math.max(1, window.innerHeight || 1);
          let lo = 0, hi = 0, fixedH = 0;
          if (pageScroller && pageScroller.isConnected && (pageScroller.scrollTop || 0) > 0.5 && (window.scrollY || 0) < 0.5) {
            const psr = pageScroller.getBoundingClientRect();
            if (psr.top >= 12) return [0xFFFFFFFF, 0xFFFFFFFF, Math.round(Math.min(180, psr.top))];
            if (psr.left > 4) {
              const cEnd = Math.max(0, Math.min(63, Math.floor(((psr.left - 0.5) / vw) * 64)));
              for (let c = 0; c <= cEnd; ++c) {
                if (c < 32) lo = (lo | (1 << c)) >>> 0;
                else hi = (hi | (1 << (c - 32))) >>> 0;
              }
            }
            if (psr.right < vw - 4) {
              const cStart = Math.max(0, Math.min(63, Math.floor((psr.right / vw) * 64)));
              for (let c = cStart; c <= 63; ++c) {
                if (c < 32) lo = (lo | (1 << c)) >>> 0;
                else hi = (hi | (1 << (c - 32))) >>> 0;
              }
            }
          }
          // Hit tests revisit the same ancestors. Share style and paint checks
          // only for this synchronous scan so the next one sees any DOM changes.
          const cache = new Map();
          const xs = [0.5, 0.05, 0.95, 0.16, 0.84, 0.28, 0.72, 0.39, 0.61, 0.10, 0.90, 0.22, 0.78, 0.34, 0.66];
          const ys = [6, 26];
          for (let yi = 0; yi < ys.length; yi++) {
            const y = ys[yi];
            if (y >= vh) continue;
            for (let xi = 0; xi < xs.length; xi++) {
              const xf = xs[xi];
              const col = Math.min(63, Math.floor(xf * 64));
              const already = col < 32 ? ((lo & (1 << col)) !== 0) : ((hi & (1 << (col - 32))) !== 0);
              if (already) continue;
              const res = sxHitTestFixedRect(document, xf * vw, y, vw, vh, new Set(), cache);
              if (res.state === 1 && res.rect) {
                const c0 = Math.max(0, Math.min(63, Math.floor((res.rect.left / vw) * 64)));
                const c1 = Math.max(0, Math.min(63, Math.floor(((res.rect.right - 0.5) / vw) * 64)));
                for (let c = c0; c <= c1; ++c) {
                  if (c < 32) lo = (lo | (1 << c)) >>> 0;
                  else hi = (hi | (1 << (c - 32))) >>> 0;
                }
                if (res.rect.top <= 16 && res.rect.width >= vw * 0.5 && res.rect.bottom >= 16 && res.rect.bottom <= 180) {
                  if (res.rect.bottom > fixedH) fixedH = res.rect.bottom;
                }
                if (lo === 0xFFFFFFFF && hi === 0xFFFFFFFF) {
                  // Full horizontal coverage can be just the first navigation row.
                  // Follow adjoining wide pinned rows, never the scrolling card below.
                  for (let n = 0; n < 2 && fixedH > 0 && fixedH + 4 < Math.min(vh, 180); ++n) {
                    const next = sxHitTestFixedRect(document, vw / 2, fixedH + 4, vw, vh, new Set(), cache, fixedH + 1);
                    const r = next.rect;
                    if (!r || r.width < vw * 0.5 || r.top > fixedH + 1 || r.bottom <= fixedH || r.bottom > 180) break;
                    fixedH = r.bottom;
                  }
                  return [lo, hi, Math.round(fixedH)];
                }
              }
            }
          }
          return [lo >>> 0, hi >>> 0, Math.round(fixedH)];
        }
        let lastSentFixedMaskLo = 0, lastSentFixedMaskHi = 0, lastSentFixedHeaderH = 0;
        let cachedFixedMaskLo = 0, cachedFixedMaskHi = 0, cachedFixedHeaderH = 0;
        let fixedMaskDirty = true;
        let fixedMaskForce = true;
        let lastFixedMaskScrollY = -1e9, lastFixedMaskAt = -1e9;
        let lastPinchWheelTarget = null;
        let metricsHiddenDirty = false;
        let overlayThrottleTimer = 0;
        let lastPointerOverAt = -1e9;
        let pointerOverTimer = 0;
        let pendingPointerOverTarget = null;

        function emitMetrics(isPinching, force) {
          if (document.hidden && !force) {
            metricsHiddenDirty = true;
            return;
          }
          const se = document.scrollingElement || document.documentElement || document.body;
          const vv = sxVisualViewport;
          const vvScale = (vv && vv.scale) || 1.0;
          // Use the same viewport read for pan and resize, with one trailing
          // idle timer rather than forcing layout in every resize listener.
          if (lastS > 0 && Math.abs(vvScale - lastS) > 0.001) {
            lastScaleChangeAt = performance.now();
            if (pinchEndTimer === null) pinchEndTimer = setTimeout(finishPinch, 140);
          }
          // A pinch also emits viewport scroll and synthetic wheel events. Keep one
          // continuous gesture until scale settles, even on pan-only frames.
          isPinching = isPinching || pinchEndTimer !== null;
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
          const nearBottom = !isPinching && cachedDocScrollH > 0 && y >= cachedDocScrollH - vh - 200;
          const nowDim = nearBottom ? performance.now() : 0;
          if (force || docDimensionsDirty || cachedDocScrollH <= 0 || (nearBottom && (nowDim - lastBottomDimCheckAt) >= 120)) {
            if (nearBottom) lastBottomDimCheckAt = nowDim;
            cachedDocScrollH = Math.max(vh, (se ? se.scrollHeight : 0) || (document.body ? document.body.scrollHeight : 0) || vh);
            cachedDocScrollW = Math.max(layoutW, (se ? se.scrollWidth : 0) || (document.body ? document.body.scrollWidth : 0) || layoutW);
            docDimensionsDirty = false;
          }
          const h = pageScroller && pageScroller === document.body
            ? Math.max(vh, cachedDocScrollH, vh + pageScroller.scrollHeight - pageScroller.clientHeight)
            : Math.max(vh, cachedDocScrollH);
          const docScrollWidth = Math.max(layoutW, cachedDocScrollW);
          const s = Math.round(vvScale * 1000) / 1000;
          const docMaxLeft = Math.max(0, docScrollWidth - layoutW);
          const vvOffsetLeft = (vv && vvScale > 1.001) ? Math.max(0, vv.offsetLeft || 0) : 0;
          const vvWidth = (vv && vvScale > 1.001 && vv.width) || layoutW;
          const vvMaxLeft = (vv && vvScale > 1.001) ? Math.max(0, layoutW - vvWidth) : 0;
          const canLeft = lastCanInnerLeft || docScrollLeft > 1.0 || vvOffsetLeft > 1.0;
          const canRight = lastCanInnerRight || (docScrollLeft < docMaxLeft - 1.0) || (vvScale > 1.001 && vvOffsetLeft < vvMaxLeft - 1.0);
          const consumesPinch = lastSurfaceConsumesPinch || ((performance.now() - lastCtrlWheelPreventedAt) < 8000);

          const x = docScrollLeft + vvOffsetLeft;
          if (force) { overlayDirty = true; fixedMaskForce = true; }
          if (overlayDirty) fixedMaskDirty = true;
          const viewportOverlay = detectViewportOverlay(vvScale);
          let fixedLo = cachedFixedMaskLo, fixedHi = cachedFixedMaskHi, fixedHeaderH = cachedFixedHeaderH;
          if (!isPinching && vvScale <= 1.005 && !viewportOverlay) {
            const nowMask = performance.now();
            const maskInterval = (y > 80 && !nearBottom) ? 180 : 80;
            const scrollMoved = Math.abs(y - lastFixedMaskScrollY) >= 12 && (nowMask - lastFixedMaskAt) >= maskInterval;
            const dirtyReady = fixedMaskDirty && (fixedMaskForce || (nowMask - lastFixedMaskAt) >= 180);
            if (dirtyReady || scrollMoved) {
              const fixedMask = detectFixedTopMask();
              fixedLo = cachedFixedMaskLo = fixedMask[0];
              fixedHi = cachedFixedMaskHi = fixedMask[1];
              fixedHeaderH = cachedFixedHeaderH = fixedMask[2] || 0;
              fixedMaskDirty = false;
              fixedMaskForce = false;
              lastFixedMaskScrollY = y;
              lastFixedMaskAt = nowMask;
            }
          } else {
            // Zoom pans inside the layout viewport. Only the visible part
            // of a pinned header still covers the document's leading rows.
            fixedHeaderH = !isPinching && !viewportOverlay ? Math.max(0, cachedFixedHeaderH - vvPan) : 0;
          }
          const metadataChanged =
              force ||
              Math.abs(x - lastX) >= 0.25 ||
              Math.abs(h - lastH) >= 0.5 ||
              Math.abs(vh - lastVH) >= 0.5 ||
              Math.abs(s - lastS) >= 0.0005 ||
              !!isPinching !== lastPinch ||
              lastCanUp !== lastSentCanUp ||
              lastCanDown !== lastSentCanDown ||
              canLeft !== lastSentCanLeft ||
              canRight !== lastSentCanRight ||
              consumesPinch !== lastSentConsumesPinch ||
              pinchOnImage !== lastSentPinchOnImage ||
              viewportOverlay !== lastSentViewportOverlay ||
              fixedLo !== lastSentFixedMaskLo ||
              fixedHi !== lastSentFixedMaskHi ||
              Math.abs(fixedHeaderH - lastSentFixedHeaderH) >= 0.5;
          if (!metadataChanged && Math.abs(y - lastY) < 0.25) {
            return;
          }
          const nowEmit = performance.now();
          if (nowEmit - lastMetricsEmitAt > 250) {
            midPageScrollBurst = 0;
          }
          const midPageVertical = !metadataChanged && !isPinching && vvScale <= 1.001 &&
              y > 80 && (h - vh - y) > 80;
          if (midPageVertical) {
            midPageScrollBurst++;
            if (midPageScrollBurst >= 10 && (nowEmit - lastMetricsEmitAt) < 60) {
              if (!metricsSettleTimer) {
                metricsSettleTimer = setTimeout(function() {
                  metricsSettleTimer = 0;
                  midPageScrollBurst = 0;
                  emitMetrics(false, false);
                }, 65);
              }
              return;
            }
          } else {
            midPageScrollBurst = 0;
          }
          if (metricsSettleTimer) {
            clearTimeout(metricsSettleTimer);
            metricsSettleTimer = 0;
          }
          lastMetricsEmitAt = nowEmit;
          lastX = x; lastY = y; lastH = h; lastVH = vh; lastS = s; lastPinch = !!isPinching;
          lastSentCanUp = lastCanUp; lastSentCanDown = lastCanDown;
          lastSentCanLeft = canLeft; lastSentCanRight = canRight;
          lastSentConsumesPinch = consumesPinch;
          lastSentPinchOnImage = pinchOnImage;
          lastSentViewportOverlay = viewportOverlay;
          lastSentFixedMaskLo = fixedLo; lastSentFixedMaskHi = fixedHi; lastSentFixedHeaderH = fixedHeaderH;
          reportMetrics(y, h, s, !!isPinching, vh, lastCanUp, lastCanDown, canLeft, canRight, consumesPinch, x, pinchOnImage, viewportOverlay, fixedLo, fixedHi, fixedHeaderH);
        }

        let lastMetricsEmitAt = -1e9;
        let metricsSettleTimer = 0;
        let midPageScrollBurst = 0;

        let lastCtrlWheelPreventedAt = -1e9;
        let lastSurfaceConsumesPinch = false;
        let pinchOnImage = false, lastSentPinchOnImage = false;
        let lastSentConsumesPinch = false;

        function updatePinchSurface(target) {
          let el = (target && target.nodeType === 1) ? target : null;
          pinchOnImage = !!(el && el.tagName === 'IMG' && el.complete && el.naturalWidth >= 320);
          let consumes = false;
          let hops = 0;
          while (el && hops < 12) {
            const tag = el.tagName;
            if ((tag === 'CANVAS' && !el.hasAttribute('data-truehdr') && window.getComputedStyle(el).pointerEvents !== 'none') ||
                tag === 'PDF-VIEWER' ||
                (tag === 'EMBED' && (el.type || '').indexOf('pdf') !== -1)) {
              const r = el.getBoundingClientRect();
              if (r.width >= 200 && r.height >= 160) { consumes = true; break; }
            }
            el = parentOrShadowHost(el);
            hops++;
          }
          lastSurfaceConsumesPinch = consumes;
        }

        let metricsRafPending = false;
        function scheduleMetrics() {
          if (document.hidden) { metricsHiddenDirty = true; return; }
          if (metricsRafPending) return;
          metricsRafPending = true;
          requestAnimationFrame(function() {
            metricsRafPending = false;
            emitMetrics(false, false);
          });
        }
        document.addEventListener('visibilitychange', function() {
          if (!document.hidden && metricsHiddenDirty) {
            metricsHiddenDirty = false;
            overlayDirty = true;
            fixedMaskForce = true;
            scheduleMetrics();
          }
        }, { passive: true });

        let lastOverscrollTarget = null;
        let innerOverscrollSettleTimer = 0;
        let rootScrollLatched = false;
        const rootAllowInnerElasticity = false;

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

        function onShadowScroll() {
          rootScrollLatched = false;
          refreshCachedInnerScrollState();
          scheduleInnerOverscrollSettle();
          scheduleMetrics();
        }

        function onProbePoint(x, y) {
          pendingPointerOverTarget = null;
          rootScrollLatched = false;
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
          if (document.hidden || (sxTopInset.isScrolling() && !rootAllowInnerElasticity)) return;
          rootScrollLatched = false;
          lastPtrX = e.clientX;
          lastPtrY = e.clientY;
          const t = deepEventTarget(e);
          if (t === lastOverscrollTarget) { pendingPointerOverTarget = null; return; }
          const now = performance.now();
          if (now - lastPointerOverAt >= 45) {
            pendingPointerOverTarget = null;
            lastPointerOverAt = now;
            lastOverscrollTarget = t;
            syncInnerScrollerOverscroll(t);
            computeInnerScrollState(t, false);
            updatePinchSurface(t);
            scheduleMetrics();
          } else {
            pendingPointerOverTarget = t;
            if (!pointerOverTimer) {
              pointerOverTimer = setTimeout(function() {
                pointerOverTimer = 0;
                const next = pendingPointerOverTarget;
                pendingPointerOverTarget = null;
                if (next && next !== lastOverscrollTarget && !document.hidden) {
                  lastPointerOverAt = performance.now();
                  lastOverscrollTarget = next;
                  syncInnerScrollerOverscroll(next);
                  computeInnerScrollState(next, false);
                  updatePinchSurface(next);
                  scheduleMetrics();
                }
              }, 45);
            }
          }
        }, { passive: true, capture: true });

        window.addEventListener('pointermove', function(e) {
          const moved = Math.abs(e.clientX - lastPtrX) > 4 || Math.abs(e.clientY - lastPtrY) > 4;
          lastPtrX = e.clientX;
          lastPtrY = e.clientY;
          if (moved) rootScrollLatched = false;
          if (sxTopInset.isScrolling() && !rootAllowInnerElasticity) return;
          const now = performance.now();
          // Never throttle when leaving an inner scroller (rootAllowInnerElasticity === true):
          // root overscroll-behavior-y must return to `none` immediately so a quick fling cannot
          // hit Chromium's compositor while root is still `auto`.
          if (rootAllowInnerElasticity || now - lastInnerCheck > 150) {
            lastInnerCheck = now;
            const t = deepEventTarget(e);
            if (t !== lastOverscrollTarget || !rootAllowInnerElasticity) {
              lastOverscrollTarget = t;
              syncInnerScrollerOverscroll(t);
              computeInnerScrollState(t, true);
              updatePinchSurface(t);
              scheduleMetrics();
            }
          }
        }, { passive: true, capture: true });

        window.addEventListener('wheel', function(e) {
          lastPtrX = e.clientX;
          lastPtrY = e.clientY;
          if (e.ctrlKey) {
            const t = deepEventTarget(e);
            if (t !== lastPinchWheelTarget) {
              lastPinchWheelTarget = t;
              updatePinchSurface(t);
            }
            scheduleMetrics();
            return;
          }
          if (lastSurfaceConsumesPinch) {
            updatePinchSurface(deepEventTarget(e));
          }
          sxTopInset.noteScroll();
          // Fast O(1) check against the cached inner scroller chain probed at gesture start (`sx.probe_point`),
          // avoiding 120 Hz Shadow-DOM elementFromPoint / getComputedStyle walks during flings.
          const innerVertical = refreshCachedInnerScrollState(true);
          // If this vertical wheel tick chains into the root document (no inner scroller can absorb it in this
          // direction), force root overscroll-behavior-y: none immediately so Chromium's compositor root overscroll
          // can never fire over AppKit's ElasticScrollEngine and clip position:fixed headers/sidebars.
          const chainsToRoot = (e.deltaY < 0 && !lastCanUp) || (e.deltaY > 0 && !lastCanDown);
          if (chainsToRoot) {
            rootScrollLatched = true;
            syncRootBlinkOverscroll(false);
          } else if (e.deltaY !== 0) {
            rootScrollLatched = false;
            syncRootBlinkOverscroll(innerVertical);
          }
          if (activeInnerScrollers.length > 0 || managedObElements.size > 0) {
            scheduleInnerOverscrollSettle();
          }
          scheduleMetrics();
        }, { passive: true, capture: true });

        window.addEventListener('wheel', function(e) {
          if (e.ctrlKey && e.defaultPrevented) {
            lastCtrlWheelPreventedAt = performance.now();
            scheduleMetrics();
          }
        }, { passive: true, capture: false });

        if (sxVisualViewport) {
          sxVisualViewport.addEventListener('scroll', scheduleMetrics, { passive: true });
          sxVisualViewport.addEventListener('resize', scheduleMetrics, { passive: true });
        }

        window.addEventListener('scroll', function(e) {
          sxTopInset.noteScroll();
          if (e.target && e.target !== document && e.target !== window && e.target.nodeType === 1) {
            rootScrollLatched = false;
            maybeAdoptPageScroller(e.target);
            let matchedRec = null;
            for (let i = 0; i < activeInnerScrollers.length; i++) {
              if (activeInnerScrollers[i].el === e.target) { matchedRec = activeInnerScrollers[i]; break; }
            }
            if (matchedRec) {
              const el = matchedRec.el;
              if (!offscreenShell && matchedRec.scrollY && matchedRec.authorAutoY) {
                const ch = el.clientHeight || 0;
                const sh = el.scrollHeight || 0;
                if (sh > ch + 2 && el.scrollTop > 0.5 && el.scrollTop + ch < sh - 0.5) {
                  setManagedObAttr(el, 'data-sx-oby', true);
                }
              }
              if (!offscreenShell && matchedRec.scrollX && matchedRec.authorAutoX) {
                const cw = el.clientWidth || 0;
                const sw = el.scrollWidth || 0;
                if (sw > cw + 2 && el.scrollLeft > 0.5 && el.scrollLeft + cw < sw - 0.5) {
                  setManagedObAttr(el, 'data-sx-obx', true);
                }
              }
              refreshCachedInnerScrollState();
              scheduleInnerOverscrollSettle();
            } else {
              // A delayed scroll from a former container must not overwrite
              // the newer probe for the content under a stationary pointer.
              const target = lastOverscrollTarget && lastOverscrollTarget.isConnected
                ? lastOverscrollTarget : e.target;
              syncInnerScrollerOverscroll(target);
              computeInnerScrollState(target, false);
              scheduleInnerOverscrollSettle();
            }
          } else {
            // The document moved under a still pointer: the cached hover target (e.g. an inner box the gesture began
            // over) is no longer what the pointer is on. Let the settle hit-test the pointer again, or it re-enables
            // root `auto` for a scroller that has scrolled away.
            lastOverscrollTarget = null;
            if (managedObElements.size > 0 || activeInnerScrollers.length > 0) {
              scheduleInnerOverscrollSettle();
            }
          }
          scheduleMetrics();
        }, { passive: true, capture: true });

        function scheduleOverlayCheck(withFollowUp) {
          overlayDirty = true;
          fixedMaskForce = true;
          if (document.hidden) { metricsHiddenDirty = true; return; }
          if (overlayThrottleTimer) { clearTimeout(overlayThrottleTimer); overlayThrottleTimer = 0; }
          scheduleMetrics();
          if (withFollowUp) {
            setTimeout(function() { overlayDirty = true; fixedMaskForce = true; scheduleMetrics(); }, 60);
            setTimeout(function() { overlayDirty = true; fixedMaskForce = true; scheduleMetrics(); }, 200);
          }
        }
        window.addEventListener('click', function() { scheduleOverlayCheck(true); }, { passive: true, capture: true });
        window.addEventListener('pointerup', function() { scheduleOverlayCheck(true); }, { passive: true, capture: true });
        window.addEventListener('keydown', function() { scheduleOverlayCheck(true); }, { passive: true, capture: true });
        window.addEventListener('popstate', function() { scheduleOverlayCheck(true); }, { passive: true });
        window.addEventListener('hashchange', function() { scheduleOverlayCheck(true); }, { passive: true });
        window.addEventListener('transitionend', function() { scheduleOverlayCheck(false); }, { passive: true, capture: true });
        window.addEventListener('animationend', function() { scheduleOverlayCheck(false); }, { passive: true, capture: true });
        if (typeof MutationObserver === 'function') {
          const attachOverlayMO = function() {
            try {
              if (!document.documentElement) return;
              const mo = new MutationObserver(function(mutations) {
                overlayDirty = true;
                if (document.hidden) { metricsHiddenDirty = true; return; }
                let urgent = false;
                for (let i = 0; i < mutations.length; ++i) {
                  const m = mutations[i];
                  if (m.attributeName === 'open' || m.attributeName === 'aria-modal' ||
                      (m.target && m.target.tagName === 'DIALOG')) {
                    urgent = true;
                    break;
                  }
                }
                if (urgent) {
                  fixedMaskForce = true;
                  if (overlayThrottleTimer) { clearTimeout(overlayThrottleTimer); overlayThrottleTimer = 0; }
                  scheduleMetrics();
                } else if (!overlayThrottleTimer) {
                  overlayThrottleTimer = setTimeout(function() {
                    overlayThrottleTimer = 0;
                    scheduleMetrics();
                  }, 180);
                }
              });
              mo.observe(document.documentElement, {
                childList: true,
                subtree: true,
                attributes: true,
                attributeFilter: ['open', 'style', 'class', 'hidden', 'aria-hidden', 'aria-modal', 'inert']
              });
            } catch (_) {}
          };
          if (document.documentElement) attachOverlayMO();
          else document.addEventListener('DOMContentLoaded', attachOverlayMO, { once: true, passive: true });
        }

        window.addEventListener('resize', function() {
          docDimensionsDirty = true;
          overlayDirty = true;
          scheduleMetrics();
          // Report again once the first frame at the new size has been produced (second rAF): the browser's
          // fullscreen transition waits for this before it shows Chromium's layer at the new size.
          requestAnimationFrame(function() {
            requestAnimationFrame(function() { emitMetrics(false, true); });
          });
        }, { passive: true });

        window.addEventListener('load', function() {
          disableRootBlinkOverscroll();
          docDimensionsDirty = true;
          overlayDirty = true;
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
          // An SPA re-renders the route it goes back to after the traversal commits (YouTube: ~0.3 s), so the old
          // route was still on screen when this reported ready, and a Back swipe uncovered it. Note what is under
          // three viewport points when the traversal starts; ready waits until at least two show new, content-sized
          // elements (or 700 ms pass). Hash-only traversals and pages that re-rendered synchronously go at once.
          let traverseProbe = null;
          function traverseProbePoints() {
            const w = innerWidth, h = innerHeight;
            return [[w * 0.5, h * 0.55], [w * 0.3, h * 0.4], [w * 0.7, h * 0.75]];
          }
          function deepElementFromPoint(x, y) {
            let root = document;
            let el = null;
            for (let depth = 0; depth < 8 && root && typeof root.elementFromPoint === 'function'; depth++) {
              const next = root.elementFromPoint(x, y);
              if (!next || next === el) break;
              el = next;
              if (el.shadowRoot && typeof el.shadowRoot.elementFromPoint === 'function') {
                root = el.shadowRoot;
              } else {
                break;
              }
            }
            return el;
          }
          function takeTraverseProbe() {
            try {
              return traverseProbePoints().map(function(p) { return deepElementFromPoint(p[0], p[1]); });
            } catch (_) {
              return null;
            }
          }
          function traverseContentChanged(before) {
            const pts = traverseProbePoints();
            const area = innerWidth * innerHeight;
            let changed = 0;
            for (let i = 0; i < pts.length; i++) {
              const el = deepElementFromPoint(pts[i][0], pts[i][1]);
              if (!el || el === before[i] || el === document.body || el === document.documentElement) continue;
              const r = el.getBoundingClientRect();
              // A blank page container in between routes covers the viewport; content does not.
              if (r.width * r.height > area * 0.6 && el.tagName !== 'IMG' && el.tagName !== 'VIDEO' && el.tagName !== 'CANVAS') continue;
              changed++;
            }
            return changed >= 2;
          }
          function finishSameDocTraverseReady() {
            const wasTraverse = pendingSameDocTraverse;
            pendingSameDocTraverse = false;
            if (!wasTraverse) return;
            const before = traverseProbe;
            traverseProbe = null;
            // Shift newly attached/restored fixed headers on the very first frame (even when scroll
            // restoration fired a scroll event), then signal readiness on the following frame after
            // Blink paints the shifted layout.
            const report = function() {
              requestAnimationFrame(function() {
                requestAnimationFrame(function() {
                  try { if (typeof sxTopInset.forgetReported === 'function') sxTopInset.forgetReported(); } catch (_) {}
                  reportedReady = false;
                  emitNavReadyOnce(true);
                });
              });
            };
            if (!before) { report(); return; }
            const startedAt = performance.now();
            const poll = function() {
              let done = performance.now() - startedAt > 700;
              try { done = done || traverseContentChanged(before); } catch (_) { done = true; }
              if (done) { report(); return; }
              requestAnimationFrame(poll);
            };
            poll();
          }
          try {
            if (window.navigation && typeof window.navigation.addEventListener === 'function') {
              window.navigation.addEventListener('navigate', function(ev) {
                if (!ev || ev.defaultPrevented) return;
                if (ev.navigationType === 'traverse') {
                  pendingSameDocTraverse = true;
                  traverseProbe = null;
                  if (!ev.hashChange) {
                    notifyTraverseOnce();
                    if (ev.canIntercept) traverseProbe = takeTraverseProbe();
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
          // Safarium covers it until this reports that a fresh frame is on screen. Coalesce concurrent calls
          // (visibilitychange + __sxNotifyTabShown) so only one sx.nav_ready IPC fires per paint cycle.
          let tabShownPending = false;
          const reportTabShownPainted = function() {
            if (document.prerendering || tabShownPending) return;
            tabShownPending = true;
            requestAnimationFrame(function() {
              requestAnimationFrame(function() {
                tabShownPending = false;
                reportedReady = false;
                emitNavReadyOnce(true);
              });
            });
          };
          try {
            Object.defineProperty(window, '__sxNotifyTabShown', {
              value: reportTabShownPainted,
              configurable: true,
              enumerable: false,
              writable: true
            });
          } catch (_) {
            window.__sxNotifyTabShown = reportTabShownPainted;
          }
          document.addEventListener('visibilitychange', function() {
            if (document.visibilityState !== 'visible' || document.prerendering) return;
            // BFCache pageshow fires right alongside visibilitychange and already schedules a double-rAF ready.
            if (performance.now() - lastBFCachePageshowAt < 250) return;
            reportTabShownPainted();
          }, { passive: true });
        }

        // 3b. Touchpad-grade Space / Shift+Space and Up/Down Arrow smooth scrolling:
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
              if (n === document.documentElement || (n === document.body && !independentBodyScroller(n))) break;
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
            if (!scroller) {
              // Grid fallback for web apps with inner scrollers before any mouse hover/click has adopted `pageScroller`.
              const probeXs = [0.35, 0.65, 0.25, 0.75, 0.5], probeYs = [0.5, 0.35, 0.65, 0.2, 0.8];
              let bestArea = 0;
              for (const py of probeYs) {
                for (const px of probeXs) {
                  const pHit = deepElementFromPoint(vw * px, vh * py);
                  const cand = pHit ? scrollerWithRoom(pHit, dir) : null;
                  if (cand) {
                    const cr = cand.getBoundingClientRect();
                    const area = Math.max(0, cr.width) * Math.max(0, cr.height);
                    if (area > bestArea) { bestArea = area; scroller = cand; }
                  }
                }
              }
            }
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
                if (el === document.documentElement) break;
                maybeAdoptPageScroller(el);
                if (pageScroller === el) break;
              }
              syncInnerScrollerOverscroll(hit);
              computeInnerScrollState(hit, false);
              docDimensionsDirty = true;
            } catch (_) {}
          }
          function canRepeatSpaceInDirection(dir, hit) {
            // Check the same chain that receives the glide. Focus can stay
            // on the body while an independent scroll box moves underneath.
            let el = hit || deepActiveElement();
            const root = document.scrollingElement || document.documentElement;
            let hops = 0;
            while (el && el !== root && el !== document.documentElement && hops++ < 48) {
              if (el === document.body && !independentBodyScroller(el)) break;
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
            const isSpace = (e.code === 'Space' || e.key === ' ');
            const isArrowUp = (e.code === 'ArrowUp' || e.key === 'ArrowUp');
            const isArrowDown = (e.code === 'ArrowDown' || e.key === 'ArrowDown');
            const isArrowY = (isArrowUp || isArrowDown) && !e.shiftKey;
            if (!isSpace && !isArrowY) return;
            if (e.metaKey || e.ctrlKey || e.altKey) return;
            if (isInteractiveOrEditable(deepActiveElement()) || isInteractiveOrEditable(e.target)) return;
            e.preventDefault();
            // The native glide lands at the centre of the view. Measure THAT scroller now: the cached inner-scroll
            // state belongs to whatever was last under the cursor, so on pages whose real scroller is an inner
            // element (web apps) Space/Arrows looked "pinned at the edge" and only bounced until the user hovered or
            // clicked the list.
            const isLine = !isSpace;
            const dir = isSpace ? (e.shiftKey ? 1 : -1) : (isArrowUp ? 1 : -1);
            let target = null;
            try { target = pickSpaceTarget(dir); } catch (_) {}
            if (target && target.fx < 0) {
              // Nothing visible reaches the scroller (fully covered): scroll it directly.
              const fallbackStep = isLine ? 56 : Math.max(40, target.el.clientHeight * 0.85);
              try { target.el.scrollBy({ top: -dir * fallbackStep, behavior: 'smooth' }); } catch (_) {}
              return;
            }
            probeSpaceScrollTarget(target && target.el);
            emitMetrics(false, true);
            if (e.repeat && !canRepeatSpaceInDirection(dir, target && target.el)) return;
            if (target) spaceScroll(dir, !!e.repeat, target.fx, target.fy, isLine);
            else spaceScroll(dir, !!e.repeat, -1, -1, isLine);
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
        int nativeTopInsetPx = 0;
        bool glassMode = false;
        bool deferMedia = false;
        bool offscreenShell = false;
        auto pit = privacy_configs_.find(browser->GetIdentifier());
        if (pit != privacy_configs_.end()) {
          topInset = pit->second.top_inset;
          nativeTopInsetPx = pit->second.native_top_inset_px;
          glassMode = pit->second.glass_mode;
          // The DevTools frontend (docked or detached) never sits under the toolbar; giving it the tab's inset
          // made installUnderToolbarInset add `html { border-top: 52px }`, a blank band above its tab row.
          if (SXStartsWithCaseInsensitive(frame->GetURL().ToString(), "devtools://")) {
            topInset = 0;
            nativeTopInsetPx = 0;
          }
          deferMedia = pit->second.defer_media;
          offscreenShell = pit->second.offscreen_shell;
        }
        args.push_back(CefV8Value::CreateInt(topInset));
        args.push_back(CefV8Value::CreateFunction("reportNavTraverse", handler));
        args.push_back(CefV8Value::CreateFunction("reportDragImageInfo", handler));
        args.push_back(CefV8Value::CreateBool(glassMode));
        args.push_back(CefV8Value::CreateBool(deferMedia));
        args.push_back(CefV8Value::CreateInt(nativeTopInsetPx));
        args.push_back(CefV8Value::CreateBool(offscreenShell));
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
      if (args && args->GetSize() >= 3 && args->GetType(2) == VTYPE_INT) {
        int bid = browser->GetIdentifier();
        auto pit = privacy_configs_.find(bid);
        if (pit != privacy_configs_.end()) {
          pit->second.native_top_inset_px = std::max(0, args->GetInt(2));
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

// -----------------------------------------------------------------------------
// Adaptive ProMotion DisplayLink pacing in Safarium Helper (GPU).
// Keeps steady video/CSS animations at 60 Hz (matching Safari) while boosting
// immediately to display max (120 Hz) during active scroll, gesture, and drag.
// Maps the browser-created SHM file with pure POSIX calls BEFORE Seatbelt init.
// -----------------------------------------------------------------------------
namespace {

struct SXAdaptiveVsyncShm {
  std::atomic<uint64_t> boostUntilNs;
};

struct SXFrameRateRange {
  float minimum;
  float maximum;
  float preferred;
};

struct SXTrackedDisplayLink {
  __weak id link = nil;
  CFRunLoopRef runLoop = nullptr;
  bool isBoosted = false;
  bool isPaused = false;
};

struct SXOrigImpEntry {
  Class cls = nullptr;
  IMP imp = nullptr;
};

static const SXAdaptiveVsyncShm* gSXVsyncShm = nullptr;
static float gSXMaxDisplayFps = 60.0f;
static bool gSXGpuEcoreEnabled = true;
static std::atomic<bool> gSXGpuMainInteractive{true};
static std::atomic<bool> gSXGpuMainQosAppliedOnce{false};
static std::atomic<uint64_t> gSXAutoBoostUntilNs{0};
static std::atomic<bool> gSXGuardArmed{false};
static std::atomic<uint64_t> gSXGuardLastWallNs{0};
static std::atomic<uint64_t> gSXGuardLastThreadNs{0};
static os_unfair_lock gSXVsyncLock = OS_UNFAIR_LOCK_INIT;
static std::vector<SXTrackedDisplayLink> gSXTrackedLinks;
static std::vector<SXOrigImpEntry> gSXOrigAddToRunLoop;
static std::vector<SXOrigImpEntry> gSXOrigSetPaused;
static std::vector<SXOrigImpEntry> gSXOrigInvalidate;
static dispatch_queue_t gSXVsyncQueue = nullptr;
static dispatch_source_t gSXVsyncDropTimer = nullptr;
static dispatch_source_t gSXSatGuardTimer = nullptr;

static bool SXArgIsGpuProcess(int argc, char* argv[]) {
  for (int i = 1; i < argc; ++i) {
    if (argv[i] && std::strcmp(argv[i], "--type=gpu-process") == 0) return true;
  }
  return false;
}

static void SXMapAdaptiveVsyncShm(int argc, char* argv[]) {
  if (!SXArgIsGpuProcess(argc, argv)) return;
  if (const char* dis = std::getenv("SAFARIUM_DISABLE_ADAPTIVE_VSYNC");
      dis && *dis && *dis != '0') {
    return;
  }
  const char* shmPath = std::getenv("SAFARIUM_VSYNC_SHM");
  if (!shmPath || !*shmPath) return;
  const int fd = open(shmPath, O_RDONLY);
  if (fd < 0) return;
  void* mem = mmap(nullptr, 64, PROT_READ, MAP_SHARED, fd, 0);
  close(fd);
  if (mem == MAP_FAILED) return;
  gSXVsyncShm = reinterpret_cast<const SXAdaptiveVsyncShm*>(mem);
}

static uint64_t SXVsyncBoostUntilNs() {
  if (!gSXVsyncShm) return 0;
  return gSXVsyncShm->boostUntilNs.load(std::memory_order_acquire);
}

static uint64_t SXEffectiveBoostUntilNs() {
  const uint64_t shmUntil = SXVsyncBoostUntilNs();
  const uint64_t autoUntil = gSXAutoBoostUntilNs.load(std::memory_order_acquire);
  return shmUntil > autoUntil ? shmUntil : autoUntil;
}

static bool SXIsAdaptiveVsyncBoosted() {
  const uint64_t until = SXVsyncBoostUntilNs();
  return until > 0 && clock_gettime_nsec_np(CLOCK_UPTIME_RAW) < until;
}

static bool SXIsGpuQosBoosted() {
  const uint64_t until = SXEffectiveBoostUntilNs();
  return until > 0 && clock_gettime_nsec_np(CLOCK_UPTIME_RAW) < until;
}

static bool SXHasActiveTrackedLink() {
  os_unfair_lock_lock(&gSXVsyncLock);
  bool active = false;
  for (const auto& entry : gSXTrackedLinks) {
    if (entry.link != nil && !entry.isPaused) {
      active = true;
      break;
    }
  }
  os_unfair_lock_unlock(&gSXVsyncLock);
  return active;
}

static void SXDisarmSatGuard() {
  if (!gSXVsyncQueue) return;
  gSXGuardArmed.store(false, std::memory_order_release);
  if (gSXSatGuardTimer) {
    dispatch_source_set_timer(gSXSatGuardTimer, DISPATCH_TIME_FOREVER, DISPATCH_TIME_FOREVER, 0);
  }
}

static void SXArmOrEvaluateDropTimer();
static void SXSetGpuMainThreadQos(bool interactive, bool force = false);

static void SXScheduleSatGuardIfNeeded() {
  if (!gSXGpuEcoreEnabled || !gSXVsyncQueue) return;
  dispatch_async(gSXVsyncQueue, ^{
    if (gSXGpuMainInteractive.load(std::memory_order_acquire) || !SXHasActiveTrackedLink()) {
      SXDisarmSatGuard();
      return;
    }
    if (gSXGuardArmed.exchange(true, std::memory_order_acq_rel)) return;
    CFRunLoopRef mainRL = CFRunLoopGetMain();
    if (!mainRL) {
      gSXGuardArmed.store(false, std::memory_order_release);
      return;
    }
    CFRunLoopPerformBlock(mainRL, kCFRunLoopCommonModes, ^{
      gSXGuardLastWallNs.store(clock_gettime_nsec_np(CLOCK_UPTIME_RAW), std::memory_order_relaxed);
      gSXGuardLastThreadNs.store(clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID), std::memory_order_relaxed);
    });
    CFRunLoopWakeUp(mainRL);
    if (!gSXSatGuardTimer) {
      gSXSatGuardTimer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, gSXVsyncQueue);
      dispatch_source_set_event_handler(gSXSatGuardTimer, ^{
        gSXGuardArmed.store(false, std::memory_order_release);
        if (gSXGpuMainInteractive.load(std::memory_order_acquire) || !SXHasActiveTrackedLink()) {
          SXDisarmSatGuard();
          return;
        }
        CFRunLoopRef rl = CFRunLoopGetMain();
        if (!rl) return;
        CFRunLoopPerformBlock(rl, kCFRunLoopCommonModes, ^{
          const uint64_t nowW = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
          const uint64_t nowT = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
          const uint64_t prevW = gSXGuardLastWallNs.exchange(nowW, std::memory_order_relaxed);
          const uint64_t prevT = gSXGuardLastThreadNs.exchange(nowT, std::memory_order_relaxed);
          if (prevW > 0 && nowW > prevW && nowT >= prevT) {
            const uint64_t dW = nowW - prevW;
            const uint64_t dT = nowT - prevT;
            if (dW >= 200000000ULL && dT < 1000000ULL) {
              if (gSXVsyncQueue) dispatch_async(gSXVsyncQueue, ^{ SXDisarmSatGuard(); });
              return;
            }
            if (dW >= 200000000ULL && (static_cast<double>(dT) / static_cast<double>(dW)) >= 0.22) {
              gSXAutoBoostUntilNs.store(nowW + 4000000000ULL, std::memory_order_release);
              SXSetGpuMainThreadQos(true);
              SXArmOrEvaluateDropTimer();
              return;
            }
          }
          SXScheduleSatGuardIfNeeded();
        });
        CFRunLoopWakeUp(rl);
      });
      dispatch_resume(gSXSatGuardTimer);
    }
    dispatch_source_set_timer(gSXSatGuardTimer,
                              dispatch_time(DISPATCH_TIME_NOW, 500000000LL),
                              DISPATCH_TIME_FOREVER, 25000000ULL);
  });
}

static void SXSetGpuMainThreadQos(bool interactive, bool force) {
  if (!gSXGpuEcoreEnabled) return;
  const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  const bool wantInteractive =
      interactive || (now < gSXAutoBoostUntilNs.load(std::memory_order_acquire));
  const bool prev = gSXGpuMainInteractive.exchange(wantInteractive, std::memory_order_acq_rel);
  const bool appliedOnce = gSXGpuMainQosAppliedOnce.exchange(true, std::memory_order_acq_rel);
  if (!force && appliedOnce && prev == wantInteractive) {
    if (!wantInteractive && SXHasActiveTrackedLink()) SXScheduleSatGuardIfNeeded();
    return;
  }
  CFRunLoopRef mainRL = CFRunLoopGetMain();
  auto apply = ^{
    pthread_set_qos_class_self_np(
        wantInteractive ? QOS_CLASS_USER_INTERACTIVE : QOS_CLASS_BACKGROUND, 0);
  };
  if (CFRunLoopGetCurrent() == mainRL) {
    apply();
  } else if (mainRL) {
    CFRunLoopPerformBlock(mainRL, kCFRunLoopCommonModes, apply);
    CFRunLoopWakeUp(mainRL);
  }
  if (wantInteractive) {
    if (gSXVsyncQueue) dispatch_async(gSXVsyncQueue, ^{ SXDisarmSatGuard(); });
  } else if (SXHasActiveTrackedLink()) {
    SXScheduleSatGuardIfNeeded();
  }
}

static IMP SXFindOrigImp(const std::vector<SXOrigImpEntry>& table, Class cls) {
  for (Class cur = cls; cur; cur = class_getSuperclass(cur)) {
    for (const auto& entry : table) {
      if (entry.cls == cur) return entry.imp;
    }
  }
  return nullptr;
}

static void SXSetRangeDirect(id link, bool boosted) {
  if (!link) return;
  SEL sel = @selector(setPreferredFrameRateRange:);
  if (![link respondsToSelector:sel]) return;
  const SXFrameRateRange range = boosted
      ? SXFrameRateRange{60.0f, gSXMaxDisplayFps, gSXMaxDisplayFps}
      : SXFrameRateRange{30.0f, 60.0f, 60.0f};
  using SetRangeFn = void (*)(id, SEL, SXFrameRateRange);
  reinterpret_cast<SetRangeFn>(objc_msgSend)(link, sel, range);
}

static void SXApplyFrameRateRangeOnLink(id link, CFRunLoopRef rl, bool boosted) {
  if (!link) return;
  if (!rl || rl == CFRunLoopGetCurrent()) {
    SXSetRangeDirect(link, boosted);
    return;
  }
  CFRetain(rl);
  __weak id weakLink = link;
  CFRunLoopPerformBlock(rl, kCFRunLoopCommonModes, ^{
    id strong = weakLink;
    if (strong) SXSetRangeDirect(strong, boosted);
  });
  CFRunLoopWakeUp(rl);
  CFRelease(rl);
}

static void SXPruneDeadLinksLocked() {
  size_t write = 0;
  for (size_t i = 0; i < gSXTrackedLinks.size(); ++i) {
    if (gSXTrackedLinks[i].link != nil) {
      if (write != i) gSXTrackedLinks[write] = gSXTrackedLinks[i];
      ++write;
    } else if (gSXTrackedLinks[i].runLoop) {
      CFRelease(gSXTrackedLinks[i].runLoop);
    }
  }
  gSXTrackedLinks.resize(write);
}

static void SXUpdateAllTrackedLinks(bool boosted) {
  struct Pending {
    __weak id link;
    CFRunLoopRef rl;
  };
  std::vector<Pending> updates;
  os_unfair_lock_lock(&gSXVsyncLock);
  SXPruneDeadLinksLocked();
  for (auto& entry : gSXTrackedLinks) {
    if (entry.isBoosted == boosted) continue;
    entry.isBoosted = boosted;
    id strong = entry.link;
    if (strong) {
      if (entry.runLoop) CFRetain(entry.runLoop);
      updates.push_back({strong, entry.runLoop});
    }
  }
  os_unfair_lock_unlock(&gSXVsyncLock);
  for (auto& u : updates) {
    id strong = u.link;
    if (strong) SXApplyFrameRateRangeOnLink(strong, u.rl, boosted);
    if (u.rl) CFRelease(u.rl);
  }
}

static void SXArmOrEvaluateDropTimer() {
  if (!gSXVsyncQueue) return;
  dispatch_async(gSXVsyncQueue, ^{
    const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    const uint64_t vsyncUntil = SXVsyncBoostUntilNs();
    const uint64_t qosUntil = SXEffectiveBoostUntilNs();
    const bool vsyncBoost = vsyncUntil > now;
    const bool qosBoost = qosUntil > now;
    SXUpdateAllTrackedLinks(vsyncBoost);
    SXSetGpuMainThreadQos(qosBoost);
    uint64_t nextDeadline = 0;
    if (vsyncBoost) nextDeadline = vsyncUntil;
    if (qosBoost && (nextDeadline == 0 || qosUntil < nextDeadline)) nextDeadline = qosUntil;
    if (nextDeadline > now) {
      const uint64_t delayNs = (nextDeadline - now) + 20000000ULL;
      if (!gSXVsyncDropTimer) {
        gSXVsyncDropTimer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, gSXVsyncQueue);
        dispatch_source_set_event_handler(gSXVsyncDropTimer, ^{
          SXArmOrEvaluateDropTimer();
        });
        dispatch_resume(gSXVsyncDropTimer);
      }
      dispatch_source_set_timer(gSXVsyncDropTimer,
                                dispatch_time(DISPATCH_TIME_NOW, static_cast<int64_t>(delayNs)),
                                DISPATCH_TIME_FOREVER, 5000000ULL);
    }
  });
}

static void SXDarwinVsyncNotifyCallback(CFNotificationCenterRef, void*, CFNotificationName,
                                        const void*, CFDictionaryRef) {
  SXArmOrEvaluateDropTimer();
}

static void SXRecordLinkAndApply(id self, CFRunLoopRef rl) {
  const bool boosted = SXIsAdaptiveVsyncBoosted();
  os_unfair_lock_lock(&gSXVsyncLock);
  SXPruneDeadLinksLocked();
  bool found = false;
  for (auto& entry : gSXTrackedLinks) {
    if (entry.link == self) {
      if (entry.runLoop != rl) {
        if (entry.runLoop) CFRelease(entry.runLoop);
        if (rl) CFRetain(rl);
        entry.runLoop = rl;
      }
      entry.isBoosted = boosted;
      found = true;
      break;
    }
  }
  if (!found) {
    SXTrackedDisplayLink entry;
    entry.link = self;
    if (rl) CFRetain(rl);
    entry.runLoop = rl;
    entry.isBoosted = boosted;
    entry.isPaused = false;
    gSXTrackedLinks.push_back(entry);
  }
  os_unfair_lock_unlock(&gSXVsyncLock);
  SXSetRangeDirect(self, boosted);
  const bool qosBoost = SXIsGpuQosBoosted();
  SXSetGpuMainThreadQos(qosBoost, !gSXGpuMainQosAppliedOnce.load(std::memory_order_acquire));
  if (boosted || qosBoost) SXArmOrEvaluateDropTimer();
}

static void SXHookAddToRunLoop(id self, SEL _cmd, NSRunLoop* runLoop, NSRunLoopMode mode) {
  IMP orig = SXFindOrigImp(gSXOrigAddToRunLoop, object_getClass(self));
  if (orig) {
    reinterpret_cast<void (*)(id, SEL, NSRunLoop*, NSRunLoopMode)>(orig)(self, _cmd, runLoop, mode);
  }
  CFRunLoopRef rl = runLoop ? [runLoop getCFRunLoop] : CFRunLoopGetCurrent();
  SXRecordLinkAndApply(self, rl);
}

static void SXHookSetPaused(id self, SEL _cmd, BOOL paused) {
  IMP orig = SXFindOrigImp(gSXOrigSetPaused, object_getClass(self));
  if (orig) {
    reinterpret_cast<void (*)(id, SEL, BOOL)>(orig)(self, _cmd, paused);
  }
  if (!paused) {
    const bool boosted = SXIsAdaptiveVsyncBoosted();
    bool needsApply = false;
    os_unfair_lock_lock(&gSXVsyncLock);
    for (auto& entry : gSXTrackedLinks) {
      if (entry.link == self) {
        entry.isPaused = false;
        if (entry.isBoosted != boosted) {
          entry.isBoosted = boosted;
          needsApply = true;
        }
        break;
      }
    }
    os_unfair_lock_unlock(&gSXVsyncLock);
    if (needsApply) SXSetRangeDirect(self, boosted);
    const bool qosBoost = SXIsGpuQosBoosted();
    SXSetGpuMainThreadQos(qosBoost);
    if (boosted || qosBoost) SXArmOrEvaluateDropTimer();
  } else {
    os_unfair_lock_lock(&gSXVsyncLock);
    for (auto& entry : gSXTrackedLinks) {
      if (entry.link == self) {
        entry.isPaused = true;
        break;
      }
    }
    os_unfair_lock_unlock(&gSXVsyncLock);
    if (!SXHasActiveTrackedLink() && gSXVsyncQueue) {
      dispatch_async(gSXVsyncQueue, ^{ SXDisarmSatGuard(); });
    }
  }
}

static void SXHookInvalidate(id self, SEL _cmd) {
  os_unfair_lock_lock(&gSXVsyncLock);
  for (size_t i = 0; i < gSXTrackedLinks.size(); ++i) {
    if (gSXTrackedLinks[i].link == self) {
      if (gSXTrackedLinks[i].runLoop) CFRelease(gSXTrackedLinks[i].runLoop);
      gSXTrackedLinks.erase(gSXTrackedLinks.begin() + static_cast<ptrdiff_t>(i));
      break;
    }
  }
  os_unfair_lock_unlock(&gSXVsyncLock);
  if (!SXHasActiveTrackedLink() && gSXVsyncQueue) {
    dispatch_async(gSXVsyncQueue, ^{ SXDisarmSatGuard(); });
  }
  IMP orig = SXFindOrigImp(gSXOrigInvalidate, object_getClass(self));
  if (orig) {
    reinterpret_cast<void (*)(id, SEL)>(orig)(self, _cmd);
  }
}

static float SXQueryMaxDisplayRefreshRate() {
  CGDirectDisplayID displays[16];
  uint32_t count = 0;
  float maxFps = 0.0f;
  if (CGGetActiveDisplayList(16, displays, &count) == kCGErrorSuccess) {
    for (uint32_t i = 0; i < count; ++i) {
      CGDisplayModeRef mode = CGDisplayCopyDisplayMode(displays[i]);
      if (!mode) continue;
      const double rate = CGDisplayModeGetRefreshRate(mode);
      CGDisplayModeRelease(mode);
      if (rate > maxFps) maxFps = static_cast<float>(rate);
    }
  }
  if (maxFps < 60.0f) maxFps = 60.0f;
  if (maxFps > 240.0f) maxFps = 240.0f;
  return maxFps;
}

static void SXInstallAdaptiveDisplayLinkHooks(int argc, char* argv[]) {
  if (!SXArgIsGpuProcess(argc, argv)) return;
  if (const char* dis = std::getenv("SAFARIUM_DISABLE_ADAPTIVE_VSYNC");
      dis && *dis && *dis != '0') {
    return;
  }
  if (const char* disEcore = std::getenv("SAFARIUM_DISABLE_GPU_ECORE");
      disEcore && *disEcore && *disEcore != '0') {
    gSXGpuEcoreEnabled = false;
  }
  const float maxFps = SXQueryMaxDisplayRefreshRate();
  if (maxFps <= 65.0f) return;
  gSXMaxDisplayFps = maxFps;

  Class caLink = NSClassFromString(@"CADisplayLink");
  Class metalLink = NSClassFromString(@"CAMetalDisplayLink");
  if (!caLink && !metalLink) return;

  gSXVsyncQueue = dispatch_queue_create("com.safarium.gpu.vsync", DISPATCH_QUEUE_SERIAL);

  SEL selAdd = @selector(addToRunLoop:forMode:);
  SEL selPaused = @selector(setPaused:);
  SEL selInvalidate = @selector(invalidate);

  unsigned int classCount = 0;
  Class* classList = objc_copyClassList(&classCount);
  if (classList) {
    for (unsigned int i = 0; i < classCount; ++i) {
      Class cls = classList[i];
      bool match = (cls == caLink || cls == metalLink);
      for (Class s = class_getSuperclass(cls); s && !match; s = class_getSuperclass(s)) {
        if (s == caLink || s == metalLink) match = true;
      }
      if (!match) continue;
      Class sup = class_getSuperclass(cls);
      auto swizzleIfOwned = [&](SEL sel, IMP repl, std::vector<SXOrigImpEntry>& table) {
        Method m = class_getInstanceMethod(cls, sel);
        if (!m) return;
        Method ms = sup ? class_getInstanceMethod(sup, sel) : nullptr;
        IMP cur = method_getImplementation(m);
        if (ms && cur == method_getImplementation(ms)) return;
        if (cur == repl) return;
        table.push_back({cls, cur});
        method_setImplementation(m, repl);
      };
      swizzleIfOwned(selAdd, reinterpret_cast<IMP>(SXHookAddToRunLoop), gSXOrigAddToRunLoop);
      swizzleIfOwned(selPaused, reinterpret_cast<IMP>(SXHookSetPaused), gSXOrigSetPaused);
      swizzleIfOwned(selInvalidate, reinterpret_cast<IMP>(SXHookInvalidate), gSXOrigInvalidate);
    }
    free(classList);
  }

  if (const char* notifyName = std::getenv("SAFARIUM_VSYNC_NOTIFY"); notifyName && *notifyName) {
    CFStringRef cfName = CFStringCreateWithCString(kCFAllocatorDefault, notifyName, kCFStringEncodingUTF8);
    if (cfName) {
      CFNotificationCenterAddObserver(
          CFNotificationCenterGetDarwinNotifyCenter(), nullptr, SXDarwinVsyncNotifyCallback,
          cfName, nullptr, CFNotificationSuspensionBehaviorDeliverImmediately);
      CFRelease(cfName);
    }
  }
}

}  // namespace

int main(int argc, char* argv[]) {
  // Parse live privacy switches synchronously (pure C++ — zero ObjC/CF/GCD calls)
  // before V8 contexts can ever initialize.
  SXInitLaunchPrivacyConfig(argc, argv);

  // Map adaptive ProMotion SHM with pure POSIX calls BEFORE Seatbelt sandbox init
  // so the mapping stays readable inside the GPU process sandbox.
  SXMapAdaptiveVsyncShm(argc, argv);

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

  // 4. Install adaptive 60/120 Hz ProMotion DisplayLink hooks in the GPU process.
  SXInstallAdaptiveDisplayLinkHooks(argc, argv);

  CefMainArgs main_args(argc, argv);
  CefRefPtr<SXHelperApp> app(new SXHelperApp());
  return CefExecuteProcess(main_args, app, nullptr);
}
