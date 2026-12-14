#pragma once
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace rc {

struct CoreUsage {
    int id = 0;
    double pct = 0.0;
    int mhz = 0;
};

struct ProcessInfo {
    int pid = 0;
    int ppid = 0;
    uint32_t uid = 0;
    std::string user;
    std::string name;
    std::string cmdline;
    char state = 'S';
    int threads = 1;
    int nice = 0;
    double cpu_pct = 0.0;
    uint64_t rss_kib = 0;
    uint64_t vsz_kib = 0;
    uint64_t total_jiffies = 0;
    uint64_t starttime = 0;
    std::string icon;
};

struct OpenedAppInfo {
    std::string app_name;
    std::string exec_name;
    std::string icon;
    std::string user;
    int main_pid = 0;
    int nice = 0;
    std::vector<int> pids;
    double cpu_pct = 0.0;
    uint64_t rss_kib = 0;
    int threads = 0;
};

struct DiskInfo {
    std::string name;
    std::string model;
    std::string kind; // "NVMe" | "SSD" | "HDD"
    uint64_t size_bytes = 0;
    double read_bps = 0.0;
    double write_bps = 0.0;
};

struct MountInfo {
    std::string device;
    std::string mountpoint;
    std::string fstype;
    uint64_t total_bytes = 0;
    uint64_t used_bytes = 0;
    uint64_t avail_bytes = 0;
    double used_pct = 0.0;
};

struct NetIfaceInfo {
    std::string name;
    std::string state; // "up" | "down" | "unknown"
    std::string mac;
    std::string driver;
    int speed_mbps = -1;
    int mtu = 0;
    uint64_t rx_bytes = 0;
    uint64_t tx_bytes = 0;
    double rx_bps = 0.0;
    double tx_bps = 0.0;
};

struct DrmGpuInfo {
    std::string card;
    std::string slot;
    std::string vendor;
    std::string device_id;
    std::string driver;
    double busy_pct = -1.0;
    double temp_c = -1.0;
    double power_w = -1.0;
    uint64_t vram_used_bytes = 0;
    uint64_t vram_total_bytes = 0;
};

struct NvidiaGpuLive {
    bool active = false;
    std::string name;
    double util_pct = -1.0;
    double temp_c = -1.0;
    double power_draw_w = -1.0;
    double power_cap_w = -1.0;
    double sm_clock_mhz = -1.0;
    double mem_clock_mhz = -1.0;
    double mem_used_mib = -1.0;
    double mem_total_mib = -1.0;
};

struct CpuHwInfo {
    std::string model;
    std::string vendor;
    int physical_cores = 0;
    int logical_threads = 0;
    std::string caches;
    std::string features;
};

struct SystemHwInfo {
    std::string hostname;
    std::string os_name;
    std::string kernel;
    std::string arch;
    std::string sys_vendor;
    std::string product_name;
    std::string board_name;
    std::string bios_version;
    std::string bios_date;
};

struct PciDeviceInfo {
    std::string slot;
    std::string category;
    std::string vendor_device;
    std::string driver;
};

struct UsbDeviceInfo {
    std::string port;
    std::string id;
    std::string product;
    std::string manufacturer;
    std::string speed_mbps;
};

struct HwmonReading {
    std::string chip;
    std::string label;
    std::string kind; // "temp" | "fan" | "volt" | "power" | "pwm"
    std::string value_str;
};

struct CcdInfo {
    int ccd_id = 0;
    int core_count = 0;
    int thread_count = 0;
    std::vector<int> core_indices;
    std::vector<int> cpu_threads;
    std::string l3_cache;
    std::string governor;
    std::string epp;
    int min_mhz = 0;
    int max_mhz = 0;
};

struct RyzenSmuSysfsInfo {
    bool loaded = false;
    std::string codename_id;
    std::string codename;
    std::string drv_version;
    std::string mp1_if_version;
    std::string version;
};

struct LiveSnapshot {
    int64_t timestamp_ms = 0;

    // CPU
    double cpu_pct = 0.0;
    int cpu_avg_mhz = 0;
    std::vector<CoreUsage> cores;
    double load_1m = 0.0;
    double load_5m = 0.0;
    double load_15m = 0.0;
    uint64_t uptime_sec = 0;
    uint64_t ctxt_per_sec = 0;
    uint64_t intr_per_sec = 0;
    int procs_running = 0;
    int procs_blocked = 0;

    // Memory & Swap (KiB)
    uint64_t mem_total_kib = 0;
    uint64_t mem_used_kib = 0;
    uint64_t mem_avail_kib = 0;
    uint64_t mem_cached_kib = 0;
    uint64_t mem_buffers_kib = 0;
    uint64_t mem_shared_kib = 0;
    uint64_t swap_total_kib = 0;
    uint64_t swap_used_kib = 0;

    // Subsystems
    std::vector<ProcessInfo> processes;
    std::vector<OpenedAppInfo> opened_apps;
    int total_threads = 0;
    std::vector<DiskInfo> disks;
    double total_disk_read_bps = 0.0;
    double total_disk_write_bps = 0.0;
    std::vector<MountInfo> mounts;
    std::vector<NetIfaceInfo> net_ifaces;
    double total_net_rx_bps = 0.0;
    double total_net_tx_bps = 0.0;
    std::vector<DrmGpuInfo> drm_gpus;
    NvidiaGpuLive nv_gpu;
};

struct HardwareSnapshot {
    SystemHwInfo system;
    CpuHwInfo cpu;
    std::vector<CcdInfo> ccds;
    RyzenSmuSysfsInfo ryzen_smu;
    std::vector<PciDeviceInfo> pci_devices;
    std::vector<UsbDeviceInfo> usb_devices;
    std::vector<HwmonReading> hwmon_readings;
};

class SysMonitor {
public:
    SysMonitor() = default;
    ~SysMonitor();
    SysMonitor(const SysMonitor&) = delete;
    SysMonitor& operator=(const SysMonitor&) = delete;

    void set_prefer_zh(bool zh) {
        if (prefer_zh_ != zh) {
            prefer_zh_ = zh;
            desktop_loaded_ = false;
        }
    }
    LiveSnapshot tick_live();
    HardwareSnapshot scan_hardware();

    static bool signal_process(int pid, int sig, std::string& err_out);
    static bool signal_app(const std::vector<int>& pids, int sig, std::string& err_out);
    static bool set_process_priority(int pid, int nice_val, std::string& err_out, bool* need_root = nullptr);
    static bool set_app_priority(const std::vector<int>& pids, int nice_val, std::string& err_out, bool* need_root = nullptr);
    static std::string resolve_icon_path(const std::string& icon_name);
    static bool parse_systemd_app_id(const std::string& cgroup_text, std::string& app_id_out, bool& is_autostart_out);
    static std::string extract_app_slice_unit_path(const std::string& cgroup_text);
    static double compute_proc_cpu_pct(bool has_prev, uint64_t prev_starttime, uint64_t prev_jiffies,
                                       uint64_t cur_starttime, uint64_t cur_jiffies,
                                       uint64_t delta_cpu_total, bool has_prev_tick,
                                       double prev_uptime_sec, long clk_tck);
    static uint64_t fallback_private_rss_kib(uint64_t raw_rss_kib, uint64_t shared_kib);
    static std::string format_bytes(uint64_t bytes);
    static std::string format_rate(double bps);
    static std::string format_uptime(uint64_t sec);

private:
    struct CpuTimes {
        uint64_t active = 0;
        uint64_t total = 0;
    };
    struct DiskCounters {
        uint64_t read_sectors = 0;
        uint64_t write_sectors = 0;
    };
    struct NetCounters {
        uint64_t rx_bytes = 0;
        uint64_t tx_bytes = 0;
    };

    struct ProcCpuEntry {
        uint64_t starttime = 0;
        uint64_t jiffies = 0;
    };
    struct PssCacheEntry {
        uint64_t starttime = 0;
        uint64_t rss_kib = 0;
        uint64_t shared_kib = 0;
        uint64_t pss_kib = 0;
    };

    int64_t prev_tick_ms_ = 0;
    double prev_uptime_sec_ = 0.0;
    uint32_t tick_count_ = 0;
    CpuTimes prev_cpu_total_{};
    std::vector<CpuTimes> prev_cores_;
    uint64_t prev_ctxt_ = 0;
    uint64_t prev_intr_ = 0;
    std::unordered_map<int, ProcCpuEntry> prev_proc_cpu_;
    std::unordered_map<std::string, uint64_t> prev_cgroup_cpu_usec_;
    std::unordered_map<int, PssCacheEntry> pss_cache_;
    std::unordered_map<std::string, DiskCounters> prev_disk_;
    std::unordered_map<std::string, NetCounters> prev_net_;
    std::unordered_map<uint32_t, std::string> uid_cache_;

    struct DesktopAppMeta {
        std::string name;
        std::string icon;
        bool no_display = false;
    };
    bool prefer_zh_ = false;
    bool desktop_loaded_ = false;
    std::unordered_map<std::string, DesktopAppMeta> desktop_id_to_app_;
    std::unordered_map<std::string, DesktopAppMeta> exec_to_app_;

    // Direct NVML kernel driver reader (dlopen libnvidia-ml.so.1; gated on active PCI runtime status)
    void* nvml_lib_ = nullptr;
    void* nvml_dev_ = nullptr;
    bool nvml_tried_ = false;
    bool nvml_ready_ = false;
    std::string nv_pci_slot_;
    bool nv_pci_scanned_ = false;
    bool probe_nvidia_kernel_live(NvidiaGpuLive& out);
    void close_nvml();
    void ensure_desktop_apps_loaded();
};

} // namespace rc
