#pragma once

#include <atomic>
#include <memory>
#include <stddef.h>
#include <stdint.h>

#include "board_report.h"
#include "edf_session_metadata.h"
#include "night_catalog_refresh_service.h"
#include "night_catalog_store_service.h"
#include "report_catalog_json.h"
#include "report_period.h"
#include "report_date_repair.h"
#include "report_engine.h"
#include "report_signal_store.h"
#include "report_signal_store_catalog.h"
#include "report_signal_store_catalog_service.h"
#include "report_source_change.h"
#include "report_summary_acquisition.h"
#include "summary_archive.h"
#include "runtime_snapshots.h"

namespace aircannect {

class StorageStatusPort;
class StorageDeletePort;

constexpr bool report_work_batch_can_continue(size_t steps, uint32_t elapsed_us) {
    return steps < AC_REPORT_TASK_BATCH_STEPS &&
           elapsed_us < AC_REPORT_TASK_BATCH_US;
}

enum class ReportTaskState : uint8_t {
    Stopped,
    LoadingCatalog,
    Idle,
    RefreshingCatalog,
    Queued,
    Building,
    Publishing,
    RepairingDates,
};

enum class ReportTaskCondition : uint8_t {
    Stopped,
    Working,
    Waiting,
    Complete,
    Failed,
};

enum class ReportTaskOperation : uint8_t {
    None,
    LoadingCatalog,
    LoadingStoreCatalog,
    RefreshingCatalog,
    CheckingSpools,
    Building,
    Publishing,
    SavingCatalog,
    RepairingDates,
};

enum class ReportTaskWaitReason : uint8_t {
    None,
    Startup,
    Queue,
    Catalog,
    Retry,
    Therapy,
    RealtimeStream,
    ForegroundRequest,
    Ota,
    Export,
    As11Unavailable,
    StorageUnavailable,
    StorageLowSpace,
};

const char *report_wait_reason_name(ReportTaskWaitReason reason);

struct ReportTaskOperationalSnapshot {
    ReportTaskCondition condition = ReportTaskCondition::Stopped;
    ReportTaskOperation operation = ReportTaskOperation::None;
    ReportTaskWaitReason wait_reason = ReportTaskWaitReason::None;
    SleepDayId sleep_day;
    size_t catalog_nights = 0;
    size_t materialized_nights = 0;
    uint32_t preserved_source_nights = 0;
    uint32_t retry_in_ms = 0;
    char error[AC_STORAGE_ERROR_MAX] = {};
    char warning[AC_STORAGE_ERROR_MAX] = {};
};

struct ReportTaskControlSnapshot {
    bool initialized = false;
    bool task_started = false;
    ReportTaskState state = ReportTaskState::Stopped;
    uint32_t catalog_generation = 0;
    uint32_t durable_catalog_generation = 0;
    bool foreground_active = false;
    bool background_active = false;
    bool post_therapy_settle_pending = false;
    bool builds_deferred = false;
    NightCatalogRefreshState catalog_refresh_state =
        NightCatalogRefreshState::Idle;
    uint32_t catalog_refresh_generation = 0;
    bool catalog_refresh_retryable = false;
};

// Optional receipt for a caller polling one page. Other requests cannot
// overwrite its terminal error between console polls.
struct ReportMonthRead {
    using Signal = std::atomic<const char *>;
    std::shared_ptr<Signal> signal;
    const char *error = nullptr;
};

struct ReportTaskFailure {
    char operation[32] = {};
    SleepDayId sleep_day;
    char error[AC_STORAGE_ERROR_MAX] = {};
    uint32_t occurred_ms = 0;
    uint32_t retry_ms = 0;
};

struct ReportTaskDiagnosticSnapshot {
    SummaryArchiveStatus summary_archive;
    uint32_t summary_archive_drops = 0;
    uint32_t summary_archive_retries = 0;
    uint32_t summary_permanent_drops = 0;
    char summary_last_rejection[AC_STORAGE_ERROR_MAX] = {};
    ReportDateRepairStatus date_repair;
    ReportTaskWaitReason date_repair_wait_reason = ReportTaskWaitReason::None;
    uint32_t date_repair_request_generation = 0;
    bool date_repair_request_rejected = false;
    bool task_started = false;
    ReportTaskState state = ReportTaskState::Stopped;
    size_t commands_queued = 0;
    size_t catalog_nights = 0;
    size_t materialized_nights = 0;
    uint32_t command_drops = 0;
    uint32_t command_failures = 0;
    ReportTaskFailure last_failure;
    uint32_t catalog_generation = 0;
    uint32_t durable_catalog_generation = 0;
    bool foreground_active = false;
    bool background_active = false;
    bool background_suspended = false;

