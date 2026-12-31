// namb_update.cpp: finds a newer NAM Blood on GitHub and installs it.
//
// The check reads the latest release from GitHub's API (at most once a day when it runs by
// itself). Installing downloads the release's SHA256SUMS.txt and SHA256SUMS.txt.sig, checks the
// signature against the publisher's key in namb_update_key.h, downloads this system's package and
// checks its checksum against the signed list. Only then is the package unpacked beside the
// running app; on macOS the unpacked app must also carry Apple's signature for the publisher's
// team. When the app quits, a small helper waits for it to exit, puts the new files in place and
// starts the new version.
//
// For tests, NAMB_UPDATE_URL replaces the GitHub address; file:// addresses are read from disk.
// The signature and checksums are checked either way.

#include "namb.h"
#include "namb_paths.h"
#include "namb_sha256.h"
#include "namb_update_key.h"
#include "t3k_plat.h"

#include "json.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
  #include <windows.h>
#else
  #include <sys/wait.h>
  #include <unistd.h>
  #if defined(__APPLE__)
    #include <climits>
    #include <mach-o/dyld.h>
  #endif
#endif

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace
{
const char* kLatest = "https://api.github.com/repos/LumaryLabsLLC/namblood/releases/latest";
const char* kReleases = "https://github.com/LumaryLabsLLC/namblood/releases";

#if defined(__APPLE__)
const char* kPackage = "macOS.dmg";
// Apple's signature, issued to the publisher's developer team.
const char* kRequirement = "=anchor apple generic and certificate leaf[subject.OU] = \"WYY7PK57DM\"";
#elif defined(_WIN32)
const char* kPackage = "Windows-x64.zip";
#elif defined(__aarch64__)
const char* kSystem = "Linux-arm64";
const char* kPackage = "Linux-arm64.tar.gz";
#else
const char* kSystem = "Linux-x64";
const char* kPackage = "Linux-x64.tar.gz";
#endif

enum
{
  UP_IDLE = 0,
  UP_CHECKING = 1,
  UP_CURRENT = 2,
  UP_AVAILABLE = 3,
  UP_DOWNLOADING = 4,
  UP_READY = 5,
  UP_FAILED = 6,
};

struct Release
{
  std::string version, page, package, package_url, sums_url, sig_url;
  long long package_size = 0;
};

struct Updater
{
  std::mutex mu;
  std::atomic<int> state{UP_IDLE};
  std::string current;
  Release rel;
  bool can_install = false;
  std::string error;
  // Filled by a finished install: the unpacked update, where it goes, and the work folder.
  fs::path staged, target, work;
};

// Never destroyed: a check may still be running while the process exits.
Updater& up()
{
  static Updater& u = *new Updater;
  return u;
}

// ---------------------------------------------------------------------------
// Preferences: whether to check by itself, and when it last did.

fs::path prefs_path() { return namb_paths::to_path(namb_paths::config()) / "updates.json"; }

json read_prefs()
{
  try
  {
    std::ifstream f(prefs_path());
    if (f)
    {
      json j = json::parse(f);
      if (j.is_object())
        return j;
    }
  }
  catch (...)
  {
  }
  return json::object();
}

void write_prefs(const json& j)
{
  std::error_code ec;
  fs::create_directories(prefs_path().parent_path(), ec);
  std::ofstream f(prefs_path(), std::ios::trunc);
  f << j.dump(2) << "\n";
}

bool auto_on()
{
  const json j = read_prefs();
  return !j.contains("auto") || !j["auto"].is_boolean() || j["auto"].get<bool>();
}

// ---------------------------------------------------------------------------

// 0.10.2 > 0.9.9; anything after the numbers (-beta) is ignored.
std::vector<long> numbers(const std::string& v)
{
  std::vector<long> out;
  long n = 0;
  bool any = false;
  for (char c : v)
  {
    if (c >= '0' && c <= '9')
    {
      n = n * 10 + (c - '0');
      any = true;
    }
    else if (c == '.')
    {
      out.push_back(n);
      n = 0;
      any = false;
    }
    else
      break;
  }
  if (any)
    out.push_back(n);
  return out;
}

bool newer(const std::string& a, const std::string& b)
{
  std::vector<long> x = numbers(a), y = numbers(b);
  x.resize(std::max(x.size(), y.size()));
  y.resize(x.size());
  return x > y;
}

std::string feed_url()
{
  const char* e = std::getenv("NAMB_UPDATE_URL");
  return e && *e ? e : kLatest;
}

std::string fetch(const std::string& url, double timeout)
{
  if (url.rfind("file://", 0) == 0)
  {
    std::ifstream f(namb_paths::to_path(url.substr(7)), std::ios::binary);
    if (!f)
      throw std::runtime_error("Could not read " + url);
    return std::string((std::istreambuf_iterator<char>(f)), {});
  }
  const t3k_plat::Response r = t3k_plat::http("GET", url, "", "", "", timeout);
  if (!r.error.empty())
    throw std::runtime_error(r.error);
  if (r.status != 200)
    throw std::runtime_error("GitHub answered " + std::to_string(r.status) + ".");
  return r.body;
}

std::string hex(const std::array<unsigned char, 32>& d)
{
  static const char* digits = "0123456789abcdef";
  std::string s;
  for (unsigned char c : d)
  {
    s += digits[c >> 4];
    s += digits[c & 15];
  }
  return s;
}

void write_file(const fs::path& p, const std::string& bytes)
{
  std::ofstream f(p, std::ios::binary | std::ios::trunc);
  f.write(bytes.data(), std::streamsize(bytes.size()));
  if (!f)
    throw std::runtime_error("Could not save the update in " + namb_paths::to_utf8(p.parent_path()) + ".");
}

// ---------------------------------------------------------------------------
// Where this copy of the app lives, if it can replace itself there; empty if not (running from
// the disk image, from a build folder, or from a folder you can't write to).

fs::path install_target()
{
  std::error_code ec;
#if defined(__APPLE__)
  char buf[PATH_MAX];
  uint32_t n = sizeof(buf);
  if (_NSGetExecutablePath(buf, &n) != 0)
    return {};
  const fs::path exe = fs::weakly_canonical(fs::path(buf), ec); // .../NAM Blood.app/Contents/MacOS/namblood
  const fs::path app = exe.parent_path().parent_path().parent_path();
  if (app.extension() != ".app" || namb_paths::to_utf8(app).find("/AppTranslocation/") != std::string::npos)
    return {};
  if (access(app.c_str(), W_OK) != 0 || access(app.parent_path().c_str(), W_OK) != 0)
    return {};
  return app;
#elif defined(_WIN32)
  wchar_t exe[MAX_PATH] = {};
  if (GetModuleFileNameW(nullptr, exe, MAX_PATH) == 0)
    return {};
  const fs::path dir = fs::path(exe).parent_path();
  if (!fs::is_directory(dir / "drums", ec))
    return {};
  const fs::path probe = dir / ".namb-write-test";
  HANDLE h = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_FLAG_DELETE_ON_CLOSE, nullptr);
  if (h == INVALID_HANDLE_VALUE)
    return {};
  CloseHandle(h);
  return dir;
#else
  const fs::path exe = fs::read_symlink("/proc/self/exe", ec);
  if (ec || exe.filename() != "namblood")
    return {};
  const fs::path dir = exe.parent_path();
  if (!fs::is_directory(dir / "drums", ec) || access(dir.c_str(), W_OK) != 0)
    return {};
  return dir;
#endif
}

