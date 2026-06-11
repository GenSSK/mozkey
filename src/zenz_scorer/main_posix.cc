// POSIX (macOS / Linux) implementation of mozc_zenz_scorer.
//
// This mirrors the Windows scorer (main.cc) but uses POSIX transports:
//   * IPC with mozc_server: AF_UNIX stream socket (instead of a named pipe).
//   * Local inference: spawns a bundled/user llama-server (posix_spawn) and
//     talks to it over a 127.0.0.1 HTTP endpoint with a random high port and a
//     random API key.
//
// The on-wire request/response framing (ZenzWire*) is identical to the Windows
// scorer so the same protocol-level client logic applies on both platforms.
//
// This file intentionally has no Mozc/Abseil dependencies so it can also be
// built standalone with clang for quick iteration:
//   clang++ -std=c++20 -O2 main_posix.cc -o mozc_zenz_scorer

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <spawn.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

extern char** environ;

namespace {

constexpr uint32_t kZenzWireMagic = 0x315A4E5A;  // "ZNZ1"
constexpr uint16_t kZenzWireVersion = 1;
constexpr uint16_t kZenzWireKindRequest = 1;
constexpr uint16_t kZenzWireKindResponse = 2;

constexpr uint32_t kStatusOk = 0;
constexpr uint32_t kStatusError = 1;
constexpr uint32_t kStatusTimeout = 2;

constexpr int kRandomPortMin = 49152;
constexpr int kRandomPortMax = 65535;
constexpr int kApiKeyBytes = 32;
constexpr int kDefaultCtx = 256;
constexpr int kDefaultThreads = 4;
constexpr int kDefaultNPredict = 64;

// Hard caps for the wire protocol. The socket is restricted to the current
// user, but the scorer still must not trust client-provided lengths.
constexpr uint32_t kMaxPromptBytes = 8192;
constexpr uint32_t kMaxOutputChars = 256;
constexpr uint32_t kMaxRequestTimeoutMsec = 5000;
constexpr size_t kMaxHttpResponseBytes = 65536;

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

struct Options {
  std::string socket_path;
  std::string llama_server_path;
  std::string model_path;
  std::string host = "127.0.0.1";
  int port = 0;
  std::string api_key;
  int ctx = kDefaultCtx;
  int threads = kDefaultThreads;
  int n_predict = kDefaultNPredict;
};

std::atomic<bool> g_shutdown{false};
std::atomic<pid_t> g_llama_pid{-1};
std::atomic<bool> g_llama_ready{false};
std::string g_socket_path_for_cleanup;

void Debug(const std::string& message) {
  std::fprintf(stderr, "[mozc-zenz-scorer] %s\n", message.c_str());
}

uint64_t MonotonicMsec() {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
}

bool FillRandomBytes(void* buffer, size_t size) {
  if (size == 0) return true;
  // getentropy is limited to 256 bytes per call on macOS/BSD/Linux.
  uint8_t* p = static_cast<uint8_t*>(buffer);
  while (size > 0) {
    const size_t chunk = std::min<size_t>(size, 256);
    if (getentropy(p, chunk) != 0) return false;
    p += chunk;
    size -= chunk;
  }
  return true;
}

std::string HexEncode(const uint8_t* data, size_t size) {
  constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(size * 2);
  for (size_t i = 0; i < size; ++i) {
    out.push_back(kHex[(data[i] >> 4) & 0x0f]);
    out.push_back(kHex[data[i] & 0x0f]);
  }
  return out;
}

int GenerateRandomPort() {
  uint32_t value = 0;
  if (!FillRandomBytes(&value, sizeof(value))) return 0;
  constexpr int kRange = kRandomPortMax - kRandomPortMin + 1;
  return kRandomPortMin + static_cast<int>(value % kRange);
}

std::string GenerateApiKey() {
  uint8_t bytes[kApiKeyBytes];
  if (!FillRandomBytes(bytes, sizeof(bytes))) return "";
  return HexEncode(bytes, sizeof(bytes));
}

bool FileExists(const std::string& path) {
  struct stat st = {};
  return !path.empty() && stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

// ---- JSON helpers (mirror the Windows scorer) ----------------------------

void AppendUtf8(uint32_t cp, std::string* out) {
  if (cp <= 0x7F) {
    out->push_back(static_cast<char>(cp));
  } else if (cp <= 0x7FF) {
    out->push_back(static_cast<char>(0xC0 | ((cp >> 6) & 0x1F)));
    out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else if (cp <= 0xFFFF) {
    out->push_back(static_cast<char>(0xE0 | ((cp >> 12) & 0x0F)));
    out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else {
    out->push_back(static_cast<char>(0xF0 | ((cp >> 18) & 0x07)));
    out->push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
    out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  }
}

int HexValue(char c) {
  if ('0' <= c && c <= '9') return c - '0';
  if ('a' <= c && c <= 'f') return c - 'a' + 10;
  if ('A' <= c && c <= 'F') return c - 'A' + 10;
  return -1;
}

std::string JsonEscapeUtf8(const std::string& input) {
  std::string out;
  out.reserve(input.size() + 32);
  for (unsigned char c : input) {
    switch (c) {
      case '\\': out += "\\\\"; break;
      case '"': out += "\\\""; break;
      case '\b': out += "\\b"; break;
      case '\f': out += "\\f"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (c < 0x20) {
          char buf[8] = {};
          std::snprintf(buf, sizeof(buf), "\\u%04x", c);
          out += buf;
        } else {
          out.push_back(static_cast<char>(c));
        }
    }
  }
  return out;
}

bool ExtractJsonStringField(const std::string& json, const std::string& field,
                            std::string* out) {
  out->clear();
  const std::string needle = "\"" + field + "\"";
  size_t pos = json.find(needle);
  if (pos == std::string::npos) return false;
  pos = json.find(':', pos + needle.size());
  if (pos == std::string::npos) return false;
  ++pos;
  while (pos < json.size() &&
         (json[pos] == ' ' || json[pos] == '\t' || json[pos] == '\r' ||
          json[pos] == '\n')) {
    ++pos;
  }
  if (pos >= json.size() || json[pos] != '"') return false;
  ++pos;
  while (pos < json.size()) {
    const char c = json[pos++];
    if (c == '"') return true;
    if (c != '\\') {
      out->push_back(c);
      continue;
    }
    if (pos >= json.size()) return false;
    const char esc = json[pos++];
    switch (esc) {
      case '"': out->push_back('"'); break;
      case '\\': out->push_back('\\'); break;
      case '/': out->push_back('/'); break;
      case 'b': out->push_back('\b'); break;
      case 'f': out->push_back('\f'); break;
      case 'n': out->push_back('\n'); break;
      case 'r': out->push_back('\r'); break;
      case 't': out->push_back('\t'); break;
      case 'u': {
        if (pos + 4 > json.size()) return false;
        uint32_t cp = 0;
        for (int i = 0; i < 4; ++i) {
          const int v = HexValue(json[pos++]);
          if (v < 0) return false;
          cp = (cp << 4) | static_cast<uint32_t>(v);
        }
        AppendUtf8(cp, out);
        break;
      }
      default: return false;
    }
  }
  return false;
}

std::string TrimAsciiWhitespace(std::string s) {
  while (!s.empty()) {
    const unsigned char c = static_cast<unsigned char>(s.front());
    if (c != ' ' && c != '\t' && c != '\r' && c != '\n') break;
    s.erase(s.begin());
  }
  while (!s.empty()) {
    const unsigned char c = static_cast<unsigned char>(s.back());
    if (c != ' ' && c != '\t' && c != '\r' && c != '\n') break;
    s.pop_back();
  }
  return s;
}

std::string TruncateUtf8ByChars(const std::string& input, uint32_t max_chars) {
  if (max_chars == 0) return "";
  size_t pos = 0;
  uint32_t count = 0;
  while (pos < input.size() && count < max_chars) {
    const unsigned char c = static_cast<unsigned char>(input[pos]);
    size_t len = 1;
    if ((c & 0x80) == 0) {
      len = 1;
    } else if ((c & 0xE0) == 0xC0) {
      len = 2;
    } else if ((c & 0xF0) == 0xE0) {
      len = 3;
    } else if ((c & 0xF8) == 0xF0) {
      len = 4;
    } else {
      break;
    }
    if (pos + len > input.size()) break;
    pos += len;
    ++count;
  }
  return input.substr(0, pos);
}

std::string CleanGeneratedText(std::string text, uint32_t max_output_chars) {
  static const char* const kStops[] = {
      "\xEE\xB8\x80", "\xEE\xB8\x81", "\xEE\xB8\x82", "\xEE\xB8\x83",
      "\xEE\xB8\x84", "\xEE\xB8\x85", "\xEE\xB8\x86", "\xEE\xB8\x87",
      "\xEE\xB8\x88", "\xEE\xB8\x89", "\xEE\xB8\x8A", "\xEE\xB8\x8B",
      "\xEE\xB8\x8C", "\xEE\xB8\x8D", "\xEE\xB8\x8E", "\xEE\xB8\x8F",
      "<s>", "</s>", "<unk>", "<|endoftext|>", "\r", "\n"};
  size_t end = text.size();
  for (const char* marker : kStops) {
    const size_t pos = text.find(marker);
    if (pos != std::string::npos) end = std::min(end, pos);
  }
  text = TrimAsciiWhitespace(text.substr(0, end));
  if (max_output_chars > 0) text = TruncateUtf8ByChars(text, max_output_chars);
  return text;
}

// ---- byte-exact socket IO ------------------------------------------------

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

// ---- minimal HTTP/1.1 client to the local llama-server -------------------

// Opens a TCP connection to host:port with a connect/IO timeout. Returns fd or
// -1.
int ConnectLocalTcp(const std::string& host, int port, int timeout_msec) {
  const int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return -1;

  timeval tv = {};
  tv.tv_sec = timeout_msec / 1000;
  tv.tv_usec = (timeout_msec % 1000) * 1000;
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
  int one = 1;
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

  sockaddr_in addr = {};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(static_cast<uint16_t>(port));
  if (inet_pton(AF_INET, host.c_str(), &addr.sin_addr) != 1) {
    close(fd);
    return -1;
  }
  if (connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
    close(fd);
    return -1;
  }
  return fd;
}

// Sends one HTTP request and reads the full response (Connection: close).
// Returns the response body via *body, or false on error.
bool HttpRequest(const Options& options, const std::string& method,
                 const std::string& path, const std::string& json_body,
                 int timeout_msec, std::string* body, std::string* debug) {
  body->clear();
  const int fd = ConnectLocalTcp(options.host, options.port,
                                 std::max(timeout_msec, 50));
  if (fd < 0) {
    *debug = "tcp_connect_failed";
    return false;
  }

  std::string req;
  req += method + " " + path + " HTTP/1.1\r\n";
  req += "Host: " + options.host + "\r\n";
  if (!options.api_key.empty()) {
    req += "Authorization: Bearer " + options.api_key + "\r\n";
  }
  req += "Connection: close\r\n";
  if (!json_body.empty()) {
    req += "Content-Type: application/json\r\n";
    req += "Content-Length: " + std::to_string(json_body.size()) + "\r\n";
  }
  req += "\r\n";
  req += json_body;

  if (!WriteAll(fd, req.data(), static_cast<uint32_t>(req.size()))) {
    close(fd);
    *debug = "http_write_failed";
    return false;
  }

  std::string raw;
  char buf[4096];
  while (true) {
    const ssize_t n = read(fd, buf, sizeof(buf));
    if (n < 0) {
      if (errno == EINTR) continue;
      break;  // timeout or error: use what we have
    }
    if (n == 0) break;  // peer closed
    if (raw.size() + static_cast<size_t>(n) > kMaxHttpResponseBytes) {
      close(fd);
      *debug = "http_response_too_large";
      return false;
    }
    raw.append(buf, static_cast<size_t>(n));
  }
  close(fd);

  const size_t header_end = raw.find("\r\n\r\n");
  if (header_end == std::string::npos) {
    *debug = "http_no_header_end";
    return false;
  }
  // Status line check: "HTTP/1.1 200".
  const size_t sp = raw.find(' ');
  if (sp == std::string::npos || sp + 4 > raw.size()) {
    *debug = "http_bad_status_line";
    return false;
  }
  const std::string status_code = raw.substr(sp + 1, 3);
  *body = raw.substr(header_end + 4);
  if (status_code != "200") {
    *debug = "http_status_" + status_code;
    return false;
  }
  *debug = "ok";
  return true;
}

bool HttpPostCompletion(const Options& options, const std::string& prompt,
                        int timeout_msec, uint32_t max_output_chars,
                        std::string* value, std::string* debug) {
  value->clear();

  const int requested = max_output_chars > 0
                            ? static_cast<int>(max_output_chars)
                            : options.n_predict;
  const int n_predict = std::max(4, std::min(options.n_predict, requested));

  std::string body;
  body += "{";
  body += "\"prompt\":\"" + JsonEscapeUtf8(prompt) + "\",";
  body += "\"n_predict\":" + std::to_string(n_predict) + ",";
  body += "\"temperature\":0.0,";
  body += "\"top_k\":1,";
  body += "\"top_p\":1.0,";
  body += "\"stream\":false,";
  body += "\"cache_prompt\":true,";
  body +=
      "\"stop\":[\"\\uee00\",\"\\uee01\",\"\\uee02\",\"\\uee03\",\"\\uee04\","
      "\"\\uee05\",\"\\uee06\",\"\\uee07\",\"\\uee08\",\"\\uee09\",\"\\uee0a\","
      "\"\\uee0b\",\"\\uee0c\",\"\\uee0d\",\"\\uee0e\",\"\\uee0f\",\"\\n\","
      "\"\\r\"]";
  body += "}";

  std::string response;
  if (!HttpRequest(options, "POST", "/completion", body, timeout_msec,
                   &response, debug)) {
    return false;
  }

  std::string content;
  if (!ExtractJsonStringField(response, "content", &content)) {
    *debug = "content_field_not_found";
    return false;
  }
  content = CleanGeneratedText(content, max_output_chars);
  if (content.empty()) {
    *debug = "empty_content";
    return false;
  }
  *value = std::move(content);
  *debug = "ok";
  return true;
}

// ---- llama-server lifecycle ----------------------------------------------

bool LaunchLlamaServer(const Options& options, std::string* error) {
  if (!FileExists(options.llama_server_path)) {
    *error = "llama_server_not_found";
    return false;
  }
  if (!FileExists(options.model_path)) {
    *error = "model_not_found";
    return false;
  }

  const std::string port_s = std::to_string(options.port);
  const std::string ctx_s = std::to_string(options.ctx);
  const std::string threads_s = std::to_string(options.threads);

  std::vector<std::string> args = {
      options.llama_server_path,
      "-m", options.model_path,
      "-c", ctx_s,
      "-t", threads_s,
      "--host", "127.0.0.1",
      "--port", port_s,
      "--api-key", options.api_key,
      "--log-disable",
  };

  std::vector<char*> argv;
  argv.reserve(args.size() + 1);
  for (auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
  argv.push_back(nullptr);

  posix_spawnattr_t attr;
  posix_spawnattr_init(&attr);
  // Put llama-server in its own process group so signals to the scorer's group
  // (e.g. terminal Ctrl-C) do not race; the scorer kills it explicitly.
  posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP);
  posix_spawnattr_setpgroup(&attr, 0);

  pid_t pid = -1;
  const int rc = posix_spawn(&pid, options.llama_server_path.c_str(), nullptr,
                             &attr, argv.data(), environ);
  posix_spawnattr_destroy(&attr);

  if (rc != 0) {
    *error = "posix_spawn_failed_" + std::to_string(rc);
    return false;
  }
  g_llama_pid.store(pid);
  Debug("launched llama-server pid=" + std::to_string(pid) +
        " port=random api_key_bytes=" + std::to_string(options.api_key.size()));
  return true;
}

void StopLlamaServer() {
  const pid_t pid = g_llama_pid.exchange(-1);
  if (pid <= 0) return;
  kill(pid, SIGTERM);
  for (int i = 0; i < 30; ++i) {
    int status = 0;
    const pid_t r = waitpid(pid, &status, WNOHANG);
    if (r == pid || (r < 0 && errno == ECHILD)) return;
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  kill(pid, SIGKILL);
  waitpid(pid, nullptr, 0);
}

// Blocks until llama-server answers /health with 200, or the budget elapses.
bool WaitLlamaReady(const Options& options, int budget_msec) {
  if (g_llama_ready.load()) return true;
  const uint64_t start = MonotonicMsec();
  while (MonotonicMsec() - start < static_cast<uint64_t>(budget_msec)) {
    if (g_shutdown.load()) return false;
    std::string body;
    std::string debug;
    if (HttpRequest(options, "GET", "/health", "", 1000, &body, &debug)) {
      g_llama_ready.store(true);
      Debug("llama-server ready");
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
  }
  return false;
}

// ---- unix-domain request handling ----------------------------------------

void SendResponse(int fd, uint32_t generation, uint32_t status,
                  uint32_t latency_msec, const std::string& value,
                  const std::string& debug) {
  ZenzWireResponseHeader header = {};
  header.magic = kZenzWireMagic;
  header.version = kZenzWireVersion;
  header.kind = kZenzWireKindResponse;
  header.generation = generation;
  header.status = status;
  header.latency_msec = latency_msec;
  header.value_size = static_cast<uint32_t>(value.size());
  header.debug_size = static_cast<uint32_t>(debug.size());
  WriteAll(fd, &header, sizeof(header));
  if (!value.empty()) WriteAll(fd, value.data(),
                               static_cast<uint32_t>(value.size()));
  if (!debug.empty()) WriteAll(fd, debug.data(),
                               static_cast<uint32_t>(debug.size()));
}

void HandleClient(int fd, const Options& options) {
  const uint64_t start = MonotonicMsec();

  ZenzWireRequestHeader rh = {};
  if (!ReadAll(fd, &rh, sizeof(rh))) return;

  if (rh.magic != kZenzWireMagic || rh.version != kZenzWireVersion ||
      rh.kind != kZenzWireKindRequest) {
    SendResponse(fd, rh.generation, kStatusError, 0, "", "bad_request_header");
    return;
  }
  if (rh.prompt_size == 0) {
    SendResponse(fd, rh.generation, kStatusError, 0, "", "empty_prompt");
    return;
  }
  if (rh.prompt_size > kMaxPromptBytes) {
    SendResponse(fd, rh.generation, kStatusError, 0, "", "prompt_too_large");
    return;
  }

  uint32_t timeout_msec = rh.timeout_msec == 0 ? kMaxRequestTimeoutMsec
                                               : rh.timeout_msec;
  timeout_msec = std::clamp<uint32_t>(timeout_msec, 50, kMaxRequestTimeoutMsec);

  uint32_t max_output_chars =
      rh.max_output_chars == 0 ? kMaxOutputChars : rh.max_output_chars;
  max_output_chars = std::clamp<uint32_t>(max_output_chars, 1, kMaxOutputChars);

  std::string prompt(rh.prompt_size, '\0');
  if (!ReadAll(fd, prompt.data(), rh.prompt_size)) {
    SendResponse(fd, rh.generation, kStatusError, 0, "", "failed_read_prompt");
    return;
  }

  // Ensure the server is up. Use at least a short budget on cold start.
  const int ready_budget = std::max<int>(static_cast<int>(timeout_msec), 1500);
  if (!WaitLlamaReady(options, ready_budget)) {
    const uint32_t latency = static_cast<uint32_t>(MonotonicMsec() - start);
    SendResponse(fd, rh.generation, kStatusTimeout, latency, "",
                 "server_loading");
    return;
  }

  std::string value;
  std::string debug;
  if (!HttpPostCompletion(options, prompt, static_cast<int>(timeout_msec),
                          max_output_chars, &value, &debug)) {
    const uint32_t latency = static_cast<uint32_t>(MonotonicMsec() - start);
    SendResponse(fd, rh.generation, kStatusError, latency, "", debug);
    return;
  }

  const uint32_t latency = static_cast<uint32_t>(MonotonicMsec() - start);
  SendResponse(fd, rh.generation, kStatusOk, latency, value, debug);
}

int CreateListenSocket(const std::string& path, std::string* error) {
  if (path.size() + 1 > sizeof(sockaddr_un{}.sun_path)) {
    *error = "socket_path_too_long";
    return -1;
  }
  const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0) {
    *error = "socket_failed";
    return -1;
  }
  unlink(path.c_str());  // stale socket from a previous run

  sockaddr_un addr = {};
  addr.sun_family = AF_UNIX;
  std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);

  // Restrict to the current user.
  const mode_t old_umask = umask(0177);
  const int rc = bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
  umask(old_umask);
  if (rc != 0) {
    *error = "bind_failed";
    close(fd);
    return -1;
  }
  if (listen(fd, 8) != 0) {
    *error = "listen_failed";
    close(fd);
    unlink(path.c_str());
    return -1;
  }
  g_socket_path_for_cleanup = path;
  return fd;
}

void OnSignal(int) {
  g_shutdown.store(true);
  // Best-effort cleanup; async-signal-safe-ish for our purposes.
  const pid_t pid = g_llama_pid.load();
  if (pid > 0) kill(pid, SIGTERM);
  if (!g_socket_path_for_cleanup.empty()) {
    unlink(g_socket_path_for_cleanup.c_str());
  }
  _exit(0);
}

std::string DefaultSocketPath() {
  // A fixed per-user path under /tmp (not $TMPDIR, which differs between the
  // IME's launchd session and a terminal). The client computes the same path.
  return "/tmp/mozc_zenz_scorer." + std::to_string(getuid()) + ".sock";
}

// Directory containing this executable. Used to locate the bundled llama-server
// and model when their paths are not given explicitly.
std::string ExecutableDir() {
  std::string path;
#if defined(__APPLE__)
  uint32_t size = 0;
  _NSGetExecutablePath(nullptr, &size);
  std::string buf(size, '\0');
  if (_NSGetExecutablePath(buf.data(), &size) != 0) return "";
  path.assign(buf.c_str());
#else
  char buf[4096];
  const ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
  if (n <= 0) return "";
  buf[n] = '\0';
  path = buf;
#endif
  const size_t slash = path.find_last_of('/');
  return slash == std::string::npos ? "." : path.substr(0, slash);
}

bool ParseArgs(int argc, char** argv, Options* options, std::string* error) {
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    auto next = [&](std::string* out) -> bool {
      if (i + 1 >= argc) return false;
      *out = argv[++i];
      return true;
    };
    if (a == "--socket") {
      if (!next(&options->socket_path)) { *error = "--socket needs value"; return false; }
    } else if (a == "--llama-server") {
      if (!next(&options->llama_server_path)) { *error = "--llama-server needs value"; return false; }
    } else if (a == "--model") {
      if (!next(&options->model_path)) { *error = "--model needs value"; return false; }
    } else if (a == "--ctx") {
      std::string v; if (!next(&v)) { *error = "--ctx needs value"; return false; }
      options->ctx = std::clamp(std::atoi(v.c_str()), 64, 1024);
    } else if (a == "--threads") {
      std::string v; if (!next(&v)) { *error = "--threads needs value"; return false; }
      options->threads = std::clamp(std::atoi(v.c_str()), 1, 16);
    } else if (a == "--n-predict") {
      std::string v; if (!next(&v)) { *error = "--n-predict needs value"; return false; }
      options->n_predict = std::clamp(std::atoi(v.c_str()), 4, 256);
    } else if (a == "--port") {
      std::string v; if (!next(&v)) { *error = "--port needs value"; return false; }
      options->port = std::atoi(v.c_str());
    } else {
      *error = "unknown argument: " + a;
      return false;
    }
  }
  return true;
}

}  // namespace

int main(int argc, char** argv) {
  signal(SIGPIPE, SIG_IGN);
  signal(SIGINT, OnSignal);
  signal(SIGTERM, OnSignal);

  Options options;
  std::string error;
  if (!ParseArgs(argc, argv, &options, &error)) {
    Debug(error);
    return 2;
  }
  if (options.socket_path.empty()) options.socket_path = DefaultSocketPath();
  if (options.llama_server_path.empty()) {
    const char* env = getenv("MOZC_ZENZ_LLAMA_SERVER");
    if (env) options.llama_server_path = env;
  }
  if (options.model_path.empty()) {
    const char* env = getenv("MOZC_ZENZ_MODEL");
    if (env) options.model_path = env;
  }

  // Fall back to paths relative to this executable (bundled layout):
  //   <dir>/llama-server
  //   <dir>/models/zenz-v3.2-small-Q5_K_M.gguf
  const std::string exe_dir = ExecutableDir();
  if (!exe_dir.empty()) {
    if (options.llama_server_path.empty()) {
      options.llama_server_path = exe_dir + "/llama-server";
    }
    if (options.model_path.empty()) {
      options.model_path = exe_dir + "/models/zenz-v3.2-small-Q5_K_M.gguf";
    }
  }

  if (options.port == 0) options.port = GenerateRandomPort();
  options.api_key = GenerateApiKey();
  if (options.port < kRandomPortMin || options.port > kRandomPortMax ||
      options.api_key.empty()) {
    Debug("secure random initialization failed");
    return 1;
  }

  if (!LaunchLlamaServer(options, &error)) {
    Debug("launch failed: " + error);
    return 1;
  }

  // Create the listen socket immediately so clients can connect while the model
  // is still loading; per-request WaitLlamaReady handles readiness.
  const int listen_fd = CreateListenSocket(options.socket_path, &error);
  if (listen_fd < 0) {
    Debug("listen socket failed: " + error);
    StopLlamaServer();
    return 1;
  }
  Debug("listening on " + options.socket_path);

  while (!g_shutdown.load()) {
    const int client = accept(listen_fd, nullptr, nullptr);
    if (client < 0) {
      if (errno == EINTR) continue;
      break;
    }
    HandleClient(client, options);
    close(client);
  }

  close(listen_fd);
  unlink(options.socket_path.c_str());
  StopLlamaServer();
  return 0;
}
