#pragma once

#include <stdint.h>
#include <memory>
#include "sleep_day_id.h"

namespace aircannect {

class NightCatalog;
struct ReportCalendarDays;

struct ReportLatestNight {
    SleepDayId day;

    bool duration_valid = false;
    uint32_t duration_min = 0;
    bool ahi_valid = false;
    float ahi = 0.0f;
    bool rdi_valid = false;
    float rdi = 0.0f;
    bool pressure_valid = false;
    float pressure_cm_h2o = 0.0f;
    bool pressure_95_valid = false;
    float pressure_95_cm_h2o = 0.0f;
    bool leak_valid = false;
    float leak_l_min = 0.0f;
    bool leak_95_valid = false;
    float leak_95_l_min = 0.0f;
};

struct ReportPeriodAverages {
    bool valid = false;
    uint16_t used_nights = 0;
    uint32_t total_duration_min = 0;
    bool average_duration_valid = false;
    uint32_t average_duration_min = 0;
    bool ahi_valid = false;
    float duration_weighted_ahi = 0.0f;
    bool rdi_valid = false;
    float duration_weighted_rdi = 0.0f;
    bool pressure_valid = false;
    float duration_weighted_pressure_cm_h2o = 0.0f;
    bool pressure_95_valid = false;
    float duration_weighted_pressure_95_cm_h2o = 0.0f;
    bool leak_valid = false;
    float duration_weighted_leak_l_min = 0.0f;
    bool leak_95_valid = false;
    float duration_weighted_leak_95_l_min = 0.0f;
};

struct ReportCatalogSummary {
    ReportLatestNight latest;
    ReportPeriodAverages last_30_days;
};

// Descending month leases. The window starts at the latest resolved row,
// which need not belong to the newest indexed month.
class ReportCatalogSummaryBuilder {
public:
    void begin(std::shared_ptr<const ReportCalendarDays> days, SleepDayId candidate);
    SleepDayId needed_month() const { return next_; }
    bool append(const NightCatalog &catalog);
    ReportCatalogSummary finish() const;

private:
    std::shared_ptr<const ReportCalendarDays> days_;
    SleepDayId next_;
    int32_t first_day_ = INT32_MIN;
    ReportCatalogSummary summary_;
    uint32_t duration_nights = 0;
    double weighted_ahi = 0, weighted_rdi = 0;
    uint32_t weighted_minutes = 0;
    double weighted_pressure = 0, weighted_pressure_95 = 0;
    uint32_t pressure_minutes = 0, pressure_95_minutes = 0;
    double weighted_leak = 0, weighted_leak_95 = 0;
    uint32_t leak_minutes = 0, leak_95_minutes = 0;
};

}  // namespace aircannect
