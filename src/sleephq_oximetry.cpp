#include "sleephq_oximetry.h"
#include "oximetry_status.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>

namespace aircannect {
void SleepHqOximetryPlan::begin(ReportOximetryExportDay day, bool prefer_bin) {
    decltype(files_)().swap(files_);
    files_.reserve(day.rows.size());
    for (auto &row : day.rows) files_.push_back({std::move(row)});

    memcpy(sweep_day_, day.sweep_day, sizeof(sweep_day_));
    cursor_ = 0;
    collecting_ = true;
    prefer_bin_ = prefer_bin;
    inventory_day_[0] = 0;
    deadline_ = 0;
}

const char *SleepHqOximetryPlan::next_source() {
    while (cursor_ < files_.size()) {
        const char *source = files_[cursor_].record->source;
        const auto day = files_[cursor_].record->directory_day();
        day.copy(inventory_day_, 8);
        bool needed = collecting_;
        do {
            const auto &f = files_[cursor_++];
            needed |= f.resume_import || ((!*sweep_day_ || day == sweep_day_) &&
                                          f.upload != OximetryArchiveFile::Other && !f.confirmed);
        } while (cursor_ < files_.size() && !strcmp(source, files_[cursor_].record->source) &&
                 day == files_[cursor_].record->directory_day());
        if (needed) return source;
    }
    return nullptr;
}

void SleepHqOximetryPlan::start_uploads() {
    collecting_ = false;
    cursor_ = 0;
}

SleepHqOximetryPlan::File *SleepHqOximetryPlan::find(const char *path, OximetryArchiveFile &kind) {
    std::string_view source, suffix, id;
    if (!oximetry_archive_path(path, source, suffix)) return nullptr;
    kind = oximetry_recording_file(source, suffix, id);
    if (kind == OximetryArchiveFile::Other) return nullptr;

    const auto key = std::make_pair(source, id);
    auto it = std::lower_bound(files_.begin(), files_.end(), key,
        [](const File &f, const auto &k) { return f.record->key() < k; });
    return it != files_.end() && it->record->key() == key ? &*it : nullptr;
}

bool SleepHqOximetryPlan::inspect(const char *path, bool confirmed) {
    OximetryArchiveFile kind;
    auto *file = find(path, kind);
    if (!file) return false;

    file->confirmed |= confirmed;
    if (kind == OximetryArchiveFile::RingBin) {
        if (prefer_bin_) file->upload = kind;
    } else if (file->upload != OximetryArchiveFile::RingBin) {
        file->upload = kind;
    }
    return true;
}

const ReportOximetryRecording *SleepHqOximetryPlan::ring_csv(const char *path) {
    OximetryArchiveFile kind;
    auto *file = find(path, kind);
    return file && kind == OximetryArchiveFile::RingCsv &&
           file->upload != OximetryArchiveFile::RingBin ? file->record.get() : nullptr;
}

void SleepHqOximetryPlan::upload_name(const char *path, char (&name)[UploadNameSize], SavedSensor saved) {
    name[0] = 0;
    OximetryArchiveFile kind;
    const auto *file = find(path, kind);
    if (!file) return;

    const auto &r = *file->record;
    const char *number = r.short_serial;
    OximetrySensorDevice sensor;
    if (!*number) {
        if (r.identity_conflict || !saved || strncmp(r.device, "ble-", 4)) return;
        sensor = saved(r.device);
        const auto advertised = sensor.number_in_name();
        if (advertised.empty()) return;
        number = advertised.data();
    }

    if (kind == OximetryArchiveFile::RingBin) {
        snprintf(name, sizeof(name), "%.14s-%.4s", r.id, number);
        return;
    }

    const time_t wall = r.start_ms / 1000 + int64_t(r.offset_minutes) * 60;
    tm local{};
    char stamp[15];
    if (gmtime_r(&wall, &local) && strftime(stamp, sizeof(stamp), "%Y%m%d%H%M%S", &local) == 14)
        snprintf(name, sizeof(name), "O2Ring %.4s_%s.csv", number, stamp);
}

bool SleepHqOximetryPlan::eligible(const char *path, int64_t now, SavedSensor saved) {
    OximetryArchiveFile kind;
    auto *file = find(path, kind);
    if (!file || file->upload != kind || file->confirmed) return false;
    const auto &r = *file->record;
    // On a whole-archive pass each original is decided in its own day,
    // with all of its own overlaps present (overlap is not transitive).
    if (*sweep_day_ && r.directory_day() != sweep_day_) return false;
    const bool live = r.csv_bytes != 0;
    bool counterpart_ready = false;

    for (const auto &other : files_) {
        const auto &s = *other.record;
        if (&other == file || r.identity_conflict || s.identity_conflict ||
            strcmp(r.device, s.device) || !r.overlaps(s)) continue;
        if (other.confirmed) return false;
        if (other.upload == OximetryArchiveFile::Other || live == (s.csv_bytes != 0)) continue;

        // Ring live samples are nominally 1 Hz; CSV timestamps have no fixed interval in the catalog.
        counterpart_ready = true;
        const auto &memory = live ? other : *file;
        const bool prefer_live = memory.upload != OximetryArchiveFile::RingBin &&
                                 memory.record->interval_s > 1;
        if (live != prefer_live) return false;
    }

    const bool before_deadline = !counterpart_ready && now < r.next_noon_s;
    if (kind == OximetryArchiveFile::RingBin || (!prefer_bin_ && !before_deadline)) return true;

    char ble[17];
    const char *device = live ? r.source : r.device;
    if (!live && oximetry_ble_source(r.peer, ble)) device = ble;
    const bool downloads_enabled = !strncmp(device, "ble-", 4) && saved && saved(device).recordings;
    if (prefer_bin_) return !downloads_enabled;

    if (r.peer[0] ? downloads_enabled : !live) {
        if (!deadline_ || r.next_noon_s < deadline_) deadline_ = r.next_noon_s;
        return false;
    }
    return true;
}

}  // namespace aircannect
