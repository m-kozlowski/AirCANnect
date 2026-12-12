#pragma once

#include <memory>
#include <stddef.h>
#include <stdint.h>

#include "night_catalog_store_service.h"
#include "report_executor.h"
#include "report_fallback_acquisition_service.h"
#include "report_planner.h"
#include "report_request_queue.h"
#include "report_signal_store_builder.h"
#include "report_signal_store_catalog.h"
#include "report_signal_store_metadata_loader.h"
#include "report_signal_store_service.h"
#include "report_session_statistics.h"
#include "report_spool_availability.h"
#include "storage_bounded_file_loader.h"

namespace aircannect {

enum class ReportEngineState : uint8_t {
    Idle,
    Queued,
    WaitingForCatalog,
    AcquiringFallback,
    Executing,
    Publishing,
};

struct ReportEngineCompletion {
    ReportArtifactRequest request;
    OperationOutcome outcome = OperationOutcome::failed();
    ReportPlanStatus plan_status = ReportPlanStatus::InvalidRequest;
    ReportExecutorError executor_error = ReportExecutorError::None;
    ReportSourceId fallback_source = ReportSourceId::Summary;
    uint32_t store_generation = 0;
    bool source_preservation_failed = false;
    char error[AC_STORAGE_ERROR_MAX] = {};

    bool valid() const { return request.ticket.valid(); }
    // Rebuild declined before replacing report data; metadata records the refusal.
    bool retained_for_missing_sources() const;
    bool deferred_for_low_space() const;
};

struct ReportEngineStatus {
    ReportEngineState state = ReportEngineState::Idle;
    size_t queued = 0;
    bool foreground_active = false;
    ReportArtifactRequest active_request;
    ReportFallbackAcquisitionStatus fallback;
    ReportExecutorStatus executor;
    ReportSignalStoreStatus store;
    ReportEngineCompletion last_completion;
};

class ReportEngine {
public:
    ReportEngine(ReportArtifactRequest *queue_slots, size_t queue_capacity);

    ReportEngine(const ReportEngine &) = delete;
    ReportEngine &operator=(const ReportEngine &) = delete;

    void begin(StorageReadPort &read_port,
               StorageAtomicWritePort &write_port,
               ReportSpoolPort &spool_port,
               StorageRangeWritePort &range_write_port);

    void publish_catalog(std::shared_ptr<const NightCatalog> catalog);
    // A read lease supplies future requests without invalidating active work.
    void use_month(std::shared_ptr<const NightCatalog> month) { catalog_ = std::move(month); }
    void publish_date(SleepDayId day, std::shared_ptr<const NightCatalog> month);
    void publish_store_catalog(
        std::shared_ptr<const ReportSignalStoreCatalog> catalog);
    void publish_spool_availability(
        const ReportSpoolAvailability &availability,
        bool complete);
    void publish_storage_low_space(bool low_space);
    bool catalog_update_required() const;
    std::shared_ptr<const NightCatalog> catalog_replacement() const;
    void catalog_update_failed(const char *error);

    ReportRequestEnqueueResult request(
        const ReportArtifactKey &artifact,
        ReportRequestPriority priority,
        uint32_t generation,
        bool force_rebuild = false,
        ReportRequestIntent intent = ReportRequestIntent::Build);
    size_t cancel_background();
    void clear();

    bool poll(uint32_t now_ms, size_t record_budget = 1);
    bool building_signals() const {
        return phase_ == ActivePhase::Executing || phase_ == ActivePhase::Publishing;
    }
    OperationTicket storage_wait() const;
    bool idle() const { return phase_ == ActivePhase::Idle && queue_.size() == 0; }
    bool foreground_active() const;
    ReportEngineState state() const;
    ReportExecutorStatus execution_progress() const { return executor_.status(); }
    const ReportEngineCompletion &last_completion() const { return last_completion_; }
    ReportEngineStatus status() const;
    ReportSignalStoreCatalogInput take_published();

