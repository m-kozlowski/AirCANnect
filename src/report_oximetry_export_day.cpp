#include "report_oximetry_catalog.h"

namespace aircannect {
namespace {

// Two sorted stem ranges per source: vendor timestamp and live-<date>.
// Seek past the last directory day, including gaps, without visiting its rows.
std::string_view following_directory(const ReportOximetryCatalog &catalog, std::string_view after) {
    std::string_view next;
    for (auto first = catalog.begin(); first != catalog.end();) {
        const auto group = catalog.stem_range(first->source);
        const auto live = catalog.stem_range(first->source, "live-");
        for (const auto &range : {std::make_pair(first, live.first), live}) {
            const auto row = std::upper_bound(range.first, range.second, after,
                [](std::string_view key, const auto &r) { return key < r.directory_day(); });
            if (row == range.second) continue;

            const auto candidate = row->directory_day();
            if (next.empty() || candidate < next) next = candidate;
        }
        first = group.second;
    }
    return next;
}

}  // namespace

ReportOximetryExportDay ReportOximetryCatalog::export_day(
        std::string_view preference, std::string_view day, std::string_view after) const {
    ReportOximetryExportDay result;
    if (preference.empty()) return result;

    // Older configurations may name an archive directory or a serial.
    // Resolve that preference once, so it includes both kinds of recording.
    if (preference != "auto") {
        if (!devices()) return result;
        preference = devices()->selected(preference);
        if (preference.empty()) return result;
    }

    const auto selected = [&](const auto &r) {
        return r.start_ms >= r.noon_s * 1000 && (!r.csv_bytes || r.export_clock_known) &&
            (preference == "auto" || preference == r.device);
    };
    if (day.empty()) {
        day = following_directory(*this, after);
        if (day.empty()) return result;
        day.copy(result.sweep_day, 8);
    }

    // Archive keys are sorted by source and file stem, not by corrected UTC.
    // Seek the two possible stem prefixes within each source.
    const std::string live_prefix = "live-" + std::string(day);
    for (auto first = begin(); first != end();) {
        const std::string_view source(first->source);
        for (auto prefix : {day, std::string_view(live_prefix)}) {
            const auto range = stem_range(source, prefix);
            for (auto it = range.first; it != range.second; ++it) {
                if (selected(*it)) result.rows.push_back(lease(it));
            }
        }
        first = stem_range(source).second;
    }

    // A shifted ring clock can put the counterpart in any directory day.
    // Include its receipt, but not every recording of the last five years.
    decltype(result.rows) counterparts;
    for (const auto &f : result.rows) {
        const auto &seed = *f;
        visit_window(seed.start_ms, seed.end_ms(), [&](size_t i, const auto &r) {
            if (r.directory_day() == day || !selected(r) || strcmp(r.device, seed.device) ||
                !r.overlaps(seed)) return;
            const auto it = std::lower_bound(counterparts.begin(), counterparts.end(), &r,
                [](const auto &f, const auto *row) {
                    return std::make_pair(f->key(), f->noon_s) <
                           std::make_pair(row->key(), row->noon_s);
                });
            if (it == counterparts.end() || it->get() != &r)
                counterparts.insert(it, lease(begin() + i));
        });
    }
    result.rows.insert(result.rows.end(), counterparts.begin(), counterparts.end());
    std::sort(result.rows.begin(), result.rows.end(), [](const auto &a, const auto &b) {
        return std::make_pair(a->key(), a->noon_s) <
               std::make_pair(b->key(), b->noon_s);
    });
    return result;
}

}  // namespace aircannect
