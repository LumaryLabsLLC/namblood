// t3k_plat_linux.cpp: the TONE3000 client's Linux side. HTTPS with libcurl, the session in the
// Secret Service (GNOME Keyring, KWallet) through libsecret, or a private file when no keyring
// runs, xdg-open for the browser, libjpeg and libpng for photos, and OpenSSL for the updater's
// signature check.

#include "t3k_plat.h"
#include "namb_paths.h"

#include <curl/curl.h>
#include <libsecret/secret.h>
#include <openssl/evp.h>
#include <openssl/x509.h>
#include <png.h>

#include <csetjmp>
#include <cstdio>
#include <jpeglib.h>

#include <fcntl.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <mutex>

namespace
{
const SecretSchema* schema()
{
  static const SecretSchema s = {"org.namblood.tone3000",
                                 SECRET_SCHEMA_NONE,
                                 {{"account", SECRET_SCHEMA_ATTRIBUTE_STRING}, {nullptr, SECRET_SCHEMA_ATTRIBUTE_STRING}},
                                 0, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};
  return &s;
}

// Without a keyring (a bare window manager, a server), the session goes in a file only this
// user can read.
std::string fallback_file(const std::string& account) { return namb_paths::config() + "/tone3000-" + account; }

size_t on_body(char* p, size_t size, size_t n, void* user)
{
  static_cast<std::string*>(user)->append(p, size * n);
  return size * n;
}

// Runs a program with arguments, without a shell, and does not wait for it.
bool spawn(const char* prog, const std::string& arg)
{
  const pid_t pid = fork();
  if (pid < 0)
    return false;
  if (pid == 0)
  {
    // A grandchild runs the program, so nothing is left to reap.
    if (fork() == 0)
    {
      const int devnull = open("/dev/null", O_RDWR);
      if (devnull >= 0)
      {
        dup2(devnull, 0);
        dup2(devnull, 1);
        dup2(devnull, 2);
      }
      execlp(prog, prog, arg.c_str(), static_cast<char*>(nullptr));
      _exit(127);
    }
    _exit(0);
  }
  int status = 0;
  waitpid(pid, &status, 0);
  return true;
}

// Decodes to RGBA (straight alpha), any size.
struct Pixels
{
  int w = 0, h = 0;
  std::vector<uint8_t> rgba;
};

struct JpegErr
{
  jpeg_error_mgr mgr;
  std::jmp_buf jump;
};

bool decode_jpeg(const std::string& bytes, Pixels& out)
{
  jpeg_decompress_struct info{};
  JpegErr err{};
  info.err = jpeg_std_error(&err.mgr);
  err.mgr.error_exit = [](j_common_ptr c) { std::longjmp(reinterpret_cast<JpegErr*>(c->err)->jump, 1); };
  err.mgr.output_message = [](j_common_ptr) {};
  if (setjmp(err.jump))
  {
    jpeg_destroy_decompress(&info);
    return false;
  }
  jpeg_create_decompress(&info);
  jpeg_mem_src(&info, reinterpret_cast<const unsigned char*>(bytes.data()), static_cast<unsigned long>(bytes.size()));
  if (jpeg_read_header(&info, TRUE) != JPEG_HEADER_OK)
  {
    jpeg_destroy_decompress(&info);
    return false;
  }
  info.out_color_space = JCS_EXT_RGBA;
  // Big photos are scaled down while decoding; thumbnails are small.
  info.scale_num = 1;
  info.scale_denom = 1;
  while (info.scale_denom < 8 && std::min(info.image_width, info.image_height) / (info.scale_denom * 2) >= 512)
    info.scale_denom *= 2;
  jpeg_start_decompress(&info);
  out.w = int(info.output_width);
  out.h = int(info.output_height);
  out.rgba.assign(size_t(out.w) * out.h * 4, 0);
  while (info.output_scanline < info.output_height)
  {
    unsigned char* row = &out.rgba[size_t(info.output_scanline) * out.w * 4];
    jpeg_read_scanlines(&info, &row, 1);
  }
  jpeg_finish_decompress(&info);
  jpeg_destroy_decompress(&info);
  return out.w > 0 && out.h > 0;
}

bool decode_png(const std::string& bytes, Pixels& out)
{
  png_image img{};
  img.version = PNG_IMAGE_VERSION;
  if (!png_image_begin_read_from_memory(&img, bytes.data(), bytes.size()))
    return false;
  img.format = PNG_FORMAT_RGBA;
  out.w = int(img.width);
  out.h = int(img.height);
  out.rgba.assign(PNG_IMAGE_SIZE(img), 0);
  if (!png_image_finish_read(&img, nullptr, out.rgba.data(), 0, nullptr))
  {
    png_image_free(&img);
    return false;
  }
  return out.w > 0 && out.h > 0;
}
} // namespace

