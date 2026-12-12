#pragma once

#include <stddef.h>
#include <stdint.h>

#include <memory>
#include <vector>

#include "large_allocator.h"
#include "edf_report_catalog.h"
#include "report_artifact_key.h"
#include "report_therapy_settings.h"
#include "report_daily_statistics.h"

namespace aircannect {

static constexpr uint16_t NIGHT_CATALOG_NO_SESSION = UINT16_MAX;
static constexpr uint16_t NIGHT_CATALOG_SOURCE_REVISION_POLICY = 6;
static constexpr uint16_t NIGHT_CATALOG_EDF_DERIVATION_POLICY = 1;

enum class NightCatalogFileKind : uint8_t {
    Brp,
    Pld,
    Sa2,
    Eve,
    Csl,
    Str,
    Tcv,
};

enum class NightCatalogMetric : uint8_t {
    Ahi,
    ObstructiveApneaIndex,
    CentralApneaIndex,
    UnknownApneaIndex,
    HypopneaIndex,
    ArousalIndex,
    MaskPressure50,
    Leak50,
    DurationMinutes,
    MaskPressure95,
    Leak95,
    MinuteVentilation50,
    MinuteVentilation95,
    RespiratoryRate50,
    RespiratoryRate95,
    TidalVolume50,
    TidalVolume95,
    Spo2Median,
    Spo2ThresholdMinutes,
    CsrMinutes,
    Count,
};
static_assert(static_cast<uint8_t>(NightCatalogMetric::Count) <= 32,
              "night catalog metric mask is 32 bits");

enum class NightCatalogMetricSource : uint8_t {
    None,
    Str,
    Summary,
};

enum NightCatalogSourceFlag : uint8_t {
    NIGHT_CATALOG_SOURCE_EDF = 1u << 0,
    NIGHT_CATALOG_SOURCE_STR = 1u << 1,
    NIGHT_CATALOG_SOURCE_SUMMARY_FALLBACK = 1u << 2,
    NIGHT_CATALOG_SOURCE_SPOOL_FALLBACK = 1u << 3,
    NIGHT_CATALOG_SOURCE_SUMMARY_EXPIRED = 1u << 4,
    NIGHT_CATALOG_SOURCE_ACTIVE_CAPTURE = 1u << 5,
    NIGHT_CATALOG_SOURCE_LOCAL_HISTORY = 1u << 6,
    NIGHT_CATALOG_SOURCE_TIME_CONFLICT = 1u << 7,
};

struct NightCatalogTimeRange {
    int64_t start_ms = 0;
    int64_t end_ms = 0;

    bool valid() const { return end_ms > start_ms; }
};

inline NightCatalogTimeRange night_catalog_intersection(
    const NightCatalogTimeRange &lhs, const NightCatalogTimeRange &rhs) {
    return {
        lhs.start_ms > rhs.start_ms ? lhs.start_ms : rhs.start_ms,
        lhs.end_ms < rhs.end_ms ? lhs.end_ms : rhs.end_ms,
    };
}

struct NightCatalogMetrics {
    uint32_t valid_mask = 0;
    uint32_t str_mask = 0;
    uint32_t summary_mask = 0;

    float ahi = 0.0f;
    float obstructive_apnea_index = 0.0f;
    float central_apnea_index = 0.0f;
    float unknown_apnea_index = 0.0f;
    float hypopnea_index = 0.0f;
    float arousal_index = 0.0f;
    float mask_pressure_50_cm_h2o = 0.0f;
    float leak_50_l_min = 0.0f;
    uint32_t duration_min = 0;
    float mask_pressure_95_cm_h2o = 0.0f;
    float leak_95_l_min = 0.0f;
    float minute_ventilation_50_l_min = 0.0f;
    float minute_ventilation_95_l_min = 0.0f;
    float respiratory_rate_50_bpm = 0.0f;
    float respiratory_rate_95_bpm = 0.0f;
    float tidal_volume_50_l = 0.0f;
    float tidal_volume_95_l = 0.0f;
    float spo2_median_percent = 0.0f;
    uint32_t spo2_threshold_minutes = 0;
    uint32_t csr_minutes = 0;

    bool has(NightCatalogMetric metric) const;
    NightCatalogMetricSource source(NightCatalogMetric metric) const;
};

struct NightCatalogSourceCoverage {
    NightCatalogTimeRange range;
    uint32_t primary_signal_mask = 0;
    uint32_t fallback_signal_mask = 0;
};

struct NightCatalogSourceFile {
    NightCatalogFileKind kind = NightCatalogFileKind::Brp;
    uint32_t path_offset = 0;
    uint16_t path_length = 0;
    uint16_t session_index = 0;
    uint32_t coverage_offset = 0;
    uint16_t coverage_count = 0;
    uint32_t signal_layout_offset = 0;
    uint16_t signal_layout_count = 0;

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
};

struct NightCatalogFallbackSection {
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

struct NightCatalogFallbackFile {
    uint32_t path_offset = 0;
    uint16_t path_length = 0;
    uint32_t section_offset = 0;
    uint16_t section_count = 0;
    uint64_t file_size = 0;
    int64_t last_write_ms = 0;
    uint64_t identity = 0;
    uint32_t metadata_bytes = 0;
    int32_t time_adjust_ms = 0;
};

struct NightCatalogRecord {
    SleepDayId sleep_day;
    SourceRevision source_revision;
    int64_t day_start_ms = 0;
    int64_t day_end_ms = 0;

