// Single-backend HTTP gateway for vLLM JSON and SSE responses.
#include <arpa/inet.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <list>
#include <memory>
#include <deque>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

namespace {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using Deadline = Clock::time_point;

constexpr std::size_t kMaxHeader = 64 * 1024;
constexpr std::size_t kMaxBody = 8 * 1024 * 1024;
constexpr auto kHealthInterval = 5s;
constexpr auto kHealthTimeout = 2s;
constexpr auto kShutdownPoll = 200ms;
constexpr std::string_view kChatCompletions = "/v1/chat/completions";
constexpr std::string_view kMessages = "/v1/messages";
static_assert(std::atomic<bool>::is_always_lock_free);
std::atomic<bool> stop_requested{false};

class Socket {
public:
    explicit Socket(int fd = -1) : fd_(fd) {}
    ~Socket() { if (fd_ >= 0) ::close(fd_); }
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
    int fd() const { return fd_; }

private:
    int fd_;
};

std::string_view trim(std::string_view value) {
    const auto first = value.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) return {};
    return value.substr(first, value.find_last_not_of(" \t\r\n") - first + 1);
}

std::string lower(std::string_view value) {
    std::string result(value);
    for (char& c : result) {
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    }
    return result;
}

bool bearer_token(std::string_view value) {
    const auto padding = value.find('=');
    const auto token = value.substr(0, padding);
    return !token.empty() &&
        token.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-._~+/") ==
            std::string_view::npos &&
        (padding == std::string_view::npos ||
         value.find_first_not_of('=', padding) == std::string_view::npos);
}

int positive_int(std::string_view value, int maximum, const char* name) {
    int result = 0;
    const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), result);
    if (error != std::errc{} || end != value.data() + value.size() || result <= 0 || result > maximum) {
        throw std::runtime_error(std::string("invalid ") + name);
    }
    return result;
}

std::chrono::milliseconds timeout_env(const char* name, int fallback_ms) {
    const char* value = std::getenv(name);
    return std::chrono::milliseconds(value ? positive_int(value, 86400000, name) : fallback_ms);
}

struct Config {
    std::string backend_host;
    sockaddr_in backend{};
    int listen_port = 8080;
    int backend_port = 8000;
    std::vector<std::string> keys;
    std::size_t max_inflight = 3;
    std::size_t queue_capacity = 9;
    std::chrono::milliseconds queue_timeout = timeout_env("LLM_GATEWAY_QUEUE_TIMEOUT_MS", 60000);
    std::chrono::milliseconds total_timeout = timeout_env("LLM_GATEWAY_TOTAL_TIMEOUT_MS", 300000);
    std::chrono::milliseconds first_byte_timeout = timeout_env("LLM_GATEWAY_FIRST_BYTE_TIMEOUT_MS", 30000);
    std::chrono::milliseconds client_timeout = timeout_env("LLM_GATEWAY_CLIENT_TIMEOUT_MS", 15000);
};

Config read_config(int argc, char** argv) {
    if (argc < 2 || argc > 5) {
        throw std::runtime_error("usage: llm_gateway <vllm-ip> [listen-port] [vllm-port] [max-inflight]");
    }
    Config config;
    config.backend_host = argv[1];
    if (argc > 2) config.listen_port = positive_int(argv[2], 65535, "listen port");
    if (argc > 3) config.backend_port = positive_int(argv[3], 65535, "vLLM port");
    if (const char* value = std::getenv("LLM_GATEWAY_MAX_INFLIGHT")) {
        config.max_inflight = static_cast<std::size_t>(positive_int(value, 65535, "LLM_GATEWAY_MAX_INFLIGHT"));
    }
    if (const char* value = std::getenv("LLM_GATEWAY_QUEUE_CAPACITY")) {
        config.queue_capacity = static_cast<std::size_t>(positive_int(value, 65535, "LLM_GATEWAY_QUEUE_CAPACITY"));
    }
    // Preserve the optional positional override used by older launch scripts.
    if (argc > 4) config.max_inflight = static_cast<std::size_t>(positive_int(argv[4], 65535, "max-inflight"));
    config.backend.sin_family = AF_INET;
    config.backend.sin_port = htons(static_cast<uint16_t>(config.backend_port));
    if (::inet_pton(AF_INET, config.backend_host.c_str(), &config.backend.sin_addr) != 1) {
        throw std::runtime_error("vLLM address must be an IPv4 address");
    }
    const char* keys = std::getenv("LLM_GATEWAY_API_KEYS");
    if (!keys || !*keys) throw std::runtime_error("LLM_GATEWAY_API_KEYS is required");
    std::string_view remaining(keys);
    for (;;) {
        const auto comma = remaining.find(',');
        const auto key = trim(remaining.substr(0, comma));
        if (!bearer_token(key)) throw std::runtime_error("invalid entry in LLM_GATEWAY_API_KEYS");
        config.keys.emplace_back(key);
        if (comma == std::string_view::npos) break;
        remaining.remove_prefix(comma + 1);
    }
    return config;
}

