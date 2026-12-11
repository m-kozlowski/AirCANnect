#pragma once

#include "storage_manager.h"

#include <stddef.h>
#include <stdint.h>
#include <memory>
#include <string>

#include "board.h"
#include "edf_recording_overview.h"
#include "edf_storage_progress.h"
#include "edf_file_writer.h"
#include "file_log_sink_port.h"
#include "runtime_snapshots.h"
#include "report_source_change.h"
#include "storage_archive_port.h"
#include "storage_admission.h"
#include "storage_atomic_write_port.h"
#include "storage_browser_port.h"
#include "storage_delete_port.h"
#include "storage_path_port.h"
#include "storage_range_write_port.h"
#include "storage_read_port.h"
#include "storage_scan_port.h"
#include "storage_stream_port.h"
#include "storage_edf_str_port.h"
#include "storage_upload_port.h"

namespace aircannect {

// Keep enough room for bounded gap publication and concurrent EDF work.
// Session shutdown uses one close-all marker after its final numeric records.
static constexpr size_t AC_EDF_STORAGE_QUEUE_CAPACITY = 12;
static constexpr size_t AC_EDF_STORAGE_SLOT_BYTES = 6144;

static constexpr uint32_t AC_STORAGE_SERVICE_TASK_STACK = 6144;
static constexpr uint8_t AC_STORAGE_SERVICE_TASK_PRIO = 1;
static constexpr uint8_t AC_STORAGE_SERVICE_TASK_CORE = 0;
static constexpr uint32_t AC_STORAGE_SERVICE_IDLE_TICK_MS = 1000;
static constexpr size_t AC_STORAGE_SERVICE_BATCH_STEPS = 4;
static constexpr uint32_t AC_STORAGE_SERVICE_BATCH_US = 8000;

constexpr bool storage_work_batch_can_continue(size_t steps, uint32_t elapsed_us) {
    return steps < AC_STORAGE_SERVICE_BATCH_STEPS &&
           elapsed_us < AC_STORAGE_SERVICE_BATCH_US;
}

static constexpr size_t AC_STORAGE_PREPARED_READ_CAPACITY = 4;
static constexpr size_t AC_STORAGE_READ_STEP_BYTES = 4096;
static constexpr size_t AC_STORAGE_REPORT_READ_STEP_BYTES = 16 * 1024;

static constexpr size_t AC_EDF_STORAGE_PATIENT_ID_MAX = 80;
static constexpr size_t AC_EDF_STORAGE_RECORDING_ID_MAX = 96;

enum class EdfStorageFileIndex : uint8_t {
    Brp,
    Pld,
    Sa2,
    Tcv,
    Eve,
    Csl,
    Count,
};

static constexpr size_t AC_EDF_STORAGE_FILE_COUNT =
    static_cast<size_t>(EdfStorageFileIndex::Count);
static_assert(AC_EDF_STORAGE_FILE_COUNT ==
                  AC_EDF_STORAGE_PROGRESS_FILE_COUNT,
              "EDF storage progress must cover every EDF file slot");

constexpr size_t edf_storage_file_index(EdfStorageFileIndex index) {
    return static_cast<size_t>(index);
}

struct EdfStorageOpenHandle {
    EdfStorageFileIndex file = EdfStorageFileIndex::Count;
    uint32_t request_id = 0;

    bool valid() const {
        return file != EdfStorageFileIndex::Count && request_id != 0;
    }
};

struct EdfStorageOpenResult {
    bool complete = false;
    bool success = false;
    bool superseded = false;
    bool open = false;
    bool resumed = false;
    uint32_t record_count = 0;
    uint32_t published_ms = 0;
    char path[80] = {};
    char error[96] = {};
};

enum class EdfStorageOpenRead : uint8_t {
    Invalid,
    Unavailable,
    Known,
};

enum class EdfStorageEnqueueResult : uint8_t {
    Accepted,
    Busy,
    Rejected,
};

struct EdfStorageEnqueueBlock {
    const char *reason = nullptr;
    // Includes the worker's occupied slot; -1 means no snapshot was available.
    int used_slots = -1;
};

struct StorageSlotSnapshot {
    unsigned read_jobs;
    unsigned prepared_reads;
    unsigned read_completions;
    unsigned scan_jobs;
    unsigned scan_completions;
    unsigned path_jobs;
    unsigned path_completions;
    unsigned pending_releases;
};

struct StorageWorkloadSnapshot {
    bool valid = false;
    bool available = false;
    bool busy = true;
    bool maintenance_active = false;
    size_t edf_queued = 0;
    uint8_t open_file_count = 0;
};

constexpr StorageAdmissionResult storage_workload_admission(
    StorageAdmissionKind kind,
    const StorageWorkloadSnapshot &workload,
    bool archive_active,
    bool delete_active) {
    if (!workload.valid || !workload.available || workload.busy ||
        workload.edf_queued > 0 || workload.open_file_count > 0) {
        return StorageAdmissionResult::Busy;
    }
    if (kind == StorageAdmissionKind::PathMutation &&
        (workload.maintenance_active || archive_active || delete_active)) {
        return StorageAdmissionResult::Busy;
    }
    return StorageAdmissionResult::Accepted;
}

struct StorageEdfStatusSnapshot {
    bool busy = true;
    size_t capacity = 0;
    size_t queued = 0;
    uint8_t open_file_count = 0;
    uint32_t queue_drops = 0;
    uint32_t patch_errors = 0;
    char last_error[AC_STORAGE_ERROR_MAX] = {};
};

struct EdfCaptureFault {
    uint32_t sequence = 0;
    uint64_t committed_duration_ms = 0;
    bool active = false;
    bool paused = false;
    char error[AC_STORAGE_ERROR_MAX] = {};
    uint32_t write_sequence = 0;
};

class StorageStatusPort {
public:
    virtual ~StorageStatusPort() = default;

