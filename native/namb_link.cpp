// The link between a plugin instance (inside a DAW) and its editor, the NAM Blood app.
//
// One local socket per instance, one JSON message per line:
//   editor -> plugin  {"t":"p","id":N,"v":x}            a master parameter
//                     {"t":"b","i":I,"p":P,"v":x}        a block parameter
//                     {"t":"r","id":N,"v":x}            a routing value
//                     {"t":"state","rig":{...}}          the whole rig, after each finished change
//                     {"t":"d","drums":{...}}           the drum pattern, after each edit
//                     {"t":"f"}                          play a drum fill
//                     {"t":"sy","synth":{...}}          the synth's sound and loop, after each edit
//                     {"t":"sn","p":P,"part":K}         play one note of the synth, on part K
//                     {"t":"sk","n":N,"v":V,"part":K}   a key of the synth down, or up (V 0)
//                     {"t":"h","l":L,"v":V}             play one drum hit
//                     {"t":"pw","i":I}                   watch the pedal in block I (-1: none)
//   plugin -> editor  {"t":"hi","host":"..."}            on connect, then the rig as "state"; with
//                                                        "synth":1 it is the synth instrument
//                     {"t":"state","rig":{...}}          the rig, when the DAW loads a project
//                     {"t":"p","id":N,"v":x}            automation moved a master parameter
//                     {"t":"sy","synth":{...}}          the synth, when playing was recorded into it
//                     {"t":"m",...}                      meters, about 20 times a second
//                     {"t":"pl","d":"..."}               the watched pedal as it plays, as often
//                     {"t":"front"}                      bring the editor's window forward
// The plugin applies what arrives on its main thread (namb_link_pump); the editor applies what
// arrives in namb_link_poll, without sending it back.

#include "namb.h"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
// Windows has the same sockets with a path (AF_UNIX), since Windows 10 1803.
#include <winsock2.h>
#include <afunix.h>
#include <shellapi.h>
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <fstream>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif
#ifdef __APPLE__
#include <crt_externs.h>
#endif

#include "json.hpp"
#include "namb_paths.h"