enum class Outcome {
    completed, unauthorized, invalid_request, queue_full, queue_timeout, total_timeout,
    first_byte_timeout, client_timeout, client_disconnected, upstream_unavailable, upstream_error,
    count
};

constexpr std::array<const char*, static_cast<std::size_t>(Outcome::count)> kOutcomeNames{
    "completed", "unauthorized", "invalid_request", "queue_full", "queue_timeout", "total_timeout",
    "first_byte_timeout", "client_timeout", "client_disconnected", "upstream_unavailable", "upstream_error"
};

enum class Health { checking, healthy, unavailable };

struct RequestInfo {
    unsigned long long id = 0;
    std::string ip, method, path, stage = "receiving", outcome;
    int port = 0, status = 0;
    long long accepted_ms = 0, queue_ms = 0, first_byte_ms = -1, duration_ms = 0;
    unsigned long long response_bytes = 0;
    Deadline start, queued;
    bool finished = false;
};
thread_local RequestInfo* current_request = nullptr;
long long elapsed_ms(Deadline start) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
}
long long wall_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}
std::string json_string(std::string_view input) {
    std::string out = "\"";
    constexpr char hex[] = "0123456789abcdef";
    for (unsigned char c : input) {
        if (c == '"' || c == '\\') { out += '\\'; out += c; }
        else if (c < 32 || c >= 127) {
            out += "\\u00"; out += hex[c >> 4]; out += hex[c & 15];
        } else out += c;
    }
    return out + "\"";
}

struct State {
    std::atomic<bool> running{true};
    std::atomic<Health> health{Health::checking};
    std::array<std::atomic<unsigned long long>, kOutcomeNames.size()> outcomes{};
    std::mutex mutex;
    std::condition_variable changed;
    std::list<int> queue;
    std::size_t active = 0;
    std::size_t workers = 0;
    std::mutex history_mutex;
    std::deque<std::shared_ptr<RequestInfo>> history;
    unsigned long long sequence = 0;
    const long long instance = wall_ms();
};

void record(State& state, Outcome outcome) {
    ++state.outcomes[static_cast<std::size_t>(outcome)];
    if (current_request) {
        std::lock_guard lock(state.history_mutex);
        current_request->outcome = kOutcomeNames[static_cast<std::size_t>(outcome)];
    }
}

class RequestTrace {
    State& state_;
    std::shared_ptr<RequestInfo> info_;
public:
    RequestTrace(State& state, int client, Deadline accepted,
                 const std::string& method, std::string_view path) : state_(state) {
        std::lock_guard lock(state_.history_mutex);
        if (state_.history.size() >= 500) {
            auto it = std::find_if(state_.history.begin(), state_.history.end(),
                                   [](const auto& r) { return r->finished; });
            if (it == state_.history.end()) return;
            state_.history.erase(it);
        }
        info_ = std::make_shared<RequestInfo>();
        info_->id = ++state_.sequence;
        info_->start = accepted;
        info_->accepted_ms = wall_ms() - elapsed_ms(accepted);
        info_->method = method.substr(0, 16);
        info_->path = std::string(path.substr(0, 256));
        sockaddr_in peer{};
        socklen_t size = sizeof(peer);
        char ip[INET_ADDRSTRLEN]{};
        if (::getpeername(client, reinterpret_cast<sockaddr*>(&peer), &size) == 0) {
            ::inet_ntop(AF_INET, &peer.sin_addr, ip, sizeof(ip));
            info_->ip = ip;
            info_->port = ntohs(peer.sin_port);
        }
        state_.history.push_back(info_);
        current_request = info_.get();
    }
    ~RequestTrace() {
        if (!info_) return;
        std::lock_guard lock(state_.history_mutex);
        info_->duration_ms = elapsed_ms(info_->start);
        if (info_->stage == "queued") info_->queue_ms = elapsed_ms(info_->queued);
        info_->finished = true;
        info_->stage = "finished";
        if (info_->outcome.empty()) info_->outcome = "client_disconnected";
        current_request = nullptr;
    }
};

