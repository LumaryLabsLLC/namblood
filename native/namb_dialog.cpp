// namb_dialog.cpp: file pickers where Blood's ui.desktop has none (Linux): zenity, or kdialog
// on KDE, run without a shell. Other platforms use ui.desktop and get -1 here.

#include "namb.h"

#include <cstring>
#include <string>
#include <vector>

#if defined(__linux__)
#include <sys/wait.h>
#include <unistd.h>

namespace
{
bool on_path(const char* prog)
{
  const char* path = std::getenv("PATH");
  std::string p = path ? path : "/usr/bin:/bin";
  size_t start = 0;
  while (start <= p.size())
  {
    const size_t end = p.find(':', start);
    const std::string dir = p.substr(start, end == std::string::npos ? std::string::npos : end - start);
    if (!dir.empty() && access((dir + "/" + prog).c_str(), X_OK) == 0)
      return true;
    if (end == std::string::npos)
      break;
    start = end + 1;
  }
  return false;
}

// Runs argv and returns what it printed; status is its exit code (or -1).
std::string run(const std::vector<std::string>& args, int& status)
{
  status = -1;
  int out[2];
  if (pipe(out) != 0)
    return "";
  const pid_t pid = fork();
  if (pid < 0)
  {
    close(out[0]);
    close(out[1]);
    return "";
  }
  if (pid == 0)
  {
    dup2(out[1], 1);
    close(out[0]);
    close(out[1]);
    std::vector<char*> argv;
    for (const auto& a : args)
      argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);
    execvp(argv[0], argv.data());
    _exit(127);
  }
  close(out[1]);
  std::string text;
  char buf[4096];
  ssize_t n;
  while ((n = read(out[0], buf, sizeof buf)) > 0)
    text.append(buf, size_t(n));
  close(out[0]);
  int st = 0;
  if (waitpid(pid, &st, 0) == pid && WIFEXITED(st))
    status = WEXITSTATUS(st);
  return text;
}

std::vector<std::string> split(const std::string& s, char sep)
{
  std::vector<std::string> out;
  size_t start = 0;
  while (start < s.size())
  {
    size_t end = s.find(sep, start);
    if (end == std::string::npos)
      end = s.size();
    if (end > start)
      out.push_back(s.substr(start, end - start));
    start = end + 1;
  }
  return out;
}
} // namespace
#endif

extern "C" {

int64_t namb_file_dialog(int32_t mode, const uint8_t* title, size_t title_len, const uint8_t* exts, size_t exts_len,
                         const uint8_t* dir, size_t dir_len, const uint8_t* name, size_t name_len, uint8_t* buf, size_t cap)
{
#if defined(__linux__)
  const std::string t(reinterpret_cast<const char*>(title), title_len);
  const std::vector<std::string> ext = split(std::string(reinterpret_cast<const char*>(exts), exts_len), '\n');
  const std::string d(reinterpret_cast<const char*>(dir), dir_len), n(reinterpret_cast<const char*>(name), name_len);
  std::vector<std::string> args;
  if (on_path("zenity"))
  {
    args = {"zenity", "--file-selection", "--title=" + t};
    if (mode == NAMB_DIALOG_OPEN_MANY)
      args.insert(args.end(), {"--multiple", "--separator=\n"});
    if (mode == NAMB_DIALOG_FOLDER)
      args.push_back("--directory");
    if (mode == NAMB_DIALOG_SAVE)
    {
      args.insert(args.end(), {"--save", "--confirm-overwrite"});
      args.push_back("--filename=" + (d.empty() ? std::string() : d + "/") + n);
    }
    if (!ext.empty() && mode != NAMB_DIALOG_FOLDER)
    {
      std::string f = "--file-filter=Files |";
      for (const auto& e : ext)
        f += " *." + e;
      args.push_back(f);
    }
  }
  else if (on_path("kdialog"))
  {
    std::string filter;
    for (const auto& e : ext)
      filter += (filter.empty() ? "*." : " *.") + e;
    const std::string start = mode == NAMB_DIALOG_SAVE ? (d.empty() ? n : d + "/" + n) : (d.empty() ? "." : d);
    if (mode == NAMB_DIALOG_FOLDER)
      args = {"kdialog", "--title", t, "--getexistingdirectory", start};
    else if (mode == NAMB_DIALOG_SAVE)
      args = {"kdialog", "--title", t, "--getsavefilename", start, filter};
    else
    {
      args = {"kdialog", "--title", t, "--getopenfilename", start, filter};
      if (mode == NAMB_DIALOG_OPEN_MANY)
        args.insert(args.begin() + 3, {"--multiple", "--separate-output"});
    }
  }
  else
    return -1;
  int status = 0;
  std::string out = run(args, status);
  if (status != 0)
    return 0; // cancelled
  while (!out.empty() && (out.back() == '\n' || out.back() == '\r'))
    out.pop_back();
  if (out.empty())
    return 0;
  if (out.size() > cap)
    return int64_t(out.size());
  std::memcpy(buf, out.data(), out.size());
  return int64_t(out.size());
#else
  (void)mode, (void)title, (void)title_len, (void)exts, (void)exts_len, (void)dir, (void)dir_len, (void)name,
    (void)name_len, (void)buf, (void)cap;
  return -1;
#endif
}

} // extern "C"
