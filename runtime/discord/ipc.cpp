// SPDX-License-Identifier: GPL-3.0-or-later

#include "discord/ipc.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace discord {

namespace {

constexpr u32 kMaxLength = 64 * 1024;  // Discord's own limit for a message
constexpr int kPollMs = 5;
constexpr int kWriteTimeoutMs = 500;

void put_le32(std::vector<u8>& out, u32 v) {
  for (int i = 0; i < 4; ++i) out.push_back(static_cast<u8>(v >> (8 * i)));
}

u32 get_le32(const u8* p) {
  return static_cast<u32>(p[0]) | static_cast<u32>(p[1]) << 8 | static_cast<u32>(p[2]) << 16 |
         static_cast<u32>(p[3]) << 24;
}

std::optional<Message> decode_at(const std::vector<u8>& bytes, std::size_t& pos, bool* bad) {
  if (bytes.size() - pos < 8) return std::nullopt;
  const u8* p = bytes.data() + pos;
  const u32 op = get_le32(p);
  const u32 length = get_le32(p + 4);
  if (op > static_cast<u32>(Opcode::Pong) || length > kMaxLength) {
    *bad = true;
    return std::nullopt;
  }
  if (bytes.size() - pos < 8 + std::size_t{length}) return std::nullopt;
  Message message{static_cast<Opcode>(op),
                  std::string(reinterpret_cast<const char*>(p + 8), static_cast<std::size_t>(length))};
  pos += 8 + std::size_t{length};
  return message;
}

// A byte stream to Discord with the messages framed on top.
class Stream : public Transport {
 public:
  bool connected() const override { return connected_ && !cancelled(); }

  void cancel() override {
    cancelled_.store(true, std::memory_order_release);
    on_cancel();
  }

  void write(const Message& message) override {
    if (!connected_ || cancelled()) {
      connected_ = false;
      return;
    }
    const std::vector<u8> bytes = encode(message);
    if (!send_all(bytes.data(), bytes.size())) connected_ = false;
  }

  std::optional<Message> read(int timeout_ms) override {
    using clock = std::chrono::steady_clock;
    const auto deadline = clock::now() + std::chrono::milliseconds(timeout_ms);
    for (;;) {
      if (cancelled()) {
        connected_ = false;
        return std::nullopt;
      }
      bool bad = false;
      if (auto message = decode_at(in_, in_pos_, &bad)) {
        compact_in();
        return message;
      }
      if (bad) connected_ = false;
      if (!connected_) return std::nullopt;
      const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - clock::now()).count();
      u8 buf[4096];
      const long n = receive(buf, sizeof(buf), left > 0 ? static_cast<int>(left) : 0);
      if (n < 0) connected_ = false;
      else if (n == 0 && (left <= 0 || clock::now() >= deadline)) return std::nullopt;
      else if (n > 0) in_.insert(in_.end(), buf, buf + n);
    }
  }

 protected:
  bool cancelled() const { return cancelled_.load(std::memory_order_acquire); }
  virtual void on_cancel() {}
  // Sends all of `data`; false if the connection has failed or timed out.
  virtual bool send_all(const u8* data, std::size_t size) = 0;
  // Receives what has arrived, waiting up to `timeout_ms` for something:
  // the byte count, 0 for nothing yet, or -1 if the connection has failed.
  virtual long receive(u8* buf, std::size_t size, int timeout_ms) = 0;

  bool connected_ = true;

 private:
  void compact_in() {
    if (in_pos_ >= in_.size()) {
      in_.clear();
      in_pos_ = 0;
    } else if (in_pos_ >= 4096 && in_pos_ * 2 >= in_.size()) {
      in_.erase(in_.begin(), in_.begin() + static_cast<std::ptrdiff_t>(in_pos_));
      in_pos_ = 0;
    }
  }

  std::atomic<bool> cancelled_{false};
  std::vector<u8> in_;
  std::size_t in_pos_ = 0;
};

#ifdef _WIN32

