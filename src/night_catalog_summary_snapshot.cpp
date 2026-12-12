#include "night_catalog_summary_snapshot.h"

#include <algorithm>
#include <limits>
#include <new>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "calendar_utils.h"
#include "report_daily_metrics.h"
#include "report_parser.h"

namespace aircannect {
namespace {

constexpr int64_t MS_PER_MINUTE = 60LL * 1000LL;
constexpr uint64_t FNV_OFFSET = 1469598103934665603ULL;
constexpr uint64_t FNV_PRIME = 1099511628211ULL;

void set_error(char *error, size_t error_size, const char *message) {
    if (!error || error_size == 0) return;
    snprintf(error, error_size, "%s", message ? message : "");
}

uint64_t hash_bytes(uint64_t hash, const void *data, size_t size) {
    const uint8_t *bytes = static_cast<const uint8_t *>(data);
    for (size_t i = 0; i < size; ++i) {
        hash ^= bytes[i];
        hash *= FNV_PRIME;
    }
    return hash;
}

template <typename T>
uint64_t hash_value(uint64_t hash, const T &value) {
    return hash_bytes(hash, &value, sizeof(value));
}

uint64_t summary_identity(const ReportSummaryRecord &record, SleepDayId sleep_day) {
    uint64_t hash = FNV_OFFSET;
    hash = hash_value(hash, sleep_day.epoch_days());
    hash = hash_value(hash, record.end_ms - record.start_ms);
    hash = hash_value(hash, record.duration_min);
    hash = hash_value(hash, record.session_count);
    hash = hash_value(hash, record.session_interval_count);

    const size_t session_count = std::min<size_t>(
        record.session_interval_count, AC_REPORT_SUMMARY_SESSION_MAX);
    for (size_t i = 0; i < session_count; ++i) {
        // AS11 reprojects UTC on every fetch; the local position is unchanged.
        hash = hash_value(hash, record.sessions[i].start_ms - record.start_ms);
        hash = hash_value(hash, record.sessions[i].duration_min);
    }

    hash = hash_value(hash, record.summary_field_mask);
    for (size_t i = 0; i < AC_REPORT_SUMMARY_FIELD_COUNT; ++i) {
        if ((record.summary_field_mask & (1ULL << i)) == 0) continue;
        hash = hash_value(hash, record.summary_field_values[i]);
    }
    return hash == 0 ? 1 : hash;
}

bool summary_sleep_day(const ReportSummaryRecord &record, SleepDayId &out) {
    int32_t epoch_days = 0;
    return report_summary_sleep_day_epoch_days(record, epoch_days) &&
           SleepDayId::from_epoch_days(epoch_days, out);
}

bool summary_axis_timezone_offset(SleepDayId sleep_day,
                                  int64_t day_start_ms,
                                  int32_t &out) {
    if (day_start_ms <= 0) return false;

    int64_t local_noon_ms = 0;
    if (!sleep_day.local_noon_epoch_ms(local_noon_ms)) return false;

    const int64_t offset_ms = local_noon_ms - day_start_ms;
    if (offset_ms % MS_PER_MINUTE != 0) return false;

    const int64_t offset_minutes = offset_ms / MS_PER_MINUTE;
    if (offset_minutes < -24 * 60 || offset_minutes > 24 * 60) {
        return false;
    }

    out = static_cast<int32_t>(offset_minutes);
    return true;
}

void fill_metrics(const ReportSummaryRecord &record,
                  ReportDailyMetrics &metrics) {
    (void)report_daily_metrics_from_summary(record, metrics);
    metrics.source = ReportMetricSource::Summary;
    metrics.has_duration_min = record.duration_min > 0;
    metrics.duration_min = record.duration_min;
}
NightCatalogSummaryInput catalog_input(const NightCatalog &catalog,
                                       const NightCatalogRecord &source,
                                       bool expired) {
    NightCatalogSummaryInput target;
    target.sleep_day = source.sleep_day;
    target.day_start_ms = source.day_start_ms;
    target.day_end_ms = source.day_end_ms;
    target.sessions = catalog.sessions(source, target.session_count);
    target.identity = source.summary_identity;
    target.timezone_offset_minutes = source.timezone_offset_minutes;
    target.timezone_offset_valid = source.timezone_offset_valid;
    target.expired = expired;
    target.time_conflict = source.unresolved_history;

    night_catalog_copy_metrics(source.metrics, NightCatalogMetricSource::Summary,
                               target.metrics);
    return target;
}

}  // namespace

bool NightCatalogSummarySnapshot::expirable_summary_history(const NightCatalogRecord &record) {
    return (record.source_flags &
            NIGHT_CATALOG_SOURCE_SUMMARY_FALLBACK) != 0 &&
           (record.source_flags & NIGHT_CATALOG_SOURCE_EDF) == 0 &&
           record.summary_identity != 0;
}

bool NightCatalogSummarySnapshot::materialize_record(
    const ReportSummaryRecord &source,
    MaterializedRecord &target) {
    SleepDayId sleep_day;
    int32_t axis_timezone_offset = 0;
    if (!summary_sleep_day(source, sleep_day) ||
        source.tz_offset_min < -24 * 60 ||
        source.tz_offset_min > 24 * 60 ||
        source.start_ms > static_cast<uint64_t>(INT64_MAX) ||
        source.end_ms > static_cast<uint64_t>(INT64_MAX) ||
        source.end_ms <= source.start_ms ||
        !summary_axis_timezone_offset(
            sleep_day,
            static_cast<int64_t>(source.start_ms),
            axis_timezone_offset)) {
        return false;
    }

    target = {};
    target.sleep_day = sleep_day;
    target.day_start_ms = static_cast<int64_t>(source.start_ms);
    target.day_end_ms = static_cast<int64_t>(source.end_ms);
    target.identity = summary_identity(source, sleep_day);
    target.timezone_offset_minutes = axis_timezone_offset;
    fill_metrics(source, target.metrics);

    const size_t source_count = std::min<size_t>(
        source.session_interval_count, AC_REPORT_SUMMARY_SESSION_MAX);
    for (size_t i = 0; i < source_count; ++i) {
        const ReportSummarySession &session = source.sessions[i];
        if (session.start_ms == 0 || session.duration_min == 0 ||
            session.start_ms > static_cast<uint64_t>(INT64_MAX)) {
            continue;
        }

        const int64_t start_ms = static_cast<int64_t>(session.start_ms);
        const int64_t duration_ms =
            static_cast<int64_t>(session.duration_min) * MS_PER_MINUTE;
        if (start_ms > INT64_MAX - duration_ms) continue;

        target.sessions[target.session_count++] = {
            start_ms, start_ms + duration_ms};
    }
    return true;
}

bool NightCatalogSummarySnapshot::append_parsed_record(
    void *context,
    const ReportSummaryRecord &source) {
    ParseContext *parse = static_cast<ParseContext *>(context);
    MaterializedRecord record;
    if (!materialize_record(source, record)) {
        ++parse->rejected;
        return true;
    }

    NightCatalogSummaryInput input;
    input.sleep_day = record.sleep_day;
    input.day_start_ms = record.day_start_ms;
    input.day_end_ms = record.day_end_ms;
    input.sessions = record.sessions;
    input.session_count = record.session_count;
    input.metrics = record.metrics;
    input.identity = record.identity;
    input.timezone_offset_minutes = record.timezone_offset_minutes;
    input.timezone_offset_valid = true;

    try {
        parse->snapshot->append(input);
        return true;
    } catch (const std::bad_alloc &) {
        parse->allocation_failed = true;
        return false;
    }
}

const NightCatalogSummaryInput *NightCatalogSummarySnapshot::first() const {
    return pages_.empty() ? nullptr : &pages_.begin()->second->front().input;
}

bool NightCatalogSummarySnapshot::contains(SleepDayId day, bool require_sessions) const {
    bool found = false;
    visit_day(day, [&](const auto &row) {
        found |= !require_sessions || row.session_count != 0;
    });
    return found;
}

NightCatalogSummarySnapshot::Page &NightCatalogSummarySnapshot::edit(SleepDayId day) {
    auto &page = pages_[page_number(day)];
    if (!page) page = std::allocate_shared<Page>(LargeAllocator<Page>());
    else if (!page.unique()) page = std::allocate_shared<Page>(LargeAllocator<Page>(), *page);
    return *page;
}

void NightCatalogSummarySnapshot::append(const NightCatalogSummaryInput &input) {
    Row row{input, {}};
    if (input.session_count) {
        row.intervals = std::allocate_shared<Intervals>(LargeAllocator<Intervals>(),
            input.sessions, input.sessions + input.session_count);
    }
    row.input.sessions = row.intervals ? row.intervals->data() : nullptr;

    edit(input.sleep_day).push_back(std::move(row));
    ++record_count_;
}

std::shared_ptr<const NightCatalogSummarySnapshot>
NightCatalogSummarySnapshot::build(const ReportSummaryRecord *records, size_t count,
                                   char *error, size_t error_size) {
    if (count && !records) {
        set_error(error, error_size, "summary_records_missing");
        return {};
    }

    try {
        std::shared_ptr<NightCatalogSummarySnapshot> snapshot(new NightCatalogSummarySnapshot);
        ParseContext parse{snapshot.get()};
        for (size_t i = 0; i < count; ++i) {
            if (!append_parsed_record(&parse, records[i])) {
                set_error(error, error_size, "summary_snapshot_alloc_failed");
                return {};
            }
        }
        snapshot->rejected_records_ = parse.rejected;
        set_error(error, error_size, "");
        return snapshot;
    } catch (const std::bad_alloc &) {
        set_error(error, error_size, "summary_snapshot_alloc_failed");
        return {};
    }
}

std::shared_ptr<const NightCatalogSummarySnapshot>
NightCatalogSummarySnapshot::copy(const NightCatalogSummaryInput *records, size_t count) {
    if (count && !records) return {};
    try {
        std::shared_ptr<NightCatalogSummarySnapshot> snapshot(new NightCatalogSummarySnapshot);
        for (size_t i = 0; i < count; ++i) {
            const auto &record = records[i];
            if (!record.sleep_day.valid() || !record.identity ||
                record.day_end_ms <= record.day_start_ms ||
                (record.timezone_offset_valid && (record.timezone_offset_minutes < -1440 ||
                                                  record.timezone_offset_minutes > 1440)) ||
                (record.session_count && !record.sessions) ||
                record.session_count > SIZE_MAX / sizeof(NightCatalogTimeRange)) return {};
            snapshot->append(record);
        }
        return snapshot;
    } catch (const std::bad_alloc &) {
        return {};
    }
}

std::shared_ptr<const NightCatalogSummarySnapshot>
NightCatalogSummarySnapshot::parse(const ReportSpoolResult &result,
                                   char *error, size_t error_size) {
    try {
        std::shared_ptr<NightCatalogSummarySnapshot> snapshot(new NightCatalogSummarySnapshot);
        ParseContext parse{snapshot.get()};
        size_t rejected = 0;
        if (!report_parse_summary_spool(result, append_parsed_record, &parse,
                                        error, error_size, &rejected)) {
            if (parse.allocation_failed) set_error(error, error_size, "summary_snapshot_alloc_failed");
            return {};
        }
        snapshot->rejected_records_ = rejected + parse.rejected;
        return snapshot;
    } catch (const std::bad_alloc &) {
        set_error(error, error_size, "summary_snapshot_alloc_failed");
        return {};
    }
}

std::shared_ptr<const NightCatalogSummarySnapshot>
NightCatalogSummarySnapshot::from_catalog(const NightCatalog &catalog) {
    try {
        std::shared_ptr<NightCatalogSummarySnapshot> snapshot(new NightCatalogSummarySnapshot);
        for (size_t i = 0; i < catalog.size(); ++i) {
            const auto *source = catalog.record(i);
            if (!source || !(source->source_flags & NIGHT_CATALOG_SOURCE_SUMMARY_FALLBACK) ||
                !source->summary_identity) continue;

            snapshot->append(catalog_input(catalog, *source,
                (source->source_flags & NIGHT_CATALOG_SOURCE_SUMMARY_EXPIRED) != 0));
        }
        return snapshot;
    } catch (const std::bad_alloc &) {
        return {};
    }
}

std::shared_ptr<const NightCatalogSummarySnapshot>
NightCatalogSummarySnapshot::replace_night(const NightCatalogSummarySnapshot &current,
                                          const NightCatalog &single_night,
                                          uint64_t expected_identity) {
    const auto *night = single_night.size() == 1 ? single_night.record(0) : nullptr;
    if (!night || !night->sleep_day.valid()) return {};

    try {
        std::shared_ptr<NightCatalogSummarySnapshot> next(new NightCatalogSummarySnapshot);
        next->pages_ = current.pages_;
        next->record_count_ = current.size();
        next->rejected_records_ = current.rejected_records_;

        bool newer = false;
        current.visit_day(night->sleep_day, [&](const auto &row) {
            newer |= row.identity != expected_identity;
        });
        if (newer) return next;

        if (current.contains(night->sleep_day)) {
            auto &page = next->edit(night->sleep_day);
            const auto end = std::remove_if(page.begin(), page.end(), [&](const Row &row) {
                return row.input.sleep_day == night->sleep_day;
            });
            next->record_count_ -= page.end() - end;
            page.erase(end, page.end());
            if (page.empty()) next->pages_.erase(page_number(night->sleep_day));
        }
        if ((night->source_flags & NIGHT_CATALOG_SOURCE_SUMMARY_FALLBACK) && night->summary_identity) {
            next->append(catalog_input(single_night, *night,
                (night->source_flags & NIGHT_CATALOG_SOURCE_SUMMARY_EXPIRED) != 0));
        }
        return next;
    } catch (const std::bad_alloc &) {
        return {};
    }
}

std::shared_ptr<const NightCatalogSummarySnapshot>
NightCatalogSummarySnapshot::for_refresh_day(SleepDayId day, const NightCatalog *accepted,
                                             bool fresh_fetch) const {
    try {
        std::shared_ptr<NightCatalogSummarySnapshot> next(new NightCatalogSummarySnapshot);
        const auto page = pages_.find(page_number(day));
        if (page != pages_.end()) {
            for (const auto &row : *page->second) {
                if (row.input.sleep_day != day) continue;

                next->edit(day).push_back(row);
                ++next->record_count_;
            }
        }

        const auto *night = accepted ? accepted->find(day) : nullptr;
        if (night) next->preserve_record(*accepted, *night, fresh_fetch);
        return next;
    } catch (const std::bad_alloc &) {
        return {};
    }
}

void NightCatalogSummarySnapshot::preserve_record(const NightCatalog &catalog,
                                                  const NightCatalogRecord &night,
                                                  bool expire_missing) {
    if (!expirable_summary_history(night)) return;

    const auto day = night.sleep_day;
    if (!contains(day)) {
        const bool expired = expire_missing || (night.source_flags & NIGHT_CATALOG_SOURCE_SUMMARY_EXPIRED);
        append(catalog_input(catalog, night, expired));
        return;
    }

    if (night.unresolved_history || (night.source_flags & NIGHT_CATALOG_SOURCE_SPOOL_FALLBACK)) return;

    // Keep repeated observations in wire order and retain the saved axis.
    const auto &page = *pages_.at(page_number(day));
    for (size_t n = 0; n < page.size(); ++n) {
        const auto &row = page[n].input;
        if (row.sleep_day != day) continue;

        const int64_t shift = night.day_start_ms - row.day_start_ms;
        if (shift <= -86400000LL || shift >= 86400000LL) continue;
        if (!shift && row.day_end_ms == night.day_end_ms &&
            row.timezone_offset_minutes == night.timezone_offset_minutes &&
            row.timezone_offset_valid == night.timezone_offset_valid) continue;

        auto &target = edit(day)[n];
        target.input.day_start_ms = night.day_start_ms;
        target.input.day_end_ms = night.day_end_ms;
        target.input.timezone_offset_minutes = night.timezone_offset_minutes;
        target.input.timezone_offset_valid = night.timezone_offset_valid;
        if (shift && target.intervals) {
            auto adjusted = std::allocate_shared<Intervals>(LargeAllocator<Intervals>(), *target.intervals);
            for (auto &session : *adjusted) {
                session.start_ms += shift;
                session.end_ms += shift;
            }
            target.input.sessions = adjusted->data();
            target.intervals = std::move(adjusted);
        }
    }
}

std::shared_ptr<const NightCatalogSummarySnapshot>
NightCatalogSummarySnapshot::preserve_expired_history(const NightCatalogSummarySnapshot &current,
                                                      const NightCatalog &previous_catalog) {
    try {
        std::shared_ptr<NightCatalogSummarySnapshot> next(new NightCatalogSummarySnapshot);
        next->pages_ = current.pages_;
        next->record_count_ = current.size();
        next->rejected_records_ = current.rejected_records_;

        for (size_t i = 0; i < previous_catalog.size(); ++i) {
            const auto *previous = previous_catalog.record(i);
            if (previous) next->preserve_record(previous_catalog, *previous, true);
        }
        return next;
    } catch (const std::bad_alloc &) {
        return {};
    }
}

}  // namespace aircannect