// This program's own file, on the systems where a plugin can't ask for the app by name.
fs::path own_file()
{
#if defined(__APPLE__)
  return {};
#elif defined(_WIN32)
  wchar_t exe[MAX_PATH] = {};
  return GetModuleFileNameW(nullptr, exe, MAX_PATH) == 0 ? fs::path() : fs::path(exe);
#else
  if (const char* image = std::getenv("APPIMAGE"); image != nullptr && *image != 0)
    return fs::path(image);
  std::error_code ec;
  const fs::path exe = fs::read_symlink("/proc/self/exe", ec);
  return ec ? fs::path() : exe;
#endif
}

// Runs a program and waits for it; its exit code, or -1.
int run(const std::vector<std::string>& args)
{
#if defined(_WIN32)
  std::wstring cmd;
  for (const auto& a : args)
  {
    if (!cmd.empty())
      cmd += L' ';
    cmd += L'"' + namb_paths::to_path(a).wstring() + L'"';
  }
  STARTUPINFOW si{};
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi{};
  if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
    return -1;
  WaitForSingleObject(pi.hProcess, INFINITE);
  DWORD code = 1;
  GetExitCodeProcess(pi.hProcess, &code);
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  return int(code);
#else
  std::vector<char*> argv;
  for (const auto& a : args)
    argv.push_back(const_cast<char*>(a.c_str()));
  argv.push_back(nullptr);
  const pid_t pid = fork();
  if (pid < 0)
    return -1;
  if (pid == 0)
  {
    std::freopen("/dev/null", "w", stdout);
    std::freopen("/dev/null", "w", stderr);
    execv(argv[0], argv.data());
    _exit(127);
  }
  int status = 0;
  while (waitpid(pid, &status, 0) < 0)
  {
    if (errno != EINTR)
      return -1;
  }
  return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
#endif
}