namespace
{
using nlohmann::json;

// ---------------------------------------------------------------------------
// Sockets, the same on every system. -1 is none.

#ifdef _WIN32
using Sock = intptr_t;
constexpr size_t kMaxPath = UNIX_PATH_MAX;

// Winsock has to be started once in the process; it stays on.
bool sock_begin()
{
  static const bool ok = [] {
    WSADATA d;
    return WSAStartup(MAKEWORD(2, 2), &d) == 0;
  }();
  return ok;
}

long sock_read(Sock s, void* p, size_t n) { return ::recv(SOCKET(s), static_cast<char*>(p), int(n), 0); }
long sock_write(Sock s, const void* p, size_t n) { return ::send(SOCKET(s), static_cast<const char*>(p), int(std::min<size_t>(n, 1u << 20)), 0); }
void sock_close(Sock s) { ::closesocket(SOCKET(s)); }
bool sock_wait() { return WSAGetLastError() == WSAEWOULDBLOCK; }
bool sock_again() { return WSAGetLastError() == WSAEINTR; }
int sock_poll(pollfd* f, int n, int ms) { return ::WSAPoll(f, ULONG(n), ms); }

void sock_no_wait(Sock s)
{
  u_long on = 1;
  ::ioctlsocket(SOCKET(s), FIONBIO, &on);
}

void sock_unlink(const std::string& path) { ::DeleteFileW(namb_paths::to_path(path).c_str()); }

int process_id() { return int(::GetCurrentProcessId()); }

// Folders to put a socket in, best first: the temporary folder, by its short name in case the long
// one leaves too little of the 107 bytes a socket's path may have, then one every PC has.
std::vector<std::string> sock_dirs()
{
  std::vector<std::string> dirs;
  wchar_t dir[MAX_PATH + 1] = {}, brief[MAX_PATH + 1] = {};
  if (::GetTempPathW(MAX_PATH, dir) > 0)
  {
    dirs.push_back(namb_paths::narrow(dir));
    if (const DWORD n = ::GetShortPathNameW(dir, brief, MAX_PATH); n > 0 && n < MAX_PATH)
      dirs.push_back(namb_paths::narrow(brief));
  }
  wchar_t data[MAX_PATH + 1] = {};
  if (const DWORD n = ::GetEnvironmentVariableW(L"ProgramData", data, MAX_PATH); n > 0 && n < MAX_PATH)
    dirs.push_back(namb_paths::narrow(data) + "\\");
  return dirs;
}
#else
using Sock = int;
constexpr size_t kMaxPath = sizeof(sockaddr_un::sun_path);

bool sock_begin() { return true; }
long sock_read(Sock s, void* p, size_t n) { return long(::read(s, p, n)); }

long sock_write(Sock s, const void* p, size_t n)
{
#ifdef MSG_NOSIGNAL
  return long(::send(s, p, n, MSG_NOSIGNAL));
#else
  return long(::write(s, p, n));
#endif
}

void sock_close(Sock s) { ::close(s); }
bool sock_wait() { return errno == EAGAIN || errno == EWOULDBLOCK; }
bool sock_again() { return errno == EINTR; }
int sock_poll(pollfd* f, int n, int ms) { return ::poll(f, nfds_t(n), ms); }
void sock_no_wait(Sock s) { ::fcntl(s, F_SETFL, ::fcntl(s, F_GETFL) | O_NONBLOCK); }
void sock_unlink(const std::string& path) { ::unlink(path.c_str()); }
int process_id() { return int(::getpid()); }

std::vector<std::string> sock_dirs()
{
  const char* tmp = std::getenv("TMPDIR");
  std::string dir = tmp && *tmp ? tmp : "/tmp/";
  if (dir.back() != '/')
    dir.push_back('/');
  return {dir, "/tmp/"};
}
#endif

Sock sock_open() { return sock_begin() ? Sock(::socket(AF_UNIX, SOCK_STREAM, 0)) : Sock(-1); }

bool sock_address(const std::string& path, sockaddr_un& addr)
{
  addr = {};
  addr.sun_family = AF_UNIX;
  if (path.empty() || path.size() >= kMaxPath)
    return false;
  std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
  return true;
}

bool write_line(Sock fd, const std::string& line)
{
  if (fd < 0)
    return false;
  std::string out = line;
  out.push_back('\n');
  size_t off = 0;
  while (off < out.size())
  {
    const long n = sock_write(fd, out.data() + off, out.size() - off);
    if (n <= 0)
      return false;
    off += size_t(n);
  }
  return true;
}

// A peer that went away must not kill the DAW with SIGPIPE.
void quiet_pipe(Sock fd)
{
#ifdef SO_NOSIGPIPE
  int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#else
  (void)fd; // sock_write sends with MSG_NOSIGNAL
#endif
}

// Splits what arrived into lines; returns false when the peer closed.
bool read_lines(Sock fd, std::string& pending, std::vector<std::string>& lines)
{
  char buf[16384];
  const long n = sock_read(fd, buf, sizeof(buf));
  if (n < 0 && (sock_wait() || sock_again()))
    return true;
  if (n <= 0)
    return false;
  pending.append(buf, size_t(n));
  size_t at;
  while ((at = pending.find('\n')) != std::string::npos)
  {
    lines.push_back(pending.substr(0, at));
    pending.erase(0, at + 1);
  }
  return true;
}

std::string rig_text()
{
  const uint64_t n = namb_state(nullptr, 0);
  std::string s(size_t(n), '\0');
  if (n > 0)
    namb_state(reinterpret_cast<uint8_t*>(s.data()), s.size());
  return s;
}

std::string state_line()
{
  // One line: presets are written pretty-printed, and messages end at a newline.
  json rig;
  try
  {
    rig = json::parse(rig_text());
  }
  catch (...)
  {
    rig = json::object();
  }
  return std::string("{\"t\":\"state\",\"rig\":") + rig.dump() + "}";
}

std::string synth_line()
{
  std::string d(size_t(namb_synth_state(nullptr, 0)), '\0');
  namb_synth_state(reinterpret_cast<uint8_t*>(d.data()), d.size());
  return std::string("{\"t\":\"sy\",\"synth\":") + (d.empty() ? "{}" : d) + "}";
}

std::string drums_line()
{
  std::string d(size_t(namb_drum_state(nullptr, 0)), '\0');
  namb_drum_state(reinterpret_cast<uint8_t*>(d.data()), d.size());
  json j;
  try
  {
    j = json::parse(d);
  }
  catch (...)
  {
    j = json::object();
  }
  return std::string("{\"t\":\"d\",\"drums\":") + j.dump() + "}";
}

// ---------------------------------------------------------------------------
// Editor side.

struct Client
{
  Sock fd = -1;
  std::mutex send_mu, in_mu;
  std::deque<std::string> inbox;
  std::atomic<bool> closed{false};
  std::thread reader;
  std::atomic<double> meters[NAMB_M_COUNT];
  std::string live; // the watched pedal, under in_mu
  std::string host;
  bool synth = false; // the plugin is the synth instrument
};

Client* client = nullptr;
bool applying = false; // set while the editor applies what the plugin sent

void client_send(const std::string& line)
{
  if (client == nullptr || client->closed.load())
    return;
  std::lock_guard<std::mutex> lock(client->send_mu);
  if (!write_line(client->fd, line))
    client->closed.store(true);
}

// ---------------------------------------------------------------------------
// Plugin side.

struct Server
{
  void* inst = nullptr;
  void (*wake)(void*) = nullptr;
  void* ctx = nullptr;
  std::string host, path;
  bool synth = false; // hosts the synth instrument
  Sock listen_fd = -1;
  std::atomic<Sock> client_fd{-1};
  std::mutex send_mu, in_mu;
  std::deque<std::string> inbox;
  std::atomic<bool> stop{false};
  std::thread th;
  // What the editor has yet to read. The socket does not block: an editor that stops reading
  // (hung, or paused in a debugger) must never hold up the DAW's threads.
  std::string outbuf;
  static constexpr size_t kMaxBacklog = 16u << 20;

