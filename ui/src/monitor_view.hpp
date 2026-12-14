#pragma once
#include "charts.hpp"
#include "controller.hpp"
#include "i18n.hpp"
#include "state.hpp"
#include "sys_monitor.hpp"
#include "theme.hpp"
#include "ui.hpp"
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <unordered_set>
#include <vector>

namespace rc {

class ProcessTableWidget;
class CoreBarsWidget;

struct ProcessTreeMeta {
    int depth = 0;
    uint64_t guide_mask = 0;
    bool is_last = true;
    bool has_children = false;
    bool collapsed = false;
    bool filter_context = false;
    int descendant_count = 0;
};

class MonitorView {
public:
    MonitorView(AppState* state, I18n* i18n, ThemeEngine* theme, AppActions actions);
    ~MonitorView() = default;

    std::unique_ptr<Widget> take_widget() { return std::move(outer_owned_); }
    Widget* widget() const { return outer_; }

    // Called every ~1s ONLY while MonitorView is active.
    void tick();
    // Called when AppState updates from daemon (e.g., GPU, SMU, fans, telemetry).
    void refresh_from_state();
    void redraw_charts();

    static void build_process_tree(const std::vector<ProcessInfo>& procs,
                                   const std::string& filter_lower,
                                   int sort_col, bool sort_desc,
                                   const std::unordered_set<int>& collapsed_pids,
                                   std::vector<ProcessInfo>& out_rows,
                                   std::vector<ProcessTreeMeta>& out_meta);

private:
    void build();
    void rebuild_apps_list(bool force_reorder = false);
    void rebuild_process_list(bool force_reorder = false);
    void update_selected_app_bar();
    void update_selected_bar();
    void refresh_performance();
    void ensure_hardware_scanned(bool force = false);
    void kill_selected_app(int sig);
    void kill_selected(int sig);

    AppState* state_;
    I18n* i18n_;
    ThemeEngine* theme_;
    AppActions act_;

    SysMonitor sysmon_;
    LiveSnapshot live_;
    HardwareSnapshot hw_;
    bool hw_scanned_ = false;
    bool paused_ = false;

    std::string active_tab_ = "apps"; // "apps" | "procs" | "perf" | "hw"
    std::string filter_text_;
    std::string app_filter_text_;
    int sort_col_ = 4; // 0=name, 1=pid, 2=user, 3=state/count, 4=cpu, 5=mem, 6=threads
    bool sort_desc_ = true;
    int app_sort_col_ = 5;
    bool app_sort_desc_ = true;
    int selected_pid_ = -1;
    std::string selected_app_name_;
    bool tree_mode_ = true;
    std::unordered_set<int> collapsed_pids_;

    // Local 60s histories (freed when MonitorView is destroyed)
    std::deque<Sample> hist_cpu_;
    std::deque<Sample> hist_mem_;
    std::deque<Sample> hist_gpu_;
    std::deque<Sample> hist_net_;
    std::deque<Sample> hist_disk_;

    std::unique_ptr<Box> outer_owned_;
    Box* outer_ = nullptr;

    // Top summary + sub-tab bar
    SegmentedBar* sub_tabs_ = nullptr;
    Label* lbl_sum_cpu_ = nullptr;
    Label* lbl_sum_mem_ = nullptr;
    Label* lbl_sum_gpu_ = nullptr;
    Label* lbl_sum_procs_ = nullptr;
    Label* lbl_sum_net_ = nullptr;
    Label* lbl_sum_disk_ = nullptr;

    StackBox* stack_ = nullptr;

    // Tab 0: Opened Apps
    TextInput* search_app_ = nullptr;
    Button* btn_app_pause_ = nullptr;
    Button* btn_end_app_ = nullptr;
    Button* btn_kill_app_ = nullptr;
    ProcessTableWidget* app_table_ = nullptr;
    Label* lbl_sel_app_ = nullptr;

    // Tab 1: Processes
    TextInput* search_proc_ = nullptr;
    Button* btn_tree_ = nullptr;
    Button* btn_pause_ = nullptr;
    Button* btn_end_proc_ = nullptr;
    Button* btn_kill_proc_ = nullptr;
    ProcessTableWidget* proc_table_ = nullptr;
    Label* lbl_sel_proc_ = nullptr;

    // Tab 2: Performance
    ScrollView* perf_scroll_ = nullptr;
    RingGauge* ring_cpu_ = nullptr;
    Label* lbl_cpu_val_ = nullptr;
    Label* lbl_cpu_sub_ = nullptr;
    TimeChart* chart_cpu_ = nullptr;
    CoreBarsWidget* core_bars_ = nullptr;

    RingGauge* ring_mem_ = nullptr;
    Label* lbl_mem_val_ = nullptr;
    Label* lbl_mem_sub_ = nullptr;
    TimeChart* chart_mem_ = nullptr;
    Label* lbl_mem_detail_ = nullptr;

    RingGauge* ring_gpu_ = nullptr;
    Label* lbl_gpu_val_ = nullptr;
    Label* lbl_gpu_sub_ = nullptr;
    TimeChart* chart_gpu_ = nullptr;
    Label* lbl_gpu_detail_ = nullptr;
    SwitchToggle* sw_gpu_poll_ = nullptr;

    Label* lbl_net_val_ = nullptr;
    TimeChart* chart_net_ = nullptr;
    Box* net_list_box_ = nullptr;

    Label* lbl_disk_val_ = nullptr;
    TimeChart* chart_disk_ = nullptr;
    Box* disk_list_box_ = nullptr;
    Box* mount_list_box_ = nullptr;

    // Tab 3: Hardware
    ScrollView* hw_scroll_ = nullptr;
    Box* hw_body_ = nullptr;
    Box* hw_sys_box_ = nullptr;
    Box* hw_cpu_box_ = nullptr;
    Box* hw_ccd_box_ = nullptr;
    Box* hw_gpu_box_ = nullptr;
    Box* hw_power_box_ = nullptr;
    Box* hw_sensor_box_ = nullptr;
    Box* hw_pci_box_ = nullptr;
    Box* hw_usb_box_ = nullptr;
};

} // namespace rc
