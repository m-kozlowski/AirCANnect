#include "sleephq_oximetry.h"
#include "oximetry_status.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>

namespace aircannect {
namespace {

std::string_view directory_day(const ReportOximetryRecording &r) {
    return {r.csv_bytes ? r.id + 5 : r.id, 8};
}

bool overlaps(const ReportOximetryRecording &a, const ReportOximetryRecording &b) {
    return a.start_ms < b.end_ms() && b.start_ms < a.end_ms();
}

}  // namespace

void SleepHqOximetryPlan::begin(Catalog catalog, std::string_view preference, std::string_view day,
                                bool prefer_bin) {
    catalog_ = std::move(catalog);
    decltype(files_)().swap(files_);
    cursor_ = 0;
    collecting_ = true;
    scoped_ = !day.empty();
    prefer_bin_ = prefer_bin;
    inventory_day_[0] = 0;
    deadline_ = 0;
    if (!catalog_ || preference.empty()) return;

    // Older configurations may name an archive directory or a serial.
    // Resolve that preference once, so it includes both kinds of recording.
    if (preference != "auto") {
        std::string_view selected;
        bool ambiguous = false;
        for (const auto &r : *catalog_) {
            if (preference == r.device) {
                selected = r.device;
                ambiguous = false;
                break;
            }
            if (preference != r.source && preference != r.serial) continue;
            ambiguous |= !selected.empty() && selected != r.device;
            selected = r.device;
        }
        if (ambiguous || selected.empty()) return;
        preference = selected;
    }

    for (const auto &r : *catalog_) {
        if (r.start_ms < r.noon_s * 1000 || (r.csv_bytes && !r.export_clock_known)) continue;
        if (preference != "auto" && preference != r.device) continue;
        files_.push_back({&r});
    }

    if (scoped_) {
        // The ring's directory date can differ from live's, even for the
        // same interval. Read its receipts too before choosing a recording.
        decltype(files_) changed;
        for (const auto &f : files_) {
            if (directory_day(*f.record) == day) changed.push_back(f);
        }
        files_.erase(std::remove_if(files_.begin(), files_.end(), [&](const File &f) {
            if (directory_day(*f.record) == day) return false;
            return std::none_of(changed.begin(), changed.end(), [&](const File &c) {
                return !strcmp(c.record->device, f.record->device) && overlaps(*c.record, *f.record);
            });
        }), files_.end());
    }
}

const char *SleepHqOximetryPlan::next_source() {
    while (cursor_ < files_.size()) {
        const char *source = files_[cursor_].record->source;
        const auto day = directory_day(*files_[cursor_].record);
        if (scoped_) day.copy(inventory_day_, 8);
        bool needed = collecting_;
        do {
            const auto &f = files_[cursor_++];
            needed |= f.upload != OximetryArchiveFile::Other && !f.confirmed;
        } while (cursor_ < files_.size() && !strcmp(source, files_[cursor_].record->source) &&
                 (!scoped_ || day == directory_day(*files_[cursor_].record)));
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
           file->upload != OximetryArchiveFile::RingBin ? file->record : nullptr;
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
        if (!saved || strncmp(r.device, "ble-", 4)) return;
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
    const bool live = r.csv_bytes != 0;
    bool counterpart_ready = false;

    for (const auto &other : files_) {
        const auto &s = *other.record;
        if (&other == file || strcmp(r.device, s.device) || !overlaps(r, s)) continue;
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