// Unpacks the verified package next to the app. Sets staged and work; throws with a message.
void unpack(const std::string& pkg, const Release& r, const fs::path& target, fs::path& staged, fs::path& work)
{
  std::error_code ec;
#if defined(__APPLE__)
  work = fs::temp_directory_path(ec) / ("namblood-update-" + std::to_string(getpid()));
  fs::remove_all(work, ec);
  fs::create_directories(work / "mnt");
  const fs::path dmg = work / "update.dmg";
  write_file(dmg, pkg);
  const fs::path mnt = work / "mnt";
  if (run({"/usr/bin/hdiutil", "attach", "-nobrowse", "-readonly", "-noautoopen", "-quiet", "-mountpoint", namb_paths::to_utf8(mnt), namb_paths::to_utf8(dmg)}) != 0)
    throw std::runtime_error("Could not open the update's disk image.");
  // Beside the app, so putting it in place is a rename on the same disk.
  staged = target.parent_path() / ".NAM Blood.app.update";
  fs::remove_all(staged, ec);
  const int copied = run({"/usr/bin/ditto", namb_paths::to_utf8(mnt / "NAM Blood.app"), namb_paths::to_utf8(staged)});
  run({"/usr/bin/hdiutil", "detach", "-quiet", namb_paths::to_utf8(mnt)});
  fs::remove(dmg, ec);
  if (copied != 0)
    throw std::runtime_error("Could not copy the update next to the app.");
  if (run({"/usr/bin/codesign", "--verify", "--deep", "--strict", std::string("-R") + kRequirement, namb_paths::to_utf8(staged)}) != 0)
  {
    fs::remove_all(staged, ec);
    throw std::runtime_error("The update isn't signed by NAM Blood's publisher, so it was not installed.");
  }
  // The signed Info.plist must name the version the release does.
  std::ifstream plist(staged / "Contents" / "Info.plist");
  const std::string text((std::istreambuf_iterator<char>(plist)), {});
  const std::string key = "<key>CFBundleShortVersionString</key>";
  const size_t k = text.find(key);
  const size_t a = k == std::string::npos ? k : text.find("<string>", k);
  const size_t b = a == std::string::npos ? a : text.find("</string>", a);
  if (b == std::string::npos || text.substr(a + 8, b - a - 8) != r.version)
  {
    fs::remove_all(staged, ec);
    throw std::runtime_error("The update's version doesn't match its release, so it was not installed.");
  }
#elif defined(_WIN32)
  work = target / ".update";
  fs::remove_all(work, ec);
  fs::create_directories(work);
  const fs::path zip = work / "update.zip";
  write_file(zip, pkg);
  wchar_t sys[MAX_PATH] = {};
  GetSystemDirectoryW(sys, MAX_PATH);
  if (run({namb_paths::to_utf8(fs::path(sys) / "tar.exe"), "-xf", namb_paths::to_utf8(zip), "-C", namb_paths::to_utf8(work)}) != 0)
    throw std::runtime_error("Could not unpack the update.");
  fs::remove(zip, ec);
  staged = work / ("NAM-Blood-" + r.version + "-Windows-x64");
  if (!fs::exists(staged / "NAM Blood.exe", ec))
    throw std::runtime_error("The update has no NAM Blood.exe.");
  // The helper that runs after the app quits.
  std::ofstream ps(work / "apply.ps1", std::ios::trunc);
  ps << "param([int]$AppPid, [string]$From, [string]$To, [string]$Work)\r\n"
        "try { Wait-Process -Id $AppPid -Timeout 60 -ErrorAction Stop } catch {}\r\n"
        "for ($i = 0; $i -lt 40; $i++) {\r\n"
        "  try { Copy-Item -Path (Join-Path $From '*') -Destination $To -Recurse -Force -ErrorAction Stop; break }\r\n"
        "  catch { Start-Sleep -Milliseconds 250 }\r\n"
        "}\r\n"
        "Start-Process -FilePath (Join-Path $To 'NAM Blood.exe') -WorkingDirectory $To\r\n"
        "Set-Location $env:TEMP\r\n"
        "Remove-Item -Recurse -Force $Work -ErrorAction SilentlyContinue\r\n";
  if (!ps)
    throw std::runtime_error("Could not write the update helper.");
#else
  work = target / ".update";
  fs::remove_all(work, ec);
  fs::create_directories(work);
  const fs::path tgz = work / "update.tar.gz";
  write_file(tgz, pkg);
  if (run({"/bin/tar", "-xzf", namb_paths::to_utf8(tgz), "-C", namb_paths::to_utf8(work)}) != 0 && run({"/usr/bin/tar", "-xzf", namb_paths::to_utf8(tgz), "-C", namb_paths::to_utf8(work)}) != 0)
    throw std::runtime_error("Could not unpack the update.");
  fs::remove(tgz, ec);
  staged = work / ("NAM-Blood-" + r.version + "-" + kSystem);
  if (!fs::exists(staged / "namblood", ec))
    throw std::runtime_error("The update has no namblood program.");
#endif
}

