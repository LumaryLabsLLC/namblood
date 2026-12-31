// The plugin's window on Windows and Linux: what it shows, and starting the NAM Blood app as the
// editor of this plugin instance.
#include "plugin_gui.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <cerrno>
#include <csignal>
#include <cstring>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

#include "../native/namb_paths.h"

namespace fs = std::filesystem;

namespace namb_gui
{
namespace
{
// ---------------------------------------------------------------------------
// The editor's process. It leaves by itself when the plugin closes the link.

#ifdef _WIN32
using Process = HANDLE;
const Process kNone = nullptr;

bool running(Process& p)
{
  if (p != nullptr && ::WaitForSingleObject(p, 0) != WAIT_TIMEOUT)
  {
    ::CloseHandle(p);
    p = nullptr;
  }
  return p != nullptr;
}

void let_go(Process& p)
{
  if (p != nullptr)
    ::CloseHandle(p);
  p = nullptr;
}

bool start(const fs::path& app, const std::string& link, Process& out)
{
  std::wstring cmd = L"\"" + app.wstring() + L"\" --link \"" + namb_paths::widen(link) + L"\"";
  STARTUPINFOW si{};
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi{};
  if (!::CreateProcessW(app.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, app.parent_path().c_str(), &si, &pi))
    return false;
  ::AllowSetForegroundWindow(pi.dwProcessId); // it opens in front of the DAW
  ::CloseHandle(pi.hThread);
  out = pi.hProcess;
  return true;
}
#else
using Process = pid_t;
const Process kNone = 0;

// Editors still open when their plugin went: they are waited for later, so none stays a zombie.
std::vector<pid_t> leaving;

bool running(Process& p)
{
  for (size_t i = leaving.size(); i-- > 0;)
    if (::waitpid(leaving[i], nullptr, WNOHANG) != 0)
      leaving.erase(leaving.begin() + long(i));
  if (p > 0 && ::waitpid(p, nullptr, WNOHANG) != 0)
    p = 0; // it ended, or the host waited for it first
  return p > 0;
}

void let_go(Process& p)
{
  if (running(p))
    leaving.push_back(p);
  p = 0;
}

bool start(const fs::path& app, const std::string& link, Process& out)
{
  std::string path = app.string(), flag = "--link", arg = link;
  char* argv[] = {path.data(), flag.data(), arg.data(), nullptr};
  // The app is not the DAW: libraries the DAW was told to load are not for it.
  std::vector<char*> env;
  for (char** e = environ; *e != nullptr; ++e)
    if (std::strncmp(*e, "LD_LIBRARY_PATH=", 16) != 0 && std::strncmp(*e, "LD_PRELOAD=", 11) != 0)
      env.push_back(*e);
  env.push_back(nullptr);

  posix_spawn_file_actions_t files;
  posix_spawn_file_actions_init(&files);
  // Nor does it keep the DAW's files and audio devices open.
  if (DIR* d = ::opendir("/proc/self/fd"))
  {
    while (const dirent* e = ::readdir(d))
      if (const int fd = std::atoi(e->d_name); fd > 2 && fd != ::dirfd(d))
        posix_spawn_file_actions_addclose(&files, fd);
    ::closedir(d);
  }
  posix_spawnattr_t attr;
  posix_spawnattr_init(&attr);
  sigset_t none, all;
  sigemptyset(&none);
  sigfillset(&all);
  posix_spawnattr_setsigmask(&attr, &none);
  posix_spawnattr_setsigdefault(&attr, &all);
  posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSID | POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF);
  pid_t pid = 0;
  const int err = ::posix_spawn(&pid, path.c_str(), &files, &attr, argv, env.data());
  posix_spawnattr_destroy(&attr);
  posix_spawn_file_actions_destroy(&files);
  if (err != 0)
    return false;
  out = pid;
  return true;
}
#endif

struct Editor
{
  Process process = kNone;
  bool starting = false; // started, not linked yet
  std::string problem;   // why there is none
};

// By plugin instance: they outlive the window, which a DAW makes anew each time it is opened.
std::map<void*, Editor>& editors()
{
  static std::map<void*, Editor> all;
  return all;
}

// ---------------------------------------------------------------------------
// Where things are

int anchor = 0;

// The plugin's own file.
fs::path module()
{
#ifdef _WIN32
  HMODULE mod = nullptr;
  wchar_t buf[MAX_PATH] = {};
  if (::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&anchor), &mod) &&
      ::GetModuleFileNameW(mod, buf, MAX_PATH) > 0)
    return fs::path(buf);
#else
  Dl_info info{};
  if (::dladdr(&anchor, &info) != 0 && info.dli_fname != nullptr)
    return fs::path(info.dli_fname);
#endif
  return {};
}

bool is_app(const fs::path& p)
{
  std::error_code ec;
  if (p.empty() || !p.is_absolute() || !fs::is_regular_file(p, ec))
    return false;
#ifndef _WIN32
  if (::access(p.c_str(), X_OK) != 0)
    return false;
#endif
  return true;
}

