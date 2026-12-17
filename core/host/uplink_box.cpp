// The host box: the Uplink core behind a small POSIX TCP server, with the
// `test` driver. It is for tests on a computer, never for the device. CI runs
// the Rust client against it (client/tests/against_core.rs).
//
//   uplink-box [--port <n>] [--state-dir <dir>] [--speed <bytes/s>] [--name <s>]
//
// The first line on stdout is `listening <port>`. Commands on stdin, one per
// line:
//   p  short press          l  long press (opens pairing)    w  wipe press
//   u  unplug the machine   c  plug it in (a test machine)
//   h  print `accepted <total> <sha256 hex>`
//   s  print the state name
//   q  quit
//
// `kill -9` and a restart with the same --state-dir model a power loss.
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sodium.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "uplink_core.h"
#include "uplink_test_driver.h"

namespace {

using namespace maker_uplink::core;

constexpr int kRcvBuf = 65536;                // protocol.md Keepalive: the receive window is at most 64 KiB
// The host keeps at most this much that the core already gave away. The rest
// stays in the core's own queue, which has the cap (256 KiB) that closes an app
// that does not read.
constexpr size_t kOutputChunk = 4096;
constexpr int kSndBuf = 16384;
constexpr size_t kMaxStateFileBytes = 1024 * 1024;
constexpr uint64_t kLingerMs = 1000;          // how long a closed socket is drained

// Random ------------------------------------------------------------------------

class SodiumRandom final : public Random {
 public:
  void fill(uint8_t *out, size_t len) override { randombytes_buf(out, len); }
};

// Slots -------------------------------------------------------------------------

class HeapSlots final : public SlotMemory {
 public:
  explicit HeapSlots(size_t bytes) : bytes_(bytes), a_(bytes), b_(bytes) {}
  uint8_t *slot(size_t index) override { return index == 0 ? a_.data() : b_.data(); }
  size_t slot_bytes() const override { return bytes_; }

 private:
  size_t bytes_;
  std::vector<uint8_t> a_, b_;
};

// Store -------------------------------------------------------------------------
//
// One file `state.bin`: "MUBX", version 1, the fields of Persisted (numbers
// little-endian, strings as a u32 length and the bytes), then the SHA-256 of
// everything before it. It is written to a temp file, synced, and renamed over
// the old file, so a kill -9 leaves the old file or the new one, never half.

class Writer {
 public:
  void u8(uint8_t v) { out.push_back(v); }
  void u32(uint32_t v) {
    for (int i = 0; i < 4; i++) out.push_back(static_cast<uint8_t>(v >> (8 * i)));
  }
  void u64(uint64_t v) {
    for (int i = 0; i < 8; i++) out.push_back(static_cast<uint8_t>(v >> (8 * i)));
  }
  void bytes(const uint8_t *p, size_t n) { out.insert(out.end(), p, p + n); }
  void str(const std::string &s) {
    u32(static_cast<uint32_t>(s.size()));
    bytes(reinterpret_cast<const uint8_t *>(s.data()), s.size());
  }
  std::vector<uint8_t> out;
};

class Reader {
 public:
  Reader(const uint8_t *p, size_t n) : p_(p), n_(n) {}
  bool ok() const { return ok_; }
  size_t left() const { return n_ - pos_; }
  uint8_t u8() { return take(1) ? p_[pos_ - 1] : 0; }
  uint32_t u32() {
    if (!take(4)) return 0;
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) v |= static_cast<uint32_t>(p_[pos_ - 4 + i]) << (8 * i);
    return v;
  }
  uint64_t u64() {
    if (!take(8)) return 0;
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v |= static_cast<uint64_t>(p_[pos_ - 8 + i]) << (8 * i);
    return v;
  }
  void bytes(uint8_t *out, size_t n) {
    if (take(n)) std::memcpy(out, p_ + pos_ - n, n);
  }
  std::string str() {
    const uint32_t n = u32();
    if (!ok_ || n > left()) {
      ok_ = false;
      return {};
    }
    std::string s(reinterpret_cast<const char *>(p_ + pos_), n);
    pos_ += n;
    return s;
  }
  bool flag() {
    const uint8_t v = u8();
    if (v > 1) ok_ = false;
    return v == 1;
  }