void check_job(bool automatic)
{
  Updater& u = up();
  try
  {
    const json j = json::parse(fetch(feed_url(), 20.0));
    Release r;
    const std::string tag = j.value("tag_name", "");
    r.version = !tag.empty() && (tag[0] == 'v' || tag[0] == 'V') ? tag.substr(1) : tag;
    if (numbers(r.version).empty())
      throw std::runtime_error("GitHub's latest release has no version number.");
    r.page = j.value("html_url", "");
    if (r.page.rfind("https://github.com/", 0) != 0)
      r.page = kReleases;
    r.package = "NAM-Blood-" + r.version + "-" + kPackage;
    if (j.contains("assets") && j["assets"].is_array())
      for (const auto& a : j["assets"])
      {
        const std::string name = a.value("name", "");
        const std::string url = a.value("browser_download_url", "");
        if (name == r.package)
        {
          r.package_url = url;
          r.package_size = a.value("size", 0LL);
        }
        else if (name == "SHA256SUMS.txt")
          r.sums_url = url;
        else if (name == "SHA256SUMS.txt.sig")
          r.sig_url = url;
      }
    const bool installable = !r.package_url.empty() && !r.sums_url.empty() && !r.sig_url.empty() && !install_target().empty();
    json prefs = read_prefs();
    prefs["last_check"] = double(std::time(nullptr));
    write_prefs(prefs);
    std::lock_guard<std::mutex> lock(u.mu);
    const bool is_newer = newer(r.version, u.current);
    u.rel = r;
    u.can_install = installable;
    u.error.clear();
    u.state = is_newer ? UP_AVAILABLE : UP_CURRENT;
  }
  catch (const std::exception& e)
  {
    std::lock_guard<std::mutex> lock(u.mu);
    // A check that ran by itself fails quietly; one you asked for says why.
    u.error = automatic ? "" : "Could not check for updates: " + namb_paths::message(e.what());
    u.state = automatic ? UP_IDLE : UP_FAILED;
  }
}

