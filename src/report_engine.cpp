#include "report_engine.h"

#include <string.h>
#include <utility>

#include "night_catalog_builder.h"
#include "report_sources.h"
#include "report_build_checkpoint.h"
#include "string_util.h"

namespace aircannect {
namespace {

constexpr uint32_t PLAN_RETRY_DELAY_MS = 50;
constexpr uint8_t PLAN_RETRY_LIMIT = 2;

StorageReadLane read_lane(ReportRequestPriority priority) {
    return priority == ReportRequestPriority::Foreground
        ? StorageReadLane::Foreground
        : StorageReadLane::Report;
}

StorageAtomicWriteLane write_lane(ReportRequestPriority priority) {
    return priority == ReportRequestPriority::Foreground
        ? StorageAtomicWriteLane::Foreground
        : StorageAtomicWriteLane::Maintenance;
}

const char *plan_status_error(ReportPlanStatus status) {
    switch (status) {
        case ReportPlanStatus::InvalidRequest:
            return "report_plan_invalid_request";
        case ReportPlanStatus::NightMissing:
            return "report_plan_night_missing";
        case ReportPlanStatus::StaleRevision:
            return "report_plan_revision_stale";
        case ReportPlanStatus::InvalidCatalog:
            return "report_plan_catalog_invalid";
        case ReportPlanStatus::AllocationFailed:
            return "report_plan_allocation_failed";
        case ReportPlanStatus::Ready:
        default:
            return nullptr;
    }
}

const char *executor_error_name(ReportExecutorError error) {
    switch (error) {
        case ReportExecutorError::InvalidArgument:
            return "report_executor_invalid_argument";
        case ReportExecutorError::InvalidPlan:
            return "report_executor_invalid_plan";
        case ReportExecutorError::AllocationFailed:
            return "report_executor_allocation_failed";
        case ReportExecutorError::StorageRejected:
            return "report_executor_storage_rejected";
        case ReportExecutorError::StorageFailed:
            return "report_executor_storage_failed";
        case ReportExecutorError::StorageShortRead:
            return "report_executor_storage_short_read";
        case ReportExecutorError::DecodeFailed:
            return "report_executor_decode_failed";
        case ReportExecutorError::SinkRejected:
            return "report_executor_sink_rejected";
        case ReportExecutorError::None:
        default:
            return nullptr;
    }
}

const char *completion_error(OperationOutcome outcome,
                             ReportPlanStatus plan_status,
                             ReportExecutorError executor_error,
                             const char *explicit_error) {
    if (explicit_error && explicit_error[0]) return explicit_error;
    if (outcome.disposition != OperationDisposition::Failed) return "";

    const char *executor = executor_error_name(executor_error);
    if (executor) return executor;

    const char *plan = plan_status_error(plan_status);
    return plan ? plan : "report_engine_failed";
}

uint32_t increment_generation(uint32_t generation) {
    ++generation;
    return generation == 0 ? 1 : generation;
}

bool loses_populated_source(const ReportSignalStoreNightView &previous,
                            const ReportReadPlan &plan) {
    if (previous.night.available_event_mask & plan.missing_event_mask()) return true;

    uint32_t selected = 0;
    for (size_t i = 0; i < plan.session_count(); ++i) {
        selected |= plan.session(i)->selected_signal_mask;
    }
    for (size_t i = 0; i < previous.night.track_count; ++i) {
        ReportSignalStoreTrack track;
        previous.track(i, track);
        if (track.valid_sample_count && !(selected & report_signal_bit(track.signal))) {
            return true;
        }
    }
    return false;
}

}  // namespace

bool ReportEngineCompletion::retained_for_missing_sources() const {
    return outcome.disposition == OperationDisposition::Failed &&
        strcmp(error, "report_source_changed_incomplete") == 0;
}

bool ReportEngineCompletion::deferred_for_low_space() const {
    return outcome.disposition == OperationDisposition::Cancelled &&
        strcmp(error, "report_storage_low_space") == 0;
}

ReportEngine::ReportEngine(ReportArtifactRequest *queue_slots,
                           size_t queue_capacity) :
    queue_(queue_slots, queue_capacity) {}

void ReportEngine::begin(StorageReadPort &read_port,
                         StorageAtomicWritePort &write_port,
                         ReportSpoolPort &spool_port,
                         StorageRangeWritePort &range_write_port) {
    fallback_acquisition_.begin(read_port, write_port, spool_port, range_write_port);
    executor_.begin(read_port);
    store_.begin(read_port, range_write_port, write_port);
    builder_.begin(store_);
    metadata_loader_.begin(read_port);
    night_loader_.begin(read_port);
    history_writes_ = &write_port;
    read_port_ = &read_port;
    sources_loader_.begin(read_port);
}

void ReportEngine::publish_catalog(
    std::shared_ptr<const NightCatalog> catalog) {
    catalog_ = std::move(catalog);
    queue_.update_sources(catalog_);
    if (catalog_) check_active_source(catalog_);
}

void ReportEngine::publish_date(SleepDayId day, std::shared_ptr<const NightCatalog> month) {
    queue_.update_sources(month, day);
    if (active_request_.artifact.sleep_day == day) check_active_source(std::move(month));
}

void ReportEngine::check_active_source(std::shared_ptr<const NightCatalog> sources) {
    if (phase_ == ActivePhase::Idle) return;
    active_request_.sources = std::move(sources);

    const auto *night = active_request_.sources ?
        active_request_.sources->find(active_request_.artifact.sleep_day) : nullptr;
    if (!night) {
        cancel_active_work();
        return;
    }
    if (phase_ == ActivePhase::WaitingForCatalog) {
        const auto *replacement = catalog_replacement_
            ? catalog_replacement_->find(active_request_.artifact.sleep_day)
            : nullptr;
        if (!night || !replacement ||
            night->source_revision != replacement->source_revision) return;

        ReportArtifactRequest resumed = active_request_;
        resumed.artifact = ReportArtifactKey::result(
            night->sleep_day, night->source_revision);
        reset_active();
        (void)start_request(resumed, 0);
        return;
    }

    if (!night ||
        night->source_revision != active_request_.artifact.source_revision) {
        cancel_active_work();
    }
}

void ReportEngine::publish_store_catalog(
    std::shared_ptr<const ReportSignalStoreCatalog> catalog) {
    store_catalog_ = std::move(catalog);
}

void ReportEngine::publish_spool_availability(
    const ReportSpoolAvailability &availability,
    bool complete) {
    spool_availability_ = availability;
    spool_availability_complete_ = complete;
    fallback_acquisition_.publish_spool_availability(availability);
}

void ReportEngine::publish_storage_low_space(bool low_space) {
    storage_low_space_ = low_space;
}

bool ReportEngine::catalog_update_required() const {
    return phase_ == ActivePhase::WaitingForCatalog;
}

std::shared_ptr<const NightCatalog>
ReportEngine::catalog_replacement() const {
    return catalog_update_required()
        ? catalog_replacement_
        : nullptr;
}

void ReportEngine::catalog_update_failed(const char *error) {
    if (!catalog_update_required()) return;

    complete_active(OperationOutcome::failed(),
                    ReportPlanStatus::InvalidCatalog,
                    ReportExecutorError::None,
                    error && error[0]
                        ? error
                        : "fallback_catalog_update_failed");
}

ReportRequestEnqueueResult ReportEngine::request(
    const ReportArtifactKey &artifact,
    ReportRequestPriority priority,
    uint32_t generation,
    bool force_rebuild,
    ReportRequestIntent intent) {
    if (!artifact.valid() || generation == 0 ||
        (intent == ReportRequestIntent::LoadMetadata && force_rebuild)) {
        return {};
    }
    if (catalog_) {
        const auto *night = catalog_->find(artifact.sleep_day);
        if (!night || night->source_revision != artifact.source_revision) return {};
    }

    if (phase_ != ActivePhase::Idle &&
        active_request_.artifact.sleep_day == artifact.sleep_day) {
        const bool same_source = active_request_.artifact == artifact;
        const bool rebuild_upgrade = same_source && force_rebuild &&
            !active_request_.force_rebuild;
        const bool intent_upgrade = intent == ReportRequestIntent::Build &&
            active_request_.intent == ReportRequestIntent::LoadMetadata;
        const bool keep_build = same_source && intent == ReportRequestIntent::LoadMetadata &&
            active_request_.intent == ReportRequestIntent::Build;

        if (keep_build) {
            return {ReportRequestEnqueueStatus::AlreadyQueued,
                    active_request_.ticket};
        }

        if (!rebuild_upgrade && !intent_upgrade && same_source) {
            if (report_request_priority_higher(
                    priority, active_request_.priority)) {
                active_request_.priority = priority;
            }
            return {ReportRequestEnqueueStatus::AlreadyQueued,
                    active_request_.ticket};
        }

        if (same_source && report_request_priority_higher(
                active_request_.priority, priority)) {
            priority = active_request_.priority;
        }
        cancel_active_work();
    }

    const ReportRequestEnqueueResult queued = queue_.enqueue(
        artifact, priority, generation, force_rebuild, intent, catalog_);
    const bool accepted =
        queued.status != ReportRequestEnqueueStatus::Full &&
        queued.status != ReportRequestEnqueueStatus::Invalid;
    const bool can_preempt = accepted && phase_ != ActivePhase::Idle &&
        report_request_priority_higher(priority, active_request_.priority) &&
        source_current(active_request_.artifact);
    if (!can_preempt) return queued;

    const ReportRequestEnqueueResult restored = queue_.enqueue(
        active_request_.artifact,
        active_request_.priority,
        active_request_.ticket.generation,
        active_request_.force_rebuild,
        active_request_.intent,
        active_request_.sources);
    if (restored.status != ReportRequestEnqueueStatus::Full &&
        restored.status != ReportRequestEnqueueStatus::Invalid) {
        cancel_active_work();
    }
    return queued;
}

size_t ReportEngine::cancel_background() {
    size_t cancelled = queue_.cancel_background();
    if (phase_ != ActivePhase::Idle &&
        active_request_.priority != ReportRequestPriority::Foreground) {
        cancel_active_work();
        ++cancelled;
    }
    return cancelled;
}

void ReportEngine::clear() {
    queue_.clear();
    published_ = {};
    loaded_sources_.reset();
    loaded_sources_expected_revision_ = {};
    loaded_sources_expected_flags_ = 0;

    if (phase_ == ActivePhase::AcquiringFallback) {
        fallback_acquisition_.cancel();
        clear_after_fallback_cancel_ = true;
        last_completion_ = {};
        return;
    }

    if (phase_ == ActivePhase::Executing) builder_.discard_build();
    if (phase_ != ActivePhase::Idle) cancel_active_work();

    reset_active();
    last_completion_ = {};
}

bool ReportEngine::poll(uint32_t now_ms, size_t record_budget) {
    bool worked = false;
    if (phase_ == ActivePhase::Idle) {
        if (queue_.size() == 0 || !catalog_) return false;
        worked = start_next(now_ms);
    }
    if (phase_ == ActivePhase::Idle) return worked;

    switch (phase_) {
        case ActivePhase::ProtectingHistory:
            worked = protect_history(now_ms) || worked;
            break;
        case ActivePhase::LoadingMetadata:
            worked = night_loader_.poll() || worked;
            if (night_loader_.status().terminal()) {
                worked = finish_metadata_load(now_ms) || worked;
            }
            break;

        case ActivePhase::LoadingSources:
            if (!sources_requested_) {
                worked = start_build(now_ms) || worked;
            } else {
                worked = sources_loader_.poll() || worked;
            }

            if (phase_ == ActivePhase::LoadingSources &&
                sources_requested_ && !sources_loader_.active()) {
                worked = finish_sources_load(now_ms) || worked;
            }
            break;

        case ActivePhase::LoadingCheckpoint:
            worked = metadata_loader_.poll() || worked;
            if (metadata_loader_.status().terminal()) {
                worked = finish_checkpoint_load() || worked;
            }
            break;

        case ActivePhase::LoadingFallbackMetadata:
            worked = metadata_loader_.poll() || worked;
            if (metadata_loader_.status().terminal()) {
                worked = finish_fallback_metadata_load(now_ms) || worked;
            }
            break;

        case ActivePhase::LoadingSessionStatistics:
            worked = metadata_loader_.poll() || worked;
            if (metadata_loader_.status().terminal()) {
                worked = finish_session_statistics_load(now_ms) || worked;
            }
            break;

        case ActivePhase::RecoveringSessionStatistics:
            worked = recover_session_statistics(now_ms) || worked;
            break;

        case ActivePhase::AcquiringFallback:
            worked = fallback_acquisition_.poll() || worked;
            if (fallback_acquisition_.status().terminal()) {
                worked = finish_fallback_acquisition(now_ms) || worked;
            }
            break;

        case ActivePhase::WaitingForCatalog:
            break;

        case ActivePhase::Executing:
            worked = executor_.poll(record_budget) || worked;
            if (executor_.status().terminal()) {
                worked = finish_execution(now_ms) || worked;
            }
            break;

        case ActivePhase::Publishing:
            worked = store_.poll() || worked;
            if (store_.status().terminal()) {
                worked = finish_publication() || worked;
            }
            break;

        case ActivePhase::Idle:
            break;
    }
    return worked;
}

OperationTicket ReportEngine::storage_wait() const {
    if (phase_ == ActivePhase::Executing && executor_.storage_wait().valid())
        return executor_.storage_wait();

    return building_signals() ? store_.storage_wait() : OperationTicket{};
}

bool ReportEngine::foreground_active() const {
    return queue_.contains(ReportRequestPriority::Foreground) ||
        (phase_ != ActivePhase::Idle &&
         active_request_.priority == ReportRequestPriority::Foreground);
}

ReportEngineState ReportEngine::state() const {
    switch (phase_) {
        case ActivePhase::ProtectingHistory:
        case ActivePhase::LoadingMetadata:
        case ActivePhase::LoadingSources:
        case ActivePhase::LoadingFallbackMetadata:
        case ActivePhase::LoadingCheckpoint:
        case ActivePhase::LoadingSessionStatistics:
        case ActivePhase::RecoveringSessionStatistics:
            return ReportEngineState::Executing;
        case ActivePhase::AcquiringFallback:
            return ReportEngineState::AcquiringFallback;
        case ActivePhase::WaitingForCatalog:
            return ReportEngineState::WaitingForCatalog;
        case ActivePhase::Executing:
            return ReportEngineState::Executing;
        case ActivePhase::Publishing:
            return ReportEngineState::Publishing;
        case ActivePhase::Idle:
            if (queue_.size()) return catalog_ ? ReportEngineState::Queued
                                               : ReportEngineState::WaitingForCatalog;
            break;
    }
    return ReportEngineState::Idle;
}

ReportEngineStatus ReportEngine::status() const {
    ReportEngineStatus out;
    out.state = state();
    out.queued = queue_.size();
    out.foreground_active = foreground_active();
    out.active_request = active_request_;
    out.fallback = fallback_acquisition_.status();
    out.executor = executor_.status();
    out.store = store_.status();
    out.last_completion = last_completion_;
    return out;
}

ReportSignalStoreCatalogInput ReportEngine::take_published() {
    ReportSignalStoreCatalogInput out = std::move(published_);
    published_ = {};
    return out;
}

std::shared_ptr<const NightCatalog> ReportEngine::take_loaded_sources(
    SourceRevision &expected_revision,
    uint8_t &expected_source_flags) {
    expected_revision = loaded_sources_expected_revision_;
    expected_source_flags = loaded_sources_expected_flags_;
    loaded_sources_expected_revision_ = {};
    loaded_sources_expected_flags_ = 0;
    return std::move(loaded_sources_);
}

bool ReportEngine::source_current(const ReportArtifactKey &artifact) const {
    const auto &sources = active_request_.sources;
    if (!sources || !artifact.valid()) {
        return false;
    }

    const NightCatalogRecord *night = sources->find(artifact.sleep_day);
    return night && night->source_revision == artifact.source_revision;
}

bool ReportEngine::start_next(uint32_t now_ms) {
    ReportArtifactRequest request;
    const ReportRequestSelection selected = queue_.take_next(now_ms, request);
    if (selected != ReportRequestSelection::Ready) return false;
    active_request_ = request;
    if (!source_current(request.artifact)) {
        complete_active(OperationOutcome::failed(),
                        ReportPlanStatus::StaleRevision,
                        ReportExecutorError::None,
                        "report_source_revision_stale");
        return true;
    }
    return start_request(request, now_ms);
}

bool ReportEngine::start_request(ReportArtifactRequest request,
                                 uint32_t now_ms) {
    active_request_ = request;

    const ReportSignalStoreMetadata *stored =
        store_catalog_ ? store_catalog_->cached(request.artifact.sleep_day)
                       : nullptr;
    if (stored) return start_known_request(stored, now_ms);

    if (night_loader_.start(
            request.artifact.sleep_day,
            request.ticket.generation, read_lane(request.priority)) !=
            OperationAdmission::Accepted) {
        complete_active(OperationOutcome::failed(),
                        ReportPlanStatus::Ready,
                        ReportExecutorError::None,
                        "report_store_metadata_read_rejected");
        return true;
    }

    phase_ = ActivePhase::LoadingMetadata;
    return true;
}

bool ReportEngine::finish_metadata_load(uint32_t now_ms) {
    const StorageBoundedFileLoadStatus load = night_loader_.status();
    if (!load.terminal()) return false;

    if (load.state == StorageBoundedFileLoadState::Ready) {
        auto stored = night_loader_.take_completed();
        published_ = stored;
        return start_known_request(&stored, now_ms);
    }

    if (load.state == StorageBoundedFileLoadState::Missing) {
        night_loader_.reset();
        return start_known_request(nullptr, now_ms);
    }

    if (active_request_.intent == ReportRequestIntent::Build &&
        active_request_.force_rebuild &&
        strcmp(load.error, "report_store_metadata_invalid") == 0) {
        night_loader_.reset();
        return start_known_request(nullptr, now_ms);
    }

    complete_active(
        load.state == StorageBoundedFileLoadState::Cancelled
            ? OperationOutcome::cancelled() : OperationOutcome::failed(),
        ReportPlanStatus::Ready,
        ReportExecutorError::None,
        load.error[0] ? load.error : "report_store_metadata_read_failed");
    return true;
}

bool ReportEngine::start_known_request(
    const ReportSignalStoreMetadata *stored,
    uint32_t now_ms) {
    if (active_request_.intent == ReportRequestIntent::LoadMetadata) {
        const uint32_t generation = stored ? stored->view.night.generation : 0;
        complete_active(stored ? OperationOutcome::succeeded() : OperationOutcome::failed(),
                        ReportPlanStatus::Ready, ReportExecutorError::None,
                        stored ? nullptr : "report_store_metadata_missing");
        last_completion_.store_generation = generation;
        return true;
    }

    const auto *source = active_request_.sources->find(active_request_.artifact.sleep_day);
    if (source && source->unresolved_history) {
        complete_active(OperationOutcome::failed(), ReportPlanStatus::Ready,
                        ReportExecutorError::None, "report_history_time_unresolved");
        return true;
    }

    if (stored && (stored->view.night.flags & REPORT_SIGNAL_STORE_NIGHT_TIME_UNRESOLVED)) {
        active_store_generation_ = increment_generation(stored->view.night.generation);
        retained_metadata_ = {stored->metadata, stored->view};
        metadata_loader_.reset();
        char path[AC_STORAGE_PATH_MAX] = {};
        report_signal_store_night_path(stored->view.night.sleep_day, path, sizeof(path), true);
        if (metadata_loader_.start(path, ReportSignalStoreNightCodec::MaxBytes,
                                  active_store_generation_, StorageReadLane::Report) !=
            OperationAdmission::Accepted) {
            complete_active(OperationOutcome::failed(), ReportPlanStatus::Ready,
                            ReportExecutorError::None, "report_history_read_rejected");
        } else {
            phase_ = ActivePhase::ProtectingHistory;
        }
        return true;
    }

    if (!active_request_.force_rebuild && stored &&
        stored->view.night.source_revision == active_request_.artifact.source_revision) {
        const uint32_t generation = stored->view.night.generation;
        complete_active(OperationOutcome::succeeded(),
                        ReportPlanStatus::Ready,
                        ReportExecutorError::None);
        last_completion_.store_generation = generation;
        return true;
    }

    active_store_generation_ = stored
        ? increment_generation(stored->view.night.generation) : 1;
    retained_metadata_ = stored
        ? ReportSignalStoreMetadata{stored->metadata, stored->view}
        : ReportSignalStoreMetadata{};
    if (!active_request_.force_rebuild && stored &&
        stored->view.night.rejected_source_revision ==
            active_request_.artifact.source_revision) {
        return retain_incomplete_report();
    }

    // A fallback-only report can also have an append checkpoint. Keep its
    // partial historical coverage when EDF adds a later session to the night.
    const bool edf_append = source && stored &&
        (source->source_flags & NIGHT_CATALOG_SOURCE_EDF) &&
        ((stored->view.night.source_flags & NIGHT_CATALOG_SOURCE_EDF) ||
         stored->view.night.checkpoint_slot != 0);
    previous_metadata_ = !active_request_.force_rebuild && edf_append
        ? retained_metadata_ : ReportSignalStoreMetadata{};
    if (previous_metadata_.metadata) active_store_generation_ = stored->view.night.generation;
    return start_build(now_ms);
}

bool ReportEngine::protect_history(uint32_t now_ms) {
    if (metadata_loader_.status().active()) return metadata_loader_.poll();

    const auto fail = [&](const char *error) {
        complete_active(OperationOutcome::failed(), ReportPlanStatus::Ready,
                        ReportExecutorError::None, error);
        return true;
    };

    if (!history_missing_ && !history_write_.valid()) {
        const auto state = metadata_loader_.status().state;
        if (state == StorageBoundedFileLoadState::Ready) {
            const auto bytes = metadata_loader_.take_completed();
            const auto &original = retained_metadata_.metadata;
            if (!bytes || bytes->size() != original->size() ||
                memcmp(bytes->data(), original->data(), bytes->size()) != 0) {
                return fail("report_history_already_contains_other_data");
            }
        } else if (state == StorageBoundedFileLoadState::Missing) {
            history_missing_ = true;
        } else {
            return fail("report_history_read_failed");
        }
        metadata_loader_.reset();
    }

    if (history_missing_ && !history_write_.valid()) {
        char path[AC_STORAGE_PATH_MAX] = {};
        report_signal_store_night_path(active_request_.artifact.sleep_day,
                                      path, sizeof(path), true);
        StorageAtomicWriteCommand command;
        command.path = path;
        command.bytes = retained_metadata_.metadata;
        command.generation = active_store_generation_;
        command.lane = StorageAtomicWriteLane::Foreground;
        const auto submitted = history_writes_->request_write(command);
        if (submitted.admission == OperationAdmission::Busy) return false;
        if (!submitted.accepted()) return fail("report_history_write_rejected");
        history_write_ = submitted.ticket;
        return true;
    }

    if (history_write_.valid()) {
        StorageAtomicWriteCompletion completion;
        if (!history_writes_->take_completion(history_write_, completion)) return false;
        history_write_ = {};
        if (completion.outcome.disposition != OperationDisposition::Succeeded ||
            completion.bytes_written != retained_metadata_.metadata->size()) {
            return fail("report_history_write_failed");
        }
    }

    history_missing_ = false;
    retained_metadata_ = {};
    published_ = {};
    return start_build(now_ms);
}

bool ReportEngine::finish_sources_load(uint32_t now_ms) {
    sources_requested_ = false;
    const NightCatalogStoreStatus status = sources_loader_.status();
    if (status.state != NightCatalogStoreState::Ready) {
        const auto *source = active_request_.sources->find(active_request_.artifact.sleep_day);
        if (source && !(source->source_flags & NIGHT_CATALOG_SOURCE_EDF)) {
            auto indexed = NightCatalogBuilder::select_night(
                *active_request_.sources, source->sleep_day);
            if (indexed) return start_build(now_ms, std::move(indexed));
        }

        complete_active(OperationOutcome::failed(),
                        ReportPlanStatus::InvalidCatalog,
                        ReportExecutorError::None,
                        status.error[0] ? status.error
                                        : "report_sources_read_failed");
        return true;
    }

    auto sources = sources_loader_.take_snapshot();
    sources_loader_.cancel();
    const NightCatalogRecord *night = sources
        ? sources->find(active_request_.artifact.sleep_day) : nullptr;

    if (!night || sources->size() != 1 || night->sources_external) {
        complete_active(OperationOutcome::failed(),
                        ReportPlanStatus::InvalidCatalog,
                        ReportExecutorError::None,
                        "report_sources_invalid");
        return true;
    }

    const auto *current = active_request_.sources
        ? active_request_.sources->find(active_request_.artifact.sleep_day) : nullptr;

    if (!current || current->source_revision != sources_expected_revision_ ||
        current->source_flags != sources_expected_flags_) {
        complete_active(OperationOutcome::failed(),
                        ReportPlanStatus::StaleRevision,
                        ReportExecutorError::None,
                        "report_sources_index_changed");
        return true;
    }

    loaded_sources_.reset();
    loaded_sources_expected_revision_ = sources_expected_revision_;
    loaded_sources_expected_flags_ = sources_expected_flags_;
    if (night->source_revision != active_request_.artifact.source_revision) {
        catalog_replacement_ = std::move(sources);
        phase_ = ActivePhase::WaitingForCatalog;
        return true;
    }

    if (night->source_flags != current->source_flags) {
        loaded_sources_ = sources;
    }

    return start_build(now_ms, std::move(sources));
}

bool ReportEngine::start_build(
    uint32_t now_ms,
    std::shared_ptr<const NightCatalog> sources) {
    if (!source_current(active_request_.artifact)) {
        complete_active(OperationOutcome::failed(),
                        ReportPlanStatus::StaleRevision,
                        ReportExecutorError::None,
                        "report_source_revision_stale");
        return true;
    }

    if (!sources) {
        const auto &owner = active_request_.sources;
        const auto *night = owner->find(active_request_.artifact.sleep_day);
        if (night->sources_external) {
            const OperationAdmission admitted = sources_loader_.request_load_night(
                *night, active_request_.ticket.generation,
                read_lane(active_request_.priority));

            if (admitted == OperationAdmission::Rejected) {
                complete_active(OperationOutcome::failed(),
                                ReportPlanStatus::InvalidCatalog,
                                ReportExecutorError::None,
                                "report_sources_read_rejected");
                return true;
            }

            sources_requested_ = admitted == OperationAdmission::Accepted;
            if (sources_requested_) {
                sources_expected_revision_ = night->source_revision;
                sources_expected_flags_ = night->source_flags;
            }
            phase_ = ActivePhase::LoadingSources;
            return sources_requested_;
        }

        sources = owner->size() == 1 ? owner
            : NightCatalogBuilder::select_night(*owner, night->sleep_day);

        if (!sources) {
            if (retry_active(now_ms, PLAN_RETRY_DELAY_MS)) return true;

            complete_active(OperationOutcome::failed(),
                            ReportPlanStatus::AllocationFailed,
                            ReportExecutorError::None);
            return true;
        }
    }

    const auto *source_night = sources->find(active_request_.artifact.sleep_day);
    if (!(source_night->source_flags & (NIGHT_CATALOG_SOURCE_EDF |
                                       NIGHT_CATALOG_SOURCE_TIME_CONFLICT)) &&
        !fallback_checked_) {
        char path[AC_STORAGE_PATH_MAX] = {};
        metadata_loader_.reset();
        if (!report_fallback_artifact_path(source_night->sleep_day, path,
                                           sizeof(path)) ||
            metadata_loader_.start(
                path, ReportFallbackArtifactCodec::MaxMetadataBytes,
                active_request_.ticket.generation,
                read_lane(active_request_.priority)) != OperationAdmission::Accepted) {
            complete_active(OperationOutcome::failed(), ReportPlanStatus::InvalidCatalog,
                            ReportExecutorError::None, "report_fallback_read_rejected");
            return true;
        }

        build_sources_ = std::move(sources);
        phase_ = ActivePhase::LoadingFallbackMetadata;
        return true;
    }

    ReportPlanRequest plan_request;
    plan_request.artifact = active_request_.artifact;
    plan_request.signal_mask = report_signal_mask_all();
    plan_request.event_mask = REPORT_EVENT_ALL;

    ReportPlanResult planned = ReportPlanner::build(
        plan_request, std::move(sources));

    if (!planned.ready()) {
        if (planned.status == ReportPlanStatus::AllocationFailed &&
            retry_active(now_ms, PLAN_RETRY_DELAY_MS)) {
            return true;
        }

        complete_active(OperationOutcome::failed(),
                        planned.status,
                        ReportExecutorError::None);
        return true;
    }

    active_plan_ = std::move(planned.plan);
    if (previous_metadata_.metadata) {
        const auto &previous = previous_metadata_.view;
        bool append =
            previous.night.day_start_ms == active_plan_->night().day_start_ms &&
            previous.night.day_end_ms == active_plan_->night().day_end_ms &&
            previous.night.session_count <= active_plan_->session_count();

        for (size_t i = 0; append && i < previous.night.session_count; ++i) {
            NightCatalogTimeRange old_session;
            append = previous.session(i, old_session);
            const auto &current = active_plan_->session(i)->output_window;
            append = append && old_session.start_ms == current.start_ms &&
                (old_session.end_ms == current.end_ms ||
                 (i + 1 == previous.night.session_count &&
                  old_session.end_ms < current.end_ms));
        }

        if (!append) {
            previous_metadata_ = {};
            active_store_generation_ = increment_generation(
                active_store_generation_);
        }
    }

    if (retained_metadata_.metadata && !previous_metadata_.metadata) {
        if (loses_populated_source(retained_metadata_.view, *active_plan_)) {
            // Partial coverage is checked sample by sample before publication;
            // a completely absent source cannot preserve a populated signal.
            return retain_incomplete_report();
        }
    }

    if (active_plan_->fallback_acquisition_allowed() &&
        (active_plan_->acquirable_signal_mask() != 0 ||
         active_plan_->missing_event_mask() != 0)) {
        // Historical prebuild waits for retention bounds. A requested night
        // can ask for its own session even before that probe has finished.
        if (active_request_.priority == ReportRequestPriority::Idle &&
            !spool_availability_complete_) {
            complete_active(OperationOutcome::cancelled(),
                            ReportPlanStatus::Ready,
                            ReportExecutorError::None,
                            "report_spool_availability_pending");
            return true;
        }

        const OperationAdmission admitted = fallback_acquisition_.start(
            active_plan_,
            active_request_.ticket.generation,
            read_lane(active_request_.priority),
            write_lane(active_request_.priority),
            spool_availability_);
        phase_ = ActivePhase::AcquiringFallback;
        if (admitted != OperationAdmission::Accepted) {
            const ReportFallbackAcquisitionStatus status =
                fallback_acquisition_.status();
            complete_active(OperationOutcome::failed(),
                            ReportPlanStatus::Ready,
                            ReportExecutorError::None,
                            status.error[0]
                                ? status.error
                                : "fallback_acquisition_rejected");
            return true;
        }

        return true;
    }

    return materialize_plan(now_ms);
}

bool ReportEngine::materialize_plan(uint32_t now_ms) {
    if (defer_build_for_low_space()) return true;

    if (previous_metadata_.metadata) {
        const auto &previous = previous_metadata_.view;

        if (previous.night.checkpoint_slot) {
            char path[AC_STORAGE_PATH_MAX] = {};
            metadata_loader_.reset();

            if (!report_build_checkpoint_path(
                    previous.night.sleep_day, previous.night.generation,
                    previous.night.checkpoint_slot, path, sizeof(path)) ||
                metadata_loader_.start(
                    path, ReportBuildCheckpointCodec::MaxBytes,
                    active_request_.ticket.generation,
                    read_lane(active_request_.priority)) !=
                    OperationAdmission::Accepted) {
                complete_active(OperationOutcome::failed(),
                                ReportPlanStatus::Ready,
                                ReportExecutorError::None,
                                "report_checkpoint_read_rejected");
                return true;
            }

            phase_ = ActivePhase::LoadingCheckpoint;
            return true;
        }
    }

    return start_execution(now_ms);
}

bool ReportEngine::finish_checkpoint_load() {
    const auto load = metadata_loader_.status();
    if (load.state != StorageBoundedFileLoadState::Ready) {
        complete_active(OperationOutcome::failed(), ReportPlanStatus::Ready,
                        ReportExecutorError::None,
                        load.error[0] ? load.error : "report_checkpoint_missing");
        return true;
    }

    previous_checkpoint_.bytes = metadata_loader_.take_completed();
    const auto &bytes = previous_checkpoint_.bytes;
    auto &checkpoint = previous_checkpoint_.view;
    const auto &previous = previous_metadata_.view.night;

    if (!bytes || !ReportBuildCheckpointCodec::decode(
            bytes->data(), bytes->size(), checkpoint) ||
        !previous_metadata_.metadata ||
        checkpoint.sleep_day != previous.sleep_day ||
        checkpoint.generation != previous.generation ||
        checkpoint.source_revision != previous.source_revision ||
        checkpoint.track_count != previous.track_count) {
        complete_active(OperationOutcome::failed(), ReportPlanStatus::Ready,
                        ReportExecutorError::None, "report_checkpoint_invalid");
        return true;
    }

    metadata_loader_.reset();
    char path[AC_STORAGE_PATH_MAX];
    if (!ReportSessionStatistics::path(previous, path, sizeof(path)) ||
        metadata_loader_.start(path, ReportSessionStatistics::MaxBytes,
            active_request_.ticket.generation, read_lane(active_request_.priority), true)
                != OperationAdmission::Accepted) {
        complete_active(OperationOutcome::failed(), ReportPlanStatus::Ready,
                        ReportExecutorError::None, "report_session_statistics_read_rejected");
        return true;
    }

    phase_ = ActivePhase::LoadingSessionStatistics;
    return true;
}

bool ReportEngine::finish_session_statistics_load(uint32_t now_ms) {
    const auto load = metadata_loader_.status();
    previous_sessions_.bytes = metadata_loader_.take_completed();
    metadata_loader_.reset();
    if (previous_sessions_ && ReportSessionStatistics::resumable(
            *previous_sessions_.bytes, previous_metadata_.view.night,
            previous_checkpoint_.view.closed_before_ms)) {
        return start_execution(now_ms);
    }

    previous_sessions_.reset();
    if (load.state != StorageBoundedFileLoadState::Ready &&
        load.state != StorageBoundedFileLoadState::Missing &&
        strcmp(load.error, "storage_file_size_invalid") != 0) {
        complete_active(OperationOutcome::failed(), ReportPlanStatus::Ready,
                        ReportExecutorError::None, load.error);
        return true;
    }

    // Legacy caches pooled the tail with history. Reconstruct once, before
    // any append writes, using the same bounded reader as historical queries.
    session_reader_.reset(new (std::nothrow) ReportSessionStatisticsReader(*read_port_));
    if (!session_reader_ || !session_reader_->start(
            previous_metadata_, previous_checkpoint_.view.closed_before_ms)) {
        complete_active(OperationOutcome::failed(), ReportPlanStatus::Ready,
                        ReportExecutorError::None, "report_session_statistics_alloc");
        return true;
    }

    phase_ = ActivePhase::RecoveringSessionStatistics;
    return true;
}

bool ReportEngine::recover_session_statistics(uint32_t now_ms) {
    const bool worked = session_reader_->poll();
    if (session_reader_->active()) return worked;
    if (session_reader_->error()[0]) {
        complete_active(OperationOutcome::failed(), ReportPlanStatus::Ready,
                        ReportExecutorError::None, session_reader_->error());
        return true;
    }

    previous_sessions_ = session_reader_->take_completed();
    session_reader_.reset();
    return start_execution(now_ms);
}

bool ReportEngine::finish_fallback_metadata_load(uint32_t now_ms) {
    const auto load = metadata_loader_.status();
    const auto *night = build_sources_->find(active_request_.artifact.sleep_day);
    if (load.state == StorageBoundedFileLoadState::Failed) {
        complete_active(OperationOutcome::failed(), ReportPlanStatus::InvalidCatalog,
                        ReportExecutorError::None, load.error);
        return true;
    }

    if (load.state == StorageBoundedFileLoadState::Missing &&
        !night->sources_external && night->fallback_file_count == 0) {
        fallback_checked_ = true;
        metadata_loader_.reset();
        return start_build(now_ms, std::move(build_sources_));
    }

    const auto bytes = metadata_loader_.take_completed();
    ReportFallbackArtifactView view;
    if (load.state != StorageBoundedFileLoadState::Ready || !bytes ||
        !ReportFallbackArtifactCodec::decode_metadata(bytes->data(), bytes->size(), view) ||
        view.info.sleep_day != night->sleep_day ||
        view.info.total_bytes != load.file_size) {
        complete_active(OperationOutcome::failed(), ReportPlanStatus::InvalidCatalog,
                        ReportExecutorError::None, "report_local_fallback_unavailable");
        return true;
    }

    char path[AC_STORAGE_PATH_MAX] = {};
    if (!(night->source_flags & NIGHT_CATALOG_SOURCE_SPOOL_FALLBACK) && view.redundant_for(*build_sources_)) {
        // A committed removal can precede physical cleanup on this mount.
        fallback_checked_ = true;
        metadata_loader_.reset();
        return start_build(now_ms, std::move(build_sources_));
    }

    report_fallback_artifact_path(night->sleep_day, path, sizeof(path));
    const auto restored = NightCatalogBuilder::restore_fallback(
        *build_sources_, path, view, static_cast<int64_t>(load.modified));
    if (!restored) {
        complete_active(OperationOutcome::failed(), ReportPlanStatus::InvalidCatalog,
                        ReportExecutorError::None, "report_fallback_clock_or_sessions_changed");
        return true;
    }

    fallback_checked_ = true;
    metadata_loader_.reset();
    if (restored->record(0)->source_revision != night->source_revision ||
        night->sources_external) {
        catalog_replacement_ = restored;
        build_sources_.reset();
        phase_ = ActivePhase::WaitingForCatalog;
        return true;
    }

    build_sources_.reset();
    return start_build(now_ms, restored);
}

bool ReportEngine::defer_build_for_low_space() {
    if (!storage_low_space_ || active_request_.force_rebuild) return false;

    // The owner retries on capacity recovery, not on the ordinary error timer.
    complete_active(OperationOutcome::cancelled(), ReportPlanStatus::Ready,
                    ReportExecutorError::None, "report_storage_low_space");
    return true;
}

bool ReportEngine::start_execution(uint32_t now_ms) {
    if (defer_build_for_low_space()) return true;

    std::shared_ptr<const ReportReadPlan> execution_plan = active_plan_;
    if (previous_checkpoint_.bytes) {
        const auto &checkpoint = previous_checkpoint_.view;
        const auto &previous = previous_metadata_.view;

        const auto progress = LargeByteBuffer::slice(
            previous_checkpoint_.bytes,
            checkpoint.progress - previous_checkpoint_.bytes->data(),
            checkpoint.progress_size);
        if (!progress) {
            complete_active(OperationOutcome::failed(),
                            ReportPlanStatus::AllocationFailed,
                            ReportExecutorError::None,
                            "report_checkpoint_progress_allocation_failed");
            return true;
        }
        ReportPlanResult resumed = ReportPlanner::resume(active_plan_, progress);

        if (resumed.status == ReportPlanStatus::InvalidCatalog) {
            // Source layout or historical coverage changed, not a tail append.
            if (loses_populated_source(previous, *active_plan_)) {
                return retain_incomplete_report();
            }

            previous_metadata_ = {};
            previous_checkpoint_ = {};
            previous_sessions_.reset();
            active_store_generation_ = increment_generation(
                active_store_generation_);
        } else if (!resumed.ready()) {
            complete_active(OperationOutcome::failed(), resumed.status,
                            ReportExecutorError::None,
                            "report_checkpoint_resume_failed");
            return true;
        } else {
            execution_plan = std::move(resumed.plan);
        }
    }

    if (!builder_.begin_build(
            active_request_, *active_plan_, active_store_generation_,
            previous_metadata_, previous_checkpoint_, execution_plan,
            std::move(previous_sessions_))) {
        const char *reason = builder_.failure_reason();
        builder_.discard_build();
        complete_active(OperationOutcome::failed(),
                        ReportPlanStatus::Ready,
                        ReportExecutorError::SinkRejected,
                        reason ? reason : "report_signal_store_begin_failed");
        return true;
    }

    const OperationAdmission admitted = executor_.start(
        execution_plan, builder_, active_request_.ticket.generation);
    if (admitted != OperationAdmission::Accepted) {
        const ReportExecutorError error = executor_.status().error;
        builder_.discard_build();
        if (error == ReportExecutorError::AllocationFailed &&
            retry_active(now_ms, PLAN_RETRY_DELAY_MS)) {
            return true;
        }

        complete_active(OperationOutcome::failed(),
                        ReportPlanStatus::Ready,
                        error);
        return true;
    }

    phase_ = ActivePhase::Executing;
    if (executor_.status().terminal()) return finish_execution(now_ms);
    return true;
}

bool ReportEngine::finish_fallback_acquisition(uint32_t now_ms) {
    const ReportFallbackAcquisitionStatus status =
        fallback_acquisition_.status();
    if (clear_after_fallback_cancel_) {
        clear_after_fallback_cancel_ = false;
        reset_active();
        last_completion_ = {};
        return true;
    }

    if (status.state == ReportFallbackAcquisitionState::Ready) {
        if (!status.replacement_identity) return materialize_plan(now_ms);
        char path[AC_STORAGE_PATH_MAX] = {};
        report_fallback_artifact_path(active_request_.artifact.sleep_day,
                                     path, sizeof(path));
        catalog_replacement_ = NightCatalogBuilder::restore_fallback(
            active_plan_->catalog(), path, fallback_acquisition_.replacement_view());
        if (!catalog_replacement_) {
            complete_active(OperationOutcome::failed(), ReportPlanStatus::InvalidCatalog,
                            ReportExecutorError::None, "fallback_catalog_replace_failed");
            return true;
        }
        active_plan_.reset();
        phase_ = ActivePhase::WaitingForCatalog;
        return true;
    }

    if (status.state == ReportFallbackAcquisitionState::Cancelled) {
        complete_active(OperationOutcome::cancelled(),
                        ReportPlanStatus::Ready,
                        ReportExecutorError::None);
        return true;
    }

    complete_active(OperationOutcome::failed(),
                    ReportPlanStatus::Ready,
                    ReportExecutorError::None,
                    status.error[0]
                        ? status.error
                        : "fallback_acquisition_failed",
                    status.source);
    return true;
}

bool ReportEngine::finish_execution(uint32_t now_ms) {
    const ReportExecutorStatus status = executor_.status();
    if (status.state == ReportExecutorState::Complete) {
        bool builder_progressed = false;
        const bool finished = builder_.finish_build(&builder_progressed);
        if (!finished && !builder_.failure_reason()) return builder_progressed;

        std::shared_ptr<ReportSignalStoreBundle> bundle =
            finished ? builder_.take_completed() : nullptr;
        if (!finished || !bundle) {
            const char *reason = builder_.failure_reason();
            builder_.discard_build();
            complete_active(OperationOutcome::failed(),
                            ReportPlanStatus::Ready,
                            ReportExecutorError::SinkRejected,
                            reason ? reason
                                   : "report_signal_store_assembly_failed");
            return true;
        }

        const uint32_t protected_signals = previous_metadata_.metadata ? 0 :
            active_plan_->missing_required_signal_mask() |
                active_plan_->missing_optional_signal_mask();

        const OperationAdmission admitted = store_.start(
            std::move(bundle),
            active_request_.ticket.generation,
            write_lane(active_request_.priority),
            retained_metadata_, protected_signals);
        if (admitted != OperationAdmission::Accepted) {
            complete_active(OperationOutcome::failed(),
                            ReportPlanStatus::Ready,
                            ReportExecutorError::None,
                            "report_signal_store_publish_rejected");
            return true;
        }

        executor_.reset();
        active_plan_.reset();
        phase_ = ActivePhase::Publishing;
        return true;
    }

    const char *failure_reason =
        status.error == ReportExecutorError::SinkRejected
            ? builder_.failure_reason()
            : executor_.storage_error();
    builder_.discard_build();

    if (status.state == ReportExecutorState::Cancelled) {
        complete_active(OperationOutcome::cancelled(),
                        ReportPlanStatus::Ready,
                        ReportExecutorError::None);
        return true;
    }

    if (status.error == ReportExecutorError::StorageRejected &&
        retry_active(now_ms, PLAN_RETRY_DELAY_MS)) {
        return true;
    }

    complete_active(OperationOutcome::failed(),
                    ReportPlanStatus::Ready,
                    status.error,
                    failure_reason);
    return true;
}

bool ReportEngine::retain_incomplete_report() {
    if (retained_metadata_.view.night.rejected_source_revision ==
        active_request_.artifact.source_revision) {
        complete_active(OperationOutcome::failed(), ReportPlanStatus::InvalidCatalog,
                        ReportExecutorError::None,
                        "report_source_changed_incomplete");
        return true;
    }

    auto metadata = ReportSignalStoreNightCodec::reject_revision(
        retained_metadata_, active_request_.artifact.source_revision);
    if (!metadata.metadata) {
        complete_active(OperationOutcome::failed(), ReportPlanStatus::AllocationFailed,
                        ReportExecutorError::None,
                        "report_store_metadata_allocation_failed");
        return true;
    }

    const auto admitted = store_.start_metadata(
        std::move(metadata), active_request_.ticket.generation,
        write_lane(active_request_.priority));
    if (admitted != OperationAdmission::Accepted) {
        complete_active(OperationOutcome::failed(), ReportPlanStatus::Ready,
                        ReportExecutorError::None,
                        store_.status().error[0] ? store_.status().error
                                                : "report_store_metadata_write_rejected");
        return true;
    }

    phase_ = ActivePhase::Publishing;
    return true;
}

bool ReportEngine::finish_publication() {
    const ReportSignalStoreStatus status = store_.status();
    if (status.state == ReportSignalStoreState::Failed &&
        strcmp(status.error, "report_source_changed_incomplete") == 0) {
        store_.reset();
        return retain_incomplete_report();
    }

    if (status.state == ReportSignalStoreState::Ready) {
        auto metadata = store_.take_published_metadata();
        if (!metadata.metadata) {
            complete_active(OperationOutcome::failed(),
                            ReportPlanStatus::Ready,
                            ReportExecutorError::None,
                            "report_signal_store_publish_missing");
            return true;
        }

        const uint32_t generation = metadata.view.night.generation;
        const bool retained = metadata.view.night.rejected_source_revision ==
            active_request_.artifact.source_revision;
        published_ = std::move(metadata);
        complete_active(retained ? OperationOutcome::failed() : OperationOutcome::succeeded(),
                        retained ? ReportPlanStatus::InvalidCatalog : ReportPlanStatus::Ready,
                        ReportExecutorError::None,
                        retained ? "report_source_changed_incomplete" : nullptr);
        last_completion_.store_generation = generation;
        return true;
    }

    if (status.state == ReportSignalStoreState::Cancelled) {
        complete_active(OperationOutcome::cancelled(),
                        ReportPlanStatus::Ready,
                        ReportExecutorError::None);
        return true;
    }

    complete_active(OperationOutcome::failed(),
                    ReportPlanStatus::Ready,
                    ReportExecutorError::None,
                    status.error[0]
                        ? status.error
                        : "report_signal_store_publish_failed");
    return true;
}

bool ReportEngine::retry_active(uint32_t now_ms, uint32_t delay_ms) {
    const OperationOutcome outcome = queue_.retry(
        active_request_, now_ms, delay_ms, PLAN_RETRY_LIMIT);
    if (!outcome.should_retry()) return false;

    reset_active();
    return true;
}

void ReportEngine::cancel_active_work() {
    switch (phase_) {
        case ActivePhase::ProtectingHistory:
            if (history_write_.valid()) history_writes_->abandon(history_write_);
            history_write_ = {};
            metadata_loader_.cancel();
            complete_active(OperationOutcome::cancelled(), ReportPlanStatus::Ready,
                            ReportExecutorError::None);
            break;
        case ActivePhase::LoadingSources:
            sources_loader_.cancel();
            complete_active(OperationOutcome::cancelled(),
                            ReportPlanStatus::Ready,
                            ReportExecutorError::None);
            break;
        case ActivePhase::LoadingMetadata:
            night_loader_.cancel();
            complete_active(OperationOutcome::cancelled(), ReportPlanStatus::Ready,
                            ReportExecutorError::None);
            break;
        case ActivePhase::LoadingFallbackMetadata:
        case ActivePhase::LoadingCheckpoint:
        case ActivePhase::LoadingSessionStatistics:
        case ActivePhase::RecoveringSessionStatistics:
            metadata_loader_.cancel();
            complete_active(OperationOutcome::cancelled(),
                            ReportPlanStatus::Ready,
                            ReportExecutorError::None);
            break;
        case ActivePhase::AcquiringFallback:
            fallback_acquisition_.cancel();
            break;
        case ActivePhase::WaitingForCatalog:
            complete_active(OperationOutcome::cancelled(),
                            ReportPlanStatus::Ready,
                            ReportExecutorError::None);
            break;
        case ActivePhase::Executing:
            executor_.cancel();
            // EDF reads may be complete while the builder is still writing.
            complete_active(OperationOutcome::cancelled(),
                            ReportPlanStatus::Ready,
                            ReportExecutorError::None);
            break;
        case ActivePhase::Publishing:
            store_.cancel();
            break;
        case ActivePhase::Idle:
            break;
    }
}

void ReportEngine::complete_active(OperationOutcome outcome,
                                   ReportPlanStatus plan_status,
                                   ReportExecutorError executor_error,
                                   const char *error,
                                   ReportSourceId fallback_source) {
    last_completion_.request = active_request_;
    last_completion_.request.sources.reset();
    last_completion_.outcome = outcome;
    last_completion_.plan_status = plan_status;
    last_completion_.executor_error = executor_error;
    last_completion_.fallback_source = fallback_source;
    last_completion_.source_preservation_failed =
        outcome.disposition == OperationDisposition::Failed &&
        (phase_ == ActivePhase::AcquiringFallback ||
         phase_ == ActivePhase::WaitingForCatalog);
    copy_cstr(last_completion_.error,
              sizeof(last_completion_.error),
              completion_error(outcome,
                               plan_status,
                               executor_error,
                               error));
    reset_active();
}

void ReportEngine::reset_active() {
    if (history_write_.valid()) history_writes_->abandon(history_write_);
    history_write_ = {};
    history_missing_ = false;
    night_loader_.reset();
    metadata_loader_.reset();
    (void)sources_loader_.take_snapshot();
    sources_loader_.cancel();
    sources_requested_ = false;
    sources_expected_revision_ = {};
    sources_expected_flags_ = 0;
    fallback_checked_ = false;
    build_sources_.reset();
    catalog_replacement_.reset();

    executor_.reset();
    builder_.discard_build();
    store_.reset();
    store_.release_write_handles();
    fallback_acquisition_.reset();
    active_plan_.reset();
    active_request_ = {};
    active_store_generation_ = 0;
    previous_metadata_ = {};
    retained_metadata_ = {};
    previous_checkpoint_ = {};
    previous_sessions_.reset();
    session_reader_.reset();
    phase_ = ActivePhase::Idle;
    clear_after_fallback_cancel_ = false;
}

}  // namespace aircannect