std::string snapshot(State& state, const Config& config) {
    std::ostringstream out;
    out << "{\"instance\":" << json_string(std::to_string(state.instance))
        << ",\"backend\":" << json_string(config.backend_host + ":" + std::to_string(config.backend_port))
        << ",\"health\":" << json_string(state.health == Health::healthy ? "healthy" :
                                         state.health == Health::checking ? "checking" : "unavailable");
    {
        std::lock_guard lock(state.mutex);
        out << ",\"active\":" << state.active << ",\"queue\":" << state.queue.size()
            << ",\"capacity\":" << config.queue_capacity << ",\"max_inflight\":" << config.max_inflight;
    }
    out << ",\"outcomes\":{";
    for (std::size_t i = 0; i < kOutcomeNames.size(); ++i) {
        if (i) out << ',';
        out << json_string(kOutcomeNames[i]) << ':' << state.outcomes[i].load();
    }
    out << "},\"requests\":[";
    std::lock_guard lock(state.history_mutex);
    bool comma = false;
    for (auto it = state.history.rbegin(); it != state.history.rend(); ++it) {
        const auto& r = **it;
        if (comma) out << ',';
        comma = true;
        out << "{\"id\":" << json_string(std::to_string(r.id))
            << ",\"ip\":" << json_string(r.ip) << ",\"port\":" << r.port
            << ",\"method\":" << json_string(r.method) << ",\"path\":" << json_string(r.path)
            << ",\"stage\":" << json_string(r.stage) << ",\"outcome\":" << json_string(r.outcome)
            << ",\"status\":" << r.status << ",\"accepted_ms\":" << r.accepted_ms
            << ",\"duration_ms\":" << (r.finished ? r.duration_ms : elapsed_ms(r.start))
            << ",\"queue_ms\":" << (r.stage == "queued" ? elapsed_ms(r.queued) : r.queue_ms)
            << ",\"first_byte_ms\":" << r.first_byte_ms
            << ",\"response_bytes\":" << r.response_bytes << ",\"finished\":" << (r.finished ? "true" : "false") << '}';
    }
    return out.str() + "]}";
}

enum class Io { ok, timeout, closed, error, client_closed };

bool disconnected(short events) {
    return events & (POLLERR | POLLHUP | POLLRDHUP | POLLNVAL);
}

Io wait_io(State& state, int fd, short events, Deadline deadline, int client = -1) {
    while (state.running) {
        const auto remaining = deadline - Clock::now();
        if (remaining <= Clock::duration::zero()) return Io::timeout;
        const auto wait = std::min(kShutdownPoll, std::chrono::ceil<std::chrono::milliseconds>(remaining));
        pollfd fds[]{{fd, events, 0}, {client, POLLRDHUP, 0}};
        const int ready = ::poll(fds, 2, static_cast<int>(wait.count()));
        if (ready < 0) {
            if (errno == EINTR) continue;
            return Io::error;
        }
        if (Clock::now() >= deadline) return Io::timeout;
        if (events == POLLOUT && disconnected(fds[1].revents)) return Io::client_closed;
        if (fds[0].revents & events) return Io::ok;
        if (fds[0].revents & (POLLERR | POLLNVAL)) return Io::error;
        if (disconnected(fds[0].revents)) return Io::closed;
        if (disconnected(fds[1].revents)) return Io::client_closed;
    }
    return Io::closed;
}

Io send_all(State& state, int fd, std::string_view bytes, Deadline deadline, int client = -1) {
    while (!bytes.empty()) {
        const Io ready = wait_io(state, fd, POLLOUT, deadline, client);
        if (ready != Io::ok) return ready;
        const ssize_t written = ::send(fd, bytes.data(), bytes.size(), MSG_NOSIGNAL);
        if (written > 0) {
            bytes.remove_prefix(static_cast<std::size_t>(written));
        } else if (written == 0 || (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)) {
            return Io::error;
        }
    }
    return Io::ok;
}

Io receive(State& state, int fd, char* buffer, std::size_t size, ssize_t& count,
           Deadline deadline, int client = -1) {
    for (;;) {
        const Io ready = wait_io(state, fd, POLLIN, deadline, client);
        if (ready != Io::ok) return ready;
        count = ::recv(fd, buffer, size, 0);
        if (count > 0) return Io::ok;
        if (count == 0) return Io::closed;
        if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) return Io::error;
    }
}

