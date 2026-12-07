#include "night_catalog_refresh_service.h"
#include "report_input_signature.h"
#include "night_catalog_month.h"
#include "night_catalog_page_storage.h"

#include <algorithm>
#include <array>
#include <limits>
#include <new>
#include <stdio.h>
#include <string.h>
#include <type_traits>
#include <vector>

#include "edf_file_inventory.h"
#include "edf_report_catalog.h"
#include "edf_report_session.h"
#include "edf_session_metadata.h"
#include "edf_str_file_layout.h"
#include "incremental_sort.h"
#include "large_allocator.h"
#include "large_scratch_array.h"
#include "night_catalog_clock.h"
#include "night_catalog_store_service.h"
#include "night_str_record.h"
#include "report_calendar_days.h"
#include "report_fallback_artifact.h"
#include "report_signal_store.h"
#include "memory_manager.h"
#include "string_util.h"
#include "summary_archive.h"
#include "edf_str_settings.h"

#ifdef ARDUINO
#include "debug_log.h"
#endif

namespace aircannect {
namespace {

constexpr size_t EDF_HEADER_READ_MAX = 8192;
constexpr size_t SOURCE_READ_BUFFER_BYTES = 64 * 1024;
constexpr uint8_t DATALOG_SCAN_ROOT = 0;
constexpr uint8_t SESSION_METADATA_SCAN_ROOT = 1;
constexpr uint8_t STR_SCAN_ROOT = 2;
constexpr uint8_t FALLBACK_SCAN_ROOT = 3;
constexpr uint8_t SAVED_NIGHTS_ROOT = 4;
constexpr int64_t MS_PER_MINUTE = 60LL * 1000LL;

enum class ScanSourceKind : uint8_t {
    None,
    Edf,
    SessionMetadata,
    Str,
    Fallback,
};

template <typename T>
void destroy_large_array(T *values, size_t count) {
    if (!values) return;
    for (size_t i = 0; i < count; ++i) values[i].~T();
    Memory::free(values);
}

template <typename T>
T *allocate_large_array(size_t count) {
    if (count == 0) return nullptr;
    void *memory = Memory::calloc_large(count, sizeof(T), false);
    if (!memory) return nullptr;

    T *values = static_cast<T *>(memory);
    for (size_t i = 0; i < count; ++i) new (&values[i]) T();
    return values;
}

bool path_is_report_edf(const char *path) {
    EdfInventoryEntry inventory;
    return path && edf_inventory_describe_path(path, inventory) &&
           edf_report_file_kind_supported(inventory.kind);
}

bool parse_session_metadata_path(const char *path,
                                 SleepDayId &sleep_day,
                                 char (&sleep_day_text)[9],
                                 char (&session_stamp)[16]) {
    sleep_day = {};
    sleep_day_text[0] = '\0';
    session_stamp[0] = '\0';
    if (!path) return false;

    const size_t root_length = strlen(EDF_SESSION_METADATA_ROOT);
    const size_t path_length = strlen(path);
    constexpr size_t suffix_length = 4;
    if (path_length != root_length + 1 + 8 + 1 + 15 + suffix_length ||
        memcmp(path, EDF_SESSION_METADATA_ROOT, root_length) != 0 ||
        path[root_length] != '/' || path[root_length + 9] != '/' ||
        strcmp(path + path_length - suffix_length, ".bin") != 0) {
        return false;
    }

    const char *day = path + root_length + 1;
    const char *stamp = day + 9;
    for (size_t i = 0; i < 8; ++i) {
        if (day[i] < '0' || day[i] > '9' ||
            stamp[i] < '0' || stamp[i] > '9') {
            return false;
        }
    }
    if (stamp[8] != '_') return false;
    for (size_t i = 9; i < 15; ++i) {
        if (stamp[i] < '0' || stamp[i] > '9') return false;
    }

    memcpy(sleep_day_text, day, 8);
    sleep_day_text[8] = '\0';
    memcpy(session_stamp, stamp, 15);
    session_stamp[15] = '\0';
    return SleepDayId::from_yyyymmdd(sleep_day_text, sleep_day);
}

bool path_is_session_metadata(const char *path) {
    SleepDayId sleep_day;
    char sleep_day_text[9] = {};
    char session_stamp[16] = {};
    return parse_session_metadata_path(path,
                                       sleep_day,
                                       sleep_day_text,
                                       session_stamp);
}

bool path_is_fallback_artifact(const char *path) {
    if (!path) return false;

    const size_t root_length = strlen(REPORT_FALLBACK_ARTIFACT_ROOT);
    const size_t path_length = strlen(path);
    return path_length == root_length + 1 + 8 + 4 &&
           memcmp(path, REPORT_FALLBACK_ARTIFACT_ROOT, root_length) == 0 &&
           path[root_length] == '/' &&
           strcmp(path + path_length - 4, ".bin") == 0;
}

SleepDayId saved_directory_day(const StorageScanEntryView &entry) {
    SleepDayId day;
    const size_t prefix = strlen(REPORT_SIGNAL_STORE_ROOT) + 1;
    const auto length = strlen(entry.path);
    if (entry.directory ? length != prefix + 10 :
        (length <= prefix + 11 || entry.path[prefix + 10] != '/' || strchr(entry.path + prefix + 11, '/')))
        return day;
    const char *date = entry.path + prefix;
    if (date[4] != '/' || date[7] != '/') return day;

    char text[9]{};
    memcpy(text, date, 4);
    memcpy(text + 4, date + 5, 2);
    memcpy(text + 6, date + 8, 2);
    SleepDayId::from_yyyymmdd(text, day);
    return day;
}

// Digest each directory member independently. FAT enumeration order and
// the journal offset of an otherwise identical day are not inputs.
class MonthInputListing final : public StorageScanVisitor {
public:
    struct Month {
        uint64_t sum = 0, count = 0, fat_sum = 0, fat_count = 0, signature = 0, version = 0;
        uint64_t listed = 0;
        uint32_t metadata_days = 0;
        uint64_t metadata_listing = 0;
        bool dirty = true, resolved = true;
    };
    std::map<SleepDayId, Month, std::less<SleepDayId>,
        LargeAllocator<std::pair<const SleepDayId, Month>>> months;
    bool complete = true;
    static constexpr unsigned SavedSource = 8;
    ReportCalendarDays disk_days, disk_saved;
    std::shared_ptr<const ReportCalendarDays> indexed;
    ReportCalendarDays inspect_metadata;
    uint64_t str_size = 0, str_modified = 0;

    static SleepDayId first(SleepDayId day) {
        int year;
        unsigned month, dom;
        SleepDayId result;
        if (day.valid() && calendar_civil_from_days(day.epoch_days(), year, month, dom))
            SleepDayId::from_epoch_days(day.epoch_days() + 1 - int(dom), result);
        return result;
    }

    static uint64_t mix(uint64_t a, uint64_t b) {
        return report_input_mix(a, b);
    }

    void add(SleepDayId day, unsigned kind, uint64_t value) {
        auto &month = months[first(day)];
        const auto token = mix(mix(kind, uint32_t(day.epoch_days())), value);
        month.sum += token;
        ++month.count;
        if (kind <= FALLBACK_SCAN_ROOT + 1 || kind == SavedSource) {
            month.fat_sum += token;
            ++month.fat_count;
        }
    }

    bool descend(const StorageScanEntryView &entry) const noexcept override {
        if (entry.root_index != SAVED_NIGHTS_ROOT) return true;
        const auto day = saved_directory_day(entry);
        return !day.valid() || !indexed->contains(day) || inspect_metadata.contains(day);
    }

    bool collect(const StorageScanEntryView &entry) noexcept override {
        if (entry.root_index == SAVED_NIGHTS_ROOT) {
            if (entry.directory) return false;
            const auto day = saved_directory_day(entry);
            if (!day.valid()) return false;
            const auto *name = strrchr(entry.path, '/') + 1;
            try {
                if (!strcasecmp(name, "sources.bin") && !indexed->contains(day)) {
                    disk_saved.set(day, true);
                    add(day, SavedSource, mix(entry.size, entry.modified));
                } else if (!strcasecmp(name, "night.meta") && indexed->contains(day)) {
                    const auto start = first(day);
                    auto &month = months[start];
                    month.metadata_days |= uint32_t(1) << (day.epoch_days() - start.epoch_days());
                    month.metadata_listing += mix(day.epoch_days(), mix(entry.size, entry.modified));
                }
            } catch (const std::bad_alloc &) { complete = false; }
            return false;
        }
        if (entry.root_index == STR_SCAN_ROOT) {
            if (!entry.directory) {
                str_size = entry.size;
                str_modified = entry.modified;
            }
            return false;
        }
        const char *root = entry.root_index == DATALOG_SCAN_ROOT ? "/DATALOG" :
            entry.root_index == SESSION_METADATA_SCAN_ROOT ? EDF_SESSION_METADATA_ROOT :
            entry.root_index == FALLBACK_SCAN_ROOT ? REPORT_FALLBACK_ARTIFACT_ROOT : nullptr;
        if (!root) return false;

        const size_t n = strlen(root);
        if (strncmp(entry.path, root, n) || entry.path[n] != '/') return false;
        const char *relative = entry.path + n + 1;
        if (strlen(relative) < 8) return false;
        char text[9]{};
        memcpy(text, relative, 8);
        SleepDayId day;
        if (!SleepDayId::from_yyyymmdd(text, day)) return false;

        const bool directory = entry.directory && !relative[8];
        const bool fallback = entry.root_index == FALLBACK_SCAN_ROOT && path_is_fallback_artifact(entry.path);
        if (!directory && !fallback && (relative[8] != '/' || entry.directory)) return false;
        uint64_t value = mix(entry.size, entry.modified);
        for (const char *p = relative; *p; ++p) value = mix(value, uint8_t(*p));
        try {
            add(day, entry.root_index + 1, value);
            disk_days.set(day, true);
        } catch (const std::bad_alloc &) { complete = false; }
        return false;
    }
};

bool same_exact_session(const EdfReportSessionDescriptor &session,
                        const EdfReportFileDescriptor &file) {
    return strcmp(session.sleep_day, file.inventory.sleep_day) == 0 &&
           strcmp(session.session_stamp, file.inventory.session_stamp) == 0;
}

using EdfSessionBuffer = std::vector<EdfReportSessionDescriptor,
                                     LargeAllocator<EdfReportSessionDescriptor>>;

bool add_exact_session_file(EdfSessionBuffer &sessions,
                            const EdfReportFileDescriptor &file) {
    for (auto &session : sessions) {
        if (same_exact_session(session, file)) {
            return edf_report_session_add_file(session, file);
        }
    }

    sessions.emplace_back();
    edf_report_session_init(sessions.back());
    if (!edf_report_session_add_file(sessions.back(), file)) {
        sessions.pop_back();
        return false;
    }
    return true;
}

bool file_kind(NightCatalogFileKind &out, EdfInventoryFileKind kind) {
    switch (kind) {
        case EdfInventoryFileKind::Brp:
            out = NightCatalogFileKind::Brp;
            return true;
        case EdfInventoryFileKind::Pld:
            out = NightCatalogFileKind::Pld;
            return true;
        case EdfInventoryFileKind::Sa2:
            out = NightCatalogFileKind::Sa2;
            return true;
        case EdfInventoryFileKind::Tcv:
            out = NightCatalogFileKind::Tcv;
            return true;
        case EdfInventoryFileKind::Eve:
            out = NightCatalogFileKind::Eve;
            return true;
        case EdfInventoryFileKind::Csl:
            out = NightCatalogFileKind::Csl;
            return true;
        default:
            return false;
    }
}

void file_signal_masks(const EdfReportSessionDescriptor &session,
                       EdfInventoryFileKind kind,
                       uint32_t &primary_mask,
                       uint32_t &fallback_mask) {
    primary_mask = 0;
    fallback_mask = 0;

    size_t mapping_count = 0;
    const EdfReportSignalMappingDef *mappings =
        edf_report_signal_mapping_defs(mapping_count);
    for (size_t i = 0; i < mapping_count; ++i) {
        const EdfReportSignalMappingDef &mapping = mappings[i];
        if (mapping.kind != kind) continue;

        const uint32_t bit = report_signal_bit(mapping.signal);
        if (mapping.primary && (session.primary_signal_mask & bit) != 0) {
            primary_mask |= bit;
        }
        if (!mapping.primary &&
            (session.fallback_signal_mask & bit) != 0) {
            fallback_mask |= bit;
        }
    }
}

bool resolve_legacy_session_clock(EdfReportSessionDescriptor &session,
                                  const NightCatalogClockContext &clock,
                                  SleepDayId sleep_day) {
    bool resolved = false;
    for (size_t i = 0; i < AC_EDF_REPORT_SESSION_FILE_MAX; ++i) {
        EdfReportSessionFileDescriptor &file = session.files[i];
        if (file.kind == EdfInventoryFileKind::Unknown || !file.path[0] ||
            file.local_header_start_ms <= 0 ||
            file.local_header_end_ms < file.local_header_start_ms) {
            continue;
        }

        // The end is start + record duration, not a second wall-clock reading.
        const int64_t duration_ms =
            file.local_header_end_ms - file.local_header_start_ms;

        if (!night_catalog_resolve_local_time(clock,
                                              sleep_day,
                                              file.local_header_start_ms,
                                              file.header_start_ms) ||
            file.header_start_ms > INT64_MAX - duration_ms) {
            return false;
        }

        file.header_end_ms = file.header_start_ms + duration_ms;
        resolved = true;
    }

    if (!resolved) return false;
    edf_report_session_refresh_bounds(session);
    return session.earliest_header_start_ms > 0 &&
           session.latest_header_end_ms >=
               session.earliest_header_start_ms;
}

bool local_time_with_offset(int64_t local_ms,
                            int32_t offset_minutes,
                            int64_t &utc_ms) {
    if (local_ms <= 0 || offset_minutes < -24 * 60 ||
        offset_minutes > 24 * 60) {
        return false;
    }

    const int64_t offset_ms =
        static_cast<int64_t>(offset_minutes) * MS_PER_MINUTE;
    if (offset_ms > 0 && local_ms < INT64_MIN + offset_ms) return false;
    if (offset_ms < 0 && local_ms > INT64_MAX + offset_ms) return false;

    utc_ms = local_ms - offset_ms;
    return true;
}

bool resolve_provenance_session_clock(
    EdfReportSessionDescriptor &session,
    const EdfSessionMetadata &metadata) {
    bool resolved = false;
    for (size_t i = 0; i < AC_EDF_REPORT_SESSION_FILE_MAX; ++i) {
        EdfReportSessionFileDescriptor &file = session.files[i];
        if (file.kind == EdfInventoryFileKind::Unknown || !file.path[0] ||
            file.local_header_start_ms <= 0 ||
            file.local_header_end_ms < file.local_header_start_ms) {
            continue;
        }

        if (!local_time_with_offset(file.local_header_start_ms,
                                    metadata.timezone_offset_minutes,
                                    file.header_start_ms) ||
            !local_time_with_offset(file.local_header_end_ms,
                                    metadata.timezone_offset_minutes,
                                    file.header_end_ms)) {
            return false;
        }
        resolved = true;
    }

    if (!resolved) return false;
    edf_report_session_refresh_bounds(session);
    return session.earliest_header_start_ms > 0 &&
           session.latest_header_end_ms >= session.earliest_header_start_ms;
}

bool provenance_day_boundary(SleepDayId sleep_day,
                             int32_t offset_minutes,
                             uint16_t minute_from_noon,
                             int64_t &utc_ms) {
    int64_t local_ms = 0;
    if (!sleep_day.local_minute_from_noon_epoch_ms(minute_from_noon,
                                                   local_ms)) {
        return false;
    }

    return local_time_with_offset(local_ms, offset_minutes, utc_ms);
}

struct ParsedEdfLayouts {
    char path[AC_EDF_REPORT_PATH_MAX] = {};
    uint32_t layout_offset = 0;
    uint16_t layout_count = 0;
};

struct ParsedFallback {
    std::vector<NightCatalogTimeRange,
                LargeAllocator<NightCatalogTimeRange>> sessions;
    std::vector<NightCatalogFallbackSectionInput,
                LargeAllocator<NightCatalogFallbackSectionInput>> sections;
};

struct ParsedSessionMetadata {
    EdfSessionMetadata metadata;
    SleepDayId datalog_sleep_day;
    char datalog_sleep_day_text[9] = {};
    char session_stamp[16] = {};
    uint64_t identity = 0;
    bool decoded = false;
};

enum class SourceReadState : uint8_t {
    Waiting,
    Ready,
    CompletionFailed,
    CopyFailed,
};

struct SourceReadCursor {
    void begin(OperationTicket value) {
        ticket = value;
        prepared = {};
        bytes = 0;
        io_failure = false;
    }

    SourceReadState poll(StorageReadPort &port,
                         uint8_t *buffer,
                         size_t capacity,
                         size_t required_length = 0) {
        if (!prepared.valid()) {
            StorageReadCompletion completion;
            if (!ticket.valid() ||
                !port.take_completion(ticket, completion)) {
                return SourceReadState::Waiting;
            }
            ticket = {};
            io_failure = completion.outcome.disposition == OperationDisposition::Failed &&
                (strcmp(completion.error, "read_open_failed") == 0 ||
                 strcmp(completion.error, "read_not_found") == 0 ||
                 strcmp(completion.error, "read_seek_failed") == 0 ||
                 strcmp(completion.error, "read_short_file") == 0);

            if (completion.outcome.disposition !=
                    OperationDisposition::Succeeded ||
                !completion.prepared.valid() ||
                completion.prepared.length > capacity ||
                (required_length != 0 &&
                 completion.prepared.length != required_length)) {
                if (completion.prepared.valid()) {
                    port.release_prepared(completion.prepared);
                }
                return SourceReadState::CompletionFailed;
            }
            prepared = completion.prepared;
        }

        const size_t expected = prepared.length;
        const PreparedByteRead read = port.read_prepared(
            prepared, 0, buffer, expected);
        if (read.state == PreparedByteReadState::Retry) {
            return SourceReadState::Waiting;
        }

        port.release_prepared(prepared);
        prepared = {};
        if (read.state != PreparedByteReadState::Data ||
            read.bytes != expected) {
            return SourceReadState::CopyFailed;
        }

        bytes = read.bytes;
        return SourceReadState::Ready;
    }

    bool abandon(StorageReadPort &port) {
        if (ticket.valid() && !port.abandon(ticket)) return false;
        ticket = {};
        release(port);
        return true;
    }

    void release(StorageReadPort &port) {
        if (prepared.valid()) port.release_prepared(prepared);
        ticket = {};
        prepared = {};
        bytes = 0;
    }

    OperationTicket ticket;
    StoragePreparedRead prepared;
    size_t bytes = 0;
    bool io_failure = false;
};

}  // namespace

struct NightCatalogRefreshRuntime {
    enum class Phase : uint8_t {
        Idle,
        WaitDiscovery,
        ReadStrDirectory,
        WaitStrDirectory,
        SortDiscovery,
        NextNight,
        WaitNight,
        FinishIndex,
        WaitScan,
        SelectEdf,
        WaitEdf,
        SelectMetadata,
        WaitMetadata,
        SelectFallback,
        WaitFallback,
        SubmitStr,
        WaitStr,
        ParseStr,
        SortLayouts,
        SortMetadata,
        AllocateBuild,
        PrepareEdf,
        SortDays,
        CollectDayBounds,
        ApplyDayBounds,
        StartBuild,
        Build,
        Preserve,
        Merge,
        WaitMerge,
        Publish,
        Cancelling,
        Ready,
        Error,
    };

