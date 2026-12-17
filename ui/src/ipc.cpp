#include "ipc.hpp"
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <poll.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

namespace rc {

namespace {

int connect_unix_socket(const std::string& path, bool nonblocking) {
    if (path.empty() || path.size() >= sizeof(sockaddr_un::sun_path)) {
        return -1;
    }
    int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;

    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);

    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        int saved = errno;
        ::close(fd);
        errno = saved;
        return -1;
    }

    if (nonblocking) {
        int flags = ::fcntl(fd, F_GETFL, 0);
        if (flags >= 0) {
            ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        }
    }
    return fd;
}

bool send_all_fd(int fd, const char* data, size_t len, int timeout_ms) {
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = ::send(fd, data + sent, len - sent, MSG_NOSIGNAL);
        if (n > 0) {
            sent += static_cast<size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            pollfd pfd{};
            pfd.fd = fd;
            pfd.events = POLLOUT;
            int pr = ::poll(&pfd, 1, timeout_ms);
            if (pr <= 0) return false;
            continue;
        }
        return false;
    }
    return true;
}

void spawn_daemon_detached(const std::string& self_exe_dir) {
    std::filesystem::path dir(self_exe_dir);
    std::filesystem::path wrapper = dir.parent_path() / "revo-ctrl-daemon";
    std::filesystem::path sibling = dir / "revo-ctrl-daemon";
    std::string bin;
    if (!self_exe_dir.empty() && ::access(wrapper.c_str(), X_OK) == 0) {
        bin = wrapper.string();
    } else if (!self_exe_dir.empty() && ::access(sibling.c_str(), X_OK) == 0) {
        bin = sibling.string();
    } else {
        bin = "revo-ctrl-daemon";
    }

    pid_t pid = ::fork();
    if (pid < 0) return;
    if (pid == 0) {
        // Double-fork so daemon is reparented to init and never becomes a zombie.
        ::setsid();
        pid_t grand = ::fork();
        if (grand != 0) _exit(0);

        int devnull = ::open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            ::dup2(devnull, STDIN_FILENO);
            ::dup2(devnull, STDOUT_FILENO);
            ::dup2(devnull, STDERR_FILENO);
            if (devnull > 2) ::close(devnull);
        }
        char* const argv[] = {
            const_cast<char*>(bin.c_str()),
            const_cast<char*>("--daemon-only"),
            nullptr
        };
        ::execvp(bin.c_str(), argv);
        _exit(127);
    }
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
}

void sleep_ms(int ms) {
    timespec ts{};
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = static_cast<long>(ms % 1000) * 1000000L;
    while (::nanosleep(&ts, &ts) < 0 && errno == EINTR) {}
}

std::string runtime_base_dir() {
    const char* xdg = std::getenv("XDG_RUNTIME_DIR");
    if (xdg && *xdg) return xdg;
    uid_t uid = ::geteuid();
    if (uid == 0) {
        std::error_code ec;
        std::filesystem::create_directories("/run/revo-ctrl", ec);
        return "/run/revo-ctrl";
    }
    std::string run_user = "/run/user/" + std::to_string(uid);
    std::error_code ec;
    if (std::filesystem::is_directory(run_user, ec)) return run_user;
    const char* home = std::getenv("HOME");
    std::string fallback = (home && *home) ? (std::string(home) + "/.config/revo-ctrl") : "/run/revo-ctrl";
    std::filesystem::create_directories(fallback, ec);
    return fallback;
}

std::string default_lock_path() {
    const char* custom = std::getenv("REVO_CTRL_UI_LOCK");
    if (custom && *custom) return custom;
    return runtime_base_dir() + "/revo-ctrl-ui.lock";
}

} // namespace

std::string IpcClient::default_socket_path() {
    const char* custom = std::getenv("REVO_CTRL_SOCK");
    if (custom && *custom) return custom;
    return runtime_base_dir() + "/revo-ctrl.sock";
}

std::string IpcClient::effective_socket_path() const {
    if (!socket_path_override_.empty()) return socket_path_override_;
    return default_socket_path();
}

IpcClient::~IpcClient() {
    // Suppress callbacks during teardown.
    on_event_ = nullptr;
    on_reconnect_ = nullptr;
    wakeup_cb_ = nullptr;
    pending_.clear();
    disconnect();
}

void IpcClient::set_fd_hooks(WatchFdCb watch_cb, UnwatchFdCb unwatch_cb) {
    if (fd_ >= 0 && unwatch_fd_cb_) {
        unwatch_fd_cb_(fd_);
    }
    watch_fd_cb_ = std::move(watch_cb);
    unwatch_fd_cb_ = std::move(unwatch_cb);
    if (fd_ >= 0 && watch_fd_cb_) {
        watch_fd_cb_(fd_, [this]() { on_readable(); });
    }
}

void IpcClient::dispatch(std::function<void()> fn) {
    if (!fn) return;
    if (wakeup_cb_) {
        wakeup_cb_(std::move(fn));
    } else {
        fn();
    }
}

void IpcClient::fail_pending(const std::string& error) {
    if (pending_.empty()) return;
    auto callbacks = std::move(pending_);
    pending_.clear();
    for (auto& [_, cb] : callbacks) {
        if (cb) cb(false, Json::object(), error);
    }
}

bool IpcClient::open_connection(const std::string& path) {
    if (fd_ >= 0) return true;
    int fd = connect_unix_socket(path, true);
    if (fd < 0) {
        std::fprintf(stderr, "revo-ctrl-ui: connect to %s failed (%s)\n", path.c_str(), std::strerror(errno));
        return false;
    }
    fd_ = fd;
    if (watch_fd_cb_) {
        watch_fd_cb_(fd_, [this]() { on_readable(); });
    }
    return true;
}

