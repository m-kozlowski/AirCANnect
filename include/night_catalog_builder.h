#pragma once

#include <stddef.h>
#include <stdint.h>

#include <memory>

#include "night_catalog.h"
#include "night_str_record.h"
#include "report_daily_metrics.h"

namespace aircannect {

class LargeByteBuffer;
struct ReportFallbackArtifactView;

struct NightCatalogSourceFileInput {
    NightCatalogFileKind kind = NightCatalogFileKind::Brp;
    const char *path = nullptr;
    NightCatalogSourceCoverage coverage;

    uint64_t file_size = 0;
    int64_t last_write_ms = 0;
    uint64_t data_offset = 0;
    uint64_t data_size = 0;
    uint64_t identity = 0;
    int64_t record_start_ms = 0;

    uint32_t header_size = 0;
    uint32_t record_size = 0;
    uint32_t record_duration_ms = 0;
    uint32_t complete_records = 0;

    const EdfReportSignalLayout *signal_layouts = nullptr;
    size_t signal_layout_count = 0;
    uint64_t provenance_identity = 0;
};

struct NightCatalogEdfSessionInput {
    NightCatalogEdfSessionInput() = default;
    NightCatalogEdfSessionInput(
        SleepDayId sleep_day_value,
        int64_t day_start_value,
        int64_t day_end_value,
        NightCatalogTimeRange display_window_value,
        const NightCatalogSourceFileInput *files_value,
        size_t file_count_value)
        : sleep_day(sleep_day_value),
          day_start_ms(day_start_value),
          day_end_ms(day_end_value),
          display_window(display_window_value),
          files(files_value),
          file_count(file_count_value) {}

    SleepDayId sleep_day;
    int64_t day_start_ms = 0;
    int64_t day_end_ms = 0;
    NightCatalogTimeRange display_window;
    const NightCatalogSourceFileInput *files = nullptr;
    size_t file_count = 0;

    SleepDayId raw_sleep_day;
    NightCatalogTimeRange raw_segment_window;
    NightCatalogTimeRange raw_therapy_window;
    bool has_clock_provenance = false;
    bool active_capture = false;
};

struct NightCatalogStrInput {
    NightStrRecord record;
    const char *path = nullptr;
    uint64_t file_size = 0;
    int64_t last_write_ms = 0;
    uint64_t record_offset = 0;
    uint32_t record_size = 0;
};

struct NightCatalogSummaryInput {
    SleepDayId sleep_day;
    int64_t day_start_ms = 0;
    int64_t day_end_ms = 0;
    const NightCatalogTimeRange *sessions = nullptr;
    size_t session_count = 0;
    ReportDailyMetrics metrics;
    uint64_t identity = 0;
    int32_t timezone_offset_minutes = 0;
    bool timezone_offset_valid = false;
    bool expired = false;
    bool time_conflict = false;
};

struct NightCatalogFallbackSectionInput {
    ReportFallbackSectionKind kind = ReportFallbackSectionKind::Series;
    ReportSourceId source = ReportSourceId::Summary;
    ReportSignalId signal = ReportSignalId::Invalid;
    uint8_t event_mask = 0;
    uint32_t payload_schema = 0;
    uint32_t record_count = 0;
    uint32_t sample_interval_ms = 0;
    NightCatalogTimeRange coverage;
    uint64_t data_offset = 0;
    uint32_t data_size = 0;
    uint32_t data_crc32 = 0;
};

struct NightCatalogFallbackInput {
    SleepDayId sleep_day;
    int64_t day_start_ms = 0;
    int64_t day_end_ms = 0;
    const NightCatalogTimeRange *sessions = nullptr;
    size_t session_count = 0;
    const char *path = nullptr;
    uint64_t file_size = 0;
    int64_t last_write_ms = 0;
    uint64_t identity = 0;
    uint32_t metadata_bytes = 0;
    const NightCatalogFallbackSectionInput *sections = nullptr;
    size_t section_count = 0;
    int32_t time_adjust_ms = 0;
    int32_t source_timezone_offset_minutes = 0;
    int32_t resolved_timezone_offset_minutes = 0;
    bool source_timezone_offset_valid = false;
    bool resolved_timezone_offset_valid = false;
    bool coordinates_are_resolved = false;
    bool retain_with_edf = false;
    bool local_history = false;
    bool time_conflict = false;
};

// Accepted EDF clock provenance needed to match summaries for another day.
struct NightCatalogRawEdfSessionInput {
    SleepDayId sleep_day;
    NightCatalogTimeRange window;
};

struct NightCatalogBuildInput {
    const NightCatalogEdfSessionInput *edf_sessions = nullptr;
    size_t edf_session_count = 0;
    const NightCatalogRawEdfSessionInput *raw_edf_sessions = nullptr;
    size_t raw_edf_session_count = 0;
    const NightCatalogStrInput *str_records = nullptr;
    size_t str_record_count = 0;
    // Accepted history supplies STR only when this refresh has no new record.
    const NightCatalog *retained_str_catalog = nullptr;
    const NightCatalogSummaryInput *summary_records = nullptr;
    size_t summary_record_count = 0;
    const NightCatalogFallbackInput *fallback_records = nullptr;
    size_t fallback_record_count = 0;
};

enum class NightCatalogBuildFailure : uint8_t {
    None,
    InvalidInput,
    AllocationFailed,
    InvariantViolation,
};

struct NightCatalogBuildStatus {
    NightCatalogBuildFailure failure = NightCatalogBuildFailure::None;
    const char *detail = "";
    size_t invalid_fallback_records = 0;
    size_t isolated_fallback_records = 0;