namespace t3k_plat
{
void secret_put(const std::string& account, const std::string& value)
{
  GError* err = nullptr;
  bool stored = false;
  if (value.empty())
    secret_password_clear_sync(schema(), nullptr, &err, "account", account.c_str(), nullptr);
  else
    stored = secret_password_store_sync(schema(), SECRET_COLLECTION_DEFAULT, ("NAM Blood: TONE3000 " + account).c_str(),
                                        value.c_str(), nullptr, &err, "account", account.c_str(), nullptr);
  if (err != nullptr)
    g_error_free(err);
  std::error_code ec;
  const std::string f = fallback_file(account);
  if (value.empty() || stored)
  {
    std::filesystem::remove(f, ec);
    return;
  }
  std::filesystem::create_directories(namb_paths::config(), ec);
  const int fd = open(f.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
  if (fd < 0)
    return;
  fchmod(fd, 0600);
  (void)write(fd, value.data(), value.size());
  close(fd);
}

std::string secret_get(const std::string& account)
{
  GError* err = nullptr;
  gchar* v = secret_password_lookup_sync(schema(), nullptr, &err, "account", account.c_str(), nullptr);
  if (err != nullptr)
    g_error_free(err);
  if (v != nullptr)
  {
    std::string out(v);
    secret_password_free(v);
    return out;
  }
  std::ifstream in(fallback_file(account), std::ios::binary);
  return in ? std::string((std::istreambuf_iterator<char>(in)), {}) : std::string();
}

Response http(const std::string& method, const std::string& url, const std::string& body,
              const std::string& content_type, const std::string& bearer, double timeout)
{
  static std::once_flag once;
  std::call_once(once, [] { curl_global_init(CURL_GLOBAL_DEFAULT); });
  Response r;
  CURL* c = curl_easy_init();
  if (c == nullptr)
  {
    r.error = "Could not start a network request";
    return r;
  }
  curl_slist* headers = nullptr;
  headers = curl_slist_append(headers, "Accept: application/json");
  if (!bearer.empty())
    headers = curl_slist_append(headers, ("Authorization: Bearer " + bearer).c_str());
  if (!content_type.empty())
    headers = curl_slist_append(headers, ("Content-Type: " + content_type).c_str());
  curl_easy_setopt(c, CURLOPT_URL, url.c_str());
  curl_easy_setopt(c, CURLOPT_HTTPHEADER, headers);
  curl_easy_setopt(c, CURLOPT_USERAGENT, "NAM-Blood/0.1");
  curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
  curl_easy_setopt(c, CURLOPT_PROTOCOLS_STR, "https,http");
  curl_easy_setopt(c, CURLOPT_TIMEOUT_MS, long(timeout * 1000));
  curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, "");
  curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, on_body);
  curl_easy_setopt(c, CURLOPT_WRITEDATA, &r.body);
  if (method == "POST")
  {
    curl_easy_setopt(c, CURLOPT_POST, 1L);
    curl_easy_setopt(c, CURLOPT_POSTFIELDS, body.c_str());
    curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE, long(body.size()));
  }
  else if (method != "GET")
    curl_easy_setopt(c, CURLOPT_CUSTOMREQUEST, method.c_str());
  const CURLcode rc = curl_easy_perform(c);
  if (rc != CURLE_OK)
    r.error = curl_easy_strerror(rc);
  curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &r.status);
  curl_slist_free_all(headers);
  curl_easy_cleanup(c);
  return r;
}