 private:
  bool take(size_t n) {
    if (!ok_ || n > left()) {
      ok_ = false;
      return false;
    }
    pos_ += n;
    return true;
  }
  const uint8_t *p_;
  size_t n_;
  size_t pos_ = 0;
  bool ok_ = true;
};

constexpr uint8_t kMagic[4] = {'M', 'U', 'B', 'X'};
constexpr uint8_t kFileVersion = 1;

std::vector<uint8_t> serialize(const Persisted &p) {
  Writer w;
  w.bytes(kMagic, 4);
  w.u8(kFileVersion);
  w.u32(static_cast<uint32_t>(p.keys.size()));
  for (const StoredKey &k : p.keys) {
    w.bytes(k.key_id.data(), k.key_id.size());
    w.bytes(k.key.data(), k.key.size());
    w.str(k.app_name);
  }
  w.u8(p.run ? 1 : 0);
  if (p.run) {
    const StoredRun &r = *p.run;
    w.str(r.run_id);
    w.str(r.run_name);
    w.u64(r.size);
    w.u32(r.chunks);
    w.u8(static_cast<uint8_t>(r.state));
    w.str(r.reason);
    w.u8(r.started ? 1 : 0);
    w.u8(r.replug_seen ? 1 : 0);
  }
  w.u8(p.hold ? 1 : 0);
  if (p.hold) {
    w.str(p.hold->holder_id);
    w.str(p.hold->job_id);
    w.str(p.hold->job_name);
    w.str(p.hold->holder_name);
  }
  uint8_t sum[crypto_hash_sha256_BYTES];
  crypto_hash_sha256(sum, w.out.data(), w.out.size());
  w.bytes(sum, sizeof sum);
  return w.out;
}

bool parse(const std::vector<uint8_t> &file, Persisted &out) {
  if (file.size() < 5 + crypto_hash_sha256_BYTES) return false;
  const size_t body = file.size() - crypto_hash_sha256_BYTES;
  uint8_t sum[crypto_hash_sha256_BYTES];
  crypto_hash_sha256(sum, file.data(), body);
  if (sodium_memcmp(sum, file.data() + body, sizeof sum) != 0) return false;
  Reader r(file.data(), body);
  uint8_t magic[4];
  r.bytes(magic, 4);
  if (std::memcmp(magic, kMagic, 4) != 0 || r.u8() != kFileVersion) return false;
  Persisted p;
  const uint32_t keys = r.u32();
  if (keys > Persisted::kMaxKeys) return false;
  for (uint32_t i = 0; i < keys; i++) {
    StoredKey k;
    r.bytes(k.key_id.data(), k.key_id.size());
    r.bytes(k.key.data(), k.key.size());
    k.app_name = r.str();
    p.keys.push_back(std::move(k));
  }
  if (r.flag()) {
    StoredRun run;
    run.run_id = r.str();
    run.run_name = r.str();
    run.size = r.u64();
    run.chunks = r.u32();
    const uint8_t state = r.u8();
    if (state > static_cast<uint8_t>(BoxState::Stopped)) return false;
    run.state = static_cast<BoxState>(state);
    run.reason = r.str();
    run.started = r.flag();
    run.replug_seen = r.flag();
    p.run = std::move(run);
  }
  if (r.flag()) {
    StoredHold h;
    h.holder_id = r.str();
    h.job_id = r.str();
    h.job_name = r.str();
    h.holder_name = r.str();
    p.hold = std::move(h);
  }
  if (!r.ok() || r.left() != 0) return false;
  out = std::move(p);
  return true;
}

class FileStore final : public Store {
 public:
  // An empty dir keeps nothing on disk.
  explicit FileStore(std::string dir) : dir_(std::move(dir)) {}