    ~NightCatalogRefreshRuntime() {
        clear_sources();
    }

    void clear_sources() {
        builder.reset();
        building_catalog.reset();
        recovered_summary.reset();
        scoped_summary.reset();
        decltype(night_summary){}.swap(night_summary);
        Memory::free(read_buffer);
        read_buffer = nullptr;
        read_buffer_bytes = 0;
        destroy_large_array(build_sessions, edf_session_count);
        build_sessions = nullptr;
        destroy_large_array(build_files, build_file_capacity);
        build_files = nullptr;
        build_file_capacity = 0;
        build_file_count = 0;
        build_cursor = 0;
        sort.reset();
        preserve_day = {};

        previous_source_loader.cancel();
        (void)previous_source_loader.take_snapshot();
        previous_sources_requested = false;
        previous_sources.reset();

        destroy_large_array(edf_scan_indices, edf_scan_index_capacity);
        edf_scan_indices = nullptr;
        edf_scan_index_capacity = 0;
        edf_scan_count = 0;

        destroy_large_array(metadata_scan_indices,
                           metadata_scan_index_capacity);
        metadata_scan_indices = nullptr;
        metadata_scan_index_capacity = 0;
        metadata_scan_count = 0;

        destroy_large_array(fallback_scan_indices,
                           fallback_scan_index_capacity);
        fallback_scan_indices = nullptr;
        fallback_scan_index_capacity = 0;
        fallback_scan_count = 0;

        scan.reset();
        EdfSessionBuffer{}.swap(edf_sessions);
        edf_session_count = 0;

        destroy_large_array(parsed_edf_files, parsed_edf_file_capacity);
        parsed_edf_files = nullptr;
        parsed_edf_file_capacity = 0;
        parsed_edf_file_count = 0;

        decltype(edf_signal_layouts){}.swap(edf_signal_layouts);

        destroy_large_array(session_metadata, session_metadata_capacity);
        session_metadata = nullptr;
        session_metadata_capacity = 0;
        session_metadata_count = 0;

        destroy_large_array(str_records, str_record_capacity);
        str_records = nullptr;
        str_record_capacity = 0;
        str_record_count = 0;

        destroy_large_array(fallback_records, fallback_record_capacity);
        fallback_records = nullptr;
        destroy_large_array(parsed_fallbacks, fallback_record_capacity);
        parsed_fallbacks = nullptr;
        fallback_record_capacity = 0;
        fallback_record_count = 0;
        empty_fallback_day = {};

        scan_index = 0;
        current_path[0] = '\0';
        current_size = 0;
        current_modified = 0;
        str_file_found = false;
        str_file_size = 0;
        str_file_modified = 0;
        str_next_record = 0;
        str_chunk_records = 0;
        str_chunk_index = 0;
        str_read_failures = 0;
        str_header_read = false;
        str_model = ResmedDeviceModel::Unknown;
        current_scan_entry = 0;
    }

    void clear_summary() {
        discovered = false;
        history = {};
        inputs.reset();
        committed = nullptr;
        skipped_dates = {};
        summary.reset();
        indexed_days.reset();
        fresh_summary = false;
        decltype(archived_days){}.swap(archived_days);
        archive_cursor.reset();
        archive_owner = nullptr;
        archive_listing.reset();
        decltype(saved_days){}.swap(saved_days);
        verified_summary.reset();
        record_cursor.reset();
        archive_unavailable = false;
        pending_session_summary.reset();
        previous_catalog.reset();
        layout_issues.reset();
        target = {};
        datalog_root[0] = '\0';
        metadata_root[0] = '\0';
        fallback_root[0] = '\0';
        sweep = false;
        decltype(days){}.swap(days);
        decltype(deferred_summary_days){}.swap(deferred_summary_days);
        decltype(raw_edf_sessions){}.swap(raw_edf_sessions);
        summary_pass = false;
        decltype(str_directory){}.swap(str_directory);
        day_cursor = 0;
        current_day = {};
        str_directory_cursor = 0;
        str_directory_end = 0;
        history_str_size = 0;
        history_str_modified = 0;
        history_str_records = 0;
        history_str_cursor = 0;
        history_str_header = false;
        history_str_model = ResmedDeviceModel::Unknown;
        str_read_failures = 0;
        history_str_unavailable = false;
        pending_night.reset();
        pending_saved_sources.reset();
        index_builder.reset();
    }

    struct StrPosition {
        SleepDayId day;
        uint32_t record = 0;
    };

    // History retains only directory keys and STR positions, not decoded sources.
    bool sweep = false;
    std::vector<SleepDayId, LargeAllocator<SleepDayId>> days;
    std::vector<SleepDayId, LargeAllocator<SleepDayId>> deferred_summary_days;
    std::vector<NightCatalogRawEdfSessionInput,
                LargeAllocator<NightCatalogRawEdfSessionInput>> raw_edf_sessions;
    struct History {
        ReportCalendarDays done, deferred, clock_days;
        NightCatalogMonthGroups groups;
        size_t committed_windows = 0;
        bool usable = true;
    } history, parked_history;
    const NightCatalogPageStorage *committed = nullptr;
    std::shared_ptr<MonthInputListing> inputs;
    std::shared_ptr<const MonthInputListing> disk_listing;
    bool replay_listing = false;
    bool cacheable_listing = false;
    uint32_t day_skips = 0, day_warnings = 0;
    ReportCalendarDays skipped_dates;

    bool verified(SleepDayId day) const {
        if (!inputs || !inputs->complete || !cacheable_listing) return false;
        const auto it = inputs->months.find(MonthInputListing::first(day));
        return it != inputs->months.end() && !it->second.dirty;
    }

    void dirty_group(uint32_t key) {
        history.groups.visit_group(key, [&](unsigned year, unsigned month) {
            SleepDayId first;
            SleepDayId::from_epoch_days(calendar_days_from_civil(year, month, 1), first);
            auto [position, inserted] = inputs->months.try_emplace(first);
            auto &item = position->second;
            if (inserted) {
                item.listed = MonthInputListing::mix(0, 0);
                item.signature = MonthInputListing::mix(0, MonthInputListing::mix(0, clock_context()));
                if (!item.signature) item.signature = 1;
                item.version = committed->month_version(first);
            }
            if (!item.dirty) {
                const auto *old = committed->committed_month(first);
                if (old) skipped_dates.set_month_days(year, month, old->present, old->present);
            }
            item.dirty = true;
        });
    }

    uint64_t clock_context() const {
        return (uint64_t(uint32_t(current_offset_minutes)) << 2) |
               (current_offset_valid << 1) | fresh_summary;
    }

    uint64_t listing_witness(bool installed) const {
        // Do not reuse a completed listing from builds that hashed STR offsets.
        uint64_t result = MonthInputListing::mix(2, MonthInputListing::mix(history_str_size, history_str_modified));
        result = MonthInputListing::mix(result, clock_context());
        if (archive_unavailable) result = MonthInputListing::mix(result, 1);
        for (const auto &[day, month] : inputs->months) {
            uint64_t signature = month.signature;
            if (installed) {
                const auto *old = committed->committed_month(day);
                if (!old || !old->input_signature) return 0;
                signature = old->input_signature;
            }
            if (!signature) return 0;
            result = MonthInputListing::mix(result, uint32_t(day.epoch_days()));
            result = MonthInputListing::mix(result, MonthInputListing::mix(month.listed, signature));
        }
        return result ? result : 1;
    }

    bool capture_listing() {
        if (!inputs || !inputs->complete || !cacheable_listing) return false;
        for (auto day : days) inputs->months.try_emplace(MonthInputListing::first(day));
        // A whole input directory can disappear. Its published year, not
        // the new listing, tells us which month is missing.
        for (const auto &year : committed->available_years()) {
            for (unsigned m = 1; m <= 12; ++m) {
                if (!year.months[m - 1].input_group) continue;
                SleepDayId first;
                SleepDayId::from_epoch_days(calendar_days_from_civil(year.year, m, 1), first);
                inputs->months.try_emplace(first);
            }
        }

        bool metadata_changed = false;
        for (auto &[day, month] : inputs->months) {
            month.listed = MonthInputListing::mix(month.sum, month.count);
            const auto *old = committed->committed_month(day);
            if (old && old->present && (old->remote_end_ms == INT64_MIN ||
                old->metadata_listing != month.metadata_listing)) metadata_changed = true;
        }
        if (metadata_changed || !history_str_size || !history_str_modified ||
            (layout_issues && !layout_issues->days.empty()))
            return false;

        const auto candidate = listing_witness(true);
        if (!candidate) return false;
        for (const auto &year : committed->available_years())
            for (const auto &month : year.months)
                if (month.listing_witness == candidate) return true;
        return false;
    }

    void prepare_review() {
        if (!inputs || !inputs->complete) return;
        for (auto &[first, item] : inputs->months) {
            item.signature = MonthInputListing::mix(item.sum, MonthInputListing::mix(item.count, clock_context()));
            if (!item.signature) item.signature = 1;
            const auto *old = committed->committed_month(first);
            item.version = old ? old->version : 0;
            item.dirty = !old || old->input_signature != item.signature;
            if (old && old->input_group) {
                SleepDayId linked;
                SleepDayId::from_epoch_days(calendar_days_from_civil(
                    (old->input_group - 1) / 12, (old->input_group - 1) % 12 + 1, 1), linked);
                history.groups.link(first, linked);
            }
        }
        for (const auto &[first, item] : inputs->months)
            if (item.dirty) dirty_group(history.groups.group(first));
        for (const auto &[first, item] : inputs->months) {
            const auto *old = item.dirty ? committed->committed_month(first) : nullptr;
            if (!old || !old->input_group) continue;
            for (auto bits = old->present; bits; bits &= bits - 1) {
                SleepDayId day;
                SleepDayId::from_epoch_days(first.epoch_days() + __builtin_ctz(bits), day);
                days.push_back(day);
            }
        }
        std::sort(days.begin(), days.end(), [](auto a, auto b) { return b < a; });
        days.erase(std::unique(days.begin(), days.end()), days.end());
    }
    bool discovered = false;
    decltype(raw_edf_sessions) parked_windows;
    std::shared_ptr<const NightCatalogSummarySnapshot> parked_summary;
    bool parked_fresh = false, parked_offset_valid = false;
    int32_t parked_offset = 0;

    void finish_history_day(const NightCatalogRefreshStatus &status, bool deferred = false) {
        if (!sweep || target.directory_day.valid() || !indexed_days || !day_cursor || !history.usable) return;
        const auto day = days[day_cursor - 1];
        try {
            if (inputs && (status.files_skipped != day_skips || status.warnings != day_warnings)) {
                inputs->months[MonthInputListing::first(day)].resolved = false;
                history.deferred.set(day, false);
                history.done.set(day, false);
                return;
            }
            (deferred ? history.deferred : history.done).set(day, true);
            history.committed_windows = raw_edf_sessions.size();
        } catch (const std::bad_alloc &) {
            // Discovery can finish without a checkpoint; never skip an untracked day.
            history.usable = false;
        }
    }

    bool skip_history_scan(SleepDayId day) const {
        return history.done.contains(day) || (!summary_pass && history.deferred.contains(day));
    }
    bool summary_pass = false;
    size_t day_cursor = 0;
    SleepDayId current_day;
    std::vector<StrPosition, LargeAllocator<StrPosition>> str_directory;
    size_t str_directory_cursor = 0;
    size_t str_directory_end = 0;
    uint64_t history_str_size = 0;
    uint64_t history_str_modified = 0;
    uint32_t history_str_records = 0;
    uint32_t history_str_cursor = 0;
    bool history_str_header = false;
    ResmedDeviceModel history_str_model = ResmedDeviceModel::Unknown;
    uint8_t str_read_failures = 0;
    bool history_str_unavailable = false;
    std::shared_ptr<const NightCatalog> pending_night;
    std::shared_ptr<const NightCatalog> pending_saved_sources;
    bool pending_historical_only = false;
    NightCatalogBuilder index_builder;

    Phase phase = Phase::Idle;
    OperationTicket scan_ticket;
    SourceReadCursor source_read;
    std::shared_ptr<const StorageScanSnapshot> scan;

    size_t *edf_scan_indices = nullptr;
    size_t edf_scan_index_capacity = 0;
    size_t edf_scan_count = 0;
    size_t *metadata_scan_indices = nullptr;
    size_t metadata_scan_index_capacity = 0;
    size_t metadata_scan_count = 0;
    size_t *fallback_scan_indices = nullptr;
    size_t fallback_scan_index_capacity = 0;
    size_t fallback_scan_count = 0;

    std::shared_ptr<const NightCatalogSummarySnapshot> summary;
    std::shared_ptr<const ReportCalendarDays> indexed_days;
    std::shared_ptr<const NightCatalogSummarySnapshot> scoped_summary;
    bool fresh_summary = false;
    struct ArchivedDay {
        SleepDayId day;
    };
    std::vector<ArchivedDay, LargeAllocator<ArchivedDay>> archived_days;
    std::shared_ptr<SummaryArchive::Cursor> archive_cursor;
    std::shared_ptr<SummaryArchive::Cursor> record_cursor;
    std::shared_ptr<const LargeByteBuffer> verified_summary;
    bool archive_unavailable = false;
    const SummaryArchive *archive_owner = nullptr;
    std::shared_ptr<const StorageScanSnapshot> archive_listing;

    SummaryArchive::VisitResult visit_archive() {
        if (!archive_cursor) return SummaryArchive::VisitResult::Ready;
        auto result = archive_owner->visit_committed_days(*archive_cursor, this,
            [](void *context, const std::string &, int32_t epoch_day, uint64_t,
               uint32_t length, const std::array<uint8_t, 32> &digest) {
                auto &r = *static_cast<NightCatalogRefreshRuntime *>(context);
                SleepDayId day;
                if (!SleepDayId::from_epoch_days(epoch_day, day)) return;
                if (r.inputs) {
                    uint64_t word = length ? 0 : 1;
                    for (auto byte : digest) word = MonthInputListing::mix(word, byte);
                    r.inputs->add(day, 5, word);
                }
                // A durable damage marker is a listing input, not a readable record.
                if (!length) return;
                if (r.sweep && (!r.summary || r.known_day(day))) return;
                r.archived_days.push_back({day});
            }, target.sleep_day);
        if (result == SummaryArchive::VisitResult::Waiting) return result;
        if (archive_cursor->damaged) {
            // EDF, STR or a freshly fetched response may still supply this day.
            archive_unavailable = true;
            cacheable_listing = false;
            result = SummaryArchive::VisitResult::Ready;
        }
        if (result == SummaryArchive::VisitResult::Unavailable && !archive_cursor->revision) {
            // A card with no observed Summary can still certify its EDF/STR
            // listing. The first committed Summary adds its own day evidence.
            const auto &archive = archive_owner->status();
            // A blocked journal cannot contribute rows on this mount. Cache
            // the other inputs without treating an unknown day as absent.
            if (archive.error[0] && archive.failure == SummaryArchiveFailure::Archive)
                archive_unavailable = true;
            else if (archive.active || archive.error[0])
                cacheable_listing = false;
            result = SummaryArchive::VisitResult::Ready;
        }
        verified_summary = std::move(archive_cursor->record_bytes);
        archive_cursor.reset();
        return result;
    }
    std::vector<SleepDayId, LargeAllocator<SleepDayId>> saved_days;
    std::shared_ptr<const LargeByteBuffer> pending_session_summary;
    std::shared_ptr<const NightCatalogSummarySnapshot> recovered_summary;

    const ArchivedDay *archived_day(SleepDayId day) const {
        const auto it = std::lower_bound(archived_days.begin(), archived_days.end(), day,
            [](const ArchivedDay &entry, SleepDayId day) { return entry.day < day; });
        return it != archived_days.end() && it->day == day ? &*it : nullptr;
    }

    bool saved_day() const {
        return std::binary_search(saved_days.begin(), saved_days.end(), current_day);
    }

    const auto &day_summary() const {
        return scoped_summary ? scoped_summary : summary;
    }

    bool needs_raw_window(SleepDayId day) const {
        return (target.directory_day.valid() && target.directory_day == current_day) ||
               (summary && summary->contains(day, true)) ||
               (fresh_summary && (indexed_days ? indexed_days->contains(day)
                                               : previous_catalog && previous_catalog->find(day))) ||
               archived_day(day) || std::binary_search(saved_days.begin(), saved_days.end(), day);
    }

    bool uses_str_directory() const { return sweep && !target.directory_day.valid(); }

    bool defer_summary_day() const {
        if (archived_day(current_day) || saved_day() || (summary && summary->contains(current_day, true))) return true;

        const auto *old = fresh_summary && previous_catalog ? previous_catalog->find(current_day) : nullptr;
        return old && old->session_count && NightCatalogSummarySnapshot::expirable_summary_history(*old) &&
               !summary->contains(current_day);
    }

    bool known_day(SleepDayId day) const {
        if (indexed_days && indexed_days->contains(day)) return true;
        if (previous_catalog && previous_catalog->find(day)) return true;
        return summary && summary->contains(day);
    }

    std::shared_ptr<const NightCatalog> previous_catalog;
    std::shared_ptr<const NightCatalogLayoutIssues> layout_issues;
    NightCatalogStoreService previous_source_loader;
    std::shared_ptr<const NightCatalog> previous_sources;
    bool previous_sources_requested = false;
    NightCatalogRefreshTarget target;
    char datalog_root[AC_STORAGE_PATH_MAX] = {};
    char metadata_root[AC_STORAGE_PATH_MAX] = {};
    char fallback_root[AC_STORAGE_PATH_MAX] = {};

    EdfSessionBuffer edf_sessions;
    size_t edf_session_count = 0;
    ParsedEdfLayouts *parsed_edf_files = nullptr;
    size_t parsed_edf_file_capacity = 0;
    size_t parsed_edf_file_count = 0;
    std::vector<EdfReportSignalLayout,
                LargeAllocator<EdfReportSignalLayout>> edf_signal_layouts;
    ParsedSessionMetadata *session_metadata = nullptr;
    size_t session_metadata_capacity = 0;
    size_t session_metadata_count = 0;
    NightCatalogStrInput *str_records = nullptr;
    size_t str_record_capacity = 0;
    size_t str_record_count = 0;
    NightCatalogFallbackInput *fallback_records = nullptr;
    ParsedFallback *parsed_fallbacks = nullptr;
    size_t fallback_record_capacity = 0;
    size_t fallback_record_count = 0;
    SleepDayId empty_fallback_day;

    NightCatalogBuilder builder;
    std::vector<NightCatalogSummaryInput, LargeAllocator<NightCatalogSummaryInput>> night_summary;
    std::shared_ptr<const NightCatalog> building_catalog;
    NightCatalogEdfSessionInput *build_sessions = nullptr;
    NightCatalogSourceFileInput *build_files = nullptr;
    size_t build_file_capacity = 0;
    size_t build_file_count = 0;
    size_t build_cursor = 0;
    IncrementalSort sort;
    size_t day_begin = 0;
    size_t day_end = 0;
    int64_t day_start_ms = 0;
    int64_t day_end_ms = 0;
    SleepDayId preserve_day;

    uint8_t *read_buffer = nullptr;
    size_t read_buffer_bytes = 0;
    size_t scan_index = 0;
    size_t current_scan_entry = 0;
    char current_path[AC_STORAGE_PATH_MAX] = {};
    uint64_t current_size = 0;
    uint64_t current_modified = 0;

