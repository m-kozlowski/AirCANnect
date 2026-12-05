#pragma once

#include <memory>
#include <stddef.h>
#include <stdint.h>

#include "large_byte_buffer.h"
#include "night_catalog.h"
#include "report_records.h"
#include "report_sources.h"

namespace aircannect {

static constexpr const char *REPORT_FALLBACK_ARTIFACT_ROOT =
    "/aircannect/report/v8/fallback";

struct ReportFallbackSectionInput {
    ReportFallbackSectionKind kind = ReportFallbackSectionKind::Series;
    ReportSourceId source = ReportSourceId::Summary;
    ReportSignalId signal = ReportSignalId::Invalid;
    uint8_t event_mask = 0;
    uint32_t payload_schema = 0;
    uint32_t record_count = 0;
    uint32_t sample_interval_ms = 0;
    NightCatalogTimeRange coverage;
    const uint8_t *payload = nullptr;
    size_t payload_size = 0;
};

struct ReportFallbackSection {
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

struct ReportFallbackArtifactInfo {
    SleepDayId sleep_day;
    int64_t day_start_ms = 0;
    int64_t day_end_ms = 0;
    uint64_t content_identity = 0;
    uint32_t session_count = 0;
    uint32_t section_count = 0;
    size_t metadata_bytes = 0;
    size_t payload_bytes = 0;
    size_t total_bytes = 0;
    int32_t timezone_offset_minutes = 0;
    bool timezone_offset_valid = false;
    // Already mapped through capture provenance; never rebase using Summary.
    bool canonical_clock = false;
    bool legacy_day_conflict = false;
};

struct ReportFallbackArtifactView {
    ReportFallbackArtifactInfo info;
    // Set only by a complete metadata decode, never by header inspection.
    bool empty_acquisition = false;
    const uint8_t *session_bytes = nullptr;
    const uint8_t *section_bytes = nullptr;

    bool session(size_t index, NightCatalogTimeRange &out) const;
    bool section(size_t index, ReportFallbackSection &out) const;
    bool redundant_for(const NightCatalog &catalog) const;
};

class ReportFallbackArtifactCodec {
public:
    static constexpr uint16_t LegacyVersion = 5;
    static constexpr uint16_t SourceClockVersion = 6;
    static constexpr uint16_t Version = 8;
    static constexpr uint16_t CanonicalClockVersion = 7;
    static constexpr size_t HeaderBytes = 72;
    static constexpr size_t SessionBytes = 16;
    static constexpr size_t SectionBytes = 48;
    static constexpr size_t MaxSessions = 256;
    static constexpr size_t MaxSections = 128;
    static constexpr size_t MaxMetadataBytes =
        HeaderBytes + MaxSessions * SessionBytes +
        MaxSections * SectionBytes;
    static constexpr size_t MaxFileBytes = 4 * 1024 * 1024;

    static std::shared_ptr<const LargeByteBuffer> repair_date(
        const uint8_t *bytes, size_t length, const ReportFallbackArtifactInfo &accepted);

    static bool inspect_header(const uint8_t *header,
                               size_t header_length,
                               ReportFallbackArtifactInfo &info);
    static bool decode_metadata(const uint8_t *metadata,
                                size_t metadata_length,
                                ReportFallbackArtifactView &view);
    static std::shared_ptr<const LargeByteBuffer> encode(
        SleepDayId sleep_day,
        uint64_t identity,
        int64_t day_start_ms,
        int64_t day_end_ms,
        const NightCatalogTimeRange *sessions,
        size_t session_count,
        const ReportFallbackSectionInput *sections,
        size_t section_count,
        bool timezone_offset_valid = false,
        int32_t timezone_offset_minutes = 0);
};

class ReportFallbackArtifactBuilder {
public:
    bool begin(SleepDayId sleep_day,
               uint64_t identity,
               int64_t day_start_ms,
               int64_t day_end_ms,
               const NightCatalogTimeRange *sessions,
               size_t session_count,
               bool timezone_offset_valid = false,
               int32_t timezone_offset_minutes = 0,
               bool canonical_clock = false,
               bool external_payload = false);
    void reset();

    bool append_section(const ReportFallbackSectionInput &section);
    // External payloads are staged by the acquisition owner in section order.
    bool append_section_metadata(const ReportFallbackSectionInput &section);
    bool reserve_section(const ReportFallbackSectionInput &section,
                         uint8_t *&payload);
    bool commit_reserved_section();
    void discard_reserved_section();

    // External-payload mode returns metadata only, with final file offsets.
    std::shared_ptr<const LargeByteBuffer> finish();

private:
    bool accepts_section(const ReportFallbackSectionInput &section) const;
    bool ensure_output_size(size_t required_size);
    uint8_t *temporary_section_record(size_t index) const;
    bool sort_sections();

    std::unique_ptr<LargeByteBuffer> output_;
    SleepDayId sleep_day_;
    uint64_t identity_ = 0;
    int64_t day_start_ms_ = 0;
    int64_t day_end_ms_ = 0;
    int32_t timezone_offset_minutes_ = 0;
    size_t session_count_ = 0;
    size_t section_count_ = 0;
    size_t payload_bytes_ = 0;
    ReportFallbackSectionInput reserved_section_;
    size_t reserved_payload_offset_ = 0;
    bool section_reserved_ = false;
    bool timezone_offset_valid_ = false;
    bool canonical_clock_ = false;
    bool external_payload_ = false;
};

bool report_fallback_artifact_path(SleepDayId sleep_day,
                                   char *out,
                                   size_t out_size);

}  // namespace aircannect