    virtual bool mounted() const = 0;
    virtual StorageWorkloadSnapshot workload_snapshot() const = 0;
    virtual StorageSpaceSnapshot space_snapshot() const { return {}; }

    virtual std::shared_ptr<const EdfStorageProgress>
    edf_progress_snapshot() const { return {}; }
};

namespace StorageService {

// Advisory wake after a prepared read or write publishes its completion.
// Callback must be nonblocking and outlive the storage worker.
void set_completion_callback(void (*callback)());

// Called from the storage task after a replacement STR record has been
// durably published. Busy admission keeps the bounded notification pending.
void notify_oximetry_publication(const ReportOximetryChange &change);
using StorageSourceChangeCallback = OperationAdmission (*)(
    void *, const ReportSourceChange &, const OximetryPublicationDays &);
bool set_report_source_change_callback(StorageSourceChangeCallback callback,
                                       void *context);

// lifecycle
void begin();
bool request_mount();

// EDF file opens
std::shared_ptr<const StorageScanChildren> edf_session_directories(uint32_t session_id);
bool enqueue_edf_open_numeric(const char *path,
                              const EdfFileSchema &schema,
                              const EdfHeaderInfo &info, uint32_t session_id,
                              EdfStorageOpenHandle *handle = nullptr);
bool enqueue_edf_open_annotation(const char *path,
                                 EdfAnnotationKind kind,
                                 const EdfHeaderInfo &info, uint32_t session_id,
                                 EdfStorageOpenHandle *handle = nullptr);

// EDF record writes
EdfStorageEnqueueResult enqueue_edf_numeric_record(
    const EdfFileSchema &schema,
    const EdfCompletedRecordView &record,
    EdfStorageEnqueueBlock *block = nullptr);
bool enqueue_edf_annotation_record(EdfAnnotationKind kind,
                                   const EdfAnnotationRecord &record);
// Replacement requires a complete day, including previously saved fields.
StorageEdfStrPort &edf_str_port();

// EDF metadata and closes
bool enqueue_edf_identification_files(const std::string &json);
bool enqueue_edf_close_numeric(EdfFileKind kind);
bool enqueue_edf_close_annotation(EdfAnnotationKind kind);
EdfStorageEnqueueResult enqueue_edf_close_all(
    EdfStorageEnqueueBlock *block = nullptr);
EdfStorageOpenRead edf_open_result(const EdfStorageOpenHandle &handle,
                                   EdfStorageOpenResult &result);

// Prepared bounded reads
StorageReadPort &read_port();

// Sequential storage-owned byte streams
StorageStreamPort &stream_port();

// File metadata and path mutations
StoragePathPort &path_port();

// Atomic immutable file publication
StorageAtomicWritePort &atomic_write_port();

// Non-atomic bounded file range updates
StorageRangeWritePort &range_write_port();

// Foreground storage browsing and downloads
StorageBrowserPort &browser_port();

// Bounded inbound file uploads
StorageUploadPort &upload_port();
bool take_uploaded_path(char *path, size_t path_size);

// Background storage maintenance
StorageScanPort &scan_port();
StorageArchivePort &archive_port();
StorageDeletePort &delete_port();

// File logging producer
FileLogSinkPort &file_log_port();

// Runtime facts used by storage-owned scheduling policy
void publish_activity(const ActivitySnapshot &activity,
                      bool ota_storage_upload_active);

// Status
StorageStatusPort &status_port();
StorageSlotSnapshot slot_snapshot();
StorageWorkloadSnapshot workload_snapshot();
StorageEdfStatusSnapshot edf_status_snapshot();
bool try_edf_capture_fault(EdfCaptureFault &out);
// Reopens admission only after the failed queue has drained and space returned.
bool retry_edf_capture(uint32_t fault_sequence);
bool try_edf_overview_snapshot(EdfRecordingOverviewSnapshot &out);
#if AC_STACK_PROFILE_ENABLED
uint32_t stack_high_water_bytes();
#endif

}  // namespace StorageService
}  // namespace aircannect
