#include "report_fallback_acquisition_service.h"

#include <algorithm>
#include <limits>
#include <new>
#include <stdio.h>
#include <string.h>

#include "report_planner.h"
#include "report_sources.h"
#include "report_records_internal.h"

#ifdef ARDUINO
#include "debug_log.h"
#endif

namespace aircannect {
namespace {

constexpr size_t MAX_EVENT_BYTES = 64 * 1024;
constexpr size_t PAYLOAD_WRITE_BYTES = 64 * 1024;
constexpr const char *PAYLOAD_PATH = "/aircannect/report/tmp/fallback.payload";
constexpr const char *STAGED_PATH = "/aircannect/report/tmp/fallback.staged";

bool ranges_overlap(const NightCatalogTimeRange &lhs,
                    const NightCatalogTimeRange &rhs) {
    return lhs.start_ms < rhs.end_ms && rhs.start_ms < lhs.end_ms;
}

uint32_t sample_index_at_or_after(int64_t chunk_start_ms,
                                  uint32_t interval_ms,
                                  int64_t timestamp_ms,
                                  uint32_t sample_count) {
    if (timestamp_ms <= chunk_start_ms) return 0;

    const uint64_t delta = static_cast<uint64_t>(
        timestamp_ms - chunk_start_ms);
    const uint64_t index =
        (delta + static_cast<uint64_t>(interval_ms) - 1u) / interval_ms;
    return index >= sample_count
        ? sample_count
        : static_cast<uint32_t>(index);
}

ReportFallbackSectionInput section_input(
    const NightCatalogFallbackSection &section) {
    ReportFallbackSectionInput input;
    input.kind = section.kind;
    input.source = section.source;
    input.signal = section.signal;
    input.event_mask = section.event_mask;
    input.payload_schema = section.payload_schema;
    input.record_count = section.record_count;
    input.sample_interval_ms = section.sample_interval_ms;
    input.coverage = section.coverage;
    input.payload_size = section.data_size;
    return input;
}

const ReportSignalDef *signal_from_chunk(const ReportParsedChunk &chunk) {
    if (!chunk.name || !chunk.name[0]) return nullptr;

    size_t signal_count = 0;
    const ReportSignalDef *signals = report_signal_defs(signal_count);
    for (size_t i = 0; i < signal_count; ++i) {
        if (signals[i].fallback_source == chunk.source &&
            strcmp(signals[i].store_name, chunk.name) == 0) {
            return &signals[i];
        }
    }
    return nullptr;
}

StorageReadLane preserve_lane(StorageReadLane requested) {
    return requested == StorageReadLane::Foreground
        ? StorageReadLane::Foreground
        : StorageReadLane::Report;
}

void log_spool_fetch(SleepDayId sleep_day,
                     ReportSourceId source_id,
                     bool started,
                     const char *error = nullptr) {
#ifdef ARDUINO
    char day[9] = {};
    const ReportSourceDef *source = report_source_def(source_id);
    const char *source_name =
        source && source->spool_type ? source->spool_type : "unknown";
    if (!sleep_day.format_yyyymmdd(day, sizeof(day))) {
        snprintf(day, sizeof(day), "unknown");
    }

    if (started) {
        Log::logf(CAT_REPORT, LOG_INFO,
                  "fallback spool started night=%s source=%s\n",
                  day, source_name);
        return;
    }

    Log::logf(CAT_REPORT, LOG_WARN,
              "fallback spool failed night=%s source=%s error=%s\n",
              day, source_name, error ? error : "fetch_failed");
#else
    (void)sleep_day;
    (void)source_id;
    (void)started;
    (void)error;
#endif
}

}  // namespace

ReportFallbackAcquisitionService::~ReportFallbackAcquisitionService() {
    abandon_operations();
}

void ReportFallbackAcquisitionService::begin(
    StorageReadPort &read_port,
    StorageAtomicWritePort &write_port,
    ReportSpoolPort &spool_port,
    StorageRangeWritePort &range_port) {
    reset();
    read_port_ = &read_port;
    write_port_ = &write_port;
    spool_port_ = &spool_port;
    range_port_ = &range_port;
}

OperationAdmission ReportFallbackAcquisitionService::start(
    std::shared_ptr<const ReportReadPlan> plan,
    uint32_t generation,
    StorageReadLane read_lane,
    StorageAtomicWriteLane write_lane,
    const ReportSpoolAvailability &availability) {
    if (status_.active()) return OperationAdmission::Busy;

    reset();
    if (!read_port_ || !write_port_ || !spool_port_ || !range_port_ || !plan ||
        generation == 0) {
        fail("fallback_acquisition_invalid");
        return OperationAdmission::Rejected;
    }

    plan_ = std::move(plan);
    availability_ = availability;
    generation_ = generation;
    read_lane_ = read_lane;
    write_lane_ = write_lane;
    status_.sleep_day = plan_->key().sleep_day;
    return prepare() ? OperationAdmission::Accepted : OperationAdmission::Rejected;
}

bool ReportFallbackAcquisitionService::poll() {
    if (status_.active() &&
        status_.state != ReportFallbackAcquisitionState::Cancelling &&
        !payload_writes_.empty()) {
        const auto before = status_.state;
        const bool progressed = poll_payload_writes();
        return progressed || status_.state != before;
    }

    switch (status_.state) {
        case ReportFallbackAcquisitionState::CheckingDestination:
            return poll_destination();
        case ReportFallbackAcquisitionState::Preserving:
            return poll_preservation();
        case ReportFallbackAcquisitionState::Fetching:
            return poll_fetch();
        case ReportFallbackAcquisitionState::Publishing:
            return poll_publication();
        case ReportFallbackAcquisitionState::Cancelling:
            return poll_cancellation();
        case ReportFallbackAcquisitionState::Idle:
        case ReportFallbackAcquisitionState::Ready:
        case ReportFallbackAcquisitionState::Failed:
        case ReportFallbackAcquisitionState::Cancelled:
            return false;
    }
    return false;
}

void ReportFallbackAcquisitionService::cancel() {
    if (!status_.active()) return;
    begin_terminal(ReportFallbackAcquisitionState::Cancelled, nullptr);
}

void ReportFallbackAcquisitionService::reset() {
    if (status_.active()) {
        cancel();
        return;
    }

    builder_.reset();
    event_records_.clear();
    clear_pending_series();
    series_coverage_index_.reset();
    event_index_.reset();
    event_session_counts_.reset();
    plan_.reset();
    replacement_.reset();
    replacement_view_ = {};
    clear_staging();
    std::fill(std::begin(targets_), std::end(targets_), SourceTarget{});
    memset(missing_signal_masks_, 0, sizeof(missing_signal_masks_));
    memset(rebuild_events_, 0, sizeof(rebuild_events_));
    target_count_ = 0;
    target_index_ = 0;
    preserved_event_count_ = 0;
    series_coverage_count_ = 0;
    series_coverage_capacity_ = 0;
    event_index_count_ = 0;
    event_index_capacity_ = 0;
    series_coverage_index_ready_ = false;
    session_count_ = 0;
    preserve_file_index_ = 0;
    preserve_section_index_ = 0;
    preserve_file_ = nullptr;
    preserve_section_ = nullptr;
    preserve_offset_ = 0;
    preserve_prepared_ = {};
    read_ticket_ = {};
    spool_ticket_ = {};
    write_ticket_ = {};
    source_stop_requested_ = false;
    source_past_target_ = false;
    round_chunk_seen_ = false;
    generation_ = 0;
    read_lane_ = StorageReadLane::Report;
    write_lane_ = StorageAtomicWriteLane::Maintenance;
    terminal_state_ = ReportFallbackAcquisitionState::Idle;
    status_ = {};
}

void ReportFallbackAcquisitionService::publish_spool_availability(
    const ReportSpoolAvailability &availability) {
    availability_ = availability;
}

bool ReportFallbackAcquisitionService::prepare() {
    if (!plan_->key().valid() ||
        !plan_->fallback_acquisition_allowed() ||
        (plan_->acquirable_signal_mask() == 0 &&
         plan_->missing_event_mask() == 0)) {
        fail("fallback_acquisition_not_required");
        return false;
    }
    if (!build_targets()) return false;

    const NightCatalogRecord &night = plan_->night();
    if (night.unresolved_history ||
        (night.source_flags & NIGHT_CATALOG_SOURCE_TIME_CONFLICT)) {
        fail("fallback_path_time_conflict");
        return false;
    }
    status_.sources_total = static_cast<uint32_t>(target_count_);
    if (std::all_of(targets_, targets_ + target_count_, [this](const SourceTarget &target) {
            return availability_.excludes(target.source, target.until_ms);
        })) {
        finish(ReportFallbackAcquisitionState::Ready);
        return true;
    }

    size_t fallback_count = 0;
    const auto *fallbacks = plan_->catalog().fallback_files(night, fallback_count);
    uint64_t previous_identity = 0;
    for (size_t i = 0; i < fallback_count; ++i) {
        previous_identity = std::max(previous_identity, fallbacks[i].identity);
    }
    const uint64_t next_identity = previous_identity == UINT64_MAX
        ? 1 : previous_identity + 1;

    const NightCatalogTimeRange *sessions =
        plan_->catalog().sessions(night, session_count_);
    if (!sessions || session_count_ == 0 ||
        session_count_ > ReportFallbackArtifactCodec::MaxSessions) {
        fail("fallback_builder_start_failed");
        return false;
    }

    if (!prepare_indexes()) return false;
    if (!builder_.begin(night.sleep_day,
                        next_identity,
                        night.day_start_ms,
                        night.day_end_ms,
                        sessions,
                        session_count_,
                        night.timezone_offset_valid,
                        night.timezone_offset_minutes,
                        false, true)) {
        fail("fallback_builder_start_failed");
        return false;
    }

    event_records_.set_max_size(MAX_EVENT_BYTES);
    status_.state = ReportFallbackAcquisitionState::CheckingDestination;
    return true;
}

bool ReportFallbackAcquisitionService::poll_destination() {
    if (!read_ticket_.valid() && !preserve_prepared_.valid()) {
        char path[AC_STORAGE_PATH_MAX] = {};
        report_fallback_artifact_path(status_.sleep_day, path, sizeof(path));
        StorageReadCommand command;
        command.path = path;
        command.length = ReportFallbackArtifactCodec::HeaderBytes;
        command.generation = generation_;
        command.lane = read_lane_;
        const auto submitted = read_port_->request_read(command);
        if (submitted.admission == OperationAdmission::Busy) return false;
        if (!submitted.accepted()) {
            fail("fallback_destination_read_rejected");
            return true;
        }
        read_ticket_ = submitted.ticket;
        return true;
    }

    if (read_ticket_.valid()) {
        StorageReadCompletion completion;
        if (!read_port_->take_completion(read_ticket_, completion)) return false;
        read_ticket_ = {};
        if (completion.outcome.disposition != OperationDisposition::Succeeded) {
            if (completion.prepared.valid()) read_port_->release_prepared(completion.prepared);
            if (strcmp(completion.error, "read_not_found") == 0) {
                status_.state = ReportFallbackAcquisitionState::Preserving;
            } else {
                fail(completion.error[0] ? completion.error : "fallback_destination_read_failed");
            }
            return true;
        }
        preserve_prepared_ = completion.prepared;
    }

    const auto view = read_port_->view_prepared(preserve_prepared_);
    if (view.state == PreparedByteReadState::Retry) return false;
    ReportFallbackArtifactInfo info;
    const bool accepted = view.valid() &&
        ReportFallbackArtifactCodec::inspect_header(view.data, view.length, info);
    read_port_->release_prepared(preserve_prepared_);
    preserve_prepared_ = {};

    bool known = false;
    size_t count = 0;
    const auto *files = plan_->catalog().fallback_files(plan_->night(), count);
    for (size_t i = 0; accepted && i < count; ++i) {
        if (files[i].identity == info.content_identity) known = true;
    }
    if (!accepted || info.legacy_day_conflict || info.canonical_clock ||
        info.sleep_day != status_.sleep_day || !known) {
        fail("fallback_path_time_conflict");
        return true;
    }

    status_.state = ReportFallbackAcquisitionState::Preserving;
    return true;
}

bool ReportFallbackAcquisitionService::prepare_indexes() {
    const NightCatalogRecord &night = plan_->night();
    size_t fallback_count = 0;
    const NightCatalogFallbackFile *files =
        plan_->catalog().fallback_files(night, fallback_count);

    size_t series_capacity = ReportFallbackArtifactCodec::MaxSections;
    bool event_index_needed =
        source_target(ReportSourceId::RespiratoryEvents) != nullptr;
    for (size_t file_index = 0; file_index < fallback_count; ++file_index) {
        size_t section_count = 0;
        const NightCatalogFallbackSection *sections =
            plan_->catalog().fallback_sections(files[file_index],
                                               section_count);
        if (section_count > SIZE_MAX - series_capacity) {
            fail("fallback_coverage_index_too_large");
            return false;
        }
        series_capacity += section_count;
        for (size_t section_index = 0;
             section_index < section_count;
             ++section_index) {
            event_index_needed |=
                sections[section_index].kind ==
                    ReportFallbackSectionKind::Events;
        }
    }

    series_coverage_index_.reset(
        new (std::nothrow) LargeScratchArray<SeriesCoverage>());
    if (!series_coverage_index_ ||
        !series_coverage_index_->allocate(series_capacity)) {
        fail("fallback_coverage_index_alloc_failed");
        return false;
    }
    series_coverage_capacity_ = series_capacity;

    if (!event_index_needed) return true;

    const size_t event_record_bytes = report_event_record_wire_size();
    event_index_capacity_ = MAX_EVENT_BYTES / event_record_bytes;
    event_index_.reset(
        new (std::nothrow) LargeScratchArray<EventIndexEntry>());
    event_session_counts_.reset(
        new (std::nothrow) LargeScratchArray<uint32_t>());
    if (!event_index_ || !event_session_counts_ ||
        !event_index_->allocate(event_index_capacity_) ||
        !event_session_counts_->allocate(session_count_)) {
        fail("fallback_event_index_alloc_failed");
        return false;
    }
    return true;
}

bool ReportFallbackAcquisitionService::build_targets() {
    const NightCatalogRecord &night = plan_->night();
    size_t catalog_session_count = 0;
    const NightCatalogTimeRange *catalog_sessions =
        plan_->catalog().sessions(night, catalog_session_count);
    if (!catalog_sessions || catalog_session_count == 0 ||
        catalog_session_count > ReportFallbackArtifactCodec::MaxSessions) {
        fail("fallback_sessions_invalid");
        return false;
    }

    auto add_target = [this](ReportSourceId source,
                             int64_t from_ms,
                             int64_t until_ms) {
        if (source == ReportSourceId::Summary || from_ms <= 0 ||
            until_ms <= from_ms) {
            return false;
        }

        for (size_t i = 0; i < target_count_; ++i) {
            if (targets_[i].source != source) continue;
            targets_[i].from_ms = std::min(targets_[i].from_ms, from_ms);
            targets_[i].until_ms = std::max(targets_[i].until_ms, until_ms);
            return true;
        }
        if (target_count_ >= MaxSourceTargets) return false;

        targets_[target_count_++] = {source, from_ms, until_ms};
        return true;
    };

    for (size_t i = 0; i < plan_->session_count(); ++i) {
        const ReportReadSession *session = plan_->session(i);
        if (!session || session->catalog_session_index >=
                            catalog_session_count) {
            fail("fallback_plan_session_invalid");
            return false;
        }

        const size_t catalog_index = session->catalog_session_index;
        missing_signal_masks_[catalog_index] |=
            session->missing_signal_mask;
        const uint32_t acquirable = session->missing_signal_mask &
            ~session->unavailable_signal_mask;

        size_t signal_count = 0;
        const ReportSignalDef *signals = report_signal_defs(signal_count);
        for (size_t signal_index = 0;
             signal_index < signal_count;
             ++signal_index) {
            const ReportSignalDef &signal = signals[signal_index];
            if ((acquirable & report_signal_bit(signal.id)) == 0) continue;
            if (!add_target(signal.fallback_source,
                            catalog_sessions[catalog_index].start_ms,
                            catalog_sessions[catalog_index].end_ms)) {
                fail("fallback_source_targets_full");
                return false;
            }
        }

        if (session->missing_event_mask != 0 &&
            !add_target(ReportSourceId::RespiratoryEvents,
                        catalog_sessions[catalog_index].start_ms,
                        catalog_sessions[catalog_index].end_ms)) {
            fail("fallback_event_target_failed");
            return false;
        }
    }

    if (target_count_ == 0) {
        fail("fallback_source_targets_empty");
        return false;
    }

    std::sort(targets_,
              targets_ + target_count_,
              [](const SourceTarget &lhs, const SourceTarget &rhs) {
                  return static_cast<uint8_t>(lhs.source) <
                      static_cast<uint8_t>(rhs.source);
              });

    const SourceTarget *events =
        source_target(ReportSourceId::RespiratoryEvents);
    if (events) {
        for (size_t i = 0; i < catalog_session_count; ++i) {
            rebuild_events_[i] =
                catalog_sessions[i].end_ms > events->from_ms;
        }
    }
    return true;
}

bool ReportFallbackAcquisitionService::poll_preservation() {
    if (read_ticket_.valid() || preserve_prepared_.valid()) {
        return finish_preserved_read();
    }

    if (preserve_section_) {
        StorageReadCommand command;
        command.path = plan_->catalog().path(*preserve_file_);
        command.offset = preserve_section_->data_offset + preserve_offset_;
        command.length = std::min<size_t>(
            PAYLOAD_WRITE_BYTES, preserve_section_->data_size - preserve_offset_);
        command.lane = preserve_lane(read_lane_);
        command.generation = generation_;
        command.retain_handle = true;
        const OperationSubmission submitted =
            read_port_->request_read(command);
        if (submitted.admission == OperationAdmission::Busy) return false;
        if (!submitted.accepted()) {
            fail("fallback_preserved_read_rejected");
            return true;
        }

        read_ticket_ = submitted.ticket;
        return true;
    }

    return select_preserved_section();
}

bool ReportFallbackAcquisitionService::select_preserved_section() {
    const bool copying = status_.state == ReportFallbackAcquisitionState::Publishing;
    const NightCatalogRecord &night = plan_->night();
    size_t file_count = 0;
    const NightCatalogFallbackFile *files =
        plan_->catalog().fallback_files(night, file_count);
    if (file_count > 0 && !files) {
        fail("fallback_catalog_files_invalid");
        return true;
    }

    while (preserve_file_index_ < file_count) {
        const NightCatalogFallbackFile &file =
            files[preserve_file_index_];
        size_t section_count = 0;
        const NightCatalogFallbackSection *sections =
            plan_->catalog().fallback_sections(file, section_count);
        if (section_count > 0 && !sections) {
            fail("fallback_catalog_sections_invalid");
            return true;
        }

        if (preserve_section_index_ >= section_count) {
            preserve_file_index_++;
            preserve_section_index_ = 0;
            continue;
        }

        const NightCatalogFallbackSection &section =
            sections[preserve_section_index_++];
        if (!copying && section.kind == ReportFallbackSectionKind::Series &&
            !append_preserved_series_coverage(section.source,
                                              section.signal,
                                              section.coverage)) {
            fail("fallback_coverage_index_full");
            return true;
        }
        if (!should_preserve(section)) continue;

        if (!copying) {
            if (!builder_.append_section_metadata(section_input(section))) {
                fail("fallback_preserved_section_rejected");
                return true;
            }
            preserved_bytes_ += section.data_size;
            ++status_.sections_preserved;
            // Only event deduplication needs the old payload before we fetch.
            if (!report_fallback_has_events(section.kind)) continue;
        }
        if (!section.data_size) continue;

        preserve_file_ = &file;
        preserve_section_ = &section;
        preserve_offset_ = 0;
        return true;
    }

    if (copying) {
        fail("fallback_preserved_payload_missing");
        return true;
    }

    if (!finalize_series_coverage_index()) {
        fail("fallback_coverage_index_finalize_failed");
        return true;
    }

    read_port_->release_handle();
    payload_size_ = preserved_bytes_;
    preserve_file_index_ = preserve_section_index_ = 0;
    preserved_event_count_ = event_records_.size() /
        report_event_record_wire_size();
    status_.state = ReportFallbackAcquisitionState::Fetching;
    return true;
}

bool ReportFallbackAcquisitionService::finish_preserved_read() {
    if (!preserve_prepared_.valid()) {
        StorageReadCompletion completion;
        if (!read_port_->take_completion(read_ticket_, completion)) {
            return false;
        }

        read_ticket_ = {};
        const bool succeeded =
            completion.outcome.disposition ==
                OperationDisposition::Succeeded &&
            completion.prepared.valid() && preserve_section_ &&
            completion.prepared.length == std::min<size_t>(
                PAYLOAD_WRITE_BYTES, preserve_section_->data_size - preserve_offset_);
        if (!succeeded) {
            if (completion.prepared.valid()) {
                read_port_->release_prepared(completion.prepared);
            }
            fail(completion.error[0]
                     ? completion.error
                     : "fallback_preserved_read_failed");
            return true;
        }

        preserve_prepared_ = completion.prepared;
    }

    const auto read = read_port_->view_prepared(preserve_prepared_);
    if (read.state == PreparedByteReadState::Retry) return false;

    const size_t wanted = std::min<size_t>(
        PAYLOAD_WRITE_BYTES, preserve_section_->data_size - preserve_offset_);
    auto bytes = read.valid() && read.length == wanted
        ? LargeByteBuffer::allocate(wanted) : nullptr;
    if (bytes) memcpy(bytes->data(), read.data, wanted);

    read_port_->release_prepared(preserve_prepared_);
    preserve_prepared_ = {};
    const bool payload_valid = bytes != nullptr;
    const bool adjusted = payload_valid &&
        (!report_fallback_has_events(preserve_section_->kind) ||
         preserve_file_->time_adjust_ms == 0 ||
         report_adjust_event_payload(
             bytes->data(),
             wanted,
             wanted / report_event_record_wire_size(),
             preserve_file_->time_adjust_ms));
    if (!adjusted) {
        fail("fallback_preserved_read_failed");
        return true;
    }

    if (status_.state == ReportFallbackAcquisitionState::Publishing) {
        publication_chunk_ = std::move(bytes);
    } else {
        const size_t record_bytes = report_event_record_wire_size();
        const size_t record_count = wanted / record_bytes;
        for (size_t i = 0; i < record_count; ++i) {
            ReportEventRecord event;
            if (!report_read_event_record(bytes->data(),
                                          wanted,
                                          i,
                                          event) ||
                report_event_source_mask(event) == 0 ||
                event_index_count_ >= event_index_capacity_ ||
                !report_append_event_record(event_records_, event) ||
                !append_indexed_event(
                    event,
                    event_session_for(event),
                    event_records_.size() / record_bytes - 1,
                    event_index_lower_bound(event))) {
                fail("fallback_preserved_event_invalid");
                return true;
            }
        }
    }

    preserve_offset_ += wanted;
    if (preserve_offset_ < preserve_section_->data_size) return true;

    preserve_file_ = nullptr;
    preserve_section_ = nullptr;
    preserve_offset_ = 0;
    return true;
}

bool ReportFallbackAcquisitionService::should_preserve(
    const NightCatalogFallbackSection &section) const {
    if (section.kind == ReportFallbackSectionKind::Series ||
        report_fallback_has_events(section.kind)) {
        return true;
    }

    size_t count = 0;
    const NightCatalogTimeRange *sessions =
        plan_->catalog().sessions(plan_->night(), count);
    if (!sessions) return false;

    for (size_t i = 0; i < count; ++i) {
        if (!ranges_overlap(section.coverage, sessions[i])) continue;

        if (section.kind == ReportFallbackSectionKind::Unavailable &&
            signal_targeted(i, section.signal, section.source)) {
            return false;
        }
    }
    return true;
}

bool ReportFallbackAcquisitionService::poll_fetch() {
    if (series_round_active_) return consume_series_record();
    if (target_index_ >= target_count_) {
        if (payload_size_ > preserved_bytes_) status_.state = ReportFallbackAcquisitionState::Publishing;
        else begin_terminal(ReportFallbackAcquisitionState::Ready, nullptr);
        return true;
    }
    if (source_stop_requested_) {
        (void)spool_port_->cancel(spool_ticket_);
        return finish_current_fetch();
    }
    if (!spool_ticket_.valid() && complete_source_before_retention()) {
        return true;
    }
    if (!spool_ticket_.valid() && !submit_current_fetch()) return false;
    if (status_.state != ReportFallbackAcquisitionState::Fetching) {
        return true;
    }
    if (consume_fetch_round()) return true;
    return finish_current_fetch();
}

bool ReportFallbackAcquisitionService::complete_source_before_retention() {
    if (target_index_ >= target_count_) return false;

    const SourceTarget &target = targets_[target_index_];
    if (!availability_.excludes(target.source, target.until_ms)) return false;

    status_.source = target.source;
    source_past_target_ = true;
    return complete_current_source();
}

bool ReportFallbackAcquisitionService::submit_current_fetch() {
    const SourceTarget &target = targets_[target_index_];
    ReportSpoolFetchCommand command;
    command.source = target.source;
    command.from_ms = target.from_ms;
    command.generation = generation_;
    const OperationSubmission submitted =
        spool_port_->request_fetch(command);
    if (submitted.admission == OperationAdmission::Busy) return false;
    if (!submitted.accepted()) {
        fail("fallback_spool_request_rejected");
        return true;
    }

    spool_ticket_ = submitted.ticket;
    status_.source = target.source;
    log_spool_fetch(status_.sleep_day, target.source, true);
    return true;
}

bool ReportFallbackAcquisitionService::consume_fetch_round() {
    if (!spool_port_->take_round(spool_ticket_, fetch_round_)) return false;

    if (targets_[target_index_].source != ReportSourceId::RespiratoryEvents) {
        char error[AC_STORAGE_ERROR_MAX] = {};
        round_chunk_seen_ = false;
        if (!series_reader_.begin(fetch_round_.result,
                                  targets_[target_index_].source,
                                  error, sizeof(error))) {
            fetch_round_.clear();
            if (strcmp(error, "spool_empty") != 0) fail(error);
            return true;
        }
        series_round_active_ = true;
        return true;
    }

    const bool parsed = parse_round(fetch_round_.result);
    fetch_round_.clear();
    if (parsed && status_.state == ReportFallbackAcquisitionState::Fetching &&
        (source_past_target_ || current_sampled_target_complete())) {
        source_stop_requested_ = true;
        (void)spool_port_->cancel(spool_ticket_);
    }
    return parsed || status_.state != ReportFallbackAcquisitionState::Fetching;
}

bool ReportFallbackAcquisitionService::consume_series_record() {
    ReportParsedChunk chunk;
    ReportSpoolBuffer payload;
    char error[AC_STORAGE_ERROR_MAX] = {};
    const auto next = series_reader_.next(chunk, payload, error, sizeof(error));
    if (next == ReportSeriesReadResult::Failed) {
        fail(error);
        return true;
    }
    if (next == ReportSeriesReadResult::Chunk) {
        (void)accept_parsed_chunk(this, chunk);
        return true;
    }

    series_reader_.reset();
    fetch_round_.clear();
    series_round_active_ = false;
    if (source_past_target_ || current_sampled_target_complete()) {
        source_stop_requested_ = true;
        (void)spool_port_->cancel(spool_ticket_);
    }
    return true;
}

bool ReportFallbackAcquisitionService::finish_current_fetch() {
    ReportSpoolFetchCompletion completion;
    if (!spool_port_->take_completion(spool_ticket_, completion)) {
        return false;
    }

    spool_ticket_ = {};
    const bool target_resolved_before_completion = source_stop_requested_ &&
        (source_past_target_ || current_sampled_target_complete());
    source_stop_requested_ = false;
    if (!target_resolved_before_completion &&
        (completion.outcome.disposition != OperationDisposition::Succeeded ||
         completion.result.truncated)) {
        const char *error = completion.error[0]
            ? completion.error
            : "fallback_spool_fetch_failed";
        log_spool_fetch(status_.sleep_day, status_.source, false, error);
        fail(error);
        completion.clear();
        return true;
    }

    completion.clear();
    return complete_current_source();
}

bool ReportFallbackAcquisitionService::current_sampled_target_complete() const {
    if (target_index_ >= target_count_) return false;

    const ReportSourceId source_id = targets_[target_index_].source;
    const ReportSourceDef *source = report_source_def(source_id);
    if (!source || !report_source_is_sampled(*source)) return false;

    size_t signal_count = 0;
    const ReportSignalDef *signals = report_signal_defs(signal_count);
    if (!signals) return false;

    bool targeted = false;
    for (size_t session_index = 0;
         session_index < session_count_;
         ++session_index) {
        for (size_t signal_index = 0;
             signal_index < signal_count;
             ++signal_index) {
            const ReportSignalDef &signal = signals[signal_index];
            if (!signal_targeted(session_index, signal.id, source_id)) {
                continue;
            }

            targeted = true;
            if (!series_session_complete(session_index,
                                         source_id,
                                         signal.id)) {
                return false;
            }
        }
    }
    return targeted;
}

bool ReportFallbackAcquisitionService::complete_current_source() {
    if (target_index_ >= target_count_) return false;

    const ReportSourceId source_id = targets_[target_index_].source;
    const ReportSourceDef *source = report_source_def(source_id);
    if (!source) {
        fail("fallback_source_invalid");
        return true;
    }

    if (report_source_is_sampled(*source) && !flush_pending_series()) {
        return true;
    }

    const bool finalized = source_id == ReportSourceId::RespiratoryEvents
        ? append_event_sections()
        : report_source_is_sampled(*source) && append_unavailable_sections();
    if (!finalized) return true;

    status_.sources_completed++;
    target_index_++;
    source_past_target_ = false;
    round_chunk_seen_ = false;
    status_.source = ReportSourceId::Summary;
    return true;
}

bool ReportFallbackAcquisitionService::parse_round(
    ReportSpoolResult &result) {
    char error[AC_STORAGE_ERROR_MAX] = {};
    round_chunk_seen_ = false;
    const ReportSourceId source = targets_[target_index_].source;
    const bool parsed = report_parse_event_spool(result,
                                                 source,
                                                 accept_parsed_chunk,
                                                 this,
                                                 error,
                                                 sizeof(error));
    if (parsed) return true;
    if (strcmp(error, "spool_empty") == 0) return true;
    if (status_.state == ReportFallbackAcquisitionState::Fetching) {
        fail(error[0] ? error : "fallback_spool_parse_failed");
    }
    return false;
}

bool ReportFallbackAcquisitionService::accept_parsed_chunk(
    void *context,
    const ReportParsedChunk &chunk) {
    ReportFallbackAcquisitionService *service =
        static_cast<ReportFallbackAcquisitionService *>(context);
    if (!service) return false;

    if (!service->round_chunk_seen_) {
        service->round_chunk_seen_ = true;
        if (service->target_index_ < service->target_count_ &&
            chunk.start_ms >=
                service->targets_[service->target_index_].until_ms) {
            service->source_past_target_ = true;
        }
    }
    if (service->source_past_target_) return true;

    return chunk.kind == ReportParsedChunkKind::Events
        ? service->accept_event_chunk(chunk)
        : service->accept_series_chunk(chunk);
}

bool ReportFallbackAcquisitionService::accept_series_chunk(
    const ReportParsedChunk &chunk) {
    if (target_index_ >= target_count_ ||
        chunk.source != targets_[target_index_].source ||
        chunk.kind != ReportParsedChunkKind::Series ||
        chunk.payload_schema != REPORT_SERIES_CHUNK_PAYLOAD_SCHEMA_V2 ||
        !chunk.payload || chunk.payload_len == 0 ||
        chunk.end_ms <= chunk.start_ms) {
        fail("fallback_series_chunk_invalid");
        return false;
    }

    const ReportSignalDef *signal = signal_from_chunk(chunk);
    if (!signal) return true;

    ReportSeriesV2UniformView view;
    if (!report_series_payload_v2_uniform_view(chunk.payload,
                                               chunk.payload_len,
                                               chunk.record_count,
                                               view)) {
        fail("fallback_series_payload_invalid");
        return false;
    }

    size_t count = 0;
    const NightCatalogTimeRange *sessions =
        plan_->catalog().sessions(plan_->night(), count);
    if (!sessions || count != session_count_) {
        fail("fallback_series_sessions_invalid");
        return false;
    }

    for (size_t session_index = 0;
         session_index < session_count_;
         ++session_index) {
        if (!signal_targeted(session_index,
                             signal->id,
                             chunk.source)) {
            continue;
        }

        const NightCatalogTimeRange overlap = night_catalog_intersection(
            sessions[session_index], {chunk.start_ms, chunk.end_ms});
        if (!overlap.valid()) continue;

        uint32_t cursor = sample_index_at_or_after(
            chunk.start_ms,
            view.interval_ms,
            overlap.start_ms,
            view.sample_count);
        const uint32_t end = sample_index_at_or_after(
            chunk.start_ms,
            view.interval_ms,
            overlap.end_ms,
            view.sample_count);
        while (cursor < end) {
            const int64_t timestamp_ms =
                chunk.start_ms +
                static_cast<int64_t>(cursor) * view.interval_ms;
            bool covered = false;
            int64_t covered_end_ms = timestamp_ms;
            int64_t next_start_ms = INT64_MAX;
            series_coverage_after(chunk.source,
                                  signal->id,
                                  timestamp_ms,
                                  covered,
                                  covered_end_ms,
                                  next_start_ms);
            if (covered) {
                const uint32_t next = sample_index_at_or_after(
                    chunk.start_ms,
                    view.interval_ms,
                    covered_end_ms,
                    view.sample_count);
                cursor = std::max(cursor + 1, next);
                continue;
            }

            uint32_t run_end = end;
            if (next_start_ms != INT64_MAX) {
                run_end = std::min(
                    run_end,
                    sample_index_at_or_after(chunk.start_ms,
                                             view.interval_ms,
                                             next_start_ms,
                                             view.sample_count));
            }
            if (run_end <= cursor) run_end = cursor + 1;

            if (!append_series_run(chunk,
                                   view,
                                   session_index,
                                   cursor,
                                   run_end - cursor)) {
                return false;
            }
            cursor = run_end;
        }
    }
    return true;
}

bool ReportFallbackAcquisitionService::append_series_run(
    const ReportParsedChunk &chunk,
    const ReportSeriesV2UniformView &view,
    size_t session_index,
    uint32_t first_sample,
    uint32_t sample_count) {
    const ReportSignalDef *signal = signal_from_chunk(chunk);
    size_t session_count = 0;
    const NightCatalogTimeRange *sessions =
        plan_->catalog().sessions(plan_->night(), session_count);
    if (!signal || !sessions || session_index >= session_count ||
        sample_count == 0 ||
        static_cast<int64_t>(sample_count) >
            INT64_MAX / view.interval_ms) {
        fail("fallback_series_slice_invalid");
        return false;
    }

    const int64_t start_ms =
        chunk.start_ms +
        static_cast<int64_t>(first_sample) * view.interval_ms;
    const int64_t end_ms = std::min(
        sessions[session_index].end_ms,
        start_ms + static_cast<int64_t>(sample_count) * view.interval_ms);

    const ReportSourceDef *source = report_source_def(chunk.source);
    if (source &&
        (source->purposes & REPORT_SOURCE_HIGH_RES_SERIES) != 0 &&
        view.missing_bitmap_bytes == 0) {
        return append_high_res_series_run(
            chunk.source,
            signal->id,
            session_index,
            view.interval_ms,
            start_ms,
            end_ms,
            view.values_milli_le + static_cast<size_t>(first_sample) * 4u,
            sample_count);
    }

    if (!flush_pending_series()) return false;

    const size_t payload_size =
        report_series_payload_v2_uniform_slice_size(
            view, first_sample, sample_count);
    if (end_ms <= start_ms || payload_size == 0) {
        fail("fallback_series_slice_invalid");
        return false;
    }

    ReportFallbackSectionInput section;
    section.kind = ReportFallbackSectionKind::Series;
    section.source = chunk.source;
    section.signal = signal->id;
    section.payload_schema = REPORT_SERIES_CHUNK_PAYLOAD_SCHEMA_V2;
    section.record_count = sample_count;
    section.sample_interval_ms = view.interval_ms;
    section.coverage = {start_ms, end_ms};
    section.payload_size = payload_size;

    auto payload = LargeByteBuffer::allocate(payload_size);
    if (!payload || !builder_.append_section_metadata(section) ||
        !report_write_series_payload_v2_uniform_slice(
            view,
            first_sample,
            sample_count,
            payload->data(),
            payload_size) ||
        !queue_payload(payload->data(), payload_size) ||
        !append_series_coverage(chunk.source,
                                signal->id,
                                section.coverage)) {
        fail("fallback_series_append_failed");
        return false;
    }

    status_.sections_added++;
    return true;
}

bool ReportFallbackAcquisitionService::append_high_res_series_run(
    ReportSourceId source,
    ReportSignalId signal,
    size_t session_index,
    uint32_t interval_ms,
    int64_t start_ms,
    int64_t end_ms,
    const uint8_t *values_milli_le,
    uint32_t sample_count) {
    const size_t one_sample_size =
        report_series_v2_uniform_wire_size(1, 0);
    if (!values_milli_le || interval_ms == 0 || sample_count == 0 ||
        end_ms <= start_ms || one_sample_size <= sizeof(int32_t) ||
        one_sample_size > AC_STORAGE_PREPARED_READ_MAX_BYTES) {
        fail("fallback_series_slice_invalid");
        return false;
    }

    const size_t header_size = one_sample_size - sizeof(int32_t);
    const size_t max_values_bytes =
        AC_STORAGE_PREPARED_READ_MAX_BYTES - header_size;
    uint32_t consumed = 0;

    while (consumed < sample_count) {
        const int64_t run_start = start_ms +
            static_cast<int64_t>(consumed) * interval_ms;
        const bool compatible = pending_series_.valid() &&
            pending_series_.source == source &&
            pending_series_.signal == signal &&
            pending_series_.session_index == session_index &&
            pending_series_.interval_ms == interval_ms &&
            pending_series_.end_ms == run_start;
        if (pending_series_.valid() && !compatible &&
            !flush_pending_series()) {
            return false;
        }

        if (!pending_series_.valid()) {
            pending_series_.source = source;
            pending_series_.signal = signal;
            pending_series_.session_index = session_index;
            pending_series_.interval_ms = interval_ms;
            pending_series_.start_ms = run_start;
            pending_series_.end_ms = run_start;
            pending_series_.payload_offset = payload_size_;

            ReportSpoolBuffer header;
            if (!report_records_detail::put_series_v2_header(
                    header, interval_ms, 1, 0) ||
                !queue_payload(header.data(), header.size())) {
                fail("fallback_series_header_alloc_failed");
                return false;
            }
        }

        const size_t available_bytes =
            max_values_bytes - static_cast<size_t>(pending_series_.sample_count) * 4u;
        const uint32_t available_samples = static_cast<uint32_t>(
            available_bytes / sizeof(int32_t));
        if (available_samples == 0) {
            if (!flush_pending_series()) return false;
            continue;
        }

        const uint32_t appended = std::min(
            sample_count - consumed, available_samples);
        const size_t appended_bytes =
            static_cast<size_t>(appended) * sizeof(int32_t);
        if (!queue_payload(
                values_milli_le +
                    static_cast<size_t>(consumed) * sizeof(int32_t),
                appended_bytes)) {
            return false;
        }

        consumed += appended;
        pending_series_.sample_count += appended;
        pending_series_.end_ms = consumed == sample_count
            ? end_ms
            : start_ms + static_cast<int64_t>(consumed) * interval_ms;

        if (!append_series_coverage(
                source,
                signal,
                {pending_series_.start_ms, pending_series_.end_ms})) {
            fail("fallback_series_coverage_index_full");
            return false;
        }

        if (static_cast<size_t>(pending_series_.sample_count) * 4u == max_values_bytes &&
            !flush_pending_series()) {
            return false;
        }
    }
    return true;
}

bool ReportFallbackAcquisitionService::flush_pending_series() {
    if (!pending_series_.valid()) return true;

    const size_t payload_size = report_series_v2_uniform_wire_size(
        pending_series_.sample_count, 0);

    ReportFallbackSectionInput section;
    section.kind = ReportFallbackSectionKind::Series;
    section.source = pending_series_.source;
    section.signal = pending_series_.signal;
    section.payload_schema = REPORT_SERIES_CHUNK_PAYLOAD_SCHEMA_V2;
    section.record_count = pending_series_.sample_count;
    section.sample_interval_ms = pending_series_.interval_ms;
    section.coverage = {pending_series_.start_ms, pending_series_.end_ms};
    section.payload_size = payload_size;

    ReportSpoolBuffer header;
    if (payload_size == 0 ||
        !builder_.append_section_metadata(section) ||
        !report_records_detail::put_series_v2_header(
            header, pending_series_.interval_ms, pending_series_.sample_count, 0) ||
        !queue_payload_at(header.data(), header.size(), pending_series_.payload_offset)) {
        fail("fallback_series_section_failed");
        return false;
    }

    clear_pending_series();
    status_.sections_added++;
    return true;
}

void ReportFallbackAcquisitionService::clear_pending_series() {
    pending_series_.source = ReportSourceId::Summary;
    pending_series_.signal = ReportSignalId::Invalid;
    pending_series_.session_index = SIZE_MAX;
    pending_series_.interval_ms = 0;
    pending_series_.sample_count = 0;
    pending_series_.start_ms = 0;
    pending_series_.end_ms = 0;
    pending_series_.payload_offset = 0;
}

bool ReportFallbackAcquisitionService::accept_event_chunk(
    const ReportParsedChunk &chunk) {
    if (target_index_ >= target_count_ ||
        targets_[target_index_].source !=
            ReportSourceId::RespiratoryEvents ||
        chunk.source != ReportSourceId::RespiratoryEvents ||
        chunk.kind != ReportParsedChunkKind::Events ||
        chunk.payload_schema != REPORT_EVENT_CHUNK_PAYLOAD_SCHEMA_V1 ||
        chunk.payload_len !=
            static_cast<size_t>(chunk.record_count) *
                report_event_record_wire_size()) {
        fail("fallback_event_chunk_invalid");
        return false;
    }

    for (size_t i = 0; i < chunk.record_count; ++i) {
        ReportEventRecord event;
        if (!report_read_event_record(chunk.payload,
                                      chunk.payload_len,
                                      i,
                                      event) ||
            report_event_source_mask(event) == 0) {
            fail("fallback_event_record_invalid");
            return false;
        }
        const size_t session_index = event_session_for(event);
        if (session_index == SIZE_MAX) continue;
        if (!append_unique_event(event, session_index)) {
            fail("fallback_event_buffer_full");
            return false;
        }
    }
    return true;
}

bool ReportFallbackAcquisitionService::append_event_sections() {
    const size_t record_bytes = report_event_record_wire_size();
    const size_t record_count = event_records_.size() / record_bytes;
    size_t session_count = 0;
    const NightCatalogTimeRange *sessions =
        plan_->catalog().sessions(plan_->night(), session_count);
    if (!sessions || session_count != session_count_) {
        fail("fallback_event_sessions_invalid");
        return false;
    }
    if (!event_index_ || !event_session_counts_ ||
        event_index_count_ != record_count ||
        preserved_event_count_ > event_index_count_) {
        fail("fallback_event_buffer_invalid");
        return false;
    }

    EventIndexEntry *entries = event_index_->data();
    if (event_index_count_ > 1) {
        std::sort(entries,
                  entries + event_index_count_,
                  [](const EventIndexEntry &lhs,
                     const EventIndexEntry &rhs) {
                      if (lhs.session_index != rhs.session_index) {
                          return lhs.session_index < rhs.session_index;
                      }
                      return lhs.record_index < rhs.record_index;
                  });
    }

    size_t grouped_begin = 0;
    for (size_t session_index = 0;
         session_index < session_count_;
         ++session_index) {
        if (!event_session_targeted(session_index)) continue;

        const uint32_t selected =
            event_session_counts_->data()[session_index];

        while (grouped_begin < event_index_count_) {
            const EventIndexEntry &entry = entries[grouped_begin];
            if (entry.session_index > session_index) break;
            if (entry.session_index == session_index &&
                entry.record_index >= preserved_event_count_) {
                break;
            }
            ++grouped_begin;
        }
        const size_t group_start = grouped_begin;
        while (grouped_begin < event_index_count_ &&
               entries[grouped_begin].session_index == session_index &&
               entries[grouped_begin].record_index >=
                   preserved_event_count_) {
            ++grouped_begin;
        }
        if (grouped_begin - group_start != selected) {
            fail("fallback_event_index_invalid");
            return false;
        }

        ReportFallbackSectionInput section;
        section.kind = ReportFallbackSectionKind::Events;
        section.source = ReportSourceId::RespiratoryEvents;
        section.signal = ReportSignalId::Invalid;
        section.event_mask = REPORT_EVENT_ALL;
        section.payload_schema = REPORT_EVENT_CHUNK_PAYLOAD_SCHEMA_V1;
        section.record_count = selected;
        section.coverage = sessions[session_index];
        section.payload_size =
            static_cast<size_t>(selected) * record_bytes;

        auto payload = selected ? LargeByteBuffer::allocate(section.payload_size) : nullptr;
        if ((selected && !payload) || !builder_.append_section_metadata(section)) {
            fail("fallback_event_section_reserve_failed");
            return false;
        }

        for (size_t i = group_start; i < grouped_begin; ++i) {
            const EventIndexEntry &entry = entries[i];
            memcpy(payload->data() + (i - group_start) * record_bytes,
                   event_records_.data() + entry.record_index * record_bytes,
                   record_bytes);
        }

        if (selected && !queue_payload(payload->data(), payload->size())) {
            return false;
        }
        status_.sections_added++;
    }

    event_records_.clear();
    event_records_.set_max_size(MAX_EVENT_BYTES);
    return true;
}

bool ReportFallbackAcquisitionService::append_unavailable_sections() {
    if (target_index_ >= target_count_) return false;

    const ReportSourceId source = targets_[target_index_].source;
    size_t session_count = 0;
    const NightCatalogTimeRange *sessions =
        plan_->catalog().sessions(plan_->night(), session_count);
    size_t signal_count = 0;
    const ReportSignalDef *signals = report_signal_defs(signal_count);
    if (!sessions || session_count != session_count_ || !signals) {
        fail("fallback_unavailable_inputs_invalid");
        return false;
    }

    for (size_t signal_index = 0;
         signal_index < signal_count;
         ++signal_index) {
        const ReportSignalDef &signal = signals[signal_index];
        NightCatalogTimeRange unavailable;

        for (size_t session_index = 0;
             session_index < session_count_;
             ++session_index) {
            if (!signal_targeted(session_index, signal.id, source) ||
                series_session_complete(session_index,
                                        source,
                                        signal.id)) {
                continue;
            }

            if (!unavailable.valid()) {
                unavailable = sessions[session_index];
            } else {
                unavailable.start_ms = std::min(
                    unavailable.start_ms, sessions[session_index].start_ms);
                unavailable.end_ms = std::max(
                    unavailable.end_ms, sessions[session_index].end_ms);
            }
        }

        if (!unavailable.valid()) continue;

        ReportFallbackSectionInput section;
        section.kind = ReportFallbackSectionKind::Unavailable;
        section.source = source;
        section.signal = signal.id;
        section.coverage = unavailable;
        if (!builder_.append_section_metadata(section)) {
            fail("fallback_unavailable_append_failed");
            return false;
        }
        status_.sections_added++;
        status_.unavailable_added++;
    }
    return true;
}

bool ReportFallbackAcquisitionService::poll_publication() {
    if (payload_tail_) {
        flush_payload_tail();
        return true;
    }

    if (!replacement_) {
        replacement_ = builder_.finish();
        if (!replacement_) {
            fail("fallback_replacement_build_failed");
            return true;
        }

        if (!ReportFallbackArtifactCodec::decode_metadata(
                replacement_->data(), replacement_->size(), replacement_view_) ||
            replacement_view_.info.payload_bytes != payload_size_) {
            fail("fallback_replacement_invalid");
            return true;
        }
        status_.replacement_identity = replacement_view_.info.content_identity;
    }

    switch (publication_phase_) {
        case PublicationPhase::ClosePayload:
            if (!close_ranges()) {
                return status_.state != ReportFallbackAcquisitionState::Publishing;
            }
            publication_phase_ = PublicationPhase::Header;
            return true;
        case PublicationPhase::Header:
            if (!write_range(STAGED_PATH, replacement_, 0, true)) {
                return status_.state != ReportFallbackAcquisitionState::Publishing;
            }
            publication_phase_ = PublicationPhase::Copy;
            return true;
        case PublicationPhase::Copy:
            if (publication_offset_ == payload_size_) {
                read_port_->release_handle();
                publication_phase_ = PublicationPhase::CloseStaged;
                return true;
            }
            if (publication_chunk_) {
                if (!write_range(STAGED_PATH, publication_chunk_,
                                 replacement_->size() + publication_offset_)) {
                    return status_.state != ReportFallbackAcquisitionState::Publishing;
                }

                publication_offset_ += publication_chunk_->size();
                publication_chunk_.reset();
                return true;
            }
            if (publication_offset_ < preserved_bytes_) return poll_preservation();
            if (!read_ticket_.valid() && !preserve_prepared_.valid()) {
                StorageReadCommand command;
                command.path = PAYLOAD_PATH;
                command.offset = publication_offset_ - preserved_bytes_;
                command.length = std::min(PAYLOAD_WRITE_BYTES,
                                          payload_size_ - publication_offset_);
                command.generation = generation_;
                command.lane = read_lane_;
                command.retain_handle = true;
                const auto submitted = read_port_->request_read(command);
                if (submitted.admission == OperationAdmission::Busy) return false;
                if (!submitted.accepted()) {
                    fail("fallback_staged_read_rejected");
                    return true;
                }

                read_ticket_ = submitted.ticket;
                return true;
            }
            if (read_ticket_.valid()) {
                StorageReadCompletion completion;
                if (!read_port_->take_completion(read_ticket_, completion)) {
                    return false;
                }

                read_ticket_ = {};
                preserve_prepared_ = completion.prepared;
                if (completion.outcome.disposition != OperationDisposition::Succeeded ||
                    !preserve_prepared_.valid()) {
                    fail(completion.error[0]
                             ? completion.error
                             : "fallback_staged_read_failed");
                    return true;
                }
            }
            {
                const auto view = read_port_->view_prepared(preserve_prepared_);
                if (view.state == PreparedByteReadState::Retry) return false;

                const size_t wanted = std::min(PAYLOAD_WRITE_BYTES,
                                               payload_size_ - publication_offset_);
                if (!view.valid() || view.length != wanted) {
                    fail("fallback_staged_short_read");
                    return true;
                }

                auto chunk = LargeByteBuffer::allocate_shared(wanted);
                if (chunk) memcpy(chunk->data(), view.data, wanted);
                publication_chunk_ = std::move(chunk);
                read_port_->release_prepared(preserve_prepared_);
                preserve_prepared_ = {};
                if (!publication_chunk_) fail("fallback_staged_buffer_alloc_failed");
                return true;
            }
        case PublicationPhase::CloseStaged:
            if (!close_ranges()) {
                return status_.state != ReportFallbackAcquisitionState::Publishing;
            }
            publication_phase_ = PublicationPhase::Publish;
            return true;
        case PublicationPhase::Publish:
            return write_ticket_.valid() ? finish_publication() : submit_publication();
    }
    return false;
}

bool ReportFallbackAcquisitionService::submit_publication() {
    char path[AC_STORAGE_PATH_MAX] = {};
    if (!report_fallback_artifact_path(status_.sleep_day,
                                       path,
                                       sizeof(path))) {
        fail("fallback_replacement_path_invalid");
        return true;
    }

    StorageAtomicWriteCommand command;
    command.path = path;
    command.staged_path = STAGED_PATH;
    command.staged_size = replacement_view_.info.total_bytes;
    command.lane = write_lane_;
    command.generation = generation_;
    const OperationSubmission submitted =
        write_port_->request_write(command);
    if (submitted.admission == OperationAdmission::Busy) return false;
    if (!submitted.accepted()) {
        fail("fallback_replacement_write_rejected");
        return true;
    }

    write_ticket_ = submitted.ticket;
    return true;
}

bool ReportFallbackAcquisitionService::finish_publication() {
    StorageAtomicWriteCompletion completion;
    if (!write_port_->take_completion(write_ticket_, completion)) {
        return false;
    }

    write_ticket_ = {};
    if (completion.outcome.disposition !=
            OperationDisposition::Succeeded ||
        !replacement_ ||
        completion.bytes_written != replacement_view_.info.total_bytes) {
        fail(completion.error[0]
                 ? completion.error
                 : "fallback_replacement_write_failed");
        return true;
    }

    finish(ReportFallbackAcquisitionState::Ready);
    return true;
}

bool ReportFallbackAcquisitionService::queue_payload(
    const uint8_t *data, size_t length) {
    if (!queue_payload_at(data, length, payload_size_)) return false;
    payload_size_ += length;
    return true;
}

bool ReportFallbackAcquisitionService::queue_payload_at(
    const uint8_t *data, size_t length, size_t offset) {
    if (payload_tail_ && payload_tail_offset_ + payload_tail_bytes_ != offset &&
        !flush_payload_tail()) {
        return false;
    }

    for (size_t copied = 0; copied < length;) {
        if (!payload_tail_) {
            payload_tail_ = LargeByteBuffer::allocate_shared(PAYLOAD_WRITE_BYTES);
            if (!payload_tail_) {
                fail("fallback_staged_buffer_alloc_failed");
                return false;
            }
            payload_tail_offset_ = offset + copied;
            payload_tail_bytes_ = 0;
        }

        const size_t size = std::min(
            PAYLOAD_WRITE_BYTES - payload_tail_bytes_, length - copied);
        memcpy(payload_tail_->data() + payload_tail_bytes_, data + copied, size);
        payload_tail_bytes_ += size;
        copied += size;

        if (payload_tail_bytes_ == PAYLOAD_WRITE_BYTES && !flush_payload_tail()) {
            return false;
        }
    }
    return true;
}

bool ReportFallbackAcquisitionService::flush_payload_tail() {
    if (!payload_tail_) return true;

    payload_tail_->truncate(payload_tail_bytes_);
    try {
        payload_writes_.push_back({payload_tail_, payload_tail_offset_});
    } catch (const std::bad_alloc &) {
        fail("fallback_staged_queue_alloc_failed");
        return false;
    }

    payload_tail_.reset();
    payload_tail_bytes_ = 0;
    return true;
}

bool ReportFallbackAcquisitionService::poll_payload_writes() {
    const auto &piece = payload_writes_[payload_write_index_];
    if (!write_range(PAYLOAD_PATH, piece.bytes, piece.offset - preserved_bytes_, !payload_created_)) {
        return false;
    }

    payload_created_ = true;
    if (++payload_write_index_ == payload_writes_.size()) {
        PayloadWrites().swap(payload_writes_);
        payload_write_index_ = 0;
    }
    return true;
}

bool ReportFallbackAcquisitionService::write_range(
    const char *path, const std::shared_ptr<const LargeByteBuffer> &bytes,
    size_t offset, bool truncate) {
    if (!range_ticket_.valid()) {
        StorageRangeWriteCommand command;
        command.path = path;
        command.bytes = bytes;
        command.offset = offset;
        command.truncate = truncate;
        command.retain_handle = true;
        command.lane = write_lane_;
        command.generation = generation_;

        const auto submitted = range_port_->request_write(command);
        if (submitted.admission == OperationAdmission::Busy) return false;
        if (!submitted.accepted()) {
            fail("fallback_staged_write_rejected");
            return false;
        }

        range_ticket_ = submitted.ticket;
        return false;
    }

    StorageRangeWriteCompletion completion;
    if (!range_port_->take_completion(range_ticket_, completion)) return false;

    range_ticket_ = {};
    if (completion.outcome.disposition != OperationDisposition::Succeeded ||
        completion.bytes_written != bytes->size()) {
        fail(completion.error[0] ? completion.error : "fallback_staged_write_failed");
        return false;
    }
    return true;
}

bool ReportFallbackAcquisitionService::close_ranges() {
    if (!range_ticket_.valid()) {
        StorageRangeWriteCommand command;
        command.finish = true;
        command.lane = write_lane_;
        command.generation = generation_;

        const auto submitted = range_port_->request_write(command);
        if (submitted.admission == OperationAdmission::Busy) return false;
        if (!submitted.accepted()) {
            fail("fallback_staged_close_rejected");
            return false;
        }

        range_ticket_ = submitted.ticket;
        return false;
    }

    StorageRangeWriteCompletion completion;
    if (!range_port_->take_completion(range_ticket_, completion)) return false;

    range_ticket_ = {};
    if (completion.outcome.disposition != OperationDisposition::Succeeded) {
        fail(completion.error[0] ? completion.error : "fallback_staged_close_failed");
        return false;
    }
    return true;
}

void ReportFallbackAcquisitionService::clear_staging() {
    PayloadWrites().swap(payload_writes_);
    payload_write_index_ = 0;
    payload_tail_.reset();
    payload_tail_offset_ = 0;
    payload_tail_bytes_ = 0;
    payload_size_ = 0;
    preserved_bytes_ = 0;
    payload_created_ = false;
    range_ticket_ = {};
    publication_phase_ = PublicationPhase::ClosePayload;
    publication_offset_ = 0;
    publication_chunk_.reset();
    series_reader_.reset();
    fetch_round_.clear();
    series_round_active_ = false;
}

bool ReportFallbackAcquisitionService::poll_cancellation() {
    if (spool_ticket_.valid()) {
        ReportSpoolFetchCompletion completion;
        if (!spool_port_->take_completion(spool_ticket_, completion)) {
            (void)spool_port_->cancel(spool_ticket_);
            return false;
        }
        completion.clear();
        spool_ticket_ = {};
    }

    finish(terminal_state_);
    return true;
}

const ReportFallbackAcquisitionService::SourceTarget *
ReportFallbackAcquisitionService::source_target(
    ReportSourceId source) const {
    for (size_t i = 0; i < target_count_; ++i) {
        if (targets_[i].source == source) return &targets_[i];
    }
    return nullptr;
}

bool ReportFallbackAcquisitionService::signal_targeted(
    size_t session_index,
    ReportSignalId signal,
    ReportSourceId source) const {
    if (session_index >= session_count_) return false;

    const SourceTarget *target = source_target(source);
    const ReportSignalDef *definition = report_signal_def(signal);
    size_t count = 0;
    const NightCatalogTimeRange *sessions = plan_
        ? plan_->catalog().sessions(plan_->night(), count)
        : nullptr;
    const uint32_t bit = report_signal_bit(signal);
    return target && definition && sessions && session_index < count &&
           definition->fallback_source == source && bit != 0 &&
           sessions[session_index].end_ms > target->from_ms &&
           (missing_signal_masks_[session_index] & bit) != 0;
}

bool ReportFallbackAcquisitionService::event_session_targeted(
    size_t session_index) const {
    return session_index < session_count_ && rebuild_events_[session_index];
}

bool ReportFallbackAcquisitionService::series_coverage_less(
    const SeriesCoverage &lhs,
    const SeriesCoverage &rhs) {
    if (lhs.source != rhs.source) {
        return static_cast<uint8_t>(lhs.source) <
            static_cast<uint8_t>(rhs.source);
    }
    if (lhs.signal != rhs.signal) {
        return static_cast<uint8_t>(lhs.signal) <
            static_cast<uint8_t>(rhs.signal);
    }
    if (lhs.range.start_ms != rhs.range.start_ms) {
        return lhs.range.start_ms < rhs.range.start_ms;
    }
    return lhs.range.end_ms < rhs.range.end_ms;
}

void ReportFallbackAcquisitionService::series_coverage_after(
    ReportSourceId source,
    ReportSignalId signal,
    int64_t timestamp_ms,
    bool &covered,
    int64_t &covered_end_ms,
    int64_t &next_start_ms) const {
    covered = false;
    covered_end_ms = timestamp_ms;
    next_start_ms = INT64_MAX;

    if (series_coverage_index_ready_ && series_coverage_index_ &&
        series_coverage_count_ > 0) {
        const SeriesCoverage *entries = series_coverage_index_->data();
        const size_t count = series_coverage_count_;
        const SeriesCoverage first_key{
            source, signal, {INT64_MIN, INT64_MIN}};
        const SeriesCoverage last_key{
            source, signal, {INT64_MAX, INT64_MAX}};
        const SeriesCoverage time_key{
            source, signal, {timestamp_ms, INT64_MAX}};
        const SeriesCoverage *first = std::lower_bound(
            entries, entries + count, first_key, series_coverage_less);
        const SeriesCoverage *last = std::upper_bound(
            first, entries + count, last_key, series_coverage_less);
        const SeriesCoverage *next = std::upper_bound(
            first, last, time_key, series_coverage_less);

        if (next != first &&
            (next - 1)->range.end_ms > timestamp_ms) {
            covered = true;
            covered_end_ms = std::max(covered_end_ms,
                                      (next - 1)->range.end_ms);
        }
        if (next != last) {
            next_start_ms = next->range.start_ms;
        }
    }
}

bool ReportFallbackAcquisitionService::series_session_complete(
    size_t session_index,
    ReportSourceId source,
    ReportSignalId signal) const {
    size_t count = 0;
    const NightCatalogTimeRange *sessions =
        plan_->catalog().sessions(plan_->night(), count);
    if (!sessions || session_index >= count) return false;

    const NightCatalogTimeRange &window = sessions[session_index];
    const int64_t target_start = std::min(
        window.end_ms,
        window.start_ms + REPORT_SOURCE_EDGE_TOLERANCE_MS);
    const int64_t target_end = std::max(
        window.start_ms,
        window.end_ms - REPORT_SOURCE_EDGE_TOLERANCE_MS);
    if (target_end <= target_start) return true;

    int64_t cursor = target_start;
    while (cursor < target_end) {
        bool covered = false;
        int64_t covered_end_ms = cursor;
        int64_t next_start_ms = INT64_MAX;
        series_coverage_after(source,
                              signal,
                              cursor,
                              covered,
                              covered_end_ms,
                              next_start_ms);
        (void)next_start_ms;
        if (!covered || covered_end_ms <= cursor) return false;
        cursor = covered_end_ms;
    }
    return true;
}

bool ReportFallbackAcquisitionService::append_preserved_series_coverage(
    ReportSourceId source,
    ReportSignalId signal,
    const NightCatalogTimeRange &range) {
    if (!range.valid() || !series_coverage_index_ ||
        series_coverage_count_ >= series_coverage_capacity_) {
        return false;
    }

    series_coverage_index_->data()[series_coverage_count_++] =
        {source, signal, range};
    return true;
}

bool ReportFallbackAcquisitionService::finalize_series_coverage_index() {
    if (!series_coverage_index_) return false;

    SeriesCoverage *entries = series_coverage_index_->data();
    if (series_coverage_count_ > 1) {
        std::sort(entries,
                  entries + series_coverage_count_,
                  series_coverage_less);
    }

    size_t write = 0;
    for (size_t read = 0; read < series_coverage_count_; ++read) {
        const SeriesCoverage current = entries[read];
        if (write > 0 && entries[write - 1].source == current.source &&
            entries[write - 1].signal == current.signal &&
            entries[write - 1].range.end_ms >= current.range.start_ms) {
            entries[write - 1].range.end_ms = std::max(
                entries[write - 1].range.end_ms,
                current.range.end_ms);
            continue;
        }
        entries[write++] = current;
    }
    series_coverage_count_ = write;
    series_coverage_index_ready_ = true;
    return true;
}

bool ReportFallbackAcquisitionService::append_series_coverage(
    ReportSourceId source,
    ReportSignalId signal,
    const NightCatalogTimeRange &range) {
    if (!range.valid() || !series_coverage_index_ ||
        !series_coverage_index_ready_) {
        return false;
    }

    SeriesCoverage *entries = series_coverage_index_->data();
    NightCatalogTimeRange merged = range;
    const SeriesCoverage first_key{
        source, signal, {INT64_MIN, INT64_MIN}};
    const SeriesCoverage last_key{
        source, signal, {INT64_MAX, INT64_MAX}};
    const SeriesCoverage time_key{
        source, signal, {merged.start_ms, INT64_MIN}};
    SeriesCoverage *first = std::lower_bound(
        entries,
        entries + series_coverage_count_,
        first_key,
        series_coverage_less);
    SeriesCoverage *last = std::upper_bound(
        first,
        entries + series_coverage_count_,
        last_key,
        series_coverage_less);
    SeriesCoverage *time_begin = std::lower_bound(
        first, last, time_key, series_coverage_less);
    const size_t first_key_index = static_cast<size_t>(first - entries);
    const size_t time_begin_index = static_cast<size_t>(time_begin - entries);

    size_t merge_begin = time_begin_index;
    if (merge_begin > first_key_index &&
        entries[merge_begin - 1].range.end_ms >= merged.start_ms) {
        --merge_begin;
        merged.start_ms = std::min(merged.start_ms,
                                   entries[merge_begin].range.start_ms);
        merged.end_ms = std::max(merged.end_ms,
                                 entries[merge_begin].range.end_ms);
    }

    size_t merge_end = time_begin_index;
    const size_t last_key_index = static_cast<size_t>(last - entries);
    while (merge_end < last_key_index &&
           entries[merge_end].range.start_ms <= merged.end_ms) {
        merged.start_ms = std::min(merged.start_ms,
                                   entries[merge_end].range.start_ms);
        merged.end_ms = std::max(merged.end_ms,
                                 entries[merge_end].range.end_ms);
        ++merge_end;
    }

    if (merge_begin == merge_end) {
        if (series_coverage_count_ >= series_coverage_capacity_) {
            return false;
        }
        for (size_t i = series_coverage_count_;
             i > time_begin_index;
             --i) {
            entries[i] = entries[i - 1];
        }
        entries[time_begin_index] = {source, signal, merged};
        ++series_coverage_count_;
        return true;
    }

    entries[merge_begin] = {source, signal, merged};
    const size_t removed = merge_end - merge_begin;
    if (removed > 1) {
        for (size_t i = merge_end; i < series_coverage_count_; ++i) {
            entries[i - removed + 1] = entries[i];
        }
        series_coverage_count_ -= removed - 1;
    }
    return true;
}

size_t ReportFallbackAcquisitionService::event_session_for(
    const ReportEventRecord &event) const {
    size_t count = 0;
    const NightCatalogTimeRange *sessions =
        plan_->catalog().sessions(plan_->night(), count);
    if (!sessions) return SIZE_MAX;

    for (size_t i = 0; i < count; ++i) {
        if (event_session_targeted(i) &&
            event.start_ms >= sessions[i].start_ms &&
            event.start_ms < sessions[i].end_ms) {
            return i;
        }
    }

    size_t selected = SIZE_MAX;
    int64_t distance = INT64_MAX;
    for (size_t i = 0; i < count; ++i) {
        if (!event_session_targeted(i) ||
            !report_event_overlaps_window(event,
                                          sessions[i].start_ms,
                                          sessions[i].end_ms,
                                          REPORT_SOURCE_EDGE_TOLERANCE_MS)) {
            continue;
        }

        const int64_t candidate = event.start_ms < sessions[i].start_ms
            ? sessions[i].start_ms - event.start_ms
            : event.start_ms - sessions[i].end_ms;
        if (candidate < distance) {
            selected = i;
            distance = candidate;
        }
    }
    return selected;
}

bool ReportFallbackAcquisitionService::append_indexed_event(
    const ReportEventRecord &event,
    size_t session_index,
    size_t record_index,
    size_t insert_position) {
    if (!event_index_ || event_index_count_ >= event_index_capacity_) {
        return false;
    }

    EventIndexEntry *entries = event_index_->data();
    if (insert_position > event_index_count_) return false;
    for (size_t i = event_index_count_; i > insert_position; --i) {
        entries[i] = entries[i - 1];
    }
    entries[insert_position] = {event, session_index, record_index};
    ++event_index_count_;
    return true;
}

size_t ReportFallbackAcquisitionService::event_index_lower_bound(
    const ReportEventRecord &event) const {
    if (!event_index_ || event_index_count_ == 0) return 0;

    const EventIndexEntry *entries = event_index_->data();
    const EventIndexEntry *position = std::lower_bound(
        entries,
        entries + event_index_count_,
        event,
        [](const EventIndexEntry &entry, const ReportEventRecord &value) {
            return report_event_record_less(entry.event, value);
        });
    return static_cast<size_t>(position - entries);
}

bool ReportFallbackAcquisitionService::append_unique_event(
    const ReportEventRecord &event,
    size_t session_index) {
    if (!event_index_) {
        return false;
    }

    const size_t insert = event_index_lower_bound(event);
    const EventIndexEntry *entries = event_index_->data();
    if (insert < event_index_count_ &&
        report_event_record_equal(entries[insert].event, event)) {
        return true;
    }
    if (event_index_count_ >= event_index_capacity_) {
        return false;
    }

    const size_t record_bytes = report_event_record_wire_size();
    const size_t record_index = event_records_.size() / record_bytes;
    if (!report_append_event_record(event_records_, event) ||
        !append_indexed_event(event,
                              session_index,
                              record_index,
                              insert)) {
        return false;
    }
    if (session_index < session_count_ && event_session_counts_) {
        event_session_counts_->data()[session_index]++;
    }
    return true;
}

void ReportFallbackAcquisitionService::abandon_operations() {
    if (range_port_) {
        if (range_ticket_.valid()) (void)range_port_->abandon(range_ticket_);
        range_ticket_ = {};
        range_port_->release_handles();
    }
    if (read_port_ && read_ticket_.valid()) {
        (void)read_port_->abandon(read_ticket_);
        read_ticket_ = {};
    }
    if (write_port_ && write_ticket_.valid()) {
        (void)write_port_->abandon(write_ticket_);
        write_ticket_ = {};
    }
    if (spool_port_ && spool_ticket_.valid()) {
        (void)spool_port_->cancel(spool_ticket_);
    }
    if (read_port_ && preserve_prepared_.valid()) {
        read_port_->release_prepared(preserve_prepared_);
        preserve_prepared_ = {};
    }
    if (read_port_) read_port_->release_handle();

    builder_.discard_reserved_section();
    preserve_file_ = nullptr;
    preserve_section_ = nullptr;
    preserve_offset_ = 0;
}

void ReportFallbackAcquisitionService::begin_terminal(
    ReportFallbackAcquisitionState state,
    const char *error) {
    terminal_state_ = state;
    if (error) {
        snprintf(status_.error, sizeof(status_.error), "%s", error);
    }

    abandon_operations();
    if (spool_ticket_.valid()) {
        status_.state = ReportFallbackAcquisitionState::Cancelling;
    } else {
        finish(state);
    }
}

void ReportFallbackAcquisitionService::fail(const char *error) {
    begin_terminal(ReportFallbackAcquisitionState::Failed,
                   error ? error : "fallback_acquisition_failed");
}

void ReportFallbackAcquisitionService::finish(
    ReportFallbackAcquisitionState state) {
    builder_.reset();
    event_records_.clear();
    clear_pending_series();
    series_coverage_index_.reset();
    event_index_.reset();
    event_session_counts_.reset();
    plan_.reset();
    if (state != ReportFallbackAcquisitionState::Ready) {
        replacement_.reset();
        replacement_view_ = {};
    }
    clear_staging();
    preserve_file_ = nullptr;
    preserve_section_ = nullptr;
    preserve_offset_ = 0;
    preserve_prepared_ = {};
    read_ticket_ = {};
    spool_ticket_ = {};
    write_ticket_ = {};
    terminal_state_ = ReportFallbackAcquisitionState::Idle;
    status_.state = state;
}

}  // namespace aircannect
