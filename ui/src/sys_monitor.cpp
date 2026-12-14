#include "sys_monitor.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <fstream>
#include <map>
#include <pwd.h>
#include <set>
#include <signal.h>
#include <sstream>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/utsname.h>
#include <time.h>
#include <unordered_set>
#include <unistd.h>

namespace rc {

namespace {

int64_t now_mono_ms() {
    timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000LL + static_cast<int64_t>(ts.tv_nsec) / 1000000LL;
}

std::string trim_str(std::string s) {
    auto b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return "";
    auto e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

bool read_first_line(const std::string& path, std::string& out) {
    std::ifstream ifs(path);
    if (!ifs) return false;
    if (!std::getline(ifs, out)) return false;
    out = trim_str(std::move(out));
    return !out.empty();
}

std::string read_str(const std::string& path, const std::string& def = "") {
    std::string s;
    return read_first_line(path, s) ? s : def;
}

bool read_file_small(const std::string& path, char* buf, size_t cap, ssize_t& n_out) {
    n_out = 0;
    int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    ssize_t n = ::read(fd, buf, cap - 1);
    ::close(fd);
    if (n <= 0) return false;
    buf[n] = '\0';
    n_out = n;
    return true;
}

std::string read_cgroup_full(const std::string& path) {
    char buf[1024];
    ssize_t n = 0;
    if (!read_file_small(path, buf, sizeof(buf), n)) return "";
    return std::string(buf, static_cast<size_t>(n));
}

bool read_smaps_pss_kib(const std::string& path, uint64_t& pss_out) {
    char buf[1024];
    ssize_t n = 0;
    if (!read_file_small(path, buf, sizeof(buf), n)) return false;
    const char* p = std::strstr(buf, "\nPss:");
    if (!p) {
        if (std::strncmp(buf, "Pss:", 4) == 0) p = buf + 4;
        else return false;
    } else {
        p += 5;
    }
    while (*p == ' ' || *p == '\t') ++p;
    char* end = nullptr;
    unsigned long long v = std::strtoull(p, &end, 10);
    if (end == p) return false;
    pss_out = static_cast<uint64_t>(v);
    return true;
}

bool read_cgroup_cpu_usec(const std::string& unit_rel_path, uint64_t& usec_out) {
    std::string p = "/sys/fs/cgroup" + unit_rel_path + "/cpu.stat";
    char buf[512];
    ssize_t n = 0;
    if (!read_file_small(p, buf, sizeof(buf), n)) return false;
    const char* q = std::strstr(buf, "usage_usec ");
    if (!q) return false;
    q += 11;
    char* end = nullptr;
    unsigned long long v = std::strtoull(q, &end, 10);
    if (end == q) return false;
    usec_out = static_cast<uint64_t>(v);
    return true;
}

std::string extract_cgroup_v2_path(const std::string& cgroup_text) {
    std::string fallback_app;
    std::string fallback_first;
    size_t pos = 0;
    while (pos < cgroup_text.size()) {
        auto nl = cgroup_text.find('\n', pos);
        std::string line = (nl == std::string::npos) ? cgroup_text.substr(pos) : cgroup_text.substr(pos, nl - pos);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind("0::", 0) == 0) {
            return line.substr(3);
        }
        auto c1 = line.find(':');
        auto c2 = (c1 != std::string::npos) ? line.find(':', c1 + 1) : std::string::npos;
        if (c2 != std::string::npos) {
            std::string p = line.substr(c2 + 1);
            if (fallback_first.empty() && !p.empty()) fallback_first = p;
            if (fallback_app.empty() && p.find("/app.slice/") != std::string::npos) fallback_app = p;
        }
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }
    return !fallback_app.empty() ? fallback_app : fallback_first;
}

bool is_hex_uuid_suffix(const std::string& s, size_t dash_pos) {
    // Matches -xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx (37 chars total)
    if (dash_pos + 37 != s.size() || s[dash_pos] != '-') return false;
    const size_t dashes[4] = {9, 14, 19, 24};
    for (size_t i = 1; i < 37; ++i) {
        bool expect_dash = (i == dashes[0] || i == dashes[1] || i == dashes[2] || i == dashes[3]);
        char c = s[dash_pos + i];
        if (expect_dash) {
            if (c != '-') return false;
        } else if (!std::isxdigit(static_cast<unsigned char>(c))) {
            return false;
        }
    }
    return true;
}

std::string to_low_str(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string unescape_systemd_unit(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    auto hex_val = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
        if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
        return -1;
    };
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\\' && i + 3 < s.size() && s[i + 1] == 'x') {
            int hi = hex_val(s[i + 2]);
            int lo = hex_val(s[i + 3]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 3;
                continue;
            }
        }
        out.push_back(s[i]);
    }
    return out;
}

bool read_u64(const std::string& path, uint64_t& out) {
    std::string s;
    if (!read_first_line(path, s)) return false;
    char* end = nullptr;
    unsigned long long v = std::strtoull(s.c_str(), &end, 10);
    if (end == s.c_str()) return false;
    out = static_cast<uint64_t>(v);
    return true;
}

std::string symlink_basename(const std::string& path) {
    char buf[512];
    ssize_t n = ::readlink(path.c_str(), buf, sizeof(buf) - 1);
    if (n <= 0) return "";
    buf[n] = '\0';
    std::string s(buf);
    auto pos = s.find_last_of('/');
    return (pos == std::string::npos) ? s : s.substr(pos + 1);
}

std::vector<std::string> list_dir(const std::string& path) {
    std::vector<std::string> out;
    DIR* d = ::opendir(path.c_str());
    if (!d) return out;
    while (dirent* ent = ::readdir(d)) {
        if (ent->d_name[0] == '.') continue;
        out.emplace_back(ent->d_name);
    }
    ::closedir(d);
    std::sort(out.begin(), out.end());
    return out;
}

std::string pci_vendor_name(const std::string& hex) {
    std::string low = hex;
    for (char& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (low == "0x10de" || low == "10de") return "NVIDIA";
    if (low == "0x1002" || low == "1002") return "AMD";
    if (low == "0x1022" || low == "1022") return "AMD";
    if (low == "0x8086" || low == "8086") return "Intel";
    if (low == "0x10ec" || low == "10ec") return "Realtek";
    if (low == "0x14c3" || low == "14c3") return "MediaTek";
    if (low == "0x17cb" || low == "17cb") return "Qualcomm";
    if (low == "0x144d" || low == "144d") return "Samsung";
    if (low == "0x15b7" || low == "15b7") return "WD";
    if (low == "0x1987" || low == "1987") return "Phison";
    if (low == "0x2646" || low == "2646") return "Kingston";
    if (low == "0xc0a9" || low == "c0a9") return "Micron";
    return hex;
}

std::string pci_class_name(const std::string& cls_hex) {
    unsigned long code = std::strtoul(cls_hex.c_str(), nullptr, 16);
    unsigned base = (code >> 16) & 0xff;
    unsigned sub = (code >> 8) & 0xff;
    switch (base) {
        case 0x01:
            if (sub == 0x08) return "NVMe Storage";
            if (sub == 0x06) return "SATA Storage";
            return "Storage";
        case 0x02:
            if (sub == 0x00) return "Ethernet";
            if (sub == 0x80) return "Wi-Fi / Network";
            return "Network";
        case 0x03:
            if (sub == 0x00) return "VGA GPU";
            if (sub == 0x02) return "3D GPU";
            return "Display";
        case 0x04: return "Audio / Media";
        case 0x06:
            if (sub == 0x00) return "Host Bridge";
            if (sub == 0x01) return "ISA Bridge";
            if (sub == 0x04) return "PCIe Bridge";
            return "Bridge";
        case 0x08: return "System Peripheral";
        case 0x0c:
            if (sub == 0x03) return "USB Controller";
            if (sub == 0x05) return "SMBus";
            return "Serial Bus";
        case 0x0d: return "Wireless";
        default: return "PCI Device";
    }
}

} // namespace

std::string SysMonitor::format_bytes(uint64_t bytes) {
    char buf[48];
    if (bytes >= (1ULL << 40)) {
        std::snprintf(buf, sizeof(buf), "%.2f TiB", bytes / static_cast<double>(1ULL << 40));
    } else if (bytes >= (1ULL << 30)) {
        std::snprintf(buf, sizeof(buf), "%.2f GiB", bytes / static_cast<double>(1ULL << 30));
    } else if (bytes >= (1ULL << 20)) {
        std::snprintf(buf, sizeof(buf), "%.1f MiB", bytes / static_cast<double>(1ULL << 20));
    } else if (bytes >= (1ULL << 10)) {
        std::snprintf(buf, sizeof(buf), "%.0f KiB", bytes / static_cast<double>(1ULL << 10));
    } else {
        std::snprintf(buf, sizeof(buf), "%llu B", static_cast<unsigned long long>(bytes));
    }
    return buf;
}

std::string SysMonitor::format_rate(double bps) {
    if (bps < 0.0) bps = 0.0;
    char buf[48];
    if (bps >= 1024.0 * 1024.0 * 1024.0) {
        std::snprintf(buf, sizeof(buf), "%.2f GiB/s", bps / (1024.0 * 1024.0 * 1024.0));
    } else if (bps >= 1024.0 * 1024.0) {
        std::snprintf(buf, sizeof(buf), "%.2f MiB/s", bps / (1024.0 * 1024.0));
    } else if (bps >= 1024.0) {
        std::snprintf(buf, sizeof(buf), "%.1f KiB/s", bps / 1024.0);
    } else {
        std::snprintf(buf, sizeof(buf), "%.0f B/s", bps);
    }
    return buf;
}

std::string SysMonitor::format_uptime(uint64_t sec) {
    uint64_t days = sec / 86400;
    uint64_t hours = (sec % 86400) / 3600;
    uint64_t mins = (sec % 3600) / 60;
    uint64_t secs = sec % 60;
    char buf[64];
    if (days > 0) {
        std::snprintf(buf, sizeof(buf), "%llud %02llu:%02llu:%02llu",
                      static_cast<unsigned long long>(days),
                      static_cast<unsigned long long>(hours),
                      static_cast<unsigned long long>(mins),
                      static_cast<unsigned long long>(secs));
    } else {
        std::snprintf(buf, sizeof(buf), "%02llu:%02llu:%02llu",
                      static_cast<unsigned long long>(hours),
                      static_cast<unsigned long long>(mins),
                      static_cast<unsigned long long>(secs));
    }
    return buf;
}

