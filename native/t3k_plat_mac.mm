// t3k_plat_mac.mm: the TONE3000 client's macOS side: Keychain, NSURLSession, NSWorkspace.

#include "t3k_plat.h"

#import <AppKit/AppKit.h>
#import <Foundation/Foundation.h>
#import <Security/Security.h>

#include <algorithm>
#include <cstdlib>

namespace
{
const char* kService = "org.namblood.tone3000";
}

namespace t3k_plat
{
void secret_put(const std::string& account, const std::string& value)
{
  @autoreleasepool
  {
    NSDictionary* query = @{
      (__bridge id)kSecClass : (__bridge id)kSecClassGenericPassword,
      (__bridge id)kSecAttrService : @(kService),
      (__bridge id)kSecAttrAccount : @(account.c_str()),
    };
    SecItemDelete((__bridge CFDictionaryRef)query);
    if (value.empty())
      return;
    NSMutableDictionary* add = [query mutableCopy];
    add[(__bridge id)kSecValueData] = [NSData dataWithBytes:value.data() length:value.size()];
    add[(__bridge id)kSecAttrAccessible] = (__bridge id)kSecAttrAccessibleAfterFirstUnlock;
    SecItemAdd((__bridge CFDictionaryRef)add, nullptr);
  }
}

std::string secret_get(const std::string& account)
{
  @autoreleasepool
  {
    NSDictionary* query = @{
      (__bridge id)kSecClass : (__bridge id)kSecClassGenericPassword,
      (__bridge id)kSecAttrService : @(kService),
      (__bridge id)kSecAttrAccount : @(account.c_str()),
      (__bridge id)kSecReturnData : @YES,
      (__bridge id)kSecMatchLimit : (__bridge id)kSecMatchLimitOne,
    };
    CFTypeRef out = nullptr;
    if (SecItemCopyMatching((__bridge CFDictionaryRef)query, &out) != errSecSuccess || out == nullptr)
      return "";
    NSData* data = (__bridge_transfer NSData*)out;
    return std::string(static_cast<const char*>(data.bytes), data.length);
  }
}

Response http(const std::string& method, const std::string& url, const std::string& body,
              const std::string& content_type, const std::string& bearer, double timeout)
{
  Response r;
  @autoreleasepool
  {
    NSURL* u = [NSURL URLWithString:@(url.c_str())];
    if (u == nil)
    {
      r.error = "bad URL";
      return r;
    }
    NSMutableURLRequest* req = [NSMutableURLRequest requestWithURL:u
                                                       cachePolicy:NSURLRequestReloadIgnoringLocalCacheData
                                                   timeoutInterval:timeout];
    req.HTTPMethod = @(method.c_str());
    [req setValue:@"application/json" forHTTPHeaderField:@"Accept"];
    [req setValue:@"NAM-Blood/0.1" forHTTPHeaderField:@"User-Agent"];
    if (!bearer.empty())
      [req setValue:[NSString stringWithFormat:@"Bearer %s", bearer.c_str()] forHTTPHeaderField:@"Authorization"];
    if (!content_type.empty())
      [req setValue:@(content_type.c_str()) forHTTPHeaderField:@"Content-Type"];
    if (!body.empty())
      req.HTTPBody = [NSData dataWithBytes:body.data() length:body.size()];

    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    __block long status = 0;
    __block NSData* data = nil;
    __block NSString* err = nil;
    NSURLSessionDataTask* task =
      [[NSURLSession sharedSession] dataTaskWithRequest:req
                                      completionHandler:^(NSData* d, NSURLResponse* resp, NSError* e) {
                                        if (e != nil)
                                          err = e.localizedDescription;
                                        if ([resp isKindOfClass:[NSHTTPURLResponse class]])
                                          status = ((NSHTTPURLResponse*)resp).statusCode;
                                        data = d;
                                        dispatch_semaphore_signal(done);
                                      }];
    [task resume];
    dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
    r.status = status;
    if (data != nil)
      r.body.assign(static_cast<const char*>(data.bytes), data.length);
    if (err != nil)
      r.error = [err UTF8String];
  }
  return r;
}

void random_bytes(void* out, size_t n)
{
  if (SecRandomCopyBytes(kSecRandomDefault, n, static_cast<uint8_t*>(out)) != errSecSuccess)
    arc4random_buf(out, n);
}

bool open_url(const std::string& url)
{
  @autoreleasepool
  {
    NSURL* u = [NSURL URLWithString:@(url.c_str())];
    return u != nil && [[NSWorkspace sharedWorkspace] openURL:u];
  }
}

bool open_folder(const std::string& path)
{
  @autoreleasepool
  {
    NSURL* u = [NSURL fileURLWithPath:@(path.c_str()) isDirectory:YES];
    return [[NSWorkspace sharedWorkspace] openURL:u];
  }
}

bool decode_square(const std::string& bytes, int side, std::vector<uint8_t>& out)
{
  @autoreleasepool
  {
    NSData* data = [NSData dataWithBytes:bytes.data() length:bytes.size()];
    NSImage* img = [[NSImage alloc] initWithData:data];
    if (img == nil)
      return false;
    CGImageRef cg = [img CGImageForProposedRect:nil context:nil hints:nil];
    if (cg == nullptr)
      return false;
    const double w = double(CGImageGetWidth(cg)), h = double(CGImageGetHeight(cg));
    if (w < 1 || h < 1)
      return false;
    out.assign(size_t(side) * side * 4, 0);
    CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
    CGContextRef ctx = CGBitmapContextCreate(out.data(), side, side, 8, size_t(side) * 4, space,
                                             kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
    CGColorSpaceRelease(space);
    if (ctx == nullptr)
      return false;
    CGContextSetInterpolationQuality(ctx, kCGInterpolationHigh);
    const double scale = std::max(side / w, side / h);
    const double dw = w * scale, dh = h * scale;
    CGContextDrawImage(ctx, CGRectMake((side - dw) / 2, (side - dh) / 2, dw, dh), cg);
    CGContextRelease(ctx);
    return true;
  }
}

std::string app_icon_path()
{
  @autoreleasepool
  {
    NSString* p = [[NSBundle mainBundle] pathForResource:@"NAMBlood-icon" ofType:@"png"];
    return p != nil ? std::string(p.UTF8String) : std::string();
  }
}

bool verify_p256(const unsigned char digest[32], const std::string& der_sig, const unsigned char* spki, size_t spki_len)
{
  // The Security framework takes the bare point (04 || X || Y), the last 65 bytes of the SPKI.
  if (spki_len < 65 || der_sig.empty())
    return false;
  @autoreleasepool
  {
    NSData* point = [NSData dataWithBytes:spki + spki_len - 65 length:65];
    NSDictionary* attrs = @{
      (__bridge id)kSecAttrKeyType : (__bridge id)kSecAttrKeyTypeECSECPrimeRandom,
      (__bridge id)kSecAttrKeyClass : (__bridge id)kSecAttrKeyClassPublic,
      (__bridge id)kSecAttrKeySizeInBits : @256,
    };
    CFErrorRef err = nullptr;
    SecKeyRef key = SecKeyCreateWithData((__bridge CFDataRef)point, (__bridge CFDictionaryRef)attrs, &err);
    if (key == nullptr)
    {
      if (err)
        CFRelease(err);
      return false;
    }
    NSData* d = [NSData dataWithBytes:digest length:32];
    NSData* sig = [NSData dataWithBytes:der_sig.data() length:der_sig.size()];
    const bool ok = SecKeyVerifySignature(key, kSecKeyAlgorithmECDSASignatureDigestX962SHA256, (__bridge CFDataRef)d,
                                          (__bridge CFDataRef)sig, &err);
    if (err)
      CFRelease(err);
    CFRelease(key);
    return ok;
  }
}
} // namespace t3k_plat
