// t3k_plat_win.cpp: the TONE3000 client's Windows side. WinHTTP for HTTPS, Credential Manager
// for the session, ShellExecute for the browser and Explorer, WIC for photos.

#include "t3k_plat.h"

#include <windows.h>
#include <bcrypt.h>
#include <shellapi.h>
#include <wincodec.h>
#include <wincred.h>
#include <winhttp.h>

#include <algorithm>
#include <cstring>
#include <filesystem>

namespace
{
std::wstring wide(const std::string& s)
{
  if (s.empty())
    return std::wstring();
  const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
  std::wstring w(size_t(n), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), w.data(), n);
  return w;
}

std::string narrow(const std::wstring& w)
{
  if (w.empty())
    return std::string();
  const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), nullptr, 0, nullptr, nullptr);
  std::string s(size_t(n), '\0');
  WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), s.data(), n, nullptr, nullptr);
  return s;
}

std::wstring target(const std::string& account) { return L"org.namblood.tone3000/" + wide(account); }

std::string last_error_text(DWORD code)
{
  wchar_t* msg = nullptr;
  FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_FROM_HMODULE |
                   FORMAT_MESSAGE_IGNORE_INSERTS,
                 GetModuleHandleW(L"winhttp.dll"), code, 0, reinterpret_cast<wchar_t*>(&msg), 0, nullptr);
  std::string out = msg != nullptr ? narrow(msg) : "network error " + std::to_string(code);
  if (msg != nullptr)
    LocalFree(msg);
  while (!out.empty() && (out.back() == '\n' || out.back() == '\r' || out.back() == ' '))
    out.pop_back();
  return out;
}

struct Handle
{
  HINTERNET h = nullptr;
  ~Handle()
  {
    if (h != nullptr)
      WinHttpCloseHandle(h);
  }
};
} // namespace