    // Owner recovery must still match the index contract captured at admission.
    std::shared_ptr<const NightCatalog> take_loaded_sources(
        SourceRevision &expected_revision,
        uint8_t &expected_source_flags);

private:
    void check_active_source(std::shared_ptr<const NightCatalog> sources);
    enum class ActivePhase : uint8_t {
        Idle,
        LoadingMetadata,
        ProtectingHistory,
        LoadingSources,
        LoadingFallbackMetadata,
        LoadingCheckpoint,
        LoadingSessionStatistics,
        RecoveringSessionStatistics,
        AcquiringFallback,
        WaitingForCatalog,
        Executing,
        Publishing,
    };

    bool source_current(const ReportArtifactKey &artifact) const;
    bool start_next(uint32_t now_ms);
    bool start_request(ReportArtifactRequest request, uint32_t now_ms);
    bool finish_metadata_load(uint32_t now_ms);
    bool protect_history(uint32_t now_ms);
    bool start_known_request(const ReportSignalStoreMetadata *stored,
                             uint32_t now_ms);
    bool finish_sources_load(uint32_t now_ms);
    bool finish_fallback_metadata_load(uint32_t now_ms);
    bool start_build(uint32_t now_ms,
                     std::shared_ptr<const NightCatalog> sources = {});
    bool finish_checkpoint_load();
    bool finish_session_statistics_load(uint32_t now_ms);
    bool recover_session_statistics(uint32_t now_ms);
    bool start_execution(uint32_t now_ms);
    bool defer_build_for_low_space();
    bool finish_fallback_acquisition(uint32_t now_ms);
    bool materialize_plan(uint32_t now_ms);
    bool finish_execution(uint32_t now_ms);
    bool finish_publication();
    bool retain_incomplete_report();
    bool retry_active(uint32_t now_ms, uint32_t delay_ms);
    void cancel_active_work();
    void complete_active(OperationOutcome outcome,
                         ReportPlanStatus plan_status,
                         ReportExecutorError executor_error,
                         const char *error = nullptr,
                         ReportSourceId fallback_source =
                             ReportSourceId::Summary);
    void reset_active();

    ReportRequestQueue queue_;
    ReportFallbackAcquisitionService fallback_acquisition_;
    ReportExecutor executor_;
    ReportSignalStoreBuilder builder_;
    ReportSignalStoreService store_;

    StorageBoundedFileLoader metadata_loader_;
    ReportSignalStoreMetadataLoader night_loader_;
    StorageAtomicWritePort *history_writes_ = nullptr;
    OperationTicket history_write_;
    bool history_missing_ = false;
    ReportSignalStoreMetadata previous_metadata_;
    ReportSignalStoreMetadata retained_metadata_;
    ReportBuildCheckpointInput previous_checkpoint_;

    StorageReadPort *read_port_ = nullptr;
    StorageWritePayload previous_sessions_;
    std::unique_ptr<ReportSessionStatisticsReader> session_reader_;

    NightCatalogStoreService sources_loader_;
    SourceRevision sources_expected_revision_;
    uint8_t sources_expected_flags_ = 0;
    bool sources_requested_ = false;
    bool fallback_checked_ = false;
    std::shared_ptr<const NightCatalog> build_sources_;
    std::shared_ptr<const NightCatalog> catalog_replacement_;

    std::shared_ptr<const NightCatalog> loaded_sources_;
    SourceRevision loaded_sources_expected_revision_;
    uint8_t loaded_sources_expected_flags_ = 0;

    std::shared_ptr<const NightCatalog> catalog_;
    std::shared_ptr<const ReportSignalStoreCatalog> store_catalog_;
    ReportSpoolAvailability spool_availability_;
    bool spool_availability_complete_ = false;
    bool storage_low_space_ = false;
    std::shared_ptr<const ReportReadPlan> active_plan_;
    ReportArtifactRequest active_request_;
    ReportEngineCompletion last_completion_;
    ReportSignalStoreCatalogInput published_;
    uint32_t active_store_generation_ = 0;
    ActivePhase phase_ = ActivePhase::Idle;
    bool clear_after_fallback_cancel_ = false;
};

}  // namespace aircannect
