#include "storage_service.h"
#include "storage_access.h"
#include "storage_usb.h"

#include <algorithm>
#include <atomic>
#include <errno.h>
#include <Arduino.h>
#include <FS.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <memory>
#include <new>
#include <stdio.h>
#include <string.h>

#include "crc32.h"
#include "debug_log.h"
#include "edf_file_reader.h"
#include "edf_file_resume.h"
#include "edf_identification.h"
#include "edf_storage_catalog.h"
#include "edf_storage_open_plan.h"
#include "edf_str_storage_writer.h"
#include "large_allocator.h"
#include "memory_manager.h"
#include "edf_session_metadata.h"
#include "night_catalog_store_service.h"
#include "report_fallback_artifact.h"
#include "report_signal_store.h"
#include "resmed_firmware_catalog.h"
#include "summary_archive.h"
#include "storage_archive_service.h"
#include "storage_atomic_write_service.h"
#include "storage_browser_service.h"
#include "storage_delete_service.h"
#include "storage_file_log_sink.h"
#include "storage_export_plan.h"
#include "storage_oximetry_csv.h"
#include "storage_internal.h"
#include "storage_io_diagnostics.h"
#include "storage_path.h"
#include "storage_path_service.h"
#include "storage_range_write_service.h"
#include "storage_receipt_migration.h"
#include "report_fallback_cleanup.h"
#include "storage_read_file.h"
#include "storage_scan_service.h"
#include "storage_stream_service.h"
#include "storage_slot_releases.h"
#include "storage_space_policy.h"
#include "storage_upload_service.h"
#include "string_util.h"

namespace aircannect {
namespace StorageService {
namespace {

enum class JobType : uint8_t {
    Open,
    Record,
    NumericRecord,
    StrRecord,
    Identification,
    Close,
    CloseAll,
};

enum class StoredFileKind : uint8_t {
    Brp,
    Pld,
    Sa2,
    Tcv,
    Eve,
    Csl,
};

enum class MaintenanceOwner : uint8_t {
    None,
    Scan,
    Archive,
    Delete,
    Upload,
};

struct StorageServiceState {
    bool initialized = false;
    bool available = false;

    size_t edf_capacity = 0;
    uint8_t open_file_count = 0;

    uint32_t queue_drops = 0;
    uint32_t patch_errors = 0;
    char last_error[AC_STORAGE_ERROR_MAX] = {};
};

struct JobSlot {
    JobType type = JobType::Record;
    StoredFileKind kind = StoredFileKind::Brp;
    uint32_t request_id = 0;
    uint32_t session_id = 0;
    OperationTicket str_ticket;
    uint32_t admitted_ms = 0;
    char path[AC_STORAGE_WRITE_PATH_MAX] = {};
    char patient_id[AC_EDF_STORAGE_PATIENT_ID_MAX] = {};
    char recording_id[AC_EDF_STORAGE_RECORDING_ID_MAX] = {};
    char start_date[9] = {};
    char start_time[9] = {};
    uint32_t record_count = 0;
    uint8_t *bytes = nullptr;
    size_t len = 0;
    size_t record_size = 0;
    bool recording_start = false;
    bool str_replace_existing = false;
    SleepDayId source_change_day;

    EdfFileSchema numeric_schema;
    EdfSignalSpec numeric_signals[AC_EDF_NUMERIC_SIGNAL_MAX + 1] = {};
    uint8_t numeric_source_indices[AC_EDF_NUMERIC_SIGNAL_MAX] = {};
    EdfSeriesId numeric_series = EdfSeriesId::Brp;
    uint32_t numeric_record_index = 0;
    size_t numeric_signal_count = 0;
    size_t numeric_samples_per_record = 0;
    float *numeric_values = nullptr;
    uint8_t *numeric_present = nullptr;
    uint8_t *numeric_valid = nullptr;
};

struct OpenFile {
    bool open = false;
    StoredFileKind kind = StoredFileKind::Brp;
    File file;
    uint32_t request_id = 0;
    uint32_t record_count = 0;
    uint32_t committed_count = 0;
    uint32_t record_duration_ms = 0;
    size_t header_size = 0;
    size_t record_size = 0;
    bool resumed = false;
    char path[AC_STORAGE_WRITE_PATH_MAX] = {};
    std::shared_ptr<const LargeByteBuffer> header;
};

struct OpenRequestResult {
    bool complete = false;
    bool success = false;
    bool open = false;
    bool resumed = false;
    uint32_t request_id = 0;
    uint32_t record_count = 0;
    uint32_t published_ms = 0;
    char path[AC_STORAGE_WRITE_PATH_MAX] = {};
    char error[AC_STORAGE_ERROR_MAX] = {};
};

struct ReadJob {
    bool used = false;
    bool started = false;
    bool retain_handle = false;
    bool whole_file_size_only = false;
    OperationTicket ticket;
    StorageReadMode mode = StorageReadMode::Range;
    StorageReadLane lane = StorageReadLane::Report;
    uint64_t sequence = 0;
    uint64_t offset = 0;
    size_t requested_length = 0;
    size_t target_length = 0;
    size_t bytes_read = 0;
    uint64_t modified = 0;
    uint64_t file_size = 0;
    size_t tail_lines = 0;
    bool tail_scan_initialized = false;
    bool tail_suffix_initialized = false;
    size_t tail_file_size = 0;
    size_t tail_window_start = 0;
    size_t tail_scan_position = 0;
    size_t tail_suffix_lines = 0;
    size_t tail_first_newline = SIZE_MAX;
    bool file_log_fence_captured = false;
    bool file_log_snapshot_active = false;
    uint32_t file_log_fence_sequence = 0;
    uint8_t *bytes = nullptr;
    char path[AC_STORAGE_PATH_MAX] = {};
};

struct PreparedReadSlot {
    bool used = false;
    StoragePreparedRead handle;
    uint8_t *bytes = nullptr;
};

struct ReadCompletionSlot {
    bool used = false;
    StorageReadCompletion completion;
};

struct EdfStrCompletionSlot {
    bool ready = false;
    StorageEdfStrWriteCompletion completion;
};

bool close_file(OpenFile &state, bool patch = true);
bool lock_queue(uint32_t timeout_ms = 10);
void unlock_queue();

void publish_edf_progress();
std::shared_ptr<const EdfStorageProgress> read_edf_progress_snapshot();

StorageServiceState service_state;
EdfCaptureFault capture_fault;
std::atomic<bool> capture_paused{false};
SemaphoreHandle_t queue_lock = nullptr;
TaskHandle_t task = nullptr;
JobSlot *slots = nullptr;
uint8_t *slot_bytes = nullptr;
float *slot_numeric_values = nullptr;
uint8_t *slot_numeric_present = nullptr;
uint8_t *slot_numeric_valid = nullptr;
size_t head = 0;
size_t tail = 0;
size_t queued = 0;
OpenFile open_files[AC_EDF_STORAGE_FILE_COUNT];
OpenRequestResult open_results[AC_EDF_STORAGE_FILE_COUNT];
uint32_t next_open_request_id = 0;
uint32_t next_edf_str_ticket_id = 0;
bool processing_job = false;
std::shared_ptr<EdfStorageProgress> edf_progress_state;
bool edf_progress_dirty = false;
std::shared_ptr<const EdfStorageProgress> published_edf_progress;

ReportSourceChange pending_report_source_changes[
    AC_REPORT_SOURCE_CHANGE_CAPACITY] = {};
size_t pending_report_source_change_count = 0;
StorageSourceChangeCallback report_source_change_callback = nullptr;
void *report_source_change_context = nullptr;
portMUX_TYPE oximetry_change_lock = portMUX_INITIALIZER_UNLOCKED;
ReportOximetryChange pending_oximetry_change;
OximetryPublicationDays pending_publication_days;
ReportSourceChange pending_removed_files;
std::atomic<void (*)()> completion_callback{nullptr};

void notify_completion() {
    if (const auto callback = completion_callback.load(std::memory_order_acquire)) {
        callback();
    }
}

StorageSlotReleases<AC_STORAGE_PREPARED_READ_CAPACITY> read_releases;
StorageSlotReleases<AC_STORAGE_PREPARED_READ_CAPACITY> prepared_releases;
ReadJob read_jobs[AC_STORAGE_PREPARED_READ_CAPACITY];
PreparedReadSlot prepared_reads[AC_STORAGE_PREPARED_READ_CAPACITY];
ReadCompletionSlot read_completions[AC_STORAGE_PREPARED_READ_CAPACITY];
EdfStrCompletionSlot edf_str_completion;
StorageReadFile active_read;
size_t active_read_index = SIZE_MAX;
uint64_t &active_read_position = active_read.position;
std::atomic<bool> read_release_requested{false};
std::atomic<bool> read_retention_allowed{true};
size_t read_job_count = 0;
size_t prepared_read_count = 0;
uint32_t next_read_ticket_id = 0;
uint32_t next_prepared_read_id = 0;
uint64_t next_read_sequence = 0;
bool processing_read = false;

OperationSubmission submit_prepared_read(const StorageReadCommand &command);
bool cancel_prepared_read(OperationTicket ticket);
bool abandon_prepared_read(OperationTicket ticket);
bool take_read_completion(OperationTicket ticket,
                          StorageReadCompletion &completion);
OperationSubmission submit_edf_str_write(
    const StorageEdfStrWriteCommand &command);
bool take_edf_str_completion(OperationTicket ticket,
                             StorageEdfStrWriteCompletion &completion);
PreparedByteRead copy_prepared_read(StoragePreparedRead prepared,
                                    size_t offset,
                                    uint8_t *buffer,
                                    size_t capacity);
StoragePreparedReadView view_prepared_read(StoragePreparedRead prepared);
void free_prepared_read(StoragePreparedRead prepared);
void request_read_release();

class ServiceReadPort final : public StorageReadPort {
public:
    void release_handle() override { request_read_release(); }

    OperationSubmission request_read(
        const StorageReadCommand &command) override {
        return submit_prepared_read(command);
    }

    bool cancel(OperationTicket ticket) override {
        return cancel_prepared_read(ticket);
    }

    bool abandon(OperationTicket ticket) override {
        return abandon_prepared_read(ticket);
    }

    bool take_completion(
        OperationTicket ticket,
        StorageReadCompletion &completion) override {
        return take_read_completion(ticket, completion);
    }

    PreparedByteRead read_prepared(StoragePreparedRead prepared,
                                   size_t offset,
                                   uint8_t *buffer,
                                   size_t capacity) const override {
        return copy_prepared_read(prepared, offset, buffer, capacity);
    }

    StoragePreparedReadView view_prepared(
        StoragePreparedRead prepared) const override {
        return view_prepared_read(prepared);
    }

    void release_prepared(StoragePreparedRead prepared) override {
        free_prepared_read(prepared);
    }
};

class ServiceEdfStrPort final : public StorageEdfStrPort {
public:
    OperationSubmission request_write(
        const StorageEdfStrWriteCommand &command) override {
        return submit_edf_str_write(command);
    }

