#include "report_catalog_json.h"

#include <algorithm>

#include "large_json_allocator.h"
#include "report_catalog_changes.h"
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

bool visible(const ReportCatalogJson &index, const NightCatalogRecord &night) {
    if (night.unresolved_history) return false;
    constexpr uint8_t summary = NIGHT_CATALOG_SOURCE_SUMMARY_FALLBACK | NIGHT_CATALOG_SOURCE_SUMMARY_EXPIRED;
    if (!(night.source_flags & NIGHT_CATALOG_SOURCE_SUMMARY_FALLBACK) ||
        night.session_count || night.metrics.valid_mask) return true;

    const auto *stored = visible_store(index, night.sleep_day);
    return ((night.source_flags | (stored ? stored->source_flags : 0)) & ~summary) ||
        (stored && stored->source_revision != night.source_revision);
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

void write_night(JsonObject row, const ReportCatalogJson &index, const NightCatalogRecord &night,
                 bool detail) {
    const auto *stored = visible_store(index, night.sleep_day);
    const bool ready = stored && stored->source_revision == night.source_revision;
    set_day(row["id"].to<JsonVariant>(), night.sleep_day);
    row["duration_min"] = night_catalog_duration_minutes(*index.catalog, night);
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
    const auto *ranges = index.catalog->sessions(night, count);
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

// Nonempty 32-day blocks only. Finding the next available day does not walk
// the gap, even if a ring has no recording for several years.
struct ReportCalendarDays {
    struct Block { int32_t key; uint32_t bits; };
    std::vector<Block, LargeAllocator<Block>> blocks;

    auto locate(int32_t key) const {
        return std::lower_bound(blocks.begin(), blocks.end(), key,
            [](const Block &b, int32_t k) { return b.key < k; });
    }

    bool contains(SleepDayId day) const {
        const auto key = day.epoch_days() >> 5;
        const auto it = locate(key);
        return it != blocks.end() && it->key == key && (it->bits & (1u << (day.epoch_days() & 31)));
    }

    void set(SleepDayId day, bool present) {
        const auto key = day.epoch_days() >> 5;
        const auto bit = 1u << (day.epoch_days() & 31);
        auto it = blocks.begin() + (locate(key) - blocks.cbegin());
        if (it == blocks.end() || it->key != key) {
            if (present) blocks.insert(it, {key, bit});
        } else if (present) it->bits |= bit;
        else if (!(it->bits &= ~bit)) blocks.erase(it);
    }

    SleepDayId nearest(int32_t epoch, bool forward) const {
        const auto key = epoch >> 5;
        auto it = locate(key);
        uint32_t bits = 0;
        if (it != blocks.end() && it->key == key) {
            bits = it->bits & (forward ? UINT32_MAX << (epoch & 31) : UINT32_MAX >> (31 - (epoch & 31)));
            if (!bits && forward) ++it;
        }
        if (!bits) {
            if (forward && it == blocks.end()) return {};
            if (!forward && it == blocks.begin()) return {};
            if (!forward) --it;
            bits = it->bits;
        }
        return day_at(it->key * 32 + (forward ? __builtin_ctz(bits) : 31 - __builtin_clz(bits)));
    }
};

struct ReportRecordingDays {
    ReportCalendarDays days;
    std::vector<size_t, LargeAllocator<size_t>> slices;
    int64_t max_window_s = 0;
};

const ReportOximetryRecording *ReportCatalogJson::recording(std::string_view source, std::string_view id,
                                                           int64_t noon_s) const {
    if (!oximetry) return nullptr;
    const auto target = std::make_pair(std::make_pair(source, id), noon_s);
    const auto it = std::lower_bound(oximetry->begin(), oximetry->end(), target,
        [](const auto &r, const auto &key) { return std::make_pair(r.key(), r.noon_s) < key; });
    return it != oximetry->end() && it->key() == target.first && it->noon_s == noon_s ? &*it : nullptr;
}

std::shared_ptr<const ReportCatalogJson> build_report_catalog_json(
    std::shared_ptr<const NightCatalog> catalog, std::shared_ptr<const ReportSignalStoreCatalog> store,
    uint32_t generation, std::shared_ptr<const ReportCatalogJson> previous,
    std::shared_ptr<const ReportOximetryCatalog> oximetry) try {
    if (!catalog) return {};
    if (previous && previous->catalog == catalog && previous->store == store &&
        previous->oximetry == oximetry && previous->generation == generation) return previous;

    auto next = std::allocate_shared<ReportCatalogJson>(LargeAllocator<ReportCatalogJson>());
    next->catalog = std::move(catalog);
    next->store = std::move(store);
    next->oximetry = std::move(oximetry);
    next->generation = generation;

    if (previous) {
        std::shared_ptr<ReportCalendarDays> revised;
        const auto update = [&](SleepDayId day, const NightCatalogRecord *night) {
            const bool present = night && visible(*next, *night);
            if (previous->therapy_days->contains(day) == present) return;
            if (!revised) revised = std::allocate_shared<ReportCalendarDays>(
                LargeAllocator<ReportCalendarDays>(), *previous->therapy_days);
            revised->set(day, present);
        };

        visit_report_catalog_changes(previous->catalog.get(), next->catalog.get(),
            [&](const auto *a, const auto *b) { update((b ? b : a)->sleep_day, b); });
        visit_report_catalog_changes(previous->store.get(), next->store.get(),
            [&](const auto *a, const auto *b) {
                const auto day = (b ? b : a)->sleep_day;
                update(day, next->catalog->find(day));
            });
        next->therapy_days = revised ? revised : previous->therapy_days;
    } else {
        auto days = std::allocate_shared<ReportCalendarDays>(LargeAllocator<ReportCalendarDays>());
        for (size_t i = next->catalog->size(); i > 0; --i) {
            const auto &night = *next->catalog->record(i - 1);
            if (visible(*next, night)) days->set(night.sleep_day, true);
        }
        next->therapy_days = std::move(days);
    }

    if (previous && next->oximetry == previous->oximetry) {
        next->recording_days = previous->recording_days;
        next->oximetry_identity = previous->oximetry_identity;
    } else {
        auto index = std::allocate_shared<ReportRecordingDays>(LargeAllocator<ReportRecordingDays>());
        if (next->oximetry) {
            const auto &files = *next->oximetry;
            for (size_t i = 0; i < files.size(); ++i) {
                SleepDayId day;
                if (!SleepDayId::from_yyyymmdd(files[i].day, day)) continue;
                index->days.set(day, true);
                index->slices.push_back(i);
                index->max_window_s = std::max(index->max_window_s, files[i].next_noon_s - files[i].noon_s);
            }
            std::sort(index->slices.begin(), index->slices.end(), [&](size_t a, size_t b) {
                return files[a].noon_s < files[b].noon_s;
            });
        }
        next->oximetry_identity = recording_identity(next->oximetry.get());
        next->recording_days = std::move(index);
    }
    return next;
} catch (const std::bad_alloc &) { return {}; }

std::shared_ptr<const ReportSummaryPage> ReportCatalogJson::page(SleepDayId anchor, ReportSummaryView view) const try {
    LargeJsonAllocator allocator;
    JsonDocument doc(&allocator);
    const auto &ox = *recording_days;
    auto nearest = [&](int32_t epoch, bool forward) {
        const auto a = therapy_days->nearest(epoch, forward), b = ox.days.nearest(epoch, forward);
        if (!a.valid()) return b;
        if (!b.valid()) return a;
        return forward ? std::min(a,b) : std::max(a,b);
    };
    const auto latest = nearest(INT32_MAX, false);
    if (!anchor.valid() || (view == ReportSummaryView::Night &&
        !therapy_days->contains(anchor) && !ox.days.contains(anchor))) anchor = latest;

    doc["state"] = "ready";
    if (view == ReportSummaryView::Trend) {
        set_day(doc["end"].to<JsonVariant>(), anchor);
        auto trend = doc["trend"].to<JsonArray>();
        for (int ago = 0; anchor.valid() && ago < 14; ++ago) {
            const auto day = day_at(anchor.epoch_days() - ago);
            if (therapy_days->contains(day)) write_night(trend.add<JsonObject>(), *this, *catalog->find(day), false);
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
            if (!therapy && !ox.days.contains(day)) continue;
            auto row = rows.add<JsonObject>();
            row["id"] = id;
            if (therapy) row["duration_min"] = night_catalog_duration_minutes(*catalog, *catalog->find(day));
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

            const auto *night = therapy_days->contains(anchor) ? catalog->find(anchor) : nullptr;
            int64_t start = 0, end = 0;
            if (night) {
                write_night(nights.add<JsonObject>(), *this, *night, true);
                start = night->day_start_ms;
                end = night->day_end_ms;
            } else {
                // Civil noon is a search anchor only. The recording supplies the actual DST window.
                anchor.local_noon_epoch_ms(start);
                start -= 86400000;
                end = start + 3 * 86400000;
            }

            const auto &slices = ox.slices;
            auto it = std::lower_bound(slices.begin(), slices.end(), start / 1000 - ox.max_window_s,
                [&](size_t i, int64_t lower) { return (*oximetry)[i].noon_s < lower; });
            for (; it != slices.end(); ++it) {
                const auto &r = (*oximetry)[*it];
                if (r.noon_s * 1000 >= end) break;
                if (!night) {
                    char day[9]{};
                    anchor.format_yyyymmdd(day, sizeof(day));
                    if (strcmp(r.day, day)) continue;
                    if (!nights.size()) {
                        auto row = nights.add<JsonObject>();
                        row["id"] = day;
                        row["start"] = r.noon_s * 1000;
                        row["end"] = r.next_noon_s * 1000;
                        row["oximetryOnly"] = true;
                        row["sessions"].to<JsonArray>();
                    }
                } else if (std::max({start, r.start_ms, r.noon_s * 1000}) >=
                           std::min({end, r.report_end_ms(), r.next_noon_s * 1000})) continue;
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
