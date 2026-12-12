#include "night_catalog_file.h"

#include <algorithm>
#include <cmath>
#include <new>
#include <string.h>

#include "checked_size.h"
#include "calendar_utils.h"
#include "large_object.h"
#include "little_endian.h"
#include "report_records.h"
#include "report_fallback_payload_layout.h"
#include "report_signal_store.h"
#include "report_signal_store_catalog.h"
#include "storage_path.h"

namespace aircannect {
namespace {

using LittleEndian::get_le16;
using LittleEndian::get_le32;
using LittleEndian::get_le64;
using LittleEndian::put_le16;
using LittleEndian::put_le32;
using LittleEndian::put_le64;

constexpr uint8_t FILE_MAGIC_V11[8] = {
    'A', 'C', 'N', 'C', 'A', 'T', '1', '1',
};
constexpr uint8_t FILE_MAGIC_V12[8] = {
    'A', 'C', 'N', 'C', 'A', 'T', '1', '2',
};
constexpr uint8_t FILE_MAGIC_V13[8] = {
    'A', 'C', 'N', 'C', 'A', 'T', '1', '3',
};
constexpr uint8_t FILE_MAGIC_V14[8] = {
    'A', 'C', 'N', 'C', 'A', 'T', '1', '4',
};
constexpr uint8_t FILE_MAGIC_V15[8] = {
    'A', 'C', 'N', 'C', 'A', 'T', '1', '5',
};
constexpr uint8_t FILE_MAGIC_V16[8] = {
    'A', 'C', 'N', 'C', 'A', 'T', '1', '6',
};
constexpr uint8_t FILE_MAGIC_V17[8] = {
    'A', 'C', 'N', 'C', 'A', 'T', '1', '7',
};

constexpr size_t RECORD_BYTES_V11 = 120;
constexpr size_t RECORD_BYTES = 272 + ReportDailyStatistics::WireBytes;
constexpr size_t RANGE_BYTES = 16;
constexpr size_t FILE_BYTES = 96;
constexpr size_t COVERAGE_BYTES = 24;
constexpr size_t SIGNAL_LAYOUT_BYTES = 32;
constexpr size_t FALLBACK_FILE_BYTES = 48;
constexpr size_t FALLBACK_SECTION_BYTES = 48;
constexpr uint16_t SOURCE_REVISION_POLICY_V11 = 3;

constexpr uint8_t SOURCE_FLAGS = NIGHT_CATALOG_SOURCE_EDF |
                                 NIGHT_CATALOG_SOURCE_STR |
                                 NIGHT_CATALOG_SOURCE_SUMMARY_FALLBACK |
                                 NIGHT_CATALOG_SOURCE_SPOOL_FALLBACK |
                                 NIGHT_CATALOG_SOURCE_SUMMARY_EXPIRED |
                                 NIGHT_CATALOG_SOURCE_ACTIVE_CAPTURE |
                                 NIGHT_CATALOG_SOURCE_LOCAL_HISTORY |
                                 NIGHT_CATALOG_SOURCE_TIME_CONFLICT;
constexpr uint32_t METRIC_FLAGS =
    (1u << static_cast<uint8_t>(NightCatalogMetric::Count)) - 1u;
constexpr int32_t TIMEZONE_OFFSET_MISSING = INT32_MIN;

struct CatalogLayout {
    uint32_t records = 0;
    uint32_t sessions = 0;
    uint32_t masks = 0;
    uint32_t files = 0;
    uint32_t coverage = 0;
    uint32_t signal_layouts = 0;
    uint32_t fallback_files = 0;
    uint32_t fallback_sections = 0;
    uint32_t path_bytes = 0;
    size_t body_bytes = 0;
};

bool add_u32(uint32_t &total, size_t count) {
    if (count > UINT32_MAX || total > UINT32_MAX - count) return false;
    total += static_cast<uint32_t>(count);
    return true;
}

bool ranges_valid(const NightCatalogTimeRange *ranges, size_t count) {
    if (count > 0 && !ranges) return false;

    for (size_t i = 0; i < count; ++i) {
        if (!ranges[i].valid()) return false;
        if (i > 0 && ranges[i].start_ms < ranges[i - 1].start_ms) {
            return false;
        }
    }
    return true;
}

bool metrics_valid(const NightCatalogMetrics &metrics) {
    if ((metrics.valid_mask & ~METRIC_FLAGS) != 0 ||
        (metrics.str_mask & ~metrics.valid_mask) != 0 ||
        (metrics.summary_mask & ~metrics.valid_mask) != 0 ||
        (metrics.str_mask & metrics.summary_mask) != 0 ||
        (metrics.str_mask | metrics.summary_mask) != metrics.valid_mask) {
        return false;
    }

    return std::isfinite(metrics.ahi) &&
           std::isfinite(metrics.obstructive_apnea_index) &&
           std::isfinite(metrics.central_apnea_index) &&
           std::isfinite(metrics.unknown_apnea_index) &&
           std::isfinite(metrics.hypopnea_index) &&
           std::isfinite(metrics.arousal_index) &&
           std::isfinite(metrics.mask_pressure_50_cm_h2o) &&
           std::isfinite(metrics.leak_50_l_min) &&
           std::isfinite(metrics.mask_pressure_95_cm_h2o) &&
           std::isfinite(metrics.leak_95_l_min) &&
           std::isfinite(metrics.minute_ventilation_50_l_min) &&
           std::isfinite(metrics.minute_ventilation_95_l_min) &&
           std::isfinite(metrics.respiratory_rate_50_bpm) &&
           std::isfinite(metrics.respiratory_rate_95_bpm) &&
           std::isfinite(metrics.tidal_volume_50_l) &&
           std::isfinite(metrics.tidal_volume_95_l) &&
           std::isfinite(metrics.spo2_median_percent);
}

bool timezone_offset_valid(bool valid, int32_t minutes) {
    return !valid || (minutes >= -24 * 60 && minutes <= 24 * 60);
}

bool file_span_valid(const NightCatalogSourceFile &file) {
    return file.identity != 0 && file.record_size != 0 &&
           (file.kind == NightCatalogFileKind::Str ||
            file.record_start_ms > 0) &&
           file.data_offset <= file.file_size &&
           file.data_size <= file.file_size - file.data_offset;
}

bool signal_layout_valid(const NightCatalogSourceFile &file,
                         const EdfReportSignalLayout &layout) {
    const uint64_t signal_end =
        static_cast<uint64_t>(layout.byte_offset_in_record) +
        static_cast<uint64_t>(layout.samples_per_record) * 2u;
    return report_signal_bit(layout.signal) != 0 &&
           static_cast<uint8_t>(layout.source) <=
                static_cast<uint8_t>(ReportSourceId::TriggerCycleEvent) &&
           layout.samples_per_record > 0 &&
           layout.sample_interval_ms > 0 && signal_end <= file.record_size &&
           layout.scale.digital_max > layout.scale.digital_min &&
           std::isfinite(layout.scale.scale) &&
           std::isfinite(layout.scale.offset) && layout.scale.scale > 0.0f;
}

bool valid_catalog_row(const NightCatalogRecord &row) {
    return row.sleep_day.valid() && row.source_revision.valid() && row.day_end_ms > row.day_start_ms &&
        row.source_flags && !(row.source_flags & ~SOURCE_FLAGS) &&
        bool(row.source_flags & NIGHT_CATALOG_SOURCE_SUMMARY_FALLBACK) == bool(row.summary_identity) &&
        (!(row.source_flags & NIGHT_CATALOG_SOURCE_SUMMARY_EXPIRED) ||
          (row.source_flags & NIGHT_CATALOG_SOURCE_SUMMARY_FALLBACK)) &&
        (!row.sources_external || (!row.file_count && !row.fallback_file_count)) &&
        timezone_offset_valid(row.timezone_offset_valid, row.timezone_offset_minutes) && metrics_valid(row.metrics);
}

bool inspect_catalog(const NightCatalog &catalog,
                     CatalogLayout &layout,
                     bool compact_index = false) {
    if (catalog.size() > UINT32_MAX) return false;
    layout.records = static_cast<uint32_t>(catalog.size());

    uint32_t expected_session = 0;
    uint32_t expected_mask = 0;
    uint32_t expected_file = 0;
    uint32_t expected_coverage = 0;
    uint32_t expected_signal_layout = 0;
    uint32_t expected_fallback_file = 0;
    uint32_t expected_fallback_section = 0;
    uint32_t expected_path = 0;
    SleepDayId previous_day;

    for (size_t i = 0; i < catalog.size(); ++i) {
        const NightCatalogRecord *record = catalog.record(i);
        if (!record || !valid_catalog_row(*record) || (compact_index && !record->sources_external)) {
            return false;
        }
        if (i > 0 && !(record->sleep_day < previous_day)) return false;
        previous_day = record->sleep_day;

        size_t session_count = 0;
        const NightCatalogTimeRange *sessions =
            catalog.sessions(*record, session_count);
        if (session_count != record->session_count ||
            !ranges_valid(sessions, session_count) ||
            !add_u32(expected_session, session_count)) {
            return false;
        }

        size_t mask_count = 0;
        const NightCatalogTimeRange *masks =
            catalog.mask_windows(*record, mask_count);
        if (mask_count != record->mask_window_count ||
            !ranges_valid(masks, mask_count) ||
            !add_u32(expected_mask, mask_count)) {
            return false;
        }

        if (record->sources_external) {
            continue;
        }

        size_t file_count = 0;
        const NightCatalogSourceFile *files =
            catalog.files(*record, file_count);
        if (file_count != record->file_count ||
            (file_count > 0 && !files)) {
            return false;
        }

        bool has_edf = false;
        bool has_str = false;
        for (size_t file_index = 0; file_index < file_count; ++file_index) {
            const NightCatalogSourceFile &file = files[file_index];
            if (static_cast<uint8_t>(file.kind) >
                    static_cast<uint8_t>(NightCatalogFileKind::Tcv) ||
                file.path_length == 0 ||
                (file.session_index != NIGHT_CATALOG_NO_SESSION &&
                 file.session_index >= session_count) ||
                ((file.kind == NightCatalogFileKind::Str) !=
                 (file.session_index == NIGHT_CATALOG_NO_SESSION)) ||
                file.coverage_count == 0 || !file_span_valid(file)) {
                return false;
            }

            has_str = has_str || file.kind == NightCatalogFileKind::Str;
            has_edf = has_edf || file.kind != NightCatalogFileKind::Str;

            const char *path = catalog.path(file);
            if (!path || path[file.path_length] != '\0' ||
                memchr(path, '\0', file.path_length) != nullptr ||
                !storage_user_path_valid(path) ||
                !add_u32(expected_path,
                         static_cast<size_t>(file.path_length) + 1)) {
                return false;
            }

            size_t coverage_count = 0;
            const NightCatalogSourceCoverage *coverage =
                catalog.coverage(file, coverage_count);
            if (coverage_count != file.coverage_count || !coverage) {
                return false;
            }
            for (size_t coverage_index = 0;
                 coverage_index < coverage_count;
                 ++coverage_index) {
                if (coverage[coverage_index].range.start_ms <= 0 ||
                    coverage[coverage_index].range.end_ms <
                        coverage[coverage_index].range.start_ms) {
                    return false;
                }
            }
            if (!add_u32(expected_coverage, coverage_count)) return false;

            size_t signal_layout_count = 0;
            const EdfReportSignalLayout *signal_layouts =
                catalog.signal_layouts(file, signal_layout_count);
            if (signal_layout_count != file.signal_layout_count ||
                (signal_layout_count > 0 && !signal_layouts)) {
                return false;
            }

            uint32_t primary_mask = 0;
            uint32_t fallback_mask = 0;
            for (size_t layout_index = 0;
                 layout_index < signal_layout_count;
                 ++layout_index) {
                const EdfReportSignalLayout &layout =
                    signal_layouts[layout_index];
                const uint32_t bit = report_signal_bit(layout.signal);
                uint32_t &mask = layout.primary ? primary_mask : fallback_mask;
                if (!signal_layout_valid(file, layout) || (mask & bit) != 0) {
                    return false;
                }
                mask |= bit;
            }

            uint32_t covered_primary_mask = 0;
            uint32_t covered_fallback_mask = 0;
            for (size_t coverage_index = 0;
                 coverage_index < coverage_count;
                 ++coverage_index) {
                covered_primary_mask |=
                    coverage[coverage_index].primary_signal_mask;
                covered_fallback_mask |=
                    coverage[coverage_index].fallback_signal_mask;
            }
            if (primary_mask != covered_primary_mask ||
                fallback_mask != covered_fallback_mask ||
                !add_u32(expected_signal_layout, signal_layout_count)) {
                return false;
            }
        }
        if (has_edf != ((record->source_flags &
                         NIGHT_CATALOG_SOURCE_EDF) != 0) ||
            has_str != ((record->source_flags &
                         NIGHT_CATALOG_SOURCE_STR) != 0)) {
            return false;
        }
        if (!add_u32(expected_file, file_count)) return false;

        size_t fallback_file_count = 0;
        const NightCatalogFallbackFile *fallback_files =
            catalog.fallback_files(*record, fallback_file_count);
        if (fallback_file_count != record->fallback_file_count ||
            fallback_file_count > 1 ||
            (fallback_file_count > 0 && !fallback_files)) {
            return false;
        }

        for (size_t file_index = 0;
             file_index < fallback_file_count;
             ++file_index) {
            const NightCatalogFallbackFile &file =
                fallback_files[file_index];
            if (file.path_length == 0 || file.identity == 0 ||
                file.metadata_bytes == 0 ||
                file.metadata_bytes > file.file_size ||
                file.section_count == 0) {
                return false;
            }

            const char *path = catalog.path(file);
            if (!path || path[file.path_length] != '\0' ||
                memchr(path, '\0', file.path_length) != nullptr ||
                !storage_user_path_valid(path) ||
                !add_u32(expected_path,
                         static_cast<size_t>(file.path_length) + 1)) {
                return false;
            }

            size_t section_count = 0;
            const NightCatalogFallbackSection *sections =
                catalog.fallback_sections(file, section_count);
            if (section_count != file.section_count || !sections) {
                return false;
            }

            for (size_t section_index = 0;
                 section_index < section_count;
                 ++section_index) {
                const NightCatalogFallbackSection &section =
                    sections[section_index];
                if (!report_fallback_section_valid(section,
                                                   record->day_start_ms,
                                                   record->day_end_ms,
                                                   file.metadata_bytes,
                                                   file.file_size)) {
                    return false;
                }
            }
            if (!report_fallback_payload_layout_valid(
                    file.metadata_bytes,
                    file.file_size,
                    sections,
                    section_count) ||
                !add_u32(expected_fallback_section, section_count)) {
                return false;
            }
        }

        const bool has_fallback = fallback_file_count > 0;
        if (has_fallback !=
            ((record->source_flags &
              NIGHT_CATALOG_SOURCE_SPOOL_FALLBACK) != 0) ||
            !add_u32(expected_fallback_file, fallback_file_count)) {
            return false;
        }
    }

    layout.sessions = expected_session;
    layout.masks = expected_mask;
    layout.files = expected_file;
    layout.coverage = expected_coverage;
    layout.signal_layouts = expected_signal_layout;
    layout.fallback_files = expected_fallback_file;
    layout.fallback_sections = expected_fallback_section;
    layout.path_bytes = expected_path;

    size_t body_bytes = 0;
    if (!CheckedSize::add_array(body_bytes, layout.records, RECORD_BYTES) ||
        !CheckedSize::add_array(body_bytes, layout.sessions, RANGE_BYTES) ||
        !CheckedSize::add_array(body_bytes, layout.masks, RANGE_BYTES) ||
        !CheckedSize::add_array(body_bytes, layout.files, FILE_BYTES) ||
        !CheckedSize::add_array(body_bytes, layout.coverage, COVERAGE_BYTES) ||
        !CheckedSize::add_array(body_bytes,
                  layout.signal_layouts,
                  SIGNAL_LAYOUT_BYTES) ||
        !CheckedSize::add_array(body_bytes,
                  layout.fallback_files,
                  FALLBACK_FILE_BYTES) ||
        !CheckedSize::add_array(body_bytes,
                  layout.fallback_sections,
                  FALLBACK_SECTION_BYTES) ||
        !CheckedSize::add_array(body_bytes, layout.path_bytes, 1) ||
        body_bytes > SIZE_MAX - NightCatalogFileCodec::HeaderBytes) {
        return false;
    }

    layout.body_bytes = body_bytes;
    return true;
}

uint32_t float_bits(float value) {
    uint32_t bits = 0;
    memcpy(&bits, &value, sizeof(bits));
    return bits;
}

float bits_float(uint32_t bits) {
    float value = 0.0f;
    memcpy(&value, &bits, sizeof(value));
    return value;
}

void encode_range(uint8_t *out, const NightCatalogTimeRange &range) {
    put_le64(out, static_cast<uint64_t>(range.start_ms));
    put_le64(out + 8, static_cast<uint64_t>(range.end_ms));
}

void encode_header(uint8_t *header, const CatalogLayout &layout) {
    memset(header, 0, NightCatalogFileCodec::HeaderBytes);
    memcpy(header, FILE_MAGIC_V17, sizeof(FILE_MAGIC_V17));

    put_le16(header + 8, NightCatalogFileCodec::Version);
    put_le16(header + 10, NightCatalogFileCodec::HeaderBytes);

    put_le16(header + 12, RECORD_BYTES);
    put_le16(header + 14, RANGE_BYTES);
    put_le16(header + 16, FILE_BYTES);
    put_le16(header + 18, COVERAGE_BYTES);
    put_le16(header + 20, SIGNAL_LAYOUT_BYTES);
    put_le16(header + 22, FALLBACK_FILE_BYTES);
    put_le16(header + 24, FALLBACK_SECTION_BYTES);
    put_le16(header + 26, NIGHT_CATALOG_SOURCE_REVISION_POLICY);

    put_le32(header + 28, layout.records);
    put_le32(header + 32, layout.sessions);
    put_le32(header + 36, layout.masks);
    put_le32(header + 40, layout.files);
    put_le32(header + 44, layout.coverage);
    put_le32(header + 48, layout.signal_layouts);
    put_le32(header + 52, layout.fallback_files);
    put_le32(header + 56, layout.fallback_sections);
    put_le32(header + 60, layout.path_bytes);

    put_le64(header + 68, layout.body_bytes);

    put_le32(header + 76, 0);
    put_le32(header + 84, 0);
}

void encode_catalog_session(uint8_t *out,
                            const NightCatalogRecord &record,
                            NightCatalogTimeRange range) {
    if ((record.source_flags & NIGHT_CATALOG_SOURCE_SUMMARY_FALLBACK) &&
        !(record.source_flags & (NIGHT_CATALOG_SOURCE_EDF |
                                 NIGHT_CATALOG_SOURCE_SPOOL_FALLBACK))) {
        range.start_ms -= record.day_start_ms;
        range.end_ms -= record.day_start_ms;
    }

    encode_range(out, range);
}

NightCatalogTimeRange decode_range(const uint8_t *in) {
    return {
        static_cast<int64_t>(get_le64(in)),
        static_cast<int64_t>(get_le64(in + 8)),
    };
}

void encode_metrics(uint8_t *out, const NightCatalogMetrics &metrics) {
    put_le32(out, metrics.valid_mask);
    put_le32(out + 4, metrics.str_mask);
    put_le32(out + 8, metrics.summary_mask);
    put_le32(out + 16, float_bits(metrics.ahi));
    put_le32(out + 20, float_bits(metrics.obstructive_apnea_index));
    put_le32(out + 24, float_bits(metrics.central_apnea_index));
    put_le32(out + 28, float_bits(metrics.unknown_apnea_index));
    put_le32(out + 32, float_bits(metrics.hypopnea_index));
    put_le32(out + 36, float_bits(metrics.arousal_index));
    put_le32(out + 40, float_bits(metrics.mask_pressure_50_cm_h2o));
    put_le32(out + 44, float_bits(metrics.leak_50_l_min));
    put_le32(out + 48, metrics.duration_min);
    put_le32(out + 52, float_bits(metrics.mask_pressure_95_cm_h2o));
    put_le32(out + 56, float_bits(metrics.leak_95_l_min));
    put_le32(out + 60, float_bits(metrics.minute_ventilation_50_l_min));
    put_le32(out + 64, float_bits(metrics.minute_ventilation_95_l_min));
    put_le32(out + 68, float_bits(metrics.respiratory_rate_50_bpm));
    put_le32(out + 72, float_bits(metrics.respiratory_rate_95_bpm));
    put_le32(out + 76, float_bits(metrics.tidal_volume_50_l));
    put_le32(out + 80, float_bits(metrics.tidal_volume_95_l));
    put_le32(out + 84, float_bits(metrics.spo2_median_percent));
    put_le32(out + 88, metrics.spo2_threshold_minutes);
    put_le32(out + 92, metrics.csr_minutes);
}

void decode_metrics(const uint8_t *in, NightCatalogMetrics &metrics) {
    metrics.valid_mask = get_le32(in);
    metrics.str_mask = get_le32(in + 4);
    metrics.summary_mask = get_le32(in + 8);
    metrics.ahi = bits_float(get_le32(in + 16));
    metrics.obstructive_apnea_index = bits_float(get_le32(in + 20));
    metrics.central_apnea_index = bits_float(get_le32(in + 24));
    metrics.unknown_apnea_index = bits_float(get_le32(in + 28));
    metrics.hypopnea_index = bits_float(get_le32(in + 32));
    metrics.arousal_index = bits_float(get_le32(in + 36));
    metrics.mask_pressure_50_cm_h2o = bits_float(get_le32(in + 40));
    metrics.leak_50_l_min = bits_float(get_le32(in + 44));
    metrics.duration_min = get_le32(in + 48);
    metrics.mask_pressure_95_cm_h2o = bits_float(get_le32(in + 52));
    metrics.leak_95_l_min = bits_float(get_le32(in + 56));
    metrics.minute_ventilation_50_l_min = bits_float(get_le32(in + 60));
    metrics.minute_ventilation_95_l_min = bits_float(get_le32(in + 64));
    metrics.respiratory_rate_50_bpm = bits_float(get_le32(in + 68));
    metrics.respiratory_rate_95_bpm = bits_float(get_le32(in + 72));
    metrics.tidal_volume_50_l = bits_float(get_le32(in + 76));
    metrics.tidal_volume_95_l = bits_float(get_le32(in + 80));
    metrics.spo2_median_percent = bits_float(get_le32(in + 84));
    metrics.spo2_threshold_minutes = get_le32(in + 88);
    metrics.csr_minutes = get_le32(in + 92);
}

void decode_metrics_v11(const uint8_t *in, NightCatalogMetrics &metrics) {
    metrics.valid_mask = get_le16(in);
    metrics.str_mask = get_le16(in + 2);
    metrics.summary_mask = get_le16(in + 4);
    metrics.ahi = bits_float(get_le32(in + 8));
    metrics.obstructive_apnea_index = bits_float(get_le32(in + 12));
    metrics.central_apnea_index = bits_float(get_le32(in + 16));
    metrics.unknown_apnea_index = bits_float(get_le32(in + 20));
    metrics.hypopnea_index = bits_float(get_le32(in + 24));
    metrics.arousal_index = bits_float(get_le32(in + 28));
    metrics.mask_pressure_50_cm_h2o = bits_float(get_le32(in + 32));
    metrics.leak_50_l_min = bits_float(get_le32(in + 36));
    metrics.duration_min = get_le32(in + 40);
}

void encode_record(uint8_t *out, const NightCatalogRecord &record) {
    put_le32(out, static_cast<uint32_t>(record.sleep_day.epoch_days()));
    out[4] = record.source_flags;
    out[5] = record.sources_external ? 1 : 0;
    out[6] = record.unresolved_history ? 1 : 0;
    put_le64(out + 8, record.source_revision.value());
    put_le64(out + 16, static_cast<uint64_t>(record.day_start_ms));
    put_le64(out + 24, static_cast<uint64_t>(record.day_end_ms));
    put_le32(out + 32, record.session_offset);
    put_le32(out + 36, record.session_count);
    put_le32(out + 40, record.mask_window_offset);
    put_le32(out + 44, record.mask_window_count);
    put_le32(out + 48, record.file_offset);
    put_le32(out + 52, record.file_count);
    put_le64(out + 56, record.summary_identity);
    encode_metrics(out + 64, record.metrics);
    put_le32(out + 160, record.fallback_file_offset);
    put_le32(out + 164, record.fallback_file_count);
    put_le32(out + 168,
             static_cast<uint32_t>(record.timezone_offset_valid
                 ? record.timezone_offset_minutes
                 : TIMEZONE_OFFSET_MISSING));
    record.settings.encode(out + 176);
    record.statistics.encode(out + 272);
}

bool decode_record(const uint8_t *in,
                   uint16_t version,
                   NightCatalogRecord &record) {
    SleepDayId day;
    if (!SleepDayId::from_epoch_days(
            static_cast<int32_t>(get_le32(in)), day)) {
        return false;
    }

    const uint32_t session_count = get_le32(in + 36);
    const uint32_t mask_count = get_le32(in + 44);
    const uint32_t file_count = get_le32(in + 52);
    const bool legacy = version == NightCatalogFileCodec::LegacyVersion;
    const size_t fallback_offset = legacy ? 108 : 160;
    const size_t timezone_field_offset = legacy ? 116 : 168;
    const uint32_t fallback_file_count = get_le32(in + fallback_offset + 4);
    const int32_t timezone_minutes =
        static_cast<int32_t>(get_le32(in + timezone_field_offset));
    if (session_count > UINT16_MAX || mask_count > UINT16_MAX ||
        file_count > UINT16_MAX || fallback_file_count > UINT16_MAX ||
        in[5] > ((version >= 13)
            ? 1
            : 0) ||
        (version >= 17 && in[6] > 1) ||
        !timezone_offset_valid(timezone_minutes != TIMEZONE_OFFSET_MISSING,
                               timezone_minutes)) {
        return false;
    }

    record.sleep_day = day;
    record.source_flags = in[4];
    record.sources_external = in[5] != 0;
    record.source_revision = SourceRevision(get_le64(in + 8));
    record.day_start_ms = static_cast<int64_t>(get_le64(in + 16));
    record.day_end_ms = static_cast<int64_t>(get_le64(in + 24));
    record.session_offset = get_le32(in + 32);
    record.session_count = static_cast<uint16_t>(session_count);
    record.mask_window_offset = get_le32(in + 40);
    record.mask_window_count = static_cast<uint16_t>(mask_count);
    record.file_offset = get_le32(in + 48);
    record.file_count = static_cast<uint16_t>(file_count);
    record.fallback_file_offset = get_le32(in + fallback_offset);
    record.fallback_file_count =
        static_cast<uint16_t>(fallback_file_count);
    record.summary_identity = get_le64(in + 56);
    record.timezone_offset_valid =
        timezone_minutes != TIMEZONE_OFFSET_MISSING;
    record.timezone_offset_minutes = record.timezone_offset_valid
        ? timezone_minutes
        : 0;
    record.unresolved_history = version >= 17 ? in[6] != 0 :
        record.timezone_offset_valid && timezone_minutes >= 720 &&
        (record.source_flags & (NIGHT_CATALOG_SOURCE_SUMMARY_FALLBACK |
                                NIGHT_CATALOG_SOURCE_SPOOL_FALLBACK)) &&
        !(record.source_flags & (NIGHT_CATALOG_SOURCE_EDF |
                                  NIGHT_CATALOG_SOURCE_LOCAL_HISTORY));
    if (record.unresolved_history) {
        record.source_flags |= NIGHT_CATALOG_SOURCE_TIME_CONFLICT;
    }
    if (legacy) decode_metrics_v11(in + 64, record.metrics);
    else decode_metrics(in + 64, record.metrics);
    if (version >= 15 && !record.settings.decode(in + 176)) return false;
    if (version >= 16 && !record.statistics.decode(in + 272)) return false;
    return true;
}

void encode_file(uint8_t *out, const NightCatalogSourceFile &file) {
    out[0] = static_cast<uint8_t>(file.kind);
    put_le32(out + 4, file.path_offset);
    put_le32(out + 8, file.path_length);
    put_le32(out + 12,
             file.session_index == NIGHT_CATALOG_NO_SESSION
                 ? UINT32_MAX
                 : file.session_index);
    put_le32(out + 16, file.coverage_offset);
    put_le32(out + 20, file.coverage_count);
    put_le64(out + 24, file.file_size);
    put_le64(out + 32, static_cast<uint64_t>(file.last_write_ms));
    put_le64(out + 40, file.data_offset);
    put_le64(out + 48, file.data_size);
    put_le64(out + 56, file.identity);
    put_le32(out + 64, file.header_size);
    put_le32(out + 68, file.record_size);
    put_le32(out + 72, file.record_duration_ms);
    put_le32(out + 76, file.complete_records);
    put_le64(out + 80, static_cast<uint64_t>(file.record_start_ms));
    put_le32(out + 88, file.signal_layout_offset);
    put_le32(out + 92, file.signal_layout_count);
}

bool decode_file(const uint8_t *in, NightCatalogSourceFile &file) {
    const uint32_t kind = in[0];
    const uint32_t path_length = get_le32(in + 8);
    const uint32_t session_index = get_le32(in + 12);
    const uint32_t coverage_count = get_le32(in + 20);
    const uint32_t signal_layout_count = get_le32(in + 92);
    if (kind > static_cast<uint8_t>(NightCatalogFileKind::Tcv) ||
        path_length == 0 || path_length > UINT16_MAX ||
        (session_index != UINT32_MAX && session_index > UINT16_MAX) ||
        coverage_count == 0 || coverage_count > UINT16_MAX ||
        signal_layout_count > UINT16_MAX) {
        return false;
    }

    file.kind = static_cast<NightCatalogFileKind>(kind);
    file.path_offset = get_le32(in + 4);
    file.path_length = static_cast<uint16_t>(path_length);
    file.session_index = session_index == UINT32_MAX
        ? NIGHT_CATALOG_NO_SESSION
        : static_cast<uint16_t>(session_index);
    file.coverage_offset = get_le32(in + 16);
    file.coverage_count = static_cast<uint16_t>(coverage_count);
    file.file_size = get_le64(in + 24);
    file.last_write_ms = static_cast<int64_t>(get_le64(in + 32));
    file.data_offset = get_le64(in + 40);
    file.data_size = get_le64(in + 48);
    file.identity = get_le64(in + 56);
    file.header_size = get_le32(in + 64);
    file.record_size = get_le32(in + 68);
    file.record_duration_ms = get_le32(in + 72);
    file.complete_records = get_le32(in + 76);
    file.record_start_ms = static_cast<int64_t>(get_le64(in + 80));
    file.signal_layout_offset = get_le32(in + 88);
    file.signal_layout_count = static_cast<uint16_t>(signal_layout_count);
    return true;
}

void encode_coverage(uint8_t *out,
                     const NightCatalogSourceCoverage &coverage) {
    encode_range(out, coverage.range);
    put_le32(out + 16, coverage.primary_signal_mask);
    put_le32(out + 20, coverage.fallback_signal_mask);
}

void decode_coverage(const uint8_t *in,
                     NightCatalogSourceCoverage &coverage) {
    coverage.range = decode_range(in);
    coverage.primary_signal_mask = get_le32(in + 16);
    coverage.fallback_signal_mask = get_le32(in + 20);
}

void encode_signal_layout(uint8_t *out,
                          const EdfReportSignalLayout &layout) {
    out[0] = static_cast<uint8_t>(layout.signal);
    out[1] = static_cast<uint8_t>(layout.source);
    out[2] = layout.primary ? 1 : 0;
    put_le32(out + 4, layout.samples_per_record);
    put_le32(out + 8, layout.byte_offset_in_record);
    put_le32(out + 12, layout.sample_interval_ms);
    put_le16(out + 16, static_cast<uint16_t>(layout.scale.digital_min));
    put_le16(out + 18, static_cast<uint16_t>(layout.scale.digital_max));
    put_le32(out + 20, float_bits(layout.scale.scale));
    put_le32(out + 24, float_bits(layout.scale.offset));
}

bool decode_signal_layout(const uint8_t *in,
                          EdfReportSignalLayout &layout) {
    if (in[0] >= static_cast<uint8_t>(ReportSignalId::Count) ||
        in[0] == static_cast<uint8_t>(ReportSignalId::Invalid) ||
        in[1] > static_cast<uint8_t>(ReportSourceId::TriggerCycleEvent) ||
        in[2] > 1 || in[3] != 0 || get_le32(in + 28) != 0) {
        return false;
    }

    layout.signal = static_cast<ReportSignalId>(in[0]);
    layout.source = static_cast<ReportSourceId>(in[1]);
    layout.primary = in[2] != 0;
    layout.samples_per_record = get_le32(in + 4);
    layout.byte_offset_in_record = get_le32(in + 8);
    layout.sample_interval_ms = get_le32(in + 12);
    layout.scale.digital_min = static_cast<int16_t>(get_le16(in + 16));
    layout.scale.digital_max = static_cast<int16_t>(get_le16(in + 18));
    layout.scale.scale = bits_float(get_le32(in + 20));
    layout.scale.offset = bits_float(get_le32(in + 24));
    layout.scale.physical_min =
        static_cast<float>(layout.scale.digital_min) * layout.scale.scale +
        layout.scale.offset;
    layout.scale.physical_max =
        static_cast<float>(layout.scale.digital_max) * layout.scale.scale +
        layout.scale.offset;
    return true;
}

void encode_fallback_file(uint8_t *out,
                          const NightCatalogFallbackFile &file) {
    put_le32(out, file.path_offset);
    put_le32(out + 4, file.path_length);
    put_le32(out + 8, file.section_offset);
    put_le32(out + 12, file.section_count);
    put_le64(out + 16, file.file_size);
    put_le64(out + 24, static_cast<uint64_t>(file.last_write_ms));
    put_le64(out + 32, file.identity);
    put_le32(out + 40, file.metadata_bytes);
    put_le32(out + 44, static_cast<uint32_t>(file.time_adjust_ms));
}

bool decode_fallback_file(const uint8_t *in,
                          NightCatalogFallbackFile &file) {
    const uint32_t path_length = get_le32(in + 4);
    const uint32_t section_count = get_le32(in + 12);
    if (path_length == 0 || path_length > UINT16_MAX ||
        section_count == 0 || section_count > UINT16_MAX) {
        return false;
    }

    file.path_offset = get_le32(in);
    file.path_length = static_cast<uint16_t>(path_length);
    file.section_offset = get_le32(in + 8);
    file.section_count = static_cast<uint16_t>(section_count);
    file.file_size = get_le64(in + 16);
    file.last_write_ms = static_cast<int64_t>(get_le64(in + 24));
    file.identity = get_le64(in + 32);
    file.metadata_bytes = get_le32(in + 40);
    file.time_adjust_ms = static_cast<int32_t>(get_le32(in + 44));
    return true;
}

void encode_fallback_section(
    uint8_t *out,
    const NightCatalogFallbackSection &section) {
    out[0] = static_cast<uint8_t>(section.kind);
    out[1] = static_cast<uint8_t>(section.source);
    out[2] = static_cast<uint8_t>(section.signal);
    out[3] = section.event_mask;
    put_le32(out + 4, section.payload_schema);
    put_le32(out + 8, section.record_count);
    put_le32(out + 12, section.sample_interval_ms);
    encode_range(out + 16, section.coverage);
    put_le64(out + 32, section.data_offset);
    put_le32(out + 40, section.data_size);
    // Keep this legacy field opaque. New sections leave it at zero; old
    // catalogs may carry a historical value that still participates in the
    // source description.
    put_le32(out + 44, section.data_crc32);
}

bool decode_fallback_section(
    const uint8_t *in,
    NightCatalogFallbackSection &section) {
    section.kind = static_cast<ReportFallbackSectionKind>(in[0]);
    section.source = static_cast<ReportSourceId>(in[1]);
    section.signal = static_cast<ReportSignalId>(in[2]);
    section.event_mask = in[3];
    section.payload_schema = get_le32(in + 4);
    section.record_count = get_le32(in + 8);
    section.sample_interval_ms = get_le32(in + 12);
    section.coverage = decode_range(in + 16);
    section.data_offset = get_le64(in + 32);
    section.data_size = get_le32(in + 40);
    section.data_crc32 = get_le32(in + 44);
    return true;
}

bool parse_header(const uint8_t *header,
                  size_t header_length,
                  NightCatalogFileInfo &info) {
    info = {};
    if (!header || header_length != NightCatalogFileCodec::HeaderBytes ||
        get_le16(header + 10) != NightCatalogFileCodec::HeaderBytes ||
        get_le16(header + 14) != RANGE_BYTES ||
        get_le16(header + 16) != FILE_BYTES ||
        get_le16(header + 18) != COVERAGE_BYTES ||
        get_le16(header + 20) != SIGNAL_LAYOUT_BYTES ||
        get_le16(header + 22) != FALLBACK_FILE_BYTES ||
        get_le16(header + 24) != FALLBACK_SECTION_BYTES ||
        get_le32(header + 64) != 0 ||
        get_le32(header + 80) != 0) {
        return false;
    }

    const uint16_t version = get_le16(header + 8);
    const bool legacy = version == NightCatalogFileCodec::LegacyVersion;
    const uint16_t record_bytes = legacy ? RECORD_BYTES_V11 :
        version < 15 ? 176 : version == 15 ? 272 : RECORD_BYTES;
    const uint16_t revision_policy = legacy
        ? SOURCE_REVISION_POLICY_V11
        : NIGHT_CATALOG_SOURCE_REVISION_POLICY;
    const uint8_t *magic = legacy ? FILE_MAGIC_V11
        : version == 12 ? FILE_MAGIC_V12
        : version == 13 ? FILE_MAGIC_V13
        : version == 14 ? FILE_MAGIC_V14
        : version == 15 ? FILE_MAGIC_V15
        : version == 16 ? FILE_MAGIC_V16 : FILE_MAGIC_V17;

    if ((!legacy && version != 12 && version != 13 && version != 14 && version != 15 && version != 16 &&
         version != NightCatalogFileCodec::Version) ||
        memcmp(header, magic, sizeof(FILE_MAGIC_V11)) != 0 ||
        get_le16(header + 12) != record_bytes ||
        get_le16(header + 26) != revision_policy) {
        return false;
    }

    info.version = version;
    info.record_bytes = record_bytes;
    info.record_count = get_le32(header + 28);
    info.session_count = get_le32(header + 32);
    info.mask_window_count = get_le32(header + 36);
    info.file_count = get_le32(header + 40);
    info.coverage_count = get_le32(header + 44);
    info.signal_layout_count = get_le32(header + 48);
    info.fallback_file_count = get_le32(header + 52);
    info.fallback_section_count = get_le32(header + 56);
    info.path_bytes = get_le32(header + 60);

    size_t body_bytes = 0;
    if (!CheckedSize::add_array(
            body_bytes, info.record_count, info.record_bytes) ||
        !CheckedSize::add_array(body_bytes, info.session_count, RANGE_BYTES) ||
        !CheckedSize::add_array(body_bytes, info.mask_window_count, RANGE_BYTES) ||
        !CheckedSize::add_array(body_bytes, info.file_count, FILE_BYTES) ||
        !CheckedSize::add_array(body_bytes, info.coverage_count, COVERAGE_BYTES) ||
        !CheckedSize::add_array(body_bytes,
                  info.signal_layout_count,
                  SIGNAL_LAYOUT_BYTES) ||
        !CheckedSize::add_array(body_bytes,
                  info.fallback_file_count,
                  FALLBACK_FILE_BYTES) ||
        !CheckedSize::add_array(body_bytes,
                  info.fallback_section_count,
                  FALLBACK_SECTION_BYTES) ||
        !CheckedSize::add_array(body_bytes, info.path_bytes, 1) ||
        get_le64(header + 68) != body_bytes ||
        body_bytes > SIZE_MAX - NightCatalogFileCodec::HeaderBytes) {
        return false;
    }

    info.body_bytes = body_bytes;
    info.total_bytes = NightCatalogFileCodec::HeaderBytes + body_bytes;
    return true;
}

}  // namespace

bool NightCatalogFileCodec::sources_path(SleepDayId sleep_day,
                                        char *out,
                                        size_t out_size) {
    char directory[AC_STORAGE_PATH_MAX] = {};
    if (!report_signal_store_night_directory(
            sleep_day, directory, sizeof(directory))) {
        return false;
    }

    return storage_append_child_path(directory, "sources.bin", out, out_size);
}

bool NightCatalogFileCodec::revision_sources_path(SleepDayId day, SourceRevision revision,
                                                   uint8_t flags, char *out, size_t size) {
    char date[9]{};
    if (!out || !day.format_yyyymmdd(date, sizeof(date))) return false;
    const int n = snprintf(out, size, "/aircannect/report/index-v1/%.4s/%.2s/%.2s/%016llx-%02x.bin",
                           date, date + 4, date + 6, static_cast<unsigned long long>(revision.value()),
                           static_cast<unsigned>(flags));
    return n > 0 && size_t(n) < size;
}

bool NightCatalogFileCodec::inspect(const uint8_t *header,
                                    size_t header_length,
                                    NightCatalogFileInfo &info) {
    return parse_header(header, header_length, info);
}

std::shared_ptr<const LargeByteBuffer> NightCatalogFileCodec::encode(
    const NightCatalog &catalog) {
    CatalogLayout layout;
    if (!inspect_catalog(catalog, layout)) return {};

    std::unique_ptr<LargeByteBuffer> output =
        LargeByteBuffer::allocate(HeaderBytes + layout.body_bytes);
    if (!output) return {};
    memset(output->data(), 0, output->size());

    uint8_t *header = output->data();
    uint8_t *records = header + HeaderBytes;
    uint8_t *sessions = records + layout.records * RECORD_BYTES;
    uint8_t *masks = sessions + layout.sessions * RANGE_BYTES;
    uint8_t *files = masks + layout.masks * RANGE_BYTES;
    uint8_t *coverage = files + layout.files * FILE_BYTES;
    uint8_t *signal_layouts =
        coverage + layout.coverage * COVERAGE_BYTES;
    uint8_t *fallback_files = signal_layouts +
        layout.signal_layouts * SIGNAL_LAYOUT_BYTES;
    uint8_t *fallback_sections = fallback_files +
        layout.fallback_files * FALLBACK_FILE_BYTES;
    uint8_t *paths = fallback_sections +
        layout.fallback_sections * FALLBACK_SECTION_BYTES;

    size_t next_session = 0;
    size_t next_mask = 0;
    size_t next_file = 0;
    size_t next_coverage = 0;
    size_t next_signal_layout = 0;
    size_t next_fallback_file = 0;
    size_t next_fallback_section = 0;
    size_t next_path = 0;
    for (size_t i = 0; i < catalog.size(); ++i) {
        const NightCatalogRecord &record = *catalog.record(i);
        auto wire_record = record;
        wire_record.session_offset = next_session;
        wire_record.mask_window_offset = next_mask;
        wire_record.file_offset = next_file;
        wire_record.fallback_file_offset = next_fallback_file;
        encode_record(records + i * RECORD_BYTES, wire_record);

        size_t session_count = 0;
        const NightCatalogTimeRange *record_sessions =
            catalog.sessions(record, session_count);
        for (size_t j = 0; j < session_count; ++j) {
            encode_catalog_session(
                sessions + next_session++ * RANGE_BYTES,
                record,
                record_sessions[j]);
        }

        size_t mask_count = 0;
        const NightCatalogTimeRange *record_masks =
            catalog.mask_windows(record, mask_count);
        for (size_t j = 0; j < mask_count; ++j) {
            encode_range(masks + next_mask++ * RANGE_BYTES,
                         record_masks[j]);
        }

        size_t file_count = 0;
        const NightCatalogSourceFile *record_files =
            catalog.files(record, file_count);
        for (size_t j = 0; j < file_count; ++j) {
            const NightCatalogSourceFile &file = record_files[j];
            auto wire_file = file;
            wire_file.path_offset = next_path;
            wire_file.coverage_offset = next_coverage;
            wire_file.signal_layout_offset = next_signal_layout;
            encode_file(files + next_file++ * FILE_BYTES, wire_file);

            size_t coverage_count = 0;
            const NightCatalogSourceCoverage *file_coverage =
                catalog.coverage(file, coverage_count);
            for (size_t k = 0; k < coverage_count; ++k) {
                encode_coverage(
                    coverage + next_coverage++ * COVERAGE_BYTES,
                    file_coverage[k]);
            }

            size_t signal_layout_count = 0;
            const EdfReportSignalLayout *file_signal_layouts =
                catalog.signal_layouts(file, signal_layout_count);
            for (size_t k = 0; k < signal_layout_count; ++k) {
                encode_signal_layout(
                    signal_layouts +
                        next_signal_layout++ * SIGNAL_LAYOUT_BYTES,
                    file_signal_layouts[k]);
            }

            const char *path = catalog.path(file);
            memcpy(paths + next_path, path, file.path_length + 1);
            next_path += file.path_length + 1;
        }

        size_t fallback_file_count = 0;
        const NightCatalogFallbackFile *record_fallback_files =
            catalog.fallback_files(record, fallback_file_count);
        for (size_t j = 0; j < fallback_file_count; ++j) {
            const NightCatalogFallbackFile &file =
                record_fallback_files[j];
            auto wire_file = file;
            wire_file.path_offset = next_path;
            wire_file.section_offset = next_fallback_section;
            encode_fallback_file(
                fallback_files +
                    next_fallback_file++ * FALLBACK_FILE_BYTES,
                wire_file);

            size_t section_count = 0;
            const NightCatalogFallbackSection *file_sections =
                catalog.fallback_sections(file, section_count);
            for (size_t k = 0; k < section_count; ++k) {
                encode_fallback_section(
                    fallback_sections +
                        next_fallback_section++ * FALLBACK_SECTION_BYTES,
                    file_sections[k]);
            }

            const char *path = catalog.path(file);
            memcpy(paths + next_path, path, file.path_length + 1);
            next_path += file.path_length + 1;
        }
    }

    if (next_session != layout.sessions || next_mask != layout.masks ||
        next_file != layout.files || next_coverage != layout.coverage ||
        next_signal_layout != layout.signal_layouts ||
        next_fallback_file != layout.fallback_files ||
        next_fallback_section != layout.fallback_sections ||
        next_path != layout.path_bytes) {
        return {};
    }

    encode_header(header, layout);
    return LargeByteBuffer::freeze(std::move(output));
}

bool NightCatalogFileIndexReader::start(
    std::shared_ptr<const NightCatalog> compact_index) {
    reset();
    if (!compact_index) return false;

    CatalogLayout layout;
    if (!inspect_catalog(*compact_index, layout, true)) return false;

    static_assert(ScratchBytes >= RECORD_BYTES,
                  "index reader scratch must fit one encoded record");
    catalog_ = std::move(compact_index);
    total_bytes_ = NightCatalogFileCodec::HeaderBytes + layout.body_bytes;
    section_ = Section::Records;
    encode_header(scratch_, layout);
    scratch_size_ = NightCatalogFileCodec::HeaderBytes;
    return true;
}

size_t NightCatalogFileIndexReader::read(uint8_t *buffer, size_t length) {
    if (!buffer || length == 0 || !catalog_) return 0;

    size_t copied = 0;
    while (copied < length && emitted_bytes_ < total_bytes_) {
        if (scratch_cursor_ == scratch_size_) {
            scratch_cursor_ = 0;
            scratch_size_ = 0;
            if (!prepare_next()) break;
        }

        const size_t available = scratch_size_ - scratch_cursor_;
        const size_t count = std::min(available, length - copied);
        memcpy(buffer + copied, scratch_ + scratch_cursor_, count);
        copied += count;
        scratch_cursor_ += count;
        emitted_bytes_ += count;
    }

    return copied;
}

void NightCatalogFileIndexReader::reset() {
    catalog_.reset();
    total_bytes_ = 0;
    emitted_bytes_ = 0;
    section_ = Section::Done;
    record_cursor_ = 0;
    next_session_ = next_mask_ = 0;
    begin_range_section(false);
    scratch_size_ = 0;
    scratch_cursor_ = 0;
}

void NightCatalogFileIndexReader::begin_range_section(bool masks) {
    range_record_cursor_ = 0;
    range_record_ = nullptr;
    ranges_ = nullptr;
    range_count_ = 0;
    range_cursor_ = 0;
    range_masks_ = masks;
}

bool NightCatalogFileIndexReader::prepare_next_range() {
    for (;;) {
        if (range_record_ && range_cursor_ < range_count_) {
            const NightCatalogTimeRange range = ranges_[range_cursor_++];
            if (range_masks_) {
                encode_range(scratch_, range);
            } else {
                encode_catalog_session(scratch_, *range_record_, range);
            }
            scratch_size_ = RANGE_BYTES;
            return true;
        }

        if (range_record_cursor_ >= catalog_->size()) return false;

        range_record_ = catalog_->record(range_record_cursor_++);
        ranges_ = range_masks_
            ? catalog_->mask_windows(*range_record_, range_count_)
            : catalog_->sessions(*range_record_, range_count_);
        range_cursor_ = 0;
        if (range_count_ == 0) range_record_ = nullptr;
    }
}

bool NightCatalogFileIndexReader::prepare_next() {
    while (section_ != Section::Done) {
        if (section_ == Section::Records) {
            if (record_cursor_ < catalog_->size()) {
                const NightCatalogRecord *record =
                    catalog_->record(record_cursor_++);
                memset(scratch_, 0, RECORD_BYTES);
                auto wire_record = *record;
                wire_record.session_offset = next_session_;
                wire_record.mask_window_offset = next_mask_;
                wire_record.file_offset = wire_record.fallback_file_offset = 0;
                next_session_ += record->session_count;
                next_mask_ += record->mask_window_count;
                encode_record(scratch_, wire_record);
                scratch_size_ = RECORD_BYTES;
                return true;
            }

            section_ = Section::Sessions;
            begin_range_section(false);
        } else if (section_ == Section::Sessions) {
            if (prepare_next_range()) return true;

            section_ = Section::Masks;
            begin_range_section(true);
        } else {
            if (prepare_next_range()) return true;

            section_ = Section::Done;
        }
    }

    return false;
}

struct NightCatalogFileDecoder::Runtime {
    enum class Section { Records, Sessions, Masks, Files, Coverage, Layouts,
                         FallbackFiles, FallbackSections, Paths, Done };

