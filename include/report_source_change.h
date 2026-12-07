#pragma once

#include <stddef.h>
#include <stdint.h>
#include <cstring>
#include <string_view>

#include "operation_outcome.h"
#include "oximetry_archive.h"
#include "sleep_day_id.h"
#include "storage_path.h"
#include "string_util.h"

namespace aircannect {

// An empty source denotes the archive. Without a day or an exact published
// clock, reconcile the whole source. A clock can redate any of its BINs.
struct ReportOximetryChange {
    bool pending = false, ring = false;
    char source[33]{}, directory_day[9]{};
    bool file_published = false, csv_published = false, refresh_originals = true;
    char clock_file[40]{}; // Immutable importer publication, relative to the source.

    static ReportOximetryChange published(bool ring, std::string_view source = {},
                                          std::string_view day = {}) {
        ReportOximetryChange out{true, ring};
        source.copy(out.source, sizeof(out.source)-1);
        day.copy(out.directory_day, sizeof(out.directory_day)-1);
        return out;
    }

    static ReportOximetryChange file(OximetryArchiveFile kind, std::string_view source,
                                     std::string_view day) {
        auto out = published(kind == OximetryArchiveFile::RingBin, source, day);
        out.file_published = true;
        out.csv_published = !out.ring;
        out.refresh_originals = kind != OximetryArchiveFile::RingCsv;
        return out;
    }

    static ReportOximetryChange clock(std::string_view source, std::string_view file) {
        auto out = published(true, source);
        if (file.size() < sizeof(out.clock_file)) file.copy(out.clock_file, file.size());
        return out;
    }

    void merge(const ReportOximetryChange &other) {
        if (!other.pending) return;
        if (!pending) { *this = other; return; }

        ring |= other.ring;
        file_published |= other.file_published;
        csv_published |= other.csv_published;
        refresh_originals |= other.refresh_originals;
        if (strcmp(source, other.source)) source[0] = 0;
        if (!source[0] || (!directory_day[0] && !clock_file[0]) ||
            (!other.directory_day[0] && !other.clock_file[0]) ||
            (directory_day[0] && other.directory_day[0] && strcmp(directory_day, other.directory_day)) ||
            (clock_file[0] && other.clock_file[0] && strcmp(clock_file, other.clock_file))) {
            directory_day[0] = clock_file[0] = 0;
        } else {
            if (other.directory_day[0]) strcpy(directory_day, other.directory_day);
            if (other.clock_file[0]) strcpy(clock_file, other.clock_file);
        }
    }
};

// Exact directory days of durably published files, independent of the wider
// invalidation range used by reports. A full scan covers any further additions.
struct OximetryPublicationDays {
    struct Entry {
        char source[33]{};
        char day[9]{};
    };
    static constexpr size_t Capacity = 4;
    Entry entries[Capacity]{};
    size_t count = 0;
    bool full = false;

    bool pending() const { return full || count != 0; }

    void add(const char *source, const char *day) {
        if (full) return;

        if (source[0] && day[0]) {
            for (size_t i = 0; i < count; ++i) {
                if (!strcmp(entries[i].source, source) && !strcmp(entries[i].day, day)) return;
            }

            if (count < Capacity) {
                auto &entry = entries[count++];
                copy_cstr(entry.source, sizeof(entry.source), source);
                copy_cstr(entry.day, sizeof(entry.day), day);
                return;
            }
        }

        count = 0;
        full = true;
    }

    void merge(const OximetryPublicationDays &other) {
        if (other.full) {
            count = 0;
            full = true;
            return;
        }

        for (size_t i = 0; i < other.count; ++i)
            add(other.entries[i].source, other.entries[i].day);
    }

    void pop_front() {
        for (size_t i = 1; i < count; ++i) entries[i - 1] = entries[i];
        --count;
    }
};

struct RemovedStorageFiles {
    enum Owner : uint8_t {
        NightSources = 1, NightStore = 2, SummaryJournal = 4, Firmware = 8, MonthlyIndex = 16
    };
    uint8_t owners = 0;
    SleepDayId first_source, last_source;

    void note_monthly_index_change(const char *path, StoragePathChange change) {
        if (change == StoragePathChange::UserMutation &&
            storage_path_in_tree(path, "/aircannect/report/index-v1", true)) owners |= MonthlyIndex;
    }

    void merge(const RemovedStorageFiles &other) {
        owners |= other.owners;
        if (!other.first_source.valid()) return;
        if (!first_source.valid() || other.first_source < first_source) first_source = other.first_source;
        if (!last_source.valid() || last_source < other.last_source) last_source = other.last_source;
    }
};

// ReportTask stamps the revision of a durable source publication on admission;
// producer generations are not comparable across producers.
struct ReportSourceChange {
    SleepDayId first_day;
    SleepDayId last_day;
    uint32_t revision = 0;
    ReportOximetryChange oximetry{};
    RemovedStorageFiles removals{};
    bool datalog_directory = false;

    bool valid() const {
        return first_day.valid() && last_day.valid() &&
               !(last_day < first_day);
    }

    bool overlaps_or_touches(const ReportSourceChange &other) const {
        if (!valid() || !other.valid()) return false;
        const int64_t left_end = static_cast<int64_t>(last_day.epoch_days());
        const int64_t right_start =
            static_cast<int64_t>(other.first_day.epoch_days());
        const int64_t other_end =
            static_cast<int64_t>(other.last_day.epoch_days());
        const int64_t this_start =
            static_cast<int64_t>(first_day.epoch_days());
        return left_end + 1 >= right_start && other_end + 1 >= this_start;
    }

    void merge(const ReportSourceChange &other) {
        if (!other.valid()) return;
        if (!valid()) {
            *this = other;
            return;
        }
        if (other.first_day < first_day) first_day = other.first_day;
        if (last_day < other.last_day) last_day = other.last_day;
        if (revision < other.revision) revision = other.revision;
        datalog_directory |= other.datalog_directory;
    }
};

static constexpr size_t AC_REPORT_SOURCE_CHANGE_CAPACITY = 8;

inline void merge_report_source_change(ReportSourceChange *entries,
                                       size_t &count,
                                       const ReportSourceChange &change) {
    for (size_t i = 0; i < count; ++i) {
        if (!entries[i].overlaps_or_touches(change)) continue;

        entries[i].merge(change);
        return;
    }

    if (count < AC_REPORT_SOURCE_CHANGE_CAPACITY) {
        entries[count++] = change;
        return;
    }

    ReportSourceChange merged = change;
    for (size_t i = 0; i < count; ++i) merged.merge(entries[i]);
    entries[0] = merged;
    count = 1;
}

using ReportSourceChangeCallback = OperationAdmission (*) (
    void *context, const ReportSourceChange &change);

}  // namespace aircannect