void IpcClient::disconnect() {
    bool was_connected = (fd_ >= 0);
    int old_fd = fd_;
    fd_ = -1;
    if (old_fd >= 0) {
        if (unwatch_fd_cb_) unwatch_fd_cb_(old_fd);
        ::close(old_fd);
    }
    recv_buf_.clear();
    fail_pending("Daemon connection lost");
    if (was_connected && on_event_) {
        auto cb = on_event_;
        cb("disconnected", Json::object());
    }
}

bool IpcClient::connect_only() {
    return open_connection(effective_socket_path());
}

bool IpcClient::connect_or_spawn(const std::string& self_exe_dir) {
    if (!self_exe_dir.empty()) exe_dir_ = self_exe_dir;
    std::string path = effective_socket_path();
    if (open_connection(path)) return true;

    spawn_daemon_detached(exe_dir_);
    for (int attempt = 0; attempt < 40; ++attempt) {
        sleep_ms(50);
        if (open_connection(path)) return true;
    }
    return false;
}

void IpcClient::on_readable() {
    if (fd_ < 0) return;
    char buf[8192];
    bool eof_or_err = false;
    while (fd_ >= 0) {
        ssize_t n = ::recv(fd_, buf, sizeof(buf), 0);
        if (n > 0) {
            recv_buf_.append(buf, static_cast<size_t>(n));
        } else if (n == 0) {
            eof_or_err = true;
            break;
        } else {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            eof_or_err = true;
            break;
        }
    }

    size_t pos = 0;
    while (fd_ >= 0 && (pos = recv_buf_.find('\n')) != std::string::npos) {
        std::string line = recv_buf_.substr(0, pos);
        recv_buf_.erase(0, pos + 1);
        if (!line.empty()) {
            handle_line(line);
        }
    }

    if (eof_or_err && fd_ >= 0) {
        disconnect();
    }
}

void IpcClient::handle_line(const std::string& line) {
    try {
        Json msg = Json::parse(line);
        if (msg.has("event")) {
            if (on_event_) {
                auto cb = on_event_;
                std::string ev = msg["event"].as_str();
                Json data = msg["data"];
                cb(ev, data);
            }
            return;
        }
        uint64_t id = static_cast<uint64_t>(msg["id"].as_int());
        auto it = pending_.find(id);
        if (it != pending_.end()) {
            ReplyCb cb = std::move(it->second);
            pending_.erase(it);
            if (cb) {
                bool ok = msg["ok"].as_bool();
                cb(ok, msg["data"], msg["error"].as_str());
            }
        }
    } catch (...) {
    }
}

uint64_t IpcClient::call(const std::string& cmd, Json params, ReplyCb cb) {
    if (fd_ < 0 && !exe_dir_.empty() && cmd != "quit") {
        if (connect_or_spawn(exe_dir_) && on_reconnect_ && cmd != "subscribe") {
            auto rcb = on_reconnect_;
            rcb();
        }
    }
    if (fd_ < 0) {
        if (cb) {
            dispatch([cb = std::move(cb)]() {
                cb(false, Json::object(), "Daemon not connected");
            });
        }
        return 0;
    }

    uint64_t id = next_id_++;
    params["id"] = static_cast<int64_t>(id);
    params["cmd"] = cmd;
    if (cb) pending_[id] = std::move(cb);
    std::string line = params.dump() + "\n";

    if (!send_all_fd(fd_, line.data(), line.size(), 2000)) {
        disconnect();
        return 0;
    }
    return id;
}

// --- Single-instance helpers ---

UiInstanceLock::~UiInstanceLock() {
    release();
}

UiInstanceLock::UiInstanceLock(UiInstanceLock&& o) noexcept : fd(o.fd) {
    o.fd = -1;
}

UiInstanceLock& UiInstanceLock::operator=(UiInstanceLock&& o) noexcept {
    if (this != &o) {
        release();
        fd = o.fd;
        o.fd = -1;
    }
    return *this;
}

void UiInstanceLock::release() {
    if (fd >= 0) {
        ::flock(fd, LOCK_UN);
        ::close(fd);
        fd = -1;
    }
}

UiInstanceLock try_acquire_ui_lock() {
    std::string path = default_lock_path();
    int fd = ::open(path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (fd < 0) return {};
    if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
        ::close(fd);
        return {};
    }
    return UiInstanceLock(fd);
}

bool forward_open_ui(const std::string& mode, const std::string& socket_path) {
    std::string path = socket_path.empty() ? IpcClient::default_socket_path() : socket_path;
    int fd = connect_unix_socket(path, false);
    if (fd < 0) return false;

    Json req = Json::object();
    req["id"] = static_cast<int64_t>(1);
    req["cmd"] = "open_ui";
    if (!mode.empty()) {
        req["mode"] = mode;
    }
    std::string line = req.dump() + "\n";
    bool ok = send_all_fd(fd, line.data(), line.size(), 1000);
    if (ok) {
        // Wait briefly for daemon reply so the request is guaranteed processed.
        pollfd pfd{};
        pfd.fd = fd;
        pfd.events = POLLIN;
        if (::poll(&pfd, 1, 500) > 0) {
            char tmp[256];
            (void)::recv(fd, tmp, sizeof(tmp), 0);
        }
    }
    ::close(fd);
    return ok;
}

} // namespace rc