bool SysMonitor::signal_process(int pid, int sig, std::string& err_out) {
    if (pid <= 1) {
        err_out = "Refusing to signal PID <= 1";
        return false;
    }
    if (::kill(static_cast<pid_t>(pid), sig) == 0) {
        err_out.clear();
        return true;
    }
    err_out = std::strerror(errno);
    return false;
}

bool SysMonitor::signal_app(const std::vector<int>& pids, int sig, std::string& err_out) {
    if (pids.empty()) {
        err_out = "No PIDs";
        return false;
    }
    bool any_ok = false;
    std::string last_err;
    for (int pid : pids) {
        if (pid <= 1) continue;
        if (::kill(static_cast<pid_t>(pid), sig) == 0) {
            any_ok = true;
        } else {
            last_err = std::strerror(errno);
        }
    }
    if (!any_ok) err_out = last_err.empty() ? "Failed to signal app" : last_err;
    else err_out.clear();
    return any_ok;
}

bool SysMonitor::set_process_priority(int pid, int nice_val, std::string& err_out, bool* need_root) {
    if (need_root) *need_root = false;
    if (pid <= 1) {
        err_out = "Refusing to reprioritize PID <= 1";
        return false;
    }
    nice_val = std::clamp(nice_val, -20, 19);
    if (::setpriority(PRIO_PROCESS, static_cast<id_t>(pid), nice_val) == 0) {
        err_out.clear();
        return true;
    }
    int e = errno;
    if (need_root && (e == EACCES || e == EPERM)) *need_root = true;
    err_out = std::strerror(e);
    return false;
}

bool SysMonitor::set_app_priority(const std::vector<int>& pids, int nice_val, std::string& err_out, bool* need_root) {
    if (need_root) *need_root = false;
    if (pids.empty()) {
        err_out = "No PIDs";
        return false;
    }
    nice_val = std::clamp(nice_val, -20, 19);
    bool any_ok = false;
    bool any_perm = false;
    std::string last_err;
    for (int pid : pids) {
        if (pid <= 1) continue;
        if (::setpriority(PRIO_PROCESS, static_cast<id_t>(pid), nice_val) == 0) {
            any_ok = true;
        } else {
            int e = errno;
            if (e == EACCES || e == EPERM) any_perm = true;
            last_err = std::strerror(e);
        }
    }
    if (need_root && !any_ok && any_perm) *need_root = true;
    if (!any_ok) err_out = last_err.empty() ? "Failed to set priority" : last_err;
    else err_out.clear();
    return any_ok;
}

std::string SysMonitor::resolve_icon_path(const std::string& icon_name) {
    if (icon_name.empty()) return "";
    auto exists_img = [](const std::string& p) -> bool {
        if (p.size() <= 4) return false;
        std::string ext = p.substr(p.size() - 4);
        return (ext == ".png" || ext == ".svg") && ::access(p.c_str(), R_OK) == 0;
    };
    if (icon_name.front() == '/') {
        return exists_img(icon_name) ? icon_name : "";
    }

    std::vector<std::string> theme_roots = {
        "/usr/share/icons/hicolor",
        "/usr/share/icons/Yaru",
        "/usr/share/icons/Adwaita",
        "/usr/share/icons/Papirus",
        "/var/lib/flatpak/exports/share/icons/hicolor",
    };
    if (const char* home = std::getenv("HOME"); home && *home) {
        theme_roots.insert(theme_roots.begin(), std::string(home) + "/.local/share/icons/hicolor");
        theme_roots.insert(theme_roots.begin(), std::string(home) + "/.local/share/icons/WhiteSur");
        theme_roots.push_back(std::string(home) + "/.local/share/flatpak/exports/share/icons/hicolor");
    }

    static const char* sizes[] = {
        "32x32", "48x48", "24x24", "64x64", "128x128", "256x256", "512x512", "1024x1024", "16x16"
    };
    for (const auto& root : theme_roots) {
        for (const char* sz : sizes) {
            std::string p = root + "/" + sz + "/apps/" + icon_name + ".png";
            if (::access(p.c_str(), R_OK) == 0) return p;
        }
    }
    std::string pix = "/usr/share/pixmaps/" + icon_name + ".png";
    if (::access(pix.c_str(), R_OK) == 0) return pix;

    // SVG fallbacks
    for (const auto& root : theme_roots) {
        for (const char* rel : {"/apps/scalable/", "/scalable/apps/"}) {
            std::string p = root + rel + icon_name + ".svg";
            if (::access(p.c_str(), R_OK) == 0) return p;
        }
    }
    for (const char* p_dir : {"/usr/share/icons/breeze/apps/48/", "/usr/share/icons/breeze-dark/apps/48/"}) {
        std::string p = std::string(p_dir) + icon_name + ".svg";
        if (::access(p.c_str(), R_OK) == 0) return p;
    }
    return "";
}

std::string SysMonitor::extract_app_slice_unit_path(const std::string& cgroup_text) {
    std::string cg_path = extract_cgroup_v2_path(cgroup_text);
    auto pos = cg_path.find("/app.slice/");
    if (pos == std::string::npos) return "";
    size_t start = pos + 11;
    auto end = cg_path.find('/', start);
    if (end == std::string::npos) return (start < cg_path.size()) ? cg_path : "";
    return (end > start) ? cg_path.substr(0, end) : "";
}

double SysMonitor::compute_proc_cpu_pct(bool has_prev, uint64_t prev_starttime, uint64_t prev_jiffies,
                                        uint64_t cur_starttime, uint64_t cur_jiffies,
                                        uint64_t delta_cpu_total, bool has_prev_tick,
                                        double prev_uptime_sec, long clk_tck) {
    if (delta_cpu_total == 0) return 0.0;
    uint64_t dp = 0;
    if (has_prev && prev_starttime == cur_starttime) {
        if (cur_jiffies >= prev_jiffies) dp = cur_jiffies - prev_jiffies;
    } else if (has_prev_tick && clk_tck > 0) {
        double start_sec = static_cast<double>(cur_starttime) / static_cast<double>(clk_tck);
        if (start_sec + 0.05 >= prev_uptime_sec) {
            dp = cur_jiffies;
        }
    }
    return std::clamp(100.0 * static_cast<double>(dp) / static_cast<double>(delta_cpu_total), 0.0, 100.0);
}

uint64_t SysMonitor::fallback_private_rss_kib(uint64_t raw_rss_kib, uint64_t shared_kib) {
    if (raw_rss_kib == 0) return 0;
    return (raw_rss_kib > shared_kib) ? (raw_rss_kib - shared_kib) : raw_rss_kib;
}

bool SysMonitor::parse_systemd_app_id(const std::string& cgroup_text, std::string& app_id_out, bool& is_autostart_out) {
    app_id_out.clear();
    is_autostart_out = false;
    std::string unit_path = extract_app_slice_unit_path(cgroup_text);
    if (unit_path.empty()) return false;
    auto slash = unit_path.rfind('/');
    std::string unit = (slash == std::string::npos) ? unit_path : unit_path.substr(slash + 1);
    if (unit.empty()) return false;

    auto strip_launcher_prefix = [](std::string id) -> std::string {
        // XDG systemd desktop spec: app[-<launcher>]-<ApplicationID>[@<rand>].service|.scope
        static const char* kPrefixes[] = {"flatpak-", "gnome-", "glib-", "kde-"};
        for (const char* pfx : kPrefixes) {
            size_t len = std::strlen(pfx);
            if (id.size() > len && id.rfind(pfx, 0) == 0) {
                return id.substr(len);
            }
        }
        if (id.rfind("dbus-:", 0) == 0) {
            auto d = id.find('-', 6);
            if (d != std::string::npos && d + 1 < id.size()) {
                return id.substr(d + 1);
            }
        }
        return id;
    };

    // 1. Standard systemd/XDG desktop app units: app[-<launcher>]-<id>@<inst>.service or app[-<launcher>]-<id>-<rand>.scope
    if (unit.rfind("app-", 0) == 0) {
        std::string rest = unit.substr(4);
        if (rest.size() > 8 && rest.substr(rest.size() - 8) == ".service") {
            rest.resize(rest.size() - 8);
            auto at = rest.rfind('@');
            if (at != std::string::npos) {
                is_autostart_out = (rest.substr(at + 1) == "autostart");
                rest.resize(at);
            }
            app_id_out = strip_launcher_prefix(unescape_systemd_unit(rest));
            return !app_id_out.empty();
        }
        if (rest.size() > 6 && rest.substr(rest.size() - 6) == ".scope") {
            rest.resize(rest.size() - 6);
            auto dash = rest.rfind('-');
            if (dash != std::string::npos && dash > 0) {
                rest.resize(dash);
            }
            app_id_out = strip_launcher_prefix(unescape_systemd_unit(rest));
            return !app_id_out.empty();
        }
    }

    // 2. Snap GUI app scopes: snap.<pkg>.<app>-<uuid>.scope -> <pkg>_<app> (matches snapd .desktop stems)
    if (unit.rfind("snap.", 0) == 0 && unit.size() > 11 && unit.substr(unit.size() - 6) == ".scope") {
        std::string rest = unit.substr(5, unit.size() - 11); // strip "snap." and ".scope"
        auto dot = rest.find('.');
        if (dot != std::string::npos && dot > 0 && dot + 1 < rest.size()) {
            std::string pkg = rest.substr(0, dot);
            std::string app = rest.substr(dot + 1);
            if (app.size() > 37 && is_hex_uuid_suffix(app, app.size() - 37)) {
                app.resize(app.size() - 37);
            } else {
                auto ad = app.rfind('-');
                if (ad != std::string::npos && ad > 0) {
                    bool all_hex = true;
                    for (size_t i = ad + 1; i < app.size(); ++i) {
                        if (!std::isxdigit(static_cast<unsigned char>(app[i]))) { all_hex = false; break; }
                    }
                    if (all_hex && (app.size() - ad - 1) >= 4) app.resize(ad);
                }
            }
            app_id_out = app.empty() ? pkg : (pkg + "_" + app);
            return !app_id_out.empty();
        }
    }
    return false;
}