  // A missing file is an empty state. A file that does not parse is also an
  // empty state (false: the core starts clean).
  bool load(Persisted &out) override {
    out = Persisted{};
    if (dir_.empty()) return true;
    FILE *f = std::fopen(path().c_str(), "rb");
    if (f == nullptr) {
      if (errno == ENOENT) return true;
      std::fprintf(stderr, "uplink-box: cannot read the state file: %s\n", std::strerror(errno));
      return false;
    }
    std::vector<uint8_t> file;
    uint8_t buf[4096];
    size_t n;
    bool too_big = false;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) {
      file.insert(file.end(), buf, buf + n);
      if (file.size() > kMaxStateFileBytes) {
        too_big = true;
        break;
      }
    }
    const bool read_error = std::ferror(f) != 0;
    std::fclose(f);
    if (!too_big && !read_error && parse(file, out)) return true;
    out = Persisted{};
    std::fprintf(stderr, "uplink-box: state file is damaged, starting empty\n");
    return false;
  }

  bool save(const Persisted &p) override {
    if (dir_.empty()) return true;
    const std::vector<uint8_t> file = serialize(p);
    const std::string tmp = path() + ".tmp";
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return false;
    size_t done = 0;
    bool ok = true;
    while (done < file.size()) {
      const ssize_t n = ::write(fd, file.data() + done, file.size() - done);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) {
        ok = false;
        break;
      }
      done += static_cast<size_t>(n);
    }
    ok = ok && ::fsync(fd) == 0;
    ::close(fd);
    if (!ok || ::rename(tmp.c_str(), path().c_str()) != 0) {
      ::unlink(tmp.c_str());
      return false;
    }
    const int dfd = ::open(dir_.c_str(), O_RDONLY);
    if (dfd >= 0) {
      ::fsync(dfd);
      ::close(dfd);
    }
    return true;
  }

 private:
  std::string path() const { return dir_ + "/state.bin"; }
  std::string dir_;
};

// Network -----------------------------------------------------------------------

uint64_t now_ms() {
  static const auto start = std::chrono::steady_clock::now();
  return static_cast<uint64_t>(
             std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count()) +
         1;
}

struct Conn {
  int fd;
  ConnId id;
  std::vector<uint8_t> pending;  // taken from the core, not yet written
  size_t pending_off = 0;
};

struct Lingering {
  int fd;
  uint64_t until_ms;
};