    ReportEngineState engine_state = ReportEngineState::Idle;
    size_t engine_queued = 0;
    SleepDayId engine_sleep_day;
    ReportExecutorState executor_state = ReportExecutorState::Idle;
    size_t executor_operation_index = 0;
    size_t executor_operation_count = 0;
    uint32_t executor_record_index = 0;
    uint32_t executor_record_count = 0;
    char engine_error[AC_STORAGE_ERROR_MAX] = {};

    ReportFallbackAcquisitionState fallback_state =
        ReportFallbackAcquisitionState::Idle;
    ReportSourceId fallback_source = ReportSourceId::Summary;
    uint32_t fallback_sources_total = 0;
    uint32_t fallback_sources_completed = 0;
    uint32_t fallback_sections_added = 0;
    uint32_t fallback_unavailable_added = 0;
    char fallback_error[AC_STORAGE_ERROR_MAX] = {};

    NightCatalogRefreshState catalog_state =
        NightCatalogRefreshState::Idle;
    uint32_t catalog_files_seen = 0;
    uint32_t catalog_files_indexed = 0;
    uint32_t catalog_sessions = 0;
    bool history_counts_known = false;
    uint32_t time_conflict_nights = 0;
    uint32_t unresolved_history_nights = 0;
    uint32_t summary_rejected_records = 0;
    char catalog_error[AC_STORAGE_ERROR_MAX] = {};

    ReportSignalStoreCatalogLoadState store_catalog_state =
        ReportSignalStoreCatalogLoadState::Idle;
    size_t store_catalog_checked = 0;
    size_t store_catalog_loaded = 0;
    size_t store_catalog_skipped = 0;
    char store_catalog_error[AC_STORAGE_ERROR_MAX] = {};
};

enum class ReportStoreQueryState : uint8_t {
    Unavailable,
    CatalogPending,
    NightMissing,
    HistoryTimeUnresolved,
    LayoutBlocked,
    MetadataPending,
    StorePending,
    TrackMissing,
    InvalidRange,
    Ready,
};

struct ReportNightQuery {
    std::shared_ptr<const ReportSignalStoreCatalog> generation_owner;
    ReportStoreQueryState state = ReportStoreQueryState::Unavailable;
    bool outdated = false;
    SleepDayId sleep_day;
    SourceRevision source_revision;
    uint32_t generation = 0;
    std::shared_ptr<const LargeByteBuffer> metadata;
    ReportSignalStoreNightView view;
};

struct ReportSignalRangeQuery {
    std::shared_ptr<const ReportSignalStoreCatalog> generation_owner;
    ReportStoreQueryState state = ReportStoreQueryState::Unavailable;
    ReportSignalStoreTrack track;
    uint16_t compression_version = 0;
    ReportSignalStoreLevel level = ReportSignalStoreLevel::Raw;
    int64_t first_block_start_ms = 0;
    size_t block_count = 0;
    ReportSignalStorePlaneRange range;
    uint64_t file_size = 0;
    char path[AC_STORAGE_PATH_MAX] = {};
};

struct ReportEventFileQuery {
    std::shared_ptr<const ReportSignalStoreCatalog> generation_owner;
    ReportStoreQueryState state = ReportStoreQueryState::Unavailable;
    SleepDayId sleep_day;
    SourceRevision source_revision;
    uint32_t generation = 0;
    uint64_t file_size = 0;
    uint32_t event_count = 0;
    char path[AC_STORAGE_PATH_MAX] = {};
};

struct ReportNightFailureStatus {
    char error[AC_STORAGE_ERROR_MAX] = {};
    uint32_t retry_after_ms = 0;
    bool retryable = true;
    bool source_preservation_failed = false;

    bool valid() const { return error[0] != '\0'; }
};

struct ReportRebuildStatus {
    uint32_t generation = 0;
    bool active = false;
    SleepDayId first_day;
    SleepDayId last_day;
    uint32_t completed = 0;
    uint32_t failed = 0;
    uint32_t retained = 0;
    ReportEngineCompletion last_completion;
};

struct ReportMemoryUsage {
    size_t nights = 0;
    size_t night_catalog_bytes = 0;
    size_t metadata_records_bytes = 0;
    size_t metadata_cache_bytes = 0;
    size_t summary_bytes = 0;
};

// Owns source discovery and v9 materialization on one low-priority task.
// Public methods enqueue work or read immutable metadata snapshots; HTTP file
// transfer remains owned by ReportHttpController and StorageStreamPort.
class ReportTask {
public:
    ReportTask() = default;
    ~ReportTask();

    ReportTask(const ReportTask &) = delete;
    ReportTask &operator=(const ReportTask &) = delete;

    bool begin(StorageReadPort &read_port,
               StorageAtomicWritePort &write_port,
               StorageScanPort &scan_port,
               ReportSpoolPort &spool_port,
               StorageRangeWritePort &range_write_port,
               StorageStatusPort &status_port,
               StorageDeletePort *delete_port = nullptr,
               StoragePathPort *path_port = nullptr);
    void set_storage_suspended(bool suspended, bool returned_unchanged = false);
    bool storage_quiesced() const;
    bool storage_available() const;
    void notify_storage_completion();