    NightCatalogFileInfo info;
    NightCatalogFileInfo base;
    std::shared_ptr<NightCatalog> catalog;
    Section section = Section::Records;
    size_t cursor = 0;
    size_t received = 0;
    size_t scratch_used = 0;
    uint8_t scratch[512] = {};
    bool compact = false;
    bool revision_sources = false;
    bool failed = false;
    bool allocation_failed = false;

    // Only one month's record headers are staged before its exact allocation.
    NightCatalogRecord month_records[31];
    size_t month_count = 0;
    int month_key = 0;
    uint32_t month_sessions = 0;
    uint32_t month_masks = 0;
    uint32_t next_session = 0;
    uint32_t next_mask = 0;
    uint32_t next_file = 0;
    uint32_t next_fallback = 0;
    uint32_t next_coverage = 0;
    uint32_t next_layout = 0;
    uint32_t next_section = 0;
    SleepDayId previous_day;

    size_t table_block = 0;
    size_t table_offset = 0;

    size_t count() const {
        switch (section) {
            case Section::Records: return info.record_count;
            case Section::Sessions: return info.session_count;
            case Section::Masks: return info.mask_window_count;
            case Section::Files: return info.file_count;
            case Section::Coverage: return info.coverage_count;
            case Section::Layouts: return info.signal_layout_count;
            case Section::FallbackFiles: return info.fallback_file_count;
            case Section::FallbackSections: return info.fallback_section_count;
            case Section::Paths: return info.path_bytes;
            case Section::Done: return 0;
        }
        return 0;
    }