    bool retryable() const {
        return failure == NightCatalogBuildFailure::AllocationFailed;
    }
};

class NightCatalogBuilder {
    enum class Projection { Index, RevisionIndex, Night, Upsert, WithoutNight, ApplyChanges };

public:
    NightCatalogBuilder() = default;
    ~NightCatalogBuilder();
    NightCatalogBuilder(const NightCatalogBuilder &) = delete;
    NightCatalogBuilder &operator=(const NightCatalogBuilder &) = delete;

    // Input arrays remain borrowed until completion or reset. Each poll handles
    // one input record, one output night, or a bounded sort batch.
    bool begin(const NightCatalogBuildInput &input);
    // Merge selected days in descending order. Catalogs and days are borrowed.
    bool begin_merge(const NightCatalog &catalog, const NightCatalog &replacement,
                     const SleepDayId *days, size_t day_count);
    // Only the listed dates are authoritative; a listed date absent in
    // replacement is an explicit removal, not a cache miss.
    bool begin_changes(const NightCatalog &catalog, const NightCatalog &replacement,
                       const SleepDayId *days, size_t day_count);

    // Collect unordered compact nights into months; pack each month on finish.
    bool begin_index();
    // Accept exactly one night. Its ownership order is resolved at finish.
    bool append_index(const NightCatalog &night_catalog);
    bool finish_index();

    bool poll();
    bool active() const;
    void reset();
    const NightCatalogBuildStatus &status() const { return status_; }
    std::shared_ptr<const NightCatalog> take_result();

    // Synchronous convenience for the existing single-night callers.
    static std::shared_ptr<const NightCatalog> build(
        const NightCatalogBuildInput &input,
        NightCatalogBuildStatus *status = nullptr);

    // Retain descriptive state while externalizing every record's sources.
    static std::shared_ptr<const NightCatalog> index(
        const NightCatalog &catalog, bool revision_sources = false);
    // Preserve the selected record's full or external source state.
    static std::shared_ptr<const NightCatalog> select_night(
        const NightCatalog &catalog,
        SleepDayId sleep_day);

    // Explicit repair of a classified legacy AS11 night; UTC stays unchanged.
    static std::shared_ptr<const NightCatalog> repair_date(
        const NightCatalog &catalog, SleepDayId old_day);
    static std::shared_ptr<const NightCatalog> without_night(
        const NightCatalog &catalog, SleepDayId day);

    // Replace only sleep_day; other days in replacement are ignored.
    static std::shared_ptr<const NightCatalog> upsert_night(
        const NightCatalog &catalog,
        const NightCatalog &replacement,
        SleepDayId sleep_day);
    static std::shared_ptr<const NightCatalog> replace_fallback(
        const NightCatalog &catalog,
        const char *path,
        const std::shared_ptr<const LargeByteBuffer> &artifact,
        int64_t last_write_ms = 0);

    // Restore physical coverage without reading the sample payload.
    static std::shared_ptr<const NightCatalog> restore_fallback(
        const NightCatalog &catalog,
        const char *path,
        const ReportFallbackArtifactView &artifact,
        int64_t last_write_ms = 0);

private:
    struct Runtime;
    struct ProjectionRuntime;
    struct IndexRuntime;
    bool fail_index(NightCatalogBuildFailure failure, const char *detail);
    bool begin_projection(const NightCatalog &catalog, Projection projection,
                          SleepDayId sleep_day, const NightCatalog *replacement,
                          const SleepDayId *days, size_t day_count);

    static std::shared_ptr<const NightCatalog> project(
        const NightCatalog &catalog,
        Projection projection,
        SleepDayId sleep_day,
        const NightCatalog *replacement = nullptr);

    Runtime *runtime_ = nullptr;
    ProjectionRuntime *projection_ = nullptr;
    IndexRuntime *index_runtime_ = nullptr;
    NightCatalogBuildStatus status_;
};

}  // namespace aircannect