    OperationAdmission request_night(
        SleepDayId sleep_day,
        ReportRequestPriority priority,
        uint32_t generation,
        bool force_rebuild = false,
        ReportRequestIntent intent = ReportRequestIntent::Build);
    OperationAdmission request_rebuild(SleepDayId first_day,
                                       SleepDayId last_day,
                                       uint32_t generation);
    ReportRebuildStatus rebuild_status() const;
    OperationAdmission request_date_repair(bool apply, uint32_t generation = 1);
    std::shared_ptr<const LargeByteBuffer> date_repair_preview() const;
    // Admission returns an existing result instead of waiting for another completion.
    OperationAdmission request_period(
        ReportPeriodKey key,
        std::shared_ptr<const ReportPeriodResult> *ready = nullptr,
        bool retry_failed = false);
    std::shared_ptr<const ReportPeriodResult> period_snapshot(ReportPeriodKey key) const;
    // Requests fresh data; returns the last successful summary on this medium.
    ReportCatalogSummary request_latest_summary();
    bool completion_snapshot(uint32_t &serial, ReportEngineCompletion &night) const;
    OperationAdmission publish_session_ended(
        uint32_t sessions_ended,
        const NightCatalogRefreshTarget &target = {},
        bool finalization_pending = false);
    OperationAdmission publish_timezone_change(
        uint32_t revision,
        bool offset_valid,
        int32_t offset_minutes);
    OperationAdmission publish_source_change(
        const ReportSourceChange &change);
    void publish_activity(const ActivitySnapshot &activity);
    void publish_capture_session(const EdfSessionMetadata &metadata);
    // Null on admission, otherwise a stable diagnostic reason.
    const char *publish_summary_observation(SummaryObservation observation);

    ReportTaskControlSnapshot control_snapshot() const;
    bool fallback_cleanup_allowed() const;
    // Nonblocking reads; leave out unchanged if publication is busy.
    bool operational_snapshot(ReportTaskOperationalSnapshot &out) const;
    bool diagnostic_snapshot(ReportTaskDiagnosticSnapshot &out) const;
    ReportEngineCompletion last_completion() const;
    std::shared_ptr<const ReportCalendarDays> indexed_days_snapshot(bool request_if_missing = false) const;
    // Returns the requested calendar month, including hidden nights. When
    // pending is false a null result means the month has no indexed dates.
    std::shared_ptr<const NightCatalog> month_snapshot(SleepDayId day, bool &pending,
                                                     ReportMonthRead *read = nullptr) const;
    std::shared_ptr<const ReportCatalogJson> catalog_json_snapshot() const;
    std::shared_ptr<const ReportSummaryPage> summary_page(SleepDayId day, ReportSummaryView view,
                                                         bool &awaiting_month, bool accept_partial_oximetry = false) const;
    void request_oximetry_index();
    std::optional<ReportOximetryExportDay> oximetry_export_day(
        std::string_view preference, std::string_view day, std::string_view after) const;
    std::shared_ptr<const ReportOximetryDevices> oximetry_devices() const;
    // Register before begin() when another SD consumer needs the same clock mapping.
    using OximetryCsvConsumer = ReportOximetryArchive::CsvConsumer;
    using FallbackCleanupRequest = void (*)(const ReportTask &);
    void set_fallback_cleanup_request(FallbackCleanupRequest request) { fallback_cleanup_ = request; }
    void set_oximetry_csv_consumer(OximetryCsvConsumer consumer) {
        oximetry_consumer_ = consumer;
    }
    std::shared_ptr<const ReportSignalStoreCatalog>
        store_catalog_snapshot() const;
    ReportMemoryUsage memory_usage() const;

    ReportNightQuery query_night(SleepDayId sleep_day) const;
    ReportSignalRangeQuery query_signal(
        SleepDayId sleep_day,
        size_t metadata_track_index,
        int64_t first_block_start_ms,
        size_t block_count,
        ReportSignalStoreLevel level) const;
    ReportEventFileQuery query_events(SleepDayId sleep_day) const;
    bool night_failure(SleepDayId sleep_day,
                       ReportNightFailureStatus &failure,
                       uint32_t lock_timeout_ms = 20,
                       ReportRequestIntent intent = ReportRequestIntent::Build) const;

private:
    struct Runtime;
    friend struct ReportTaskTestAccess;

    static void task_entry(void *context);
    void run();
    bool step(uint32_t now_ms, size_t record_budget);

    // The task object is in internal RAM; the much larger Runtime lives in PSRAM.
    std::atomic<uint32_t> wake_inputs_{0};
    std::atomic<uint32_t> storage_revision_{0};

    Runtime *runtime_ = nullptr;
    OximetryCsvConsumer oximetry_consumer_ = nullptr;
    FallbackCleanupRequest fallback_cleanup_ = nullptr;
};

}  // namespace aircannect