    size_t unit_size() const {
        switch (section) {
            case Section::Records: return info.record_bytes;
            case Section::Sessions:
            case Section::Masks: return RANGE_BYTES;
            case Section::Files: return FILE_BYTES;
            case Section::Coverage: return COVERAGE_BYTES;
            case Section::Layouts: return SIGNAL_LAYOUT_BYTES;
            case Section::FallbackFiles: return FALLBACK_FILE_BYTES;
            case Section::FallbackSections: return FALLBACK_SECTION_BYTES;
            case Section::Paths: return 1;
            case Section::Done: return 0;
        }
        return 0;
    }

    bool finish_month() {
        if (!month_count) return true;
        auto month = NightCatalog::create();
        if (!month || !month->allocate(month_count, month_sessions, month_masks,
                                       0, 0, 0, 0, 0, 0)) {
            allocation_failed = true;
            return false;
        }

        const uint32_t session_base = month_records[0].session_offset;
        const uint32_t mask_base = month_records[0].mask_window_offset;
        for (size_t i = 0; i < month_count; ++i) {
            auto &record = month->records_[i];
            record = month_records[i];
            record.session_offset -= session_base;
            record.mask_window_offset -= mask_base;
        }
        if (!catalog->append_block(std::move(month))) {
            allocation_failed = true;
            return false;
        }
        month_count = month_sessions = month_masks = 0;
        return true;
    }