void respond(State& state, const Config& config, int fd, std::string_view status,
             std::string_view body, std::string_view type = "application/json",
             std::string_view extra = {}) {
    if (current_request) {
        std::lock_guard lock(state.history_mutex);
        int code = 0;
        std::from_chars(status.data(), status.data() + std::min<std::size_t>(3, status.size()), code);
        current_request->status = code;
    }
    const std::string response = "HTTP/1.1 " + std::string(status) + "\r\nContent-Type: " +
        std::string(type) + "\r\nContent-Length: " + std::to_string(body.size()) +
        "\r\nConnection: close\r\n" + std::string(extra) + "\r\n" + std::string(body);
    send_all(state, fd, response, Clock::now() + config.client_timeout);
}

void fail(State& state, const Config& config, int client, Outcome outcome,
          std::string_view status, std::string_view message, std::string_view extra = {}) {
    record(state, outcome);
    respond(state, config, client, status,
            "{\"error\":{\"message\":\"" + std::string(message) + "\"}}", "application/json", extra);
}

struct Request {
    std::string method;
    std::string target;
    std::string authorization;
    std::optional<std::string> api_key;
    std::optional<std::string> anthropic_version;
    std::optional<std::string> anthropic_beta;
    std::string content_type = "application/json";
    std::size_t content_length = 0;
    std::string body;
    bool expect_continue = false;
};

bool parse_headers(std::string_view headers, Request& request) {
    const auto end = headers.find("\r\n");
    std::istringstream line{std::string(headers.substr(0, end))};
    std::string version, extra;
    if (!(line >> request.method >> request.target >> version) || line >> extra ||
        (version != "HTTP/1.1" && version != "HTTP/1.0")) return false;
    if (end == std::string_view::npos) return true;
    headers.remove_prefix(end + 2);
    bool has_length = false;
    bool has_auth = false;
    while (!headers.empty()) {
        const auto next = headers.find("\r\n");
        const auto header = headers.substr(0, next);
        const auto colon = header.find(':');
        if (colon == 0 || colon == std::string_view::npos) return false;
        const auto name = lower(header.substr(0, colon));
        if (name.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789!#$%&'*+-.^_`|~") !=
            std::string::npos) return false;
        const auto raw_value = header.substr(colon + 1);
        for (unsigned char c : raw_value) {
            if ((c < 32 && c != '\t') || c == 127) return false;
        }
        const auto value = trim(raw_value);
        if (name == "transfer-encoding") return false;
        if (name == "content-length") {
            if (has_length || value.empty()) return false;
            has_length = true;
            const auto [last, error] = std::from_chars(value.data(), value.data() + value.size(),
                                                       request.content_length);
            if (error != std::errc{} || last != value.data() + value.size() ||
                request.content_length > kMaxBody) return false;
        } else if (name == "authorization") {
            if (has_auth) return false;
            has_auth = true;
            request.authorization = value;
        } else if (name == "x-api-key") {
            if (request.api_key) return false;
            request.api_key.emplace(value);
        } else if (name == "anthropic-version") {
        } else if (name == "anthropic-beta") {
            if (request.anthropic_beta) return false;
            request.anthropic_beta.emplace(value);
            if (request.anthropic_version) return false;
        } else if (name == "anthropic-beta") {
            if (request.anthropic_beta) return false;
            request.anthropic_beta.emplace(value);
            request.anthropic_version.emplace(value);
        } else if (name == "anthropic-beta") {
            if (request.anthropic_beta) return false;
            request.anthropic_beta.emplace(value);
        } else if (name == "content-type") {
            request.content_type = value;
        } else if (name == "expect") {
            if (lower(value) != "100-continue") return false;
            request.expect_continue = true;
        }
        if (next == std::string_view::npos) break;
        headers.remove_prefix(next + 2);
    }
    return true;
}

Io read_headers(State& state, int client, Request& request, Deadline deadline) {
    std::string bytes;
    char buffer[8192];
    for (;;) {
        const auto end = bytes.find("\r\n\r\n");
        if (end != std::string::npos) {
            if (end + 4 > kMaxHeader || !parse_headers(std::string_view(bytes).substr(0, end), request)) {
                return Io::error;
            }
            request.body = bytes.substr(end + 4, request.content_length);
            return Io::ok;
        }
        if (bytes.size() >= kMaxHeader) return Io::error;
        ssize_t count = 0;
        const Io result = receive(state, client, buffer, sizeof(buffer), count, deadline);
        if (result != Io::ok) return result;
        bytes.append(buffer, static_cast<std::size_t>(count));
    }
}