class Pipe : public Stream {
 public:
  explicit Pipe(HANDLE handle)
      : handle_(handle),
        io_event_(CreateEventW(nullptr, TRUE, FALSE, nullptr)),
        cancel_event_(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {
    if (!io_event_ || !cancel_event_) connected_ = false;
  }
  ~Pipe() override {
    CloseHandle(handle_);
    if (io_event_) CloseHandle(io_event_);
    if (cancel_event_) CloseHandle(cancel_event_);
  }

 protected:
  void on_cancel() override {
    if (cancel_event_) SetEvent(cancel_event_);
  }

  bool send_all(const u8* data, std::size_t size) override {
    if (!io_event_ || !cancel_event_) return false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kWriteTimeoutMs);
    while (size) {
      if (cancelled()) return false;
      const auto left =
          std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
      if (left <= 0) return false;
      ResetEvent(io_event_);
      OVERLAPPED ov{};
      ov.hEvent = io_event_;
      DWORD written = 0;
      const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(size, 64 * 1024));
      if (!WriteFile(handle_, data, chunk, nullptr, &ov)) {
        if (GetLastError() != ERROR_IO_PENDING) return false;
        HANDLE waits[2] = {io_event_, cancel_event_};
        const DWORD w = WaitForMultipleObjects(2, waits, FALSE, static_cast<DWORD>(left));
        if (w != WAIT_OBJECT_0) {
          CancelIoEx(handle_, &ov);
          GetOverlappedResult(handle_, &ov, &written, TRUE);
          return false;
        }
      }
      if (!GetOverlappedResult(handle_, &ov, &written, TRUE) || written == 0) return false;
      data += written, size -= written;
    }
    return true;
  }

  long receive(u8* buf, std::size_t size, int timeout_ms) override {
    if (!io_event_ || !cancel_event_) return -1;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    for (;;) {
      if (cancelled()) return -1;
      DWORD available = 0;
      if (!PeekNamedPipe(handle_, nullptr, 0, nullptr, &available, nullptr)) return -1;
      if (available) {
        ResetEvent(io_event_);
        OVERLAPPED ov{};
        ov.hEvent = io_event_;
        DWORD got = 0;
        const DWORD want = static_cast<DWORD>(std::min<std::size_t>(size, available));
        if (!ReadFile(handle_, buf, want, nullptr, &ov)) {
          if (GetLastError() != ERROR_IO_PENDING) return -1;
          HANDLE waits[2] = {io_event_, cancel_event_};
          const DWORD w = WaitForMultipleObjects(2, waits, FALSE, static_cast<DWORD>(kWriteTimeoutMs));
          if (w != WAIT_OBJECT_0) {
            CancelIoEx(handle_, &ov);
            GetOverlappedResult(handle_, &ov, &got, TRUE);
            return -1;
          }
        }
        if (!GetOverlappedResult(handle_, &ov, &got, TRUE)) return -1;
        return static_cast<long>(got);
      }
      const auto left =
          std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
      if (left <= 0) return 0;
      const DWORD step = static_cast<DWORD>(std::min<long long>(left, kPollMs));
      if (WaitForSingleObject(cancel_event_, step) == WAIT_OBJECT_0) return -1;
    }
  }

 private:
  HANDLE handle_;
  HANDLE io_event_;
  HANDLE cancel_event_;
};

#else

class Socket : public Stream {
 public:
  explicit Socket(int fd) : fd_(fd) {}
  ~Socket() override { ::close(fd_); }

 protected:
  bool send_all(const u8* data, std::size_t size) override {
#ifdef MSG_NOSIGNAL
    constexpr int kFlags = MSG_NOSIGNAL;
#else
    constexpr int kFlags = 0;  // SO_NOSIGPIPE is set instead
#endif
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kWriteTimeoutMs);
    while (size) {
      if (cancelled()) return false;
      const ssize_t n = ::send(fd_, data, size, kFlags);
      if (n > 0) {
        data += n, size -= static_cast<std::size_t>(n);
        continue;
      }
      if (n == 0) return false;
      if (errno == EINTR) continue;
      if (errno != EAGAIN && errno != EWOULDBLOCK) return false;
      const auto left =
          std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
      if (left <= 0) return false;
      pollfd p{fd_, POLLOUT, 0};
      int ready;
      do ready = ::poll(&p, 1, static_cast<int>(std::min<long long>(left, kPollMs)));
      while (ready < 0 && errno == EINTR);
      if (ready < 0) return false;
      if (ready > 0 && (p.revents & (POLLERR | POLLHUP | POLLNVAL))) return false;
    }
    return true;
  }

  long receive(u8* buf, std::size_t size, int timeout_ms) override {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    for (;;) {
      if (cancelled()) return -1;
      const auto left =
          std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
      const int step = left > 0 ? static_cast<int>(std::min<long long>(left, kPollMs)) : 0;
      pollfd p{fd_, POLLIN, 0};
      int ready;
      do ready = ::poll(&p, 1, step);
      while (ready < 0 && errno == EINTR);
      if (ready < 0) return -1;
      if (ready == 0) {
        if (left <= 0) return 0;
        continue;
      }
      const ssize_t n = ::recv(fd_, buf, size, 0);
      if (n > 0) return static_cast<long>(n);
      if (n == 0) return -1;  // Discord closed the connection
      if (errno == EINTR) continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK) {
        if (left <= 0) return 0;
        continue;
      }
      return -1;
    }
  }

 private:
  int fd_;
};