void install_job()
{
  Updater& u = up();
  try
  {
    Release r;
    {
      std::lock_guard<std::mutex> lock(u.mu);
      r = u.rel;
    }
    const fs::path target = install_target();
    if (target.empty())
      throw std::runtime_error("This copy of NAM Blood can't update itself here.");
    const std::string sums = fetch(r.sums_url, 60.0);
    const std::string sig = fetch(r.sig_url, 60.0);
    const auto digest = namb_sha256(sums);
    if (!t3k_plat::verify_p256(digest.data(), sig, kUpdatePublicKey, sizeof(kUpdatePublicKey)))
      throw std::runtime_error("The update's signature doesn't match NAM Blood's, so it was not installed.");
    std::string expect;
    std::istringstream lines(sums);
    for (std::string line; std::getline(lines, line);)
    {
      if (!line.empty() && line.back() == '\r')
        line.pop_back();
      const size_t sp = line.find(' ');
      if (sp == std::string::npos)
        continue;
      std::string name = line.substr(sp);
      name.erase(0, name.find_first_not_of(" *"));
      if (name == r.package)
        expect = line.substr(0, sp);
    }
    if (expect.size() != 64)
      throw std::runtime_error("The release's signed checksums don't list " + r.package + ".");
    for (char& c : expect)
      c = char(std::tolower(static_cast<unsigned char>(c)));
    const std::string pkg = fetch(r.package_url, 900.0);
    if (hex(namb_sha256(pkg)) != expect)
      throw std::runtime_error("The download doesn't match its checksum, so it was not installed.");
    fs::path staged, work;
    unpack(pkg, r, target, staged, work);
    std::lock_guard<std::mutex> lock(u.mu);
    u.staged = staged;
    u.target = target;
    u.work = work;
    u.error.clear();
    u.state = UP_READY;
  }
  catch (const std::exception& e)
  {
    std::lock_guard<std::mutex> lock(u.mu);
    u.error = namb_paths::message(e.what());
    u.state = UP_FAILED;
  }
}

uint64_t copy_out(const std::string& v, uint8_t* buf, size_t cap)
{
  if (buf && cap)
    std::memcpy(buf, v.data(), std::min(cap, v.size()));
  return v.size();
}

#if !defined(_WIN32)
// Starts `script` under /bin/sh, detached from this process so it outlives it.
bool spawn_detached(const std::string& script, const std::vector<std::string>& args)
{
  const pid_t pid = fork();
  if (pid < 0)
    return false;
  if (pid == 0)
  {
    setsid();
    if (fork() != 0)
      _exit(0);
    for (int fd = 3; fd < 1024; ++fd)
      close(fd);
    std::freopen("/dev/null", "r", stdin);
    std::freopen("/dev/null", "w", stdout);
    std::freopen("/dev/null", "w", stderr);
    std::vector<char*> argv = {const_cast<char*>("/bin/sh"), const_cast<char*>("-c"), const_cast<char*>(script.c_str()),
                               const_cast<char*>("namblood-update")};
    for (const auto& a : args)
      argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);
    execv("/bin/sh", argv.data());
    _exit(127);
  }
  int status = 0;
  waitpid(pid, &status, 0);
  return true;
}
#endif
} // namespace