    bool read_record() {
        NightCatalogRecord record;
        if (!decode_record(scratch, info.version, record)) return false;
        record.revision_sources = revision_sources;
        if (!rebase(record.session_offset, base.session_count) ||
            !rebase(record.mask_window_offset, base.mask_window_count) ||
            !rebase(record.file_offset, base.file_count) ||
            !rebase(record.fallback_file_offset, base.fallback_file_count) ||
            (previous_day.valid() && !(record.sleep_day < previous_day)) ||
            record.session_offset != next_session ||
            record.mask_window_offset != next_mask ||
            record.file_offset != next_file ||
            record.fallback_file_offset != next_fallback ||
            !add_u32(next_session, record.session_count) ||
            !add_u32(next_mask, record.mask_window_count) ||
            !add_u32(next_file, record.file_count) ||
            !add_u32(next_fallback, record.fallback_file_count) ||
            next_session > info.session_count || next_mask > info.mask_window_count ||
            next_file > info.file_count || next_fallback > info.fallback_file_count) {
            return false;
        }
        previous_day = record.sleep_day;
        if (!compact) {
            catalog->records_[cursor] = record;
            return true;
        }

        int year = 0;
        unsigned month = 0, day = 0;
        calendar_civil_from_days(record.sleep_day.epoch_days(), year, month, day);
        const int key = year * 12 + static_cast<int>(month);
        if (month_count && key != month_key && !finish_month()) return false;
        if (month_count == 31) return false;
        month_key = key;
        month_records[month_count++] = record;
        month_sessions += record.session_count;
        month_masks += record.mask_window_count;
        return true;
    }