Io read_body(State& state, int client, Request& request, Deadline deadline) {
    if (request.expect_continue && request.body.size() < request.content_length) {
        const Io result = send_all(state, client, "HTTP/1.1 100 Continue\r\n\r\n", deadline);
        if (result != Io::ok) return result;
    }
    char buffer[8192];
    while (request.body.size() < request.content_length) {
        ssize_t count = 0;
        const auto size = std::min(sizeof(buffer), request.content_length - request.body.size());
        const Io result = receive(state, client, buffer, size, count, deadline);
        if (result != Io::ok) return result;
        request.body.append(buffer, static_cast<std::size_t>(count));
    }
    return Io::ok;
}

bool matches_api_key(const Config& config, std::string_view token) {
    if (!bearer_token(token)) return false;
    unsigned matched = 0;
    for (const auto& key : config.keys) {
        if (key.size() != token.size()) continue;
        unsigned difference = 0;
        for (std::size_t i = 0; i < key.size(); ++i) difference |= key[i] ^ token[i];
        matched |= (difference == 0);
    }
    return matched != 0;
}

bool authorized(const Config& config, const Request& request) {
    if (request.api_key && matches_api_key(config, *request.api_key)) return true;
    const std::string_view header = request.authorization;
    return header.size() >= 8 && lower(header.substr(0, 7)) == "bearer " &&
        matches_api_key(config, trim(header.substr(7)));
}

enum class Admission { admitted, full, timeout, closed };

Admission admit(State& state, const Config& config, int client, Deadline deadline) {
    std::unique_lock lock(state.mutex);
    if (!state.running) return Admission::closed;
    if (state.active < config.max_inflight && state.queue.empty()) {
        ++state.active;
        return Admission::admitted;
    }
    if (state.queue.size() >= config.queue_capacity) return Admission::full;
    if (current_request) {
        std::lock_guard history_lock(state.history_mutex);
        current_request->stage = "queued";
        current_request->queued = Clock::now();
    }
    const auto position = state.queue.insert(state.queue.end(), client);
    Admission result = Admission::closed;
    while (state.running) {
        pollfd fd{client, POLLRDHUP, 0};
        if (::poll(&fd, 1, 0) > 0 && disconnected(fd.revents)) break;
        const auto now = Clock::now();
        if (now >= deadline) {
            result = Admission::timeout;
            break;
        }
        if (state.active < config.max_inflight && position == state.queue.begin()) {
            ++state.active;
            result = Admission::admitted;
            break;
        }
        state.changed.wait_until(lock, std::min(deadline, now + kShutdownPoll));
    }
    if (current_request) {
        std::lock_guard history_lock(state.history_mutex);
        current_request->queue_ms = elapsed_ms(current_request->queued);
    }
    state.queue.erase(position);
    state.changed.notify_all();
    return result;
}

class InferenceSlot {
public:
    explicit InferenceSlot(State& state) : state_(state) {}
    ~InferenceSlot() {
        std::lock_guard lock(state_.mutex);
        --state_.active;
        state_.changed.notify_all();
    }
    InferenceSlot(const InferenceSlot&) = delete;
    InferenceSlot& operator=(const InferenceSlot&) = delete;

private:
    State& state_;
};

Io connect_backend(State& state, int fd, const Config& config, Deadline deadline, int client = -1) {
    if (fd < 0) return Io::error;
    if (::connect(fd, reinterpret_cast<const sockaddr*>(&config.backend), sizeof(config.backend)) == 0) {
        return Io::ok;
    }
    if (errno != EINPROGRESS && errno != EINTR) return Io::error;
    const Io ready = wait_io(state, fd, POLLOUT, deadline, client);
    if (ready != Io::ok) return ready;
    int error = 0;
    socklen_t size = sizeof(error);
    return ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &size) == 0 && error == 0
        ? Io::ok : Io::error;
}

std::string host_header(const Config& config) {
    return config.backend_host + ":" + std::to_string(config.backend_port);
}

