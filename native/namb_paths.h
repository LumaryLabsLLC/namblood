// namb_paths.h: where NAM Blood keeps its files on each platform. Shared by the engine, the
// TONE3000 client and the plugin.
//
//                macOS                                Linux                       Windows
//   settings     ~/Library/Application Support/NAM Blood   $XDG_CONFIG_HOME/nam-blood   %APPDATA%\NAM Blood
//   cache        ~/Library/Caches/NAM Blood            $XDG_CACHE_HOME/nam-blood    %LOCALAPPDATA%\NAM Blood\Cache
//   your files   ~/Music/NAM Blood                     ~/Music/NAM Blood            %USERPROFILE%\Music\NAM Blood
//
// Paths are UTF-8 with '/' separators, which Windows accepts too. Windows takes a plain string for
// one in the PC's code page, so a path becomes an fs::path with to_path(), also for a stream, and
// a string again with to_utf8().
#pragma once

#include <cstdlib>
#include <filesystem>
#include <string>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace namb_paths
{
#ifdef _WIN32
inline std::wstring widen(const std::string& s, unsigned page = CP_UTF8)
{
  std::wstring w(size_t(MultiByteToWideChar(page, 0, s.data(), int(s.size()), nullptr, 0)), L'\0');
  MultiByteToWideChar(page, 0, s.data(), int(s.size()), w.data(), int(w.size()));
  return w;
}

inline std::string narrow(const std::wstring& w)
{
  std::string s(size_t(WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), nullptr, 0, nullptr, nullptr)), '\0');
  WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), s.data(), int(s.size()), nullptr, nullptr);
  return s;
}

inline std::filesystem::path to_path(const std::string& s) { return std::filesystem::path(widen(s)); }
inline std::string to_utf8(const std::filesystem::path& p) { return narrow(p.wstring()); }

// What an exception says: the standard library and NAM name files in the PC's code page.
inline std::string message(const std::string& s)
{
  const bool ok = s.empty() || MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), int(s.size()), nullptr, 0) > 0;
  return ok ? s : narrow(widen(s, CP_ACP));
}
#else
inline std::filesystem::path to_path(const std::string& s) { return std::filesystem::path(s); }
inline std::string to_utf8(const std::filesystem::path& p) { return p.string(); }
inline std::string message(const std::string& s) { return s; }
#endif

inline std::string env(const char* name)
{
#ifdef _WIN32
  const wchar_t* v = _wgetenv(widen(name).c_str());
  return v != nullptr ? narrow(v) : std::string();
#else
  const char* v = std::getenv(name);
  return v != nullptr ? std::string(v) : std::string();
#endif
}

inline std::string slashes(std::string s)
{
#ifdef _WIN32
  for (char& c : s)
    if (c == '\\')
      c = '/';
#endif
  return s;
}

// The person's home folder.
inline std::string home()
{
#ifdef _WIN32
  std::string h = env("USERPROFILE");
  if (h.empty())
    h = env("HOMEDRIVE") + env("HOMEPATH");
  return h.empty() ? std::string("C:/") : slashes(h);
#else
  std::string h = env("HOME");
  return h.empty() ? std::string("/tmp") : h;
#endif
}

// Settings: audio, MIDI, drums, EQ presets, zoom.
inline std::string config()
{
#if defined(__APPLE__)
  return home() + "/Library/Application Support/NAM Blood";
#elif defined(_WIN32)
  const std::string a = env("APPDATA");
  return (a.empty() ? home() + "/AppData/Roaming" : slashes(a)) + "/NAM Blood";
#else
  const std::string x = env("XDG_CONFIG_HOME");
  return (x.empty() ? home() + "/.config" : x) + "/nam-blood";
#endif
}

// Things that can be fetched again, such as tone photos.
inline std::string cache()
{
#if defined(__APPLE__)
  return home() + "/Library/Caches/NAM Blood";
#elif defined(_WIN32)
  const std::string a = env("LOCALAPPDATA");
  return (a.empty() ? home() + "/AppData/Local" : slashes(a)) + "/NAM Blood/Cache";
#else
  const std::string x = env("XDG_CACHE_HOME");
  return (x.empty() ? home() + "/.cache" : x) + "/nam-blood";
#endif
}

// The person's own files: presets, downloads, imports, grooves.
inline std::string music() { return home() + "/Music/NAM Blood"; }
} // namespace namb_paths