// The NAM Blood app: where it was last started from, where it is usually installed, then around
// the plugin, for a release folder used as it is.
fs::path find_app()
{
#ifdef _WIN32
  const char* const names[] = {"NAM Blood.exe", "namblood.exe"};
#else
  const char* const names[] = {"namblood"};
#endif
  std::vector<fs::path> tries;
  {
    std::ifstream f(namb_paths::to_path(namb_paths::config() + "/app-path.txt"), std::ios::binary);
    std::string line;
    if (f && std::getline(f, line))
    {
      while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
        line.pop_back();
      tries.push_back(namb_paths::to_path(line));
    }
  }
  std::vector<fs::path> dirs;
#ifdef _WIN32
  if (const std::string base = namb_paths::env("LOCALAPPDATA"); !base.empty())
    dirs.push_back(namb_paths::to_path(base + "/Programs/NAM Blood"));
  if (const std::string base = namb_paths::env("ProgramFiles"); !base.empty())
    dirs.push_back(namb_paths::to_path(base + "/NAM Blood"));
#else
  const std::string data = namb_paths::env("XDG_DATA_HOME");
  if (!data.empty())
    dirs.push_back(fs::path(data) / "nam-blood");
  dirs.push_back(fs::path(namb_paths::home()) / ".local/share/nam-blood");
  dirs.push_back(fs::path(namb_paths::home()) / ".local/bin");
  const std::string path = namb_paths::env("PATH");
  for (size_t at = 0; at < path.size();)
  {
    const size_t end = std::min(path.find(':', at), path.size());
    if (end > at)
      dirs.push_back(path.substr(at, end - at));
    at = end + 1;
  }
  dirs.push_back("/usr/bin");
  dirs.push_back("/usr/local/bin");
  dirs.push_back("/opt/nam-blood");
#endif
  fs::path up = module().parent_path();
  for (int i = 0; i < 6 && !up.empty() && up != up.root_path(); ++i, up = up.parent_path())
    dirs.push_back(up);
  for (const fs::path& d : dirs)
    for (const char* n : names)
      tries.push_back(d / n);
  for (const fs::path& t : tries)
    if (is_app(t))
      return t;
  return {};
}

std::string read(uint64_t (*fill)(void*, uint8_t*, size_t), void* plugin)
{
  std::string s(1024, '\0');
  const uint64_t n = fill(plugin, reinterpret_cast<uint8_t*>(s.data()), s.size());
  s.resize(size_t(std::min<uint64_t>(n, s.size())));
  return s;
}

// The button.
constexpr double kX = 136, kY = 110, kW = 142, kH = 28;
bool on_button(double x, double y) { return x >= kX && x < kX + kW && y >= kY && y < kY + kH; }
} // namespace

std::string resource(const char* name)
{
  const fs::path dir = module().parent_path();
  std::error_code ec;
  for (const fs::path& p : {dir / name, dir.parent_path() / "Resources" / name})
    if (fs::is_regular_file(p, ec))
      return namb_paths::to_utf8(p);
  return "";
}

void forget(void* plugin)
{
  const auto it = editors().find(plugin);
  if (it == editors().end())
    return;
  let_go(it->second.process);
  editors().erase(it);
}

Panel::Panel(void* plugin)
: plugin_(plugin)
, title_(namb_plugin_is_synth(plugin) ? "NAM Blood Synth" : "NAM Blood")
{
  refresh();
}

bool Panel::refresh()
{
  Editor& e = editors()[plugin_];
  const bool open = namb_plugin_editor_open(plugin_) != 0;
  const bool alive = running(e.process);
  if (open)
  {
    e.starting = false;
    e.problem.clear();
  }
  else if (e.starting && !alive)
  {
    e.starting = false;
    e.problem = "The editor closed before it was ready.";
  }
  const int32_t blocks = namb_plugin_block_count(plugin_);
  std::string rig = read(namb_plugin_rig_name, plugin_);
  if (blocks > 0)
    rig = (rig.empty() ? "Rig" : rig) + "  \xC2\xB7  " + std::to_string(blocks) + (blocks == 1 ? " block" : " blocks");
  const std::string status = open ? "Editor open" : e.starting ? "Opening the editor\xE2\x80\xA6" : !e.problem.empty() ? e.problem : "Editor closed";
  const bool changed = open != open_ || rig != rig_ || status != status_;
  open_ = open;
  rig_ = rig;
  status_ = status;
  return changed;
}

void Panel::paint(Painter& p) const
{
  p.fill(0x121216);
  p.icon(28, 40, 88, 88);
  p.text(136, 30, 280, 26, 20, true, false, 0xF2F2F5, title_);
  p.text(136, 58, 280, 18, 12, false, false, 0xA0A0AA, rig_);
  p.round(136, 85.5, 7, 7, 3.5, open_ ? 0x3DDC84 : 0x55555F);
  p.text(149, 80, 275, 18, 11, false, false, 0x8A8A94, status_);
  p.round(kX, kY, kW, kH, 6, down_ && over_ ? 0xB8222F : over_ ? 0xE5404F : 0xD92B3A);
  p.text(kX, kY, kW, kH, 13, false, true, 0xFFFFFF, open_ ? "Show editor" : "Open editor");
}

bool Panel::move(double x, double y)
{
  const bool was = over_;
  over_ = on_button(x, y);
  return over_ != was;
}

bool Panel::press(double x, double y)
{
  move(x, y);
  down_ = over_;
  return down_;
}

bool Panel::release(double x, double y)
{
  move(x, y);
  const bool was = down_;
  down_ = false;
  if (was && over_)
  {
    open_editor();
    refresh();
  }
  return was;
}

void Panel::open_editor()
{
  if (namb_plugin_editor_open(plugin_))
  {
#ifdef _WIN32
    ::AllowSetForegroundWindow(ASFW_ANY); // only the program in front may hand that on
#endif
    namb_plugin_editor_front(plugin_);
    return;
  }
  Editor& e = editors()[plugin_];
  // One at a time: while the one started is still on its way, there is nothing to do.
  if (running(e.process) && e.starting)
    return;
  let_go(e.process);
  e.problem.clear();
  const fs::path app = find_app();
  if (app.empty())
    e.problem = "Open the NAM Blood app once, then try again.";
  else if (start(app, read(namb_plugin_link_path, plugin_), e.process))
    e.starting = true;
  else
    e.problem = "The NAM Blood app could not be started.";
}
} // namespace namb_gui