    bool take_completion(
        OperationTicket ticket,
        StorageEdfStrWriteCompletion &completion) override {
        return take_edf_str_completion(ticket, completion);
    }
};

class ServiceStatusPort final : public StorageStatusPort {
public:
    bool mounted() const override { return Storage::mounted(); }
    StorageSpaceSnapshot space_snapshot() const override {
        return Storage::space_snapshot();
    }
    StorageWorkloadSnapshot workload_snapshot() const override {
        return StorageService::workload_snapshot();
    }
    std::shared_ptr<const EdfStorageProgress>
    edf_progress_snapshot() const override {
        return read_edf_progress_snapshot();
    }
};

ServiceReadPort service_read_port;
ServiceEdfStrPort service_edf_str_port;
ServiceStatusPort service_status_port;
std::atomic<MaintenanceOwner> maintenance_owner{MaintenanceOwner::None};
std::atomic<bool> storage_therapy_active{false};
StorageBrowserService browser_service;
StorageArchiveService archive_service;
StorageDeleteService delete_service;
StoragePathService path_service;
StorageAtomicWriteService atomic_write_service;
StorageRangeWriteService range_write_service;
StorageScanService scan_service;
EdfRecordingOverview edf_overview(scan_service);
EdfRecordingOverviewSnapshot published_edf_overview;
std::atomic<bool> overview_scan_allowed{true};
StorageStreamService stream_service;
StorageUploadService upload_service;
StorageFileLogSink file_log_sink;
size_t file_log_burst = 0;
size_t foreground_turn = 0;
std::atomic<bool> mount_retry_requested{false};
std::atomic<bool> capacity_update_allowed{true};
std::atomic<bool> delete_work_allowed{true};
bool storage_resources_ready = false;
uint32_t storage_resource_retry_at_ms = 0;
uint8_t storage_resource_retry_attempt = 0;
uint32_t mount_retry_at_ms = 0;
uint8_t mount_retry_attempt = 0;

static constexpr uint32_t STORAGE_RESOURCE_RETRY_MIN_MS = 1000;
static constexpr uint32_t STORAGE_RESOURCE_RETRY_MAX_MS = 30000;
static constexpr uint32_t STORAGE_MOUNT_RETRY_MIN_MS = 5000;
static constexpr uint32_t STORAGE_MOUNT_RETRY_MAX_MS = 60000;

enum class ForegroundOperation : uint8_t {
    AtomicWrite,
    RangeWrite,
    Path,
    Browser,
    Read,
    Stream,
    Upload,
    Count,
};

static constexpr size_t FOREGROUND_OPERATION_COUNT =
    static_cast<size_t>(ForegroundOperation::Count);
bool claim_maintenance(MaintenanceOwner owner) {
    MaintenanceOwner expected = MaintenanceOwner::None;
    return maintenance_owner.compare_exchange_strong(expected, owner);
}

void release_maintenance(MaintenanceOwner owner) {
    MaintenanceOwner expected = owner;
    (void)maintenance_owner.compare_exchange_strong(
        expected, MaintenanceOwner::None);
}

bool claim_archive_maintenance() {
    return claim_maintenance(MaintenanceOwner::Archive);
}

bool claim_scan_maintenance() {
    return claim_maintenance(MaintenanceOwner::Scan);
}

void release_scan_maintenance() {
    release_maintenance(MaintenanceOwner::Scan);
}

void release_archive_maintenance() {
    release_maintenance(MaintenanceOwner::Archive);
}

bool claim_delete_maintenance() {
    return claim_maintenance(MaintenanceOwner::Delete);
}

void release_delete_maintenance() {
    release_maintenance(MaintenanceOwner::Delete);
}

bool claim_upload_maintenance() {
    return claim_maintenance(MaintenanceOwner::Upload);
}

void release_upload_maintenance() {
    release_maintenance(MaintenanceOwner::Upload);
}

constexpr size_t max_size(size_t a, size_t b) {
    return a > b ? a : b;
}

bool deadline_due(uint32_t now_ms, uint32_t deadline_ms) {
    return deadline_ms == 0 ||
           static_cast<int32_t>(now_ms - deadline_ms) >= 0;
}

uint32_t retry_delay(uint8_t attempt,
                     uint32_t minimum_ms,
                     uint32_t maximum_ms) {
    uint32_t delay_ms = minimum_ms;
    for (uint8_t i = 0; i < attempt && delay_ms < maximum_ms; ++i) {
        delay_ms = std::min(delay_ms * 2u, maximum_ms);
    }
    return delay_ms;
}

void advance_retry(uint8_t &attempt) {
    if (attempt < 8) ++attempt;
}

void queue_report_source_change(const JobSlot &job) {
    if (!job.source_change_day.valid()) {
        return;
    }

    merge_report_source_change(
        pending_report_source_changes,
        pending_report_source_change_count,
        ReportSourceChange{job.source_change_day,
                           job.source_change_day,
                           0});
}

// Fold both ends of a user move or the removed children of a delete into one notice.
void storage_path_changed(const char *path, StoragePathChange change) {
    ReceiptMigration::path_changed(path);
    edf_overview.path_changed(path);
    if (change == StoragePathChange::InternalMove) return;

    const std::string_view name(path);
    const auto below = [&](std::string_view root) {
        return name.size() > root.size() && name[root.size()] == '/' &&
               name.substr(0, root.size()) == root;
    };
    const auto ends = [&](std::string_view suffix) {
        return name.size() >= suffix.size() && name.substr(name.size() - suffix.size()) == suffix;
    };

    RemovedStorageFiles removed_files;
    removed_files.note_monthly_index_change(path, change);
    auto &owners = removed_files.owners;
    ReportOximetryChange ox;
    SleepDayId directory_day;
    const char *root = storage_path_in_tree(path, "/DATALOG", false) ? "/DATALOG" :
        storage_path_in_tree(path, EDF_SESSION_METADATA_ROOT, false) ? EDF_SESSION_METADATA_ROOT : nullptr;
    if (root && name.size() > strlen(root) + 1) {
        auto component = name.substr(strlen(root) + 1);
        component = component.substr(0, component.find('/'));
        if (component.size() == 8) {
            char date[9]{};
            component.copy(date, 8);
            SleepDayId::from_yyyymmdd(date, directory_day);
        }
    }
    if ((root && name.size() <= strlen(root) + 1) || name == "/STR.edf" ||
        below(REPORT_FALLBACK_ARTIFACT_ROOT)) owners |= RemovedStorageFiles::NightSources;
    if (name == NIGHT_CATALOG_STORE_PATH) owners |= RemovedStorageFiles::NightStore;
    if (below(REPORT_SIGNAL_STORE_ROOT) && ends("/sources.bin")) {
        const auto suffix = name.substr(strlen(REPORT_SIGNAL_STORE_ROOT) + 1);
        if (suffix.size() == sizeof("YYYY/MM/DD/sources.bin") - 1 && suffix[4] == '/' && suffix[7] == '/') {
            char date[9]{};
            suffix.copy(date, 4);
            suffix.copy(date + 4, 2, 5);
            suffix.copy(date + 6, 2, 8);
            if (SleepDayId::from_yyyymmdd(date, removed_files.first_source)) {
                removed_files.last_source = removed_files.first_source;
                owners |= RemovedStorageFiles::NightStore;
            }
        }
    }
    if (below(SUMMARY_ARCHIVE_ROOT) && (ends(".head") || ends(".journal")))
        owners |= RemovedStorageFiles::SummaryJournal;
    if (below(AC_RESMED_FIRMWARE_REPOSITORY_PATH) &&
        name.find('/', strlen(AC_RESMED_FIRMWARE_REPOSITORY_PATH) + 1) == name.npos)
        owners |= RemovedStorageFiles::Firmware;

    std::string_view source, suffix, id;
    if (oximetry_archive_path(name, source, suffix)) {
        const auto kind = oximetry_recording_file(source, suffix, id);
        if (kind == OximetryArchiveFile::LiveCsv || kind == OximetryArchiveFile::RingBin)
            ox = ReportOximetryChange::published(kind == OximetryArchiveFile::RingBin, source, suffix.substr(0, 8));
        else if (suffix.substr(0, 6) == "clock/" && ends(".json"))
            ox = ReportOximetryChange::published(true, source);
    }
    if (!owners && !ox.pending && !directory_day.valid()) return;

    if (directory_day.valid()) {
        ReportSourceChange dated{directory_day, directory_day};
        dated.datalog_directory = true;
        merge_report_source_change(pending_report_source_changes, pending_report_source_change_count,
                                   dated);
    }
    portENTER_CRITICAL(&oximetry_change_lock);
    pending_removed_files.removals.merge(removed_files);
    pending_removed_files.oximetry.merge(ox);
    portEXIT_CRITICAL(&oximetry_change_lock);
}

bool deliver_report_source_change() {
    const bool deleting = delete_service.active();
    portENTER_CRITICAL(&oximetry_change_lock);
    const auto publication = pending_oximetry_change;
    const auto days = pending_publication_days;
    pending_publication_days = {};
    pending_oximetry_change = {};
    const auto removed = deleting ? ReportSourceChange{} : pending_removed_files;
    if (!deleting) pending_removed_files = {};
    portEXIT_CRITICAL(&oximetry_change_lock);

    auto notice = removed;
    notice.oximetry.merge(publication);
    if (!notice.removals.owners && !notice.oximetry.pending &&
        (deleting || !pending_report_source_change_count)) return false;

    StorageSourceChangeCallback callback = nullptr;
    void *context = nullptr;
    if (lock_queue(0)) {
        callback = report_source_change_callback;
        context = report_source_change_context;
        unlock_queue();
    }

    if (notice.removals.owners || notice.oximetry.pending) {
        if (callback && callback(context, notice, days) == OperationAdmission::Accepted) return true;

        portENTER_CRITICAL(&oximetry_change_lock);
        pending_oximetry_change.merge(publication);
        pending_publication_days.merge(days);
        pending_removed_files.removals.merge(removed.removals);
        pending_removed_files.oximetry.merge(removed.oximetry);
        portEXIT_CRITICAL(&oximetry_change_lock);
        return false;
    }

    if (!callback || callback(context, pending_report_source_changes[0], days) !=
                         OperationAdmission::Accepted) {
        return false;
    }
    for (size_t i = 1; i < pending_report_source_change_count; ++i)
        pending_report_source_changes[i - 1] = pending_report_source_changes[i];
    pending_report_source_changes[--pending_report_source_change_count] = {};
    return true;
}

static constexpr size_t AC_EDF_STORAGE_NUMERIC_VALUE_MAX = max_size(
    max_size(max_size(AC_EDF_BRP_SIGNAL_COUNT *
                          AC_EDF_BRP_SAMPLES_PER_RECORD,
                      AC_EDF_PLD_SIGNAL_COUNT *
                          AC_EDF_PLD_SAMPLES_PER_RECORD),
             AC_EDF_SA2_SIGNAL_COUNT * AC_EDF_SA2_SAMPLES_PER_RECORD),
    AC_EDF_TCV_SIGNAL_COUNT * AC_EDF_TCV_SAMPLES_PER_RECORD);

static constexpr size_t AC_EDF_STORAGE_NUMERIC_BIT_BYTES =
    (AC_EDF_STORAGE_NUMERIC_VALUE_MAX + 7u) / 8u;

bool legacy_str_backup_artifact_name(const char *name) {
    if (!name || strncmp(name, "STR-", 4) != 0) return false;
    const size_t len = strlen(name);
    return len > 8 && strcmp(name + len - 4, ".bak") == 0;
}

void recover_str_storage_artifacts() {
    if (!Storage::mounted()) return;

    bool recovered = false;
    const char *recovery_error = nullptr;
    if (!edf_str_storage_recover("/STR.edf", recovered, recovery_error)) {
        Log::logf(CAT_EDF,
                  LOG_ERROR,
                  "STR replacement recovery failed error=%s\n",
                  recovery_error ? recovery_error : "unknown");
    } else if (recovered) {
        Log::logf(CAT_EDF,
                  LOG_WARN,
                  "recovered interrupted STR replacement\n");
    }

    uint32_t removed = 0;
    File root = Storage::open("/", "r");
    if (!root || !root.isDirectory()) {
        if (root) root.close();
        return;
    }
    for (;;) {
        File child = root.openNextFile();
        if (!child) break;
        const bool is_dir = child.isDirectory();
        const char *name = storage_basename_from_path(child.name());
        char path[64] = {};
        const bool remove =
            !is_dir &&
            legacy_str_backup_artifact_name(name) &&
            storage_append_child_path("/", name, path, sizeof(path));
        child.close();
        if (remove && Storage::remove(path)) removed++;
    }
    root.close();
    if (removed > 0) {
        Log::logf(CAT_EDF,
                  LOG_WARN,
                  "removed stale STR backup artifacts count=%lu\n",
                  static_cast<unsigned long>(removed));
    }
}

void set_error(const char *error) {
    copy_cstr(service_state.last_error, sizeof(service_state.last_error), error);
}

void log_alloc_failed(const char *context, size_t bytes) {
    Log::logf(CAT_EDF,
              LOG_ERROR,
              "storage allocation failed context=%s bytes=%u\n",
              context ? context : "--",
              static_cast<unsigned>(bytes));
}

void log_worker_failure(log_level_t level,
                        const char *error,
                        const char *path = nullptr) {
    Log::logf(CAT_EDF,
              level,
              "storage worker failure error=%s path=%s\n",
              error ? error : "--",
              path && path[0] ? path : "--");
}

StoredFileKind stored_kind(EdfFileKind kind) {
    switch (kind) {
        case EdfFileKind::Brp: return StoredFileKind::Brp;
        case EdfFileKind::Pld: return StoredFileKind::Pld;
        case EdfFileKind::Sa2: return StoredFileKind::Sa2;
        case EdfFileKind::Tcv: return StoredFileKind::Tcv;
        default: return StoredFileKind::Brp;
    }
}

StoredFileKind stored_kind(EdfAnnotationKind kind) {
    switch (kind) {
        case EdfAnnotationKind::Eve: return StoredFileKind::Eve;
        case EdfAnnotationKind::Csl: return StoredFileKind::Csl;
        default: return StoredFileKind::Eve;
    }
}

EdfStorageFileIndex public_file_index(StoredFileKind kind) {
    switch (kind) {
        case StoredFileKind::Brp: return EdfStorageFileIndex::Brp;
        case StoredFileKind::Pld: return EdfStorageFileIndex::Pld;
        case StoredFileKind::Sa2: return EdfStorageFileIndex::Sa2;
        case StoredFileKind::Tcv: return EdfStorageFileIndex::Tcv;
        case StoredFileKind::Eve: return EdfStorageFileIndex::Eve;
        case StoredFileKind::Csl: return EdfStorageFileIndex::Csl;
        default: return EdfStorageFileIndex::Brp;
    }
}

size_t file_index(StoredFileKind kind) {
    return edf_storage_file_index(public_file_index(kind));
}

EdfFileKind numeric_kind(StoredFileKind kind) {
    switch (kind) {
        case StoredFileKind::Pld: return EdfFileKind::Pld;
        case StoredFileKind::Sa2: return EdfFileKind::Sa2;
        case StoredFileKind::Tcv: return EdfFileKind::Tcv;
        case StoredFileKind::Brp:
        default:
            return EdfFileKind::Brp;
    }
}

bool is_annotation_kind(StoredFileKind kind) {
    return kind == StoredFileKind::Eve || kind == StoredFileKind::Csl;
}

size_t open_header_size(const JobSlot &job) {
    return is_annotation_kind(job.kind) ? edf_annotation_header_size()
                                        : job.len;
}

EdfStorageProgressFile *progress_file(StoredFileKind kind) {
    if (!edf_progress_state) return nullptr;
    return &edf_progress_state->files[file_index(kind)];
}

void mark_progress_open(const OpenFile &state) {
    if (state.open) {
        edf_overview.note_file(state.path, state.header_size +
            static_cast<uint64_t>(state.record_count) * state.record_size);
    }

    EdfStorageProgressFile *progress = progress_file(state.kind);
    if (!progress) return;

    *progress = {};
    progress->open = state.open;
    copy_cstr(progress->path, sizeof(progress->path), state.path);
    progress->request_id = state.request_id;
    progress->record_count = state.record_count;
    progress->header_size = state.header_size;
    progress->record_size = state.record_size;
    progress->byte_size = state.header_size +
        static_cast<size_t>(state.record_count) * state.record_size;
    progress->header = state.header;
    progress->rewrite_min_record =
        AC_EDF_STORAGE_PROGRESS_NO_REWRITE_RECORD;

    edf_progress_dirty = true;
}

void mark_progress_closed(StoredFileKind kind) {
    EdfStorageProgressFile *progress = progress_file(kind);
    if (!progress || !progress->open) return;

    progress->open = false;
    edf_progress_dirty = true;
}

void mark_progress_write(const OpenFile &state,
                         bool rewrite,
                         uint32_t record_index) {
    edf_overview.note_file(state.path, state.header_size +
        static_cast<uint64_t>(state.record_count) * state.record_size);

    EdfStorageProgressFile *progress = progress_file(state.kind);
    if (!progress || !progress->open) return;

    progress->record_count = state.record_count;
    progress->byte_size = state.header_size +
        static_cast<size_t>(state.record_count) * state.record_size;
    if (rewrite) {
        if (progress->rewrite_revision != UINT64_MAX) {
            progress->rewrite_revision++;
        }
        progress->rewrite_min_record = std::min(
            progress->rewrite_min_record, record_index);
    }

    edf_progress_dirty = true;
}

bool valid_path(const char *path) {
    if (!path || path[0] != '/') return false;
    const size_t len = strlen(path);
    return len > 1 && len < AC_STORAGE_WRITE_PATH_MAX;
}

bool lock_queue(uint32_t timeout_ms) {
    if (!queue_lock) return false;
    return xSemaphoreTake(queue_lock, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
}

void unlock_queue() {
    if (queue_lock) xSemaphoreGive(queue_lock);
}

void initialize_edf_progress() {
    if (edf_progress_state) return;

    try {
        edf_progress_state = std::allocate_shared<EdfStorageProgress>(
            LargeAllocator<EdfStorageProgress>());
        edf_progress_dirty = true;
    } catch (const std::bad_alloc &) {
        edf_progress_state.reset();
    }
}

void publish_edf_progress() {
    if (!edf_progress_state || !edf_progress_dirty ||
        edf_progress_state->revision == UINT64_MAX) {
        return;
    }

    std::shared_ptr<EdfStorageProgress> next;
    try {
        next = std::allocate_shared<EdfStorageProgress>(
            LargeAllocator<EdfStorageProgress>(), *edf_progress_state);
    } catch (const std::bad_alloc &) {
        return;
    }
    next->revision = edf_progress_state->revision + 1;
    std::shared_ptr<const EdfStorageProgress> snapshot = std::move(next);

    if (!lock_queue(50)) return;

    edf_progress_state->revision = snapshot->revision;
    // The swap leaves destruction of the old snapshot outside the lock.
    published_edf_progress.swap(snapshot);
    unlock_queue();

    edf_progress_dirty = false;
}

std::shared_ptr<const EdfStorageProgress> read_edf_progress_snapshot() {
    if (!lock_queue()) return {};

    const std::shared_ptr<const EdfStorageProgress> out =
        published_edf_progress;
    unlock_queue();
    return out;
}

void publish_edf_overview() {
    const auto &snapshot = edf_overview.snapshot();
    if (snapshot.revision == published_edf_overview.revision ||
        !lock_queue(0)) {
        return;
    }

    published_edf_overview = snapshot;
    unlock_queue();
}

void wake_service_task() {
    if (task) xTaskNotifyGive(task);
}

uint8_t read_lane_priority(StorageReadLane lane) {
    switch (lane) {
        case StorageReadLane::Foreground: return 0;
        case StorageReadLane::Report: return 1;
        case StorageReadLane::Export: return 2;
        case StorageReadLane::Maintenance:
        default:
            return 3;
    }
}

OperationTicket prepared_key(StoragePreparedRead handle) {
    // All prepared lengths fit the bounded storage read command.
    return {handle.id, static_cast<uint32_t>(handle.length)};
}

PreparedReadSlot *find_prepared_read_locked(StoragePreparedRead prepared) {
    if (!prepared.valid() ||
        prepared_releases.action(prepared_key(prepared)) != StorageSlotAction::None) {
        return nullptr;
    }

    for (PreparedReadSlot &slot : prepared_reads) {
        if (slot.used && slot.handle.id == prepared.id &&
            slot.handle.length == prepared.length) {
            return &slot;
        }
    }
    return nullptr;
}

size_t read_completion_count_locked() {
    size_t count = 0;
    for (const ReadCompletionSlot &slot : read_completions) {
        if (slot.used) count++;
    }
    return count;
}

ReadCompletionSlot *find_read_completion_locked(OperationTicket ticket) {
    if (!ticket.valid()) return nullptr;
    for (ReadCompletionSlot &slot : read_completions) {
        if (slot.used && slot.completion.ticket == ticket) return &slot;
    }
    return nullptr;
}

ReadCompletionSlot *find_free_read_completion_locked() {
    for (ReadCompletionSlot &slot : read_completions) {
        if (!slot.used) return &slot;
    }
    return nullptr;
}

size_t select_read_job_locked() {
    size_t selected = SIZE_MAX;
    uint8_t selected_priority = UINT8_MAX;
    uint64_t selected_sequence = UINT64_MAX;

    for (size_t i = 0; i < AC_STORAGE_PREPARED_READ_CAPACITY; ++i) {
        const ReadJob &job = read_jobs[i];
        if (!job.used) continue;

        if (read_releases.action(job.ticket) != StorageSlotAction::None) return i;

        const uint8_t priority = read_lane_priority(job.lane);
        if (selected == SIZE_MAX || priority < selected_priority ||
            (priority == selected_priority &&
             job.sequence < selected_sequence)) {
            selected = i;
            selected_priority = priority;
            selected_sequence = job.sequence;
        }
    }
    return selected;
}

OperationTicket next_read_ticket_locked(uint32_t generation) {
    next_read_ticket_id++;
    if (next_read_ticket_id == 0) next_read_ticket_id++;
    return {next_read_ticket_id, generation};
}

OperationTicket next_edf_str_ticket_locked(uint32_t generation) {
    next_edf_str_ticket_id++;
    if (next_edf_str_ticket_id == 0) next_edf_str_ticket_id++;
    return {next_edf_str_ticket_id, generation};
}

StoragePreparedRead next_prepared_handle_locked(size_t length) {
    next_prepared_read_id++;
    if (next_prepared_read_id == 0) next_prepared_read_id++;
    return {next_prepared_read_id, length};
}

OperationSubmission submit_prepared_read(const StorageReadCommand &command) {
    if (!command.valid() || command.path.size() >= AC_STORAGE_PATH_MAX ||
        command.offset > UINT32_MAX ||
        command.length > AC_STORAGE_PREPARED_READ_MAX_BYTES) {
        return OperationSubmission::rejected();
    }

    if (!service_state.initialized) begin();
    if (!service_state.available || !lock_queue()) return OperationSubmission::busy();
    if (!storage_local_requests_enabled.load()) {
        unlock_queue();
        return OperationSubmission::rejected();
    }

    const size_t completion_count = read_completion_count_locked();
    if (read_job_count + completion_count >=
            AC_STORAGE_PREPARED_READ_CAPACITY ||
        read_job_count + prepared_read_count >=
            AC_STORAGE_PREPARED_READ_CAPACITY) {
        unlock_queue();
        return OperationSubmission::busy();
    }

    ReadJob *free_job = nullptr;
    for (ReadJob &job : read_jobs) {
        if (!job.used) {
            free_job = &job;
            break;
        }
    }
    if (!free_job) {
        unlock_queue();
        return OperationSubmission::busy();
    }

    const OperationTicket ticket =
        next_read_ticket_locked(command.generation);
    *free_job = {};
    free_job->used = true;
    free_job->ticket = ticket;
    free_job->mode = command.mode;
    free_job->lane = command.lane;
    free_job->sequence = ++next_read_sequence;
    free_job->offset = command.offset;
    free_job->requested_length = command.length;
    free_job->tail_lines = command.tail_lines;
    free_job->retain_handle = command.retain_handle &&
        command.mode == StorageReadMode::Range;
    free_job->whole_file_size_only = command.whole_file_size_only &&
        command.mode == StorageReadMode::Range && command.offset == 0;
    copy_cstr(free_job->path, sizeof(free_job->path), command.path.c_str());
    read_releases.admit(ticket);
    read_job_count++;
    unlock_queue();

    wake_service_task();
    return OperationSubmission::accepted(ticket);
}

bool cancel_prepared_read(OperationTicket ticket) {
    if (!read_releases.request(ticket, StorageSlotAction::Cancel)) return false;
    wake_service_task();
    return true;
}

bool abandon_prepared_read(OperationTicket ticket) {
    if (!read_releases.request(ticket)) return false;
    wake_service_task();
    return true;
}

bool take_read_completion(OperationTicket ticket,
                          StorageReadCompletion &completion) {
    if (!ticket.valid() || !lock_queue(0)) return false;

    ReadCompletionSlot *slot = find_read_completion_locked(ticket);
    if (!slot || !read_releases.remove(ticket, StorageSlotAction::None)) {
        unlock_queue();
        return false;
    }

    completion = slot->completion;
    *slot = {};
    unlock_queue();
    return true;
}

PreparedByteRead copy_prepared_read(StoragePreparedRead prepared,
                                    size_t offset,
                                    uint8_t *buffer,
                                    size_t capacity) {
    PreparedByteRead result;
    if (!prepared.valid() || !buffer || capacity == 0) {
        return result;
    }

    if (!lock_queue(0)) {
        result.state = PreparedByteReadState::Retry;
        return result;
    }

    const PreparedReadSlot *slot = find_prepared_read_locked(prepared);
    if (!slot || (slot->handle.length > 0 && !slot->bytes) ||
        offset >= slot->handle.length) {
        unlock_queue();
        return result;
    }

    result.state = PreparedByteReadState::Data;
    result.bytes = std::min(capacity, slot->handle.length - offset);
    memcpy(buffer, slot->bytes + offset, result.bytes);
    unlock_queue();
    return result;
}

StoragePreparedReadView view_prepared_read(StoragePreparedRead prepared) {
    StoragePreparedReadView result;
    if (!prepared.valid()) return result;

    if (!lock_queue(0)) {
        result.state = PreparedByteReadState::Retry;
        return result;
    }

    const PreparedReadSlot *slot = find_prepared_read_locked(prepared);
    if (!slot || (slot->handle.length > 0 && !slot->bytes)) {
        unlock_queue();
        return result;
    }

    result.state = PreparedByteReadState::Data;
    result.data = slot->bytes;
    result.length = slot->handle.length;
    unlock_queue();
    return result;
}

void free_prepared_read(StoragePreparedRead prepared) {
    if (prepared_releases.request(prepared_key(prepared))) wake_service_task();
}

void reclaim_released_reads() {
    if (!prepared_releases.counts().pending && !read_releases.counts().pending) return;
    if (!lock_queue(0)) return;

    for (ReadCompletionSlot &slot : read_completions) {
        if (slot.used && read_releases.remove(slot.completion.ticket, StorageSlotAction::Abandon)) {
            prepared_releases.request(prepared_key(slot.completion.prepared));
            slot = {};
        }
    }

    uint8_t *buffers[AC_STORAGE_PREPARED_READ_CAPACITY];
    size_t count = 0;
    for (PreparedReadSlot &slot : prepared_reads) {
        if (slot.used && prepared_releases.remove(prepared_key(slot.handle), StorageSlotAction::Abandon)) {
            buffers[count++] = slot.bytes;
            slot = {};
            --prepared_read_count;
        }
    }
    unlock_queue();

    for (size_t i = 0; i < count; ++i) Memory::free(buffers[i]);
}

EdfStorageOpenHandle reserve_open_handle(StoredFileKind kind) {
    EdfStorageOpenHandle handle;
    if (!lock_queue()) return handle;
    next_open_request_id++;
    if (next_open_request_id == 0) next_open_request_id++;
    handle.file = public_file_index(kind);
    handle.request_id = next_open_request_id;
    unlock_queue();
    return handle;
}

void store_open_result(const OpenRequestResult &result,
                       StoredFileKind kind) {
    const size_t index = file_index(kind);
    xSemaphoreTake(queue_lock, portMAX_DELAY);
    open_results[index] = result;
    open_results[index].published_ms = millis();
    unlock_queue();
}

// The storage worker publishes a new immutable set only when a file opens
// in another directory or session. A failed open never adds a directory.
struct SessionDirectories {
    uint32_t session_id = 0;
    StorageScanChildren days;
};

std::shared_ptr<const SessionDirectories> published_session_directories;

void note_session_directory(uint32_t session_id, const char *path) try {
    char day[9];
    if (!storage_export_datalog_day_from_descendant(path, day, sizeof(day))) return;

    const auto previous = std::atomic_load(&published_session_directories);
    const bool same = previous && previous->session_id == session_id;
    if (same && std::find(previous->days.begin(), previous->days.end(),
                          day) != previous->days.end()) return;

    auto next = std::allocate_shared<SessionDirectories>(LargeAllocator<SessionDirectories>());
    next->session_id = session_id;
    if (same) next->days = previous->days;
    next->days.emplace_back(day);

    std::atomic_store(&published_session_directories,
                      std::shared_ptr<const SessionDirectories>(std::move(next)));
} catch (const std::bad_alloc &) {
    Log::logf(CAT_STORAGE, LOG_WARN, "session export deferred to idle path=%s\n", path);
}

void mark_open_result(const JobSlot &job,
                      bool success,
                      const OpenFile *state,
                      const char *error) {
    if (job.request_id == 0) return;

    OpenRequestResult result;
    result.complete = true;
    result.success = success;
    result.request_id = job.request_id;
    result.open = state && state->open;
    result.resumed = state && state->resumed;
    result.record_count = state ? state->record_count : 0;
    copy_cstr(result.path,
              sizeof(result.path),
              state && state->path[0] ? state->path : job.path);
    if (!success) {
        copy_cstr(result.error, sizeof(result.error), error);
    }
    if (success && result.open) note_session_directory(job.session_id, result.path);
    store_open_result(result, job.kind);
}

uint8_t count_open_files() {
    uint8_t count = 0;
    for (const OpenFile &file : open_files) {
        if (file.open) ++count;
    }
    return count;
}

void refresh_open_file_count() {
    const uint8_t count = count_open_files();
    xSemaphoreTake(queue_lock, portMAX_DELAY);
    service_state.open_file_count = count;
    unlock_queue();
}

size_t free_slots() {
    const size_t used = queued + (processing_job ? 1u : 0u);
    return AC_EDF_STORAGE_QUEUE_CAPACITY > used
               ? AC_EDF_STORAGE_QUEUE_CAPACITY - used
               : 0;
}

void clear_slot(JobSlot &slot) {
    uint8_t *bytes = slot.bytes;
    float *numeric_values = slot.numeric_values;
    uint8_t *numeric_present = slot.numeric_present;
    uint8_t *numeric_valid = slot.numeric_valid;
    slot = JobSlot{};
    slot.bytes = bytes;
    slot.numeric_values = numeric_values;
    slot.numeric_present = numeric_present;
    slot.numeric_valid = numeric_valid;
}

bool slot_storage_available() {
    return slots && slot_bytes && slot_numeric_values &&
           slot_numeric_present && slot_numeric_valid;
}

void free_slot_storage(JobSlot *candidate_slots,
                       uint8_t *candidate_bytes,
                       float *candidate_numeric_values,
                       uint8_t *candidate_numeric_present,
                       uint8_t *candidate_numeric_valid) {
    Memory::free(candidate_slots);
    Memory::free(candidate_bytes);
    Memory::free(candidate_numeric_values);
    Memory::free(candidate_numeric_present);
    Memory::free(candidate_numeric_valid);
}

void bind_slot_storage(JobSlot *candidate_slots,
                       uint8_t *candidate_bytes,
                       float *candidate_numeric_values,
                       uint8_t *candidate_numeric_present,
                       uint8_t *candidate_numeric_valid,
                       size_t index) {
    JobSlot &slot = candidate_slots[index];
    slot.bytes = candidate_bytes + index * AC_EDF_STORAGE_SLOT_BYTES;
    slot.numeric_values =
        candidate_numeric_values +
        index * AC_EDF_STORAGE_NUMERIC_VALUE_MAX;
    slot.numeric_present =
        candidate_numeric_present +
        index * AC_EDF_STORAGE_NUMERIC_BIT_BYTES;
    slot.numeric_valid =
        candidate_numeric_valid +
        index * AC_EDF_STORAGE_NUMERIC_BIT_BYTES;
}

bool allocate_slots() {
    if (slot_storage_available()) return true;

    JobSlot *candidate_slots = static_cast<JobSlot *>(Memory::calloc_large(
        AC_EDF_STORAGE_QUEUE_CAPACITY, sizeof(JobSlot), false));
    uint8_t *candidate_bytes = static_cast<uint8_t *>(Memory::alloc_large(
        AC_EDF_STORAGE_SLOT_BYTES * AC_EDF_STORAGE_QUEUE_CAPACITY, false));
    float *candidate_numeric_values = static_cast<float *>(
        Memory::alloc_large(AC_EDF_STORAGE_NUMERIC_VALUE_MAX *
                                AC_EDF_STORAGE_QUEUE_CAPACITY * sizeof(float),
                            false));
    uint8_t *candidate_numeric_present = static_cast<uint8_t *>(
        Memory::alloc_large(AC_EDF_STORAGE_NUMERIC_BIT_BYTES *
                                AC_EDF_STORAGE_QUEUE_CAPACITY,
                            false));
    uint8_t *candidate_numeric_valid = static_cast<uint8_t *>(
        Memory::alloc_large(
            AC_EDF_STORAGE_NUMERIC_BIT_BYTES *
                AC_EDF_STORAGE_QUEUE_CAPACITY,
            false));
    const bool complete = candidate_slots && candidate_bytes &&
                          candidate_numeric_values &&
                          candidate_numeric_present &&
                          candidate_numeric_valid;
    if (!complete) {
        if (!candidate_slots) {
            log_alloc_failed("queue_slots",
                             AC_EDF_STORAGE_QUEUE_CAPACITY * sizeof(JobSlot));
        }
        if (!candidate_bytes) {
            log_alloc_failed(
                "queue_payloads",
                AC_EDF_STORAGE_SLOT_BYTES * AC_EDF_STORAGE_QUEUE_CAPACITY);
        }
        if (!candidate_numeric_values) {
            log_alloc_failed("queue_numeric_values",
                             AC_EDF_STORAGE_NUMERIC_VALUE_MAX *
                                 AC_EDF_STORAGE_QUEUE_CAPACITY *
                                 sizeof(float));
        }
        if (!candidate_numeric_present) {
            log_alloc_failed("queue_numeric_present",
                             AC_EDF_STORAGE_NUMERIC_BIT_BYTES *
                                 AC_EDF_STORAGE_QUEUE_CAPACITY);
        }
        if (!candidate_numeric_valid) {
            log_alloc_failed("queue_numeric_valid",
                             AC_EDF_STORAGE_NUMERIC_BIT_BYTES *
                                 AC_EDF_STORAGE_QUEUE_CAPACITY);
        }
        free_slot_storage(candidate_slots,
                          candidate_bytes,
                          candidate_numeric_values,
                          candidate_numeric_present,
                          candidate_numeric_valid);
        set_error("edf_queue_allocation_failed");
        return false;
    }

    for (size_t i = 0; i < AC_EDF_STORAGE_QUEUE_CAPACITY; ++i) {
        bind_slot_storage(candidate_slots,
                          candidate_bytes,
                          candidate_numeric_values,
                          candidate_numeric_present,
                          candidate_numeric_valid,
                          i);
    }

    if (!lock_queue(50)) {
        free_slot_storage(candidate_slots,
                          candidate_bytes,
                          candidate_numeric_values,
                          candidate_numeric_present,
                          candidate_numeric_valid);
        return false;
    }

    if (slot_storage_available()) {
        unlock_queue();
        free_slot_storage(candidate_slots,
                          candidate_bytes,
                          candidate_numeric_values,
                          candidate_numeric_present,
                          candidate_numeric_valid);
        return true;
    }

    slots = candidate_slots;
    slot_bytes = candidate_bytes;
    slot_numeric_values = candidate_numeric_values;
    slot_numeric_present = candidate_numeric_present;
    slot_numeric_valid = candidate_numeric_valid;
    service_state.edf_capacity = AC_EDF_STORAGE_QUEUE_CAPACITY;
    if (strcmp(service_state.last_error, "edf_queue_allocation_failed") == 0) {
        service_state.last_error[0] = '\0';
    }
    unlock_queue();
    return true;
}

bool initialize_storage_resources() {
    bool ready = allocate_slots();
#if AC_FILE_LOG_ENABLED
    if (!file_log_sink.begin(wake_service_task)) ready = false;
#endif
    if (!OximetryCsv::begin(wake_service_task)) ready = false;
    if (!browser_service.begin(wake_service_task)) ready = false;
    if (!archive_service.begin(wake_service_task,
                               claim_archive_maintenance,
                               release_archive_maintenance)) {
        ready = false;
    }
    if (!delete_service.begin(wake_service_task,
                              claim_delete_maintenance,
                              release_delete_maintenance)) {
        ready = false;
    }
    if (!path_service.begin(wake_service_task)) ready = false;
    atomic_write_service.set_stream_service(&stream_service);
    range_write_service.set_stream_service(&stream_service);
    delete_service.set_stream_service(&stream_service);
    if (!atomic_write_service.begin(wake_service_task, notify_completion)) {
        ready = false;
    }
    if (!range_write_service.begin(wake_service_task, notify_completion)) {
        ready = false;
    }
    if (!upload_service.begin(wake_service_task,
                              atomic_write_service,
                              claim_upload_maintenance,
                              release_upload_maintenance)) {
        ready = false;
    }
    if (!scan_service.begin(wake_service_task,
                            claim_scan_maintenance,
                            release_scan_maintenance)) {
        ready = false;
    }
    if (!stream_service.begin(wake_service_task)) ready = false;
    return ready;
}

void set_storage_task_available(bool available) {
    browser_service.set_task_available(available);
    archive_service.set_task_available(available);
    delete_service.set_task_available(available);
    path_service.set_task_available(available);
    atomic_write_service.set_task_available(available);
    range_write_service.set_task_available(available);
    upload_service.set_task_available(available);
    scan_service.set_task_available(available);
    stream_service.set_task_available(available);
}

bool process_storage_resource_recovery(uint32_t now_ms) {
    if (storage_resources_ready ||
        !deadline_due(now_ms, storage_resource_retry_at_ms)) {
        return false;
    }

    storage_resources_ready = initialize_storage_resources();
    if (storage_resources_ready) {
        storage_resource_retry_at_ms = 0;
        storage_resource_retry_attempt = 0;
        Log::logf(CAT_STORAGE, LOG_INFO,
                  "storage service resources recovered\n");
        return true;
    }

    storage_resource_retry_at_ms =
        now_ms + retry_delay(storage_resource_retry_attempt,
                             STORAGE_RESOURCE_RETRY_MIN_MS,
                             STORAGE_RESOURCE_RETRY_MAX_MS);
    advance_retry(storage_resource_retry_attempt);
    return true;
}

bool process_mount_recovery(uint32_t now_ms) {
    if (StorageUsb::suspended()) return false;
    const bool manual_retry = mount_retry_requested.exchange(false);
    const StorageStatus storage = Storage::status();
    if (storage.mounted) {
        mount_retry_at_ms = 0;
        mount_retry_attempt = 0;
        return false;
    }

    const bool automatic_retry =
        storage.configured && storage.state == StorageState::NotPresent;
    if (!manual_retry && !automatic_retry) {
        mount_retry_at_ms = 0;
        mount_retry_attempt = 0;
        return false;
    }

    if (!manual_retry && !deadline_due(now_ms, mount_retry_at_ms)) {
        return false;
    }

    if (Storage::retry_mount()) {
        mount_retry_at_ms = 0;
        mount_retry_attempt = 0;
        recover_str_storage_artifacts();
        return true;
    }

    mount_retry_at_ms =
        now_ms + retry_delay(mount_retry_attempt,
                             STORAGE_MOUNT_RETRY_MIN_MS,
                             STORAGE_MOUNT_RETRY_MAX_MS);
    advance_retry(mount_retry_attempt);
    return true;
}

bool ensure_parent_dirs(const char *path) {
    if (!valid_path(path)) return false;
    char dir[AC_STORAGE_WRITE_PATH_MAX] = {};
    copy_cstr(dir, sizeof(dir), path);
    char *last_slash = strrchr(dir, '/');
    if (!last_slash) return false;
    if (last_slash == dir) return true;
    *last_slash = 0;
    char *second_slash = strchr(dir + 1, '/');
    if (second_slash) {
        *second_slash = 0;
        if (!Storage::ensure_dir(dir)) return false;
        *second_slash = '/';
    }
    return Storage::ensure_dir(dir);
}

bool patch_record_count(OpenFile &state) {
    if (!state.open || !state.file || !state.header) return false;
    uint8_t header[AC_EDF_HEADER_FIXED_SIZE];
    memcpy(header, state.header->data(), sizeof(header));
    if (!edf_patch_header_record_count(header, sizeof(header),
                                       state.record_count) ||
        !state.file.seek(0)) return false;

    if (state.file.write(header, sizeof(header)) != sizeof(header)) return false;
    return Storage::flush_file(state.file) && state.file.seek(state.file.size());
}

bool render_resume_header(const JobSlot &job,
                          uint8_t *dst,
                          size_t header_size) {
    if (!dst || header_size < AC_EDF_HEADER_SIGNAL_HEADER_OFFSET) return false;
    if (!is_annotation_kind(job.kind)) {
        if (!job.bytes || job.len != header_size) return false;
        memcpy(dst, job.bytes, header_size);
        return true;
    }

    EdfHeaderInfo info;
    info.patient_id = job.patient_id;
    info.recording_id = job.recording_id;
    info.start_date = job.start_date;
    info.start_time = job.start_time;
    info.record_count = 0;
    size_t written = 0;
    return edf_render_annotation_header(info, dst, header_size, written) &&
           written == header_size;
}

bool try_resume_open_file(OpenFile &state, const JobSlot &job) {
    const size_t header_size = open_header_size(job);
    if (!valid_path(job.path) ||
        header_size < AC_EDF_HEADER_SIGNAL_HEADER_OFFSET ||
        header_size > SIZE_MAX / 2 ||
        job.record_size == 0) {
        return false;
    }

    state.file = Storage::open(job.path, "r+");
    if (!state.file) return false;

    const size_t file_size = state.file.size();
    if (file_size < header_size) {
        state.file.close();
        return false;
    }
    uint8_t *headers = static_cast<uint8_t *>(
        Memory::alloc_large(header_size * 2, false));
    if (!headers) {
        log_alloc_failed("resume_headers", header_size * 2);
        state.file.close();
        return false;
    }
    uint8_t *actual = headers;
    uint8_t *expected = headers + header_size;

    bool ok = state.file.seek(0) &&
              state.file.read(actual, header_size) == header_size &&
              render_resume_header(job, expected, header_size);
    const EdfResumeDecision resume =
        ok ? edf_resume_check_file(actual,
                                   expected,
                                   header_size,
                                   file_size,
                                   job.record_size)
           : EdfResumeDecision{};
    EdfStorageOpenPlanRequest plan_request;
    plan_request.annotation = is_annotation_kind(job.kind);
    plan_request.recording_start_requested = job.recording_start;
    plan_request.requested_record_count = job.record_count;
    plan_request.resume = resume;
    const EdfStorageOpenPlan plan = edf_storage_plan_open(plan_request);
    if (!ok || !plan.resume_existing) {
        Memory::free(headers);
        state.file.close();
        return false;
    }

    const std::shared_ptr<const LargeByteBuffer> header =
        LargeByteBuffer::copy_and_freeze(actual, header_size);
    Memory::free(headers);

    state.kind = job.kind;
    state.request_id = job.request_id;
    state.record_count = plan.record_count;
    state.committed_count = plan.record_count;
    state.record_duration_ms = is_annotation_kind(job.kind) ? 0
        : job.numeric_schema.record_duration_seconds * 1000;
    state.header_size = header_size;
    state.record_size = job.record_size;
    state.resumed = true;
    copy_cstr(state.path, sizeof(state.path), job.path);
    state.header = header;
    state.open = true;
    if ((plan.patch_header_record_count && !patch_record_count(state)) ||
        !state.file.seek(state.file.size())) {
        close_file(state, false);
        return false;
    }
    return true;
}

bool write_header(OpenFile &state, const JobSlot &job) {
    const bool annotation = is_annotation_kind(job.kind);
    const EdfFileSchema *numeric_schema =
        annotation ? nullptr : &edf_numeric_schema(numeric_kind(job.kind));
    const size_t header_size =
        annotation ? edf_annotation_header_size()
                   : edf_header_size(*numeric_schema);
    std::unique_ptr<LargeByteBuffer> header =
        LargeByteBuffer::allocate(header_size);
    if (!header) {
        log_alloc_failed("open_header", header_size);
        return false;
    }

    EdfHeaderInfo info;
    info.patient_id = job.patient_id;
    info.recording_id = job.recording_id;
    info.start_date = job.start_date;
    info.start_time = job.start_time;
    info.record_count = job.record_count;
    size_t written = 0;
    const bool rendered =
        annotation ? edf_render_annotation_header(info, header->data(),
                                                  header_size, written)
                   : edf_render_header(*numeric_schema, info, header->data(),
                                       header_size, written);
    bool ok = false;
    if (rendered && written == header_size) {
        ok = state.file.write(header->data(), header_size) == header_size;
    }
    if (ok) state.header = LargeByteBuffer::freeze(std::move(header));
    return ok;
}

bool write_open_header(OpenFile &state, const JobSlot &job) {
    if (!is_annotation_kind(job.kind) && job.len > 0) {
        if (state.file.write(job.bytes, job.len) != job.len) return false;

        state.header = LargeByteBuffer::copy_and_freeze(job.bytes, job.len);
        return state.header != nullptr;
    }
    return write_header(state, job);
}

bool close_file(OpenFile &state, bool patch) {
    const uint32_t errors = Storage::io_error_count();
    bool ok = true;
    if (state.file) {
        if (patch && state.open) ok = patch_record_count(state);
        state.file.close();
    }
    state = {};
    return ok && Storage::io_error_count() == errors;
}

bool write_recording_start(OpenFile &state) {
    uint8_t record[64] = {};
    size_t written = 0;
    if (!edf_render_recording_start_annotation(record,
                                               sizeof(record),
                                               written) ||
        written != state.record_size) {
        return false;
    }
    if (state.file.write(record, written) != written) return false;
    state.record_count++;
    if (!patch_record_count(state)) return false;
    return true;
}

bool render_numeric_open_header(JobSlot &job) {
    if (is_annotation_kind(job.kind) || !job.bytes) return false;

    EdfHeaderInfo info;
    info.patient_id = job.patient_id;
    info.recording_id = job.recording_id;
    info.start_date = job.start_date;
    info.start_time = job.start_time;
    info.record_count = job.record_count;

    size_t written = 0;
    const size_t expected = edf_header_size(job.numeric_schema);
    if (!edf_render_header(job.numeric_schema,
                           info,
                           job.bytes,
                           AC_EDF_STORAGE_SLOT_BYTES,
                           written) ||
        written != expected) {
        return false;
    }

    job.len = written;
    return true;
}

bool process_open(JobSlot &job) {
    struct {
        uint32_t prepare_us = 0;
        uint32_t directories_us = 0;
        uint32_t close_us = 0;
        uint32_t resume_us = 0;
        uint32_t create_us = 0;
        uint32_t header_us = 0;
        uint32_t flush_us = 0;
        uint32_t progress_us = 0;
    } timing;

    const uint32_t queue_ms = millis() - job.admitted_ms;
    const uint32_t started_us = micros();
    uint32_t phase_started_us = started_us;
    uint32_t *phase = &timing.prepare_us;
    auto next_phase = [&](uint32_t *next) {
        const uint32_t now_us = micros();
        if (phase) *phase += now_us - phase_started_us;
        phase = next;
        phase_started_us = now_us;
    };
    auto finish = [&](bool success, const OpenFile *state, const char *error) {
        next_phase(nullptr);
        const uint32_t work_us = micros() - started_us;
        mark_open_result(job, success, state, error);
        const char *tag = is_annotation_kind(job.kind)
            ? edf_annotation_file_tag(job.kind == StoredFileKind::Eve
                                         ? EdfAnnotationKind::Eve
                                         : EdfAnnotationKind::Csl)
            : edf_file_tag(numeric_kind(job.kind));
        Log::logf(CAT_EDF, LOG_DEBUG,
                  "startup file=%s req=%lu ok=%u resumed=%u ms queue=%lu "
                  "work=%lu publish=%lu\n",
                  tag, static_cast<unsigned long>(job.request_id),
                  static_cast<unsigned>(success),
                  static_cast<unsigned>(state && state->resumed),
                  static_cast<unsigned long>(queue_ms),
                  static_cast<unsigned long>(work_us / 1000),
                  static_cast<unsigned long>((micros() - started_us -
                                               work_us) / 1000));
        Log::logf(CAT_EDF, LOG_DEBUG,
                  "startup io file=%s ms prep=%lu dir=%lu close=%lu "
                  "resume=%lu create=%lu header=%lu flush=%lu progress=%lu\n",
                  tag,
                  static_cast<unsigned long>(timing.prepare_us / 1000),
                  static_cast<unsigned long>(timing.directories_us / 1000),
                  static_cast<unsigned long>(timing.close_us / 1000),
                  static_cast<unsigned long>(timing.resume_us / 1000),
                  static_cast<unsigned long>(timing.create_us / 1000),
                  static_cast<unsigned long>(timing.header_us / 1000),
                  static_cast<unsigned long>(timing.flush_us / 1000),
                  static_cast<unsigned long>(timing.progress_us / 1000));
        return success;
    };
    auto fail = [&](const char *error) {
        set_error(error);
        return finish(false, nullptr, error);
    };

    Storage::release_write_handles();
    if (!valid_path(job.path)) {
        return fail("bad_path");
    }
    if (!Storage::mounted()) {
        return fail("storage_not_mounted");
    }
    if (!is_annotation_kind(job.kind) &&
        !render_numeric_open_header(job)) {
        return fail("header_render_failed");
    }

    next_phase(&timing.directories_us);
    if (!ensure_parent_dirs(job.path)) {
        return fail("mkdir_failed");
    }

    next_phase(&timing.close_us);
    OpenFile &state = open_files[file_index(job.kind)];
    if (!close_file(state)) return fail("close_failed");
    mark_progress_closed(job.kind);
    refresh_open_file_count();
    next_phase(&timing.resume_us);
    if (try_resume_open_file(state, job)) {
        next_phase(&timing.progress_us);
        refresh_open_file_count();
        mark_progress_open(state);
        service_state.last_error[0] = 0;
        return finish(true, &state, nullptr);
    }

    // A failed resume must never replace an existing EDF. Creation below is
    // nontruncating, so a false-negative exists() result preserves its bytes.
    if (Storage::exists(job.path)) {
        return fail("resume_failed");
    }

    // Create without truncation, then reopen in r+ so later header patches
    // seek normally instead of inheriting append-mode write semantics.
    next_phase(&timing.create_us);
    File created = Storage::open(job.path, "a");
    if (!created) {
        log_worker_failure(LOG_WARN, "open_failed", job.path);
        return fail("open_failed");
    }
    const size_t existing_size = created.size();
    created.close();
    if (existing_size != 0) {
        return fail("resume_failed");
    }

    state.file = Storage::open(job.path, "r+");
    if (!state.file) {
        log_worker_failure(LOG_WARN, "open_failed", job.path);
        return fail("open_failed");
    }
    state.kind = job.kind;
    state.request_id = job.request_id;
    EdfStorageOpenPlanRequest plan_request;
    plan_request.annotation = is_annotation_kind(job.kind);
    plan_request.recording_start_requested = job.recording_start;
    plan_request.requested_record_count = job.record_count;
    const EdfStorageOpenPlan plan = edf_storage_plan_open(plan_request);
    state.record_count = plan.record_count;
    state.record_duration_ms = is_annotation_kind(job.kind) ? 0
        : job.numeric_schema.record_duration_seconds * 1000;
    state.header_size = open_header_size(job);
    state.record_size = job.record_size;
    state.resumed = false;
    copy_cstr(state.path, sizeof(state.path), job.path);
    next_phase(&timing.header_us);
    if (!write_open_header(state, job)) {
        close_file(state, false);
        log_worker_failure(LOG_WARN, "header_write_failed", job.path);
        return fail("header_write_failed");
    }
    state.open = true;
    if (plan.write_recording_start && !write_recording_start(state)) {
        close_file(state, false);
        log_worker_failure(LOG_WARN, "recording_start_write_failed", job.path);
        return fail("recording_start_write_failed");
    }
    next_phase(&timing.flush_us);
    if (!Storage::flush_file(state.file)) return fail("flush_failed");
    next_phase(&timing.progress_us);
    refresh_open_file_count();
    mark_progress_open(state);
    service_state.last_error[0] = 0;
    return finish(true, &state, nullptr);
}

bool process_record(const JobSlot &job) {
    OpenFile &state = open_files[file_index(job.kind)];
    if (!state.open || !state.file) {
        set_error("file_not_open");
        log_worker_failure(LOG_WARN, "file_not_open", job.path);
        return false;
    }
    if (state.record_size != 0 && job.len != state.record_size) {
        set_error("record_size_mismatch");
        log_worker_failure(LOG_WARN, "record_size_mismatch", job.path);
        return false;
    }

    if (!state.file.seek(state.file.size())) {
        set_error("seek_failed");
        return false;
    }
    const size_t written = state.file.write(job.bytes, job.len);
    if (written != job.len) {
        set_error("short_write");
        Log::logf(CAT_EDF,
                  LOG_WARN,
                  "storage worker short write path=%s written=%u "
                  "expected=%u\n",
                  job.path[0] ? job.path : state.path,
                  static_cast<unsigned>(written),
                  static_cast<unsigned>(job.len));
        return false;
    }
    if (!Storage::flush_file(state.file)) {
        set_error("flush_failed");
        return false;
    }
    state.record_count++;
    if (!patch_record_count(state)) {
        service_state.patch_errors++;
        set_error("patch_failed");
        log_worker_failure(LOG_WARN, "patch_failed", state.path);
        return false;
    }
    mark_progress_write(state, false, 0);
    service_state.last_error[0] = 0;
    return true;
}

bool copy_numeric_schema(JobSlot &job, const EdfFileSchema &schema) {
    if (!schema.signals || schema.signal_count == 0 ||
        schema.signal_count > AC_EDF_NUMERIC_SIGNAL_MAX + 1 ||
        schema.source_signal_count > AC_EDF_NUMERIC_SIGNAL_MAX) {
        return false;
    }
    job.numeric_schema = schema;
    memcpy(job.numeric_signals,
           schema.signals,
           schema.signal_count * sizeof(EdfSignalSpec));
    job.numeric_schema.signals = job.numeric_signals;

    if (schema.source_signal_indices && schema.source_signal_count > 0) {
        memcpy(job.numeric_source_indices,
               schema.source_signal_indices,
               schema.source_signal_count * sizeof(uint8_t));
        job.numeric_schema.source_signal_indices =
            job.numeric_source_indices;
    } else {
        job.numeric_schema.source_signal_indices = nullptr;
    }
    return true;
}

bool copy_numeric_record(JobSlot &job,
                         const EdfCompletedRecordView &record) {
    if (!record.values || !record.present || !record.valid ||
        record.signal_count == 0 || record.samples_per_record == 0 ||
        !job.numeric_values || !job.numeric_present || !job.numeric_valid) {
        return false;
    }
    if (record.signal_count > SIZE_MAX / record.samples_per_record) {
        return false;
    }
    const size_t value_count =
        record.signal_count * record.samples_per_record;
    const size_t bit_bytes = (value_count + 7u) / 8u;
    if (value_count > AC_EDF_STORAGE_NUMERIC_VALUE_MAX ||
        bit_bytes > AC_EDF_STORAGE_NUMERIC_BIT_BYTES) {
        return false;
    }

    memcpy(job.numeric_values,
           record.values,
           value_count * sizeof(float));
    memcpy(job.numeric_present, record.present, bit_bytes);
    memcpy(job.numeric_valid, record.valid, bit_bytes);
    job.numeric_series = record.series;
    job.numeric_record_index = record.record_index;
    job.numeric_signal_count = record.signal_count;
    job.numeric_samples_per_record = record.samples_per_record;
    return true;
}

bool prepare_numeric_record_job(JobSlot &job,
                                const EdfFileSchema &schema,
                                const EdfCompletedRecordView &record) {
    const size_t record_size = edf_record_size(schema);
    if (record_size > AC_EDF_STORAGE_SLOT_BYTES) return false;
    if (!copy_numeric_schema(job, schema)) return false;
    if (!copy_numeric_record(job, record)) return false;
    job.type = JobType::NumericRecord;
    job.kind = stored_kind(schema.kind);
    job.record_size = record_size;
    job.len = record_size;
    return true;
}

bool process_numeric_record(JobSlot &job) {
    OpenFile &state = open_files[file_index(job.kind)];
    auto fail = [&](const char *error) {
        set_error(error);
        log_worker_failure(LOG_WARN, error, state.path);
        return false;
    };

    if (!state.open || !state.file) return fail("file_not_open");
    if (state.record_size == 0 || job.record_size != state.record_size) {
        return fail("record_size_mismatch");
    }

    EdfCompletedRecordView record;
    record.series = job.numeric_series;
    record.record_index = job.numeric_record_index;
    record.signal_count = job.numeric_signal_count;
    record.samples_per_record = job.numeric_samples_per_record;
    record.values = job.numeric_values;
    record.present = job.numeric_present;
    record.valid = job.numeric_valid;

    const size_t header_size = edf_header_size(job.numeric_schema);
    const size_t expected_size =
        header_size + static_cast<size_t>(state.record_count) *
                          state.record_size;
    if (state.file.size() != expected_size) {
        return fail("numeric_file_size_mismatch");
    }

    auto write_bytes = [&](size_t offset, size_t len) {
        return state.file.seek(offset) &&
               state.file.write(job.bytes, len) == len;
    };
    auto render_record = [&]() {
        size_t written = 0;
        const bool rendered = edf_render_numeric_record(
            job.numeric_schema,
            record,
            job.bytes,
            AC_EDF_STORAGE_SLOT_BYTES,
            written);
        job.len = written;
        return rendered && written == state.record_size;
    };

    if (record.record_index < state.record_count) {
        if (!render_record()) return fail("render_failed");

        const size_t offset =
            header_size + static_cast<size_t>(record.record_index) *
                              state.record_size;
        if (!write_bytes(offset, job.len)) return fail("short_write");

        if (!Storage::flush_file(state.file)) return fail("flush_failed");
        mark_progress_write(state, true, record.record_index);
        service_state.last_error[0] = 0;
        return true;
    }

    while (state.record_count < record.record_index) {
        size_t written = 0;
        if (!edf_render_missing_numeric_record(job.numeric_schema,
                                               job.bytes,
                                               AC_EDF_STORAGE_SLOT_BYTES,
                                               written) ||
            written != state.record_size) {
            return fail("missing_record_render_failed");
        }

        const size_t offset =
            header_size + static_cast<size_t>(state.record_count) *
                              state.record_size;
        if (!write_bytes(offset, written)) return fail("short_write");
        state.record_count++;
    }

    if (!render_record()) return fail("render_failed");

    const size_t offset =
        header_size + static_cast<size_t>(state.record_count) *
                          state.record_size;
    if (!write_bytes(offset, job.len)) return fail("short_write");

    state.record_count++;
    if (!Storage::flush_file(state.file)) return fail("flush_failed");
    if (!patch_record_count(state)) {
        service_state.patch_errors++;
        return fail("record_count_patch_failed");
    }

    mark_progress_write(state, false, 0);
    state.committed_count = state.record_count;
    service_state.last_error[0] = 0;
    return true;
}

bool process_str_record(const JobSlot &job, char *error_out) {
    if (error_out) error_out[0] = 0;

    const auto fail = [error_out](const char *error) {
        set_error(error);
        copy_cstr(error_out, AC_STORAGE_ERROR_MAX, error);
        return false;
    };

    if (!valid_path(job.path)) {
        return fail("bad_str_path");
    }
    if (!Storage::mounted()) {
        return fail("storage_not_mounted");
    }

    if (!ensure_parent_dirs(job.path)) {
        return fail("str_mkdir_failed");
    }

    EdfStrStorageWriteRequest request;
    request.path = job.path;
    request.header.patient_id = job.patient_id;
    request.header.recording_id = job.recording_id;
    request.header.start_date = job.start_date;
    request.header.start_time = job.start_time;
    request.header.record_count = 0;
    request.record = job.bytes;
    request.record_size = job.len;
    request.replace_existing = job.str_replace_existing;

    EdfStrStorageWriteResult result;
    if (!edf_str_storage_write(request, result)) {
        if (result.error_kind == EdfStrStorageErrorKind::Allocation) {
            log_alloc_failed(result.error ? result.error : "str_write", 0);
        } else if (result.error_kind == EdfStrStorageErrorKind::Publish) {
            service_state.patch_errors++;
        }
        return fail(result.error ? result.error : "str_write_failed");
    }

    if (result.timeline_rewritten) {
        Log::logf(CAT_EDF,
                  result.retention_applied ? LOG_INFO : LOG_WARN,
                  "STR timeline rewritten records=%lu fillers=%lu "
                  "merged=%lu discarded=%lu retention=%u\n",
                  static_cast<unsigned long>(result.record_count),
                  static_cast<unsigned long>(result.filler_records),
                  static_cast<unsigned long>(result.merged_records),
                  static_cast<unsigned long>(result.discarded_records),
                  result.retention_applied ? 1u : 0u);
    }

    service_state.last_error[0] = 0;
    return true;
}

bool write_file_exact(const char *path, const uint8_t *data, size_t len) {
    if (!valid_path(path) || (!data && len > 0)) return false;
    File file = Storage::open(path, "w");
    if (!file) return false;
    const size_t written = len > 0 ? file.write(data, len) : 0;
    file.flush();
    file.close();
    return written == len;
}

bool process_identification_files(const JobSlot &job) {
    if (!job.bytes || job.len == 0) {
        set_error("identification_empty");
        return false;
    }
    if (!Storage::mounted()) {
        set_error("storage_not_mounted");
        return false;
    }

    if (!write_file_exact(AC_EDF_IDENTIFICATION_JSON_PATH,
                          job.bytes,
                          job.len)) {
        set_error("identification_json_write_failed");
        log_worker_failure(LOG_WARN,
                           "identification_json_write_failed",
                           AC_EDF_IDENTIFICATION_JSON_PATH);
        return false;
    }

    uint8_t crc_le[4] = {};
    edf_identification_crc32_le(crc32_ieee(job.bytes, job.len), crc_le);
    if (!write_file_exact(AC_EDF_IDENTIFICATION_CRC_PATH,
                          crc_le,
                          sizeof(crc_le))) {
        set_error("identification_crc_write_failed");
        log_worker_failure(LOG_WARN,
                           "identification_crc_write_failed",
                           AC_EDF_IDENTIFICATION_CRC_PATH);
        return false;
    }

    service_state.last_error[0] = 0;
    return true;
}

bool process_close(const JobSlot &job) {
    OpenFile &state = open_files[file_index(job.kind)];
    const bool ok = close_file(state);
    mark_progress_closed(job.kind);
    refresh_open_file_count();
    set_error(ok ? "" : "close_failed");
    return ok;
}

bool process_close_all() {
    bool ok = true;
    for (size_t i = 0; i < AC_EDF_STORAGE_FILE_COUNT; ++i) {
        OpenFile &state = open_files[i];
        if (!close_file(state)) ok = false;
        mark_progress_closed(static_cast<StoredFileKind>(i));
    }

    refresh_open_file_count();
    set_error(ok ? "" : "close_failed");
    return ok;
}

bool close_active_read_file(const char *path = nullptr) {
    const bool closed = active_read.close(path);
    if (closed || !path) active_read_index = SIZE_MAX;
    return closed;
}

void request_read_release() {
    read_release_requested.store(true, std::memory_order_release);
    wake_service_task();
}

void finish_read_job(size_t index,
                     OperationOutcome outcome,
                     const char *error = nullptr) {
    if (index >= AC_STORAGE_PREPARED_READ_CAPACITY) return;

    uint8_t *bytes_to_free = nullptr;
    if (!lock_queue(50)) {
        set_error("read_finish_lock_failed");
        return;
    }

    ReadJob &job = read_jobs[index];
    if (!job.used) {
        unlock_queue();
        return;
    }

    const auto release = read_releases.finish(job.ticket);
    const bool abandoned = release == StorageSlotAction::Abandon;
    if (release == StorageSlotAction::Cancel) outcome = OperationOutcome::cancelled();

    StorageReadCompletion completion;
    completion.ticket = job.ticket;
    completion.outcome = outcome;
    completion.modified = job.modified;
    completion.file_size = job.file_size;
    copy_cstr(completion.error, sizeof(completion.error), error ? error : "");
    const bool owns_file = active_read_index == index;
    const bool retain = owns_file && job.retain_handle && !abandoned &&
        outcome.disposition == OperationDisposition::Succeeded &&
        read_retention_allowed.load(std::memory_order_acquire) &&
        !read_release_requested.load(std::memory_order_acquire) &&
        active_read_position < job.file_size;

    PreparedReadSlot *prepared_slot = nullptr;
    if (!abandoned &&
        outcome.disposition == OperationDisposition::Succeeded) {
        for (PreparedReadSlot &slot : prepared_reads) {
            if (!slot.used) {
                prepared_slot = &slot;
                break;
            }
        }
        if (!prepared_slot) {
            completion.outcome = OperationOutcome::failed();
            error = "prepared_read_slots_full";
            copy_cstr(completion.error,
                      sizeof(completion.error),
                      error);
        } else {
            prepared_slot->used = true;
            prepared_slot->handle =
                next_prepared_handle_locked(job.bytes_read);
            prepared_releases.admit(prepared_key(prepared_slot->handle));
            prepared_slot->bytes = job.bytes;
            completion.prepared = prepared_slot->handle;
            job.bytes = nullptr;
            prepared_read_count++;
        }
    }

    bytes_to_free = job.bytes;
    job.bytes = nullptr;
    job = {};
    if (read_job_count > 0) read_job_count--;

    ReadCompletionSlot *completion_slot = nullptr;
    if (!abandoned) {
        completion_slot = find_free_read_completion_locked();
    }
    // Admission reserves completion capacity for every live job.
    if (!abandoned) {
        assert(completion_slot);
        completion_slot->used = true;
        completion_slot->completion = completion;
    }

    if (!abandoned && completion_slot &&
        completion.outcome.disposition == OperationDisposition::Succeeded) {
        service_state.last_error[0] = 0;
    } else if (!abandoned && completion_slot &&
               completion.outcome.disposition ==
                   OperationDisposition::Failed) {
        set_error(error ? error : "read_failed");
    }

    processing_read = read_job_count > 0;
    unlock_queue();

    if (owns_file) {
        if (!retain || !prepared_slot || !completion_slot) close_active_read_file();
        active_read_index = SIZE_MAX;
    }

    Memory::free(bytes_to_free);
    if (completion_slot) notify_completion();
}

bool open_read_job(size_t index, const char *&error) {
    if (index >= AC_STORAGE_PREPARED_READ_CAPACITY) {
        error = "read_index_invalid";
        return false;
    }

    ReadJob &job = read_jobs[index];
    if (!job.used) {
        error = "read_job_missing";
        return false;
    }

    if (active_read_index != index) {
        active_read_index = SIZE_MAX;
        errno = 0;
        if (!active_read.open(job.path, job.ticket.generation,
                              job.whole_file_size_only ? job.requested_length : 0,
                              job.requested_length)) {
            const bool missing = errno == ENOENT;
            error = missing ? "read_not_found" : "read_open_failed";
            return false;
        }
        job.modified = active_read.modified;
        active_read_index = index;
    }

    if (!job.started && !job.tail_scan_initialized) {
        const size_t file_size = active_read.size;
        job.file_size = file_size;

        if (job.mode == StorageReadMode::TailLines) {
            const size_t window_length =
                std::min(job.requested_length, file_size);
            job.tail_file_size = file_size;
            job.tail_window_start = file_size - window_length;
            job.tail_scan_position = file_size;
            job.tail_scan_initialized = true;

            if (window_length == 0) {
                job.offset = file_size;
                job.started = true;
            } else {
                const size_t scratch_length =
                    std::min(window_length, AC_STORAGE_READ_STEP_BYTES);
                job.bytes = static_cast<uint8_t *>(
                    Memory::alloc_large(scratch_length, false));
                if (!job.bytes) {
                    error = "read_allocation_failed";
                    return false;
                }
            }
        } else {
            if (job.offset > file_size ||
                (job.offset == file_size && file_size != 0)) {
                error = "read_offset_out_of_range";
                return false;
            }

            const size_t available =
                file_size - static_cast<size_t>(job.offset);
            job.target_length = std::min(job.requested_length, available);

            if (job.target_length > 0) {
                job.bytes = static_cast<uint8_t *>(
                    Memory::alloc_large(job.target_length, false));
                if (!job.bytes) {
                    error = "read_allocation_failed";
                    return false;
                }
            }
            job.started = true;
        }
    }

    if (!job.started) return true;
    if (job.target_length == 0) return true;

    const uint64_t position = job.offset + job.bytes_read;
    if (position > UINT32_MAX ||
        (position != active_read_position &&
         !active_read.seek(static_cast<uint32_t>(position)))) {
        error = "read_seek_failed";
        return false;
    }
    active_read_position = position;
    return true;
}

bool prepare_tail_result(ReadJob &job, size_t start, const char *&error) {
    if (start > job.tail_file_size) {
        error = "tail_start_invalid";
        return false;
    }

    const size_t result_length = job.tail_file_size - start;
    uint8_t *result = nullptr;
    if (result_length > 0) {
        result = static_cast<uint8_t *>(
            Memory::alloc_large(result_length, false));
        if (!result) {
            error = "read_allocation_failed";
            return false;
        }
    }

    Memory::free(job.bytes);
    job.bytes = result;
    job.offset = start;
    job.target_length = result_length;
    job.bytes_read = 0;
    job.started = true;
    return true;
}

bool scan_tail_step(ReadJob &job, const char *&error) {
    if (!job.tail_scan_initialized || job.started || !job.bytes ||
        job.tail_scan_position <= job.tail_window_start) {
        error = "tail_scan_state_invalid";
        return false;
    }

    const size_t available =
        job.tail_scan_position - job.tail_window_start;
    const size_t requested =
        std::min(available, AC_STORAGE_READ_STEP_BYTES);
    const size_t block_start = job.tail_scan_position - requested;

    if (block_start > UINT32_MAX ||
        !active_read.seek(static_cast<uint32_t>(block_start))) {
        error = "read_seek_failed";
        return false;
    }

    active_read_position = block_start;
    const int read = active_read.read(job.bytes, requested);
    if (read > 0) active_read_position += static_cast<size_t>(read);
    if (read != static_cast<int>(requested)) {
        error = "read_short_file";
        return false;
    }

    if (!job.tail_suffix_initialized) {
        job.tail_suffix_lines = job.bytes[requested - 1] == '\n' ? 0 : 1;
        job.tail_suffix_initialized = true;
    }

    for (size_t i = requested; i > 0; --i) {
        if (job.bytes[i - 1] != '\n') continue;

        const size_t newline_position = block_start + i - 1;
        if (newline_position < job.tail_first_newline) {
            job.tail_first_newline = newline_position;
        }
        if (job.tail_suffix_lines >= job.tail_lines) {
            return prepare_tail_result(job, newline_position + 1, error);
        }
        job.tail_suffix_lines++;
    }

    job.tail_scan_position = block_start;
    if (job.tail_scan_position > job.tail_window_start) return true;

    size_t start = job.tail_window_start;
    if (start > 0) {
        start = job.tail_first_newline == SIZE_MAX
                    ? job.tail_file_size
                    : job.tail_first_newline + 1;
    }
    return prepare_tail_result(job, start, error);
}

bool process_read_step() {
    if (!lock_queue(50)) return false;
    const size_t index = select_read_job_locked();
    if (index == SIZE_MAX) {
        processing_read = false;
        unlock_queue();
        return false;
    }
    processing_read = true;
    const bool cancelled = read_releases.action(read_jobs[index].ticket) != StorageSlotAction::None;
    unlock_queue();

    if (cancelled) {
        finish_read_job(index, OperationOutcome::cancelled());
        return true;
    }

    ReadJob &job = read_jobs[index];
    const bool file_log_tail =
        job.mode == StorageReadMode::TailLines &&
        strcmp(job.path, AC_FILE_LOG_PATH) == 0;
    if (!job.started && file_log_tail) {
        if (!job.file_log_fence_captured) {
            job.file_log_fence_sequence =
                file_log_sink.capture_tail_fence();
            job.file_log_fence_captured = true;
        }

        if (!job.file_log_snapshot_active) {
            if (!file_log_sink.prepare_tail_read(
                    job.file_log_fence_sequence)) {
                return false;
            }
            job.file_log_snapshot_active = true;
        }
    }

    const char *error = nullptr;
    if (!Storage::mounted()) {
        finish_read_job(index,
                        OperationOutcome::failed(),
                        "storage_not_mounted");
        return true;
    }
    if (!open_read_job(index, error)) {
        finish_read_job(index, OperationOutcome::failed(), error);
        return true;
    }

    if (job.mode == StorageReadMode::TailLines && !job.started) {
        if (!scan_tail_step(job, error)) {
            finish_read_job(index, OperationOutcome::failed(), error);
        }
        return true;
    }

    if (job.target_length == 0) {
        finish_read_job(index, OperationOutcome::succeeded());
        return true;
    }

    const size_t remaining = job.target_length - job.bytes_read;
    const size_t step_bytes = job.lane == StorageReadLane::Report
        ? AC_STORAGE_REPORT_READ_STEP_BYTES
        : AC_STORAGE_READ_STEP_BYTES;
    const size_t requested = std::min(remaining, step_bytes);
    size_t received = 0;
    {
        const int read = active_read.read(job.bytes + job.bytes_read, requested);
        if (read > 0) received = static_cast<size_t>(read);
    }
    if (received == 0) {
        finish_read_job(index,
                        OperationOutcome::failed(),
                        "read_short_file");
        return true;
    }

    job.bytes_read += received;
    active_read_position += received;
    if (job.bytes_read == job.target_length) {
        finish_read_job(index, OperationOutcome::succeeded());
    }
    return true;
}

bool file_log_tail_read_active() {
    if (active_read_index >= AC_STORAGE_PREPARED_READ_CAPACITY) return false;

    const ReadJob &job = read_jobs[active_read_index];
    return job.used && job.file_log_snapshot_active &&
           job.mode == StorageReadMode::TailLines &&
           strcmp(job.path, AC_FILE_LOG_PATH) == 0;
}

bool process_browser_step() {
    return browser_service.step() == StorageBrowserStep::Working;
}

bool process_stream_step() {
    return stream_service.step();
}

bool process_foreground_step() {
    for (size_t attempt = 0; attempt < FOREGROUND_OPERATION_COUNT; ++attempt) {
        const size_t current = foreground_turn;
        foreground_turn =
            (foreground_turn + 1) % FOREGROUND_OPERATION_COUNT;

        bool worked = false;
        switch (static_cast<ForegroundOperation>(current)) {
            case ForegroundOperation::AtomicWrite:
                worked = atomic_write_service.step(
                    StorageAtomicWriteLane::Foreground);
                break;
            case ForegroundOperation::RangeWrite:
                worked = range_write_service.step(
                    StorageAtomicWriteLane::Foreground);
                break;
            case ForegroundOperation::Path:
                worked = path_service.step();
                break;
            case ForegroundOperation::Browser:
                worked = process_browser_step();
                break;
            case ForegroundOperation::Read:
                worked = process_read_step();
                break;
            case ForegroundOperation::Stream:
                worked = process_stream_step();
                break;
            case ForegroundOperation::Upload:
                worked = upload_service.step();
                break;
            case ForegroundOperation::Count:
                break;
        }
        if (worked) return true;
    }
    return false;
}

bool capture_job(JobType type) {
    return type == JobType::Open || type == JobType::Record ||
           type == JobType::NumericRecord;
}

void stop_capture(const char *error) {
    uint64_t duration_ms = 0;
    for (size_t i = 0; i < AC_EDF_STORAGE_FILE_COUNT; ++i) {
        auto &file = open_files[i];
        duration_ms = std::max(duration_ms,
            static_cast<uint64_t>(file.committed_count) * file.record_duration_ms);
        close_file(file, false);
        mark_progress_closed(static_cast<StoredFileKind>(i));
    }
    refresh_open_file_count();
    (void)Storage::refresh_space();

    xSemaphoreTake(queue_lock, portMAX_DELAY);
    if (++capture_fault.sequence == 0) ++capture_fault.sequence;
    capture_fault.active = true;
    capture_fault.paused = true;
    capture_fault.committed_duration_ms = duration_ms;
    copy_cstr(capture_fault.error, sizeof(capture_fault.error), error);
    capture_paused.store(true);
    unlock_queue();
}

bool process_job(JobSlot &job, char *str_error = nullptr) {
    if (capture_paused.load() && capture_job(job.type)) {
        if (job.type == JobType::Open) {
            mark_open_result(job, false, nullptr, "recording_paused");
        }
        return false;
    }

    switch (job.type) {
        case JobType::Open:
            return process_open(job);
        case JobType::Close:
            return process_close(job);
        case JobType::CloseAll:
            return process_close_all();
        case JobType::Record:
            return process_record(job);
        case JobType::NumericRecord:
            return process_numeric_record(job);
        case JobType::StrRecord:
            return process_str_record(job, str_error);
        case JobType::Identification:
            return process_identification_files(job);
        default:
            return process_record(job);
    }
}

bool process_usb_mode() {
    static uint16_t released = 0;
    static bool local_released = false;
    static bool sealing = false;
    static uint32_t initial_io_errors = 0;
    if (!StorageUsb::suspended()) {
        released = 0;
        local_released = false;
        sealing = false;
        return false;
    }
    const StorageUsbState state = StorageUsb::status().state;
    if (state == StorageUsbState::Shared || state == StorageUsbState::Error ||
        state == StorageUsbState::Restoring) return true;
    if (!StorageUsb::producers_stopped()) return false;
    // Cancelling preparation never needs to unmount a still-local filesystem.
    if (state == StorageUsbState::Returning && !local_released) {
        released = 0;
        sealing = false;
        StorageUsb::restored(Storage::mounted());
        return true;
    }

    if (!storage_resources_ready) {
        StorageUsb::fail("storage resources unavailable");
        return true;
    }

    if (!sealing) {
        initial_io_errors = Storage::io_error_count();
        Log::logf(CAT_STORAGE, LOG_INFO,
                  "[USB] preparing SD handoff; recording, reports and exports "
                  "paused; SD logging stops until return\n");
        sealing = true;
    }
    if (state == StorageUsbState::Preparing &&
        Storage::io_error_count() != initial_io_errors) {
        StorageUsb::fail("I/O error while closing local files");
        return true;
    }
    StorageUsb::seal_local_requests();
    if (!local_released) {
        if (!lock_queue(0)) return true;
        const bool edf_drained = queued == 0 && !processing_job;
        unlock_queue();
        if (!edf_drained) return false;

        if (!OximetryCsv::release_media()) return true;
        std::atomic_store(&published_session_directories, std::shared_ptr<const SessionDirectories>{});
        ReceiptMigration::release_media();
        ReportFallbackCleanup::release_media();

        if (!released) {
            (void)process_close_all();
            const bool overview_released = edf_overview.release_media();
            publish_edf_overview();
            if (!overview_released) return true;
        }
        for (size_t i = 0; i < AC_STORAGE_PREPARED_READ_CAPACITY; ++i) {
            finish_read_job(i, OperationOutcome::cancelled(), "storage_usb");
        }
        close_active_read_file();

        if (!lock_queue(0)) return true;
        const bool reads_drained = read_job_count == 0;
        unlock_queue();
        if (!reads_drained) return true;

        const auto release = [&](unsigned bit, auto &service) {
            if (!(released & (1u << bit)) && service.release_media()) {
                released |= 1u << bit;
            }
        };
        release(0, scan_service);
        release(1, browser_service);
        release(2, archive_service);
        release(3, delete_service);
        release(4, upload_service);
        release(5, stream_service);
        release(6, atomic_write_service);
        release(7, range_write_service);
        release(8, path_service);
        // File logging is best effort, including during SD handoff. Its lost
        // lines must not prevent a host from freeing space on a full card.
        const uint32_t log_errors_before = Storage::io_error_count();
        release(9, file_log_sink);
        if (!(released & (1u << 9))) (void)file_log_sink.step();
        initial_io_errors += Storage::io_error_count() - log_errors_before;

        if (released != 0x3ff) {
            if (!(released & (1u << 6))) {
                (void)atomic_write_service.step(StorageAtomicWriteLane::Foreground);
                (void)atomic_write_service.step(StorageAtomicWriteLane::Maintenance);
            }
            if (!(released & (1u << 7))) {
                (void)range_write_service.step(StorageAtomicWriteLane::Foreground);
                (void)range_write_service.step(StorageAtomicWriteLane::Maintenance);
            }
            if (!(released & (1u << 8))) (void)path_service.step();
            return true;
        }
        const bool flushed = Storage::finish_write_handles();
        if (state == StorageUsbState::Preparing &&
            (!flushed || Storage::io_error_count() != initial_io_errors)) {
            StorageUsb::fail("I/O error while closing local files");
            return true;
        }

        // Never replay pre-USB file positions into report capture after remount.
        if (!lock_queue(0)) return true;
        published_edf_progress.reset();
        for (auto &change : pending_report_source_changes) change = {};
        pending_report_source_change_count = 0;
        unlock_queue();
        if (edf_progress_state) {
            for (auto &file : edf_progress_state->files) file = {};
            edf_progress_dirty = true;
        }
        local_released = true;
    }

    if (state == StorageUsbState::Preparing) {
        (void)StorageUsb::share();
    } else if (StorageUsb::poll()) {
        const bool mounted = Storage::mounted() || Storage::retry_mount();
        if (mounted) recover_str_storage_artifacts();
        if (mounted) {
            // Reset before publishing return: a new request may arrive before
            // this task gets another turn in Local state.
            released = 0;
            local_released = false;
            sealing = false;
        }
        StorageUsb::restored(mounted);
    }
    return true;
}

void task_entry(void *) {
    initialize_edf_progress();
    publish_edf_progress();
    recover_str_storage_artifacts();

    uint32_t batch_started_us = micros();
    size_t batch_steps = 0;

    for (;;) {
        bool did_work = false;
        const bool capture_running = storage_therapy_active.load() &&
                                      !capture_paused.load();
        delete_service.set_paused(!delete_work_allowed.load() || capture_running);
        if (!Storage::mounted()) {
            ReceiptMigration::release_media();
            ReportFallbackCleanup::release_media();
        }
        else if (!delete_work_allowed.load() || capture_running) ReceiptMigration::pause();

        reclaim_released_reads();

        if (read_release_requested.exchange(false, std::memory_order_acq_rel)) {
            if (active_read_index != SIZE_MAX) {
                read_jobs[active_read_index].retain_handle = false;
            }
            close_active_read_file();
        } else if (!read_retention_allowed.load(std::memory_order_acquire) &&
                   active_read_index == SIZE_MAX) {
            close_active_read_file();
        }
        const uint32_t now_ms = millis();
        if (process_usb_mode()) {
            const auto state = StorageUsb::status().state;
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(
                state == StorageUsbState::Preparing ||
                state == StorageUsbState::Returning ? 10 : 1000));
            batch_started_us = micros();
            batch_steps = 0;
            continue;
        }
        if (process_mount_recovery(now_ms) ||
            process_storage_resource_recovery(now_ms)) {
            did_work = true;
        } else {
            bool have_job = false;
            bool edf_queue_drained = false;
            size_t slot_index = SIZE_MAX;
            const bool storage_mounted = Storage::mounted();
            OximetryCsv::set_mounted(storage_mounted);
            if (lock_queue(50)) {
                if (storage_mounted && slot_storage_available() &&
                    queued > 0 && !processing_job) {
                    slot_index = head;
                    head = (head + 1) % AC_EDF_STORAGE_QUEUE_CAPACITY;
                    queued--;
                    processing_job = true;
                    have_job = true;
                }
                edf_queue_drained = queued == 0 && !processing_job;
                unlock_queue();
            }

            if (have_job) {
                close_active_read_file();
                if (slots[slot_index].type != JobType::Open) {
                    Storage::release_write_handles();
                }
                char str_error[AC_STORAGE_ERROR_MAX] = {};
                const bool is_str_record =
                    slots[slot_index].type == JobType::StrRecord;
                const auto type = slots[slot_index].type;
                const bool capturing = !capture_paused.load() &&
                    (capture_job(type) || type == JobType::Close ||
                     type == JobType::CloseAll);
                const bool completed = process_job(
                    slots[slot_index], is_str_record ? str_error : nullptr);
                if (capturing && !completed) {
                    char error[AC_STORAGE_ERROR_MAX];
                    copy_cstr(error, sizeof(error), service_state.last_error);
                    stop_capture(error);
                }
                if (completed && slots[slot_index].type == JobType::StrRecord) {
                    queue_report_source_change(slots[slot_index]);
                }
                xSemaphoreTake(queue_lock, portMAX_DELAY);
                if (completed &&
                    slots[slot_index].type == JobType::NumericRecord) {
                    if (++capture_fault.write_sequence == 0) {
                        ++capture_fault.write_sequence;
                    }
                    capture_fault.active = false;
                    capture_fault.error[0] = 0;
                }
                bool str_completion_published = false;
                if (is_str_record &&
                    edf_str_completion.completion.ticket ==
                        slots[slot_index].str_ticket) {
                    edf_str_completion.completion.outcome =
                        completed ? OperationOutcome::succeeded()
                                  : OperationOutcome::failed();
                    copy_cstr(edf_str_completion.completion.error,
                              sizeof(edf_str_completion.completion.error),
                              completed ? "" : str_error);
                    edf_str_completion.ready = true;
                    str_completion_published = true;
                }
                clear_slot(slots[slot_index]);
                processing_job = false;
                unlock_queue();
                if (str_completion_published) notify_completion();
                did_work = true;
                file_log_burst = 0;
            } else {
                // Reports wait for queued EDF writes, including across yields.
                if (edf_queue_drained) publish_edf_progress();

                if (edf_queue_drained || !storage_mounted) {
                    did_work = edf_overview.poll(
                        storage_mounted,
                        overview_scan_allowed.load(std::memory_order_acquire),
                        now_ms);
                    publish_edf_overview();
                }

                const bool foreground_due =
                    file_log_burst >= AC_FILE_LOG_DRAIN_BUDGET;
                const bool tail_read_active = file_log_tail_read_active();

                if (storage_mounted && OximetryCsv::live_step(now_ms)) {
                    did_work = true;
                } else if (!foreground_due && !tail_read_active &&
                    file_log_sink.step()) {
                    did_work = true;
                    file_log_burst++;
                } else if (process_foreground_step()) {
                    did_work = true;
                    file_log_burst = 0;
                } else if (atomic_write_service.step(
                               StorageAtomicWriteLane::Maintenance)) {
                    did_work = true;
                } else if (range_write_service.step(
                               StorageAtomicWriteLane::Maintenance)) {
                    did_work = true;
                } else if (scan_service.step()) {
                    did_work = true;
                } else if (archive_service.step()) {
                    did_work = true;
                } else if (delete_service.step()) {
                    did_work = true;
                } else if (foreground_due && !tail_read_active &&
                           file_log_sink.step()) {
                    did_work = true;
                    file_log_burst++;
                } else if (storage_mounted && !capture_running &&
                           overview_scan_allowed.load() && OximetryCsv::archive_step(now_ms)) {
                    did_work = true;
                } else if (Storage::poll(capacity_update_allowed.load() &&
                                         !capture_running)) {
                    did_work = true;
                } else if (storage_mounted && !capture_running && !StorageUsb::suspended() &&
                           delete_work_allowed.load() &&
                           (ReceiptMigration::step(now_ms) || ReportFallbackCleanup::step(now_ms))) {
                    did_work = true;
                }
            }
        }

        if (deliver_report_source_change()) did_work = true;

        if (did_work) {
            // Recheck EDF before every step; bound consecutive work, not an SD call.
            if (storage_work_batch_can_continue(
                    ++batch_steps, micros() - batch_started_us)) {
                continue;
            }

            vTaskDelay(1);
        } else {
            ulTaskNotifyTake(pdTRUE,
                             pdMS_TO_TICKS(
                                 AC_STORAGE_SERVICE_IDLE_TICK_MS));
        }

        batch_started_us = micros();
        batch_steps = 0;
    }
}

template <typename Prepare>
EdfStorageEnqueueResult try_enqueue_prepared_slot(
    Prepare prepare,
    const char *prepare_error,
    bool report_busy,
    OperationTicket *ticket_out = nullptr,
    uint32_t ticket_generation = 0,
    uint32_t lock_timeout_ms = 10,
    EdfStorageEnqueueBlock *block = nullptr) {
    if (block) *block = {};
    if (ticket_out) *ticket_out = {};
    if (!service_state.initialized) begin();
    if (!service_state.available) {
        if (block) block->reason = "storage_unavailable";
        return EdfStorageEnqueueResult::Busy;
    }
    if (!lock_queue(lock_timeout_ms)) {
        if (block) block->reason = "storage_lock";
        if (report_busy) {
            service_state.queue_drops++;
            set_error("queue_lock_failed");
            log_worker_failure(LOG_WARN, "queue_lock_failed");
        }
        return EdfStorageEnqueueResult::Busy;
    }
    if (block) block->used_slots = queued + (processing_job ? 1 : 0);
    if (!slot_storage_available()) {
        if (block) block->reason = "storage_buffers";
        unlock_queue();
        return EdfStorageEnqueueResult::Busy;
    }

    if (!storage_local_requests_enabled.load()) {
        unlock_queue();
        return EdfStorageEnqueueResult::Rejected;
    }

    if (ticket_out && edf_str_completion.completion.ticket.valid()) {
        if (block) block->reason = "storage_completion";
        unlock_queue();
        return EdfStorageEnqueueResult::Busy;
    }

    if (free_slots() == 0) {
        if (block) block->reason = "storage_queue";
        unlock_queue();
        if (report_busy) {
            service_state.queue_drops++;
            set_error("queue_full");
            log_worker_failure(LOG_WARN, "queue_full");
        }
        return EdfStorageEnqueueResult::Busy;
    }

    JobSlot &job = slots[tail];
    clear_slot(job);
    if (!prepare(job)) {
        unlock_queue();
        set_error(prepare_error);
        log_worker_failure(LOG_WARN, prepare_error, job.path);
        return EdfStorageEnqueueResult::Rejected;
    }

    if (capture_paused.load() && capture_job(job.type)) {
        clear_slot(job);
        unlock_queue();
        return EdfStorageEnqueueResult::Rejected;
    }

    if (ticket_out) {
        const OperationTicket ticket =
            next_edf_str_ticket_locked(ticket_generation);
        job.str_ticket = ticket;
        edf_str_completion = {};
        edf_str_completion.completion.ticket = ticket;
        *ticket_out = ticket;
    }

    if (job.type == JobType::Open) job.admitted_ms = millis();
    tail = (tail + 1) % AC_EDF_STORAGE_QUEUE_CAPACITY;
    queued++;
    unlock_queue();

    wake_service_task();
    return EdfStorageEnqueueResult::Accepted;
}

template <typename Prepare>
bool enqueue_prepared_slot(Prepare prepare, const char *prepare_error) {
    return try_enqueue_prepared_slot(prepare, prepare_error, true) ==
           EdfStorageEnqueueResult::Accepted;
}

template <typename Prepare, typename Render>
bool enqueue_rendered_slot(Prepare prepare,
                           Render render,
                           const char *render_error) {
    return enqueue_prepared_slot(
        [&](JobSlot &job) {
            prepare(job);

            size_t written = 0;
            if (!render(job, written)) return false;

            job.len = written;
            return true;
        },
        render_error);
}

OperationSubmission submit_edf_str_write(
    const StorageEdfStrWriteCommand &command) {
    if (!valid_path(command.path) || !command.record.digital_samples ||
        command.record.sample_count != AC_EDF_STR_DATA_SAMPLES_PER_RECORD ||
        edf_str_record_size() > AC_EDF_STORAGE_SLOT_BYTES) {
        return OperationSubmission::rejected();
    }

    OperationTicket ticket;
    const EdfStorageEnqueueResult result = try_enqueue_prepared_slot(
        [&](JobSlot &job) {
            job.type = JobType::StrRecord;
            job.str_replace_existing = command.replace_existing;
            job.source_change_day = command.changed_day;
            copy_cstr(job.path, sizeof(job.path), command.path);
            copy_cstr(job.patient_id, sizeof(job.patient_id),
                      command.header.patient_id);
            copy_cstr(job.recording_id, sizeof(job.recording_id),
                      command.header.recording_id);
            copy_cstr(job.start_date, sizeof(job.start_date),
                      command.header.start_date);
            copy_cstr(job.start_time, sizeof(job.start_time),
                      command.header.start_time);

            size_t written = 0;
            if (!edf_render_str_record(command.record,
                                       job.bytes,
                                       AC_EDF_STORAGE_SLOT_BYTES,
                                       written)) {
                return false;
            }

            job.len = written;
            return true;
        },
        "str_render_failed",
        false,
        &ticket,
        command.generation,
        0);

    if (result == EdfStorageEnqueueResult::Accepted) {
        return OperationSubmission::accepted(ticket);
    }
    if (result == EdfStorageEnqueueResult::Busy) {
        return OperationSubmission::busy();
    }
    return OperationSubmission::rejected();
}

bool take_edf_str_completion(
    OperationTicket ticket,
    StorageEdfStrWriteCompletion &completion) {
    if (!ticket.valid() || !lock_queue(0)) return false;

    if (!edf_str_completion.ready ||
        edf_str_completion.completion.ticket != ticket) {
        unlock_queue();
        return false;
    }

    completion = edf_str_completion.completion;
    edf_str_completion = {};
    unlock_queue();
    return true;
}

}  // namespace

void set_completion_callback(void (*callback)()) {
    completion_callback.store(callback, std::memory_order_release);
}

void begin() {
    if (service_state.initialized) return;
    if (!queue_lock) queue_lock = xSemaphoreCreateMutex();
    if (!queue_lock) {
        service_state.available = false;
        return;
    }
    StorageUsb::begin(wake_service_task);

    storage_resources_ready = initialize_storage_resources();
    storage_resource_retry_attempt = 0;
    storage_resource_retry_at_ms =
        storage_resources_ready
            ? 0
            : millis() + STORAGE_RESOURCE_RETRY_MIN_MS;

    const StorageStatus storage = Storage::status();
    mount_retry_attempt = 0;
    mount_retry_at_ms =
        storage.configured && storage.state == StorageState::NotPresent
            ? millis() + STORAGE_MOUNT_RETRY_MIN_MS
            : 0;

    if (!task) {
        Storage::set_read_release_callback(close_active_read_file);
        Storage::set_path_change_callback(storage_path_changed);

        const BaseType_t created =
            xTaskCreatePinnedToCore(task_entry, "ac_storage",
                                    AC_STORAGE_SERVICE_TASK_STACK, nullptr,
                                    AC_STORAGE_SERVICE_TASK_PRIO, &task,
                                    AC_STORAGE_SERVICE_TASK_CORE);
        if (created != pdPASS || !task) {
            service_state.available = false;
            set_storage_task_available(false);
            set_error("task_create_failed");
            Log::logf(CAT_EDF, LOG_ERROR,
                      "storage worker task create failed\n");
            return;
        }
    }
    service_state.initialized = true;
    service_state.available = true;
    set_storage_task_available(true);

    Log::logf(CAT_STORAGE, LOG_DEBUG,
              "service ready edf_q=%u read_q=%u slot=%u psram=%s "
              "resources=%s\n",
              static_cast<unsigned>(service_state.edf_capacity),
              static_cast<unsigned>(AC_STORAGE_PREPARED_READ_CAPACITY),
              static_cast<unsigned>(AC_EDF_STORAGE_SLOT_BYTES),
              Memory::psram_available() ? "yes" : "no",
              storage_resources_ready ? "ready" : "recovering");
}

void notify_oximetry_publication(const ReportOximetryChange &change) {
    portENTER_CRITICAL(&oximetry_change_lock);
    pending_oximetry_change.merge(change);
    if (change.file_published) pending_publication_days.add(change.source, change.directory_day);
    portEXIT_CRITICAL(&oximetry_change_lock);
    wake_service_task();
}

bool set_report_source_change_callback(StorageSourceChangeCallback callback,
                                       void *context) {
    if (!service_state.initialized) begin();
    if (!service_state.initialized || !lock_queue(50)) return false;

    report_source_change_callback = callback;
    report_source_change_context = context;
    unlock_queue();
    wake_service_task();
    return true;
}

bool request_mount() {
    if (StorageUsb::suspended()) return false;
    if (!service_state.initialized || !service_state.available) return false;

    bool expected = false;
    if (!mount_retry_requested.compare_exchange_strong(expected, true)) {
        return false;
    }

    wake_service_task();
    return true;
}

std::shared_ptr<const StorageScanChildren> edf_session_directories(uint32_t session_id) {
    const auto snapshot = std::atomic_load(&published_session_directories);
    if (!snapshot || snapshot->session_id != session_id) return {};
    return {snapshot, &snapshot->days};
}

bool enqueue_edf_open_numeric(const char *path,
                              const EdfFileSchema &schema,
                              const EdfHeaderInfo &info, uint32_t session_id,
                              EdfStorageOpenHandle *handle) {
    if (handle) *handle = {};
    if (!valid_path(path) || schema.signal_count == 0) return false;
    const size_t header_size = edf_header_size(schema);
    if (header_size > AC_EDF_STORAGE_SLOT_BYTES) return false;
    if (!service_state.initialized) begin();
    if (!service_state.available) return false;
    const StoredFileKind kind = stored_kind(schema.kind);
    const EdfStorageOpenHandle reserved = reserve_open_handle(kind);
    if (!reserved.valid()) return false;

    const bool queued = enqueue_prepared_slot(
        [&](JobSlot &job) {
            job.type = JobType::Open;
            job.kind = kind;
            job.request_id = reserved.request_id;
            job.session_id = session_id;
            job.record_count = info.record_count;
            job.record_size = edf_record_size(schema);
            copy_cstr(job.path, sizeof(job.path), path);
            copy_cstr(job.patient_id, sizeof(job.patient_id),
                      info.patient_id);
            copy_cstr(job.recording_id, sizeof(job.recording_id),
                      info.recording_id);
            copy_cstr(job.start_date, sizeof(job.start_date),
                      info.start_date);
            copy_cstr(job.start_time, sizeof(job.start_time),
                      info.start_time);
            job.len = header_size;
            return copy_numeric_schema(job, schema);
        },
        "header_schema_snapshot_failed");
    if (!queued) return false;
    if (handle) *handle = reserved;
    return true;
}

bool enqueue_edf_open_annotation(const char *path,
                                 EdfAnnotationKind kind,
                                 const EdfHeaderInfo &info, uint32_t session_id,
                                 EdfStorageOpenHandle *handle) {
    if (handle) *handle = {};
    if (!valid_path(path)) return false;
    if (!service_state.initialized) begin();
    if (!service_state.available) return false;
    const StoredFileKind stored = stored_kind(kind);
    const EdfStorageOpenHandle reserved = reserve_open_handle(stored);
    if (!reserved.valid()) return false;

    const bool queued = enqueue_prepared_slot(
        [&](JobSlot &job) {
            job.type = JobType::Open;
            job.kind = stored;
            job.request_id = reserved.request_id;
            job.session_id = session_id;
            job.record_count = info.record_count;
            job.record_size = edf_annotation_record_size();
            job.recording_start = true;
            copy_cstr(job.path, sizeof(job.path), path);
            copy_cstr(job.patient_id, sizeof(job.patient_id), info.patient_id);
            copy_cstr(job.recording_id, sizeof(job.recording_id), info.recording_id);
            copy_cstr(job.start_date, sizeof(job.start_date), info.start_date);
            copy_cstr(job.start_time, sizeof(job.start_time), info.start_time);
            return true;
        },
        "annotation_open_prepare_failed");

    if (!queued) return false;
    if (handle) *handle = reserved;
    return true;
}

EdfStorageEnqueueResult enqueue_edf_numeric_record(
    const EdfFileSchema &schema,
    const EdfCompletedRecordView &record,
    EdfStorageEnqueueBlock *block) {
    return try_enqueue_prepared_slot(
        [&](JobSlot &job) {
            return prepare_numeric_record_job(job, schema, record);
        },
        "record_snapshot_failed",
        false, nullptr, 0, 10, block);
}

bool enqueue_edf_annotation_record(EdfAnnotationKind kind,
                                   const EdfAnnotationRecord &record) {
    if (edf_annotation_record_size() > AC_EDF_STORAGE_SLOT_BYTES) return false;
    return enqueue_rendered_slot(
        [&](JobSlot &job) {
            job.type = JobType::Record;
            job.kind = stored_kind(kind);
        },
        [&](JobSlot &job, size_t &written) {
            return edf_render_annotation_record(record,
                                                job.bytes,
                                                AC_EDF_STORAGE_SLOT_BYTES,
                                                written);
        },
        "annotation_render_failed");
}

StorageEdfStrPort &edf_str_port() {
    return service_edf_str_port;
}

bool enqueue_edf_identification_files(const std::string &json) {
    if (json.empty() || json.size() > AC_EDF_STORAGE_SLOT_BYTES) {
        return false;
    }
    return enqueue_rendered_slot(
        [&](JobSlot &job) {
            job.type = JobType::Identification;
            copy_cstr(job.path,
                      sizeof(job.path),
                      AC_EDF_IDENTIFICATION_JSON_PATH);
        },
        [&](JobSlot &job, size_t &written) {
            memcpy(job.bytes, json.data(), json.size());
            written = json.size();
            return true;
        },
        "identification_render_failed");
}

bool enqueue_edf_close_numeric(EdfFileKind kind) {
    return enqueue_prepared_slot(
        [&](JobSlot &job) {
            job.type = JobType::Close;
            job.kind = stored_kind(kind);
            return true;
        },
        "numeric_close_prepare_failed");
}

bool enqueue_edf_close_annotation(EdfAnnotationKind kind) {
    return enqueue_prepared_slot(
        [&](JobSlot &job) {
            job.type = JobType::Close;
            job.kind = stored_kind(kind);
            return true;
        },
        "annotation_close_prepare_failed");
}

EdfStorageEnqueueResult enqueue_edf_close_all(EdfStorageEnqueueBlock *block) {
    return try_enqueue_prepared_slot(
        [](JobSlot &job) {
            job.type = JobType::CloseAll;
            return true;
        },
        "close_all_prepare_failed",
        false, nullptr, 0, 10, block);
}

StorageReadPort &read_port() {
    return service_read_port;
}

StorageStatusPort &status_port() {
    return service_status_port;
}

StorageStreamPort &stream_port() {
    return stream_service;
}

StoragePathPort &path_port() {
    return path_service;
}

StorageAtomicWritePort &atomic_write_port() {
    return atomic_write_service;
}

StorageRangeWritePort &range_write_port() {
    return range_write_service;
}

StorageScanPort &scan_port() {
    return scan_service;
}

StorageBrowserPort &browser_port() {
    return browser_service;
}

StorageUploadPort &upload_port() {
    return upload_service;
}

bool take_uploaded_path(char *path, size_t path_size) {
    return upload_service.take_published_path(path, path_size);
}

StorageArchivePort &archive_port() {
    return archive_service;
}

StorageDeletePort &delete_port() {
    return delete_service;
}

FileLogSinkPort &file_log_port() {
    (void)file_log_sink.begin(wake_service_task);
    return file_log_sink;
}

void publish_activity(const ActivitySnapshot &activity,
                      bool ota_storage_upload_active) {
    read_retention_allowed.store(
        !activity.therapy_active && !activity.ota_install_active &&
        !activity.manual_update_check_active &&
        !activity.export_work_claimed, std::memory_order_release);
    range_write_service.set_retention_allowed(
        !activity.therapy_active && !activity.ota_install_active &&
        !activity.manual_update_check_active &&
        !activity.export_work_claimed);

    storage_therapy_active.store(activity.therapy_active,
                                 std::memory_order_release);
    capacity_update_allowed.store(!activity.realtime_stream_active &&
                                  !activity.ota_install_active);
    file_log_sink.set_rotation_allowed(!activity.therapy_active &&
                                       !activity.ota_install_active);
    // Report and export jobs build their own inventories through the scan
    // service. Foreground reads already outrank bounded scan steps in the
    // storage task, so pausing scans for either owner deadlocks that owner on
    // its own inventory request.
    const bool scan_paused =
        activity.therapy_active || activity.realtime_stream_active ||
        activity.ota_install_active;
    overview_scan_allowed.store(!scan_paused, std::memory_order_release);
    const bool maintenance_paused =
        scan_paused || activity.foreground_report_demand ||
        activity.manual_update_check_active ||
        activity.export_work_claimed;
    const bool upload_paused =
        activity.therapy_active ||
        (activity.ota_install_active && !ota_storage_upload_active);

    upload_service.set_paused(upload_paused);
    scan_service.set_paused(scan_paused);
    archive_service.set_paused(maintenance_paused);
    delete_work_allowed.store(!activity.realtime_stream_active &&
        !activity.ota_install_active && !activity.foreground_report_demand &&
        !activity.manual_update_check_active && !activity.export_work_claimed);
    wake_service_task();
}

StorageSlotSnapshot slot_snapshot() {
    const auto reads = read_releases.counts();
    const auto prepared = prepared_releases.counts();
    const auto scans = scan_service.slot_counts();
    const auto paths = path_service.slot_counts();

    return {reads.active, prepared.active, reads.completed,
            scans.active, scans.completed, paths.active, paths.completed,
            reads.pending + prepared.pending + scans.pending + paths.pending};
}

StorageWorkloadSnapshot workload_snapshot() {
    StorageWorkloadSnapshot out;
    const bool upload_active = upload_service.active();

    if (!lock_queue()) return out;

    out.valid = true;
    out.available = service_state.available;
    out.busy = processing_job || processing_read || upload_active;
    out.maintenance_active =
        maintenance_owner.load() != MaintenanceOwner::None;
    out.edf_queued = queued;
    out.open_file_count = service_state.open_file_count;
    unlock_queue();
    return out;
}

StorageAdmissionResult storage_request_admission(
    StorageAdmissionKind kind) {
    if (StorageUsb::suspended()) return StorageAdmissionResult::Busy;

    const bool recovery_access = capture_paused.load() &&
        (kind == StorageAdmissionKind::BrowserRead ||
         kind == StorageAdmissionKind::BrowserDownload ||
         kind == StorageAdmissionKind::Maintenance);
    const StorageAdmissionResult availability =
        storage_request_availability(
            Storage::mounted(),
            storage_therapy_active.load(std::memory_order_acquire) &&
                !recovery_access);
    if (availability != StorageAdmissionResult::Accepted) {
        return availability;
    }

    if (kind == StorageAdmissionKind::Upload) return availability;

    if (kind == StorageAdmissionKind::BrowserRead) {
        return StorageAdmissionResult::Accepted;
    }

    if (kind == StorageAdmissionKind::BrowserDownload) {
        return delete_service.active()
            ? StorageAdmissionResult::Busy
            : StorageAdmissionResult::Accepted;
    }

    const StorageWorkloadSnapshot workload = workload_snapshot();
    return storage_workload_admission(
        kind,
        workload,
        archive_service.active(),
        delete_service.active());
}

bool try_edf_overview_snapshot(EdfRecordingOverviewSnapshot &out) {
    if (!lock_queue(0)) return false;

    out = published_edf_overview;
    unlock_queue();
    return true;
}

StorageEdfStatusSnapshot edf_status_snapshot() {
    StorageEdfStatusSnapshot out;
    const bool upload_active = upload_service.active();

    if (!lock_queue()) return out;

    out.busy = processing_job || processing_read || upload_active;
    out.capacity = service_state.edf_capacity;
    out.queued = queued;
    out.open_file_count = service_state.open_file_count;
    out.queue_drops = service_state.queue_drops;
    out.patch_errors = service_state.patch_errors;
    copy_cstr(out.last_error, sizeof(out.last_error), service_state.last_error);
    unlock_queue();
    return out;
}

bool try_edf_capture_fault(EdfCaptureFault &out) {
    if (!lock_queue(0)) return false;

    out = capture_fault;
    unlock_queue();
    return true;
}

bool retry_edf_capture(uint32_t fault_sequence) {
    const auto space = Storage::space_snapshot();
    if (!space.known || space.free_bytes < StorageSpacePolicy::EdfRecoveryReserve ||
        delete_service.active() || !lock_queue(0)) return false;

    const bool ready = capture_fault.sequence == fault_sequence &&
        capture_fault.paused && queued == 0 && !processing_job &&
        service_state.open_file_count == 0 && storage_local_requests_enabled.load();
    if (ready) {
        capture_fault.paused = false;
        capture_paused.store(false);
    }
    unlock_queue();
    return ready;
}

#if AC_STACK_PROFILE_ENABLED
uint32_t stack_high_water_bytes() {
    return task ? uxTaskGetStackHighWaterMark(task) : 0;
}
#endif

EdfStorageOpenRead edf_open_result(const EdfStorageOpenHandle &handle,
                                   EdfStorageOpenResult &result) {
    result = {};
    if (!handle.valid()) return EdfStorageOpenRead::Invalid;
    const size_t index = edf_storage_file_index(handle.file);
    if (index >= AC_EDF_STORAGE_FILE_COUNT) return EdfStorageOpenRead::Invalid;

    if (!lock_queue(0)) return EdfStorageOpenRead::Unavailable;

    const OpenRequestResult stored = open_results[index];
    unlock_queue();

    if (stored.request_id == handle.request_id && stored.complete) {
        result.complete = true;
        result.success = stored.success;
        result.open = stored.open;
        result.resumed = stored.resumed;
        result.record_count = stored.record_count;
        result.published_ms = stored.published_ms;
        copy_cstr(result.path, sizeof(result.path), stored.path);
        copy_cstr(result.error, sizeof(result.error), stored.error);
        return EdfStorageOpenRead::Known;
    }

    if (stored.request_id > handle.request_id) {
        result.complete = true;
        result.success = false;
        result.superseded = true;
        copy_cstr(result.error, sizeof(result.error), "open_superseded");
    }
    return EdfStorageOpenRead::Known;
}

}  // namespace StorageService

}  // namespace aircannect