void SysMonitor::ensure_desktop_apps_loaded() {
    if (desktop_loaded_) return;
    desktop_loaded_ = true;
    desktop_id_to_app_.clear();
    exec_to_app_.clear();

    std::vector<std::string> dirs;
    std::set<std::string> seen_dirs;
    auto add_dir = [&](std::string d) {
        while (d.size() > 1 && d.back() == '/') d.pop_back();
        if (!d.empty() && seen_dirs.insert(d).second) dirs.push_back(std::move(d));
    };

    // System dirs first, then user-local dirs last so user overrides take precedence
    add_dir("/usr/share/applications");
    add_dir("/usr/local/share/applications");
    add_dir("/var/lib/snapd/desktop/applications");
    add_dir("/var/lib/flatpak/exports/share/applications");
    if (const char* xdg = std::getenv("XDG_DATA_DIRS"); xdg && *xdg) {
        std::string s(xdg);
        size_t pos = 0;
        while (pos < s.size()) {
            auto colon = s.find(':', pos);
            std::string base = (colon == std::string::npos) ? s.substr(pos) : s.substr(pos, colon - pos);
            while (base.size() > 1 && base.back() == '/') base.pop_back();
            if (!base.empty()) add_dir(base + "/applications");
            if (colon == std::string::npos) break;
            pos = colon + 1;
        }
    }
    if (const char* home = std::getenv("HOME"); home && *home) {
        add_dir(std::string(home) + "/.local/share/flatpak/exports/share/applications");
        add_dir(std::string(home) + "/.local/share/applications");
    }

    auto index_exec_token = [&](const std::string& raw, const DesktopAppMeta& meta, bool overwrite) {
        std::istringstream iss(raw);
        std::string tok;
        while (iss >> tok) {
            if (!tok.empty() && (tok.front() == '"' || tok.front() == '\'')) tok.erase(tok.begin());
            if (!tok.empty() && (tok.back() == '"' || tok.back() == '\'')) tok.pop_back();
            if (tok == "env" || tok.find('=') != std::string::npos) continue;
            auto sl = tok.find_last_of('/');
            if (sl != std::string::npos) tok = tok.substr(sl + 1);
            tok = to_low_str(tok);
            if (!tok.empty() && tok != "sh" && tok != "bash" && tok != "dash" &&
                tok != "flatpak" && tok != "gtk-launch" && tok != "snap" &&
                tok != "python" && tok != "python3" && tok != "node" && tok != "java") {
                if (overwrite) exec_to_app_[tok] = meta;
                else exec_to_app_.try_emplace(tok, meta);
            }
            break;
        }
    };

    for (const auto& dir : dirs) {
        for (const auto& fname : list_dir(dir)) {
            if (fname.size() < 9 || fname.substr(fname.size() - 8) != ".desktop") continue;
            std::ifstream ifs(dir + "/" + fname);
            if (!ifs) continue;

            bool in_entry = false;
            bool is_app = false;
            bool no_display = false;
            bool hidden = false;
            bool terminal = false;
            std::string name, name_zh, exec_line, try_exec, wm_class, icon_name;
            std::string line;
            while (std::getline(ifs, line)) {
                line = trim_str(std::move(line));
                if (line.empty() || line[0] == '#') continue;
                if (line[0] == '[') {
                    in_entry = (line == "[Desktop Entry]");
                    continue;
                }
                if (!in_entry) continue;
                auto eq = line.find('=');
                if (eq == std::string::npos) continue;
                std::string k = line.substr(0, eq);
                std::string v = line.substr(eq + 1);
                if (k == "Type") is_app = (v == "Application");
                else if (k == "NoDisplay") no_display = (v == "true" || v == "1");
                else if (k == "Hidden") hidden = (v == "true" || v == "1");
                else if (k == "Terminal") terminal = (v == "true" || v == "1");
                else if (k == "Name") name = v;
                else if (k == "Name[zh_CN]" || (k == "Name[zh]" && name_zh.empty())) name_zh = v;
                else if (k == "Exec") exec_line = v;
                else if (k == "TryExec") try_exec = v;
                else if (k == "StartupWMClass") wm_class = v;
                else if (k == "Icon") icon_name = v;
            }
            if (!is_app || hidden || terminal || name.empty() || exec_line.empty()) continue;

            std::string app_label = (prefer_zh_ && !name_zh.empty()) ? name_zh : name;
            DesktopAppMeta meta{app_label, icon_name, no_display};
            std::string stem = to_low_str(fname.substr(0, fname.size() - 8));
            if (!stem.empty()) {
                desktop_id_to_app_[stem] = meta;
            }
            if (no_display) continue;
            index_exec_token(exec_line, meta, true);
            if (!try_exec.empty()) index_exec_token(try_exec, meta, false);
            if (!wm_class.empty()) {
                std::string wmc = to_low_str(wm_class);
                if (wmc != "chromium" && wmc != "chromium-browser" && wmc != "electron") {
                    exec_to_app_.try_emplace(wmc, meta);
                }
            }
        }
    }
    desktop_id_to_app_.try_emplace("app.revo.ctrl", DesktopAppMeta{"RevoCtrl", "revo-ctrl"});
    exec_to_app_.try_emplace("revo-ctrl-ui", DesktopAppMeta{"RevoCtrl", "revo-ctrl"});
}