void set_nonblocking(int fd) {
  const int flags = ::fcntl(fd, F_GETFL, 0);
  ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

class Box {
 public:
  Box(const Config &config, uint64_t bytes_per_second, const std::string &state_dir)
      : driver_(bytes_per_second), store_(state_dir), slots_(config.slot_bytes),
        core_(config, driver_, store_, random_, slots_, now_ms()) {}

  int listen_on(uint16_t port) {
    listener_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listener_ < 0) return -1;
    const int one = 1;
    ::setsockopt(listener_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    // Before listen, so the window is announced small from the first SYN.
    const int rcv = kRcvBuf;
    ::setsockopt(listener_, SOL_SOCKET, SO_RCVBUF, &rcv, sizeof rcv);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);
    if (::bind(listener_, reinterpret_cast<sockaddr *>(&addr), sizeof addr) != 0) return -1;
    if (::listen(listener_, 8) != 0) return -1;
    set_nonblocking(listener_);
    socklen_t len = sizeof addr;
    ::getsockname(listener_, reinterpret_cast<sockaddr *>(&addr), &len);
    return ntohs(addr.sin_port);
  }

  void plug() { core_.on_machine_connected(MachineInfo{0x0b4d, 0x0000, "test"}, now_ms()); }

  int run() {
    std::string line;
    bool stdin_open = true;
    uint64_t last_tick = 0;
    for (;;) {
      std::vector<pollfd> fds;
      const size_t conn_count = conns_.size();
      fds.push_back({stdin_open ? 0 : -1, POLLIN, 0});
      fds.push_back({listener_, POLLIN, 0});
      for (const Conn &c : conns_) {
        fds.push_back({c.fd, static_cast<short>(POLLIN | (c.pending_off < c.pending.size() ? POLLOUT : 0)), 0});
      }
      for (const Lingering &l : lingering_) fds.push_back({l.fd, POLLIN, 0});
      // While a run streams the core feeds the plotter on every tick, and the
      // test machine takes a few KiB per millisecond.
      const BoxState st = core_.snapshot().state.state;
      const int timeout = (st == BoxState::Running || st == BoxState::Sent || st == BoxState::Stalled) ? 1 : 10;
      ::poll(fds.data(), fds.size(), timeout);

      if (fds[0].revents & (POLLIN | POLLHUP)) {
        char buf[256];
        const ssize_t n = ::read(0, buf, sizeof buf);
        if (n <= 0) return 0;  // stdin closed: the test is gone
        for (ssize_t i = 0; i < n; i++) {
          if (buf[i] == '\n') {
            if (!command(line)) return 0;
            line.clear();
          } else {
            line.push_back(buf[i]);
          }
        }
      }
      if (fds[1].revents & POLLIN) accept_all();
      // Read what is there.
      for (size_t i = 0; i < conn_count; i++) {
        if (fds[2 + i].revents & (POLLIN | POLLERR | POLLHUP)) read_from(conns_[i]);
      }
      reap_lingering();
      const uint64_t t = now_ms();
      if (t != last_tick || timeout == 10) {
        core_.tick(t);
        last_tick = t;
      }
      service();
    }
  }

 private:
  void accept_all() {
    for (;;) {
      const int fd = ::accept(listener_, nullptr, nullptr);
      if (fd < 0) return;
      set_nonblocking(fd);
      const int one = 1;
      ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
      // A small send buffer, like the device's: an app that does not read
      // fills it soon, and then the core's queue (with its cap) takes over.
      const int snd = kSndBuf;
      ::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &snd, sizeof snd);
      conns_.push_back(Conn{fd, core_.on_connect(now_ms()), {}, 0});
    }
  }

  void read_from(Conn &c) {
    uint8_t buf[65536];
    for (;;) {
      const ssize_t n = ::recv(c.fd, buf, sizeof buf, 0);
      if (n > 0) {
        core_.on_bytes(c.id, std::span<const uint8_t>(buf, static_cast<size_t>(n)), now_ms());
        if (core_.wants_close(c.id)) return;
        if (static_cast<size_t>(n) < sizeof buf) return;
        continue;
      }
      if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return;
      peer_gone_.push_back(c.id);  // closed by the peer, or an error
      return;
    }
  }

  // Writes what the core has for one connection. Gives false when the socket
  // broke.
  bool flush(Conn &c) {
    for (;;) {
      if (c.pending_off >= c.pending.size()) {
        c.pending.resize(kOutputChunk);
        const size_t n = core_.take_output(c.id, c.pending.data(), c.pending.size());
        c.pending.resize(n);
        c.pending_off = 0;
        if (n == 0) return true;
      }
      const ssize_t n = ::send(c.fd, c.pending.data() + c.pending_off, c.pending.size() - c.pending_off, 0);
      if (n > 0) {
        c.pending_off += static_cast<size_t>(n);
        // A short send means the socket is full: take no more from the core.
        if (c.pending_off < c.pending.size()) return true;
        continue;
      }
      if (n < 0 && errno == EINTR) continue;
      if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return true;
      return false;
    }
  }

  void close_conn(size_t index) {
    Conn c = std::move(conns_[index]);
    conns_.erase(conns_.begin() + static_cast<std::ptrdiff_t>(index));
    // Send what is left, say we are done, and read what the app still sends
    // for a moment. Closing with unread bytes would reset the connection and
    // could throw our last message away.
    ::shutdown(c.fd, SHUT_WR);
    lingering_.push_back(Lingering{c.fd, now_ms() + kLingerMs});
    core_.on_disconnect(c.id, now_ms());
  }

  void reap_lingering() {
    uint8_t buf[4096];
    const uint64_t t = now_ms();
    for (size_t i = 0; i < lingering_.size();) {
      bool done = t >= lingering_[i].until_ms;
      for (;;) {
        const ssize_t n = ::recv(lingering_[i].fd, buf, sizeof buf, 0);
        if (n > 0) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) break;
        done = true;
        break;
      }
      if (done) {
        ::close(lingering_[i].fd);
        lingering_.erase(lingering_.begin() + static_cast<std::ptrdiff_t>(i));
      } else {
        i++;
      }
    }
  }

  // After every event: write each connection's output, and close those the
  // core closed or the peer left.
  void service() {
    for (size_t i = 0; i < conns_.size();) {
      Conn &c = conns_[i];
      const bool gone = std::find(peer_gone_.begin(), peer_gone_.end(), c.id) != peer_gone_.end();
      bool broke = false;
      if (!gone) broke = !flush(c);
      if (gone || broke) {
        close_conn(i);
        continue;
      }
      if (core_.wants_close(c.id)) {
        // The last output goes out first. A socket that is full gets a short
        // wait, so an error message is not lost.
        for (int tries = 0; tries < 50 && c.pending_off < c.pending.size(); tries++) {
          pollfd p{c.fd, POLLOUT, 0};
          ::poll(&p, 1, 10);
          if (!flush(c)) break;
        }
        close_conn(i);
        continue;
      }
      i++;
    }
    peer_gone_.clear();
  }

  // False to quit.
  bool command(const std::string &line) {
    const uint64_t t = now_ms();
    if (line == "p") core_.on_press(Press::Short, t);
    else if (line == "l") core_.on_press(Press::Long, t);
    else if (line == "w") core_.on_press(Press::Wipe, t);
    else if (line == "u") core_.on_machine_disconnected(t);
    else if (line == "c") plug();
    else if (line == "h") {
      const auto sha = driver_.sha256();
      std::string hex;
      for (uint8_t b : sha) {
        char two[3];
        std::snprintf(two, sizeof two, "%02x", b);
        hex += two;
      }
      std::printf("accepted %llu %s\n", static_cast<unsigned long long>(driver_.total()), hex.c_str());
      std::fflush(stdout);
    } else if (line == "s") {
      std::printf("%s\n", state_name(core_.snapshot().state.state));
      std::fflush(stdout);
    } else if (line == "q") {
      return false;
    }
    service();
    return true;
  }

  TestDriver driver_;
  FileStore store_;
  SodiumRandom random_;
  HeapSlots slots_;
  Core core_;
  int listener_ = -1;
  std::vector<Conn> conns_;
  std::vector<Lingering> lingering_;
  std::vector<ConnId> peer_gone_;
};