namespace t3k_plat
{
void secret_put(const std::string& account, const std::string& value)
{
  const std::wstring t = target(account);
  if (value.empty())
  {
    CredDeleteW(t.c_str(), CRED_TYPE_GENERIC, 0);
    return;
  }
  CREDENTIALW c{};
  c.Type = CRED_TYPE_GENERIC;
  c.TargetName = const_cast<wchar_t*>(t.c_str());
  c.CredentialBlobSize = DWORD(value.size());
  c.CredentialBlob = reinterpret_cast<LPBYTE>(const_cast<char*>(value.data()));
  c.Persist = CRED_PERSIST_LOCAL_MACHINE;
  c.UserName = const_cast<wchar_t*>(L"NAM Blood");
  CredWriteW(&c, 0);
}

std::string secret_get(const std::string& account)
{
  PCREDENTIALW c = nullptr;
  if (!CredReadW(target(account).c_str(), CRED_TYPE_GENERIC, 0, &c) || c == nullptr)
    return "";
  std::string out(reinterpret_cast<const char*>(c->CredentialBlob), c->CredentialBlobSize);
  CredFree(c);
  return out;
}

Response http(const std::string& method, const std::string& url, const std::string& body,
              const std::string& content_type, const std::string& bearer, double timeout)
{
  Response r;
  const std::wstring wurl = wide(url);
  URL_COMPONENTSW parts{};
  parts.dwStructSize = sizeof parts;
  wchar_t host[256] = {}, path[4096] = {};
  parts.lpszHostName = host;
  parts.dwHostNameLength = DWORD(std::size(host));
  parts.lpszUrlPath = path;
  parts.dwUrlPathLength = DWORD(std::size(path));
  wchar_t extra[4096] = {};
  parts.lpszExtraInfo = extra;
  parts.dwExtraInfoLength = DWORD(std::size(extra));
  if (!WinHttpCrackUrl(wurl.c_str(), 0, 0, &parts))
  {
    r.error = "bad URL";
    return r;
  }
  Handle session{WinHttpOpen(L"NAM-Blood/0.1", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                             WINHTTP_NO_PROXY_BYPASS, 0)};
  if (session.h == nullptr)
  {
    r.error = last_error_text(GetLastError());
    return r;
  }
  const int ms = int(timeout * 1000);
  WinHttpSetTimeouts(session.h, ms, ms, ms, ms);
  DWORD protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 | WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3;
  WinHttpSetOption(session.h, WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols, sizeof protocols);
  DWORD decompress = WINHTTP_DECOMPRESSION_FLAG_ALL;
  WinHttpSetOption(session.h, WINHTTP_OPTION_DECOMPRESSION, &decompress, sizeof decompress);
  Handle conn{WinHttpConnect(session.h, host, parts.nPort, 0)};
  const std::wstring object = std::wstring(path) + extra;
  const bool https = parts.nScheme == INTERNET_SCHEME_HTTPS;
  Handle req{conn.h ? WinHttpOpenRequest(conn.h, wide(method).c_str(), object.c_str(), nullptr, WINHTTP_NO_REFERER,
                                         WINHTTP_DEFAULT_ACCEPT_TYPES, https ? WINHTTP_FLAG_SECURE : 0)
                    : nullptr};
  if (req.h == nullptr)
  {
    r.error = last_error_text(GetLastError());
    return r;
  }
  std::wstring headers = L"Accept: application/json\r\n";
  if (!bearer.empty())
    headers += L"Authorization: Bearer " + wide(bearer) + L"\r\n";
  if (!content_type.empty())
    headers += L"Content-Type: " + wide(content_type) + L"\r\n";
  if (!WinHttpSendRequest(req.h, headers.c_str(), DWORD(-1L), body.empty() ? WINHTTP_NO_REQUEST_DATA : const_cast<char*>(body.data()),
                          DWORD(body.size()), DWORD(body.size()), 0) ||
      !WinHttpReceiveResponse(req.h, nullptr))
  {
    r.error = last_error_text(GetLastError());
    return r;
  }
  DWORD status = 0, size = sizeof status;
  WinHttpQueryHeaders(req.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status,
                      &size, WINHTTP_NO_HEADER_INDEX);
  r.status = long(status);
  for (;;)
  {
    DWORD avail = 0;
    if (!WinHttpQueryDataAvailable(req.h, &avail))
    {
      r.error = last_error_text(GetLastError());
      break;
    }
    if (avail == 0)
      break;
    const size_t at = r.body.size();
    r.body.resize(at + avail);
    DWORD got = 0;
    if (!WinHttpReadData(req.h, r.body.data() + at, avail, &got))
    {
      r.body.resize(at);
      r.error = last_error_text(GetLastError());
      break;
    }
    r.body.resize(at + got);
  }
  return r;
}

void random_bytes(void* out, size_t n)
{
  BCryptGenRandom(nullptr, static_cast<PUCHAR>(out), ULONG(n), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
}

bool open_url(const std::string& url)
{
  if (url.rfind("https://", 0) != 0)
    return false;
  return reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", wide(url).c_str(), nullptr, nullptr, SW_SHOWNORMAL)) > 32;
}

bool open_folder(const std::string& path)
{
  std::wstring p = wide(path);
  std::replace(p.begin(), p.end(), L'/', L'\\');
  return reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"explore", p.c_str(), nullptr, nullptr, SW_SHOWNORMAL)) > 32;
}