LiveSnapshot SysMonitor::tick_live() {
    LiveSnapshot snap;
    int64_t now_ms = now_mono_ms();
    snap.timestamp_ms = now_ms;
    double dt_sec = (prev_tick_ms_ > 0 && now_ms > prev_tick_ms_)
                        ? static_cast<double>(now_ms - prev_tick_ms_) / 1000.0
                        : 1.0;

    // 1. /proc/stat (overall + per-core CPU, ctxt, intr, running/blocked)
    uint64_t delta_cpu_total = 0;
    {
        std::ifstream ifs("/proc/stat");
        std::string line;
        std::vector<CpuTimes> cur_cores;
        uint64_t cur_ctxt = 0, cur_intr = 0;
        while (std::getline(ifs, line)) {
            if (line.rfind("cpu", 0) == 0) {
                std::istringstream iss(line);
                std::string tag;
                uint64_t user = 0, nice = 0, sys = 0, idle = 0, iowait = 0, irq = 0, softirq = 0, steal = 0;
                iss >> tag >> user >> nice >> sys >> idle >> iowait >> irq >> softirq >> steal;
                uint64_t active = user + nice + sys + irq + softirq + steal;
                uint64_t total = active + idle + iowait;
                if (tag == "cpu") {
                    if (prev_cpu_total_.total > 0 && total > prev_cpu_total_.total) {
                        delta_cpu_total = total - prev_cpu_total_.total;
                        uint64_t d_act = active - prev_cpu_total_.active;
                        snap.cpu_pct = std::clamp(100.0 * static_cast<double>(d_act) / static_cast<double>(delta_cpu_total), 0.0, 100.0);
                    }
                    prev_cpu_total_ = {active, total};
                } else if (tag.size() > 3 && std::isdigit(static_cast<unsigned char>(tag[3]))) {
                    int cid = std::atoi(tag.c_str() + 3);
                    if (cid >= 0 && cid < 1024) {
                        if (static_cast<size_t>(cid) >= cur_cores.size()) {
                            cur_cores.resize(static_cast<size_t>(cid) + 1);
                        }
                        cur_cores[cid] = {active, total};
                    }
                }
            } else if (line.rfind("ctxt ", 0) == 0) {
                cur_ctxt = std::strtoull(line.c_str() + 5, nullptr, 10);
                if (prev_ctxt_ > 0 && cur_ctxt >= prev_ctxt_ && dt_sec > 0.05) {
                    snap.ctxt_per_sec = static_cast<uint64_t>(static_cast<double>(cur_ctxt - prev_ctxt_) / dt_sec);
                }
                prev_ctxt_ = cur_ctxt;
            } else if (line.rfind("intr ", 0) == 0) {
                cur_intr = std::strtoull(line.c_str() + 5, nullptr, 10);
                if (prev_intr_ > 0 && cur_intr >= prev_intr_ && dt_sec > 0.05) {
                    snap.intr_per_sec = static_cast<uint64_t>(static_cast<double>(cur_intr - prev_intr_) / dt_sec);
                }
                prev_intr_ = cur_intr;
            } else if (line.rfind("procs_running ", 0) == 0) {
                snap.procs_running = std::atoi(line.c_str() + 14);
            } else if (line.rfind("procs_blocked ", 0) == 0) {
                snap.procs_blocked = std::atoi(line.c_str() + 14);
            }
        }

        snap.cores.resize(cur_cores.size());
        long sum_mhz = 0;
        int mhz_cnt = 0;
        for (size_t i = 0; i < cur_cores.size(); ++i) {
            snap.cores[i].id = static_cast<int>(i);
            if (i < prev_cores_.size() && cur_cores[i].total > prev_cores_[i].total) {
                uint64_t dt = cur_cores[i].total - prev_cores_[i].total;
                uint64_t da = cur_cores[i].active - prev_cores_[i].active;
                snap.cores[i].pct = std::clamp(100.0 * static_cast<double>(da) / static_cast<double>(dt), 0.0, 100.0);
            }
            uint64_t khz = 0;
            char pbuf[96];
            std::snprintf(pbuf, sizeof(pbuf), "/sys/devices/system/cpu/cpu%zu/cpufreq/scaling_cur_freq", i);
            if (read_u64(pbuf, khz) && khz > 0) {
                snap.cores[i].mhz = static_cast<int>(khz / 1000ULL);
                sum_mhz += snap.cores[i].mhz;
                ++mhz_cnt;
            }
        }
        if (mhz_cnt > 0) {
            snap.cpu_avg_mhz = static_cast<int>(sum_mhz / mhz_cnt);
        }
        prev_cores_ = std::move(cur_cores);
    }

    // 2. /proc/loadavg & /proc/uptime
    double cur_uptime_sec = 0.0;
    {
        std::ifstream ifs("/proc/loadavg");
        ifs >> snap.load_1m >> snap.load_5m >> snap.load_15m;
    }
    {
        std::ifstream ifs("/proc/uptime");
        if (ifs >> cur_uptime_sec) snap.uptime_sec = static_cast<uint64_t>(cur_uptime_sec);
    }

    // 3. /proc/meminfo
    {
        std::ifstream ifs("/proc/meminfo");
        std::string key, unit;
        uint64_t val = 0;
        uint64_t mem_free = 0, cached = 0, sreclaim = 0, swap_free = 0;
        while (ifs >> key >> val) {
            std::getline(ifs, unit);
            if (key == "MemTotal:") snap.mem_total_kib = val;
            else if (key == "MemFree:") mem_free = val;
            else if (key == "MemAvailable:") snap.mem_avail_kib = val;
            else if (key == "Buffers:") snap.mem_buffers_kib = val;
            else if (key == "Cached:") cached = val;
            else if (key == "SReclaimable:") sreclaim = val;
            else if (key == "Shmem:") snap.mem_shared_kib = val;
            else if (key == "SwapTotal:") snap.swap_total_kib = val;
            else if (key == "SwapFree:") swap_free = val;
        }
        if (snap.mem_avail_kib == 0) {
            snap.mem_avail_kib = std::min(snap.mem_total_kib, mem_free + snap.mem_buffers_kib + cached + sreclaim);
        }
        snap.mem_used_kib = (snap.mem_total_kib > snap.mem_avail_kib) ? (snap.mem_total_kib - snap.mem_avail_kib) : 0;
        snap.mem_cached_kib = cached + sreclaim;
        snap.swap_used_kib = (snap.swap_total_kib > swap_free) ? (snap.swap_total_kib - swap_free) : 0;
    }

    // 4. Processes (/proc/[0-9]+) — Two-phase sampling to eliminate CPU timing skew from smaps_rollup I/O
    ++tick_count_;
    const uint32_t my_uid = static_cast<uint32_t>(::getuid());
    const std::string my_user_slice_marker = "/user.slice/user-" + std::to_string(my_uid) + ".slice/";
    const long clk_tck = ::sysconf(_SC_CLK_TCK);
    const bool has_prev_tick = (prev_tick_ms_ > 0);
    std::unordered_map<int, std::string> proc_cgroups;
    std::unordered_map<int, std::string> proc_unit_paths;
    std::unordered_map<std::string, uint64_t> cur_cgroup_cpu_usec;
    {
        const uint64_t page_kib = static_cast<uint64_t>(::sysconf(_SC_PAGESIZE)) / 1024ULL;
        std::unordered_map<int, ProcCpuEntry> next_proc_cpu;
        std::unordered_map<int, PssCacheEntry> next_pss_cache;
        next_proc_cpu.reserve(512);
        next_pss_cache.reserve(256);

        struct RawMemMeta {
            uint64_t raw_rss_kib = 0;
            uint64_t shared_kib = 0;
        };
        std::vector<RawMemMeta> raw_mem;
        raw_mem.reserve(512);
        snap.processes.reserve(512);

        // Phase 1: Tight CPU + statm pass (completes in ~3-5ms right next to /proc/stat)
        DIR* d = ::opendir("/proc");
        if (d) {
            char sbuf[1024];
            char mbuf[128];
            while (dirent* ent = ::readdir(d)) {
                if (!std::isdigit(static_cast<unsigned char>(ent->d_name[0]))) continue;
                int pid = std::atoi(ent->d_name);
                if (pid <= 0) continue;

                std::string pdir = std::string("/proc/") + ent->d_name;
                struct stat st{};
                if (::stat(pdir.c_str(), &st) != 0) continue;

                ssize_t sn = 0;
                if (!read_file_small(pdir + "/stat", sbuf, sizeof(sbuf), sn)) continue;
                std::string stat_line(sbuf, static_cast<size_t>(sn));
                auto lp = stat_line.find('(');
                auto rp = stat_line.rfind(')');
                if (lp == std::string::npos || rp == std::string::npos || rp <= lp || rp + 2 >= stat_line.size()) continue;

                ProcessInfo pi;
                pi.pid = pid;
                pi.uid = st.st_uid;
                pi.name = stat_line.substr(lp + 1, rp - lp - 1);

                // Fields after ") ": state(3), ppid(4), pgrp(5)..cmajflt(13), utime(14), stime(15),
                // cutime(16), cstime(17), priority(18), nice(19), num_threads(20), itrealvalue(21), starttime(22)
                std::istringstream rest(stat_line.substr(rp + 2));
                char st_ch = 'S';
                int ppid = 0, nice_v = 0, threads = 1;
                uint64_t skip = 0, utime = 0, stime = 0, starttime = 0;
                int64_t cutime = 0, cstime = 0, prio = 0, itreal = 0;
                rest >> st_ch >> ppid;
                for (int k = 5; k <= 13; ++k) rest >> skip;
                rest >> utime >> stime >> cutime >> cstime >> prio >> nice_v >> threads >> itreal >> starttime;
                if (!rest) continue;

                pi.state = st_ch;
                pi.ppid = ppid;
                pi.nice = nice_v;
                pi.threads = std::max(1, threads);
                pi.total_jiffies = utime + stime;
                pi.starttime = starttime;
                snap.total_threads += pi.threads;

                next_proc_cpu[pid] = {starttime, pi.total_jiffies};
                auto pit = prev_proc_cpu_.find(pid);
                pi.cpu_pct = compute_proc_cpu_pct(
                    pit != prev_proc_cpu_.end(),
                    pit != prev_proc_cpu_.end() ? pit->second.starttime : 0,
                    pit != prev_proc_cpu_.end() ? pit->second.jiffies : 0,
                    pi.starttime, pi.total_jiffies,
                    delta_cpu_total, has_prev_tick, prev_uptime_sec_, clk_tck);

                RawMemMeta rm{};
                ssize_t mn = 0;
                if (read_file_small(pdir + "/statm", mbuf, sizeof(mbuf), mn)) {
                    unsigned long long sz_pg = 0, rss_pg = 0, sh_pg = 0;
                    if (std::sscanf(mbuf, "%llu %llu %llu", &sz_pg, &rss_pg, &sh_pg) >= 2) {
                        pi.vsz_kib = static_cast<uint64_t>(sz_pg) * page_kib;
                        rm.raw_rss_kib = static_cast<uint64_t>(rss_pg) * page_kib;
                        rm.shared_kib = static_cast<uint64_t>(sh_pg) * page_kib;
                        pi.rss_kib = fallback_private_rss_kib(rm.raw_rss_kib, rm.shared_kib);
                    }
                }

                snap.processes.push_back(std::move(pi));
                raw_mem.push_back(rm);
            }
            ::closedir(d);
        }

        // Phase 1b: Read cgroups + cgroup v2 cpu.stat BEFORE slow smaps_rollup I/O
        std::unordered_set<std::string> seen_units;
        for (const auto& pi : snap.processes) {
            if (pi.uid != my_uid && pi.ppid <= 2) continue;
            std::string cg = read_cgroup_full("/proc/" + std::to_string(pi.pid) + "/cgroup");
            if (cg.empty()) continue;
            std::string up = extract_app_slice_unit_path(cg);
            if (!up.empty()) {
                seen_units.insert(up);
                proc_unit_paths[pi.pid] = std::move(up);
            }
            proc_cgroups[pi.pid] = std::move(cg);
        }
        for (const auto& up : seen_units) {
            uint64_t usec = 0;
            if (read_cgroup_cpu_usec(up, usec)) {
                cur_cgroup_cpu_usec[up] = usec;
            }
        }

        // Phase 2: Memory PSS (smaps_rollup), username, and cmdline enrichment
        for (size_t i = 0; i < snap.processes.size(); ++i) {
            auto& pi = snap.processes[i];
            const auto& rm = raw_mem[i];
            std::string pdir = "/proc/" + std::to_string(pi.pid);

            if (rm.raw_rss_kib > 0 && (pi.uid == my_uid || my_uid == 0)) {
                auto cit = pss_cache_.find(pi.pid);
                bool valid_cache = (cit != pss_cache_.end() && cit->second.starttime == pi.starttime);
                bool rss_shifted = !valid_cache ||
                                   (rm.raw_rss_kib > cit->second.rss_kib ? rm.raw_rss_kib - cit->second.rss_kib : cit->second.rss_kib - rm.raw_rss_kib) >= 64ULL ||
                                   (rm.shared_kib > cit->second.shared_kib ? rm.shared_kib - cit->second.shared_kib : cit->second.shared_kib - rm.shared_kib) >= 64ULL;
                bool need_read = rss_shifted || ((tick_count_ + static_cast<uint32_t>(pi.pid)) % 4U == 0U);
                uint64_t pss_kib = 0;
                if (need_read && read_smaps_pss_kib(pdir + "/smaps_rollup", pss_kib)) {
                    pi.rss_kib = pss_kib;
                    next_pss_cache[pi.pid] = {pi.starttime, rm.raw_rss_kib, rm.shared_kib, pss_kib};
                } else if (valid_cache && !rss_shifted) {
                    pi.rss_kib = cit->second.pss_kib;
                    next_pss_cache[pi.pid] = cit->second;
                } else {
                    // smaps_rollup unreadable (e.g. dumpable=0 / CAP_NET_RAW / root) -> keep private RSS fallback
                    pi.rss_kib = fallback_private_rss_kib(rm.raw_rss_kib, rm.shared_kib);
                }
            }

            // Username (cached)
            auto uit = uid_cache_.find(pi.uid);
            if (uit != uid_cache_.end()) {
                pi.user = uit->second;
            } else {
                passwd* pw = ::getpwuid(pi.uid);
                std::string uname = (pw && pw->pw_name) ? pw->pw_name : std::to_string(pi.uid);
                uid_cache_[pi.uid] = uname;
                pi.user = std::move(uname);
            }

            // Cmdline (up to 1024 bytes so deep paths/arguments aren't lost)
            char cbuf[1024];
            ssize_t cn = 0;
            if (read_file_small(pdir + "/cmdline", cbuf, sizeof(cbuf), cn)) {
                for (ssize_t k = 0; k < cn; ++k) {
                    if (cbuf[k] == '\0') cbuf[k] = ' ';
                }
                pi.cmdline = trim_str(std::string(cbuf, static_cast<size_t>(cn)));
            }
            if (pi.cmdline.empty()) pi.cmdline = "[" + pi.name + "]";
        }

        prev_proc_cpu_ = std::move(next_proc_cpu);
        pss_cache_ = std::move(next_pss_cache);
    }

    // 4b. Group Opened GUI Apps using systemd app.slice cgroups + process tree + .desktop fallback
    {
        ensure_desktop_apps_loaded();
        auto cmd_bin = [](const std::string& cmd) -> std::string {
            if (cmd.empty() || cmd.front() == '[') return "";
            auto sp = cmd.find(' ');
            std::string first = (sp == std::string::npos) ? cmd : cmd.substr(0, sp);
            auto sl = first.find_last_of('/');
            if (sl != std::string::npos) first = first.substr(sl + 1);
            return to_low_str(first);
        };
        auto exe_bin = [](int pid) -> std::string {
            std::string b = symlink_basename("/proc/" + std::to_string(pid) + "/exe");
            auto del = b.find(" (deleted)");
            if (del != std::string::npos) b.resize(del);
            return to_low_str(b);
        };
        auto lookup_meta = [&](const std::string& raw_id) -> const DesktopAppMeta* {
            std::string low = to_low_str(raw_id);
            if (auto it = desktop_id_to_app_.find(low); it != desktop_id_to_app_.end()) return &it->second;
            auto sl = low.find_last_of('/');
            if (sl != std::string::npos) {
                std::string base = low.substr(sl + 1);
                if (auto it = desktop_id_to_app_.find(base); it != desktop_id_to_app_.end()) return &it->second;
                if (auto it = exec_to_app_.find(base); it != exec_to_app_.end()) return &it->second;
            }
            // Snap fallback: <pkg>_<app> -> <pkg>
            auto us = low.find('_');
            if (us != std::string::npos && us > 0) {
                std::string pkg = low.substr(0, us);
                if (auto it = desktop_id_to_app_.find(pkg); it != desktop_id_to_app_.end()) return &it->second;
                if (auto it = exec_to_app_.find(pkg); it != exec_to_app_.end()) return &it->second;
            }
            if (auto it = exec_to_app_.find(low); it != exec_to_app_.end()) return &it->second;
            return nullptr;
        };
        auto is_generic_chromium_id = [](const std::string& low_id) -> bool {
            return low_id == "org.chromium.chromium" || low_id == "chromium" || low_id == "chromium-browser";
        };
        auto is_user_session_proc = [&](const ProcessInfo& p) -> bool {
            if (p.uid == my_uid) return true;
            auto it = proc_cgroups.find(p.pid);
            return it != proc_cgroups.end() && it->second.find(my_user_slice_marker) != std::string::npos;
        };

        std::unordered_map<int, size_t> pid_to_idx;
        std::unordered_map<int, int> pid_to_ppid;
        pid_to_idx.reserve(snap.processes.size());
        pid_to_ppid.reserve(snap.processes.size());
        for (size_t i = 0; i < snap.processes.size(); ++i) {
            pid_to_idx[snap.processes[i].pid] = i;
            pid_to_ppid[snap.processes[i].pid] = snap.processes[i].ppid;
        }

        std::unordered_map<int, std::string> pid_to_app;
        std::unordered_set<int> skipped_pids;
        std::unordered_map<int, std::string> deferred_chromium; // pid -> raw app_id
        std::unordered_map<std::string, OpenedAppInfo> grouped;

        auto add_proc_to_group = [&](const std::string& key, const std::string& label, const std::string& icon,
                                     const std::string& exec_nm, const ProcessInfo& p) {
            pid_to_app[p.pid] = key;
            auto& a = grouped[key];
            if (a.app_name.empty()) {
                a.app_name = label;
                a.exec_name = exec_nm;
                a.icon = icon;
                a.user = p.user;
                a.main_pid = p.pid;
                a.nice = p.nice;
            }
            a.pids.push_back(p.pid);
            a.cpu_pct += p.cpu_pct;
            a.rss_kib += p.rss_kib;
            a.threads += p.threads;
        };

        // Pass 1: systemd user app.slice scopes/services (groups all tabs/subprocesses accurately)
        for (const auto& p : snap.processes) {
            if (!is_user_session_proc(p)) continue;
            auto cgit = proc_cgroups.find(p.pid);
            if (cgit == proc_cgroups.end()) continue;
            auto upit = proc_unit_paths.find(p.pid);
            if (upit == proc_unit_paths.end()) continue;

            std::string app_id;
            bool is_autostart = false;
            if (!parse_systemd_app_id(cgit->second, app_id, is_autostart)) {
                // Non-app .service units inside app.slice (dconf, portal, evolution-factory, ssh-agent, etc.)
                // are background session services, not GUI apps; custom .scope units remain eligible for folding.
                const std::string& up = upit->second;
                if (up.size() > 8 && up.substr(up.size() - 8) == ".service") {
                    skipped_pids.insert(p.pid);
                }
                continue;
            }

            const DesktopAppMeta* meta = lookup_meta(app_id);
            if (is_autostart && (!meta || meta->no_display)) {
                skipped_pids.insert(p.pid);
                continue;
            }

            // Defer generic org.chromium.Chromium scopes so embedded Electron/CEF apps (ChatGPT, WeChatAppEx, etc.)
            // resolve to their real app binary or parent app before falling back to Chromium.
            if (is_generic_chromium_id(to_low_str(app_id))) {
                deferred_chromium[p.pid] = app_id;
                continue;
            }

            std::string key = meta ? ("app:" + meta->name) : ("unit:" + to_low_str(app_id));
            std::string label = meta ? meta->name : app_id;
            std::string icon = meta ? meta->icon : to_low_str(app_id);
            std::string bin = cmd_bin(p.cmdline);
            add_proc_to_group(key, label, icon, bin.empty() ? p.name : bin, p);
        }

        // Pass 2: Match by binary / exe / comm for GUI apps outside app.slice AND deferred Chromium scopes
        for (const auto& p : snap.processes) {
            if (!is_user_session_proc(p) || pid_to_app.count(p.pid) || skipped_pids.count(p.pid)) continue;
            bool is_def_chr = deferred_chromium.count(p.pid) > 0;

            std::string bin = cmd_bin(p.cmdline);
            std::string nm = to_low_str(p.name);
            const DesktopAppMeta* found_meta = nullptr;
            if (auto it = exec_to_app_.find(bin); it != exec_to_app_.end()) {
                found_meta = &it->second;
            } else if (auto it2 = exec_to_app_.find(nm); it2 != exec_to_app_.end()) {
                found_meta = &it2->second;
            } else if (is_def_chr || bin == "python3" || bin == "node" || bin == "electron" || nm == "mainthread") {
                std::string eb = exe_bin(p.pid);
                if (auto it3 = exec_to_app_.find(eb); it3 != exec_to_app_.end()) {
                    found_meta = &it3->second;
                }
            }
            if (found_meta) {
                if (is_def_chr && is_generic_chromium_id(to_low_str(found_meta->name))) {
                    continue; // still defer generic chromium match until ancestor/child checks run
                }
                add_proc_to_group("app:" + found_meta->name, found_meta->name, found_meta->icon,
                                  bin.empty() ? p.name : bin, p);
            }
        }

        // Pass 3: Fold multi-level descendant helper processes (including custom .scope units like dsh-subprocess-*)
        auto fold_descendants = [&]() {
            for (const auto& p : snap.processes) {
                if (!is_user_session_proc(p) || pid_to_app.count(p.pid) || skipped_pids.count(p.pid)) continue;
                int cur = p.ppid;
                for (int depth = 0; depth < 32 && cur > 1; ++depth) {
                    auto ait = pid_to_app.find(cur);
                    if (ait != pid_to_app.end()) {
                        auto& a = grouped[ait->second];
                        pid_to_app[p.pid] = ait->second;
                        a.pids.push_back(p.pid);
                        a.cpu_pct += p.cpu_pct;
                        a.rss_kib += p.rss_kib;
                        a.threads += p.threads;
                        break;
                    }
                    auto pit = pid_to_ppid.find(cur);
                    if (pit == pid_to_ppid.end() || pit->second == cur) break;
                    cur = pit->second;
                }
            }
        };
        fold_descendants();

        // Pass 4a: Deferred Chromium scopes whose direct child belongs to a specific app -> merge into child's app
        if (!deferred_chromium.empty()) {
            bool any_linked = false;
            for (const auto& kv : deferred_chromium) {
                int pid = kv.first;
                if (pid_to_app.count(pid)) continue;
                for (const auto& ch : snap.processes) {
                    if (ch.ppid != pid) continue;
                    auto ait = pid_to_app.find(ch.pid);
                    if (ait != pid_to_app.end()) {
                        const auto& p = snap.processes[pid_to_idx[pid]];
                        auto& a = grouped[ait->second];
                        pid_to_app[pid] = ait->second;
                        a.pids.push_back(pid);
                        a.cpu_pct += p.cpu_pct;
                        a.rss_kib += p.rss_kib;
                        a.threads += p.threads;
                        any_linked = true;
                        break;
                    }
                }
            }
            if (any_linked) fold_descendants();

            // Any remaining deferred Chromium scope genuinely belongs to Chromium itself
            for (const auto& kv : deferred_chromium) {
                int pid = kv.first;
                if (pid_to_app.count(pid)) continue;
                const auto& p = snap.processes[pid_to_idx[pid]];
                const DesktopAppMeta* meta = lookup_meta(kv.second);
                std::string key = meta ? ("app:" + meta->name) : ("unit:" + to_low_str(kv.second));
                std::string label = meta ? meta->name : kv.second;
                std::string icon = meta ? meta->icon : to_low_str(kv.second);
                std::string bin = cmd_bin(p.cmdline);
                add_proc_to_group(key, label, icon, bin.empty() ? p.name : bin, p);
            }
        }

        // Pass 4b: Fold reparented orphans (e.g. chrome_crashpad_handler) inside single-app custom .scope units
        {
            std::unordered_map<std::string, std::unordered_set<std::string>> scope_apps;
            for (const auto& p : snap.processes) {
                auto ait = pid_to_app.find(p.pid);
                if (ait == pid_to_app.end()) continue;
                auto upit = proc_unit_paths.find(p.pid);
                if (upit == proc_unit_paths.end()) continue;
                const std::string& up = upit->second;
                if (up.size() > 6 && up.substr(up.size() - 6) == ".scope") {
                    scope_apps[up].insert(ait->second);
                }
            }
            for (const auto& p : snap.processes) {
                if (!is_user_session_proc(p) || pid_to_app.count(p.pid) || skipped_pids.count(p.pid)) continue;
                auto upit = proc_unit_paths.find(p.pid);
                if (upit == proc_unit_paths.end()) continue;
                auto sit = scope_apps.find(upit->second);
                if (sit != scope_apps.end() && sit->second.size() == 1) {
                    const std::string& app_key = *sit->second.begin();
                    auto& a = grouped[app_key];
                    pid_to_app[p.pid] = app_key;
                    a.pids.push_back(p.pid);
                    a.cpu_pct += p.cpu_pct;
                    a.rss_kib += p.rss_kib;
                    a.threads += p.threads;
                }
            }
        }

        // Pass 5: Exclusive cgroup v2 cpu.stat accounting (microsecond precision + short-lived children)
        //         & root-process main_pid selection (immune to PID wraparound and crashpad helpers).
        std::unordered_map<std::string, std::string> unit_owner; // unit_path -> unique app_key or "" (shared)
        for (const auto& p : snap.processes) {
            auto upit = proc_unit_paths.find(p.pid);
            if (upit == proc_unit_paths.end()) continue;
            auto ait = pid_to_app.find(p.pid);
            std::string owner = (ait != pid_to_app.end()) ? ait->second : "";
            auto oit = unit_owner.find(upit->second);
            if (oit == unit_owner.end()) {
                unit_owner[upit->second] = owner;
            } else if (oit->second != owner) {
                oit->second.clear(); // multiple apps or unassigned process in same unit -> not exclusive
            }
        }

        const double num_cpus = static_cast<double>(std::max<size_t>(1, snap.cores.size()));
        const double total_cpu_usec = dt_sec * 1e6 * num_cpus;

        snap.opened_apps.reserve(grouped.size());
        for (auto& kv : grouped) {
            const std::string& app_key = kv.first;
            auto& a = kv.second;

            // Choose true root main_pid: ppid outside group, preferring non-helper process & earliest starttime
            std::unordered_set<int> pid_set(a.pids.begin(), a.pids.end());
            int best_pid = a.main_pid;
            int best_nice = a.nice;
            int best_rank = 100;
            uint64_t best_start = UINT64_MAX;
            for (int pid : a.pids) {
                auto iit = pid_to_idx.find(pid);
                if (iit == pid_to_idx.end()) continue;
                const auto& p = snap.processes[iit->second];
                bool is_root = (pid_set.count(p.ppid) == 0);
                bool is_helper = (p.cmdline.find("--type=") != std::string::npos ||
                                  p.cmdline.find("crashpad") != std::string::npos);
                int rank = (is_root ? 0 : 2) + (is_helper ? 1 : 0);
                if (rank < best_rank ||
                    (rank == best_rank && (p.starttime < best_start || (p.starttime == best_start && pid < best_pid)))) {
                    best_rank = rank;
                    best_start = p.starttime;
                    best_pid = pid;
                    best_nice = p.nice;
                }
            }
            a.main_pid = best_pid;
            a.nice = best_nice;

            // Upgrade CPU % using exclusive cgroup v2 cpu.stat when available on both ticks
            if (has_prev_tick && dt_sec > 0.05 && total_cpu_usec > 0.0) {
                std::unordered_set<std::string> excl_units;
                double cg_cpu_pct = 0.0;
                for (const auto& uo : unit_owner) {
                    if (uo.second != app_key) continue;
                    auto prev_it = prev_cgroup_cpu_usec_.find(uo.first);
                    auto cur_it = cur_cgroup_cpu_usec.find(uo.first);
                    if (prev_it != prev_cgroup_cpu_usec_.end() &&
                        cur_it != cur_cgroup_cpu_usec.end() &&
                        cur_it->second >= prev_it->second) {
                        excl_units.insert(uo.first);
                        uint64_t dusec = cur_it->second - prev_it->second;
                        cg_cpu_pct += 100.0 * static_cast<double>(dusec) / total_cpu_usec;
                    }
                }
                if (!excl_units.empty()) {
                    double non_excl_pct = 0.0;
                    for (int pid : a.pids) {
                        auto upit = proc_unit_paths.find(pid);
                        if (upit != proc_unit_paths.end() && excl_units.count(upit->second)) continue;
                        auto iit = pid_to_idx.find(pid);
                        if (iit != pid_to_idx.end()) non_excl_pct += snap.processes[iit->second].cpu_pct;
                    }
                    a.cpu_pct = std::clamp(cg_cpu_pct + non_excl_pct, 0.0, 100.0);
                } else {
                    a.cpu_pct = std::clamp(a.cpu_pct, 0.0, 100.0);
                }
            } else {
                a.cpu_pct = std::clamp(a.cpu_pct, 0.0, 100.0);
            }

            snap.opened_apps.push_back(std::move(a));
        }
        prev_cgroup_cpu_usec_ = std::move(cur_cgroup_cpu_usec);
    }

    // 5. Disks (/sys/block + /proc/diskstats)
    {
        std::unordered_map<std::string, DiskCounters> cur_disk;
        for (const auto& bname : list_dir("/sys/block")) {
            if (bname.rfind("loop", 0) == 0 || bname.rfind("ram", 0) == 0 ||
                bname.rfind("zram", 0) == 0 || bname.rfind("dm-", 0) == 0) {
                continue;
            }
            DiskInfo di;
            di.name = bname;
            std::string bdir = "/sys/block/" + bname;
            uint64_t sectors = 0;
            if (read_u64(bdir + "/size", sectors)) di.size_bytes = sectors * 512ULL;
            if (di.size_bytes == 0) continue;

            di.model = read_str(bdir + "/device/model");
            if (bname.rfind("nvme", 0) == 0) {
                di.kind = "NVMe";
            } else {
                uint64_t rot = 0;
                if (read_u64(bdir + "/queue/rotational", rot) && rot == 1) di.kind = "HDD";
                else di.kind = "SSD";
            }
            snap.disks.push_back(std::move(di));
        }

        std::ifstream difs("/proc/diskstats");
        std::string line;
        while (std::getline(difs, line)) {
            std::istringstream iss(line);
            int maj = 0, min = 0;
            std::string dev;
            uint64_t r_comp = 0, r_mrg = 0, r_sec = 0, r_ms = 0, w_comp = 0, w_mrg = 0, w_sec = 0;
            if (iss >> maj >> min >> dev >> r_comp >> r_mrg >> r_sec >> r_ms >> w_comp >> w_mrg >> w_sec) {
                cur_disk[dev] = {r_sec, w_sec};
                for (auto& di : snap.disks) {
                    if (di.name == dev) {
                        auto it = prev_disk_.find(dev);
                        if (it != prev_disk_.end() && dt_sec > 0.05) {
                            if (r_sec >= it->second.read_sectors) {
                                di.read_bps = static_cast<double>(r_sec - it->second.read_sectors) * 512.0 / dt_sec;
                            }
                            if (w_sec >= it->second.write_sectors) {
                                di.write_bps = static_cast<double>(w_sec - it->second.write_sectors) * 512.0 / dt_sec;
                            }
                            snap.total_disk_read_bps += di.read_bps;
                            snap.total_disk_write_bps += di.write_bps;
                        }
                        break;
                    }
                }
            }
        }
        prev_disk_ = std::move(cur_disk);
    }

    // 6. Mounted Filesystems (/proc/mounts + statvfs)
    {
        std::ifstream mifs("/proc/mounts");
        std::string dev, mnt, fstype, opts;
        int dump = 0, pass = 0;
        std::set<std::string> seen_devs;
        while (mifs >> dev >> mnt >> fstype >> opts >> dump >> pass) {
            if (dev.rfind("/dev/", 0) != 0) continue;
            if (fstype == "squashfs" || fstype == "iso9660") continue;
            if (!seen_devs.insert(dev).second) continue;

            struct statvfs sv{};
            if (::statvfs(mnt.c_str(), &sv) != 0 || sv.f_blocks == 0) continue;

            MountInfo mi;
            mi.device = dev;
            mi.mountpoint = mnt;
            mi.fstype = fstype;
            uint64_t bsz = sv.f_frsize ? sv.f_frsize : sv.f_bsize;
            mi.total_bytes = static_cast<uint64_t>(sv.f_blocks) * bsz;
            mi.avail_bytes = static_cast<uint64_t>(sv.f_bavail) * bsz;
            uint64_t free_bytes = static_cast<uint64_t>(sv.f_bfree) * bsz;
            mi.used_bytes = (mi.total_bytes > free_bytes) ? (mi.total_bytes - free_bytes) : 0;
            uint64_t non_root_total = mi.used_bytes + mi.avail_bytes;
            mi.used_pct = (non_root_total > 0) ? (100.0 * static_cast<double>(mi.used_bytes) / static_cast<double>(non_root_total)) : 0.0;
            snap.mounts.push_back(std::move(mi));
        }
    }

    // 7. Network (/proc/net/dev + /sys/class/net)
    {
        std::ifstream nifs("/proc/net/dev");
        std::string line;
        std::getline(nifs, line);
        std::getline(nifs, line);
        std::unordered_map<std::string, NetCounters> cur_net;
        double phys_rx_bps = 0.0, phys_tx_bps = 0.0;
        double all_rx_bps = 0.0, all_tx_bps = 0.0;
        bool has_phys_nic = false;
        while (std::getline(nifs, line)) {
            auto colon = line.find(':');
            if (colon == std::string::npos) continue;
            std::string ifname = trim_str(line.substr(0, colon));
            if (ifname.empty()) continue;

            std::istringstream iss(line.substr(colon + 1));
            uint64_t rx_b = 0, rx_p = 0, rx_e = 0, rx_d = 0, rx_f = 0, rx_fr = 0, rx_c = 0, rx_m = 0;
            uint64_t tx_b = 0;
            if (!(iss >> rx_b >> rx_p >> rx_e >> rx_d >> rx_f >> rx_fr >> rx_c >> rx_m >> tx_b)) continue;

            cur_net[ifname] = {rx_b, tx_b};
            if (ifname == "lo") continue;

            NetIfaceInfo ni;
            ni.name = ifname;
            ni.rx_bytes = rx_b;
            ni.tx_bytes = tx_b;
            std::string ndir = "/sys/class/net/" + ifname;
            ni.state = read_str(ndir + "/operstate", "unknown");
            ni.mac = read_str(ndir + "/address");
            ni.driver = symlink_basename(ndir + "/device/driver");
            uint64_t spd = 0, mtu = 0;
            if (read_u64(ndir + "/speed", spd) && spd < 1000000ULL) ni.speed_mbps = static_cast<int>(spd);
            if (read_u64(ndir + "/mtu", mtu)) ni.mtu = static_cast<int>(mtu);

            // Physical NICs have a /device symlink; virtual TUN/VPN/bridge/docker interfaces do not
            // and would otherwise double-count traffic already measured on the physical NIC.
            struct stat dev_st{};
            bool is_physical = (::stat((ndir + "/device").c_str(), &dev_st) == 0);
            if (is_physical) has_phys_nic = true;

            auto it = prev_net_.find(ifname);
            if (it != prev_net_.end() && dt_sec > 0.05) {
                if (rx_b >= it->second.rx_bytes) ni.rx_bps = static_cast<double>(rx_b - it->second.rx_bytes) / dt_sec;
                if (tx_b >= it->second.tx_bytes) ni.tx_bps = static_cast<double>(tx_b - it->second.tx_bytes) / dt_sec;
                all_rx_bps += ni.rx_bps;
                all_tx_bps += ni.tx_bps;
                if (is_physical) {
                    phys_rx_bps += ni.rx_bps;
                    phys_tx_bps += ni.tx_bps;
                }
            }
            snap.net_ifaces.push_back(std::move(ni));
        }
        snap.total_net_rx_bps = has_phys_nic ? phys_rx_bps : all_rx_bps;
        snap.total_net_tx_bps = has_phys_nic ? phys_tx_bps : all_tx_bps;
        prev_net_ = std::move(cur_net);
    }

    // 8. DRM GPUs (/sys/class/drm/card*)
    {
        for (const auto& entry : list_dir("/sys/class/drm")) {
            if (entry.rfind("card", 0) != 0 || entry.find('-') != std::string::npos) continue;
            std::string dev_dir = "/sys/class/drm/" + entry + "/device";
            std::string vend = read_str(dev_dir + "/vendor");
            if (vend.empty()) continue;

            DrmGpuInfo gi;
            gi.card = entry;
            gi.vendor = pci_vendor_name(vend);
            gi.device_id = read_str(dev_dir + "/device");
            gi.driver = symlink_basename(dev_dir + "/driver");
            gi.slot = symlink_basename(dev_dir);

            uint64_t val = 0;
            if (read_u64(dev_dir + "/gpu_busy_percent", val)) gi.busy_pct = static_cast<double>(val);
            if (read_u64(dev_dir + "/mem_info_vram_used", val)) gi.vram_used_bytes = val;
            if (read_u64(dev_dir + "/mem_info_vram_total", val)) gi.vram_total_bytes = val;

            for (const auto& hw : list_dir(dev_dir + "/hwmon")) {
                std::string hdir = dev_dir + "/hwmon/" + hw;
                if (gi.temp_c < 0.0 && read_u64(hdir + "/temp1_input", val)) {
                    gi.temp_c = static_cast<double>(val) / 1000.0;
                }
                if (gi.power_w < 0.0 && (read_u64(hdir + "/power1_average", val) || read_u64(hdir + "/power1_input", val))) {
                    gi.power_w = static_cast<double>(val) / 1000000.0;
                }
            }
            snap.drm_gpus.push_back(std::move(gi));
        }
    }

    // 8b. Direct NVIDIA kernel driver live telemetry (NVML ioctl, never wakes suspended dGPU)
    if (probe_nvidia_kernel_live(snap.nv_gpu)) {
        for (auto& gi : snap.drm_gpus) {
            if (gi.driver == "nvidia") {
                if (gi.busy_pct < 0.0 && snap.nv_gpu.util_pct >= 0.0) gi.busy_pct = snap.nv_gpu.util_pct;
                if (gi.temp_c < 0.0 && snap.nv_gpu.temp_c >= 0.0) gi.temp_c = snap.nv_gpu.temp_c;
                if (gi.power_w < 0.0 && snap.nv_gpu.power_draw_w >= 0.0) gi.power_w = snap.nv_gpu.power_draw_w;
                if (gi.vram_used_bytes == 0 && snap.nv_gpu.mem_used_mib >= 0.0) {
                    gi.vram_used_bytes = static_cast<uint64_t>(snap.nv_gpu.mem_used_mib * 1024.0 * 1024.0);
                }
                if (gi.vram_total_bytes == 0 && snap.nv_gpu.mem_total_mib > 0.0) {
                    gi.vram_total_bytes = static_cast<uint64_t>(snap.nv_gpu.mem_total_mib * 1024.0 * 1024.0);
                }
            }
        }
    }

    prev_tick_ms_ = now_ms;
    prev_uptime_sec_ = cur_uptime_sec;
    return snap;
}

