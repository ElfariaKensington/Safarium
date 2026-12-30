// SXExtensionManager.mm
// Persistent Chrome Web Store MV3 extension manager + real Chromium chrome-extension:// popup host.

#import "SXExtensionManager.h"
#include "SXExtensionDetails.hpp"
#import "SXInternal.h"

#include "include/base/cef_callback.h"
#include "include/cef_app.h"
#include "include/cef_browser.h"
#include "include/cef_client.h"
#include "include/cef_dialog_handler.h"
#include "include/cef_display_handler.h"
#include "include/cef_life_span_handler.h"
#include "include/cef_load_handler.h"
#include "include/cef_parser.h"
#include "include/cef_request_context.h"
#include "include/cef_request_handler.h"
#include "include/cef_values.h"
#include "include/cef_version.h"
#include "include/wrapper/cef_closure_task.h"
#include "include/wrapper/cef_helpers.h"

#include <fnmatch.h>
#include <unordered_set>
#import <CommonCrypto/CommonDigest.h>
#import <CommonCrypto/CommonHMAC.h>

/// Resolves a manifest-relative path inside `baseDir` and returns nil when it would escape it
/// (`..` components, absolute paths, symlinks pointing outside). Used for every manifest-controlled path.
/// Per-extension bridge credentials: key = first 16 hex chars of SHA-256(extension dir); token = HMAC-SHA256(globalToken, key).
static std::string SXHexString(const unsigned char *bytes, size_t n) {
  static const char *kHex = "0123456789abcdef";
  std::string out;
  out.reserve(n * 2);
  for (size_t i = 0; i < n; i++) { out.push_back(kHex[bytes[i] >> 4]); out.push_back(kHex[bytes[i] & 0xF]); }
  return out;
}
static std::string SXBridgeKeyForDirectory(NSString *dir) {
  NSData *d = [dir dataUsingEncoding:NSUTF8StringEncoding] ?: [NSData data];
  unsigned char h[CC_SHA256_DIGEST_LENGTH];
  CC_SHA256(d.bytes, (CC_LONG)d.length, h);
  return SXHexString(h, 8);
}
static std::string SXBridgeTokenForKey(const std::string &globalToken, const std::string &key) {
  unsigned char mac[CC_SHA256_DIGEST_LENGTH];
  CCHmac(kCCHmacAlgSHA256, globalToken.data(), globalToken.size(), key.data(), key.size(), mac);
  return SXHexString(mac, sizeof(mac));
}
static bool SXConstantTimeEquals(const std::string &a, const std::string &b) {
  if (a.size() != b.size()) return false;
  unsigned char diff = 0;
  for (size_t i = 0; i < a.size(); i++) diff |= (unsigned char)(a[i] ^ b[i]);
  return diff == 0;
}
// Only required grants apply to unsolicited page updates. Temporary activeTab
// and optional permissions stay with the engine's own permission checks.
static BOOL SXURLMatchesExtensionPattern(NSString *urlString, NSString *pattern);
static NSArray<NSString *> *SXRequiredPagePatterns(NSString *dir) {
  NSData *data = [NSData dataWithContentsOfFile:[dir stringByAppendingPathComponent:@"manifest.json"]];
  NSDictionary *m = data ? [NSJSONSerialization JSONObjectWithData:data options:0 error:nil] : nil;
  if (![m isKindOfClass:NSDictionary.class]) return @[];
  NSMutableArray *patterns = [NSMutableArray array];
  for (NSString *k in @[ @"permissions", @"host_permissions" ]) {
    if (![m[k] isKindOfClass:NSArray.class]) continue;
    for (id value in m[k]) {
      if (![value isKindOfClass:NSString.class]) continue;
      if ([k isEqual:@"permissions"] && [value isEqual:@"tabs"]) return @[ @"<all_urls>" ];
      if ([value isEqual:@"<all_urls>"] || [value containsString:@"://"]) [patterns addObject:value];
    }
  }
  return patterns;
}

static bool SXCanReportPage(NSArray<NSString *> *patterns, const std::string &url) {
  if (url.empty()) return false;
  NSString *address = @(url.c_str());
  for (NSString *pattern in patterns) {
    if (SXURLMatchesExtensionPattern(address, pattern)) return true;
  }
  return false;
}

/// Resolves a manifest-relative path inside `baseDir` and returns nil when it would escape it.
static NSString * _Nullable SXContainedPath(NSString *baseDir, NSString *rel) {
  if (![baseDir isKindOfClass:[NSString class]] || ![rel isKindOfClass:[NSString class]] || rel.length == 0) return nil;
  NSString *trimmed = [rel stringByTrimmingCharactersInSet:[NSCharacterSet characterSetWithCharactersInString:@"/"]];
  if (trimmed.length == 0) return nil;
  NSString *base = [[baseDir stringByStandardizingPath] stringByResolvingSymlinksInPath];
  NSString *cand = [[[base stringByAppendingPathComponent:trimmed] stringByStandardizingPath] stringByResolvingSymlinksInPath];
  NSString *prefix = [base hasSuffix:@"/"] ? base : [base stringByAppendingString:@"/"];
  return [cand hasPrefix:prefix] ? cand : nil;
}
#import <Foundation/Foundation.h>

#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <vector>

NSNotificationName const SXEngineRuntimeDidUpdateExtensionsNotification =
    @"SXEngineRuntimeDidUpdateExtensionsNotification";
NSNotificationName const SXExtensionPopupPreferredSizeDidChangeNotification =
    @"SXExtensionPopupPreferredSizeDidChangeNotification";
NSNotificationName const SXExtensionPopupShouldCloseNotification =
    @"SXExtensionPopupShouldCloseNotification";

#pragma mark - Chromium Extension ID & CRX3 Parsing Helpers

static NSString *SXChromiumIDFromBytes(const void *bytes, size_t len) {
  unsigned char digest[CC_SHA256_DIGEST_LENGTH];
  CC_SHA256(bytes, (CC_LONG)len, digest);
  char out[33];
  for (int i = 0; i < 16; ++i) {
    out[i * 2] = 'a' + ((digest[i] >> 4) & 0x0F);
    out[i * 2 + 1] = 'a' + (digest[i] & 0x0F);
  }
  out[32] = '\0';
  return [NSString stringWithUTF8String:out];
}

/// Chromium stores realpaths (/private/var/...), the registry may not.
static NSString *SXComparableExtensionPath(NSString *path) {
  if (![path isKindOfClass:[NSString class]] || !path.length) return @"";
  NSString *p = [path stringByStandardizingPath];
  char resolved[PATH_MAX];
  if (realpath(p.fileSystemRepresentation, resolved)) p = [NSString stringWithUTF8String:resolved] ?: p;
  for (NSString *prefix in @[ @"/private/var/", @"/private/tmp/", @"/private/etc/" ]) {
    if ([p hasPrefix:prefix]) return [p substringFromIndex:8];
  }
  return p;
}

static NSString *SXChromiumIDFromPath(NSString *path) {
  char resolved[PATH_MAX];
  const char *cpath = realpath(path.UTF8String, resolved) ? resolved : path.UTF8String;
  return SXChromiumIDFromBytes(cpath, strlen(cpath));
}

static BOOL SXReadProtobufVarint(const uint8_t *buf, size_t len, size_t *pos, uint64_t *outVal) {
  uint64_t result = 0;
  int shift = 0;
  while (*pos < len && shift < 64) {
    uint8_t b = buf[(*pos)++];
    result |= (uint64_t)(b & 0x7F) << shift;
    if ((b & 0x80) == 0) {
      *outVal = result;
      return YES;
    }
    shift += 7;
  }
  return NO;
}

/// Scans CRX3 CrxFileHeader protobuf for an AsymmetricKeyProof public_key (field 2/3 -> sub-field 1)
/// matching `expectedStoreID` (or returns the first RSA/ECDSA public_key if `expectedStoreID` is nil).
static NSData * _Nullable SXExtractCRX3PublicKey(const uint8_t *hdr,
                                                 size_t hdrLen,
                                                 NSString * _Nullable expectedStoreID) {
  NSData *firstKey = nil;
  size_t pos = 0;
  while (pos < hdrLen) {
    uint64_t tag = 0;
    if (!SXReadProtobufVarint(hdr, hdrLen, &pos, &tag)) break;
    uint32_t fieldNum = (uint32_t)(tag >> 3);
    uint32_t wireType = (uint32_t)(tag & 0x07);
    if (wireType == 2) {
      uint64_t slen = 0;
      if (!SXReadProtobufVarint(hdr, hdrLen, &pos, &slen) || pos + slen > hdrLen) break;
      const uint8_t *sub = hdr + pos;
      pos += (size_t)slen;
      // CrxFileHeader: field 2 = sha256_with_rsa, field 3 = sha256_with_ecdsa
      if (fieldNum == 2 || fieldNum == 3) {
        size_t spos = 0;
        while (spos < slen) {
          uint64_t stag = 0;
          if (!SXReadProtobufVarint(sub, (size_t)slen, &spos, &stag)) break;
          uint32_t sfield = (uint32_t)(stag >> 3);
          uint32_t swire = (uint32_t)(stag & 0x07);
          if (swire == 2) {
            uint64_t klen = 0;
            if (!SXReadProtobufVarint(sub, (size_t)slen, &spos, &klen) || spos + klen > slen) break;
            if (sfield == 1 && klen > 32) {
              NSData *pubKey = [NSData dataWithBytes:(sub + spos) length:(NSUInteger)klen];
              if (!firstKey) firstKey = pubKey;
              if (expectedStoreID.length == 32) {
                NSString *derived = SXChromiumIDFromBytes(pubKey.bytes, pubKey.length);
                if ([derived caseInsensitiveCompare:expectedStoreID] == NSOrderedSame) {
                  return pubKey;
                }
              }
            }
            spos += (size_t)klen;
          } else if (swire == 0) {
            uint64_t skip = 0;
            if (!SXReadProtobufVarint(sub, (size_t)slen, &spos, &skip)) break;
          } else {
            break;
          }
        }
      }
    } else if (wireType == 0) {
      uint64_t skip = 0;
      if (!SXReadProtobufVarint(hdr, hdrLen, &pos, &skip)) break;
    } else if (wireType == 5) {
      pos += 4;
    } else if (wireType == 1) {
      pos += 8;
    } else {
      break;
    }
  }
  return firstKey;
}

static NSData * _Nullable SXExtractZipFromCRXData(NSData *rawData,
                                                  NSString * _Nullable expectedStoreID,
                                                  NSData * _Nullable * _Nullable outPublicKey,
                                                  NSError **outError) {
  if (rawData.length < 16) {
    if (outError) {
      *outError = [NSError errorWithDomain:@"com.safarium.Extensions"
                                      code:2001
                                  userInfo:@{NSLocalizedDescriptionKey : @"CRX/ZIP payload too short"}];
    }
    return nil;
  }
  const uint8_t *b = (const uint8_t *)rawData.bytes;
  size_t len = rawData.length;

  // Already a raw ZIP?
  if (b[0] == 0x50 && b[1] == 0x4B && b[2] == 0x03 && b[3] == 0x04) {
    return rawData;
  }

  if (memcmp(b, "Cr24", 4) == 0) {
    uint32_t version = 0;
    memcpy(&version, b + 4, 4);
    if (version == 3) {
      uint32_t hdrSize = 0;
      memcpy(&hdrSize, b + 8, 4);
      size_t zipOffset = 12 + (size_t)hdrSize;
      if (zipOffset < len) {
        if (outPublicKey) {
          *outPublicKey = SXExtractCRX3PublicKey(b + 12, hdrSize, expectedStoreID);
        }
        return [rawData subdataWithRange:NSMakeRange(zipOffset, len - zipOffset)];
      }
    } else if (version == 2) {
      uint32_t pubKeyLen = 0, sigLen = 0;
      memcpy(&pubKeyLen, b + 8, 4);
      memcpy(&sigLen, b + 12, 4);
      size_t zipOffset = 16 + (size_t)pubKeyLen + (size_t)sigLen;
      if (zipOffset < len) {
        if (outPublicKey && pubKeyLen > 0) {
          *outPublicKey = [NSData dataWithBytes:(b + 16) length:pubKeyLen];
        }
        return [rawData subdataWithRange:NSMakeRange(zipOffset, len - zipOffset)];
      }
    }
  }

  // Fallback scan for PK\x03\x04 ZIP header
  const uint8_t pk[4] = {0x50, 0x4B, 0x03, 0x04};
  NSData *needle = [NSData dataWithBytes:pk length:4];
  NSRange r = [rawData rangeOfData:needle options:0 range:NSMakeRange(0, len)];
  if (r.location != NSNotFound) {
    return [rawData subdataWithRange:NSMakeRange(r.location, len - r.location)];
  }

  if (outError) {
    *outError = [NSError errorWithDomain:@"com.safarium.Extensions"
                                    code:2002
                                userInfo:@{NSLocalizedDescriptionKey : @"Unrecognized CRX/ZIP archive format"}];
  }
  return nil;
}

static BOOL SXRunUnzipTool(NSString *zipPath, NSString *destDir, NSError **outError) {
  auto runTool = ^BOOL(NSString *execPath, NSArray<NSString *> *args) {
    NSTask *task = [[NSTask alloc] init];
    task.executableURL = [NSURL fileURLWithPath:execPath];
    task.arguments = args;
    task.standardOutput = [NSFileHandle fileHandleWithNullDevice];
    task.standardError = [NSFileHandle fileHandleWithNullDevice];
    NSError *launchErr = nil;
    if (![task launchAndReturnError:&launchErr]) {
      return NO;
    }
    [task waitUntilExit];
    return task.terminationStatus == 0;
  };

  if (runTool(@"/usr/bin/ditto", @[ @"-xk", zipPath, destDir ])) {
    return YES;
  }
  // Fallback to unzip (handles CRX-stripped ZIPs with non-standard offsets or comments)
  NSFileManager *fm = [NSFileManager defaultManager];
  [fm removeItemAtPath:destDir error:nil];
  [fm createDirectoryAtPath:destDir withIntermediateDirectories:YES attributes:nil error:nil];
  if (runTool(@"/usr/bin/unzip", @[ @"-oq", zipPath, @"-d", destDir ])) {
    return YES;
  }
  if (outError) {
    *outError = [NSError errorWithDomain:@"com.safarium.Extensions"
                                    code:2004
                                userInfo:@{NSLocalizedDescriptionKey : @"Failed to unpack extension archive"}];
  }
  return NO;
}

static BOOL SXUnpackZipDataToDirectory(NSData *zipData, NSString *destDir, NSError **outError,
                                       void (^validateZip)(NSData *) = nil,
                                       void (^validateTree)(NSString *) = nil,
                                       NSData **nestedPublicKey = nil) {
  if (validateZip) validateZip(zipData);
  NSFileManager *fm = [NSFileManager defaultManager];
  NSString *tmpZip = [NSTemporaryDirectory()
      stringByAppendingPathComponent:
          [NSString stringWithFormat:@"safarium-ext-%@.zip", [[NSUUID UUID] UUIDString]]];
  if (![zipData writeToFile:tmpZip atomically:YES]) {
    if (outError) {
      *outError = [NSError errorWithDomain:@"com.safarium.Extensions"
                                      code:2003
                                  userInfo:@{NSLocalizedDescriptionKey : @"Failed to write temporary ZIP"}];
    }
    return NO;
  }

  [fm removeItemAtPath:destDir error:nil];
  [fm createDirectoryAtPath:destDir withIntermediateDirectories:YES attributes:nil error:nil];

  BOOL ok = SXRunUnzipTool(tmpZip, destDir, outError);
  [fm removeItemAtPath:tmpZip error:nil];
  if (!ok) {
    [fm removeItemAtPath:destDir error:nil];
    return NO;
  }

  if (validateTree) validateTree(destDir);

  // Unwrap up to 3 levels of nested wrapper folders or nested .zip/.crx archives
  // (e.g. a .crx that is a ZIP containing an inner extension .zip or subfolder).
  NSString *manifestPath = [destDir stringByAppendingPathComponent:@"manifest.json"];
  for (int depth = 0; depth < 3 && ![fm fileExistsAtPath:manifestPath]; ++depth) {
    NSArray<NSString *> *entries = [fm contentsOfDirectoryAtPath:destDir error:nil];
    NSMutableArray<NSString *> *realEntries = [NSMutableArray array];
    for (NSString *e in entries) {
      if (![e hasPrefix:@"."] && ![e isEqualToString:@"__MACOSX"]) {
        [realEntries addObject:e];
      }
    }
    if (realEntries.count != 1) {
      break;
    }

    NSString *onlyName = realEntries.firstObject;
    NSString *innerPath = [destDir stringByAppendingPathComponent:onlyName];
    BOOL isDir = NO;
    if (![fm fileExistsAtPath:innerPath isDirectory:&isDir]) {
      break;
    }

    if (isDir) {
      NSString *stagingDir = [NSTemporaryDirectory()
          stringByAppendingPathComponent:
              [NSString stringWithFormat:@"safarium-flatten-%@", [[NSUUID UUID] UUIDString]]];
      if (![fm moveItemAtPath:innerPath toPath:stagingDir error:nil]) {
        break;
      }
      for (NSString *sub in [fm contentsOfDirectoryAtPath:stagingDir error:nil]) {
        [fm moveItemAtPath:[stagingDir stringByAppendingPathComponent:sub]
                    toPath:[destDir stringByAppendingPathComponent:sub]
                     error:nil];
      }
      [fm removeItemAtPath:stagingDir error:nil];
      continue;
    }

    NSString *ext = onlyName.pathExtension.lowercaseString;
    if ([ext isEqualToString:@"zip"] || [ext isEqualToString:@"crx"]) {
      NSData *nestedRaw = [NSData dataWithContentsOfFile:innerPath];
      if (!nestedRaw) break;
      NSData *innerKey = nil;
      NSData *nestedZip = SXExtractZipFromCRXData(nestedRaw, nil, &innerKey, nil);
      if (nestedPublicKey && !*nestedPublicKey && innerKey) *nestedPublicKey = innerKey;
      if (nestedZip && validateZip) validateZip(nestedZip);
      if (!nestedZip) break;
      NSString *nestedTmp = [NSTemporaryDirectory()
          stringByAppendingPathComponent:
              [NSString stringWithFormat:@"safarium-nested-%@.zip", [[NSUUID UUID] UUIDString]]];
      if (![nestedZip writeToFile:nestedTmp atomically:YES]) break;

      [fm removeItemAtPath:destDir error:nil];
      [fm createDirectoryAtPath:destDir withIntermediateDirectories:YES attributes:nil error:nil];
      BOOL nestedOK = SXRunUnzipTool(nestedTmp, destDir, outError);
      [fm removeItemAtPath:nestedTmp error:nil];
      if (nestedOK && validateTree) validateTree(destDir);
      if (!nestedOK) {
        [fm removeItemAtPath:destDir error:nil];
        return NO;
      }
      continue;
    }

    break;
  }

  if (![fm fileExistsAtPath:manifestPath]) {
    [fm removeItemAtPath:destDir error:nil];
    if (outError) {
      *outError = [NSError errorWithDomain:@"com.safarium.Extensions"
                                      code:2005
                                  userInfo:@{NSLocalizedDescriptionKey : @"Extension package missing manifest.json"}];
    }
    return NO;
  }
  return YES;
}

static NSDictionary<NSString *, NSString *> * _Nullable SXCachedLocaleMessages(NSString *msgPath) {
  static NSCache<NSString *, id> *cache;
  static dispatch_once_t once;
  dispatch_once(&once, ^{ cache = [[NSCache alloc] init]; });
  NSDate *mtime = [[[NSFileManager defaultManager] attributesOfItemAtPath:msgPath error:nil] fileModificationDate];
  if (!mtime) return nil;
  NSString *key = [NSString stringWithFormat:@"%@|%f", msgPath, mtime.timeIntervalSince1970];
  id cached = [cache objectForKey:key];
  if (cached) {
    return [cached isKindOfClass:[NSDictionary class]] ? (NSDictionary<NSString *, NSString *> *)cached : nil;
  }
  NSData *data = [NSData dataWithContentsOfFile:msgPath];
  NSDictionary *dict = data ? [NSJSONSerialization JSONObjectWithData:data options:0 error:nil] : nil;
  if (![dict isKindOfClass:[NSDictionary class]]) {
    [cache setObject:[NSNull null] forKey:key];
    return nil;
  }
  NSMutableDictionary<NSString *, NSString *> *flat = [NSMutableDictionary dictionaryWithCapacity:dict.count];
  for (NSString *k in dict) {
    if (![k isKindOfClass:[NSString class]]) continue;
    NSDictionary *entry = dict[k];
    if ([entry isKindOfClass:[NSDictionary class]] &&
        [entry[@"message"] isKindOfClass:[NSString class]]) {
      flat[[k lowercaseString]] = entry[@"message"];
    }
  }
  [cache setObject:flat forKey:key];
  return flat;
}

static NSString *SXResolveLocalizedMessage(NSString *extDir,
                                           NSDictionary *manifest,
                                           NSString *rawValue) {
  if (![rawValue isKindOfClass:[NSString class]] || rawValue.length == 0) {
    return @"";
  }
  if (![rawValue hasPrefix:@"__MSG_"] || ![rawValue hasSuffix:@"__"] || rawValue.length <= 8) {
    return rawValue;
  }
  NSString *msgKey = [[rawValue substringWithRange:NSMakeRange(6, rawValue.length - 8)] lowercaseString];
  NSMutableArray<NSString *> *locales = [NSMutableArray array];
  if ([manifest[@"default_locale"] isKindOfClass:[NSString class]]) {
    [locales addObject:manifest[@"default_locale"]];
  }
  [locales addObjectsFromArray:@[ @"en", @"en_US", @"en_GB" ]];

  for (NSString *loc in locales) {
    NSString *msgPath = [[[extDir stringByAppendingPathComponent:@"_locales"]
        stringByAppendingPathComponent:loc] stringByAppendingPathComponent:@"messages.json"];
    NSDictionary<NSString *, NSString *> *flat = SXCachedLocaleMessages(msgPath);
    if (!flat) continue;
    NSString *resolved = flat[msgKey];
    if (resolved) return resolved;
  }
  return rawValue;
}

static NSDictionary * _Nullable SXReadManifestInDirectory(NSString *dir) {
  static NSCache<NSString *, id> *cache;
  static dispatch_once_t once;
  dispatch_once(&once, ^{ cache = [[NSCache alloc] init]; });
  NSString *manifestPath = [dir stringByAppendingPathComponent:@"manifest.json"];
  NSDate *mtime = [[[NSFileManager defaultManager] attributesOfItemAtPath:manifestPath error:nil] fileModificationDate];
  if (!mtime) return nil;
  NSString *key = [NSString stringWithFormat:@"%@|%f", manifestPath, mtime.timeIntervalSince1970];
  id cached = [cache objectForKey:key];
  if (cached) {
    return [cached isKindOfClass:[NSDictionary class]] ? (NSDictionary *)cached : nil;
  }
  NSData *data = [NSData dataWithContentsOfFile:manifestPath];
  NSDictionary *m = data ? [NSJSONSerialization JSONObjectWithData:data options:0 error:nil] : nil;
  if ([m isKindOfClass:[NSDictionary class]]) {
    [cache setObject:m forKey:key];
    return m;
  }
  [cache setObject:[NSNull null] forKey:key];
  return nil;
}

/// Chromium ID implied by the manifest's "key" (nil for unsigned packages, whose ID depends on their folder).
static NSString * _Nullable SXKeyDerivedIDForManifest(NSDictionary *manifest) {
  NSString *keyB64 = manifest[@"key"];
  if (![keyB64 isKindOfClass:[NSString class]] || keyB64.length == 0) return nil;
  NSData *kd = [[NSData alloc] initWithBase64EncodedString:keyB64 options:NSDataBase64DecodingIgnoreUnknownCharacters];
  return kd.length > 0 ? SXChromiumIDFromBytes(kd.bytes, kd.length) : nil;
}

static NSString *SXResolvedManifestName(NSString *dir, NSDictionary *manifest) {
  NSString *name = SXResolveLocalizedMessage(dir, manifest, manifest[@"name"]);
  return [[name stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]] lowercaseString];
}

/// Toolbar items are rebuilt on every badge update and tab switch; reuse the decoded icon (and its identity, so the
/// toolbar does not swap images) until the file changes on disk (e.g. the extension is reinstalled).
static NSImage * _Nullable SXCachedExtensionIcon(NSString *path) {
  static NSCache<NSString *, NSImage *> *cache;
  static dispatch_once_t once;
  dispatch_once(&once, ^{ cache = [[NSCache alloc] init]; });
  NSDate *mtime = [[[NSFileManager defaultManager] attributesOfItemAtPath:path error:nil] fileModificationDate];
  NSString *key = [NSString stringWithFormat:@"%@|%f", path, mtime.timeIntervalSince1970];
  NSImage *img = [cache objectForKey:key];
  if (!img) {
    img = [[NSImage alloc] initWithContentsOfFile:path];
    if (img) [cache setObject:img forKey:key];
  }
  return img;
}

static NSString * _Nullable SXPickBestIconPath(NSString *extDir, id iconSpec) {
  NSString *rel = nil;
  if ([iconSpec isKindOfClass:[NSString class]]) {
    rel = iconSpec;
  } else if ([iconSpec isKindOfClass:[NSDictionary class]]) {
    NSDictionary *dict = (NSDictionary *)iconSpec;
    NSArray<NSString *> *preferred = @[ @"128", @"96", @"64", @"48", @"32", @"24", @"19", @"16" ];
    for (NSString *sz in preferred) {
      if ([dict[sz] isKindOfClass:[NSString class]]) {
        rel = dict[sz];
        break;
      }
    }
    if (!rel) {
      for (id v in dict.allValues) {
        if ([v isKindOfClass:[NSString class]]) {
          rel = v;
          break;
        }
      }
    }
  }
  if (!rel.length) return nil;
  NSString *clean = [rel stringByTrimmingCharactersInSet:
      [NSCharacterSet characterSetWithCharactersInString:@"/"]];
  NSString *full = [extDir stringByAppendingPathComponent:clean];
  return [[NSFileManager defaultManager] fileExistsAtPath:full] ? full : nil;
}

#pragma mark - SXExtensionContextMenuItem & SXExtensionItem

@implementation SXExtensionContextMenuItem

- (instancetype)initWithItemID:(NSString *)itemID
                      parentID:(nullable NSString *)parentID
                         title:(NSString *)title
                     separator:(BOOL)separator
                       enabled:(BOOL)enabled
                       checked:(BOOL)checked
                      children:(NSArray<SXExtensionContextMenuItem *> *)children {
  return [self initWithItemID:itemID
                     parentID:parentID
                        title:title
                    separator:separator
                      enabled:enabled
                      checked:checked
                     children:children
                     contexts:nil];
}

- (instancetype)initWithItemID:(NSString *)itemID
                      parentID:(nullable NSString *)parentID
                         title:(NSString *)title
                     separator:(BOOL)separator
                       enabled:(BOOL)enabled
                       checked:(BOOL)checked
                      children:(NSArray<SXExtensionContextMenuItem *> *)children
                      contexts:(nullable NSArray<NSString *> *)contexts {
  self = [super init];
  if (self) {
    _itemID = [itemID copy] ?: @"";
    _parentID = [parentID copy];
    _title = [title copy] ?: @"";
    _separator = separator;
    _enabled = enabled;
    _checked = checked;
    _children = [children copy] ?: @[];
    _contexts = (contexts.count > 0) ? [contexts copy] : @[ @"page" ];
  }
  return self;
}

@end

static NSColor * _Nullable SXColorFromBadgeSpec(id spec) {
  if ([spec isKindOfClass:[NSArray class]]) {
    NSArray *arr = (NSArray *)spec;
    if (arr.count >= 3) {
      CGFloat r = [arr[0] doubleValue] / 255.0;
      CGFloat g = [arr[1] doubleValue] / 255.0;
      CGFloat b = [arr[2] doubleValue] / 255.0;
      CGFloat a = (arr.count >= 4) ? ([arr[3] doubleValue] / 255.0) : 1.0;
      if (a <= 0.001) return nil;
      return [NSColor colorWithSRGBRed:MAX(0, MIN(1, r))
                                 green:MAX(0, MIN(1, g))
                                  blue:MAX(0, MIN(1, b))
                                 alpha:MAX(0, MIN(1, a))];
    }
    return nil;
  }
  if (![spec isKindOfClass:[NSString class]]) return nil;
  NSString *s = [(NSString *)spec stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
  if (!s.length) return nil;
  if ([s hasPrefix:@"#"]) {
    NSString *hex = [s substringFromIndex:1];
    unsigned int val = 0;
    NSScanner *sc = [NSScanner scannerWithString:hex];
    if (![sc scanHexInt:&val]) return nil;
    if (hex.length == 3) {
      CGFloat r = ((val >> 8) & 0xF) / 15.0;
      CGFloat g = ((val >> 4) & 0xF) / 15.0;
      CGFloat b = (val & 0xF) / 15.0;
      return [NSColor colorWithSRGBRed:r green:g blue:b alpha:1.0];
    } else if (hex.length == 6) {
      CGFloat r = ((val >> 16) & 0xFF) / 255.0;
      CGFloat g = ((val >> 8) & 0xFF) / 255.0;
      CGFloat b = (val & 0xFF) / 255.0;
      return [NSColor colorWithSRGBRed:r green:g blue:b alpha:1.0];
    } else if (hex.length == 8) {
      CGFloat r = ((val >> 24) & 0xFF) / 255.0;
      CGFloat g = ((val >> 16) & 0xFF) / 255.0;
      CGFloat b = ((val >> 8) & 0xFF) / 255.0;
      CGFloat a = (val & 0xFF) / 255.0;
      return [NSColor colorWithSRGBRed:r green:g blue:b alpha:a];
    }
  } else if ([s hasPrefix:@"rgb"]) {
    NSRange open = [s rangeOfString:@"("];
    NSRange close = [s rangeOfString:@")"];
    if (open.location != NSNotFound && close.location != NSNotFound && close.location > open.location) {
      NSString *inner = [s substringWithRange:NSMakeRange(open.location + 1, close.location - open.location - 1)];
      NSArray<NSString *> *parts = [inner componentsSeparatedByString:@","];
      if (parts.count >= 3) {
        CGFloat r = [parts[0] doubleValue] / 255.0;
        CGFloat g = [parts[1] doubleValue] / 255.0;
        CGFloat b = [parts[2] doubleValue] / 255.0;
        CGFloat a = (parts.count >= 4) ? [parts[3] doubleValue] : 1.0;
        return [NSColor colorWithSRGBRed:MAX(0, MIN(1, r))
                                   green:MAX(0, MIN(1, g))
                                    blue:MAX(0, MIN(1, b))
                                   alpha:MAX(0, MIN(1, a))];
      }
    }
  }
  return nil;
}

@implementation SXExtensionItem

- (instancetype)initWithExtensionID:(NSString *)extensionID
                            storeID:(nullable NSString *)storeID
                               name:(NSString *)name
                            version:(NSString *)version
               extensionDescription:(nullable NSString *)extensionDescription
                               icon:(nullable NSImage *)icon
                          badgeText:(nullable NSString *)badgeText
                         badgeColor:(nullable NSColor *)badgeColor
                           popupURL:(nullable NSURL *)popupURL
                        installPath:(NSString *)installPath
                            enabled:(BOOL)enabled
                     allowInPrivate:(BOOL)allowInPrivate {
  self = [super init];
  if (self) {
    _extensionID = [extensionID copy] ?: @"";
    _storeID = [storeID copy];
    _name = [name copy] ?: @"Extension";
    _version = [version copy] ?: @"1.0";
    _extensionDescription = [extensionDescription copy];
    _icon = icon;
    _badgeText = [badgeText copy];
    _badgeColor = badgeColor;
    _popupURL = popupURL;
    _installPath = [installPath copy] ?: @"";
    _enabled = enabled;
    _allowInPrivate = allowInPrivate;
  }
  return self;
}

@end

#pragma mark - Extension Popup CefClient & Host View

static SXBrowserTab * _Nullable SXFindFrontmostShownTab(void);
static void SXInstallExtensionPullToRefreshGuard(void);

// Returns the tab owning the currently active standalone auth popup window (e.g. Sign in with Google/Apple),
// or nil when a normal browser window is focused ahead of any auth popup.
static SXBrowserTab * _Nullable SXFindActiveAuthPopupTab(void) {
  NSArray<SXBrowserTab *> *tabs = [[SXEngineRuntime sharedRuntime] activeTabs];
  NSMutableArray<SXBrowserTab *> *popupTabs = nil;
  for (SXBrowserTab *t in tabs) {
    NSWindow *popupWin = t.authPopupWindow;
    if (t.hasActiveAuthPopup && popupWin && popupWin.isVisible) {
      if (!popupTabs) popupTabs = [NSMutableArray array];
      [popupTabs addObject:t];
    }
  }
  if (popupTabs.count == 0) {
    return nil;
  }
  NSMutableSet<NSWindow *> *browserWindows = [NSMutableSet set];
  for (SXBrowserTab *t in tabs) {
    if (t.contentView.window) [browserWindows addObject:t.contentView.window];
  }
  auto popupTabForWindow = ^SXBrowserTab *(NSWindow *w) {
    if (!w) return (SXBrowserTab *)nil;
    for (SXBrowserTab *t in popupTabs) {
      if (t.authPopupWindow == w) return t;
    }
    return (SXBrowserTab *)nil;
  };
  NSWindow *keyWin = NSApp.keyWindow;
  if (SXBrowserTab *match = popupTabForWindow(keyWin)) return match;
  if (keyWin && [browserWindows containsObject:keyWin]) return nil;

  NSWindow *mainWin = NSApp.mainWindow;
  if (SXBrowserTab *match = popupTabForWindow(mainWin)) return match;
  if (mainWin && [browserWindows containsObject:mainWin]) return nil;

  for (NSWindow *w in NSApp.orderedWindows) {
    if (SXBrowserTab *match = popupTabForWindow(w)) return match;
    if ([browserWindows containsObject:w]) return nil;
  }
  return nil;
}

static SXBrowserTab * _Nullable SXFindActiveVisibleTab(void) {
  SXBrowserTab *frontmost = SXFindFrontmostShownTab();
  if (frontmost) {
    return frontmost;
  }
  NSArray<SXBrowserTab *> *tabs = [[SXEngineRuntime sharedRuntime] activeTabs];
  for (SXBrowserTab *t in tabs) {
    if (!t.contentView.isHidden && t.contentView.window != nil) {
      return t;
    }
  }
  for (SXBrowserTab *t in tabs) {
    if (!t.contentView.isHidden) {
      return t;
    }
  }
  return tabs.firstObject;
}

// The web tab on screen in the frontmost browser window, or nil when that window shows a native page (Start Page,
// History...). Unlike SXFindActiveVisibleTab it never falls back to a hidden tab, so toolbar badges never show
// another tab's counts.
static SXBrowserTab * _Nullable SXFindFrontmostShownTab(void) {
  SXEngineRuntime *runtime = [SXEngineRuntime sharedRuntime];
  if (runtime.hasForegroundTabHint) {
    // The shell knows which tab is in front (the outgoing web view stays visible ~0.5 s after a switch).
    return runtime.foregroundTab;
  }
  NSArray<SXBrowserTab *> *tabs = [runtime activeTabs];
  NSMutableSet<NSWindow *> *browserWindows = [NSMutableSet set];
  for (SXBrowserTab *t in tabs) {
    if (t.contentView.window) [browserWindows addObject:t.contentView.window];
  }
  NSWindow *front = nil;
  for (NSWindow *candidate in @[ NSApp.mainWindow ?: [NSNull null], NSApp.keyWindow ?: [NSNull null] ]) {
    if ([candidate isKindOfClass:[NSWindow class]] && [browserWindows containsObject:candidate]) {
      front = candidate;
      break;
    }
  }
  if (!front) {
    // In the background there is no main window: use the top-most window that hosts tabs.
    for (NSWindow *w in NSApp.orderedWindows) {
      if ([browserWindows containsObject:w]) {
        front = w;
        break;
      }
    }
  }
  for (SXBrowserTab *t in tabs) {
    if (t.contentView.window == front && front != nil && !t.contentView.isHidden) {
      return t;
    }
  }
  return nil;
}

// Described popups use the exact Safarium tab that opened them. A CEF browser's
// identifier is not necessarily a chrome.tabs ID, even when it is visibly selected.
static NSDictionary *SXDescribedJSON(NSString *json) {
  NSData *data = [json dataUsingEncoding:NSUTF8StringEncoding];
  id value = data ? [NSJSONSerialization JSONObjectWithData:data options:0 error:nil] : nil;
  return [value isKindOfClass:[NSDictionary class]] ? value : nil;
}

static NSString *SXDescribedJSONString(id value) {
  NSData *data = [NSJSONSerialization dataWithJSONObject:value options:NSJSONWritingFragmentsAllowed error:nil];
  return data ? [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding] : nil;
}

static void SXReadDescribedPage(SXBrowserTab *tab, NSString *request, void (^completion)(id)) {
  if (!tab || [tab isPrivateBrowsing]) {
    completion(NSNull.null);
    return;
  }
  [tab sendDevToolsMethod:@"Page.getFrameTree" paramsJSON:nil timeout:2 completion:^(BOOL ok, NSString *json) {
    NSString *frameID = ok ? SXDescribedJSON(json)[@"frameTree"][@"frame"][@"id"] : nil;
    if (!frameID.length) { completion(NSNull.null); return; }
    NSString *params = SXDescribedJSONString(@{@"frameId": frameID, @"worldName": @"safarium-described-extension"});
    [tab sendDevToolsMethod:@"Page.createIsolatedWorld" paramsJSON:params timeout:2 completion:^(BOOL worldOK, NSString *worldJSON) {
      NSNumber *context = worldOK ? SXDescribedJSON(worldJSON)[@"executionContextId"] : nil;
      if (!context) { completion(NSNull.null); return; }
      // Only the fixed operations below read page data. The validated plan supplies hostnames and effect names.
      NSString *expression = [@"(({hosts,effects}) => {"
          "if (!['http:', 'https:'].includes(location.protocol) || !hosts.includes(location.hostname)) return null;"
          "const data = {};"
          "if (effects.includes('openGraph')) {"
          "data.openGraph = Array.from(document.querySelectorAll('meta[property^=\"og:\"]')).slice(0,24)"
          ".map(tag => [tag.getAttribute('property').slice(0,80),tag.content.slice(0,450)]); }"
          "if (effects.includes('readingTime')) {"
          "const text = (document.querySelector('article, main') || document.body)?.innerText || '';"
          "data.minutes = Math.ceil((text.trim().match(/\\S+/g)?.length || 0)/225); }"
          "if (effects.includes('pageCitation')) {"
          "data.title = document.title.slice(0,300); data.url = location.origin + location.pathname; }"
          "return data; })(" stringByAppendingFormat:@"%@)", request];
      NSString *arguments = SXDescribedJSONString(@{
          @"contextId": context, @"expression": expression, @"returnByValue": @YES
      });
      [tab sendDevToolsMethod:@"Runtime.evaluate" paramsJSON:arguments timeout:2 completion:^(BOOL readOK, NSString *result) {
        id value = readOK ? SXDescribedJSON(result)[@"result"][@"value"] : nil;
        completion([value isKindOfClass:[NSDictionary class]] ? value : NSNull.null);
      }];
    }];
  }];
}

class SXExtensionPopupClient : public CefClient,
                               public CefLifeSpanHandler,
                               public CefDisplayHandler,
                               public CefLoadHandler,
                               public CefRequestHandler {
 public:
  SXExtensionPopupClient(NSView *hostView,
                         NSString *extensionID,
                         double initialWidth,
                         double initialHeight,
                         BOOL isPopout = NO,
                         BOOL isPrivate = NO)
      : host_view_(hostView),
        extension_id_([extensionID copy] ?: @""),
        initial_width_(std::max(240.0, initialWidth)),
        initial_height_(std::max(120.0, initialHeight)),
        is_popout_(isPopout ? true : false),
        is_private_(isPrivate ? true : false) {}

  ~SXExtensionPopupClient() override {
    HoldPendingParentView(nil);
  }

  void HoldPendingParentView(NSView *view) {
    NSView *previous = pending_parent_view_;
    pending_parent_view_ = view;
    if (previous && !NSThread.isMainThread) {
      dispatch_async(dispatch_get_main_queue(), ^{ (void)previous; });
    }
  }

  void SetDescribedPageRequest(SXBrowserTab *tab, NSString *request) {
    described_tab_ = tab;
    described_request_ = [request copy];
  }

  CefRefPtr<CefLifeSpanHandler> GetLifeSpanHandler() override { return this; }
  CefRefPtr<CefDisplayHandler> GetDisplayHandler() override { return this; }
  CefRefPtr<CefLoadHandler> GetLoadHandler() override { return this; }
  CefRefPtr<CefRequestHandler> GetRequestHandler() override { return this; }

  void PostPreferredSize(double width, double height, bool fromDomMeasurement) {
    if (is_popout_) {
      return;
    }
    double clampedW = std::max(240.0, std::min(600.0, std::ceil(width)));
    double clampedH = std::max(120.0, std::min(600.0, std::ceil(height)));
    bool firstDomReady = false;
    if (fromDomMeasurement) {
      has_painted_content_ = true;
      if (!has_notified_content_ready_) {
        has_notified_content_ready_ = true;
        firstDomReady = true;
      }
    } else if (!has_painted_content_ && clampedW < initial_width_ - 2.0) {
      // Do NOT let Blink's premature EnableAutoResize collapse a `body { width: 100% }`
      // loading-spinner document (like Bitwarden's `#loading`) down to a skinny 200-240px
      // column before Angular/JS mounts real content.
      return;
    }
    if (!firstDomReady) {
      if (std::abs(clampedW - last_width_) < 4.0 && std::abs(clampedH - last_height_) < 4.0) {
        return;
      }
      if (resize_count_ >= 10) {
        return;
      }
      if (resize_count_ >= 2 &&
          std::abs(clampedW - prev_width_) <= 4.0 &&
          std::abs(clampedH - prev_height_) <= 4.0) {
        return;
      }
      CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
      if (last_resize_time_ > 0.0 && (now - last_resize_time_) < 0.12) {
        return;
      }
      last_resize_time_ = now;
      resize_count_++;
    }
    prev_width_ = last_width_;
    prev_height_ = last_height_;
    last_width_ = clampedW;
    last_height_ = clampedH;
    NSString *extId = extension_id_;
    dispatch_async(dispatch_get_main_queue(), ^{
      [[NSNotificationCenter defaultCenter]
          postNotificationName:SXExtensionPopupPreferredSizeDidChangeNotification
                        object:[SXEngineRuntime sharedRuntime]
                      userInfo:@{
                        @"extensionID" : extId ?: @"",
                        @"width" : @(clampedW),
                        @"height" : @(clampedH),
                        @"contentReady" : @(fromDomMeasurement),
                      }];
    });
  }

  bool OnAutoResize(CefRefPtr<CefBrowser> browser, const CefSize& new_size) override {
    CEF_REQUIRE_UI_THREAD();
    if (getenv("SAFARIUM_CEF_DEBUG")) {
      fprintf(stderr, "[ExtPopup] OnAutoResize(%dx%d) painted=%d\n",
              new_size.width, new_size.height, has_painted_content_ ? 1 : 0);
      fflush(stderr);
    }
    if (new_size.width > 0 && new_size.height > 0) {
      PostPreferredSize((double)new_size.width, (double)new_size.height, false);
    }
    return true;
  }

  bool OnConsoleMessage(CefRefPtr<CefBrowser> browser,
                        cef_log_severity_t level,
                        const CefString& message,
                        const CefString& source,
                        int line) override {
    if (getenv("SAFARIUM_CEF_DEBUG")) {
      fprintf(stderr, "[ExtPopup console %d] %s (%s:%d)\n",
              (int)level, message.ToString().c_str(), source.ToString().c_str(), line);
      fflush(stderr);
    }
    return false;
  }

  bool OnProcessMessageReceived(CefRefPtr<CefBrowser> browser,
                                CefRefPtr<CefFrame> frame,
                                CefProcessId source_process,
                                CefRefPtr<CefProcessMessage> message) override {
    CEF_REQUIRE_UI_THREAD();
    if (!message) return false;
    const std::string name = message->GetName().ToString();
    if (name == "sx.ext_popup_size") {
      CefRefPtr<CefListValue> args = message->GetArgumentList();
      if (args && args->GetSize() >= 2) {
        PostPreferredSize(args->GetDouble(0), args->GetDouble(1), true);
      }
      return true;
    }
    if (name == "sx.ext_tab_reload") {
      dispatch_async(dispatch_get_main_queue(), ^{
        SXBrowserTab *activeTab = SXFindActiveVisibleTab();
        [activeTab reload];
      });
      return true;
    }
    if (name == "sx.ext_tab_create") {
      CefRefPtr<CefListValue> args = message->GetArgumentList();
      if (args && args->GetSize() >= 1) {
        std::string urlStr = args->GetString(0).ToString();
        NSString *nsUrl = [NSString stringWithUTF8String:urlStr.c_str()];
        NSURL *url = nsUrl.length > 0 ? [NSURL URLWithString:nsUrl] : nil;
        if (url) {
          BOOL reqPrivate = is_private_ ? YES : NO;
          dispatch_async(dispatch_get_main_queue(), ^{
            [[SXEngineRuntime sharedRuntime] postNewTabRequestForURL:url isPrivate:reqPrivate];
          });
        }
      }
      return true;
    }
    if (name == "sx.ext_window_create") {
      CefRefPtr<CefListValue> args = message->GetArgumentList();
      if (args && args->GetSize() >= 1) {
        std::string urlStr = args->GetString(0).ToString();
        double reqW = args->GetSize() >= 2 ? args->GetDouble(1) : 380.0;
        double reqH = args->GetSize() >= 3 ? args->GetDouble(2) : 630.0;
        double reqL = args->GetSize() >= 4 ? args->GetDouble(3) : -1.0;
        double reqT = args->GetSize() >= 5 ? args->GetDouble(4) : -1.0;
        NSString *nsUrl = [NSString stringWithUTF8String:urlStr.c_str()];
        NSURL *url = nsUrl.length > 0 ? [NSURL URLWithString:nsUrl] : nil;
        NSString *extId = extension_id_;
        BOOL reqPrivate = is_private_ ? YES : NO;
        if (url) {
          dispatch_async(dispatch_get_main_queue(), ^{
            [[NSNotificationCenter defaultCenter]
                postNotificationName:SXExtensionPopupShouldCloseNotification
                              object:[SXEngineRuntime sharedRuntime]
                            userInfo:@{@"extensionID" : extId ?: @""}];
            [[SXExtensionManager sharedManager] openPopoutWindowForExtensionID:extId ?: @""
                                                                           url:url
                                                                         width:(CGFloat)reqW
                                                                        height:(CGFloat)reqH
                                                                          left:(CGFloat)reqL
                                                                           top:(CGFloat)reqT
                                                                     isPrivate:reqPrivate];
          });
        }
      }
      return true;
    }
    if (name == "sx.ext_window_close") {
      NSView *strongHost = host_view_;
      NSString *extId = extension_id_;
      bool wasPopout = is_popout_;
      dispatch_async(dispatch_get_main_queue(), ^{
        if (wasPopout) {
          NSWindow *win = strongHost.window;
          if (win) {
            [[SXExtensionManager sharedManager] closePopoutWindow:win];
          }
        } else {
          [[NSNotificationCenter defaultCenter]
              postNotificationName:SXExtensionPopupShouldCloseNotification
                            object:[SXEngineRuntime sharedRuntime]
                          userInfo:@{@"extensionID" : extId ?: @""}];
        }
      });
      return true;
    }
    return false;
  }

  bool OnOpenURLFromTab(CefRefPtr<CefBrowser> browser,
                        CefRefPtr<CefFrame> frame,
                        const CefString& target_url,
                        WindowOpenDisposition target_disposition,
                        bool user_gesture) override {
    CEF_REQUIRE_UI_THREAD();
    if (target_disposition != CEF_WOD_CURRENT_TAB) {
      std::string urlStr = target_url.ToString();
      if (!urlStr.empty()) {
        NSString *nsUrl = [NSString stringWithUTF8String:urlStr.c_str()];
        NSURL *url = nsUrl.length > 0 ? [NSURL URLWithString:nsUrl] : nil;
        if (url) {
          BOOL reqPrivate = is_private_ ? YES : NO;
          dispatch_async(dispatch_get_main_queue(), ^{
            [[SXEngineRuntime sharedRuntime] postNewTabRequestForURL:url isPrivate:reqPrivate];
          });
        }
      }
      return true;
    }
    return false;
  }

  static NSView * _Nullable FindPopupRenderWidgetView(NSView *root) {
    if (!root) return nil;
    for (NSView *sub in root.subviews) {
      NSString *clsName = NSStringFromClass([sub class]);
      if ([clsName containsString:@"RenderWidgetHostView"]) {
        return sub;
      }
      NSView *nested = FindPopupRenderWidgetView(sub);
      if (nested) return nested;
    }
    return root.subviews.firstObject;
  }

  void FocusHostView(NSView *strongHost) {
    if (!strongHost || !strongHost.window) return;
    NSView *rwhv = FindPopupRenderWidgetView(strongHost);
    if (rwhv && strongHost.window.isKeyWindow) {
      [strongHost.window makeFirstResponder:rwhv];
    }
  }

  static void MakeLayerTreeNonOpaque(CALayer *layer) {
    if (!layer) return;
    layer.opaque = NO;
    NSString *clsName = NSStringFromClass([layer class]);
    if (![clsName containsString:@"LayerHost"]) {
      layer.backgroundColor = NSColor.clearColor.CGColor;
    }
    for (CALayer *sub in layer.sublayers) {
      MakeLayerTreeNonOpaque(sub);
    }
  }

  static void MakeViewTreeNonOpaque(NSView *view) {
    if (!view) return;
    if (view.layer) {
      MakeLayerTreeNonOpaque(view.layer);
    }
    for (NSView *sub in view.subviews) {
      MakeViewTreeNonOpaque(sub);
    }
  }

  void ApplyTransparentCanvasIfNeeded(CefRefPtr<CefBrowser> browser) {
    if (is_popout_ || !browser || !browser->GetHost()) return;
    CefRefPtr<CefDictionaryValue> color = CefDictionaryValue::Create();
    color->SetInt("r", 0);
    color->SetInt("g", 0);
    color->SetInt("b", 0);
    color->SetDouble("a", 0.0);
    CefRefPtr<CefDictionaryValue> params = CefDictionaryValue::Create();
    params->SetDictionary("color", color);
    browser->GetHost()->ExecuteDevToolsMethod(
        0, "Emulation.setDefaultBackgroundColorOverride", params);

    NSView *strongHost = host_view_;
    if (strongHost) {
      dispatch_async(dispatch_get_main_queue(), ^{
        MakeViewTreeNonOpaque(strongHost);
      });
    }
  }

  void OnAfterCreated(CefRefPtr<CefBrowser> browser) override {
    CEF_REQUIRE_UI_THREAD();
    SXInstallExtensionPullToRefreshGuard();
    NSView *retainedParent = pending_parent_view_;
    pending_parent_view_ = nil;
    (void)retainedParent;
    [[SXEngineRuntime sharedRuntime] noteBrowserCreated];
    browser_ = browser;
    NSView *strongHost = host_view_;
    if (close_requested_.load(std::memory_order_acquire) || !strongHost) {
      if (browser && browser->GetHost()) {
        NSView *cefView =
            CAST_CEF_WINDOW_HANDLE_TO_NSVIEW(browser->GetHost()->GetWindowHandle());
        if (cefView && cefView.superview) {
          [cefView removeFromSuperview];
        }
        browser->GetHost()->SetFocus(false);
        browser->GetHost()->CloseBrowser(true);
      }
      return;
    }
    if (browser && browser->GetHost()) {
      NSView *cefView =
          CAST_CEF_WINDOW_HANDLE_TO_NSVIEW(browser->GetHost()->GetWindowHandle());
      if (cefView) {
        cefView.frame = strongHost.bounds;
        cefView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
      }
      ApplyTransparentCanvasIfNeeded(browser);
      browser->GetHost()->NotifyScreenInfoChanged();
      FocusHostView(strongHost);
      browser->GetHost()->SetFocus(true);
    }
  }

  void OnLoadStart(CefRefPtr<CefBrowser> browser,
                   CefRefPtr<CefFrame> frame,
                   TransitionType transition_type) override {
    CEF_REQUIRE_UI_THREAD();
    (void)transition_type;
    if (frame && frame->IsMain()) {
      std::string u = frame->GetURL().ToString();
      if (u.rfind("chrome-error://", 0) != 0) {
        if (suppress_next_load_start_clear_) {
          suppress_next_load_start_clear_ = false;
        } else {
          has_load_error_overlay_ = false;
          SXHideNativeLoadErrorOverlay(host_view_);
        }
      }
      ApplyTransparentCanvasIfNeeded(browser);
    }
  }

  void OnLoadEnd(CefRefPtr<CefBrowser> browser,
                 CefRefPtr<CefFrame> frame,
                 int httpStatusCode) override {
    CEF_REQUIRE_UI_THREAD();
    if (!frame) return;
    std::string u = frame->GetURL().ToString();
    if (httpStatusCode == 0 || u.rfind("chrome-error://", 0) == 0) {
      SXEraseChromiumErrorPageInFrame(frame);
      if (u.rfind("chrome-error://", 0) == 0) {
        if (frame->IsMain() && !has_load_error_overlay_) {
          has_load_error_overlay_ = true;
          SXShowNativeLoadErrorOverlay(host_view_, -20, @"ERR_BLOCKED_BY_CLIENT", nil);
        }
        return;
      }
    }
    if (frame->IsMain()) {
      ApplyTransparentCanvasIfNeeded(browser);
      std::string describedURL = "chrome-extension://" + std::string(extension_id_.UTF8String) + "/popup.html";
      if (described_request_.length && u == describedURL) {
        NSString *request = described_request_;
        SXBrowserTab *tab = described_tab_;
        dispatch_async(dispatch_get_main_queue(), ^{
          SXReadDescribedPage(tab, request, ^(id result) {
            NSString *json = SXDescribedJSONString(result) ?: @"null";
            CefPostTask(TID_UI, CefCreateClosureTask(base::BindOnce(
                [](CefRefPtr<CefFrame> popup, std::string expectedURL, NSString *data) {
                  if (!popup->IsValid() || popup->GetURL().ToString() != expectedURL) return;
                  std::string event = "window.dispatchEvent(new CustomEvent('safarium-described-page',{detail:";
                  event.append(data.UTF8String).append("}));");
                  popup->ExecuteJavaScript(CefString(event), popup->GetURL(), 0);
                }, frame, describedURL, json)));
          });
        });
      }
    }
  }

  void OnLoadError(CefRefPtr<CefBrowser> browser,
                   CefRefPtr<CefFrame> frame,
                   ErrorCode errorCode,
                   const CefString& errorText,
                   const CefString& failedUrl) override {
    CEF_REQUIRE_UI_THREAD();
    (void)browser;
    if (!frame || !frame->IsMain() || errorCode == ERR_ABORTED) return;
    suppress_next_load_start_clear_ = true;
    SXEraseChromiumErrorPageInFrame(frame);
    has_load_error_overlay_ = true;
    std::string errUtf8 = errorText.ToString();
    std::string urlUtf8 = failedUrl.ToString();
    NSString *errText = [NSString stringWithUTF8String:errUtf8.c_str()] ?: @"";
    NSString *urlStr = [NSString stringWithUTF8String:urlUtf8.c_str()] ?: @"";
    NSURL *url = urlStr.length > 0 ? [NSURL URLWithString:urlStr] : nil;
    SXShowNativeLoadErrorOverlay(host_view_, (NSInteger)errorCode, errText, url);
  }

  bool OnBeforePopup(CefRefPtr<CefBrowser> browser,
                     CefRefPtr<CefFrame> frame,
                     int popup_id,
                     const CefString& target_url,
                     const CefString& target_frame_name,
                     WindowOpenDisposition target_disposition,
                     bool user_gesture,
                     const CefPopupFeatures& popupFeatures,
                     CefWindowInfo& windowInfo,
                     CefRefPtr<CefClient>& client,
                     CefBrowserSettings& settings,
                     CefRefPtr<CefDictionaryValue>& extra_info,
                     bool* no_javascript_access) override {
    CEF_REQUIRE_UI_THREAD();
    std::string urlStr = target_url.ToString();
    if (!urlStr.empty()) {
      NSString *nsUrl = [NSString stringWithUTF8String:urlStr.c_str()];
      NSURL *url = [NSURL URLWithString:nsUrl];
      if (url) {
        BOOL reqPrivate = is_private_ ? YES : NO;
        dispatch_async(dispatch_get_main_queue(), ^{
          [[SXEngineRuntime sharedRuntime] postNewTabRequestForURL:url isPrivate:reqPrivate];
        });
      }
    }
    return true;
  }

  bool DoClose(CefRefPtr<CefBrowser> browser) override {
    CEF_REQUIRE_UI_THREAD();
    bool stillAttachedToWindow = false;
    if (browser && browser->GetHost()) {
      NSView *cefView =
          CAST_CEF_WINDOW_HANDLE_TO_NSVIEW(browser->GetHost()->GetWindowHandle());
      if (cefView && cefView.superview) {
        [cefView removeFromSuperview];
      }
      stillAttachedToWindow = (cefView && cefView.window != nil);
    }
    if (is_popout_) {
      NSView *strongHost = host_view_;
      dispatch_async(dispatch_get_main_queue(), ^{
        NSWindow *win = strongHost.window;
        if (win) {
          [[SXExtensionManager sharedManager] closePopoutWindow:win];
        }
      });
    }
    // Returning false once detached lets CEF destroy the browser and invoke OnBeforeClose
    // cleanly without touching any host NSWindow.
    return stillAttachedToWindow;
  }

  void OnBeforeClose(CefRefPtr<CefBrowser> browser) override {
    CEF_REQUIRE_UI_THREAD();
    [[SXEngineRuntime sharedRuntime] noteBrowserClosed];
    browser_ = nullptr;
    host_view_ = nil;
  }

  void ClosePopupBrowser() {
    close_requested_.store(true, std::memory_order_release);
    if (!CefCurrentlyOn(TID_UI)) {
      CefRefPtr<SXExtensionPopupClient> selfRef(this);
      CefPostTask(TID_UI, CefCreateClosureTask(base::BindOnce(
                              &SXExtensionPopupClient::ClosePopupBrowser, selfRef)));
      return;
    }
    host_view_ = nil;
    if (browser_ && browser_->GetHost()) {
      NSView *cefView =
          CAST_CEF_WINDOW_HANDLE_TO_NSVIEW(browser_->GetHost()->GetWindowHandle());
      if (cefView && cefView.superview) {
        [cefView removeFromSuperview];
      }
      browser_->GetHost()->CloseBrowser(true);
    }
  }

  void NotifyWindowAttached() {
    if (!CefCurrentlyOn(TID_UI)) {
      CefRefPtr<SXExtensionPopupClient> selfRef(this);
      CefPostTask(TID_UI, CefCreateClosureTask(base::BindOnce(
                              &SXExtensionPopupClient::NotifyWindowAttached, selfRef)));
      return;
    }
    if (browser_ && browser_->GetHost()) {
      NSView *strongHost = host_view_;
      browser_->GetHost()->NotifyScreenInfoChanged();
      FocusHostView(strongHost);
      browser_->GetHost()->SetFocus(true);
    }
  }

  void NotifyBoundsChanged() {
    if (!CefCurrentlyOn(TID_UI)) {
      CefRefPtr<SXExtensionPopupClient> selfRef(this);
      CefPostTask(TID_UI, CefCreateClosureTask(base::BindOnce(
                              &SXExtensionPopupClient::NotifyBoundsChanged, selfRef)));
      return;
    }
    if (browser_ && browser_->GetHost()) {
      browser_->GetHost()->NotifyScreenInfoChanged();
    }
  }

 private:
  __weak NSView *host_view_ = nil;
  NSView *pending_parent_view_ = nil;
  std::atomic<bool> close_requested_{false};
  NSString *extension_id_ = @"";
  double initial_width_ = 380.0;
  double initial_height_ = 520.0;
  bool is_popout_ = false;
  bool is_private_ = false;
  bool has_load_error_overlay_ = false;
  bool suppress_next_load_start_clear_ = false;
  bool has_painted_content_ = false;
  bool has_notified_content_ready_ = false;
  double last_width_ = 0.0;
  double last_height_ = 0.0;
  double prev_width_ = 0.0;
  double prev_height_ = 0.0;
  CFAbsoluteTime last_resize_time_ = 0.0;
  int resize_count_ = 0;
  __weak SXBrowserTab *described_tab_ = nil;
  NSString *described_request_ = nil;
  CefRefPtr<CefBrowser> browser_;
  IMPLEMENT_REFCOUNTING(SXExtensionPopupClient);
};

#import <objc/message.h>
#import <objc/runtime.h>

static BOOL SXShouldSuppressPullToRefreshForView(NSView * _Nullable view) {
#ifdef SX_METAL_EXTENSION_HOST
  // In SafariumCPP (Metal OSR tabs), every NSView-hosted CEF browser is an extension popup,
  // private extension overlay, or extension popout window; regular web tabs use Metal PullRefreshController.
  (void)view;
  return YES;
#else
  for (NSView *cur = view; cur != nil; cur = cur.superview) {
    NSString *cls = NSStringFromClass([cur class]);
    if ([cls containsString:@"Extension"] || [cls containsString:@"DevTools"]) {
      return YES;
    }
  }
  NSWindow *win = view.window;
  if (win) {
    NSString *wcls = NSStringFromClass([win class]);
    if ([wcls containsString:@"Extension"] || [wcls containsString:@"DevTools"] ||
        [win isKindOfClass:[NSPanel class]] || win.parentWindow != nil) {
      return YES;
    }
  }
  return NO;
#endif
}

static void (*gOrigSXCEFPTR_ensure)(id, SEL, NSView *, double, BOOL) = nullptr;
static void (*gOrigSXCEFPTR_update)(id, SEL, double, BOOL, void *) = nullptr;
static void (*gOrigSXCEFPTR_ended)(id, SEL, void *) = nullptr;

static NSView * _Nullable SXCEFPTRSpinnerHostView(id overlay) {
  if (!overlay) return nil;
  Ivar iv = class_getInstanceVariable(object_getClass(overlay), "_spinnerHost");
  if (!iv) return nil;
  id val = object_getIvar(overlay, iv);
  return [val isKindOfClass:[NSView class]] ? (NSView *)val : nil;
}

static void SXCEFPTRInvalidateIfNeeded(id overlay) {
  if (!overlay) return;
  SEL invSel = @selector(invalidate);
  if ([overlay respondsToSelector:invSel]) {
    ((void (*)(id, SEL))objc_msgSend)(overlay, invSel);
  }
}

static void SXSwizzled_PTR_ensureViewAttachedTo(id self, SEL _cmd, NSView *view, double topInset, BOOL darkMode) {
  if (SXShouldSuppressPullToRefreshForView(view)) {
    SXCEFPTRInvalidateIfNeeded(self);
    return;
  }
  if (gOrigSXCEFPTR_ensure) gOrigSXCEFPTR_ensure(self, _cmd, view, topInset, darkMode);
}

static void SXSwizzled_PTR_updateOverscrollY(id self, SEL _cmd, double overscrollY, BOOL directTouch, void *rwhv) {
  if (SXShouldSuppressPullToRefreshForView(SXCEFPTRSpinnerHostView(self))) {
    SXCEFPTRInvalidateIfNeeded(self);
    return;
  }
  if (gOrigSXCEFPTR_update) gOrigSXCEFPTR_update(self, _cmd, overscrollY, directTouch, rwhv);
}

static void SXSwizzled_PTR_handleDirectTouchEndedForRwhv(id self, SEL _cmd, void *rwhv) {
  if (SXShouldSuppressPullToRefreshForView(SXCEFPTRSpinnerHostView(self))) {
    SXCEFPTRInvalidateIfNeeded(self);
    return;
  }
  if (gOrigSXCEFPTR_ended) gOrigSXCEFPTR_ended(self, _cmd, rwhv);
}

static void SXInstallExtensionPullToRefreshGuard(void) {
  static std::atomic<bool> sInstalled{false};
  if (sInstalled.load(std::memory_order_acquire)) return;
  Class cls = objc_getClass("SXCEFPullToRefreshOverlay");
  if (!cls) return;
  static std::mutex sMu;
  std::lock_guard<std::mutex> lock(sMu);
  if (sInstalled.load(std::memory_order_relaxed)) return;

  Method mEnsure = class_getInstanceMethod(cls, NSSelectorFromString(@"ensureViewAttachedTo:topInset:darkMode:"));
  if (mEnsure) {
    gOrigSXCEFPTR_ensure = (void (*)(id, SEL, NSView *, double, BOOL))method_setImplementation(
        mEnsure, (IMP)SXSwizzled_PTR_ensureViewAttachedTo);
  }
  Method mUpdate = class_getInstanceMethod(cls, NSSelectorFromString(@"updateOverscrollY:directTouch:rwhv:"));
  if (mUpdate) {
    gOrigSXCEFPTR_update = (void (*)(id, SEL, double, BOOL, void *))method_setImplementation(
        mUpdate, (IMP)SXSwizzled_PTR_updateOverscrollY);
  }
  Method mEnded = class_getInstanceMethod(cls, NSSelectorFromString(@"handleDirectTouchEndedForRwhv:"));
  if (mEnded) {
    gOrigSXCEFPTR_ended = (void (*)(id, SEL, void *))method_setImplementation(
        mEnded, (IMP)SXSwizzled_PTR_handleDirectTouchEndedForRwhv);
  }
  sInstalled.store(true, std::memory_order_release);
}

__attribute__((constructor))
static void SXExtensionPullToRefreshGuardInit(void) {
  SXInstallExtensionPullToRefreshGuard();
}

@interface SXExtensionPopupView : NSView {
 @public
  CefRefPtr<SXExtensionPopupClient> _popupClient;
}
@property (nonatomic, copy) NSString *extensionID;
@end

@implementation SXExtensionPopupView

+ (void)initialize {
  if (self == [SXExtensionPopupView class]) {
    SXInstallExtensionPullToRefreshGuard();
  }
}

- (BOOL)isFlipped {
  return NO;
}

- (void)layout {
  [super layout];
  NSRect b = self.bounds;
  for (NSView *sub in self.subviews) {
    if (!NSEqualRects(sub.frame, b)) {
      sub.frame = b;
    }
  }
}

- (void)setFrameSize:(NSSize)newSize {
  NSSize oldSize = self.frame.size;
  [super setFrameSize:newSize];
  NSRect b = NSMakeRect(0, 0, newSize.width, newSize.height);
  for (NSView *sub in self.subviews) {
    if (!NSEqualRects(sub.frame, b)) {
      sub.frame = b;
    }
  }
  if (_popupClient && !NSEqualSizes(oldSize, newSize)) {
    _popupClient->NotifyBoundsChanged();
  }
}

- (void)viewDidMoveToWindow {
  [super viewDidMoveToWindow];
  if (self.window) {
    NSRect b = self.bounds;
    for (NSView *sub in self.subviews) {
      sub.frame = b;
    }
    if (_popupClient) {
      _popupClient->NotifyWindowAttached();
    }
  }
}

- (void)closeEmbeddedBrowser {
  if (_popupClient) {
    _popupClient->ClosePopupBrowser();
    _popupClient = nullptr;
  }
}

- (void)dealloc {
  [self closeEmbeddedBrowser];
}

@end


#pragma mark - Extension page inside a private tab

/// Chromium refuses top-level navigations to a spanning-mode extension's pages inside an off-the-record
/// profile (ERR_BLOCKED_BY_CLIENT), even when the extension is allowed in private browsing. Extensions that
/// block a whole site redirect the tab to one of their own pages (uBO Lite strict blocking -> strictblock.html,
/// site blockers, ...), so in a private window the page simply vanished behind an error. This view shows that
/// extension page over the private tab in a regular-profile browser: the page talks to its extension as usual
/// (chrome.runtime works), and wherever it tries to send the user next (uBO Lite's "Proceed") is loaded in the
/// private tab instead -- the overlay itself never loads a web page.
@class SXExtensionPageOverlayView;
static void SXExtensionPageOverlayRequestedNavigation(SXExtensionPageOverlayView *view, NSString *url);
static void SXExtensionPageOverlayRequestedClose(SXExtensionPageOverlayView *view);
static void SXExtensionPageOverlayTitleChanged(SXExtensionPageOverlayView *view, NSString *title);

class SXExtensionPageOverlayClient : public CefClient,
                                     public CefDisplayHandler,
                                     public CefLifeSpanHandler,
                                     public CefLoadHandler,
                                     public CefRequestHandler {
 public:
  SXExtensionPageOverlayClient(SXExtensionPageOverlayView *view,
                               const std::string &extOrigin,
                               NSString *extensionID)
      : view_(view), ext_origin_(extOrigin), extension_id_([extensionID copy] ?: @"") {}
  ~SXExtensionPageOverlayClient() override {
    HoldPendingParentView(nil);
  }
  void HoldPendingParentView(NSView *view) {
    NSView *previous = pending_parent_view_;
    pending_parent_view_ = view;
    if (previous && !NSThread.isMainThread) {
      dispatch_async(dispatch_get_main_queue(), ^{ (void)previous; });
    }
  }
  CefRefPtr<CefDisplayHandler> GetDisplayHandler() override { return this; }
  CefRefPtr<CefLifeSpanHandler> GetLifeSpanHandler() override { return this; }
  CefRefPtr<CefLoadHandler> GetLoadHandler() override { return this; }
  CefRefPtr<CefRequestHandler> GetRequestHandler() override { return this; }

  void OnTitleChange(CefRefPtr<CefBrowser>, const CefString &title) override {
    CEF_REQUIRE_UI_THREAD();
    std::string utf8 = title.ToString();
    if (utf8.empty()) return;
    NSString *nsTitle = [NSString stringWithUTF8String:utf8.c_str()];
    SXExtensionPageOverlayView *v = view_;
    if (nsTitle.length && v) {
      dispatch_async(dispatch_get_main_queue(), ^{
        SXExtensionPageOverlayTitleChanged(v, nsTitle);
      });
    }
  }

  bool OnProcessMessageReceived(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>,
                                CefProcessId, CefRefPtr<CefProcessMessage> message) override {
    CEF_REQUIRE_UI_THREAD();
    if (!message) return false;
    const std::string name = message->GetName().ToString();
    if (name == "sx.ext_tab_create") {
      CefRefPtr<CefListValue> args = message->GetArgumentList();
      if (args && args->GetSize() >= 1) {
        std::string urlStr = args->GetString(0).ToString();
        NSString *nsUrl = [NSString stringWithUTF8String:urlStr.c_str()];
        NSURL *url = nsUrl.length > 0 ? [NSURL URLWithString:nsUrl] : nil;
        if (url) {
          dispatch_async(dispatch_get_main_queue(), ^{
            [[SXEngineRuntime sharedRuntime] postNewTabRequestForURL:url isPrivate:YES];
          });
        }
      }
      return true;
    }
    if (name == "sx.ext_window_create") {
      CefRefPtr<CefListValue> args = message->GetArgumentList();
      if (args && args->GetSize() >= 1) {
        std::string urlStr = args->GetString(0).ToString();
        double reqW = args->GetSize() >= 2 ? args->GetDouble(1) : 380.0;
        double reqH = args->GetSize() >= 3 ? args->GetDouble(2) : 630.0;
        double reqL = args->GetSize() >= 4 ? args->GetDouble(3) : -1.0;
        double reqT = args->GetSize() >= 5 ? args->GetDouble(4) : -1.0;
        NSString *nsUrl = [NSString stringWithUTF8String:urlStr.c_str()];
        NSURL *url = nsUrl.length > 0 ? [NSURL URLWithString:nsUrl] : nil;
        NSString *extId = extension_id_;
        if (url) {
          dispatch_async(dispatch_get_main_queue(), ^{
            [[SXExtensionManager sharedManager] openPopoutWindowForExtensionID:extId ?: @""
                                                                           url:url
                                                                         width:(CGFloat)reqW
                                                                        height:(CGFloat)reqH
                                                                          left:(CGFloat)reqL
                                                                           top:(CGFloat)reqT
                                                                     isPrivate:YES];
          });
        }
      }
      return true;
    }
    if (name == "sx.ext_window_close") {
      SXExtensionPageOverlayView *v = view_;
      if (v) {
        dispatch_async(dispatch_get_main_queue(), ^{
          SXExtensionPageOverlayRequestedClose(v);
        });
      }
      return true;
    }
    return false;
  }

  void Reload(bool ignoreCache) {
    if (!CefCurrentlyOn(TID_UI)) {
      CefRefPtr<SXExtensionPageOverlayClient> selfRef(this);
      CefPostTask(TID_UI, CefCreateClosureTask(base::BindOnce(&SXExtensionPageOverlayClient::Reload, selfRef, ignoreCache)));
      return;
    }
    if (!browser_) return;
    if (ignoreCache) {
      browser_->ReloadIgnoreCache();
    } else {
      browser_->Reload();
    }
  }

  void OnLoadStart(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> frame, TransitionType) override {
    CEF_REQUIRE_UI_THREAD();
    if (!frame || !frame->IsMain()) return;
    if (frame->GetURL().ToString().rfind("chrome-error://", 0) != 0) {
      if (suppress_next_load_start_clear_) {
        suppress_next_load_start_clear_ = false;
      } else {
        has_load_error_overlay_ = false;
        SXHideNativeLoadErrorOverlay((NSView *)view_);
      }
    }
  }
  void OnLoadEnd(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> frame, int httpStatusCode) override {
    CEF_REQUIRE_UI_THREAD();
    if (!frame) return;
    std::string u = frame->GetURL().ToString();
    if (httpStatusCode == 0 || u.rfind("chrome-error://", 0) == 0) {
      SXEraseChromiumErrorPageInFrame(frame);
      if (u.rfind("chrome-error://", 0) == 0 && frame->IsMain() && !has_load_error_overlay_) {
        has_load_error_overlay_ = true;
        SXShowNativeLoadErrorOverlay((NSView *)view_, -20, @"ERR_BLOCKED_BY_CLIENT", nil);
      }
    }
  }
  void OnLoadError(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> frame, ErrorCode errorCode,
                   const CefString &errorText, const CefString &failedUrl) override {
    CEF_REQUIRE_UI_THREAD();
    if (!frame || !frame->IsMain() || errorCode == ERR_ABORTED) return;
    suppress_next_load_start_clear_ = true;
    SXEraseChromiumErrorPageInFrame(frame);
    has_load_error_overlay_ = true;
    NSString *errText = [NSString stringWithUTF8String:errorText.ToString().c_str()] ?: @"";
    NSString *urlStr = [NSString stringWithUTF8String:failedUrl.ToString().c_str()] ?: @"";
    NSURL *url = urlStr.length > 0 ? [NSURL URLWithString:urlStr] : nil;
    SXShowNativeLoadErrorOverlay((NSView *)view_, (NSInteger)errorCode, errText, url);
  }

  void OnAfterCreated(CefRefPtr<CefBrowser> browser) override {
    CEF_REQUIRE_UI_THREAD();
    SXInstallExtensionPullToRefreshGuard();
    NSView *retainedParent = pending_parent_view_;
    pending_parent_view_ = nil;
    (void)retainedParent;
    browser_ = browser;
    if ((close_requested_.load(std::memory_order_acquire) || !view_) && browser && browser->GetHost()) {
      NSView *cefView = CAST_CEF_WINDOW_HANDLE_TO_NSVIEW(browser->GetHost()->GetWindowHandle());
      if (cefView && cefView.superview) [cefView removeFromSuperview];
      browser->GetHost()->CloseBrowser(true);
    }
  }
  bool DoClose(CefRefPtr<CefBrowser> browser) override {
    CEF_REQUIRE_UI_THREAD();
    if (!close_requested_) {
      // window.close() from the page (uBO Lite's "Close this window"): act on the private tab instead.
      close_requested_ = true;
      SXExtensionPageOverlayView *v = view_;
      if (v) {
        dispatch_async(dispatch_get_main_queue(), ^{
          SXExtensionPageOverlayRequestedClose(v);
        });
      }
    }
    // Same as tab browsers: detach CEF's view first so closing never sends performClose: to the host window.
    NSView *cefView = browser && browser->GetHost()
                          ? CAST_CEF_WINDOW_HANDLE_TO_NSVIEW(browser->GetHost()->GetWindowHandle())
                          : nil;
    if (cefView && cefView.superview) [cefView removeFromSuperview];
    return cefView && cefView.window != nil;
  }
  void OnBeforeClose(CefRefPtr<CefBrowser> browser) override {
    CEF_REQUIRE_UI_THREAD();
    browser_ = nullptr;
  }
  bool OnBeforePopup(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>, int, const CefString &target_url,
                     const CefString &, WindowOpenDisposition, bool, const CefPopupFeatures &, CefWindowInfo &,
                     CefRefPtr<CefClient> &, CefBrowserSettings &, CefRefPtr<CefDictionaryValue> &,
                     bool *) override {
    CEF_REQUIRE_UI_THREAD();
    Forward(target_url.ToString());
    return true;
  }
  bool OnBeforeBrowse(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> frame, CefRefPtr<CefRequest> request, bool,
                      bool) override {
    CEF_REQUIRE_UI_THREAD();
    if (!frame || !frame->IsMain() || !request) return false;
    std::string url = request->GetURL().ToString();
    if (url.rfind(ext_origin_, 0) == 0) return false;  // the extension's own pages load here
    Forward(url);
    return true;  // never load a web page in the regular profile
  }
  void Close() {
    close_requested_.store(true, std::memory_order_release);
    if (!CefCurrentlyOn(TID_UI)) {
      CefRefPtr<SXExtensionPageOverlayClient> selfRef(this);
      CefPostTask(TID_UI, CefCreateClosureTask(base::BindOnce(&SXExtensionPageOverlayClient::Close, selfRef)));
      return;
    }
    view_ = nil;
    if (browser_ && browser_->GetHost()) browser_->GetHost()->CloseBrowser(true);
  }

 private:
  void Forward(const std::string &url) {
    if (url.empty() || url.rfind("http", 0) != 0) return;
    NSString *target = [NSString stringWithUTF8String:url.c_str()];
    SXExtensionPageOverlayView *v = view_;
    if (!target || !v) return;
    dispatch_async(dispatch_get_main_queue(), ^{
      SXExtensionPageOverlayRequestedNavigation(v, target);
    });
  }
  __weak SXExtensionPageOverlayView *view_;
  NSView *pending_parent_view_ = nil;
  std::string ext_origin_;
  NSString *extension_id_;
  CefRefPtr<CefBrowser> browser_;
  std::atomic<bool> close_requested_{false};
  bool has_load_error_overlay_ = false;
  bool suppress_next_load_start_clear_ = false;
  IMPLEMENT_REFCOUNTING(SXExtensionPageOverlayClient);
};

@interface SXExtensionPageOverlayView : NSView {
 @public
  CefRefPtr<SXExtensionPageOverlayClient> _client;
}
@property (nonatomic, weak) SXBrowserTab *tab;
@property (nonatomic, copy) NSString *blockedURL;
@end

@implementation SXExtensionPageOverlayView
+ (void)initialize {
  if (self == [SXExtensionPageOverlayView class]) {
    SXInstallExtensionPullToRefreshGuard();
  }
}

- (BOOL)isFlipped {
  return NO;
}
- (void)layout {
  [super layout];
  for (NSView *sub in self.subviews) {
    if (!NSEqualRects(sub.frame, self.bounds)) sub.frame = self.bounds;
  }
}
- (void)setFrameSize:(NSSize)newSize {
  [super setFrameSize:newSize];
  NSRect b = NSMakeRect(0, 0, newSize.width, newSize.height);
  for (NSView *sub in self.subviews) {
    if (!NSEqualRects(sub.frame, b)) sub.frame = b;
  }
}
- (void)closeEmbeddedBrowser {
  if (_client) {
    _client->Close();
    _client = nullptr;
  }
}
- (void)dealloc {
  [self closeEmbeddedBrowser];
}
@end

#pragma mark - Genuine Chromium Live Extension Loader (chrome://extensions + CefDialogHandler)

/// Loads unpacked MV3 extensions & uninstalls extensions LIVE inside the running
/// Chromium 156 ExtensionSystem (genuine `chrome-extension://<id>/` origin + real MV3
/// background service worker + real `chrome.storage`), with zero browser restart and
/// zero fake scheme workarounds.
///
/// Uses a single hidden 2x2 `chrome://extensions/` admin browser and intercepts its
/// `chrome.developerPrivate.loadUnpacked()` folder dialog via `CefDialogHandler::OnFileDialog`
/// so no native macOS open panel ever appears.
class SXLiveExtensionLoader : public CefClient,
                              public CefDialogHandler,
                              public CefDisplayHandler,
                              public CefLoadHandler,
                              public CefLifeSpanHandler {
 public:
  using ResultCallback = std::function<void(bool success, const std::string& loadedId)>;

  enum class Op { kLoadUnpacked, kUninstall, kSetEnabled, kSetIncognitoAccess, kSyncIncognito, kReload, kRemoveDescribed, kDetails };

  struct Task {
    int reqId = 0;
    Op op = Op::kLoadUnpacked;
    std::string arg;
    bool boolVal = false;
    ResultCallback callback;
  };

  SXLiveExtensionLoader() = default;

  CefRefPtr<CefDialogHandler> GetDialogHandler() override { return this; }
  CefRefPtr<CefDisplayHandler> GetDisplayHandler() override { return this; }
  CefRefPtr<CefLoadHandler> GetLoadHandler() override { return this; }
  CefRefPtr<CefLifeSpanHandler> GetLifeSpanHandler() override { return this; }

  void LoadUnpacked(const std::string& dirPath, ResultCallback cb) {
    Enqueue(Op::kLoadUnpacked, dirPath, false, std::move(cb));
  }

  void Uninstall(const std::string& extId, ResultCallback cb) {
    Enqueue(Op::kUninstall, extId, false, std::move(cb));
  }

  void RemoveDescribed(const std::string& extId, ResultCallback cb) {
    Enqueue(Op::kRemoveDescribed, extId, false, std::move(cb));
  }

  void SetEnabled(const std::string& extId, bool enabled, ResultCallback cb) {
    Enqueue(Op::kSetEnabled, extId, enabled, std::move(cb));
  }

  void SetIncognitoAccess(const std::string& extId, bool allowed, ResultCallback cb) {
    Enqueue(Op::kSetIncognitoAccess, extId, allowed, std::move(cb));
  }

  void ExtensionDetails(const std::string& request, ResultCallback cb) {
    Enqueue(Op::kDetails, request, false, std::move(cb));
  }

  void Reload(const std::string& extId, ResultCallback cb) {
    Enqueue(Op::kReload, extId, false, std::move(cb));
  }

  /// `specJSON`: JSON array of {id, path, allow}. Makes Chromium's per-extension incognito access match
  /// `allow` (matched by id, else by unpacked path). The callback's string is the raw result JSON
  /// ({changed, failed, missing}).
  void SyncIncognitoAccess(const std::string& specJSON, ResultCallback cb) {
    Enqueue(Op::kSyncIncognito, specJSON, false, std::move(cb));
  }

  bool HasOpenBrowsers() const {
    return !open_browsers_.empty() || browser_ != nullptr;
  }

  void Shutdown() {
    CEF_REQUIRE_UI_THREAD();
    shutting_down_ = true;
    if (active_task_) {
      ResultCallback cb = std::move(active_task_->callback);
      active_task_.reset();
      if (cb) cb(false, "");
    }
    while (!queue_.empty()) {
      ResultCallback cb = std::move(queue_.front().callback);
      queue_.pop_front();
      if (cb) cb(false, "");
    }
    auto copy = open_browsers_;
    for (auto& b : copy) {
      if (b && b->GetHost()) {
        b->GetHost()->CloseBrowser(true);
      }
    }
    if (browser_ && browser_->GetHost()) {
      browser_->GetHost()->CloseBrowser(true);
    }
    ready_ = false;
    creating_ = false;
    EndCreationGuard();
  }

  bool OnFileDialog(CefRefPtr<CefBrowser> browser,
                    FileDialogMode mode,
                    const CefString& title,
                    const CefString& default_file_path,
                    const std::vector<CefString>& accept_filters,
                    const std::vector<CefString>& accept_extensions,
                    const std::vector<CefString>& accept_descriptions,
                    CefRefPtr<CefFileDialogCallback> callback) override {
    CEF_REQUIRE_UI_THREAD();
    if (!callback) return true;
    if (!pending_dialog_dir_.empty()) {
      std::string dir = pending_dialog_dir_;
      pending_dialog_dir_.clear();
      if (getenv("SAFARIUM_CEF_DEBUG")) {
        fprintf(stderr, "[ExtLoader] OnFileDialog intercepted mode=%d -> %s\n",
                (int)mode, dir.c_str());
        fflush(stderr);
      }
      std::vector<CefString> paths;
      paths.emplace_back(dir);
      callback->Continue(paths);
      return true;
    }
    callback->Cancel();
    return true;
  }

  void OnAfterCreated(CefRefPtr<CefBrowser> browser) override {
    CEF_REQUIRE_UI_THREAD();
    [[SXEngineRuntime sharedRuntime] noteBrowserCreated];
    if (!browser) return;
    int bid = browser->GetIdentifier();
    open_browsers_.push_back(browser);

    // Keep ANY Chrome-style window owned by the extension loader permanently invisible
    // and completely absent from the Window menu, Mission Control, Exposé, and Cmd+`.
    if (browser->GetHost()) {
      NSView *v = CAST_CEF_WINDOW_HANDLE_TO_NSVIEW(browser->GetHost()->GetWindowHandle());
      if (v && v.window) {
        NSWindow *w = v.window;
        SXLockWindowPermanentlyHidden(w);
        dispatch_async(dispatch_get_main_queue(), ^{
          SXLockWindowPermanentlyHidden(w);
        });
      }
    }
    EndCreationGuard();

    if (shutting_down_) {
      if (browser->GetHost()) browser->GetHost()->CloseBrowser(true);
      return;
    }

    if (admin_browser_id_ < 0) {
      admin_browser_id_ = bid;
      browser_ = browser;
      creating_ = false;
      if (getenv("SAFARIUM_CEF_DEBUG")) {
        fprintf(stderr, "[ExtLoader] OnAfterCreated admin id=%d\n", bid);
        fflush(stderr);
      }
    } else {
      // Extra tab spawned inside the hidden admin window (e.g. an extension's onInstalled
      // welcome page like bitwarden.com/browser-start/) -> close immediately so zero zombie
      // hidden tabs accumulate or delay shutdown.
      if (getenv("SAFARIUM_CEF_DEBUG")) {
        fprintf(stderr, "[ExtLoader] Closing extra onInstalled tab id=%d\n", bid);
        fflush(stderr);
      }
      if (browser->GetHost()) {
        browser->GetHost()->CloseBrowser(true);
      }
    }
  }

  void ReturnToAdminAfterSelfUninstall(int reqId) {
    CEF_REQUIRE_UI_THREAD();
    if (!active_task_ || active_task_->reqId != reqId || self_uninstall_req_ != reqId) return;
    if (browser_ && browser_->GetMainFrame()) {
      browser_->GetMainFrame()->LoadURL("chrome://extensions/");
    }
  }

  void OnLoadError(CefRefPtr<CefBrowser> browser,
                   CefRefPtr<CefFrame> frame,
                   ErrorCode errorCode,
                   const CefString& errorText,
                   const CefString& failedUrl) override {
    CEF_REQUIRE_UI_THREAD();
    if (getenv("SAFARIUM_CEF_DEBUG")) {
      fprintf(stderr, "[ExtLoader] OnLoadError code=%d text=%s url=%s\n",
              (int)errorCode, errorText.ToString().c_str(), failedUrl.ToString().c_str());
      fflush(stderr);
    }
    if (frame && frame->IsMain() && active_task_ && self_uninstall_req_ == active_task_->reqId &&
        errorCode != ERR_ABORTED && browser_ && browser_->GetMainFrame()) {
      browser_->GetMainFrame()->LoadURL("chrome://extensions/");
    }
  }

  void OnLoadEnd(CefRefPtr<CefBrowser> browser,
                 CefRefPtr<CefFrame> frame,
                 int httpStatusCode) override {
    CEF_REQUIRE_UI_THREAD();
    if (!frame || !frame->IsMain()) return;
    std::string url = frame->GetURL().ToString();
    if (getenv("SAFARIUM_CEF_DEBUG")) {
      fprintf(stderr, "[ExtLoader] OnLoadEnd url=%s status=%d\n", url.c_str(), httpStatusCode);
      fflush(stderr);
    }
    if (active_task_ && self_uninstall_req_ == active_task_->reqId &&
        url == ("chrome-extension://" + active_task_->arg + "/manifest.json")) {
      int reqId = active_task_->reqId;
      frame->ExecuteJavaScript(
          "try { chrome.management.uninstallSelf({ showConfirmDialog: false }); } catch (_) {}",
          frame->GetURL(), 0);
      CefRefPtr<SXLiveExtensionLoader> selfRef(this);
      CefPostDelayedTask(
          TID_UI,
          CefCreateClosureTask(base::BindOnce(&SXLiveExtensionLoader::ReturnToAdminAfterSelfUninstall, selfRef, reqId)),
          45);
      return;
    }
    if (url.rfind("chrome://extensions", 0) == 0) {
      ready_ = true;
      if (active_task_ && self_uninstall_req_ == active_task_->reqId) {
        self_uninstall_req_ = 0;
        std::string removedId = active_task_->arg;
        ResultCallback cb = std::move(active_task_->callback);
        active_task_.reset();
        if (cb) cb(true, removedId);
        DrainQueue();
        ScheduleIdleClose();
        return;
      }
      DrainQueue();
    }
  }

  bool OnConsoleMessage(CefRefPtr<CefBrowser> browser,
                        cef_log_severity_t level,
                        const CefString& message,
                        const CefString& source,
                        int line) override {
    CEF_REQUIRE_UI_THREAD();
    std::string msg = message.ToString();
    const std::string selfNavPrefix = "__SX_SELF_UNINSTALL_NAV__:";
    if (msg.rfind(selfNavPrefix, 0) == 0) {
      int reqId = std::atoi(msg.substr(selfNavPrefix.size()).c_str());
      if (active_task_ && active_task_->reqId == reqId && browser_ && browser_->GetMainFrame()) {
        ready_ = false;
        self_uninstall_req_ = reqId;
        browser_->GetMainFrame()->LoadURL("chrome-extension://" + active_task_->arg + "/manifest.json");
      }
      return true;
    }
    const std::string prefix = "__SX_LIVE_EXT__:";
    if (msg.rfind(prefix, 0) == 0) {
      std::string jsonStr = msg.substr(prefix.size());
      HandleResultJSON(jsonStr);
      return true;
    }
    if (getenv("SAFARIUM_CEF_DEBUG")) {
      fprintf(stderr, "[ExtLoader console %d] %s (%s:%d)\n",
              (int)level, msg.c_str(), source.ToString().c_str(), line);
      fflush(stderr);
    }
    return false;
  }

  bool DoClose(CefRefPtr<CefBrowser> browser) override {
    CEF_REQUIRE_UI_THREAD();
    // Allow Chrome-style hidden admin window to close itself cleanly on shutdown.
    return false;
  }

  void OnBeforeClose(CefRefPtr<CefBrowser> browser) override {
    CEF_REQUIRE_UI_THREAD();
    [[SXEngineRuntime sharedRuntime] noteBrowserClosed];
    if (!browser) return;
    int bid = browser->GetIdentifier();
    open_browsers_.erase(
        std::remove_if(open_browsers_.begin(), open_browsers_.end(),
                       [bid](const CefRefPtr<CefBrowser>& b) {
                         return !b || b->GetIdentifier() == bid;
                       }),
        open_browsers_.end());
    if (bid == admin_browser_id_) {
      admin_browser_id_ = -1;
      browser_ = nullptr;
      ready_ = false;
      creating_ = false;
      if (!shutting_down_ && active_task_ && self_uninstall_req_ == active_task_->reqId) {
        self_uninstall_req_ = 0;
        std::string removedId = active_task_->arg;
        ResultCallback cb = std::move(active_task_->callback);
        active_task_.reset();
        if (cb) cb(true, removedId);
        if (!queue_.empty()) EnsureBrowserCreated();
      }
    }
  }

 private:
  void Enqueue(Op op, const std::string& arg, bool boolVal, ResultCallback cb) {
    if (!CefCurrentlyOn(TID_UI)) {
      CefRefPtr<SXLiveExtensionLoader> selfRef(this);
      CefPostTask(TID_UI, CefCreateClosureTask(base::BindOnce(
                              &SXLiveExtensionLoader::Enqueue, selfRef, op, arg, boolVal,
                              std::move(cb))));
      return;
    }
    if (shutting_down_) {
      if (cb) cb(false, "");
      return;
    }
    Task t;
    t.reqId = ++next_req_id_;
    t.op = op;
    t.arg = arg;
    t.boolVal = boolVal;
    t.callback = std::move(cb);
    ++idle_generation_;
    queue_.push_back(std::move(t));
    if (getenv("SAFARIUM_CEF_DEBUG")) {
      fprintf(stderr, "[ExtLoader] Enqueue op=%d arg=%s\n", (int)op, arg.c_str());
      fflush(stderr);
    }
    EnsureBrowserCreated();
    DrainQueue();
  }

  void EndCreationGuard() {
    if (creation_guard_active_) {
      creation_guard_active_ = false;
      SXEndHiddenChromeWindowCreation();
    }
  }

  void ScheduleIdleClose() {
    CEF_REQUIRE_UI_THREAD();
    if (shutting_down_ || active_task_ || !queue_.empty() || !browser_) return;
    int gen = ++idle_generation_;
    CefRefPtr<SXLiveExtensionLoader> selfRef(this);
    CefPostDelayedTask(
        TID_UI,
        CefCreateClosureTask(base::BindOnce(&SXLiveExtensionLoader::CloseIfIdle, selfRef, gen)),
        2000);
  }

  void CloseIfIdle(int gen) {
    CEF_REQUIRE_UI_THREAD();
    if (shutting_down_ || gen != idle_generation_ || active_task_ || !queue_.empty()) return;
    if (browser_ && browser_->GetHost()) {
      if (getenv("SAFARIUM_CEF_DEBUG")) {
        fprintf(stderr, "[ExtLoader] Closing idle hidden admin browser id=%d\n", admin_browser_id_);
        fflush(stderr);
      }
      browser_->GetHost()->CloseBrowser(true);
    }
  }

  void EnsureBrowserCreated() {
    CEF_REQUIRE_UI_THREAD();
    if (browser_ || creating_ || shutting_down_) return;
    creating_ = true;

    // Enable developer mode preference in Chromium's profile so developerPrivate.loadUnpacked succeeds.
    CefRefPtr<CefRequestContext> ctx = CefRequestContext::GetGlobalContext();
    if (ctx) {
      CefRefPtr<CefValue> v = CefValue::Create();
      v->SetBool(true);
      CefString prefErr;
      ctx->SetPreference("extensions.ui.developer_mode", v, prefErr);
    }

    // Create a hidden offscreen Chrome-style browser (parent_view == nullptr so CEF
    // selects CEF_RUNTIME_STYLE_CHROME, enabling chrome://extensions/ and developerPrivate).
    // Guard creation with the NSWindow stealth blocker so zero Chromium frames ever reach screen.
    if (!creation_guard_active_) {
      creation_guard_active_ = true;
      SXBeginHiddenChromeWindowCreation();
      CefRefPtr<SXLiveExtensionLoader> selfRef(this);
      CefPostDelayedTask(
          TID_UI,
          CefCreateClosureTask(base::BindOnce(&SXLiveExtensionLoader::EndCreationGuard, selfRef)),
          5000);
    }
    CefWindowInfo windowInfo;
    windowInfo.parent_view = nullptr;
    windowInfo.hidden = true;
    windowInfo.bounds = CefRect(-30000, -30000, 100, 100);
    windowInfo.runtime_style = CEF_RUNTIME_STYLE_CHROME;
    CefBrowserSettings settings;
    CefBrowserHost::CreateBrowser(windowInfo, this, CefString("chrome://extensions/"),
                                  settings, nullptr, nullptr);
  }

  void DrainQueue() {
    CEF_REQUIRE_UI_THREAD();
    if (!ready_ || !browser_ || !browser_->GetMainFrame() || active_task_ || queue_.empty()) {
      return;
    }
    active_task_ = std::make_unique<Task>(std::move(queue_.front()));
    queue_.pop_front();

    int reqId = active_task_->reqId;
    std::string js;
    if (active_task_->op == Op::kLoadUnpacked) {
      pending_dialog_dir_ = active_task_->arg;
      NSString *targetArg = [NSString stringWithUTF8String:active_task_->arg.c_str()] ?: @"";
      NSData *targetJSON = [NSJSONSerialization dataWithJSONObject:@[targetArg] options:0 error:nil];
      std::string targetLit = targetJSON
          ? std::string(static_cast<const char *>(targetJSON.bytes), targetJSON.length)
          : "[\"\"]";
      js = "(async () => {"
           "  const reqId = " + std::to_string(reqId) + ";"
           "  const targetPath = (" + targetLit + ")[0] || '';"
           "  const norm = (p) => String(p || '').replace(/\\/{2,}/g, '/').replace(/\\/+$/, '').replace(/^\\/private(?=\\/(var|tmp|etc)\\/)/, '');"
           "  try { await chrome.developerPrivate.updateProfileConfiguration({ inDeveloperMode: true }); } catch (_) {}"
           "  try {"
           "    const err = await chrome.developerPrivate.loadUnpacked({ failQuietly: true, populateError: true });"
           "    let list = await chrome.developerPrivate.getExtensionsInfo({ includeDisabled: true });"
           "    let reenabled = false;"
           "    if (!err && Array.isArray(list) && targetPath) {"
           "      const nt = norm(targetPath);"
           "      const matched = list.find(x => norm(x.path) === nt);"
           "      if (matched && matched.id && matched.state !== 'ENABLED') {"
           "        try { await chrome.management.setEnabled(matched.id, true); reenabled = true; } catch (_) {}"
           "        list = await chrome.developerPrivate.getExtensionsInfo({ includeDisabled: true });"
           "      }"
           "    }"
           "    const items = (list || []).map(x => ({ id: x.id || '', path: x.path || '', state: x.state || '' }));"
           "    console.log('__SX_LIVE_EXT__:' + JSON.stringify({ reqId, op: 'load', ok: !err, err: err || null, reenabled, items }));"
           "  } catch (e) {"
           "    console.log('__SX_LIVE_EXT__:' + JSON.stringify({ reqId, op: 'load', ok: false, err: String(e), items: [] }));"
           "  }"
           "})();";
    } else if (active_task_->op == Op::kUninstall) {
      std::string extId = active_task_->arg;
      js = "(async () => {"
           "  const reqId = " + std::to_string(reqId) + ";"
           "  try {"
           "    const list = await chrome.developerPrivate.getExtensionsInfo({ includeDisabled: true });"
           "    const item = (list || []).find(x => x.id === '" + extId + "');"
           "    if (!item) {"
           "      console.log('__SX_LIVE_EXT__:' + JSON.stringify({ reqId, op: 'uninstall', ok: true, id: '" + extId + "' }));"
           "      return;"
           "    }"
           "    if (item.state !== 'ENABLED') {"
           "      try { await chrome.management.setEnabled('" + extId + "', true); } catch (_) {}"
           "    }"
           "    console.log('__SX_SELF_UNINSTALL_NAV__:' + String(reqId));"
           "  } catch (e) {"
           "    console.log('__SX_LIVE_EXT__:' + JSON.stringify({ reqId, op: 'uninstall', ok: false, err: String(e) }));"
           "  }"
           "})();";
    } else if (active_task_->op == Op::kRemoveDescribed) {
      std::string id = active_task_->arg;
      js = "(async () => {"
           "  const reqId = " + std::to_string(reqId) + ";"
           "  try {"
           "    const list = await chrome.developerPrivate.getExtensionsInfo({includeDisabled: true});"
           "    const item = list.find(item => item.id === '" + id + "');"
           "    if (item && item.state !== 'DISABLED') await chrome.management.setEnabled(item.id, false);"
           "    console.log('__SX_LIVE_EXT__:' + JSON.stringify({reqId, ok: true}));"
           "  } catch (e) {"
           "    console.log('__SX_LIVE_EXT__:' + JSON.stringify({reqId, ok: false, err: String(e)}));"
           "  }"
           "})();";
    } else if (active_task_->op == Op::kSetEnabled) {
      std::string extId = active_task_->arg;
      std::string flag = active_task_->boolVal ? "true" : "false";
      js = "(async () => {"
           "  const reqId = " + std::to_string(reqId) + ";"
           "  try {"
           "    await chrome.management.setEnabled('" + extId + "', " + flag + ");"
           "    console.log('__SX_LIVE_EXT__:' + JSON.stringify({ reqId, op: 'setEnabled', ok: true, id: '" + extId + "' }));"
           "  } catch (e) {"
           "    console.log('__SX_LIVE_EXT__:' + JSON.stringify({ reqId, op: 'setEnabled', ok: false, err: String(e) }));"
           "  }"
           "})();";
    } else if (active_task_->op == Op::kDetails) {
      js = "(async()=>{const report=r=>console.log('__SX_LIVE_EXT__:'+JSON.stringify({reqId:" +
           std::to_string(reqId) + ",...r}));try{const details=await (" + kSXExtensionDetails +
           ")(" + active_task_->arg + ");report({ok:true,...details});}"
           "catch(e){report({ok:false,err:String(e)});}})();";
    } else if (active_task_->op == Op::kSetIncognitoAccess) {
      std::string extId = active_task_->arg;
      std::string flag = active_task_->boolVal ? "true" : "false";
      js = "(async () => {"
           "  const reqId = " + std::to_string(reqId) + ";"
           "  try {"
           "    await chrome.developerPrivate.updateExtensionConfiguration({ extensionId: '" + extId + "', incognitoAccess: " + flag + " });"
           "    console.log('__SX_LIVE_EXT__:' + JSON.stringify({ reqId, op: 'setIncognito', ok: true, id: '" + extId + "' }));"
           "  } catch (e) {"
           "    console.log('__SX_LIVE_EXT__:' + JSON.stringify({ reqId, op: 'setIncognito', ok: false, err: String(e) }));"
           "  }"
           "})();";
    } else if (active_task_->op == Op::kSyncIncognito) {
      js = "(async () => {"
           "  const reqId = " + std::to_string(reqId) + ";"
           "  const want = " + active_task_->arg + ";"
           "  const norm = (p) => String(p || '').replace(/\\/{2,}/g, '/').replace(/\\/+$/, '').replace(/^\\/private(?=\\/(var|tmp|etc)\\/)/, '');"
           "  const changed = [], failed = [], missing = [];"
           "  try {"
           "    const list = (await chrome.developerPrivate.getExtensionsInfo({ includeDisabled: true })) || [];"
           "    for (const w of want) {"
           "      const x = list.find(e => e.id === w.id) || list.find(e => norm(e.path) === norm(w.path));"
           "      if (!x) { missing.push(w.id); continue; }"
           "      const ia = x.incognitoAccess || {};"
           "      if (!ia.isEnabled || !!ia.isActive === !!w.allow) continue;"
           "      try {"
           "        await chrome.developerPrivate.updateExtensionConfiguration({ extensionId: x.id, incognitoAccess: !!w.allow });"
           "        changed.push(x.id);"
           "      } catch (e) { failed.push(x.id + ': ' + String(e)); }"
           "    }"
           "    console.log('__SX_LIVE_EXT__:' + JSON.stringify({ reqId, op: 'syncIncognito', ok: failed.length === 0, changed, failed, missing }));"
           "  } catch (e) {"
           "    console.log('__SX_LIVE_EXT__:' + JSON.stringify({ reqId, op: 'syncIncognito', ok: false, err: String(e), changed, failed, missing }));"
           "  }"
           "})();";
    } else if (active_task_->op == Op::kReload) {
      std::string extId = active_task_->arg;
      js = "(async () => {"
           "  const reqId = " + std::to_string(reqId) + ";"
           "  try {"
           "    await chrome.developerPrivate.reload('" + extId + "', { failQuietly: true });"
           "    console.log('__SX_LIVE_EXT__:' + JSON.stringify({ reqId, op: 'reload', ok: true, id: '" + extId + "' }));"
           "  } catch (e) {"
           "    console.log('__SX_LIVE_EXT__:' + JSON.stringify({ reqId, op: 'reload', ok: false, err: String(e) }));"
           "  }"
           "})();";
    }
    browser_->GetMainFrame()->ExecuteJavaScript(CefString(js), CefString("chrome://extensions/"), 0);

    // Safety timeout (8s) so no install/uninstall can ever stall indefinitely.
    CefRefPtr<SXLiveExtensionLoader> selfRef(this);
    CefPostDelayedTask(
        TID_UI,
        CefCreateClosureTask(base::BindOnce(&SXLiveExtensionLoader::TimeoutRequest, selfRef, reqId)),
        8000);
  }

  void TimeoutRequest(int reqId) {
    CEF_REQUIRE_UI_THREAD();
    if (!active_task_ || active_task_->reqId != reqId) return;
    if (getenv("SAFARIUM_CEF_DEBUG")) {
      fprintf(stderr, "[ExtLoader] Request %d timed out\n", reqId);
      fflush(stderr);
    }
    pending_dialog_dir_.clear();
    ResultCallback cb = std::move(active_task_->callback);
    active_task_.reset();
    if (cb) cb(false, "");
    DrainQueue();
    ScheduleIdleClose();
  }

  void HandleResultJSON(const std::string& jsonStr) {
    CEF_REQUIRE_UI_THREAD();
    if (getenv("SAFARIUM_CEF_DEBUG")) {
      fprintf(stderr, "[ExtLoader] Result: %s\n", jsonStr.c_str());
      fflush(stderr);
    }
    NSData *data = [NSData dataWithBytes:jsonStr.data() length:jsonStr.size()];
    NSDictionary *obj = data ? [NSJSONSerialization JSONObjectWithData:data options:0 error:nil] : nil;
    if (![obj isKindOfClass:[NSDictionary class]]) return;
    int reqId = [obj[@"reqId"] intValue];
    if (!active_task_ || active_task_->reqId != reqId) return;

    bool ok = [obj[@"ok"] boolValue];
    std::string matchedId;
    if (active_task_->op == Op::kLoadUnpacked && ok) {
      NSString *targetDir = SXComparableExtensionPath([NSString stringWithUTF8String:active_task_->arg.c_str()]);
      NSArray *items = obj[@"items"];
      if ([items isKindOfClass:[NSArray class]]) {
        for (NSDictionary *it in items) {
          if (![it isKindOfClass:[NSDictionary class]]) continue;
          NSString *p = [it[@"path"] isKindOfClass:[NSString class]]
                            ? SXComparableExtensionPath(it[@"path"])
                            : @"";
          NSString *eid = [it[@"id"] isKindOfClass:[NSString class]] ? it[@"id"] : @"";
          if (eid.length == 32 && [p isEqualToString:targetDir]) {
            matchedId = eid.UTF8String;
            break;
          }
        }
      }
    } else if (active_task_->op == Op::kDetails && ok) {
      matchedId = jsonStr;
    } else if (active_task_->op == Op::kSyncIncognito) {
      matchedId = jsonStr;
      ok = true;  // partial failures are reported inside the JSON; the caller decides
    } else if (ok) {
      matchedId = active_task_->arg;
    }

    if (!ok) {
      id detail = obj[@"err"];
      if ([detail isKindOfClass:[NSDictionary class]]) detail = detail[@"error"];
      if ([detail isKindOfClass:[NSString class]]) matchedId = [(NSString *)detail UTF8String] ?: "";
    }

    pending_dialog_dir_.clear();
    ResultCallback cb = std::move(active_task_->callback);
    active_task_.reset();
    if (cb) cb(ok && !matchedId.empty(), matchedId);
    DrainQueue();
    ScheduleIdleClose();
  }

  int admin_browser_id_ = -1;
  int self_uninstall_req_ = 0;
  CefRefPtr<CefBrowser> browser_;
  std::vector<CefRefPtr<CefBrowser>> open_browsers_;
  bool creating_ = false;
  bool creation_guard_active_ = false;
  bool ready_ = false;
  bool shutting_down_ = false;
  int next_req_id_ = 0;
  int idle_generation_ = 0;
  std::string pending_dialog_dir_;
  std::unique_ptr<Task> active_task_;
  std::deque<Task> queue_;
  IMPLEMENT_REFCOUNTING(SXLiveExtensionLoader);
};

#pragma mark - SXExtensionManager

struct SXLiveBadgeState {
  bool hasGlobalText = false;
  std::string globalText;
  std::string globalColorSpec;
  std::unordered_map<int, std::string> tabText;
  std::unordered_map<int, std::string> tabColorSpec;
  std::unordered_map<std::string, std::string> urlText;
  std::unordered_map<std::string, std::string> urlColorSpec;
  std::unordered_map<std::string, std::string> hostText;
  std::unordered_map<std::string, std::string> hostColorSpec;
};

static BOOL SXExtractNormalizedBadgeURL(NSURL * _Nullable url,
                                        std::string *outNormURL,
                                        std::string *outHost) {
  if (!url) return NO;
  NSString *scheme = url.scheme.lowercaseString;
  if (![scheme isEqualToString:@"http"] && ![scheme isEqualToString:@"https"]) {
    return NO;
  }
  NSString *host = url.host.lowercaseString;
  if (host.length == 0) return NO;
  NSString *path = url.path ?: @"";
  while (path.length > 1 && [path hasSuffix:@"/"]) {
    path = [path substringToIndex:path.length - 1];
  }
  NSString *norm = [NSString stringWithFormat:@"%@://%@%@", scheme, host, path];
  if (outNormURL) *outNormURL = norm.UTF8String;
  if (outHost) *outHost = host.UTF8String;
  return YES;
}

static NSArray<SXExtensionContextMenuItem *> *SXBuildContextMenuTree(
    NSArray<NSDictionary *> *list,
    NSDictionary<NSString *, NSArray<NSDictionary *> *> *childrenByParent,
    int depth) {
  if (depth > 5 || list.count == 0) return @[];
  NSMutableArray<SXExtensionContextMenuItem *> *out = [NSMutableArray arrayWithCapacity:list.count];
  for (NSDictionary *d in list) {
    NSString *iid = [d[@"id"] isKindOfClass:[NSString class]] ? d[@"id"] : [NSString stringWithFormat:@"%@", d[@"id"] ?: @""];
    NSString *pid = ([d[@"parentId"] isKindOfClass:[NSString class]] && [(NSString *)d[@"parentId"] length] > 0) ? d[@"parentId"] : nil;
    NSString *typeStr = [d[@"type"] isKindOfClass:[NSString class]] ? [d[@"type"] lowercaseString] : @"normal";
    BOOL isSep = [typeStr isEqualToString:@"separator"];
    NSString *title = [d[@"title"] isKindOfClass:[NSString class]] ? d[@"title"] : @"";
    // Strip single Chrome mnemonic '&' if present (e.g. "&Copy" -> "Copy")
    title = [title stringByReplacingOccurrencesOfString:@"&&" withString:@"\u0001"];
    title = [title stringByReplacingOccurrencesOfString:@"&" withString:@""];
    title = [title stringByReplacingOccurrencesOfString:@"\u0001" withString:@"&"];
    BOOL enabled = d[@"enabled"] ? [d[@"enabled"] boolValue] : YES;
    BOOL checked = d[@"checked"] ? [d[@"checked"] boolValue] : NO;
    NSMutableArray<NSString *> *contexts = [NSMutableArray array];
    if ([d[@"contexts"] isKindOfClass:[NSArray class]]) {
      for (id ctxObj in (NSArray *)d[@"contexts"]) {
        if ([ctxObj isKindOfClass:[NSString class]] && [(NSString *)ctxObj length] > 0) {
          [contexts addObject:[(NSString *)ctxObj lowercaseString]];
        }
      }
    }
    NSArray<NSDictionary *> *kidsRaw = childrenByParent[iid];
    NSArray<SXExtensionContextMenuItem *> *kids =
        (kidsRaw.count > 0) ? SXBuildContextMenuTree(kidsRaw, childrenByParent, depth + 1) : @[];
    if (!isSep && title.length == 0 && kids.count == 0) continue;
    [out addObject:[[SXExtensionContextMenuItem alloc] initWithItemID:iid
                                                             parentID:pid
                                                                title:title
                                                            separator:isSep
                                                              enabled:enabled
                                                              checked:checked
                                                             children:kids
                                                             contexts:contexts]];
  }
  return out;
}

@interface SXExtensionManager () <NSWindowDelegate> {
  CefRefPtr<SXLiveExtensionLoader> _liveLoader;
  std::vector<CefRefPtr<CefBrowser>> _liveBrowsers;

  // In-process loopback bridge for MV3 Service Worker badge & contextMenus telemetry/dispatch
  int _bridgeListenFD;
  uint16_t _bridgePort;
  std::string _bridgeToken;
  std::unordered_map<std::string, std::string> _bridgeDirByKey;   // per-extension key -> canonical dir
  std::unordered_map<std::string, NSArray<NSString *> *> _bridgePagePatterns;
  std::unordered_set<std::string> _privateExtensionDirs;
  std::unordered_set<std::string> _passkeyExtensionDirs;
  std::atomic<bool> _hasActivePasskeyExtension;
  std::atomic<bool> _bridgeRunning;
  std::atomic<long long> _sessionIDBase;
  std::thread _bridgeAcceptThread;
  std::mutex _bridgeMutex;
  std::condition_variable _bridgeCV;
  std::unordered_map<std::string, SXLiveBadgeState> _liveBadges;
  std::unordered_map<std::string, std::deque<std::string>> _pendingMenuClicks;
  struct PendingCommand {
    std::string name;
    std::chrono::steady_clock::time_point expires;
  };
  std::unordered_map<std::string, std::deque<PendingCommand>> _pendingCommands;
  std::unordered_map<std::string, std::deque<long long>> _pendingWindowRemovals;
  std::unordered_map<std::string, int> _realTabIdByURL;
  std::unordered_map<int, std::string> _urlByRealTabId;
  uint64_t _activeTabSeq;
  int _activeTabId;
  bool _activeTabIncognito;
  std::string _activeTabURL;
  std::string _activeTabTitle;
  std::atomic<bool> _badgeNotifyPending;
  std::unordered_set<std::string> _expectedStartupDynExtKeys;
  std::unordered_set<std::string> _readyStartupDynExtKeys;
  BOOL _clearedSWCacheThisLaunch;
  BOOL _startupIncognitoReconciled;
  BOOL _startupGateReleased;
  void (^_startupGateCompletion)(void);
}

@property (nonatomic, copy) NSString *profileRootDir;
@property (nonatomic, copy) NSString *extensionsRootDir;
@property (nonatomic, copy) NSString *registryFilePath;
@property (nonatomic, strong) NSMutableArray<NSMutableDictionary *> *registryEntries;
@property (nonatomic, strong) NSMutableSet<NSString *> *nativelyLoadedIDs;
@property (nonatomic, strong) NSMutableSet<NSString *> *inFlightStoreIDs;
@property (nonatomic, strong) NSMutableDictionary<NSString *, SXExtensionPopupView *> *activePopups;
@property (nonatomic, strong) NSMapTable<SXBrowserTab *, SXExtensionPageOverlayView *> *privatePageOverlays;
@property (nonatomic, strong) NSMutableArray<NSWindow *> *popoutWindows;
/// URL each popout was opened with (its extension id is the host); lets the service-worker bridge list, focus and
/// close popouts, which chrome.tabs / chrome.windows cannot see.
@property (nonatomic, strong) NSMapTable<NSWindow *, NSString *> *popoutURLs;
@property (nonatomic, strong) NSMutableDictionary<NSString *, NSArray<SXExtensionContextMenuItem *> *> *liveContextMenus;
@property (nonatomic, strong) NSMutableDictionary<NSString *, NSString *> *liveBadgeColorCache;

@end



/// True unless the registry knows `extId` under a *different* directory than the caller's (fail-open when the id is not
/// registered yet, so a freshly installed extension is never locked out).
static BOOL SXBridgeExtIdBelongsToCaller(SXExtensionManager *mgr, NSString *extId, NSString *callerDir) {
  if (extId.length == 0 || callerDir.length == 0) return YES;
  NSString *wantId = [extId lowercaseString];
  __block BOOL mismatch = NO;
  void (^check)(void) = ^{
    for (NSDictionary *e in [mgr.registryEntries copy]) {
      NSString *eid = [e[@"id"] isKindOfClass:[NSString class]] ? [(NSString *)e[@"id"] lowercaseString] : nil;
      NSString *ep = [e[@"path"] isKindOfClass:[NSString class]] ? e[@"path"] : nil;
      if (eid && ep && [eid isEqualToString:wantId]) {
        NSString *canon = [[ep stringByStandardizingPath] stringByResolvingSymlinksInPath];
        if (![canon isEqualToString:callerDir]) mismatch = YES;
      }
    }
  };
  if ([NSThread isMainThread]) check(); else dispatch_sync(dispatch_get_main_queue(), check);
  return !mismatch;
}

@implementation SXExtensionManager

+ (instancetype)sharedManager {
  static SXExtensionManager *shared = nil;
  static dispatch_once_t onceToken;
  dispatch_once(&onceToken, ^{
    shared = [[SXExtensionManager alloc] initPrivate];
  });
  return shared;
}

- (instancetype)initPrivate {
  self = [super init];
  if (self) {
    _registryEntries = [NSMutableArray array];
    _nativelyLoadedIDs = [NSMutableSet set];
    _inFlightStoreIDs = [NSMutableSet set];
    _activePopups = [NSMutableDictionary dictionary];
    _popoutWindows = [NSMutableArray array];
    _popoutURLs = [NSMapTable weakToStrongObjectsMapTable];
    _liveContextMenus = [NSMutableDictionary dictionary];
    _liveBadgeColorCache = [NSMutableDictionary dictionary];
    _liveLoader = new SXLiveExtensionLoader();
    _bridgeListenFD = -1;
    _bridgePort = 0;
    _bridgeRunning.store(false);
    _activeTabSeq = 0;
    _activeTabId = 1;
    _badgeNotifyPending.store(false);
  }
  return self;
}

- (NSString *)loadOrCreatePersistedBridgeToken {
  if (self.extensionsRootDir.length > 0) {
    NSString *tokPath = [self.extensionsRootDir stringByAppendingPathComponent:@".bridge_token"];
    NSString *existing = [NSString stringWithContentsOfFile:tokPath encoding:NSUTF8StringEncoding error:nil];
    existing = [existing stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
    if (existing.length >= 16) {
      return existing;
    }
    NSString *fresh = [[[NSUUID UUID] UUIDString] stringByReplacingOccurrencesOfString:@"-" withString:@""];
    [fresh writeToFile:tokPath atomically:YES encoding:NSUTF8StringEncoding error:nil];
    return fresh;
  }
  return [[[NSUUID UUID] UUIDString] stringByReplacingOccurrencesOfString:@"-" withString:@""];
}

- (void)startBridgeServerIfNeeded {
  if (_bridgeRunning.load() && _bridgePort != 0) {
    return;
  }

  int fd = -1;
  uint16_t boundPort = 0;
  // Deterministic loopback port range so cached MV3 Service Worker scripts remain valid across restarts
  for (uint16_t candidate = 47931; candidate <= 47940; ++candidate) {
    int tryFD = socket(AF_INET, SOCK_STREAM, 0);
    if (tryFD < 0) continue;
    int one = 1;
    setsockopt(tryFD, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    setsockopt(tryFD, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(candidate);
    if (bind(tryFD, (struct sockaddr *)&addr, sizeof(addr)) == 0 && listen(tryFD, 32) == 0) {
      fd = tryFD;
      boundPort = candidate;
      break;
    }
    close(tryFD);
  }

  if (fd < 0) {
    // Fallback to ephemeral port if all 10 deterministic ports are busy
    int tryFD = socket(AF_INET, SOCK_STREAM, 0);
    if (tryFD < 0) return;
    int one = 1;
    setsockopt(tryFD, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    setsockopt(tryFD, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (bind(tryFD, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(tryFD, 32) != 0) {
      close(tryFD);
      return;
    }
    socklen_t len = sizeof(addr);
    if (getsockname(tryFD, (struct sockaddr *)&addr, &len) != 0) {
      close(tryFD);
      return;
    }
    fd = tryFD;
    boundPort = ntohs(addr.sin_port);
  }

  _bridgeListenFD = fd;
  _bridgePort = boundPort;
  NSString *tok = [self loadOrCreatePersistedBridgeToken];
  _bridgeToken = tok.UTF8String;
  _bridgeRunning.store(true);
  NSLog(@"[Safarium] Extension SW bridge listening on port %u", (unsigned)_bridgePort);

  SXExtensionManager *mgr = self;
  _bridgeAcceptThread = std::thread([mgr, fd]() {
    while (mgr->_bridgeRunning.load()) {
      struct sockaddr_in clientAddr;
      socklen_t clientLen = sizeof(clientAddr);
      int cfd = accept(fd, (struct sockaddr *)&clientAddr, &clientLen);
      if (cfd < 0) {
        if (!mgr->_bridgeRunning.load()) break;
        continue;
      }
      int nosig = 1;
      setsockopt(cfd, SOL_SOCKET, SO_NOSIGPIPE, &nosig, sizeof(nosig));
      std::thread([mgr, cfd]() {
        @autoreleasepool {
          [mgr handleBridgeClientFD:cfd];
        }
        close(cfd);
      }).detach();
    }
  });
}

- (void)stopBridgeServer {
  if (!_bridgeRunning.exchange(false)) {
    return;
  }
  _bridgeCV.notify_all();
  uint16_t port = _bridgePort;
  if (port != 0) {
    int wake = socket(AF_INET, SOCK_STREAM, 0);
    if (wake >= 0) {
      struct sockaddr_in addr;
      memset(&addr, 0, sizeof(addr));
      addr.sin_family = AF_INET;
      addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
      addr.sin_port = htons(port);
      connect(wake, (struct sockaddr *)&addr, sizeof(addr));
      close(wake);
    }
  }
  if (_bridgeListenFD >= 0) {
    close(_bridgeListenFD);
    _bridgeListenFD = -1;
  }
  if (_bridgeAcceptThread.joinable()) {
    _bridgeAcceptThread.join();
  }
  _bridgePort = 0;
}

static void SXSendHTTPResponse(int fd, int status, const char *statusText, const std::string &body) {
  std::string hdr = "HTTP/1.1 " + std::to_string(status) + " " + statusText + "\r\n"
                    "Access-Control-Allow-Origin: *\r\n"
                    "Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n"
                    "Access-Control-Allow-Headers: content-type\r\n"
                    "Access-Control-Allow-Private-Network: true\r\n"
                    "Content-Type: application/json\r\n"
                    "Cache-Control: no-store\r\n"
                    "Connection: close\r\n"
                    "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n";
  std::string full = hdr + body;
  const char *p = full.data();
  size_t rem = full.size();
  while (rem > 0) {
    ssize_t n = send(fd, p, rem, 0);
    if (n <= 0) break;
    p += n;
    rem -= (size_t)n;
  }
}

static std::string SXQueryParam(const std::string &query, const std::string &key) {
  std::string needle = key + "=";
  size_t pos = 0;
  while (pos < query.size()) {
    size_t amp = query.find('&', pos);
    std::string pair = (amp == std::string::npos) ? query.substr(pos) : query.substr(pos, amp - pos);
    if (pair.rfind(needle, 0) == 0) {
      return pair.substr(needle.size());
    }
    if (amp == std::string::npos) break;
    pos = amp + 1;
  }
  return "";
}

- (void)handleBridgeClientFD:(int)cfd {
  struct timeval tv;
  tv.tv_sec = 2;
  tv.tv_usec = 0;
  setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

  std::string req;
  char buf[4096];
  size_t headerEnd = std::string::npos;
  size_t contentLength = 0;

  while (req.size() < 512 * 1024) {
    ssize_t n = recv(cfd, buf, sizeof(buf), 0);
    if (n <= 0) break;
    req.append(buf, (size_t)n);
    if (headerEnd == std::string::npos) {
      headerEnd = req.find("\r\n\r\n");
      if (headerEnd != std::string::npos) {
        std::string hdrs = req.substr(0, headerEnd);
        std::string lowerHdrs = hdrs;
        for (char &c : lowerHdrs) {
          if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        }
        size_t clPos = lowerHdrs.find("content-length:");
        if (clPos != std::string::npos) {
          size_t lineEnd = lowerHdrs.find("\r\n", clPos);
          std::string val = lowerHdrs.substr(clPos + 15, (lineEnd == std::string::npos ? lowerHdrs.size() : lineEnd) - (clPos + 15));
          contentLength = (size_t)strtoull(val.c_str(), nullptr, 10);
          if (contentLength > 256 * 1024) contentLength = 256 * 1024;
        }
      }
    }
    if (headerEnd != std::string::npos && req.size() >= headerEnd + 4 + contentLength) {
      break;
    }
  }
  if (headerEnd == std::string::npos) return;

  size_t firstLineEnd = req.find("\r\n");
  if (firstLineEnd == std::string::npos) return;
  std::string reqLine = req.substr(0, firstLineEnd);
  size_t sp1 = reqLine.find(' ');
  size_t sp2 = (sp1 == std::string::npos) ? std::string::npos : reqLine.find(' ', sp1 + 1);
  if (sp1 == std::string::npos || sp2 == std::string::npos) return;

  std::string method = reqLine.substr(0, sp1);
  std::string target = reqLine.substr(sp1 + 1, sp2 - sp1 - 1);
  if (method == "OPTIONS") {
    SXSendHTTPResponse(cfd, 204, "No Content", "");
    return;
  }

  std::string path = target;
  std::string query;
  size_t qpos = target.find('?');
  if (qpos != std::string::npos) {
    path = target.substr(0, qpos);
    query = target.substr(qpos + 1);
  }
  // Per-extension credentials: token must be HMAC(globalToken, key) and the key must belong to a directory we injected.
  const std::string bridgeKey = SXQueryParam(query, "key");
  NSArray<NSString *> *patterns = nil;
  std::string bridgeDir;
  {
    std::lock_guard<std::mutex> lock(_bridgeMutex);
    auto it = _bridgeDirByKey.find(bridgeKey);
    if (it != _bridgeDirByKey.end()) {
      bridgeDir = it->second;
      auto ta = _bridgePagePatterns.find(bridgeKey);
      if (ta != _bridgePagePatterns.end()) patterns = ta->second;
    }
  }
  if (bridgeKey.empty() || bridgeDir.empty() ||
      !SXConstantTimeEquals(SXQueryParam(query, "token"), SXBridgeTokenForKey(_bridgeToken, bridgeKey))) {
    SXSendHTTPResponse(cfd, 403, "Forbidden", "{\"error\":\"forbidden\"}");
    return;
  }

  std::string body = req.substr(headerEnd + 4, contentLength);

  // Chromium's tab IDs come from its session-ID counter; the SW catch-up probes around this base with
  // chrome.tabs.get because chrome.tabs.query does not list Safarium's tabs (see SXDynamicScriptCatchUpJS).
  // Also return all real Chromium tab IDs reported via `/real-tab` across extensions so long-running sessions
  // and private tabs are discovered directly without blind ID guessing.
  if (method == "GET" && path == "/tab-id-base") {
    std::unordered_set<int> knownSet;
    {
      std::lock_guard<std::mutex> lock(_bridgeMutex);
      for (const auto &kv : _realTabIdByURL) {
        if (kv.first.rfind("1|", 0) == 0 && !_privateExtensionDirs.count(bridgeDir)) continue;
        if (kv.second > 0) knownSet.insert(kv.second);
      }

    }
    std::string knownJson = "[";
    bool first = true;
    for (int id : knownSet) {
      if (!first) knownJson += ",";
      first = false;
      knownJson += std::to_string(id);
    }
    knownJson += "]";
    SXSendHTTPResponse(cfd, 200, "OK",
                       "{\"base\":" + std::to_string(_sessionIDBase.load()) +
                           ",\"knownTabIds\":" + knownJson + "}");
    return;
  }

  // Sent by SXDynamicScriptCatchUpJS as soon as an extension finishes its startup `registerContentScripts()`.
  // Releases the initial-tab startup gate so restored/first tabs receive `document_start` scriptlets & CSS on time.
  if (method == "POST" && path == "/dyn-scripts-ready") {
    BOOL shouldRelease = NO;
    {
      std::lock_guard<std::mutex> lock(_bridgeMutex);
      _readyStartupDynExtKeys.insert(bridgeKey);
      if (_startupIncognitoReconciled && !_startupGateReleased && _startupGateCompletion) {
        BOOL allReady = YES;
        for (const auto &k : _expectedStartupDynExtKeys) {
          if (_readyStartupDynExtKeys.find(k) == _readyStartupDynExtKeys.end()) {
            allReady = NO;
            break;
          }
        }
        shouldRelease = allReady;
      }
    }
    if (shouldRelease) {
      // Allow a brief slice for Chromium's UserScriptLoader IPC to propagate to renderers.
      dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(80 * NSEC_PER_MSEC)), dispatch_get_main_queue(), ^{
        [self releaseStartupGateNow:@"dyn-scripts-ready"];
      });
    }
    SXSendHTTPResponse(cfd, 200, "OK", "{\"ok\":true}");
    return;
  }

  if (method == "POST" && path == "/badge") {
    NSData *jsonData = [NSData dataWithBytes:body.data() length:body.size()];
    NSDictionary *dict = [NSJSONSerialization JSONObjectWithData:jsonData options:0 error:nil];
    if ([dict isKindOfClass:[NSDictionary class]]) {
      if (!SXBridgeExtIdBelongsToCaller(self, [dict[@"extId"] isKindOfClass:[NSString class]] ? dict[@"extId"] : nil,
                                         [NSString stringWithUTF8String:bridgeDir.c_str()])) {
        SXSendHTTPResponse(cfd, 403, "Forbidden", "{\"error\":\"extId does not belong to caller\"}");
        return;
      }
      [self ingestBridgeBadgePayload:dict];
    }
    SXSendHTTPResponse(cfd, 200, "OK", "{\"ok\":true}");
    return;
  }

  if (method == "POST" && path == "/menus") {
    NSData *jsonData = [NSData dataWithBytes:body.data() length:body.size()];
    NSDictionary *dict = [NSJSONSerialization JSONObjectWithData:jsonData options:0 error:nil];
    if ([dict isKindOfClass:[NSDictionary class]]) {
      if (!SXBridgeExtIdBelongsToCaller(self, [dict[@"extId"] isKindOfClass:[NSString class]] ? dict[@"extId"] : nil,
                                         [NSString stringWithUTF8String:bridgeDir.c_str()])) {
        SXSendHTTPResponse(cfd, 403, "Forbidden", "{\"error\":\"extId does not belong to caller\"}");
        return;
      }
      [self ingestBridgeMenusPayload:dict];
    }
    SXSendHTTPResponse(cfd, 200, "OK", "{\"ok\":true}");
    return;
  }

  if (method == "POST" && path == "/open-tab") {
    NSData *jsonData = [NSData dataWithBytes:body.data() length:body.size()];
    NSDictionary *dict = [NSJSONSerialization JSONObjectWithData:jsonData options:0 error:nil];
    if ([dict isKindOfClass:[NSDictionary class]]) {
      NSString *urlStr = [dict[@"url"] isKindOfClass:[NSString class]] ? dict[@"url"] : nil;
      NSURL *url = urlStr.length > 0 ? [NSURL URLWithString:urlStr] : nil;
      if (url) {
        dispatch_async(dispatch_get_main_queue(), ^{
          [[SXEngineRuntime sharedRuntime] postNewTabRequestForURL:url];
        });
      }
    }
    SXSendHTTPResponse(cfd, 200, "OK", "{\"ok\":true}");
    return;
  }

  if (method == "POST" && path == "/open-popout") {
    NSData *jsonData = [NSData dataWithBytes:body.data() length:body.size()];
    NSDictionary *dict = [NSJSONSerialization JSONObjectWithData:jsonData options:0 error:nil];
    NSString *extId = ([dict isKindOfClass:[NSDictionary class]] && [dict[@"extId"] isKindOfClass:[NSString class]])
                          ? [dict[@"extId"] lowercaseString]
                          : nil;
    if (extId.length == 0 ||
        !SXBridgeExtIdBelongsToCaller(self, extId, [NSString stringWithUTF8String:bridgeDir.c_str()])) {
      SXSendHTTPResponse(cfd, 403, "Forbidden", "{\"error\":\"extId does not belong to caller\"}");
      return;
    }
    NSString *urlStr = [dict[@"url"] isKindOfClass:[NSString class]] ? dict[@"url"] : nil;
    NSURL *url = urlStr.length > 0 ? [NSURL URLWithString:urlStr] : nil;
    if (!url) {
      SXSendHTTPResponse(cfd, 400, "Bad Request", "{\"error\":\"missing url\"}");
      return;
    }
    double reqW = [dict[@"width"] isKindOfClass:[NSNumber class]] ? [dict[@"width"] doubleValue] : 380.0;
    double reqH = [dict[@"height"] isKindOfClass:[NSNumber class]] ? [dict[@"height"] doubleValue] : 600.0;
    double reqL = [dict[@"left"] isKindOfClass:[NSNumber class]] ? [dict[@"left"] doubleValue] : -1.0;
    double reqT = [dict[@"top"] isKindOfClass:[NSNumber class]] ? [dict[@"top"] doubleValue] : -1.0;
    __block long long popWinId = -1;
    __block double outLeft = 0, outTop = 0, outW = reqW, outH = reqH;
    void (^openBlock)(void) = ^{
      NSWindow *win = [self openPopoutWindowReturningWindowForExtensionID:extId
                                                                    url:url
                                                                  width:(CGFloat)reqW
                                                                 height:(CGFloat)reqH
                                                                   left:(CGFloat)reqL
                                                                    top:(CGFloat)reqT];
      if (win) {
        popWinId = -1000000000LL - (long long)win.windowNumber;
        NSRect wf = win.frame;
        NSScreen *primaryScreen = NSScreen.screens.firstObject ?: NSScreen.mainScreen;
        CGFloat primaryH = primaryScreen ? primaryScreen.frame.size.height : 900.0;
        outLeft = wf.origin.x;
        outTop = MAX(0.0, primaryH - NSMaxY(wf));
        outW = wf.size.width;
        outH = wf.size.height;
      }
    };
    if (NSThread.isMainThread) {
      openBlock();
    } else {
      dispatch_sync(dispatch_get_main_queue(), openBlock);
    }
    NSDictionary *resp = @{
      @"ok" : @(popWinId <= -1000000000LL),
      @"id" : @(popWinId),
      @"url" : urlStr ?: @"",
      @"left" : @((long long)std::llround(outLeft)),
      @"top" : @((long long)std::llround(outTop)),
      @"width" : @((long long)std::llround(outW)),
      @"height" : @((long long)std::llround(outH)),
    };
    NSData *outData = [NSJSONSerialization dataWithJSONObject:resp options:0 error:nil];
    std::string json = outData ? std::string((const char *)outData.bytes, outData.length) : "{\"ok\":false}";
    SXSendHTTPResponse(cfd, 200, "OK", json);
    return;
  }

  if (method == "POST" && path == "/real-tab") {
    NSData *jsonData = [NSData dataWithBytes:body.data() length:body.size()];
    NSDictionary *dict = [NSJSONSerialization JSONObjectWithData:jsonData options:0 error:nil];
    if ([dict isKindOfClass:[NSDictionary class]]) {
      NSNumber *tidNum = [dict[@"tabId"] isKindOfClass:[NSNumber class]] ? dict[@"tabId"] : nil;
      NSString *urlStr = [dict[@"url"] isKindOfClass:[NSString class]] ? dict[@"url"] : nil;
      BOOL isIncog = [dict[@"incognito"] isKindOfClass:[NSNumber class]] ? [dict[@"incognito"] boolValue] : NO;
      int tid = tidNum ? [tidNum intValue] : -1;
      if (tid > 0 && urlStr.length > 0) {
        std::string normURL, host;
        NSURL *u = [NSURL URLWithString:urlStr];
        if (SXExtractNormalizedBadgeURL(u, &normURL, &host)) {
          std::string prefix = isIncog ? "1|" : "0|";
          std::lock_guard<std::mutex> lock(_bridgeMutex);
          // A badge groups pages by host. Extension messages must target a specific document.
          const std::string key = prefix + urlStr.UTF8String;
          auto previous = _urlByRealTabId.find(tid);
          if (previous != _urlByRealTabId.end()) {
            auto old = _realTabIdByURL.find(previous->second);
            if (old != _realTabIdByURL.end() && old->second == tid) _realTabIdByURL.erase(old);
          }
          _urlByRealTabId[tid] = key;
          _realTabIdByURL[key] = tid;
        }
      }
    }
    SXSendHTTPResponse(cfd, 200, "OK", "{\"ok\":true}");
    return;
  }

  if (method == "GET" && path == "/active-tab") {
    uint64_t seq = 0;
    int tid = 1;
    int realTid = -1;
    bool incog = false;
    std::string urlStr;
    std::string titleStr;
    NSMutableArray<NSNumber *> *knownIds = [NSMutableArray array];
    {
      std::lock_guard<std::mutex> lock(_bridgeMutex);
      seq = _activeTabSeq;
      tid = _activeTabId;
      incog = _activeTabIncognito;
      if ((!incog || _privateExtensionDirs.count(bridgeDir)) && SXCanReportPage(patterns, _activeTabURL)) {
        urlStr = _activeTabURL;
        titleStr = _activeTabTitle;
      } else {
        tid = 0;
        incog = false;
      }
      realTid = [self lockedResolvedRealTabIdForURLString:urlStr incognito:incog];
      std::unordered_set<int> seen;
      for (const auto &kv : _realTabIdByURL) {
        if (kv.first.rfind("1|", 0) == 0 && !_privateExtensionDirs.count(bridgeDir)) continue;
        if (kv.second > 0 && seen.insert(kv.second).second) [knownIds addObject:@(kv.second)];
      }
    }
    NSDictionary *resp = @{
      @"tabSeq" : @(seq),
      @"activeTabId" : @(tid),
      @"realActiveTabId" : @(realTid),
      @"knownRealTabIds" : knownIds,
      @"activeTabIncognito" : @(incog),
      @"activeTabUrl" : [NSString stringWithUTF8String:urlStr.c_str()] ?: @"",
      @"activeTabTitle" : [NSString stringWithUTF8String:titleStr.c_str()] ?: @"",
    };
    NSData *outData = [NSJSONSerialization dataWithJSONObject:resp options:0 error:nil];
    std::string json = outData ? std::string((const char *)outData.bytes, outData.length) : "{}";
    SXSendHTTPResponse(cfd, 200, "OK", json);
    return;
  }

  if (method == "GET" && path == "/snapshot") {
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    __block NSData *pngData = nil;
    dispatch_async(dispatch_get_main_queue(), ^{
      SXBrowserTab *activeTab = SXFindActiveVisibleTab();
      if (!activeTab || activeTab.isPrivateBrowsing ||
          !SXCanReportPage(patterns, activeTab.currentURL.absoluteString.UTF8String ?: "")) {
        dispatch_semaphore_signal(sem);
        return;
      }
      [activeTab captureSnapshotWithCompletion:^(NSImage * _Nullable image) {
        if (image) {
          CGImageRef cgImg = [image CGImageForProposedRect:NULL context:nil hints:nil];
          if (cgImg) {
            NSBitmapImageRep *rep = [[NSBitmapImageRep alloc] initWithCGImage:cgImg];
            pngData = [rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
          }
        }
        dispatch_semaphore_signal(sem);
      }];
    });
    dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(5 * NSEC_PER_SEC)));
    if (pngData.length > 0) {
      // (No caller-chosen output path: writing a screenshot to an arbitrary /tmp location is not exposed to extensions.)
      NSDictionary *ok = @{@"ok" : @YES, @"bytes" : @(pngData.length)};
      NSData *jd = [NSJSONSerialization dataWithJSONObject:ok options:0 error:nil];
      std::string json = jd ? std::string((const char *)jd.bytes, jd.length) : "{\"ok\":true}";
      SXSendHTTPResponse(cfd, 200, "OK", json);
    } else {
      SXSendHTTPResponse(cfd, 500, "Internal Server Error", "{\"ok\":false}");
    }
    return;
  }

  // Popouts of the calling extension (chrome.tabs/windows cannot see them): list, focus, close.
  if ((method == "GET" && path == "/popouts") || (method == "POST" && path == "/popout-action")) {
    NSString *extId = nil;
    NSDictionary *dict = nil;
    if (method == "GET") {
      extId = [NSString stringWithUTF8String:SXQueryParam(query, "extId").c_str()];
    } else {
      NSData *jsonData = [NSData dataWithBytes:body.data() length:body.size()];
      dict = [NSJSONSerialization JSONObjectWithData:jsonData options:0 error:nil];
      if ([dict isKindOfClass:[NSDictionary class]] && [dict[@"extId"] isKindOfClass:[NSString class]]) extId = dict[@"extId"];
    }
    extId = extId.lowercaseString;
    if (extId.length == 0 ||
        !SXBridgeExtIdBelongsToCaller(self, extId, [NSString stringWithUTF8String:bridgeDir.c_str()])) {
      SXSendHTTPResponse(cfd, 403, "Forbidden", "{\"error\":\"extId does not belong to caller\"}");
      return;
    }
    NSInteger wantId = [dict[@"id"] isKindOfClass:[NSNumber class]] ? [dict[@"id"] integerValue] : -1;
    NSString *action = [dict[@"action"] isKindOfClass:[NSString class]] ? dict[@"action"] : @"";
    __block NSMutableArray *list = [NSMutableArray array];
    void (^work)(void) = ^{
      for (NSWindow *win in [self.popoutWindows copy]) {
        NSString *u = [self.popoutURLs objectForKey:win];
        if (![[NSURL URLWithString:u ?: @""].host.lowercaseString isEqualToString:extId]) continue;
        if (wantId < 0) {
          [list addObject:@{@"id" : @(win.windowNumber), @"url" : u ?: @""}];
        } else if (win.windowNumber == wantId) {
          if ([action isEqualToString:@"close"]) {
            [self closePopoutWindow:win];
          } else if ([action isEqualToString:@"focus"]) {
            [win makeKeyAndOrderFront:nil];
          }
        }
      }
    };
    if (NSThread.isMainThread) work(); else dispatch_sync(dispatch_get_main_queue(), work);
    NSData *out = [NSJSONSerialization dataWithJSONObject:@{@"popouts" : list} options:0 error:nil];
    std::string outStr(out ? (const char *)out.bytes : "{}", out ? out.length : 2);
    SXSendHTTPResponse(cfd, 200, "OK", outStr.c_str());
    return;
  }

  if (method == "GET" && path == "/events") {
    std::string extId = SXQueryParam(query, "extId");
    for (char &c : extId) {
      if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    }
    if (extId.empty()) {
      SXSendHTTPResponse(cfd, 400, "Bad Request", "{\"error\":\"missing extId\"}");
      return;
    }
    if (!SXBridgeExtIdBelongsToCaller(self, [NSString stringWithUTF8String:extId.c_str()],
                                       [NSString stringWithUTF8String:bridgeDir.c_str()])) {
      SXSendHTTPResponse(cfd, 403, "Forbidden", "{\"error\":\"extId does not belong to caller\"}");
      return;
    }
    std::string seqStr = SXQueryParam(query, "tabSeq");
    uint64_t clientTabSeq = seqStr.empty() ? 0 : (uint64_t)strtoull(seqStr.c_str(), nullptr, 10);

    std::vector<std::string> clicks;
    NSMutableArray<NSString *> *commands = [NSMutableArray array];
    std::vector<long long> removedWinIds;
    uint64_t outTabSeq = 0;
    int outActiveTabId = 1;
    int outRealActiveTabId = -1;
    bool outActiveTabIncognito = false;
    std::string outActiveTabURL;
    std::string outActiveTabTitle;
    bool hasTabChange = false;
    {
      std::unique_lock<std::mutex> lock(_bridgeMutex);
      auto predicate = [&]() {
        if (!_bridgeRunning.load()) return true;
        if (_activeTabSeq > clientTabSeq) return true;
        if (_pendingCommands.count(extId)) return true;
        auto it = _pendingMenuClicks.find(extId);
        if (it != _pendingMenuClicks.end() && !it->second.empty()) return true;
        auto rit = _pendingWindowRemovals.find(extId);
        return rit != _pendingWindowRemovals.end() && !rit->second.empty();
      };
      _bridgeCV.wait_for(lock, std::chrono::seconds(20), predicate);
      auto pending = _pendingCommands.find(extId);
      if (pending != _pendingCommands.end()) {
        if (!_activeTabIncognito || _privateExtensionDirs.count(bridgeDir)) {
          const auto now = std::chrono::steady_clock::now();
          for (const auto &command : pending->second) {
            if (command.expires > now) [commands addObject:@(command.name.c_str())];
          }
        }
        _pendingCommands.erase(pending);
      }
      auto it = _pendingMenuClicks.find(extId);
      if (it != _pendingMenuClicks.end()) {
        while (!it->second.empty()) {
          clicks.push_back(std::move(it->second.front()));
          it->second.pop_front();
        }
      }
      auto rit = _pendingWindowRemovals.find(extId);
      if (rit != _pendingWindowRemovals.end()) {
        while (!rit->second.empty()) {
          removedWinIds.push_back(rit->second.front());
          rit->second.pop_front();
        }
      }
      if (_activeTabSeq > clientTabSeq || commands.count) {
        hasTabChange = true;
        outTabSeq = _activeTabSeq;
        // Recheck under the lock after the long poll, including revocation.
        outActiveTabId = 0;
        if ((!_activeTabIncognito || _privateExtensionDirs.count(bridgeDir)) &&
            SXCanReportPage(patterns, _activeTabURL)) {
          outActiveTabId = _activeTabId;
          outActiveTabIncognito = _activeTabIncognito;
          outActiveTabURL = _activeTabURL;
          outActiveTabTitle = _activeTabTitle;
          outRealActiveTabId = [self lockedResolvedRealTabIdForURLString:_activeTabURL incognito:_activeTabIncognito];
        }
      }
    }
    if (clicks.empty() && removedWinIds.empty() && !hasTabChange) {
      SXSendHTTPResponse(cfd, 204, "No Content", "");
      return;
    }
    NSMutableDictionary *respObj = [NSMutableDictionary dictionary];
    if (commands.count) respObj[@"commands"] = commands;
    if (!clicks.empty()) {
      NSMutableArray *parsedClicks = [NSMutableArray arrayWithCapacity:clicks.size()];
      for (const std::string &cs : clicks) {
        NSData *cd = [NSData dataWithBytes:cs.data() length:cs.size()];
        id obj = [NSJSONSerialization JSONObjectWithData:cd options:0 error:nil];
        if (obj) [parsedClicks addObject:obj];
      }
      respObj[@"clicks"] = parsedClicks;
    }
    if (!removedWinIds.empty()) {
      NSMutableArray *arr = [NSMutableArray arrayWithCapacity:removedWinIds.size()];
      for (long long wid : removedWinIds) [arr addObject:@(wid)];
      respObj[@"removedWindows"] = arr;
    }
    if (hasTabChange) {
      respObj[@"tabSeq"] = @(outTabSeq);
      respObj[@"activeTabId"] = @(outActiveTabId);
      respObj[@"realActiveTabId"] = @(outRealActiveTabId);
      respObj[@"activeTabIncognito"] = @(outActiveTabIncognito);
      respObj[@"activeTabUrl"] = [NSString stringWithUTF8String:outActiveTabURL.c_str()] ?: @"";
      respObj[@"activeTabTitle"] = [NSString stringWithUTF8String:outActiveTabTitle.c_str()] ?: @"";
    }
    NSData *outData = [NSJSONSerialization dataWithJSONObject:respObj options:0 error:nil];
    std::string json = outData ? std::string((const char *)outData.bytes, outData.length) : "{}";
    SXSendHTTPResponse(cfd, 200, "OK", json);
    return;
  }

  SXSendHTTPResponse(cfd, 404, "Not Found", "{\"error\":\"not_found\"}");
}

- (void)scheduleThrottledExtensionsNotify {
  if (_badgeNotifyPending.exchange(true)) {
    return;
  }
  __weak SXExtensionManager *weakSelf = self;
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.045 * NSEC_PER_SEC)),
                 dispatch_get_main_queue(), ^{
                   SXExtensionManager *strongSelf = weakSelf;
                   if (!strongSelf) return;
                   strongSelf->_badgeNotifyPending.store(false);
                   [[SXEngineRuntime sharedRuntime] notifyExtensionsUpdated];
                 });
}

- (void)ingestBridgeBadgePayload:(NSDictionary *)payload {
  NSString *extId = [payload[@"extId"] isKindOfClass:[NSString class]] ? [payload[@"extId"] lowercaseString] : nil;
  if (extId.length == 0) return;

  BOOL hasTabId = [payload[@"tabId"] isKindOfClass:[NSNumber class]];
  int tabId = hasTabId ? [payload[@"tabId"] intValue] : -1;
  NSString *tabUrlStr = [payload[@"tabUrl"] isKindOfClass:[NSString class]] ? payload[@"tabUrl"] : nil;
  std::string normURL;
  std::string host;
  BOOL hasValidWebURL = NO;
  if (tabUrlStr.length > 0) {
    NSURL *u = [NSURL URLWithString:tabUrlStr];
    hasValidWebURL = SXExtractNormalizedBadgeURL(u, &normURL, &host);
  }

  BOOL hasText = payload[@"text"] != nil && payload[@"text"] != [NSNull null];
  NSString *textStr = hasText ? [NSString stringWithFormat:@"%@", payload[@"text"]] : nil;
  if ([textStr isEqualToString:@"<<declarativeNetRequestActionCount>>"]) {
    // Chromium's internal DNR placeholder sentinel; not a real visible badge count.
    return;
  }
  BOOL hasColor = payload[@"color"] != nil && payload[@"color"] != [NSNull null];
  NSString *colorKey = nil;
  if (hasColor) {
    NSData *cData = [NSJSONSerialization dataWithJSONObject:@{@"c" : payload[@"color"]} options:0 error:nil];
    if (cData) {
      colorKey = [[NSString alloc] initWithData:cData encoding:NSUTF8StringEncoding];
    }
  }

  BOOL changed = NO;
  {
    std::lock_guard<std::mutex> lock(_bridgeMutex);
    SXLiveBadgeState &st = _liveBadges[extId.UTF8String];
    if (hasText) {
      std::string t = textStr.UTF8String;
      if (hasValidWebURL) {
        if (st.urlText[normURL] != t || st.hostText[host] != t) changed = YES;
        st.urlText[normURL] = t;
        st.hostText[host] = t;
        if (hasTabId && tabId >= 0) {
          st.tabText.erase(tabId);
        }
      } else if (hasTabId && tabId >= 0) {
        if (st.tabText[tabId] != t) changed = YES;
        st.tabText[tabId] = t;
      } else {
        if (!st.hasGlobalText || st.globalText != t) changed = YES;
        st.hasGlobalText = true;
        st.globalText = t;
      }
    }
    if (colorKey.length > 0) {
      std::string cs = colorKey.UTF8String;
      if (hasValidWebURL) {
        if (st.urlColorSpec[normURL] != cs) changed = YES;
        st.urlColorSpec[normURL] = cs;
        st.hostColorSpec[host] = cs;
        if (hasTabId && tabId >= 0) {
          st.tabColorSpec.erase(tabId);
        }
      } else if (hasTabId && tabId >= 0) {
        if (st.tabColorSpec[tabId] != cs) changed = YES;
        st.tabColorSpec[tabId] = cs;
      } else {
        if (st.globalColorSpec != cs) changed = YES;
        st.globalColorSpec = cs;
      }
    }
  }
  if (changed && hasText) {
    NSLog(@"[Safarium] Extension badge update: %@ text='%@' url='%@' tabId=%d",
          extId, textStr ?: @"", tabUrlStr ?: @"(global)", tabId);
  }
  if (changed) {
    [self scheduleThrottledExtensionsNotify];
  }
}

- (void)ingestBridgeMenusPayload:(NSDictionary *)payload {
  NSString *extId = [payload[@"extId"] isKindOfClass:[NSString class]] ? [payload[@"extId"] lowercaseString] : nil;
  NSArray *rawItems = [payload[@"items"] isKindOfClass:[NSArray class]] ? payload[@"items"] : nil;
  if (extId.length == 0 || !rawItems) return;

  NSMutableDictionary<NSString *, NSMutableArray<NSDictionary *> *> *childrenByParent = [NSMutableDictionary dictionary];
  NSMutableArray<NSDictionary *> *roots = [NSMutableArray array];

  for (id obj in rawItems) {
    if (![obj isKindOfClass:[NSDictionary class]]) continue;
    NSDictionary *d = (NSDictionary *)obj;
    NSString *iid = [d[@"id"] isKindOfClass:[NSString class]] ? d[@"id"] : [NSString stringWithFormat:@"%@", d[@"id"] ?: @""];
    if (!iid.length) continue;
    NSString *pid = ([d[@"parentId"] isKindOfClass:[NSString class]] && [(NSString *)d[@"parentId"] length] > 0)
                        ? d[@"parentId"]
                        : nil;
    if (pid) {
      NSMutableArray *arr = childrenByParent[pid];
      if (!arr) {
        arr = [NSMutableArray array];
        childrenByParent[pid] = arr;
      }
      [arr addObject:d];
    } else {
      [roots addObject:d];
    }
  }

  NSArray<SXExtensionContextMenuItem *> *tree = SXBuildContextMenuTree(roots, childrenByParent, 0);
  // If an extension wraps all its items under a single top-level root item (e.g. Bitwarden's "Bitwarden" root),
  // unwrap that root so our "<Extension Name> >" submenu displays its children directly like Safari!
  if (tree.count == 1 && !tree.firstObject.isSeparator && tree.firstObject.children.count > 0) {
    tree = tree.firstObject.children;
  }

  NSLog(@"[Safarium] Extension menus update: %@ count=%lu", extId, (unsigned long)tree.count);
  dispatch_async(dispatch_get_main_queue(), ^{
    self.liveContextMenus[extId] = tree;
  });
}

- (void)notifyActiveTabChanged {
  SXBrowserTab *authPopupTab = SXFindActiveAuthPopupTab();
  int nextTabId = 1;
  bool nextIncognito = false;
  NSString *urlStr = @"";
  NSString *titleStr = @"";
  if (authPopupTab) {
    nextTabId = [authPopupTab authPopupBrowserIdentifier];
    if (nextTabId <= 0) nextTabId = [authPopupTab chromiumBrowserIdentifier];
    nextIncognito = [authPopupTab isPrivateBrowsing] ? true : false;
    urlStr = authPopupTab.activeAuthPopupURL.absoluteString ?: @"";
    titleStr = authPopupTab.authPopupWindow.title ?: authPopupTab.activeAuthPopupURL.host ?: @"";
  } else {
    SXBrowserTab *activeTab = SXFindActiveVisibleTab();
    nextTabId = activeTab ? [activeTab chromiumBrowserIdentifier] : 1;
    nextIncognito = activeTab ? ([activeTab isPrivateBrowsing] ? true : false) : false;
    urlStr = activeTab.currentURL.absoluteString ?: @"";
    titleStr = activeTab.title ?: @"";
  }
  if (nextTabId <= 0) nextTabId = 1;
  std::string nextURL = urlStr.UTF8String;
  std::string nextTitle = titleStr.UTF8String;
  bool changed = false;
  {
    std::lock_guard<std::mutex> lock(_bridgeMutex);
    if (nextURL != _activeTabURL || nextTabId != _activeTabId || nextIncognito != _activeTabIncognito) {
      // A delayed autofill command must never follow a change of document.
      _pendingCommands.clear();
      _activeTabId = nextTabId;
      _activeTabIncognito = nextIncognito;
      _activeTabURL = std::move(nextURL);
      _activeTabTitle = std::move(nextTitle);
      _activeTabSeq += 1;
      changed = true;
    } else if (nextTitle != _activeTabTitle) {
      _activeTabTitle = std::move(nextTitle);
    }
  }
  if (changed) {
    _bridgeCV.notify_all();
  }
  [self scheduleThrottledExtensionsNotify];
}

- (NSArray<SXExtensionContextMenuItem *> *)contextMenuItemsForExtensionID:(NSString *)extensionID {
  if (!extensionID.length) return @[];
  NSArray<SXExtensionContextMenuItem *> *items = self.liveContextMenus[[extensionID lowercaseString]];
  return items ?: @[];
}

- (void)triggerContextMenuItemWithID:(NSString *)menuItemID
                      forExtensionID:(NSString *)extensionID
                             pageURL:(nullable NSURL *)pageURL {
  NSMutableDictionary *info = [NSMutableDictionary dictionary];
  if (pageURL.absoluteString.length > 0) info[@"pageUrl"] = pageURL.absoluteString;
  [self triggerContextMenuItemWithID:menuItemID forExtensionID:extensionID contextInfo:info];
}

- (void)triggerContextMenuItemWithID:(NSString *)menuItemID
                      forExtensionID:(NSString *)extensionID
                         contextInfo:(nullable NSDictionary<NSString *, id> *)contextInfo {
  if (!menuItemID.length || !extensionID.length) return;
  SXBrowserTab *authPopupTab = SXFindActiveAuthPopupTab();
  NSString *pageUrlFromInfo = [contextInfo[@"pageUrl"] isKindOfClass:[NSString class]] ? contextInfo[@"pageUrl"] : nil;
  NSString *urlStr = @"";
  int tabId = -1;
  if (authPopupTab) {
    urlStr = pageUrlFromInfo.length ? pageUrlFromInfo : (authPopupTab.activeAuthPopupURL.absoluteString ?: @"");
    tabId = [authPopupTab authPopupBrowserIdentifier];
    if (tabId <= 0) tabId = [authPopupTab chromiumBrowserIdentifier];
  } else {
    SXBrowserTab *activeTab = SXFindActiveVisibleTab();
    urlStr = pageUrlFromInfo.length ? pageUrlFromInfo : (activeTab.currentURL.absoluteString ?: @"");
    tabId = activeTab ? [activeTab chromiumBrowserIdentifier] : -1;
  }
  NSMutableDictionary *evt = [NSMutableDictionary dictionaryWithDictionary:contextInfo ?: @{}];
  evt[@"menuItemId"] = menuItemID;
  evt[@"pageUrl"] = urlStr;
  evt[@"tabId"] = @(tabId);
  NSData *jsonData = [NSJSONSerialization dataWithJSONObject:evt options:0 error:nil];
  if (!jsonData) return;
  std::string jsonStr((const char *)jsonData.bytes, jsonData.length);
  std::string key = [extensionID lowercaseString].UTF8String;
  {
    std::lock_guard<std::mutex> lock(_bridgeMutex);
    _pendingMenuClicks[key].push_back(std::move(jsonStr));
  }
  _bridgeCV.notify_all();
}

- (void)configureWithProfileDirectory:(NSString *)profileDirectory {
  self.profileRootDir = profileDirectory;
  self.extensionsRootDir =
      [profileDirectory stringByAppendingPathComponent:@"SafariumExtensions"];
  self.registryFilePath =
      [self.extensionsRootDir stringByAppendingPathComponent:@"registry.json"];
  [[NSFileManager defaultManager] createDirectoryAtPath:self.extensionsRootDir
                            withIntermediateDirectories:YES
                                             attributes:nil
                                                  error:nil];
  [self startBridgeServerIfNeeded];
  [self loadRegistryFromDisk];
}

- (void)invalidateStaleServiceWorkerScriptCache {
  if (!self.profileRootDir.length) return;
  NSFileManager *fm = [NSFileManager defaultManager];
  // Clear ONLY Chromium's compiled Service Worker script cache & SW registration DB so modified
  // MV3 service workers reload fresh from disk. Never touches IndexedDB, Local Extension Settings,
  // Sync Extension Settings, or Preferences (extension logins/vaults stay 100% intact).
  NSArray<NSString *> *relPaths = @[
    @"Default/Service Worker/ScriptCache",
    @"Default/Service Worker/Database",
    @"Service Worker/ScriptCache",
    @"Service Worker/Database"
  ];
  for (NSString *rel in relPaths) {
    NSString *abs = [self.profileRootDir stringByAppendingPathComponent:rel];
    if ([fm fileExistsAtPath:abs]) {
      NSError *err = nil;
      if ([fm removeItemAtPath:abs error:&err]) {
        NSLog(@"[Safarium] Cleared stale SW cache: %@", rel);
      }
    }
  }
}

- (BOOL)hasActivePasskeyExtension {
  return _hasActivePasskeyExtension.load(std::memory_order_acquire) ? YES : NO;
}

- (void)refreshPasskeyExtensionFlag {
  bool active = false;
  NSFileManager *fm = [NSFileManager defaultManager];
  std::lock_guard<std::mutex> lock(_bridgeMutex);
  for (NSDictionary *entry in self.registryEntries) {
    if (entry[@"enabled"] && ![entry[@"enabled"] boolValue]) continue;
    NSString *path = entry[@"path"];
    if (![path isKindOfClass:NSString.class] || !path.length) continue;
    NSString *canon = path.stringByStandardizingPath.stringByResolvingSymlinksInPath;
    if (_passkeyExtensionDirs.count(canon.UTF8String) > 0 ||
        [fm fileExistsAtPath:[canon stringByAppendingPathComponent:@"content/fido2-page-script.js"]]) {
      active = true;
      break;
    }
  }
  _hasActivePasskeyExtension.store(active, std::memory_order_release);
}

- (void)refreshPrivateExtensionAccess {
  std::unordered_set<std::string> allowed;
  for (NSDictionary *entry in self.registryEntries) {
    if (![entry[@"allowInPrivate"] boolValue] || (entry[@"enabled"] && ![entry[@"enabled"] boolValue])) continue;
    NSString *path = entry[@"path"];
    if (![path isKindOfClass:NSString.class] || !path.length) continue;
    allowed.insert(path.stringByStandardizingPath.stringByResolvingSymlinksInPath.UTF8String);
  }
  [self refreshPasskeyExtensionFlag];
  {
    std::lock_guard<std::mutex> lock(_bridgeMutex);
    if (allowed == _privateExtensionDirs) return;
    _privateExtensionDirs.swap(allowed);
    _pendingCommands.clear();
    ++_activeTabSeq;
  }
  _bridgeCV.notify_all();
}

- (void)loadRegistryFromDisk {
  [self.registryEntries removeAllObjects];
  NSData *data = [NSData dataWithContentsOfFile:self.registryFilePath];
  if (data) {
    id parsed = [NSJSONSerialization JSONObjectWithData:data
                                                options:NSJSONReadingMutableContainers
                                                  error:nil];
    if ([parsed isKindOfClass:[NSArray class]]) {
      NSFileManager *fm = [NSFileManager defaultManager];
      for (id obj in (NSArray *)parsed) {
        if (![obj isKindOfClass:[NSMutableDictionary class]]) continue;
        NSString *path = obj[@"path"];
        if (path.length == 0) continue;
        NSString *manifest = [path stringByAppendingPathComponent:@"manifest.json"];
        NSString *backup = [path stringByAppendingString:@".described-backup"];
        if ([path hasPrefix:self.extensionsRootDir] && ![fm fileExistsAtPath:manifest] &&
            [fm fileExistsAtPath:[backup stringByAppendingPathComponent:@"safarium-described-extension.json"]]) {
          [fm removeItemAtPath:path error:nil];
          [fm moveItemAtPath:backup toPath:path error:nil];
        }
        if ([fm fileExistsAtPath:manifest]) {
          [self.registryEntries addObject:obj];
        }
      }
    }
  }
  [self refreshPrivateExtensionAccess];
}

- (void)saveRegistryToDisk {
  if (!self.registryFilePath.length) return;
  NSData *data = [NSJSONSerialization dataWithJSONObject:self.registryEntries
                                                 options:NSJSONWritingPrettyPrinted
                                                   error:nil];
  if (data) {
    if ([data writeToFile:self.registryFilePath atomically:YES]) [self refreshPrivateExtensionAccess];
  }
}

- (NSArray<NSString *> *)prepareStartupDirectories:(NSMutableArray<NSString *> *)changedIDs
                                       managedOnly:(BOOL)managedOnly {
  NSString *root = self.extensionsRootDir.stringByResolvingSymlinksInPath;
  NSMutableArray<NSString *> *dirs = [NSMutableArray array];
  NSFileManager *fm = [NSFileManager defaultManager];

  for (NSDictionary *entry in self.registryEntries) {
    BOOL enabled = entry[@"enabled"] ? [entry[@"enabled"] boolValue] : YES;
    NSString *path = entry[@"path"];
    if (enabled && path.length > 0 &&
        [fm fileExistsAtPath:[path stringByAppendingPathComponent:@"manifest.json"]]) {
      NSString *eid = entry[@"extensionID"];
      BOOL managed = [path.stringByResolvingSymlinksInPath.stringByDeletingLastPathComponent isEqual:root];
      if ((!managedOnly || managed) && [self ensureServiceWorkerBridgeInDirectory:path]) {
        [changedIDs addObject:[eid isKindOfClass:NSString.class] ? eid : @""];
      }
      [dirs addObject:path];
      if ([eid isKindOfClass:[NSString class]] && eid.length == 32) {
        [self.nativelyLoadedIDs addObject:[eid lowercaseString]];
      }
    }
  }
  return dirs;
}

- (NSArray<NSString *> *)startupExtensionDirectories {
  NSMutableArray *changed = [NSMutableArray array];
  NSArray *dirs = [self prepareStartupDirectories:changed managedOnly:NO];
  NSString *currentSig = [NSString stringWithFormat:@"V24:%u:%s", (unsigned)_bridgePort, _bridgeToken.c_str()];
  NSString *sigPath = self.extensionsRootDir.length
                          ? [self.extensionsRootDir stringByAppendingPathComponent:@".bridge_sig"]
                          : nil;
  NSString *savedSig = sigPath ? [NSString stringWithContentsOfFile:sigPath encoding:NSUTF8StringEncoding error:nil] : nil;
  if (changed.count || ![savedSig isEqualToString:currentSig]) {
    _clearedSWCacheThisLaunch = YES;
    [self invalidateStaleServiceWorkerScriptCache];
    if (sigPath) {
      [currentSig writeToFile:sigPath atomically:YES encoding:NSUTF8StringEncoding error:nil];
    }
  }
  return dirs;
}

- (nullable SXExtensionItem *)buildItemFromEntry:(NSDictionary *)entry {
  return [self buildItemFromEntry:entry forTab:SXFindFrontmostShownTab()];
}

- (nullable SXExtensionItem *)buildItemFromEntry:(NSDictionary *)entry
                                          forTab:(nullable SXBrowserTab *)activeTab {
  NSString *dir = entry[@"path"];
  if (!dir.length) return nil;
  NSDictionary *manifest = SXReadManifestInDirectory(dir);
  if (!manifest) return nil;

  NSDictionary *action = manifest[@"action"];
  if (![action isKindOfClass:[NSDictionary class]]) action = manifest[@"browser_action"];
  if (![action isKindOfClass:[NSDictionary class]]) action = manifest[@"page_action"];
  if (![action isKindOfClass:[NSDictionary class]]) action = @{};

  NSString *extID = entry[@"extensionID"];
  if (![extID isKindOfClass:[NSString class]] || extID.length != 32) {
    NSString *keyB64 = manifest[@"key"];
    if ([keyB64 isKindOfClass:[NSString class]] && keyB64.length > 0) {
      NSData *keyData = [[NSData alloc] initWithBase64EncodedString:keyB64
                                                            options:NSDataBase64DecodingIgnoreUnknownCharacters];
      if (keyData.length > 0) {
        extID = SXChromiumIDFromBytes(keyData.bytes, keyData.length);
      }
    }
    if (extID.length != 32) {
      extID = SXChromiumIDFromPath(dir);
    }
  }

  NSString *storeID = [entry[@"storeID"] isKindOfClass:[NSString class]] ? entry[@"storeID"] : nil;
  NSString *rawName = action[@"default_title"] ?: manifest[@"name"] ?: [dir lastPathComponent];
  NSString *name = SXResolveLocalizedMessage(dir, manifest, rawName);
  if (name.length == 0) name = [dir lastPathComponent];
  NSString *version = [manifest[@"version"] isKindOfClass:[NSString class]] ? manifest[@"version"] : @"1.0";
  NSString *desc = [manifest[@"description"] isKindOfClass:[NSString class]]
                       ? SXResolveLocalizedMessage(dir, manifest, manifest[@"description"])
                       : nil;

  NSString *iconPath = SXPickBestIconPath(dir, action[@"default_icon"])
                           ?: SXPickBestIconPath(dir, manifest[@"icons"]);
  NSImage *icon = iconPath ? SXCachedExtensionIcon(iconPath) : nil;

  NSURL *popupURL = nil;
  if ([action[@"default_popup"] isKindOfClass:[NSString class]]) {
    NSString *relPopup = [(NSString *)action[@"default_popup"]
        stringByTrimmingCharactersInSet:[NSCharacterSet characterSetWithCharactersInString:@"/"]];
    if (relPopup.length > 0) {
      NSString *urlStr = [NSString stringWithFormat:@"chrome-extension://%@/%@", extID, relPopup];
      popupURL = [NSURL URLWithString:urlStr];
    }
  }

  BOOL enabled = entry[@"enabled"] ? [entry[@"enabled"] boolValue] : YES;
  BOOL allowInPrivate = entry[@"allowInPrivate"] ? [entry[@"allowInPrivate"] boolValue] : NO;

  NSString *badgeText = nil;
  NSColor *badgeColor = nil;
  {
    int activeTabId = activeTab ? [activeTab chromiumBrowserIdentifier] : -1;
    std::string activeNormURL;
    std::string activeHost;
    BOOL isActiveWebTab = SXExtractNormalizedBadgeURL(activeTab.currentURL, &activeNormURL, &activeHost);

    std::string key = [extID lowercaseString].UTF8String;
    std::string rawText;
    std::string rawColor;
    {
      std::lock_guard<std::mutex> lock(_bridgeMutex);
      auto it = _liveBadges.find(key);
      if (it != _liveBadges.end()) {
        const SXLiveBadgeState &st = it->second;
        if (isActiveWebTab) {
          bool resolvedText = false;
          auto uit = st.urlText.find(activeNormURL);
          if (uit != st.urlText.end()) {
            rawText = uit->second;
            resolvedText = true;
          } else if (activeTabId >= 0) {
            auto tit = st.tabText.find(activeTabId);
            if (tit != st.tabText.end()) {
              rawText = tit->second;
              resolvedText = true;
            }
          }
          if (!resolvedText) {
            auto hit = st.hostText.find(activeHost);
            if (hit != st.hostText.end()) {
              rawText = hit->second;
              resolvedText = true;
            }
          }
          if (!resolvedText && st.hasGlobalText) {
            rawText = st.globalText;
          }

          bool resolvedColor = false;
          auto ucit = st.urlColorSpec.find(activeNormURL);
          if (ucit != st.urlColorSpec.end()) {
            rawColor = ucit->second;
            resolvedColor = true;
          } else if (activeTabId >= 0) {
            auto tcit = st.tabColorSpec.find(activeTabId);
            if (tcit != st.tabColorSpec.end()) {
              rawColor = tcit->second;
              resolvedColor = true;
            }
          }
          if (!resolvedColor) {
            auto hcit = st.hostColorSpec.find(activeHost);
            if (hcit != st.hostColorSpec.end()) {
              rawColor = hcit->second;
              resolvedColor = true;
            }
          }
          if (!resolvedColor && !st.globalColorSpec.empty()) {
            rawColor = st.globalColorSpec;
          }
        } else {
          // Non-web page (e.g. Start Page): show ONLY explicit global badges, never leak web-tab counts.
          if (st.hasGlobalText) {
            rawText = st.globalText;
            rawColor = st.globalColorSpec;
          }
        }
      }
    }
    if (!rawText.empty()) {
      badgeText = [NSString stringWithUTF8String:rawText.c_str()];
    }
    if (!rawColor.empty()) {
      NSData *cd = [NSData dataWithBytes:rawColor.data() length:rawColor.size()];
      NSDictionary *parsed = [NSJSONSerialization JSONObjectWithData:cd options:0 error:nil];
      if ([parsed isKindOfClass:[NSDictionary class]]) {
        badgeColor = SXColorFromBadgeSpec(parsed[@"c"]);
      }
    }
  }

  return [[SXExtensionItem alloc] initWithExtensionID:extID
                                              storeID:storeID
                                                 name:name
                                              version:version
                                 extensionDescription:desc
                                                 icon:icon
                                            badgeText:badgeText
                                           badgeColor:badgeColor
                                             popupURL:popupURL
                                          installPath:dir
                                              enabled:enabled
                                       allowInPrivate:allowInPrivate];
}

- (NSArray<SXExtensionItem *> *)installedExtensions {
  return [self installedExtensionsForTab:SXFindFrontmostShownTab()];
}

- (NSArray<SXExtensionItem *> *)installedExtensionsForTab:(nullable SXBrowserTab *)tab {
  NSMutableArray<SXExtensionItem *> *items = [NSMutableArray array];
  for (NSDictionary *entry in [self.registryEntries copy]) {
    SXExtensionItem *item = [self buildItemFromEntry:entry forTab:tab];
    if (item) {
      [items addObject:item];
    }
  }
  return items;
}

- (nullable SXExtensionItem *)extensionWithIDOrStoreID:(NSString *)identifier {
  if (!identifier.length) return nil;
  NSString *lower = [identifier lowercaseString];
  for (SXExtensionItem *item in [self installedExtensions]) {
    if ([[item.extensionID lowercaseString] isEqualToString:lower] ||
        (item.storeID && [[item.storeID lowercaseString] isEqualToString:lower])) {
      return item;
    }
  }
  return nil;
}

- (BOOL)isStoreIDInstalled:(NSString *)storeID {
  return [self extensionWithIDOrStoreID:storeID] != nil;
}

- (BOOL)isStoreIDBusy:(NSString *)storeID {
  if (!storeID.length) return NO;
  return [self.inFlightStoreIDs containsObject:[storeID lowercaseString]];
}

- (void)registerActiveBrowser:(CefRefPtr<CefBrowser>)browser {
  CEF_REQUIRE_UI_THREAD();
  if (!browser) return;
  _liveBrowsers.push_back(browser);
}

- (void)unregisterActiveBrowser:(CefRefPtr<CefBrowser>)browser {
  CEF_REQUIRE_UI_THREAD();
  if (!browser) return;
  int targetId = browser->GetIdentifier();
  _liveBrowsers.erase(
      std::remove_if(_liveBrowsers.begin(), _liveBrowsers.end(),
                     [targetId](const CefRefPtr<CefBrowser>& b) {
                       return !b || b->GetIdentifier() == targetId;
                     }),
      _liveBrowsers.end());
}

- (void)broadcastCWSStateForStoreID:(NSString *)storeID installed:(BOOL)installed {
  if (!storeID.length) return;
  std::string sid = [storeID lowercaseString].UTF8String;
  bool inst = installed ? true : false;
  CefPostTask(TID_UI, CefCreateClosureTask(base::BindOnce(
      [](SXExtensionManager *mgr, std::string s, bool ins) {
        if (!mgr) return;
        for (const auto& b : mgr->_liveBrowsers) {
          if (!b) continue;
          CefRefPtr<CefFrame> f = b->GetMainFrame();
          if (!f || !f->IsValid()) continue;
          std::string u = f->GetURL().ToString();
          if (u.find("chromewebstore.google.com") != std::string::npos ||
              u.find("chrome.google.com/webstore") != std::string::npos) {
            CefRefPtr<CefProcessMessage> reply = CefProcessMessage::Create("sx.cws_state");
            CefRefPtr<CefListValue> rargs = reply->GetArgumentList();
            rargs->SetString(0, s);
            rargs->SetBool(1, ins);
            rargs->SetBool(2, false);
            rargs->SetString(3, "");
            f->SendProcessMessage(PID_RENDERER, reply);
          }
        }
      },
      self, sid, inst)));
}

static BOOL SXURLMatchesExtensionPattern(NSString *urlString, NSString *pattern) {
  if (!urlString.length || !pattern.length) return NO;
  if ([pattern isEqualToString:@"<all_urls>"]) {
    return [urlString hasPrefix:@"http://"] || [urlString hasPrefix:@"https://"];
  }
  NSURL *url = [NSURL URLWithString:urlString];
  NSString *scheme = url.scheme.lowercaseString ?: @"";
  NSString *host = url.host.lowercaseString ?: @"";
  if (![scheme isEqualToString:@"http"] && ![scheme isEqualToString:@"https"]) return NO;

  NSRange sep = [pattern rangeOfString:@"://"];
  if (sep.location == NSNotFound) return NO;
  NSString *patScheme = [[pattern substringToIndex:sep.location] lowercaseString];
  if (![patScheme isEqualToString:@"*"] && ![patScheme isEqualToString:scheme]) return NO;

  NSString *rest = [pattern substringFromIndex:NSMaxRange(sep)];
  NSRange slash = [rest rangeOfString:@"/"];
  NSString *patHost = (slash.location == NSNotFound) ? rest.lowercaseString : [[rest substringToIndex:slash.location] lowercaseString];
  NSString *patPath = (slash.location == NSNotFound) ? @"*" : [rest substringFromIndex:slash.location];

  if (![patHost isEqualToString:@"*"]) {
    if ([patHost hasPrefix:@"*."]) {
      NSString *suffix = [patHost substringFromIndex:2];
      if (![host isEqualToString:suffix] && ![host hasSuffix:[@"." stringByAppendingString:suffix]]) {
        return NO;
      }
    } else if (![host isEqualToString:patHost]) {
      return NO;
    }
  }

  if ([patPath isEqualToString:@"/*"] || [patPath isEqualToString:@"*"]) return YES;
  NSString *urlPath = url.path.length > 0 ? url.path : @"/";
  if (url.query.length > 0) urlPath = [NSString stringWithFormat:@"%@?%@", urlPath, url.query];
  NSPredicate *pred = [NSPredicate predicateWithFormat:@"SELF LIKE %@", patPath];
  return [pred evaluateWithObject:urlPath];
}

static BOOL SXURLMatchesContentScriptEntry(NSString *urlString, NSDictionary *entry) {
  NSArray *matches = [entry[@"matches"] isKindOfClass:[NSArray class]] ? entry[@"matches"] : nil;
  if (!matches.count) return NO;
  BOOL matched = NO;
  for (id p in matches) {
    if ([p isKindOfClass:[NSString class]] && SXURLMatchesExtensionPattern(urlString, (NSString *)p)) {
      matched = YES;
      break;
    }
  }
  if (!matched) return NO;
  NSArray *excludes = [entry[@"exclude_matches"] isKindOfClass:[NSArray class]] ? entry[@"exclude_matches"] : nil;
  for (id p in excludes) {
    if ([p isKindOfClass:[NSString class]] && SXURLMatchesExtensionPattern(urlString, (NSString *)p)) {
      return NO;
    }
  }
  return YES;
}

static BOOL SXIsDescribedExtension(NSString *directory) {
  return [[NSFileManager defaultManager] fileExistsAtPath:
      [directory stringByAppendingPathComponent:@"safarium-described-extension.json"]];
}

- (void)injectManifestContentScriptsForExtensionID:(NSString *)extID directory:(NSString *)dir {
  if (!extID.length || !dir.length || SXIsDescribedExtension(dir)) return;
  NSString *manifestPath = [dir stringByAppendingPathComponent:@"manifest.json"];
  NSData *mdata = [NSData dataWithContentsOfFile:manifestPath];
  if (!mdata) return;
  NSDictionary *manifest = [NSJSONSerialization JSONObjectWithData:mdata options:0 error:nil];
  if (![manifest isKindOfClass:[NSDictionary class]]) return;
  NSArray *contentScripts = [manifest[@"content_scripts"] isKindOfClass:[NSArray class]] ? manifest[@"content_scripts"] : nil;
  if (!contentScripts.count) return;

  NSString *safeExtID = [[extID lowercaseString] stringByReplacingOccurrencesOfString:@"'" withString:@""];
  NSString *dirCopy = [dir copy];
  NSArray *scriptsCopy = [contentScripts copy];
  NSDictionary *regEntry = [self registryEntryForID:extID];
  const bool allowPrivate = regEntry && [regEntry[@"allowInPrivate"] boolValue];

  CefPostTask(TID_UI, CefCreateClosureTask(base::BindOnce(
      [](SXExtensionManager *mgr, NSString *eid, NSString *baseDir, NSArray *csEntries, bool allowInPrivate) {
        if (!mgr) return;
        CefRefPtr<CefRequestContext> globalCtx = CefRequestContext::GetGlobalContext();
        for (const auto& b : mgr->_liveBrowsers) {
          if (!b) continue;
          if (!allowInPrivate && b->GetHost()) {
            CefRefPtr<CefRequestContext> ctx = b->GetHost()->GetRequestContext();
            if (ctx && globalCtx && !ctx->IsSame(globalCtx)) continue;  // private window
          }
          CefRefPtr<CefFrame> mainFrame = b->GetMainFrame();
          if (!mainFrame || !mainFrame->IsValid()) continue;
          std::string mainURLStd = mainFrame->GetURL().ToString();
          NSString *mainURL = [NSString stringWithUTF8String:mainURLStd.c_str()] ?: @"";
          if (![mainURL hasPrefix:@"http://"] && ![mainURL hasPrefix:@"https://"]) continue;

          for (id rawEntry in csEntries) {
            if (![rawEntry isKindOfClass:[NSDictionary class]]) continue;
            NSDictionary *entry = (NSDictionary *)rawEntry;
            BOOL allFrames = [entry[@"all_frames"] boolValue];

            std::vector<CefRefPtr<CefFrame>> targetFrames;
            if (allFrames) {
              std::vector<CefString> frameIds;
              b->GetFrameIdentifiers(frameIds);
              for (const auto& fid : frameIds) {
                CefRefPtr<CefFrame> f = b->GetFrameByIdentifier(fid);
                if (f && f->IsValid()) targetFrames.push_back(f);
              }
            } else {
              targetFrames.push_back(mainFrame);
            }

            NSArray *cssFiles = [entry[@"css"] isKindOfClass:[NSArray class]] ? entry[@"css"] : nil;
            NSArray *jsFiles = [entry[@"js"] isKindOfClass:[NSArray class]] ? entry[@"js"] : nil;

            for (const auto& frame : targetFrames) {
              NSString *fURL = [NSString stringWithUTF8String:frame->GetURL().ToString().c_str()] ?: @"";
              if (!SXURLMatchesContentScriptEntry(fURL, entry)) continue;

              // 1. Instant CSS injection (tagged so disabling/uninstalling can remove it live)
              if (cssFiles.count > 0) {
                NSMutableString *combinedCSS = [NSMutableString string];
                for (id rel in cssFiles) {
                  if (![rel isKindOfClass:[NSString class]]) continue;
                  NSString *full = SXContainedPath(baseDir, (NSString *)rel);
                  if (!full) continue;
                  NSString *cssText = [NSString stringWithContentsOfFile:full encoding:NSUTF8StringEncoding error:nil];
                  if (cssText.length > 0) {
                    [combinedCSS appendString:cssText];
                    [combinedCSS appendString:@"\n"];
                  }
                }
                if (combinedCSS.length > 0) {
                  NSData *jsonData = [NSJSONSerialization dataWithJSONObject:@[eid, combinedCSS] options:0 error:nil];
                  NSString *jsonStr = jsonData ? [[NSString alloc] initWithData:jsonData encoding:NSUTF8StringEncoding] : nil;
                  if (jsonStr.length > 0) {
                    NSString *injectCSSJS = [NSString stringWithFormat:
                        @"(function(p){try{var id=p[0],css=p[1];"
                        @"var existing=document.querySelector('style[data-sx-ext-css=\"'+id+'\"]');"
                        @"if(existing){existing.textContent=css;return;}"
                        @"var s=document.createElement('style');s.setAttribute('data-sx-ext-css',id);s.textContent=css;"
                        @"(document.head||document.documentElement).appendChild(s);}catch(_){}})(%@);",
                        jsonStr];
                    frame->ExecuteJavaScript(injectCSSJS.UTF8String, frame->GetURL(), 0);
                  }
                }
              }

              // 2. Instant JS content script injection for lightweight scripts that don't require isolated chrome.* APIs
              if (jsFiles.count > 0) {
                NSMutableString *combinedJS = [NSMutableString string];
                for (id rel in jsFiles) {
                  if (![rel isKindOfClass:[NSString class]]) continue;
                  NSString *full = SXContainedPath(baseDir, (NSString *)rel);
                  if (!full) continue;
                  NSString *jsText = [NSString stringWithContentsOfFile:full encoding:NSUTF8StringEncoding error:nil];
                  if (jsText.length > 0) {
                    [combinedJS appendString:jsText];
                    [combinedJS appendString:@"\n"];
                  }
                }
                // Only run directly in main world if script does not depend on isolated chrome.runtime/storage APIs
                BOOL needsIsolatedChromeAPI =
                    ([combinedJS rangeOfString:@"chrome.runtime"].location != NSNotFound) ||
                    ([combinedJS rangeOfString:@"chrome.storage"].location != NSNotFound) ||
                    ([combinedJS rangeOfString:@"browser.runtime"].location != NSNotFound) ||
                    ([combinedJS rangeOfString:@"browser.storage"].location != NSNotFound);
                if (combinedJS.length > 0 && !needsIsolatedChromeAPI) {
                  NSString *wrapped = [NSString stringWithFormat:
                      @"(function(){var k='__sxExtInjected_%@';if(window[k])return;window[k]=true;try{\n%@\n}catch(_){}})();",
                      eid, combinedJS];
                  frame->ExecuteJavaScript(wrapped.UTF8String, frame->GetURL(), 0);
                }
              }
            }
          }
        }
      },
      self, safeExtID, dirCopy, scriptsCopy, allowPrivate)));
}

- (void)removeInjectedCSSForExtensionID:(NSString *)extID {
  if (!extID.length) return;
  NSString *safeExtID = [[extID lowercaseString] stringByReplacingOccurrencesOfString:@"'" withString:@""];
  CefPostTask(TID_UI, CefCreateClosureTask(base::BindOnce(
      [](SXExtensionManager *mgr, NSString *eid) {
        if (!mgr) return;
        NSString *rmJS = [NSString stringWithFormat:
            @"(function(){try{document.querySelectorAll('style[data-sx-ext-css=\"%@\"]').forEach(function(el){el.remove();});}catch(_){}})();",
            eid];
        for (const auto& b : mgr->_liveBrowsers) {
          if (!b) continue;
          std::vector<CefString> frameIds;
          b->GetFrameIdentifiers(frameIds);
          for (const auto& fid : frameIds) {
            CefRefPtr<CefFrame> f = b->GetFrameByIdentifier(fid);
            if (f && f->IsValid()) {
              f->ExecuteJavaScript(rmJS.UTF8String, f->GetURL(), 0);
            }
          }
        }
      },
      self, safeExtID)));
}

- (void)hotLoadDirectoryIntoChromium:(NSString *)dir
                             storeID:(nullable NSString *)storeID
                          completion:(nullable void (^)(SXExtensionItem * _Nullable, NSError * _Nullable))completion {
  NSString *canonicalDir = [dir stringByStandardizingPath];
  BOOL described = SXIsDescribedExtension(canonicalDir);
  [self ensureServiceWorkerBridgeInDirectory:canonicalDir];
  _liveLoader->LoadUnpacked(
      canonicalDir.UTF8String,
      [self, canonicalDir, storeID, completion, described](bool success, const std::string& loadedId) {
        NSString *result = [NSString stringWithUTF8String:loadedId.c_str()];
        dispatch_async(dispatch_get_main_queue(), ^{
          NSString *finalID = success && result.length == 32 ? result : nil;
          BOOL loadedNativelyNow = (finalID.length == 32);
          if (described && !loadedNativelyNow) {
            NSString *detail = success ? nil : result;
            NSString *message = detail.length > 0
                ? [NSString stringWithFormat:@"Chromium could not load the described extension. %@", detail]
                : @"Chromium could not load the described extension. Try again with a browser tab open.";
            if (completion) completion(nil, [NSError errorWithDomain:@"com.safarium.Extensions"
                code:2011 userInfo:@{NSLocalizedDescriptionKey : message}]);
            return;
          }

          if (finalID.length != 32) {
            NSData *mdata = [NSData dataWithContentsOfFile:
                [canonicalDir stringByAppendingPathComponent:@"manifest.json"]];
            NSDictionary *m = mdata ? [NSJSONSerialization JSONObjectWithData:mdata options:0 error:nil] : nil;
            NSString *keyB64 = [m isKindOfClass:[NSDictionary class]] ? m[@"key"] : nil;
            if ([keyB64 isKindOfClass:[NSString class]] && keyB64.length > 0) {
              NSData *kd = [[NSData alloc] initWithBase64EncodedString:keyB64
                                                               options:NSDataBase64DecodingIgnoreUnknownCharacters];
              if (kd.length > 0) {
                finalID = SXChromiumIDFromBytes(kd.bytes, kd.length);
              }
            }
            if (finalID.length != 32) {
              finalID = SXChromiumIDFromPath(canonicalDir);
            }
          }

          if (loadedNativelyNow) {
            [self.nativelyLoadedIDs addObject:[finalID lowercaseString]];
          }

          // Upsert registry entry cleanly.
          NSMutableDictionary *existing = nil;
          for (NSMutableDictionary *e in self.registryEntries) {
            if ([e[@"path"] isEqualToString:canonicalDir] ||
                (storeID.length > 0 && [e[@"storeID"] isEqualToString:storeID]) ||
                [e[@"extensionID"] isEqualToString:finalID]) {
              existing = e;
              break;
            }
          }
          if (!existing) {
            existing = [NSMutableDictionary dictionary];
            [self.registryEntries addObject:existing];
          }
          existing[@"extensionID"] = finalID;
          if (storeID.length > 0) existing[@"storeID"] = storeID;
          existing[@"path"] = canonicalDir;
          existing[@"enabled"] = @YES;
          existing[@"installedAt"] = @((long long)([[NSDate date] timeIntervalSince1970] * 1000));
          [self saveRegistryToDisk];

          SXExtensionItem *item = [self buildItemFromEntry:existing];
          [self injectManifestContentScriptsForExtensionID:finalID directory:canonicalDir];
          [[SXEngineRuntime sharedRuntime] notifyExtensionsUpdated];
          [self broadcastCWSStateForStoreID:(storeID ?: finalID) installed:YES];
          if (completion) {
            completion(item, nil);
          }
        });
      });
}

- (void)injectPublicKeyIfMissing:(NSData *)publicKey intoDirectory:(NSString *)dir {
  if (!publicKey.length) return;
  NSString *manifestPath = [dir stringByAppendingPathComponent:@"manifest.json"];
  NSData *data = [NSData dataWithContentsOfFile:manifestPath];
  if (!data) return;
  NSMutableDictionary *manifest = [NSJSONSerialization JSONObjectWithData:data
                                                                  options:NSJSONReadingMutableContainers
                                                                    error:nil];
  if (![manifest isKindOfClass:[NSMutableDictionary class]]) return;
  if ([manifest[@"key"] isKindOfClass:[NSString class]] && [(NSString *)manifest[@"key"] length] > 0) {
    return;
  }
  manifest[@"key"] = [publicKey base64EncodedStringWithOptions:0];
  NSData *updated = [NSJSONSerialization dataWithJSONObject:manifest
                                                    options:NSJSONWritingPrettyPrinted
                                                      error:nil];
  if (updated) {
    [updated writeToFile:manifestPath atomically:YES];
  }
}

/// Repairs converted Safari/Firefox MV3 extensions already installed on disk:
/// 1) Injects `<script src="/sx-mv3-polyfill.js"></script>` into secondary HTML pages (e.g. picker-ui.html,
///    zapper-ui.html, unpicker-ui.html, strictblock.html, matched-rules.html, report.html) that rely on `self.browser`.
/// 2) Replaces Safari-WebKit-only uBOL `ext-compat.js` / `ext-offscreen.js` workarounds (which strip modifyHeaders/tabIds
///    DNR rules, corrupt regexSubstitution requestDomains -> domains, disable offscreen filter compilation, and bounce
///    static rulesets on window focus) with Chromium-native equivalents.
static BOOL SXRepairConvertedExtensionDirectory(NSString *dir, NSMutableDictionary *manifest, NSString *manifestPath) {
  NSFileManager *fm = [NSFileManager defaultManager];
  NSString *polyfillPath = [dir stringByAppendingPathComponent:@"sx-mv3-polyfill.js"];
  BOOL hasPolyfill = [fm fileExistsAtPath:polyfillPath];

  BOOL modified = NO;
  BOOL manifestModified = NO;

  // 1. Ensure EVERY .html/.htm page in a converted extension loads /sx-mv3-polyfill.js so `self.browser` is defined.
  if (hasPolyfill) {
    NSDirectoryEnumerator<NSString *> *enumerator = [fm enumeratorAtPath:dir];
    NSString *rel = nil;
    while ((rel = [enumerator nextObject]) != nil) {
      NSString *firstComp = [[rel pathComponents] firstObject];
      if ([firstComp isEqualToString:@"_metadata"] || [firstComp isEqualToString:@"node_modules"]) {
        [enumerator skipDescendants];
        continue;
      }
      NSString *ext = [[rel pathExtension] lowercaseString];
      if (![ext isEqualToString:@"html"] && ![ext isEqualToString:@"htm"]) continue;
      NSString *abs = SXContainedPath(dir, rel);
      if (!abs) continue;
      NSString *html = [NSString stringWithContentsOfFile:abs encoding:NSUTF8StringEncoding error:nil];
      if (!html.length || [html containsString:@"sx-mv3-polyfill.js"]) continue;
      NSString *tag = @"<script src=\"/sx-mv3-polyfill.js\"></script>";
      NSRange headRange = [html rangeOfString:@"<head>" options:NSCaseInsensitiveSearch];
      NSString *patched = nil;
      if (headRange.location != NSNotFound) {
        patched = [html stringByReplacingCharactersInRange:NSMakeRange(NSMaxRange(headRange), 0)
                                                withString:[NSString stringWithFormat:@"\n  %@", tag]];
      } else {
        NSRange scriptRange = [html rangeOfString:@"<script" options:NSCaseInsensitiveSearch];
        if (scriptRange.location != NSNotFound) {
          patched = [html stringByReplacingCharactersInRange:NSMakeRange(scriptRange.location, 0)
                                                  withString:[NSString stringWithFormat:@"%@\n", tag]];
        } else {
          patched = [NSString stringWithFormat:@"%@\n%@", tag, html];
        }
      }
      if (patched && ![patched isEqualToString:html]) {
        [patched writeToFile:abs atomically:YES encoding:NSUTF8StringEncoding error:nil];
        modified = YES;
      }
    }
  }

  // 2. Replace Safari-WebKit-specific uBOL `js/ext-compat.js` shim with Chromium-native DNR pass-through.
  NSString *extCompatPath = SXContainedPath(dir, @"js/ext-compat.js");
  if (extCompatPath && [fm fileExistsAtPath:extCompatPath]) {
    NSString *compatSrc = [NSString stringWithContentsOfFile:extCompatPath encoding:NSUTF8StringEncoding error:nil];
    if (compatSrc.length &&
        ![compatSrc containsString:@"/*SX_CHROMIUM_EXT_COMPAT_V1*/"] &&
        [compatSrc containsString:@"safari.seenRealms"] &&
        [compatSrc containsString:@"uBOL-home/issues/515"]) {
      NSString *chromiumCompat =
          @"/*SX_CHROMIUM_EXT_COMPAT_V1*/\n"
          @"import { deepEquals } from './deep-compare.js';\n"
          @"export const webext = self.browser || self.chrome;\n"
          @"const nativeDNR = webext.declarativeNetRequest;\n"
          @"export function normalizeDNRRules(rules, ruleIds) {\n"
          @"    if ( Array.isArray(rules) === false ) { return rules; }\n"
          @"    const selectedRules = Array.isArray(ruleIds)\n"
          @"        ? rules.filter(rule => ruleIds.includes(rule.id))\n"
          @"        : rules;\n"
          @"    selectedRules.forEach(rule => {\n"
          @"        const { condition } = rule;\n"
          @"        if ( condition && Array.isArray(condition.domains) ) {\n"
          @"            condition.initiatorDomains = condition.domains;\n"
          @"            delete condition.domains;\n"
          @"        }\n"
          @"        if ( condition && Array.isArray(condition.excludedDomains) ) {\n"
          @"            condition.excludedInitiatorDomains = condition.excludedDomains;\n"
          @"            delete condition.excludedDomains;\n"
          @"        }\n"
          @"    });\n"
          @"    return selectedRules;\n"
          @"}\n"
          @"export const dnr = {\n"
          @"    DYNAMIC_RULESET_ID: nativeDNR.DYNAMIC_RULESET_ID || '_dynamic',\n"
          @"    MAX_NUMBER_OF_ENABLED_STATIC_RULESETS: nativeDNR.MAX_NUMBER_OF_ENABLED_STATIC_RULESETS,\n"
          @"    MAX_NUMBER_OF_REGEX_RULES: nativeDNR.MAX_NUMBER_OF_REGEX_RULES || nativeDNR.MAX_NUMBER_OF_DYNAMIC_AND_SESSION_RULES,\n"
          @"    ResourceType: nativeDNR.ResourceType,\n"
          @"    RuleConditionKeys: nativeDNR.RuleConditionKeys,\n"
          @"    getAvailableStaticRuleCount(...args) { return nativeDNR.getAvailableStaticRuleCount(...args); },\n"
          @"    getDynamicRules(filter) {\n"
          @"        const p = filter ? nativeDNR.getDynamicRules(filter) : nativeDNR.getDynamicRules();\n"
          @"        return Promise.resolve(p).then(rules => Array.isArray(rules) ? normalizeDNRRules(rules, filter?.ruleIds) : []).catch(() => []);\n"
          @"    },\n"
          @"    getEnabledRulesets(...args) { return nativeDNR.getEnabledRulesets(...args); },\n"
          @"    getMatchedRules(...args) { return nativeDNR.getMatchedRules(...args); },\n"
          @"    getSessionRules(filter) {\n"
          @"        const p = filter ? nativeDNR.getSessionRules(filter) : nativeDNR.getSessionRules();\n"
          @"        return Promise.resolve(p).then(rules => Array.isArray(rules) ? normalizeDNRRules(rules, filter?.ruleIds) : []).catch(() => []);\n"
          @"    },\n"
          @"    isRegexSupported(...args) { return nativeDNR.isRegexSupported(...args); },\n"
          @"    updateDynamicRules(options) { return nativeDNR.updateDynamicRules(options); },\n"
          @"    updateEnabledRulesets(...args) { return nativeDNR.updateEnabledRulesets(...args); },\n"
          @"    updateSessionRules(options) { return nativeDNR.updateSessionRules(options); },\n"
          @"    async setAllowAllRules(id, allowed, notAllowed, reverse, priority) {\n"
          @"        const beforeRules = await this.getDynamicRules({ ruleIds: [ id+0 ] });\n"
          @"        const addRules = [];\n"
          @"        if ( reverse || allowed.length || notAllowed.length ) {\n"
          @"            const rule0 = {\n"
          @"                id: id+0,\n"
          @"                action: { type: 'allowAllRequests' },\n"
          @"                condition: { resourceTypes: [ 'main_frame' ] },\n"
          @"                priority,\n"
          @"            };\n"
          @"            if ( allowed.length ) {\n"
          @"                rule0.condition.requestDomains = allowed;\n"
          @"            } else if ( notAllowed.length ) {\n"
          @"                rule0.condition.excludedRequestDomains = notAllowed;\n"
          @"            }\n"
          @"            addRules.push(rule0);\n"
          @"        }\n"
          @"        if ( deepEquals(addRules, beforeRules) ) { return false; }\n"
          @"        return this.updateDynamicRules({\n"
          @"            addRules,\n"
          @"            removeRuleIds: beforeRules.map(r => r.id),\n"
          @"        }).then(() => true).catch(() => false);\n"
          @"    },\n"
          @"    setExtensionActionOptions(...args) { return nativeDNR.setExtensionActionOptions(...args); },\n"
          @"};\n";
      [chromiumCompat writeToFile:extCompatPath atomically:YES encoding:NSUTF8StringEncoding error:nil];
      modified = YES;
    }
  }

  // 3. Enable Chromium's native offscreen filter compiler in Safari-converted uBOL so custom rules & imported lists work.
  NSString *extOffscreenPath = SXContainedPath(dir, @"js/ext-offscreen.js");
  NSString *compileHtmlPath = SXContainedPath(dir, @"js/offscreen/compile-filters.html");
  if (extOffscreenPath && compileHtmlPath &&
      [fm fileExistsAtPath:extOffscreenPath] && [fm fileExistsAtPath:compileHtmlPath]) {
    NSString *offSrc = [NSString stringWithContentsOfFile:extOffscreenPath encoding:NSUTF8StringEncoding error:nil];
    if (offSrc.length &&
        ![offSrc containsString:@"/*SX_CHROMIUM_OFFSCREEN_V1*/"] &&
        [offSrc containsString:@"supportsOffscreenDocument = false"]) {
      NSString *chromiumOffscreen =
          @"/*SX_CHROMIUM_OFFSCREEN_V1*/\n"
          @"const offscreen = (self.browser || self.chrome)?.offscreen;\n"
          @"export const supportsOffscreenDocument = typeof offscreen?.createDocument === 'function';\n"
          @"export async function createOffscreenDocument(url) {\n"
          @"    if ( !supportsOffscreenDocument ) { return; }\n"
          @"    try { await offscreen.closeDocument(); } catch {}\n"
          @"    await offscreen.createDocument({\n"
          @"        url,\n"
          @"        reasons: [ 'BLOBS' ],\n"
          @"        justification: 'Compile custom filter lists',\n"
          @"    });\n"
          @"}\n"
          @"export async function closeOffscreenDocument() {\n"
          @"    if ( !supportsOffscreenDocument ) { return; }\n"
          @"    try { await offscreen.closeDocument(); } catch {}\n"
          @"}\n";
      [chromiumOffscreen writeToFile:extOffscreenPath atomically:YES encoding:NSUTF8StringEncoding error:nil];
      modified = YES;
      NSMutableArray *perms = [manifest[@"permissions"] isKindOfClass:[NSArray class]]
                                  ? [manifest[@"permissions"] mutableCopy]
                                  : [NSMutableArray array];
      if (![perms containsObject:@"offscreen"]) {
        [perms addObject:@"offscreen"];
        manifest[@"permissions"] = perms;
        manifestModified = YES;
      }
    }
  }

  // 4. Preserve sender.documentId for uBOL insertCSS/removeCSS/injectCSSProceduralAPI so Prerender2
  //    documents and rapid redirects (e.g. JS-challenge redirects) always receive their CSS & procedural API.
  NSString *ubolBgPath = SXContainedPath(dir, @"js/background.js");
  if (ubolBgPath && [fm fileExistsAtPath:ubolBgPath]) {
    NSString *bgSrc = [NSString stringWithContentsOfFile:ubolBgPath encoding:NSUTF8StringEncoding error:nil];
    if (bgSrc.length &&
        ![bgSrc containsString:@"/*SX_CHROMIUM_DOCID_V1*/"] &&
        [bgSrc containsString:@"case 'injectCSSProceduralAPI':"] &&
        [bgSrc containsString:@"target: { tabId, frameIds: [ frameId ] },"]) {
      NSString *oldBlock =
          @"    case 'insertCSS':\n"
          @"        if ( frameId === false ) { return false; }\n"
          @"        // https://bugs.webkit.org/show_bug.cgi?id=262491\n"
          @"        if ( frameId !== 0 && webextFlavor === 'safari' ) { return; }\n"
          @"        return browser.scripting.insertCSS({\n"
          @"            css: request.css,\n"
          @"            origin: 'USER',\n"
          @"            target: { tabId, frameIds: [ frameId ] },\n"
          @"        }).catch(reason => {\n"
          @"            ubolLog(`insertCSS/${reason}`);\n"
          @"        });\n"
          @"\n"
          @"    case 'removeCSS':\n"
          @"        if ( frameId === false ) { return false; }\n"
          @"        // https://bugs.webkit.org/show_bug.cgi?id=262491\n"
          @"        if ( frameId !== 0 && webextFlavor === 'safari' ) { return; }\n"
          @"        return browser.scripting.removeCSS({\n"
          @"            css: request.css,\n"
          @"            origin: 'USER',\n"
          @"            target: { tabId, frameIds: [ frameId ] },\n"
          @"        }).catch(reason => {\n"
          @"            ubolLog(`removeCSS/${reason}`);\n"
          @"        });\n"
          @"\n"
          @"    case 'injectCSSProceduralAPI':\n"
          @"        return browser.scripting.executeScript({\n"
          @"            files: [ '/js/scripting/css-procedural-api.js' ],\n"
          @"            target: { tabId, frameIds: [ frameId ] },\n"
          @"            injectImmediately: true,\n"
          @"        }).catch(reason => {\n"
          @"            ubolLog(`executeScript/${reason}`);\n"
          @"        });";
      NSString *newBlock =
          @"    /*SX_CHROMIUM_DOCID_V1*/\n"
          @"    case 'insertCSS': {\n"
          @"        if ( frameId === false ) { return false; }\n"
          @"        if ( frameId !== 0 && webextFlavor === 'safari' ) { return; }\n"
          @"        const target = sender?.documentId ? { tabId, documentIds: [ sender.documentId ] } : { tabId, frameIds: [ frameId ] };\n"
          @"        return browser.scripting.insertCSS({\n"
          @"            css: request.css,\n"
          @"            origin: 'USER',\n"
          @"            target,\n"
          @"        }).catch(reason => {\n"
          @"            ubolLog(`insertCSS/${reason}`);\n"
          @"        });\n"
          @"    }\n"
          @"\n"
          @"    case 'removeCSS': {\n"
          @"        if ( frameId === false ) { return false; }\n"
          @"        if ( frameId !== 0 && webextFlavor === 'safari' ) { return; }\n"
          @"        const target = sender?.documentId ? { tabId, documentIds: [ sender.documentId ] } : { tabId, frameIds: [ frameId ] };\n"
          @"        return browser.scripting.removeCSS({\n"
          @"            css: request.css,\n"
          @"            origin: 'USER',\n"
          @"            target,\n"
          @"        }).catch(reason => {\n"
          @"            ubolLog(`removeCSS/${reason}`);\n"
          @"        });\n"
          @"    }\n"
          @"\n"
          @"    case 'injectCSSProceduralAPI': {\n"
          @"        if ( frameId === false ) { return false; }\n"
          @"        const target = sender?.documentId ? { tabId, documentIds: [ sender.documentId ] } : { tabId, frameIds: [ frameId ] };\n"
          @"        return browser.scripting.executeScript({\n"
          @"            files: [ '/js/scripting/css-procedural-api.js' ],\n"
          @"            target,\n"
          @"            injectImmediately: true,\n"
          @"        }).catch(reason => {\n"
          @"            ubolLog(`executeScript/${reason}`);\n"
          @"        });\n"
          @"    }";
      if ([bgSrc containsString:oldBlock]) {
        NSString *patched = [bgSrc stringByReplacingOccurrencesOfString:oldBlock withString:newBlock];
        [patched writeToFile:ubolBgPath atomically:YES encoding:NSUTF8StringEncoding error:nil];
        modified = YES;
      }
    }
  }

  // 5. Retry uBOL css-api insertCSS briefly if the MV3 service worker is waking up or restarting.
  NSString *ubolCssApiPath = SXContainedPath(dir, @"js/scripting/css-api.js");
  if (ubolCssApiPath && [fm fileExistsAtPath:ubolCssApiPath]) {
    NSString *apiSrc = [NSString stringWithContentsOfFile:ubolCssApiPath encoding:NSUTF8StringEncoding error:nil];
    if (apiSrc.length &&
        ![apiSrc containsString:@"/*SX_CHROMIUM_CSSAPI_RETRY_V1*/"] &&
        [apiSrc containsString:@"self.cssAPI = {"] &&
        [apiSrc containsString:@"what: 'insertCSS',"]) {
      NSString *patchedCssApi =
          @"/*SX_CHROMIUM_CSSAPI_RETRY_V1*/\n"
          @"(api => {\n"
          @"    if ( typeof api === 'object' ) { return; }\n"
          @"    const inserted = new Set();\n"
          @"    const send = (css, retries) => {\n"
          @"        if ( !css ) { return; }\n"
          @"        try {\n"
          @"            chrome.runtime.sendMessage({ what: 'insertCSS', css }).catch(() => {\n"
          @"                if ( retries > 0 && chrome?.runtime?.id ) {\n"
          @"                    self.setTimeout(() => send(css, retries - 1), retries === 2 ? 200 : 700);\n"
          @"                }\n"
          @"            });\n"
          @"        } catch (_) {}\n"
          @"    };\n"
          @"    self.cssAPI = {\n"
          @"        insert(css) {\n"
          @"            inserted.add(css);\n"
          @"            send(css, 2);\n"
          @"        },\n"
          @"    };\n"
          @"    self.addEventListener('pagereveal', () => {\n"
          @"        if ( inserted.size ) { send(Array.from(inserted).join('\\n'), 2); }\n"
          @"    });\n"
          @"})(self.cssAPI);\n";
      [patchedCssApi writeToFile:ubolCssApiPath atomically:YES encoding:NSUTF8StringEncoding error:nil];
      modified = YES;
    }
  }

  if (manifestModified) {
    NSData *updated = [NSJSONSerialization dataWithJSONObject:manifest options:NSJSONWritingPrettyPrinted error:nil];
    if (updated) {
      [updated writeToFile:manifestPath atomically:YES];
    }
  }
  return modified;
}

/// Injects an idempotent MV3 Service Worker active-tab, badge & contextMenus bridge directly at the top
/// of the extension's existing `service_worker` JS file (keeping `manifest.json` 100% untouched).
/// Returns YES if the service worker file on disk was modified.
/// Chromium re-installs every `--load-extension` extension at launch, and `UserScriptManager::OnExtensionWillBeInstalled`
/// then clears the persisted `chrome.scripting.registerContentScripts()` patterns, so those scripts are not loaded at
/// startup: documents that load before the extension's service worker re-registers them (restored tabs, the first page)
/// run without them until a reload. On the first service-worker run of a browser session this injects each re-registered
/// persistent script into the documents that passed its run point before the registration existed — exactly the set
/// Chromium skipped, so nothing runs twice. Manifest content scripts and DNR rulesets are not affected.
static NSString *SXDynamicScriptCatchUpJS(void) {
  return @(R"SXJS((function(BASE,TOK,KEY,guardPasskeys){try{
if(globalThis.__sxDynCatchup)return;globalThis.__sxDynCatchup=true;
if(typeof chrome==='undefined'||!chrome||!chrome.scripting||!chrome.tabs)return;
const SCAN=400;
const sc=chrome.scripting,swStart=Date.now(),WINDOW_MS=60000;
const tabsQuery=chrome.tabs.query.bind(chrome.tabs),tabsGet=chrome.tabs.get.bind(chrome.tabs),exec=sc.executeScript.bind(sc),css=sc.insertCSS.bind(sc);
const getReg=sc.getRegisteredContentScripts.bind(sc);
const log=globalThis.__sxDynCatchupLog=[];const note=(o)=>{if(log.length<200)log.push(o);};
const caught=new Set();
const scriptKey=(id,doc)=>id+'|'+doc;
// Bitwarden installs both halves of its WebAuthn bridge in existing tabs itself.
// The isolated half also connects when Chromium ran the pair at document_start.
// A second MAIN wrapper races the first one and can resolve a conditional get
// with null. Only use the extension's connection metadata, never its messages.
let passkeyPairById=null;
let ensurePasskeyDoc=null;
if(guardPasskeys){
const pair=[
  {id:'fido2-page-script-registration',world:'MAIN',file:'content/fido2-page-script.js'},
  {id:'fido2-content-script-registration',world:'ISOLATED',file:'content/fido2-content-script.js'}
];
passkeyPairById=new Map(pair.map(s=>[s.id,s]));
const docPort=new Map();
const mainTeardownUntil=new Map();
const passkeyLocks=new Map();
const withPasskeyLock=(key,fn)=>{
  const prev=passkeyLocks.get(key)||Promise.resolve();
  const next=prev.catch(()=>{}).then(fn);
  const tail=next.catch(()=>{});
  passkeyLocks.set(key,tail);
  tail.finally(()=>{if(passkeyLocks.get(key)===tail)passkeyLocks.delete(key);});
  return next;
};
const mainInstalledProbe=()=>typeof navigator!=='undefined'&&!!(navigator.credentials&&navigator.credentials.get&&navigator.credentials.get.name==='getWebAuthnCredential');
const probeMainInstalled=async(tabId,documentIds)=>{
  const active=new Set();
  if(!documentIds.length)return active;
  try{
    const res=await exec({target:{tabId,documentIds},world:'MAIN',func:mainInstalledProbe,injectImmediately:true});
    if(Array.isArray(res))for(const r of res)if(r&&r.documentId&&r.result===true)active.add(r.documentId);
  }catch(_){}
  return active;
};
chrome.runtime.onConnect.addListener(port=>{
  const doc=port.sender?.documentId;
  if(port.name!=='fido2-injected-content-script-port'||!doc)return;
  const keys=pair.map(s=>scriptKey(s.id,doc));
  // An unclaimed connection came from Chromium's native registration. If we
  // started a pair ourselves (or MAIN is awaiting teardown after port.disconnect),
  // leave MAIN free to finish in either order.
  if(!keys.some(k=>caught.has(k))&&!(mainTeardownUntil.get(doc)>Date.now())){
    for(const k of keys)caught.add(k);
  }else{
    caught.add(scriptKey(pair[1].id,doc));
  }
  docPort.set(doc,port);
  const release=()=>{if(docPort.get(doc)!==port)return;docPort.delete(doc);for(const k of keys)caught.delete(k);};
  port.onDisconnect.addListener(release);
  // Chromium does not fire port.onDisconnect on the side that calls disconnect().
  // Bitwarden tears down existing fido2 scripts via port.disconnect() right before
  // re-injecting MAIN and ISOLATED concurrently on startup/unlock; release keys and
  // keep a teardown deadline so MAIN waits for async destroy() even if ISOLATED
  // reconnects first.
  if(typeof port.disconnect==='function'){
    const origDisconnect=port.disconnect.bind(port);
    const wrappedDisconnect=function(){mainTeardownUntil.set(doc,Date.now()+600);release();return origDisconnect();};
    try{Object.defineProperty(port,'disconnect',{value:wrappedDisconnect,configurable:true,writable:true});}
    catch(_){try{port.disconnect=wrappedDisconnect;}catch(__){}}
  }
});
// Serialize MAIN/ISOLATED checks and injections per (scriptId, documentId) across
// both executeScript and registerContentScripts catch-up so concurrent callers
// never double-inject or skip re-injection during teardown.
ensurePasskeyDoc=(tabId,doc,id,inj)=>withPasskeyLock(scriptKey(id,doc),async()=>{
  const key=scriptKey(id,doc);
  if(caught.has(key))return [];
  if(id==='fido2-content-script-registration'){
    if(docPort.has(doc)){caught.add(key);return [];}
  }else if(id==='fido2-page-script-registration'){
    let live=await probeMainInstalled(tabId,[doc]);
    const until=mainTeardownUntil.get(doc)||0;
    if(live.has(doc)&&Date.now()<until){
      const deadline=Math.min(until,Date.now()+350);
      while(Date.now()<deadline){
        await new Promise(r=>setTimeout(r,15));
        live=await probeMainInstalled(tabId,[doc]);
        if(!live.has(doc))break;
      }
    }
    if(!live.has(doc)||Date.now()>=until)mainTeardownUntil.delete(doc);
    if(live.has(doc)){caught.add(key);return [];}
  }
  caught.add(key);
  let results=[];
  try{
    results=await exec({...inj,target:{tabId,documentIds:[doc]}});
    return Array.isArray(results)?results:[];
  }finally{
    const installed=new Set((Array.isArray(results)?results:[]).map(r=>r&&r.documentId));
    if(!installed.has(doc))caught.delete(key);
  }
});
// The extension can finish enumerating existing tabs after catch-up. Resolve its
// request to the exact documents still missing that script.
// Chromium checks host access on both calls. Never reuse a tab ID across navigation.
const runPasskeyScript=async(inj,id)=>{
  const t=inj.target||{};
  let documentIds=[];
  if(Array.isArray(t.documentIds)&&t.documentIds.length){
    documentIds=t.documentIds.slice();
  }else{
    const frames=await exec({target:t,func:()=>{},injectImmediately:true});
    if(!Array.isArray(frames)||frames.some(f=>!f||!f.documentId))return exec(inj);
    documentIds=frames.map(f=>f.documentId);
  }
  const perDoc=await Promise.all(documentIds.map(doc=>ensurePasskeyDoc(t.tabId,doc,id,inj)));
  const out=[];
  for(const arr of perDoc)if(Array.isArray(arr))out.push(...arr);
  return out;
};
const executeScript=function(inj,cb){
  if(inj&&inj.target&&typeof inj.target.tabId==='number'&&inj.files&&inj.files.length===1&&cb===undefined){
    const script=pair.find(s=>s.file===inj.files[0]&&s.world===(inj.world||'ISOLATED'));
    if(script)return runPasskeyScript(inj,script.id);
  }
  return typeof cb==='function'?exec(inj,cb):exec(inj);
};
try{Object.defineProperty(sc,'executeScript',{value:executeScript,configurable:true,writable:true});}catch(_){}
}
let readySent=false;
const signalReady=()=>{if(readySent)return;readySent=true;try{fetch(BASE+'/dyn-scripts-ready?token='+TOK+'&key='+KEY,{method:'POST',headers:{'Content-Type':'text/plain;charset=UTF-8'},body:'{}'}).catch(()=>{});}catch(_){}};
// If persisted registrations already survived (e.g. SW idle wake-up without reinstall), signal ready immediately.
try{Promise.resolve(getReg({})).then((defs)=>{if(Array.isArray(defs)&&defs.length>0)signalReady();},()=>{});}catch(_){}
const glob=(g,s)=>{let gi=0,si=0,star=-1,mark=0;while(si<s.length){if(gi<g.length&&g[gi]===s[si]){gi++;si++;}else if(gi<g.length&&g[gi]==='*'){star=gi++;mark=si;}else if(star>=0){gi=star+1;si=++mark;}else return false;}while(gi<g.length&&g[gi]==='*')gi++;return gi===g.length;};
const matchOne=(pat,href)=>{let u;try{u=new URL(href);}catch(_){return false;}const sch=u.protocol.slice(0,-1);
if(pat==='<all_urls>')return['http','https','file','ws','wss','ftp'].includes(sch);
const i=pat.indexOf('://');if(i<0)return false;const ps=pat.slice(0,i),rest=pat.slice(i+3),j=rest.indexOf('/');
const ph=(j<0?rest:rest.slice(0,j)).toLowerCase().split(':')[0],pp=j<0?'/*':rest.slice(j);
if(ps==='*'){if(sch!=='http'&&sch!=='https')return false;}else if(ps!==sch)return false;
if(sch!=='file'&&ph!=='*'){const h=u.hostname.toLowerCase();if(ph.startsWith('*.')){const b=ph.slice(2);if(h!==b&&!h.endsWith('.'+b))return false;}else if(h!==ph)return false;}
return glob(pp,u.pathname+u.search);};
const matches=(d,href)=>(d.matches||[]).some((p)=>matchOne(p,href))&&!(d.excludeMatches||[]).some((p)=>matchOne(p,href));
const probe=()=>{const n=performance.getEntriesByType('navigation')[0]||{},o=performance.timeOrigin;
const dcl=n.domContentLoadedEventStart>0?o+n.domContentLoadedEventStart:0,dclEnd=n.domContentLoadedEventEnd>0?o+n.domContentLoadedEventEnd:0,load=n.loadEventStart>0?o+n.loadEventStart:0;
const idle=[load,dclEnd?dclEnd+200:0].filter((x)=>x>0);
return{u:location.href,rs:document.readyState,start:o+(n.responseStart>0?n.responseStart:0),end:dcl,idle:idle.length?Math.min(...idle):0,hasCssAPI:typeof self.cssAPI==='object',hasIsoAPI:typeof self.isolatedAPI==='object'};};
// Cover the full window up to regAt + UserScriptLoader IPC lag (no dead zone around callAt).
const needsInject=(d,p,callAt,regAt)=>{
const run=d.runAt||'document_idle';
const t=run==='document_start'?p.start:(run==='document_end'?p.end:p.idle);
if(!(t>0))return false;
if(t<callAt)return true;
if(t>regAt+220)return false;
// Borderline commit between callAt and regAt+220ms: skip if isolated uBOL API already ran here.
if((d.id==='css-specific'||d.id==='css-generic-all'||d.id==='css-generic-some')&&p.hasCssAPI)return false;
if(d.world!=='MAIN'&&d.id==='scriptlets-isolated'&&p.hasIsoAPI)return false;
return true;
};
const discoverTabs=async()=>{
const tabs=new Map();try{for(const t of await tabsQuery({}))if(t&&typeof t.id==='number'&&t.id>0)tabs.set(t.id,t);}catch(_){}
try{const r=await fetch(BASE+'/tab-id-base?token='+TOK+'&key='+KEY);const j=await r.json();
const b=Number(j&&j.base)||0;const known=Array.isArray(j&&j.knownTabIds)?j.knownTabIds:[];
const probes=new Set();
for(const kid of known){if(typeof kid==='number'&&kid>0&&!tabs.has(kid))probes.add(kid);}
const centers=[];if(b>0)centers.push(b);if(known.length){const mx=Math.max(...known.filter((x)=>typeof x==='number'&&x>0));if(mx>0&&Math.abs(mx-b)>SCAN/2)centers.push(mx);}
for(const c of centers){for(let id=Math.max(1,c-SCAN);id<=c+SCAN;id++){if(!tabs.has(id))probes.add(id);}}
if(probes.size){const ps=[];for(const id of probes){ps.push(tabsGet(id).then((t)=>{if(t&&typeof t.id==='number'&&t.id>0)tabs.set(t.id,t);},()=>{}));}await Promise.all(ps);}}catch(_){}
return tabs;
};
const catchUpPass=async(defs,callAt,regAt,allowRetry)=>{
const tabs=await discoverTabs();
note({tabs:Array.from(tabs.keys()),retry:!allowRetry});
let injected=0;const retryLater=[];
for(const tab of tabs.values()){if(!tab||typeof tab.id!=='number'||tab.id<0||tab.discarded)continue;
let frames=[];try{frames=await exec({target:{tabId:tab.id,allFrames:true},func:probe,injectImmediately:true});}catch(e){note({tab:tab.id,probeErr:String(e)});if(allowRetry&&tab.status==='loading')retryLater.push(tab.id);continue;}
let sawUncommitted=false;
for(const d of defs){for(const f of frames){const p=f&&f.result;if(!p||(!d.allFrames&&f.frameId!==0)||!matches(d,p.u))continue;
if(p.start===0||p.rs==='loading')sawUncommitted=true;
const docKey=scriptKey(d.id,f.documentId||(tab.id+':'+f.frameId+':'+p.u+':'+Math.round(p.start)));
if(caught.has(docKey))continue;
const ok=needsInject(d,p,callAt,regAt);note({id:d.id,tab:tab.id,frame:f.frameId,run:d.runAt,start:p.start,end:p.end,idle:p.idle,regAt,inject:ok});if(!ok)continue;
const target=f.documentId?{tabId:tab.id,documentIds:[f.documentId]}:{tabId:tab.id,frameIds:[f.frameId]};
if(guardPasskeys&&ensurePasskeyDoc&&passkeyPairById&&passkeyPairById.has(d.id)&&f.documentId){
try{
const res=await ensurePasskeyDoc(tab.id,f.documentId,d.id,{files:d.js,world:d.world||'ISOLATED',injectImmediately:true});
if(res.length)injected++;
}catch(_){if(allowRetry)sawUncommitted=true;}
continue;
}
caught.add(docKey);
try{
if(d.css&&d.css.length)await css({target,files:d.css});if(d.js&&d.js.length)await exec({target,files:d.js,world:d.world||'ISOLATED',injectImmediately:true});injected++;}catch(_){caught.delete(docKey);if(allowRetry)sawUncommitted=true;}}}
if(allowRetry&&sawUncommitted)retryLater.push(tab.id);}
if(injected)console.info('[sx-dyn-catchup] injected '+injected+' script(s) skipped by Chromium at launch');
if(allowRetry&&retryLater.length){setTimeout(()=>{catchUpPass(defs,callAt,regAt,false).catch(()=>{});},450);}
};
const catchUp=async(ids,callAt,regAt)=>{
signalReady();
note({ids,callAt,regAt});
if(regAt-swStart>WINDOW_MS||!ids.length)return;
let defs=[];try{defs=await getReg({ids});}catch(_){return;}
defs=defs.filter((d)=>d&&d.persistAcrossSessions!==false&&((d.js&&d.js.length)||(d.css&&d.css.length)));
if(!defs.length)return;
await catchUpPass(defs,callAt,regAt,true);
};
const idsOf=(arg)=>(Array.isArray(arg)?arg:[]).map((x)=>x&&x.id).filter((x)=>typeof x==='string');
const wrap=(name)=>{const orig=sc[name];if(typeof orig!=='function')return;
const fn=function(scripts,cb){const ids=idsOf(scripts),callAt=Date.now();
if(typeof cb==='function')return orig.call(sc,scripts,function(){if(!chrome.runtime.lastError)catchUp(ids,callAt,Date.now()).catch(()=>{});return cb.apply(this,arguments);});
return orig.call(sc,scripts).then((r)=>{catchUp(ids,callAt,Date.now()).catch(()=>{});return r;});};
try{Object.defineProperty(sc,name,{value:fn,configurable:true,writable:true});}catch(_){try{sc[name]=fn;}catch(__){}}};
wrap('registerContentScripts');wrap('updateContentScripts');
}catch(_){}})
)SXJS");
}

static NSDictionary *SXChromiumExtensionSettings(NSString *profileRoot);

- (BOOL)ensureServiceWorkerBridgeInDirectory:(NSString *)dir {
  if (!dir.length) return NO;
  NSFileManager *fm = [NSFileManager defaultManager];
  NSString *manifestPath = [dir stringByAppendingPathComponent:@"manifest.json"];
  NSData *data = [NSData dataWithContentsOfFile:manifestPath];
  if (!data) return NO;
  NSMutableDictionary *manifest = [NSJSONSerialization JSONObjectWithData:data
                                                                  options:NSJSONReadingMutableContainers
                                                                    error:nil];
  if (![manifest isKindOfClass:[NSMutableDictionary class]]) return NO;

  BOOL repairedConverted = SXRepairConvertedExtensionDirectory(dir, manifest, manifestPath);

  NSMutableDictionary *bg = [manifest[@"background"] isKindOfClass:[NSMutableDictionary class]]
                                ? manifest[@"background"]
                                : nil;
  NSString *sw = [bg[@"service_worker"] isKindOfClass:[NSString class]] ? bg[@"service_worker"] : nil;

  // Clean up any legacy wrapper files (`__sx_sw_*` or `sx-sw-*`) and restore original manifest `service_worker`.
  for (NSString *legacyName in @[ @"__sx_sw_bridge.js", @"sx-sw-bridge.js" ]) {
    NSString *p = [dir stringByAppendingPathComponent:legacyName];
    if ([fm fileExistsAtPath:p]) {
      [fm removeItemAtPath:p error:nil];
    }
  }
  if (sw.length &&
      ([[sw lastPathComponent] isEqualToString:@"__sx_sw_entry.js"] ||
       [[sw lastPathComponent] isEqualToString:@"sx-sw-entry.js"])) {
    NSString *cleanLegacy = [sw stringByTrimmingCharactersInSet:[NSCharacterSet characterSetWithCharactersInString:@"/"]];
    NSString *legacyEntryAbs = SXContainedPath(dir, cleanLegacy);
    if (!legacyEntryAbs) return NO;  // manifest points outside the extension directory
    NSString *legacyDirRel = [cleanLegacy stringByDeletingLastPathComponent];
    NSString *recoveredBase = @"background.js";
    NSString *legacyContent = [NSString stringWithContentsOfFile:legacyEntryAbs encoding:NSUTF8StringEncoding error:nil];
    if (legacyContent.length) {
      NSRange r1 = [legacyContent rangeOfString:@"'./"];
      if (r1.location != NSNotFound) {
        NSUInteger start = r1.location + 3;
        NSRange r2 = [legacyContent rangeOfString:@"'" options:0 range:NSMakeRange(start, legacyContent.length - start)];
        if (r2.location != NSNotFound && r2.location > start) {
          recoveredBase = [legacyContent substringWithRange:NSMakeRange(start, r2.location - start)];
        }
      }
    }
    [fm removeItemAtPath:legacyEntryAbs error:nil];
    sw = legacyDirRel.length > 0 ? [legacyDirRel stringByAppendingPathComponent:recoveredBase] : recoveredBase;
    bg[@"service_worker"] = sw;
    manifest[@"background"] = bg;
    NSData *restored = [NSJSONSerialization dataWithJSONObject:manifest options:NSJSONWritingPrettyPrinted error:nil];
    if (restored) {
      [restored writeToFile:manifestPath atomically:YES];
    }
  }

  // Convert Safari/Firefox-style MV3 `background.scripts` manifests (e.g. Content Shield)
  // into a Chromium-compatible `background.service_worker` wrapper (`sx-bg-sw.js`) so their
  // background script actually boots and handles `runtime.sendMessage`.
  if ([manifest[@"manifest_version"] integerValue] == 3 && !sw.length &&
      [bg[@"scripts"] isKindOfClass:[NSArray class]]) {
    NSArray *scripts = bg[@"scripts"];
    NSMutableArray<NSString *> *quoted = [NSMutableArray array];
    for (id s in scripts) {
      if (![s isKindOfClass:[NSString class]]) continue;
      NSString *clean = [(NSString *)s stringByTrimmingCharactersInSet:[NSCharacterSet characterSetWithCharactersInString:@"/"]];
      if (!clean.length) continue;
      NSString *esc = [clean stringByReplacingOccurrencesOfString:@"\\" withString:@"\\\\"];
      esc = [esc stringByReplacingOccurrencesOfString:@"'" withString:@"\\'"];
      [quoted addObject:[NSString stringWithFormat:@"'/%@'", esc]];
    }
    if (quoted.count > 0) {
      NSString *wrapperName = @"sx-bg-sw.js";
      NSString *wrapperAbs = [dir stringByAppendingPathComponent:wrapperName];
      NSString *wrapperBody = [NSString stringWithFormat:
          @"if(typeof globalThis.browser==='undefined'&&typeof chrome!=='undefined'){globalThis.browser=chrome;}\n"
          @"importScripts(%@);\n",
          [quoted componentsJoinedByString:@", "]];
      [wrapperBody writeToFile:wrapperAbs atomically:YES encoding:NSUTF8StringEncoding error:nil];
      [bg removeObjectForKey:@"scripts"];
      [bg removeObjectForKey:@"persistent"];
      bg[@"service_worker"] = wrapperName;
      manifest[@"background"] = bg;
      NSData *updated = [NSJSONSerialization dataWithJSONObject:manifest options:NSJSONWritingPrettyPrinted error:nil];
      if (updated) {
        [updated writeToFile:manifestPath atomically:YES];
      }
      sw = wrapperName;
      NSLog(@"[Safarium] Converted MV3 background.scripts -> %@ in %@", wrapperName, [dir lastPathComponent]);
    }
  }

  if ([manifest[@"manifest_version"] integerValue] != 3 || !sw.length) return repairedConverted;

  [self startBridgeServerIfNeeded];
  if (_bridgePort == 0 || _bridgeToken.empty()) return NO;

  NSString *cleanSW = [sw stringByTrimmingCharactersInSet:[NSCharacterSet characterSetWithCharactersInString:@"/"]];
  if (!cleanSW.length) return NO;
  NSString *swAbsPath = SXContainedPath(dir, cleanSW);
  if (!swAbsPath) return NO;  // manifest service_worker escapes the extension directory
  NSString *swContent = [NSString stringWithContentsOfFile:swAbsPath encoding:NSUTF8StringEncoding error:nil];
  if (!swContent.length) return NO;

  // Strip the previous bridge block or ES-module bridge import before injecting the current session.
  NSString *cleanBody = swContent;
  for (NSArray<NSString *> *pair in @[
         @[ @"/*SX_SW_BRIDGE_START_V2*/", @"/*SX_SW_BRIDGE_END_V2*/" ],
         @[ @"/*SX_SW_BRIDGE_START_V3*/", @"/*SX_SW_BRIDGE_END_V3*/" ],
         @[ @"/*SX_SW_BRIDGE_START_V4*/", @"/*SX_SW_BRIDGE_END_V4*/" ],
         @[ @"/*SX_SW_BRIDGE_START_V5*/", @"/*SX_SW_BRIDGE_END_V5*/" ],
         @[ @"/*SX_SW_BRIDGE_START_V6*/", @"/*SX_SW_BRIDGE_END_V6*/" ],
         @[ @"/*SX_SW_BRIDGE_START_V7*/", @"/*SX_SW_BRIDGE_END_V7*/" ],
         @[ @"/*SX_SW_BRIDGE_START_V8*/", @"/*SX_SW_BRIDGE_END_V8*/" ],
         @[ @"/*SX_SW_BRIDGE_START_V9*/", @"/*SX_SW_BRIDGE_END_V9*/" ],
         @[ @"/*SX_SW_BRIDGE_START_V10*/", @"/*SX_SW_BRIDGE_END_V10*/" ],
         @[ @"/*SX_SW_BRIDGE_START_V11*/", @"/*SX_SW_BRIDGE_END_V11*/" ],
         @[ @"/*SX_SW_BRIDGE_START_V12*/", @"/*SX_SW_BRIDGE_END_V12*/" ],
         @[ @"/*SX_SW_BRIDGE_START_V13*/", @"/*SX_SW_BRIDGE_END_V13*/" ],
         @[ @"/*SX_SW_BRIDGE_START_V14*/", @"/*SX_SW_BRIDGE_END_V14*/" ],
         @[ @"/*SX_SW_BRIDGE_START_V15*/", @"/*SX_SW_BRIDGE_END_V15*/" ],
         @[ @"/*SX_SW_BRIDGE_START_V16*/", @"/*SX_SW_BRIDGE_END_V16*/" ],
         @[ @"/*SX_SW_BRIDGE_START_V17*/", @"/*SX_SW_BRIDGE_END_V17*/" ],
         @[ @"/*SX_SW_BRIDGE_START_V18*/", @"/*SX_SW_BRIDGE_END_V18*/" ],
         @[ @"/*SX_SW_BRIDGE_START_V19*/", @"/*SX_SW_BRIDGE_END_V19*/" ],
         @[ @"/*SX_SW_BRIDGE_START_V20*/", @"/*SX_SW_BRIDGE_END_V20*/" ],
         @[ @"/*SX_SW_BRIDGE_START_V21*/", @"/*SX_SW_BRIDGE_END_V21*/" ],
         @[ @"/*SX_SW_BRIDGE_START_V22*/", @"/*SX_SW_BRIDGE_END_V22*/" ],
         @[ @"/*SX_SW_BRIDGE_START_V23*/", @"/*SX_SW_BRIDGE_END_V23*/" ],
         @[ @"/*SX_SW_BRIDGE_START_V24*/", @"/*SX_SW_BRIDGE_END_V24*/" ]
       ]) {
    NSRange sRange = [cleanBody rangeOfString:pair[0]];
    NSRange eRange = [cleanBody rangeOfString:pair[1]];
    if (sRange.location != NSNotFound && eRange.location != NSNotFound && eRange.location > sRange.location) {
      NSUInteger afterEnd = NSMaxRange(eRange);
      while (afterEnd < cleanBody.length &&
             ([cleanBody characterAtIndex:afterEnd] == '\n' || [cleanBody characterAtIndex:afterEnd] == '\r')) {
        afterEnd++;
      }
      cleanBody = [[cleanBody substringToIndex:sRange.location]
          stringByAppendingString:[cleanBody substringFromIndex:afterEnd]];
    }
  }
  NSString *modImportLine = @"import \"/sx-sw-bridge-mod.js\";\n";
  while ([cleanBody hasPrefix:modImportLine]) {
    cleanBody = [cleanBody substringFromIndex:modImportLine.length];
  }

  NSString *startMarker = @"/*SX_SW_BRIDGE_START_V24*/";
  NSString *endMarker = @"/*SX_SW_BRIDGE_END_V24*/";
  NSString *loopbackHost = [NSString stringWithFormat:@"%d.%d.%d.%d", 127, 0, 0, 1];
  NSString *baseURL = [NSString stringWithFormat:@"http://%@:%u", loopbackHost, (unsigned)_bridgePort];
  NSString *canonDir = [[dir stringByStandardizingPath] stringByResolvingSymlinksInPath];
  const std::string extKey = SXBridgeKeyForDirectory(canonDir);
  BOOL expectsDynScripts = NO;
  NSArray *manifestPerms = [manifest[@"permissions"] isKindOfClass:[NSArray class]] ? manifest[@"permissions"] : nil;
  if ([manifestPerms containsObject:@"scripting"]) {
    if ([manifestPerms containsObject:@"declarativeNetRequest"] ||
        [manifestPerms containsObject:@"declarativeNetRequestWithHostAccess"]) {
      expectsDynScripts = YES;
    } else if (self.profileRootDir.length) {
      NSDictionary *chromium = SXChromiumExtensionSettings(self.profileRootDir);
      NSString *compPath = SXComparableExtensionPath(canonDir);
      for (NSDictionary *s in chromium.allValues) {
        if (![s isKindOfClass:[NSDictionary class]] || ![s[@"path"] isKindOfClass:[NSString class]]) continue;
        if ([SXComparableExtensionPath(s[@"path"]) isEqualToString:compPath]) {
          NSArray *pats = [s[@"persistent_script_url_patterns"] isKindOfClass:[NSArray class]]
                              ? s[@"persistent_script_url_patterns"]
                              : nil;
          if (pats.count > 0) expectsDynScripts = YES;
          break;
        }
      }
    }
  }
  {
    std::lock_guard<std::mutex> lock(_bridgeMutex);
    _bridgeDirByKey[extKey] = canonDir.UTF8String;
    _bridgePagePatterns[extKey] = SXRequiredPagePatterns(canonDir);
    if (expectsDynScripts) {
      _expectedStartupDynExtKeys.insert(extKey);
    }
  }
  NSString *tokStr = [NSString stringWithUTF8String:SXBridgeTokenForKey(_bridgeToken, extKey).c_str()];
  NSString *keyStr = [NSString stringWithUTF8String:extKey.c_str()];

  // Managed and unpacked copies have different extension IDs. Match the two
  // registrations in the original worker before adding our own bridge.
  BOOL guardPasskeys = [cleanBody containsString:@"fido2-page-script-registration"] &&
                       [cleanBody containsString:@"fido2-content-script-registration"];
  {
    std::lock_guard<std::mutex> lock(_bridgeMutex);
    if (guardPasskeys) {
      _passkeyExtensionDirs.insert(canonDir.UTF8String);
    } else {
      _passkeyExtensionDirs.erase(canonDir.UTF8String);
    }
  }
  [self refreshPasskeyExtensionFlag];
  NSString *bridgeBlock = [NSString stringWithFormat:@"%@\n%@('%@','%@','%@',%@);\n"
      "(function(){try{\n"
      "if(globalThis.__sxSwBridgeInstalled)return;globalThis.__sxSwBridgeInstalled=true;\n"
      "if(typeof chrome==='undefined'||!chrome)return;\n"
      "const BASE='%@',TOK='%@',KEY='%@';\n"
      "const EXT_ID=(chrome.runtime&&chrome.runtime.id)||'';\n"
      "const postJSON=(path,obj)=>{if(!EXT_ID)return;try{fetch(BASE+path+'?token='+TOK+'&key='+KEY,{method:'POST',headers:{'Content-Type':'text/plain;charset=UTF-8'},body:JSON.stringify(obj)}).catch(()=>{});}catch(_){}};\n"
      "const isWebTab=(t)=>!!(t&&typeof t.id==='number'&&t.id>=0&&typeof t.url==='string'&&/^https?:\\/\\//i.test(t.url));\n"
      "let pageWithheld=false;\n"
      "let lastActiveTabId=null,lastActiveTab=null,lastTabSeq=0,sxActiveTab=null,lastRealTab=null;\n"
      "const tabUrls=new Map(),synthTabs=new Map(),realTabsById=new Map(),realTabsByUrl=new Map(),reportedRealTabs=new Map();\n"
      "const tabActivatedListeners=new Set(),tabUpdatedListeners=new Set();\n"
      "const tabUrlKey=(url,incog)=>((incog?'1|':'0|')+String(url||''));\n"
      "const findRealTabForUrl=(url,incog)=>{\n"
      "  if(!url)return null;\n"
      "  const wantIncog=(typeof incog==='boolean')?incog:null;\n"
      "  const matchesIncog=(t)=>wantIncog===null||(!!t.incognito===wantIncog);\n"
      "  if(wantIncog!==null){\n"
      "    const kExact=realTabsByUrl.get(tabUrlKey(url,wantIncog));\n"
      "    if(kExact&&matchesIncog(kExact)&&realTabsById.get(kExact.id)?.url===url)return kExact;\n"
      "  }\n"
      "  for(const t of realTabsById.values()){if(t&&matchesIncog(t)&&t.url===url)return t;}\n"
      "  if(wantIncog===null){\n"
      "    const exact=realTabsByUrl.get(url);\n"
      "    if(exact&&realTabsById.get(exact.id)?.url===url)return exact;\n"
      "  }\n"
      "  return null;\n"
      "};\n"
      "const SYNTH_BASE=-500000000;\n"
      "const isSynthTabId=(tid)=>typeof tid==='number'&&(synthTabs.has(tid)||(tid<=SYNTH_BASE&&tid>-1000000000));\n"
      "const remapRealTabId=(tid)=>{\n"
      "  if(typeof tid!=='number')return tid;\n"
      "  if(!isSynthTabId(tid))return tid;\n"
      "  const st=synthTabs.get(tid)||null;\n"
      "  const targetUrl=(st&&st.url)||(sxActiveTab&&sxActiveTab.url)||'';\n"
      "  const targetIncog=(st&&typeof st.incognito==='boolean')?st.incognito:(sxActiveTab&&typeof sxActiveTab.incognito==='boolean'?sxActiveTab.incognito:null);\n"
      "  const match=findRealTabForUrl(targetUrl,targetIncog);\n"
      "  return (match&&typeof match.id==='number')?match.id:tid;\n"
      "};\n"
      "const rememberRealTab=(tab)=>{\n"
      "  if(!tab||typeof tab.id!=='number'||synthTabs.has(tab.id))return;\n"
      "  if(typeof tab.url==='string'&&tab.url.length>0)tabUrls.set(tab.id,tab.url);\n"
      "  if(!isWebTab(tab))return;\n"
      "  const inc=!!tab.incognito;\n"
      "  const copy=Object.assign({},tab,{incognito:inc,active:true,highlighted:true,selected:true});\n"
      "  realTabsById.set(tab.id,copy);\n"
      "  realTabsByUrl.set(tabUrlKey(tab.url,inc),copy);\n"
      "  if(!inc)realTabsByUrl.set(tab.url,copy);\n"
      "  lastRealTab=copy;\n"
      "  lastActiveTabId=tab.id;\n"
      "  lastActiveTab=copy;\n"
      "  const repKey=(inc?'1|':'0|')+tab.url;\n"
      "  if(reportedRealTabs.get(tab.id)!==repKey){\n"
      "    reportedRealTabs.set(tab.id,repKey);\n"
      "    postJSON('/real-tab',{extId:EXT_ID,tabId:tab.id,url:tab.url,incognito:inc});\n"
      "  }\n"
      "  if(sxActiveTab&&!!sxActiveTab.incognito===inc&&sxActiveTab.url===tab.url){\n"
      "    const wasChanged=sxActiveTab.id!==copy.id||sxActiveTab.url!==copy.url;\n"
      "    sxActiveTab=copy;\n"
      "    if(wasChanged){\n"
      "      const actInfo={tabId:copy.id,windowId:typeof copy.windowId==='number'?copy.windowId:1};\n"
      "      for(const fn of tabActivatedListeners){try{fn(actInfo);}catch(_){}}\n"
      "      const changeInfo={url:copy.url,status:'complete'};\n"
      "      for(const fn of tabUpdatedListeners){try{fn(copy.id,changeInfo,Object.assign({},copy));}catch(_){}}\n"
      "    }\n"
      "  }\n"
      "};\n"
      "const rawTabs=chrome.tabs||null;\n"
      "const origQuery=(rawTabs&&typeof rawTabs.query==='function')?rawTabs.query.bind(rawTabs):null;\n"
      "const origGet=(rawTabs&&typeof rawTabs.get==='function')?rawTabs.get.bind(rawTabs):null;\n"
      "const origSendMessage=(rawTabs&&typeof rawTabs.sendMessage==='function')?rawTabs.sendMessage.bind(rawTabs):null;\n"
      "const resolveTabUrl=(tid,cb)=>{\n"
      "  if(typeof tid!=='number'||tid<0){cb(null);return;}\n"
      "  const cached=tabUrls.get(tid);\n"
      "  if(cached){cb(cached);return;}\n"
      "  const rt=realTabsById.get(tid);\n"
      "  if(rt&&rt.url){cb(rt.url);return;}\n"
      "  const st=synthTabs.get(tid);\n"
      "  if(st&&st.url){cb(st.url);return;}\n"
      "  if(sxActiveTab&&sxActiveTab.id===tid&&sxActiveTab.url){cb(sxActiveTab.url);return;}\n"
      "  if(origGet){try{origGet(tid,(tab)=>{if(chrome.runtime&&chrome.runtime.lastError){cb(null);return;}if(tab&&typeof tab.url==='string'){tabUrls.set(tid,tab.url);cb(tab.url);}else{cb(null);}});return;}catch(_){}}\n"
      "  cb(null);\n"
      "};\n"
      "const lastSentBadges=new Map();\n"
      "const reportBadge=(tid,url,txt)=>{\n"
      "  const key=(tid===null?'global':(url||('tab:'+tid)));\n"
      "  if(lastSentBadges.get(key)===txt)return;\n"
      "  lastSentBadges.set(key,txt);\n"
      "  postJSON('/badge',{extId:EXT_ID,tabId:tid,tabUrl:url,text:txt});\n"
      "};\n"
      "const getAct=()=>chrome.action||chrome.browserAction||(typeof browser!=='undefined'&&browser&&(browser.action||browser.browserAction))||null;\n"
      "const syncAllBadges=()=>{\n"
      "  try{\n"
      "    const act=getAct();\n"
      "    if(!act||typeof act.getBadgeText!=='function')return;\n"
      "    try{act.getBadgeText({},(txt)=>{if(chrome.runtime&&chrome.runtime.lastError)return;if(typeof txt==='string'&&txt.length>0)reportBadge(null,null,txt);});}catch(_){}\n"
      "    if(origQuery){\n"
      "      origQuery({},(tabs)=>{\n"
      "        if(chrome.runtime&&chrome.runtime.lastError||!Array.isArray(tabs))return;\n"
      "        for(const t of tabs){\n"
      "          if(!isWebTab(t))continue;\n"
      "          tabUrls.set(t.id,t.url);\n"
      "          try{act.getBadgeText({tabId:t.id},(txt)=>{if(chrome.runtime&&chrome.runtime.lastError)return;if(typeof txt==='string')reportBadge(t.id,t.url,txt);});}catch(_){}\n"
      "        }\n"
      "      });\n"
      "    }\n"
      "  }catch(_){}\n"
      "};\n"
      "const makeSynthTab=(id,url,title,incog)=>({\n"
      "  id:(typeof id==='number'&&id!==0)?id:(SYNTH_BASE-1),\n"
      "  index:0,windowId:1,active:true,highlighted:true,selected:true,pinned:false,incognito:!!incog,\n"
      "  status:'complete',url:url||'',pendingUrl:url||'',title:title||'',width:1200,height:800\n"
      "});\n"
      "const respondMaybeCb=(val,cb)=>{\n"
      "  if(typeof cb==='function'){Promise.resolve().then(()=>cb(val));return;}\n"
      "  return Promise.resolve(val);\n"
      "};\n"
      "const safeNativeAction=(origFn,details,cb)=>{\n"
      "  const tid=(details&&typeof details.tabId==='number')?details.tabId:null;\n"
      "  if(tid!==null&&synthTabs.has(tid)){\n"
      "    return respondMaybeCb(undefined,cb);\n"
      "  }\n"
      "  try{\n"
      "    if(typeof cb==='function'){\n"
      "      let called=false;\n"
      "      const safeCb=(...a)=>{if(called)return;called=true;try{void (chrome.runtime&&chrome.runtime.lastError);}catch(_){} try{cb(...a);}catch(_){}};\n"
      "      try{origFn(details,safeCb);}catch(_){safeCb();}\n"
      "      return;\n"
      "    }\n"
      "    const res=origFn(details);\n"
      "    if(res&&typeof res.then==='function')return res.catch(()=>undefined);\n"
      "    return Promise.resolve(res);\n"
      "  }catch(_){return respondMaybeCb(undefined,cb);}\n"
      "};\n"
      "const hydrateKnownRealTabs=(ids)=>{\n"
      "  if(!origGet||!Array.isArray(ids))return;\n"
      "  for(const kid of ids){\n"
      "    if(typeof kid!=='number'||kid<=0||realTabsById.has(kid))continue;\n"
      "    try{origGet(kid,(t)=>{if(chrome.runtime&&chrome.runtime.lastError)return;if(t&&isWebTab(t))rememberRealTab(t);});}catch(_){}\n"
      "  }\n"
      "};\n"
      "const applyNativeActiveTab=(tabId,url,title,incog,realTabIdHint,knownIds)=>{\n"
      "  pageWithheld=tabId===0;\n"
      "  hydrateKnownRealTabs(knownIds);\n"
      "  const prev=sxActiveTab;\n"
      "  const cleanUrl=typeof url==='string'?url:'';\n"
      "  const isIncog=!!incog;\n"
      "  if(!/^https?:\\/\\//i.test(cleanUrl)){\n"
      "    sxActiveTab=null;\n"
      "    return;\n"
      "  }\n"
      "  let realMatch=(typeof realTabIdHint==='number'&&realTabIdHint>0)?realTabsById.get(realTabIdHint):null;\n"
      "  if(!realMatch||realMatch.url!==cleanUrl||!!realMatch.incognito!==isIncog)realMatch=findRealTabForUrl(cleanUrl,isIncog);\n"
      "  let tabObj;\n"
      "  if(realMatch){\n"
      "    tabObj=Object.assign({},realMatch,{url:realMatch.url||cleanUrl,incognito:isIncog,active:true,highlighted:true,selected:true});\n"
      "    realTabsById.set(tabObj.id,tabObj);\n"
      "    realTabsByUrl.set(tabUrlKey(cleanUrl,isIncog),tabObj);\n"
      "    if(!isIncog)realTabsByUrl.set(cleanUrl,tabObj);\n"
      "    tabUrls.set(tabObj.id,tabObj.url);\n"
      "  }else if(typeof realTabIdHint==='number'&&realTabIdHint>0){\n"
      "    tabObj=makeSynthTab(realTabIdHint,cleanUrl,title,isIncog);\n"
      "    realTabsById.set(realTabIdHint,tabObj);\n"
      "    realTabsByUrl.set(tabUrlKey(cleanUrl,isIncog),tabObj);\n"
      "    if(!isIncog)realTabsByUrl.set(cleanUrl,tabObj);\n"
      "    tabUrls.set(realTabIdHint,cleanUrl);\n"
      "    if(origGet){try{origGet(realTabIdHint,(t)=>{if(chrome.runtime&&chrome.runtime.lastError)return;if(t&&isWebTab(t))rememberRealTab(t);});}catch(_){}}\n"
      "  }else{\n"
      "    const synthId=(typeof tabId==='number'&&tabId>0)?(SYNTH_BASE-tabId):(SYNTH_BASE-1);\n"
      "    tabObj=makeSynthTab(synthId,cleanUrl,title,isIncog);\n"
      "    synthTabs.set(synthId,tabObj);\n"
      "    tabUrls.set(synthId,cleanUrl);\n"
      "  }\n"
      "  sxActiveTab=tabObj;\n"
      // A pending CEF browser has no extension tab ID yet. The first real
      // sender promotes it in rememberRealTab and emits both events there.
      "  if(isSynthTabId(tabObj.id))return;\n"
      "  const idChanged=!prev||prev.id!==tabObj.id;\n"
      "  const urlChanged=!prev||prev.url!==tabObj.url||!!prev.incognito!==!!tabObj.incognito;\n"
      "  if(idChanged){\n"
      "    const actInfo={tabId:tabObj.id,windowId:typeof tabObj.windowId==='number'?tabObj.windowId:1};\n"
      "    for(const fn of tabActivatedListeners){try{fn(actInfo);}catch(_){}}\n"
      "  }\n"
      "  if(idChanged||urlChanged){\n"
      "    const changeInfo={url:tabObj.url,status:'complete'};\n"
      "    for(const fn of tabUpdatedListeners){try{fn(tabObj.id,changeInfo,Object.assign({},tabObj));}catch(_){}}\n"
      "  }\n"
      "  setTimeout(syncAllBadges,350);\n"
      "};\n"
      "if(origQuery){\n"
      "  try{origQuery({},(tabs)=>{if(chrome.runtime&&chrome.runtime.lastError)return;if(Array.isArray(tabs)){for(const t of tabs){if(t&&typeof t.id==='number'&&typeof t.url==='string')tabUrls.set(t.id,t.url);if(isWebTab(t))realTabsById.set(t.id,t);}}});}catch(_){}\n"
      "  try{chrome.runtime&&chrome.runtime.onMessage&&chrome.runtime.onMessage.addListener((_m,s)=>{if(s&&s.tab)rememberRealTab(s.tab);});}catch(_){}\n"
      "  try{chrome.runtime&&chrome.runtime.onConnect&&chrome.runtime.onConnect.addListener((p)=>{if(p&&p.sender&&p.sender.tab)rememberRealTab(p.sender.tab);});}catch(_){}\n"
      "  try{rawTabs.onUpdated&&rawTabs.onUpdated.addListener((tid,ci,tab)=>{if(typeof tid==='number'&&ci&&typeof ci.url==='string')tabUrls.set(tid,ci.url);if(tab&&typeof tab.id==='number'&&typeof tab.url==='string')tabUrls.set(tab.id,tab.url);if(tab&&isWebTab(tab)&&((ci&&(ci.url||ci.status==='complete'))||lastActiveTabId===null||tab.id===lastActiveTabId))rememberRealTab(tab);if(ci&&(ci.status==='complete'||ci.url)){setTimeout(syncAllBadges,350);}});}catch(_){}\n"
      "  try{rawTabs.onActivated&&rawTabs.onActivated.addListener((info)=>{if(!info||typeof info.tabId!=='number'||!origGet)return;try{origGet(info.tabId,(tab)=>{if(chrome.runtime&&chrome.runtime.lastError)return;if(tab)rememberRealTab(tab);setTimeout(syncAllBadges,250);});}catch(_){}});}catch(_){}\n"
      "  try{rawTabs.onRemoved&&rawTabs.onRemoved.addListener((tid)=>{tabUrls.delete(tid);realTabsById.delete(tid);if(tid===lastActiveTabId){lastActiveTabId=null;lastActiveTab=null;}});}catch(_){}\n"
      "  try{chrome.webNavigation&&chrome.webNavigation.onCommitted&&chrome.webNavigation.onCommitted.addListener((d)=>{if(!d||d.frameId!==0||typeof d.tabId!=='number'||!/^https?:\\/\\//i.test(d.url||''))return;tabUrls.set(d.tabId,d.url);lastActiveTabId=d.tabId;if(origGet){try{origGet(d.tabId,(tab)=>{if(chrome.runtime&&chrome.runtime.lastError)return;if(tab)rememberRealTab(tab);});}catch(_){}}setTimeout(syncAllBadges,450);});}catch(_){}\n"
      "  const callOrigQuery=(q)=>new Promise((resolve)=>{try{origQuery(q||{},(tabs)=>{if(chrome.runtime&&chrome.runtime.lastError)return resolve([]);resolve(Array.isArray(tabs)?tabs:[]);});}catch(_){resolve([]);}});\n"
      "  const callOrigGet=(tid)=>new Promise((resolve)=>{if(!origGet||typeof tid!=='number'||tid<0)return resolve(null);try{origGet(tid,(t)=>{if(chrome.runtime&&chrome.runtime.lastError)return resolve(null);resolve(t||null);});}catch(_){resolve(null);}});\n"
      "  const matchUrlPattern=(pat,url)=>{\n"
      "    if(!pat)return true;if(!url)return false;\n"
      "    return [].concat(pat).some((p)=>{\n"
      "      p=String(p||'');if(p==='<all_urls>'||p==='*')return true;\n"
      "      const esc=p.replace(/[.+?^${}()|[\\]\\\\]/g,'\\\\$&').replace(/\\*/g,'.*');\n"
      "      try{return new RegExp('^'+esc+'$','i').test(url);}catch(_){return url.indexOf(p.replace(/\\*/g,''))>=0;}\n"
      "    });\n"
      "  };\n"
      "  // Chromium's chrome.tabs.query omits tabs hosted in Safarium's separate OTR CefRequestContext even though\n"
      "  // chrome.tabs.get(id) / tabs.sendMessage(id) / scripting.executeScript work on them. Validate tracked\n"
      "  // non-enumerated tabs via origGet and merge live ones (especially incognito tabs) into query results.\n"
      "  const collectMergedTabs=async(origAll)=>{\n"
      "    const byId=new Map();\n"
      "    for(const t of origAll){if(t&&typeof t.id==='number'){byId.set(t.id,t);if(isWebTab(t)){tabUrls.set(t.id,t.url);realTabsById.set(t.id,t);realTabsByUrl.set(tabUrlKey(t.url,!!t.incognito),t);}}}\n"
      "    const extras=[];\n"
      "    for(const [tid,cached] of Array.from(realTabsById.entries())){\n"
      "      if(byId.has(tid)||synthTabs.has(tid))continue;\n"
      "      extras.push(tid);\n"
      "    }\n"
      "    if(extras.length>0){\n"
      "      const verified=await Promise.all(extras.map((tid)=>callOrigGet(tid)));\n"
      "      for(let i=0;i<extras.length;i++){\n"
      "        const live=verified[i];\n"
      "        if(live&&typeof live.id==='number'){\n"
      "          byId.set(live.id,live);\n"
      "          if(isWebTab(live)){tabUrls.set(live.id,live.url);realTabsById.set(live.id,live);realTabsByUrl.set(tabUrlKey(live.url,!!live.incognito),live);}\n"
      "        }else{\n"
      "          realTabsById.delete(extras[i]);\n"
      "          tabUrls.delete(extras[i]);\n"
      "        }\n"
      "      }\n"
      "    }\n"
      "    return Array.from(byId.values());\n"
      "  };\n"
      "  const patchTabsNs=(ns)=>{\n"
      "    if(!ns||!ns.tabs||ns.__sxSwTabsPatched)return;\n"
      "    const tabsObj=ns.tabs;\n"
      "    const winCurrent=(ns.windows&&typeof ns.windows.WINDOW_ID_CURRENT==='number')?ns.windows.WINDOW_ID_CURRENT:-2;\n"
      "    const wrappedQuery=function(queryInfo,cb){\n"
      "      const hasCb=typeof cb==='function';\n"
      "      const q=queryInfo&&typeof queryInfo==='object'?queryInfo:{};\n"
      "      if(q.windowType&&q.windowType!=='normal'){return hasCb?origQuery(queryInfo,cb):origQuery(queryInfo);}\n"
      "      const isAllLookup=Object.keys(q).length===0;\n"
      "      const isActiveLookup=!!(q.active===true&&!q.url&&!q.windowType&&(q.currentWindow===true||q.lastFocusedWindow===true||q.windowId===winCurrent||q.windowId===-1||Object.keys(q).length===1));\n"
      "      const p=Promise.all([callOrigQuery(q),callOrigQuery({})]).then(async([origTabs,rawAll])=>{\n"
      "        const allTabs=await collectMergedTabs(rawAll);\n"
      "        const liveWebTabs=allTabs.filter(isWebTab);\n"
      "        if(isActiveLookup&&pageWithheld)return origTabs;\n"
      "        if(isActiveLookup){\n"
      "          if(sxActiveTab){\n"
      "            const wantInc=!!sxActiveTab.incognito;\n"
      "            const byExactId=!isSynthTabId(sxActiveTab.id)?liveWebTabs.find((t)=>t.id===sxActiveTab.id&&!!t.incognito===wantInc):null;\n"
      "            const match=byExactId?.url===sxActiveTab.url?byExactId:liveWebTabs.find(t=>!!t.incognito===wantInc&&t.url===sxActiveTab.url);\n"
      "            if(match){rememberRealTab(match);return [Object.assign({},match,{active:true,highlighted:true,selected:true})];}\n"
      "            return isSynthTabId(sxActiveTab.id)?[]:[Object.assign({},sxActiveTab)];\n"
      "          }\n"
      "          if(lastActiveTabId!==null){\n"
      "            const liveMatch=liveWebTabs.find((t)=>t.id===lastActiveTabId);\n"
      "            if(liveMatch){lastActiveTab=Object.assign({},liveMatch,{active:true,highlighted:true,selected:true});return [lastActiveTab];}\n"
      "          }\n"
      "          const origWeb=origTabs.find(isWebTab);\n"
      "          if(origWeb){rememberRealTab(origWeb);return [Object.assign({},origWeb,{active:true,highlighted:true,selected:true})];}\n"
      "          if(liveWebTabs.length>0){const chosen=liveWebTabs.find((t)=>t.active)||liveWebTabs[liveWebTabs.length-1];rememberRealTab(chosen);return [Object.assign({},chosen,{active:true,highlighted:true,selected:true})];}\n"
      "          if(lastActiveTab&&isWebTab(lastActiveTab)){return [Object.assign({},lastActiveTab)];}\n"
      "          return origTabs;\n"
      "        }\n"
      "        if(isAllLookup){\n"
      "          if(sxActiveTab&&!isSynthTabId(sxActiveTab.id)&&!allTabs.some((t)=>t&&t.id===sxActiveTab.id)){\n"
      "            const realCached=findRealTabForUrl(sxActiveTab.url,!!sxActiveTab.incognito);\n"
      "            const chosen=realCached?Object.assign({},realCached,{active:true,highlighted:true,selected:true}):Object.assign({},sxActiveTab);\n"
      "            if(!allTabs.some((t)=>t&&t.id===chosen.id))return [chosen].concat(allTabs);\n"
      "          }\n"
      "          return allTabs;\n"
      "        }\n"
      "        // Filtered queries (e.g. {url:...}, {windowId:-1}, {incognito:true}): augment origTabs with matching\n"
      "        // live tabs that Chromium's query skipped (incognito tabs in the separate OTR context).\n"
      "        const seen=new Set(origTabs.map((t)=>t&&t.id));\n"
      "        const extra=allTabs.filter((t)=>{\n"
      "          if(!t||seen.has(t.id))return false;\n"
      "          if(q.url&&!matchUrlPattern(q.url,t.url))return false;\n"
      "          if(typeof q.incognito==='boolean'&&!!t.incognito!==q.incognito)return false;\n"
      "          if(q.active===true&&!(sxActiveTab&&sxActiveTab.id===t.id)&&!t.active)return false;\n"
      "          if(typeof q.windowId==='number'&&q.windowId!==winCurrent&&q.windowId!==-1&&t.windowId!==q.windowId)return false;\n"
      "          return true;\n"
      "        });\n"
      "        return origTabs.concat(extra);\n"
      "      });\n"
      "      if(hasCb){p.then((res)=>cb(res));return;}\n"
      "      return p;\n"
      "    };\n"
      "    const wrappedGet=function(tid,cb){\n"
      "      if(typeof tid==='number'&&synthTabs.has(tid)){\n"
      "        return respondMaybeCb(Object.assign({},synthTabs.get(tid)),cb);\n"
      "      }\n"
      "      if(origGet){\n"
      "        const p=new Promise((resolve)=>{\n"
      "          try{\n"
      "            origGet(tid,(t)=>{\n"
      "              if((chrome.runtime&&chrome.runtime.lastError)||!t){\n"
      "                if(typeof tid==='number'&&realTabsById.has(tid))return resolve(Object.assign({},realTabsById.get(tid)));\n"
      "                if(sxActiveTab&&sxActiveTab.id===tid)return resolve(Object.assign({},sxActiveTab));\n"
      "                return resolve(undefined);\n"
      "              }\n"
      "              resolve(t);\n"
      "            });\n"
      "          }catch(_){resolve((typeof tid==='number'&&realTabsById.has(tid))?Object.assign({},realTabsById.get(tid)):(sxActiveTab&&sxActiveTab.id===tid?Object.assign({},sxActiveTab):undefined));}\n"
      "        });\n"
      "        if(typeof cb==='function'){p.then((r)=>cb(r));return;}\n"
      "        return p;\n"
      "      }\n"
      "      const fallback=(typeof tid==='number'&&realTabsById.get(tid))||sxActiveTab;\n"
      "      return respondMaybeCb(fallback?Object.assign({},fallback):undefined,cb);\n"
      "    };\n"
      "    const wrappedCreate=function(props,cb){\n"
      "      let u=(props&&props.url)?String(props.url):'';\n"
      "      if(u&&!/^[a-zA-Z][a-zA-Z0-9+.-]*:/.test(u)){try{if(chrome.runtime&&chrome.runtime.getURL)u=chrome.runtime.getURL(u.replace(/^\\/+/,''));}catch(_){}}\n"
      "      if(u)postJSON('/open-tab',{extId:EXT_ID,url:u});\n"
      "      const created=makeSynthTab(SYNTH_BASE-(Math.floor(Math.random()*90000)+100000),u,'');\n"
      "      return respondMaybeCb(created,cb);\n"
      "    };\n"
      "    const wrappedSendMessage=origSendMessage?function(tid,msg,opts,cb){\n"
      "      const realTid=remapRealTabId(tid);\n"
      "      if(isSynthTabId(realTid)){\n"
      "        const done=typeof opts==='function'?opts:cb;\n"
      "        if(typeof done==='function')return respondMaybeCb(undefined,done);\n"
      "        return Promise.reject(new Error('Tab is not ready for messages'));\n"
      "      }\n"
      "      if(typeof opts==='function'){return origSendMessage(realTid,msg,opts);}\n"
      "      if(typeof cb==='function'){return origSendMessage(realTid,msg,opts,cb);}\n"
      "      return opts!==undefined?origSendMessage(realTid,msg,opts):origSendMessage(realTid,msg);\n"
      "    }:null;\n"
      "    const rawOnAct=tabsObj.onActivated||null;\n"
      "    const origActAdd=(rawOnAct&&typeof rawOnAct.addListener==='function')?rawOnAct.addListener.bind(rawOnAct):null;\n"
      "    const origActRem=(rawOnAct&&typeof rawOnAct.removeListener==='function')?rawOnAct.removeListener.bind(rawOnAct):null;\n"
      "    const wrappedActAdd=origActAdd?function(fn){if(typeof fn==='function'){tabActivatedListeners.add(fn);if(sxActiveTab&&!isSynthTabId(sxActiveTab.id)){const st=sxActiveTab;setTimeout(()=>{if(sxActiveTab!==st||!tabActivatedListeners.has(fn))return;try{fn({tabId:st.id,windowId:st.windowId});}catch(_){}},50);}}return origActAdd(fn);}:null;\n"
      "    const wrappedActRem=origActRem?function(fn){tabActivatedListeners.delete(fn);return origActRem(fn);}:null;\n"
      "    const rawOnUpd=tabsObj.onUpdated||null;\n"
      "    const origUpdAdd=(rawOnUpd&&typeof rawOnUpd.addListener==='function')?rawOnUpd.addListener.bind(rawOnUpd):null;\n"
      "    const origUpdRem=(rawOnUpd&&typeof rawOnUpd.removeListener==='function')?rawOnUpd.removeListener.bind(rawOnUpd):null;\n"
      "    const wrappedUpdAdd=origUpdAdd?function(fn){if(typeof fn==='function'){tabUpdatedListeners.add(fn);if(sxActiveTab&&!isSynthTabId(sxActiveTab.id)){const st=sxActiveTab;setTimeout(()=>{if(sxActiveTab!==st||!tabUpdatedListeners.has(fn))return;try{fn(st.id,{url:st.url,status:'complete'},Object.assign({},st));}catch(_){}},80);}}return origUpdAdd(fn);}:null;\n"
      "    const wrappedUpdRem=origUpdRem?function(fn){tabUpdatedListeners.delete(fn);return origUpdRem(fn);}:null;\n"
      "    let directOk=true;\n"
      "    const trySet=(obj,k,fn)=>{if(!obj||!fn)return;try{Object.defineProperty(obj,k,{value:fn,configurable:true,writable:true});}catch(_){try{obj[k]=fn;}catch(_2){}} if(obj[k]!==fn)directOk=false;};\n"
      "    trySet(tabsObj,'query',wrappedQuery);\n"
      "    trySet(tabsObj,'get',wrappedGet);\n"
      "    trySet(tabsObj,'create',wrappedCreate);\n"
      "    trySet(tabsObj,'sendMessage',wrappedSendMessage);\n"
      "    trySet(rawOnAct,'addListener',wrappedActAdd);\n"
      "    trySet(rawOnAct,'removeListener',wrappedActRem);\n"
      "    trySet(rawOnUpd,'addListener',wrappedUpdAdd);\n"
      "    trySet(rawOnUpd,'removeListener',wrappedUpdRem);\n"
      "    if(!directOk){\n"
      "      try{\n"
      "        const wrapEvt=(raw,addFn,remFn)=>raw?new Proxy(raw,{get(target,p){if(p==='addListener'&&addFn)return addFn;if(p==='removeListener'&&remFn)return remFn;const v=Reflect.get(target,p,target);return typeof v==='function'?v.bind(target):v;}}):null;\n"
      "        const onActProxy=wrapEvt(rawOnAct,wrappedActAdd,wrappedActRem);\n"
      "        const onUpdProxy=wrapEvt(rawOnUpd,wrappedUpdAdd,wrappedUpdRem);\n"
      "        const tabsProxy=new Proxy(tabsObj,{get(target,prop){\n"
      "          if(prop==='query')return wrappedQuery;\n"
      "          if(prop==='get')return wrappedGet;\n"
      "          if(prop==='create')return wrappedCreate;\n"
      "          if(prop==='sendMessage'&&wrappedSendMessage)return wrappedSendMessage;\n"
      "          if(prop==='onActivated'&&onActProxy)return onActProxy;\n"
      "          if(prop==='onUpdated'&&onUpdProxy)return onUpdProxy;\n"
      "          const v=Reflect.get(target,prop,target);\n"
      "          return typeof v==='function'?v.bind(target):v;\n"
      "        }});\n"
      "        Object.defineProperty(ns,'tabs',{value:tabsProxy,configurable:true,writable:true});\n"
      "      }catch(_){}\n"
      "    }\n"
      "    if(ns.scripting){\n"
      "      const sc=ns.scripting;\n"
      "      const wrapScFn=(fnName)=>{\n"
      "        if(typeof sc[fnName]!=='function')return null;\n"
      "        const orig=sc[fnName].bind(sc);\n"
      "        return function(inj,cb){\n"
      "          try{if(inj&&inj.target&&typeof inj.target.tabId==='number'){inj=Object.assign({},inj,{target:Object.assign({},inj.target,{tabId:remapRealTabId(inj.target.tabId)})});}}catch(_){}\n"
      "          return typeof cb==='function'?orig(inj,cb):orig(inj);\n"
      "        };\n"
      "      };\n"
      "      const wrappedMap={};\n"
      "      for(const fnName of ['executeScript','insertCSS','removeCSS']){\n"
      "        const w=wrapScFn(fnName);\n"
      "        if(w){\n"
      "          wrappedMap[fnName]=w;\n"
      "          try{Object.defineProperty(sc,fnName,{value:w,configurable:true,writable:true});}catch(_){try{sc[fnName]=w;}catch(_2){}}\n"
      "        }\n"
      "      }\n"
      "      const needsProxy=Object.keys(wrappedMap).some((k)=>sc[k]!==wrappedMap[k]);\n"
      "      if(needsProxy){\n"
      "        try{const scProxy=new Proxy(sc,{get(t,p){if(wrappedMap[p])return wrappedMap[p];const v=Reflect.get(t,p,t);return typeof v==='function'?v.bind(t):v;}});Object.defineProperty(ns,'scripting',{value:scProxy,configurable:true,writable:true});}catch(_){}\n"
      "      }\n"
      "    }\n"
      "    try{ns.__sxSwTabsPatched=true;}catch(_){}\n"
      "  };\n"
      "  patchTabsNs(chrome);\n"
      "  if(typeof browser!=='undefined'&&browser&&browser!==chrome)patchTabsNs(browser);\n"
      "}\n"
      "const patchActionNs=(ns,propName)=>{\n"
      "  const act=ns&&ns[propName];\n"
      "  if(!act||act.__sxBadgePatched)return;\n"
      "  const origText=typeof act.setBadgeText==='function'?act.setBadgeText.bind(act):null;\n"
      "  const origColor=typeof act.setBadgeBackgroundColor==='function'?act.setBadgeBackgroundColor.bind(act):null;\n"
      "  const origIcon=typeof act.setIcon==='function'?act.setIcon.bind(act):null;\n"
      "  const wrappedText=origText?function(details,cb){\n"
      "    try{\n"
      "      const d=details||{};\n"
      "      const tid=typeof d.tabId==='number'?d.tabId:null;\n"
      "      const txt=d.text==null?'':String(d.text);\n"
      "      if(tid!==null){resolveTabUrl(tid,(u)=>reportBadge(tid,u,txt));}\n"
      "      else{reportBadge(null,null,txt);}\n"
      "    }catch(_){}\n"
      "    return safeNativeAction(origText,details,cb);\n"
      "  }:null;\n"
      "  const wrappedColor=origColor?function(details,cb){\n"
      "    try{\n"
      "      const d=details||{};\n"
      "      if(d.color!==undefined){\n"
      "        const tid=typeof d.tabId==='number'?d.tabId:null;\n"
      "        if(tid!==null){resolveTabUrl(tid,(u)=>postJSON('/badge',{extId:EXT_ID,tabId:tid,tabUrl:u,color:d.color}));}\n"
      "        else{postJSON('/badge',{extId:EXT_ID,tabId:null,tabUrl:null,color:d.color});}\n"
      "      }\n"
      "    }catch(_){}\n"
      "    return safeNativeAction(origColor,details,cb);\n"
      "  }:null;\n"
      "  const wrappedIcon=origIcon?function(details,cb){\n"
      "    return safeNativeAction(origIcon,details,cb);\n"
      "  }:null;\n"
      "  let directOk=true;\n"
      "  if(wrappedText){try{Object.defineProperty(act,'setBadgeText',{value:wrappedText,configurable:true,writable:true});}catch(_){try{act.setBadgeText=wrappedText;}catch(_2){}} if(act.setBadgeText!==wrappedText)directOk=false;}\n"
      "  if(wrappedColor){try{Object.defineProperty(act,'setBadgeBackgroundColor',{value:wrappedColor,configurable:true,writable:true});}catch(_){try{act.setBadgeBackgroundColor=wrappedColor;}catch(_2){}} if(act.setBadgeBackgroundColor!==wrappedColor)directOk=false;}\n"
      "  if(wrappedIcon){try{Object.defineProperty(act,'setIcon',{value:wrappedIcon,configurable:true,writable:true});}catch(_){try{act.setIcon=wrappedIcon;}catch(_2){}} if(act.setIcon!==wrappedIcon)directOk=false;}\n"
      "  if(!directOk){\n"
      "    try{\n"
      "      const actProxy=new Proxy(act,{get(target,p){\n"
      "        if(p==='__sxBadgePatched')return true;\n"
      "        if(p==='setBadgeText'&&wrappedText)return wrappedText;\n"
      "        if(p==='setBadgeBackgroundColor'&&wrappedColor)return wrappedColor;\n"
      "        if(p==='setIcon'&&wrappedIcon)return wrappedIcon;\n"
      "        const v=Reflect.get(target,p,target);\n"
      "        return typeof v==='function'?v.bind(target):v;\n"
      "      }});\n"
      "      Object.defineProperty(ns,propName,{value:actProxy,configurable:true,writable:true});\n"
      "    }catch(_){}\n"
      "  }else{try{act.__sxBadgePatched=true;}catch(_){}}\n"
      "};\n"
      "patchActionNs(chrome,'action');\n"
      "patchActionNs(chrome,'browserAction');\n"
      "if(typeof browser!=='undefined'&&browser&&browser!==chrome){patchActionNs(browser,'action');patchActionNs(browser,'browserAction');}\n"
      "let menuOrder=[],menuMap=new Map(),menuSeq=1,flushTimer=null,pollStarted=false;\n"
      "const clickListeners=new Set();\n"
      "const scheduleFlush=()=>{if(flushTimer)return;flushTimer=setTimeout(()=>{flushTimer=null;const arr=[];for(const id of menuOrder){const it=menuMap.get(id);if(it)arr.push(it);}postJSON('/menus',{extId:EXT_ID,items:arr});},60);};\n"
      "const dispatchMenuClick=async(ev)=>{\n"
      "  if(!ev||!ev.menuItemId)return;\n"
      "  let tab=sxActiveTab||lastActiveTab;\n"
      "  try{\n"
      "    const incHint=sxActiveTab?!!sxActiveTab.incognito:null;\n"
      "    const matchedCached=ev.pageUrl?findRealTabForUrl(ev.pageUrl,incHint):null;\n"
      "    if(matchedCached){tab=matchedCached;}\n"
      "    else if(origQuery){\n"
      "      const all=await new Promise((r)=>origQuery({},(t)=>r(Array.isArray(t)?t:[])));\n"
      "      const web=all.filter(isWebTab);\n"
      "      if(ev.pageUrl){const exact=web.find((t)=>t.url===ev.pageUrl);if(exact)tab=exact;}\n"
      "      if(!tab&&lastActiveTabId!==null){const m=web.find((t)=>t.id===lastActiveTabId);if(m)tab=m;}\n"
      "      if(!tab&&web.length>0){tab=web.find((t)=>t.active)||web[web.length-1];}\n"
      "    }\n"
      "  }catch(_){}\n"
      "  const itemMeta=menuMap.get(String(ev.menuItemId));\n"
      "  const info={menuItemId:ev.menuItemId,parentMenuItemId:itemMeta&&itemMeta.parentId?itemMeta.parentId:undefined,pageUrl:ev.pageUrl||(tab&&tab.url)||'',editable:false};\n"
      "  for(const fn of clickListeners){try{fn(info,tab);}catch(_){}}\n"
      "};\n"
      // Keep native registration intact so hasListener(), removal and worker
      // startup still use Chromium's event system. The host only supplies keys
      // it consumed before the web view could handle them.
      "const commandListeners=new Set(),actionListeners=new Set(),watchedEvents=new WeakSet();\n"
      "const watchEvent=(event,listeners)=>{\n"
      "  if(!event||!event.addListener||!event.removeListener||watchedEvents.has(event))return;\n"
      "  try{\n"
      "    const add=event.addListener.bind(event),remove=event.removeListener.bind(event);\n"
      "    Object.defineProperties(event,{\n"
      "      addListener:{configurable:true,writable:true,value(fn,...args){const r=add(fn,...args);listeners.add(fn);return r;}},\n"
      "      removeListener:{configurable:true,writable:true,value(fn){listeners.delete(fn);return remove(fn);}}\n"
      "    });\n"
      "    watchedEvents.add(event);\n"
      "  }catch(_){}\n"
      "};\n"
      "const watchCommands=ns=>{\n"
      "  watchEvent(ns.commands?.onCommand,commandListeners);\n"
      "  watchEvent(ns.action?.onClicked,actionListeners);\n"
      "  watchEvent(ns.browserAction?.onClicked,actionListeners);\n"
      "  watchEvent(ns.pageAction?.onClicked,actionListeners);\n"
      "};\n"
      "const commandManifest=chrome.runtime.getManifest();\n"
      "if(commandManifest.commands||commandManifest.action||commandManifest.browser_action||commandManifest.page_action){\n"
      "  watchCommands(chrome);\n"
      "  if(typeof browser!=='undefined'&&browser&&browser!==chrome)watchCommands(browser);\n"
      "}\n"
      "const dispatchCommand=(name)=>{\n"
      "  const action=['_execute_action','_execute_browser_action','_execute_page_action'].includes(name);\n"
      "  const tab=sxActiveTab&&!pageWithheld&&!isSynthTabId(sxActiveTab.id)?{...sxActiveTab}:undefined;\n"
      "  for(const fn of [...(action?actionListeners:commandListeners)]){try{if(action)fn(tab);else fn(name,tab);}catch(_){}}\n"
      "};\n"
      "const winRemovedListeners=new Set();\n"
      "const startEventPoll=()=>{\n"
      "  if(pollStarted||!EXT_ID)return;pollStarted=true;\n"
      "  fetch(BASE+'/active-tab?token='+TOK+'&key='+KEY).then((r)=>r.status===200?r.json():null).then((d)=>{\n"
      "    if(d&&typeof d.tabSeq==='number'){if(d.tabSeq<lastTabSeq)return;lastTabSeq=d.tabSeq;applyNativeActiveTab(d.activeTabId,d.activeTabUrl,d.activeTabTitle,!!d.activeTabIncognito,d.realActiveTabId,d.knownRealTabIds);}\n"
      "  }).catch(()=>{});\n"
      "  (async()=>{\n"
      "    while(true){\n"
      "      try{\n"
      "        const resp=await fetch(BASE+'/events?token='+TOK+'&key='+KEY+'&extId='+encodeURIComponent(EXT_ID)+'&tabSeq='+lastTabSeq);\n"
      "        if(resp.status===200){\n"
      "          const data=await resp.json();\n"
      "          if(data&&typeof data.tabSeq==='number'&&data.tabSeq>lastTabSeq){\n"
      "            lastTabSeq=data.tabSeq;\n"
      "            applyNativeActiveTab(data.activeTabId,data.activeTabUrl,data.activeTabTitle,!!data.activeTabIncognito,data.realActiveTabId,null);\n"
      "          }\n"
      "          if(data&&Array.isArray(data.clicks)){for(const c of data.clicks){dispatchMenuClick(c);}}\n"
      "          if(data&&data.tabSeq===lastTabSeq&&Array.isArray(data.commands)){for(const name of data.commands)dispatchCommand(name);}\n"
      "          if(data&&Array.isArray(data.removedWindows)){for(const wid of data.removedWindows){for(const fn of winRemovedListeners){try{fn(wid,{windowId:wid,isWindowClosing:true});}catch(_){}}}}\n"
      "        }else if(resp.status===403||resp.status===404){return;}\n"
      "      }catch(_){await new Promise((r)=>setTimeout(r,2000));}\n"
      "    }\n"
      "  })();\n"
      "};\n"
      "const patchContextMenusNs=(ns)=>{\n"
      "  const cm=ns&&ns.contextMenus;\n"
      "  if(!cm||cm.__sxMenusPatched)return;\n"
      "  const origCreate=typeof cm.create==='function'?cm.create.bind(cm):null;\n"
      "  const origUpdate=typeof cm.update==='function'?cm.update.bind(cm):null;\n"
      "  const origRemove=typeof cm.remove==='function'?cm.remove.bind(cm):null;\n"
      "  const origRemoveAll=typeof cm.removeAll==='function'?cm.removeAll.bind(cm):null;\n"
      "  const wrappedCreate=origCreate?function(props,cb){\n"
      "    let retId;\n"
      "    try{retId=typeof cb==='function'?origCreate(props,cb):origCreate(props);}catch(e){throw e;}\n"
      "    try{\n"
      "      const p=props||{};\n"
      "      const id=String(p.id!=null?p.id:(retId!=null?retId:('sx_cm_'+(menuSeq++))));\n"
      "      const ctxs=Array.isArray(p.contexts)&&p.contexts.length?p.contexts.map(String):['page'];\n"
      "      const item={id,parentId:p.parentId!=null?String(p.parentId):null,title:p.title!=null?String(p.title):'',type:p.type||'normal',enabled:p.enabled!==false,checked:!!p.checked,contexts:ctxs};\n"
      "      if(!menuMap.has(id))menuOrder.push(id);\n"
      "      menuMap.set(id,item);\n"
      "      scheduleFlush();\n"
      "    }catch(_){}\n"
      "    return retId;\n"
      "  }:null;\n"
      "  const wrappedUpdate=origUpdate?function(id,props,cb){\n"
      "    try{\n"
      "      const key=String(id),cur=menuMap.get(key);\n"
      "      if(cur&&props){\n"
      "        if(props.title!==undefined)cur.title=String(props.title);\n"
      "        if(props.type!==undefined)cur.type=String(props.type);\n"
      "        if(props.enabled!==undefined)cur.enabled=!!props.enabled;\n"
      "        if(props.checked!==undefined)cur.checked=!!props.checked;\n"
      "        if(props.parentId!==undefined)cur.parentId=props.parentId!=null?String(props.parentId):null;\n"
      "        if(Array.isArray(props.contexts)&&props.contexts.length)cur.contexts=props.contexts.map(String);\n"
      "        scheduleFlush();\n"
      "      }\n"
      "    }catch(_){}\n"
      "    return typeof cb==='function'?origUpdate(id,props,cb):origUpdate(id,props);\n"
      "  }:null;\n"
      "  const wrappedRemove=origRemove?function(id,cb){\n"
      "    try{const key=String(id);menuMap.delete(key);menuOrder=menuOrder.filter((x)=>x!==key);scheduleFlush();}catch(_){}\n"
      "    return typeof cb==='function'?origRemove(id,cb):origRemove(id);\n"
      "  }:null;\n"
      "  const wrappedRemoveAll=origRemoveAll?function(cb){\n"
      "    try{menuMap.clear();menuOrder=[];scheduleFlush();}catch(_){}\n"
      "    return typeof cb==='function'?origRemoveAll(cb):origRemoveAll();\n"
      "  }:null;\n"
      "  const rawOnClicked=cm.onClicked||null;\n"
      "  const origAdd=(rawOnClicked&&typeof rawOnClicked.addListener==='function')?rawOnClicked.addListener.bind(rawOnClicked):null;\n"
      "  const origRem=(rawOnClicked&&typeof rawOnClicked.removeListener==='function')?rawOnClicked.removeListener.bind(rawOnClicked):null;\n"
      "  const wrappedAdd=origAdd?function(fn){if(typeof fn==='function')clickListeners.add(fn);return origAdd(fn);}:null;\n"
      "  const wrappedRem=origRem?function(fn){clickListeners.delete(fn);return origRem(fn);}:null;\n"
      "  let directOk=true;\n"
      "  if(wrappedCreate){try{Object.defineProperty(cm,'create',{value:wrappedCreate,configurable:true,writable:true});}catch(_){try{cm.create=wrappedCreate;}catch(_2){}} if(cm.create!==wrappedCreate)directOk=false;}\n"
      "  if(wrappedUpdate){try{Object.defineProperty(cm,'update',{value:wrappedUpdate,configurable:true,writable:true});}catch(_){try{cm.update=wrappedUpdate;}catch(_2){}} if(cm.update!==wrappedUpdate)directOk=false;}\n"
      "  if(wrappedRemove){try{Object.defineProperty(cm,'remove',{value:wrappedRemove,configurable:true,writable:true});}catch(_){try{cm.remove=wrappedRemove;}catch(_2){}} if(cm.remove!==wrappedRemove)directOk=false;}\n"
      "  if(wrappedRemoveAll){try{Object.defineProperty(cm,'removeAll',{value:wrappedRemoveAll,configurable:true,writable:true});}catch(_){try{cm.removeAll=wrappedRemoveAll;}catch(_2){}} if(cm.removeAll!==wrappedRemoveAll)directOk=false;}\n"
      "  let onClickedOk=true;\n"
      "  if(rawOnClicked&&wrappedAdd){try{Object.defineProperty(rawOnClicked,'addListener',{value:wrappedAdd,configurable:true,writable:true});}catch(_){try{rawOnClicked.addListener=wrappedAdd;}catch(_2){}} if(rawOnClicked.addListener!==wrappedAdd)onClickedOk=false;}\n"
      "  if(rawOnClicked&&wrappedRem){try{Object.defineProperty(rawOnClicked,'removeListener',{value:wrappedRem,configurable:true,writable:true});}catch(_){try{rawOnClicked.removeListener=wrappedRem;}catch(_2){}} if(rawOnClicked.removeListener!==wrappedRem)onClickedOk=false;}\n"
      "  if(!directOk||!onClickedOk){\n"
      "    try{\n"
      "      const onClickedProxy=rawOnClicked?new Proxy(rawOnClicked,{get(target,p){\n"
      "        if(p==='addListener'&&wrappedAdd)return wrappedAdd;\n"
      "        if(p==='removeListener'&&wrappedRem)return wrappedRem;\n"
      "        const v=Reflect.get(target,p,target);\n"
      "        return typeof v==='function'?v.bind(target):v;\n"
      "      }}):null;\n"
      "      const cmProxy=new Proxy(cm,{get(target,p){\n"
      "        if(p==='__sxMenusPatched')return true;\n"
      "        if(p==='create'&&wrappedCreate)return wrappedCreate;\n"
      "        if(p==='update'&&wrappedUpdate)return wrappedUpdate;\n"
      "        if(p==='remove'&&wrappedRemove)return wrappedRemove;\n"
      "        if(p==='removeAll'&&wrappedRemoveAll)return wrappedRemoveAll;\n"
      "        if(p==='onClicked'&&onClickedProxy)return onClickedProxy;\n"
      "        const v=Reflect.get(target,p,target);\n"
      "        return typeof v==='function'?v.bind(target):v;\n"
      "      }});\n"
      "      Object.defineProperty(ns,'contextMenus',{value:cmProxy,configurable:true,writable:true});\n"
      "    }catch(_){}\n"
      "  }else{try{cm.__sxMenusPatched=true;}catch(_){}}\n"
      "};\n"
      "patchContextMenusNs(chrome);\n"
      "if(typeof browser!=='undefined'&&browser&&browser!==chrome)patchContextMenusNs(browser);\n"
      // Safarium tabs belong to no Chrome window (windowId -1) and extension popouts are native windows that
      // chrome.tabs/windows cannot see. Stand in for both: windows.get(-1)/getCurrent/getLastFocused answer with
      // the Safarium window; the extension's popouts appear in tabs.query (ids from POP_BASE) and windows.remove /
      // update({focused}) / tabs.remove on them close or focus the native window (Bitwarden pop-out flows).
      // Popout ids are negative (POP_BASE - windowNumber): Chromium tab ids here run past 1.5e9, so a positive
      // range collided with real tabs (V11 broke tabs.get for every tab and Bitwarden's script injection with it).
      "const POP_BASE=-1000000000;\n"
      "const isPopId=(id)=>typeof id==='number'&&id<=POP_BASE;\n"
      "const popNo=(id)=>POP_BASE-id;\n"
      "const fetchPopouts=()=>fetch(BASE+'/popouts?token='+TOK+'&key='+KEY+'&extId='+encodeURIComponent(EXT_ID)).then(r=>r.json()).then(j=>Array.isArray(j&&j.popouts)?j.popouts:[]).catch(()=>[]);\n"
      "const popoutAction=(id,action)=>fetch(BASE+'/popout-action?token='+TOK+'&key='+KEY,{method:'POST',headers:{'Content-Type':'text/plain;charset=UTF-8'},body:JSON.stringify({extId:EXT_ID,id:id,action:action})}).catch(()=>{});\n"
      "const urlMatches=(pattern,url)=>{if(!pattern)return true;return [].concat(pattern).some((pt)=>{pt=String(pt);const i=pt.indexOf('*');return i<0?pt===url:url.startsWith(pt.slice(0,i));});};\n"
      "const popTab=(p)=>({id:POP_BASE-p.id,windowId:POP_BASE-p.id,index:0,url:p.url,title:'',active:true,highlighted:true,selected:true,pinned:false,audible:false,discarded:false,autoDiscardable:true,incognito:false,status:'complete',groupId:-1});\n"
      "const popWin=(id,info)=>({id:id,focused:true,alwaysOnTop:false,incognito:false,type:'popup',state:'normal',left:0,top:0,width:380,height:630,tabs:(info&&info.populate)?[]:undefined});\n"
      "const settle=(p,cb)=>{if(typeof cb==='function'){p.then((v)=>cb(v),()=>cb(undefined));return;}return p;};\n"
      "const patchWindowsNs=(ns)=>{\n"
      "  const w=ns&&ns.windows;if(!w||w.__sxWinPatched)return;\n"
      "  const CUR=typeof w.WINDOW_ID_CURRENT==='number'?w.WINDOW_ID_CURRENT:-2;\n"
      "  const synth=(info)=>{const sw=(globalThis.screen&&screen.availWidth)||1440,sh=(globalThis.screen&&screen.availHeight)||900;\n"
      "    const width=Math.min(1200,sw),height=Math.min(800,sh);\n"
      "    const activeT=sxActiveTab||lastRealTab;\n"
      "    const win={id:-1,focused:true,alwaysOnTop:false,incognito:!!(activeT&&activeT.incognito),type:'normal',state:'normal',left:Math.max(0,Math.round((sw-width)/2)),top:Math.max(0,Math.round((sh-height)/2)),width:width,height:height};\n"
      "    if(info&&info.populate){win.tabs=activeT?[Object.assign({},activeT,{windowId:-1,active:true})]:[];}\n"
      "    return win;};\n"
      "  const call=(fn,args)=>new Promise((resolve,reject)=>{try{fn.call(w,...args,(res)=>{const err=chrome.runtime&&chrome.runtime.lastError;if(err)reject(new Error(err.message));else resolve(res);});}catch(e){reject(e);}});\n"
      "  const split=(args)=>{const a=args.slice();const cb=typeof a[a.length-1]==='function'?a.pop():null;return [a,cb];};\n"
      "  const get=function(...args){const [a,cb]=split(args);const info=a.find((x)=>x&&typeof x==='object')||null;\n"
      "    if(isPopId(a[0]))return settle(Promise.resolve(popWin(a[0],info)),cb);\n"
      "    return settle(call(w.get,a).catch((e)=>{if(a[0]===-1||a[0]===CUR)return synth(info);throw e;}),cb);};\n"
      "  const cur=function(...args){const [a,cb]=split(args);const info=a.find((x)=>x&&typeof x==='object')||null;return settle(call(w.getCurrent,a).catch(()=>synth(info)),cb);};\n"
      "  const last=function(...args){const [a,cb]=split(args);const info=a.find((x)=>x&&typeof x==='object')||null;return settle(call(w.getLastFocused,a).catch(()=>synth(info)),cb);};\n"
      "  const all=function(...args){const [a,cb]=split(args);const info=a.find((x)=>x&&typeof x==='object')||null;return settle(call(w.getAll,a).catch(()=>[]).then((list)=>Array.isArray(list)&&list.length?list:[synth(info)]),cb);};\n"
      "  const create=function(createData,cb){\n"
      "    const d=createData&&typeof createData==='object'?createData:{};\n"
      "    let rawUrl=Array.isArray(d.url)?String(d.url[0]||''):String(d.url||'');\n"
      "    if(rawUrl&&!/^[a-zA-Z][a-zA-Z0-9+.-]*:/.test(rawUrl)){try{if(chrome.runtime&&chrome.runtime.getURL)rawUrl=chrome.runtime.getURL(rawUrl.replace(/^\\/+/,''));}catch(_){}}\n"
      "    const winType=d.type?String(d.type):'normal';\n"
      "    const isExtUrl=rawUrl.startsWith('chrome-extension://');\n"
      "    if(winType==='popup'||winType==='panel'||isExtUrl){\n"
      "      const p=fetch(BASE+'/open-popout?token='+TOK+'&key='+KEY,{method:'POST',headers:{'Content-Type':'text/plain;charset=UTF-8'},body:JSON.stringify({extId:EXT_ID,url:rawUrl,width:Number.isFinite(Number(d.width))?Number(d.width):380,height:Number.isFinite(Number(d.height))?Number(d.height):600,left:Number.isFinite(Number(d.left))?Number(d.left):-1,top:Number.isFinite(Number(d.top))?Number(d.top):-1})}).then(r=>r.json()).then(res=>{\n"
      "        const wid=(res&&typeof res.id==='number'&&res.id<=POP_BASE)?res.id:(POP_BASE-1);\n"
      "        return {id:wid,focused:true,alwaysOnTop:false,incognito:false,type:winType,state:'normal',left:(res&&res.left)||0,top:(res&&res.top)||0,width:(res&&res.width)||380,height:(res&&res.height)||600,tabs:[popTab({id:POP_BASE-wid,url:rawUrl})]};\n"
      "      });\n"
      "      return settle(p,cb);\n"
      "    }\n"
      "    if(rawUrl)postJSON('/open-tab',{extId:EXT_ID,url:rawUrl});\n"
      "    return settle(Promise.resolve(synth({populate:true})),cb);\n"
      "  };\n"
      "  const remove=function(...args){const [a,cb]=split(args);if(isPopId(a[0])){popoutAction(popNo(a[0]),'close');return settle(Promise.resolve(),cb);}return settle(call(w.remove,a),cb);};\n"
      "  const update=function(...args){const [a,cb]=split(args);if(isPopId(a[0])){if(a[1]&&a[1].focused)popoutAction(popNo(a[0]),'focus');return settle(Promise.resolve(popWin(a[0],null)),cb);}if(a[0]===-1||a[0]===CUR||a[0]===1){return settle(Promise.resolve(synth(null)),cb);}return settle(call(w.update,a).catch(()=>synth(null)),cb);};\n"
      "  const rawOnRm=w.onRemoved||null;\n"
      "  const origRmAdd=(rawOnRm&&typeof rawOnRm.addListener==='function')?rawOnRm.addListener.bind(rawOnRm):null;\n"
      "  const origRmDel=(rawOnRm&&typeof rawOnRm.removeListener==='function')?rawOnRm.removeListener.bind(rawOnRm):null;\n"
      "  const wrappedRmAdd=origRmAdd?function(fn){if(typeof fn==='function')winRemovedListeners.add(fn);return origRmAdd(fn);}:null;\n"
      "  const wrappedRmDel=origRmDel?function(fn){winRemovedListeners.delete(fn);return origRmDel(fn);}:null;\n"
      "  const onRmProxy=rawOnRm?new Proxy(rawOnRm,{get(t,p){if(p==='addListener'&&wrappedRmAdd)return wrappedRmAdd;if(p==='removeListener'&&wrappedRmDel)return wrappedRmDel;const v=Reflect.get(t,p,t);return typeof v==='function'?v.bind(t):v;}}):null;\n"
      "  const map={create:create,get:get,getCurrent:cur,getLastFocused:last,getAll:all,remove:remove,update:update};\n"
      "  const prox=new Proxy(w,{get(target,p){if(p==='__sxWinPatched')return true;if(p==='onRemoved'&&onRmProxy)return onRmProxy;if(Object.prototype.hasOwnProperty.call(map,p))return map[p];const v=Reflect.get(target,p,target);return typeof v==='function'?v.bind(target):v;}});\n"
      "  try{Object.defineProperty(ns,'windows',{value:prox,configurable:true,writable:true});}catch(_){}\n"
      "};\n"
      "const patchPopoutTabs=(ns)=>{\n"
      "  const t=ns&&ns.tabs;if(!t||t.__sxPopTabs)return;\n"
      "  const oq=t.query,orm=t.remove,og=t.get,oup=t.update;\n"
      "  const viaCb=(fn,args)=>new Promise((resolve,reject)=>{try{fn.call(t,...args,(res)=>{const err=chrome.runtime&&chrome.runtime.lastError;if(err)reject(new Error(err.message));else resolve(res);});}catch(e){reject(e);}});\n"
      "  const query=function(info,cb){const qi=info&&typeof info==='object'?info:{};\n"
      "    const p=viaCb(oq,[qi]).catch(()=>[]).then((tabs)=>{tabs=Array.isArray(tabs)?tabs:[];\n"
      "      const wantsOwnPages=(qi.windowType==='popup')||(qi.url&&[].concat(qi.url).some((u)=>String(u).startsWith('chrome-extension://'+EXT_ID+'/')));\n"
      "      if(!wantsOwnPages)return tabs;\n"
      "      return fetchPopouts().then((ps)=>tabs.concat(ps.filter((x)=>urlMatches(qi.url,x.url)).map(popTab)));});\n"
      "    return settle(p,cb);};\n"
      "  const remove=function(ids,cb){const arr=[].concat(ids);arr.filter(isPopId).forEach((i)=>popoutAction(popNo(i),'close'));\n"
      "    const rest=arr.filter((i)=>!isPopId(i));const p=rest.length?viaCb(orm,[rest.length===1?rest[0]:rest]):Promise.resolve();return settle(p,cb);};\n"
      "  const get=function(id,cb){if(isPopId(id))return settle(fetchPopouts().then((ps)=>{const m=ps.find((x)=>POP_BASE-x.id===id);if(!m)throw new Error('No tab with id: '+id);return popTab(m);}),cb);return settle(viaCb(og,[id]),cb);};\n"
      "  const update=function(tid,props,cb){const fn=typeof props==='function'?props:cb;const uProps=typeof props==='object'&&props?props:{};\n"
      "    if(isPopId(tid)){if(uProps.active)popoutAction(popNo(tid),'focus');return settle(fetchPopouts().then((ps)=>{const m=ps.find((x)=>POP_BASE-x.id===tid);return m?popTab(m):undefined;}),fn);}\n"
      "    if(!oup)return settle(Promise.resolve(undefined),fn);\n"
      "    const realTid=typeof tid==='number'?remapRealTabId(tid):tid;\n"
      "    return settle(viaCb(oup,realTid===undefined?[uProps]:[realTid,uProps]).catch(()=>sxActiveTab||lastActiveTab||undefined),fn);\n"
      "  };\n"
      "  const map={query:query,remove:remove,get:get,update:update};\n"
      "  const prox=new Proxy(t,{get(target,p){if(p==='__sxPopTabs')return true;if(Object.prototype.hasOwnProperty.call(map,p))return map[p];const v=Reflect.get(target,p,target);return typeof v==='function'?v.bind(target):v;}});\n"
      "  try{Object.defineProperty(ns,'tabs',{value:prox,configurable:true,writable:true});}catch(_){}\n"
      "};\n"
      "patchWindowsNs(chrome);\n"
      "patchPopoutTabs(chrome);\n"
      "if(typeof browser!=='undefined'&&browser&&browser!==chrome){patchWindowsNs(browser);patchPopoutTabs(browser);}\n"
      "startEventPoll();\n"
      "setTimeout(syncAllBadges,800);\n"
      "setInterval(syncAllBadges,3000);\n"
      "}catch(_){}})();\n"
      "%@\n", startMarker, SXDynamicScriptCatchUpJS(), baseURL, tokStr, keyStr,
      guardPasskeys ? @"true" : @"false", baseURL, tokStr, keyStr, endMarker];

  BOOL isModuleSW = [bg[@"type"] isKindOfClass:[NSString class]] &&
                    [(NSString *)bg[@"type"] caseInsensitiveCompare:@"module"] == NSOrderedSame;
  NSString *modBridgeAbs = [dir stringByAppendingPathComponent:@"sx-sw-bridge-mod.js"];
  if (isModuleSW) {
    // ES modules hoist static `import` statements above top-level code. Placing the bridge in a sibling
    // module and importing it on line 1 guarantees the bridge runs strictly BEFORE background.js & ext-compat.js!
    BOOL changed = repairedConverted;
    NSString *existingMod = [NSString stringWithContentsOfFile:modBridgeAbs encoding:NSUTF8StringEncoding error:nil];
    if (![bridgeBlock isEqualToString:existingMod]) {
      [bridgeBlock writeToFile:modBridgeAbs atomically:YES encoding:NSUTF8StringEncoding error:nil];
      changed = YES;
    }
    NSString *finalEntry = [modImportLine stringByAppendingString:cleanBody];
    if (![finalEntry isEqualToString:swContent]) {
      [finalEntry writeToFile:swAbsPath atomically:YES encoding:NSUTF8StringEncoding error:nil];
      changed = YES;
    }
    return changed;
  }

  if ([fm fileExistsAtPath:modBridgeAbs]) {
    [fm removeItemAtPath:modBridgeAbs error:nil];
  }
  NSString *finalContent = [bridgeBlock stringByAppendingString:cleanBody];
  if (![finalContent isEqualToString:swContent]) {
    [finalContent writeToFile:swAbsPath atomically:YES encoding:NSUTF8StringEncoding error:nil];
    return YES;
  }
  return repairedConverted;
}

/// The installed copy of the extension in `packageDir`, if any, so a reinstall updates it in place instead of adding a
/// second copy. Signed packages match by key-derived ID; unsigned ones (whose Chromium ID depends on their folder) match
/// by name, unless both copies are signed with different keys.
- (nullable NSMutableDictionary *)installedEntryMatchingPackageAtDirectory:(NSString *)packageDir
                                                                     keyID:(nullable NSString *)keyIDOverride {
  NSDictionary *incoming = SXReadManifestInDirectory(packageDir);
  if (!incoming) return nil;
  NSString *incomingKeyID = [(keyIDOverride ?: SXKeyDerivedIDForManifest(incoming)) lowercaseString];
  NSString *incomingName = SXResolvedManifestName(packageDir, incoming);
  BOOL incomingDescribed = SXIsDescribedExtension(packageDir);
  NSMutableDictionary *nameMatch = nil;
  for (NSMutableDictionary *e in self.registryEntries) {
    NSString *path = [e[@"path"] isKindOfClass:[NSString class]] ? e[@"path"] : nil;
    if (path.length == 0 || incomingDescribed != SXIsDescribedExtension(path)) continue;
    NSString *eid = [e[@"extensionID"] isKindOfClass:[NSString class]] ? [e[@"extensionID"] lowercaseString] : nil;
    NSString *sid = [e[@"storeID"] isKindOfClass:[NSString class]] ? [e[@"storeID"] lowercaseString] : nil;
    NSDictionary *existing = SXReadManifestInDirectory(path);
    NSString *existingKeyID = [(existing ? SXKeyDerivedIDForManifest(existing) : nil) lowercaseString];
    if (incomingKeyID.length > 0 &&
        ([incomingKeyID isEqualToString:eid] || [incomingKeyID isEqualToString:sid] ||
         [incomingKeyID isEqualToString:existingKeyID])) {
      return e;
    }
    BOOL keysConflict = incomingKeyID.length > 0 && existingKeyID.length > 0 &&
                        ![incomingKeyID isEqualToString:existingKeyID];
    if (!incomingDescribed && !nameMatch && !keysConflict && existing && incomingName.length > 0 &&
        [incomingName isEqualToString:SXResolvedManifestName(path, existing)]) {
      nameMatch = e;
    }
  }
  return nameMatch;
}

- (void)loadUnpackedExtensionAtPath:(NSString *)directoryPath
                         completion:(nullable void (^)(SXExtensionItem * _Nullable, NSError * _Nullable))completion {
  NSString *norm = [directoryPath stringByStandardizingPath];
  NSFileManager *fm = [NSFileManager defaultManager];
  if (![fm fileExistsAtPath:[norm stringByAppendingPathComponent:@"manifest.json"]]) {
    NSError *err = [NSError errorWithDomain:@"com.safarium.Extensions"
                                       code:2010
                                   userInfo:@{NSLocalizedDescriptionKey : @"Selected folder does not contain manifest.json"}];
    if (completion) {
      dispatch_async(dispatch_get_main_queue(), ^{ completion(nil, err); });
    }
    return;
  }

  // Copy unpacked extension into persistent SafariumExtensions storage so it survives even if source moves.
  // Reinstalling an extension that is already installed (e.g. a newer build from another folder) replaces that copy
  // in place: same folder, same ID, same storage, one toolbar item.
  NSString *slug = SXChromiumIDFromPath(norm);
  NSString *destDir = [self.extensionsRootDir
      stringByAppendingPathComponent:[NSString stringWithFormat:@"unpacked-%@", slug]];
  if (SXIsDescribedExtension(norm) && ![norm isEqualToString:destDir]) {
    NSString *backup = [destDir stringByAppendingString:@".described-backup"];
    NSError *fileError = nil;
    // Recover the previous on-disk package if a prior update was interrupted during the swap.
    if ([fm fileExistsAtPath:backup] && ![fm fileExistsAtPath:destDir]) {
      [fm moveItemAtPath:backup toPath:destDir error:&fileError];
    }
    BOOL replacing = [fm fileExistsAtPath:destDir];
    if (!fileError && replacing) {
      if ([fm fileExistsAtPath:backup]) [fm removeItemAtPath:backup error:&fileError];
      if (!fileError) [fm moveItemAtPath:destDir toPath:backup error:&fileError];
    }
    BOOL backedUp = replacing && !fileError;
    if (!fileError && ![fm copyItemAtPath:norm toPath:destDir error:&fileError]) {
      [fm removeItemAtPath:destDir error:nil];
      if (backedUp) [fm moveItemAtPath:backup toPath:destDir error:nil];
    }
    if (fileError) {
      if (completion) dispatch_async(dispatch_get_main_queue(), ^{ completion(nil, fileError); });
      return;
    }
    [self hotLoadDirectoryIntoChromium:destDir storeID:nil completion:^(SXExtensionItem *item, NSError *error) {
      if (item) {
        if (backedUp) [fm removeItemAtPath:backup error:nil];
      } else {
        [fm removeItemAtPath:destDir error:nil];
        if (backedUp) {
          [fm moveItemAtPath:backup toPath:destDir error:nil];
          NSDictionary *existing = [self registryEntryForID:SXChromiumIDFromPath(destDir)];
          if ([existing[@"enabled"] boolValue]) {
            self->_liveLoader->Reload([existing[@"extensionID"] UTF8String], [](bool, const std::string&) {});
          }
        }
      }
      if (completion) completion(item, error);
    }];
    return;
  }
  NSString *matchedPath = [self installedEntryMatchingPackageAtDirectory:norm keyID:nil][@"path"];
  if ([matchedPath isKindOfClass:[NSString class]] && [matchedPath hasPrefix:self.extensionsRootDir]) {
    destDir = matchedPath;
  }
  if (![norm hasPrefix:self.extensionsRootDir]) {
    [fm removeItemAtPath:destDir error:nil];
    NSError *cpErr = nil;
    if (![fm copyItemAtPath:norm toPath:destDir error:&cpErr]) {
      if (completion) {
        dispatch_async(dispatch_get_main_queue(), ^{ completion(nil, cpErr); });
      }
      return;
    }
  } else {
    destDir = norm;
  }

  [self hotLoadDirectoryIntoChromium:destDir storeID:nil completion:completion];
}

- (void)installExtensionFromCRXAtPath:(NSString *)crxPath
                           completion:(nullable void (^)(SXExtensionItem * _Nullable, NSError * _Nullable))completion {
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
    NSError *readErr = nil;
    NSData *raw = [NSData dataWithContentsOfFile:crxPath options:0 error:&readErr];
    if (!raw) {
      if (completion) {
        dispatch_async(dispatch_get_main_queue(), ^{ completion(nil, readErr); });
      }
      return;
    }
    NSData *pubKey = nil;
    NSError *zipErr = nil;
    NSData *zip = SXExtractZipFromCRXData(raw, nil, &pubKey, &zipErr);
    if (!zip) {
      if (completion) {
        dispatch_async(dispatch_get_main_queue(), ^{ completion(nil, zipErr); });
      }
      return;
    }
    NSString *derivedID = pubKey.length > 0
                              ? SXChromiumIDFromBytes(pubKey.bytes, pubKey.length)
                              : SXChromiumIDFromBytes(zip.bytes, MIN(zip.length, (NSUInteger)4096));
    // Unpack beside the installed extensions first: the final folder depends on whether this extension is already
    // installed (unsigned packages - often plain ZIPs named .crx - get a new byte-derived ID for every build).
    NSString *stagingDir = [self.extensionsRootDir
        stringByAppendingPathComponent:[NSString stringWithFormat:@".staging-%@", [[NSUUID UUID] UUIDString]]];
    NSError *unpackErr = nil;
    if (!SXUnpackZipDataToDirectory(zip, stagingDir, &unpackErr)) {
      if (completion) {
        dispatch_async(dispatch_get_main_queue(), ^{ completion(nil, unpackErr); });
      }
      return;
    }
    dispatch_async(dispatch_get_main_queue(), ^{
      NSFileManager *fm = [NSFileManager defaultManager];
      NSString *destDir = [self.extensionsRootDir
          stringByAppendingPathComponent:[NSString stringWithFormat:@"crx-%@", derivedID]];
      NSString *matchedPath = [self installedEntryMatchingPackageAtDirectory:stagingDir
                                                                       keyID:(pubKey.length > 0 ? derivedID : nil)][@"path"];
      if ([matchedPath isKindOfClass:[NSString class]] && [matchedPath hasPrefix:self.extensionsRootDir]) {
        destDir = matchedPath;
      }
      [fm removeItemAtPath:destDir error:nil];
      NSError *moveErr = nil;
      if (![fm moveItemAtPath:stagingDir toPath:destDir error:&moveErr]) {
        [fm removeItemAtPath:stagingDir error:nil];
        if (completion) completion(nil, moveErr);
        return;
      }
      [self injectPublicKeyIfMissing:pubKey intoDirectory:destDir];
      [self hotLoadDirectoryIntoChromium:destDir
                                 storeID:(pubKey.length > 0 ? derivedID : nil)
                              completion:completion];
    });
  });
}

- (void)installExtensionFromChromeWebStoreID:(NSString *)storeID
                                  completion:(nullable void (^)(SXExtensionItem * _Nullable, NSError * _Nullable))completion {
  NSString *cleanID = [[storeID stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]]
      lowercaseString];
  BOOL validID = (cleanID.length == 32);
  if (validID) {
    for (NSUInteger i = 0; i < 32; ++i) {
      unichar c = [cleanID characterAtIndex:i];
      if (c < 'a' || c > 'p') {
        validID = NO;
        break;
      }
    }
  }
  if (!validID) {
    NSError *err = [NSError errorWithDomain:@"com.safarium.Extensions"
                                       code:2020
                                   userInfo:@{NSLocalizedDescriptionKey : @"Invalid Chrome Web Store extension ID"}];
    if (completion) {
      dispatch_async(dispatch_get_main_queue(), ^{ completion(nil, err); });
    }
    return;
  }

  [self.inFlightStoreIDs addObject:cleanID];
  void (^finish)(SXExtensionItem * _Nullable, NSError * _Nullable) =
      ^(SXExtensionItem * _Nullable item, NSError * _Nullable err) {
        dispatch_async(dispatch_get_main_queue(), ^{
          [self.inFlightStoreIDs removeObject:cleanID];
          [self broadcastCWSStateForStoreID:cleanID installed:(item != nil && err == nil)];
          if (completion) {
            completion(item, err);
          }
        });
      };

  NSString *chromeVer = [NSString stringWithFormat:@"%d.%d.%d.%d",
                                                   CHROME_VERSION_MAJOR,
                                                   CHROME_VERSION_MINOR,
                                                   CHROME_VERSION_BUILD,
                                                   CHROME_VERSION_PATCH];
  NSString *urlStr = [NSString
      stringWithFormat:@"https://clients2.google.com/service/update2/crx?"
                       @"response=redirect&prodversion=%@&acceptformat=crx2,crx3&x=id%%3D%@%%26uc",
                       chromeVer, cleanID];
  NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:[NSURL URLWithString:urlStr]];
  [req setValue:[SXEngineRuntime sharedRuntime].userAgent forHTTPHeaderField:@"User-Agent"];
  [req setValue:@"application/x-chrome-extension,*/*" forHTTPHeaderField:@"Accept"];

  NSURLSessionDataTask *task = [[NSURLSession sharedSession]
      dataTaskWithRequest:req
        completionHandler:^(NSData * _Nullable data,
                            NSURLResponse * _Nullable response,
                            NSError * _Nullable error) {
          if (error || !data || data.length < 64) {
            NSError *failErr = error ?: [NSError errorWithDomain:@"com.safarium.Extensions"
                                                            code:2021
                                                        userInfo:@{NSLocalizedDescriptionKey :
                                                                       @"Chrome Web Store CRX download failed"}];
            finish(nil, failErr);
            return;
          }
          if ([response isKindOfClass:[NSHTTPURLResponse class]]) {
            NSInteger status = ((NSHTTPURLResponse *)response).statusCode;
            if (status < 200 || status >= 300) {
              NSError *httpErr = [NSError errorWithDomain:@"com.safarium.Extensions"
                                                     code:status
                                                 userInfo:@{NSLocalizedDescriptionKey :
                                                                [NSString stringWithFormat:@"Chrome Web Store HTTP %ld",
                                                                                           (long)status]}];
              finish(nil, httpErr);
              return;
            }
          }

          NSData *pubKey = nil;
          NSError *zipErr = nil;
          NSData *zip = SXExtractZipFromCRXData(data, cleanID, &pubKey, &zipErr);
          if (!zip) {
            finish(nil, zipErr);
            return;
          }
          NSString *destDir = [self.extensionsRootDir
              stringByAppendingPathComponent:[NSString stringWithFormat:@"cws-%@", cleanID]];
          NSError *unpackErr = nil;
          if (!SXUnpackZipDataToDirectory(zip, destDir, &unpackErr)) {
            finish(nil, unpackErr);
            return;
          }
          if (getenv("SAFARIUM_CEF_DEBUG")) {
            fprintf(stderr, "[ExtMgr] CWS downloaded & unpacked %s -> %s (%lu bytes)\n",
                    cleanID.UTF8String, destDir.UTF8String, (unsigned long)data.length);
            fflush(stderr);
          }
          [self injectPublicKeyIfMissing:pubKey intoDirectory:destDir];
          dispatch_async(dispatch_get_main_queue(), ^{
            [self hotLoadDirectoryIntoChromium:destDir storeID:cleanID completion:finish];
          });
        }];
  [task resume];
}

- (void)uninstallExtensionWithID:(NSString *)extensionID
                      completion:(nullable void (^)(BOOL, NSError * _Nullable))completion {
  NSString *lower = [extensionID lowercaseString];
  NSMutableDictionary *target = nil;
  for (NSMutableDictionary *entry in self.registryEntries) {
    NSString *eid = [(NSString *)entry[@"extensionID"] lowercaseString];
    NSString *sid = [(NSString *)entry[@"storeID"] lowercaseString];
    if ([eid isEqualToString:lower] || (sid.length > 0 && [sid isEqualToString:lower])) {
      target = entry;
      break;
    }
  }
  if (!target) {
    if (completion) {
      dispatch_async(dispatch_get_main_queue(), ^{ completion(NO, nil); });
    }
    return;
  }

  NSString *runtimeID = target[@"extensionID"];
  NSString *storeID = target[@"storeID"];
  NSString *installPath = target[@"path"];
  void (^removeInstalledFiles)(void) = ^{
    [self closePopupForExtensionID:runtimeID];
    [self.nativelyLoadedIDs removeObject:[runtimeID lowercaseString]];
    [self.registryEntries removeObject:target];
    [self saveRegistryToDisk];

    if (installPath.length > 0 && [installPath hasPrefix:self.extensionsRootDir]) {
      [[NSFileManager defaultManager] removeItemAtPath:installPath error:nil];
    }

    // Notify SafariShell toolbar & CWS tabs immediately so the removed extension icon
    // disappears without waiting for the hidden chrome://extensions admin browser to boot.
    [self removeInjectedCSSForExtensionID:runtimeID];
    [[SXEngineRuntime sharedRuntime] notifyExtensionsUpdated];
    [self broadcastCWSStateForStoreID:(storeID ?: runtimeID) installed:NO];
  };
  if (SXIsDescribedExtension(installPath)) {
    [self closePopupForExtensionID:runtimeID];
    _liveLoader->RemoveDescribed(runtimeID.UTF8String, [removeInstalledFiles, completion, installPath](bool success, const std::string&) {
      dispatch_async(dispatch_get_main_queue(), ^{
        if (success) {
          NSString *backup = [installPath stringByAppendingString:@".described-backup"];
          if (SXIsDescribedExtension(backup)) [[NSFileManager defaultManager] removeItemAtPath:backup error:nil];
          removeInstalledFiles();
        }
        if (completion) completion(success, success ? nil : [NSError errorWithDomain:@"com.safarium.Extensions"
            code:2012 userInfo:@{NSLocalizedDescriptionKey : @"Chromium could not delete the extension. Try again."}]);
      });
    });
    return;
  }

  [self closePopupForExtensionID:runtimeID];
  _liveLoader->Uninstall(
      runtimeID.UTF8String,
      [removeInstalledFiles, completion](bool success, const std::string& removedId) {
        (void)success;
        (void)removedId;
        dispatch_async(dispatch_get_main_queue(), ^{
          removeInstalledFiles();
          if (completion) {
            completion(YES, nil);
          }
        });
      });
}

- (nullable NSMutableDictionary *)registryEntryForID:(NSString *)extensionID {
  if (!extensionID.length) return nil;
  NSString *lower = [extensionID lowercaseString];
  for (NSMutableDictionary *entry in self.registryEntries) {
    NSString *eid = [(NSString *)entry[@"extensionID"] lowercaseString];
    NSString *sid = [(NSString *)entry[@"storeID"] lowercaseString];
    if ([eid isEqualToString:lower] || (sid.length > 0 && [sid isEqualToString:lower])) {
      return entry;
    }
  }
  return nil;
}

- (void)setExtensionWithID:(NSString *)extensionID
                   enabled:(BOOL)enabled
                completion:(nullable void (^)(BOOL, NSError * _Nullable))completion {
  NSMutableDictionary *target = [self registryEntryForID:extensionID];
  if (!target) {
    if (completion) {
      dispatch_async(dispatch_get_main_queue(), ^{ completion(NO, nil); });
    }
    return;
  }

  NSString *runtimeID = target[@"extensionID"];
  NSString *installPath = target[@"path"];
  target[@"enabled"] = @(enabled);
  [self saveRegistryToDisk];

  if (!enabled) {
    [self closePopupForExtensionID:runtimeID];
    [self removeInjectedCSSForExtensionID:runtimeID];
  }

  [[SXEngineRuntime sharedRuntime] notifyExtensionsUpdated];

  BOOL loadedNatively = [self.nativelyLoadedIDs containsObject:[runtimeID lowercaseString]];
  BOOL allowInPrivate = [target[@"allowInPrivate"] boolValue];
  void (^finishEnableViaLoadUnpacked)(void) = ^{
    [self ensureServiceWorkerBridgeInDirectory:installPath];
    self->_liveLoader->LoadUnpacked(
        installPath.UTF8String,
        [self, runtimeID, installPath, allowInPrivate, completion](bool success, const std::string& loadedId) {
          dispatch_async(dispatch_get_main_queue(), ^{
            NSString *effectiveID = runtimeID;
            if (success && loadedId.size() == 32) {
              NSString *lid = [NSString stringWithUTF8String:loadedId.c_str()];
              effectiveID = lid;
              [self.nativelyLoadedIDs addObject:[lid lowercaseString]];
            } else {
              [self.nativelyLoadedIDs addObject:[runtimeID lowercaseString]];
            }
            if (allowInPrivate && !SXIsDescribedExtension(installPath)) {
              self->_liveLoader->SetIncognitoAccess(effectiveID.UTF8String, true, [](bool, const std::string&) {});
            }
            [self injectManifestContentScriptsForExtensionID:effectiveID directory:installPath];
            [[SXEngineRuntime sharedRuntime] notifyExtensionsUpdated];
            if (completion) completion(YES, nil);
          });
        });
  };

  if (enabled && !loadedNatively && installPath.length > 0) {
    finishEnableViaLoadUnpacked();
    return;
  }

  _liveLoader->SetEnabled(
      runtimeID.UTF8String, enabled ? true : false,
      [self, runtimeID, installPath, enabled, finishEnableViaLoadUnpacked, completion](bool success, const std::string& updatedId) {
        (void)updatedId;
        dispatch_async(dispatch_get_main_queue(), ^{
          if (enabled && !success && installPath.length > 0) {
            finishEnableViaLoadUnpacked();
            return;
          }
          if (enabled && installPath.length > 0) {
            [self injectManifestContentScriptsForExtensionID:runtimeID directory:installPath];
          }
          [[SXEngineRuntime sharedRuntime] notifyExtensionsUpdated];
          if (completion) completion(YES, nil);
        });
      });
}

- (void)setExtensionWithID:(NSString *)extensionID
            allowInPrivate:(BOOL)allowInPrivate
                completion:(nullable void (^)(BOOL, NSError * _Nullable))completion {
  NSMutableDictionary *target = [self registryEntryForID:extensionID];
  if (!target) {
    if (completion) {
      dispatch_async(dispatch_get_main_queue(), ^{ completion(NO, nil); });
    }
    return;
  }

  if (allowInPrivate && SXIsDescribedExtension(target[@"path"])) {
    if (completion) completion(NO, [NSError errorWithDomain:@"com.safarium.Extensions"
        code:2013 userInfo:@{NSLocalizedDescriptionKey : @"Described extensions are unavailable in Private Browsing."}]);
    return;
  }

  NSString *runtimeID = target[@"extensionID"];
  target[@"allowInPrivate"] = @(allowInPrivate);
  [self saveRegistryToDisk];
  [[SXEngineRuntime sharedRuntime] notifyExtensionsUpdated];

  _liveLoader->SetIncognitoAccess(
      runtimeID.UTF8String, allowInPrivate ? true : false,
      [self, runtimeID, completion](bool success, const std::string& updatedId) {
        (void)updatedId;
        dispatch_async(dispatch_get_main_queue(), ^{
          if (!success) {
            // The registry keeps the user's choice; re-read Chromium's real state and enforce it (the direct
            // call can fail when the extension's runtime ID drifted from the registry, or on a loader timeout).
            NSLog(@"[Safarium] incognito access update failed for %@; reconciling", runtimeID);
            [self reconcilePrivateBrowsingAccessWithRetries:1];
          }
          [[SXEngineRuntime sharedRuntime] notifyExtensionsUpdated];
          if (completion) completion(YES, nil);
        });
      });
}

/// Chromium keeps its own per-extension "allowed in incognito" flag (Secure Preferences). The registry's
/// `allowInPrivate` is what the UI shows (and decides whether the toolbar offers the extension in private
/// windows), but nothing pushed it into Chromium except a live toggle, so extensions the UI showed as
/// allowed were silently dead in private windows: no DNR blocking, no content scripts (uBO Lite blocked
/// nothing). This makes Chromium match the registry. It reads Chromium's prefs file first and only spins
/// up the hidden admin page when something actually differs.

static NSDictionary *SXChromiumExtensionSettings(NSString *profileRoot) {
  NSMutableDictionary *merged = [NSMutableDictionary dictionary];
  BOOL readAny = NO;
  for (NSString *name in @[ @"Preferences", @"Secure Preferences" ]) {
    NSString *file = [[profileRoot stringByAppendingPathComponent:@"Default"] stringByAppendingPathComponent:name];
    NSData *d = [NSData dataWithContentsOfFile:file];
    if (!d) continue;
    NSDictionary *root = [NSJSONSerialization JSONObjectWithData:d options:0 error:nil];
    if (![root isKindOfClass:[NSDictionary class]]) continue;
    readAny = YES;
    NSDictionary *settings = [root[@"extensions"] isKindOfClass:[NSDictionary class]] ? root[@"extensions"][@"settings"] : nil;
    if (![settings isKindOfClass:[NSDictionary class]]) continue;
    for (NSString *eid in settings) {
      NSDictionary *one = settings[eid];
      if (![one isKindOfClass:[NSDictionary class]]) continue;
      NSMutableDictionary *m = [merged[eid] mutableCopy] ?: [NSMutableDictionary dictionary];
      [m addEntriesFromDictionary:one];
      merged[eid] = m;
    }
  }
  return readAny ? merged : nil;
}

- (void)captureSessionIDBase {
  CefRefPtr<CefPreferenceManager> pm = CefPreferenceManager::GetGlobalPreferenceManager();
  CefRefPtr<CefValue> v = pm ? pm->GetPreference("session_id_generator_last_value") : nullptr;
  long long base = 0;
  if (v) {
    switch (v->GetType()) {
      case VTYPE_STRING: base = atoll(v->GetString().ToString().c_str()); break;  // int64 prefs serialize as strings
      case VTYPE_INT: base = v->GetInt(); break;
      case VTYPE_DOUBLE: base = (long long)v->GetDouble(); break;
      default: break;
    }
  }
  if (base > 0) _sessionIDBase.store(base);
  fprintf(stderr, "[ExtDynCatchup] session id base=%lld\n", base);
}

- (int)lockedResolvedRealTabIdForURLString:(const std::string &)urlStr incognito:(bool)isIncog {
  if (urlStr.empty()) return -1;
  NSString *nsUrl = [NSString stringWithUTF8String:urlStr.c_str()];
  NSURL *u = nsUrl.length ? [NSURL URLWithString:nsUrl] : nil;
  std::string normURL, host;
  if (!SXExtractNormalizedBadgeURL(u, &normURL, &host)) return -1;
  const std::string prefix = isIncog ? "1|" : "0|";
  auto pit = _realTabIdByURL.find(prefix + urlStr);
  if (pit != _realTabIdByURL.end()) return pit->second;
  return -1;
}

- (void)releaseStartupGateNow:(NSString *)reason {
  void (^cb)(void) = nil;
  {
    std::lock_guard<std::mutex> lock(_bridgeMutex);
    if (_startupGateReleased) return;
    _startupGateReleased = YES;
    cb = _startupGateCompletion;
    _startupGateCompletion = nil;
  }
  if (cb) {
    fprintf(stderr, "[ExtStartupGate] released (%s)\n", reason.UTF8String);
    if ([NSThread isMainThread]) {
      cb();
    } else {
      dispatch_async(dispatch_get_main_queue(), cb);
    }
  }
}

- (void)waitForStartupExtensionsReadyWithCompletion:(void (^)(void))completion {
  if (!completion) return;
  {
    std::lock_guard<std::mutex> lock(_bridgeMutex);
    if (_startupGateReleased) {
      dispatch_async(dispatch_get_main_queue(), completion);
      return;
    }
    _startupGateCompletion = [completion copy];
  }

  // Reconcile incognito permissions BEFORE initial/restored tabs load so Chromium never reloads
  // extensions mid-page-load and invalidates active content script contexts.
  __weak SXExtensionManager *weakSelf = self;
  [self reconcilePrivateBrowsingAccessWithRetries:2 completion:^(BOOL changed) {
    SXExtensionManager *strongSelf = weakSelf;
    if (!strongSelf) return;
    BOOL allReady = YES;
    size_t pendingCount = 0;
    {
      std::lock_guard<std::mutex> lock(strongSelf->_bridgeMutex);
      if (changed) {
        // Reloading extensions clears newly-registered dynamic scripts; wait for reloaded SWs too.
        strongSelf->_readyStartupDynExtKeys.clear();
      }
      strongSelf->_startupIncognitoReconciled = YES;
      for (const auto &k : strongSelf->_expectedStartupDynExtKeys) {
        if (strongSelf->_readyStartupDynExtKeys.find(k) == strongSelf->_readyStartupDynExtKeys.end()) {
          allReady = NO;
          pendingCount++;
        }
      }
    }
    if (allReady) {
      [strongSelf releaseStartupGateNow:changed ? @"incognito-synced-no-dyn" : @"immediate"];
      return;
    }
    // Bound startup delay so tabs still open promptly even if an extension has no dynamic scripts to register.
    const double timeoutSec = (changed || strongSelf->_clearedSWCacheThisLaunch) ? 3.0 : 1.6;
    fprintf(stderr, "[ExtStartupGate] waiting up to %.1fs for %zu dynamic-script extension(s)\n",
            timeoutSec, pendingCount);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(timeoutSec * NSEC_PER_SEC)),
                   dispatch_get_main_queue(), ^{
                     [weakSelf releaseStartupGateNow:@"timeout"];
                   });
  }];
}

- (void)reconcilePrivateBrowsingAccessWithRetries:(int)retries {
  [self reconcilePrivateBrowsingAccessWithRetries:retries completion:nil];
}

- (void)reconcilePrivateBrowsingAccessWithRetries:(int)retries
                                       completion:(nullable void (^)(BOOL changed))completion {
  if (!_liveLoader || !self.profileRootDir.length) {
    if (completion) completion(NO);
    return;
  }
  NSFileManager *fm = [NSFileManager defaultManager];
  NSMutableArray<NSDictionary *> *want = [NSMutableArray array];
  for (NSDictionary *entry in self.registryEntries) {
    BOOL enabled = entry[@"enabled"] ? [entry[@"enabled"] boolValue] : YES;
    NSString *path = [entry[@"path"] isKindOfClass:[NSString class]] ? SXComparableExtensionPath(entry[@"path"]) : nil;
    NSString *eid = [entry[@"extensionID"] isKindOfClass:[NSString class]] ? [entry[@"extensionID"] lowercaseString] : @"";
    if (!enabled || !path.length || ![fm fileExistsAtPath:[path stringByAppendingPathComponent:@"manifest.json"]]) continue;
    [want addObject:@{ @"id" : eid, @"path" : path, @"allow" : @([entry[@"allowInPrivate"] boolValue]) }];
  }
  if (!want.count) {
    if (completion) completion(NO);
    return;
  }

  NSDictionary *chromium = SXChromiumExtensionSettings(self.profileRootDir);
  if (chromium) {
    BOOL allMatch = YES;
    for (NSDictionary *w in want) {
      // Path first: a registry ID can be stale (unpacked IDs derive from the path) while Chromium still
      // holds a leftover settings entry under it.
      NSDictionary *found = nil;
      for (NSDictionary *s in chromium.allValues) {
        if ([s isKindOfClass:[NSDictionary class]] && [s[@"path"] isKindOfClass:[NSString class]] &&
            [SXComparableExtensionPath(s[@"path"]) isEqualToString:w[@"path"]]) {
          found = s;
          break;
        }
      }
      if (!found && [chromium[w[@"id"]] isKindOfClass:[NSDictionary class]]) found = chromium[w[@"id"]];
      if (!found || [found[@"incognito"] boolValue] != [w[@"allow"] boolValue]) {
        allMatch = NO;
        break;
      }
    }
    if (allMatch) {
      if (completion) completion(NO);
      return;
    }
  }

  NSData *specData = [NSJSONSerialization dataWithJSONObject:want options:0 error:nil];
  NSString *spec = specData ? [[NSString alloc] initWithData:specData encoding:NSUTF8StringEncoding] : nil;
  if (!spec.length) {
    if (completion) completion(NO);
    return;
  }
  __weak SXExtensionManager *weakSelf = self;
  void (^completionCopy)(BOOL) = [completion copy];
  _liveLoader->SyncIncognitoAccess(spec.UTF8String, [weakSelf, retries, completionCopy](bool success, const std::string& resultJSON) {
    NSString *res = [NSString stringWithUTF8String:resultJSON.c_str()] ?: @"";
    dispatch_async(dispatch_get_main_queue(), ^{
      SXExtensionManager *strongSelf = weakSelf;
      if (!strongSelf) {
        if (completionCopy) completionCopy(NO);
        return;
      }
      NSDictionary *obj = [NSJSONSerialization JSONObjectWithData:[res dataUsingEncoding:NSUTF8StringEncoding] ?: [NSData data]
                                                          options:0
                                                            error:nil];
      NSArray *changed = [obj isKindOfClass:[NSDictionary class]] ? obj[@"changed"] : nil;
      NSArray *failed = [obj isKindOfClass:[NSDictionary class]] ? obj[@"failed"] : nil;
      NSArray *missing = [obj isKindOfClass:[NSDictionary class]] ? obj[@"missing"] : nil;
      fprintf(stderr, "[ExtIncognitoSync] ok=%d changed=%lu failed=%lu missing=%lu %s\n", success ? 1 : 0,
              (unsigned long)[changed count], (unsigned long)[failed count], (unsigned long)[missing count],
              res.length ? res.UTF8String : "(no result: loader timeout)");
      if ([changed count] > 0) [[SXEngineRuntime sharedRuntime] notifyExtensionsUpdated];
      if (completionCopy) completionCopy([changed count] > 0);
      // Command-line extensions may still be loading right after startup; a timeout or a not-yet-listed
      // extension gets one more pass.
      BOOL incomplete = !success || !obj || [missing count] > 0 || [failed count] > 0;
      if (incomplete && retries > 0) {
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(5 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
          [weakSelf reconcilePrivateBrowsingAccessWithRetries:retries - 1 completion:nil];
        });
      }
    });
  });
}

- (void)clearStorageForExtensionWithID:(NSString *)extensionID
                            completion:(nullable void (^)(BOOL, NSError * _Nullable))completion {
  NSMutableDictionary *target = [self registryEntryForID:extensionID];
  if (!target) {
    if (completion) {
      dispatch_async(dispatch_get_main_queue(), ^{ completion(NO, nil); });
    }
    return;
  }

  NSString *runtimeID = target[@"extensionID"];
  [self closePopupForExtensionID:runtimeID];

  NSString *profileDir = [self.extensionsRootDir stringByDeletingLastPathComponent];
  NSFileManager *fm = [NSFileManager defaultManager];
  NSArray<NSString *> *subRoots = @[
    profileDir,
    [profileDir stringByAppendingPathComponent:@"Default"]
  ];
  for (NSString *root in subRoots) {
    NSArray<NSString *> *targets = @[
      [[root stringByAppendingPathComponent:@"Local Extension Settings"] stringByAppendingPathComponent:runtimeID],
      [[root stringByAppendingPathComponent:@"Sync Extension Settings"] stringByAppendingPathComponent:runtimeID],
      [[root stringByAppendingPathComponent:@"Managed Extension Settings"] stringByAppendingPathComponent:runtimeID],
      [[root stringByAppendingPathComponent:@"IndexedDB"]
          stringByAppendingPathComponent:[NSString stringWithFormat:@"chrome-extension_%@_0.indexeddb.leveldb", runtimeID]],
      [[root stringByAppendingPathComponent:@"IndexedDB"]
          stringByAppendingPathComponent:[NSString stringWithFormat:@"chrome-extension_%@_0.indexeddb.blob", runtimeID]],
    ];
    for (NSString *p in targets) {
      if ([fm fileExistsAtPath:p]) {
        [fm removeItemAtPath:p error:nil];
      }
    }
  }

  _liveLoader->Reload(
      runtimeID.UTF8String,
      [completion](bool success, const std::string& reloadedId) {
        (void)success;
        (void)reloadedId;
        dispatch_async(dispatch_get_main_queue(), ^{
          if (completion) completion(YES, nil);
        });
      });
}

- (int)resolvedRealTabIdForTab:(nullable SXBrowserTab *)tab {
  if (tab.currentURL.absoluteString.length) {
    std::lock_guard<std::mutex> lock(_bridgeMutex);
    int realID = [self lockedResolvedRealTabIdForURLString:tab.currentURL.absoluteString.UTF8String
                                               incognito:tab.isPrivateBrowsing];
    if (realID > 0) return realID;
  }
  return tab ? [tab chromiumBrowserIdentifier] : 1;
}

- (nullable NSView *)createPopupViewForExtensionID:(NSString *)extensionID
                                             width:(CGFloat)width
                                            height:(CGFloat)height
                                        parentView:(nullable NSView *)parentView {
  SXBrowserTab *inferredTab = SXFindFrontmostShownTab() ?: SXFindActiveVisibleTab();
  BOOL inferredPrivate = inferredTab ? [inferredTab isPrivateBrowsing] : NO;
  return [self createPopupViewForExtensionID:extensionID
                                       width:width
                                      height:height
                                  parentView:parentView
                                   isPrivate:inferredPrivate];
}

- (nullable NSView *)createPopupViewForExtensionID:(NSString *)extensionID
                                             width:(CGFloat)width
                                            height:(CGFloat)height
                                        parentView:(nullable NSView *)parentView
                                         isPrivate:(BOOL)isPrivate {
  SXExtensionItem *item = [self extensionWithIDOrStoreID:extensionID];
  if (!item || !item.popupURL) {
    return nil;
  }

  [self closePopupForExtensionID:item.extensionID];

  CGFloat w = MAX(240.0, width > 0 ? width : 380.0);
  CGFloat h = MAX(120.0, height > 0 ? height : 520.0);
  SXExtensionPopupView *popupView = [[SXExtensionPopupView alloc] initWithFrame:NSMakeRect(0, 0, w, h)];
  popupView.extensionID = item.extensionID;
  popupView.wantsLayer = YES;
  popupView.layer.opaque = NO;
  popupView.layer.backgroundColor = NSColor.clearColor.CGColor;
  popupView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;

  if (parentView) {
    popupView.frame = parentView.bounds.size.width > 1 ? parentView.bounds : NSMakeRect(0, 0, w, h);
    [parentView addSubview:popupView];
  }

  CGFloat initW = popupView.bounds.size.width > 1 ? popupView.bounds.size.width : w;
  CGFloat initH = popupView.bounds.size.height > 1 ? popupView.bounds.size.height : h;
  CefRefPtr<SXExtensionPopupClient> client =
      new SXExtensionPopupClient(popupView, item.extensionID, initW, initH, NO, isPrivate);
  popupView->_popupClient = client;
  self.activePopups[item.extensionID] = popupView;

  CefWindowInfo windowInfo;
  CefRect bounds(0, 0, (int)std::round(initW), (int)std::round(initH));
  windowInfo.SetAsChild(CAST_NSVIEW_TO_CEF_WINDOW_HANDLE(popupView), bounds);

  CefBrowserSettings browserSettings;
  browserSettings.background_color = CefColorSetARGB(0x00, 0x00, 0x00, 0x00);

  // Only bind the frontmost visible tab when its private/regular mode matches the window hosting this popup.
  // On a Private Start Page (or History/Settings), activeTab MUST be nil rather than leaking a regular-window tab.
  SXBrowserTab *frontmost = SXFindFrontmostShownTab();
  SXBrowserTab *activeTab = (frontmost && ([frontmost isPrivateBrowsing] == isPrivate)) ? frontmost : nil;
  NSWindow *hostWin = parentView.window.parentWindow ?: parentView.window ?: activeTab.contentView.window ?: NSApp.mainWindow ?: NSApp.keyWindow;
  NSRect hostFrame = hostWin ? hostWin.frame : NSMakeRect(120, 80, 1200, 800);
  NSScreen *primaryScreen = NSScreen.screens.firstObject ?: NSScreen.mainScreen;
  CGFloat primaryH = primaryScreen ? primaryScreen.frame.size.height : 900.0;
  int chromeLeft = (int)std::round(hostFrame.origin.x);
  int chromeTop = (int)std::round(MAX(0.0, primaryH - NSMaxY(hostFrame)));
  int chromeW = (int)std::round(MAX(320.0, hostFrame.size.width));
  int chromeH = (int)std::round(MAX(320.0, hostFrame.size.height));

  CefRefPtr<CefDictionaryValue> extraInfo = CefDictionaryValue::Create();
  extraInfo->SetBool("sx_is_ext_popup", true);
  extraInfo->SetBool("sx_is_ext_popout", false);
  extraInfo->SetString("sx_ext_id", CefString(item.extensionID.UTF8String));
  extraInfo->SetString("sx_active_tab_url",
                       CefString((activeTab.currentURL.absoluteString ?: @"about:blank").UTF8String));
  extraInfo->SetString("sx_active_tab_title",
                       CefString((activeTab.title ?: @"").UTF8String));
  extraInfo->SetInt("sx_active_tab_id", activeTab ? [self resolvedRealTabIdForTab:activeTab] : 1);
  extraInfo->SetBool("sx_active_tab_incognito", isPrivate ? true : false);
  extraInfo->SetBool("sx_active_tab_loading", activeTab.isLoading ? true : false);
  extraInfo->SetInt("sx_host_win_left", chromeLeft);
  extraInfo->SetInt("sx_host_win_top", chromeTop);
  extraInfo->SetInt("sx_host_win_width", chromeW);
  extraInfo->SetInt("sx_host_win_height", chromeH);

  if (!isPrivate && SXIsDescribedExtension(item.installPath)) {
    NSString *path = [item.installPath stringByAppendingPathComponent:@"safarium-described-extension.json"];
    NSDictionary *draft = SXDescribedJSON([NSString stringWithContentsOfFile:path encoding:NSUTF8StringEncoding error:nil]);
    NSDictionary *plan = [draft[@"plan"] isKindOfClass:[NSDictionary class]] ? draft[@"plan"] : nil;
    NSArray *allowed = [draft[@"allowedSites"] isKindOfClass:[NSArray class]] ? draft[@"allowedSites"] : @[];
    NSArray *rules = [plan[@"rules"] isKindOfClass:[NSArray class]] ? plan[@"rules"] : @[];
    NSString *hostname = activeTab.currentURL.host.lowercaseString;
    NSMutableArray *effects = [NSMutableArray array];
    for (id rule in rules) {
      if (![rule isKindOfClass:[NSDictionary class]]) continue;
      id effect = rule[@"effect"];
      if ([@[@"openGraph", @"readingTime", @"pageCitation", @"focusTimer"] containsObject:effect ?: NSNull.null]) {
        [effects addObject:effect];
      }
    }
    if (effects.count) {
      // A second check in the isolated world covers navigation between popup creation and evaluation.
      NSString *authorizedHost = hostname.length && [allowed containsObject:hostname] ? hostname : nil;
      NSString *request = SXDescribedJSONString(@{@"hosts": authorizedHost ? @[authorizedHost] : @[], @"effects": effects});
      client->SetDescribedPageRequest(authorizedHost ? activeTab : nil, request);
    }
  }

  // Always load the genuine `chrome-extension://<id>/...` origin inside Chromium's real
  // ExtensionSystem so MV3 background service workers, chrome.runtime, and chrome.storage work!
  client->HoldPendingParentView(popupView);
  if (!CefBrowserHost::CreateBrowser(windowInfo, client,
                                     CefString(item.popupURL.absoluteString.UTF8String),
                                     browserSettings, extraInfo, nullptr)) {
    client->HoldPendingParentView(nil);
  }
  return popupView;
}

- (void)openPopoutWindowForExtensionID:(NSString *)extensionID
                                   url:(NSURL *)url
                                 width:(CGFloat)width
                                height:(CGFloat)height
                                  left:(CGFloat)left
                                   top:(CGFloat)top {
  SXBrowserTab *inferredTab = SXFindFrontmostShownTab() ?: SXFindActiveVisibleTab();
  BOOL inferredPrivate = inferredTab ? [inferredTab isPrivateBrowsing] : NO;
  [self openPopoutWindowForExtensionID:extensionID
                                   url:url
                                 width:width
                                height:height
                                  left:left
                                   top:top
                             isPrivate:inferredPrivate];
}

- (void)openPopoutWindowForExtensionID:(NSString *)extensionID
                                   url:(NSURL *)url
                                 width:(CGFloat)width
                                height:(CGFloat)height
                                  left:(CGFloat)left
                                   top:(CGFloat)top
                             isPrivate:(BOOL)isPrivate {
  if (!url) return;
  if (!NSThread.isMainThread) {
    dispatch_async(dispatch_get_main_queue(), ^{
      [self openPopoutWindowReturningWindowForExtensionID:extensionID
                                                      url:url
                                                    width:width
                                                   height:height
                                                     left:left
                                                      top:top
                                                isPrivate:isPrivate];
    });
    return;
  }
  (void)[self openPopoutWindowReturningWindowForExtensionID:extensionID
                                                        url:url
                                                      width:width
                                                     height:height
                                                       left:left
                                                        top:top
                                                  isPrivate:isPrivate];
}

- (nullable NSWindow *)openPopoutWindowReturningWindowForExtensionID:(NSString *)extensionID
                                                                 url:(NSURL *)url
                                                               width:(CGFloat)width
                                                              height:(CGFloat)height
                                                                left:(CGFloat)left
                                                                 top:(CGFloat)top {
  SXBrowserTab *inferredTab = SXFindFrontmostShownTab() ?: SXFindActiveVisibleTab();
  return [self openPopoutWindowReturningWindowForExtensionID:extensionID
                                                         url:url
                                                       width:width
                                                      height:height
                                                        left:left
                                                         top:top
                                                   isPrivate:inferredTab ? [inferredTab isPrivateBrowsing] : NO];
}

- (nullable NSWindow *)openPopoutWindowReturningWindowForExtensionID:(NSString *)extensionID
                                                                 url:(NSURL *)url
                                                               width:(CGFloat)width
                                                              height:(CGFloat)height
                                                                left:(CGFloat)left
                                                                 top:(CGFloat)top
                                                           isPrivate:(BOOL)isPrivate {
  if (!url) return nil;

  SXExtensionItem *item = [self extensionWithIDOrStoreID:extensionID];
  if (!item && url.host.length == 32) {
    item = [self installedExtensionForRuntimeHost:url.host];
  }
  NSString *extID = item.extensionID ?: extensionID ?: @"";
  NSString *winTitle = item.name.length > 0 ? item.name : @"Extension";

  CGFloat w = MAX(320.0, MIN(960.0, width > 0 ? width : 380.0));
  CGFloat h = MAX(360.0, MIN(960.0, height > 0 ? height : 630.0));

  NSScreen *primaryScreen = NSScreen.screens.firstObject ?: NSScreen.mainScreen;
  CGFloat primaryH = primaryScreen ? primaryScreen.frame.size.height : 900.0;
  NSRect visFrame = (NSApp.mainWindow.screen ?: NSScreen.mainScreen ?: primaryScreen).visibleFrame;
  if (visFrame.size.width < 100 || visFrame.size.height < 100) {
    visFrame = NSMakeRect(0, 0, 1440, 900);
  }

  NSWindow *refWin = NSApp.mainWindow ?: NSApp.keyWindow;
  CGFloat originX = 0.0;
  CGFloat originY = 0.0;
  if (left >= 0.0 && top >= 0.0) {
    originX = left;
    originY = primaryH - top - h;
  } else if (refWin) {
    originX = NSMaxX(refWin.frame) - w - 18.0;
    originY = NSMaxY(refWin.frame) - h - 78.0;
  } else {
    originX = NSMidX(visFrame) - w * 0.5;
    originY = NSMidY(visFrame) - h * 0.5;
  }
  originX = MAX(visFrame.origin.x + 12.0, MIN(NSMaxX(visFrame) - w - 12.0, originX));
  originY = MAX(visFrame.origin.y + 12.0, MIN(NSMaxY(visFrame) - h - 12.0, originY));

  NSWindowStyleMask style = NSWindowStyleMaskTitled |
                            NSWindowStyleMaskClosable |
                            NSWindowStyleMaskMiniaturizable |
                            NSWindowStyleMaskResizable;
  NSWindow *popoutWin = [[NSWindow alloc] initWithContentRect:NSMakeRect(originX, originY, w, h)
                                                    styleMask:style
                                                      backing:NSBackingStoreBuffered
                                                        defer:NO];
  popoutWin.title = winTitle;
  popoutWin.releasedWhenClosed = NO;
  popoutWin.minSize = NSMakeSize(300.0, 320.0);
  popoutWin.delegate = self;

  SXExtensionPopupView *popupView = [[SXExtensionPopupView alloc] initWithFrame:NSMakeRect(0, 0, w, h)];
  popupView.extensionID = extID;
  popupView.wantsLayer = YES;
  popupView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
  popoutWin.contentView = popupView;

  CefRefPtr<SXExtensionPopupClient> client =
      new SXExtensionPopupClient(popupView, extID, w, h, YES, isPrivate);
  popupView->_popupClient = client;

  [self.popoutWindows addObject:popoutWin];
  [self.popoutURLs setObject:(url.absoluteString ?: @"") forKey:popoutWin];

  CefWindowInfo windowInfo;
  CefRect bounds(0, 0, (int)std::round(w), (int)std::round(h));
  windowInfo.SetAsChild(CAST_NSVIEW_TO_CEF_WINDOW_HANDLE(popupView), bounds);

  CefBrowserSettings browserSettings;
  browserSettings.background_color = CefColorSetARGB(0xFF, 0xFF, 0xFF, 0xFF);

  SXBrowserTab *frontmost = SXFindFrontmostShownTab();
  SXBrowserTab *activeTab = (frontmost && ([frontmost isPrivateBrowsing] == isPrivate)) ? frontmost : nil;
  NSRect hostFrame = popoutWin.frame;
  int chromeLeft = (int)std::round(hostFrame.origin.x);
  int chromeTop = (int)std::round(MAX(0.0, primaryH - NSMaxY(hostFrame)));

  CefRefPtr<CefDictionaryValue> extraInfo = CefDictionaryValue::Create();
  extraInfo->SetBool("sx_is_ext_popup", true);
  extraInfo->SetBool("sx_is_ext_popout", true);
  extraInfo->SetString("sx_ext_id", CefString(extID.UTF8String));
  extraInfo->SetString("sx_active_tab_url",
                       CefString((activeTab.currentURL.absoluteString ?: @"about:blank").UTF8String));
  extraInfo->SetString("sx_active_tab_title",
                       CefString((activeTab.title ?: @"").UTF8String));
  extraInfo->SetInt("sx_active_tab_id", activeTab ? [self resolvedRealTabIdForTab:activeTab] : 1);
  extraInfo->SetBool("sx_active_tab_incognito", isPrivate ? true : false);
  extraInfo->SetBool("sx_active_tab_loading", activeTab.isLoading ? true : false);
  extraInfo->SetInt("sx_host_win_left", chromeLeft);
  extraInfo->SetInt("sx_host_win_top", chromeTop);
  extraInfo->SetInt("sx_host_win_width", (int)std::round(w));
  extraInfo->SetInt("sx_host_win_height", (int)std::round(h));

  client->HoldPendingParentView(popupView);
  if (!CefBrowserHost::CreateBrowser(windowInfo, client,
                                     CefString(url.absoluteString.UTF8String),
                                     browserSettings, extraInfo, nullptr)) {
    client->HoldPendingParentView(nil);
  }

  [popoutWin makeKeyAndOrderFront:nil];
  return popoutWin;
}

- (void)enqueuePopoutRemovalEventForWindow:(NSWindow *)window {
  if (!window) return;
  NSString *u = [self.popoutURLs objectForKey:window];
  NSString *extId = u.length > 0 ? [NSURL URLWithString:u].host.lowercaseString : nil;
  if (extId.length > 0) {
    long long popWinId = -1000000000LL - (long long)window.windowNumber;
    std::lock_guard<std::mutex> lock(_bridgeMutex);
    _pendingWindowRemovals[std::string(extId.UTF8String)].push_back(popWinId);
    _bridgeCV.notify_all();
  }
}

- (void)closePopoutWindow:(NSWindow *)window {
  if (!window) return;
  if (!NSThread.isMainThread) {
    dispatch_async(dispatch_get_main_queue(), ^{
      [self closePopoutWindow:window];
    });
    return;
  }
  [self enqueuePopoutRemovalEventForWindow:window];
  if ([window.contentView isKindOfClass:[SXExtensionPopupView class]]) {
    [(SXExtensionPopupView *)window.contentView closeEmbeddedBrowser];
  }
  window.delegate = nil;
  [self.popoutWindows removeObject:window];
  [self.popoutURLs removeObjectForKey:window];
  [window orderOut:nil];
  [window close];
}

- (void)closeAllPopoutWindows {
  for (NSWindow *win in [self.popoutWindows copy]) {
    [self closePopoutWindow:win];
  }
}

- (void)windowWillClose:(NSNotification *)notification {
  NSWindow *win = notification.object;
  if (![win isKindOfClass:[NSWindow class]]) return;
  [self enqueuePopoutRemovalEventForWindow:win];
  if ([win.contentView isKindOfClass:[SXExtensionPopupView class]]) {
    [(SXExtensionPopupView *)win.contentView closeEmbeddedBrowser];
  }
  win.delegate = nil;
  [self.popoutWindows removeObject:win];
  [self.popoutURLs removeObjectForKey:win];
}

- (void)closePopupForExtensionID:(nullable NSString *)extensionID {
  if (!extensionID.length) {
    [self closeAllPopups];
    return;
  }
  SXExtensionPopupView *view = self.activePopups[extensionID];
  if (view) {
    [self.activePopups removeObjectForKey:extensionID];
    [view closeEmbeddedBrowser];
    [view removeFromSuperview];
  }
}

- (void)closeAllPopups {
  for (SXExtensionPopupView *view in [self.activePopups.allValues copy]) {
    [view closeEmbeddedBrowser];
    [view removeFromSuperview];
  }
  [self.activePopups removeAllObjects];
}


#pragma mark - Extension pages in private tabs

/// The registry item for an extension origin host. Unpacked IDs derive from the load path, so a registry ID
/// that drifted from Chromium's runtime ID is matched through its path too.
- (nullable SXExtensionItem *)installedExtensionForRuntimeHost:(NSString *)host {
  if (host.length != 32) return nil;
  NSString *lower = host.lowercaseString;
  SXExtensionItem *item = [self extensionWithIDOrStoreID:lower];
  if (item) return item;
  for (NSDictionary *entry in self.registryEntries) {
    NSString *path = [entry[@"path"] isKindOfClass:[NSString class]] ? entry[@"path"] : nil;
    if (!path.length) continue;
    NSString *std = [path stringByStandardizingPath];
    if ([SXChromiumIDFromPath(path) isEqualToString:lower] ||
        [SXChromiumIDFromBytes(path.UTF8String, strlen(path.UTF8String)) isEqualToString:lower] ||
        [SXChromiumIDFromBytes(std.UTF8String, strlen(std.UTF8String)) isEqualToString:lower]) {
      return [self buildItemFromEntry:entry];
    }
  }
  return nil;
}

/// Same rule Chromium applies to web-initiated navigations: only resources the manifest lists as web accessible.
static BOOL SXExtensionResourceIsWebAccessible(NSString *extDir, NSString *resourcePath) {
  NSDictionary *manifest = SXReadManifestInDirectory(extDir);
  NSArray *war = [manifest[@"web_accessible_resources"] isKindOfClass:[NSArray class]] ? manifest[@"web_accessible_resources"] : nil;
  NSString *rel = [resourcePath hasPrefix:@"/"] ? [resourcePath substringFromIndex:1] : resourcePath;
  if (!rel.length || [rel containsString:@".."]) return NO;
  for (id e in war) {
    NSArray *resources = [e isKindOfClass:[NSString class]] ? @[ e ]
                         : ([e isKindOfClass:[NSDictionary class]] && [e[@"resources"] isKindOfClass:[NSArray class]] ? e[@"resources"] : nil);
    for (id r in resources) {
      if (![r isKindOfClass:[NSString class]]) continue;
      NSString *pat = [(NSString *)r hasPrefix:@"/"] ? [(NSString *)r substringFromIndex:1] : (NSString *)r;
      if (fnmatch(pat.UTF8String, rel.UTF8String, 0) == 0) return YES;
    }
  }
  return NO;
}

/// Checks that `resourcePath` points to an existing non-directory file strictly inside `extDir`.
static BOOL SXExtensionResourceExists(NSString *extDir, NSString *resourcePath) {
  if (!extDir.length) return NO;
  NSString *rel = [resourcePath hasPrefix:@"/"] ? [resourcePath substringFromIndex:1] : resourcePath;
  if (!rel.length || [rel containsString:@".."]) return NO;
  NSString *root = [extDir stringByResolvingSymlinksInPath];
  NSString *rootPrefix = [root hasSuffix:@"/"] ? root : [root stringByAppendingString:@"/"];
  NSString *candidate = [[root stringByAppendingPathComponent:rel] stringByResolvingSymlinksInPath];
  if (![candidate hasPrefix:rootPrefix]) return NO;
  BOOL isDir = NO;
  return [[NSFileManager defaultManager] fileExistsAtPath:candidate isDirectory:&isDir] && !isDir;
}

- (BOOL)presentBlockedExtensionPageURL:(NSURL *)url inPrivateTab:(SXBrowserTab *)tab {
  if (!url || !tab || ![tab isPrivateBrowsing] || ![url.scheme isEqualToString:@"chrome-extension"]) return NO;
  SXExtensionItem *item = [self installedExtensionForRuntimeHost:url.host ?: @""];
  if (!item || !item.isEnabled || !item.allowInPrivate) return NO;
  NSString *explicitURL = [tab explicitExtensionPageURL];
  BOOL trustedExplicit = explicitURL.length > 0 && [explicitURL isEqualToString:url.absoluteString];
  BOOL allowed = SXExtensionResourceIsWebAccessible(item.installPath, url.path ?: @"") ||
                 (trustedExplicit && SXExtensionResourceExists(item.installPath, url.path ?: @""));
  if (!allowed) return NO;
  NSView *host = tab.contentView;
  if (!host) return NO;

  if (!self.privatePageOverlays) self.privatePageOverlays = [NSMapTable weakToStrongObjectsMapTable];
  [self dismissExtensionPageOverlayForTab:tab unlessURL:nil];

  // Keep the page clear of the toolbar that floats over the top of the web view.
  CGFloat inset = MAX(0.0, MIN(tab.topContentInset, host.bounds.size.height / 2));
  NSRect frame = host.bounds;
  frame.size.height = MAX(1.0, frame.size.height - inset);
  if (host.isFlipped) frame.origin.y = inset;
  SXExtensionPageOverlayView *overlay = [[SXExtensionPageOverlayView alloc] initWithFrame:frame];
  overlay.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;  // both margins stay fixed
  overlay.wantsLayer = YES;
  overlay.layer.backgroundColor = NSColor.windowBackgroundColor.CGColor;
  overlay.tab = tab;
  overlay.blockedURL = url.absoluteString;
  [host addSubview:overlay positioned:NSWindowAbove relativeTo:nil];
  [self.privatePageOverlays setObject:overlay forKey:tab];

  NSString *runtimeHost = url.host.lowercaseString ?: @"";
  std::string origin = std::string("chrome-extension://") + runtimeHost.UTF8String + "/";
  CefRefPtr<SXExtensionPageOverlayClient> client = new SXExtensionPageOverlayClient(overlay, origin, item.extensionID ?: runtimeHost);
  overlay->_client = client;
  CefWindowInfo windowInfo;
  windowInfo.SetAsChild(CAST_NSVIEW_TO_CEF_WINDOW_HANDLE(overlay),
                        CefRect(0, 0, (int)std::round(frame.size.width), (int)std::round(frame.size.height)));
  CefBrowserSettings settings;
  CefRefPtr<CefDictionaryValue> extraInfo = CefDictionaryValue::Create();
  extraInfo->SetBool("sx_is_ext_popup", true);
  extraInfo->SetBool("sx_is_ext_popout", true);
  extraInfo->SetString("sx_ext_id", runtimeHost.UTF8String);
  extraInfo->SetString("sx_active_tab_url", url.absoluteString.UTF8String);
  extraInfo->SetString("sx_active_tab_title", (tab.title ?: @"").UTF8String);
  extraInfo->SetInt("sx_active_tab_id", 1);
  extraInfo->SetBool("sx_active_tab_incognito", true);
  extraInfo->SetBool("sx_active_tab_loading", false);
  NSWindow *hostWin = host.window;
  if (hostWin) {
    NSRect wf = hostWin.frame;
    CGFloat screenH = hostWin.screen ? hostWin.screen.frame.size.height
                                     : (NSScreen.mainScreen ? NSScreen.mainScreen.frame.size.height : 1080.0);
    extraInfo->SetInt("sx_host_win_left", (int)std::round(wf.origin.x));
    extraInfo->SetInt("sx_host_win_top", (int)std::round(screenH - (wf.origin.y + wf.size.height)));
    extraInfo->SetInt("sx_host_win_width", (int)std::round(wf.size.width));
    extraInfo->SetInt("sx_host_win_height", (int)std::round(wf.size.height));
  }
  // nullptr request context = the regular profile: the only place Chromium renders spanning extension pages.
  client->HoldPendingParentView(overlay);
  if (!CefBrowserHost::CreateBrowser(windowInfo, client, CefString(url.absoluteString.UTF8String), settings, extraInfo, nullptr)) {
    client->HoldPendingParentView(nil);
  }
  [tab handleLoadingStateChanged:NO canGoBack:tab.canGoBack canGoForward:tab.canGoForward];
  fprintf(stderr, "[ExtPrivatePage] showing %s for private tab (trusted=%d)\n",
          url.absoluteString.UTF8String, trustedExplicit ? 1 : 0);
  return YES;
}

- (void)updateExtensionPageOverlayInsetForTab:(SXBrowserTab *)tab {
  if (!tab || !self.privatePageOverlays) return;
  SXExtensionPageOverlayView *overlay = [self.privatePageOverlays objectForKey:tab];
  NSView *host = tab.contentView;
  if (!overlay || !host) return;
  CGFloat inset = MAX(0.0, MIN(tab.topContentInset, host.bounds.size.height / 2));
  NSRect frame = host.bounds;
  frame.size.height = MAX(1.0, frame.size.height - inset);
  if (host.isFlipped) frame.origin.y = inset;
  overlay.frame = frame;
}

- (BOOL)reloadExtensionPageOverlayForTab:(SXBrowserTab *)tab ignoreCache:(BOOL)ignoreCache {
  if (!tab || !self.privatePageOverlays) return NO;
  SXExtensionPageOverlayView *overlay = [self.privatePageOverlays objectForKey:tab];
  if (!overlay || !overlay->_client) return NO;
  overlay->_client->Reload(ignoreCache ? true : false);
  return YES;
}

static void SXExtensionPageOverlayTitleChanged(SXExtensionPageOverlayView *view, NSString *title) {
  SXBrowserTab *tab = view.tab;
  if (!tab || !title.length) return;
  [tab handleTitleChanged:title];
}

- (void)dismissExtensionPageOverlayForTab:(SXBrowserTab *)tab unlessURL:(nullable NSString *)url {
  if (!tab || !self.privatePageOverlays) return;
  SXExtensionPageOverlayView *overlay = [self.privatePageOverlays objectForKey:tab];
  if (!overlay) return;
  if (url.length && [url isEqualToString:overlay.blockedURL]) return;
  [self.privatePageOverlays removeObjectForKey:tab];
  [overlay closeEmbeddedBrowser];
  [overlay removeFromSuperview];
}

static void SXExtensionPageOverlayRequestedClose(SXExtensionPageOverlayView *view) {
  SXBrowserTab *tab = view.tab;
  if (!tab) return;
  [[SXExtensionManager sharedManager] dismissExtensionPageOverlayForTab:tab unlessURL:nil];
  // The page offers "Go back" when it has history and "Close this window" when not; in the overlay its own
  // history is always empty, so honour the tab's history first.
  if (tab.canGoBack) {
    [tab goBack];
  } else {
    [tab closeTab];
  }
}

static void SXExtensionPageOverlayRequestedNavigation(SXExtensionPageOverlayView *view, NSString *url) {
  SXBrowserTab *tab = view.tab;
  if (!tab) return;
  [[SXExtensionManager sharedManager] dismissExtensionPageOverlayForTab:tab unlessURL:nil];
  NSURL *target = [NSURL URLWithString:url];
  if (target) [tab loadURL:target];
}

- (void)shutdown {
  [self stopBridgeServer];
  [self closeAllPopups];
  [self closeAllPopoutWindows];
  _liveBrowsers.clear();
  if (_liveLoader) {
    _liveLoader->Shutdown();
    for (int i = 0; i < 80 && _liveLoader->HasOpenBrowsers(); ++i) {
      CefDoMessageLoopWork();
      [[NSRunLoop currentRunLoop] runMode:NSDefaultRunLoopMode
                               beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.01]];
    }
    if (!_liveLoader->HasOpenBrowsers()) {
      _liveLoader = nullptr;
    }
  }
}

@end