  void drop_client_locked()
  {
    const Sock fd = client_fd.exchange(-1);
    if (fd >= 0)
      sock_close(fd);
    outbuf.clear();
  }

  void flush_locked()
  {
    const Sock fd = client_fd.load();
    size_t off = 0;
    while (fd >= 0 && off < outbuf.size())
    {
      const long n = sock_write(fd, outbuf.data() + off, outbuf.size() - off);
      if (n > 0)
        off += size_t(n);
      else if (n < 0 && sock_again())
        continue;
      else if (n < 0 && sock_wait())
        break;
      else
      {
        drop_client_locked();
        return;
      }
    }
    outbuf.erase(0, off);
  }

  // `droppable` lines (meters) are skipped while older lines wait: the next ones replace them.
  void send(const std::string& line, bool droppable = false)
  {
    std::lock_guard<std::mutex> lock(send_mu);
    if (client_fd.load() < 0 || (droppable && !outbuf.empty()))
      return;
    outbuf += line;
    outbuf.push_back('\n');
    if (outbuf.size() > kMaxBacklog)
    {
      drop_client_locked();
      return;
    }
    flush_locked();
  }

  bool backlog()
  {
    std::lock_guard<std::mutex> lock(send_mu);
    return !outbuf.empty();
  }

  void queue(std::string line)
  {
    {
      std::lock_guard<std::mutex> lock(in_mu);
      inbox.push_back(std::move(line));
    }
    if (wake)
      wake(ctx);
  }