    uint32_t session_offset = 0;
    uint16_t session_count = 0;
    uint32_t mask_window_offset = 0;
    uint16_t mask_window_count = 0;
    uint32_t file_offset = 0;
    uint16_t file_count = 0;
    uint32_t fallback_file_offset = 0;
    uint16_t fallback_file_count = 0;

    uint8_t source_flags = 0;
    bool local_source_available() const {
        return source_flags & (NIGHT_CATALOG_SOURCE_EDF | NIGHT_CATALOG_SOURCE_SPOOL_FALLBACK |
                               NIGHT_CATALOG_SOURCE_LOCAL_HISTORY);
    }
    // Source tables are unloaded, not known to be absent.
    bool sources_external = false;
    // Set by the monthly index reader, never taken from the v9 wire flags.
    bool revision_sources = false;
    bool unresolved_history = false;
    uint64_t summary_identity = 0;
    int32_t timezone_offset_minutes = 0;
    bool timezone_offset_valid = false;
    NightCatalogMetrics metrics;
    ReportTherapySettings settings;
    ReportDailyStatistics statistics;
};

class NightCatalogBuilder;
class NightCatalogFileCodec;
class NightCatalogFileDecoder;
struct ReportDailyMetrics;

void night_catalog_copy_metrics(const NightCatalogMetrics &source,
                                NightCatalogMetricSource selected,
                                ReportDailyMetrics &target);

class NightCatalog : public std::enable_shared_from_this<NightCatalog> {
public:
    ~NightCatalog();

    NightCatalog(const NightCatalog &) = delete;
    NightCatalog &operator=(const NightCatalog &) = delete;

    size_t size() const { return record_count_; }
    size_t storage_bytes() const { return storage_bytes_; }
    size_t time_conflict_nights() const { return time_conflict_nights_; }
    size_t unresolved_history_nights() const { return unresolved_history_nights_; }

    const NightCatalogRecord *record(size_t index) const;
    const NightCatalogRecord *contiguous_records(size_t index, size_t &count) const;
    const NightCatalogRecord *find(SleepDayId sleep_day, size_t *index = nullptr) const;
    const NightCatalogTimeRange *sessions(const NightCatalogRecord &record,
                                          size_t &count) const;
    const NightCatalogTimeRange *mask_windows(
        const NightCatalogRecord &record,
        size_t &count) const;
    const NightCatalogSourceFile *files(const NightCatalogRecord &record,
                                        size_t &count) const;
    const NightCatalogSourceCoverage *coverage(
        const NightCatalogSourceFile &file,
        size_t &count) const;
    const EdfReportSignalLayout *signal_layouts(
        const NightCatalogSourceFile &file,
        size_t &count) const;
    const char *path(const NightCatalogSourceFile &file) const;
    const NightCatalogFallbackFile *fallback_files(
        const NightCatalogRecord &record,
        size_t &count) const;
    const NightCatalogFallbackSection *fallback_sections(
        const NightCatalogFallbackFile &file,
        size_t &count) const;
    const char *path(const NightCatalogFallbackFile &file) const;

private:
    struct Block {
        std::shared_ptr<const NightCatalog> owner;
        size_t first_record = 0;
    };

    NightCatalog() = default;
    static std::shared_ptr<NightCatalog> create();

    void summarize();
    bool append_block(std::shared_ptr<const NightCatalog> block);
    const NightCatalog *record_owner(SleepDayId day, size_t *first = nullptr) const;
    template <typename File>
    const NightCatalog *file_owner(const File &file) const;

    bool allocate(size_t record_count,
                  size_t session_count,
                  size_t mask_window_count,
                  size_t file_count,
                  size_t coverage_count,
                  size_t signal_layout_count,
                  size_t fallback_file_count,
                  size_t fallback_section_count,
                  size_t path_bytes);

    // A root shares immutable month blocks. A leaf owns contiguous tables.
    std::vector<Block, LargeAllocator<Block>> blocks_;
    uint8_t *storage_ = nullptr;
    size_t storage_bytes_ = 0;
    NightCatalogRecord *records_ = nullptr;
    NightCatalogTimeRange *sessions_ = nullptr;
    NightCatalogTimeRange *mask_windows_ = nullptr;
    NightCatalogSourceFile *files_ = nullptr;
    NightCatalogSourceCoverage *coverage_ = nullptr;
    EdfReportSignalLayout *signal_layouts_ = nullptr;
    NightCatalogFallbackFile *fallback_files_ = nullptr;
    NightCatalogFallbackSection *fallback_sections_ = nullptr;
    char *paths_ = nullptr;
    size_t record_count_ = 0;
    size_t session_count_ = 0;
    size_t mask_window_count_ = 0;
    size_t file_count_ = 0;
    size_t coverage_count_ = 0;
    size_t signal_layout_count_ = 0;
    size_t fallback_file_count_ = 0;
    size_t fallback_section_count_ = 0;
    size_t path_bytes_ = 0;
    size_t time_conflict_nights_ = 0;
    size_t unresolved_history_nights_ = 0;

    friend class NightCatalogBuilder;
    friend class NightCatalogFileCodec;
    friend class NightCatalogFileDecoder;
    friend class NightCatalogStoreService;
};

uint32_t night_catalog_duration_minutes(
    const NightCatalog &catalog,
    const NightCatalogRecord &record);

}  // namespace aircannect