extern "C" {

int32_t namb_update_auto(void) { return auto_on() ? 1 : 0; }

void namb_update_set_auto(int32_t on)
{
  json j = read_prefs();
  j["auto"] = on != 0;
  write_prefs(j);
}

void namb_note_app(void)
{
  const fs::path exe = own_file();
  if (exe.empty())
    return;
  try
  {
    const fs::path to = namb_paths::to_path(namb_paths::config()) / "app-path.txt";
    std::error_code ec;
    fs::create_directories(to.parent_path(), ec);
    std::string was;
    if (std::ifstream f(to, std::ios::binary); f)
      std::getline(f, was);
    if (was != namb_paths::to_utf8(exe))
      write_file(to, namb_paths::to_utf8(exe) + "\n");
  }
  catch (const std::exception&)
  {
    // The plugin also looks where the app is usually installed.
  }
}

int32_t namb_update_check(const uint8_t* version, size_t len, int32_t force)
{
  Updater& u = up();
  const int s = u.state.load();
  if (s == UP_CHECKING || s == UP_DOWNLOADING || s == UP_READY)
    return -1;
  if (!force)
  {
    const json j = read_prefs();
    const double last = j.contains("last_check") && j["last_check"].is_number() ? j["last_check"].get<double>() : 0.0;
    if (!auto_on() || double(std::time(nullptr)) - last < 20 * 3600)
      return 1;
  }
  {
    std::lock_guard<std::mutex> lock(u.mu);
    u.current = std::string(reinterpret_cast<const char*>(version), len);
    u.error.clear();
  }
  u.state = UP_CHECKING;
  const bool automatic = force == 0;
  std::thread([automatic] { check_job(automatic); }).detach();
  return 0;
}

int32_t namb_update_state(void) { return up().state.load(); }

// "version \t release page \t can install (0/1) \t package bytes"
uint64_t namb_update_info(uint8_t* buf, size_t cap)
{
  Updater& u = up();
  std::lock_guard<std::mutex> lock(u.mu);
  const std::string v = u.rel.version + "\t" + u.rel.page + "\t" + (u.can_install ? "1" : "0") + "\t" +
                        std::to_string(u.rel.package_size);
  return copy_out(v, buf, cap);
}

uint64_t namb_update_error(uint8_t* buf, size_t cap)
{
  Updater& u = up();
  std::lock_guard<std::mutex> lock(u.mu);
  return copy_out(u.error, buf, cap);
}

int32_t namb_update_install(void)
{
  Updater& u = up();
  if (u.state.load() != UP_AVAILABLE)
    return -1;
  {
    std::lock_guard<std::mutex> lock(u.mu);
    if (!u.can_install)
      return -1;
  }
  u.state = UP_DOWNLOADING;
  std::thread(install_job).detach();
  return 0;
}

// Starts the helper that swaps in the update once this process exits; the app then quits.
int32_t namb_update_apply(void)
{
  Updater& u = up();
  if (u.state.load() != UP_READY)
    return -1;
  fs::path staged, target, work;
  {
    std::lock_guard<std::mutex> lock(u.mu);
    staged = u.staged;
    target = u.target;
    work = u.work;
  }
#if defined(_WIN32)
  std::wstring cmd = L"powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -WindowStyle Hidden -File \"" +
                     (work / "apply.ps1").wstring() + L"\" -AppPid " + std::to_wstring(GetCurrentProcessId()) + L" -From \"" +
                     staged.wstring() + L"\" -To \"" + target.wstring() + L"\" -Work \"" + work.wstring() + L"\"";
  STARTUPINFOW si{};
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi{};
  if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP, nullptr,
                      nullptr, &si, &pi))
    return -1;
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  return 0;
#elif defined(__APPLE__)
  // Swap the bundles (putting the old one back if that fails), then open the new one.
  const char* script = "while kill -0 \"$1\" 2>/dev/null; do sleep 0.2; done\n"
                       "old=\"$3.old-$$\"\n"
                       "if mv \"$3\" \"$old\"; then\n"
                       "  if mv \"$2\" \"$3\"; then rm -rf \"$old\"; else mv \"$old\" \"$3\"; fi\n"
                       "fi\n"
                       "rm -rf \"$4\"\n"
                       "open -n \"$3\"\n";
  return spawn_detached(script, {std::to_string(getpid()), namb_paths::to_utf8(staged), namb_paths::to_utf8(target), namb_paths::to_utf8(work)}) ? 0 : -1;
#else
  const char* script = "while kill -0 \"$1\" 2>/dev/null; do sleep 0.2; done\n"
                       "cp -Rf \"$2\"/. \"$3\"/\n"
                       "rm -rf \"$4\"\n"
                       "cd \"$3\" && exec ./namblood\n";
  return spawn_detached(script, {std::to_string(getpid()), namb_paths::to_utf8(staged), namb_paths::to_utf8(target), namb_paths::to_utf8(work)}) ? 0 : -1;
#endif
}

} // extern "C"
