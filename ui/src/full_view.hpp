#pragma once
#include "charts.hpp"
#include "controller.hpp"
#include "i18n.hpp"
#include "state.hpp"
#include "theme.hpp"
#include "ui.hpp"
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace rc {

class FullView {
public:
    FullView(AppState* state, I18n* i18n, ThemeEngine* theme, AppActions actions);
    ~FullView() = default;

    std::unique_ptr<Widget> take_widget() { return std::move(outer_owned_); }
    Widget* widget() const { return outer_; }

    void refresh();
    void redraw_charts();

private:
    struct ChipGroup {
        WrapBox* box = nullptr;
        std::string last_sig;
        std::vector<std::pair<std::string, Button*>> items;
    };

    void build();
    void refresh_diff_bar();
    void rebuild_presets();
    void rebuild_sensors();
    void rebuild_chassis_zones();
    void sync_chassis_zone(const std::string& zid);
    void send_chassis_zone(const std::string& zid);
    void sync_chip_group(ChipGroup& grp,
                         const std::vector<std::pair<std::string, std::string>>& opts,
                         const std::string& active_id,
                         std::function<void(const std::string&)> on_pick);

    AppState* state_;
    I18n* i18n_;
    ThemeEngine* theme_;
    AppActions act_;
    bool syncing_ = false;

    std::unique_ptr<Box> outer_owned_;
    Box* outer_ = nullptr;
    ScrollView* scroll_ = nullptr;
    Box* body_ = nullptr;

    // Sticky top diff banner
    Box* diff_bar_ = nullptr;
    Label* lbl_diff_ = nullptr;
    Button* btn_diff_disc_ = nullptr;
    Button* btn_diff_apply_ = nullptr;

    // Section containers
    Box* sec_overview_ = nullptr;
    Box* sec_tuning_ = nullptr;
    Box* sec_cooling_ = nullptr;
    Box* sec_lighting_ = nullptr;
    Box* sec_system_ = nullptr;
    Box* sec_sensors_ = nullptr;

    // Overview Hero Bento Rings + Sparklines
    RingGauge* ring_cpu_ = nullptr;
    RingGauge* ring_cpu_load_ = nullptr;
    RingGauge* ring_gpu_ = nullptr;
    RingGauge* ring_fan_ = nullptr;

    Label* lbl_cpu_hero_ = nullptr;
    Label* lbl_cpu_sub_ = nullptr;
    Label* lbl_cpu_load_hero_ = nullptr;
    Label* lbl_gpu_hero_ = nullptr;
    Label* lbl_gpu_sub_ = nullptr;
    SwitchToggle* sw_gpu_poll_ = nullptr;
    Label* lbl_mem_sub_ = nullptr;
    Label* lbl_cool_hero_ = nullptr;
    Label* lbl_bat_sub_ = nullptr;
    Label* lbl_usbc_ = nullptr;

    TimeChart* chart_cpu_temp_ = nullptr;
    TimeChart* chart_cpu_load_ = nullptr;
    TimeChart* chart_gpu_util_ = nullptr;
    TimeChart* chart_power_w_ = nullptr;

    TextInput* search_sensors_ = nullptr;
    ResponsiveGrid* sensors_grid_ = nullptr;
    std::string last_sensor_sig_;
    std::vector<Label*> sensor_val_lbls_;

    // Presets
    TextInput* entry_preset_ = nullptr;
    WrapBox* presets_box_ = nullptr;
    std::string last_presets_sig_;

    // CPU & SMU Tuning
    Dropdown* drop_cpu_scope_ = nullptr;
    std::vector<std::string> scope_ids_;
    SwitchToggle* sw_cpu_boost_ = nullptr;
    CapsuleSlider* slider_cpu_min_ = nullptr;
    CapsuleSlider* slider_cpu_max_ = nullptr;
    ChipGroup seg_gov_;
    ChipGroup seg_epp_;
    ChipGroup seg_amd_pstate_;
    Box* row_amd_pstate_ = nullptr;
    Box* row_dyn_epp_ = nullptr;
    TextInput* entry_dyn_epp_ = nullptr;

    Pill* pill_smu_ = nullptr;
    SwitchToggle* sw_smu_en_ = nullptr;
    Label* cpu_power_label_ = nullptr;
    std::array<CapsuleSlider*, 3> cpu_power_sliders_{};
    CapsuleSlider* slider_smu_stime_ = nullptr;
    CapsuleSlider* slider_smu_sltime_ = nullptr;
    CapsuleSlider* slider_smu_tctl_ = nullptr;

    // GPU Tuning
    Pill* pill_gpu_tun_ = nullptr;
    Button* btn_gpu_apply_ = nullptr;
    Label* lbl_gpu_live_info_ = nullptr;
    CapsuleSlider* slider_gpu_pl_ = nullptr;
    SwitchToggle* sw_gpu_persist_ = nullptr;
    SwitchToggle* sw_gpu_lock_ = nullptr;
    Expander* gpu_adv_exp_ = nullptr;
    CapsuleSlider* slider_gpu_cmin_ = nullptr;
    CapsuleSlider* slider_gpu_cmax_ = nullptr;
    ChipGroup seg_gpu_mem_;
    Label* lbl_gpu_mem_note_ = nullptr;

    // AMD PBO & Curve Optimizer
    Pill* pill_pbo_ = nullptr;
    Button* btn_pbo_read_ = nullptr;
    Button* btn_pbo_discard_ = nullptr;
    Button* btn_pbo_apply_ = nullptr;
    Stepper* spin_pbo_all_co_ = nullptr;
    Label* lbl_pbo_co_row_ = nullptr;
    Button* btn_pbo_set_all_ = nullptr;
    Button* btn_pbo_multi_ = nullptr;
    Button* btn_pbo_confirm_ = nullptr;
    Button* btn_pbo_cancel_ = nullptr;
    Box* pbo_multi_bar_ = nullptr;
    std::vector<std::pair<int, Button*>> pbo_co_chips_;
    SwitchToggle* sw_pbo_fmax_ = nullptr;
    Stepper* spin_pbo_fmax_ = nullptr;
    SwitchToggle* sw_pbo_scalar_ = nullptr;
    Stepper* spin_pbo_scalar_ = nullptr;
    SwitchToggle* sw_pbo_limits_ = nullptr;
    Stepper* spin_pbo_ppt_ = nullptr;
    Stepper* spin_pbo_tdc_ = nullptr;
    Stepper* spin_pbo_edc_ = nullptr;
    Stepper* spin_pbo_chtc_ = nullptr;
    struct PboCcdGroup {
        Button* btn_toggle = nullptr;
        Label* lbl_title = nullptr;
        Label* lbl_sel = nullptr;
        Button* btn_reset = nullptr;
        Button* btn_dec = nullptr;
        Button* btn_inc = nullptr;
    };
    Box* pbo_ccds_box_ = nullptr;
    std::vector<PboCcdGroup> pbo_ccd_groups_;
    std::vector<Button*> pbo_core_tiles_;
    bool pbo_multi_mode_ = false;
    int pbo_multi_val_ = 0;
    std::vector<bool> pbo_core_selected_;
    std::string last_pbo_co_sig_;
    int last_pbo_core_count_ = 0;

    // Built-in Fans
    Pill* pill_fan_ = nullptr;
    SegmentedBar* seg_fan_mode_ = nullptr;
    SegmentedBar* seg_fan_chan_ = nullptr;
    std::string last_fan_chan_sig_;
    SegmentedBar* seg_fan_src_ = nullptr;
    FanCurveWidget* fan_curve_ = nullptr;
    Stepper* spin_fan_c_ = nullptr;
    Stepper* spin_fan_d_ = nullptr;
    CapsuleSlider* slider_fan_manual_ = nullptr;
    TextInput* entry_ec_ = nullptr;
    HexTextView* txt_ec_hex_ = nullptr;
    Label* lbl_ec_note_ = nullptr;

    // Liquid Cooler
    Pill* pill_cooler_ = nullptr;
    Dropdown* drop_cooler_dev_ = nullptr;
    std::vector<std::string> cooler_dev_paths_;
    Button* btn_cooler_conn_ = nullptr;
    SwitchToggle* sw_cooler_auto_ = nullptr;
    Label* lbl_cooler_fw_ = nullptr;
    ChipGroup seg_cooler_pump_;
    CapsuleSlider* slider_pump_pwm_ = nullptr;
    SegmentedBar* seg_cooler_fan_mode_ = nullptr;
    SegmentedBar* seg_cooler_src_ = nullptr;
    FanCurveWidget* cooler_curve_ = nullptr;
    CapsuleSlider* slider_cooler_fan_ = nullptr;
    ChipGroup seg_tank_mode_;
    ColorButton* btn_tank_color_ = nullptr;
    ChipGroup seg_rad_mode_;
    ColorButton* btn_rad_color_ = nullptr;

    // RGB Lighting (Unified: Keyboard + Logo & Light Line)
    Pill* pill_light_ = nullptr;
    Button* btn_light_auth_ = nullptr;
    Button* btn_light_read_ = nullptr;
    SegmentedBar* seg_light_zone_ = nullptr;
    StackBox* stack_light_zone_ = nullptr;
    Box* kbd_page_ = nullptr;
    std::string active_light_zone_ = "kbd";
    CapsuleSlider* slider_kbd_br_ = nullptr;
    ChipGroup seg_kbd_eff_;
    SegmentedBar* seg_kbd_spd_ = nullptr;
    SegmentedBar* seg_kbd_dir_ = nullptr;
    WrapBox* kbd_swatches_box_ = nullptr;
    std::vector<std::pair<std::string, Button*>> kbd_swatches_;
    ColorButton* btn_kbd_color_ = nullptr;

    struct ChassisZoneWidgets {
        Box* box = nullptr;
        Pill* pill = nullptr;
        Box* ctrl_box = nullptr;
        Label* note_lbl = nullptr;
        CapsuleSlider* slider_br = nullptr;
        ChipGroup seg_eff;
        SegmentedBar* seg_spd = nullptr;
        std::vector<std::pair<std::string, Button*>> swatches;
        ColorButton* btn_color = nullptr;
    };
    std::map<std::string, ChassisZoneWidgets> chassis_widgets_;
    std::string last_chassis_sig_;

    // System & Preferences
    SegmentedBar* seg_sys_pwr_ = nullptr;
    SwitchToggle* sw_sys_turbo_ = nullptr;
    Dropdown* drop_sys_mon_ = nullptr;
    std::vector<std::string> sys_mon_names_;
    CapsuleSlider* slider_sys_br_ = nullptr;
    ChipGroup seg_sys_rate_;
    SwitchToggle* sw_sys_tp_ = nullptr;

    ChipGroup seg_pref_theme_;
    std::vector<std::pair<std::string, Button*>> accent_swatches_;
    ChipGroup seg_pref_lang_;
    ChipGroup seg_pref_poll_;
    SegmentedBar* seg_pref_mode_ = nullptr;
    SwitchToggle* sw_pref_tray_ = nullptr;
};

} // namespace rc
