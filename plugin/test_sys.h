// What the plugin's tests need from the system, the same on macOS, Linux and Windows.
#pragma once

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <winsock2.h>
#include <afunix.h>
#include <windows.h>
#include <shellapi.h>
#else
#include <dlfcn.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

#include "../native/namb_paths.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

namespace test
{
inline void sleep_ms(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

#ifdef _WIN32
using Sock = SOCKET;
inline int pid() { return int(::GetCurrentProcessId()); }
inline void set_env(const char* name, const std::string& value)
{
  const std::wstring n = namb_paths::widen(name), v = namb_paths::widen(value);
  ::SetEnvironmentVariableW(n.c_str(), v.c_str()); // for a plugin loaded after this
  ::_wputenv_s(n.c_str(), v.c_str());
}
inline void* load(const std::string& path) { return ::LoadLibraryExW(namb_paths::to_path(path).c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH); }
inline std::string load_error() { return "error " + std::to_string(::GetLastError()); }
inline void* symbol(void* lib, const char* name) { return reinterpret_cast<void*>(::GetProcAddress(HMODULE(lib), name)); }
inline void close(Sock s) { ::closesocket(s); }
inline Sock open()
{
  WSADATA d;
  ::WSAStartup(MAKEWORD(2, 2), &d);
  return ::socket(AF_UNIX, SOCK_STREAM, 0);
}
inline bool readable(Sock s, int ms)
{
  WSAPOLLFD p{s, POLLIN, 0};
  return ::WSAPoll(&p, 1, ms) > 0;
}
inline std::string temp()
{
  wchar_t dir[MAX_PATH] = {};
  ::GetTempPathW(MAX_PATH, dir);
  return namb_paths::narrow(dir);
}
// What the test was started with, in UTF-8: main() has it in the PC's code page.
inline std::vector<std::string> args(int, char**)
{
  int n = 0;
  wchar_t** w = ::CommandLineToArgvW(::GetCommandLineW(), &n);
  std::vector<std::string> a;
  for (int i = 0; i < n; ++i)
    a.push_back(namb_paths::narrow(w[i]));
  ::LocalFree(w);
  return a;
}
#else
using Sock = int;
inline int pid() { return int(::getpid()); }
inline void set_env(const char* name, const std::string& value) { ::setenv(name, value.c_str(), 1); }
inline void* load(const std::string& path) { return ::dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL); }
inline std::string load_error() { return ::dlerror(); }
inline void* symbol(void* lib, const char* name) { return ::dlsym(lib, name); }
inline void close(Sock s) { ::close(s); }
inline Sock open() { return ::socket(AF_UNIX, SOCK_STREAM, 0); }
inline bool readable(Sock s, int ms)
{
  pollfd p{s, POLLIN, 0};
  return ::poll(&p, 1, ms) > 0;
}
inline std::string temp()
{
  const char* tmp = std::getenv("TMPDIR");
  std::string dir = tmp && *tmp ? tmp : "/tmp/";
  if (dir.back() != '/')
    dir.push_back('/');
  return dir;
}
inline std::vector<std::string> args(int argc, char** argv) { return {argv, argv + argc}; }
#endif

inline long read(Sock s, char* p, int n) { return long(::recv(s, p, n, 0)); }
inline bool write(Sock s, const std::string& line) { return long(::send(s, line.data(), int(line.size()), 0)) == long(line.size()); }

inline Sock link(const std::string& path, bool& ok)
{
  const Sock s = open();
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);
  ok = ::connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0;
  return s;
}

// Settings go to a folder of the test's own, not the person's. Before the plugin is loaded. Its
// name has letters outside ASCII, some of them outside most Windows code pages, as a person's has.
struct OwnHome
{
  std::filesystem::path dir;
  explicit OwnHome(const std::string& name)
  : dir(namb_paths::to_path(temp() + name + "-Jos\xC3\xA9-\xE5\x90\x8D\xE5\x89\x8D-" + std::to_string(pid())))
  {
    std::filesystem::create_directories(dir);
    const std::string d = namb_paths::to_utf8(dir);
    for (const char* v : {"HOME", "USERPROFILE", "APPDATA", "LOCALAPPDATA"})
      set_env(v, d);
    set_env("XDG_CONFIG_HOME", d + "/.config");
    set_env("XDG_CACHE_HOME", d + "/.cache");
  }
  ~OwnHome()
  {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  }
  // A copy of `file` in it, for a capture whose path has such letters too.
  std::string copy(const std::string& file) const
  {
    const std::filesystem::path from = namb_paths::to_path(file), to = dir / from.filename();
    std::filesystem::copy_file(from, to, std::filesystem::copy_options::overwrite_existing);
    return namb_paths::to_utf8(to);
  }
};
} // namespace test
