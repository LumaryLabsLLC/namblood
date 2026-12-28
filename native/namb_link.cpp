// The link between a plugin instance (inside a DAW) and its editor, the NAM Blood app.
//
// One local socket per instance, one JSON message per line:
//   editor -> plugin  {"t":"p","id":N,"v":x}            a master parameter
//                     {"t":"b","i":I,"p":P,"v":x}        a block parameter
//                     {"t":"r","id":N,"v":x}            a routing value
//                     {"t":"state","rig":{...}}          the whole rig, after each finished change
//   plugin -> editor  {"t":"hi","host":"..."}            on connect, then the rig as "state"
//                     {"t":"state","rig":{...}}          the rig, when the DAW loads a project
//                     {"t":"p","id":N,"v":x}            automation moved a master parameter
//                     {"t":"m",...}                      meters, about 20 times a second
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

#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <crt_externs.h>

#include "json.hpp"

namespace
{
using nlohmann::json;

bool write_line(int fd, const std::string& line)
{
  if (fd < 0)
    return false;
  std::string out = line;
  out.push_back('\n');
  size_t off = 0;
  while (off < out.size())
  {
    const ssize_t n = ::write(fd, out.data() + off, out.size() - off);
    if (n <= 0)
      return false;
    off += size_t(n);
  }
  return true;
}

void quiet_pipe(int fd)
{
  int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
}

// Splits what arrived into lines; returns false when the peer closed.
bool read_lines(int fd, std::string& pending, std::vector<std::string>& lines)
{
  char buf[16384];
  const ssize_t n = ::read(fd, buf, sizeof(buf));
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

// ---------------------------------------------------------------------------
// Editor side.

struct Client
{
  int fd = -1;
  std::mutex send_mu, in_mu;
  std::deque<std::string> inbox;
  std::atomic<bool> closed{false};
  std::thread reader;
  std::atomic<double> meters[16];
  std::string host;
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
  int listen_fd = -1;
  std::atomic<int> client_fd{-1};
  std::mutex send_mu, in_mu;
  std::deque<std::string> inbox;
  std::atomic<bool> stop{false};
  std::thread th;

  void send(const std::string& line)
  {
    std::lock_guard<std::mutex> lock(send_mu);
    const int fd = client_fd.load();
    if (fd >= 0 && !write_line(fd, line))
    {
      ::close(fd);
      client_fd.store(-1);
    }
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
    while (!stop.load())
    {
      pollfd fds[2];
      int nfds = 0;
      fds[nfds++] = {listen_fd, POLLIN, 0};
      const int cfd = client_fd.load();
      if (cfd >= 0)
        fds[nfds++] = {cfd, POLLIN, 0};
      const int r = ::poll(fds, nfds_t(nfds), 50);
      if (stop.load())
        break;
      if (r > 0 && (fds[0].revents & POLLIN))
      {
        const int fd = ::accept(listen_fd, nullptr, nullptr);
        if (fd >= 0)
        {
          quiet_pipe(fd);
          {
            // A new editor replaces the old one.
            std::lock_guard<std::mutex> lock(send_mu);
            const int old = client_fd.exchange(fd);
            if (old >= 0)
              ::close(old);
          }
          pending.clear();
          json hi = {{"t", "hi"}, {"host", host}};
          send(hi.dump());
          queue("{\"t\":\"hello\"}");
        }
      }
      if (nfds > 1 && fds[1].revents & (POLLIN | POLLHUP | POLLERR))
      {
        std::vector<std::string> lines;
        if (!read_lines(fds[1].fd, pending, lines))
        {
          std::lock_guard<std::mutex> lock(send_mu);
          if (client_fd.load() == fds[1].fd)
          {
            ::close(fds[1].fd);
            client_fd.store(-1);
          }
        }
        for (auto& l : lines)
          queue(std::move(l));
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
                  {"block", namb_instance_meter(inst, NAMB_M_BLOCK)}};
        send(m.dump());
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
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  if (p.size() >= sizeof(addr.sun_path))
    return -1;
  std::memcpy(addr.sun_path, p.c_str(), p.size() + 1);
  const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0)
    return -1;
  quiet_pipe(fd);
  if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0)
  {
    ::close(fd);
    return -1;
  }
  client = new Client();
  client->fd = fd;
  for (auto& m : client->meters)
    m.store(0.0);
  client->meters[NAMB_M_IN_DB].store(-180.0);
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
          }
          catch (...)
          {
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
  const int argc = *_NSGetArgc();
  char** argv = *_NSGetArgv();
  for (int i = 1; i + 1 < argc; ++i)
    if (std::strcmp(argv[i], "--link") == 0)
    {
      const std::string p = argv[i + 1];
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
      else if (t == "hi")
        client->host = m.value("host", "");
      else if (t == "front")
        bits |= 4;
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
    default: break;
  }
}

int32_t namb_link_remote_meter(int32_t id, double* out)
{
  if (client == nullptr || id < 0 || id >= 16)
    return 0;
  switch (id)
  {
    case NAMB_M_IN_DB:
    case NAMB_M_OUT_DB:
    case NAMB_M_GATE_DB:
    case NAMB_M_CPU:
    case NAMB_M_RATE:
    case NAMB_M_BLOCK: *out = client->meters[id].load(); return 1;
    default: *out = 0.0; return 1;
  }
}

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
  const char* tmp = std::getenv("TMPDIR");
  std::string dir = tmp && *tmp ? tmp : "/tmp/";
  if (dir.back() != '/')
    dir.push_back('/');
  s->path = dir + "namblood-" + std::to_string(::getpid()) + "-" + std::to_string(next_server.fetch_add(1)) + ".sock";
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  if (s->path.size() >= sizeof(addr.sun_path))
    s->path = "/tmp/namblood-" + std::to_string(::getpid()) + "-" + std::to_string(next_server.fetch_add(1)) + ".sock";
  std::memcpy(addr.sun_path, s->path.c_str(), s->path.size() + 1);
  ::unlink(s->path.c_str());
  s->listen_fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
  if (s->listen_fd < 0 || ::bind(s->listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
      ::listen(s->listen_fd, 2) != 0)
  {
    if (s->listen_fd >= 0)
      ::close(s->listen_fd);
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
  const int fd = s->client_fd.exchange(-1);
  if (fd >= 0)
    ::close(fd); // the editor sees the link close and quits
  ::close(s->listen_fd);
  ::unlink(s->path.c_str());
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
        s->send(state_line());
      else if (t == "p")
      {
        namb_set_param(int32_t(num(m, "id")), num(m, "v"));
        bits |= 1;
      }
      else if (t == "b")
        namb_block_set(int32_t(num(m, "i")), int32_t(num(m, "p")), num(m, "v"));
      else if (t == "r")
        namb_route_set(int32_t(num(m, "id")), num(m, "v"));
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

void namb_link_push_param(void* srv, int32_t id, double value)
{
  auto* s = static_cast<Server*>(srv);
  if (s != nullptr)
    s->send(json({{"t", "p"}, {"id", id}, {"v", value}}).dump());
}

void namb_link_front(void* srv)
{
  auto* s = static_cast<Server*>(srv);
  if (s != nullptr)
    s->send("{\"t\":\"front\"}");
}

} // extern "C"
