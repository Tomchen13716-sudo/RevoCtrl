#pragma once
#include "json.hpp"
#include <cstdint>
#include <functional>
#include <map>
#include <string>

namespace rc {

class IpcClient {
public:
    using EventCb     = std::function<void(const std::string& event, const Json& data)>;
    using ReplyCb     = std::function<void(bool ok, const Json& payload, const std::string& error)>;
    using ReconnectCb = std::function<void()>;
    using WatchFdCb   = std::function<void(int fd, std::function<void()> on_readable)>;
    using UnwatchFdCb = std::function<void(int fd)>;
    using WakeupCb    = std::function<void(std::function<void()>)>;

    IpcClient() = default;
    ~IpcClient();

    IpcClient(const IpcClient&) = delete;
    IpcClient& operator=(const IpcClient&) = delete;

    // Default socket path: $REVO_CTRL_SOCK if set, else $XDG_RUNTIME_DIR/revo-ctrl.sock, else /tmp/revo-ctrl.sock.
    static std::string default_socket_path();

    void set_socket_path(const std::string& path) { socket_path_override_ = path; }

    // Wire the client socket into WindowBackend::watch_fd / unwatch_fd so reconnects auto-register.
    void set_fd_hooks(WatchFdCb watch_cb, UnwatchFdCb unwatch_cb);

    // Optional main-thread dispatcher (e.g., WindowBackend::post_wakeup).
    void set_wakeup_callback(WakeupCb cb) { wakeup_cb_ = std::move(cb); }

    bool connect_only();
    bool connect_or_spawn(const std::string& self_exe_dir);
    void disconnect();

    void set_event_callback(EventCb cb) { on_event_ = std::move(cb); }
    void set_reconnect_callback(ReconnectCb cb) { on_reconnect_ = std::move(cb); }

    uint64_t call(const std::string& cmd, Json params = Json::object(), ReplyCb cb = nullptr);

    bool is_connected() const { return fd_ >= 0; }
    int fd() const { return fd_; }

    // Called by poll() loop when fd() is readable.
    void on_readable();

private:
    std::string effective_socket_path() const;
    bool open_connection(const std::string& path);
    void handle_line(const std::string& line);
    void fail_pending(const std::string& error);
    void dispatch(std::function<void()> fn);

    int fd_ = -1;
    std::string socket_path_override_;
    std::string recv_buf_;
    std::string exe_dir_;
    uint64_t next_id_ = 1;
    std::map<uint64_t, ReplyCb> pending_;
    EventCb on_event_;
    ReconnectCb on_reconnect_;
    WatchFdCb watch_fd_cb_;
    UnwatchFdCb unwatch_fd_cb_;
    WakeupCb wakeup_cb_;
};

// Single-instance advisory file lock ($REVO_CTRL_UI_LOCK or $XDG_RUNTIME_DIR/revo-ctrl-ui.lock).
struct UiInstanceLock {
    int fd = -1;

    UiInstanceLock() = default;
    explicit UiInstanceLock(int f) : fd(f) {}
    ~UiInstanceLock();

    UiInstanceLock(UiInstanceLock&& o) noexcept;
    UiInstanceLock& operator=(UiInstanceLock&& o) noexcept;
    UiInstanceLock(const UiInstanceLock&) = delete;
    UiInstanceLock& operator=(const UiInstanceLock&) = delete;

    explicit operator bool() const { return fd >= 0; }
    void release();
};

UiInstanceLock try_acquire_ui_lock();

// Sends {"id":1,"cmd":"open_ui","mode":...} to the daemon Unix socket when another UI already holds the lock.
bool forward_open_ui(const std::string& mode = "", const std::string& socket_path = "");

} // namespace rc