SysMonitor::~SysMonitor() {
    close_nvml();
}

void SysMonitor::close_nvml() {
    if (nvml_lib_) {
        if (nvml_ready_) {
            using ShutdownFn = int (*)();
            auto fn = reinterpret_cast<ShutdownFn>(::dlsym(nvml_lib_, "nvmlShutdown"));
            if (fn) fn();
        }
        ::dlclose(nvml_lib_);
        nvml_lib_ = nullptr;
    }
    nvml_dev_ = nullptr;
    nvml_ready_ = false;
}

bool SysMonitor::probe_nvidia_kernel_live(NvidiaGpuLive& out) {
    out = NvidiaGpuLive{};
    if (!nv_pci_scanned_) {
        nv_pci_scanned_ = true;
        for (const auto& slot : list_dir("/sys/bus/pci/devices")) {
            std::string pdir = "/sys/bus/pci/devices/" + slot;
            if (read_str(pdir + "/vendor") == "0x10de" &&
                read_str(pdir + "/class").rfind("0x03", 0) == 0) {
                nv_pci_slot_ = slot;
                break;
            }
        }
    }
    if (nv_pci_slot_.empty()) return false;
    // Never touch NVML when the dGPU is D3-suspended; release any open NVML handle on suspend.
    if (read_str("/sys/bus/pci/devices/" + nv_pci_slot_ + "/power/runtime_status") != "active") {
        if (nvml_lib_) {
            close_nvml();
            nvml_tried_ = false;
        }
        return false;
    }

    if (!nvml_tried_) {
        nvml_tried_ = true;
        nvml_lib_ = ::dlopen("libnvidia-ml.so.1", RTLD_LAZY | RTLD_LOCAL);
        if (nvml_lib_) {
            using InitFn = int (*)();
            using HandleFn = int (*)(unsigned int, void**);
            auto init_fn = reinterpret_cast<InitFn>(::dlsym(nvml_lib_, "nvmlInit_v2"));
            auto handle_fn = reinterpret_cast<HandleFn>(::dlsym(nvml_lib_, "nvmlDeviceGetHandleByIndex_v2"));
            if (init_fn && handle_fn && init_fn() == 0) {
                nvml_ready_ = true;
                if (handle_fn(0, &nvml_dev_) != 0) nvml_dev_ = nullptr;
            }
        }
    }
    if (!nvml_ready_ || !nvml_dev_) return false;

    using NameFn = int (*)(void*, char*, unsigned int);
    using UintFn = int (*)(void*, unsigned int*);
    using TempFn = int (*)(void*, unsigned int, unsigned int*);
    using ClockFn = int (*)(void*, unsigned int, unsigned int*);
    struct NvmlUtil { unsigned int gpu; unsigned int memory; };
    using UtilFn = int (*)(void*, NvmlUtil*);
    struct NvmlMem { unsigned long long total; unsigned long long free; unsigned long long used; };
    using MemFn = int (*)(void*, NvmlMem*);

    auto fn_name = reinterpret_cast<NameFn>(::dlsym(nvml_lib_, "nvmlDeviceGetName"));
    auto fn_pwr = reinterpret_cast<UintFn>(::dlsym(nvml_lib_, "nvmlDeviceGetPowerUsage"));
    auto fn_cap = reinterpret_cast<UintFn>(::dlsym(nvml_lib_, "nvmlDeviceGetEnforcedPowerLimit"));
    auto fn_temp = reinterpret_cast<TempFn>(::dlsym(nvml_lib_, "nvmlDeviceGetTemperature"));
    auto fn_util = reinterpret_cast<UtilFn>(::dlsym(nvml_lib_, "nvmlDeviceGetUtilizationRates"));
    auto fn_mem = reinterpret_cast<MemFn>(::dlsym(nvml_lib_, "nvmlDeviceGetMemoryInfo"));
    auto fn_clk = reinterpret_cast<ClockFn>(::dlsym(nvml_lib_, "nvmlDeviceGetClockInfo"));

    out.active = true;
    char name_buf[96] = {};
    if (fn_name && fn_name(nvml_dev_, name_buf, sizeof(name_buf)) == 0) {
        out.name = name_buf;
    }
    unsigned int val = 0;
    if (fn_pwr && fn_pwr(nvml_dev_, &val) == 0) out.power_draw_w = static_cast<double>(val) / 1000.0;
    if (fn_cap && fn_cap(nvml_dev_, &val) == 0) out.power_cap_w = static_cast<double>(val) / 1000.0;
    if (fn_temp && fn_temp(nvml_dev_, 0, &val) == 0) out.temp_c = static_cast<double>(val);
    NvmlUtil u{};
    if (fn_util && fn_util(nvml_dev_, &u) == 0) out.util_pct = static_cast<double>(u.gpu);
    NvmlMem m{};
    if (fn_mem && fn_mem(nvml_dev_, &m) == 0) {
        out.mem_used_mib = static_cast<double>(m.used) / (1024.0 * 1024.0);
        out.mem_total_mib = static_cast<double>(m.total) / (1024.0 * 1024.0);
    }
    if (fn_clk && fn_clk(nvml_dev_, 1, &val) == 0) out.sm_clock_mhz = static_cast<double>(val);
    if (fn_clk && fn_clk(nvml_dev_, 2, &val) == 0) out.mem_clock_mhz = static_cast<double>(val);
    return true;
}

