#pragma once

#include <memory>
#include <stddef.h>
#include <stdint.h>
#include <vector>

#include "large_allocator.h"
#include "night_catalog.h"
#include "night_catalog_file.h"
#include "operation_outcome.h"
#include "storage_atomic_write_port.h"
#include "storage_delete_port.h"
#include "storage_read_port.h"
#include "storage_range_write_port.h"
#include "storage_path_port.h"
#include "storage_scan_port.h"

namespace aircannect {

static constexpr const char *NIGHT_CATALOG_STORE_PATH =
    "/aircannect/report/v9/catalog.bin";

enum class NightCatalogStoreState : uint8_t {
    Idle,
    Loading,
    Saving,
    Ready,
    Error,
};

struct NightCatalogStoreStatus {
    NightCatalogStoreState state = NightCatalogStoreState::Idle;
    uint32_t generation = 0;
    size_t bytes = 0;
    char error[AC_STORAGE_ERROR_MAX] = {};
    bool unusable_sources() const;
};

struct NightCatalogLayoutIssues {
    std::vector<SleepDayId, LargeAllocator<SleepDayId>> days;
    bool retryable = false;

    bool blocked(SleepDayId day) const;
    bool intersects(SleepDayId first, SleepDayId last) const;
};

struct NightCatalogStoreRuntime;

// Successful staging in this run only. A zero size names a surviving v9
// description verified by discovery; scratch rows never survive a restart.
struct NightCatalogStagedDate {
    SleepDayId sleep_day;
    uint64_t source_revision = 0;
    uint8_t source_flags = 0;
    uint64_t size = 0;
    bool installed = false;
    bool historical_only = false;
    uint32_t publication_group = 0;
    uint64_t base_version = 0;
    // A nonzero value ends this month's rows; no scratch file belongs to it.
    uint64_t verified_inputs = 0;
    uint32_t metadata_days = 0;
    uint64_t metadata_listing = 0;

    static bool scratch_path(SleepDayId day, char *out, size_t size);
};
using NightCatalogStagedDates = std::vector<NightCatalogStagedDate, LargeAllocator<NightCatalogStagedDate>>;

class NightCatalogPageStorage;
class NightCatalogMonthGroups;
class ReportSignalStoreCatalog;

class NightCatalogStoreService {
public:
    // Lifecycle and operation servicing.
    NightCatalogStoreService() = default;
    ~NightCatalogStoreService();

    NightCatalogStoreService(const NightCatalogStoreService &) = delete;
    NightCatalogStoreService &operator=(
        const NightCatalogStoreService &) = delete;

    void begin(StorageReadPort &read_port);
    void begin(StorageReadPort &read_port,
               StorageRangeWritePort &range_write_port,
               StorageAtomicWritePort &write_port,
               StorageDeletePort *delete_port = nullptr);
    bool poll(bool allow_layout_mutation = true);
    void cancel();
    void forget_media();
    void invalidate_sources(SleepDayId first, SleepDayId last);

    // Prepare the on-card directory layout before any report readers/writers.
    void configure_layout(StorageScanPort &scans, StoragePathPort &paths);
    // The report owner serializes page transactions and readers of the mounted index.
    void use_month_index(NightCatalogPageStorage &pages,
                         std::shared_ptr<const ReportSignalStoreCatalog> store);
    OperationAdmission prepare_layout(uint32_t generation);
    bool layout_ready() const;
    std::shared_ptr<const NightCatalogLayoutIssues> layout_issues() const {
        return layout_issues_;
    }

    // Catalog reads.
    // Both load operations publish only after a complete, validated read.
    OperationAdmission request_load(uint32_t generation);
    // Migration pulls each accepted month before the reader continues. No
    // snapshot is installed by this operation, including on end of input.
    OperationAdmission request_legacy_months(uint32_t generation);
    std::shared_ptr<const NightCatalog> take_legacy_month();
    // Built by the migration's independent foreground reader. Directory and
    // selected month are never the writer's persistence baseline.
    std::shared_ptr<const NightCatalogLegacyDirectory> legacy_directory() const { return legacy_directory_; }
    // Use a separate loader; compare its source_revision with the index.
    OperationAdmission request_load_night(SleepDayId sleep_day,
                                          uint32_t generation,
                                          StorageReadLane lane =
                                              StorageReadLane::Report);
    OperationAdmission request_load_night(const NightCatalogRecord &night, uint32_t generation,
                                          StorageReadLane lane = StorageReadLane::Report);
    OperationAdmission request_load_revision(const NightCatalogRecord &night, uint32_t generation,
                                             StorageReadLane lane = StorageReadLane::Report);

    // Catalog persistence.
    // Full sources are persisted first; the compact index is published last.
    // Recovery may supply an accepted on-card index and one night whose
    // sources are already durable. These apply only to this save operation.
    OperationAdmission request_save(
        std::shared_ptr<const NightCatalog> catalog,
        uint32_t generation,
        SleepDayId durable_sources_day = {},
        std::shared_ptr<const NightCatalog> persisted_index = {});

