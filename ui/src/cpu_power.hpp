#pragma once
#include "json.hpp"
#include <algorithm>
#include <array>
#include <optional>

namespace rc {

// Ordered by time scale. AMD SMU controls are functional counterparts,
// not Intel registers. Preserve the backend's native name and identifier.
struct CpuPowerLimit {
    std::string domain;
    int index = -1;
    int64_t min_mw = 10000, max_mw = 250000;
    std::optional<int64_t> live, draft;

    bool changed() const { return draft && draft != live; }
};

struct CpuPower {
    static constexpr std::array names{"long_term", "short_term", "peak_power"};
    static constexpr std::array fields{"stapmLimitMw", "slowLimitMw", "fastLimitMw"};
    std::array<CpuPowerLimit, 3> limits{};
    bool rapl = false;

    void sync(const Json& tuning, const Json& last, bool reset) {
        CpuPower next;
        for (const auto& d : tuning["power"]["domains"].as_arr()) {
            if (d["label"].as_str() != "package-0" || d["id"].as_str().empty()) continue;
            for (const auto& c : d["constraints"].as_arr()) {
                const auto it = std::find(names.begin(), names.end(), c["name"].as_str());
                if (it == names.end() || !c["current_uw"].is_num() || !c["index"].is_num()) continue;
                auto& limit = next.limits[it - names.begin()];
                limit.domain = d["id"].as_str();
                limit.index = static_cast<int>(c["index"].as_int());
                limit.live = c["current_uw"].as_int() / 1000;
                limit.min_mw = std::max<int64_t>(1, (c["min_power_uw"].as_int(1000000) + 999) / 1000);
                const auto max = c["max_power_uw"].as_int() / 1000;
                limit.max_mw = max > 0 ? max : std::max<int64_t>(250000, *limit.live);
                next.rapl = true;
            }
            if (next.rapl) break;
        }
        for (size_t i = 0; i < limits.size(); ++i) {
            auto& current = next.limits[i];
            const auto& old = limits[i];
            if (!next.rapl) current.live = last[fields[i]].opt_int();
            current.draft = current.live;
            if (!reset && next.rapl == rapl && old.changed() &&
                current.domain == old.domain && current.index == old.index &&
                *old.draft >= current.min_mw && *old.draft <= current.max_mw)
                current.draft = old.draft;
        }
        *this = std::move(next);
    }

    void load(const Json& config) {
        for (size_t i = 0; i < limits.size(); ++i) {
            auto& limit = limits[i];
            auto value = config["smu"][fields[i]].opt_int();
            if (rapl) {
                value.reset();
                for (const auto& d : config["power"]["domains"].as_arr()) {
                    if (limit.index >= 0 && d["id"].as_str() == limit.domain &&
                        d["constraint"].as_int(0) == limit.index &&
                        d["constraintName"].as_str(names[i]) == names[i])
                        value = d["limitMw"].opt_int();
                }
            }
            limit.draft = value && *value >= limit.min_mw && *value <= limit.max_mw ? value : limit.live;
        }
    }

    Json config(bool only_changed, bool smu_enabled, Json& smu) const {
        JsonArray domains;
        for (size_t i = 0; i < limits.size(); ++i) {
            const auto& limit = limits[i];
            if (!limit.draft || (only_changed && !limit.changed())) continue;
            if (!rapl) {
                if (smu_enabled) smu[fields[i]] = *limit.draft;
            } else if (limit.index >= 0 && *limit.draft >= limit.min_mw &&
                       *limit.draft <= limit.max_mw && limit.max_mw > limit.min_mw) {
                domains.emplace_back(JsonObject{{"id", limit.domain}, {"constraint", limit.index},
                    {"constraintName", names[i]}, {"limitMw", *limit.draft}});
            }
        }
        return JsonObject{{"domains", std::move(domains)}};
    }
};

} // namespace rc