  void run()
  {
    std::string pending;
    auto last_meter = std::chrono::steady_clock::now();
    bool had_client = false;
    while (!stop.load())
    {
      // An editor that is gone, however it went, plays no riff.
      const bool has_client = client_fd.load() >= 0;
      if (had_client && !has_client)
      {
        queue("{\"t\":\"rf\",\"i\":-1}");
        queue("{\"t\":\"pw\",\"i\":-1}");
      }
      had_client = has_client;
      pollfd fds[2];
      int nfds = 0;
      fds[nfds].fd = decltype(pollfd::fd)(listen_fd);
      fds[nfds].events = POLLIN;
      fds[nfds++].revents = 0;
      const Sock cfd = client_fd.load();
      if (cfd >= 0)
      {
        fds[nfds].fd = decltype(pollfd::fd)(cfd);
        fds[nfds].events = short(POLLIN | (backlog() ? POLLOUT : 0));
        fds[nfds++].revents = 0;
      }
      const int r = sock_poll(fds, nfds, 50);
      if (stop.load())
        break;
      if (r > 0 && (fds[0].revents & POLLIN))
      {
        const Sock fd = Sock(::accept(decltype(pollfd::fd)(listen_fd), nullptr, nullptr));
        if (fd >= 0)
        {
          quiet_pipe(fd);
          sock_no_wait(fd);
          {
            // A new editor replaces the old one.
            std::lock_guard<std::mutex> lock(send_mu);
            const Sock old = client_fd.exchange(fd);
            if (old >= 0)
              sock_close(old);
            outbuf.clear();
          }
          pending.clear();
          json hi = {{"t", "hi"}, {"host", host}};
          if (synth)
            hi["synth"] = 1;
          send(hi.dump());
          queue("{\"t\":\"hello\"}");
        }
      }
      if (nfds > 1 && fds[1].revents & (POLLIN | POLLHUP | POLLERR))
      {
        std::vector<std::string> lines;
        if (!read_lines(cfd, pending, lines))
        {
          std::lock_guard<std::mutex> lock(send_mu);
          if (client_fd.load() == cfd)
            drop_client_locked();
        }
        for (auto& l : lines)
          queue(std::move(l));
      }
      if (nfds > 1 && (fds[1].revents & POLLOUT))
      {
        std::lock_guard<std::mutex> lock(send_mu);
        if (client_fd.load() == cfd)
          flush_locked();
      }
      const auto now = std::chrono::steady_clock::now();
      if (client_fd.load() >= 0 && now - last_meter > std::chrono::milliseconds(50))
      {
        last_meter = now;
        json m = {{"t", "m"},
                  {"in", namb_instance_meter(inst, NAMB_M_IN_DB)},
                  {"out", namb_instance_meter(inst, NAMB_M_OUT_DB)},
                  {"gate", namb_instance_meter(inst, NAMB_M_GATE_DB)},
                  {"cpu", namb_instance_meter(inst, NAMB_M_CPU)},
                  {"rate", namb_instance_meter(inst, NAMB_M_RATE)},
                  {"block", namb_instance_meter(inst, NAMB_M_BLOCK)},
                  {"ds", namb_instance_meter(inst, NAMB_M_DRUM_POS)},
                  {"dt", namb_instance_meter(inst, NAMB_M_DRUM_TEMPO)},
                  {"dk", namb_instance_meter(inst, NAMB_M_DRUM_KIT)},
                  {"dh", namb_instance_meter(inst, NAMB_M_DRUM_HOST)},
                  {"th", namb_instance_meter(inst, NAMB_M_TUNER_HZ)},
                  {"tl", namb_instance_meter(inst, NAMB_M_TUNER_DB)},
                  {"mb", namb_instance_meter(inst, NAMB_M_METRO_BEAT)},
                  {"mv", namb_instance_meter(inst, NAMB_M_MIDI_VERSION)}};
        // The synth's parts, four readings each.
        json parts = json::array();
        for (int k = 0; k < 4 * NAMB_SY_PARTS; ++k)
          parts.push_back(namb_instance_meter(inst, NAMB_M_SYNTH_POS + k));
        m["sm"] = std::move(parts);
        send(m.dump(), true);
        std::vector<uint8_t> live(8192);
        const size_t n = std::min(size_t(namb_instance_pedal_live(inst, live.data(), live.size())), live.size());
        if (n > 0)
          send(json({{"t", "pl"}, {"d", std::string(live.begin(), live.begin() + long(n))}}).dump(), true);
      }
    }
  }
};

std::atomic<int> next_server{0};

double num(const json& j, const char* k)
{
  return j.contains(k) && j[k].is_number() ? j[k].get<double>() : 0.0;
}

} // namespace