    // Full-refresh staging. Scratch files are never adopted across sessions.
    OperationAdmission begin_staging(uint32_t generation);
    // Let a dated save use the writer without adopting or cleaning history's scratch.
    bool park_staging();
    bool resume_staging(uint32_t generation);
    void discard_parked_staging();
    void discard_parked_group(const NightCatalogMonthGroups &groups, uint32_t key);
    bool staging_parked() const;
    OperationAdmission request_stage(
        std::shared_ptr<const NightCatalog> single_night,
        uint32_t generation,
        std::shared_ptr<const NightCatalog> loaded_sources = {},
        std::shared_ptr<const NightCatalog> previous_date = {},
        bool historical_only = false);
    // Targeted updates share one commit. History may name independent groups.
    OperationAdmission request_install(uint32_t generation, const NightCatalogMonthGroups *groups = nullptr);
    // Original v9 store without a mounted monthly writer.
    OperationAdmission request_install(
        std::shared_ptr<const NightCatalog> compact_index,
        uint32_t generation);

    // Published state and operation status.
    bool active() const;
    bool staging() const;
    bool installing() const;
    bool cleanup_pending() const;
    const NightCatalogStoreStatus &status() const { return status_; }
    std::shared_ptr<const NightCatalog> snapshot() const {
        return published_;
    }
    std::shared_ptr<const NightCatalog> take_snapshot() {
        std::shared_ptr<const NightCatalog> catalog;
        catalog.swap(published_);
        return catalog;
    }

private:
    friend class NightCatalogPageStorage;
    friend class NightCatalogMigration;
    friend struct NightCatalogStoreRuntime;
    enum class ReadScope { Snapshot, LegacyMonths, LegacyDirectory, LegacyMonth, Page, PreserveWire };
    OperationAdmission read_legacy_directory(uint32_t generation, std::shared_ptr<const ReportSignalStoreCatalog> store);
    OperationAdmission read_legacy_month(uint32_t generation, SleepDayId day);
    friend class NightCatalogSourcePin;
    StorageWritePayload take_preserved_wire();
    enum class LayoutPathResult : uint8_t {
        Pending,
        Succeeded,
        Failed,
    };

    // Operation lifecycle.
    void reset_operation();
    void clear_staging();
    void fail(const char *error);

    // Catalog reads.
    OperationAdmission start_load(const char *path,
                                  SleepDayId sleep_day,
                                  uint32_t generation,
                                  StorageReadLane lane,
                                  ReadScope scope = ReadScope::Snapshot);
    void finish_load(std::shared_ptr<const NightCatalog> catalog);

    // Directory migration uses storage-owned scans and non-replacing moves.
    LayoutPathResult poll_layout_path(
        StoragePathOperation operation, const char *source,
        const char *destination, StoragePathCompletion &out);
    bool record_layout_issue(SleepDayId day, const char *error);
    void release_layout_comparison();
    void skip_layout_conflict(const char *error);
    void finish_layout();

    // Save admission and source baseline.
    bool prepare_index_stream(
        std::shared_ptr<const NightCatalog> compact_index);
    bool start_month_publication();
    void finish_index_save();
    bool sources_stored(const NightCatalogRecord &record) const;
    bool blocked_layout_sources_unchanged(
        const NightCatalog &catalog) const;
    OperationAdmission reject_save(uint32_t generation,
                                   const char *error);

    // Staged-refresh admission.
    OperationAdmission reject_staging(uint32_t generation,
                                      const char *error);

    // Storage owners.
    StorageReadPort *read_port_ = nullptr;
    StorageRangeWritePort *range_write_port_ = nullptr;
    StorageAtomicWritePort *write_port_ = nullptr;
    StorageDeletePort *delete_port_ = nullptr;
    StorageScanPort *layout_scans_ = nullptr;
    StoragePathPort *layout_paths_ = nullptr;
    NightCatalogPageStorage *pages_ = nullptr;
    std::shared_ptr<const ReportSignalStoreCatalog> materialized_;
    std::shared_ptr<NightCatalogLayoutIssues> layout_issues_building_;
    std::shared_ptr<const NightCatalogLayoutIssues> layout_issues_;
    NightCatalogStoreRuntime *runtime_ = nullptr;
    NightCatalogStoreStatus status_;

    // Published catalog snapshots.
    std::shared_ptr<const NightCatalog> published_;
    std::shared_ptr<const NightCatalogLegacyDirectory> legacy_directory_;
    // Night-only reads must not replace the catalog's persistence baseline.
    std::shared_ptr<const NightCatalog> stored_;
    SleepDayId missing_first_, missing_last_;
};

}  // namespace aircannect
