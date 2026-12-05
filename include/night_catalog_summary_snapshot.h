#pragma once

#include <memory>
#include <map>
#include <stddef.h>
#include <stdint.h>
#include <vector>

#include "large_allocator.h"
#include "night_catalog_builder.h"
#include "report_proto.h"
#include "report_spool_types.h"

namespace aircannect {

// Immutable Summary input grouped by sleep day. Repairs share untouched pages.
class NightCatalogSummarySnapshot {
public:
    NightCatalogSummarySnapshot(const NightCatalogSummarySnapshot &) = delete;
    NightCatalogSummarySnapshot &operator=(
        const NightCatalogSummarySnapshot &) = delete;

    size_t size() const { return record_count_; }
    size_t rejected_records() const { return rejected_records_; }
    const NightCatalogSummaryInput *first() const;

    template<class Visitor>
    void visit(Visitor visitor) const {
        for (const auto &page : pages_)
            for (const auto &row : *page.second) visitor(row.input);
    }

    template<class Visitor>
    void visit_day(SleepDayId day, Visitor visitor) const {
        const auto page = pages_.find(page_number(day));
        if (page == pages_.end()) return;

        for (const auto &row : *page->second)
            if (row.input.sleep_day == day) visitor(row.input);
    }

    bool contains(SleepDayId day, bool require_sessions = false) const;

    // Apply this fetch to one accepted date. A cached or failed fetch is
    // not evidence that an unobserved date has expired.
    std::shared_ptr<const NightCatalogSummarySnapshot> for_refresh_day(
        SleepDayId day, const NightCatalog *accepted, bool fresh_fetch) const;

    static std::shared_ptr<const NightCatalogSummarySnapshot> build(
        const ReportSummaryRecord *records,
        size_t record_count,
        char *error = nullptr,
        size_t error_size = 0);
    static std::shared_ptr<const NightCatalogSummarySnapshot> copy(
        const NightCatalogSummaryInput *records,
        size_t record_count);
    static std::shared_ptr<const NightCatalogSummarySnapshot> parse(
        const ReportSpoolResult &result,
        char *error = nullptr,
        size_t error_size = 0);
    static std::shared_ptr<const NightCatalogSummarySnapshot> from_catalog(
        const NightCatalog &catalog);
    static bool expirable_summary_history(const NightCatalogRecord &record);

    // Repair one recovered day without replacing newer retained Summary data.
    static std::shared_ptr<const NightCatalogSummarySnapshot> replace_night(
        const NightCatalogSummarySnapshot &current,
        const NightCatalog &single_night,
        uint64_t expected_summary_identity);

    static std::shared_ptr<const NightCatalogSummarySnapshot>
    preserve_expired_history(
        const NightCatalogSummarySnapshot &current,
        const NightCatalog &previous_catalog);

private:
    struct MaterializedRecord {
        SleepDayId sleep_day;
        int64_t day_start_ms = 0;
        int64_t day_end_ms = 0;
        ReportDailyMetrics metrics;
        uint64_t identity = 0;
        int32_t timezone_offset_minutes = 0;
        size_t session_count = 0;
        NightCatalogTimeRange sessions[AC_REPORT_SUMMARY_SESSION_MAX] = {};
    };

    struct ParseContext {
        NightCatalogSummarySnapshot *snapshot = nullptr;
        bool allocation_failed = false;
        size_t rejected = 0;
    };

    NightCatalogSummarySnapshot() = default;

    static bool materialize_record(const ReportSummaryRecord &source,
                                   MaterializedRecord &target);
    static bool append_parsed_record(void *context,
                                     const ReportSummaryRecord &source);
    using Intervals = std::vector<NightCatalogTimeRange, LargeAllocator<NightCatalogTimeRange>>;
    struct Row {
        NightCatalogSummaryInput input;
        std::shared_ptr<const Intervals> intervals;
    };
    using Page = std::vector<Row, LargeAllocator<Row>>;
    using PagePtr = std::shared_ptr<Page>;
    using Pages = std::map<int32_t, PagePtr, std::less<int32_t>,
                           LargeAllocator<std::pair<const int32_t, PagePtr>>>;
    static int32_t page_number(SleepDayId day) { return day.epoch_days() / 32; }
    Page &edit(SleepDayId day);
    void append(const NightCatalogSummaryInput &input);
    void preserve_record(const NightCatalog &catalog, const NightCatalogRecord &night,
                         bool expire_missing);

    Pages pages_;
    size_t record_count_ = 0;
    size_t rejected_records_ = 0;
};

}  // namespace aircannect