    static bool rebase(uint32_t &index, uint32_t first) {
        if (index < first) return false;
        index -= first;
        return true;
    }

    NightCatalogTimeRange *range_slot(bool masks) {
        if (!compact) return masks ? catalog->mask_windows_ + cursor
                                  : catalog->sessions_ + cursor;

        while (table_block < catalog->blocks_.size()) {
            // The root and all children are still private to this decoder.
            auto &month = *std::const_pointer_cast<NightCatalog>(
                catalog->blocks_[table_block].owner);
            const size_t ranges = masks ? month.mask_window_count_ : month.session_count_;
            if (cursor - table_offset < ranges) {
                return (masks ? month.mask_windows_ : month.sessions_) +
                    cursor - table_offset;
            }
            table_offset += ranges;
            ++table_block;
        }
        return nullptr;
    }

    bool consume_unit() {
        switch (section) {
            case Section::Records: return read_record();
            case Section::Sessions:
            case Section::Masks: {
                auto *range = range_slot(section == Section::Masks);
                if (!range) return false;
                *range = decode_range(scratch);
                return true;
            }
            case Section::Files: {
                auto &file = catalog->files_[cursor];
                return decode_file(scratch, file) &&
                    rebase(file.path_offset, base.path_bytes) &&
                    rebase(file.coverage_offset, base.coverage_count) &&
                    rebase(file.signal_layout_offset, base.signal_layout_count) &&
                    file.coverage_offset == next_coverage &&
                    file.signal_layout_offset == next_layout &&
                    add_u32(next_coverage, file.coverage_count) &&
                    add_u32(next_layout, file.signal_layout_count);
            }
            case Section::Coverage:
                decode_coverage(scratch, catalog->coverage_[cursor]);
                return true;
            case Section::Layouts:
                return decode_signal_layout(scratch, catalog->signal_layouts_[cursor]);
            case Section::FallbackFiles: {
                auto &file = catalog->fallback_files_[cursor];
                return decode_fallback_file(scratch, file) &&
                    rebase(file.path_offset, base.path_bytes) &&
                    rebase(file.section_offset, base.fallback_section_count) &&
                    file.section_offset == next_section &&
                    add_u32(next_section, file.section_count);
            }
            case Section::FallbackSections:
                return decode_fallback_section(scratch, catalog->fallback_sections_[cursor]);
            case Section::Paths:
            case Section::Done: return false;
        }
        return false;
    }

