#include "session/zenz_local_socket_client.h"

#include <cstdint>
#include <string>

#include "absl/time/clock.h"
#include "absl/time/time.h"

#if !defined(_WIN32)
#include <spawn.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <vector>

#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

extern char** environ;
#endif  // !_WIN32

namespace mozc {
namespace session {
namespace {

constexpr uint32_t kZenzWireMagic = 0x315A4E5A;  // "ZNZ1"
constexpr uint16_t kZenzWireVersion = 1;
constexpr uint16_t kZenzWireKindRequest = 1;
constexpr uint16_t kZenzWireKindResponse = 2;

#pragma pack(push, 1)
struct ZenzWireRequestHeader {
  uint32_t magic;
  uint16_t version;
  uint16_t kind;
  uint32_t generation;
  uint32_t timeout_msec;
  uint32_t max_output_chars;
  uint32_t prompt_size;
};

struct ZenzWireResponseHeader {
  uint32_t magic;
  uint16_t version;
  uint16_t kind;
  uint32_t generation;
  uint32_t status;
  uint32_t latency_msec;
  uint32_t value_size;
  uint32_t debug_size;
};
#pragma pack(pop)

#if !defined(_WIN32)

// Resolves the AF_UNIX socket path. The user config stores a Windows-style pipe
// name by default ("\\.\pipe\..."); on POSIX we only honor an absolute path and
// otherwise fall back to a fixed per-user path under /tmp that both the client
// and the scorer compute identically.
std::string ResolveSocketPath(const std::string& configured) {
  if (!configured.empty() && configured.front() == '/') {
    return configured;
  }
  return "/tmp/mozc_zenz_scorer." + std::to_string(getuid()) + ".sock";
}

bool ReadAll(int fd, void* data, uint32_t size) {
  uint8_t* p = static_cast<uint8_t*>(data);
  uint32_t remaining = size;
  while (remaining > 0) {
    const ssize_t n = read(fd, p, remaining);
    if (n < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    if (n == 0) return false;
    p += n;
    remaining -= static_cast<uint32_t>(n);
  }
  return true;
}

bool WriteAll(int fd, const void* data, uint32_t size) {
  const uint8_t* p = static_cast<const uint8_t*>(data);
  uint32_t remaining = size;
  while (remaining > 0) {
    const ssize_t n = write(fd, p, remaining);
    if (n < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    if (n == 0) return false;
    p += n;
    remaining -= static_cast<uint32_t>(n);
  }
  return true;
}

int ConnectUnix(const std::string& path, uint32_t timeout_msec) {
  if (path.size() + 1 > sizeof(sockaddr_un{}.sun_path)) {
    return -1;
  }
  const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0) return -1;

  timeval tv = {};
  tv.tv_sec = timeout_msec / 1000;
  tv.tv_usec = (timeout_msec % 1000) * 1000;
  ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

  sockaddr_un addr = {};
  addr.sun_family = AF_UNIX;
  std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);
  if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
    ::close(fd);
    return -1;
  }
  return fd;
}

// Resolves the bundled scorer path from this process's executable location.
// On macOS mozc_server runs as MozcConverter at
//   <Outer>.app/Contents/Resources/MozcConverter.app/Contents/MacOS/MozcConverter
// and the scorer is bundled at
//   <Outer>.app/Contents/Resources/zenz/mozc_zenz_scorer .
std::string ResolveScorerPath() {
  if (const char* env = getenv("MOZC_ZENZ_SCORER"); env && *env) {
    return env;
  }
  std::string exe;
#if defined(__APPLE__)
  uint32_t size = 0;
  _NSGetExecutablePath(nullptr, &size);
  std::string buf(size, '\0');
  if (_NSGetExecutablePath(buf.data(), &size) != 0) return "";
  exe.assign(buf.c_str());
#else
  char buf[4096];
  const ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
  if (n <= 0) return "";
  buf[n] = '\0';
  exe = buf;
#endif
  // The first "/Contents/Resources/" is the outer app's Resources directory.
  const std::string marker = "/Contents/Resources/";
  const size_t pos = exe.find(marker);
  if (pos == std::string::npos) return "";
  return exe.substr(0, pos + marker.size()) + "zenz/mozc_zenz_scorer";
}

uint64_t MonotonicMsec() {
  timespec ts = {};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

// Launches the scorer at most once per throttle window. The scorer persists
// independently; it is not killed when this client disconnects.
void LaunchScorerThrottled(const std::string& socket_path) {
  static std::atomic<uint64_t> last_launch_msec{0};
  constexpr uint64_t kThrottleMsec = 2000;

  const uint64_t now = MonotonicMsec();
  uint64_t prev = last_launch_msec.load();
  if (prev != 0 && now - prev < kThrottleMsec) return;
  if (!last_launch_msec.compare_exchange_strong(prev, now)) return;

  const std::string scorer = ResolveScorerPath();
  if (scorer.empty()) return;
  struct stat st = {};
  if (stat(scorer.c_str(), &st) != 0) return;

  const char* argv[] = {scorer.c_str(), "--socket", socket_path.c_str(),
                        nullptr};

  posix_spawnattr_t attr;
  posix_spawnattr_init(&attr);
  posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP);
  posix_spawnattr_setpgroup(&attr, 0);

  pid_t pid = -1;
  posix_spawn(&pid, scorer.c_str(), nullptr, &attr,
              const_cast<char* const*>(argv), environ);
  posix_spawnattr_destroy(&attr);
}

// Connects to the scorer socket, auto-launching the scorer on cold start and
// retrying within a short budget (mirrors the Windows named-pipe client).
int OpenSocketWithAutoLaunch(const std::string& path, uint32_t timeout_msec) {
  int fd = ConnectUnix(path, timeout_msec);
  if (fd >= 0) return fd;

  LaunchScorerThrottled(path);

  constexpr uint32_t kStepMsec = 50;
  const uint32_t budget = std::max<uint32_t>(timeout_msec, kStepMsec);
  const uint32_t attempts = std::max<uint32_t>(1, budget / kStepMsec);
  for (uint32_t i = 0; i < attempts; ++i) {
    timespec ts = {static_cast<time_t>(kStepMsec / 1000),
                   static_cast<long>((kStepMsec % 1000) * 1000000L)};
    nanosleep(&ts, nullptr);
    fd = ConnectUnix(path, timeout_msec);
    if (fd >= 0) return fd;
  }
  return -1;
}

#endif  // !_WIN32

}  // namespace

bool ZenzLocalSocketClient::IsAvailable() const {
#if defined(_WIN32)
  return false;
#else
  return true;
#endif
}

ZenzLiveResponse ZenzLocalSocketClient::Convert(
    const ZenzLiveRequest& request) {
  ZenzLiveResponse response;
  response.generation = request.generation;
  response.key = request.key;

#if defined(_WIN32)
  response.ok = false;
  response.debug = "local_socket_only_supported_on_posix";
  return response;
#else
  const absl::Time start = absl::Now();

  const std::string socket_path = ResolveSocketPath(request.pipe_name);
  const uint32_t timeout_msec =
      request.timeout_msec == 0 ? 2000 : request.timeout_msec;

  const int fd = OpenSocketWithAutoLaunch(socket_path, timeout_msec);
  if (fd < 0) {
    response.ok = false;
    response.debug = "scorer_socket_connect_failed";
    return response;
  }

  ZenzWireRequestHeader header = {};
  header.magic = kZenzWireMagic;
  header.version = kZenzWireVersion;
  header.kind = kZenzWireKindRequest;
  header.generation = request.generation;
  header.timeout_msec = request.timeout_msec;
  header.max_output_chars = request.max_output_chars;
  header.prompt_size = static_cast<uint32_t>(request.prompt.size());

  bool ok = WriteAll(fd, &header, sizeof(header));
  if (ok && !request.prompt.empty()) {
    ok = WriteAll(fd, request.prompt.data(),
                  static_cast<uint32_t>(request.prompt.size()));
  }
  if (!ok) {
    ::close(fd);
    response.ok = false;
    response.debug = "socket_write_failed";
    return response;
  }

  ZenzWireResponseHeader response_header = {};
  if (!ReadAll(fd, &response_header, sizeof(response_header))) {
    ::close(fd);
    response.ok = false;
    response.debug = "socket_read_header_failed";
    return response;
  }

  if (response_header.magic != kZenzWireMagic ||
      response_header.version != kZenzWireVersion ||
      response_header.kind != kZenzWireKindResponse ||
      response_header.generation != request.generation) {
    ::close(fd);
    response.ok = false;
    response.debug = "socket_response_header_invalid";
    return response;
  }

  std::string value(response_header.value_size, '\0');
  if (response_header.value_size > 0) {
    ok = ReadAll(fd, value.data(), response_header.value_size);
  }
  std::string debug(response_header.debug_size, '\0');
  if (ok && response_header.debug_size > 0) {
    ok = ReadAll(fd, debug.data(), response_header.debug_size);
  }
  ::close(fd);

  if (!ok) {
    response.ok = false;
    response.debug = "socket_read_payload_failed";
    return response;
  }

  response.ok = response_header.status == 0;
  response.timeout = response_header.status == 2;
  response.value = std::move(value);
  response.debug = std::move(debug);
  response.latency = absl::Now() - start;
  return response;
#endif  // _WIN32
}

}  // namespace session
}  // namespace mozc