    bool str_file_found = false;
    bool str_header_read = false;
    ResmedDeviceModel str_model = ResmedDeviceModel::Unknown;
    uint64_t str_file_size = 0;
    uint64_t str_file_modified = 0;
    uint32_t str_next_record = 0;
    uint32_t str_chunk_records = 0;
    uint32_t str_chunk_index = 0;

    bool current_offset_valid = false;
    int32_t current_offset_minutes = 0;
};

NightCatalogRefreshService::~NightCatalogRefreshService() {
    cancel();
    delete runtime_;
}

void NightCatalogRefreshService::begin(StorageScanPort &scan_port,
                                       StorageReadPort &read_port) {
    if (!runtime_) runtime_ = new (std::nothrow) NightCatalogRefreshRuntime();
    scan_port_ = &scan_port;
    read_port_ = &read_port;
    if (runtime_) runtime_->previous_source_loader.begin(read_port);
}

bool NightCatalogRefreshService::active() const {
    if (!runtime_) return false;
    return runtime_->phase != NightCatalogRefreshRuntime::Phase::Idle &&
           runtime_->phase != NightCatalogRefreshRuntime::Phase::Ready &&
           runtime_->phase != NightCatalogRefreshRuntime::Phase::Error;
}

bool NightCatalogRefreshService::drain_io() {
    if (!active()) return false;
    if (runtime_->previous_source_loader.active())
        return runtime_->previous_source_loader.poll();
    if (runtime_->scan_ticket.valid() || runtime_->source_read.ticket.valid() ||
        runtime_->source_read.prepared.valid()) return poll();
    return false;
}

bool NightCatalogRefreshService::park_history() {
    if (!runtime_ || (!active() && !runtime_->discovered) || !runtime_->sweep || runtime_->target.directory_day.valid() ||
        !runtime_->indexed_days || !runtime_->history.usable) return false;
    auto &r = *runtime_;
    r.parked_history = std::move(r.history);
    r.raw_edf_sessions.resize(r.parked_history.committed_windows);
    r.parked_windows = std::move(r.raw_edf_sessions);
    r.parked_summary = r.summary;
    r.parked_fresh = r.fresh_summary;
    r.parked_offset_valid = r.current_offset_valid;
    r.parked_offset = r.current_offset_minutes;
    cancel();
    return true;
}

const NightCatalogMonthGroups *NightCatalogRefreshService::completed_month_groups() const {
    return runtime_ && runtime_->discovered ? &runtime_->history.groups : nullptr;
}

void NightCatalogRefreshService::release_discovery() {
    if (runtime_ && runtime_->discovered) reset_transient();
}

void NightCatalogRefreshService::resume_media(bool unchanged) {
    if (!runtime_) return;
    runtime_->replay_listing = unchanged && bool(runtime_->disk_listing);
    if (!unchanged) {
        runtime_->disk_listing.reset();
        runtime_->cacheable_listing = false;
    }
}

void NightCatalogRefreshService::forget_history() {
    if (!runtime_) return;
    runtime_->parked_history = {};
    runtime_->parked_summary.reset();
    decltype(runtime_->parked_windows){}.swap(runtime_->parked_windows);
}

void NightCatalogRefreshService::revisit_parked_month(SleepDayId day, NightCatalogStoreService &store) {
    if (!runtime_ || !day.valid() || !store.staging_parked()) return;
    auto &history = runtime_->parked_history;
    const auto key = history.groups.group(day);
    history.groups.visit_group(key, [&](unsigned year, unsigned month) {
        const auto mask = (uint32_t(1) << calendar_days_in_month(year, month)) - 1;
        for (auto *days : {&history.done, &history.deferred, &history.clock_days})
            days->set_month_days(year, month, mask, 0);
    });

    auto &windows = runtime_->parked_windows;
    windows.erase(std::remove_if(windows.begin(), windows.end(),
        [&](const auto &window) { return history.groups.group(window.sleep_day) == key; }), windows.end());
    history.committed_windows = windows.size();
    store.discard_parked_group(history.groups, key);
}

bool NightCatalogRefreshService::history_touches(SleepDayId first, SleepDayId last, bool parked) const {
    if (!runtime_ || !first.valid() || last < first) return false;
    const auto &h = parked ? runtime_->parked_history : runtime_->history;
    if (!h.usable || (!parked && runtime_->current_day.valid() &&
        !(runtime_->current_day < first) && !(last < runtime_->current_day))) return true;
    for (const auto *dates : {&h.done, &h.deferred, &h.clock_days}) {
        const auto day = dates->nearest(first.epoch_days(), true);
        if (day.valid() && !(last < day)) return true;
    }
    return false;
}

bool NightCatalogRefreshService::history_matches(
        const std::shared_ptr<const NightCatalogSummarySnapshot> &summary,
        bool fresh, bool offset_valid, int32_t offset_minutes, NightCatalogStoreService *parked_store) {
    if (!runtime_ || offset_valid != runtime_->parked_offset_valid ||
        (offset_valid && offset_minutes != runtime_->parked_offset)) return false;
    const auto &old = runtime_->parked_summary;
    if (runtime_->parked_fresh != (fresh && summary && !summary->rejected_records())) return false;
    if (old == summary) return true;

    const auto unchanged = [&](const auto &a, const auto &b) {
        bool ok = true;
        if (a) a->visit([&](const auto &row) {
            if (!ok || !history_touches(row.sleep_day, row.sleep_day, true)) return;
            bool found = false;
            if (b) b->visit_day(row.sleep_day, [&](const auto &other) { found |= other.identity == row.identity; });
            if (!found && parked_store) revisit_parked_month(row.sleep_day, *parked_store);
            else ok = found;
        });
        return ok;
    };
    return unchanged(old, summary) && unchanged(summary, old);
}

std::shared_ptr<const NightCatalog> NightCatalogRefreshService::take_snapshot() {
    if (active()) return {};

    std::shared_ptr<const NightCatalog> result;
    result.swap(published_);
    return result;
}

std::shared_ptr<const NightCatalog> NightCatalogRefreshService::pending_night() const {
    return runtime_ ? runtime_->pending_night : nullptr;
}

SleepDayId NightCatalogRefreshService::requested_scope_day() const {
    if (!runtime_ || !runtime_->indexed_days) return {};
    SleepDayId day;
    if (runtime_->phase == NightCatalogRefreshRuntime::Phase::NextNight && runtime_->day_cursor < runtime_->days.size()) {
        day = runtime_->days[runtime_->day_cursor];
        if (runtime_->skip_history_scan(day) || runtime_->verified(day)) return {};
    } else if (runtime_->phase == NightCatalogRefreshRuntime::Phase::WaitNight && runtime_->pending_night) {
        day = runtime_->pending_night->record(0)->sleep_day;
    } else return {};

    if (!runtime_->indexed_days->contains(day) ||
        (runtime_->layout_issues && runtime_->layout_issues->blocked(day)) ||
        (runtime_->previous_catalog && runtime_->previous_catalog->find(day))) return {};

    return day;
}

bool NightCatalogRefreshService::supply_month(std::shared_ptr<const NightCatalog> month) {
    const auto day = requested_scope_day();
    if (!day.valid()) return false;

    if (!month || !month->find(day)) {
        fail("night_catalog_refresh_base_changed", true);
        return false;
    }

    runtime_->previous_catalog = std::move(month);
    return true;
}

OperationAdmission NightCatalogRefreshService::stage_pending_night(
        NightCatalogStoreService &store, std::shared_ptr<const NightCatalog> empty_scope) const {
    if (!runtime_ || !runtime_->pending_night) return OperationAdmission::Rejected;
    if (requested_scope_day().valid()) return OperationAdmission::Busy;

    auto base = std::move(empty_scope);
    const auto day = runtime_->pending_night->record(0)->sleep_day;
    if (runtime_->indexed_days && runtime_->indexed_days->contains(day) && runtime_->previous_catalog) {
        base = NightCatalogBuilder::select_night(*runtime_->previous_catalog, day);
    }

    return store.request_stage(runtime_->pending_night, status_.generation, runtime_->pending_saved_sources,
                               std::move(base), runtime_->pending_historical_only);
}

bool NightCatalogRefreshService::accept_night() {
    if (!runtime_ || runtime_->phase != NightCatalogRefreshRuntime::Phase::WaitNight) {
        return false;
    }

    if (!runtime_->indexed_days && !runtime_->index_builder.append_index(*runtime_->pending_night)) {
        const auto status = runtime_->index_builder.status();
        fail(status.detail, status.retryable());
        return false;
    }

    if (runtime_->indexed_days && status_.sessions != UINT32_MAX) ++status_.sessions;
    runtime_->finish_history_day(status_);
    runtime_->pending_night.reset();
    runtime_->pending_saved_sources.reset();
    runtime_->phase = NightCatalogRefreshRuntime::Phase::NextNight;
    return true;
}

void NightCatalogRefreshService::reset_transient() {
    if (!runtime_) return;

    if (read_port_) runtime_->source_read.release(*read_port_);

    runtime_->scan_ticket = {};
    runtime_->clear_sources();
    runtime_->clear_summary();
}

bool NightCatalogRefreshService::poll_cancel() {
    if (!runtime_ ||
        runtime_->phase != NightCatalogRefreshRuntime::Phase::Cancelling) {
        return false;
    }

    bool progressed = false;
    if (runtime_->scan_ticket.valid()) {
        if (!scan_port_ ||
            !scan_port_->abandon(runtime_->scan_ticket)) {
            return false;
        }
        runtime_->scan_ticket = {};
        progressed = true;
    }
    if (runtime_->source_read.ticket.valid()) {
        if (!read_port_ || !runtime_->source_read.abandon(*read_port_)) {
            return progressed;
        }
    }

    reset_transient();
    runtime_->phase = published_ ? NightCatalogRefreshRuntime::Phase::Ready
                                 : NightCatalogRefreshRuntime::Phase::Idle;
    status_.state = published_ ? NightCatalogRefreshState::Ready
                               : NightCatalogRefreshState::Idle;
    status_.retryable = false;
    status_.current_path[0] = '\0';
    status_.error[0] = '\0';
    return true;
}

void NightCatalogRefreshService::fail(const char *error, bool retryable) {
    if (!runtime_) return;

    reset_transient();
    runtime_->phase = NightCatalogRefreshRuntime::Phase::Error;
    status_.state = NightCatalogRefreshState::Error;
    status_.retryable = retryable;
    status_.current_path[0] = '\0';
    copy_cstr(status_.error,
              sizeof(status_.error),
              error ? error : "night_catalog_refresh_failed");
}

namespace {
void include_night_directories(StorageScanRoot *roots, const NightCatalog &catalog,
                               SleepDayId day, const char *directory) {
    auto days = std::allocate_shared<StorageScanChildren>(LargeAllocator<StorageScanChildren>());
    if (directory) days->emplace_back(directory);

    size_t count = 0;
    const auto *night = catalog.find(day);
    const auto *files = night ? catalog.files(*night, count) : nullptr;
    for (size_t i = 0; files && i < count; ++i) {
        EdfInventoryEntry source;
        if (!edf_inventory_describe_path(catalog.path(files[i]), source) || !source.sleep_day[0]) continue;

        auto pos = std::lower_bound(days->begin(), days->end(), source.sleep_day);
        if (pos == days->end() || *pos != source.sleep_day) days->emplace(pos, source.sleep_day);
    }

    roots[DATALOG_SCAN_ROOT] = {"/DATALOG", true, days};
    roots[SESSION_METADATA_SCAN_ROOT] = {EDF_SESSION_METADATA_ROOT, true, std::move(days)};
}
}

OperationAdmission NightCatalogRefreshService::request_refresh(
    std::shared_ptr<const NightCatalogSummarySnapshot> summary,
    bool current_offset_valid,
    int32_t current_offset_minutes,
    uint32_t generation,
    std::shared_ptr<const NightCatalog> previous_catalog,
    const NightCatalogRefreshTarget &target,
    std::shared_ptr<const NightCatalogLayoutIssues> layout_issues,
    const SummaryArchive *archive,
    bool discover_saved_summary,
    std::shared_ptr<const ReportCalendarDays> indexed_days,
    bool fresh_summary, bool resume_history,
    std::shared_ptr<const LargeByteBuffer> queued_session_summary,
    const NightCatalogPageStorage *committed) {
    if (!runtime_ || !scan_port_ || !read_port_ || active()) {
        return OperationAdmission::Busy;
    }
    if (generation == 0) return OperationAdmission::Rejected;
    if (indexed_days && (target.valid() || previous_catalog)) return OperationAdmission::Rejected;

    if (target.valid()) {
        if (layout_issues && layout_issues->blocked(target.sleep_day)) {
            return OperationAdmission::Rejected;
        }

        if (!previous_catalog || strlen(target.datalog_sleep_day) != 8) {
            return OperationAdmission::Rejected;
        }
        for (size_t i = 0; i < 8; ++i) {
            if (target.datalog_sleep_day[i] < '0' ||
                target.datalog_sleep_day[i] > '9') {
                return OperationAdmission::Rejected;
            }
        }
    }

    reset_transient();
    runtime_->summary = target.valid() ? nullptr : std::move(summary);
    runtime_->indexed_days = std::move(indexed_days);
    runtime_->fresh_summary = fresh_summary && runtime_->summary && !runtime_->summary->rejected_records();
    runtime_->previous_catalog = std::move(previous_catalog);
    runtime_->layout_issues = std::move(layout_issues);
    runtime_->target = target;
    runtime_->sweep = !target.valid();
    runtime_->current_offset_valid = current_offset_valid;
    runtime_->current_offset_minutes = current_offset_minutes;
    runtime_->committed = committed;
    if (committed && runtime_->indexed_days && runtime_->sweep && !target.directory_day.valid()) {
        try {
            runtime_->inputs = std::allocate_shared<MonthInputListing>(LargeAllocator<MonthInputListing>());
            runtime_->inputs->indexed = runtime_->indexed_days;
            for (const auto &year : committed->available_years()) {
                for (unsigned m = 1; m <= 12; ++m) {
                    const auto &ref = year.months[m - 1];
                    const auto inspect = ref.remote_end_ms == INT64_MIN ? ref.present : ref.local_days | ref.ready_days;
                    runtime_->inputs->inspect_metadata.set_month_days(year.year, m, inspect, inspect);
                }
            }
        } catch (const std::bad_alloc &) {
            fail("night_catalog_month_inputs_alloc_failed", true);
            return OperationAdmission::Rejected;
        }
    }

    if (target.directory_day.valid()) {
        if (!runtime_->indexed_days || !runtime_->sweep) return OperationAdmission::Rejected;
        try {
            runtime_->days.push_back(target.directory_day);
        } catch (const std::bad_alloc &) {
            fail("night_catalog_source_alloc_failed", true);
            return OperationAdmission::Rejected;
        }
        runtime_->phase = NightCatalogRefreshRuntime::Phase::NextNight;
        status_ = {};
        status_.generation = generation;
        status_.state = NightCatalogRefreshState::Scanning;
        return OperationAdmission::Accepted;
    }

    const auto *prior = target.valid() ? runtime_->previous_catalog->find(target.sleep_day) : nullptr;
    if (archive && ((runtime_->sweep && (runtime_->summary || runtime_->inputs)) ||
                    (target.valid() && (!prior || !prior->session_count)))) {
        if (target.valid()) {
            runtime_->pending_session_summary = queued_session_summary
                ? std::move(queued_session_summary) : archive->pending_session_payload();
        }
        try {
            runtime_->archive_cursor = std::allocate_shared<SummaryArchive::Cursor>(
                LargeAllocator<SummaryArchive::Cursor>());
            runtime_->archive_owner = archive;
        } catch (const std::bad_alloc &) {
            fail("night_catalog_summary_alloc_failed", true);
            return OperationAdmission::Rejected;
        }
    }

    if (target.valid()) {
        const auto *night = runtime_->previous_catalog->find(target.sleep_day);
        if (night && (night->source_flags & NIGHT_CATALOG_SOURCE_SUMMARY_FALLBACK)) {
            const auto selected = NightCatalogBuilder::select_night(
                *runtime_->previous_catalog, target.sleep_day);
            runtime_->summary = selected
                ? NightCatalogSummarySnapshot::from_catalog(*selected) : nullptr;
            if (!runtime_->summary) {
                reset_transient();
                return OperationAdmission::Rejected;
            }
        }
    }

    StorageScanRoot roots[5] = {};
    size_t root_count = 0;
    if (target.valid()) {
        const int datalog_length = snprintf(
            runtime_->datalog_root,
            sizeof(runtime_->datalog_root),
            "/DATALOG/%s",
            target.datalog_sleep_day);
        const int metadata_length = snprintf(
            runtime_->metadata_root,
            sizeof(runtime_->metadata_root),
            "%s/%s",
            EDF_SESSION_METADATA_ROOT,
            target.datalog_sleep_day);
        if (datalog_length <= 0 ||
            static_cast<size_t>(datalog_length) >=
                sizeof(runtime_->datalog_root) ||
            metadata_length <= 0 ||
            static_cast<size_t>(metadata_length) >=
                sizeof(runtime_->metadata_root)) {
            reset_transient();
            return OperationAdmission::Rejected;
        }

        roots[root_count++] = {
            target.all_datalog_days ? "/DATALOG" : runtime_->datalog_root, true};
        roots[root_count++] = {
            target.all_datalog_days ? EDF_SESSION_METADATA_ROOT : runtime_->metadata_root, true};
        if (target.all_datalog_days) {
            try {
                include_night_directories(roots, *runtime_->previous_catalog, target.sleep_day, nullptr);
            } catch (const std::bad_alloc &) {
                reset_transient();
                return OperationAdmission::Rejected;
            }
        }
        roots[root_count++] = {"/STR.edf", false};

        // A source-change hint may refer to the first historical import.
        if (!report_fallback_artifact_path(target.sleep_day,
                                           runtime_->fallback_root,
                                           sizeof(runtime_->fallback_root))) {
            reset_transient();
            return OperationAdmission::Rejected;
        }
        roots[root_count++] = {runtime_->fallback_root, false};
    } else {
        roots[root_count++] = {"/DATALOG", bool(runtime_->inputs)};
        roots[root_count++] = {EDF_SESSION_METADATA_ROOT, bool(runtime_->inputs)};
        roots[root_count++] = {"/STR.edf", false};
        roots[root_count++] = {REPORT_FALLBACK_ARTIFACT_ROOT, false};
        if (discover_saved_summary || runtime_->inputs) roots[root_count++] = {REPORT_SIGNAL_STORE_ROOT, true};
    }

    StorageScanCommand command;
    command.roots = roots;
    command.root_count = root_count;
    command.generation = generation;
    command.include_directories = runtime_->sweep;
    command.visitor = runtime_->inputs;
    if (runtime_->inputs) {
        command.filter = [](size_t depth, const char *name, bool directory) {
            using Visit = StorageScanCommand::Visit;
            const auto digits = strspn(name, "0123456789");
            if (directory && digits && !name[digits]) {
                if (depth == 1 && digits == 8) return Visit::CollectAndDescend;
                if ((depth == 1 && digits == 4) || ((depth == 2 || depth == 3) && digits == 2)) return Visit::Descend;
            }
            if (depth == 4 && !directory && (!strcasecmp(name, "sources.bin") || !strcasecmp(name, "night.meta")))
                return Visit::Collect;
            return depth <= 2 || (depth == 3 && directory) ? Visit::Collect : Visit::Skip;
        };
    } else if (runtime_->sweep && discover_saved_summary) {
        // Only the nights root is recursive. Stop at YYYY/MM/DD, before
        // generations, metadata and signal tiles. Other roots stay shallow.
        command.filter = [](size_t depth, const char *name, bool directory) {
            using Visit = StorageScanCommand::Visit;
            if (directory && depth <= 2 && strlen(name) == (depth == 1 ? 4u : 2u) &&
                strspn(name, "0123456789") == strlen(name)) return Visit::Descend;
            return depth == 1 || (depth == 3 && directory) ? Visit::Collect : Visit::Skip;
        };
    }

    if (runtime_->sweep && !runtime_->indexed_days && !runtime_->index_builder.begin_index()) {
        const auto status = runtime_->index_builder.status();
        status_.generation = generation;
        fail(status.detail, status.retryable());
        return OperationAdmission::Rejected;
    }

    runtime_->cacheable_listing = bool(runtime_->inputs);
    const bool replay = runtime_->inputs && runtime_->replay_listing && runtime_->disk_listing;
    if (!replay) {
        const auto submission = scan_port_->request_scan(command);
        if (!submission.accepted()) {
            reset_transient();
            return submission.admission;
        }
        runtime_->scan_ticket = submission.ticket;
        if (runtime_->inputs) {
            runtime_->replay_listing = false;
            runtime_->disk_listing.reset();
        }
    }

    if (resume_history) {
        runtime_->history = std::move(runtime_->parked_history);
        runtime_->raw_edf_sessions = std::move(runtime_->parked_windows);
        forget_history();
    }
    runtime_->phase = runtime_->sweep
        ? NightCatalogRefreshRuntime::Phase::WaitDiscovery
        : NightCatalogRefreshRuntime::Phase::WaitScan;
    status_ = {};
    status_.state = NightCatalogRefreshState::Scanning;
    status_.generation = generation;
    return OperationAdmission::Accepted;
}

namespace {

bool retain_unobserved_summary(const NightCatalogRefreshRuntime &runtime,
                               const NightCatalogRecord &night) {
    if (!runtime.sweep || !NightCatalogSummarySnapshot::expirable_summary_history(night)) return false;
    return !runtime.summary || (!runtime.fresh_summary && !runtime.summary->contains(night.sleep_day));
}

bool discover_days(NightCatalogRefreshRuntime &runtime,
                   const StorageScanSnapshot *scan) {
    StorageScanEntryView entry;
    try {
        runtime.days.reserve((scan ? scan->size() : 0) +
            (runtime.summary ? runtime.summary->size() : 0) +
            (runtime.previous_catalog ? runtime.previous_catalog->size() : 0));

        if (runtime.inputs) {
            const auto &disk = scan ? *runtime.inputs : *runtime.disk_listing;
            runtime.history_str_size = disk.str_size;
            runtime.history_str_modified = disk.str_modified;
            if (!scan) for (const auto &[day, source] : disk.months) {
                if (!source.fat_count && !source.metadata_days) continue;
                auto &month = runtime.inputs->months[day];
                month.sum += source.fat_sum;
                month.count += source.fat_count;
                month.metadata_days = source.metadata_days;
                month.metadata_listing = source.metadata_listing;
            }
            for (auto day = disk.disk_days.nearest(INT32_MAX, false); day.valid();
                 day = disk.disk_days.nearest(day.epoch_days() - 1, false)) runtime.days.push_back(day);
            for (auto day = disk.disk_saved.nearest(INT32_MAX, false); day.valid();
                 day = disk.disk_saved.nearest(day.epoch_days() - 1, false)) {
                if (runtime.known_day(day) || runtime.archived_day(day)) continue;
                const auto first = MonthInputListing::first(day);
                const auto *month = runtime.committed->committed_month(first);
                if (month && (month->removed & (uint32_t(1) << (day.epoch_days() - first.epoch_days())))) continue;
                runtime.saved_days.push_back(day);
                runtime.days.push_back(day);
            }
        }
        for (size_t i = 0; scan && i < scan->size(); ++i) {
            if (!scan->entry(i, entry)) continue;

            const char *day_text = nullptr;
            if (entry.root_index == SAVED_NIGHTS_ROOT && entry.directory) {
                const auto day = saved_directory_day(entry);
                if (!day.valid()) continue;
                if (!runtime.known_day(day) && !runtime.archived_day(day)) {
                    runtime.saved_days.push_back(day);
                    runtime.days.push_back(day);
                }
            } else if (entry.root_index == STR_SCAN_ROOT && !entry.directory) {
                runtime.history_str_size = entry.size;
                runtime.history_str_modified = entry.modified;
            } else if (entry.directory && entry.root_index <= SESSION_METADATA_SCAN_ROOT) {
                const char *name = strrchr(entry.path, '/');
                if (name && strlen(name + 1) == 8) day_text = name + 1;
            } else if (entry.root_index == FALLBACK_SCAN_ROOT &&
                       !entry.directory && path_is_fallback_artifact(entry.path)) {
                day_text = entry.path + strlen(REPORT_FALLBACK_ARTIFACT_ROOT) + 1;
            }

            if (day_text) {
                char text[9] = {};
                memcpy(text, day_text, 8);
                SleepDayId day;
                if (SleepDayId::from_yyyymmdd(text, day)) {
                    runtime.days.push_back(day);
                }
            }
        }

        std::sort(runtime.saved_days.begin(), runtime.saved_days.end());
        if (runtime.summary) runtime.summary->visit([&](const auto &row) {
            runtime.days.push_back(row.sleep_day);
            if (runtime.inputs)
                runtime.inputs->add(row.sleep_day, 6, MonthInputListing::mix(row.identity,
                    (uint64_t(uint32_t(row.timezone_offset_minutes)) << 3) |
                    (row.timezone_offset_valid << 2) | (row.time_conflict << 1) | row.expired));
        });
        for (const auto &record : runtime.archived_days) runtime.days.push_back(record.day);

        // Only a fresh Summary can expire an indexed night absent from discovery.
        // With no new source to reconcile, the committed month remains authoritative.
        if (runtime.indexed_days && runtime.fresh_summary) {
            for (auto day = runtime.indexed_days->nearest(INT32_MAX, false); day.valid();
                 day = runtime.indexed_days->nearest(day.epoch_days() - 1, false)) {
                runtime.days.push_back(day);
            }
        }

        for (size_t i = 0; runtime.previous_catalog &&
                           i < runtime.previous_catalog->size(); ++i) {
            const auto &night = *runtime.previous_catalog->record(i);
            if ((night.source_flags & NIGHT_CATALOG_SOURCE_SPOOL_FALLBACK) ||
                NightCatalogSummarySnapshot::expirable_summary_history(night)) {
                runtime.days.push_back(night.sleep_day);
            }
        }
    } catch (const std::bad_alloc &) {
        return false;
    }

    return true;
}

bool load_previous_sources(NightCatalogRefreshRuntime &, SleepDayId, uint32_t, const char *&);

bool request_night_scan(NightCatalogRefreshRuntime &runtime,
                        StorageScanPort &port,
                        uint32_t generation,
                        const char *&error) {
    if (!runtime.current_day.valid()) {
        runtime.clear_sources();
        runtime.current_day = runtime.days[runtime.day_cursor];

        char day[9] = {};
        runtime.current_day.format_yyyymmdd(day, sizeof(day));
        snprintf(runtime.datalog_root, sizeof(runtime.datalog_root), "/DATALOG/%s", day);
        snprintf(runtime.metadata_root, sizeof(runtime.metadata_root), "%s/%s",
                 EDF_SESSION_METADATA_ROOT, day);

        if (!report_fallback_artifact_path(runtime.current_day, runtime.fallback_root,
                                           sizeof(runtime.fallback_root))) {
            error = "night_catalog_day_path_invalid";
            return true;
        }
    }

    StorageScanRoot roots[] = {
        {runtime.datalog_root, true}, {runtime.metadata_root, true},
        {"/STR.edf", false}, {runtime.fallback_root, false},
    };
    const auto *prior = runtime.target.directory_day.valid() && runtime.previous_catalog
        ? runtime.previous_catalog->find(runtime.current_day) : nullptr;
    if (prior && (prior->source_flags & NIGHT_CATALOG_SOURCE_EDF)) {
        if (prior->sources_external && !load_previous_sources(runtime, runtime.current_day, generation, error))
            return error != nullptr;

        const auto &sources = prior->sources_external ? runtime.previous_sources : runtime.previous_catalog;
        try {
            include_night_directories(roots, *sources, runtime.current_day, runtime.datalog_root + sizeof("/DATALOG/") - 1);
        } catch (const std::bad_alloc &) {
            error = "night_catalog_source_alloc_failed";
            return true;
        }
    }

    StorageScanCommand command;
    command.roots = roots;
    command.root_count = sizeof(roots) / sizeof(roots[0]);
    command.generation = generation;

    const auto submitted = port.request_scan(command);
    if (submitted.admission == OperationAdmission::Busy) return false;
    if (!submitted.accepted()) {
        error = "night_catalog_scan_rejected";
        return true;
    }

    runtime.scan_ticket = submitted.ticket;
    runtime.phase = NightCatalogRefreshRuntime::Phase::WaitScan;
    ++runtime.day_cursor;
    return true;
}

bool prepare_scan_sources(NightCatalogRefreshRuntime &runtime,
                          NightCatalogRefreshStatus &status) {
    size_t report_file_count = 0;
    size_t metadata_file_count = 0;
    size_t fallback_file_count = 0;
    size_t read_bytes = runtime.uses_str_directory() ? EDF_HEADER_READ_MAX : SOURCE_READ_BUFFER_BYTES;
    LargeScratchArray<uint8_t> scan_entry_kinds;
    if (!scan_entry_kinds.allocate(runtime.scan->size())) {
        return false;
    }

    StorageScanEntryView entry;
    for (size_t i = 0; i < runtime.scan->size(); ++i) {
        scan_entry_kinds.data()[i] =
            static_cast<uint8_t>(ScanSourceKind::None);
        if (!runtime.scan->entry(i, entry) || entry.directory) continue;

        if (entry.root_index == DATALOG_SCAN_ROOT &&
            path_is_report_edf(entry.path)) {
            scan_entry_kinds.data()[i] =
                static_cast<uint8_t>(ScanSourceKind::Edf);
            ++report_file_count;
        } else if (entry.root_index == SESSION_METADATA_SCAN_ROOT &&
                   path_is_session_metadata(entry.path)) {
            scan_entry_kinds.data()[i] =
                static_cast<uint8_t>(ScanSourceKind::SessionMetadata);
            ++metadata_file_count;
            if (entry.size <= SOURCE_READ_BUFFER_BYTES) {
                read_bytes = std::max(read_bytes, static_cast<size_t>(entry.size));
            }
        } else if (entry.root_index == STR_SCAN_ROOT &&
                   strcmp(entry.path, "/STR.edf") == 0) {
            scan_entry_kinds.data()[i] =
                static_cast<uint8_t>(ScanSourceKind::Str);
            runtime.str_file_found = true;
            runtime.str_file_size = entry.size;
            runtime.str_file_modified = entry.modified;
        } else if (entry.root_index == FALLBACK_SCAN_ROOT &&
                   path_is_fallback_artifact(entry.path)) {
            scan_entry_kinds.data()[i] =
                static_cast<uint8_t>(ScanSourceKind::Fallback);
            ++fallback_file_count;
            read_bytes = std::max(read_bytes, static_cast<size_t>(std::min<uint64_t>(
                entry.size, ReportFallbackArtifactCodec::MaxMetadataBytes)));
        }
    }

    runtime.edf_scan_index_capacity = report_file_count;
    runtime.edf_scan_indices = allocate_large_array<size_t>(
        runtime.edf_scan_index_capacity);
    runtime.metadata_scan_index_capacity = metadata_file_count;
    runtime.metadata_scan_indices = allocate_large_array<size_t>(
        runtime.metadata_scan_index_capacity);
    runtime.fallback_scan_index_capacity = fallback_file_count;
    runtime.fallback_scan_indices = allocate_large_array<size_t>(
        runtime.fallback_scan_index_capacity);
    if ((report_file_count > 0 && !runtime.edf_scan_indices) ||
        (metadata_file_count > 0 && !runtime.metadata_scan_indices) ||
        (fallback_file_count > 0 && !runtime.fallback_scan_indices)) {
        return false;
    }

    for (size_t i = 0; i < runtime.scan->size(); ++i) {
        switch (static_cast<ScanSourceKind>(scan_entry_kinds.data()[i])) {
            case ScanSourceKind::Edf:
                runtime.edf_scan_indices[runtime.edf_scan_count++] = i;
                break;
            case ScanSourceKind::SessionMetadata:
                runtime.metadata_scan_indices[
                    runtime.metadata_scan_count++] = i;
                break;
            case ScanSourceKind::Fallback:
                runtime.fallback_scan_indices[
                    runtime.fallback_scan_count++] = i;
                break;
            case ScanSourceKind::None:
            case ScanSourceKind::Str:
                break;
        }
    }

    runtime.parsed_edf_files =
        allocate_large_array<ParsedEdfLayouts>(report_file_count);
    runtime.parsed_edf_file_capacity = report_file_count;

    runtime.session_metadata_capacity = metadata_file_count;
    runtime.session_metadata =
        allocate_large_array<ParsedSessionMetadata>(metadata_file_count);

    runtime.fallback_record_capacity = fallback_file_count;
    runtime.fallback_records =
        allocate_large_array<NightCatalogFallbackInput>(fallback_file_count);
    runtime.parsed_fallbacks =
        allocate_large_array<ParsedFallback>(fallback_file_count);

    if (report_file_count > 0 && !runtime.parsed_edf_files) {
        return false;
    }
    if (metadata_file_count > 0 && !runtime.session_metadata) return false;
    if (fallback_file_count > 0 &&
        (!runtime.fallback_records || !runtime.parsed_fallbacks)) {
        return false;
    }

    if (!runtime.read_buffer) {
        runtime.read_buffer = static_cast<uint8_t *>(
            Memory::alloc_large(read_bytes, false));
        if (!runtime.read_buffer) return false;
        runtime.read_buffer_bytes = read_bytes;
    }

    status.files_seen += static_cast<uint32_t>(std::min(
        report_file_count + metadata_file_count + fallback_file_count,
        static_cast<size_t>(UINT32_MAX - status.files_seen)));
    return true;
}

bool submit_next_edf(NightCatalogRefreshRuntime &runtime,
                     StorageReadPort &read_port,
                     NightCatalogRefreshStatus &status) {
    StorageScanEntryView entry;
    while (runtime.scan_index < runtime.edf_scan_count) {
        const size_t index = runtime.edf_scan_indices[runtime.scan_index];
        if (!runtime.scan->entry(index, entry)) {
            ++runtime.scan_index;
            continue;
        }
        if (entry.size < AC_EDF_HEADER_SIGNAL_HEADER_OFFSET ||
            entry.size > SIZE_MAX ||
            strlen(entry.path) >= AC_EDF_REPORT_PATH_MAX ||
            strlen(entry.path) >= sizeof(runtime.current_path)) {
            ++status.files_skipped;
            ++runtime.scan_index;
            continue;
        }

        const size_t read_length = static_cast<size_t>(std::min<uint64_t>(
            entry.size, EDF_HEADER_READ_MAX));
        StorageReadCommand command;
        command.path = entry.path;
        command.length = read_length;
        command.lane = StorageReadLane::Report;
        command.generation = status.generation;

        const OperationSubmission submission = read_port.request_read(command);
        if (submission.admission == OperationAdmission::Busy) return false;
        if (!submission.accepted()) {
            ++status.files_skipped;
            ++runtime.scan_index;
            continue;
        }

        runtime.source_read.begin(submission.ticket);
        runtime.current_scan_entry = index;
        copy_cstr(runtime.current_path,
                  sizeof(runtime.current_path),
                  entry.path);
        runtime.current_size = entry.size;
        runtime.current_modified = entry.modified;
        copy_cstr(status.current_path,
                  sizeof(status.current_path),
                  entry.path);
        runtime.phase = NightCatalogRefreshRuntime::Phase::WaitEdf;
        return true;
    }

    runtime.edf_session_count = runtime.edf_sessions.size();
    normalize_edf_report_sessions(runtime.edf_sessions.data(),
                                  runtime.edf_session_count);
    runtime.edf_sessions.resize(runtime.edf_session_count);
    status.sessions = static_cast<uint32_t>(std::min(
        runtime.edf_session_count,
        static_cast<size_t>(UINT32_MAX)));
    runtime.scan_index = 0;
    runtime.phase = NightCatalogRefreshRuntime::Phase::SelectMetadata;
    status.state = NightCatalogRefreshState::ReadingMetadata;
    status.current_path[0] = '\0';
    return true;
}

void set_warning(NightCatalogRefreshStatus &status, const char *warning) {
    ++status.warnings;
    if (!status.warning[0]) {
        copy_cstr(status.warning, sizeof(status.warning), warning);
    }
}

void skip_current_edf(NightCatalogRefreshRuntime &runtime,
                      NightCatalogRefreshStatus &status,
                      const char *warning) {
    ++status.files_skipped;
    ++runtime.scan_index;
    runtime.phase = NightCatalogRefreshRuntime::Phase::SelectEdf;
    runtime.current_path[0] = '\0';
    runtime.current_size = 0;
    runtime.current_modified = 0;
    status.current_path[0] = '\0';
    set_warning(status, warning);
}

bool finish_edf_read(NightCatalogRefreshRuntime &runtime,
                     StorageReadPort &read_port,
                     NightCatalogRefreshStatus &status,
                     const char *&error) {
    const SourceReadState read_state = runtime.source_read.poll(
        read_port, runtime.read_buffer, runtime.read_buffer_bytes);
    if (read_state == SourceReadState::Waiting) return false;
    if (read_state == SourceReadState::CompletionFailed) {
        skip_current_edf(runtime,
                         status,
                         "night_catalog_edf_read_failed");
        return true;
    }
    if (read_state == SourceReadState::CopyFailed) {
        skip_current_edf(runtime,
                         status,
                         "night_catalog_edf_read_short");
        return true;
    }

    EdfReportFileDescriptor file;
    const EdfReportFileStatus file_status = edf_report_describe_file(
        runtime.current_path,
        runtime.read_buffer,
        runtime.source_read.bytes,
        runtime.current_size,
        static_cast<time_t>(runtime.current_modified),
        0,
        file);
    size_t signal_layout_count = 0;
    EdfReportSignalLayout layouts[AC_EDF_REPORT_FILE_SIGNAL_MAX];
    const bool layouts_ready = file_status == EdfReportFileStatus::Ok &&
        runtime.parsed_edf_file_count < runtime.parsed_edf_file_capacity &&
        edf_report_file_signal_layouts(
            file, layouts, AC_EDF_REPORT_FILE_SIGNAL_MAX,
            signal_layout_count) &&
        signal_layout_count <= UINT16_MAX;

    bool accepted = false;
    const size_t layout_offset = runtime.edf_signal_layouts.size();
    try {
        if (layouts_ready && add_exact_session_file(runtime.edf_sessions, file)) {
            if (signal_layout_count > UINT32_MAX - layout_offset) {
                error = "night_catalog_source_count_overflow";
                return true;
            }
            runtime.edf_signal_layouts.insert(runtime.edf_signal_layouts.end(),
                                              layouts, layouts + signal_layout_count);
            accepted = true;
        }
    } catch (const std::bad_alloc &) {
        error = "night_catalog_edf_alloc_failed";
        return true;
    }

    if (accepted) {
        if (file.inventory.kind == EdfInventoryFileKind::Brp ||
            file.inventory.kind == EdfInventoryFileKind::Pld ||
            file.inventory.kind == EdfInventoryFileKind::Sa2) {
            if (file.file_size == file.header_size) {
                ++status.empty_numeric_files;
            } else {
                ++status.recorded_numeric_files;
            }
        }

        ParsedEdfLayouts &parsed =
            runtime.parsed_edf_files[runtime.parsed_edf_file_count++];
        copy_cstr(parsed.path, sizeof(parsed.path), file.path);
        parsed.layout_offset = static_cast<uint32_t>(layout_offset);
        parsed.layout_count = static_cast<uint16_t>(signal_layout_count);
        ++status.files_indexed;
    } else {
        ++status.files_skipped;
        set_warning(status, "night_catalog_edf_invalid");
    }

    ++runtime.scan_index;
    runtime.phase = NightCatalogRefreshRuntime::Phase::SelectEdf;
    status.current_path[0] = '\0';
    return true;
}

void skip_current_metadata(NightCatalogRefreshRuntime &runtime,
                           NightCatalogRefreshStatus &status,
                           const char *warning) {
    ++status.files_skipped;
    ++runtime.scan_index;
    runtime.phase = NightCatalogRefreshRuntime::Phase::SelectMetadata;
    runtime.current_path[0] = '\0';
    runtime.current_size = 0;
    runtime.current_modified = 0;
    status.current_path[0] = '\0';
    set_warning(status, warning);
}

bool submit_next_metadata(NightCatalogRefreshRuntime &runtime,
                          StorageReadPort &read_port,
                          NightCatalogRefreshStatus &status) {
    StorageScanEntryView entry;
    while (runtime.scan_index < runtime.metadata_scan_count) {
        const size_t index =
            runtime.metadata_scan_indices[runtime.scan_index];
        if (!runtime.scan->entry(index, entry)) {
            ++runtime.scan_index;
            continue;
        }
        if (entry.size < 16 || entry.size > SOURCE_READ_BUFFER_BYTES ||
            strlen(entry.path) >= sizeof(runtime.current_path)) {
            skip_current_metadata(runtime,
                                  status,
                                  "night_catalog_metadata_size_invalid");
            continue;
        }

        StorageReadCommand command;
        command.path = entry.path;
        command.length = static_cast<size_t>(entry.size);
        command.lane = StorageReadLane::Report;
        command.generation = status.generation;

        const OperationSubmission submission =
            read_port.request_read(command);
        if (submission.admission == OperationAdmission::Busy) return false;
        if (!submission.accepted()) {
            skip_current_metadata(runtime,
                                  status,
                                  "night_catalog_metadata_read_rejected");
            continue;
        }

        runtime.source_read.begin(submission.ticket);
        runtime.current_scan_entry = index;
        copy_cstr(runtime.current_path,
                  sizeof(runtime.current_path),
                  entry.path);
        runtime.current_size = entry.size;
        runtime.current_modified = entry.modified;
        copy_cstr(status.current_path,
                  sizeof(status.current_path),
                  entry.path);
        runtime.phase = NightCatalogRefreshRuntime::Phase::WaitMetadata;
        return true;
    }

    runtime.scan_index = 0;
    runtime.phase = NightCatalogRefreshRuntime::Phase::SelectFallback;
    status.state = NightCatalogRefreshState::ReadingFallback;
    status.current_path[0] = '\0';
    return true;
}

bool finish_metadata_read(NightCatalogRefreshRuntime &runtime,
                          StorageReadPort &read_port,
                          NightCatalogRefreshStatus &status,
                          const char *&error) {
    const SourceReadState read_state = runtime.source_read.poll(
        read_port,
        runtime.read_buffer,
        runtime.read_buffer_bytes,
        static_cast<size_t>(runtime.current_size));
    if (read_state == SourceReadState::Waiting) return false;
    if (read_state == SourceReadState::CompletionFailed) {
        skip_current_metadata(runtime,
                              status,
                              "night_catalog_metadata_read_failed");
        return true;
    }
    if (read_state == SourceReadState::CopyFailed ||
        runtime.session_metadata_count >=
            runtime.session_metadata_capacity) {
        skip_current_metadata(runtime,
                              status,
                              "night_catalog_metadata_read_short");
        return true;
    }

    ParsedSessionMetadata &parsed =
        runtime.session_metadata[runtime.session_metadata_count];
    if (!parse_session_metadata_path(runtime.current_path,
                                     parsed.datalog_sleep_day,
                                     parsed.datalog_sleep_day_text,
                                     parsed.session_stamp)) {
        parsed = {};
        skip_current_metadata(runtime,
                              status,
                              "night_catalog_metadata_path_invalid");
        return true;
    }

    EdfSessionMetadataFileInfo info;
    parsed.identity = EdfSessionMetadataCodec::identity(runtime.read_buffer,
                                                        runtime.source_read.bytes);
    if (parsed.identity == 0 ||
        !EdfSessionMetadataCodec::inspect(runtime.read_buffer,
                                          runtime.source_read.bytes,
                                          info)) {
        parsed = {};
        skip_current_metadata(runtime,
                              status,
                              "night_catalog_metadata_invalid");
        return true;
    }

    if (EdfSessionMetadataCodec::decode(runtime.read_buffer,
                                        runtime.source_read.bytes,
                                        parsed.metadata)) {
        if (!edf_session_metadata_path_matches(runtime.current_path,
                                               parsed.metadata)) {
            parsed = {};
            skip_current_metadata(runtime,
                                  status,
                                  "night_catalog_metadata_path_mismatch");
            return true;
        }
        parsed.decoded = true;
        const auto &metadata = parsed.metadata;
        if (runtime.target.directory_day.valid() && runtime.current_day == runtime.target.directory_day &&
            metadata.canonical_sleep_day == runtime.current_day && metadata.raw_sleep_day != runtime.current_day &&
            std::find(runtime.days.begin(), runtime.days.end(), metadata.raw_sleep_day) == runtime.days.end()) {
            try {
                runtime.days.push_back(metadata.raw_sleep_day);
            } catch (const std::bad_alloc &) {
                error = "night_catalog_raw_clock_alloc_failed";
                return true;
            }
        }
    } else if (info.version <= EdfSessionMetadataCodec::Version) {
        parsed = {};
        skip_current_metadata(runtime,
                              status,
                              "night_catalog_metadata_invalid");
        return true;
    } else {
        set_warning(status, "night_catalog_metadata_schema_newer");
    }

    ++runtime.session_metadata_count;
    ++status.files_indexed;
    ++runtime.scan_index;
    runtime.phase = NightCatalogRefreshRuntime::Phase::SelectMetadata;
    runtime.current_path[0] = '\0';
    runtime.current_size = 0;
    runtime.current_modified = 0;
    status.current_path[0] = '\0';
    return true;
}

void skip_current_fallback(NightCatalogRefreshRuntime &runtime,
                           NightCatalogRefreshStatus &status,
                           const char *warning) {
#ifdef ARDUINO
    StorageScanEntryView entry;
    if (runtime.scan && runtime.scan_index < runtime.fallback_scan_count &&
        runtime.scan->entry(runtime.fallback_scan_indices[runtime.scan_index], entry)) {
        Log::logf(CAT_REPORT, LOG_WARN, "catalog fallback skipped path=%s error=%s",
                  entry.path, warning);
    }
#endif

    runtime.previous_sources.reset();
    runtime.previous_sources_requested = false;

    ++status.files_skipped;
    ++runtime.scan_index;
    runtime.phase = NightCatalogRefreshRuntime::Phase::SelectFallback;
    runtime.current_path[0] = '\0';
    runtime.current_size = 0;
    runtime.current_modified = 0;
    status.current_path[0] = '\0';
    set_warning(status, warning);
}

bool load_previous_sources(NightCatalogRefreshRuntime &runtime,
                            SleepDayId day, uint32_t generation,
                            const char *&error) {
    if (runtime.previous_sources) return true;
    auto &loader = runtime.previous_source_loader;
    if (!runtime.previous_sources_requested) {
        const auto *indexed = runtime.previous_catalog ? runtime.previous_catalog->find(day) : nullptr;
        const auto admission = indexed ? loader.request_load_night(*indexed, generation)
                                       : loader.request_load_night(day, generation);
        if (admission == OperationAdmission::Busy) return false;
        if (admission != OperationAdmission::Accepted) {
            error = "night_catalog_previous_sources_read_rejected";
            return false;
        }
        runtime.previous_sources_requested = true;
        return false;
    }

    loader.poll();
    if (loader.active()) return false;
    if (loader.status().state != NightCatalogStoreState::Ready) {
        error = "night_catalog_previous_sources_unavailable";
        return false;
    }

    runtime.previous_sources = loader.take_snapshot();
    if (!runtime.previous_sources) error = "night_catalog_previous_sources_invalid";
    return runtime.previous_sources != nullptr;
}

bool submit_next_fallback(NightCatalogRefreshRuntime &runtime,
                          StorageReadPort &read_port,
                          NightCatalogRefreshStatus &status,
                          const char *&error) {
    StorageScanEntryView entry;
    while (runtime.scan_index < runtime.fallback_scan_count) {
        const size_t index =
            runtime.fallback_scan_indices[runtime.scan_index];
        if (!runtime.scan->entry(index, entry)) {
            ++runtime.scan_index;
            continue;
        }

        char day_text[9] = {};
        memcpy(day_text, entry.path + strlen(REPORT_FALLBACK_ARTIFACT_ROOT) + 1,
               8);

        SleepDayId day;
        const NightCatalogRecord *previous_night =
            runtime.previous_catalog && SleepDayId::from_yyyymmdd(day_text, day)
                ? runtime.previous_catalog->find(day)
                : nullptr;

        // The index cannot reconstruct a fallback's saved clock correction.
        // Hydrate just this night before interpreting its retained artifact.
        if (previous_night && previous_night->sources_external &&
            (previous_night->source_flags &
             NIGHT_CATALOG_SOURCE_SPOOL_FALLBACK) != 0 &&
            !runtime.previous_sources) {
            // Sources may have been published before an interrupted index save.
            // Their fallback identity, not the index revision, owns clock reuse.
            if (!load_previous_sources(runtime, day, status.generation, error)) {
                return error != nullptr;
            }
        }

        if (entry.size < ReportFallbackArtifactCodec::HeaderBytes ||
            entry.size > ReportFallbackArtifactCodec::MaxFileBytes ||
            entry.size > SIZE_MAX ||
            strlen(entry.path) >= sizeof(runtime.current_path)) {
            skip_current_fallback(
                runtime,
                status,
                "night_catalog_fallback_size_invalid");
            continue;
        }

        StorageReadCommand command;
        command.path = entry.path;
        command.length = static_cast<size_t>(std::min<uint64_t>(
            entry.size,
            ReportFallbackArtifactCodec::MaxMetadataBytes));
        command.lane = StorageReadLane::Report;
        command.generation = status.generation;

        const OperationSubmission submission =
            read_port.request_read(command);
        if (submission.admission == OperationAdmission::Busy) return false;
        if (!submission.accepted()) {
            skip_current_fallback(
                runtime,
                status,
                "night_catalog_fallback_read_rejected");
            continue;
        }

        runtime.source_read.begin(submission.ticket);
        runtime.current_scan_entry = index;
        copy_cstr(runtime.current_path,
                  sizeof(runtime.current_path),
                  entry.path);
        runtime.current_size = entry.size;
        runtime.current_modified = entry.modified;
        copy_cstr(status.current_path,
                  sizeof(status.current_path),
                  entry.path);
        runtime.phase = NightCatalogRefreshRuntime::Phase::WaitFallback;
        return true;
    }

    runtime.phase = NightCatalogRefreshRuntime::Phase::SubmitStr;
    status.state = NightCatalogRefreshState::ReadingStr;
    status.current_path[0] = '\0';
    return true;
}

bool finish_fallback_read(NightCatalogRefreshRuntime &runtime,
                          StorageReadPort &read_port,
                          NightCatalogRefreshStatus &status,
                          const char *&error) {
    const SourceReadState read_state = runtime.source_read.poll(
        read_port, runtime.read_buffer, runtime.read_buffer_bytes);
    if (read_state == SourceReadState::Waiting) return false;
    if (read_state == SourceReadState::CompletionFailed) {
        skip_current_fallback(runtime,
                              status,
                              "night_catalog_fallback_read_failed");
        return true;
    }
    if (read_state == SourceReadState::CopyFailed) {
        skip_current_fallback(runtime,
                              status,
                              "night_catalog_fallback_read_short");
        return true;
    }

    ReportFallbackArtifactInfo info;
    ReportFallbackArtifactView view;
    char expected_path[AC_STORAGE_PATH_MAX] = {};
    StorageScanEntryView scan_entry;
    const bool metadata_valid =
        ReportFallbackArtifactCodec::inspect_header(
            runtime.read_buffer, runtime.source_read.bytes, info) &&
        info.total_bytes == runtime.current_size &&
        info.metadata_bytes <= runtime.source_read.bytes &&
        ReportFallbackArtifactCodec::decode_metadata(
            runtime.read_buffer, runtime.source_read.bytes, view) &&
        report_fallback_artifact_path(info.sleep_day,
                                      expected_path,
                                      sizeof(expected_path)) &&
        strcmp(expected_path, runtime.current_path) == 0 &&
        runtime.scan->entry(runtime.current_scan_entry, scan_entry) &&
        strcmp(scan_entry.path, runtime.current_path) == 0;
    if (!metadata_valid ||
        runtime.fallback_record_count >=
            runtime.fallback_record_capacity) {
        skip_current_fallback(runtime,
                              status,
                              "night_catalog_fallback_invalid");
        return true;
    }

    if (runtime.previous_catalog && view.redundant_for(*runtime.previous_catalog)) {
        runtime.empty_fallback_day = info.sleep_day;
        ++runtime.scan_index;
        runtime.phase = NightCatalogRefreshRuntime::Phase::SelectFallback;
        return true;
    }

    NightCatalogFallbackInput &out =
        runtime.fallback_records[runtime.fallback_record_count];
    ParsedFallback &parsed = runtime.parsed_fallbacks[runtime.fallback_record_count];
    try {
        parsed.sessions.resize(info.session_count);
        parsed.sections.resize(info.section_count);
    } catch (const std::bad_alloc &) {
        error = "night_catalog_fallback_alloc_failed";
        return true;
    }

    out.sleep_day = info.sleep_day;
    out.day_start_ms = info.day_start_ms;
    out.day_end_ms = info.day_end_ms;
    out.sessions = parsed.sessions.data();
    out.session_count = info.session_count;
    out.path = scan_entry.path;
    out.file_size = runtime.current_size;
    out.last_write_ms =
        static_cast<int64_t>(runtime.current_modified) * 1000LL;
    out.identity = info.content_identity;
    out.metadata_bytes = static_cast<uint32_t>(info.metadata_bytes);
    out.source_timezone_offset_minutes = info.timezone_offset_minutes;
    out.source_timezone_offset_valid = info.timezone_offset_valid;
    out.coordinates_are_resolved = info.canonical_clock;
    out.retain_with_edf = info.canonical_clock;
    out.local_history = info.canonical_clock;
    out.time_conflict = info.legacy_day_conflict;
    const NightCatalog *previous_catalog = runtime.previous_sources
        ? runtime.previous_sources.get()
        : runtime.previous_catalog.get();

    if (previous_catalog && !info.canonical_clock) {
        const NightCatalogRecord *previous_night =
            previous_catalog->find(info.sleep_day);
        size_t previous_count = 0;
        const NightCatalogFallbackFile *previous_files = previous_night
            ? previous_catalog->fallback_files(*previous_night, previous_count)
            : nullptr;
        for (size_t i = 0; previous_files && i < previous_count; ++i) {
            const NightCatalogFallbackFile &previous = previous_files[i];
            const char *previous_path =
                previous_catalog->path(previous);
            if (previous.identity == out.identity && previous_path &&
                strcmp(previous_path, out.path) == 0) {
                // Keep an indexed source when later EDF takes ownership of
                // the night, just as online capture does.
                out.retain_with_edf = true;
                out.time_adjust_ms = previous.time_adjust_ms;
                out.resolved_timezone_offset_minutes =
                    previous_night->timezone_offset_minutes;
                out.resolved_timezone_offset_valid =
                    previous_night->timezone_offset_valid;
                break;
            }
        }
    }
    out.sections = parsed.sections.data();
    out.section_count = info.section_count;

    for (size_t i = 0; i < info.session_count; ++i) {
        NightCatalogTimeRange &session = parsed.sessions[i];
        if (!view.session(i, session)) {
            skip_current_fallback(runtime,
                                  status,
                                  "night_catalog_fallback_session_invalid");
            return true;
        }
    }
    for (size_t i = 0; i < info.section_count; ++i) {
        ReportFallbackSection source;
        if (!view.section(i, source)) {
            skip_current_fallback(runtime,
                                  status,
                                  "night_catalog_fallback_section_invalid");
            return true;
        }

        NightCatalogFallbackSectionInput &section = parsed.sections[i];
        section.kind = source.kind;
        section.source = source.source;
        section.signal = source.signal;
        section.event_mask = source.event_mask;
        section.payload_schema = source.payload_schema;
        section.record_count = source.record_count;
        section.sample_interval_ms = source.sample_interval_ms;
        section.coverage = source.coverage;
        section.data_offset = source.data_offset;
        section.data_size = source.data_size;
        section.data_crc32 = source.data_crc32;
    }

    runtime.previous_sources.reset();
    runtime.previous_sources_requested = false;

    ++runtime.fallback_record_count;
    ++status.files_indexed;
    ++runtime.scan_index;
    runtime.phase = NightCatalogRefreshRuntime::Phase::SelectFallback;
    runtime.current_path[0] = '\0';
    runtime.current_size = 0;
    runtime.current_modified = 0;
    status.current_path[0] = '\0';
    return true;
}

void skip_str(NightCatalogRefreshRuntime &runtime,
              NightCatalogRefreshStatus &status,
              const char *warning) {
    destroy_large_array(runtime.str_records, runtime.str_record_capacity);
    runtime.str_records = nullptr;
    runtime.str_record_capacity = 0;
    runtime.str_record_count = 0;
    runtime.str_next_record = 0;
    runtime.str_chunk_records = 0;
    runtime.phase = NightCatalogRefreshRuntime::Phase::SortLayouts;
    status.state = NightCatalogRefreshState::Building;
    if (!runtime.sweep) status.str_records = 0;
    status.current_path[0] = '\0';
    ++status.files_skipped;
    set_warning(status, warning);
}

bool prepare_str_records(NightCatalogRefreshRuntime &runtime,
                          NightCatalogRefreshStatus &status,
                          const char *&error) {
    if (!runtime.str_file_found || runtime.str_file_size == 0 ||
        runtime.history_str_unavailable) {
        runtime.phase = NightCatalogRefreshRuntime::Phase::SortLayouts;
        status.state = NightCatalogRefreshState::Building;
        return true;
    }
    if (runtime.str_file_size > SIZE_MAX) {
        skip_str(runtime, status, "night_catalog_str_too_large");
        return true;
    }

    EdfStrFileLayout layout;
    if (!edf_str_file_layout_from_size(
            static_cast<size_t>(runtime.str_file_size), layout)) {
        skip_str(runtime, status, "night_catalog_str_layout_invalid");
        return true;
    }
    if (layout.record_count == 0) {
        runtime.phase = NightCatalogRefreshRuntime::Phase::SortLayouts;
        status.state = NightCatalogRefreshState::Building;
        return true;
    }

    if (runtime.uses_str_directory()) {
        const auto begin = std::lower_bound(
            runtime.str_directory.begin(), runtime.str_directory.end(), runtime.current_day,
            [](const NightCatalogRefreshRuntime::StrPosition &position, SleepDayId day) {
                return day < position.day;
            });
        auto end = begin;
        while (end != runtime.str_directory.end() && end->day == runtime.current_day) ++end;
        runtime.str_directory_cursor = begin - runtime.str_directory.begin();
        runtime.str_directory_end = end - runtime.str_directory.begin();
        runtime.str_record_capacity = end - begin;
        runtime.str_header_read = true;
        runtime.str_model = runtime.history_str_model;

        if (runtime.str_record_capacity == 0) {
            runtime.phase = NightCatalogRefreshRuntime::Phase::SortLayouts;
            status.state = NightCatalogRefreshState::Building;
            return true;
        }
    } else {
        runtime.str_record_capacity = 1;
    }

    runtime.str_records = allocate_large_array<NightCatalogStrInput>(
        runtime.str_record_capacity);
    runtime.str_next_record = runtime.uses_str_directory() ? 0 : layout.record_count;
    if (!runtime.str_records) {
        error = "night_catalog_str_alloc_failed";
        skip_str(runtime, status, "night_catalog_str_alloc_failed");
        return true;
    }

    return false;
}

bool submit_str_chunk(NightCatalogRefreshRuntime &runtime,
                      StorageReadPort &read_port,
                      NightCatalogRefreshStatus &status,
                      const char *&error) {
    const bool targeted = !runtime.uses_str_directory();
    const size_t remaining = !targeted
        ? runtime.str_directory_end - runtime.str_directory_cursor
        : runtime.str_next_record;
    if (remaining == 0 && runtime.str_read_failures == 0) {
        runtime.phase = NightCatalogRefreshRuntime::Phase::SortLayouts;
        status.state = NightCatalogRefreshState::Building;
        status.current_path[0] = '\0';
        return true;
    }

    const size_t record_size = edf_str_record_size();
    if (record_size == 0 || record_size > SOURCE_READ_BUFFER_BYTES) {
        skip_str(runtime,
                 status,
                 "night_catalog_str_record_size_invalid");
        return true;
    }

    // The ended day is normally the last record; older targets use batches.
    const size_t max_chunk_records = targeted && runtime.str_chunk_records == 0
        ? 1 : SOURCE_READ_BUFFER_BYTES / record_size;
    const uint32_t chunk_records = runtime.str_read_failures && runtime.str_header_read
        ? runtime.str_chunk_records : !targeted ? 1 : static_cast<uint32_t>(
            std::min(remaining, max_chunk_records));
    const uint32_t first_record = !targeted
        ? runtime.str_directory[runtime.str_directory_cursor].record
        : runtime.str_read_failures ? runtime.str_next_record
                                   : runtime.str_next_record - chunk_records;

    StorageReadCommand command;
    command.path = "/STR.edf";
    command.offset = edf_str_record_offset(first_record);
    command.length = chunk_records * record_size;
    if (!runtime.str_header_read) {
        command.offset = 0;
        command.length = AC_EDF_HEADER_FIXED_SIZE;
    }
    command.lane = StorageReadLane::Report;
    command.generation = status.generation;

    const OperationSubmission submission = read_port.request_read(command);
    if (submission.admission == OperationAdmission::Busy) return false;
    if (!submission.accepted()) {
        error = "night_catalog_str_read_rejected";
        skip_str(runtime, status, "night_catalog_str_read_rejected");
        return true;
    }

    if (runtime.str_header_read) {
        runtime.str_next_record = first_record;
        runtime.str_chunk_records = chunk_records;
    }
    runtime.source_read.begin(submission.ticket);
    runtime.phase = NightCatalogRefreshRuntime::Phase::WaitStr;
    copy_cstr(status.current_path,
              sizeof(status.current_path),
              "/STR.edf");
    return true;
}

bool finish_str_read(NightCatalogRefreshRuntime &runtime,
                     StorageReadPort &read_port,
                     NightCatalogRefreshStatus &status,
                     const char *&error) {
    const size_t record_size = edf_str_record_size();
    const size_t expected = runtime.str_header_read
        ? runtime.str_chunk_records * record_size : AC_EDF_HEADER_FIXED_SIZE;
    const SourceReadState read_state = runtime.source_read.poll(
        read_port, runtime.read_buffer, runtime.read_buffer_bytes, expected);
    if (read_state == SourceReadState::Waiting) return false;
    if (read_state == SourceReadState::CompletionFailed) {
        if (!runtime.source_read.io_failure) {
            error = "night_catalog_str_read_failed";
        } else if (++runtime.str_read_failures < 3) {
            runtime.phase = NightCatalogRefreshRuntime::Phase::SubmitStr;
        } else {
            runtime.history_str_unavailable = true;
            skip_str(runtime, status, "night_catalog_str_read_failed");
        }
        return true;
    }
    if (read_state == SourceReadState::CopyFailed) {
        error = "night_catalog_str_read_short";
        return true;
    }
    runtime.str_read_failures = 0;

    if (!runtime.str_header_read) {
        runtime.str_model = edf_parse_header_device_model(runtime.read_buffer, expected);
        runtime.str_header_read = true;
        runtime.phase = NightCatalogRefreshRuntime::Phase::SubmitStr;
        return true;
    }

    runtime.str_chunk_index = 0;
    runtime.phase = NightCatalogRefreshRuntime::Phase::ParseStr;
    return true;
}

bool parse_str_chunk_record(NightCatalogRefreshRuntime &runtime,
                            NightCatalogRefreshStatus &status) {
    const bool targeted = !runtime.uses_str_directory();
    if (runtime.str_chunk_index < runtime.str_chunk_records) {
        const size_t index = runtime.str_chunk_index++;
        const size_t i = targeted ? runtime.str_chunk_records - index - 1 : index;
        const size_t record_size = edf_str_record_size();
        NightStrRecord record;
        if (!night_str_record_parse(runtime.read_buffer + i * record_size,
                                    record_size,
                                    record, runtime.str_model)) {
            return true;
        }
        if (targeted && record.sleep_day != (runtime.sweep ? runtime.current_day : runtime.target.sleep_day)) return true;

        NightCatalogStrInput &out =
            runtime.str_records[runtime.str_record_count++];
        out.record = record;
        out.path = "/STR.edf";
        out.file_size = runtime.str_file_size;
        out.last_write_ms =
            static_cast<int64_t>(runtime.str_file_modified) * 1000LL;
        out.record_offset = edf_str_record_offset(
            runtime.str_next_record + static_cast<uint32_t>(i));
        out.record_size = static_cast<uint32_t>(record_size);
        if (runtime.sweep && status.str_records != UINT32_MAX) ++status.str_records;
        if (targeted) runtime.str_chunk_index = runtime.str_chunk_records;
        return true;
    }

    if (!targeted) ++runtime.str_directory_cursor;
    else if (runtime.str_record_count != 0) runtime.str_next_record = 0;
    if (!runtime.sweep) {
        status.str_records = static_cast<uint32_t>(std::min(
            runtime.str_record_count, static_cast<size_t>(UINT32_MAX)));
    }
    runtime.phase = NightCatalogRefreshRuntime::Phase::SubmitStr;
    return true;
}

const ParsedSessionMetadata *find_session_metadata(
    const NightCatalogRefreshRuntime &runtime,
    const EdfReportSessionDescriptor &session) {
    if (runtime.session_metadata_count == 0) return nullptr;

    auto *end = runtime.session_metadata + runtime.session_metadata_count;
    const auto *found = std::lower_bound(
        runtime.session_metadata, end, session,
        [](const ParsedSessionMetadata &candidate,
           const EdfReportSessionDescriptor &value) {
            const int day = strcmp(candidate.datalog_sleep_day_text, value.sleep_day);
            return day != 0 ? day < 0
                            : strcmp(candidate.session_stamp, value.session_stamp) < 0;
        });

    return found != end &&
                   strcmp(found->datalog_sleep_day_text, session.sleep_day) == 0 &&
                   strcmp(found->session_stamp, session.session_stamp) == 0
               ? found
               : nullptr;
}

bool metadata_raw_time(const EdfSessionMetadata &metadata,
                       int64_t canonical_ms,
                       int64_t &raw_ms) {
    const int64_t correction = metadata.externally_corrected
        ? metadata.device_minus_utc_ms
        : 0;
    if (correction > 0 && canonical_ms > INT64_MAX - correction) {
        return false;
    }
    if (correction < 0 && canonical_ms < INT64_MIN - correction) {
        return false;
    }
    raw_ms = canonical_ms + correction;
    return true;
}

bool allocate_build_inputs(NightCatalogRefreshRuntime &runtime) {
    runtime.build_file_capacity =
        runtime.edf_session_count * AC_EDF_REPORT_SESSION_FILE_MAX;
    runtime.build_sessions =
        allocate_large_array<NightCatalogEdfSessionInput>(runtime.edf_session_count);
    runtime.build_files =
        allocate_large_array<NightCatalogSourceFileInput>(runtime.build_file_capacity);

    return runtime.edf_session_count == 0 ||
           (runtime.build_sessions && runtime.build_files);
}

bool prepare_build_session(NightCatalogRefreshRuntime &runtime, const char *&error) {
    const size_t i = runtime.build_cursor;
    NightCatalogClockContext edf_clock;
    edf_clock.current_offset_valid = runtime.current_offset_valid;
    edf_clock.current_offset_minutes = runtime.current_offset_minutes;

    EdfReportSessionDescriptor session = runtime.edf_sessions[i];
    const ParsedSessionMetadata *provenance = find_session_metadata(runtime, session);
    SleepDayId sleep_day;
    const bool provenance_clock = provenance && provenance->decoded;
    if (provenance) {
        sleep_day = provenance->datalog_sleep_day;
    } else {
        (void)SleepDayId::from_yyyymmdd(session.sleep_day, sleep_day);
    }

    const bool clock_resolved =
        provenance_clock
            ? resolve_provenance_session_clock(session, provenance->metadata)
            : resolve_legacy_session_clock(session, edf_clock, sleep_day);
    if (provenance_clock) {
        sleep_day = provenance->metadata.canonical_sleep_day;
    }
    if (!clock_resolved || !sleep_day.valid()) {
        error = "night_catalog_timezone_unresolved";
        return false;
    }

    NightCatalogEdfSessionInput &out = runtime.build_sessions[i];
    out.sleep_day = sleep_day;
    const bool boundaries_resolved =
        provenance_clock
            ? (provenance_day_boundary(sleep_day,
                                       provenance->metadata.timezone_offset_minutes, 0,
                                       out.day_start_ms) &&
               provenance_day_boundary(sleep_day,
                                       provenance->metadata.timezone_offset_minutes,
                                       1440, out.day_end_ms))
            : (night_catalog_resolve_local_minute(&edf_clock, sleep_day, 0,
                                                  out.day_start_ms) &&
               night_catalog_resolve_local_minute(&edf_clock, sleep_day, 1440,
                                                  out.day_end_ms));
    if (!boundaries_resolved) {
        error = "night_catalog_day_boundary_unresolved";
        return false;
    }

    out.display_window = {session.earliest_header_start_ms,
                          session.latest_header_end_ms};
    if (provenance_clock) {
        int64_t raw_segment_end_ms = 0;
        if (!metadata_raw_time(provenance->metadata, out.display_window.end_ms,
                               raw_segment_end_ms)) {
            error = "night_catalog_metadata_clock_invalid";
            return false;
        }

        out.raw_sleep_day = provenance->metadata.raw_sleep_day;
        out.raw_segment_window = {
            provenance->metadata.raw_segment_start_ms,
            provenance->metadata.finalized ? provenance->metadata.raw_segment_end_ms
                                           : raw_segment_end_ms,
        };
        if (provenance->metadata.finalized) {
            out.raw_therapy_window = {
                provenance->metadata.raw_therapy_start_ms,
                provenance->metadata.raw_therapy_end_ms,
            };
        }
        out.has_clock_provenance = true;
    }
    out.files = runtime.build_files + runtime.build_file_count;
    for (size_t slot = 0; slot < AC_EDF_REPORT_SESSION_FILE_MAX; ++slot) {
        const EdfReportSessionFileDescriptor &source = session.files[slot];
        const EdfReportSessionFileDescriptor &stored_source =
            runtime.edf_sessions[i].files[slot];
        NightCatalogFileKind kind;
        if (source.kind == EdfInventoryFileKind::Unknown || !source.path[0] ||
            !file_kind(kind, source.kind)) {
            continue;
        }
        if ((kind == NightCatalogFileKind::Brp || kind == NightCatalogFileKind::Pld ||
             kind == NightCatalogFileKind::Sa2 || kind == NightCatalogFileKind::Tcv) &&
            source.complete_records == 0) {
            continue;
        }

        NightCatalogSourceFileInput &file =
            runtime.build_files[runtime.build_file_count++];
        file.kind = kind;
        file.path = stored_source.path;
        file.coverage.range = {source.header_start_ms, source.header_end_ms};
        file_signal_masks(session, source.kind, file.coverage.primary_signal_mask,
                          file.coverage.fallback_signal_mask);
        file.file_size = source.file_size;
        file.last_write_ms = static_cast<int64_t>(source.last_write) * 1000LL;
        file.data_offset = source.header_size;
        file.data_size =
            static_cast<uint64_t>(source.complete_records) * source.record_size;
        file.record_start_ms = source.header_start_ms;
        file.header_size = source.header_size;
        file.record_size = source.record_size;
        file.record_duration_ms = source.record_duration_ms;
        file.complete_records = source.complete_records;
        file.provenance_identity = provenance ? provenance->identity : 0;
        auto *end = runtime.parsed_edf_files + runtime.parsed_edf_file_count;
        const ParsedEdfLayouts *parsed =
            std::lower_bound(runtime.parsed_edf_files, end, stored_source.path,
                             [](const ParsedEdfLayouts &candidate, const char *path) {
                                 return strcmp(candidate.path, path) < 0;
                             });
        if (parsed == end || strcmp(parsed->path, stored_source.path) != 0 ||
            parsed->layout_offset > runtime.edf_signal_layouts.size() ||
            parsed->layout_count >
                runtime.edf_signal_layouts.size() - parsed->layout_offset) {
            error = "night_catalog_signal_layout_missing";
            return false;
        }
        file.signal_layouts = parsed->layout_count > 0
                                  ? runtime.edf_signal_layouts.data() + parsed->layout_offset
                                  : nullptr;
        file.signal_layout_count = parsed->layout_count;
        ++out.file_count;
    }

    return true;
}

bool begin_catalog_build(NightCatalogRefreshRuntime &runtime,
                         const char *&error) {
    NightCatalogBuildInput input;
    input.edf_sessions = runtime.build_sessions;
    input.edf_session_count = runtime.edf_session_count;
    if (runtime.target.directory_day.valid() && input.edf_session_count) {
        // Saved sources can name other directories. Publish only this day's
        // resolved sessions; a neighbouring day gets its own inputs and STR.
        auto first = std::lower_bound(input.edf_sessions, input.edf_sessions + input.edf_session_count,
            runtime.current_day, [](const auto &session, SleepDayId day) { return session.sleep_day < day; });
        auto end = first;
        while (end != input.edf_sessions + input.edf_session_count && end->sleep_day == runtime.current_day) ++end;
        input.edf_sessions = first;
        input.edf_session_count = end - first;
    }
    input.str_records = runtime.str_records;
    input.str_record_count = runtime.str_record_count;
    input.retained_str_catalog = runtime.previous_sources
        ? runtime.previous_sources.get() : runtime.previous_catalog.get();
    // Targeted refresh retains at most the selected night's own Summary.
    const auto &summary = runtime.recovered_summary ? runtime.recovered_summary : runtime.summary;
    input.summary_records = summary ? summary->first() : nullptr;
    input.summary_record_count = input.summary_records ? 1 : 0;
    if (runtime.sweep) {
        const auto *old = runtime.previous_catalog ? runtime.previous_catalog->find(runtime.current_day) : nullptr;
        if (old && NightCatalogSummarySnapshot::expirable_summary_history(*old) && runtime.summary &&
            (runtime.fresh_summary || runtime.summary->contains(runtime.current_day))) {
            runtime.scoped_summary = runtime.summary->for_refresh_day(
                runtime.current_day, runtime.previous_catalog.get(), runtime.fresh_summary);

            if (!runtime.scoped_summary) {
                error = "night_catalog_summary_preserve_failed";
                return false;
            }
        }

        try {
            const auto &summary = runtime.day_summary();
            if (summary) summary->visit_day(runtime.current_day, [&](const auto &row) {
                runtime.night_summary.push_back(row);
            });
            if (runtime.recovered_summary) {
                auto record = *runtime.recovered_summary->first();
                if (runtime.archived_day(runtime.current_day) ||
                    (runtime.saved_day() && runtime.summary)) record.expired = true;
                runtime.night_summary.push_back(record);
            }
        } catch (const std::bad_alloc &) {
            error = "night_catalog_summary_alloc_failed";
            return false;
        }

        input.summary_records = runtime.night_summary.data();
        input.summary_record_count = runtime.night_summary.size();
        input.raw_edf_sessions = runtime.raw_edf_sessions.data();
        input.raw_edf_session_count = runtime.raw_edf_sessions.size();
    }
    input.fallback_records = runtime.fallback_records;
    input.fallback_record_count = runtime.fallback_record_count;
    return runtime.builder.begin(input);
}

}  // namespace

bool NightCatalogRefreshService::poll() {
    if (!runtime_ || !scan_port_ || !read_port_) return false;

    const char *error = nullptr;
    switch (runtime_->phase) {
        case NightCatalogRefreshRuntime::Phase::Cancelling:
            return poll_cancel();

        case NightCatalogRefreshRuntime::Phase::Idle:
        case NightCatalogRefreshRuntime::Phase::Ready:
        case NightCatalogRefreshRuntime::Phase::Error:
            return false;

        case NightCatalogRefreshRuntime::Phase::WaitDiscovery: {
            StorageScanCompletion completion;
            if (runtime_->scan_ticket.valid()) {
                if (!scan_port_->take_completion(runtime_->scan_ticket, completion)) return false;

                runtime_->scan_ticket = {};
                if (completion.outcome.disposition != OperationDisposition::Succeeded ||
                    !completion.snapshot || completion.snapshot->generation() != status_.generation) {
                    fail(completion.error[0] ? completion.error : "night_catalog_scan_failed", true);
                    return true;
                }
                runtime_->archive_listing = std::move(completion.snapshot);
            } else if (!runtime_->archive_listing && (!runtime_->replay_listing || !runtime_->disk_listing)) {
                fail("night_catalog_listing_invalidated", true);
                return true;
            }

            try {
                const auto result = runtime_->visit_archive();
                if (result == SummaryArchive::VisitResult::Waiting) return true;
                if (result == SummaryArchive::VisitResult::Unavailable) {
                    fail("night_catalog_summary_unavailable", true);
                    return true;
                }
            } catch (const std::bad_alloc &) { fail("night_catalog_summary_alloc_failed", true); return true; }
            completion.snapshot = std::move(runtime_->archive_listing);
            if ((runtime_->inputs && !runtime_->inputs->complete) || !discover_days(*runtime_, completion.snapshot.get())) {
                fail("night_catalog_discovery_alloc_failed", true);
                return true;
            }
            runtime_->replay_listing = false;
            if (completion.snapshot && runtime_->cacheable_listing && runtime_->inputs && runtime_->inputs->complete) {
                runtime_->inputs->str_size = runtime_->history_str_size;
                runtime_->inputs->str_modified = runtime_->history_str_modified;
                runtime_->disk_listing = runtime_->inputs;
            }

            std::sort(runtime_->days.begin(), runtime_->days.end(),
                      [](SleepDayId a, SleepDayId b) { return b < a; });
            runtime_->days.erase(std::unique(runtime_->days.begin(), runtime_->days.end()),
                                 runtime_->days.end());

            try {
                runtime_->history.groups.listing_unchanged = runtime_->capture_listing();
            } catch (const std::bad_alloc &) {
                fail("night_catalog_month_inputs_alloc_failed", true);
                return true;
            }
            if (runtime_->history.groups.listing_unchanged) {
                runtime_->days.clear();
                runtime_->phase = NightCatalogRefreshRuntime::Phase::NextNight;
                return true;
            }

            EdfStrFileLayout layout;
            if (runtime_->history_str_size != 0 &&
                runtime_->history_str_size <= SIZE_MAX &&
                edf_str_file_layout_from_size(runtime_->history_str_size, layout)) {
                runtime_->history_str_records = layout.record_count;
            } else if (runtime_->history_str_size != 0) {
                set_warning(status_, "night_catalog_str_layout_invalid");
            }

            runtime_->phase = NightCatalogRefreshRuntime::Phase::ReadStrDirectory;
            return true;
        }

        case NightCatalogRefreshRuntime::Phase::ReadStrDirectory: {
            if (runtime_->history_str_cursor == runtime_->history_str_records) {
                runtime_->phase = NightCatalogRefreshRuntime::Phase::SortDiscovery;
                return true;
            }

            if (!runtime_->read_buffer) {
                runtime_->read_buffer = static_cast<uint8_t *>(
                    Memory::alloc_large(SOURCE_READ_BUFFER_BYTES, false));
                if (!runtime_->read_buffer) {
                    fail("night_catalog_str_alloc_failed", true);
                    return true;
                }
                runtime_->read_buffer_bytes = SOURCE_READ_BUFFER_BYTES;
            }

            StorageReadCommand command;
            command.path = "/STR.edf";
            command.lane = StorageReadLane::Report;
            command.generation = status_.generation;
            command.length = AC_EDF_HEADER_FIXED_SIZE;
            if (runtime_->history_str_header) {
                runtime_->str_chunk_records = std::min<uint32_t>(
                    runtime_->history_str_records - runtime_->history_str_cursor,
                    SOURCE_READ_BUFFER_BYTES / edf_str_record_size());
                command.offset = edf_str_record_offset(runtime_->history_str_cursor);
                command.length = runtime_->str_chunk_records * edf_str_record_size();
            }

            const auto submitted = read_port_->request_read(command);
            if (submitted.admission == OperationAdmission::Busy) return false;
            if (!submitted.accepted()) {
                fail("night_catalog_str_read_rejected", true);
                return true;
            }

            runtime_->source_read.begin(submitted.ticket);
            runtime_->phase = NightCatalogRefreshRuntime::Phase::WaitStrDirectory;
            status_.state = NightCatalogRefreshState::ReadingStr;
            return true;
        }

        case NightCatalogRefreshRuntime::Phase::WaitStrDirectory: {
            const size_t expected = runtime_->history_str_header
                ? runtime_->str_chunk_records * edf_str_record_size() : AC_EDF_HEADER_FIXED_SIZE;
            const auto state = runtime_->source_read.poll(
                *read_port_, runtime_->read_buffer, SOURCE_READ_BUFFER_BYTES, expected);
            if (state == SourceReadState::Waiting) return false;

            if (state != SourceReadState::Ready) {
                if (!runtime_->source_read.io_failure) {
                    fail("night_catalog_str_read_failed", true);
                } else if (++runtime_->str_read_failures < 3) {
                    runtime_->phase = NightCatalogRefreshRuntime::Phase::ReadStrDirectory;
                } else {
                    runtime_->str_directory.clear();
                    runtime_->history_str_unavailable = true;
                    set_warning(status_, "night_catalog_str_read_failed");
                    runtime_->phase = NightCatalogRefreshRuntime::Phase::SortDiscovery;
                }
                return true;
            }
            runtime_->str_read_failures = 0;

            if (!runtime_->history_str_header) {
                runtime_->history_str_model = edf_parse_header_device_model(
                    runtime_->read_buffer, expected);
                runtime_->history_str_header = true;
            } else {
                try {
                    for (uint32_t i = 0; i < runtime_->str_chunk_records; ++i) {
                        SleepDayId day;
                        const auto date = edf_str_record_date_sample(
                            runtime_->read_buffer + i * edf_str_record_size(), edf_str_record_size());

                        if (SleepDayId::from_epoch_days(date, day) &&
                            std::binary_search(runtime_->days.begin(), runtime_->days.end(), day,
                                               [](SleepDayId a, SleepDayId b) { return b < a; })) {
                            runtime_->str_directory.push_back({day, runtime_->history_str_cursor + i});
                            if (runtime_->inputs) {
                                const auto identity = night_str_record_identity(
                                    runtime_->read_buffer + i * edf_str_record_size(),
                                    edf_str_record_size(), runtime_->history_str_model);
                                runtime_->inputs->add(day, 7, identity);
                            }
                        }
                    }
                } catch (const std::bad_alloc &) {
                    fail("night_catalog_str_directory_alloc_failed", true);
                    return true;
                }

                runtime_->history_str_cursor += runtime_->str_chunk_records;
            }

            runtime_->phase = NightCatalogRefreshRuntime::Phase::ReadStrDirectory;
            return true;
        }

        case NightCatalogRefreshRuntime::Phase::SortDiscovery:
            if (runtime_->sort.poll(runtime_->str_directory.data(), runtime_->str_directory.size(),
                    [](const NightCatalogRefreshRuntime::StrPosition &a,
                       const NightCatalogRefreshRuntime::StrPosition &b) {
                        return a.day != b.day ? b.day < a.day : a.record < b.record;
                    })) {
                runtime_->sort.reset();
                if (runtime_->inputs) {
                    if (status_.warning[0]) runtime_->inputs->complete = false;
                    try {
                        if (runtime_->layout_issues) {
                            for (auto day : runtime_->layout_issues->days)
                                runtime_->inputs->months[MonthInputListing::first(day)].resolved = false;
                        }
                        runtime_->prepare_review();
                    }
                    catch (const std::bad_alloc &) { fail("night_catalog_month_inputs_alloc_failed", true); return true; }
                }
                runtime_->phase = NightCatalogRefreshRuntime::Phase::NextNight;
            }
            return true;

        case NightCatalogRefreshRuntime::Phase::NextNight:
            if (runtime_->day_cursor == runtime_->days.size()) {
                runtime_->clear_sources();
                // A corrected EDF may now name a month that looked clean
                // during listing. Resolve it before the Summary-only pass.
                if (!runtime_->summary_pass && runtime_->skipped_dates.size()) {
                    auto &skipped = runtime_->skipped_dates;
                    try {
                        runtime_->days.clear();
                        for (auto day = skipped.nearest(INT32_MAX, false); day.valid();
                             day = skipped.nearest(day.epoch_days() - 1, false)) {
                            if (runtime_->verified(day)) continue;
                            runtime_->days.push_back(day);
                            skipped.set(day, false);
                        }
                    } catch (const std::bad_alloc &) { fail("night_catalog_month_inputs_alloc_failed", true); return true; }
                    runtime_->day_cursor = 0;
                    if (!runtime_->days.empty()) return true;
                }
                if (!runtime_->summary_pass && !runtime_->deferred_summary_days.empty()) {
                    runtime_->days = std::move(runtime_->deferred_summary_days);
                    runtime_->day_cursor = 0;
                    runtime_->summary_pass = true;
                    return true;
                }

                if (runtime_->indexed_days) {
                    auto &reviews = runtime_->history.groups.reviewed;
                    auto &unresolved = runtime_->history.groups.unresolved_groups;
                    reviews.clear();
                    unresolved.clear();
                    runtime_->history.groups.listing_witness = 0;
                    if (runtime_->inputs && !runtime_->history.groups.listing_unchanged) {
                        try {
                            for (const auto &[day, month] : runtime_->inputs->months) {
                                if (!month.resolved || !runtime_->inputs->complete)
                                    unresolved.push_back(runtime_->history.groups.group(day));
                            }
                            std::sort(unresolved.begin(), unresolved.end());
                            unresolved.erase(std::unique(unresolved.begin(), unresolved.end()), unresolved.end());

                            for (const auto &[day, month] : runtime_->inputs->months) {
                                if (!runtime_->cacheable_listing || !month.signature) continue;
                                const auto *old = runtime_->committed->committed_month(day);
                                if (!month.dirty && old && (!old->present || (old->remote_end_ms != INT64_MIN &&
                                    old->metadata_listing == month.metadata_listing))) continue;
                                if (!std::binary_search(unresolved.begin(), unresolved.end(), runtime_->history.groups.group(day)))
                                    reviews.push_back({day, month.signature, month.version,
                                                       month.metadata_days, month.metadata_listing});
                            }
                            if (unresolved.empty() && runtime_->cacheable_listing && runtime_->inputs->complete &&
                                runtime_->history_str_size && runtime_->history_str_modified && !runtime_->inputs->months.empty()) {
                                runtime_->history.groups.listing_witness = runtime_->listing_witness(false);
                                // A new FAT stamp with identical STR records only needs a new witness.
                                if (reviews.empty()) {
                                    const auto &[day, month] = *runtime_->inputs->months.begin();
                                    reviews.push_back({day, month.signature, month.version,
                                                       month.metadata_days, month.metadata_listing});
                                }
                            }
                        } catch (const std::bad_alloc &) { fail("night_catalog_month_inputs_alloc_failed", true); return true; }
                    }
                    // The store owns every staged upsert. End of discovery
                    // carries no rows and grants no authority to remove any.
                    // The historical writer may still yield during installation.
                    runtime_->discovered = true;
                    decltype(runtime_->days){}.swap(runtime_->days);
                    decltype(runtime_->saved_days){}.swap(runtime_->saved_days);
                    decltype(runtime_->archived_days){}.swap(runtime_->archived_days);
                    decltype(runtime_->str_directory){}.swap(runtime_->str_directory);
                    runtime_->previous_catalog.reset();
                    published_.reset();
                    runtime_->phase = NightCatalogRefreshRuntime::Phase::Ready;
                    status_.state = NightCatalogRefreshState::Ready;
                    status_.current_path[0] = '\0';
                } else if (!runtime_->index_builder.finish_index()) {
                    fail("night_catalog_index_alloc_failed", true);
                } else {
                    runtime_->phase = NightCatalogRefreshRuntime::Phase::FinishIndex;
                }
                return true;
            }

            if (runtime_->verified(runtime_->days[runtime_->day_cursor])) {
                try { runtime_->skipped_dates.set(runtime_->days[runtime_->day_cursor++], true); }
                catch (const std::bad_alloc &) { fail("night_catalog_month_inputs_alloc_failed", true); }
                return true;
            }
            runtime_->skipped_dates.set(runtime_->days[runtime_->day_cursor], false);
            if (runtime_->skip_history_scan(runtime_->days[runtime_->day_cursor])) {
                const auto day = runtime_->days[runtime_->day_cursor++];
                if (!runtime_->history.done.contains(day)) {
                    try { runtime_->deferred_summary_days.push_back(day); }
                    catch (const std::bad_alloc &) { fail("night_catalog_summary_days_alloc_failed", true); }
                }
                return true;
            }
            if (runtime_->layout_issues &&
                runtime_->layout_issues->blocked(runtime_->days[runtime_->day_cursor])) {
                const auto day = runtime_->days[runtime_->day_cursor++];
                const auto *previous = runtime_->previous_catalog
                    ? runtime_->previous_catalog->find(day) : nullptr;

                // Neither colliding directory is authoritative. Keep the accepted
                // index entry without reading or staging either source file.
                if (previous && !runtime_->indexed_days) {
                    const auto retained = NightCatalogBuilder::select_night(
                        *runtime_->previous_catalog, day);

                    if (!retained || !runtime_->index_builder.append_index(*retained)) {
                        fail("night_catalog_previous_night_preserve_failed", true);
                        return true;
                    }
                }

                set_warning(status_, "report_layout_night_blocked");
                return true;
            }

            if (requested_scope_day().valid()) return false;
            runtime_->day_skips = status_.files_skipped;
            runtime_->day_warnings = status_.warnings;
            if (!request_night_scan(*runtime_, *scan_port_, status_.generation, error)) return false;
            if (error) fail(error, true);
            else status_.state = NightCatalogRefreshState::Scanning;
            return true;

        case NightCatalogRefreshRuntime::Phase::WaitNight:
            return false;

        case NightCatalogRefreshRuntime::Phase::FinishIndex:
            runtime_->index_builder.poll();
            if (runtime_->index_builder.active()) return true;

            runtime_->building_catalog = runtime_->index_builder.take_result();
            if (!runtime_->building_catalog) {
                fail("night_catalog_index_failed", true);
            } else {
                runtime_->sweep = false;
                runtime_->phase = NightCatalogRefreshRuntime::Phase::Publish;
            }
            return true;

        case NightCatalogRefreshRuntime::Phase::WaitScan: {
            if (runtime_->scan_ticket.valid()) {
                StorageScanCompletion completion;
                if (!scan_port_->take_completion(runtime_->scan_ticket, completion)) return false;
                runtime_->scan_ticket = {};
                if (completion.outcome.disposition != OperationDisposition::Succeeded ||
                    !completion.snapshot || completion.snapshot->generation() != status_.generation) {
                    fail(completion.error[0] ? completion.error : "night_catalog_scan_failed", true);
                    return true;
                }
                runtime_->scan = std::move(completion.snapshot);
            }
            try {
                const auto result = runtime_->visit_archive();
                if (result == SummaryArchive::VisitResult::Waiting) return true;
                if (result == SummaryArchive::VisitResult::Unavailable) {
                    fail("night_catalog_summary_unavailable", true);
                    return true;
                }
            } catch (const std::bad_alloc &) { fail("night_catalog_summary_alloc_failed", true); return true; }
            if (!prepare_scan_sources(*runtime_, status_)) {
                fail("night_catalog_source_alloc_failed", true);
                return true;
            }

            if (runtime_->uses_str_directory() &&
                (runtime_->str_file_size != runtime_->history_str_size ||
                 runtime_->str_file_modified != runtime_->history_str_modified)) {
                fail("night_catalog_str_changed", true);
                return true;
            }
            runtime_->phase = NightCatalogRefreshRuntime::Phase::SelectEdf;
            status_.state = NightCatalogRefreshState::ReadingEdf;
            return true;
        }

        case NightCatalogRefreshRuntime::Phase::SelectEdf:
            return submit_next_edf(*runtime_, *read_port_, status_);

        case NightCatalogRefreshRuntime::Phase::WaitEdf:
            if (!finish_edf_read(*runtime_, *read_port_, status_, error)) {
                return false;
            }
            if (error) fail(error, true);
            return true;

        case NightCatalogRefreshRuntime::Phase::SelectMetadata:
            // A raw-clock Summary can belong to an EDF day encountered later.
            // Defer only no-EDF Summary days until all raw windows are known.
            if (runtime_->sweep && !runtime_->summary_pass &&
                runtime_->edf_session_count == 0 && runtime_->defer_summary_day()) {
                try {
                    runtime_->deferred_summary_days.push_back(runtime_->current_day);
                    runtime_->finish_history_day(status_, true);
                } catch (const std::bad_alloc &) {
                    fail("night_catalog_summary_days_alloc_failed", true);
                    return true;
                }

                runtime_->clear_sources();
                runtime_->current_day = {};
                runtime_->phase = NightCatalogRefreshRuntime::Phase::NextNight;
                return true;
            }

            return submit_next_metadata(*runtime_, *read_port_, status_);

        case NightCatalogRefreshRuntime::Phase::WaitMetadata:
            if (!finish_metadata_read(*runtime_, *read_port_, status_, error)) {
                return false;
            }
            if (error) fail(error, true);
            return true;

        case NightCatalogRefreshRuntime::Phase::SelectFallback: {
            const bool progressed =
                submit_next_fallback(*runtime_, *read_port_, status_, error);

            if (error) {
                if (runtime_->target.valid()) {
                    fail(error, true);
                } else {
                    // Do not interpret fallback timestamps without their clock.
                    // The build will retain this external-index night unchanged.
                    skip_current_fallback(*runtime_, status_, error);
                }
            }

            return progressed;
        }

        case NightCatalogRefreshRuntime::Phase::WaitFallback:
            if (!finish_fallback_read(*runtime_, *read_port_, status_, error)) {
                return false;
            }
            if (error) fail(error, true);
            return true;

        case NightCatalogRefreshRuntime::Phase::SubmitStr:
            if (!runtime_->str_records) {
                const bool finished =
                    prepare_str_records(*runtime_, status_, error);
                if (error) fail(error, true);
                if (finished) return true;
            }
            if (!submit_str_chunk(*runtime_,
                                  *read_port_,
                                  status_, error)) {
                return false;
            }
            if (error) fail(error, true);
            return true;

        case NightCatalogRefreshRuntime::Phase::WaitStr:
            if (!finish_str_read(*runtime_, *read_port_, status_, error)) {
                return false;
            }
            if (error) fail(error, true);
            return true;

        case NightCatalogRefreshRuntime::Phase::ParseStr:
            return parse_str_chunk_record(*runtime_, status_);

        case NightCatalogRefreshRuntime::Phase::SortLayouts:
            if (runtime_->sort.poll(
                    runtime_->parsed_edf_files, runtime_->parsed_edf_file_count,
                    [](const ParsedEdfLayouts &a, const ParsedEdfLayouts &b) {
                        return strcmp(a.path, b.path) < 0;
                    })) {
                runtime_->sort.reset();
                runtime_->phase = NightCatalogRefreshRuntime::Phase::SortMetadata;
            }
            return true;

        case NightCatalogRefreshRuntime::Phase::SortMetadata:
            if (runtime_->sort.poll(
                    runtime_->session_metadata, runtime_->session_metadata_count,
                    [](const ParsedSessionMetadata &a, const ParsedSessionMetadata &b) {
                        const int day =
                            strcmp(a.datalog_sleep_day_text, b.datalog_sleep_day_text);
                        return day != 0 ? day < 0
                                        : strcmp(a.session_stamp, b.session_stamp) < 0;
                    })) {
                runtime_->sort.reset();
                runtime_->phase = NightCatalogRefreshRuntime::Phase::AllocateBuild;
            }
            return true;

        case NightCatalogRefreshRuntime::Phase::AllocateBuild:
            if (runtime_->edf_session_count >
                std::numeric_limits<size_t>::max() / AC_EDF_REPORT_SESSION_FILE_MAX) {
                fail("night_catalog_source_count_overflow");
            } else if (!allocate_build_inputs(*runtime_)) {
                fail("night_catalog_build_alloc_failed", true);
            } else {
                runtime_->phase = NightCatalogRefreshRuntime::Phase::PrepareEdf;
            }
            return true;

        case NightCatalogRefreshRuntime::Phase::PrepareEdf:
            if (runtime_->build_cursor < runtime_->edf_session_count) {
                if (!prepare_build_session(*runtime_, error)) {
                    fail(error);
                } else {
                    const auto &session = runtime_->build_sessions[runtime_->build_cursor];
                    if (runtime_->sweep && runtime_->indexed_days) {
                        try {
                            runtime_->history.groups.link(runtime_->current_day, session.sleep_day);
                            if (session.has_clock_provenance)
                                runtime_->history.groups.link(session.raw_sleep_day, session.sleep_day);
                            if (runtime_->inputs)
                                runtime_->dirty_group(runtime_->history.groups.group(session.sleep_day));
                        } catch (const std::bad_alloc &) {
                            fail("night_catalog_month_links_alloc_failed", true);
                            return true;
                        }
                    }
                    // A later Summary can first mention the raw date after we
                    // have already inspected its corrected EDF directory.
                    if (runtime_->sweep && !runtime_->target.directory_day.valid() &&
                        runtime_->indexed_days && runtime_->history.usable && session.has_clock_provenance &&
                        session.raw_sleep_day != session.sleep_day) {
                        try { runtime_->history.clock_days.set(session.raw_sleep_day, true); }
                        catch (const std::bad_alloc &) { runtime_->history.usable = false; }
                    }
                    if (runtime_->sweep && session.has_clock_provenance &&
                        session.raw_sleep_day != session.sleep_day && runtime_->needs_raw_window(session.raw_sleep_day)) {
                        const auto window = session.raw_therapy_window.valid()
                            ? session.raw_therapy_window : session.raw_segment_window;

                        if (window.valid()) {
                            try {
                                runtime_->raw_edf_sessions.push_back({session.raw_sleep_day, window});
                            } catch (const std::bad_alloc &) {
                                fail("night_catalog_raw_clock_alloc_failed", true);
                                return true;
                            }
                        }
                    }

                    ++runtime_->build_cursor;
                }
            } else {
                runtime_->build_cursor = 0;
                runtime_->phase = NightCatalogRefreshRuntime::Phase::SortDays;
            }
            return true;

        case NightCatalogRefreshRuntime::Phase::SortDays:
            if (runtime_->sort.poll(runtime_->build_sessions,
                                    runtime_->edf_session_count,
                                    [](const NightCatalogEdfSessionInput &a,
                                       const NightCatalogEdfSessionInput &b) {
                                        return a.sleep_day < b.sleep_day;
                                    })) {
                runtime_->sort.reset();
                runtime_->day_begin = runtime_->day_end = 0;
                runtime_->phase = NightCatalogRefreshRuntime::Phase::CollectDayBounds;
            }
            return true;

        case NightCatalogRefreshRuntime::Phase::CollectDayBounds: {
            if (runtime_->day_begin == runtime_->edf_session_count) {
                runtime_->phase = NightCatalogRefreshRuntime::Phase::StartBuild;
                return true;
            }

            const auto &first = runtime_->build_sessions[runtime_->day_begin];
            if (runtime_->day_begin == runtime_->day_end) {
                runtime_->day_start_ms = first.day_start_ms;
                runtime_->day_end_ms = first.day_end_ms;
            }

            size_t budget = 32;
            while (runtime_->day_end < runtime_->edf_session_count && budget-- > 0) {
                const auto &session = runtime_->build_sessions[runtime_->day_end];
                if (session.sleep_day != first.sleep_day) break;
                runtime_->day_start_ms = std::min(
                    runtime_->day_start_ms,
                    std::min(session.day_start_ms, session.display_window.start_ms));
                runtime_->day_end_ms = std::max(
                    runtime_->day_end_ms,
                    std::max(session.day_end_ms, session.display_window.end_ms));
                ++runtime_->day_end;
            }

            if (runtime_->day_end == runtime_->edf_session_count ||
                runtime_->build_sessions[runtime_->day_end].sleep_day !=
                    first.sleep_day) {
                runtime_->build_cursor = runtime_->day_begin;
                runtime_->phase = NightCatalogRefreshRuntime::Phase::ApplyDayBounds;
            }
            return true;
        }

        case NightCatalogRefreshRuntime::Phase::ApplyDayBounds: {
            size_t budget = 32;
            while (runtime_->build_cursor < runtime_->day_end && budget-- > 0) {
                auto &session = runtime_->build_sessions[runtime_->build_cursor++];
                session.day_start_ms = runtime_->day_start_ms;
                session.day_end_ms = runtime_->day_end_ms;
            }

            if (runtime_->build_cursor == runtime_->day_end) {
                runtime_->day_begin = runtime_->day_end;
                runtime_->phase = NightCatalogRefreshRuntime::Phase::CollectDayBounds;
            }
            return true;
        }

        case NightCatalogRefreshRuntime::Phase::StartBuild: {
            const auto day = runtime_->target.valid()
                ? runtime_->target.sleep_day : runtime_->current_day;
            const auto *previous = runtime_->previous_catalog
                ? runtime_->previous_catalog->find(day) : nullptr;

            if (previous &&
                ((runtime_->target.directory_day.valid() && (previous->source_flags & NIGHT_CATALOG_SOURCE_SUMMARY_FALLBACK)) ||
                 ((runtime_->fallback_record_count || runtime_->empty_fallback_day == day) && !runtime_->edf_session_count &&
                  retain_unobserved_summary(*runtime_, *previous)))) {
                const auto single = NightCatalogBuilder::select_night(*runtime_->previous_catalog, day);
                runtime_->recovered_summary = single
                    ? NightCatalogSummarySnapshot::from_catalog(*single) : nullptr;
                if (!runtime_->recovered_summary || runtime_->recovered_summary->size() != 1) {
                    fail("night_catalog_summary_preserve_failed", true);
                    return true;
                }
            }

            if (runtime_->saved_day() && !runtime_->edf_session_count && !runtime_->fallback_record_count) {
                if (!load_previous_sources(*runtime_, day, status_.generation, error)) {
                    if (!error) return false;
                    const auto &loaded = runtime_->previous_source_loader.status();
                    if (!loaded.unusable_sources()) {
                        fail(error, true);
                        return true;
                    }

                    if (strcmp(loaded.error, "read_not_found") != 0) set_warning(status_, loaded.error);
                    error = nullptr;
                } else {
                    const auto &saved = *runtime_->previous_sources;
                    const auto *night = saved.find(day);
                    constexpr unsigned summary_flags = NIGHT_CATALOG_SOURCE_SUMMARY_FALLBACK |
                        NIGHT_CATALOG_SOURCE_SUMMARY_EXPIRED;
                    if (night && !(night->source_flags & ~summary_flags) && !night->unresolved_history &&
                        NightCatalogSummarySnapshot::expirable_summary_history(*night)) {
                        runtime_->recovered_summary = NightCatalogSummarySnapshot::from_catalog(saved);
                        if (!runtime_->recovered_summary || runtime_->recovered_summary->size() != 1) {
                            fail("night_catalog_summary_preserve_failed", true);
                            return true;
                        }
                    }
                }
            }

            const auto *record = runtime_->archived_day(day);
            auto observed = std::move(runtime_->pending_session_summary);
            const bool fresh_observation = bool(observed);
            if ((observed || record) && !runtime_->edf_session_count && !runtime_->recovered_summary) {
                if (!observed) observed = std::move(runtime_->verified_summary);
                if (!observed) {
                    try {
                        if (!runtime_->record_cursor)
                            runtime_->record_cursor = std::allocate_shared<SummaryArchive::Cursor>(
                                LargeAllocator<SummaryArchive::Cursor>());
                        auto &cursor = *runtime_->record_cursor;
                        const auto result = runtime_->archive_owner->visit_committed_days(cursor, nullptr, nullptr, day);
                        if (result == SummaryArchive::VisitResult::Waiting) return true;
                        if (result != SummaryArchive::VisitResult::Ready && !cursor.damaged) {
                            fail("night_catalog_summary_read_failed", true);
                            return true;
                        }
                        observed = std::move(cursor.record_bytes);
                        runtime_->record_cursor.reset();
                    } catch (const std::bad_alloc &) {
                        fail("night_catalog_summary_alloc_failed", true);
                        return true;
                    }
                    if (!observed) {
                        runtime_->cacheable_listing = false;
                        set_warning(status_, "night_catalog_summary_unavailable");
                    }
                }

                struct Parsed {
                    std::shared_ptr<const NightCatalogSummarySnapshot> snapshot;
                    bool attempted = false;
                    const EdfSessionMetadata *ended = nullptr;
                } parsed;
                if (runtime_->target.valid()) {
                    for (size_t i = 0; i < runtime_->session_metadata_count; ++i) {
                        const auto &entry = runtime_->session_metadata[i];
                        const auto &meta = entry.metadata;
                        if (entry.decoded && meta.finalized && meta.canonical_sleep_day == day &&
                            (!parsed.ended || meta.raw_therapy_end_ms > parsed.ended->raw_therapy_end_ms))
                            parsed.ended = &meta;
                    }
                }
                const auto parse = [](void *context, const ReportSummaryRecord &raw) {
                    auto &p = *static_cast<Parsed *>(context);
                    if (p.ended && !edf_str_summary_contains_session(raw, p.ended->canonical_sleep_day.epoch_days(),
                            p.ended->raw_therapy_start_ms, p.ended->raw_therapy_end_ms,
                            p.ended->timezone_offset_minutes)) return true;
                    p.attempted = true;
                    p.snapshot = NightCatalogSummarySnapshot::build(&raw, 1);
                    return p.snapshot != nullptr;
                };
                const bool decoded = observed && (!runtime_->target.valid() || !fresh_observation || parsed.ended) && report_parse_summary_records(
                    observed->data(), observed->size(),
                    parse, &parsed, nullptr, 0);
                if (parsed.attempted && !parsed.snapshot) {
                    fail("night_catalog_summary_alloc_failed", true);
                    return true;
                }
                if (decoded && parsed.snapshot && parsed.snapshot->size() == 1 &&
                    parsed.snapshot->first()->sleep_day == day)
                    runtime_->recovered_summary = std::move(parsed.snapshot);
                else set_warning(status_, "night_catalog_archived_summary_invalid");
            }
            bool fresh_str = false;
            for (size_t i = 0; i < runtime_->str_record_count; ++i) {
                fresh_str |= runtime_->str_records[i].record.sleep_day == day;
            }

            if (runtime_->edf_session_count && !fresh_str && previous && previous->sources_external &&
                (previous->source_flags & NIGHT_CATALOG_SOURCE_STR) &&
                !load_previous_sources(*runtime_, day, status_.generation, error)) {
                if (error) fail(error, true);
                return error != nullptr;
            }

            if (!begin_catalog_build(*runtime_, error)) {
                const auto status = runtime_->builder.status();
                fail(error ? error : status.detail, error || status.retryable());
            } else {
                runtime_->phase = NightCatalogRefreshRuntime::Phase::Build;
            }
            return true;
        }

        case NightCatalogRefreshRuntime::Phase::Build: {
            runtime_->builder.poll();
            if (runtime_->builder.active()) return true;

            const auto status = runtime_->builder.status();
            runtime_->building_catalog = runtime_->builder.take_result();
            if (!runtime_->building_catalog) {
                fail(status.detail[0] ? status.detail : "night_catalog_build_failed",
                     status.retryable());
                return true;
            }

            const size_t excluded = status.invalid_fallback_records + status.isolated_fallback_records;
            if (excluded > 0) {
                const uint32_t skipped = static_cast<uint32_t>(std::min(
                    excluded, static_cast<size_t>(UINT32_MAX)));
                status_.files_skipped += skipped;
                status_.files_indexed = status_.files_indexed > skipped
                                            ? status_.files_indexed - skipped
                                            : 0;
            }
            if (status.invalid_fallback_records > 0) set_warning(status_, "night_catalog_fallback_invalid");

            runtime_->builder.reset();
            runtime_->build_cursor = 0;
            runtime_->phase = NightCatalogRefreshRuntime::Phase::Preserve;
            return true;
        }

        case NightCatalogRefreshRuntime::Phase::Preserve: {
            if (!runtime_->previous_catalog ||
                runtime_->build_cursor != 0) {
                if (!runtime_->preserve_day.valid()) {
                    runtime_->phase = NightCatalogRefreshRuntime::Phase::Merge;
                } else if (runtime_->indexed_days) {
                    // There is no replacement for this row. Its accepted
                    // month still owns it, even if its description is unreadable.
                    runtime_->finish_history_day(status_);
                    runtime_->clear_sources();
                    runtime_->current_day = {};
                    runtime_->phase = NightCatalogRefreshRuntime::Phase::NextNight;
                } else if (!runtime_->builder.begin_merge(
                               *runtime_->building_catalog, *runtime_->previous_catalog,
                               &runtime_->preserve_day, 1)) {
                    fail("night_catalog_previous_night_preserve_failed", true);
                } else {
                    runtime_->phase = NightCatalogRefreshRuntime::Phase::WaitMerge;
                }
                return true;
            }

            // Preserve inaccessible external fallback history, not a partial rebuild.
            const auto *previous = runtime_->previous_catalog->find(
                runtime_->sweep ? runtime_->current_day : runtime_->target.sleep_day);
            ++runtime_->build_cursor;
            if (!previous) return true;

            const auto *rebuilt = runtime_->building_catalog->find(previous->sleep_day);
            if (runtime_->empty_fallback_day == previous->sleep_day && rebuilt &&
                (rebuilt->source_flags & (NIGHT_CATALOG_SOURCE_SUMMARY_FALLBACK | NIGHT_CATALOG_SOURCE_EDF))) {
                return true;
            }
            if (!rebuilt && retain_unobserved_summary(*runtime_, *previous)) {
                runtime_->preserve_day = previous->sleep_day;
                ++status_.preserved_nights;
                return true;
            }
            if (!(previous->source_flags & NIGHT_CATALOG_SOURCE_SPOOL_FALLBACK)) return true;

            if (rebuilt && (rebuilt->source_flags & NIGHT_CATALOG_SOURCE_TIME_CONFLICT)) {
                // The source is present but quarantined, not lost. Its file
                // remains protected; retaining it here would undo isolation.
                return true;
            }
            if (rebuilt &&
                (rebuilt->source_flags & NIGHT_CATALOG_SOURCE_SPOOL_FALLBACK) != 0) {
                return true;
            }

            if (runtime_->target.valid()) {
                fail("night_catalog_previous_fallback_unavailable", true);
                return true;
            }

            runtime_->preserve_day = previous->sleep_day;
            ++status_.preserved_nights;
#ifdef ARDUINO
            char day[9] = {};
            char path[AC_STORAGE_PATH_MAX] = {};
            previous->sleep_day.format_yyyymmdd(day, sizeof(day));
            report_fallback_artifact_path(previous->sleep_day, path, sizeof(path));

            Log::logf(CAT_REPORT, LOG_DEBUG,
                      "catalog kept previous night=%s unavailable_fallback=%s", day, path);
#endif
            return true;
        }

        case NightCatalogRefreshRuntime::Phase::Merge: {
            if (runtime_->target.valid()) {
                if (!runtime_->previous_catalog) {
                    fail("night_catalog_target_base_missing");
                    return true;
                }
                if (!runtime_->building_catalog->find(runtime_->target.sleep_day)) {
                    if (runtime_->archive_unavailable) {
                        fail("night_catalog_summary_unavailable");
                        return true;
                    }
                    // A new, finalized short capture can contain only headers.
                    // Never classify loss of an existing night's sources this way.
                    bool finalized_capture = false;
                    for (size_t i = 0; i < runtime_->session_metadata_count; ++i) {
                        const auto &entry = runtime_->session_metadata[i];
                        finalized_capture |= entry.decoded && entry.metadata.finalized &&
                            entry.metadata.canonical_sleep_day == runtime_->target.sleep_day;
                    }

                    if (runtime_->building_catalog->size() == 0 &&
                        !runtime_->previous_catalog->find(runtime_->target.sleep_day) &&
                        finalized_capture && status_.empty_numeric_files > 0 &&
                        status_.recorded_numeric_files == 0 &&
                        status_.files_skipped == 0 && !status_.warning[0]) {
                        reset_transient();
                        runtime_->phase = NightCatalogRefreshRuntime::Phase::Idle;
                        status_.state = NightCatalogRefreshState::NoCompleteRecords;
                        return true;
                    }

                    fail(runtime_->building_catalog->size() == 0
                             ? "night_catalog_target_empty"
                             : "night_catalog_target_day_mismatch");
                    return true;
                }

                if (!runtime_->builder.begin_merge(*runtime_->previous_catalog,
                                                   *runtime_->building_catalog,
                                                   &runtime_->target.sleep_day, 1)) {
                    fail("night_catalog_target_merge_failed", true);
                } else {
                    runtime_->phase = NightCatalogRefreshRuntime::Phase::WaitMerge;
                }
                return true;
            }

            runtime_->phase = NightCatalogRefreshRuntime::Phase::Publish;
            return true;
        }

        case NightCatalogRefreshRuntime::Phase::WaitMerge: {
            runtime_->builder.poll();
            if (runtime_->builder.active()) return true;

            auto merged = runtime_->builder.take_result();
            if (!merged) {
                fail(runtime_->target.valid()
                         ? "night_catalog_target_merge_failed"
                         : "night_catalog_previous_night_preserve_failed",
                     true);
                return true;
            }

            runtime_->builder.reset();
            runtime_->building_catalog = std::move(merged);
            runtime_->phase = NightCatalogRefreshRuntime::Phase::Publish;
            return true;
        }

        case NightCatalogRefreshRuntime::Phase::Publish:
            if (runtime_->sweep) {
                runtime_->pending_night = std::move(runtime_->building_catalog);
                runtime_->pending_historical_only = runtime_->recovered_summary && !runtime_->edf_session_count &&
                    !runtime_->fallback_record_count && (runtime_->saved_day() || runtime_->archived_day(runtime_->current_day));
                if (runtime_->saved_day() && runtime_->recovered_summary && runtime_->pending_night->size())
                    runtime_->pending_saved_sources = std::move(runtime_->previous_sources);

                runtime_->clear_sources();
                runtime_->current_day = {};
                if (runtime_->pending_night->size() == 0) {
                    runtime_->finish_history_day(status_);
                    runtime_->pending_night.reset();
                    runtime_->phase = NightCatalogRefreshRuntime::Phase::NextNight;
                } else {
                    runtime_->phase = NightCatalogRefreshRuntime::Phase::WaitNight;
                    status_.state = NightCatalogRefreshState::Staging;
                }
                return true;
            }

            published_ = std::move(runtime_->building_catalog);
            status_.state = NightCatalogRefreshState::Ready;
            status_.sessions = static_cast<uint32_t>(
                std::min(published_->size(), static_cast<size_t>(UINT32_MAX)));
            status_.current_path[0] = '\0';
            status_.error[0] = '\0';
            status_.retryable = false;
            reset_transient();
            runtime_->phase = NightCatalogRefreshRuntime::Phase::Ready;
            return true;
    }
    return false;
}

void NightCatalogRefreshService::cancel() {
    if (!runtime_) return;

    if (runtime_->scan_ticket.valid() ||
        runtime_->source_read.ticket.valid()) {
        runtime_->phase = NightCatalogRefreshRuntime::Phase::Cancelling;
        status_.state = NightCatalogRefreshState::Cancelling;
        status_.retryable = false;
        status_.current_path[0] = '\0';
        status_.error[0] = '\0';
        (void)poll_cancel();
        return;
    }

    reset_transient();
    runtime_->phase = published_ ? NightCatalogRefreshRuntime::Phase::Ready
                                 : NightCatalogRefreshRuntime::Phase::Idle;
    status_.state = published_ ? NightCatalogRefreshState::Ready
                               : NightCatalogRefreshState::Idle;
    status_.retryable = false;
    status_.current_path[0] = '\0';
    status_.error[0] = '\0';
}

}  // namespace aircannect
