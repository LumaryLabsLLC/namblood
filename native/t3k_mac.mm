// t3k_mac.mm: TONE3000 API client behind t3k.h (macOS: NSURLSession, Keychain, NSWorkspace).

#include "t3k.h"

#import <AppKit/AppKit.h>
#import <CommonCrypto/CommonDigest.h>
#import <Foundation/Foundation.h>
#import <Security/Security.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <map>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>

#include "json.hpp"

using json = nlohmann::json;

namespace
{

const std::string kApi = "https://www.tone3000.com/api/v1";
const char* kService = "org.namblood.tone3000";
#ifndef T3K_DEFAULT_CLIENT_ID
  #define T3K_DEFAULT_CLIENT_ID ""
#endif

struct State
{
  std::mutex mu;
  std::string client_id;
  std::string access, refresh, username;
  double expires_at = 0;
  std::string result, error;
  std::atomic<int> job{T3K_IDLE};
  std::atomic<bool> cancel{false};
};

State& st()
{
  static State s;
  return s;
}

// ---------------------------------------------------------------------------
// Keychain

void kc_put(const std::string& account, const std::string& value)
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

std::string kc_get(const std::string& account)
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

void save_session_locked(State& s)
{
  json j = {{"access_token", s.access}, {"refresh_token", s.refresh}, {"expires_at", s.expires_at},
            {"username", s.username}};
  kc_put("session", s.access.empty() ? "" : j.dump());
}

// ---------------------------------------------------------------------------
// Helpers

double now_s() { return double(std::time(nullptr)); }

std::string url_encode(const std::string& in)
{
  static const char* hex = "0123456789ABCDEF";
  std::string out;
  for (unsigned char c : in)
  {
    if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~')
      out += char(c);
    else
    {
      out += '%';
      out += hex[c >> 4];
      out += hex[c & 15];
    }
  }
  return out;
}

std::string url_decode(const std::string& in)
{
  std::string out;
  for (size_t i = 0; i < in.size(); ++i)
  {
    if (in[i] == '%' && i + 2 < in.size())
    {
      out += char(std::stoi(in.substr(i + 1, 2), nullptr, 16));
      i += 2;
    }
    else if (in[i] == '+')
      out += ' ';
    else
      out += in[i];
  }
  return out;
}

std::string b64url(const unsigned char* p, size_t n)
{
  NSData* d = [NSData dataWithBytes:p length:n];
  std::string s = [[d base64EncodedStringWithOptions:0] UTF8String];
  for (auto& c : s)
  {
    if (c == '+')
      c = '-';
    else if (c == '/')
      c = '_';
  }
  while (!s.empty() && s.back() == '=')
    s.pop_back();
  return s;
}

std::string random_token(size_t bytes)
{
  std::string buf(bytes, '\0');
  if (SecRandomCopyBytes(kSecRandomDefault, bytes, reinterpret_cast<uint8_t*>(buf.data())) != errSecSuccess)
    arc4random_buf(buf.data(), bytes);
  return b64url(reinterpret_cast<const unsigned char*>(buf.data()), bytes);
}

std::string pkce_challenge(const std::string& verifier)
{
  unsigned char digest[CC_SHA256_DIGEST_LENGTH];
  CC_SHA256(verifier.data(), CC_LONG(verifier.size()), digest);
  return b64url(digest, sizeof digest);
}

// One field of a record: no tabs or newlines.
std::string field(std::string s)
{
  for (auto& c : s)
    if (c == '\t' || c == '\n' || c == '\r')
      c = ' ';
  return s;
}

std::string jstr(const json& j, const char* key)
{
  if (!j.is_object() || !j.contains(key) || j[key].is_null())
    return "";
  const auto& v = j[key];
  if (v.is_string())
    return v.get<std::string>();
  if (v.is_number_integer())
    return std::to_string(v.get<long long>());
  if (v.is_number())
    return std::to_string(v.get<double>());
  if (v.is_boolean())
    return v.get<bool>() ? "true" : "false";
  return "";
}

// A list of strings or of objects with a name/title.
std::string jlist(const json& j, const char* key)
{
  if (!j.is_object() || !j.contains(key) || !j[key].is_array())
    return "";
  std::string out;
  for (const auto& e : j[key])
  {
    std::string v = e.is_string() ? e.get<std::string>() : (jstr(e, "name").empty() ? jstr(e, "title") : jstr(e, "name"));
    if (v.empty())
      continue;
    if (!out.empty())
      out += ", ";
    out += v;
  }
  return out;
}

struct Response
{
  long status = 0;
  std::string body;
  std::string error;
};

Response http(const std::string& method, const std::string& url, const std::string& body = "",
              const std::string& content_type = "", const std::string& bearer = "", double timeout = 30.0)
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

std::string api_message(const Response& r)
{
  if (!r.error.empty())
    return r.error;
  try
  {
    auto j = json::parse(r.body);
    for (const char* k : {"error_description", "message", "error"})
    {
      std::string m = jstr(j, k);
      if (!m.empty())
        return m + " (HTTP " + std::to_string(r.status) + ")";
    }
  }
  catch (...)
  {
  }
  return "HTTP " + std::to_string(r.status);
}

struct Fail : std::runtime_error
{
  using std::runtime_error::runtime_error;
};

// Stores tokens from a token-endpoint response.
void take_tokens(const std::string& body)
{
  auto j = json::parse(body);
  State& s = st();
  std::lock_guard<std::mutex> lock(s.mu);
  s.access = jstr(j, "access_token");
  if (!jstr(j, "refresh_token").empty())
    s.refresh = jstr(j, "refresh_token");
  double expires = j.contains("expires_in") && j["expires_in"].is_number() ? j["expires_in"].get<double>() : 3600;
  s.expires_at = now_s() + expires;
  if (s.access.empty())
    throw Fail("TONE3000 did not return an access token");
  save_session_locked(s);
}

std::string client_id()
{
  State& s = st();
  std::lock_guard<std::mutex> lock(s.mu);
  return s.client_id;
}

void refresh_tokens()
{
  std::string refresh;
  {
    std::lock_guard<std::mutex> lock(st().mu);
    refresh = st().refresh;
  }
  if (refresh.empty())
    throw Fail("Sign in to TONE3000 first");
  auto r = http("POST", kApi + "/oauth/token",
                "grant_type=refresh_token&refresh_token=" + url_encode(refresh) + "&client_id=" + url_encode(client_id()),
                "application/x-www-form-urlencoded");
  if (r.status < 200 || r.status >= 300)
  {
    if (r.status == 400 || r.status == 401)
    {
      std::lock_guard<std::mutex> lock(st().mu);
      st().access.clear();
      st().refresh.clear();
      save_session_locked(st());
      throw Fail("Your TONE3000 session expired: sign in again");
    }
    throw Fail("Could not refresh the TONE3000 session: " + api_message(r));
  }
  take_tokens(r.body);
}

std::string access_token()
{
  bool stale;
  {
    std::lock_guard<std::mutex> lock(st().mu);
    if (st().access.empty())
      throw Fail("Sign in to TONE3000 first");
    stale = st().expires_at - now_s() < 60;
  }
  if (stale)
    refresh_tokens();
  std::lock_guard<std::mutex> lock(st().mu);
  return st().access;
}

// GET with the bearer token, refreshing once on 401.
Response api_get(const std::string& url, double timeout = 30.0)
{
  auto r = http("GET", url, "", "", access_token(), timeout);
  if (r.status == 401)
  {
    refresh_tokens();
    r = http("GET", url, "", "", access_token(), timeout);
  }
  if (r.status < 200 || r.status >= 300)
    throw Fail(api_message(r));
  return r;
}

json api_json(const std::string& path) { return json::parse(api_get(kApi + path).body); }

// The tone's first photo, if it has one.
std::string first_image(const json& t)
{
  if (!t.is_object() || !t.contains("images") || !t["images"].is_array())
    return "";
  for (const auto& e : t["images"])
    if (e.is_string() && e.get<std::string>().rfind("https://", 0) == 0)
      return e.get<std::string>();
  return "";
}

std::string tone_line(const json& t)
{
  std::string creator = t.contains("user") ? jstr(t["user"], "username") : "";
  if (creator.empty() && t.contains("user"))
    creator = jstr(t["user"], "display_name");
  std::string desc = jstr(t, "description");
  if (desc.size() > 400)
    desc = desc.substr(0, 400) + "…";
  std::string out = "T";
  for (const std::string& f :
       {jstr(t, "id"), jstr(t, "title"), creator, jstr(t, "gear"), jstr(t, "format"), jstr(t, "models_count"),
        jstr(t, "downloads_count"), jstr(t, "favorites_count"), jlist(t, "sizes"), jlist(t, "makes"), jstr(t, "url"),
        desc, jstr(t, "license"), first_image(t), jlist(t, "tags")})
    out += "\t" + field(f);
  return out + "\n";
}

std::string model_line(const json& m)
{
  std::string out = "M";
  for (const std::string& f :
       {jstr(m, "id"), jstr(m, "name"), jstr(m, "size"), jstr(m, "architecture_version"), jstr(m, "model_url")})
    out += "\t" + field(f);
  return out + "\n";
}

std::string tone_and_models(long long id)
{
  std::string out = tone_line(api_json("/tones/" + std::to_string(id)));
  auto fetch = [&](const std::string& arch) {
    return api_json("/models?tone_id=" + std::to_string(id) + "&page_size=100" + arch);
  };
  json models = fetch("");
  if (!models.contains("data") || models["data"].empty())
    models = fetch("&architecture=1");
  if (models.contains("data"))
    for (const auto& m : models["data"])
      out += model_line(m);
  return out;
}

void fetch_username()
{
  try
  {
    auto u = api_json("/user");
    std::string name = jstr(u, "username");
    if (name.empty())
      name = jstr(u, "display_name");
    std::lock_guard<std::mutex> lock(st().mu);
    st().username = name;
    save_session_locked(st());
  }
  catch (...)
  {
  }
}

// ---------------------------------------------------------------------------
// OAuth: one-shot loopback listener

struct Callback
{
  std::string code, state, tone_id, error;
  bool canceled = false;
};

std::string query_param(const std::string& query, const std::string& key)
{
  size_t pos = 0;
  while (pos <= query.size())
  {
    size_t amp = query.find('&', pos);
    std::string part = query.substr(pos, amp == std::string::npos ? std::string::npos : amp - pos);
    size_t eq = part.find('=');
    if (eq != std::string::npos && part.substr(0, eq) == key)
      return url_decode(part.substr(eq + 1));
    if (amp == std::string::npos)
      break;
    pos = amp + 1;
  }
  return "";
}

void reply(int fd, int code, const std::string& title, const std::string& text)
{
  std::string html =
    "<!doctype html><meta charset=utf-8><title>NAM Blood</title>"
    "<body style=\"background:#111014;color:#ece8ee;font:16px -apple-system,system-ui;display:grid;place-items:center;height:90vh\">"
    "<div style=\"text-align:center\"><h1 style=\"color:#c8102e;font-weight:700\">" +
    title + "</h1><p>" + text + "</p></div>";
  std::string resp = "HTTP/1.1 " + std::to_string(code) + (code == 200 ? " OK" : " Not Found") +
                     "\r\nContent-Type: text/html; charset=utf-8\r\nConnection: close\r\nContent-Length: " +
                     std::to_string(html.size()) + "\r\n\r\n" + html;
  (void)write(fd, resp.data(), resp.size());
}

Callback wait_for_callback(int listener)
{
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::minutes(10);
  while (std::chrono::steady_clock::now() < deadline)
  {
    if (st().cancel.load())
      throw Fail("Sign-in cancelled");
    pollfd p{listener, POLLIN, 0};
    if (poll(&p, 1, 250) <= 0)
      continue;
    int fd = accept(listener, nullptr, nullptr);
    if (fd < 0)
      continue;
    timeval tv{5, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    char buf[8192];
    ssize_t n = read(fd, buf, sizeof buf - 1);
    std::string req(buf, n > 0 ? size_t(n) : 0);
    // "GET /callback?code=...&state=... HTTP/1.1"
    size_t sp1 = req.find(' ');
    size_t sp2 = sp1 == std::string::npos ? std::string::npos : req.find(' ', sp1 + 1);
    std::string target = sp2 == std::string::npos ? "" : req.substr(sp1 + 1, sp2 - sp1 - 1);
    if (target.rfind("/callback", 0) != 0)
    {
      reply(fd, 404, "Not here", "");
      close(fd);
      continue;
    }
    size_t q = target.find('?');
    std::string query = q == std::string::npos ? "" : target.substr(q + 1);
    Callback cb;
    cb.code = query_param(query, "code");
    cb.state = query_param(query, "state");
    cb.tone_id = query_param(query, "tone_id");
    cb.error = query_param(query, "error");
    cb.canceled = query_param(query, "canceled") == "true";
    if (!cb.error.empty())
      reply(fd, 200, "Sign-in failed", "TONE3000 said: " + cb.error + ". You can close this tab.");
    else if (cb.canceled && cb.tone_id.empty())
      reply(fd, 200, "Cancelled", "No tone picked. You can close this tab and go back to NAM Blood.");
    else
      reply(fd, 200, "All set", "You can close this tab and go back to NAM Blood.");
    close(fd);
    return cb;
  }
  throw Fail("Timed out waiting for the browser");
}

void open_in_browser(const std::string& url)
{
  @autoreleasepool
  {
    NSURL* u = [NSURL URLWithString:@(url.c_str())];
    if (u == nil || ![[NSWorkspace sharedWorkspace] openURL:u])
      throw Fail("Could not open the browser");
  }
}

std::string sign_in(int prompt)
{
  const std::string cid = client_id();
  if (cid.empty())
    throw Fail("Add your TONE3000 publishable key (t3k_pub_…) first");

  int listener = socket(AF_INET, SOCK_STREAM, 0);
  if (listener < 0)
    throw Fail("Could not open a local port for sign-in");
  int yes = 1;
  setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  socklen_t len = sizeof addr;
  if (bind(listener, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0 || listen(listener, 4) != 0 ||
      getsockname(listener, reinterpret_cast<sockaddr*>(&addr), &len) != 0)
  {
    close(listener);
    throw Fail("Could not listen on a local port for sign-in");
  }
  const std::string redirect = "http://127.0.0.1:" + std::to_string(ntohs(addr.sin_port)) + "/callback";
  const std::string verifier = random_token(48);
  const std::string state = random_token(16);

  std::string url = kApi + "/oauth/authorize?client_id=" + url_encode(cid) + "&redirect_uri=" + url_encode(redirect) +
                    "&response_type=code&code_challenge=" + pkce_challenge(verifier) +
                    "&code_challenge_method=S256&state=" + url_encode(state);
  if (prompt == 1)
    url += "&prompt=select_tone";

  Callback cb;
  try
  {
    open_in_browser(url);
    cb = wait_for_callback(listener);
  }
  catch (...)
  {
    close(listener);
    throw;
  }
  close(listener);

  if (!cb.error.empty())
    throw Fail("TONE3000 sign-in failed: " + cb.error);
  if (cb.state != state)
    throw Fail("Sign-in answer did not match this request; try again");
  if (cb.code.empty())
    throw Fail(cb.canceled ? "No tone picked" : "TONE3000 did not send a sign-in code");

  auto r = http("POST", kApi + "/oauth/token",
                "grant_type=authorization_code&code=" + url_encode(cb.code) + "&code_verifier=" + url_encode(verifier) +
                  "&redirect_uri=" + url_encode(redirect) + "&client_id=" + url_encode(cid),
                "application/x-www-form-urlencoded");
  if (r.status < 200 || r.status >= 300)
    throw Fail("Could not finish sign-in: " + api_message(r));
  take_tokens(r.body);
  fetch_username();

  if (prompt == 1 && !cb.tone_id.empty())
    return "S\t" + field(cb.tone_id) + "\n" + tone_and_models(std::stoll(cb.tone_id));
  return "";
}

// ---------------------------------------------------------------------------
// Jobs

// Trimmed, with inner runs of whitespace kept as typed.
std::string trim(const std::string& in)
{
  size_t a = in.find_first_not_of(" \t\r\n"), b = in.find_last_not_of(" \t\r\n");
  return a == std::string::npos ? "" : in.substr(a, b - a + 1);
}

// The request for one page of a library list, as the TONE3000 plugin builds it:
//  - Hot with no text: /tones/trending[?gear=], the public top list.
//  - Hot with text, and New: the catalog search, /tones/search (best match or newest).
//  - Liked, Saved, Mine: the user's own stream, filtered by title text and gear.
std::string list_path(int which, int page, const std::string& query, const std::string& gear,
                      const std::string& tags, const std::string& creator)
{
  static const char* own[] = {"", "", "/tones/favorited", "/tones/downloaded", "/tones/created"};
  if (which < 0 || which > 4)
    throw Fail("unknown list");
  // One creator's tones: the search with its `creators` filter, newest first on "New".
  if (!creator.empty())
  {
    std::string qs = "?page=" + std::to_string(std::max(1, page)) + "&page_size=25&creators=" + url_encode(creator);
    if (!query.empty())
      qs += "&query=" + url_encode(query);
    if (!tags.empty())
      qs += "&tags=" + url_encode(tags);
    if (!gear.empty())
      qs += "&gears=" + url_encode(gear);
    qs += which == T3K_LIST_LATEST ? "&sort=newest" : "&sort=trending";
    return "/tones/search" + qs;
  }
  // A tag (the instrument) needs the search, which can also sort by trending.
  if (which == T3K_LIST_TRENDING && query.empty() && tags.empty())
    return gear.empty() ? "/tones/trending" : "/tones/trending?gear=" + url_encode(gear);
  std::string qs = "?page=" + std::to_string(std::max(1, page)) + "&page_size=25";
  if (!query.empty())
    qs += "&query=" + url_encode(query);
  if (!tags.empty())
    qs += "&tags=" + url_encode(tags);
  if (which >= 2)
    return std::string(own[which]) + qs + (gear.empty() ? "" : "&gear=" + url_encode(gear));
  if (which == T3K_LIST_LATEST)
    qs += "&sort=newest";
  else if (query.empty())
    qs += "&sort=trending";
  if (!gear.empty())
    qs += "&gears=" + url_encode(gear);
  return "/tones/search" + qs;
}

std::string list_tones(int which, int page, const std::string& raw_query, const std::string& gear,
                       const std::string& tags, const std::string& creator)
{
  const std::string query = trim(raw_query);
  const std::string path = list_path(which, page, query, gear, tags, creator);
  bool signed_in;
  {
    std::lock_guard<std::mutex> lock(st().mu);
    signed_in = !st().access.empty() || !st().refresh.empty();
  }
  json j;
  if (path.rfind("/tones/trending", 0) == 0 && !signed_in)
  {
    // Trending is public; everything else needs a session.
    auto r = http("GET", kApi + path);
    if (r.status < 200 || r.status >= 300)
      throw Fail(api_message(r));
    j = json::parse(r.body);
  }
  else if (!signed_in)
    throw Fail(query.empty() ? "Sign in to TONE3000 to see this list." : "Sign in to TONE3000 to search.");
  else
    j = api_json(path);
  std::string out;
  if (j.contains("data"))
    for (const auto& t : j["data"])
      out += tone_line(t);
  if (j.contains("total_pages"))
    out += "P\t" + jstr(j, "page") + "\t" + jstr(j, "total_pages") + "\t" + jstr(j, "total") + "\n";
  return out;
}

std::string safe_name(std::string s)
{
  for (auto& c : s)
    if (c == '/' || c == ':' || c == '\\' || c == '\0' || c == '\n' || c == '\t')
      c = '-';
  while (!s.empty() && (s.front() == '.' || s.front() == ' '))
    s.erase(s.begin());
  if (s.size() > 120)
    s.resize(120);
  return s.empty() ? "untitled" : s;
}

std::string download(const std::string& url, const std::string& folder, const std::string& name)
{
  if (url.rfind("https://", 0) != 0)
    throw Fail("refusing a non-https download URL");
  auto r = api_get(url, 300.0);
  std::string ext = ".nam";
  std::string path_part = url.substr(0, url.find('?'));
  size_t dot = path_part.find_last_of('.');
  size_t slash = path_part.find_last_of('/');
  if (dot != std::string::npos && (slash == std::string::npos || dot > slash))
  {
    std::string e = path_part.substr(dot);
    if (e.size() <= 6)
      ext = e;
  }
  const char* home = getenv("HOME");
  std::filesystem::path dir = std::filesystem::path(home ? home : "/tmp") / "Music" / "NAM Blood" / "TONE3000" / safe_name(folder);
  std::filesystem::create_directories(dir);
  std::string base = safe_name(name);
  if (base.size() >= ext.size() && base.compare(base.size() - ext.size(), ext.size(), ext) == 0)
    base.resize(base.size() - ext.size());
  std::filesystem::path file = dir / (base + ext);
  std::ofstream f(file, std::ios::binary);
  f.write(r.body.data(), std::streamsize(r.body.size()));
  if (!f)
    throw Fail("Could not save " + file.string());
  return "F\t" + file.string() + "\n";
}

template <class F>
int32_t start(F work)
{
  State& s = st();
  if (s.job.load() == T3K_BUSY)
    return -1;
  s.cancel = false;
  s.job = T3K_BUSY;
  // Detached: the job only touches the static state, so quitting mid-request is safe.
  std::thread([work]() {
    std::string out, err;
    bool ok = true;
    try
    {
      out = work();
    }
    catch (const std::exception& e)
    {
      ok = false;
      err = e.what();
    }
    State& s = st();
    {
      std::lock_guard<std::mutex> lock(s.mu);
      s.result = out;
      s.error = err;
    }
    s.job = ok ? T3K_DONE : T3K_FAILED;
  }).detach();
  return 0;
}

uint64_t copy_out(const std::string& v, uint8_t* buf, size_t cap)
{
  if (buf && cap)
    memcpy(buf, v.data(), std::min(cap, v.size()));
  return v.size();
}

std::string str(const uint8_t* p, size_t n) { return std::string(reinterpret_cast<const char*>(p), n); }

} // namespace

extern "C" {

void t3k_init(void)
{
  State& s = st();
  std::lock_guard<std::mutex> lock(s.mu);
  const char* env = getenv("T3K_CLIENT_ID");
  s.client_id = env && *env ? env : kc_get("client_id");
  if (s.client_id.empty())
    s.client_id = T3K_DEFAULT_CLIENT_ID;
  std::string saved = kc_get("session");
  if (!saved.empty())
  {
    try
    {
      auto j = json::parse(saved);
      s.access = jstr(j, "access_token");
      s.refresh = jstr(j, "refresh_token");
      s.username = jstr(j, "username");
      s.expires_at = j.contains("expires_at") && j["expires_at"].is_number() ? j["expires_at"].get<double>() : 0;
    }
    catch (...)
    {
    }
  }
}

void t3k_set_client_id(const uint8_t* key, size_t len)
{
  std::string k = str(key, len);
  while (!k.empty() && isspace((unsigned char)k.back()))
    k.pop_back();
  while (!k.empty() && isspace((unsigned char)k.front()))
    k.erase(k.begin());
  State& s = st();
  std::lock_guard<std::mutex> lock(s.mu);
  s.client_id = k;
  kc_put("client_id", k);
}

uint64_t t3k_client_id(uint8_t* buf, size_t cap)
{
  std::lock_guard<std::mutex> lock(st().mu);
  return copy_out(st().client_id, buf, cap);
}

int32_t t3k_signed_in(void)
{
  std::lock_guard<std::mutex> lock(st().mu);
  return st().access.empty() && st().refresh.empty() ? 0 : 1;
}

uint64_t t3k_username(uint8_t* buf, size_t cap)
{
  std::lock_guard<std::mutex> lock(st().mu);
  return copy_out(st().username, buf, cap);
}

void t3k_sign_out(void)
{
  State& s = st();
  std::lock_guard<std::mutex> lock(s.mu);
  s.access.clear();
  s.refresh.clear();
  s.username.clear();
  s.expires_at = 0;
  kc_put("session", "");
}

int32_t t3k_begin_sign_in(int32_t prompt)
{
  return start([prompt]() { return sign_in(prompt); });
}

// ---------------------------------------------------------------------------
// Tone photos: fetched on a worker thread, cropped to a square thumbnail and kept in memory.
// Downloads are cached on disk under ~/Library/Caches/NAM Blood/images.

namespace images
{
struct Entry
{
  int state = 0; // 0 queued, 1 ready, -1 failed
  std::vector<uint8_t> rgba;
};
std::mutex mu;
std::condition_variable cv;
std::map<std::string, Entry> cache;
std::deque<std::string> queue;
bool started = false;

std::string cache_path(const std::string& url)
{
  unsigned char d[CC_SHA1_DIGEST_LENGTH];
  CC_SHA1(url.data(), CC_LONG(url.size()), d);
  static const char* hex = "0123456789abcdef";
  std::string name;
  for (unsigned char c : d)
  {
    name += hex[c >> 4];
    name += hex[c & 15];
  }
  const char* home = std::getenv("HOME");
  return std::string(home ? home : "/tmp") + "/Library/Caches/NAM Blood/images/" + name;
}

// Center-crops to a square and scales to side x side RGBA.
bool decode(const std::string& bytes, std::vector<uint8_t>& out)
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
    const int side = T3K_IMAGE_SIDE;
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

void work()
{
  for (;;)
  {
    std::string url;
    {
      std::unique_lock<std::mutex> lock(mu);
      cv.wait(lock, [] { return !queue.empty(); });
      url = queue.front();
      queue.pop_front();
    }
    std::vector<uint8_t> rgba;
    bool ok = false;
    try
    {
      const std::string path = cache_path(url);
      std::string bytes;
      std::ifstream in(path, std::ios::binary);
      if (in)
        bytes.assign(std::istreambuf_iterator<char>(in), {});
      if (bytes.empty())
      {
        auto r = http("GET", url, "", "", "", 20.0);
        if (r.status >= 200 && r.status < 300 && !r.body.empty())
        {
          bytes = r.body;
          std::error_code ec;
          std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
          std::ofstream(path, std::ios::binary).write(bytes.data(), std::streamsize(bytes.size()));
        }
      }
      ok = !bytes.empty() && decode(bytes, rgba);
    }
    catch (...)
    {
      ok = false;
    }
    std::lock_guard<std::mutex> lock(mu);
    Entry& e = cache[url];
    e.state = ok ? 1 : -1;
    e.rgba = std::move(rgba);
  }
}
} // namespace images

int64_t t3k_image(const uint8_t* url, size_t url_len, uint8_t* buf, size_t cap)
{
  const std::string u(reinterpret_cast<const char*>(url), url_len);
  if (u.rfind("https://", 0) != 0)
    return -1;
  std::lock_guard<std::mutex> lock(images::mu);
  if (!images::started)
  {
    images::started = true;
    std::thread(images::work).detach();
  }
  auto it = images::cache.find(u);
  if (it == images::cache.end())
  {
    images::cache[u] = images::Entry{};
    images::queue.push_back(u);
    images::cv.notify_one();
    return 0;
  }
  if (it->second.state < 0)
    return -1;
  if (it->second.state == 0)
    return 0;
  const auto& px = it->second.rgba;
  if (cap < px.size())
    return -1;
  std::memcpy(buf, px.data(), px.size());
  return int64_t(px.size());
}

namespace
{
std::string home_path()
{
  const char* home = std::getenv("HOME");
  return home ? home : "/tmp";
}

// The folders the app writes to, by number (see t3k.h).
std::string app_folder(int32_t which)
{
  switch (which)
  {
  case 0: return home_path() + "/Music/NAM Blood/Presets";
  case 1: return home_path() + "/Music/NAM Blood/TONE3000";
  case 2: return home_path() + "/Music/NAM Blood/Imported";
  case 3: return home_path() + "/Library/Caches/NAM Blood/images";
  default: return "";
  }
}
} // namespace

uint64_t t3k_folder(int32_t which, uint8_t* buf, size_t cap)
{
  const std::string p = app_folder(which);
  const size_t n = std::min(p.size(), cap);
  std::memcpy(buf, p.data(), n);
  return p.size();
}

int32_t t3k_reveal_folder(int32_t which)
{
  const std::string p = app_folder(which);
  if (p.empty())
    return -1;
  std::error_code ec;
  std::filesystem::create_directories(p, ec);
  @autoreleasepool
  {
    NSURL* u = [NSURL fileURLWithPath:@(p.c_str()) isDirectory:YES];
    return [[NSWorkspace sharedWorkspace] openURL:u] ? 0 : -1;
  }
}

int64_t t3k_folder_bytes(int32_t which)
{
  const std::string p = app_folder(which);
  std::error_code ec;
  if (p.empty() || !std::filesystem::is_directory(p, ec))
    return 0;
  int64_t total = 0;
  for (auto it = std::filesystem::recursive_directory_iterator(p, ec); !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec))
    if (it->is_regular_file(ec))
      total += int64_t(it->file_size(ec));
  return total;
}

int32_t t3k_clear_photo_cache(void)
{
  const std::string p = app_folder(3);
  std::error_code ec;
  if (!std::filesystem::is_directory(p, ec))
    return 0;
  for (auto it = std::filesystem::directory_iterator(p, ec); !ec && it != std::filesystem::directory_iterator(); it.increment(ec))
    if (it->is_regular_file(ec))
      std::filesystem::remove(it->path(), ec);
  return 0;
}

int64_t t3k_app_icon(uint8_t* buf, size_t cap)
{
  std::string path;
  @autoreleasepool
  {
    NSString* p = [[NSBundle mainBundle] pathForResource:@"NAMBlood-icon" ofType:@"png"];
    if (p != nil)
      path = p.UTF8String;
  }
  if (path.empty())
    path = "icon/NAM-Blood-icon.png"; // running from the source tree
  std::ifstream in(path, std::ios::binary);
  if (!in)
    return -1;
  const std::string bytes((std::istreambuf_iterator<char>(in)), {});
  std::vector<uint8_t> rgba;
  if (!images::decode(bytes, rgba) || cap < rgba.size())
    return -1;
  std::memcpy(buf, rgba.data(), rgba.size());
  return int64_t(rgba.size());
}

int32_t t3k_begin_list(int32_t list, int32_t page)
{
  return start([list, page]() { return list_tones(list, page, "", "", "", ""); });
}

int32_t t3k_begin_search(int32_t list, int32_t page, const uint8_t* query, size_t query_len, const uint8_t* gear,
                         size_t gear_len, const uint8_t* tags, size_t tags_len, const uint8_t* creator,
                         size_t creator_len)
{
  std::string q = str(query, query_len), g = str(gear, gear_len), t = str(tags, tags_len),
              c = trim(str(creator, creator_len));
  return start([list, page, q, g, t, c]() { return list_tones(list, page, q, g, t, c); });
}

int32_t t3k_begin_tone(int64_t tone_id)
{
  return start([tone_id]() { return tone_and_models(tone_id); });
}

int32_t t3k_begin_download(const uint8_t* url, size_t url_len, const uint8_t* folder, size_t folder_len,
                           const uint8_t* name, size_t name_len)
{
  std::string u = str(url, url_len), f = str(folder, folder_len), n = str(name, name_len);
  return start([u, f, n]() { return download(u, f, n); });
}

void t3k_cancel(void) { st().cancel = true; }

int32_t t3k_poll(void) { return st().job.load(); }

int32_t t3k_wait(int32_t timeout_ms)
{
  const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (st().job.load() == T3K_BUSY && std::chrono::steady_clock::now() < until)
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  return st().job.load();
}

uint64_t t3k_result(uint8_t* buf, size_t cap)
{
  std::lock_guard<std::mutex> lock(st().mu);
  return copy_out(st().result, buf, cap);
}

uint64_t t3k_error(uint8_t* buf, size_t cap)
{
  std::lock_guard<std::mutex> lock(st().mu);
  return copy_out(st().error, buf, cap);
}

int32_t t3k_open_url(const uint8_t* url, size_t len)
{
  std::string u = str(url, len);
  if (u.rfind("https://", 0) != 0)
    return -1;
  try
  {
    open_in_browser(u);
    return 0;
  }
  catch (...)
  {
    return -1;
  }
}

} // extern "C"
