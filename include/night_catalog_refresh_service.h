#pragma once

#include <memory>
#include <stddef.h>
#include <stdint.h>

#include "night_catalog.h"
#include "night_catalog_builder.h"
#include "night_catalog_summary_snapshot.h"
#include "operation_outcome.h"
#include "storage_read_port.h"
#include "storage_scan_port.h"

namespace aircannect {

struct NightCatalogLayoutIssues;
struct ReportCalendarDays;
class NightCatalogStoreService;
class NightCatalogPageStorage;
class NightCatalogMonthGroups;
class SummaryArchive;

enum class NightCatalogRefreshState : uint8_t {
    Idle,
    Scanning,
    ReadingEdf,
    ReadingMetadata,
    ReadingFallback,
    ReadingStr,
    Building,
    Staging,
    Cancelling,
    Ready,
    NoCompleteRecords,
    Error,
};

struct NightCatalogRefreshStatus {
    NightCatalogRefreshState state = NightCatalogRefreshState::Idle;
    uint32_t generation = 0;
    uint32_t files_seen = 0;
    uint32_t files_indexed = 0;
    uint32_t files_skipped = 0;
    uint32_t sessions = 0;
    uint32_t str_records = 0;
    uint32_t empty_numeric_files = 0;
    uint32_t recorded_numeric_files = 0;
    uint32_t preserved_nights = 0;
    uint32_t warnings = 0;
    bool retryable = false;
    bool scan_rejected = false;
    char current_path[AC_STORAGE_PATH_MAX] = {};
    char warning[AC_STORAGE_ERROR_MAX] = {};
    char error[AC_STORAGE_ERROR_MAX] = {};
};

struct NightCatalogRefreshTarget {
    SleepDayId sleep_day;
    char datalog_sleep_day[9] = {};
    // Scan a wider inventory, but read only raw days in this night's sources.
    bool all_datalog_days = false;
    // A paged source update stages this directory and any raw-clock counterpart.
    SleepDayId directory_day;

    bool valid() const {
        return sleep_day.valid() && datalog_sleep_day[0] != '\0';
    }
};

struct NightCatalogRefreshRuntime;

class NightCatalogRefreshService {
public:
    NightCatalogRefreshService() = default;
    ~NightCatalogRefreshService();

    NightCatalogRefreshService(const NightCatalogRefreshService &) = delete;
    NightCatalogRefreshService &operator=(
        const NightCatalogRefreshService &) = delete;

    void begin(StorageScanPort &scan_port, StorageReadPort &read_port);

    OperationAdmission request_refresh(
        std::shared_ptr<const NightCatalogSummarySnapshot> summary,
        bool current_offset_valid,
        int32_t current_offset_minutes,
        uint32_t generation,
        std::shared_ptr<const NightCatalog> previous_catalog = {},
        const NightCatalogRefreshTarget &target = {},
        std::shared_ptr<const NightCatalogLayoutIssues> layout_issues = {},
        const SummaryArchive *archive = nullptr,
        bool discover_saved_summary = false,
        std::shared_ptr<const ReportCalendarDays> indexed_days = {},
        bool fresh_summary = false, bool resume_history = false,
        std::shared_ptr<const LargeByteBuffer> queued_session_summary = {},
        const NightCatalogPageStorage *committed = nullptr);
    bool poll();
    // Collect only I/O already submitted; keep the private discovery cursor.
    bool drain_io();
    bool park_history();
    const NightCatalogMonthGroups *completed_month_groups() const;
    void release_discovery();
    // Reuse only the compact FAT listing, never the old Summary or month rows.
    void resume_media(bool unchanged);
    void forget_history();
    void revisit_parked_month(SleepDayId day, NightCatalogStoreService &store);
    bool history_touches(SleepDayId first, SleepDayId last, bool parked) const;
    bool history_matches(const std::shared_ptr<const NightCatalogSummarySnapshot> &summary,
                         bool fresh, bool offset_valid, int32_t offset_minutes,
                         NightCatalogStoreService *parked_store = nullptr);
    void cancel();

    bool active() const;
    const NightCatalogRefreshStatus &status() const { return status_; }
    std::shared_ptr<const NightCatalog> snapshot() const {
        return published_;
    }
    std::shared_ptr<const NightCatalog> take_snapshot();

    // A paged reconciliation requests its baseline only on the report worker.
    // It yields upserts, never deletions or a complete snapshot.
    SleepDayId requested_scope_day() const;
    bool supply_month(std::shared_ptr<const NightCatalog> month);

    // Full refresh yields one night until its sources have been staged.
    std::shared_ptr<const NightCatalog> pending_night() const;
    OperationAdmission stage_pending_night(NightCatalogStoreService &store,
                                            std::shared_ptr<const NightCatalog> empty_scope = {}) const;
    bool accept_night();

private:
    void reset_transient();
    bool poll_cancel();
    void fail(const char *error, bool retryable = false);
    bool accept_scan(const StorageScanCompletion &completion);

    StorageScanPort *scan_port_ = nullptr;
    StorageReadPort *read_port_ = nullptr;
    NightCatalogRefreshRuntime *runtime_ = nullptr;
    NightCatalogRefreshStatus status_;
    std::shared_ptr<const NightCatalog> published_;
};

}  // namespace aircannect