extern "C" {

// ---------------------------------------------------------------------------
// Editor side.

int32_t namb_link_connect(const uint8_t* path, size_t len)
{
  if (client != nullptr)
    return 0;
  const std::string p(reinterpret_cast<const char*>(path), len);
  sockaddr_un addr;
  if (!sock_address(p, addr))
    return -1;
  const Sock fd = sock_open();
  if (fd < 0)
    return -1;
  quiet_pipe(fd);
  if (::connect(decltype(pollfd::fd)(fd), reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0)
  {
    sock_close(fd);
    return -1;
  }
  client = new Client();
  client->fd = fd;
  for (auto& m : client->meters)
    m.store(0.0);
  client->meters[NAMB_M_IN_DB].store(-180.0);
  client->meters[NAMB_M_DRUM_POS].store(-1.0);
  for (int part = 0; part < NAMB_SY_PARTS; ++part)
    client->meters[NAMB_M_SYNTH_POS + part * 4].store(-1.0);
  client->meters[NAMB_M_OUT_DB].store(-180.0);
  client->reader = std::thread([c = client] {
    std::string pending;
    while (!c->closed.load())
    {
      std::vector<std::string> lines;
      if (!read_lines(c->fd, pending, lines))
      {
        c->closed.store(true);
        break;
      }
      for (auto& l : lines)
      {
        // Meters skip the queue: the UI only ever wants the latest. (Keys come sorted, so a
        // meter line starts with its first reading.)
        if (l.rfind("{\"block\"", 0) == 0)
        {
          try
          {
            const json m = json::parse(l);
            c->meters[NAMB_M_IN_DB].store(num(m, "in"));
            c->meters[NAMB_M_OUT_DB].store(num(m, "out"));
            c->meters[NAMB_M_GATE_DB].store(num(m, "gate"));
            c->meters[NAMB_M_CPU].store(num(m, "cpu"));
            c->meters[NAMB_M_RATE].store(num(m, "rate"));
            c->meters[NAMB_M_BLOCK].store(num(m, "block"));
            c->meters[NAMB_M_DRUM_POS].store(m.contains("ds") ? num(m, "ds") : -1.0);
            c->meters[NAMB_M_DRUM_TEMPO].store(num(m, "dt"));
            c->meters[NAMB_M_DRUM_KIT].store(num(m, "dk"));
            c->meters[NAMB_M_DRUM_HOST].store(num(m, "dh"));
            c->meters[NAMB_M_TUNER_HZ].store(num(m, "th"));
            c->meters[NAMB_M_TUNER_DB].store(m.contains("tl") ? num(m, "tl") : -120.0);
            c->meters[NAMB_M_METRO_BEAT].store(m.contains("mb") ? num(m, "mb") : -1.0);
            c->meters[NAMB_M_MIDI_VERSION].store(m.contains("mv") ? num(m, "mv") : 0.0);
            if (const auto sm = m.find("sm"); sm != m.end() && sm->is_array())
              for (size_t k = 0; k < std::min<size_t>(sm->size(), 4 * NAMB_SY_PARTS); ++k)
                if ((*sm)[k].is_number())
                  c->meters[NAMB_M_SYNTH_POS + k].store((*sm)[k].get<double>());
          }
          catch (...)
          {
          }
          continue;
        }
        // So does the watched pedal.
        if (l.rfind("{\"d\":\"", 0) == 0)
        {
          const json m = json::parse(l, nullptr, false);
          if (m.is_object() && m.value("t", "") == "pl")
          {
            std::lock_guard<std::mutex> lock(c->in_mu);
            c->live = m.value("d", "");
          }
          continue;
        }
        std::lock_guard<std::mutex> lock(c->in_mu);
        c->inbox.push_back(std::move(l));
      }
    }
  });
  client->reader.detach();
  return 0;
}

int32_t namb_linked(void) { return client != nullptr ? 1 : 0; }

uint64_t namb_link_arg(uint8_t* buf, size_t cap)
{
  // The plugin opens its editor as: NAM Blood --link <socket path>
  std::vector<std::string> args;
#ifdef __APPLE__
  const int argc = *_NSGetArgc();
  char** argv = *_NSGetArgv();
  for (int i = 0; i < argc; ++i)
    args.emplace_back(argv[i]);
#elif defined(_WIN32)
  int argc = 0;
  if (LPWSTR* argv = ::CommandLineToArgvW(::GetCommandLineW(), &argc))
  {
    for (int i = 0; i < argc; ++i)
      args.push_back(namb_paths::narrow(argv[i]));
    ::LocalFree(argv);
  }
#else
  std::ifstream cmdline("/proc/self/cmdline", std::ios::binary);
  for (std::string a; std::getline(cmdline, a, '\0');)
    args.push_back(a);
#endif
  for (size_t i = 1; i + 1 < args.size(); ++i)
    if (args[i] == "--link")
    {
      const std::string p = args[i + 1];
      if (buf != nullptr && cap > 0)
        std::memcpy(buf, p.data(), std::min(cap, p.size()));
      return p.size();
    }
  return 0;
}

int32_t namb_link_poll(void)
{
  if (client == nullptr)
    return 0;
  std::deque<std::string> got;
  {
    std::lock_guard<std::mutex> lock(client->in_mu);
    got.swap(client->inbox);
  }
  int32_t bits = 0;
  applying = true;
  for (const auto& line : got)
  {
    try
    {
      const json m = json::parse(line);
      const std::string t = m.value("t", "");
      if (t == "state" && m.contains("rig"))
      {
        const std::string rig = m["rig"].dump();
        if (namb_state_apply(reinterpret_cast<const uint8_t*>(rig.data()), rig.size()) == 0)
        {
          namb_history_reset();
          bits |= 1;
        }
      }
      else if (t == "p")
      {
        namb_set_param(int32_t(num(m, "id")), num(m, "v"));
        bits |= 1;
      }
      else if (t == "sy" && m.contains("synth"))
      {
        const std::string d = m["synth"].dump();
        if (namb_synth_state_apply(reinterpret_cast<const uint8_t*>(d.data()), d.size()) == 0)
          bits |= 8;
      }
      else if (t == "hi")
      {
        client->host = m.value("host", "");
        client->synth = int(num(m, "synth")) != 0;
      }
      else if (t == "front")
        bits |= 4;
      else if (t == "pc")
        namb_midi_queue_preset(int32_t(num(m, "v")));
    }
    catch (...)
    {
    }
  }
  applying = false;
  if (client->closed.load())
    bits |= 2;
  return bits;
}

void namb_link_note(int32_t kind, int32_t a, int32_t b, double value)
{
  if (client == nullptr || applying)
    return;
  switch (kind)
  {
    case NAMB_LINK_PARAM: client_send(json({{"t", "p"}, {"id", a}, {"v", value}}).dump()); break;
    case NAMB_LINK_BLOCK: client_send(json({{"t", "b"}, {"i", a}, {"p", b}, {"v", value}}).dump()); break;
    case NAMB_LINK_ROUTE: client_send(json({{"t", "r"}, {"id", a}, {"v", value}}).dump()); break;
    case NAMB_LINK_STATE: client_send(state_line()); break;
    case NAMB_LINK_DRUMS: client_send(drums_line()); break;
    case NAMB_LINK_SYNTH: client_send(synth_line()); break;
    case NAMB_LINK_SYNTH_NOTE: client_send(json({{"t", "sn"}, {"p", a}, {"part", b}}).dump()); break;
    case NAMB_LINK_SYNTH_KEY: client_send(json({{"t", "sk"}, {"n", a}, {"v", b}, {"part", int(value)}}).dump()); break;
    case NAMB_LINK_DRUM_FILL: client_send("{\"t\":\"f\"}"); break;
    case NAMB_LINK_DRUM_HIT: client_send(json({{"t", "h"}, {"l", a}, {"v", b}}).dump()); break;
    case NAMB_LINK_MIDI: client_send("{\"t\":\"mr\"}"); break;
    case NAMB_LINK_SOUNDS: client_send("{\"t\":\"ks\"}"); break;
    case NAMB_LINK_PEDAL:
    {
      std::vector<uint8_t> d(size_t(namb_pedal_text(a, nullptr, 0)));
      namb_pedal_text(a, d.data(), d.size());
      client_send(json({{"t", "pd"}, {"i", a}, {"d", std::string(d.begin(), d.end())}}).dump(-1, ' ', false, json::error_handler_t::replace));
      break;
    }
    case NAMB_LINK_WATCH: client_send(json({{"t", "pw"}, {"i", a}}).dump()); break;
    case NAMB_LINK_RIFF: client_send(json({{"t", "rf"}, {"i", a}}).dump()); break;
    case NAMB_LINK_MIDI_LEARN: client_send(json({{"t", "ml"}, {"target", a}}).dump()); break;
    default: break;
  }
}

int32_t namb_link_remote_meter(int32_t id, double* out)
{
  if (client == nullptr || id < 0 || id >= NAMB_M_COUNT)
    return 0;
  if (id >= NAMB_M_SYNTH_POS && id < NAMB_M_SYNTH_POS + 4 * NAMB_SY_PARTS)
  {
    *out = client->meters[id].load();
    return 1;
  }
  switch (id)
  {
    case NAMB_M_IN_DB:
    case NAMB_M_OUT_DB:
    case NAMB_M_GATE_DB:
    case NAMB_M_CPU:
    case NAMB_M_RATE:
    case NAMB_M_BLOCK:
    case NAMB_M_DRUM_POS:
    case NAMB_M_DRUM_TEMPO:
    case NAMB_M_DRUM_KIT:
    case NAMB_M_DRUM_HOST:
    case NAMB_M_TUNER_HZ:
    case NAMB_M_TUNER_DB: *out = client->meters[id].load(); return 1;
    case NAMB_M_METRO_BEAT: *out = client->meters[id].load(); return 1;
    case NAMB_M_MIDI_VERSION: *out = client->meters[id].load(); return 1;
    default: *out = 0.0; return 1;
  }
}

int64_t namb_link_remote_live(uint8_t* buf, size_t cap)
{
  if (client == nullptr)
    return -1;
  std::lock_guard<std::mutex> lock(client->in_mu);
  if (buf != nullptr && cap > 0)
    std::memcpy(buf, client->live.data(), std::min(cap, client->live.size()));
  return int64_t(client->live.size());
}

int32_t namb_link_wants_synth(void) { return client != nullptr && client->synth ? 1 : 0; }

uint64_t namb_link_host(uint8_t* buf, size_t cap)
{
  if (client == nullptr)
    return 0;
  const std::string& h = client->host;
  if (buf != nullptr && cap > 0)
    std::memcpy(buf, h.data(), std::min(cap, h.size()));
  return h.size();
}

// ---------------------------------------------------------------------------
// Plugin side.

void* namb_link_serve(void* inst, void (*wake)(void*), void* ctx, const char* host_name)
{
  auto* s = new Server();
  s->inst = inst;
  s->wake = wake;
  s->ctx = ctx;
  s->host = host_name ? host_name : "";
  // The first folder a socket opens in.
  const std::string name = "namblood-" + std::to_string(process_id()) + "-" + std::to_string(next_server.fetch_add(1)) + ".sock";
  for (const std::string& dir : sock_dirs())
  {
    sockaddr_un addr;
    if (!sock_address(dir + name, addr))
      continue;
    s->path = dir + name;
    sock_unlink(s->path);
    s->listen_fd = sock_open();
    if (s->listen_fd < 0)
      break;
    const auto fd = decltype(pollfd::fd)(s->listen_fd);
    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0 && ::listen(fd, 2) == 0)
      break;
    sock_close(s->listen_fd);
    s->listen_fd = -1;
  }
  if (s->listen_fd < 0)
  {
    delete s;
    return nullptr;
  }
  s->th = std::thread([s] { s->run(); });
  return s;
}

void namb_link_close(void* srv)
{
  auto* s = static_cast<Server*>(srv);
  if (s == nullptr)
    return;
  s->stop.store(true);
  if (s->th.joinable())
    s->th.join();
  const Sock fd = s->client_fd.exchange(-1);
  if (fd >= 0)
    sock_close(fd); // the editor sees the link close and quits
  sock_close(s->listen_fd);
  sock_unlink(s->path);
  delete s;
}

uint64_t namb_link_path(void* srv, uint8_t* buf, size_t cap)
{
  auto* s = static_cast<Server*>(srv);
  if (s == nullptr)
    return 0;
  if (buf != nullptr && cap > 0)
    std::memcpy(buf, s->path.data(), std::min(cap, s->path.size()));
  return s->path.size();
}

int32_t namb_link_clients(void* srv)
{
  auto* s = static_cast<Server*>(srv);
  return s && s->client_fd.load() >= 0 ? 1 : 0;
}

int32_t namb_link_pump(void* srv)
{
  auto* s = static_cast<Server*>(srv);
  if (s == nullptr)
    return 0;
  std::deque<std::string> got;
  {
    std::lock_guard<std::mutex> lock(s->in_mu);
    got.swap(s->inbox);
  }
  if (got.empty())
    return 0;
  void* was = namb_instance_current();
  namb_instance_use(s->inst);
  int32_t bits = 0;
  // What the plugin applies is never sent on, even when an editor shares the process.
  const bool was_applying = applying;
  applying = true;
  for (const auto& line : got)
  {
    try
    {
      const json m = json::parse(line);
      const std::string t = m.value("t", "");
      if (t == "hello")
      {
        namb_riff(-1); // an editor before this one may have left one playing
        s->send(state_line());
      }
      else if (t == "pd")
      {
        const std::string d = m.value("d", "");
        if (namb_pedal_set(int32_t(num(m, "i")), reinterpret_cast<const uint8_t*>(d.data()), d.size()) == 0)
          bits |= 2;
      }
      else if (t == "pw")
        namb_pedal_watch(int32_t(num(m, "i")));
      else if (t == "rf")
        namb_riff(int32_t(num(m, "i")));
      else if (t == "p")
      {
        namb_set_param(int32_t(num(m, "id")), num(m, "v"));
        bits |= 1;
      }
      else if (t == "b")
        namb_block_set(int32_t(num(m, "i")), int32_t(num(m, "p")), num(m, "v"));
      else if (t == "r")
        namb_route_set(int32_t(num(m, "id")), num(m, "v"));
      else if (t == "d" && m.contains("drums"))
      {
        const std::string d = m["drums"].dump();
        if (namb_drum_state_apply(reinterpret_cast<const uint8_t*>(d.data()), d.size()) == 0)
          bits |= 2;
      }
      else if (t == "sy" && m.contains("synth"))
      {
        const std::string d = m["synth"].dump();
        if (namb_synth_state_apply(reinterpret_cast<const uint8_t*>(d.data()), d.size()) == 0)
          bits |= 3;
      }
      else if (t == "sk")
      {
        namb_synth_part(int32_t(num(m, "part"))); // the one picked in the editor
        namb_synth_key(int32_t(num(m, "n")), int32_t(num(m, "v")));
      }
      else if (t == "sn")
      {
        namb_synth_part(int32_t(num(m, "part")));
        namb_synth_play_note(int32_t(num(m, "p")));
      }
      else if (t == "f")
        namb_drum_fill();
      else if (t == "h")
        namb_drum_hit(int32_t(num(m, "l")), int32_t(num(m, "v")));
      else if (t == "mr")
        namb_midi_reload();
      else if (t == "ks")
        namb_drum_sounds_reload();
      else if (t == "ml")
        namb_midi_learn(int32_t(num(m, "target")));
      else if (t == "state" && m.contains("rig"))
      {
        const std::string rig = m["rig"].dump();
        if (namb_state_apply(reinterpret_cast<const uint8_t*>(rig.data()), rig.size()) == 0)
          bits |= 3;
      }
    }
    catch (...)
    {
    }
  }
  applying = was_applying;
  namb_instance_use(was);
  return bits;
}

void namb_link_push_state(void* srv)
{
  auto* s = static_cast<Server*>(srv);
  if (s == nullptr || s->client_fd.load() < 0)
    return;
  void* was = namb_instance_current();
  namb_instance_use(s->inst);
  s->send(state_line());
  namb_instance_use(was);
}

// The synth alone, when what was played by hand has gone into its loop.
void namb_link_push_synth(void* srv)
{
  auto* s = static_cast<Server*>(srv);
  if (s == nullptr || s->client_fd.load() < 0)
    return;
  void* was = namb_instance_current();
  namb_instance_use(s->inst);
  s->send(synth_line());
  namb_instance_use(was);
}

// The plugin is the synth instrument: its editor opens on the synth.
void namb_link_set_synth(void* srv)
{
  if (auto* s = static_cast<Server*>(srv))
    s->synth = true;
}

void namb_link_push_param(void* srv, int32_t id, double value)
{
  auto* s = static_cast<Server*>(srv);
  if (s != nullptr)
    s->send(json({{"t", "p"}, {"id", id}, {"v", value}}).dump());
}

void namb_link_push_preset(void* srv, int32_t preset)
{
  auto* s = static_cast<Server*>(srv);
  if (s != nullptr)
    s->send(json({{"t", "pc"}, {"v", preset}}).dump());
}

void namb_link_front(void* srv)
{
  auto* s = static_cast<Server*>(srv);
  if (s != nullptr)
    s->send("{\"t\":\"front\"}");
}

} // extern "C"