void random_bytes(void* out, size_t n)
{
  auto* p = static_cast<unsigned char*>(out);
  while (n > 0)
  {
    const ssize_t got = getrandom(p, n, 0);
    if (got <= 0)
      continue;
    p += got;
    n -= size_t(got);
  }
}

bool open_url(const std::string& url) { return url.rfind("https://", 0) == 0 && spawn("xdg-open", url); }

bool open_folder(const std::string& path) { return spawn("xdg-open", path); }

bool decode_square(const std::string& bytes, int side, std::vector<uint8_t>& out)
{
  Pixels img;
  const bool png = bytes.size() > 8 && std::memcmp(bytes.data(), "\x89PNG", 4) == 0;
  if (!(png ? decode_png(bytes, img) : decode_jpeg(bytes, img)))
    return false;
  const int w = img.w, h = img.h;
  // Center crop to a square, then an area average down to side x side, premultiplied.
  const double crop = std::min(w, h);
  const double x0 = (w - crop) / 2, y0 = (h - crop) / 2, step = crop / side;
  out.assign(size_t(side) * side * 4, 0);
  for (int y = 0; y < side; ++y)
    for (int x = 0; x < side; ++x)
    {
      const int sx0 = std::min(w - 1, int(x0 + x * step)), sy0 = std::min(h - 1, int(y0 + y * step));
      const int sx1 = std::max(sx0 + 1, std::min(w, int(std::ceil(x0 + (x + 1) * step))));
      const int sy1 = std::max(sy0 + 1, std::min(h, int(std::ceil(y0 + (y + 1) * step))));
      double r = 0, g = 0, b = 0, a = 0;
      int n = 0;
      for (int yy = sy0; yy < sy1; ++yy)
        for (int xx = sx0; xx < sx1; ++xx)
        {
          const uint8_t* s = &img.rgba[(size_t(yy) * w + xx) * 4];
          const double sa = s[3] / 255.0;
          r += s[0] * sa;
          g += s[1] * sa;
          b += s[2] * sa;
          a += sa;
          ++n;
        }
      uint8_t* d = &out[(size_t(y) * side + x) * 4];
      d[0] = uint8_t(std::lround(r / n));
      d[1] = uint8_t(std::lround(g / n));
      d[2] = uint8_t(std::lround(b / n));
      d[3] = uint8_t(std::lround(a / n * 255.0));
    }
  return true;
}

std::string app_icon_path()
{
  // Beside the binary (the portable folder), or in ../share/nam-blood when installed.
  std::error_code ec;
  const auto exe = std::filesystem::read_symlink("/proc/self/exe", ec);
  if (ec)
    return "";
  for (const auto& p : {exe.parent_path() / "NAMBlood-icon.png", exe.parent_path().parent_path() / "share" / "nam-blood" / "NAMBlood-icon.png"})
    if (std::filesystem::exists(p, ec))
      return p.string();
  return "";
}

bool verify_p256(const unsigned char digest[32], const std::string& der_sig, const unsigned char* spki, size_t spki_len)
{
  const unsigned char* p = spki;
  EVP_PKEY* key = d2i_PUBKEY(nullptr, &p, long(spki_len));
  if (key == nullptr)
    return false;
  bool ok = false;
  if (EVP_PKEY_CTX* ctx = EVP_PKEY_CTX_new(key, nullptr))
  {
    ok = EVP_PKEY_verify_init(ctx) == 1 &&
         EVP_PKEY_verify(ctx, reinterpret_cast<const unsigned char*>(der_sig.data()), der_sig.size(), digest, 32) == 1;
    EVP_PKEY_CTX_free(ctx);
  }
  EVP_PKEY_free(key);
  return ok;
}
} // namespace t3k_plat