[[noreturn]] void usage() {
  std::fprintf(stderr, "usage: uplink-box [--port <n>] [--state-dir <dir>] [--speed <bytes/s>] [--name <s>]\n");
  std::exit(2);
}

}  // namespace

int main(int argc, char **argv) {
  std::signal(SIGPIPE, SIG_IGN);
  if (sodium_init() < 0) {
    std::fprintf(stderr, "uplink-box: libsodium did not start\n");
    return 1;
  }
  long port = 6060;
  long speed = 200000;
  std::string state_dir;
  std::string name = "Test box";
  for (int i = 1; i < argc; i++) {
    const std::string a = argv[i];
    if (i + 1 >= argc) usage();
    const char *v = argv[++i];
    char *end = nullptr;
    if (a == "--port") {
      port = std::strtol(v, &end, 10);
      if (*end != '\0' || port < 0 || port > 65535) usage();
    } else if (a == "--speed") {
      speed = std::strtol(v, &end, 10);
      if (*end != '\0' || speed < 1) usage();
    } else if (a == "--state-dir") {
      state_dir = v;
    } else if (a == "--name") {
      name = v;
    } else {
      usage();
    }
  }
  Config config;
  config.box_id = "a1b2c3d4e5f6";
  config.name = name;
  config.firmware = "host";
  config.board = "host";
  Box box(config, static_cast<uint64_t>(speed), state_dir);
  const int bound = box.listen_on(static_cast<uint16_t>(port));
  if (bound < 0) {
    std::fprintf(stderr, "uplink-box: cannot listen on port %ld: %s\n", port, std::strerror(errno));
    return 1;
  }
  box.plug();
  std::printf("listening %d\n", bound);
  std::fflush(stdout);
  return box.run();
}
