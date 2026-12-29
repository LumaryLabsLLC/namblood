// t3k_plat.h: what the TONE3000 client (t3k.cpp) needs from the operating system. One file
// per platform implements it: t3k_plat_mac.mm, t3k_plat_linux.cpp, t3k_plat_win.cpp.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace t3k_plat
{
// The signed-in session, kept in the system's password store (Keychain, Secret Service,
// Credential Manager). An empty value removes it.
void secret_put(const std::string& account, const std::string& value);
std::string secret_get(const std::string& account);

struct Response
{
  long status = 0;
  std::string body;
  std::string error;
};

// One HTTPS request; follows redirects.
Response http(const std::string& method, const std::string& url, const std::string& body,
              const std::string& content_type, const std::string& bearer, double timeout_s);

// Cryptographically random bytes.
void random_bytes(void* out, size_t n);

// Opens an https URL in the browser, or a folder in the file manager.
bool open_url(const std::string& url);
bool open_folder(const std::string& path);

// Decodes a JPEG or PNG and draws it center-cropped to side x side premultiplied RGBA.
bool decode_square(const std::string& bytes, int side, std::vector<uint8_t>& rgba);

// The app icon PNG that ships with the app, or "".
std::string app_icon_path();

// Whether `der_sig` (an ECDSA P-256 signature, DER) signs the SHA-256 `digest` under the public
// key `spki` (a DER SubjectPublicKeyInfo). For the updater.
bool verify_p256(const unsigned char digest[32], const std::string& der_sig, const unsigned char* spki, size_t spki_len);
} // namespace t3k_plat
