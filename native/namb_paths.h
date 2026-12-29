// namb_paths.h: where NAM Blood keeps its files on each platform. Shared by the engine, the
// TONE3000 client and the plugin.
//
//                macOS                                Linux                       Windows
//   settings     ~/Library/Application Support/NAM Blood   $XDG_CONFIG_HOME/nam-blood   %APPDATA%\NAM Blood
//   cache        ~/Library/Caches/NAM Blood            $XDG_CACHE_HOME/nam-blood    %LOCALAPPDATA%\NAM Blood\Cache
//   your files   ~/Music/NAM Blood                     ~/Music/NAM Blood            %USERPROFILE%\Music\NAM Blood
//
// Paths are UTF-8 with '/' separators, which Windows accepts too.
#pragma once

#include <cstdlib>
#include <string>

namespace namb_paths
{
inline std::string env(const char* name)
{
  const char* v = std::getenv(name);
  return v != nullptr ? std::string(v) : std::string();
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