    bool advance() {
        while (section != Section::Done && cursor == count()) {
            if (section == Section::Records && compact && !finish_month()) return false;
            section = static_cast<Section>(static_cast<unsigned>(section) + 1);
            cursor = table_block = table_offset = 0;
        }
        return true;
    }

    bool finish() {
        if (!advance() || section != Section::Done || received != info.body_bytes ||
            next_session != info.session_count || next_mask != info.mask_window_count ||
            next_file != info.file_count || next_fallback != info.fallback_file_count) {
            return false;
        }

        uint32_t next_path = 0;
        for (size_t i = 0; i < catalog->size(); ++i) {
            const auto &record = *catalog->record(i);
            auto *owner = const_cast<NightCatalog *>(catalog->record_owner(record.sleep_day));
            if (info.version >= 17 &&
                (record.source_flags & NIGHT_CATALOG_SOURCE_SUMMARY_FALLBACK) &&
                !(record.source_flags & (NIGHT_CATALOG_SOURCE_EDF |
                                          NIGHT_CATALOG_SOURCE_SPOOL_FALLBACK))) {
                for (size_t j = 0; j < record.session_count; ++j) {
                    auto &range = owner->sessions_[record.session_offset + j];
                    if (record.day_start_ms <= 0 || range.start_ms < 0 ||
                        range.end_ms <= range.start_ms ||
                        range.end_ms > INT64_MAX - record.day_start_ms) return false;
                    range.start_ms += record.day_start_ms;
                    range.end_ms += record.day_start_ms;
                }
            }

            // Paths are interleaved by night on disk, although file tables are not.
            for (size_t j = 0; j < record.file_count; ++j) {
                const auto &file = owner->files_[record.file_offset + j];
                if (file.path_offset != next_path ||
                    !add_u32(next_path, size_t(file.path_length) + 1)) return false;
            }
            for (size_t j = 0; j < record.fallback_file_count; ++j) {
                const auto &file = owner->fallback_files_[record.fallback_file_offset + j];
                if (file.path_offset != next_path ||
                    !add_u32(next_path, size_t(file.path_length) + 1)) return false;
            }
        }

        CatalogLayout layout;
        if (!inspect_catalog(*catalog, layout) ||
            layout.records != info.record_count || layout.sessions != info.session_count ||
            layout.masks != info.mask_window_count || layout.files != info.file_count ||
            layout.coverage != info.coverage_count ||
            layout.signal_layouts != info.signal_layout_count ||
            layout.fallback_files != info.fallback_file_count ||
            layout.fallback_sections != info.fallback_section_count ||
            layout.path_bytes != info.path_bytes || next_path != info.path_bytes) return false;

        for (auto &block : catalog->blocks_) {
            std::const_pointer_cast<NightCatalog>(block.owner)->summarize();
        }
        catalog->summarize();
        return true;
    }
};

NightCatalogFileDecoder::~NightCatalogFileDecoder() {
    reset();
}

void NightCatalogFileDecoder::reset() {
    LargeObject::destroy(runtime_);
    runtime_ = nullptr;
    allocation_failed_ = false;
}

bool NightCatalogFileDecoder::allocation_failed() const {
    return allocation_failed_ || (runtime_ && runtime_->allocation_failed);
}

bool NightCatalogFileDecoder::begin(const uint8_t *header, size_t length) {
    NightCatalogFileInfo info;
    if (!parse_header(header, length, info)) {
        reset();
        return false;
    }
    return begin_page(info);
}

bool NightCatalogFileDecoder::begin_page(const NightCatalogFileInfo &info,
                                          const NightCatalogFileInfo *base,
                                          bool revision_sources) {
    reset();
    runtime_ = LargeObject::create<Runtime>();
    if (!runtime_) {
        allocation_failed_ = true;
        return false;
    }

    auto &r = *runtime_;
    r.info = info;
    r.revision_sources = revision_sources;
    if (base) r.base = *base;
    r.compact = !base && !info.file_count && !info.coverage_count && !info.signal_layout_count &&
        !info.fallback_file_count && !info.fallback_section_count && !info.path_bytes;
    r.catalog = NightCatalog::create();
    if (!r.catalog || (!r.compact && !r.catalog->allocate(
            info.record_count, info.session_count, info.mask_window_count,
            info.file_count, info.coverage_count, info.signal_layout_count,
            info.fallback_file_count, info.fallback_section_count, info.path_bytes))) {
        reset();
        allocation_failed_ = true;
        return false;
    }
    return true;
}

bool NightCatalogFileDecoder::append(const uint8_t *bytes, size_t length) {
    if (!runtime_ || runtime_->failed || (length && !bytes)) return false;
    auto &r = *runtime_;
    if (length > r.info.body_bytes - r.received) {
        r.failed = true;
        return false;
    }

    while (length) {
        if (!r.advance() || r.section == Runtime::Section::Done) {
            r.failed = true;
            return false;
        }
        if (r.section == Runtime::Section::Paths) {
            const size_t count = std::min(length, size_t(r.info.path_bytes) - r.cursor);
            memcpy(r.catalog->paths_ + r.cursor, bytes, count);
            r.cursor += count;
            r.received += count;
            bytes += count;
            length -= count;
            continue;
        }

        const size_t count = std::min(length, r.unit_size() - r.scratch_used);
        memcpy(r.scratch + r.scratch_used, bytes, count);
        r.scratch_used += count;
        r.received += count;
        bytes += count;
        length -= count;
        if (r.scratch_used == r.unit_size()) {
            if (!r.consume_unit()) {
                r.failed = true;
                return false;
            }
            ++r.cursor;
            r.scratch_used = 0;
        }
    }
    return true;
}

std::shared_ptr<const NightCatalog> NightCatalogFileDecoder::take_result() {
    std::shared_ptr<const NightCatalog> result;
    if (runtime_ && !runtime_->failed && runtime_->finish()) {
        result = std::move(runtime_->catalog);
    }
    const bool allocation_failure = allocation_failed();
    reset();
    allocation_failed_ = allocation_failure;
    return result;
}

namespace {

constexpr uint32_t NightCatalogFileInfo::*const section_counts[] = {
    &NightCatalogFileInfo::record_count, &NightCatalogFileInfo::session_count,
    &NightCatalogFileInfo::mask_window_count, &NightCatalogFileInfo::file_count,
    &NightCatalogFileInfo::coverage_count, &NightCatalogFileInfo::signal_layout_count,
    &NightCatalogFileInfo::fallback_file_count, &NightCatalogFileInfo::fallback_section_count,
    &NightCatalogFileInfo::path_bytes,
};

}  // namespace

void NightCatalogMonthInput::reset() {
    decoder_.reset();
    month_.reset();
    directory_.reset();
    directory_store_.reset();
    decltype(unchecked_)().swap(unchecked_);
    previous_ = {};
    selected_first_ = selected_end_ = 0;
    state_ = State::End;
}

void NightCatalogMonthInput::start(const NightCatalogFileInfo &file) {
    reset();
    file_ = file;
    const size_t widths[] = {file.record_bytes, RANGE_BYTES, RANGE_BYTES, FILE_BYTES,
        COVERAGE_BYTES, SIGNAL_LAYOUT_BYTES, FALLBACK_FILE_BYTES, FALLBACK_SECTION_BYTES, 1};
    static_assert(sizeof(section_counts) / sizeof(*section_counts) == TableCount);

    size_t at = NightCatalogFileCodec::HeaderBytes;
    for (size_t t = 0; t < TableCount; ++t) {
        first_[t] = 0;
        end_[t] = totals_[t] = file.*section_counts[t];
        widths_[t] = widths[t];
        offsets_[t] = at;
        at += size_t(totals_[t]) * widths[t]; // Sized by inspect() at admission.
    }

    phase_ = Phase::Boundary;
    state_ = file.record_count ? State::Read : (file.body_bytes ? State::Invalid : State::End);
}

void NightCatalogMonthInput::start_directory(const NightCatalogFileInfo &file,
        std::shared_ptr<const ReportSignalStoreCatalog> store) {
    start(file);
    try {
        directory_ = std::allocate_shared<NightCatalogLegacyDirectory>(LargeAllocator<NightCatalogLegacyDirectory>());
    } catch (const std::bad_alloc &) {
        state_ = State::NoMemory;
        return;
    }

    directory_store_ = std::move(store);
    phase_ = Phase::Directory;
}

void NightCatalogMonthInput::directory_rows(const uint8_t *bytes, size_t length) {
    auto &next = directory_->next_;
    try {
        for (size_t pos = 0; pos < length; pos += widths_[Records]) {
            NightCatalogRecord row;
            if (!decode_record(bytes + pos, file_.version, row) || !valid_catalog_row(row) ||
                (previous_.valid() && !(row.sleep_day < previous_)) ||
                row.session_offset != next.sessions || row.mask_window_offset != next.masks ||
                row.file_offset != next.files || row.fallback_file_offset != next.fallbacks) {
                state_ = State::Invalid;
                return;
            }

            int year;
            unsigned month, day;
            calendar_civil_from_days(row.sleep_day.epoch_days(), year, month, day);
            const auto first_day = row.sleep_day.epoch_days() - int(day) + 1;
            auto &months = directory_->months_;
            if (months.empty() || months.back().first_day != first_day) months.push_back({first_day, next});
            directory_->present.set(row.sleep_day, true);
            if (!row.unresolved_history && !directory_->latest_resolved.valid())
                directory_->latest_resolved = row.sleep_day;

            bool needs_metadata;
            if (report_calendar_night_visible(row, directory_store_.get(), &needs_metadata)) {
                directory_->visible.set(row.sleep_day, true);
            } else if (needs_metadata) {
                unchecked_.push_back({row.sleep_day, row.source_revision});
            }

            previous_ = row.sleep_day;
            ++next.records;
            if (!add_u32(next.sessions, row.session_count) || next.sessions > totals_[Sessions] ||
                !add_u32(next.masks, row.mask_window_count) || next.masks > totals_[Masks] ||
                !add_u32(next.files, row.file_count) || next.files > totals_[Files] ||
                !add_u32(next.fallbacks, row.fallback_file_count) || next.fallbacks > totals_[Fallbacks]) {
                state_ = State::Invalid;
                return;
            }
        }
    } catch (const std::bad_alloc &) {
        state_ = State::NoMemory;
        return;
    }

    first_[Records] = next.records;
    if (next.records == totals_[Records]) {
        state_ = next.sessions == totals_[Sessions] && next.masks == totals_[Masks] &&
            next.files == totals_[Files] && next.fallbacks == totals_[Fallbacks] ? State::End : State::Invalid;
    }
}

const NightCatalogMonthInput::EmptySummary *NightCatalogMonthInput::unchecked_summary() const {
    return (state_ == State::Read || state_ == State::End) && !unchecked_.empty() ? &unchecked_.back() : nullptr;
}

void NightCatalogMonthInput::finish_summary(bool visible) {
    try {
        if (visible) directory_->visible.set(unchecked_.back().day, true);
        unchecked_.pop_back();
    } catch (const std::bad_alloc &) { state_ = State::NoMemory; }
}

std::shared_ptr<NightCatalogLegacyDirectory> NightCatalogMonthInput::take_directory() {
    return state_ == State::End && unchecked_.empty() ? std::move(directory_) : nullptr;
}

bool NightCatalogMonthInput::select(const NightCatalogFileInfo &file,
        const NightCatalogLegacyDirectory &directory, SleepDayId day) {
    start(file);
    int year;
    unsigned month, dom;
    if (!day.valid() || !calendar_civil_from_days(day.epoch_days(), year, month, dom)) return false;
    const auto key = day.epoch_days() - int(dom) + 1;
    const auto &months = directory.months_;
    const auto it = std::lower_bound(months.begin(), months.end(), key,
        [](const auto &entry, int32_t first_day) { return entry.first_day > first_day; });
    if (it == months.end() || it->first_day != key) return false;
    selected_first_ = key;
    selected_end_ = key + calendar_days_in_month(year, month);

    const auto set = [&](uint32_t *bounds, const NightCatalogLegacyDirectory::Cursor &cursor) {
        std::copy(totals_, totals_ + TableCount, bounds);
        bounds[Records] = cursor.records;
        bounds[Sessions] = cursor.sessions;
        bounds[Masks] = cursor.masks;
        bounds[Files] = cursor.files;
        bounds[Fallbacks] = cursor.fallbacks;
    };
    set(first_, it->start);
    set(end_, it + 1 == months.end() ? directory.next_ : (it + 1)->start);
    resolve_children(true);
    return true;
}

NightCatalogMonthInput::Range NightCatalogMonthInput::range() const {
    if (state_ != State::Read) return {};
    if (phase_ == Phase::Boundary || phase_ == Phase::Directory) {
        const auto count = std::min<uint32_t>(32, totals_[Records] - first_[Records]);
        return {offsets_[Records] + size_t(first_[Records]) * widths_[Records],
                count * widths_[Records]};
    }

    if (phase_ != Phase::Payload) {
        const bool first = phase_ == Phase::FirstFile || phase_ == Phase::FirstFallback;
        const size_t t = phase_ == Phase::NextFile || phase_ == Phase::FirstFile ? Files : Fallbacks;
        return {offsets_[t] + size_t((first ? first_ : end_)[t]) * widths_[t], widths_[t]};
    }

    const size_t bytes = size_t(end_[table_] - first_[table_]) * widths_[table_];
    return {offsets_[table_] + size_t(first_[table_]) * widths_[table_] + consumed_,
            std::min<size_t>(16 * 1024, bytes - consumed_)};
}

void NightCatalogMonthInput::accept(const uint8_t *bytes, size_t length) {
    if (state_ != State::Read || !bytes || length != range().length) {
        state_ = State::Invalid;
        return;
    }
    if (phase_ == Phase::Directory) {
        directory_rows(bytes, length);
        return;
    }
    if (phase_ == Phase::Payload) {
        if (!decoder_.append(bytes, length)) {
            state_ = decoder_.allocation_failed() ? State::NoMemory : State::Invalid;
            return;
        }
        consumed_ += length;
        advance_payload();
        return;
    }

    // The following record gives the exclusive end of the month's tables.
    // Paths interleave EDF and fallback files by night; the earlier of the
    // two following paths ends this month's contiguous string table.
    if (phase_ == Phase::Boundary) {
        std::copy(totals_, totals_ + TableCount, end_);
        int first_year = 0;
        unsigned first_month = 0;
        for (size_t pos = 0; pos < length; pos += widths_[Records]) {
            const auto *row = bytes + pos;
            SleepDayId day;
            if (!SleepDayId::from_epoch_days(int32_t(get_le32(row)), day) ||
                (previous_.valid() && !(day < previous_))) {
                state_ = State::Invalid;
                return;
            }
            int year;
            unsigned month, dom;
            calendar_civil_from_days(day.epoch_days(), year, month, dom);
            if (pos && (year != first_year || month != first_month)) {
                end_[Records] = first_[Records] + pos / widths_[Records];
                end_[Sessions] = get_le32(row + 32);
                end_[Masks] = get_le32(row + 40);
                end_[Files] = get_le32(row + 48);
                end_[Fallbacks] = get_le32(row + (file_.version == 11 ? 108 : 160));
                break;
            }
            previous_ = day;
            first_year = year;
            first_month = month;
        }
        resolve_children(false);
        if (state_ == State::Read && phase_ == Phase::Payload) {
            const size_t records = size_t(end_[Records] - first_[Records]) * widths_[Records];
            if (!decoder_.append(bytes, records)) {
                state_ = decoder_.allocation_failed() ? State::NoMemory : State::Invalid;
                return;
            }
            consumed_ = records;
            advance_payload();
        }
    } else {
        const bool first = phase_ == Phase::FirstFile || phase_ == Phase::FirstFallback;
        auto *bounds = first ? first_ : end_;
        const bool file = phase_ == Phase::FirstFile || phase_ == Phase::NextFile;
        if (file) {
            bounds[Coverage] = get_le32(bytes + 16);
            bounds[Layouts] = get_le32(bytes + 88);
            bounds[Paths] = get_le32(bytes + 4);
        } else {
            bounds[Sections] = get_le32(bytes + 8);
            bounds[Paths] = std::min(bounds[Paths], get_le32(bytes));
        }
        resolve_children(first, true, !file);
    }
}

void NightCatalogMonthInput::resolve_children(bool first, bool file_done, bool fallback_done) {
    auto *bounds = first ? first_ : end_;
    if (bounds[Files] > totals_[Files] || bounds[Fallbacks] > totals_[Fallbacks]) {
        state_ = State::Invalid;
        return;
    }

    if (first && !bounds[Records]) {
        bounds[Coverage] = bounds[Layouts] = bounds[Sections] = bounds[Paths] = 0;
    } else if (!file_done && bounds[Files] < totals_[Files]) {
        phase_ = first ? Phase::FirstFile : Phase::NextFile;
        return;
    } else if (!fallback_done && bounds[Fallbacks] < totals_[Fallbacks]) {
        phase_ = first ? Phase::FirstFallback : Phase::NextFallback;
        return;
    }

    if (first) resolve_children(false);
    else prepare_page();
}

void NightCatalogMonthInput::prepare_page() {
    NightCatalogFileInfo page = file_, base;
    page.body_bytes = 0;
    for (size_t t = 0; t < TableCount; ++t) {
        if (end_[t] < first_[t] || end_[t] > totals_[t]) {
            state_ = State::Invalid;
            return;
        }
        page.*section_counts[t] = end_[t] - first_[t];
        base.*section_counts[t] = first_[t];
        page.body_bytes += size_t(page.*section_counts[t]) * widths_[t];
    }
    page.total_bytes = NightCatalogFileCodec::HeaderBytes + page.body_bytes;
    if (!decoder_.begin_page(page, &base)) {
        state_ = decoder_.allocation_failed() ? State::NoMemory : State::Invalid;
        return;
    }
    phase_ = Phase::Payload;
    table_ = consumed_ = 0;
}

void NightCatalogMonthInput::advance_payload() {
    while (table_ < TableCount &&
           consumed_ == size_t(end_[table_] - first_[table_]) * widths_[table_]) {
        ++table_;
        consumed_ = 0;
    }
    if (table_ == TableCount) {
        month_ = decoder_.take_result();
        // A selected range must actually belong to the requested month,
        // even on media whose modification timestamps have low resolution.
        if (month_ && selected_end_ != selected_first_ &&
            (!month_->size() || month_->record(0)->sleep_day.epoch_days() >= selected_end_ ||
             month_->record(month_->size() - 1)->sleep_day.epoch_days() < selected_first_)) month_.reset();
        state_ = month_ ? State::Month :
            (decoder_.allocation_failed() ? State::NoMemory : State::Invalid);
    }
}

std::shared_ptr<const NightCatalog> NightCatalogMonthInput::take_month() {
    if (state_ != State::Month) return {};
    std::copy(end_, end_ + TableCount, first_);
    state_ = selected_end_ != selected_first_ || first_[Records] == totals_[Records] ? State::End : State::Read;
    phase_ = Phase::Boundary;
    return std::move(month_);
}

std::shared_ptr<const NightCatalog> NightCatalogFileCodec::decode(
    const uint8_t *header, size_t header_length,
    const uint8_t *body, size_t body_length) {
    NightCatalogFileDecoder decoder;
    if (!decoder.begin(header, header_length) || !decoder.append(body, body_length)) return {};
    return decoder.take_result();
}

}  // namespace aircannect
