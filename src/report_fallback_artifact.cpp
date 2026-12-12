#include "report_fallback_artifact.h"

#include <algorithm>
#include <stdio.h>
#include <string.h>

#include "checked_size.h"
#include "large_scratch_array.h"
#include "little_endian.h"
#include "report_fallback_payload_layout.h"
#include "storage_read_port.h"
#include "storage_path.h"

namespace aircannect {
namespace {

using LittleEndian::get_le16;
using LittleEndian::get_le32;
using LittleEndian::get_le64;
using LittleEndian::put_le16;
using LittleEndian::put_le32;
using LittleEndian::put_le64;

constexpr uint8_t FILE_MAGIC_V5[8] = {
    'A', 'C', 'F', 'B', 'A', 'C', 'K', '5',
};
constexpr uint8_t FILE_MAGIC_V6[8] = {
    'A', 'C', 'F', 'B', 'A', 'C', 'K', '6',
};
constexpr uint8_t FILE_MAGIC_V7[8] = {
    'A', 'C', 'F', 'B', 'A', 'C', 'K', '7',
};
constexpr uint8_t FILE_MAGIC_V8[8] = {
    'A', 'C', 'F', 'B', 'A', 'C', 'K', '8',
};
constexpr uint8_t NO_SIGNAL = UINT8_MAX;
constexpr size_t TIMEZONE_OFFSET = 28;
constexpr size_t IDENTITY_OFFSET = 56;
constexpr size_t METADATA_CRC_OFFSET = 64;
constexpr size_t HEADER_CRC_OFFSET = 68;
constexpr size_t BUILDER_GROWTH_BYTES = 64 * 1024;
constexpr int32_t TIMEZONE_BIAS = 2048;
constexpr int32_t MAX_TIMEZONE_OFFSET_MINUTES = 24 * 60;

bool timezone_offset_valid(int32_t minutes) {
    return minutes >= -MAX_TIMEZONE_OFFSET_MINUTES &&
           minutes <= MAX_TIMEZONE_OFFSET_MINUTES;
}

bool decode_timezone_offset(uint32_t encoded,
                            bool &valid,
                            int32_t &minutes) {
    valid = encoded != 0;
    minutes = 0;
    if (!valid) return true;
    if (encoded > INT32_MAX) return false;

    minutes = static_cast<int32_t>(encoded) - TIMEZONE_BIAS;
    return timezone_offset_valid(minutes);
}

uint32_t encode_timezone_offset(bool valid, int32_t minutes) {
    return valid
        ? static_cast<uint32_t>(minutes + TIMEZONE_BIAS)
        : 0;
}

bool range_valid(const NightCatalogTimeRange &range,
                 int64_t day_start_ms,
                 int64_t day_end_ms) {
    return range.valid() && range.start_ms >= day_start_ms &&
           range.end_ms <= day_end_ms;
}

bool sessions_valid(const NightCatalogTimeRange *sessions,
                    size_t session_count,
                    int64_t day_start_ms,
                    int64_t day_end_ms) {
    if (!sessions || session_count == 0 ||
        session_count > ReportFallbackArtifactCodec::MaxSessions) {
        return false;
    }

    for (size_t i = 0; i < session_count; ++i) {
        if (!range_valid(sessions[i], day_start_ms, day_end_ms) ||
            (i > 0 && sessions[i].start_ms < sessions[i - 1].end_ms)) {
            return false;
        }
    }
    return true;
}

bool valid_source(ReportSourceId source) {
    return static_cast<uint8_t>(source) <=
        static_cast<uint8_t>(ReportSourceId::TriggerCycleEvent);
}

bool valid_series_source(ReportSourceId source) {
    const ReportSourceDef *definition = report_source_def(source);
    return definition && report_source_is_sampled(*definition);
}

bool valid_event_source(ReportSourceId source) {
    return source == ReportSourceId::RespiratoryEvents;
}

bool section_input_valid(const ReportFallbackSectionInput &section) {
    if (!section.coverage.valid() || !valid_source(section.source) ||
        section.payload_size > UINT32_MAX ||
        section.payload_size > AC_STORAGE_PREPARED_READ_MAX_BYTES ||
        (section.payload_size > 0 && !section.payload)) {
        return false;
    }

    if (section.kind == ReportFallbackSectionKind::Series) {
        const ReportSignalDef *signal = report_signal_def(section.signal);
        return signal && valid_series_source(section.source) &&
               (section.source == signal->preferred_source ||
                section.source == signal->fallback_source) &&
               report_signal_bit(section.signal) != 0 &&
               section.event_mask == 0 && section.record_count > 0 &&
               section.sample_interval_ms > 0 &&
               section.payload_schema ==
                   REPORT_SERIES_CHUNK_PAYLOAD_SCHEMA_V2 &&
               section.payload_size > 0;
    }
    if (report_fallback_has_events(section.kind)) {
        const size_t record_bytes = report_event_record_wire_size();
        if (section.record_count > SIZE_MAX / record_bytes) return false;
        const size_t expected =
            static_cast<size_t>(section.record_count) * record_bytes;
        return valid_event_source(section.source) &&
               section.signal == ReportSignalId::Invalid &&
               section.event_mask != 0 &&
               section.sample_interval_ms == 0 &&
               (section.event_mask & ~REPORT_EVENT_ALL) == 0 &&
               section.payload_schema ==
                   REPORT_EVENT_CHUNK_PAYLOAD_SCHEMA_V1 &&
               expected == section.payload_size;
    }
    if (section.kind == ReportFallbackSectionKind::Unavailable) {
        const ReportSignalDef *signal = report_signal_def(section.signal);
        return signal && valid_series_source(section.source) &&
               (section.source == signal->preferred_source ||
                section.source == signal->fallback_source) &&
               report_signal_bit(section.signal) != 0 &&
               section.event_mask == 0 && section.payload_schema == 0 &&
               section.record_count == 0 &&
               section.sample_interval_ms == 0 &&
               section.payload_size == 0;
    }
    return false;
}

bool section_precedes(const ReportFallbackSectionInput &lhs,
                      const ReportFallbackSectionInput &rhs) {
    if (lhs.kind != rhs.kind) {
        return static_cast<uint8_t>(lhs.kind) <
               static_cast<uint8_t>(rhs.kind);
    }
    if (lhs.source != rhs.source) {
        return static_cast<uint8_t>(lhs.source) <
               static_cast<uint8_t>(rhs.source);
    }
    if (lhs.signal != rhs.signal) {
        return static_cast<uint8_t>(lhs.signal) <
               static_cast<uint8_t>(rhs.signal);
    }
    if (lhs.event_mask != rhs.event_mask) {
        return lhs.event_mask < rhs.event_mask;
    }
    if (lhs.coverage.start_ms != rhs.coverage.start_ms) {
        return lhs.coverage.start_ms < rhs.coverage.start_ms;
    }
    return lhs.coverage.end_ms < rhs.coverage.end_ms;
}

ReportFallbackSectionInput section_sort_key(
    const ReportFallbackSection &section) {
    ReportFallbackSectionInput key;
    key.kind = section.kind;
    key.source = section.source;
    key.signal = section.signal;
    key.event_mask = section.event_mask;
    key.coverage = section.coverage;
    return key;
}

void encode_section(uint8_t *out,
                    const ReportFallbackSectionInput &section,
                    uint64_t data_offset) {
    out[0] = static_cast<uint8_t>(section.kind);
    out[1] = static_cast<uint8_t>(section.source);
    out[2] = !report_fallback_has_events(section.kind)
        ? static_cast<uint8_t>(section.signal)
        : NO_SIGNAL;
    out[3] = section.event_mask;
    put_le32(out + 4, section.payload_schema);
    put_le32(out + 8, section.record_count);
    put_le32(out + 12, section.sample_interval_ms);
    put_le64(out + 16,
             static_cast<uint64_t>(section.coverage.start_ms));
    put_le64(out + 24,
             static_cast<uint64_t>(section.coverage.end_ms));
    put_le64(out + 32, data_offset);
    put_le32(out + 40, static_cast<uint32_t>(section.payload_size));
    put_le32(out + 44, 0);
}

bool decode_section(const uint8_t *in, ReportFallbackSection &section) {
    const uint8_t signal = in[2];
    section.kind = static_cast<ReportFallbackSectionKind>(in[0]);
    section.source = static_cast<ReportSourceId>(in[1]);
    section.signal = signal == NO_SIGNAL
        ? ReportSignalId::Invalid
        : static_cast<ReportSignalId>(signal);
    section.event_mask = in[3];
    section.payload_schema = get_le32(in + 4);
    section.record_count = get_le32(in + 8);
    section.sample_interval_ms = get_le32(in + 12);
    section.coverage.start_ms = static_cast<int64_t>(get_le64(in + 16));
    section.coverage.end_ms = static_cast<int64_t>(get_le64(in + 24));
    section.data_offset = get_le64(in + 32);
    section.data_size = get_le32(in + 40);
    section.data_crc32 = get_le32(in + 44);
    return true;
}

void encode_range(uint8_t *out, const NightCatalogTimeRange &range) {
    put_le64(out, static_cast<uint64_t>(range.start_ms));
    put_le64(out + 8, static_cast<uint64_t>(range.end_ms));
}

NightCatalogTimeRange decode_range(const uint8_t *in) {
    return {
        static_cast<int64_t>(get_le64(in)),
        static_cast<int64_t>(get_le64(in + 8)),
    };
}

}  // namespace

bool ReportFallbackArtifactView::session(
    size_t index,
    NightCatalogTimeRange &out) const {
    if (!session_bytes || index >= info.session_count) return false;

    out = decode_range(session_bytes +
                       index * ReportFallbackArtifactCodec::SessionBytes);
    return range_valid(out, info.day_start_ms, info.day_end_ms);
}

bool ReportFallbackArtifactView::section(
    size_t index,
    ReportFallbackSection &out) const {
    if (!section_bytes || index >= info.section_count) return false;

    const uint8_t *record = section_bytes + index *
        ReportFallbackArtifactCodec::SectionBytes;
    if (!decode_section(record, out) ||
        !report_fallback_section_valid(out,
                                       info.day_start_ms,
                                       info.day_end_ms,
                                       info.metadata_bytes,
                                       info.total_bytes)) {
        return false;
    }
    return true;
}

bool ReportFallbackArtifactView::redundant_for(const NightCatalog &catalog) const {
    if (!empty_acquisition) return false;
    const auto *night = catalog.find(info.sleep_day);
    if (!night || night->unresolved_history || (night->source_flags & NIGHT_CATALOG_SOURCE_TIME_CONFLICT) ||
        !(night->source_flags & (NIGHT_CATALOG_SOURCE_SUMMARY_FALLBACK | NIGHT_CATALOG_SOURCE_EDF)) ||
        night->day_start_ms != info.day_start_ms || night->day_end_ms != info.day_end_ms ||
        night->timezone_offset_valid != info.timezone_offset_valid ||
        (info.timezone_offset_valid && night->timezone_offset_minutes != info.timezone_offset_minutes)) return false;

    size_t count = 0;
    const auto *ranges = catalog.sessions(*night, count);
    if (!ranges || count != info.session_count) return false;
    for (size_t i = 0; i < count; ++i) {
        NightCatalogTimeRange saved;
        if (!session(i, saved) || saved.start_ms != ranges[i].start_ms || saved.end_ms != ranges[i].end_ms) return false;
    }
    return true;
}

bool ReportFallbackArtifactCodec::inspect_header(
    const uint8_t *header,
    size_t header_length,
    ReportFallbackArtifactInfo &info) {
    info = {};
    if (!header || header_length < HeaderBytes ||
        (get_le16(header + 8) != LegacyVersion &&
         get_le16(header + 8) != SourceClockVersion &&
         get_le16(header + 8) != Version &&
         get_le16(header + 8) != CanonicalClockVersion)) {
        return false;
    }

    const uint16_t version = get_le16(header + 8);
    const uint8_t *magic = version == LegacyVersion
        ? FILE_MAGIC_V5
        : version == SourceClockVersion ? FILE_MAGIC_V6
        : version == CanonicalClockVersion ? FILE_MAGIC_V7 : FILE_MAGIC_V8;
    if (memcmp(header, magic, sizeof(FILE_MAGIC_V5)) != 0 ||
        get_le16(header + 10) != HeaderBytes ||
        get_le16(header + 12) != SessionBytes ||
        get_le16(header + 14) != SectionBytes) {
        return false;
    }

    SleepDayId sleep_day;
    if (!SleepDayId::from_epoch_days(
            static_cast<int32_t>(get_le32(header + 16)), sleep_day)) {
        return false;
    }

    const uint32_t session_count = get_le32(header + 20);
    const uint32_t section_count = get_le32(header + 24);
    bool timezone_valid = false;
    int32_t timezone_minutes = 0;
    if (!decode_timezone_offset(get_le32(header + TIMEZONE_OFFSET),
                                timezone_valid,
                                timezone_minutes)) {
        return false;
    }
    const int64_t day_start_ms =
        static_cast<int64_t>(get_le64(header + 32));
    const int64_t day_end_ms =
        static_cast<int64_t>(get_le64(header + 40));
    const uint64_t payload_bytes_u64 = get_le64(header + 48);
    const uint64_t content_identity = get_le64(header + IDENTITY_OFFSET);
    if (session_count == 0 || session_count > MaxSessions ||
        section_count == 0 || section_count > MaxSections ||
        day_start_ms <= 0 || day_end_ms <= day_start_ms ||
        payload_bytes_u64 > MaxFileBytes || content_identity == 0) {
        return false;
    }

    size_t session_bytes = 0;
    size_t section_bytes = 0;
    size_t metadata_bytes = 0;
    size_t total_bytes = 0;
    if (!CheckedSize::multiply(session_count, SessionBytes, session_bytes) ||
        !CheckedSize::multiply(section_count, SectionBytes, section_bytes) ||
        !CheckedSize::add(HeaderBytes, session_bytes, metadata_bytes) ||
        !CheckedSize::add(metadata_bytes, section_bytes, metadata_bytes) ||
        payload_bytes_u64 > SIZE_MAX ||
        !CheckedSize::add(metadata_bytes,
                          static_cast<size_t>(payload_bytes_u64),
                          total_bytes) ||
        total_bytes > MaxFileBytes) {
        return false;
    }

    info.sleep_day = sleep_day;
    info.canonical_clock = version == CanonicalClockVersion;
    info.day_start_ms = day_start_ms;
    info.day_end_ms = day_end_ms;
    info.content_identity = content_identity;
    info.session_count = session_count;
    info.section_count = section_count;
    info.metadata_bytes = metadata_bytes;
    info.payload_bytes = static_cast<size_t>(payload_bytes_u64);
    info.total_bytes = total_bytes;
    info.timezone_offset_minutes = timezone_minutes;
    info.timezone_offset_valid = timezone_valid;
    info.legacy_day_conflict = version <= SourceClockVersion &&
        info.timezone_offset_valid && timezone_minutes >= 720;
    return true;
}

std::shared_ptr<const LargeByteBuffer> ReportFallbackArtifactCodec::repair_date(
    const uint8_t *bytes, size_t length, const ReportFallbackArtifactInfo &accepted) {
    SleepDayId day;
    if (!accepted.legacy_day_conflict || accepted.timezone_offset_minutes > 1199 ||
        length < HeaderBytes || !SleepDayId::from_epoch_days(
            accepted.sleep_day.epoch_days() - 1, day)) return {};

    auto output = LargeByteBuffer::allocate(length);
    if (!output) return {};
    memcpy(output->data(), bytes, length);
    memcpy(output->data(), FILE_MAGIC_V8, sizeof(FILE_MAGIC_V8));
    put_le16(output->data() + 8, Version);
    put_le32(output->data() + 16, day.epoch_days());
    put_le32(output->data() + TIMEZONE_OFFSET,
             encode_timezone_offset(true, accepted.timezone_offset_minutes - 1440));
    return LargeByteBuffer::freeze(std::move(output));
}

bool ReportFallbackArtifactCodec::decode_metadata(
    const uint8_t *metadata,
    size_t metadata_length,
    ReportFallbackArtifactView &view) {
    view = {};
    ReportFallbackArtifactInfo info;
    if (!inspect_header(metadata, metadata_length, info) ||
        metadata_length < info.metadata_bytes) {
        return false;
    }

    const uint8_t *session_bytes = metadata + HeaderBytes;
    const size_t sessions_size =
        static_cast<size_t>(info.session_count) * SessionBytes;
    const uint8_t *section_bytes = session_bytes + sessions_size;
    NightCatalogTimeRange previous_session;
    for (size_t i = 0; i < info.session_count; ++i) {
        const NightCatalogTimeRange session =
            decode_range(session_bytes + i * SessionBytes);
        if (!range_valid(session, info.day_start_ms, info.day_end_ms) ||
            (i > 0 && session.start_ms < previous_session.end_ms)) {
            return false;
        }
        previous_session = session;
    }

    LargeScratchArray<ReportFallbackSection> physical_sections;
    if (!physical_sections.allocate(info.section_count)) return false;

    size_t payload_bytes = 0;
    bool empty_acquisition = get_le16(metadata + 8) == Version && info.payload_bytes == 0;
    bool unavailable = false, checked_events = false;
    ReportFallbackSection previous;
    bool have_previous = false;
    for (size_t i = 0; i < info.section_count; ++i) {
        ReportFallbackSection section;
        if (!decode_section(section_bytes + i * SectionBytes, section) ||
            !report_fallback_section_valid(section,
                                           info.day_start_ms,
                                           info.day_end_ms,
                                           info.metadata_bytes,
                                           info.total_bytes) ||
            section.data_size > info.payload_bytes - payload_bytes) {
            return false;
        }
        if (have_previous) {
            if (!section_precedes(section_sort_key(previous),
                                  section_sort_key(section))) {
                return false;
            }
        }

        physical_sections.data()[i] = section;
        empty_acquisition &= section.record_count == 0 && section.data_size == 0 &&
            (section.kind == ReportFallbackSectionKind::Unavailable ||
             section.kind == ReportFallbackSectionKind::Events);
        unavailable |= section.kind == ReportFallbackSectionKind::Unavailable;
        checked_events |= section.kind == ReportFallbackSectionKind::Events && section.event_mask == REPORT_EVENT_ALL;
        payload_bytes += section.data_size;
        previous = section;
        have_previous = true;
    }
    if (payload_bytes != info.payload_bytes) return false;

    if (info.section_count > 1) {
        std::sort(physical_sections.data(),
                  physical_sections.data() + info.section_count,
                  [](const ReportFallbackSection &lhs,
                     const ReportFallbackSection &rhs) {
                      if (lhs.data_offset != rhs.data_offset) {
                          return lhs.data_offset < rhs.data_offset;
                      }
                      return lhs.data_size < rhs.data_size;
                  });
    }
    bool have_payload = false;
    uint64_t previous_payload_end = 0;
    for (size_t i = 0; i < info.section_count; ++i) {
        const ReportFallbackSection &section = physical_sections.data()[i];
        if (section.data_size == 0) continue;

        const uint64_t section_end =
            section.data_offset + section.data_size;
        if (have_payload && section.data_offset < previous_payload_end) {
            return false;
        }
        previous_payload_end = section_end;
        have_payload = true;
    }

    view.info = info;
    view.empty_acquisition = empty_acquisition && unavailable && checked_events;
    view.session_bytes = session_bytes;
    view.section_bytes = section_bytes;
    return true;
}

std::shared_ptr<const LargeByteBuffer> ReportFallbackArtifactCodec::encode(
    SleepDayId sleep_day,
    uint64_t identity,
    int64_t day_start_ms,
    int64_t day_end_ms,
    const NightCatalogTimeRange *sessions,
    size_t session_count,
    const ReportFallbackSectionInput *sections,
    size_t section_count,
    bool timezone_valid,
    int32_t timezone_minutes) {
    if (!sleep_day.valid() || identity == 0 || day_start_ms <= 0 ||
        day_end_ms <= day_start_ms ||
        (timezone_valid && !timezone_offset_valid(timezone_minutes)) ||
        !sessions_valid(sessions,
                        session_count,
                        day_start_ms,
                        day_end_ms) ||
        !sections || section_count == 0 ||
        section_count > MaxSections) {
        return {};
    }

    for (size_t i = 0; i < section_count; ++i) {
        if (!section_input_valid(sections[i]) ||
            sections[i].coverage.start_ms < day_start_ms ||
            sections[i].coverage.end_ms > day_end_ms ||
            (i > 0 && !section_precedes(sections[i - 1], sections[i]))) {
            return {};
        }
    }

    ReportFallbackArtifactBuilder builder;
    if (!builder.begin(sleep_day,
                       identity,
                       day_start_ms,
                       day_end_ms,
                       sessions,
                       session_count,
                       timezone_valid,
                       timezone_minutes)) {
        return {};
    }
    for (size_t i = 0; i < section_count; ++i) {
        if (!builder.append_section(sections[i])) return {};
    }
    return builder.finish();
}

bool ReportFallbackArtifactBuilder::begin(
    SleepDayId sleep_day,
    uint64_t identity,
    int64_t day_start_ms,
    int64_t day_end_ms,
    const NightCatalogTimeRange *sessions,
    size_t session_count,
    bool timezone_valid,
    int32_t timezone_minutes,
    bool canonical_clock,
    bool external_payload) {
    reset();
    if (!sleep_day.valid() || identity == 0 || day_start_ms <= 0 ||
        day_end_ms <= day_start_ms ||
        (timezone_valid && !timezone_offset_valid(timezone_minutes)) ||
        !sessions_valid(sessions,
                        session_count,
                        day_start_ms,
                        day_end_ms)) {
        return false;
    }

    output_ = LargeByteBuffer::allocate(
        ReportFallbackArtifactCodec::MaxMetadataBytes);
    if (!output_) return false;

    memset(output_->data(),
           0,
           ReportFallbackArtifactCodec::MaxMetadataBytes);
    uint8_t *session_table = output_->data() +
        ReportFallbackArtifactCodec::HeaderBytes;
    for (size_t i = 0; i < session_count; ++i) {
        encode_range(session_table +
                         i * ReportFallbackArtifactCodec::SessionBytes,
                     sessions[i]);
    }

    sleep_day_ = sleep_day;
    identity_ = identity;
    day_start_ms_ = day_start_ms;
    day_end_ms_ = day_end_ms;
    timezone_offset_minutes_ = timezone_minutes;
    timezone_offset_valid_ = timezone_valid;
    canonical_clock_ = canonical_clock;
    external_payload_ = external_payload;
    session_count_ = session_count;
    return true;
}

void ReportFallbackArtifactBuilder::reset() {
    output_.reset();
    sleep_day_ = {};
    identity_ = 0;
    day_start_ms_ = 0;
    day_end_ms_ = 0;
    timezone_offset_minutes_ = 0;
    timezone_offset_valid_ = false;
    canonical_clock_ = false;
    external_payload_ = false;
    session_count_ = 0;
    section_count_ = 0;
    payload_bytes_ = 0;
    reserved_section_ = {};
    reserved_payload_offset_ = 0;
    section_reserved_ = false;
}

bool ReportFallbackArtifactBuilder::append_section(
    const ReportFallbackSectionInput &section) {
    uint8_t *payload = nullptr;
    if (!reserve_section(section, payload)) return false;
    if (section.payload_size > 0) {
        memcpy(payload, section.payload, section.payload_size);
    }
    return commit_reserved_section();
}

bool ReportFallbackArtifactBuilder::reserve_section(
    const ReportFallbackSectionInput &section,
    uint8_t *&payload) {
    payload = nullptr;
    if (external_payload_ || !accepts_section(section)) return false;

    const size_t required_size =
        ReportFallbackArtifactCodec::MaxMetadataBytes + payload_bytes_ +
        section.payload_size;
    if (!ensure_output_size(required_size)) return false;

    reserved_section_ = section;
    reserved_section_.payload = nullptr;
    reserved_payload_offset_ =
        ReportFallbackArtifactCodec::MaxMetadataBytes + payload_bytes_;
    section_reserved_ = true;
    payload = output_->data() + reserved_payload_offset_;
    return true;
}

bool ReportFallbackArtifactBuilder::accepts_section(
    const ReportFallbackSectionInput &section) const {
    if (!output_ || section_reserved_ ||
        section_count_ >= ReportFallbackArtifactCodec::MaxSections ||
        section.coverage.start_ms < day_start_ms_ ||
        section.coverage.end_ms > day_end_ms_) {
        return false;
    }

    ReportFallbackSectionInput validated = section;
    validated.payload = section.payload_size > 0
        ? reinterpret_cast<const uint8_t *>(1)
        : nullptr;
    if (!section_input_valid(validated) ||
        payload_bytes_ > ReportFallbackArtifactCodec::MaxFileBytes -
            ReportFallbackArtifactCodec::MaxMetadataBytes ||
        section.payload_size > ReportFallbackArtifactCodec::MaxFileBytes -
            ReportFallbackArtifactCodec::MaxMetadataBytes -
            payload_bytes_) {
        return false;
    }

    return true;
}

bool ReportFallbackArtifactBuilder::append_section_metadata(
    const ReportFallbackSectionInput &section) {
    if (!external_payload_ || !accepts_section(section)) return false;

    encode_section(temporary_section_record(section_count_), section,
                   ReportFallbackArtifactCodec::MaxMetadataBytes + payload_bytes_);
    payload_bytes_ += section.payload_size;
    ++section_count_;
    return true;
}

bool ReportFallbackArtifactBuilder::ensure_output_size(
    size_t required_size) {
    if (!output_ ||
        required_size > ReportFallbackArtifactCodec::MaxFileBytes) {
        return false;
    }
    if (required_size <= output_->size()) return true;

    const size_t remaining =
        ReportFallbackArtifactCodec::MaxFileBytes - required_size;
    const size_t rounding = std::min(remaining, BUILDER_GROWTH_BYTES - 1);
    const size_t target =
        ((required_size + rounding) / BUILDER_GROWTH_BYTES) *
        BUILDER_GROWTH_BYTES;
    return output_->grow(target);
}

bool ReportFallbackArtifactBuilder::commit_reserved_section() {
    if (!output_ || !section_reserved_) return false;

    encode_section(temporary_section_record(section_count_),
                   reserved_section_,
                   reserved_payload_offset_);
    payload_bytes_ += reserved_section_.payload_size;
    section_count_++;
    discard_reserved_section();
    return true;
}

void ReportFallbackArtifactBuilder::discard_reserved_section() {
    reserved_section_ = {};
    reserved_payload_offset_ = 0;
    section_reserved_ = false;
}

uint8_t *ReportFallbackArtifactBuilder::temporary_section_record(
    size_t index) const {
    if (!output_ || index >= ReportFallbackArtifactCodec::MaxSections) {
        return nullptr;
    }

    return output_->data() + ReportFallbackArtifactCodec::HeaderBytes +
        ReportFallbackArtifactCodec::MaxSessions *
            ReportFallbackArtifactCodec::SessionBytes +
        index * ReportFallbackArtifactCodec::SectionBytes;
}

bool ReportFallbackArtifactBuilder::sort_sections() {
    uint8_t record[ReportFallbackArtifactCodec::SectionBytes];
    for (size_t i = 1; i < section_count_; ++i) {
        memcpy(record,
               temporary_section_record(i),
               sizeof(record));

        ReportFallbackSection current;
        if (!decode_section(record, current)) return false;

        size_t position = i;
        while (position > 0) {
            ReportFallbackSection previous;
            if (!decode_section(temporary_section_record(position - 1),
                                previous)) {
                return false;
            }
            if (section_precedes(section_sort_key(previous),
                                 section_sort_key(current))) {
                break;
            }

            memcpy(temporary_section_record(position),
                   temporary_section_record(position - 1),
                   sizeof(record));
            position--;
        }
        memcpy(temporary_section_record(position), record, sizeof(record));
    }

    for (size_t i = 1; i < section_count_; ++i) {
        ReportFallbackSection previous;
        ReportFallbackSection current;
        if (!decode_section(temporary_section_record(i - 1), previous) ||
            !decode_section(temporary_section_record(i), current) ||
            !section_precedes(section_sort_key(previous),
                              section_sort_key(current))) {
            return false;
        }
    }
    return true;
}

std::shared_ptr<const LargeByteBuffer>
ReportFallbackArtifactBuilder::finish() {
    if (!output_ || section_reserved_ || section_count_ == 0 ||
        !sort_sections()) {
        return {};
    }

    const size_t session_bytes = session_count_ *
        ReportFallbackArtifactCodec::SessionBytes;
    const size_t section_bytes = section_count_ *
        ReportFallbackArtifactCodec::SectionBytes;
    const size_t metadata_bytes =
        ReportFallbackArtifactCodec::HeaderBytes + session_bytes +
        section_bytes;
    const size_t total_bytes = metadata_bytes + payload_bytes_;
    const size_t payload_shift =
        ReportFallbackArtifactCodec::MaxMetadataBytes - metadata_bytes;

    uint8_t *header = output_->data();
    uint8_t *section_table = header +
        ReportFallbackArtifactCodec::HeaderBytes + session_bytes;
    memmove(section_table,
            temporary_section_record(0),
            section_bytes);
    if (!external_payload_) {
        memmove(header + metadata_bytes,
                header + ReportFallbackArtifactCodec::MaxMetadataBytes,
                payload_bytes_);
    }

    for (size_t i = 0; i < section_count_; ++i) {
        uint8_t *record = section_table +
            i * ReportFallbackArtifactCodec::SectionBytes;
        const uint64_t old_offset = get_le64(record + 32);
        if (old_offset < payload_shift) return {};
        put_le64(record + 32, old_offset - payload_shift);
    }

    memcpy(header, canonical_clock_ ? FILE_MAGIC_V7 : FILE_MAGIC_V8,
           sizeof(FILE_MAGIC_V6));
    put_le16(header + 8, canonical_clock_
        ? ReportFallbackArtifactCodec::CanonicalClockVersion
        : ReportFallbackArtifactCodec::Version);
    put_le16(header + 10, ReportFallbackArtifactCodec::HeaderBytes);
    put_le16(header + 12, ReportFallbackArtifactCodec::SessionBytes);
    put_le16(header + 14, ReportFallbackArtifactCodec::SectionBytes);
    put_le32(header + 16,
             static_cast<uint32_t>(sleep_day_.epoch_days()));
    put_le32(header + 20, static_cast<uint32_t>(session_count_));
    put_le32(header + 24, static_cast<uint32_t>(section_count_));
    put_le32(header + TIMEZONE_OFFSET,
             encode_timezone_offset(timezone_offset_valid_,
                                    timezone_offset_minutes_));
    put_le64(header + 32, static_cast<uint64_t>(day_start_ms_));
    put_le64(header + 40, static_cast<uint64_t>(day_end_ms_));
    put_le64(header + 48, payload_bytes_);
    put_le64(header + IDENTITY_OFFSET, identity_);
    put_le32(header + METADATA_CRC_OFFSET, 0);
    put_le32(header + HEADER_CRC_OFFSET, 0);
    if (!output_->truncate(external_payload_ ? metadata_bytes : total_bytes)) return {};

    std::unique_ptr<LargeByteBuffer> output = std::move(output_);
    sleep_day_ = {};
    day_start_ms_ = 0;
    day_end_ms_ = 0;
    timezone_offset_minutes_ = 0;
    timezone_offset_valid_ = false;
    session_count_ = 0;
    section_count_ = 0;
    payload_bytes_ = 0;
    return LargeByteBuffer::freeze(std::move(output));
}

bool report_fallback_artifact_path(SleepDayId sleep_day,
                                   char *out,
                                   size_t out_size) {
    if (!sleep_day.valid() || !out || out_size == 0) return false;

    char day[9] = {};
    if (!sleep_day.format_yyyymmdd(day, sizeof(day))) return false;
    const int written = snprintf(out,
                                 out_size,
                                 "%s/%s.bin",
                                 REPORT_FALLBACK_ARTIFACT_ROOT,
                                 day);
    return written > 0 && static_cast<size_t>(written) < out_size &&
           storage_user_path_valid(out);
}

}  // namespace aircannect
