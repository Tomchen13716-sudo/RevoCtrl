#pragma once
#include "charts.hpp"
#include "controller.hpp"
#include "i18n.hpp"
#include "state.hpp"
#include "theme.hpp"
#include "ui.hpp"
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace rc {

class CompactView {
public:
    CompactView(AppState* state, I18n* i18n, ThemeEngine* theme, AppActions actions);
    ~CompactView() = default;

    std::unique_ptr<Widget> take_widget() { return std::move(scroll_owned_); }
    Widget* widget() const { return scroll_; }

    void refresh();
    void refresh_labels();

private:
    struct ChipGroup {
        WrapBox* box = nullptr;
        std::string last_sig;
        std::vector<std::pair<std::string, Button*>> items;
    };

    void build();
    void rebuild_presets();
    void update_cpu_apply_btn();
    void send_chassis_zone(const std::string& zid);
    void sync_chip_group(ChipGroup& grp,
                         const std::vector<std::pair<std::string, std::string>>& opts,
                         const std::string& active_id,
                         std::function<void(const std::string&)> on_pick);

    AppState* state_;
    I18n* i18n_;
    ThemeEngine* theme_;
    AppActions act_;

    std::unique_ptr<ScrollView> scroll_owned_;
    ScrollView* scroll_ = nullptr;
    Box* root_ = nullptr;
    Card* err_card_ = nullptr;
    Label* lbl_tuning_err_ = nullptr;
    bool syncing_ = false;

    // Live strip labels & ring gauges
    RingGauge* ring_cpu_ = nullptr;
    RingGauge* ring_gpu_ = nullptr;
    RingGauge* ring_mem_ = nullptr;
    RingGauge* ring_bat_ = nullptr;
    Label* lbl_cpu_sub_ = nullptr;
    Label* lbl_gpu_sub_ = nullptr;
    Label* lbl_mem_sub_ = nullptr;
    Label* lbl_bat_sub_ = nullptr;

    // Presets
    WrapBox* presets_flow_ = nullptr;
    TextInput* entry_preset_ = nullptr;
    std::string last_presets_sig_;

    // Power & CPU
    SegmentedBar* seg_power_ = nullptr;
    SwitchToggle* sw_boost_ = nullptr;
    SwitchToggle* sw_turbo_bat_ = nullptr;
    CapsuleSlider* slider_cpu_max_ = nullptr;
    ChipGroup seg_epp_;
    Button* btn_apply_cpu_ = nullptr;

    // PBO quick controls
    Pill* pill_pbo_ = nullptr;
    Button* btn_pbo_read_ = nullptr;
    Button* btn_pbo_apply_ = nullptr;
    Stepper* spin_pbo_co_ = nullptr;
    std::vector<std::pair<int, Button*>> pbo_co_chips_;
    Stepper* spin_pbo_fmax_ = nullptr;
    SwitchToggle* sw_pbo_fmax_ = nullptr;

    // Display & Input
    CapsuleSlider* slider_bright_ = nullptr;
    Dropdown* drop_monitor_ = nullptr;
    std::vector<std::string> monitor_ids_;
    ChipGroup seg_rate_;
    SwitchToggle* sw_touchpad_ = nullptr;

    // Cooling (Built-in + Cooler)
    Pill* pill_fan_ = nullptr;
    SegmentedBar* seg_fan_mode_ = nullptr;
    CapsuleSlider* slider_fan_duty_ = nullptr;
    Box* cooler_box_ = nullptr;
    Pill* pill_cooler_flow_ = nullptr;
    Button* btn_cooler_conn_ = nullptr;
    Button* btn_cooler_scan_ = nullptr;
    SegmentedBar* seg_pump_ = nullptr;
    CapsuleSlider* slider_cooler_fan_ = nullptr;
    SwitchToggle* sw_cooler_curve_ = nullptr;

    // Lighting (Unified: Keyboard + Logo & Light Line)
    Button* btn_light_auth_ = nullptr;
    Pill* pill_light_ = nullptr;
    CapsuleSlider* slider_kbd_bright_ = nullptr;
    Dropdown* drop_kbd_effect_ = nullptr;
    std::vector<std::string> kbd_effect_ids_;
    WrapBox* kbd_colors_box_ = nullptr;
    std::vector<std::pair<std::string, Button*>> kbd_swatches_;

    struct CompactZoneWidgets {
        Separator* sep = nullptr;
        Box* root = nullptr;
        Pill* pill = nullptr;
        CapsuleSlider* slider_br = nullptr;
        Dropdown* drop_eff = nullptr;
        WrapBox* colors_box = nullptr;
        std::vector<std::pair<std::string, Button*>> swatches;
    };
    std::vector<std::string> chassis_effect_ids_;
    std::map<std::string, CompactZoneWidgets> chassis_zones_;

    // Footer switches
    Button* btn_expand_ = nullptr;
};

} // namespace rc