#endif

}  // namespace

std::vector<u8> encode(const Message& message) {
  std::vector<u8> out;
  out.reserve(8 + message.json.size());
  put_le32(out, static_cast<u32>(message.op));
  put_le32(out, static_cast<u32>(message.json.size()));
  out.insert(out.end(), message.json.begin(), message.json.end());
  return out;
}

std::optional<Message> decode(std::vector<u8>& bytes, bool* bad) {
  std::size_t pos = 0;
  auto message = decode_at(bytes, pos, bad);
  if (message) bytes.erase(bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(pos));
  return message;
}

std::unique_ptr<Transport> connect_local() {
#ifdef _WIN32
  for (int i = 0; i < 10; ++i) {
    const std::wstring name = L"\\\\.\\pipe\\discord-ipc-" + std::to_wstring(i);
    HANDLE h = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                           FILE_FLAG_OVERLAPPED, nullptr);
    if (h != INVALID_HANDLE_VALUE) return std::make_unique<Pipe>(h);
  }
#else
  // Where Discord puts its socket: the runtime directory, else the temporary
  // one; inside them, the Flatpak's or the Snap's directory for those builds.
  std::vector<std::string> dirs;
  auto add_dir = [&](const char* raw) {
    if (!raw || !*raw) return;
    std::string dir(raw);
    while (dir.size() > 1 && dir.back() == '/') dir.pop_back();
    if (std::find(dirs.begin(), dirs.end(), dir) == dirs.end()) dirs.push_back(std::move(dir));
  };
  for (const char* var : {"XDG_RUNTIME_DIR", "TMPDIR", "TMP", "TEMP"}) add_dir(std::getenv(var));
  add_dir("/tmp");

  for (const std::string& dir : dirs) {
    struct stat st {};
    if (::stat(dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) continue;
    for (const char* sub : {"", "/app/com.discordapp.Discord", "/snap.discord"}) {
      const std::string base = *sub ? dir + sub : dir;
      if (*sub && (::stat(base.c_str(), &st) != 0 || !S_ISDIR(st.st_mode))) continue;
      for (int i = 0; i < 10; ++i) {
        const std::string path = base + "/discord-ipc-" + std::to_string(i);
        if (::access(path.c_str(), F_OK) != 0) continue;
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        if (path.size() >= sizeof(addr.sun_path)) continue;
        std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
        const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd < 0) return nullptr;
        ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
        ::fcntl(fd, F_SETFD, FD_CLOEXEC);
#ifdef SO_NOSIGPIPE
        const int on = 1;
        ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
#endif
        int r = ::connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr));
        if (r != 0 && (errno == EINPROGRESS || errno == EAGAIN || errno == EINTR)) {
          pollfd p{fd, POLLOUT, 0};
          int pr;
          do pr = ::poll(&p, 1, 100);
          while (pr < 0 && errno == EINTR);
          if (pr > 0 && !(p.revents & (POLLERR | POLLHUP | POLLNVAL))) {
            int so_err = 0;
            socklen_t slen = sizeof(so_err);
            if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) == 0 && so_err == 0) r = 0;
          }
        }
        if (r == 0) return std::make_unique<Socket>(fd);
        ::close(fd);
      }
    }
  }
#endif
  return nullptr;
}

}  // namespace discord
