#include "report_catalog_json.h"

#include <algorithm>

#include "large_json_allocator.h"
#include "report_night_summary.h"
#include "report_oximetry_signals.h"

namespace aircannect {
namespace {

SleepDayId day_at(int32_t epoch) {
    SleepDayId day;
    SleepDayId::from_epoch_days(epoch, day);
    return day;
}

void set_day(JsonVariant field, SleepDayId day) {
    char text[9]{};
    if (day.format_yyyymmdd(text, sizeof(text))) field.set(text);
}

const ReportSignalStoreCatalogRecord *visible_store(const ReportCatalogJson &index,
                                                    SleepDayId day) {
    const auto *stored = index.store ? index.store->find(day) : nullptr;
    return stored && !(stored->flags & REPORT_SIGNAL_STORE_NIGHT_TIME_UNRESOLVED)
        ? stored : nullptr;
}

uint64_t recording_identity(const ReportOximetryCatalog *oximetry) {
    uint64_t hash = 1469598103934665603ULL;
    auto mix = [&hash](uint64_t value) {
        for (size_t byte = 0; byte < sizeof(value); ++byte) {
            hash ^= static_cast<uint8_t>(value >> (byte * 8));
            hash *= 1099511628211ULL;
        }
    };

    mix(oximetry ? oximetry->size() : 0);
    if (oximetry) for (const auto &r : *oximetry) {
        for (const char *c = r.source; *c; ++c) mix(*c);
        for (const char *c = r.id; *c; ++c) mix(*c);
        for (const char *c = r.peer; *c; ++c) mix(*c);
        for (const char *c = r.device; *c; ++c) mix(*c);
        for (const char *c = r.serial; *c; ++c) mix(*c);
        mix(r.start_ms); mix(r.report_end_ms()); mix(r.size()); mix(r.interval_s); mix(r.modified);
        mix(r.noon_s); mix(r.next_noon_s);
        mix(r.samples); mix(r.csv_bytes);
        if (r.planes) {
            mix(r.planes->index_bytes); mix(r.planes->histogram_bytes); mix(r.planes->rows);
            for (const auto size : r.planes->plane_bytes) mix(size);
        }
    }
    return hash;
}

std::shared_ptr<ReportCatalogJson> new_directory(
        std::shared_ptr<const ReportSignalStoreCatalog> store, uint32_t generation,
        std::shared_ptr<const ReportOximetryCatalog> oximetry, const ReportCatalogJson *previous,
        uint64_t archive_revision = 0) {
    auto next = std::allocate_shared<ReportCatalogJson>(LargeAllocator<ReportCatalogJson>());
    next->store = std::move(store);
    next->oximetry = std::move(oximetry);
    next->generation = generation;
    next->oximetry_identity = archive_revision ? archive_revision : previous && next->oximetry == previous->oximetry
        ? previous->oximetry_identity : recording_identity(next->oximetry.get());
    return next;
}

void write_night(JsonObject row, const ReportCatalogJson &index, const NightCatalog &owner,
                 const NightCatalogRecord &night, bool detail) {
    const auto *stored = visible_store(index, night.sleep_day);
    const bool ready = stored && stored->source_revision == night.source_revision;
    set_day(row["id"].to<JsonVariant>(), night.sleep_day);
    row["duration_min"] = night_catalog_duration_minutes(owner, night);
    row["materialized"] = ready;
    row["active"] = bool(night.source_flags & NIGHT_CATALOG_SOURCE_ACTIVE_CAPTURE);
    row["report_generation"] = ready ? stored->generation : 0;
    if (stored) {
        char revision[17];
        snprintf(revision, sizeof(revision), "%016llx", static_cast<unsigned long long>(stored->source_revision.value()));
        row["report_revision"] = revision;
        row["report_duration_min"] = stored->duration_minutes;
    }

    int32_t values[5] = {};
    uint8_t valid_mask = 0;
    if (stored) {
        memcpy(values, stored->trend_values, sizeof(values));
        valid_mask = stored->trend_valid_mask;
    } else {
        ReportNightMetrics metrics;
        report_night_metrics_from_catalog(night.metrics,
                                          metrics);
        values[0] = metrics.ahi_milli;
        values[1] = metrics.ipap_mean_milli;
        values[2] = metrics.leak_mean_milli;
        if (metrics.valid_mask & 1u) valid_mask |= 1u << 0;
        if (metrics.valid_mask & REPORT_NIGHT_METRIC_IPAP_MEAN) {
            valid_mask |= 1u << 1;
        }
        if (metrics.valid_mask & REPORT_NIGHT_METRIC_LEAK_MEAN) {
            valid_mask |= 1u << 2;
        }
    }

    auto means = row["means"].to<JsonArray>();
    for (size_t i = 0; i < 5; ++i) {
        if (valid_mask & (1u << i)) means.add(values[i] / 1000.0);
        else means.add(nullptr);
    }

    if (!detail) {
        row["has_sessions"] = night.session_count != 0;
        return;
    }
    row["start"] = night.day_start_ms;
    row["end"] = night.day_end_ms;
    row["time_conflict"] = bool(night.source_flags & NIGHT_CATALOG_SOURCE_TIME_CONFLICT);
    auto sessions = row["sessions"].to<JsonArray>();
    size_t count = 0;
    const auto *ranges = owner.sessions(night, count);
    for (size_t i = 0; i < count; ++i) {
        auto session = sessions.add<JsonObject>();
        session["start"] = ranges[i].start_ms;
        session["end"] = ranges[i].end_ms;
        session["duration_min"] = (ranges[i].end_ms - ranges[i].start_ms) / 60000;
    }
}

void write_recording(JsonObject row, const ReportOximetryRecording &r) {
    char ble[17]{};
    oximetry_ble_source(r.peer, ble);
    row["source"] = r.source;
    row["device"] = r.device;
    row["peer"] = ble;
    row["serial"] = r.serial;
    row["id"] = r.id;
    row["start"] = r.start_ms;
    row["end"] = r.report_end_ms();
    row["size"] = r.size();
    row["csv_bytes"] = r.csv_bytes;
    row["step"] = r.interval_s * 1000;
    row["count"] = r.samples;
    row["modified"] = r.modified;
    row["day"] = r.day;
    row["noon"] = r.noon_s * 1000;
    row["next_noon"] = r.next_noon_s * 1000;
    unsigned channels = 0;
    if (r.planes) for (unsigned i = 0; i < 4; ++i)
        if (r.planes->plane_bytes[i]) channels |= 1u << i;
    row["channels"] = channels;
}

}  // namespace

std::shared_ptr<const ReportOximetryRecording> ReportCatalogJson::recording(
        std::string_view source, std::string_view id, int64_t noon_s) const {
    return oximetry ? oximetry->lease(oximetry->find_slice(source, id, noon_s)) : nullptr;
}

std::shared_ptr<const ReportCatalogJson> build_report_catalog_json(
    std::shared_ptr<const NightCatalog> catalog, std::shared_ptr<const ReportSignalStoreCatalog> store,
    uint32_t generation, std::shared_ptr<const ReportCatalogJson> previous,
    std::shared_ptr<const ReportOximetryCatalog> oximetry) try {
    if (!catalog) return {};
    if (previous && previous->catalog == catalog && previous->store == store &&
        previous->oximetry == oximetry && previous->generation == generation) return previous;

    auto next = new_directory(std::move(store), generation, std::move(oximetry), previous.get());
    next->catalog = std::move(catalog);

    auto days = std::allocate_shared<ReportCalendarDays>(LargeAllocator<ReportCalendarDays>());
    for (size_t i = next->catalog->size(); i > 0; --i) {
        const auto &night = *next->catalog->record(i - 1);
        if (report_calendar_night_visible(night, next->store.get())) days->set(night.sleep_day, true);
    }
    next->therapy_days = std::move(days);
    return next;
} catch (const std::bad_alloc &) { return {}; }

std::shared_ptr<const ReportCatalogJson> build_paged_report_catalog_json(
    std::shared_ptr<const ReportCalendarDays> visible, std::shared_ptr<const ReportSignalStoreCatalog> store,
    uint32_t generation, std::shared_ptr<const ReportCatalogJson> previous,
    std::shared_ptr<const ReportOximetryCatalog> oximetry,
    std::shared_ptr<const ReportCalendarDays> oximetry_days, ReportOximetryCatalog::ReadDays loaded,
    uint64_t archive_revision) try {
    if (!visible) return {};
    if (previous && (!archive_revision || previous->oximetry_identity == archive_revision) &&
        !previous->catalog && previous->therapy_days == visible && previous->store == store &&
        previous->oximetry_days == oximetry_days && previous->loaded_oximetry.first == loaded.first &&
        previous->loaded_oximetry.last == loaded.last && previous->loaded_oximetry.partial == loaded.partial &&
        previous->oximetry == oximetry && previous->generation == generation) return previous;

    auto next = new_directory(std::move(store), generation, std::move(oximetry), previous.get(), archive_revision);
    next->therapy_days = std::move(visible);
    next->oximetry_days = std::move(oximetry_days);
    next->loaded_oximetry = loaded;
    return next;
} catch (const std::bad_alloc &) { return {}; }

std::shared_ptr<const ReportSummaryPage> ReportCatalogJson::page(SleepDayId anchor, ReportSummaryView view) const {
    SleepDayId missing;
    return page(anchor, view, catalog.get(), nullptr, missing);
}

std::shared_ptr<const ReportSummaryPage> ReportCatalogJson::page(SleepDayId anchor, ReportSummaryView view,
        const NightCatalog *first_month, const NightCatalog *second_month, SleepDayId &missing,
        const uint32_t *absent_metadata, ReportOximetryCatalog::ReadDays *wanted) const try {
    missing = {};
    using OwnedRow = std::pair<const NightCatalog *, const NightCatalogRecord *>;
    auto find_visible_row = [&](SleepDayId day) -> OwnedRow {
        const NightCatalog *months[] = {first_month, second_month};
        for (unsigned i = 0; i < 2; ++i) {
            const auto *month = months[i];
            const auto *row = month ? month->find(day) : nullptr;
            if (!row) continue;
            if (view != ReportSummaryView::Month && absent_metadata && (!store || !store->find(day)) &&
                !(absent_metadata[i] & (uint32_t(1) << (day.epoch_days() & 31)))) break;
            return {month, row};
        }
        missing = day;
        return {};
    };

    LargeJsonAllocator allocator;
    JsonDocument doc(&allocator);
    const ReportRecordingDays empty;
    const auto *days = oximetry ? oximetry->recording_days() : nullptr;
    const auto &ox = oximetry_days ? *oximetry_days : days ? days->days : empty.days;
    auto nearest = [&](int32_t epoch, bool forward) {
        const auto a = therapy_days->nearest(epoch, forward), b = ox.nearest(epoch, forward);
        if (!a.valid()) return b;
        if (!b.valid()) return a;
        return forward ? std::min(a,b) : std::max(a,b);
    };
    const auto latest = nearest(INT32_MAX, false);
    if (!anchor.valid() || (view == ReportSummaryView::Night &&
        !therapy_days->contains(anchor) && !ox.contains(anchor))) anchor = latest;

    doc["state"] = "ready";
    if (view == ReportSummaryView::Trend) {
        set_day(doc["end"].to<JsonVariant>(), anchor);
        auto trend = doc["trend"].to<JsonArray>();
        for (int ago = 0; anchor.valid() && ago < 14; ++ago) {
            const auto day = day_at(anchor.epoch_days() - ago);
            if (!therapy_days->contains(day)) continue;
            const auto [owner, night] = find_visible_row(day);
            if (!night) return {};
            auto row = trend.add<JsonObject>();
            write_night(row, *this, *owner, *night, false);
            row["has_oximetry"] = ox.contains(day);
        }
    } else if (view == ReportSummaryView::Month) {
        auto rows = doc["calendar"].to<JsonArray>();
        char month[9]{};
        if (!anchor.format_yyyymmdd(month, sizeof(month))) return {};
        month[6] = '0'; month[7] = '1';
        SleepDayId first;
        SleepDayId::from_yyyymmdd(month, first);
        for (int i = 0; i < 31; ++i) {
            auto day = day_at(first.epoch_days() + i);
            char id[9]{};
            if (!day.format_yyyymmdd(id, sizeof(id)) || strncmp(month, id, 6)) break;
            const bool therapy = therapy_days->contains(day);
            const bool has_oximetry = ox.contains(day);
            if (!therapy && !has_oximetry) continue;
            auto row = rows.add<JsonObject>();
            row["id"] = id;
            row["has_oximetry"] = has_oximetry;
            if (therapy) {
                const auto [owner, night] = find_visible_row(day);
                if (!night) return {};
                row["has_sessions"] = night->session_count != 0;
                row["duration_min"] = night_catalog_duration_minutes(*owner, *night);
            }
        }
    } else {
        char revision[17]{};
        snprintf(revision, sizeof(revision), "%016llx", static_cast<unsigned long long>(oximetry_identity));
        doc["oximetry_revision"] = revision;
        doc["oximetry_live_stale_ms"] = AC_OXIMETRY_SAMPLE_STALE_MS;
        set_day(doc["latest"].to<JsonVariant>(), latest);
        set_day(doc["latest_cpap"].to<JsonVariant>(), therapy_days->nearest(INT32_MAX, false));
        auto nights = doc["nights"].to<JsonArray>();
        auto recordings = doc["oximetry"].to<JsonArray>();
        if (anchor.valid()) {
            const int32_t epoch = anchor.epoch_days();
            set_day(doc["older"].to<JsonVariant>(), nearest(epoch - 1, false));
            set_day(doc["newer"].to<JsonVariant>(), nearest(epoch + 1, true));

            const auto [owner, night] = therapy_days->contains(anchor) ? find_visible_row(anchor) : OwnedRow{};
            if (missing.valid()) return {};
            const auto start = night ? night->day_start_ms : 0;
            const auto end = night ? night->day_end_ms : 0;
            const auto read_days = ReportOximetryCatalog::read_days(anchor, start, end);
            if (wanted && oximetry_days && (loaded_oximetry.first > read_days.first ||
                loaded_oximetry.last < read_days.last)) {
                const auto next = ox.nearest(read_days.first, true);
                if (next.valid() && next.epoch_days() <= read_days.last) *wanted = read_days;
            }
            if (night) {
                auto row = nights.add<JsonObject>();
                write_night(row, *this, *owner, *night, true);
                row["has_oximetry"] = ox.contains(anchor);
                if (read_days.partial || loaded_oximetry.partial || (wanted && wanted->first <= wanted->last))
                    row["oximetry_partial"] = true;
            }

            std::vector<size_t, LargeAllocator<size_t>> slices;
            if (oximetry) oximetry->visit_day_pages(read_days, [&](const auto &page) {
                oximetry->visit_page(page, [&](size_t i, const auto &r) {
                    if (!night || std::max({start, r.start_ms, r.noon_s * 1000}) <
                        std::min({end, r.report_end_ms(), r.next_noon_s * 1000}))
                        slices.push_back(i);
                });
            });
            std::sort(slices.begin(), slices.end(), [&](size_t a, size_t b) {
                const auto &left = (*oximetry)[a], &right = (*oximetry)[b];
                return left.noon_s != right.noon_s ? left.noon_s < right.noon_s : a < b;
            });
            for (const auto i : slices) {
                const auto &r = (*oximetry)[i];
                if (!night) {
                    if (!nights.size()) {
                        auto row = nights.add<JsonObject>();
                        row["id"] = r.day;
                        row["start"] = r.noon_s * 1000;
                        row["end"] = r.next_noon_s * 1000;
                        row["oximetryOnly"] = true;
                        row["sessions"].to<JsonArray>();
                    }
                }
                write_recording(recordings.add<JsonObject>(), r);
            }

        }
    }

    if (doc.overflowed()) return {};
    auto result = std::allocate_shared<ReportSummaryPage>(LargeAllocator<ReportSummaryPage>());
    result->bytes.resize(measureJson(doc));
    if (serializeJson(doc, result->bytes.data(), result->bytes.size()) != result->bytes.size()) return {};
    uint64_t hash = 1469598103934665603ULL;
    for (auto byte : result->bytes) hash = (hash ^ byte) * 1099511628211ULL;
    snprintf(result->etag, sizeof(result->etag), "\"report-page-%016llx\"", static_cast<unsigned long long>(hash));
    return result;
} catch (const std::bad_alloc &) { return {}; }

}  // namespace aircannect
