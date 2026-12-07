#include "storage_sync_engine.h"

#include <new>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "crc32.h"
#include "debug_log.h"
#include "memory_manager.h"
#include "oximetry_archive.h"
#include "runtime_clock.h"
#include "storage_export_plan.h"
#include "storage_service.h"
#include "string_util.h"

namespace aircannect {
namespace {

static constexpr uint32_t SMB_OPERATION_TIMEOUT_MS = 20UL * 1000UL;
static constexpr const char *SYNC_METADATA_FILE = "meta.state";
static constexpr size_t SYNC_METADATA_MAX_BYTES = 511;
static constexpr const char *SYNC_REASON_STARTUP_CHECK = "startup_check";
static constexpr const char *SYNC_REASON_IDLE_BACKFILL = "idle_backfill";
static constexpr const char *SYNC_REASON_MANUAL_RECONCILE = "manual_reconcile";
static constexpr const char *SYNC_REASON_FULL_RECONCILE = "full_reconcile";
const uint32_t SYNC_RETRY_BACKOFF_MS[] = {
    15UL * 60UL * 1000UL,
    60UL * 60UL * 1000UL,
    6UL * 60UL * 60UL * 1000UL,
    6UL * 60UL * 60UL * 1000UL,
};

}  // namespace

const char *storage_sync_state_name(StorageSyncState state) {
    switch (state) {
        case StorageSyncState::Disabled: return "disabled";
        case StorageSyncState::Idle: return "idle";
        case StorageSyncState::Pending: return "pending";
        case StorageSyncState::Working: return "working";
        case StorageSyncState::Error: return "error";
    }
    return "unknown";
}

void StorageSyncEngine::begin(const SmbExportConfig &config,
                           StorageScanPort &scan_port,
                           StorageReadPort &read_port,
                           StorageStreamPort &stream_port,
                           StorageAtomicWritePort &write_port,
                           StoragePathPort &path_port) {
    if (!lock_) lock_ = xSemaphoreCreateMutex();
    inventory_session_.begin(scan_port, read_port);
    state_io_.begin(read_port, write_port, path_port);
    metadata_io_.begin(read_port, write_port, path_port);
    stream_port_ = &stream_port;
    configure(config);
}

bool StorageSyncEngine::lock(uint32_t timeout_ms) const {
    return lock_ && xSemaphoreTake(lock_, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
}

void StorageSyncEngine::unlock() const {
    if (lock_) xSemaphoreGive(lock_);
}

void StorageSyncEngine::publish_runtime_locked() {
    runtime_state_.store(static_cast<uint8_t>(status_.state));
    runtime_pending_.store(status_.pending);
    runtime_durable_state_pending_.store(metadata_save_pending_);
    runtime_enabled_.store(status_.enabled);
    runtime_configured_.store(status_.configured);
    const RunKind visible_kind = status_.state == StorageSyncState::Working
        ? current_run_kind_ : pending_run_kind_;
    runtime_scheduled_reconcile_.store(
        run_kind_is_scheduled_reconcile(visible_kind) &&
        (status_.state == StorageSyncState::Working || status_.pending ||
         status_.state == StorageSyncState::Error));
    runtime_config_generation_.store(status_.config_generation);
    runtime_completed_sequence_.store(completed_sequence_);
    runtime_last_reconcile_epoch_.store(status_.last_reconcile_epoch);
}

bool StorageSyncEngine::snapshot_configured(const SmbExportConfig &config) {
    return config.enabled && config.endpoint[0] != '\0';
}

const char *StorageSyncEngine::work_phase_name(WorkPhase phase) {
    switch (phase) {
        case WorkPhase::Idle: return "idle";
        case WorkPhase::LoadMetadata: return "load_metadata";
        case WorkPhase::LoadInventory: return "load_inventory";
        case WorkPhase::LoadDatalogDay: return "load_datalog_day";
        case WorkPhase::ResolveHost: return "resolve_host";
        case WorkPhase::Connect: return "connect";
        case WorkPhase::EnsureBaseDir: return "ensure_base_dir";
        case WorkPhase::NextFile: return "next_file";
        case WorkPhase::ResolveRemoteFile: return "resolve_remote_file";
        case WorkPhase::EnsureRemoteDir: return "ensure_remote_dir";
        case WorkPhase::OpenLocal: return "open_local";
        case WorkPhase::OpenRemote: return "open_remote";
        case WorkPhase::ReadLocalChunk: return "read_local_chunk";
        case WorkPhase::UploadChunk: return "upload_chunk";
        case WorkPhase::CloseRemote: return "close_remote";
        case WorkPhase::ValidateLocal: return "validate_local";
        case WorkPhase::FlushState: return "flush_state";
        case WorkPhase::WriteDoneMarker: return "write_done_marker";
        case WorkPhase::Finish: return "finish";
    }
    return "unknown";
}

const char *StorageSyncEngine::run_kind_reason(RunKind kind) {
    switch (kind) {
        case RunKind::Manual: return "manual";
        case RunKind::PostTherapy: return "post_therapy";
        case RunKind::StartupCheck: return SYNC_REASON_STARTUP_CHECK;
        case RunKind::IdleBackfill: return SYNC_REASON_IDLE_BACKFILL;
        case RunKind::ManualReconcile: return SYNC_REASON_MANUAL_RECONCILE;
        case RunKind::ScheduledReconcile: return SYNC_REASON_FULL_RECONCILE;
        case RunKind::Retry: return "retry";
    }
    return "manual";
}

bool StorageSyncEngine::run_kind_is_verify(RunKind kind) {
    return kind == RunKind::StartupCheck ||
           kind == RunKind::ManualReconcile ||
           kind == RunKind::ScheduledReconcile;
}

bool StorageSyncEngine::run_kind_is_reconcile(RunKind kind) {
    return kind == RunKind::ManualReconcile ||
           kind == RunKind::ScheduledReconcile;
}

bool StorageSyncEngine::run_kind_is_scheduled_reconcile(RunKind kind) {
    return kind == RunKind::ScheduledReconcile;
}

bool StorageSyncEngine::config_matches_locked(
    const SmbExportConfig &config) const {
    const SmbExportConfig &active =
        pending_config_valid_ ? pending_config_ : config_;
    return active.enabled == config.enabled &&
           strcmp(active.endpoint, config.endpoint) == 0 &&
           strcmp(active.user, config.user) == 0 &&
           strcmp(active.password, config.password) == 0;
}

bool StorageSyncEngine::release_media() {
    if (!lock(0)) return false;

    reset_run_locked(false);
    metadata_loaded_ = false;
    metadata_save_pending_ = false;
    pending_metadata_bytes_.reset();
    retry_due_ms_ = 0;
    post_therapy_requested_.store(false);
    status_.pending = false;
    status_.state = config_.enabled ? StorageSyncState::Idle
                                   : StorageSyncState::Disabled;
    publish_runtime_locked();
    unlock();
    return true;
}

void StorageSyncEngine::reset_inventory_locked() {
    inventory_session_.reset();
    source_catalog_.reset();
    source_cursor_ = 0;
    oximetry_source_ = nullptr;
}

const char *StorageSyncEngine::inventory_state_dir() const {
    return oximetry_source_ ? source_state_dir_ : state_dir_;
}

void StorageSyncEngine::reset_run_locked(bool keep_status) {
    close_local_locked();
    reset_inventory_locked();
    export_planner_.reset();
    state_batch_.clear();
    state_io_.reset();
    metadata_io_.reset();
    metadata_file_.reset();
    release_upload_buffer_locked();
    smb_.abort_connection();
    smb_configured_ = false;
    clear_current_file_locked();
    phase_ = WorkPhase::Idle;
    endpoint_hash_ = 0;
    state_dir_[0] = '\0';
    current_run_kind_ = RunKind::Manual;
    ensured_remote_dir_[0] = '\0';
    pending_run_kind_ = RunKind::Manual;
    abort_requested_.store(false);
    pending_state_path_[0] = '\0';
    pending_done_day_[0] = '\0';
    pending_state_bytes_.reset();
    day_load_resume_phase_ = WorkPhase::NextFile;
    if (!keep_status) {
        const StorageSyncPersistentStatus preserved = status_;
        status_ = StorageSyncStatus();
        static_cast<StorageSyncPersistentStatus &>(status_) = preserved;
    }
}

bool StorageSyncEngine::build_endpoint_state_dir_locked(
    const SmbExportConfig &config,
    char *out,
    size_t out_size,
    uint32_t *hash_out) const {
    if (!out || out_size == 0 || !snapshot_configured(config)) return false;
    uint32_t crc = crc32_ieee_initial_state();
    storage_export_hash_update_cstr(crc, config.endpoint);
    storage_export_hash_update_cstr(crc, "\n");
    storage_export_hash_update_cstr(crc, config.user);
    const uint32_t hash = crc32_ieee_finish_state(crc);
    const int written = snprintf(out, out_size,
                                 "/aircannect/sync/smb/%08lx",
                                 static_cast<unsigned long>(hash));
    if (written <= 0 || static_cast<size_t>(written) >= out_size) {
        return false;
    }
    if (hash_out) *hash_out = hash;
    return true;
}

void StorageSyncEngine::clear_result_metadata_locked() {
    status_.last_sync_epoch = 0;
    status_.last_sync_files_seen = 0;
    status_.last_sync_files_uploaded = 0;
    status_.last_sync_files_skipped = 0;
    status_.last_sync_files_failed = 0;
    status_.last_sync_bytes_uploaded = 0;
    status_.last_verify_epoch = 0;
    status_.last_verify_files_seen = 0;
    status_.last_reconcile_epoch = 0;
    status_.last_reconcile_files_seen = 0;
    status_.last_failure_epoch = 0;
    status_.last_failure_error[0] = '\0';
}

void StorageSyncEngine::parse_result_metadata_locked(char *buffer) {
    if (!buffer) return;

    StorageSyncResultStatus loaded;
    char *line = buffer;
    while (line && *line) {
        char *next = strchr(line, '\n');
        if (next) {
            *next = '\0';
            next++;
        }
        const size_t len = strlen(line);
        if (len > 0 && line[len - 1] == '\r') line[len - 1] = '\0';
        char *eq = strchr(line, '=');
        if (eq) {
            *eq = '\0';
            const char *key = line;
            const char *value = eq + 1;
            if (strcmp(key, "last_sync_epoch") == 0) {
                (void)parse_uint64_decimal(value, loaded.last_sync_epoch);
            } else if (strcmp(key, "last_sync_files_seen") == 0) {
                (void)parse_uint32_decimal(value,
                                        loaded.last_sync_files_seen);
            } else if (strcmp(key, "last_sync_files_uploaded") == 0) {
                (void)parse_uint32_decimal(value,
                                        loaded.last_sync_files_uploaded);
            } else if (strcmp(key, "last_sync_files_skipped") == 0) {
                (void)parse_uint32_decimal(value,
                                        loaded.last_sync_files_skipped);
            } else if (strcmp(key, "last_sync_files_failed") == 0) {
                (void)parse_uint32_decimal(value,
                                        loaded.last_sync_files_failed);
            } else if (strcmp(key, "last_sync_bytes_uploaded") == 0) {
                (void)parse_uint64_decimal(value,
                                        loaded.last_sync_bytes_uploaded);
            } else if (strcmp(key, "last_verify_epoch") == 0) {
                (void)parse_uint64_decimal(value, loaded.last_verify_epoch);
            } else if (strcmp(key, "last_verify_files_seen") == 0) {
                (void)parse_uint32_decimal(value,
                                        loaded.last_verify_files_seen);
            } else if (strcmp(key, "last_reconcile_epoch") == 0) {
                (void)parse_uint64_decimal(value,
                                           loaded.last_reconcile_epoch);
            } else if (strcmp(key, "last_reconcile_files_seen") == 0) {
                (void)parse_uint32_decimal(
                    value, loaded.last_reconcile_files_seen);
            } else if (strcmp(key, "last_failure_epoch") == 0) {
                (void)parse_uint64_decimal(value, loaded.last_failure_epoch);
            } else if (strcmp(key, "last_failure_error") == 0) {
                copy_cstr(loaded.last_failure_error,
                          sizeof(loaded.last_failure_error),
                          value);
            }
        }
        line = next;
    }

    if (loaded.last_sync_epoch > status_.last_sync_epoch) {
        status_.last_sync_epoch = loaded.last_sync_epoch;
        status_.last_sync_files_seen = loaded.last_sync_files_seen;
        status_.last_sync_files_uploaded = loaded.last_sync_files_uploaded;
        status_.last_sync_files_skipped = loaded.last_sync_files_skipped;
        status_.last_sync_files_failed = loaded.last_sync_files_failed;
        status_.last_sync_bytes_uploaded = loaded.last_sync_bytes_uploaded;
    }
    if (loaded.last_verify_epoch > status_.last_verify_epoch) {
        status_.last_verify_epoch = loaded.last_verify_epoch;
        status_.last_verify_files_seen = loaded.last_verify_files_seen;
    }
    if (loaded.last_reconcile_epoch > status_.last_reconcile_epoch) {
        status_.last_reconcile_epoch = loaded.last_reconcile_epoch;
        status_.last_reconcile_files_seen =
            loaded.last_reconcile_files_seen;
    }
    if (loaded.last_failure_epoch > status_.last_failure_epoch) {
        status_.last_failure_epoch = loaded.last_failure_epoch;
        copy_cstr(status_.last_failure_error,
                  sizeof(status_.last_failure_error),
                  loaded.last_failure_error);
    }
}

bool StorageSyncEngine::queue_result_metadata_save_locked() {
    if (!state_dir_[0] || metadata_save_pending_) return false;

    const int path_written = snprintf(pending_metadata_path_,
                                      sizeof(pending_metadata_path_),
                                      "%s/%s",
                                      state_dir_,
                                      SYNC_METADATA_FILE);
    if (path_written <= 0 || static_cast<size_t>(path_written) >=
                                 sizeof(pending_metadata_path_)) {
        pending_metadata_path_[0] = '\0';
        return false;
    }

    char buffer[768] = {};
    const int written = snprintf(
        buffer,
        sizeof(buffer),
        "version=1\n"
        "last_sync_epoch=%llu\n"
        "last_sync_files_seen=%u\n"
        "last_sync_files_uploaded=%u\n"
        "last_sync_files_skipped=%u\n"
        "last_sync_files_failed=%u\n"
        "last_sync_bytes_uploaded=%llu\n"
        "last_verify_epoch=%llu\n"
        "last_verify_files_seen=%u\n"
        "last_reconcile_epoch=%llu\n"
        "last_reconcile_files_seen=%u\n"
        "last_failure_epoch=%llu\n"
        "last_failure_error=%s\n",
        static_cast<unsigned long long>(status_.last_sync_epoch),
        static_cast<unsigned>(status_.last_sync_files_seen),
        static_cast<unsigned>(status_.last_sync_files_uploaded),
        static_cast<unsigned>(status_.last_sync_files_skipped),
        static_cast<unsigned>(status_.last_sync_files_failed),
        static_cast<unsigned long long>(status_.last_sync_bytes_uploaded),
        static_cast<unsigned long long>(status_.last_verify_epoch),
        static_cast<unsigned>(status_.last_verify_files_seen),
        static_cast<unsigned long long>(status_.last_reconcile_epoch),
        static_cast<unsigned>(status_.last_reconcile_files_seen),
        static_cast<unsigned long long>(status_.last_failure_epoch),
        status_.last_failure_error);
    if (written <= 0 || static_cast<size_t>(written) >= sizeof(buffer)) {
        pending_metadata_path_[0] = '\0';
        return false;
    }

    pending_metadata_bytes_ = LargeByteBuffer::copy_and_freeze(
        buffer, static_cast<size_t>(written));
    if (!pending_metadata_bytes_) {
        pending_metadata_path_[0] = '\0';
        return false;
    }

    metadata_save_pending_ = true;
    return true;
}

bool StorageSyncEngine::service_result_metadata_save_locked(ExportStep &result) {
    if (!metadata_save_pending_) return true;

    const StorageFileClientResult io_result = metadata_io_.poll();
    if (io_result == StorageFileClientResult::Waiting) {
        result = ExportStep::Waiting;
        return false;
    }
    if (io_result == StorageFileClientResult::Ready) {
        metadata_io_.reset();
        pending_metadata_path_[0] = '\0';
        pending_metadata_bytes_.reset();
        metadata_save_pending_ = false;
        publish_runtime_locked();
        return true;
    }
    if (io_result == StorageFileClientResult::Error) {
        Log::logf(CAT_EXPORT,
                  LOG_WARN,
                  "[SMB] metadata save failed path=%s error=%s\n",
                  pending_metadata_path_[0] ? pending_metadata_path_ : "--",
                  metadata_io_.error()[0] ? metadata_io_.error()
                                          : "storage_write_failed");
        metadata_io_.reset();
        pending_metadata_path_[0] = '\0';
        pending_metadata_bytes_.reset();
        metadata_save_pending_ = false;
        publish_runtime_locked();
        return true;
    }

    const OperationAdmission admission = metadata_io_.request_replace(
        pending_metadata_path_,
        pending_metadata_bytes_,
        next_storage_generation_locked());
    if (admission == OperationAdmission::Busy) {
        result = ExportStep::Waiting;
        return false;
    }
    if (admission != OperationAdmission::Accepted) {
        Log::logf(CAT_EXPORT,
                  LOG_WARN,
                  "[SMB] metadata save rejected path=%s\n",
                  pending_metadata_path_[0] ? pending_metadata_path_ : "--");
        pending_metadata_path_[0] = '\0';
        pending_metadata_bytes_.reset();
        metadata_save_pending_ = false;
        publish_runtime_locked();
        return true;
    }

    result = ExportStep::Waiting;
    return false;
}

void StorageSyncEngine::apply_config_locked(const SmbExportConfig &config) {
    config_ = config;
    status_.enabled = config.enabled;
    status_.configured = snapshot_configured(config);
    status_.endpoint_set = config.endpoint[0] != '\0';
    status_.user_set = config.user[0] != '\0';
    status_.password_set = config.password[0] != '\0';
    status_.network_available = network_available_.load();
    status_.config_generation = next_config_generation_++;
    status_.updated_ms = nonzero_millis(millis());
    endpoint_hash_ = 0;
    state_dir_[0] = '\0';
    clear_result_metadata_locked();
    metadata_file_.reset();
    metadata_loaded_ = false;
    if (status_.configured) {
        if (!build_endpoint_state_dir_locked(config_,
                                             state_dir_,
                                             sizeof(state_dir_),
                                             &endpoint_hash_)) {
            Log::logf(CAT_EXPORT,
                      LOG_WARN,
                      "[SMB] state dir build failed endpoint=%s\n",
                      config_.endpoint);
        }
    }
    if (!status_.enabled) {
        status_.state = StorageSyncState::Disabled;
        status_.pending = false;
        status_.pending_reason[0] = '\0';
        status_.last_error[0] = '\0';
    } else if (!status_.configured) {
        status_.state = StorageSyncState::Error;
        copy_cstr(status_.last_error, sizeof(status_.last_error),
                  "missing_endpoint");
    } else if (status_.state == StorageSyncState::Disabled ||
               status_.state == StorageSyncState::Error) {
        status_.state = status_.pending ? StorageSyncState::Pending
                                        : StorageSyncState::Idle;
        status_.last_error[0] = '\0';
    }
    if (status_.enabled && status_.configured) {
        status_.state = StorageSyncState::Idle;
        status_.pending = false;
        pending_run_kind_ = RunKind::Manual;
        status_.pending_reason[0] = '\0';
        status_.last_error[0] = '\0';
        status_.current_path[0] = '\0';
        status_.files_seen = 0;
        status_.files_uploaded = 0;
        status_.files_skipped = 0;
        status_.files_failed = 0;
        status_.bytes_uploaded = 0;
        status_.started_ms = 0;
        status_.last_run_verify = false;
        status_.last_run_reconcile = false;
        completed_sequence_ = 0;
    }
    retry_due_ms_ = 0;
    retry_attempt_ = 0;
    cancel_scheduled_reconcile_requested_.store(false);
    cancel_post_therapy_requested_.store(false);
    Log::logf(CAT_EXPORT,
              LOG_DEBUG,
              "[SMB] config enabled=%u configured=%u\n",
              status_.enabled ? 1u : 0u,
              status_.configured ? 1u : 0u);
    publish_runtime_locked();
}

void StorageSyncEngine::apply_pending_config_locked() {
    if (!pending_config_valid_) return;

    const SmbExportConfig pending = pending_config_;
    pending_config_valid_ = false;
    pending_config_ = SmbExportConfig();

    if (status_.state == StorageSyncState::Working) {
        preempt_run_locked();
    }
    apply_config_locked(pending);
}

void StorageSyncEngine::set_network_available(bool available) {
    const bool was_available = network_available_.exchange(available);
    if (was_available && !available) request_operation_abort();
    if (was_available == available) return;
    if (!lock(0)) return;
    status_.network_available = available;
    publish_runtime_locked();
    unlock();
}

void StorageSyncEngine::set_runtime_blocked(bool blocked) {
    const bool was_blocked = runtime_blocked_.exchange(blocked);
    if (!was_blocked && blocked) request_operation_abort();
}

void StorageSyncEngine::defer_idle_work_until(uint32_t until_ms) {
    idle_defer_until_ms_.store(until_ms);
}

void StorageSyncEngine::configure(const SmbExportConfig &config) {
    if (!lock(50)) return;
    if (!config_matches_locked(config)) {
        if (status_.state == StorageSyncState::Working) {
            pending_config_ = config;
            pending_config_valid_ = true;
            request_operation_abort();
        } else {
            apply_config_locked(config);
        }
    }
    unlock();
}

bool StorageSyncEngine::begin_run_locked() {
    const RunKind kind = pending_run_kind_;
    const char *run_reason = run_kind_reason(kind);
    reset_run_locked(false);
    abort_requested_.store(false);
    current_run_kind_ = kind;
    retry_due_ms_ = 0;
    status_.state = StorageSyncState::Working;
    status_.pending = true;
    copy_cstr(status_.pending_reason, sizeof(status_.pending_reason),
              run_reason);
    status_.last_error[0] = '\0';
    status_.last_run_verify = run_kind_is_verify(current_run_kind_);
    status_.last_run_reconcile = run_kind_is_reconcile(current_run_kind_);
    status_.started_ms = nonzero_millis(millis());
    status_.updated_ms = status_.started_ms;
    publish_runtime_locked();

    if (!build_endpoint_state_dir_locked(config_,
                                         state_dir_,
                                         sizeof(state_dir_),
                                         &endpoint_hash_)) {
        fail_locked("state_path_too_long");
        return false;
    }
    if (kind != RunKind::IdleBackfill) {
        publication_source_[0] = 0;
        publication_day_[0] = 0;
    }
    if (publication_source_[0] && !select_oximetry_source_locked(publication_source_)) return false;

    if (!metadata_loaded_) {
        phase_ = WorkPhase::LoadMetadata;
    } else {
        phase_ = current_run_kind_ == RunKind::StartupCheck
            ? WorkPhase::ResolveHost
            : WorkPhase::LoadInventory;
    }
    Log::logf(CAT_EXPORT,
              LOG_INFO,
              "[SMB] started reason=%s endpoint=%s source=%s day=%s\n",
              status_.pending_reason[0] ? status_.pending_reason : "manual",
              config_.endpoint, publication_source_[0] ? publication_source_ : "*",
              publication_day_[0] ? publication_day_ : "*");
    return true;
}

ExportStep StorageSyncEngine::step_load_metadata_locked() {
    const StorageFileClientResult io_result = metadata_file_.ready()
        ? StorageFileClientResult::Ready
        : metadata_io_.poll();
    if (io_result == StorageFileClientResult::Waiting) {
        return ExportStep::Waiting;
    }
    if (io_result == StorageFileClientResult::Error) {
        Log::logf(CAT_EXPORT,
                  LOG_WARN,
                  "[SMB] metadata load ignored path=%s/%s error=%s\n",
                  state_dir_[0] ? state_dir_ : "--",
                  SYNC_METADATA_FILE,
                  metadata_io_.error()[0] ? metadata_io_.error()
                                          : "storage_read_failed");
        metadata_io_.reset();
        metadata_file_.reset();
        finish_metadata_load_locked();
        return ExportStep::Working;
    }
    if (io_result == StorageFileClientResult::Ready) {
        if (!metadata_file_.ready()) {
            metadata_file_ = metadata_io_.take_file();
        }

        char buffer[SYNC_METADATA_MAX_BYTES + 1] = {};
        size_t bytes_read = 0;
        bool read_complete = !metadata_file_.exists();
        if (metadata_file_.exists()) {
            const PreparedByteRead read = metadata_file_.read(
                0, reinterpret_cast<uint8_t *>(buffer), sizeof(buffer) - 1);
            if (read.state == PreparedByteReadState::Retry) {
                return ExportStep::Waiting;
            }
            read_complete = read.state == PreparedByteReadState::Data &&
                read.bytes == metadata_file_.size();
            bytes_read = read.bytes;
        }

        if (!read_complete) {
            Log::logf(CAT_EXPORT,
                      LOG_WARN,
                      "[SMB] metadata load ignored path=%s/%s "
                      "error=short_read\n",
                      state_dir_[0] ? state_dir_ : "--",
                      SYNC_METADATA_FILE);
        } else {
            buffer[bytes_read] = '\0';
            parse_result_metadata_locked(buffer);
        }

        metadata_file_.reset();
        finish_metadata_load_locked();
        return ExportStep::Working;
    }

    char path[AC_STORAGE_SYNC_STATE_PATH_MAX] = {};
    const int written = snprintf(path,
                                 sizeof(path),
                                 "%s/%s",
                                 state_dir_,
                                 SYNC_METADATA_FILE);
    if (written <= 0 || static_cast<size_t>(written) >= sizeof(path)) {
        Log::logf(CAT_EXPORT,
                  LOG_WARN,
                  "[SMB] metadata load ignored error=path_too_long\n");
        finish_metadata_load_locked();
        return ExportStep::Working;
    }

    const OperationAdmission admission = metadata_io_.request_read(
        path,
        SYNC_METADATA_MAX_BYTES,
        next_storage_generation_locked());
    if (admission == OperationAdmission::Busy) return ExportStep::Waiting;
    if (admission != OperationAdmission::Accepted) {
        Log::logf(CAT_EXPORT,
                  LOG_WARN,
                  "[SMB] metadata load ignored path=%s "
                  "error=storage_read_rejected\n",
                  path);
        finish_metadata_load_locked();
        return ExportStep::Working;
    }

    return ExportStep::Waiting;
}

void StorageSyncEngine::finish_metadata_load_locked() {
    metadata_loaded_ = true;
    phase_ = current_run_kind_ == RunKind::StartupCheck
        ? WorkPhase::ResolveHost
        : WorkPhase::LoadInventory;
}

ExportStep StorageSyncEngine::step_load_inventory_locked() {
    char error[AC_STORAGE_ERROR_MAX] = {};
    const StorageExportInventoryLoadResult result =
        inventory_session_.poll_catalog(inventory_state_dir(), error, sizeof(error),
                                        oximetry_source_, !oximetry_source_, publication_day_);
    if (result == StorageExportInventoryLoadResult::Waiting) {
        return ExportStep::Waiting;
    }
    if (result == StorageExportInventoryLoadResult::Error) {
        fail_locked(error[0] ? error : "export_inventory_failed");
        return ExportStep::Idle;
    }

    char planner_error[AC_STORAGE_ERROR_MAX] = {};
    if (!begin_export_planner_locked(planner_error, sizeof(planner_error))) {
        fail_locked(planner_error[0] ? planner_error : "planner_failed");
        return ExportStep::Idle;
    }

    if (!oximetry_source_) source_catalog_ = inventory_session_.catalog();
    phase_ = source_catalog_ && oximetry_source_ ? WorkPhase::NextFile : WorkPhase::ResolveHost;
    return ExportStep::Working;
}

bool StorageSyncEngine::queue_datalog_day_load_locked(
    const char *day,
    WorkPhase resume_phase) {
    if (!storage_export_is_datalog_day_name(day) ||
        resume_phase == WorkPhase::LoadDatalogDay) {
        return false;
    }

    char error[AC_STORAGE_ERROR_MAX] = {};
    const StorageExportDayRequestResult result =
        inventory_session_.request_datalog_day(
            day,
            export_planner_,
            error,
            sizeof(error));
    if (result == StorageExportDayRequestResult::Error) return false;

    day_load_resume_phase_ = resume_phase;
    phase_ = result == StorageExportDayRequestResult::Ready
        ? resume_phase
        : WorkPhase::LoadDatalogDay;
    return true;
}

ExportStep StorageSyncEngine::step_load_datalog_day_locked() {
    char error[AC_STORAGE_ERROR_MAX] = {};
    const StorageExportInventoryLoadResult result =
        inventory_session_.poll_datalog_day(
            inventory_state_dir(), oximetry_source_, export_planner_, error, sizeof(error));
    if (result == StorageExportInventoryLoadResult::Waiting) {
        return ExportStep::Waiting;
    }
    if (result == StorageExportInventoryLoadResult::Error) {
        fail_locked(error[0] ? error : "export_day_inventory_failed");
        return ExportStep::Idle;
    }

    if (oximetry_source_) {
        Log::logf(CAT_EXPORT, LOG_DEBUG, "[SMB] day loaded source=%s day=%s\n",
                  oximetry_source_, inventory_session_.datalog_day()->loaded_datalog_day());
    }

    phase_ = day_load_resume_phase_;
    day_load_resume_phase_ = WorkPhase::NextFile;
    return ExportStep::Working;
}

bool StorageSyncEngine::request_sync_with_kind(RunKind kind, const char *label,
                                               const char *source, const char *day) {
    if (!lock(0)) {
        Log::logf(CAT_EXPORT, LOG_WARN,
                  "[SMB] %s request rejected reason=lock_timeout\n",
                  label ? label : "sync");
        return false;
    }
    if (!status_.enabled || !status_.configured) {
        Log::logf(CAT_EXPORT,
                  LOG_WARN,
                  "[SMB] %s request rejected enabled=%u configured=%u\n",
                  label ? label : "sync",
                  status_.enabled ? 1u : 0u,
                  status_.configured ? 1u : 0u);
        unlock();
        return false;
    }
        // The coordinator scheduled from a snapshot. Preserve the live retry
    // deadline if a broader run claimed the engine in the meantime.
    if (source && status_.state != StorageSyncState::Idle) {
        const bool waiting = status_.pending ||
            (status_.state == StorageSyncState::Error && retry_due_ms_ != 0);

        const bool covered = waiting && pending_run_kind_ != RunKind::StartupCheck &&
            pending_run_kind_ != RunKind::ScheduledReconcile &&
            pending_run_kind_ != RunKind::PostTherapy &&
            (pending_run_kind_ != RunKind::IdleBackfill || !publication_source_[0]);

        unlock();
        return covered;
    }

    if (status_.state != StorageSyncState::Working) {
        copy_cstr(publication_source_, sizeof(publication_source_), source ? source : "");
        copy_cstr(publication_day_, sizeof(publication_day_), day ? day : "");
        status_.pending = true;
        status_.state = StorageSyncState::Pending;
        pending_run_kind_ = kind;
        copy_cstr(status_.pending_reason, sizeof(status_.pending_reason),
                  run_kind_reason(kind));
        status_.updated_ms = nonzero_millis(millis());
        retry_due_ms_ = 0;
        retry_attempt_ = 0;
        Log::logf(CAT_EXPORT,
                  LOG_INFO,
                  "[SMB] queued reason=%s state=%s\n",
                  status_.pending_reason,
                  storage_sync_state_name(status_.state));
    }
    publish_runtime_locked();
    unlock();
    return true;
}

bool StorageSyncEngine::request_manual_sync() {
    return request_sync_with_kind(RunKind::Manual, "manual");
}

bool StorageSyncEngine::request_startup_check() {
    return request_sync_with_kind(RunKind::StartupCheck, "startup_check");
}

bool StorageSyncEngine::request_idle_backfill(const char *source, const char *day) {
    if ((source || day) && (!source || !oximetry_source_valid(source) ||
                            !day || !storage_export_is_datalog_day_name(day))) return false;
    return request_sync_with_kind(RunKind::IdleBackfill,
                                  SYNC_REASON_IDLE_BACKFILL, source, day);
}

bool StorageSyncEngine::request_manual_reconcile() {
    return request_sync_with_kind(RunKind::ManualReconcile,
                                  SYNC_REASON_MANUAL_RECONCILE);
}

bool StorageSyncEngine::request_scheduled_reconcile() {
    return request_sync_with_kind(RunKind::ScheduledReconcile,
                                  SYNC_REASON_FULL_RECONCILE);
}

void StorageSyncEngine::cancel_scheduled_reconcile() {
    if (!runtime_scheduled_reconcile_.load()) return;

    cancel_scheduled_reconcile_requested_.store(true);
    request_operation_abort();
}

void StorageSyncEngine::cancel_post_therapy_sync() {
    post_therapy_requested_.store(false);
    cancel_post_therapy_requested_.store(true);
}

bool StorageSyncEngine::queue_post_therapy_locked(uint32_t now_ms) {
    if (!status_.enabled || !status_.configured) return false;
    if (status_.state == StorageSyncState::Working) return false;

    status_.pending = true;
    status_.state = StorageSyncState::Pending;
    pending_run_kind_ = RunKind::PostTherapy;
    copy_cstr(status_.pending_reason,
              sizeof(status_.pending_reason),
              run_kind_reason(pending_run_kind_));
    status_.updated_ms = now_ms == 0 ? nonzero_millis(millis()) : now_ms;
    retry_due_ms_ = 0;
    retry_attempt_ = 0;
    publish_runtime_locked();
    Log::logf(CAT_EXPORT,
              LOG_INFO,
              "[SMB] queued reason=post_therapy\n");
    return true;
}

void StorageSyncEngine::queue_deferred_post_therapy_locked(uint32_t now_ms) {
    if (!post_therapy_requested_.load()) return;
    if (!status_.enabled || !status_.configured) {
        post_therapy_requested_.store(false);
        return;
    }
    if (status_.state == StorageSyncState::Working) return;
    post_therapy_requested_.store(false);
    (void)queue_post_therapy_locked(now_ms);
}

bool StorageSyncEngine::request_post_therapy_sync() {
    if (!lock(0)) {
        post_therapy_requested_.store(true);
        return true;
    }
    if (!status_.enabled || !status_.configured) {
        Log::logf(CAT_EXPORT,
                  LOG_INFO,
                  "[SMB] post-therapy request ignored enabled=%u "
                  "configured=%u\n",
                  status_.enabled ? 1u : 0u,
                  status_.configured ? 1u : 0u);
        unlock();
        return false;
    }
    if (status_.state == StorageSyncState::Working) {
        post_therapy_requested_.store(true);
    } else {
        (void)queue_post_therapy_locked(nonzero_millis(millis()));
    }
    unlock();
    return true;
}

bool StorageSyncEngine::prepare_upload_buffer_locked() {
    if (upload_buffer_) return true;
    upload_buffer_size_ = AC_STORAGE_SYNC_UPLOAD_CHUNK;
    upload_chunk_size_ = 0;
    upload_buffer_ = static_cast<uint8_t *>(
        Memory::alloc_large(upload_buffer_size_, true));
    if (!upload_buffer_) {
        Log::logf(CAT_EXPORT, LOG_ERROR,
                  "[SMB] upload buffer allocation failed bytes=%u\n",
                  static_cast<unsigned>(upload_buffer_size_));
        return false;
    }
    return true;
}

void StorageSyncEngine::release_upload_buffer_locked() {
    if (upload_buffer_) {
        Memory::free(upload_buffer_);
        upload_buffer_ = nullptr;
    }
    upload_buffer_size_ = 0;
    upload_chunk_size_ = 0;
}

bool StorageSyncEngine::operation_abort_cb(void *ctx) {
    StorageSyncEngine *job = static_cast<StorageSyncEngine *>(ctx);
    return !job || job->abort_requested_.load() ||
           job->runtime_blocked_.load();
}

BackgroundOperationControl StorageSyncEngine::operation_control() const {
    BackgroundOperationControl operation;
    operation.started_ms = millis();
    operation.timeout_ms = SMB_OPERATION_TIMEOUT_MS;
    operation.should_abort = &StorageSyncEngine::operation_abort_cb;
    operation.ctx = const_cast<StorageSyncEngine *>(this);
    return operation;
}

void StorageSyncEngine::request_operation_abort() {
    bool expected = false;
    if (abort_requested_.compare_exchange_strong(expected, true)) {
        operation_generation_.fetch_add(1);
    }
}

bool StorageSyncEngine::next_file_locked() {
    const StorageWorkloadSnapshot storage =
        StorageService::workload_snapshot();
    if (!storage.valid) return false;
    if (!storage.available) {
        fail_locked("storage_unavailable");
        return false;
    }

    StorageExportPlannerItem item;
    char error[AC_STORAGE_ERROR_MAX] = {};
    const StorageExportPlannerResult result =
        export_planner_.next(item, error, sizeof(error));
    switch (result) {
        case StorageExportPlannerResult::Item:
            if (item.kind ==
                StorageExportPlannerItemKind::DatalogDayComplete) {
                if (!schedule_completed_datalog_day_locked(
                        item.datalog_day)) {
                    fail_locked("done_marker_path_failed");
                    return false;
                }
                state_batch_.clear();
                phase_ = pending_done_day_[0] ? WorkPhase::WriteDoneMarker
                                              : WorkPhase::NextFile;
                return true;
            }
            return plan_file_locked(item);
        case StorageExportPlannerResult::Yield:
            return true;
        case StorageExportPlannerResult::InventoryRequired: {
            char day[9] = {};
            if (!export_planner_.pending_datalog_day_inventory(
                    day, sizeof(day)) ||
                !queue_datalog_day_load_locked(day, WorkPhase::NextFile)) {
                fail_locked("planner_day_inventory_missing");
                return false;
            }
            return true;
        }
        case StorageExportPlannerResult::DecisionRequired:
            fail_locked("unexpected_planner_decision");
            return false;
        case StorageExportPlannerResult::Done:
            state_batch_.clear();
            if (const char *source = source_catalog_ ? source_catalog_->next_oximetry_source(source_cursor_) : nullptr) {
                if (!select_oximetry_source_locked(source)) return false;
                inventory_session_.reset();
                export_planner_.reset();
                phase_ = WorkPhase::LoadInventory;
            } else {
                phase_ = WorkPhase::Finish;
            }
            return true;
        case StorageExportPlannerResult::Error:
            fail_locked(error[0] ? error : "planner_failed");
            return false;
    }
    return true;
}

bool StorageSyncEngine::select_oximetry_source_locked(const char *source) {
    const int n = snprintf(source_state_dir_, sizeof(source_state_dir_), "%s/ox/%s", state_dir_, source);
    if (n < 0 || size_t(n) >= sizeof(source_state_dir_)) {
        fail_locked("state_path_too_long");
        return false;
    }
    oximetry_source_ = source;
    return true;
}

bool StorageSyncEngine::begin_export_planner_locked(char *error_out,
                                                 size_t error_out_size) {
    const auto &catalog = inventory_session_.catalog();
    if (!catalog) {
        copy_cstr(error_out, error_out_size, "export_inventory_missing");
        return false;
    }

    StorageExportPlannerConfig config;
    config.scope = StorageExportPlannerScope::FullCard;
    config.state_dir = inventory_state_dir();
    config.now_epoch = storage_export_current_epoch_seconds_or_zero();
    config.skip_completed_finalized_datalog_days =
        !run_kind_is_reconcile(current_run_kind_);
    return export_planner_.begin(config,
                                 catalog,
                                 error_out,
                                 error_out_size);
}

bool StorageSyncEngine::build_state_path_locked(const char *path,
                                             char *out,
                                             size_t out_size) const {
    if (!path || !out || out_size == 0 || !state_dir_[0]) return false;
    return storage_export_build_state_path(state_dir_,
                                           path,
                                           out,
                                           out_size);
}

uint32_t StorageSyncEngine::next_storage_generation_locked() {
    const uint32_t generation = next_storage_generation_;
    next_storage_generation_++;
    if (next_storage_generation_ == 0) next_storage_generation_ = 1;
    return generation;
}

bool StorageSyncEngine::queue_current_state_locked() {
    if (current_file_.completion == FileCompletion::None ||
        !state_batch_.add(current_file_.state_path,
                          current_file_.path,
                          current_file_.size,
                          current_file_.mtime)) {
        return false;
    }

    phase_ = WorkPhase::FlushState;
    return true;
}

bool StorageSyncEngine::schedule_completed_datalog_day_locked(const char *day) {
    pending_done_day_[0] = '\0';
    if (run_kind_is_reconcile(current_run_kind_)) return true;
    const auto &catalog = inventory_session_.catalog();
    if (!day || !day[0] || !catalog) return true;
    if (!storage_export_datalog_day_finalized(
            day,
            catalog->latest_datalog_day()) ||
        catalog->datalog_day_done(day)) {
        return true;
    }

    if (strlen(day) != 8) return false;
    copy_cstr(pending_done_day_, sizeof(pending_done_day_), day);
    return true;
}

bool StorageSyncEngine::prepare_state_file_locked() {
    if (pending_state_bytes_) return pending_state_path_[0] != '\0';

    const char *state_path = current_file_.state_path;
    const StorageExportInventoryView *inventory =
        inventory_session_.inventory_for_state_path(inventory_state_dir(), state_path);
    if (!inventory) return false;

    copy_cstr(pending_state_path_, sizeof(pending_state_path_), state_path);
    pending_state_bytes_ = state_batch_.build_file(*inventory, state_path);
    return pending_state_bytes_ != nullptr;
}

bool StorageSyncEngine::prepare_done_marker_locked() {
    if (pending_state_bytes_) return pending_state_path_[0] != '\0';
    if (!pending_done_day_[0] ||
        !storage_export_build_done_path(inventory_state_dir(),
                                        pending_done_day_,
                                        pending_state_path_,
                                        sizeof(pending_state_path_))) {
        return false;
    }

    char marker[24] = "done\n";
    if (oximetry_source_) {
        const auto revision = inventory_session_.catalog()->day_revision(pending_done_day_);
        snprintf(marker, sizeof(marker), "%llu\n", static_cast<unsigned long long>(revision));
    }
    pending_state_bytes_ = LargeByteBuffer::copy_and_freeze(marker, strlen(marker));
    return pending_state_bytes_ != nullptr;
}

bool StorageSyncEngine::remote_parent_dir_locked(const char *remote_path,
                                              char *out,
                                              size_t out_size) const {
    if (!remote_path || !out || out_size == 0) return false;
    const char *slash = strrchr(remote_path, '/');
    if (!slash) {
        out[0] = '\0';
        return true;
    }
    const size_t len = static_cast<size_t>(slash - remote_path);
    if (len >= out_size) return false;
    memcpy(out, remote_path, len);
    out[len] = '\0';
    return true;
}

bool StorageSyncEngine::plan_file_locked(const StorageExportPlannerItem &item) {
    const char *path = item.path;
    clear_current_file_locked();
    copy_cstr(current_file_.path, sizeof(current_file_.path), path);
    copy_cstr(status_.current_path, sizeof(status_.current_path), path);
    status_.files_seen++;
    status_.updated_ms = nonzero_millis(millis());

    if (!item.info.exists || item.info.is_dir) {
        phase_ = WorkPhase::NextFile;
        return true;
    }
    current_file_.size = item.info.size;
    current_file_.mtime = item.info.mtime;
    if (!stream_port_) {
        fail_locked("stream_port_unavailable");
        return false;
    }
    current_file_.local.configure(*stream_port_, path,
                                  current_file_.size,
                                  current_file_.mtime);

    if (!item.state_path[0]) {
        fail_locked("state_path_failed");
        return false;
    }
    copy_cstr(current_file_.state_path,
              sizeof(current_file_.state_path),
              item.state_path);
    current_file_.shared_receipt =
        item.state_write_mode == StorageExportStateWriteMode::Append;
    current_file_.local_state_complete = item.local_state_complete;
    if (current_file_.local_state_complete) {
        if (!run_kind_is_reconcile(current_run_kind_)) {
            status_.files_skipped++;
            clear_current_file_locked();
            phase_ = WorkPhase::NextFile;
            return true;
        }
    }
    char archive_path[AC_STORAGE_PATH_MAX];
    if (oximetry_source_) {
        snprintf(archive_path, sizeof(archive_path), "/Oximetry%s", path + strlen(OximetryArchiveRoot));
        path = archive_path;
    }
    if (!smb_.make_remote_path(path,
                               current_file_.remote_path,
                               sizeof(current_file_.remote_path)) ||
        !remote_parent_dir_locked(current_file_.remote_path,
                                  current_file_.remote_dir,
                                  sizeof(current_file_.remote_dir))) {
        fail_locked("remote_path_failed");
        return false;
    }
    if (run_kind_is_reconcile(current_run_kind_)) {
        phase_ = WorkPhase::ResolveRemoteFile;
        return true;
    }
    phase_ = WorkPhase::EnsureRemoteDir;
    return true;
}

void StorageSyncEngine::close_local_locked(bool complete) {
    current_file_.local.close(complete);
}

void StorageSyncEngine::clear_current_file_locked() {
    close_local_locked();
    current_file_ = CurrentFile();
    status_.current_path[0] = '\0';
}

void StorageSyncEngine::finish_run_locked() {
    export_planner_.reset();
    reset_inventory_locked();
    release_upload_buffer_locked();
    smb_configured_ = false;
    state_io_.reset();
    state_batch_.clear();
    pending_state_path_[0] = '\0';
    pending_done_day_[0] = '\0';
    pending_state_bytes_.reset();
    clear_current_file_locked();
    ensured_remote_dir_[0] = '\0';
    const bool current_run_verify = run_kind_is_verify(current_run_kind_);
    const bool current_run_reconcile =
        run_kind_is_reconcile(current_run_kind_);
    status_.state = StorageSyncState::Idle;
    status_.pending = false;
    pending_run_kind_ = RunKind::Manual;
    status_.pending_reason[0] = '\0';
    status_.last_error[0] = '\0';
    status_.updated_ms = nonzero_millis(millis());
    retry_due_ms_ = 0;
    retry_attempt_ = 0;
    phase_ = WorkPhase::Idle;
    if (current_run_verify) {
        status_.last_verify_epoch = storage_export_current_epoch_seconds_or_zero();
        status_.last_verify_files_seen = status_.files_seen;
        if (current_run_reconcile) {
            status_.last_reconcile_epoch = status_.last_verify_epoch;
            status_.last_reconcile_files_seen = status_.files_seen;
        }
        if (current_run_reconcile && status_.files_uploaded > 0) {
            status_.last_sync_epoch = status_.last_verify_epoch;
            status_.last_sync_files_seen = status_.files_seen;
            status_.last_sync_files_uploaded = status_.files_uploaded;
            status_.last_sync_files_skipped = status_.files_skipped;
            status_.last_sync_files_failed = status_.files_failed;
            status_.last_sync_bytes_uploaded = status_.bytes_uploaded;
        }
        if (current_run_kind_ == RunKind::StartupCheck) {
            Log::logf(CAT_EXPORT,
                      LOG_INFO,
                      "[SMB] startup check ok endpoint=%s\n",
                      config_.endpoint);
        } else {
            Log::logf(CAT_EXPORT,
                      LOG_INFO,
                      "[SMB] verify ok endpoint=%s files=%u remote_ok=%u "
                      "uploaded=%u\n",
                      config_.endpoint,
                      static_cast<unsigned>(status_.files_seen),
                      static_cast<unsigned>(status_.files_skipped),
                      static_cast<unsigned>(status_.files_uploaded));
        }
    } else {
        status_.last_sync_epoch = storage_export_current_epoch_seconds_or_zero();
        status_.last_sync_files_seen = status_.files_seen;
        status_.last_sync_files_uploaded = status_.files_uploaded;
        status_.last_sync_files_skipped = status_.files_skipped;
        status_.last_sync_files_failed = status_.files_failed;
        status_.last_sync_bytes_uploaded = status_.bytes_uploaded;
        if (status_.last_sync_epoch != 0 &&
            status_.last_sync_epoch > status_.last_verify_epoch) {
            status_.last_verify_epoch = status_.last_sync_epoch;
            status_.last_verify_files_seen = status_.files_seen;
        }
        Log::logf(CAT_EXPORT,
                  LOG_INFO,
                  "[SMB] done seen=%u uploaded=%u skipped=%u failed=%u "
                  "bytes=%llu\n",
                  static_cast<unsigned>(status_.files_seen),
                  static_cast<unsigned>(status_.files_uploaded),
                  static_cast<unsigned>(status_.files_skipped),
                  static_cast<unsigned>(status_.files_failed),
                  static_cast<unsigned long long>(status_.bytes_uploaded));
    }
    completed_sequence_++;
    if (completed_sequence_ == 0) completed_sequence_++;

    const bool persist_result = current_run_kind_ != RunKind::StartupCheck ||
                                metadata_loaded_;
    if (persist_result && !queue_result_metadata_save_locked()) {
        Log::logf(CAT_EXPORT,
                  LOG_WARN,
                  "[SMB] metadata save queue failed path=%s/%s\n",
                  state_dir_[0] ? state_dir_ : "--",
                  SYNC_METADATA_FILE);
    }
    current_run_kind_ = RunKind::Manual;
    queue_deferred_post_therapy_locked(status_.updated_ms);
    publish_runtime_locked();
}

void StorageSyncEngine::preempt_run_locked() {
    const RunKind kind = current_run_kind_;
    const WorkPhase interrupted_phase = phase_;
    const uint32_t now_ms = nonzero_millis(millis());

    const uint32_t elapsed_ms = status_.started_ms
        ? static_cast<uint32_t>(now_ms - status_.started_ms) : 0;

    char current_path[AC_STORAGE_PATH_MAX] = {};
    copy_cstr(current_path, sizeof(current_path), current_file_.path);

    char reason[AC_STORAGE_SYNC_REASON_MAX] = {};

    copy_cstr(reason,
              sizeof(reason),
              status_.pending_reason[0]
                  ? status_.pending_reason
                  : run_kind_reason(kind));

    const char *cause = runtime_blocked_.load()
        ? "priority_activity"
        : (!network_available_.load() ? "network_unavailable"
                                      : "abort_requested");

    reset_run_locked(true);

    pending_run_kind_ = kind;
    status_.state = StorageSyncState::Pending;
    status_.pending = true;
    copy_cstr(status_.pending_reason, sizeof(status_.pending_reason), reason);
    status_.last_error[0] = '\0';
    status_.updated_ms = now_ms;
    retry_due_ms_ = 0;
    retry_attempt_ = 0;

    Log::logf(CAT_EXPORT,
              LOG_INFO,
              "[SMB] preempted phase=%s elapsed_ms=%lu current=%s "
              "cause=%s queued_reason=%s\n",
              work_phase_name(interrupted_phase),
              static_cast<unsigned long>(elapsed_ms),
              current_path[0] ? current_path : "--",
              cause,
              status_.pending_reason);
    publish_runtime_locked();
}

void StorageSyncEngine::fail_locked(const char *error) {
    if (error && strcmp(error, "preempted") == 0) {
        preempt_run_locked();
        return;
    }

    const WorkPhase failed_phase = phase_;
    const RunKind failed_kind = current_run_kind_;
    const bool current_run_verify = run_kind_is_verify(current_run_kind_);
    const bool current_run_reconcile =
        run_kind_is_reconcile(current_run_kind_);
    const bool failed_verify_only =
        current_run_verify && !current_run_reconcile;
    close_local_locked();
    export_planner_.reset();
    reset_inventory_locked();
    smb_.abort_connection();
    smb_configured_ = false;
    release_upload_buffer_locked();
    state_io_.reset();
    state_batch_.clear();
    pending_state_path_[0] = '\0';
    pending_done_day_[0] = '\0';
    pending_state_bytes_.reset();
    ensured_remote_dir_[0] = '\0';
    status_.state = StorageSyncState::Error;
    status_.pending = false;
    if (!failed_verify_only) status_.files_failed++;
    copy_cstr(status_.last_error, sizeof(status_.last_error),
              error ? error : "sync_error");
    status_.last_failure_epoch = storage_export_current_epoch_seconds_or_zero();
    copy_cstr(status_.last_failure_error,
              sizeof(status_.last_failure_error),
              status_.last_error);
    status_.updated_ms = nonzero_millis(millis());
    phase_ = WorkPhase::Idle;
    if (status_.enabled && status_.configured) {
        const size_t backoff_count =
            sizeof(SYNC_RETRY_BACKOFF_MS) / sizeof(SYNC_RETRY_BACKOFF_MS[0]);
        const size_t index = retry_attempt_ < backoff_count ?
            retry_attempt_ : backoff_count - 1;
        retry_due_ms_ = status_.updated_ms + SYNC_RETRY_BACKOFF_MS[index];
        if (retry_attempt_ < 255) retry_attempt_++;
    } else {
        retry_due_ms_ = 0;
        retry_attempt_ = 0;
    }
    const uint32_t retry_in_ms =
        retry_due_ms_ ? static_cast<uint32_t>(retry_due_ms_ -
                                              status_.updated_ms) : 0;
    Log::logf(CAT_EXPORT,
              LOG_WARN,
              "[SMB] failed phase=%s error=%s local=%s remote=%s "
              "remote_dir=%s reason=%s retry_ms=%lu attempt=%u "
              "seen=%u uploaded=%u skipped=%u failed=%u bytes=%llu\n",
              work_phase_name(failed_phase),
              status_.last_error,
              current_file_.path[0] ? current_file_.path : "--",
              current_file_.remote_path[0] ? current_file_.remote_path : "--",
              current_file_.remote_dir[0] ? current_file_.remote_dir : "--",
              status_.pending_reason[0] ? status_.pending_reason : "--",
              static_cast<unsigned long>(retry_in_ms),
              static_cast<unsigned>(retry_attempt_),
              static_cast<unsigned>(status_.files_seen),
              static_cast<unsigned>(status_.files_uploaded),
              static_cast<unsigned>(status_.files_skipped),
              static_cast<unsigned>(status_.files_failed),
              static_cast<unsigned long long>(status_.bytes_uploaded));
    const bool persist_failure = failed_kind != RunKind::StartupCheck ||
                                 metadata_loaded_;
    if (persist_failure && !queue_result_metadata_save_locked()) {
        Log::logf(CAT_EXPORT,
                  LOG_WARN,
                  "[SMB] metadata save queue failed after error "
                  "path=%s/%s\n",
                  state_dir_[0] ? state_dir_ : "--",
                  SYNC_METADATA_FILE);
    }
    pending_run_kind_ = failed_kind;
    current_run_kind_ = RunKind::Manual;
    publish_runtime_locked();
}

void StorageSyncEngine::queue_retry_locked(uint32_t now_ms) {
    if (status_.state != StorageSyncState::Error || retry_due_ms_ == 0 ||
        static_cast<int32_t>(now_ms - retry_due_ms_) < 0) {
        return;
    }
    status_.pending = true;
    status_.state = StorageSyncState::Pending;
    if (!status_.pending_reason[0]) {
        if (pending_run_kind_ == RunKind::Manual &&
            status_.last_run_verify) {
            pending_run_kind_ = RunKind::StartupCheck;
        } else if (pending_run_kind_ == RunKind::Manual) {
            pending_run_kind_ = RunKind::Retry;
        }
        copy_cstr(status_.pending_reason,
                  sizeof(status_.pending_reason),
                  run_kind_reason(pending_run_kind_));
    }
    status_.updated_ms = now_ms;
    publish_runtime_locked();
}

bool StorageSyncEngine::cancel_scheduled_reconcile_locked() {
    if (!cancel_scheduled_reconcile_requested_.exchange(false)) return false;

    const bool current =
        status_.state == StorageSyncState::Working &&
        run_kind_is_scheduled_reconcile(current_run_kind_);
    const bool pending =
        run_kind_is_scheduled_reconcile(pending_run_kind_) &&
        (status_.pending || status_.state == StorageSyncState::Error);
    if (!current && !pending) return false;

    reset_run_locked(false);
    status_.state = status_.enabled && status_.configured
        ? StorageSyncState::Idle : StorageSyncState::Disabled;
    status_.pending = false;
    status_.pending_reason[0] = '\0';
    status_.last_error[0] = '\0';
    status_.updated_ms = nonzero_millis(millis());
    retry_due_ms_ = 0;
    retry_attempt_ = 0;
    publish_runtime_locked();

    Log::logf(CAT_EXPORT,
              LOG_DEBUG,
              "[SMB] scheduled reconcile cancelled for priority work\n");
    return true;
}

bool StorageSyncEngine::cancel_post_therapy_locked() {
    if (!cancel_post_therapy_requested_.exchange(false)) return false;

    post_therapy_requested_.store(false);
    const bool current = status_.state == StorageSyncState::Working &&
                         current_run_kind_ == RunKind::PostTherapy;
    const bool pending = pending_run_kind_ == RunKind::PostTherapy &&
                         (status_.pending ||
                          status_.state == StorageSyncState::Error);
    if (!current && !pending) return false;

    reset_run_locked(false);
    status_.state = status_.enabled && status_.configured
        ? StorageSyncState::Idle : StorageSyncState::Disabled;
    status_.pending = false;
    status_.pending_reason[0] = '\0';
    status_.last_error[0] = '\0';
    status_.updated_ms = nonzero_millis(millis());
    retry_due_ms_ = 0;
    retry_attempt_ = 0;
    publish_runtime_locked();

    Log::logf(CAT_EXPORT,
              LOG_INFO,
              "[SMB] stale post-therapy sync cancelled by new therapy\n");
    return true;
}

bool StorageSyncEngine::prepare_step_locked(uint32_t now_ms, ExportStep &result) {
    apply_pending_config_locked();
    if (cancel_post_therapy_locked()) {
        result = ExportStep::Idle;
        return false;
    }
    if (cancel_scheduled_reconcile_locked()) {
        result = ExportStep::Idle;
        return false;
    }
    if (!service_result_metadata_save_locked(result)) return false;

    const uint32_t defer_until = idle_defer_until_ms_.load();
    if (defer_until != 0 &&
        static_cast<int32_t>(now_ms - defer_until) < 0 &&
        status_.state != StorageSyncState::Working) {
        result = status_.pending ? ExportStep::Waiting : ExportStep::Idle;
        return false;
    }
    queue_retry_locked(now_ms);
    queue_deferred_post_therapy_locked(now_ms);

    if (abort_requested_.load() &&
        status_.state == StorageSyncState::Working) {
        preempt_run_locked();
        result = status_.pending ? ExportStep::Waiting : ExportStep::Idle;
        return false;
    }

    if (runtime_blocked_.load()) {
        result = status_.pending ? ExportStep::Waiting : ExportStep::Idle;
        return false;
    }

    const bool ready =
        status_.enabled && status_.configured &&
        (status_.pending || status_.state == StorageSyncState::Working);
    if (!ready) {
        result = ExportStep::Idle;
        return false;
    }
    if (status_.pending && status_.state != StorageSyncState::Working &&
        !network_available_.load()) {
        status_.network_available = false;
        result = ExportStep::Idle;
        return false;
    }
    status_.network_available = network_available_.load();
    const RunKind run_kind = status_.state == StorageSyncState::Working
        ? current_run_kind_ : pending_run_kind_;
    if (run_kind != RunKind::StartupCheck) {
        const StorageWorkloadSnapshot storage =
            StorageService::workload_snapshot();
        if (!storage.valid || storage.busy || storage.edf_queued > 0 ||
            storage.open_file_count > 0) {
            result = ExportStep::Waiting;
            return false;
        }
        if (status_.state != StorageSyncState::Working &&
            storage.maintenance_active) {
            result = ExportStep::Waiting;
            return false;
        }
    }
    if (status_.state != StorageSyncState::Working &&
        !begin_run_locked()) {
        result = ExportStep::Idle;
        return false;
    }
    return true;
}

ExportStep StorageSyncEngine::step_validate_local_locked() {
    const StorageFileClientResult io_result = state_io_.poll();
    if (io_result == StorageFileClientResult::Waiting) {
        return ExportStep::Waiting;
    }
    if (io_result == StorageFileClientResult::Error) {
        fail_locked(state_io_.error()[0] ? state_io_.error()
                                         : "local_stat_failed");
        return ExportStep::Idle;
    }
    if (io_result == StorageFileClientResult::Ready) {
        const StorageFileInfo info = state_io_.info();
        state_io_.reset();
        if (!info.exists || info.directory ||
            info.size != current_file_.size ||
            info.modified != current_file_.mtime) {
            fail_locked("local_changed");
            return ExportStep::Idle;
        }
        if (!queue_current_state_locked()) {
            fail_locked("state_batch_failed");
            return ExportStep::Idle;
        }

        return ExportStep::Working;
    }

    const OperationAdmission admission = state_io_.request_stat(
        current_file_.path,
        next_storage_generation_locked());
    if (admission == OperationAdmission::Busy) return ExportStep::Waiting;
    if (admission != OperationAdmission::Accepted) {
        fail_locked("local_stat_rejected");
        return ExportStep::Idle;
    }

    return ExportStep::Waiting;
}

ExportStep StorageSyncEngine::step_flush_state_locked() {
    const StorageFileClientResult io_result = state_io_.poll();
    if (io_result == StorageFileClientResult::Waiting) {
        return ExportStep::Waiting;
    }
    if (io_result == StorageFileClientResult::Error) {
        fail_locked(state_io_.error()[0] ? state_io_.error()
                                         : "state_write_failed");
        return ExportStep::Idle;
    }
    if (io_result == StorageFileClientResult::Ready) {
        state_io_.reset();
        // The day inventory predates this run; keep its new rows for the next file.
        if (!current_file_.shared_receipt) state_batch_.erase_state_path(pending_state_path_);
        pending_state_path_[0] = '\0';
        pending_state_bytes_.reset();

        if (current_file_.completion == FileCompletion::Uploaded) status_.files_uploaded++;
        else status_.files_skipped++;

        clear_current_file_locked();
        phase_ = WorkPhase::NextFile;
        return ExportStep::Working;
    }

    const char *state_path = current_file_.state_path;
    if (!inventory_session_.inventory_for_state_path(inventory_state_dir(), state_path)) {
        char day[9] = {};
        if (!storage_export_state_path_datalog_day(inventory_state_dir(),
                                                   state_path,
                                                   day,
                                                   sizeof(day)) ||
            !queue_datalog_day_load_locked(day, WorkPhase::FlushState)) {
            fail_locked("state_inventory_missing");
            return ExportStep::Idle;
        }
        return ExportStep::Working;
    }

    if (!prepare_state_file_locked()) {
        fail_locked("state_file_build_failed");
        return ExportStep::Idle;
    }
    const OperationAdmission admission = inventory_session_.replace_receipt(state_io_,
        pending_state_path_,
        pending_state_bytes_,
        next_storage_generation_locked());
    if (admission == OperationAdmission::Busy) return ExportStep::Waiting;
    if (admission != OperationAdmission::Accepted) {
        fail_locked("state_write_rejected");
        return ExportStep::Idle;
    }

    return ExportStep::Waiting;
}

ExportStep StorageSyncEngine::step_write_done_marker_locked() {
    if (!pending_done_day_[0]) {
        phase_ = WorkPhase::NextFile;
        return ExportStep::Working;
    }

    const StorageFileClientResult io_result = state_io_.poll();
    if (io_result == StorageFileClientResult::Waiting) {
        return ExportStep::Waiting;
    }
    if (io_result == StorageFileClientResult::Error) {
        fail_locked(state_io_.error()[0] ? state_io_.error()
                                         : "done_marker_write_failed");
        return ExportStep::Idle;
    }
    if (io_result == StorageFileClientResult::Ready) {
        state_io_.reset();
        if (oximetry_source_) {
            Log::logf(CAT_EXPORT, LOG_DEBUG, "[SMB] day complete source=%s day=%s\n",
                      oximetry_source_, pending_done_day_);
        } else {
            Log::logf(CAT_EXPORT, LOG_INFO, "[SMB] DATALOG day complete day=%s\n", pending_done_day_);
        }
        pending_done_day_[0] = '\0';
        pending_state_path_[0] = '\0';
        pending_state_bytes_.reset();
        phase_ = WorkPhase::NextFile;
        return ExportStep::Working;
    }

    if (!prepare_done_marker_locked()) {
        fail_locked("done_marker_build_failed");
        return ExportStep::Idle;
    }
    const OperationAdmission admission = inventory_session_.replace_receipt(state_io_,
        pending_state_path_,
        pending_state_bytes_,
        next_storage_generation_locked());
    if (admission == OperationAdmission::Busy) return ExportStep::Waiting;
    if (admission != OperationAdmission::Accepted) {
        fail_locked("done_marker_write_rejected");
        return ExportStep::Idle;
    }

    return ExportStep::Waiting;
}

bool StorageSyncEngine::phase_has_local_io(WorkPhase phase) {
    switch (phase) {
        case WorkPhase::OpenLocal:
        case WorkPhase::ReadLocalChunk:
            return true;

        case WorkPhase::Idle:
        case WorkPhase::LoadMetadata:
        case WorkPhase::LoadInventory:
        case WorkPhase::LoadDatalogDay:
        case WorkPhase::ResolveHost:
        case WorkPhase::Connect:
        case WorkPhase::EnsureBaseDir:
        case WorkPhase::NextFile:
        case WorkPhase::ResolveRemoteFile:
        case WorkPhase::EnsureRemoteDir:
        case WorkPhase::OpenRemote:
        case WorkPhase::UploadChunk:
        case WorkPhase::CloseRemote:
        case WorkPhase::ValidateLocal:
        case WorkPhase::FlushState:
        case WorkPhase::WriteDoneMarker:
        case WorkPhase::Finish:
            return false;
    }
    return false;
}

void StorageSyncEngine::execute_local_io_phase(WorkPhase phase,
                                               LocalIoResult &result) {
    result = LocalIoResult();
    BackgroundOperationControl operation = operation_control();

    switch (phase) {
        case WorkPhase::OpenLocal:
            result.ok = current_file_.local.open(operation,
                                                  result.error,
                                                  sizeof(result.error));
            return;

        case WorkPhase::ReadLocalChunk: {
            const uint64_t remaining =
                current_file_.size - current_file_.offset;
            size_t to_read = upload_buffer_size_;
            if (remaining < to_read) {
                to_read = static_cast<size_t>(remaining);
            }

            if (!current_file_.local.read_exact(upload_buffer_,
                                                to_read,
                                                operation,
                                                result.error,
                                                sizeof(result.error))) {
                return;
            }

            result.transferred = static_cast<int>(to_read);
            result.ok = true;
            return;
        }

        case WorkPhase::Idle:
        case WorkPhase::LoadMetadata:
        case WorkPhase::LoadInventory:
        case WorkPhase::LoadDatalogDay:
        case WorkPhase::ResolveHost:
        case WorkPhase::Connect:
        case WorkPhase::EnsureBaseDir:
        case WorkPhase::NextFile:
        case WorkPhase::ResolveRemoteFile:
        case WorkPhase::EnsureRemoteDir:
        case WorkPhase::OpenRemote:
        case WorkPhase::UploadChunk:
        case WorkPhase::CloseRemote:
        case WorkPhase::ValidateLocal:
        case WorkPhase::FlushState:
        case WorkPhase::WriteDoneMarker:
        case WorkPhase::Finish:
            copy_cstr(result.error,
                      sizeof(result.error),
                      "invalid_local_io_phase");
            return;
    }
}

ExportStep StorageSyncEngine::publish_local_io_phase_locked(
    WorkPhase phase,
    const LocalIoResult &result) {
    if (status_.state != StorageSyncState::Working || phase_ != phase) {
        smb_.abort_connection();
        return ExportStep::Idle;
    }

    if (!background_operation_result_current(
            result.operation_generation,
            operation_generation_.load(),
            abort_requested_.load()) ||
        pending_config_valid_ ||
        runtime_blocked_.load() ||
        !network_available_.load()) {
        preempt_run_locked();
        apply_pending_config_locked();
        return status_.pending ? ExportStep::Waiting : ExportStep::Idle;
    }

    if (!result.ok) {
        fail_locked(result.error[0] ? result.error : "network_io_failed");
        return ExportStep::Idle;
    }

    switch (phase) {
        case WorkPhase::OpenLocal:
            phase_ = WorkPhase::OpenRemote;
            return ExportStep::Working;

        case WorkPhase::ReadLocalChunk:
            upload_chunk_size_ = static_cast<size_t>(result.transferred);
            phase_ = WorkPhase::UploadChunk;
            return ExportStep::Working;

        case WorkPhase::Idle:
        case WorkPhase::LoadMetadata:
        case WorkPhase::LoadInventory:
        case WorkPhase::LoadDatalogDay:
        case WorkPhase::ResolveHost:
        case WorkPhase::Connect:
        case WorkPhase::EnsureBaseDir:
        case WorkPhase::NextFile:
        case WorkPhase::ResolveRemoteFile:
        case WorkPhase::EnsureRemoteDir:
        case WorkPhase::OpenRemote:
        case WorkPhase::UploadChunk:
        case WorkPhase::CloseRemote:
        case WorkPhase::ValidateLocal:
        case WorkPhase::FlushState:
        case WorkPhase::WriteDoneMarker:
        case WorkPhase::Finish:
            fail_locked("invalid_local_io_phase");
            return ExportStep::Idle;
    }
    return ExportStep::Idle;
}

ExportStep StorageSyncEngine::step_ensure_base_dir_locked(
    char *error_out,
    size_t error_out_size) {
    char base_path[AC_STORAGE_SMB_REMOTE_PATH_MAX] = {};
    if (!smb_.make_remote_path("/", base_path, sizeof(base_path))) {
        fail_locked("remote_path_failed");
        return ExportStep::Idle;
    }

    BackgroundOperationControl operation = operation_control();
    const StorageSmbOperationResult result = smb_.step_ensure_directory(
        base_path, error_out, error_out_size, &operation);
    if (result == StorageSmbOperationResult::Waiting) {
        return ExportStep::Working;
    }
    if (result == StorageSmbOperationResult::Error) {
        fail_locked(error_out[0] ? error_out : "remote_mkdir_failed");
        return ExportStep::Idle;
    }

    phase_ = WorkPhase::Finish;
    return ExportStep::Working;
}

ExportStep StorageSyncEngine::step_resolve_remote_file_locked(
    char *error_out,
    size_t error_out_size) {
    StorageSmbRemoteStat remote;
    BackgroundOperationControl operation = operation_control();
    const StorageSmbOperationResult result = smb_.step_stat(
        current_file_.remote_path,
        remote,
        error_out,
        error_out_size,
        &operation);
    if (result == StorageSmbOperationResult::Waiting) {
        return ExportStep::Working;
    }
    if (result == StorageSmbOperationResult::Error) {
        fail_locked(error_out[0] ? error_out : "remote_stat_failed");
        return ExportStep::Idle;
    }

    if (remote.exists && !remote.directory &&
        remote.size == current_file_.size) {
        if (current_file_.local_state_complete) {
            status_.files_skipped++;
            clear_current_file_locked();
            phase_ = WorkPhase::NextFile;
        } else {
            current_file_.completion = FileCompletion::Skipped;
            phase_ = WorkPhase::ValidateLocal;
        }
        return ExportStep::Working;
    }

    Log::logf(CAT_EXPORT,
              LOG_WARN,
              "[SMB] reconcile upload local=%s remote=%s "
              "exists=%u dir=%u remote_size=%llu local_size=%llu\n",
              current_file_.path,
              current_file_.remote_path,
              remote.exists ? 1u : 0u,
              remote.directory ? 1u : 0u,
              static_cast<unsigned long long>(remote.size),
              static_cast<unsigned long long>(current_file_.size));
    phase_ = WorkPhase::EnsureRemoteDir;
    return ExportStep::Working;
}

ExportStep StorageSyncEngine::step_ensure_remote_dir_locked(
    char *error_out,
    size_t error_out_size) {
    if (strcmp(ensured_remote_dir_, current_file_.remote_dir) == 0) {
        phase_ = WorkPhase::OpenLocal;
        return ExportStep::Working;
    }

    BackgroundOperationControl operation = operation_control();
    const StorageSmbOperationResult result = smb_.step_ensure_directory(
        current_file_.remote_dir,
        error_out,
        error_out_size,
        &operation);
    if (result == StorageSmbOperationResult::Waiting) {
        return ExportStep::Working;
    }
    if (result == StorageSmbOperationResult::Error) {
        fail_locked(error_out[0] ? error_out : "remote_mkdir_failed");
        return ExportStep::Idle;
    }

    copy_cstr(ensured_remote_dir_,
              sizeof(ensured_remote_dir_),
              current_file_.remote_dir);
    phase_ = WorkPhase::OpenLocal;
    return ExportStep::Working;
}

ExportStep StorageSyncEngine::step_open_remote_locked(
    char *error_out,
    size_t error_out_size) {
    BackgroundOperationControl operation = operation_control();
    const StorageSmbOperationResult result = smb_.step_open_writer(
        current_file_.remote_path,
        error_out,
        error_out_size,
        &operation);
    if (result == StorageSmbOperationResult::Waiting) {
        return ExportStep::Working;
    }
    if (result == StorageSmbOperationResult::Error) {
        fail_locked(error_out[0] ? error_out : "remote_open_failed");
        return ExportStep::Idle;
    }

    current_file_.offset = 0;
    phase_ = current_file_.size == 0
        ? WorkPhase::CloseRemote
        : WorkPhase::ReadLocalChunk;
    return ExportStep::Working;
}

ExportStep StorageSyncEngine::step_upload_chunk_locked(
    char *error_out,
    size_t error_out_size) {
    size_t transferred = 0;
    BackgroundOperationControl operation = operation_control();
    const StorageSmbOperationResult result = smb_.step_write(
        upload_buffer_,
        upload_chunk_size_,
        transferred,
        error_out,
        error_out_size,
        &operation);
    if (result == StorageSmbOperationResult::Waiting) {
        return ExportStep::Working;
    }
    if (result == StorageSmbOperationResult::Error) {
        fail_locked(error_out[0] ? error_out : "remote_write_failed");
        return ExportStep::Idle;
    }
    if (transferred != upload_chunk_size_) {
        fail_locked("remote_write_short");
        return ExportStep::Idle;
    }

    current_file_.offset += static_cast<uint64_t>(transferred);
    status_.bytes_uploaded += static_cast<uint64_t>(transferred);
    status_.updated_ms = nonzero_millis(millis());
    upload_chunk_size_ = 0;
    phase_ = current_file_.offset >= current_file_.size
        ? WorkPhase::CloseRemote
        : WorkPhase::ReadLocalChunk;
    return ExportStep::Working;
}

ExportStep StorageSyncEngine::step_close_remote_locked(
    char *error_out,
    size_t error_out_size) {
    BackgroundOperationControl operation = operation_control();
    const StorageSmbOperationResult result = smb_.step_close_writer(
        error_out, error_out_size, &operation);
    if (result == StorageSmbOperationResult::Waiting) {
        return ExportStep::Working;
    }
    if (result == StorageSmbOperationResult::Error) {
        fail_locked(error_out[0] ? error_out : "remote_close_failed");
        return ExportStep::Idle;
    }

    close_local_locked(true);
    current_file_.completion = FileCompletion::Uploaded;
    phase_ = WorkPhase::ValidateLocal;
    return ExportStep::Working;
}

ExportStep StorageSyncEngine::step_finish_locked() {
    BackgroundOperationControl operation = operation_control();
    const StorageSmbOperationResult result = smb_.step_disconnect(&operation);
    if (result == StorageSmbOperationResult::Waiting) {
        return ExportStep::Working;
    }

    finish_run_locked();
    return ExportStep::Idle;
}

ExportStep StorageSyncEngine::step_work_phase_locked() {
    char error[AC_STORAGE_ERROR_MAX] = {};
    switch (phase_) {
        case WorkPhase::Idle:
            phase_ = metadata_loaded_ ? WorkPhase::LoadInventory
                                      : WorkPhase::LoadMetadata;
            return ExportStep::Working;

        case WorkPhase::LoadMetadata:
            return step_load_metadata_locked();

        case WorkPhase::LoadInventory:
            return step_load_inventory_locked();

        case WorkPhase::LoadDatalogDay:
            return step_load_datalog_day_locked();

        case WorkPhase::ResolveHost:
            return step_resolve_host_locked();

        case WorkPhase::Connect:
            return step_connect_locked();

        case WorkPhase::EnsureBaseDir:
            return step_ensure_base_dir_locked(error, sizeof(error));

        case WorkPhase::ResolveRemoteFile:
            return step_resolve_remote_file_locked(error, sizeof(error));

        case WorkPhase::EnsureRemoteDir:
            return step_ensure_remote_dir_locked(error, sizeof(error));

        case WorkPhase::OpenRemote:
            return step_open_remote_locked(error, sizeof(error));

        case WorkPhase::UploadChunk:
            return step_upload_chunk_locked(error, sizeof(error));

        case WorkPhase::CloseRemote:
            return step_close_remote_locked(error, sizeof(error));

        case WorkPhase::Finish:
            return step_finish_locked();

        case WorkPhase::OpenLocal:
        case WorkPhase::ReadLocalChunk:
            return ExportStep::Waiting;

        case WorkPhase::NextFile:
            return next_file_locked() ? ExportStep::Working : ExportStep::Idle;

        case WorkPhase::ValidateLocal:
            return step_validate_local_locked();

        case WorkPhase::FlushState:
            return step_flush_state_locked();

        case WorkPhase::WriteDoneMarker:
            return step_write_done_marker_locked();
    }
    return ExportStep::Idle;
}

ExportStep StorageSyncEngine::step_resolve_host_locked() {
    char error[AC_STORAGE_ERROR_MAX] = {};
    if (!smb_configured_) {
        if (!smb_.configure(config_.endpoint,
                            config_.user,
                            config_.password,
                            error,
                            sizeof(error))) {
            fail_locked(error[0] ? error : "smb_configure_failed");
            return ExportStep::Idle;
        }
        smb_configured_ = true;
    }

    const StorageSmbOperationResult result = smb_.resolve_host(error,
                                                               sizeof(error));
    if (result == StorageSmbOperationResult::Waiting) {
        return ExportStep::Waiting;
    }
    if (result == StorageSmbOperationResult::Error) {
        fail_locked(error[0] ? error : "dns_lookup_failed");
        return ExportStep::Idle;
    }

    phase_ = WorkPhase::Connect;
    return ExportStep::Working;
}

ExportStep StorageSyncEngine::step_connect_locked() {
    char error[AC_STORAGE_ERROR_MAX] = {};
    BackgroundOperationControl operation = operation_control();
    const StorageSmbOperationResult result = smb_.step_connect(
        error, sizeof(error), &operation);

    if (result == StorageSmbOperationResult::Waiting) {
        return ExportStep::Working;
    }
    if (result == StorageSmbOperationResult::Error) {
        fail_locked(error[0] ? error : "connect_failed");
        return ExportStep::Idle;
    }

    if (run_kind_is_verify(current_run_kind_) &&
        !run_kind_is_reconcile(current_run_kind_)) {
        phase_ = WorkPhase::EnsureBaseDir;
        return ExportStep::Working;
    }
    if (!prepare_upload_buffer_locked()) {
        fail_locked("upload_buffer_alloc");
        return ExportStep::Idle;
    }

    phase_ = WorkPhase::NextFile;
    return ExportStep::Working;
}

ExportStep StorageSyncEngine::step() {
    if (!lock(20)) return ExportStep::Waiting;
    ExportStep result = ExportStep::Idle;
    if (!prepare_step_locked(nonzero_millis(millis()), result)) {
        unlock();
        return result;
    }

    const WorkPhase phase = phase_;
    if (!phase_has_local_io(phase)) {
        result = step_work_phase_locked();
        unlock();
        return result;
    }

    const uint32_t operation_generation = operation_generation_.load();
    unlock();

    LocalIoResult local_result;
    execute_local_io_phase(phase, local_result);
    local_result.operation_generation = operation_generation;

    if (!lock_ || xSemaphoreTake(lock_, portMAX_DELAY) != pdTRUE) {
        smb_.abort_connection();
        Log::logf(CAT_EXPORT,
                  LOG_ERROR,
                  "[SMB] state publish lock unavailable phase=%s\n",
                  work_phase_name(phase));
        return ExportStep::Idle;
    }
    result = publish_local_io_phase_locked(phase, local_result);
    unlock();
    return result;
}

StorageSyncStatus StorageSyncEngine::status() const {
    StorageSyncStatus out;
    if (lock(20)) {
        out = status_;
        out.retry_due_ms = retry_due_ms_;
        out.retry_attempt = retry_attempt_;
        out.network_available = network_available_.load();
        unlock();
    } else {
        const StorageSyncRuntimeStatus runtime = runtime_status();
        out.state = runtime.state;
        out.pending = runtime.pending;
        out.enabled = runtime.enabled;
        out.configured = runtime.configured;
        out.network_available = runtime.network_available;
    }
    if (out.last_sync_epoch != 0 &&
        out.last_sync_epoch > out.last_verify_epoch) {
        out.last_verify_epoch = out.last_sync_epoch;
        out.last_verify_files_seen = out.last_sync_files_seen;
    }
    return out;
}

StorageSyncRuntimeStatus StorageSyncEngine::runtime_status() const {
    StorageSyncRuntimeStatus out;
    out.state = static_cast<StorageSyncState>(runtime_state_.load());
    out.pending = runtime_pending_.load();
    out.durable_state_pending = runtime_durable_state_pending_.load();
    out.enabled = runtime_enabled_.load();
    out.configured = runtime_configured_.load();
    out.network_available = network_available_.load();
    out.scheduled_reconcile = runtime_scheduled_reconcile_.load();
    out.config_generation = runtime_config_generation_.load();
    out.completed_sequence = runtime_completed_sequence_.load();
    out.last_reconcile_epoch = runtime_last_reconcile_epoch_.load();
    return out;
}

}  // namespace aircannect