bool decode_square(const std::string& bytes, int side, std::vector<uint8_t>& out)
{
  // COM on this (worker) thread, once.
  static thread_local const bool com = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
  (void)com;
  IWICImagingFactory* wic = nullptr;
  if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))))
    return false;
  bool ok = false;
  IWICStream* stream = nullptr;
  IWICBitmapDecoder* dec = nullptr;
  IWICBitmapFrameDecode* frame = nullptr;
  IWICBitmapClipper* clip = nullptr;
  IWICBitmapScaler* scaler = nullptr;
  IWICFormatConverter* conv = nullptr;
  UINT w = 0, h = 0;
  if (SUCCEEDED(wic->CreateStream(&stream)) &&
      SUCCEEDED(stream->InitializeFromMemory(reinterpret_cast<BYTE*>(const_cast<char*>(bytes.data())), DWORD(bytes.size()))) &&
      SUCCEEDED(wic->CreateDecoderFromStream(stream, nullptr, WICDecodeMetadataCacheOnDemand, &dec)) &&
      SUCCEEDED(dec->GetFrame(0, &frame)) && SUCCEEDED(frame->GetSize(&w, &h)) && w > 0 && h > 0)
  {
    const UINT crop = std::min(w, h);
    const WICRect rc{INT((w - crop) / 2), INT((h - crop) / 2), INT(crop), INT(crop)};
    if (SUCCEEDED(wic->CreateBitmapClipper(&clip)) && SUCCEEDED(clip->Initialize(frame, &rc)) &&
        SUCCEEDED(wic->CreateBitmapScaler(&scaler)) &&
        SUCCEEDED(scaler->Initialize(clip, UINT(side), UINT(side), WICBitmapInterpolationModeHighQualityCubic)) &&
        SUCCEEDED(wic->CreateFormatConverter(&conv)) &&
        SUCCEEDED(conv->Initialize(scaler, GUID_WICPixelFormat32bppPRGBA, WICBitmapDitherTypeNone, nullptr, 0.0,
                                   WICBitmapPaletteTypeCustom)))
    {
      out.assign(size_t(side) * side * 4, 0);
      ok = SUCCEEDED(conv->CopyPixels(nullptr, UINT(side) * 4, UINT(out.size()), out.data()));
    }
  }
  for (IUnknown* u : std::initializer_list<IUnknown*>{conv, scaler, clip, frame, dec, stream, wic})
    if (u != nullptr)
      u->Release();
  return ok;
}

std::string app_icon_path()
{
  wchar_t exe[MAX_PATH] = {};
  if (GetModuleFileNameW(nullptr, exe, MAX_PATH) == 0)
    return "";
  const std::filesystem::path p = std::filesystem::path(exe).parent_path() / "NAMBlood-icon.png";
  std::error_code ec;
  return std::filesystem::exists(p, ec) ? narrow(p.wstring()) : "";
}

bool verify_p256(const unsigned char digest[32], const std::string& der_sig, const unsigned char* spki, size_t spki_len)
{
  if (spki_len < 65 || spki[spki_len - 65] != 0x04)
    return false;
  // CNG wants the signature as r || s, 32 bytes each; OpenSSL writes DER: 30 len 02 len r 02 len s.
  const auto* p = reinterpret_cast<const unsigned char*>(der_sig.data());
  const size_t n = der_sig.size();
  unsigned char rs[64] = {};
  size_t i = 0;
  if (n < 8 || p[i++] != 0x30)
    return false;
  if (p[i] & 0x80)
    i += 1 + (p[i] & 0x7f);
  else
    ++i;
  for (int part = 0; part < 2; ++part)
  {
    if (i + 2 > n || p[i++] != 0x02)
      return false;
    size_t len = p[i++];
    if (i + len > n)
      return false;
    const unsigned char* v = p + i;
    i += len;
    while (len > 0 && *v == 0)
    {
      ++v;
      --len;
    }
    if (len > 32)
      return false;
    memcpy(rs + part * 32 + (32 - len), v, len);
  }
  // BCRYPT_ECCKEY_BLOB, then X and Y.
  unsigned char blob[sizeof(BCRYPT_ECCKEY_BLOB) + 64];
  auto* hdr = reinterpret_cast<BCRYPT_ECCKEY_BLOB*>(blob);
  hdr->dwMagic = BCRYPT_ECDSA_PUBLIC_P256_MAGIC;
  hdr->cbKey = 32;
  memcpy(blob + sizeof(BCRYPT_ECCKEY_BLOB), spki + spki_len - 64, 64);
  BCRYPT_ALG_HANDLE alg = nullptr;
  BCRYPT_KEY_HANDLE key = nullptr;
  bool ok = false;
  if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_ECDSA_P256_ALGORITHM, nullptr, 0) == 0 &&
      BCryptImportKeyPair(alg, nullptr, BCRYPT_ECCPUBLIC_BLOB, &key, blob, sizeof(blob), 0) == 0)
    ok = BCryptVerifySignature(key, nullptr, const_cast<PUCHAR>(digest), 32, rs, 64, 0) == 0;
  if (key)
    BCryptDestroyKey(key);
  if (alg)
    BCryptCloseAlgorithmProvider(alg, 0);
  return ok;
}
} // namespace t3k_plat