Outcome relay(State& state, const Config& config, int client, const Request& request,
              Deadline total, bool& started) {
    const auto now = Clock::now();
    if (now >= total) return Outcome::total_timeout;
    const auto first = std::min(total, now + config.first_byte_timeout);
    const auto first_timeout = first == total ? Outcome::total_timeout : Outcome::first_byte_timeout;
    const Socket backend(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
    Io result = connect_backend(state, backend.fd(), config, first, client);
    if (result == Io::timeout) return first_timeout;
    if (result == Io::client_closed) return Outcome::client_disconnected;
    if (result != Io::ok) return Outcome::upstream_unavailable;

    std::string outbound = "POST " + request.target + " HTTP/1.1\r\nHost: " + host_header(config) +
        "\r\nContent-Type: " + request.content_type + "\r\nContent-Length: " +
        std::to_string(request.body.size()) + "\r\n";
    if (request.api_key) outbound += "x-api-key: " + *request.api_key + "\r\n";
    if (request.anthropic_version) outbound += "anthropic-version: " + *request.anthropic_version + "\r\n";
    if (request.anthropic_beta) outbound += "anthropic-beta: " + *request.anthropic_beta + "\r\n";
    outbound += "Connection: close\r\n\r\n";
    result = send_all(state, backend.fd(), outbound, first, client);
    if (result == Io::ok) result = send_all(state, backend.fd(), request.body, first, client);
    if (result == Io::timeout) return first_timeout;
    if (result == Io::client_closed) return Outcome::client_disconnected;
    if (result != Io::ok) return Outcome::upstream_error;

    std::string status_prefix;
    char buffer[16384];
    for (;;) {
        ssize_t count = 0;
        result = receive(state, backend.fd(), buffer, sizeof(buffer), count, started ? total : first, client);
        if (result == Io::closed && started) return Outcome::completed;
        if (result == Io::timeout) return started ? Outcome::total_timeout : first_timeout;
        if (result == Io::client_closed) return Outcome::client_disconnected;
        if (result != Io::ok) return Outcome::upstream_error;
        if (current_request) {
            std::lock_guard history_lock(state.history_mutex);
            if (!started) current_request->first_byte_ms = elapsed_ms(current_request->start);
            current_request->response_bytes += static_cast<unsigned long long>(count);
            if (current_request->status == 0 && status_prefix.size() < 1024) {
                status_prefix.append(buffer, std::min<std::size_t>(count, 1024 - status_prefix.size()));
                const auto space = status_prefix.find(' ');
                if (space != std::string::npos && status_prefix.size() >= space + 4) {
                    std::from_chars(status_prefix.data() + space + 1, status_prefix.data() + space + 4,
                                    current_request->status);
                }
            }
        }
        if (!started) {
            const std::string_view first_response(buffer, static_cast<std::size_t>(count));
            const auto line_end = first_response.find("\r\n");
            std::cerr << "gateway upstream path=" << request.target << " status="
                      << first_response.substr(0, line_end) << std::endl;
        }
        const auto write_deadline = std::min(total, Clock::now() + config.client_timeout);
        // Once a relay write is attempted, it may have sent part of the response.
        started = true;
        result = send_all(state, client, {buffer, static_cast<std::size_t>(count)}, write_deadline);
        if (result == Io::timeout) return write_deadline == total ? Outcome::total_timeout : Outcome::client_timeout;
        if (result != Io::ok) return Outcome::client_disconnected;
    }
}

Io relay_models(State& state, const Config& config, int client, Deadline deadline) {
    const Socket backend(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
    Io result = connect_backend(state, backend.fd(), config, deadline, client);
    if (result != Io::ok) return result;
    const std::string outbound = "GET /v1/models HTTP/1.1\r\nHost: " + host_header(config) +
        "\r\nConnection: close\r\n\r\n";
    result = send_all(state, backend.fd(), outbound, deadline, client);
    if (result != Io::ok) return result;
    bool received = false;
    char buffer[16384];
    for (;;) {
        ssize_t count = 0;
        result = receive(state, backend.fd(), buffer, sizeof(buffer), count, deadline, client);
        if (result == Io::closed) return received ? Io::ok : Io::error;
        if (result != Io::ok) return result;
        received = true;
        result = send_all(state, client, {buffer, static_cast<std::size_t>(count)}, deadline);
        if (result != Io::ok) return result;
    }
}

bool probe_backend(State& state, const Config& config) {
    const Socket backend(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
    const auto deadline = Clock::now() + kHealthTimeout;
    if (connect_backend(state, backend.fd(), config, deadline) != Io::ok) return false;
    const std::string request = "GET /health HTTP/1.1\r\nHost: " + host_header(config) +
        "\r\nConnection: close\r\n\r\n";
    if (send_all(state, backend.fd(), request, deadline) != Io::ok) return false;
    std::string line;
    char buffer[256];
    while (line.size() < sizeof(buffer)) {
        ssize_t count = 0;
        if (receive(state, backend.fd(), buffer, sizeof(buffer), count, deadline) != Io::ok) return false;
        line.append(buffer, static_cast<std::size_t>(count));
        const auto end = line.find("\r\n");
        if (end == std::string::npos) continue;
        std::istringstream status(line.substr(0, end));
        std::string version, code;
        return (status >> version >> code) && (version == "HTTP/1.1" || version == "HTTP/1.0") &&
            code.size() == 3 && code[0] == '2' && code.find_first_not_of("0123456789") == std::string::npos;
    }
    return false;
}

void poll_health(State& state, const Config& config) {
    while (state.running) {
        const auto next = Clock::now() + kHealthInterval;
        state.health = probe_backend(state, config) ? Health::healthy : Health::unavailable;
        std::unique_lock lock(state.mutex);
        state.changed.wait_until(lock, next, [&state] { return !state.running; });
    }
}

std::string metrics(State& state, const Config& config) {
    std::ostringstream out;
    {
        std::lock_guard lock(state.mutex);
        out << "# TYPE llm_gateway_inflight gauge\nllm_gateway_inflight " << state.active
            << "\n# TYPE llm_gateway_queue_depth gauge\nllm_gateway_queue_depth " << state.queue.size();
    }
    out << "\n# TYPE llm_gateway_max_inflight gauge\nllm_gateway_max_inflight " << config.max_inflight
        << "\n# TYPE llm_gateway_queue_capacity gauge\nllm_gateway_queue_capacity " << config.queue_capacity
        << "\n# TYPE llm_gateway_backend_up gauge\nllm_gateway_backend_up "
        << (state.health == Health::healthy)
        << "\n# TYPE llm_gateway_requests_total counter\n";
    for (std::size_t i = 0; i < kOutcomeNames.size(); ++i) {
        out << "llm_gateway_requests_total{outcome=\"" << kOutcomeNames[i] << "\"} "
            << state.outcomes[i].load() << '\n';
    }
    return out.str();
}

void handle_client(State& state, const Config& config, int client, Deadline accepted) {
    const auto client_deadline = accepted + config.client_timeout;
    Request request;
    Io result = read_headers(state, client, request, client_deadline);
    const std::string_view path = std::string_view(request.target).substr(0, request.target.find('?'));
    if (result == Io::ok && request.method == "GET") {
        if (path == "/admin/snapshot") {
            if (!authorized(config, request)) {
                respond(state, config, client, "401 Unauthorized", "{\"error\":\"API key required\"}");
            } else {
                respond(state, config, client, "200 OK", snapshot(state, config), "application/json",
                        "Cache-Control: no-store\r\n");
            }
            return;
        }
        if (path == "/v1/models") {
            const Io models = relay_models(state, config, client, client_deadline);
            if (models != Io::ok && models != Io::client_closed) {
                respond(state, config, client, "503 Service Unavailable",
                        "{\"error\":{\"message\":\"vLLM model list unavailable\"}}");
            }
            return;
        }
        if (path == "/healthz" || path == "/health") {
            const auto health = state.health.load();
            const bool healthy = health == Health::healthy;
            respond(state, config, client, healthy ? "200 OK" : "503 Service Unavailable",
                    healthy ? "{\"status\":\"ok\"}" :
                    health == Health::checking ? "{\"status\":\"checking\"}" : "{\"status\":\"unavailable\"}");
            return;
        }
        if (path == "/metrics") {
            respond(state, config, client, "200 OK", metrics(state, config), "text/plain; version=0.0.4; charset=utf-8");
            return;
        }
    }
    const RequestTrace trace(state, client, accepted, request.method, path);
    if (result == Io::ok) {
        if (request.method != "POST" || (path != kChatCompletions && path != kMessages)) {
            respond(state, config, client, "404 Not Found",
                    "{\"error\":{\"message\":\"route not found\"}}");
            return;
        }
        if (!authorized(config, request)) {
            fail(state, config, client, Outcome::unauthorized, "401 Unauthorized",
                 "valid Bearer token or x-api-key required", "WWW-Authenticate: Bearer\r\n");
            return;
        }
        result = read_body(state, client, request, client_deadline);
    }
    if (result == Io::timeout) {
        fail(state, config, client, Outcome::client_timeout, "408 Request Timeout", "client request timed out");
        return;
    }
    if (result == Io::closed) return;
    if (result != Io::ok) {
        fail(state, config, client, Outcome::invalid_request, "400 Bad Request", "invalid or oversized HTTP request");
        return;
    }

    const auto now = Clock::now();
    const auto total = now + config.total_timeout;
    const auto queue_deadline = std::min(total, now + config.queue_timeout);
    switch (admit(state, config, client, queue_deadline)) {
        case Admission::full:
            fail(state, config, client, Outcome::queue_full, "429 Too Many Requests", "inference queue full");
            return;
        case Admission::timeout:
            if (queue_deadline == total) {
                fail(state, config, client, Outcome::total_timeout, "504 Gateway Timeout", "inference timed out");
            } else {
                fail(state, config, client, Outcome::queue_timeout, "504 Gateway Timeout", "inference queue timed out");
            }
            return;
        case Admission::closed:
            record(state, Outcome::client_disconnected);
            return;
        case Admission::admitted:
            break;
    }

    if (current_request) {
        std::lock_guard lock(state.history_mutex);
        current_request->stage = "running";
    }
    bool started = false;
    Outcome outcome;
    {
        const InferenceSlot slot(state);
        outcome = relay(state, config, client, request, total, started);
    }
    if (started || outcome == Outcome::client_disconnected) {
        record(state, outcome);
        return;
    }
    switch (outcome) {
        case Outcome::first_byte_timeout:
            fail(state, config, client, outcome, "504 Gateway Timeout", "vLLM first byte timed out");
            break;
        case Outcome::total_timeout:
            fail(state, config, client, outcome, "504 Gateway Timeout", "inference timed out");
            break;
        case Outcome::upstream_unavailable:
            fail(state, config, client, outcome, "503 Service Unavailable", "vLLM backend unavailable");
            break;
        default:
            fail(state, config, client, outcome, "502 Bad Gateway", "failed to relay vLLM response");
            break;
    }
}

bool listen_on(int fd, int port) {
    if (fd < 0) return false;
    int reuse = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    address.sin_port = htons(static_cast<uint16_t>(port));
    return ::bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0 && ::listen(fd, 128) == 0;
}

void stop(int) { stop_requested.store(true, std::memory_order_relaxed); }

void serve(State& state, const Config& config, int listener) {
    while (!stop_requested) {
        pollfd incoming{listener, POLLIN, 0};
        const int ready = ::poll(&incoming, 1, static_cast<int>(kShutdownPoll.count()));
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0 || disconnected(incoming.revents)) break;
        if (ready == 0 || stop_requested) continue;
        const int client = ::accept4(listener, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
        if (client < 0) continue;
        const auto accepted = Clock::now();
        {
            std::lock_guard lock(state.mutex);
            ++state.workers;
        }
        try {
            std::thread([&state, &config, client, accepted] {
                {
                    const Socket connection(client);
                    handle_client(state, config, connection.fd(), accepted);
                }
                std::lock_guard lock(state.mutex);
                --state.workers;
                state.changed.notify_all();
            }).detach();
        } catch (const std::system_error&) {
            const Socket connection(client);
            std::lock_guard lock(state.mutex);
            --state.workers;
        }
    }
}
}  // namespace

int main(int argc, char** argv) {
    try {
        const Config config = read_config(argc, argv);
        const Socket listener(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
        if (!listen_on(listener.fd(), config.listen_port)) {
            std::perror("listen");
            return 1;
        }
        std::signal(SIGINT, stop);
        std::signal(SIGTERM, stop);
        State state;
        std::thread health(poll_health, std::ref(state), std::cref(config));
        std::cout << "llm_gateway :" << config.listen_port << " -> " << host_header(config)
                  << " (max inflight " << config.max_inflight << ", queue capacity " << config.queue_capacity << ")" << std::endl;
        serve(state, config, listener.fd());
        {
            std::lock_guard lock(state.mutex);
            state.running = false;
            state.changed.notify_all();
        }
        health.join();
        std::unique_lock lock(state.mutex);
        state.changed.wait(lock, [&state] { return state.workers == 0; });
    } catch (const std::exception& error) {
        std::cerr << "llm_gateway: " << error.what() << '\n';
        return 2;
    }
}