HardwareSnapshot SysMonitor::scan_hardware() {
    HardwareSnapshot hw;

    // 1. System / DMI / uname
    {
        struct utsname u{};
        if (::uname(&u) == 0) {
            hw.system.hostname = u.nodename;
            hw.system.kernel = u.release;
            hw.system.arch = u.machine;
        }
        std::ifstream os("/etc/os-release");
        std::string line;
        while (std::getline(os, line)) {
            if (line.rfind("PRETTY_NAME=", 0) == 0) {
                std::string v = line.substr(12);
                if (v.size() >= 2 && v.front() == '"' && v.back() == '"') {
                    v = v.substr(1, v.size() - 2);
                }
                hw.system.os_name = v;
                break;
            }
        }
        hw.system.sys_vendor = read_str("/sys/class/dmi/id/sys_vendor");
        hw.system.product_name = read_str("/sys/class/dmi/id/product_name");
        hw.system.board_name = read_str("/sys/class/dmi/id/board_name");
        hw.system.bios_version = read_str("/sys/class/dmi/id/bios_version");
        hw.system.bios_date = read_str("/sys/class/dmi/id/bios_date");
    }

    // 2. CPU Static Info
    {
        std::ifstream cifs("/proc/cpuinfo");
        std::string line;
        std::set<std::string> phys_cores;
        std::string cur_phys, cur_core;
        int threads = 0;
        std::string flags_line;
        while (std::getline(cifs, line)) {
            auto colon = line.find(':');
            if (colon == std::string::npos) {
                if (!cur_core.empty()) phys_cores.insert(cur_phys + ":" + cur_core);
                cur_phys.clear();
                cur_core.clear();
                continue;
            }
            std::string k = trim_str(line.substr(0, colon));
            std::string v = trim_str(line.substr(colon + 1));
            if (k == "processor") ++threads;
            else if (k == "model name" && hw.cpu.model.empty()) hw.cpu.model = v;
            else if (k == "vendor_id" && hw.cpu.vendor.empty()) hw.cpu.vendor = v;
            else if (k == "physical id") cur_phys = v;
            else if (k == "core id") cur_core = v;
            else if (k == "flags" && flags_line.empty()) flags_line = v;
        }
        if (!cur_core.empty()) phys_cores.insert(cur_phys + ":" + cur_core);
        hw.cpu.logical_threads = threads;
        hw.cpu.physical_cores = phys_cores.empty() ? threads : static_cast<int>(phys_cores.size());

        std::vector<std::string> feat;
        for (const char* f : {"avx512f", "avx2", "avx", "fma", "aes", "sha_ni", "svm", "vmx"}) {
            if (flags_line.find(f) != std::string::npos) feat.emplace_back(f);
        }
        for (size_t i = 0; i < feat.size(); ++i) {
            if (i) hw.cpu.features += ", ";
            hw.cpu.features += feat[i];
        }

        // Cache sizes from cpu0
        std::string caches;
        for (const auto& idx : list_dir("/sys/devices/system/cpu/cpu0/cache")) {
            if (idx.rfind("index", 0) != 0) continue;
            std::string cdir = "/sys/devices/system/cpu/cpu0/cache/" + idx;
            std::string lvl = read_str(cdir + "/level");
            std::string typ = read_str(cdir + "/type");
            std::string sz = read_str(cdir + "/size");
            if (!lvl.empty() && !sz.empty()) {
                if (!caches.empty()) caches += " · ";
                caches += "L" + lvl;
                if (typ == "Instruction") caches += "i";
                else if (typ == "Data") caches += "d";
                caches += " " + sz;
            }
        }
        hw.cpu.caches = std::move(caches);
    }

    // 2b. Per-CCD Topology & Kernel ryzen_smu_drv Info
    {
        struct CoreTopo {
            int die_id = 0;
            int core_id = 0;
            std::vector<int> threads;
            std::string l3_size;
            std::string gov;
            std::string epp;
            int min_mhz = 0;
            int max_mhz = 0;
        };
        std::map<int, CoreTopo> by_first_cpu;
        bool has_multi_die = false;

        for (const auto& entry : list_dir("/sys/devices/system/cpu")) {
            if (entry.rfind("cpu", 0) != 0 || entry.size() <= 3 ||
                !std::isdigit(static_cast<unsigned char>(entry[3]))) {
                continue;
            }
            int cpu_idx = std::atoi(entry.c_str() + 3);
            std::string cdir = "/sys/devices/system/cpu/" + entry;
            std::string sibs = read_str(cdir + "/topology/core_cpus_list");
            if (sibs.empty()) continue;

            int first_cpu = std::atoi(sibs.c_str());
            uint64_t die_v = 0, core_v = 0;
            int die_id = read_u64(cdir + "/topology/die_id", die_v) ? static_cast<int>(die_v) : 0;
            int core_id = read_u64(cdir + "/topology/core_id", core_v) ? static_cast<int>(core_v) : cpu_idx;
            if (die_id > 0) has_multi_die = true;

            auto& ct = by_first_cpu[first_cpu];
            if (ct.threads.empty()) {
                ct.die_id = die_id;
                ct.core_id = core_id;
                ct.l3_size = read_str(cdir + "/cache/index3/size");
                ct.gov = read_str(cdir + "/cpufreq/scaling_governor");
                ct.epp = read_str(cdir + "/cpufreq/energy_performance_preference");
                uint64_t fmin = 0, fmax = 0;
                if (read_u64(cdir + "/cpufreq/scaling_min_freq", fmin)) ct.min_mhz = static_cast<int>(fmin / 1000ULL);
                if (read_u64(cdir + "/cpufreq/scaling_max_freq", fmax)) ct.max_mhz = static_cast<int>(fmax / 1000ULL);
            }
            ct.threads.push_back(cpu_idx);
        }

        std::map<int, CcdInfo> ccd_map;
        int phys_idx = 0;
        for (const auto& [first_cpu, ct] : by_first_cpu) {
            (void)first_cpu;
            int ccd = has_multi_die ? ct.die_id : (ct.core_id / 8);
            auto& ci = ccd_map[ccd];
            ci.ccd_id = ccd;
            ci.core_count += 1;
            ci.thread_count += static_cast<int>(ct.threads.size());
            ci.core_indices.push_back(phys_idx++);
            for (int t : ct.threads) ci.cpu_threads.push_back(t);
            if (ci.l3_cache.empty()) ci.l3_cache = ct.l3_size;
            if (ci.governor.empty()) ci.governor = ct.gov;
            if (ci.epp.empty()) ci.epp = ct.epp;
            if (ci.min_mhz == 0 || (ct.min_mhz > 0 && ct.min_mhz < ci.min_mhz)) ci.min_mhz = ct.min_mhz;
            if (ct.max_mhz > ci.max_mhz) ci.max_mhz = ct.max_mhz;
        }
        for (auto& [id, ci] : ccd_map) {
            (void)id;
            hw.ccds.push_back(std::move(ci));
        }

        // Read /sys/kernel/ryzen_smu_drv directly
        std::string smu_dir = "/sys/kernel/ryzen_smu_drv";
        std::string cn = read_str(smu_dir + "/codename");
        if (!cn.empty()) {
            hw.ryzen_smu.loaded = true;
            hw.ryzen_smu.codename_id = cn;
            int id = std::atoi(cn.c_str());
            switch (id) {
                case 20: hw.ryzen_smu.codename = "Raphael"; break;
                case 21: hw.ryzen_smu.codename = "Phoenix"; break;
                case 22: hw.ryzen_smu.codename = "StrixPoint"; break;
                case 23: hw.ryzen_smu.codename = "GraniteRidge"; break;
                case 24: hw.ryzen_smu.codename = "HawkPoint"; break;
                case 25: hw.ryzen_smu.codename = "StormPeak"; break;
                case 26: hw.ryzen_smu.codename = "StrixHalo"; break;
                case 12: hw.ryzen_smu.codename = "Vermeer"; break;
                case 11: hw.ryzen_smu.codename = "Rembrandt"; break;
                case 14: hw.ryzen_smu.codename = "Cezanne"; break;
                default: hw.ryzen_smu.codename = "ID " + cn; break;
            }
            hw.ryzen_smu.drv_version = read_str(smu_dir + "/drv_version");
            hw.ryzen_smu.mp1_if_version = read_str(smu_dir + "/mp1_if_version");
            hw.ryzen_smu.version = read_str(smu_dir + "/version");
        }
    }

    // 3. PCI Devices
    {
        for (const auto& slot : list_dir("/sys/bus/pci/devices")) {
            std::string pdir = "/sys/bus/pci/devices/" + slot;
            PciDeviceInfo pd;
            pd.slot = slot;
            std::string cls = read_str(pdir + "/class");
            pd.category = pci_class_name(cls);
            std::string vend = read_str(pdir + "/vendor");
            std::string dev = read_str(pdir + "/device");
            if (vend.rfind("0x", 0) == 0) vend = vend.substr(2);
            if (dev.rfind("0x", 0) == 0) dev = dev.substr(2);
            pd.vendor_device = pci_vendor_name(vend) + " [" + vend + ":" + dev + "]";
            pd.driver = symlink_basename(pdir + "/driver");
            hw.pci_devices.push_back(std::move(pd));
        }
    }

    // 4. USB Devices
    {
        for (const auto& port : list_dir("/sys/bus/usb/devices")) {
            std::string udir = "/sys/bus/usb/devices/" + port;
            std::string vid = read_str(udir + "/idVendor");
            std::string pid = read_str(udir + "/idProduct");
            if (vid.empty() || pid.empty()) continue;
            UsbDeviceInfo ud;
            ud.port = port;
            ud.id = vid + ":" + pid;
            ud.product = read_str(udir + "/product", "USB Device");
            ud.manufacturer = read_str(udir + "/manufacturer");
            ud.speed_mbps = read_str(udir + "/speed");
            hw.usb_devices.push_back(std::move(ud));
        }
    }

    // 5. All Hwmon Sensors
    {
        for (const auto& hwname : list_dir("/sys/class/hwmon")) {
            std::string hdir = "/sys/class/hwmon/" + hwname;
            std::string chip = read_str(hdir + "/name", hwname);
            for (const auto& f : list_dir(hdir)) {
                auto add_reading = [&](const std::string& kind, const std::string& lbl_file, const std::string& val_str) {
                    HwmonReading r;
                    r.chip = chip;
                    r.kind = kind;
                    r.label = read_str(hdir + "/" + lbl_file, f);
                    r.value_str = val_str;
                    hw.hwmon_readings.push_back(std::move(r));
                };
                uint64_t v = 0;
                char buf[32];
                if (f.rfind("temp", 0) == 0 && f.size() > 6 && f.substr(f.size() - 6) == "_input") {
                    if (read_u64(hdir + "/" + f, v)) {
                        std::snprintf(buf, sizeof(buf), "%.1f °C", static_cast<double>(v) / 1000.0);
                        std::string base = f.substr(0, f.size() - 6);
                        add_reading("temp", base + "_label", buf);
                    }
                } else if (f.rfind("fan", 0) == 0 && f.size() > 6 && f.substr(f.size() - 6) == "_input") {
                    if (read_u64(hdir + "/" + f, v)) {
                        std::snprintf(buf, sizeof(buf), "%llu RPM", static_cast<unsigned long long>(v));
                        std::string base = f.substr(0, f.size() - 6);
                        add_reading("fan", base + "_label", buf);
                    }
                } else if (f.rfind("in", 0) == 0 && f.size() > 6 && f.substr(f.size() - 6) == "_input") {
                    if (read_u64(hdir + "/" + f, v)) {
                        std::snprintf(buf, sizeof(buf), "%.3f V", static_cast<double>(v) / 1000.0);
                        std::string base = f.substr(0, f.size() - 6);
                        add_reading("volt", base + "_label", buf);
                    }
                } else if (f.rfind("power", 0) == 0 && f.size() > 8 &&
                           (f.substr(f.size() - 8) == "_average" || f.substr(f.size() - 6) == "_input")) {
                    if (read_u64(hdir + "/" + f, v)) {
                        std::snprintf(buf, sizeof(buf), "%.2f W", static_cast<double>(v) / 1000000.0);
                        auto pos = f.rfind('_');
                        add_reading("power", f.substr(0, pos) + "_label", buf);
                    }
                }
            }
        }
    }

    return hw;
}

} // namespace rc
