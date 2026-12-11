#include "sleephq_sync_engine.h"
#include "oximetry_archive.h"

#include <algorithm>
#include <new>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <ArduinoJson.h>

#include "crc32.h"
#include "version.h"
#include "debug_log.h"
#include "memory_manager.h"
#include "runtime_clock.h"
#include "storage_export_plan.h"
#include "storage_service.h"
#include "string_util.h"
#include "tls_memory.h"

namespace aircannect {
namespace {

// Sum per-file digests so listing order cannot change the night fingerprint.
uint64_t night_file_digest(const char *path, const char *content_hash) {
    uint64_t digest = UINT64_C(14695981039346656037);
    for (const char *field : {path, content_hash}) {
        const size_t length = strlen(field) + 1;
        for (size_t i = 0; i < length; ++i) {
            digest ^= static_cast<unsigned char>(field[i]);
            digest *= UINT64_C(1099511628211);
        }
    }
    return digest;
}

static constexpr uint32_t SLEEPHQ_IMPORT_POLL_INTERVAL_MS = 2000;
// SleepHQ import processing is asynchronous server-side work. Per-day EDF
// imports can stay in "unpacking" briefly after upload completes, but a long
// wait hides a stuck server-side import.
static constexpr uint32_t SLEEPHQ_IMPORT_POLL_TIMEOUT_MS =
    5UL * 60UL * 1000UL;
static constexpr uint32_t SLEEPHQ_API_OPERATION_TIMEOUT_MS = 30UL * 1000UL;
static constexpr uint32_t SLEEPHQ_UPLOAD_MIN_TIMEOUT_MS = 60UL * 1000UL;
static constexpr uint32_t SLEEPHQ_UPLOAD_MAX_TIMEOUT_MS =
    10UL * 60UL * 1000UL;
static constexpr uint32_t SLEEPHQ_UPLOAD_MIN_BYTES_PER_SECOND = 8UL * 1024UL;
static constexpr uint32_t SLEEPHQ_RETRY_BACKOFF_MS[] = {
    15UL * 60UL * 1000UL,
    60UL * 60UL * 1000UL,
    6UL * 60UL * 60UL * 1000UL,
};
static constexpr uint32_t SLEEPHQ_HEAP_RETRY_MS = 10 * 1000;
static constexpr const char *SLEEPHQ_INFLIGHT_FILE = "inflight.state";
static constexpr size_t SLEEPHQ_INFLIGHT_MAX_BYTES = 512 * 1024;
static constexpr size_t SLEEPHQ_INFLIGHT_READ_STEP_BYTES = 512;
static constexpr size_t SLEEPHQ_REBUILD_MARKER_MAX_BYTES = 31;
static constexpr uint32_t SLEEPHQ_REMOTE_FILE_PER_PAGE = 50;
static constexpr const char *SLEEPHQ_IDENTIFICATION_PATH =
    "/Identification.json";
static constexpr size_t SLEEPHQ_IDENTIFICATION_JSON_MAX = 8192;
static constexpr uint32_t SLEEPHQ_REMOTE_MACHINE_PER_PAGE = 25;
static constexpr uint32_t SLEEPHQ_REMOTE_MACHINE_LOOKUP_LIMIT = 250;
static constexpr uint32_t SLEEPHQ_REMOTE_MACHINE_PAGE_LIMIT =
    (SLEEPHQ_REMOTE_MACHINE_LOOKUP_LIMIT + SLEEPHQ_REMOTE_MACHINE_PER_PAGE -
     1) /
    SLEEPHQ_REMOTE_MACHINE_PER_PAGE;
static constexpr uint32_t SLEEPHQ_DATALOG_REBUILD_COOLDOWN_SECONDS =
    6UL * 60UL * 60UL;

uint32_t sleep_hq_upload_timeout_ms(uint64_t size) {
    const uint64_t transfer_ms =
        (size * 1000ULL + SLEEPHQ_UPLOAD_MIN_BYTES_PER_SECOND - 1) /
        SLEEPHQ_UPLOAD_MIN_BYTES_PER_SECOND;
    uint64_t timeout_ms = transfer_ms + SLEEPHQ_API_OPERATION_TIMEOUT_MS;
    if (timeout_ms < SLEEPHQ_UPLOAD_MIN_TIMEOUT_MS) {
        timeout_ms = SLEEPHQ_UPLOAD_MIN_TIMEOUT_MS;
    }
    if (timeout_ms > SLEEPHQ_UPLOAD_MAX_TIMEOUT_MS) {
        timeout_ms = SLEEPHQ_UPLOAD_MAX_TIMEOUT_MS;
    }
    return static_cast<uint32_t>(timeout_ms);
}

bool upload_location(bool oximetry, const char *path, const char *alias,
                     char (&directory)[AC_STORAGE_PATH_MAX], char (&name)[AC_STORAGE_NAME_MAX]) {
    if (!oximetry) {
        return storage_export_build_relative_file_path(path, directory, sizeof(directory),
                                                       name, sizeof(name));
    }

    strcpy(directory, "./");
    copy_cstr(name, sizeof(name), *alias ? alias : storage_basename_from_path(path));
    return true;
}

bool parse_http_error_code(const char *error, int &code) {
    code = 0;
    if (!error || strncmp(error, "http_", 5) != 0) return false;
    char *end = nullptr;
    const long value = strtol(error + 5, &end, 10);
    if (!end || *end != '\0' || value <= 0 || value > 999) {
        return false;
    }
    code = static_cast<int>(value);
    return true;
}

bool sleep_hq_error_retryable(const char *error) {
    if (!error || !*error) return true;
    int http_code = 0;
    if (parse_http_error_code(error, http_code)) {
        if (http_code == 408 || http_code == 429 || http_code >= 500) {
            return true;
        }
        return http_code == 404;
    }

    static const char *const PERMANENT[] = {
        "bad_attach_request",
        "bad_child_path",
        "bad_upload_request",
        "import_failed",
        "import_id_missing",
        "multipart_size_failed",
        "not_configured",
        "request_header_too_long",
        "sleep_path_failed",
        "state_path_failed",
        "team_id_missing",
        "token_json_parse",
        "token_missing",
    };
    for (const char *item : PERMANENT) {
        if (strcmp(error, item) == 0) return false;
    }
    return true;
}

bool sleep_hq_error_preserves_retry_attempt(const char *error) {
    int http_code = 0;
    return parse_http_error_code(error, http_code) && http_code == 502;
}

bool datalog_day_to_iso_date(const char *day, char *out, size_t out_size) {
    if (!day || !out || out_size < 11) return false;
    for (size_t i = 0; i < 8; ++i) {
        if (day[i] < '0' || day[i] > '9') return false;
    }
    if (day[8] != '\0') return false;
    out[0] = day[0];
    out[1] = day[1];
    out[2] = day[2];
    out[3] = day[3];
    out[4] = '-';
    out[5] = day[4];
    out[6] = day[5];
    out[7] = '-';
    out[8] = day[6];
    out[9] = day[7];
    out[10] = '\0';
    return true;
}

const char *json_serial_or_empty(JsonDocument &doc) {
    const char *serial =
        doc["FlowGenerator"]["IdentificationProfiles"]["Product"]
           ["SerialNumber"] |
        "";
    if (serial[0]) return serial;
    return doc["IdentificationProfiles"]["Product"]["SerialNumber"] | "";
}

}  // namespace

const char *sleephq_sync_state_name(SleepHqSyncState state) {
    switch (state) {
        case SleepHqSyncState::Disabled: return "disabled";
        case SleepHqSyncState::Idle: return "idle";
        case SleepHqSyncState::Pending: return "pending";
        case SleepHqSyncState::Working: return "working";
        case SleepHqSyncState::Error: return "error";
    }
    return "unknown";
}

void SleepHqSyncEngine::BlockingResult::reset() {
    operation_generation = 0;
    ok = false;
    performed = false;
    has_more = false;
    retryable = false;
    remote_date_exists = false;
    count = 0;
    team_id = 0;
    machine_id = 0;
    import = SleepHqImportInfo();
    upload = SleepHqUploadResult();
    remote_files.clear();
    masks.reset();
    content_hash[0] = '\0';
    serial[0] = '\0';
    error[0] = '\0';
}

bool SleepHqSyncEngine::lock(uint32_t timeout_ms) const {
    return lock_ && xSemaphoreTake(lock_, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
}

void SleepHqSyncEngine::unlock() const {
    if (lock_) xSemaphoreGive(lock_);
}

void SleepHqSyncEngine::publish_runtime_locked() {
    runtime_oximetry_generation_.store(config_.oximetry_source[0] ? oximetry_generation_ : 0);
    runtime_prefer_oximetry_bin_.store(config_.prefer_oximetry_bin);
    const uint32_t generation = status_.config_generation;
    runtime_state_.store(static_cast<uint8_t>(status_.state));
    runtime_pending_.store(status_.pending);
    runtime_configured_.store(status_.configured);
    runtime_config_generation_.store(generation);
    runtime_team_id_.store(status_.team_id);
    runtime_completed_check_generation_.store(
        status_.team_id != 0 && status_.last_check_epoch != 0
            ? generation
            : 0);
}

bool SleepHqSyncEngine::snapshot_configured(const SleepHqExportConfig &config) {
    return config.client_id[0] && config.client_secret[0];
}

SleepHqConfig SleepHqSyncEngine::client_config_from_snapshot(
    const SleepHqExportConfig &config) {
    SleepHqConfig out;
    copy_cstr(out.client_id, sizeof(out.client_id), config.client_id);
    copy_cstr(out.client_secret, sizeof(out.client_secret),
              config.client_secret);
    copy_cstr(out.team_id, sizeof(out.team_id), config.team_id);
    copy_cstr(out.device_id, sizeof(out.device_id), config.device_id);
    return out;
}

const char *SleepHqSyncEngine::work_phase_name(WorkPhase phase) {
    switch (phase) {
        case WorkPhase::Idle: return "idle";
        case WorkPhase::Connect: return "connect";
        case WorkPhase::LoadInventory: return "load_inventory";
        case WorkPhase::LoadDatalogDay: return "load_datalog_day";
        case WorkPhase::ReadIdentification: return "read_identification";
        case WorkPhase::FindRemoteMachine: return "find_remote_machine";
        case WorkPhase::LoadInflight: return "load_inflight";
        case WorkPhase::NextFile: return "next_file";
        case WorkPhase::FingerprintDay: return "fingerprint_day";
        case WorkPhase::WriteRejection: return "write_rejection";
        case WorkPhase::VerifyDayFiles: return "verify_day_files";
        case WorkPhase::ResolveDatalogDay: return "resolve_datalog_day";
        case WorkPhase::ReadRebuildMarker: return "read_rebuild_marker";
        case WorkPhase::CreateImport: return "create_import";
        case WorkPhase::OpenLocal: return "open_local";
        case WorkPhase::HashLocalFile: return "hash_local_file";
        case WorkPhase::ResolveRemoteFile: return "resolve_remote_file";
        case WorkPhase::FetchRemoteFiles: return "fetch_remote_files";
        case WorkPhase::FetchImportFiles: return "fetch_import_files";
        case WorkPhase::UploadFile: return "upload_file";
        case WorkPhase::ProcessImport: return "process_import";
        case WorkPhase::WaitImport: return "wait_import";
        case WorkPhase::FetchImport: return "fetch_import";
        case WorkPhase::WriteInflight: return "write_inflight";
        case WorkPhase::ValidateStaged: return "validate_staged";
        case WorkPhase::FlushState: return "flush_state";
        case WorkPhase::WriteRebuildMarker: return "write_rebuild_marker";
        case WorkPhase::WriteDoneMarker: return "write_done_marker";
        case WorkPhase::RemoveInflight: return "remove_inflight";
        case WorkPhase::Finish: return "finish";
    }
    return "unknown";
}

const char *SleepHqSyncEngine::inflight_phase_name(InflightPhase phase) {
    switch (phase) {
        case InflightPhase::Uploading: return "uploading";
        case InflightPhase::Processing: return "processing";
        case InflightPhase::None: break;
    }
    return "none";
}

bool SleepHqSyncEngine::parse_inflight_phase(const char *text,
                                          InflightPhase &out) {
    if (!text) return false;
    if (strcmp(text, "uploading") == 0) {
        out = InflightPhase::Uploading;
        return true;
    }
    if (strcmp(text, "processing") == 0) {
        out = InflightPhase::Processing;
        return true;
    }
    if (strcmp(text, "none") == 0) {
        out = InflightPhase::None;
        return true;
    }
    return false;
}

void SleepHqSyncEngine::begin(const SleepHqExportConfig &config,
                           StorageScanPort &scan_port,
                           StorageReadPort &read_port,
                           StorageStreamPort &stream_port,
                           StorageAtomicWritePort &write_port,
                           StoragePathPort &path_port) {
    if (!lock_) lock_ = xSemaphoreCreateMutex();
    inventory_session_.begin(scan_port, read_port);
    state_io_.begin(read_port, write_port, path_port);
    stream_port_ = &stream_port;
    configure(config);
}

bool SleepHqSyncEngine::config_matches_locked(
    const SleepHqExportConfig &config) const {
    const SleepHqExportConfig &active =
        pending_config_valid_ ? pending_config_ : config_;
    return strcmp(active.client_id, config.client_id) == 0 &&
           strcmp(active.client_secret, config.client_secret) == 0 &&
           strcmp(active.team_id, config.team_id) == 0 &&
           strcmp(active.device_id, config.device_id) == 0 &&
           strcmp(active.mask_id, config.mask_id) == 0;
}

void SleepHqSyncEngine::apply_config_locked(const SleepHqExportConfig &config) {
    if (strcmp(config_.client_id, config.client_id) != 0 ||
        strcmp(config_.client_secret, config.client_secret) != 0 ||
        strcmp(config_.team_id, config.team_id) != 0) {
        status_.masks.reset();
    }

    config_ = config;
    ++oximetry_generation_;
    oximetry_deadline_.store(0);
    rejected_days_.clear();
    status_.config_generation++;
    status_.configured = snapshot_configured(config_);
    status_.team_id = 0;
    status_.pending = false;
    status_.pending_reason[0] = 0;
    status_.last_error[0] = 0;
    state_dir_[0] = 0;
    inventory_session_.reset();
    day_load_resume_phase_ = WorkPhase::NextFile;
    state_io_.reset();
    rebuild_marker_file_.reset();
    state_batch_.clear();
    reset_inflight_reader_locked();
    retry_due_ms_ = 0;
    retry_attempt_ = 0;
    status_.state = status_.configured ? SleepHqSyncState::Idle
                                       : SleepHqSyncState::Disabled;
    phase_ = WorkPhase::Idle;
    publish_runtime_locked();
}

void SleepHqSyncEngine::apply_pending_config_locked() {
    if (!pending_config_valid_) return;

    const SleepHqExportConfig pending = pending_config_;
    pending_config_valid_ = false;
    pending_config_ = SleepHqExportConfig();

    if (status_.state == SleepHqSyncState::Working) {
        fail_locked("preempted");
    }
    apply_config_locked(pending);
}

void SleepHqSyncEngine::configure(const SleepHqExportConfig &config) {
    if (!lock(50)) return;

    const bool core_unchanged = config_matches_locked(config);
    const auto &previous = pending_config_valid_ ? pending_config_ : config_;
    const bool oximetry_changed = strcmp(previous.oximetry_source, config.oximetry_source) != 0 ||
                                  previous.prefer_oximetry_bin != config.prefer_oximetry_bin;

    if (core_unchanged && oximetry_changed && !pending_config_valid_ &&
        current_run_kind_ != RunKind::Oximetry &&
        !(pending_run_kind_ == RunKind::Oximetry && (status_.pending || retry_due_ms_))) {
        // Supplemental preferences must not restart a running CPAP import.
        copy_cstr(config_.oximetry_source, sizeof(config_.oximetry_source), config.oximetry_source);
        config_.prefer_oximetry_bin = config.prefer_oximetry_bin;
        ++oximetry_generation_;
        oximetry_deadline_.store(0);
        publish_runtime_locked();
    } else if (!core_unchanged || oximetry_changed) {
        if (status_.state == SleepHqSyncState::Working) {
            pending_config_ = config;
            pending_config_valid_ = true;
            request_operation_abort();
        } else {
            apply_config_locked(config);
        }
    }
    unlock();
}

void SleepHqSyncEngine::set_network_available(bool available) {
    const bool was_available = network_available_.exchange(available);
    if (was_available && !available) request_operation_abort();
    if (!lock(0)) return;
    status_.network_available = available;
    publish_runtime_locked();
    unlock();
}

void SleepHqSyncEngine::set_runtime_blocked(bool blocked) {
    const bool was_blocked = runtime_blocked_.exchange(blocked);
    if (!was_blocked && blocked) request_operation_abort();
}

bool SleepHqSyncEngine::request_locked(RunKind kind,
                                    const char *reason,
                                    const char *datalog_day) {
    if (!status_.configured) {
        status_.state = SleepHqSyncState::Disabled;
        return false;
    }
    if (datalog_day && !storage_export_is_datalog_day_name(datalog_day)) {
        return false;
    }
    if (status_.state == SleepHqSyncState::Working) return false;

    if (retry_due_ms_ && pending_run_kind_ == RunKind::Oximetry &&
        kind != RunKind::Oximetry) {
        // The incoming run replaces the retry. Recheck unsent CSVs after it.
        ++oximetry_generation_;
    }

    session_days_.reset();
    pending_run_kind_ = kind;
    pending_datalog_day_[0] = '\0';
    if (datalog_day) {
        copy_cstr(pending_datalog_day_, sizeof(pending_datalog_day_),
                  datalog_day);
    }
    status_.pending = true;
    status_.state = SleepHqSyncState::Pending;
    copy_cstr(status_.pending_reason, sizeof(status_.pending_reason),
              reason && *reason ? reason : "manual");
    status_.last_error[0] = 0;
    status_.updated_ms = nonzero_millis(millis());
    retry_due_ms_ = 0;
    retry_attempt_ = 0;
    return true;
}

bool SleepHqSyncEngine::request_check(const char *reason) {
    if (!lock(0)) return false;
    const bool queued = request_locked(RunKind::Check, reason);
    publish_runtime_locked();
    unlock();
    return queued;
}

bool SleepHqSyncEngine::request_oximetry(const char *day) {
    if (!lock(0)) return false;
    const bool accepted = config_.oximetry_source[0] &&
        request_locked(RunKind::Oximetry, "oximetry", day);
    publish_runtime_locked();
    unlock();
    return accepted;
}

bool SleepHqSyncEngine::request_sync(const char *reason) {
    if (!lock(0)) return false;
    const bool queued = request_locked(RunKind::Sync, reason);
    publish_runtime_locked();
    unlock();
    if (queued) {
        Log::logf(CAT_EXPORT, LOG_INFO, "[SLEEPHQ] sync queued reason=%s\n",
                  reason && *reason ? reason : "manual");
    }
    return queued;
}

bool SleepHqSyncEngine::request_sync_day(const char *day, const char *reason) {
    if (!day || !storage_export_is_datalog_day_name(day)) return false;
    if (!lock(0)) return false;
    const bool queued = request_locked(RunKind::Sync, reason, day);
    publish_runtime_locked();
    unlock();
    if (queued) {
        Log::logf(CAT_EXPORT, LOG_INFO,
                  "[SLEEPHQ] sync queued reason=%s day=%s\n",
                  reason && *reason ? reason : "manual_day",
                  day);
    }
    return queued;
}

bool SleepHqSyncEngine::request_post_therapy_sync(std::shared_ptr<const StorageScanChildren> days) {
    if (!lock(0)) return false;
    const bool queued = request_locked(RunKind::PostTherapySync,
                                       "post_therapy");
    if (queued) session_days_ = days;
    publish_runtime_locked();
    unlock();
    if (queued) {
        Log::logf(CAT_EXPORT, LOG_INFO,
                  "[SLEEPHQ] sync queued reason=post_therapy session_days=%u\n",
                  static_cast<unsigned>(days ? days->size() : 0));
    }
    return queued;
}

void SleepHqSyncEngine::cancel_post_therapy_sync() {
    cancel_post_therapy_requested_.store(true);
}

bool SleepHqSyncEngine::build_endpoint_state_dir_locked(uint32_t team_id,
                                                     char *out,
                                                     size_t out_size) const {
    if (!out || out_size == 0 || !team_id || !config_.client_id[0]) {
        return false;
    }
    uint32_t crc = crc32_ieee_initial_state();
    char team_text[16];
    snprintf(team_text, sizeof(team_text), "%lu",
             static_cast<unsigned long>(team_id));
    storage_export_hash_update_cstr(crc, team_text);
    storage_export_hash_update_cstr(crc, "\n");
    storage_export_hash_update_cstr(crc, config_.client_id);
    const uint32_t hash = crc32_ieee_finish_state(crc);
    const int written = snprintf(out, out_size,
                                 "/aircannect/sync/sleephq/%08lx",
                                 static_cast<unsigned long>(hash));
    return written > 0 && static_cast<size_t>(written) < out_size;
}

bool SleepHqSyncEngine::begin_run_locked(uint32_t now_ms) {
    if (!status_.configured) {
        status_.state = SleepHqSyncState::Disabled;
        status_.pending = false;
        publish_runtime_locked();
        return false;
    }
    if (!network_available_.load()) {
        status_.network_available = false;
        return false;
    }
    if (runtime_blocked_.load()) return false;

    const RunKind kind = pending_run_kind_;
    std::optional<ReportOximetryExportDay> originals;
    if (kind == RunKind::Oximetry) {
        try {
            if (oximetry_day_) originals = oximetry_day_(config_.oximetry_source, pending_datalog_day_, {});
            if (!originals) return false;
        } catch (const std::bad_alloc &) {
            current_run_kind_ = kind;
            fail_locked("oximetry_plan_alloc_failed");
            return false;
        }
    }
    const auto checked_team = status_.team_id;
    char reason[AC_SLEEPHQ_SYNC_REASON_MAX] = {};
    char datalog_day[9] = {};
    copy_cstr(reason, sizeof(reason),
              status_.pending_reason[0] ? status_.pending_reason : "manual");
    copy_cstr(datalog_day, sizeof(datalog_day), pending_datalog_day_);

    reset_run_locked(false);
    current_run_kind_ = kind;
    if (kind == RunKind::Sync || kind == RunKind::PostTherapySync) rejected_days_.clear();

    copy_cstr(current_datalog_day_filter_,
              sizeof(current_datalog_day_filter_),
              datalog_day);
    retry_due_ms_ = 0;
    status_.state = SleepHqSyncState::Working;
    status_.pending = false;
    copy_cstr(status_.pending_reason, sizeof(status_.pending_reason), reason);
    status_.started_ms = now_ms;
    status_.updated_ms = now_ms;
    status_.last_error[0] = 0;
    status_.current_path[0] = 0;
    status_.files_seen = 0;
    status_.files_uploaded = 0;
    status_.files_skipped = 0;
    status_.files_failed = 0;
    status_.bytes_uploaded = 0;
    status_.import_id = 0;
    status_.import_status[0] = 0;
    abort_requested_.store(false);
    phase_ = WorkPhase::Connect;
    if (kind == RunKind::Oximetry) {
        if (!datalog_day[0]) oximetry_deadline_.store(0);
        try {
            oximetry_plan_.begin(std::move(*originals), config_.prefer_oximetry_bin);
        } catch (const std::bad_alloc &) {
            fail_locked("oximetry_plan_alloc_failed");
            return false;
        }
        status_.team_id = checked_team;
        if (!checked_team || !client_.configure(client_config_from_snapshot(config_))) {
            fail_locked("account_not_ready");
            return false;
        }
        // Reconcile SD receipts before any HTTP request. Recovery retains
        // its own network phases for an unfinished import.
        next_oximetry_source_locked();
    }
    publish_runtime_locked();
    Log::logf(CAT_EXPORT, kind == RunKind::Oximetry ? LOG_DEBUG : LOG_INFO, "[SLEEPHQ] started reason=%s mode=%s\n",
              status_.pending_reason[0] ? status_.pending_reason : "manual",
              current_run_kind_ == RunKind::Check
                  ? "check"
                  : current_run_kind_ == RunKind::PostTherapySync
                        ? "post_therapy_sync"
                        : current_run_kind_ == RunKind::Oximetry ? "oximetry" : "sync");
    return true;
}

ExportStep SleepHqSyncEngine::step_load_inventory_locked() {
    const StorageScanChildren empty;
    const auto &days = session_days_ ? *session_days_ : empty;
    const bool session = current_run_kind_ == RunKind::PostTherapySync;

    char error[AC_SLEEPHQ_ERROR_MAX] = {};
    const StorageExportInventoryLoadResult result =
        inventory_session_.poll_catalog(state_dir_, error, sizeof(error), oximetry_source_, false,
            oximetry_source_ ? oximetry_plan_.inventory_day() : current_datalog_day_filter_,
            session ? &days : nullptr);
    if (result == StorageExportInventoryLoadResult::Waiting) {
        return ExportStep::Waiting;
    }
    if (result == StorageExportInventoryLoadResult::Error) {
        fail_locked(error[0] ? error : "export_inventory_failed");
        return ExportStep::Idle;
    }
    if (refreshing_inventory_) {
        refreshing_inventory_ = false;
        if (replan_after_import_ || followup_active_) {
            if (!begin_export_planner_locked(error, sizeof(error))) {
                fail_locked(error[0] ? error : "planner_failed");
                return ExportStep::Idle;
            }
            if (!followup_active_) replan_after_import_ = false;
        }
        phase_ = WorkPhase::NextFile;
        return ExportStep::Working;
    }
    if (oximetry_source_) return begin_export_work_locked();
    reset_remote_reconcile_locked();

    phase_ = WorkPhase::ReadIdentification;
    return ExportStep::Working;
}

bool SleepHqSyncEngine::queue_datalog_day_load_locked(
    const char *day,
    WorkPhase resume_phase) {
    if (!storage_export_is_datalog_day_name(day) ||
        resume_phase == WorkPhase::LoadDatalogDay) {
        return false;
    }

    char error[AC_SLEEPHQ_ERROR_MAX] = {};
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

ExportStep SleepHqSyncEngine::step_load_datalog_day_locked() {
    char error[AC_SLEEPHQ_ERROR_MAX] = {};
    const StorageExportInventoryLoadResult result =
        inventory_session_.poll_datalog_day(
            state_dir_, oximetry_source_, export_planner_, error, sizeof(error));
    if (result == StorageExportInventoryLoadResult::Waiting) {
        return ExportStep::Waiting;
    }
    if (result == StorageExportInventoryLoadResult::Error) {
        fail_locked(error[0] ? error : "export_day_inventory_failed");
        return ExportStep::Idle;
    }

    phase_ = day_load_resume_phase_;
    day_load_resume_phase_ = WorkPhase::NextFile;
    return ExportStep::Working;
}

void SleepHqSyncEngine::clear_current_file_locked() {
    current_file_.reset();
    status_.current_path[0] = 0;
}

void SleepHqSyncEngine::clear_staged_locked() {
    if (staged_) {
        for (size_t i = 0; i < staged_capacity_; ++i) {
            staged_[i].~StagedFile();
        }
        Memory::free(staged_);
    }
    staged_ = nullptr;
    staged_count_ = 0;
    staged_capacity_ = 0;
}

void SleepHqSyncEngine::clear_remote_files_locked() {
    remote_files_.clear();
    remote_file_prefix_[0] = '\0';
    remote_file_next_page_ = 1;
    remote_file_cache_complete_ = false;
    remote_file_lookup_failed_ = false;
}

void SleepHqSyncEngine::reset_remote_reconcile_locked() {
    remote_machine_id_ = 0;
    remote_machine_next_page_ = 1;
    remote_machine_pages_loaded_ = 0;
    remote_reconcile_enabled_ = false;
    remote_reconcile_all_missing_ = false;
    remote_serial_[0] = '\0';
}

bool SleepHqSyncEngine::build_datalog_rebuild_marker_path_locked(
    const char *day,
    char *out,
    size_t out_size) const {
    if (!state_dir_[0] || !day || strlen(day) != 8 ||
        !storage_export_all_digits(day, 8) || !out || out_size == 0) {
        return false;
    }
    const int written = snprintf(out, out_size, "%s/%s.rebuild",
                                 state_dir_, day);
    return written > 0 && static_cast<size_t>(written) < out_size;
}

bool SleepHqSyncEngine::begin_day_file_verification_locked(char *error, size_t error_size) {
    clear_remote_files_locked();
    snprintf(remote_file_prefix_, sizeof(remote_file_prefix_), "./DATALOG/%s/", pending_remote_day_);
    probed_hashes_.clear();
    probed_inventory_.reset();

    if (queue_datalog_day_load_locked(pending_remote_day_, WorkPhase::FetchRemoteFiles)) return true;

    copy_cstr(error, error_size, "probe_inventory_missing");
    return false;
}

bool SleepHqSyncEngine::begin_remote_missing_datalog_day_locked(
    char *error,
    size_t error_size) {
    if (!pending_remote_day_[0]) {
        copy_cstr(error, error_size, "bad_datalog_day");
        return false;
    }
    if (!pending_remote_day_local_complete_) {
        return resolve_remote_missing_datalog_day_locked(false, 0,
                                                         error, error_size);
    }

    pending_state_path_[0] = '\0';
    pending_state_bytes_.reset();
    state_io_.reset();
    rebuild_marker_file_.reset();
    phase_ = WorkPhase::ReadRebuildMarker;
    return true;
}

bool SleepHqSyncEngine::resolve_remote_missing_datalog_day_locked(
    bool marker_recent,
    uint64_t marker_epoch,
    char *error,
    size_t error_size) {
    if (!pending_remote_day_[0]) {
        copy_cstr(error, error_size, "bad_datalog_day");
        return false;
    }

    const bool force_export = !marker_recent;
    if (marker_recent) {
        Log::logf(CAT_EXPORT, LOG_DEBUG,
                  "[SLEEPHQ] remote machine-date still missing day=%s serial=%s; "
                  "rebuild suppressed marker_epoch=%llu\n",
                  pending_remote_day_,
                  remote_serial_,
                  static_cast<unsigned long long>(marker_epoch));
    } else {
        if (pending_remote_day_local_complete_) {
            copy_cstr(pending_rebuild_day_, sizeof(pending_rebuild_day_),
                      pending_remote_day_);
        }
        if (marker_epoch && remote_machine_id_ && !status_.import_id) {
            // A completed import of empty sessions may never produce a machine date.
            return begin_day_file_verification_locked(error, error_size);
        }

        Log::logf(CAT_EXPORT, LOG_INFO,
                  "[SLEEPHQ] remote machine-date missing day=%s serial=%s; "
                  "rebuilding day\n",
                  pending_remote_day_,
                  remote_serial_);
    }

    if (!export_planner_.resolve_datalog_day_decision(
            force_export, error, error_size)) {
        return false;
    }

    pending_remote_day_[0] = '\0';
    pending_remote_day_local_complete_ = false;
    phase_ = WorkPhase::NextFile;
    return true;
}

ExportStep SleepHqSyncEngine::step_read_rebuild_marker_locked() {
    const StorageFileClientResult io_result = rebuild_marker_file_.ready()
        ? StorageFileClientResult::Ready
        : state_io_.poll();
    if (io_result == StorageFileClientResult::Waiting) {
        return ExportStep::Waiting;
    }

    bool marker_recent = false;
    uint64_t marker_epoch = 0;
    if (io_result == StorageFileClientResult::Error) {
        Log::logf(CAT_EXPORT, LOG_WARN,
                  "[SLEEPHQ] remote rebuild marker read failed day=%s error=%s\n",
                  pending_remote_day_,
                  state_io_.error()[0] ? state_io_.error()
                                       : "storage_read_failed");
        state_io_.reset();
    } else if (io_result == StorageFileClientResult::Ready) {
        if (!rebuild_marker_file_.ready()) {
            rebuild_marker_file_ = state_io_.take_file();
        }
        if (rebuild_marker_file_.exists() &&
            rebuild_marker_file_.size() != 0 &&
            rebuild_marker_file_.size() <=
                SLEEPHQ_REBUILD_MARKER_MAX_BYTES) {
            char raw[SLEEPHQ_REBUILD_MARKER_MAX_BYTES + 1] = {};
            const PreparedByteRead read = rebuild_marker_file_.read(
                0, reinterpret_cast<uint8_t *>(raw),
                rebuild_marker_file_.size());
            if (read.state == PreparedByteReadState::Retry) {
                return ExportStep::Waiting;
            }
            if (read.state == PreparedByteReadState::Data &&
                read.bytes == rebuild_marker_file_.size()) {
                raw[read.bytes] = '\0';
                char *newline = strpbrk(raw, "\r\n");
                if (newline) *newline = '\0';
                if (parse_uint64_decimal(raw, marker_epoch)) {
                    const uint64_t now_epoch =
                        storage_export_current_epoch_seconds_or_zero();
                    marker_recent = now_epoch != 0 &&
                        (marker_epoch > now_epoch ||
                         now_epoch - marker_epoch <
                             SLEEPHQ_DATALOG_REBUILD_COOLDOWN_SECONDS);
                }
            }
        }
        rebuild_marker_file_.reset();
    } else {
        if (!build_datalog_rebuild_marker_path_locked(
                pending_remote_day_, pending_state_path_,
                sizeof(pending_state_path_))) {
            fail_locked("rebuild_marker_path_failed");
            return ExportStep::Idle;
        }

        const OperationAdmission admission = state_io_.request_read(
            pending_state_path_, SLEEPHQ_REBUILD_MARKER_MAX_BYTES,
            next_storage_generation_locked());
        if (admission == OperationAdmission::Busy) return ExportStep::Waiting;
        if (admission != OperationAdmission::Accepted) {
            fail_locked("rebuild_marker_read_rejected");
            return ExportStep::Idle;
        }
        return ExportStep::Waiting;
    }

    pending_state_path_[0] = '\0';
    char error[AC_SLEEPHQ_ERROR_MAX] = {};
    if (!resolve_remote_missing_datalog_day_locked(
            marker_recent, marker_epoch, error, sizeof(error))) {
        fail_locked(error[0] ? error : "planner_decision_failed");
        return ExportStep::Idle;
    }
    return ExportStep::Working;
}

bool SleepHqSyncEngine::release_media() {
    if (!lock(0)) return false;
    session_days_.reset();

    reset_run_locked(false);
    retry_due_ms_ = 0;
    status_.pending = false;
    status_.state = status_.configured ? SleepHqSyncState::Idle
                                   : SleepHqSyncState::Disabled;
    publish_runtime_locked();
    unlock();
    return true;
}

void SleepHqSyncEngine::reset_run_locked(bool keep_status) {
    oximetry_plan_.begin({});
    oximetry_source_ = nullptr;
    ring_header_check_ = nullptr;
    client_.disconnect();
    inventory_session_.reset();
    export_planner_.reset();
    clear_current_file_locked();
    clear_staged_locked();
    clear_remote_files_locked();
    probed_inventory_.reset();
    decltype(probed_hashes_)().swap(probed_hashes_);
    reset_remote_reconcile_locked();
    state_batch_.clear();
    state_io_.reset();
    rebuild_marker_file_.reset();
    reset_inflight_reader_locked();
    phase_ = WorkPhase::Idle;
    import_batch_active_ = false;
    resuming_import_ = false;
    resumed_import_accepts_files_ = false;
    resumed_import_complete_ = false;
    import_file_next_page_ = 1;
    validating_staged_hash_ = false;
    followup_active_ = false;
    refreshing_inventory_ = false;
    replan_after_import_ = false;
    deferred_file_index_ = 0;
    decltype(deferred_files_)().swap(deferred_files_);
    import_process_started_ms_ = 0;
    import_poll_due_ms_ = 0;
    staged_validation_index_ = 0;
    inflight_phase_ = InflightPhase::None;
    pending_inflight_phase_ = InflightPhase::None;
    inflight_remove_action_ = InflightRemoveAction::None;
    storage_next_phase_ = WorkPhase::Idle;
    storage_failure_[0] = '\0';
    pending_rebuild_day_[0] = '\0';
    submission_key_[0] = submission_day_[0] = 0;
    first_submission_file_ = {};
    SleepHqImportInfo::Text().swap(rejection_reason_);
    discarded_done_ = check_rejected_receipt_ = false;
    pending_done_day_[0] = 0;
    pending_remote_day_[0] = '\0';
    pending_remote_day_local_complete_ = false;
    pending_datalog_day_[0] = '\0';
    current_datalog_day_filter_[0] = '\0';
    state_dir_[0] = 0;
    pending_state_path_[0] = '\0';
    pending_state_bytes_.reset();
    current_run_kind_ = RunKind::Check;
    abort_requested_.store(false);
    if (!keep_status) {
        const bool configured = status_.configured;
        const bool network_available = status_.network_available;
        const uint32_t generation = status_.config_generation;
        const uint32_t team_id = status_.team_id;
        const uint64_t last_check = status_.last_check_epoch;
        const uint64_t last_sync = status_.last_sync_epoch;
        const uint32_t last_sync_seen = status_.last_sync_files_seen;
        const uint32_t last_sync_uploaded = status_.last_sync_files_uploaded;
        const uint32_t last_sync_failed = status_.last_sync_files_failed;
        const uint64_t last_sync_bytes = status_.last_sync_bytes_uploaded;
        const uint64_t last_failure = status_.last_failure_epoch;
        auto masks = std::move(status_.masks);
        status_ = SleepHqSyncStatus();
        status_.masks = std::move(masks);
        status_.configured = configured;
        status_.network_available = network_available;
        status_.config_generation = generation;
        status_.team_id = last_check != 0 ? team_id : 0;
        status_.last_check_epoch = last_check;
        status_.last_sync_epoch = last_sync;
        status_.last_sync_files_seen = last_sync_seen;
        status_.last_sync_files_uploaded = last_sync_uploaded;
        status_.last_sync_files_failed = last_sync_failed;
        status_.last_sync_bytes_uploaded = last_sync_bytes;
        status_.last_failure_epoch = last_failure;
    }
}

void SleepHqSyncEngine::finish_check_locked(uint32_t team_id) {
    status_.team_id = team_id;
    status_.last_check_epoch = storage_export_current_epoch_seconds_or_zero();
    retry_due_ms_ = 0;
    retry_attempt_ = 0;
    status_.state = status_.configured ? SleepHqSyncState::Idle
                                       : SleepHqSyncState::Disabled;
    status_.pending_reason[0] = 0;
    status_.updated_ms = nonzero_millis(millis());
    Log::logf(CAT_EXPORT, LOG_INFO, "[SLEEPHQ] check ok team_id=%lu\n",
              static_cast<unsigned long>(team_id));
    reset_run_locked(true);
    publish_runtime_locked();
}

void SleepHqSyncEngine::finish_sync_locked() {
    session_days_.reset();
    status_.last_sync_epoch = storage_export_current_epoch_seconds_or_zero();
    status_.last_sync_files_seen = status_.files_seen;
    status_.last_sync_files_uploaded = status_.files_uploaded;
    status_.last_sync_files_failed = status_.files_failed;
    status_.last_sync_bytes_uploaded = status_.bytes_uploaded;
    if (status_.last_sync_epoch != 0 &&
        status_.last_sync_epoch > status_.last_check_epoch) {
        status_.last_check_epoch = status_.last_sync_epoch;
    }
    retry_due_ms_ = 0;
    retry_attempt_ = 0;
    status_.state = status_.configured ? SleepHqSyncState::Idle
                                       : SleepHqSyncState::Disabled;
    status_.pending_reason[0] = 0;
    status_.updated_ms = nonzero_millis(millis());
    const bool no_supplement = current_run_kind_ == RunKind::Oximetry && !status_.files_seen;
    Log::logf(CAT_EXPORT, no_supplement ? LOG_DEBUG : LOG_INFO,
              "[SLEEPHQ] done seen=%u uploaded=%u skipped=%u failed=%u bytes=%llu\n",
              static_cast<unsigned>(status_.files_seen),
              static_cast<unsigned>(status_.files_uploaded),
              static_cast<unsigned>(status_.files_skipped),
              static_cast<unsigned>(status_.files_failed),
              static_cast<unsigned long long>(status_.bytes_uploaded));
    reset_run_locked(true);
    publish_runtime_locked();
}

void SleepHqSyncEngine::fail_locked(const char *error) {
    if (error && strcmp(error, "preempted") == 0) {
        const RunKind kind = current_run_kind_;
        const WorkPhase interrupted_phase = phase_;
        const uint32_t now_ms = nonzero_millis(millis());
        const uint32_t elapsed_ms = status_.started_ms == 0
            ? 0
            : static_cast<uint32_t>(now_ms - status_.started_ms);
        char reason[AC_SLEEPHQ_SYNC_REASON_MAX] = {};
        char datalog_day[9] = {};
        char current_path[AC_STORAGE_PATH_MAX] = {};
        copy_cstr(reason, sizeof(reason),
                  status_.pending_reason[0]
                      ? status_.pending_reason
                      : "preempted");
        copy_cstr(datalog_day, sizeof(datalog_day),
                  current_datalog_day_filter_);
        copy_cstr(current_path, sizeof(current_path),
                  current_file_.state().path[0]
                      ? current_file_.state().path
                      : "--");
        reset_run_locked(true);
        pending_run_kind_ = kind;
        copy_cstr(pending_datalog_day_, sizeof(pending_datalog_day_),
                  datalog_day);
        status_.state = SleepHqSyncState::Pending;
        status_.pending = true;
        copy_cstr(status_.pending_reason,
                  sizeof(status_.pending_reason),
                  reason);
        status_.last_error[0] = '\0';
        status_.updated_ms = nonzero_millis(millis());
        retry_due_ms_ = 0;
        retry_attempt_ = 0;
        Log::logf(CAT_EXPORT, LOG_INFO,
                  "[SLEEPHQ] preempted phase=%s elapsed_ms=%lu current=%s "
                  "queued_reason=%s\n",
                  work_phase_name(interrupted_phase),
                  static_cast<unsigned long>(elapsed_ms),
                  current_path,
                  status_.pending_reason);
        publish_runtime_locked();
        return;
    }

    copy_cstr(status_.last_error, sizeof(status_.last_error),
              error && *error ? error : "failed");
    const bool waiting_for_heap =
        strcmp(status_.last_error, "tls_heap_guard") == 0;
    if (!waiting_for_heap) {
        status_.last_failure_epoch =
            storage_export_current_epoch_seconds_or_zero();
        status_.files_failed++;
    }

    status_.state = SleepHqSyncState::Error;
    status_.pending = false;
    status_.updated_ms = nonzero_millis(millis());
    char retry_datalog_day[9] = {};
    copy_cstr(retry_datalog_day, sizeof(retry_datalog_day),
              current_datalog_day_filter_);
    const bool retryable =
        status_.configured && sleep_hq_error_retryable(status_.last_error);
    if (retryable && waiting_for_heap) {
        retry_due_ms_ = status_.updated_ms + SLEEPHQ_HEAP_RETRY_MS;
    } else if (retryable) {
        const bool preserve_attempt =
            sleep_hq_error_preserves_retry_attempt(status_.last_error);
        const size_t backoff_count =
            sizeof(SLEEPHQ_RETRY_BACKOFF_MS) /
            sizeof(SLEEPHQ_RETRY_BACKOFF_MS[0]);
        const size_t index = preserve_attempt
            ? 0
            : (retry_attempt_ < backoff_count ? retry_attempt_
                                              : backoff_count - 1);
        retry_due_ms_ = status_.updated_ms + SLEEPHQ_RETRY_BACKOFF_MS[index];
        if (!preserve_attempt && retry_attempt_ < 255) retry_attempt_++;
    } else {
        retry_due_ms_ = 0;
        retry_attempt_ = 0;
    }
    const uint32_t retry_in_ms =
        retry_due_ms_ ? static_cast<uint32_t>(retry_due_ms_ -
                                              status_.updated_ms) : 0;
    Log::logf(CAT_EXPORT, LOG_WARN,
              "[SLEEPHQ] %s phase=%s error=%s current=%s seen=%u uploaded=%u "
              "skipped=%u bytes=%llu retry_ms=%lu attempt=%u\n",
              waiting_for_heap ? "deferred" : "failed",
              work_phase_name(phase_),
              status_.last_error,
              current_file_.state().path[0]
                  ? current_file_.state().path
                  : "--",
              static_cast<unsigned>(status_.files_seen),
              static_cast<unsigned>(status_.files_uploaded),
              static_cast<unsigned>(status_.files_skipped),
              static_cast<unsigned long long>(status_.bytes_uploaded),
              static_cast<unsigned long>(retry_in_ms),
              static_cast<unsigned>(retry_attempt_));
    reset_run_locked(true);
    if (!retryable) session_days_.reset();
    if (retryable && retry_datalog_day[0]) {
        copy_cstr(pending_datalog_day_, sizeof(pending_datalog_day_),
                  retry_datalog_day);
    }
    publish_runtime_locked();
}

void SleepHqSyncEngine::queue_retry_locked(uint32_t now_ms) {
    if (status_.state != SleepHqSyncState::Error ||
        retry_due_ms_ == 0 ||
        static_cast<int32_t>(now_ms - retry_due_ms_) < 0) {
        return;
    }

    if (strcmp(status_.last_error, "tls_heap_guard") == 0 &&
        !TlsMemory::admission().available) {
        retry_due_ms_ = now_ms + SLEEPHQ_HEAP_RETRY_MS;
        return;
    }

    status_.pending = true;
    status_.state = SleepHqSyncState::Pending;
    if (!status_.pending_reason[0]) {
        copy_cstr(status_.pending_reason,
                  sizeof(status_.pending_reason),
                  "retry");
    }
    status_.updated_ms = now_ms;
    Log::logf(CAT_EXPORT, LOG_INFO,
              "[SLEEPHQ] retry queued reason=%s attempt=%u\n",
              status_.pending_reason,
              static_cast<unsigned>(retry_attempt_));
    publish_runtime_locked();
}

bool SleepHqSyncEngine::cancel_post_therapy_locked() {
    if (!cancel_post_therapy_requested_.exchange(false)) return false;

    const bool current = status_.state == SleepHqSyncState::Working &&
                         current_run_kind_ == RunKind::PostTherapySync;
    const bool pending = pending_run_kind_ == RunKind::PostTherapySync &&
                         (status_.pending ||
                          (status_.state == SleepHqSyncState::Error &&
                           retry_due_ms_ != 0));
    if (!current && !pending) return false;

    session_days_.reset();
    reset_run_locked(false);
    status_.state = status_.configured ? SleepHqSyncState::Idle
                                       : SleepHqSyncState::Disabled;
    status_.pending = false;
    status_.pending_reason[0] = '\0';
    status_.last_error[0] = '\0';
    status_.updated_ms = nonzero_millis(millis());
    retry_due_ms_ = 0;
    retry_attempt_ = 0;
    publish_runtime_locked();

    Log::logf(CAT_EXPORT,
              LOG_INFO,
              "[SLEEPHQ] stale post-therapy sync cancelled by new therapy\n");
    return true;
}

bool SleepHqSyncEngine::begin_export_planner_locked(char *error_out,
                                                 size_t error_out_size) {
    const auto &catalog = inventory_session_.catalog();
    if (!catalog) {
        copy_cstr(error_out, error_out_size, "export_inventory_missing");
        return false;
    }

    StorageExportPlannerConfig config;
    config.scope = oximetry_source_ ? StorageExportPlannerScope::FullCard
                                    : StorageExportPlannerScope::SleepHq;
    config.state_dir = state_dir_;
    config.now_epoch = storage_export_current_epoch_seconds_or_zero();
    config.trust_completed_finalized_datalog_days =
        current_run_kind_ != RunKind::PostTherapySync && !current_datalog_day_filter_[0];
    config.require_pending_datalog_file = true;
    config.defer_datalog_day_decision = true;
    if (oximetry_source_) {
        config.only_datalog_day = oximetry_plan_.inventory_day();
    } else if (current_datalog_day_filter_[0]) {
        config.only_datalog_day = current_datalog_day_filter_;
    }
    return export_planner_.begin(config,
                                 catalog,
                                 error_out,
                                 error_out_size);
}

bool SleepHqSyncEngine::identify_submission_day_locked() {
    if (*submission_day_) return true;
    char day[9]{};
    copy_cstr(day, sizeof(day), pending_done_day_);

    for (size_t i = 0; i < staged_count_; ++i) {
        char file_day[9]{};
        if (!storage_export_datalog_day_from_descendant(staged_[i].path, file_day, sizeof(file_day)))
            continue;
        if (*day && strcmp(day, file_day)) return false;
        copy_cstr(day, sizeof(day), file_day);
    }

    copy_cstr(submission_day_, sizeof(submission_day_), day);
    return *submission_day_;
}

bool SleepHqSyncEngine::remember_rejected_day_locked() {
    if (current_run_kind_ != RunKind::Sync && current_run_kind_ != RunKind::PostTherapySync)
        return false;
    if (!identify_submission_day_locked()) return false;

    try {
        const uint32_t date = strtoul(submission_day_, nullptr, 10);
        if (std::find(rejected_days_.begin(), rejected_days_.end(), date) == rejected_days_.end())
            rejected_days_.push_back(date);
    } catch (const std::bad_alloc &) {
        return false;
    }

    if (status_.import_id) {
        Log::logf(CAT_EXPORT, LOG_WARN, "[SLEEPHQ] import %lu rejected day=%s reason=%s\n",
                  static_cast<unsigned long>(status_.import_id), submission_day_, rejection_reason_.c_str());
        status_.last_failure_epoch = storage_export_current_epoch_seconds_or_zero();
    }
    resuming_import_ = false;
    deferred_files_.clear();
    return true;
}

void SleepHqSyncEngine::reset_import_batch_locked() {
    if (!begin_inflight_remove_locked(InflightRemoveAction::ResetBatch)) {
        fail_locked("inflight_remove_prepare_failed");
    }
}

void SleepHqSyncEngine::complete_import_batch_reset_locked() {
    if (deferred_files_.empty()) submission_day_[0] = 0;
    else if (!oximetry_source_) identify_submission_day_locked();
    submission_key_[0] = 0;
    first_submission_file_ = {};
    SleepHqImportInfo::Text().swap(rejection_reason_);
    discarded_done_ = check_rejected_receipt_ = false;
    clear_current_file_locked();
    clear_staged_locked();
    state_batch_.clear();
    staged_validation_index_ = 0;
    status_.import_id = 0;
    status_.import_status[0] = '\0';
    import_process_started_ms_ = 0;
    import_poll_due_ms_ = 0;
    inflight_phase_ = InflightPhase::None;
    pending_inflight_phase_ = InflightPhase::None;
    followup_active_ = !deferred_files_.empty();
    deferred_file_index_ = 0;
    if (!followup_active_) {
        pending_rebuild_day_[0] = '\0';
        pending_done_day_[0] = '\0';
    }
    import_batch_active_ = false;
    phase_ = WorkPhase::NextFile;
    if (replan_after_import_ || followup_active_) {
        inventory_session_.reset();
        refreshing_inventory_ = true;
        phase_ = WorkPhase::LoadInventory;
    }
}

ExportStep SleepHqSyncEngine::finish_import_or_sync_locked() {
    if (import_batch_active_) {
        reset_import_batch_locked();
        return phase_ == WorkPhase::RemoveInflight ? ExportStep::Waiting
                                                   : ExportStep::Idle;
    }
    if (current_run_kind_ == RunKind::Oximetry && !oximetry_source_ &&
        *oximetry_plan_.sweep_day() && oximetry_day_) {
        try {
            auto next = oximetry_day_(config_.oximetry_source, {}, oximetry_plan_.sweep_day());
            if (!next) return ExportStep::Waiting;
            if (*next->sweep_day) {
                oximetry_plan_.begin(std::move(*next), config_.prefer_oximetry_bin);
                next_oximetry_source_locked();
                return ExportStep::Working;
            }
        } catch (const std::bad_alloc &) {
            fail_locked("oximetry_plan_alloc_failed");
            return ExportStep::Idle;
        }
    }
    finish_sync_locked();
    return ExportStep::Idle;
}

bool SleepHqSyncEngine::next_file_locked() {
    if (runtime_blocked_.load()) {
        fail_locked("preempted");
        return false;
    }
    const StorageWorkloadSnapshot storage =
        StorageService::workload_snapshot();
    if (!storage.valid) return false;
    if (!storage.available) {
        fail_locked("storage_unavailable");
        return false;
    }

    if (followup_active_) return next_deferred_file_locked();

    StorageExportPlannerItem item;
    char error[AC_SLEEPHQ_ERROR_MAX] = {};
    const StorageExportPlannerResult result =
        export_planner_.next(item, error, sizeof(error));
    switch (result) {
        case StorageExportPlannerResult::Item:
            if (oximetry_source_) {
                if (item.kind == StorageExportPlannerItemKind::DatalogDayComplete) {
                    if (status_.import_id && staged_count_ && !replan_after_import_)
                        phase_ = WorkPhase::ProcessImport;
                    return true;
                }
                if (oximetry_plan_.collecting()) {
                    ring_header_check_ = item.local_state_complete ? nullptr : oximetry_plan_.ring_csv(item.path);
                    if (ring_header_check_) {
                        current_file_.configure(*stream_port_, item.path, "", "", item.state_path,
                            item.info.size, item.info.mtime, item.state_write_mode, false);
                        phase_ = WorkPhase::OpenLocal;
                    } else {
                        oximetry_plan_.inspect(item.path, item.local_state_complete);
                    }
                    return true;
                }
                if (item.local_state_complete ||
                    !oximetry_plan_.eligible(item.path,
                        storage_export_current_epoch_seconds_or_zero(), saved_sensor_)) return true;
            }
            if (item.kind ==
                StorageExportPlannerItemKind::DatalogDayComplete) {
                note_completed_datalog_day_locked(item.datalog_day);
                phase_ = status_.import_id == 0
                    ? pending_done_day_[0] ? WorkPhase::WriteDoneMarker
                                           : WorkPhase::NextFile
                    : WorkPhase::ProcessImport;
                if (status_.import_id != 0) import_batch_active_ = true;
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
        case StorageExportPlannerResult::DecisionRequired: {
            bool local_complete = false;
            if (!export_planner_.pending_datalog_day_decision(
                    pending_remote_day_,
                    sizeof(pending_remote_day_),
                    local_complete)) {
                fail_locked("planner_decision_missing");
                return false;
            }
            pending_remote_day_local_complete_ = local_complete;

            bool needs_lookup = false;
            if (!resolve_pending_datalog_day_locked(needs_lookup,
                                                    error,
                                                    sizeof(error))) {
                fail_locked(error[0] ? error : "planner_decision_failed");
                return false;
            }
            if (needs_lookup) phase_ = WorkPhase::ResolveDatalogDay;
            return true;
        }
        case StorageExportPlannerResult::Done:
            if (oximetry_source_ && !staged_count_) {
                // An interrupted create may have reserved an empty remote import.
                // Keep its journal for a later eligible file, never process it empty.
                status_.import_id = 0;
                import_batch_active_ = replan_after_import_ = false;
                next_oximetry_source_locked();
                return true;
            }
            phase_ = status_.import_id == 0 ? WorkPhase::Finish
                                        : WorkPhase::ProcessImport;
            if (status_.import_id != 0) import_batch_active_ = true;
            return true;
        case StorageExportPlannerResult::Error:
            fail_locked(error[0] ? error : "planner_failed");
            return false;
    }
    return true;
}

void SleepHqSyncEngine::next_oximetry_source_locked() {
    inventory_session_.reset();
    export_planner_.reset();
    oximetry_source_ = oximetry_plan_.next_source();
    if (!oximetry_source_ && oximetry_plan_.collecting()) {
        oximetry_plan_.start_uploads();
        oximetry_source_ = oximetry_plan_.next_source();
    }
    if (!oximetry_source_) {
        const auto due = oximetry_plan_.next_deadline();
        const auto previous = oximetry_deadline_.load();
        if (due && (!previous || due < previous)) oximetry_deadline_.store(due);
        phase_ = WorkPhase::Finish;
        return;
    }

    char base[AC_STORAGE_PATH_MAX];
    if (!build_endpoint_state_dir_locked(status_.team_id, base, sizeof(base)) ||
        snprintf(state_dir_, sizeof(state_dir_), "%s/ox/%s", base, oximetry_source_) >= int(sizeof(state_dir_))) {
        fail_locked("state_path_failed");
        return;
    }
    phase_ = WorkPhase::LoadInventory;
}

bool SleepHqSyncEngine::plan_file_locked(const StorageExportPlannerItem &item) {
    const char *path = item.path;
    if (!oximetry_source_ && !status_.import_id && *item.datalog_day && !*submission_key_ &&
        (item.force_export || !item.local_state_complete)) {
        first_submission_file_ = item;
        copy_cstr(submission_day_, sizeof(submission_day_), item.datalog_day);
        fingerprint_index_ = 0;
        fingerprint_ = 0;
        phase_ = WorkPhase::FingerprintDay;
        return true;
    }

    clear_current_file_locked();
    copy_cstr(status_.current_path, sizeof(status_.current_path), path);
    status_.files_seen++;
    status_.updated_ms = nonzero_millis(millis());

    if (!item.info.exists || item.info.is_dir) {
        phase_ = WorkPhase::NextFile;
        return true;
    }

    char sleep_path[AC_STORAGE_PATH_MAX] = {};
    char name[AC_STORAGE_NAME_MAX] = {};
    char alias[SleepHqOximetryPlan::UploadNameSize] = {};
    if (oximetry_source_) oximetry_plan_.upload_name(path, alias, saved_sensor_);

    if (!upload_location(oximetry_source_ != nullptr, path, alias, sleep_path, name)) {
        fail_locked("sleep_path_failed");
        return false;
    }
    if (!item.state_path[0]) {
        fail_locked("state_path_failed");
        return false;
    }

    const bool state_has_file = item.local_state_complete;
    if (!item.force_export && state_has_file) {
        status_.files_skipped++;
        clear_current_file_locked();
        phase_ = WorkPhase::NextFile;
        return true;
    }
    if (status_.import_id != 0 &&
        staged_contains_locked(path, item.info.size, item.info.mtime)) {
        status_.files_skipped++;
        clear_current_file_locked();
        phase_ = WorkPhase::NextFile;
        return true;
    }

    if (!stream_port_) {
        fail_locked("stream_port_unavailable");
        return false;
    }
    current_file_.configure(*stream_port_,
                            path,
                            sleep_path,
                            name,
                            item.state_path,
                            item.info.size,
                            item.info.mtime,
                            item.state_write_mode,
                            item.force_export && state_has_file);
    const auto probed = probed_inventory_.lock();
    StorageExportInventoryEntryView original;
    if (probed && probed == inventory_session_.datalog_day() &&
        probed->find_file(path, original) && original.source_index < probed_hashes_.size()) {
        current_file_.set_content_hash(probed_hashes_[original.source_index].data());
    }

    phase_ = status_.import_id == 0 ? WorkPhase::CreateImport
                                    : WorkPhase::OpenLocal;
    import_batch_active_ = true;
    return true;
}

ExportStep SleepHqSyncEngine::step_fingerprint_day_locked() {
    const auto &day = inventory_session_.datalog_day();
    if (!day || strcmp(day->loaded_datalog_day(), submission_day_)) {
        fail_locked("fingerprint_inventory_missing");
        return ExportStep::Idle;
    }

    if (fingerprint_index_ < day->source_size()) {
        StorageExportInventoryEntryView entry;
        char directory[AC_STORAGE_PATH_MAX]{}, name[AC_STORAGE_NAME_MAX]{};
        if (!stream_port_ || !day->entry(fingerprint_index_, entry) ||
            !upload_location(false, entry.path, "", directory, name)) {
            fail_locked("fingerprint_file_missing");
            return ExportStep::Idle;
        }

        if (probed_inventory_.lock() != day) {
            probed_hashes_.clear();
            probed_inventory_ = day;
        }
        if (fingerprint_index_ < probed_hashes_.size()) {
            fingerprint_ += night_file_digest(entry.path, probed_hashes_[fingerprint_index_].data());
            ++fingerprint_index_;
            return ExportStep::Working;
        }

        current_file_.configure(*stream_port_, entry.path, directory, name, "",
                                entry.info.size, entry.info.mtime, StorageExportStateWriteMode::Replace, false);
        phase_ = WorkPhase::OpenLocal;
        return ExportStep::Working;
    }

    const int n = snprintf(submission_key_, sizeof(submission_key_), "%016llx/%s",
                           static_cast<unsigned long long>(fingerprint_ ^ export_planner_.sleep_hq_root_file_mask()),
                           aircannect_version());
    if (n <= 0 || size_t(n) >= sizeof(submission_key_)) {
        fail_locked("submission_key_invalid");
        return ExportStep::Idle;
    }

    if (!strcmp(day->rejected_submission(), submission_key_)) {
        if (!followup_active_) export_planner_.skip_active_datalog_day();
        if (!remember_rejected_day_locked()) {
            fail_locked("rejection_day_missing");
            return ExportStep::Idle;
        }
        first_submission_file_ = {};
        submission_day_[0] = submission_key_[0] = pending_rebuild_day_[0] = 0;
        if (followup_active_) reset_import_batch_locked();
        else phase_ = WorkPhase::NextFile;
        return ExportStep::Working;
    }

    const auto first = first_submission_file_;
    first_submission_file_ = {};
    if (!*first.path) {
        phase_ = WorkPhase::NextFile;
        return ExportStep::Working;
    }
    return plan_file_locked(first) ? ExportStep::Working : ExportStep::Idle;
}

ExportStep SleepHqSyncEngine::step_write_rejection_locked() {
    const auto io = state_io_.poll();
    if (io == StorageFileClientResult::Waiting) return ExportStep::Waiting;
    if (io == StorageFileClientResult::Error) {
        fail_locked(state_io_.error());
        return ExportStep::Idle;
    }
    if (io == StorageFileClientResult::Ready && !pending_state_bytes_) {
        // The former success marker must no longer hide this day's state.
        state_io_.reset();
        discarded_done_ = true;
    } else if (io == StorageFileClientResult::Ready) {
        if (!begin_inflight_remove_locked(InflightRemoveAction::Fail, "import_failed")) {
            fail_locked("inflight_remove_prepare_failed");
            return ExportStep::Idle;
        }
        return ExportStep::Working;
    }

    StorageDayReceipt receipt;
    copy_cstr(receipt.day, sizeof(receipt.day), submission_day_);
    receipt.part = ReceiptPart::State;
    receipt.flat = true;
    const auto &day = inventory_session_.datalog_day();
    if (!day || strcmp(day->loaded_datalog_day(), submission_day_) ||
        !receipt.path(state_dir_, pending_state_path_, sizeof(pending_state_path_))) {
        fail_locked("rejection_path_invalid");
        return ExportStep::Idle;
    }

    if (!discarded_done_ && day->datalog_day_done(submission_day_)) {
        receipt.part = ReceiptPart::Done;
        char key[AC_STORAGE_PATH_MAX], path[AC_STORAGE_PATH_MAX];
        if (!receipt.path(state_dir_, key, sizeof(key)) || !day->receipt_path(key, path, sizeof(path))) {
            fail_locked("rejection_path_invalid");
            return ExportStep::Idle;
        }

        const auto admission = state_io_.request_remove(path, next_storage_generation_locked());
        if (admission == OperationAdmission::Busy) return ExportStep::Waiting;
        if (admission != OperationAdmission::Accepted) {
            fail_locked("done_remove_failed");
            return ExportStep::Idle;
        }
        return ExportStep::Waiting;
    }

    JsonDocument details;
    details["date"] = submission_day_;
    details["import_id"] = status_.import_id;
    details["status"] = status_.import_status;
    details["failed_reason"] = JsonString(rejection_reason_.c_str(), true);
    const char *separator = strchr(submission_key_, '/');
    if (!separator) {
        fail_locked("submission_key_invalid");
        return ExportStep::Idle;
    }
    details["fingerprint"] = JsonString(submission_key_, size_t(separator - submission_key_));
    details["firmware"] = separator + 1;

    const size_t json_size = measureJson(details);
    const size_t prefix_size = strlen("failed\t") + strlen(submission_key_) + 1;
    auto header = LargeByteBuffer::allocate(prefix_size + json_size + 2);
    if (!header || details.overflowed()) {
        fail_locked("rejection_alloc");
        return ExportStep::Idle;
    }

    auto *text = reinterpret_cast<char *>(header->data());
    snprintf(text, prefix_size + 1, "failed\t%s\n", submission_key_);
    if (serializeJson(details, text + prefix_size, json_size) != json_size) {
        fail_locked("rejection_encode_failed");
        return ExportStep::Idle;
    }
    text[prefix_size + json_size] = '\n';
    text[prefix_size + json_size + 1] = 0;

    StorageExportStateBatch confirmed;
    pending_state_bytes_ = confirmed.build_file(*day, pending_state_path_, text);
    if (!pending_state_bytes_) {
        fail_locked("rejection_alloc");
        return ExportStep::Idle;
    }
    const auto admission = inventory_session_.replace_receipt(
        state_io_, pending_state_path_, pending_state_bytes_, next_storage_generation_locked());
    if (admission == OperationAdmission::Busy) return ExportStep::Waiting;
    if (admission != OperationAdmission::Accepted) {
        fail_locked("rejection_write_failed");
        return ExportStep::Idle;
    }
    return ExportStep::Waiting;
}

bool SleepHqSyncEngine::build_inflight_path_locked(char *out,
                                                size_t out_size) const {
    if (!state_dir_[0] || !out || out_size == 0) return false;
    const int written = snprintf(out, out_size, "%s/%s",
                                 state_dir_, SLEEPHQ_INFLIGHT_FILE);
    return written > 0 && static_cast<size_t>(written) < out_size;
}

bool SleepHqSyncEngine::staged_contains_locked(const char *path,
                                            uint64_t size,
                                            uint64_t mtime) const {
    if (!path) return false;
    for (size_t i = 0; i < staged_count_; ++i) {
        const StagedFile &entry = staged_[i];
        if (entry.mtime != 0 && entry.size == size &&
            entry.mtime == mtime &&
            strcmp(entry.path, path) == 0) {
            return true;
        }
    }
    return false;
}

SleepHqSyncEngine::StagedFile *
SleepHqSyncEngine::find_staged_locked(const char *path) {
    for (size_t i = 0; i < staged_count_; ++i) {
        if (strcmp(staged_[i].path, path) == 0) return &staged_[i];
    }
    return nullptr;
}

bool SleepHqSyncEngine::merge_import_files_locked(
    const SleepHqRemoteFileCache &files) {
    SleepHqRemoteFile file;
    for (size_t i = 0; files.get(i, file); ++i) {
        if (oximetry_source_ && !legacy_oximetry_journal_) {
            bool matched = false;
            for (size_t j = 0; j < staged_count_; ++j) {
                auto &entry = staged_[j];
                if (entry.size != file.size || strcmp(entry.remote_name(), file.name) ||
                    strcmp(entry.content_hash, file.content_hash)) continue;
                entry.remote_present = true;
                matched = true;
            }
            if (!matched) return false;
            continue;
        }

        // CPAP and old v2 oximetry imports mirrored the SD layout.
        char path[AC_STORAGE_PATH_MAX] = {};
        if (strncmp(file.path, "./", 2) != 0 || !file.content_hash[0] ||
            !storage_valid_child_name(file.name) ||
            !storage_resolve_user_path(file.path + 1, file.name,
                                       path, sizeof(path))) {
            return false;
        }

        const char *alias = "";
        if (oximetry_source_) {
            std::string_view source, suffix, id;
            if (!oximetry_archive_path(path, source, suffix) || source != oximetry_source_)
                return false;
            if (oximetry_recording_file(source, suffix, id) == OximetryArchiveFile::Other) {
                const auto slash = suffix.rfind('/');
                if (slash == suffix.npos || strlen(file.name) >= SleepHqOximetryPlan::UploadNameSize ||
                    oximetry_recording_file(source, suffix.substr(0, slash), id) == OximetryArchiveFile::Other)
                    return false;

                *strrchr(path, '/') = 0;
                alias = file.name;
            }
        } else if (!storage_export_contains_path(path)) return false;

        StagedFile *entry = find_staged_locked(path);
        if (!entry) {
            if (!reserve_staged_locked(staged_count_ + 1)) return false;
            entry = &staged_[staged_count_++];
            *entry = {};
            copy_cstr(entry->path, sizeof(entry->path), path);
            if (!storage_export_build_state_path(
                    state_dir_, path, entry->state_path,
                    sizeof(entry->state_path))) {
                return false;
            }
        }

        if (entry->size != file.size ||
            strcmp(entry->content_hash, file.content_hash) != 0) {
            entry->mtime = 0;
        }
        entry->size = file.size;
        copy_cstr(entry->upload_name, sizeof(entry->upload_name), alias);
        copy_cstr(entry->content_hash, sizeof(entry->content_hash),
                  file.content_hash);
        entry->import_id = status_.import_id;
        entry->remote_present = true;
    }
    return true;
}

bool SleepHqSyncEngine::defer_current_file_locked() {
    replan_after_import_ = true;
    const auto &file = current_file_.state();
    for (auto &pending : deferred_files_) {
        if (strcmp(pending.path, file.path) == 0) {
            pending = file;
            return true;
        }
    }

    try {
        deferred_files_.push_back(file);
    } catch (const std::bad_alloc &) {
        return false;
    }
    return true;
}

bool SleepHqSyncEngine::next_deferred_file_locked() {
    if (!oximetry_source_ && !status_.import_id && *submission_day_ && !*submission_key_) {
        copy_cstr(first_submission_file_.datalog_day, sizeof(first_submission_file_.datalog_day),
                  submission_day_);
        fingerprint_index_ = 0;
        fingerprint_ = 0;
        if (!queue_datalog_day_load_locked(submission_day_, WorkPhase::FingerprintDay)) {
            fail_locked("fingerprint_inventory_missing");
            return false;
        }
        return true;
    }

    StorageExportPlannerItem item;
    char error[AC_SLEEPHQ_ERROR_MAX] = {};
    const StorageExportPlannerResult metadata = oximetry_source_ ? StorageExportPlannerResult::Done
        : export_planner_.next_sleep_hq_root_file(item, error, sizeof(error));
    if (metadata == StorageExportPlannerResult::Item) {
        return plan_file_locked(item);
    }
    if (metadata == StorageExportPlannerResult::Error) {
        fail_locked(error[0] ? error : "planner_failed");
        return false;
    }

    if (deferred_file_index_ == deferred_files_.size()) {
        // All newer versions are now journaled in their own import.
        decltype(deferred_files_)().swap(deferred_files_);
        deferred_file_index_ = 0;
        followup_active_ = false;
        phase_ = WorkPhase::ProcessImport;
        return true;
    }

    const auto &file = deferred_files_[deferred_file_index_++];
    status_.files_seen++;
    status_.updated_ms = nonzero_millis(millis());

    // The planner may have already supplied this root file from fresh inventory.
    // A further change is handled by final validation, never a second version
    // of the same path in this import.
    if (find_staged_locked(file.path)) {
        status_.files_skipped++;
        return true;
    }

    current_file_.configure(*stream_port_, file.path, file.sleep_path,
                            file.name, file.state_path, file.size, file.mtime,
                            file.state_write_mode, false);
    current_file_.set_content_hash(file.content_hash);
    copy_cstr(status_.current_path, sizeof(status_.current_path), file.path);
    phase_ = status_.import_id ? WorkPhase::OpenLocal : WorkPhase::CreateImport;
    import_batch_active_ = true;
    return true;
}

void SleepHqSyncEngine::forget_deferred_file_locked(const char *path) {
    for (auto it = deferred_files_.begin(); it != deferred_files_.end(); ++it) {
        if (strcmp(it->path, path) == 0) {
            deferred_files_.erase(it);
            return;
        }
    }
}

void SleepHqSyncEngine::note_completed_datalog_day_locked(const char *day) {
    pending_done_day_[0] = '\0';
    const auto &catalog = inventory_session_.catalog();
    if (!day || !catalog) return;
    if (!storage_export_datalog_day_finalized(
            day,
            catalog->latest_datalog_day())) {
        return;
    }
    if (catalog->datalog_day_done(day)) return;
    copy_cstr(pending_done_day_, sizeof(pending_done_day_), day);
}

uint32_t SleepHqSyncEngine::next_storage_generation_locked() {
    const uint32_t generation = next_storage_generation_;
    next_storage_generation_++;
    if (next_storage_generation_ == 0) next_storage_generation_ = 1;
    return generation;
}

bool SleepHqSyncEngine::build_inflight_bytes_locked(InflightPhase phase) {
    if (!status_.team_id || !status_.import_id ||
        phase == InflightPhase::None) {
        return false;
    }

    const char *rebuild_day = pending_rebuild_day_[0]
        ? pending_rebuild_day_
        : "-";
    const char *done_day = pending_done_day_[0] ? pending_done_day_ : "-";
    const bool with_submission = !oximetry_source_ && *submission_key_;
    char submission[sizeof(submission_day_) + sizeof(submission_key_) + 2]{};
    if (with_submission) snprintf(submission, sizeof(submission), "\t%s\t%s", submission_day_, submission_key_);

    char header[256] = {};
    const int header_length = snprintf(
        header, sizeof(header), "%s\t%lu\t%lu\t%s\t%s\t%s%s\n",
        oximetry_source_ ? "v3" : with_submission ? "v4" : "v2",
        static_cast<unsigned long>(status_.team_id),
        static_cast<unsigned long>(status_.import_id),
        inflight_phase_name(phase), rebuild_day, done_day, submission);
    if (header_length <= 0 ||
        static_cast<size_t>(header_length) >= sizeof(header)) {
        return false;
    }

    size_t total = static_cast<size_t>(header_length);
    char line[AC_STORAGE_PATH_MAX * 2 + AC_SLEEPHQ_CONTENT_HASH_MAX + 96] = {};
    auto format_entry = [&](const StagedFile &entry) {
        const char *hash = entry.content_hash[0] ? entry.content_hash : "-";
        return snprintf(
            line, sizeof(line), "%llu\t%llu\t%s\t%lu\t%s\t%s%s%s\n",
            static_cast<unsigned long long>(entry.size),
            static_cast<unsigned long long>(entry.mtime), hash,
            static_cast<unsigned long>(entry.import_id), entry.path,
            entry.state_path, oximetry_source_ ? "\t" : "",
            oximetry_source_ ? entry.remote_name() : "");
    };

    for (size_t i = 0; i < staged_count_; ++i) {
        const int line_length = format_entry(staged_[i]);
        if (line_length <= 0 ||
            static_cast<size_t>(line_length) >= sizeof(line) ||
            static_cast<size_t>(line_length) > SIZE_MAX - total) {
            return false;
        }
        total += static_cast<size_t>(line_length);
    }
    if (total > SLEEPHQ_INFLIGHT_MAX_BYTES) return false;

    std::unique_ptr<LargeByteBuffer> bytes = LargeByteBuffer::allocate(total);
    if (!bytes) return false;

    size_t offset = 0;
    memcpy(bytes->data() + offset, header, static_cast<size_t>(header_length));
    offset += static_cast<size_t>(header_length);
    for (size_t i = 0; i < staged_count_; ++i) {
        const int line_length = format_entry(staged_[i]);
        if (line_length <= 0 ||
            static_cast<size_t>(line_length) >= sizeof(line)) {
            return false;
        }

        memcpy(bytes->data() + offset, line,
               static_cast<size_t>(line_length));
        offset += static_cast<size_t>(line_length);
    }
    if (offset != total) return false;

    pending_state_bytes_ = LargeByteBuffer::freeze(std::move(bytes));
    return pending_state_bytes_ != nullptr;
}

bool SleepHqSyncEngine::prepare_inflight_write_locked(
    InflightPhase phase,
    WorkPhase next_phase) {
    pending_state_path_[0] = '\0';
    pending_state_bytes_.reset();
    if (!build_inflight_path_locked(pending_state_path_,
                                    sizeof(pending_state_path_)) ||
        !build_inflight_bytes_locked(phase)) {
        return false;
    }

    pending_inflight_phase_ = phase;
    storage_next_phase_ = next_phase;
    phase_ = WorkPhase::WriteInflight;
    return true;
}

ExportStep SleepHqSyncEngine::step_write_inflight_locked() {
    const StorageFileClientResult io_result = state_io_.poll();
    if (io_result == StorageFileClientResult::Waiting) {
        return ExportStep::Waiting;
    }
    if (io_result == StorageFileClientResult::Error) {
        fail_locked(state_io_.error()[0] ? state_io_.error()
                                         : "inflight_write_failed");
        return ExportStep::Idle;
    }
    if (io_result == StorageFileClientResult::Ready) {
        state_io_.reset();
        inflight_phase_ = pending_inflight_phase_;
        pending_inflight_phase_ = InflightPhase::None;
        pending_state_path_[0] = '\0';
        pending_state_bytes_.reset();
        phase_ = storage_next_phase_;
        storage_next_phase_ = WorkPhase::Idle;
        return ExportStep::Working;
    }

    const OperationAdmission admission = state_io_.request_replace(
        pending_state_path_, pending_state_bytes_,
        next_storage_generation_locked());
    if (admission == OperationAdmission::Busy) return ExportStep::Waiting;
    if (admission != OperationAdmission::Accepted) {
        fail_locked("inflight_write_rejected");
        return ExportStep::Idle;
    }
    return ExportStep::Waiting;
}

bool SleepHqSyncEngine::begin_inflight_remove_locked(
    InflightRemoveAction action,
    const char *failure) {
    pending_state_path_[0] = '\0';
    pending_state_bytes_.reset();
    state_io_.reset();
    if (action == InflightRemoveAction::None ||
        !build_inflight_path_locked(pending_state_path_,
                                    sizeof(pending_state_path_))) {
        return false;
    }

    inflight_remove_action_ = action;
    copy_cstr(storage_failure_, sizeof(storage_failure_),
              failure ? failure : "");
    phase_ = WorkPhase::RemoveInflight;
    return true;
}

ExportStep SleepHqSyncEngine::step_remove_inflight_locked() {
    const StorageFileClientResult io_result = state_io_.poll();
    if (io_result == StorageFileClientResult::Waiting) {
        return ExportStep::Waiting;
    }
    if (io_result == StorageFileClientResult::Error) {
        const InflightRemoveAction action = inflight_remove_action_;
        char original_failure[AC_SLEEPHQ_ERROR_MAX] = {};
        copy_cstr(original_failure, sizeof(original_failure), storage_failure_);
        char remove_failure[AC_SLEEPHQ_ERROR_MAX] = {};
        copy_cstr(remove_failure, sizeof(remove_failure), state_io_.error());
        state_io_.reset();
        if (action == InflightRemoveAction::Fail && original_failure[0]) {
            Log::logf(CAT_EXPORT, LOG_WARN,
                      "[SLEEPHQ] inflight cleanup failed error=%s\n",
                      remove_failure[0] ? remove_failure
                                        : "storage_remove_failed");
            fail_locked(original_failure);
        } else {
            fail_locked(remove_failure[0] ? remove_failure
                                          : "inflight_remove_failed");
        }
        return ExportStep::Idle;
    }
    if (io_result == StorageFileClientResult::Ready) {
        const InflightRemoveAction action = inflight_remove_action_;
        char failure[AC_SLEEPHQ_ERROR_MAX] = {};
        copy_cstr(failure, sizeof(failure), storage_failure_);
        state_io_.reset();
        pending_state_path_[0] = '\0';
        inflight_remove_action_ = InflightRemoveAction::None;
        storage_failure_[0] = '\0';
        inflight_phase_ = InflightPhase::None;

        switch (action) {
            case InflightRemoveAction::ResumeExport:
            case InflightRemoveAction::ResetBatch:
                complete_import_batch_reset_locked();
                return ExportStep::Working;
            case InflightRemoveAction::Fail:
                if (remember_rejected_day_locked()) {
                    complete_import_batch_reset_locked();
                    return ExportStep::Working;
                }
                fail_locked(failure[0] ? failure : "failed");
                return ExportStep::Idle;
            case InflightRemoveAction::None:
                fail_locked("inflight_remove_action_missing");
                return ExportStep::Idle;
        }
    }

    const OperationAdmission admission = state_io_.request_remove(
        pending_state_path_, next_storage_generation_locked());
    if (admission == OperationAdmission::Busy) return ExportStep::Waiting;
    if (admission != OperationAdmission::Accepted) {
        fail_locked("inflight_remove_rejected");
        return ExportStep::Idle;
    }
    return ExportStep::Waiting;
}

void SleepHqSyncEngine::reset_inflight_reader_locked() {
    inflight_file_.reset();
    inflight_read_offset_ = 0;
    inflight_line_length_ = 0;
    inflight_header_seen_ = false;
    legacy_oximetry_journal_ = false;
    inflight_parse_failed_ = false;
    inflight_line_[0] = '\0';
}

bool SleepHqSyncEngine::parse_inflight_line_locked(char *line) {
    if (!line || !line[0]) return true;

    char *save = nullptr;
    if (!inflight_header_seen_) {
        char *version = strtok_r(line, "\t", &save);
        char *team_text = strtok_r(nullptr, "\t", &save);
        char *import_text = strtok_r(nullptr, "\t", &save);
        char *phase_text = strtok_r(nullptr, "\t", &save);
        char *rebuild_day = strtok_r(nullptr, "\t", &save);
        char *done_day = strtok_r(nullptr, "\t", &save);
        const bool has_submission = version && !strcmp(version, "v4") && !oximetry_source_;
        if (has_submission) {
            const char *day = strtok_r(nullptr, "\t", &save);
            const char *key = strtok_r(nullptr, "\t", &save);
            if (!storage_export_is_datalog_day_name(day) || !StorageDayReceipt::valid_submission_key(key))
                return false;
            copy_cstr(submission_day_, sizeof(submission_day_), day);
            copy_cstr(submission_key_, sizeof(submission_key_), key);
        }
        if (!version || !team_text || !import_text || !phase_text ||
            !rebuild_day || !done_day || strtok_r(nullptr, "\t", &save) ||
            (!has_submission && strcmp(version, "v2") && (!oximetry_source_ || strcmp(version, "v3")))) {
            return false;
        }

        uint32_t team_id = 0;
        uint32_t import_id = 0;
        InflightPhase phase = InflightPhase::None;
        if (!parse_uint32_decimal(team_text, team_id) || team_id == 0 ||
            !parse_uint32_decimal(import_text, import_id) || import_id == 0 ||
            !parse_inflight_phase(phase_text, phase) ||
            phase == InflightPhase::None ||
            (status_.team_id != 0 && status_.team_id != team_id)) {
            return false;
        }
        if ((strcmp(rebuild_day, "-") != 0 &&
             !storage_export_is_datalog_day_name(rebuild_day)) ||
            (strcmp(done_day, "-") != 0 &&
             !storage_export_is_datalog_day_name(done_day))) {
            return false;
        }

        status_.team_id = team_id;
        status_.import_id = import_id;
        inflight_phase_ = phase;
        legacy_oximetry_journal_ = oximetry_source_ && !strcmp(version, "v2");
        copy_cstr(pending_rebuild_day_, sizeof(pending_rebuild_day_),
                  strcmp(rebuild_day, "-") == 0 ? "" : rebuild_day);
        copy_cstr(pending_done_day_, sizeof(pending_done_day_),
                  strcmp(done_day, "-") == 0 ? "" : done_day);
        inflight_header_seen_ = true;
        return true;
    }

    char *size_text = strtok_r(line, "\t", &save);
    char *mtime_text = strtok_r(nullptr, "\t", &save);
    char *hash = strtok_r(nullptr, "\t", &save);
    char *import_text = strtok_r(nullptr, "\t", &save);
    char *local_path = strtok_r(nullptr, "\t", &save);
    char *state_path = strtok_r(nullptr, "\t", &save);
    const bool mapped = oximetry_source_ && !legacy_oximetry_journal_;
    const char *name = mapped ? strtok_r(nullptr, "\t", &save) : nullptr;
    if (!size_text || !mtime_text || !hash || !import_text || !local_path ||
        !state_path || strtok_r(nullptr, "\t", &save)) {
        return false;
    }

    if (mapped) {
        std::string_view source, suffix, id;
        if (!storage_valid_child_name(name) ||
            (strcmp(name, storage_basename_from_path(local_path)) &&
             strlen(name) >= SleepHqOximetryPlan::UploadNameSize) ||
            !oximetry_archive_path(local_path, source, suffix) || source != oximetry_source_ ||
            oximetry_recording_file(source, suffix, id) == OximetryArchiveFile::Other) {
            return false;
        }
    }

    uint64_t size = 0;
    uint64_t mtime = 0;
    uint32_t import_id = 0;
    if (!parse_uint64_decimal(size_text, size) ||
        !parse_uint64_decimal(mtime_text, mtime) ||
        !parse_uint32_decimal(import_text, import_id) || import_id == 0 ||
        import_id != status_.import_id ||
        (strcmp(hash, "-") != 0 &&
         strlen(hash) >= AC_SLEEPHQ_CONTENT_HASH_MAX) ||
        !storage_user_path_valid(local_path) ||
        !storage_user_path_valid(state_path) ||
        !reserve_staged_locked(staged_count_ + 1)) {
        return false;
    }

    StagedFile &entry = staged_[staged_count_++];
    entry = {};
    if (name && strcmp(name, storage_basename_from_path(local_path)))
        copy_cstr(entry.upload_name, sizeof(entry.upload_name), name);
    entry.size = size;
    entry.mtime = mtime;
    entry.import_id = import_id;
    copy_cstr(entry.content_hash, sizeof(entry.content_hash),
              strcmp(hash, "-") == 0 ? "" : hash);
    copy_cstr(entry.path, sizeof(entry.path), local_path);
    copy_cstr(entry.state_path, sizeof(entry.state_path), state_path);
    return true;
}

void SleepHqSyncEngine::complete_inflight_load_locked() {
    if (current_run_kind_ == RunKind::PostTherapySync) {
        const auto outside_session = [&](const char *day) {
            return *day && (!session_days_ ||
                std::find(session_days_->begin(), session_days_->end(), day) == session_days_->end());
        };

        bool defer = outside_session(submission_day_) || outside_session(pending_done_day_) ||
                     outside_session(pending_rebuild_day_);
        for (size_t i = 0; i < staged_count_ && !defer; ++i) {
            char day[9]{};
            if (storage_export_datalog_day_from_descendant(staged_[i].path, day, sizeof(day)))
                defer = outside_session(day);
        }

        if (defer) {
            // The single inflight journal must survive until idle backfill resumes it.
            Log::logf(CAT_EXPORT, LOG_INFO, "[SLEEPHQ] import=%lu left for idle backfill\n",
                      static_cast<unsigned long>(status_.import_id));
            finish_sync_locked();
            return;
        }
    }

    Log::logf(CAT_EXPORT, LOG_INFO,
              "[SLEEPHQ] resuming import=%lu phase=%s files=%u\n",
              static_cast<unsigned long>(status_.import_id),
              inflight_phase_name(inflight_phase_),
              static_cast<unsigned>(staged_count_));
    import_batch_active_ = true;
    resuming_import_ = true;
    replan_after_import_ = true;
    import_file_next_page_ = 1;
    import_process_started_ms_ = nonzero_millis(millis());
    phase_ = WorkPhase::FetchImport;
}

ExportStep SleepHqSyncEngine::step_load_inflight_locked() {
    if (inflight_file_.exists()) {
        uint8_t bytes[SLEEPHQ_INFLIGHT_READ_STEP_BYTES] = {};
        const size_t remaining = inflight_file_.size() - inflight_read_offset_;
        const size_t wanted = remaining < sizeof(bytes) ? remaining
                                                       : sizeof(bytes);
        const PreparedByteRead read = inflight_file_.read(
            inflight_read_offset_, bytes, wanted);
        if (read.state == PreparedByteReadState::Retry) {
            return ExportStep::Waiting;
        }
        if (read.state != PreparedByteReadState::Data ||
            read.bytes != wanted) {
            fail_locked("inflight_read_failed");
            return ExportStep::Idle;
        }

        for (size_t i = 0; i < read.bytes && !inflight_parse_failed_; ++i) {
            const char ch = static_cast<char>(bytes[i]);
            if (ch == '\n') {
                inflight_line_[inflight_line_length_] = '\0';
                inflight_parse_failed_ =
                    !parse_inflight_line_locked(inflight_line_);
                inflight_line_length_ = 0;
            } else if (ch != '\r' &&
                       inflight_line_length_ + 1 < sizeof(inflight_line_)) {
                inflight_line_[inflight_line_length_++] = ch;
            } else if (ch != '\r') {
                inflight_parse_failed_ = true;
            }
        }
        inflight_read_offset_ += read.bytes;
        if (!inflight_parse_failed_ &&
            inflight_read_offset_ < inflight_file_.size()) {
            return ExportStep::Working;
        }
        if (!inflight_parse_failed_ && inflight_line_length_ != 0) {
            inflight_line_[inflight_line_length_] = '\0';
            inflight_parse_failed_ =
                !parse_inflight_line_locked(inflight_line_);
        }

        inflight_file_.reset();
        if (!inflight_parse_failed_ && inflight_header_seen_) {
            complete_inflight_load_locked();
            if (phase_ == WorkPhase::Idle) return ExportStep::Idle;
            return phase_ == WorkPhase::WaitImport ? ExportStep::Waiting
                                                   : ExportStep::Working;
        }

        if (oximetry_source_) {
            fail_locked("invalid_oximetry_journal");
            return ExportStep::Idle;
        }

        Log::logf(CAT_EXPORT, LOG_WARN,
                  "[SLEEPHQ] discarded incompatible inflight state\n");
        clear_staged_locked();
        submission_day_[0] = submission_key_[0] = 0;
        status_.import_id = 0;
        pending_rebuild_day_[0] = '\0';
        pending_done_day_[0] = '\0';
        if (!begin_inflight_remove_locked(
                InflightRemoveAction::ResumeExport)) {
            fail_locked("inflight_remove_prepare_failed");
            return ExportStep::Idle;
        }
        return ExportStep::Waiting;
    }

    const StorageFileClientResult io_result = state_io_.poll();
    if (io_result == StorageFileClientResult::Waiting) {
        return ExportStep::Waiting;
    }
    if (io_result == StorageFileClientResult::Error) {
        fail_locked(state_io_.error()[0] ? state_io_.error()
                                         : "inflight_read_failed");
        return ExportStep::Idle;
    }
    if (io_result == StorageFileClientResult::Ready) {
        inflight_file_ = state_io_.take_file();
        if (!inflight_file_.exists()) {
            reset_inflight_reader_locked();
            phase_ = WorkPhase::NextFile;
            return ExportStep::Working;
        }
        if (inflight_file_.size() == 0) {
            inflight_parse_failed_ = true;
        }
        return ExportStep::Working;
    }

    if (!build_inflight_path_locked(pending_state_path_,
                                    sizeof(pending_state_path_))) {
        fail_locked("inflight_path_failed");
        return ExportStep::Idle;
    }
    const OperationAdmission admission = state_io_.request_read(
        pending_state_path_, SLEEPHQ_INFLIGHT_MAX_BYTES,
        next_storage_generation_locked());
    if (admission == OperationAdmission::Busy) return ExportStep::Waiting;
    if (admission != OperationAdmission::Accepted) {
        fail_locked("inflight_read_rejected");
        return ExportStep::Idle;
    }
    return ExportStep::Waiting;
}

bool SleepHqSyncEngine::prepare_staged_state_locked() {
    state_batch_.clear();
    for (size_t i = 0; i < staged_count_; ++i) {
        const StagedFile &entry = staged_[i];
        if (!entry.confirmed) continue;
        if (oximetry_source_) oximetry_plan_.inspect(entry.path, true);
        if (!state_batch_.add(entry.state_path, entry.path,
                              entry.size, entry.mtime)) {
            state_batch_.clear();
            return false;
        }
    }
    return true;
}

bool SleepHqSyncEngine::configure_staged_hash_locked(
    const StagedFile &entry, const StorageFileInfo &info) {
    char directory[AC_STORAGE_PATH_MAX] = {};
    char name[AC_STORAGE_NAME_MAX] = {};
    if (!stream_port_ ||
        !upload_location(oximetry_source_ != nullptr, entry.path, entry.upload_name, directory, name)) {
        return false;
    }

    current_file_.configure(*stream_port_, entry.path, directory, name,
                            entry.state_path, info.size, info.modified,
                            StorageExportStateWriteMode::Replace, false);
    copy_cstr(status_.current_path, sizeof(status_.current_path), entry.path);
    return true;
}

void SleepHqSyncEngine::accept_staged_hash_locked(const char *hash) {
    StagedFile &entry = staged_[staged_validation_index_];
    const auto &file = current_file_.state();
    entry.confirmed = strcmp(entry.content_hash, hash) == 0;
    if (entry.confirmed) {
        entry.size = file.size;
        entry.mtime = file.mtime;
        forget_deferred_file_locked(entry.path);
    } else {
        current_file_.set_content_hash(hash);
        if (!defer_current_file_locked()) {
            fail_locked("deferred_alloc");
            return;
        }
    }

    validating_staged_hash_ = false;
    clear_current_file_locked();
    staged_validation_index_++;
    phase_ = WorkPhase::ValidateStaged;
}

ExportStep SleepHqSyncEngine::step_validate_staged_locked() {
    if (staged_validation_index_ >= staged_count_) {
        if (!prepare_staged_state_locked()) {
            fail_locked("state_batch_failed");
            return ExportStep::Idle;
        }
        check_rejected_receipt_ = *submission_day_;
        phase_ = WorkPhase::FlushState;
        return ExportStep::Working;
    }

    const StorageFileClientResult io_result = state_io_.poll();
    if (io_result == StorageFileClientResult::Waiting) {
        return ExportStep::Waiting;
    }
    if (io_result == StorageFileClientResult::Error) {
        fail_locked(state_io_.error()[0] ? state_io_.error()
                                         : "staged_stat_failed");
        return ExportStep::Idle;
    }
    if (io_result == StorageFileClientResult::Ready) {
        const StorageFileInfo info = state_io_.info();
        state_io_.reset();
        StagedFile &entry = staged_[staged_validation_index_];
        entry.confirmed = false;
        if (!info.exists || info.directory) {
            forget_deferred_file_locked(entry.path);
            pending_done_day_[0] = '\0';
            pending_rebuild_day_[0] = '\0';
            staged_validation_index_++;
            return ExportStep::Working;
        }

        if (entry.mtime != 0 && info.size == entry.size &&
            info.modified == entry.mtime) {
            entry.confirmed = true;
            forget_deferred_file_locked(entry.path);
            staged_validation_index_++;
            return ExportStep::Working;
        }

        if (!configure_staged_hash_locked(entry, info)) {
            fail_locked("staged_hash_prepare_failed");
            return ExportStep::Idle;
        }
        for (const auto &pending : deferred_files_) {
            if (strcmp(pending.path, entry.path) == 0 &&
                pending.size == info.size && pending.mtime == info.modified &&
                pending.content_hash[0]) {
                // The source has not changed since hashing it during resume.
                char hash[AC_SLEEPHQ_CONTENT_HASH_MAX] = {};
                copy_cstr(hash, sizeof(hash), pending.content_hash);
                accept_staged_hash_locked(hash);
                return ExportStep::Working;
            }
        }

        validating_staged_hash_ = true;
        phase_ = WorkPhase::OpenLocal;
        return ExportStep::Working;
    }

    const StagedFile &entry = staged_[staged_validation_index_];
    const OperationAdmission admission = state_io_.request_stat(
        entry.path, next_storage_generation_locked());
    if (admission == OperationAdmission::Busy) return ExportStep::Waiting;
    if (admission != OperationAdmission::Accepted) {
        fail_locked("staged_stat_rejected");
        return ExportStep::Idle;
    }
    return ExportStep::Waiting;
}

void SleepHqSyncEngine::continue_after_state_flush_locked() {
    if (*pending_remote_day_) {
        // A verified, previously rebuilt day needs no new import or marker.
        pending_rebuild_day_[0] = 0;
        export_planner_.skip_pending_datalog_day();
        pending_remote_day_[0] = 0;
        pending_remote_day_local_complete_ = false;
        clear_remote_files_locked();
        phase_ = WorkPhase::NextFile;
        return;
    }

    if (!deferred_files_.empty()) {
        // Keep the completed journal until CreateImport durably replaces it.
        // A restart here must still discover the unconfirmed newer versions.
        complete_import_batch_reset_locked();
        return;
    }
    if (pending_rebuild_day_[0]) {
        phase_ = WorkPhase::WriteRebuildMarker;
        return;
    }
    if (pending_done_day_[0]) {
        phase_ = WorkPhase::WriteDoneMarker;
        return;
    }
    if (!begin_inflight_remove_locked(InflightRemoveAction::ResetBatch)) {
        fail_locked("inflight_remove_prepare_failed");
    }
}

ExportStep SleepHqSyncEngine::step_flush_state_locked() {
    if (state_batch_.empty() && !check_rejected_receipt_ && !pending_state_bytes_) {
        continue_after_state_flush_locked();
        return phase_ == WorkPhase::RemoveInflight ? ExportStep::Waiting
                                                   : ExportStep::Working;
    }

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
        state_batch_.erase_state_path(pending_state_path_);
        pending_state_path_[0] = '\0';
        pending_state_bytes_.reset();
        if (state_batch_.empty() && !check_rejected_receipt_) continue_after_state_flush_locked();
        return phase_ == WorkPhase::RemoveInflight ? ExportStep::Waiting
                                                   : ExportStep::Working;
    }

    StorageDayReceipt day_receipt;
    copy_cstr(day_receipt.day, sizeof(day_receipt.day), submission_day_);
    day_receipt.part = ReceiptPart::State;
    day_receipt.flat = true;
    char day_key[AC_STORAGE_PATH_MAX]{};
    if (check_rejected_receipt_ && !day_receipt.path(state_dir_, day_key, sizeof(day_key))) {
        fail_locked("state_path_missing");
        return ExportStep::Idle;
    }

    const char *state_path = state_batch_.empty() ? day_key : state_batch_.first_state_path();
    if (!state_path || !state_path[0]) {
        fail_locked("state_path_missing");
        return ExportStep::Idle;
    }
    const StorageExportInventoryView *inventory =
        inventory_session_.inventory_for_state_path(state_dir_, state_path);
    if (!inventory) {
        char day[9] = {};
        if (!storage_export_state_path_datalog_day(state_dir_,
                                                   state_path,
                                                   day,
                                                   sizeof(day)) ||
            !queue_datalog_day_load_locked(day, WorkPhase::FlushState)) {
            fail_locked("state_inventory_missing");
            return ExportStep::Idle;
        }
        return ExportStep::Working;
    }

    const bool clear_result_only = state_batch_.empty();
    if (clear_result_only && !*inventory_session_.datalog_day()->rejected_submission()) {
        check_rejected_receipt_ = false;
        continue_after_state_flush_locked();
        return ExportStep::Working;
    }

    copy_cstr(pending_state_path_, sizeof(pending_state_path_), state_path);
    // A changed night can now be empty. Clear the old rejection even when the
    // successful import has only root files and contributed no detail receipts.
    pending_state_bytes_ = state_batch_.build_file(*inventory, state_path, clear_result_only ? "# complete\n" : "");
    if (!pending_state_bytes_) {
        fail_locked("state_file_build_failed");
        return ExportStep::Idle;
    }

    const OperationAdmission admission = inventory_session_.replace_receipt(state_io_,
        pending_state_path_, pending_state_bytes_,
        next_storage_generation_locked());
    if (admission == OperationAdmission::Busy) return ExportStep::Waiting;
    if (admission != OperationAdmission::Accepted) {
        fail_locked("state_write_rejected");
        return ExportStep::Idle;
    }
    if (!strcmp(day_key, state_path)) check_rejected_receipt_ = false;
    return ExportStep::Waiting;
}

bool SleepHqSyncEngine::prepare_rebuild_marker_locked() {
    const uint64_t now_epoch = storage_export_current_epoch_seconds_or_zero();
    if (!pending_rebuild_day_[0] || now_epoch == 0 ||
        !build_datalog_rebuild_marker_path_locked(
            pending_rebuild_day_, pending_state_path_,
            sizeof(pending_state_path_))) {
        return false;
    }

    char marker[32] = {};
    const int length = snprintf(marker, sizeof(marker), "%llu\n",
                                static_cast<unsigned long long>(now_epoch));
    if (length <= 0 || static_cast<size_t>(length) >= sizeof(marker)) {
        return false;
    }
    pending_state_bytes_ = LargeByteBuffer::copy_and_freeze(
        marker, static_cast<size_t>(length));
    return pending_state_bytes_ != nullptr;
}

ExportStep SleepHqSyncEngine::step_write_rebuild_marker_locked() {
    if (!pending_rebuild_day_[0]) {
        phase_ = pending_done_day_[0] ? WorkPhase::WriteDoneMarker
                                      : WorkPhase::RemoveInflight;
        if (phase_ == WorkPhase::RemoveInflight &&
            !begin_inflight_remove_locked(InflightRemoveAction::ResetBatch)) {
            fail_locked("inflight_remove_prepare_failed");
            return ExportStep::Idle;
        }
        return phase_ == WorkPhase::RemoveInflight ? ExportStep::Waiting
                                                   : ExportStep::Working;
    }

    const StorageFileClientResult io_result = state_io_.poll();
    if (io_result == StorageFileClientResult::Waiting) {
        return ExportStep::Waiting;
    }
    if (io_result == StorageFileClientResult::Error) {
        fail_locked(state_io_.error()[0] ? state_io_.error()
                                         : "rebuild_marker_write_failed");
        return ExportStep::Idle;
    }
    if (io_result == StorageFileClientResult::Ready) {
        state_io_.reset();
        pending_rebuild_day_[0] = '\0';
        pending_state_path_[0] = '\0';
        pending_state_bytes_.reset();
        phase_ = pending_done_day_[0] ? WorkPhase::WriteDoneMarker
                                      : WorkPhase::RemoveInflight;
        if (phase_ == WorkPhase::RemoveInflight &&
            !begin_inflight_remove_locked(InflightRemoveAction::ResetBatch)) {
            fail_locked("inflight_remove_prepare_failed");
            return ExportStep::Idle;
        }
        return phase_ == WorkPhase::RemoveInflight ? ExportStep::Waiting
                                                   : ExportStep::Working;
    }

    if (!prepare_rebuild_marker_locked()) {
        fail_locked("rebuild_marker_build_failed");
        return ExportStep::Idle;
    }
    const OperationAdmission admission = state_io_.request_replace(
        pending_state_path_, pending_state_bytes_,
        next_storage_generation_locked());
    if (admission == OperationAdmission::Busy) return ExportStep::Waiting;
    if (admission != OperationAdmission::Accepted) {
        fail_locked("rebuild_marker_write_rejected");
        return ExportStep::Idle;
    }
    return ExportStep::Waiting;
}

bool SleepHqSyncEngine::prepare_done_marker_locked() {
    if (!pending_done_day_[0] ||
        !storage_export_build_done_path(state_dir_, pending_done_day_,
                                        pending_state_path_,
                                        sizeof(pending_state_path_))) {
        return false;
    }

    static constexpr char DONE_MARKER[] = "done\n";
    pending_state_bytes_ = LargeByteBuffer::copy_and_freeze(
        DONE_MARKER, sizeof(DONE_MARKER) - 1);
    return pending_state_bytes_ != nullptr;
}

ExportStep SleepHqSyncEngine::step_write_done_marker_locked() {
    if (!pending_done_day_[0]) {
        if (!begin_inflight_remove_locked(InflightRemoveAction::ResetBatch)) {
            fail_locked("inflight_remove_prepare_failed");
            return ExportStep::Idle;
        }
        return ExportStep::Waiting;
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
        Log::logf(CAT_EXPORT, LOG_INFO,
                  "[SLEEPHQ] DATALOG day complete day=%s\n", pending_done_day_);
        pending_done_day_[0] = '\0';
        pending_state_path_[0] = '\0';
        pending_state_bytes_.reset();
        if (!begin_inflight_remove_locked(InflightRemoveAction::ResetBatch)) {
            fail_locked("inflight_remove_prepare_failed");
            return ExportStep::Idle;
        }
        return ExportStep::Waiting;
    }

    if (!prepare_done_marker_locked()) {
        fail_locked("done_marker_build_failed");
        return ExportStep::Idle;
    }
    const OperationAdmission admission = inventory_session_.replace_receipt(state_io_,
        pending_state_path_, pending_state_bytes_,
        next_storage_generation_locked());
    if (admission == OperationAdmission::Busy) return ExportStep::Waiting;
    if (admission != OperationAdmission::Accepted) {
        fail_locked("done_marker_write_rejected");
        return ExportStep::Idle;
    }
    return ExportStep::Waiting;
}

bool SleepHqSyncEngine::reserve_staged_locked(size_t needed) {
    if (needed <= staged_capacity_) return true;
    size_t next = staged_capacity_ == 0 ? 8 : staged_capacity_ * 2;
    while (next < needed) next *= 2;
    StagedFile *items = static_cast<StagedFile *>(
        Memory::alloc_large(sizeof(StagedFile) * next, false));
    if (!items) {
        Log::logf(CAT_EXPORT, LOG_ERROR,
                  "[SLEEPHQ] staged allocation failed entries=%u bytes=%u\n",
                  static_cast<unsigned>(next),
                  static_cast<unsigned>(sizeof(StagedFile) * next));
        return false;
    }
    for (size_t i = 0; i < next; ++i) new (&items[i]) StagedFile();
    for (size_t i = 0; i < staged_count_; ++i) items[i] = staged_[i];
    if (staged_) Memory::free(staged_);
    staged_ = items;
    staged_capacity_ = next;
    return true;
}

bool SleepHqSyncEngine::add_staged_locked(const char *hash) {
    if (!reserve_staged_locked(staged_count_ + 1)) return false;

    const SleepHqSyncFileState &file = current_file_.state();
    StagedFile &entry = staged_[staged_count_++];
    entry = {};
    copy_cstr(entry.path, sizeof(entry.path), file.path);
    const bool renamed = strcmp(file.name, storage_basename_from_path(file.path)) != 0;
    copy_cstr(entry.upload_name, sizeof(entry.upload_name), renamed ? file.name : "");
    copy_cstr(entry.state_path, sizeof(entry.state_path), file.state_path);
    copy_cstr(entry.content_hash, sizeof(entry.content_hash), hash);
    entry.size = file.size;
    entry.mtime = file.mtime;
    entry.import_id = status_.import_id;
    return true;
}

bool SleepHqSyncEngine::remote_file_cache_contains_locked() const {
    const SleepHqSyncFileState &file = current_file_.state();
    if (!file.name[0] || !file.sleep_path[0] || !file.content_hash[0]) {
        return false;
    }
    return remote_files_.contains(file.name, file.sleep_path,
                                  file.content_hash, file.size);
}

bool SleepHqSyncEngine::remote_file_list_cb(void *ctx,
                                         const SleepHqRemoteFile &file) {
    SleepHqRemoteFileCache *cache =
        static_cast<SleepHqRemoteFileCache *>(ctx);
    return cache && cache->add(file);
}

bool SleepHqSyncEngine::remote_machine_list_cb(void *ctx,
                                            const SleepHqMachine &machine) {
    MachineListContext *lookup = static_cast<MachineListContext *>(ctx);
    if (!lookup || lookup->machine_id || !lookup->serial) return lookup != nullptr;
    if (machine.id && strcmp(machine.serial_number, lookup->serial) == 0) {
        lookup->machine_id = machine.id;
    }
    return true;
}

bool SleepHqSyncEngine::read_local_machine_serial(
    char *out,
    size_t out_size,
    const BackgroundOperationControl &operation,
    char *error,
    size_t error_size) {
    if (!out || out_size == 0) {
        copy_cstr(error, error_size, "bad_serial_buffer");
        return false;
    }
    out[0] = '\0';
    const auto &catalog = inventory_session_.catalog();
    if (!catalog || !stream_port_) {
        copy_cstr(error, error_size, "identification_inventory_missing");
        return false;
    }

    StorageExportInventoryEntryView entry;
    if (!catalog->find_file(SLEEPHQ_IDENTIFICATION_PATH, entry)) {
        return true;
    }
    if (!entry.info.exists || entry.info.is_dir || entry.info.size == 0 ||
        entry.info.size > SLEEPHQ_IDENTIFICATION_JSON_MAX) {
        copy_cstr(error, error_size, "identification_invalid");
        return false;
    }

    const size_t size = static_cast<size_t>(entry.info.size);
    char *json = static_cast<char *>(Memory::alloc_large(size + 1, false));
    if (!json) {
        copy_cstr(error, error_size, "identification_alloc");
        return false;
    }

    StorageStreamReader reader;
    reader.configure(*stream_port_, SLEEPHQ_IDENTIFICATION_PATH,
                     entry.info.size, entry.info.mtime);
    const bool ok = reader.open(operation, error, error_size) &&
        reader.read_exact(reinterpret_cast<uint8_t *>(json), size,
                          operation, error, error_size);
    reader.close(ok);
    if (!ok) {
        Memory::free(json);
        if (!error[0]) {
            copy_cstr(error, error_size, "identification_read");
        }
        return false;
    }
    json[size] = '\0';

    JsonDocument doc;
    DeserializationError parse_error = deserializeJson(doc, json);
    Memory::free(json);
    if (parse_error) {
        copy_cstr(error, error_size, "identification_json");
        return false;
    }

    const char *serial = json_serial_or_empty(doc);
    if (serial && serial[0]) {
        copy_cstr(out, out_size, serial);
    }
    return true;
}

void SleepHqSyncEngine::note_remote_machine_missing_locked() {
    if (remote_reconcile_all_missing_) return;
    remote_reconcile_all_missing_ = true;
    Log::logf(CAT_EXPORT, LOG_INFO,
              "[SLEEPHQ] remote machine missing serial=%s; pending DATALOG days will rebuild\n",
              remote_serial_);
}

bool SleepHqSyncEngine::resolve_pending_datalog_day_locked(
    bool &needs_lookup,
    char *error,
    size_t error_size) {
    needs_lookup = false;
    if (!pending_remote_day_[0]) {
        copy_cstr(error, error_size, "bad_datalog_day");
        return false;
    }

    const auto &inventory = inventory_session_.datalog_day();
    if (!oximetry_source_ && inventory && !strcmp(inventory->loaded_datalog_day(), pending_remote_day_) &&
        *inventory->rejected_submission()) {
        pending_remote_day_[0] = 0;
        pending_remote_day_local_complete_ = false;
        phase_ = WorkPhase::NextFile;
        return export_planner_.resolve_datalog_day_decision(true, error, error_size);
    }

    if (!remote_reconcile_enabled_) {
        const bool resolved = export_planner_.resolve_datalog_day_decision(
            false, error, error_size);
        if (resolved) {
            pending_remote_day_[0] = '\0';
            pending_remote_day_local_complete_ = false;
            phase_ = WorkPhase::NextFile;
        }
        return resolved;
    }
    if (remote_reconcile_all_missing_) {
        return begin_remote_missing_datalog_day_locked(error, error_size);
    }

    needs_lookup = true;
    return true;
}

ExportStep SleepHqSyncEngine::begin_export_work_locked() {
    char planner_error[AC_SLEEPHQ_ERROR_MAX] = {};
    if (!begin_export_planner_locked(planner_error, sizeof(planner_error))) {
        fail_locked(planner_error[0] ? planner_error : "planner_failed");
        return ExportStep::Idle;
    }
    clear_staged_locked();
    status_.import_id = 0;
    inflight_phase_ = InflightPhase::None;
    reset_inflight_reader_locked();
    state_io_.reset();
    phase_ = WorkPhase::LoadInflight;
    return ExportStep::Working;
}

ExportStep SleepHqSyncEngine::import_partial_day_locked(const char *reason, const char *name) {
    char error[AC_SLEEPHQ_ERROR_MAX]{};
    state_batch_.clear();

    if (!export_planner_.resolve_datalog_day_decision(true, error, sizeof(error))) {
        clear_current_file_locked();
        fail_locked(error);
        return ExportStep::Idle;
    }

    Log::logf(CAT_EXPORT, LOG_INFO,
              "[SLEEPHQ] rebuilding day=%s reason=%s%s%s\n",
              pending_remote_day_, reason, name ? " file=" : "", name ? name : "");
    clear_current_file_locked();
    pending_remote_day_[0] = 0;
    pending_remote_day_local_complete_ = false;
    phase_ = WorkPhase::NextFile;
    return ExportStep::Working;
}

ExportStep SleepHqSyncEngine::step_verify_day_files_locked() {
    const auto &day = inventory_session_.datalog_day();
    if (!day || strcmp(day->loaded_datalog_day(), pending_remote_day_)) {
        fail_locked("probe_inventory_missing");
        return ExportStep::Idle;
    }
    probed_inventory_ = day;
    if (!remote_files_.size()) return import_partial_day_locked("no_processed_files");
    if (!day->source_size()) return import_partial_day_locked("no_local_files");
    if (probed_hashes_.empty() && export_planner_.sleep_hq_root_changed()) {
        return import_partial_day_locked("root_metadata_changed");
    }

    if (probed_hashes_.size() == day->source_size()) {
        status_.files_seen += day->source_size();
        status_.files_skipped += day->source_size();
        phase_ = WorkPhase::FlushState;
        return ExportStep::Working;
    }

    StorageExportInventoryEntryView entry;
    char directory[AC_STORAGE_PATH_MAX]{}, name[AC_STORAGE_NAME_MAX]{}, receipt[AC_STORAGE_PATH_MAX]{};
    if (!stream_port_ || !day->entry(probed_hashes_.size(), entry) ||
        !upload_location(false, entry.path, "", directory, name) ||
        !storage_export_build_state_path(state_dir_, entry.path, receipt, sizeof(receipt))) {
        fail_locked("probe_file_invalid");
        return ExportStep::Idle;
    }

    // Publish these receipts together only after every detail matches.
    if (!entry.local_state_complete &&
        !state_batch_.add(receipt, entry.path, entry.info.size, entry.info.mtime)) {
        return import_partial_day_locked("receipt_batch_full", name);
    }

    current_file_.configure(*stream_port_, entry.path, directory, name, receipt,
                            entry.info.size, entry.info.mtime, StorageExportStateWriteMode::Replace, false);
    phase_ = WorkPhase::OpenLocal;
    return ExportStep::Working;
}

ExportStep SleepHqSyncEngine::step_resolve_remote_file_locked() {
    const SleepHqSyncFileState &file = current_file_.state();
    if (!current_file_.has_content_hash()) {
        phase_ = WorkPhase::HashLocalFile;
        return ExportStep::Working;
    }

    if (StagedFile *entry = find_staged_locked(file.path)) {
        const bool unchanged = strcmp(entry->content_hash, file.content_hash) == 0;
        if (unchanged) {
            entry->size = file.size;
            entry->mtime = file.mtime;
            status_.files_skipped++;
        } else if (!defer_current_file_locked()) {
            fail_locked("deferred_alloc");
            return ExportStep::Idle;
        }
        clear_current_file_locked();
        if (unchanged) {
            if (!prepare_inflight_write_locked(InflightPhase::Uploading,
                                               WorkPhase::NextFile)) {
                fail_locked("inflight_write_failed");
                return ExportStep::Idle;
            }
        } else {
            phase_ = WorkPhase::NextFile;
        }
        return ExportStep::Working;
    }

    if (oximetry_source_) {
        if (!add_staged_locked(file.content_hash) ||
            !prepare_inflight_write_locked(InflightPhase::Uploading, WorkPhase::UploadFile)) {
            fail_locked("inflight_prepare_failed");
            return ExportStep::Idle;
        }
        return ExportStep::Working;
    }

    if (file.attach_by_hash || remote_file_cache_contains_locked()) {
        current_file_.set_attach_by_hash(true);
        phase_ = WorkPhase::UploadFile;
        return ExportStep::Working;
    }

    if (strncmp(file.sleep_path, "./DATALOG/", 10) != 0) {
        phase_ = WorkPhase::UploadFile;
        return ExportStep::Working;
    }

    if (strcmp(remote_file_prefix_, file.sleep_path) != 0) {
        clear_remote_files_locked();
        copy_cstr(remote_file_prefix_, sizeof(remote_file_prefix_),
                  file.sleep_path);
    }
    if (!remote_file_cache_complete_ && !remote_file_lookup_failed_) {
        phase_ = WorkPhase::FetchRemoteFiles;
        return ExportStep::Working;
    }

    phase_ = WorkPhase::UploadFile;
    return ExportStep::Working;
}

bool SleepHqSyncEngine::operation_abort_cb(void *ctx) {
    SleepHqSyncEngine *job = static_cast<SleepHqSyncEngine *>(ctx);
    return !job || job->abort_requested_.load() ||
           job->runtime_blocked_.load();
}

BackgroundOperationControl SleepHqSyncEngine::operation_control(
    uint32_t timeout_ms) const {
    BackgroundOperationControl operation;
    operation.started_ms = millis();
    operation.timeout_ms = timeout_ms;
    operation.should_abort = &SleepHqSyncEngine::operation_abort_cb;
    operation.ctx = const_cast<SleepHqSyncEngine *>(this);
    return operation;
}

void SleepHqSyncEngine::request_operation_abort() {
    bool expected = false;
    if (abort_requested_.compare_exchange_strong(expected, true)) {
        operation_generation_.fetch_add(1);
    }
}

ExportStep SleepHqSyncEngine::step_wait_import_locked() {
    const uint32_t now = nonzero_millis(millis());
    if (import_poll_due_ms_ != 0 &&
        static_cast<int32_t>(now - import_poll_due_ms_) < 0) {
        return ExportStep::Waiting;
    }
    phase_ = WorkPhase::FetchImport;
    return ExportStep::Working;
}

bool SleepHqSyncEngine::phase_has_blocking_io(WorkPhase phase) {
    switch (phase) {
        case WorkPhase::Connect:
        case WorkPhase::ReadIdentification:
        case WorkPhase::FindRemoteMachine:
        case WorkPhase::ResolveDatalogDay:
        case WorkPhase::CreateImport:
        case WorkPhase::OpenLocal:
        case WorkPhase::HashLocalFile:
        case WorkPhase::FetchRemoteFiles:
        case WorkPhase::FetchImportFiles:
        case WorkPhase::UploadFile:
        case WorkPhase::ProcessImport:
        case WorkPhase::FetchImport:
            return true;

        case WorkPhase::Idle:
        case WorkPhase::LoadInventory:
        case WorkPhase::LoadDatalogDay:
        case WorkPhase::LoadInflight:
        case WorkPhase::FingerprintDay:
        case WorkPhase::WriteRejection:
        case WorkPhase::VerifyDayFiles:
        case WorkPhase::NextFile:
        case WorkPhase::ReadRebuildMarker:
        case WorkPhase::ResolveRemoteFile:
        case WorkPhase::WaitImport:
        case WorkPhase::WriteInflight:
        case WorkPhase::ValidateStaged:
        case WorkPhase::FlushState:
        case WorkPhase::WriteRebuildMarker:
        case WorkPhase::WriteDoneMarker:
        case WorkPhase::RemoveInflight:
        case WorkPhase::Finish:
            return false;
    }
    return false;
}

void SleepHqSyncEngine::execute_blocking_phase(WorkPhase phase,
                                            BlockingResult &result) {
    BackgroundOperationControl operation =
        operation_control(SLEEPHQ_API_OPERATION_TIMEOUT_MS);

    switch (phase) {
        case WorkPhase::ReadIdentification:
            result.ok = read_local_machine_serial(
                result.serial,
                sizeof(result.serial),
                operation,
                result.error,
                sizeof(result.error));
            return;

        case WorkPhase::Connect: {
            if (!client_.configure(client_config_from_snapshot(config_))) {
                copy_cstr(result.error,
                          sizeof(result.error),
                          "not_configured");
                return;
            }

            result.team_id =
                current_run_kind_ == RunKind::Check ? 0 : status_.team_id;
            if (result.team_id == 0 &&
                !client_.resolve_team_id(result.team_id, &operation)) {
                copy_cstr(result.error,
                          sizeof(result.error),
                          client_.last_error());
                return;
            }
            result.ok = result.team_id != 0;
            if (result.ok && current_run_kind_ == RunKind::Check) {
                try {
                    auto masks = std::make_shared<SleepHqMasks>();
                    if (!client_.list_masks(result.team_id, masks->entries,
                                             &operation)) {
                        SleepHqMaskList().swap(masks->entries);
                        copy_cstr(masks->error, sizeof(masks->error),
                                  client_.last_error());
                    }
                    result.masks = std::move(masks);
                } catch (const std::bad_alloc &) {
                    copy_cstr(result.error, sizeof(result.error),
                              "mask_list_alloc");
                }
            }
            if (!result.ok) {
                copy_cstr(result.error,
                          sizeof(result.error),
                          "team_id_missing");
            }
            return;
        }

        case WorkPhase::FindRemoteMachine: {
            if (!remote_reconcile_enabled_ || !remote_serial_[0] ||
                remote_machine_id_ || remote_reconcile_all_missing_ ||
                remote_machine_pages_loaded_ >=
                    SLEEPHQ_REMOTE_MACHINE_PAGE_LIMIT) {
                result.ok = true;
                return;
            }

            MachineListContext lookup;
            lookup.serial = remote_serial_;
            result.performed = true;
            result.ok = client_.list_team_machines(
                status_.team_id,
                remote_machine_next_page_,
                SLEEPHQ_REMOTE_MACHINE_PER_PAGE,
                &SleepHqSyncEngine::remote_machine_list_cb,
                &lookup,
                result.count,
                result.has_more,
                &operation);
            result.machine_id = lookup.machine_id;
            if (!result.ok) {
                copy_cstr(result.error,
                          sizeof(result.error),
                          client_.last_error());
                result.retryable = sleep_hq_error_retryable(result.error);
            }
            return;
        }

        case WorkPhase::ResolveDatalogDay: {
            char iso_date[11] = {};
            if (!datalog_day_to_iso_date(pending_remote_day_,
                                         iso_date,
                                         sizeof(iso_date))) {
                copy_cstr(result.error,
                          sizeof(result.error),
                          "bad_datalog_day");
                return;
            }

            SleepHqMachineDate remote_date;
            result.performed = true;
            if (client_.get_machine_date(remote_machine_id_,
                                         iso_date,
                                         remote_date,
                                         &operation)) {
                result.ok = true;
                result.remote_date_exists = remote_date.id != 0;
                return;
            }

            copy_cstr(result.error,
                      sizeof(result.error),
                      client_.last_error());
            if (strcmp(result.error, "http_404") == 0) {
                result.ok = true;
                return;
            }
            result.retryable = sleep_hq_error_retryable(result.error);
            return;
        }

        case WorkPhase::CreateImport: {
            result.performed = true;
            // Recovery and replanning may reach an older, unfinished night.
            const auto &catalog = inventory_session_.catalog();
            const auto &day = inventory_session_.datalog_day();
            const char *mask_id =
                current_run_kind_ == RunKind::PostTherapySync &&
                        !followup_active_ && catalog && day &&
                        strcmp(day->loaded_datalog_day(),
                               catalog->latest_datalog_day()) == 0
                    ? config_.mask_id : nullptr;

            result.ok = client_.create_import(status_.team_id,
                                               mask_id,
                                               result.import,
                                               &operation,
                                               current_run_kind_ == RunKind::Oximetry);
            if (!result.ok) {
                copy_cstr(result.error,
                          sizeof(result.error),
                          client_.last_error());
            }
            return;
        }

        case WorkPhase::OpenLocal: {
            result.ok = current_file_.open(operation,
                                           result.error,
                                           sizeof(result.error));
            if (result.ok && ring_header_check_) {
                char bytes[OximetryCsv::MaxHeader];
                const size_t length = std::min<uint64_t>(sizeof(bytes), current_file_.state().size);
                size_t read = 0;
                SleepHqSyncFile::UploadReader reader(current_file_, operation);
                result.ok = reader.read(reinterpret_cast<uint8_t *>(bytes), length, read);
                OximetryCsv::Header header;
                const auto &r = *ring_header_check_;
                result.csv_ready = result.ok && OximetryCsv::parse_header(
                    {bytes, read}, r.source, r.id, header);
                current_file_.close();
            }
            if (!result.ok) {
                if (!result.error[0]) {
                    copy_cstr(result.error,
                              sizeof(result.error),
                              "local_open_failed");
                }
            }
            return;
        }

        case WorkPhase::HashLocalFile:
            result.ok = current_file_.compute_content_hash(
                result.content_hash,
                sizeof(result.content_hash),
                operation,
                result.error,
                sizeof(result.error));
            if (!result.ok) {
                if (!result.error[0]) {
                    copy_cstr(result.error,
                              sizeof(result.error),
                              "hash_failed");
                }
            }
            return;

        case WorkPhase::FetchRemoteFiles: {
            struct DayPage {
                const char *directory;
                SleepHqRemoteFileCache &files;
            } page{remote_file_prefix_, result.remote_files};

            auto collect = [](void *ctx, const SleepHqRemoteFile &file) {
                auto &page = *static_cast<DayPage *>(ctx);
                const char *path = file.path;
                if (!strncmp(path, "./", 2)) ++path;
                if (*path == '/') ++path;
                if (strcasecmp(path, page.directory + 2)) return true;

                SleepHqRemoteFile matched = file;
                copy_cstr(matched.path, sizeof(matched.path), page.directory);
                return page.files.add(matched);
            };

            result.performed = true;
            result.ok = client_.list_processed_day_files(
                status_.team_id,
                remote_file_prefix_ + 2, // SleepHQ expects DATALOG/YYYYMMDD/ here.
                remote_file_next_page_,
                SLEEPHQ_REMOTE_FILE_PER_PAGE,
                collect, &page,
                result.count,
                result.has_more,
                &operation);
            if (!result.ok) {
                copy_cstr(result.error,
                          sizeof(result.error),
                          client_.last_error());
            }
            return;
        }

        case WorkPhase::FetchImportFiles:
            result.performed = true;
            result.ok = client_.list_import_files(
                status_.import_id, import_file_next_page_,
                SLEEPHQ_REMOTE_FILE_PER_PAGE,
                &SleepHqSyncEngine::remote_file_list_cb,
                &result.remote_files, result.count, result.has_more, &operation);
            if (!result.ok) {
                copy_cstr(result.error, sizeof(result.error),
                          client_.last_error());
            }
            return;

        case WorkPhase::UploadFile: {
            const SleepHqSyncFileState &file = current_file_.state();
            SleepHqSyncFile::UploadReader upload_reader(current_file_,
                                                         operation);
            bool attached = false;
            bool stream_ready = false;
            operation.timeout_ms = sleep_hq_upload_timeout_ms(file.size);
            operation.started_ms = millis();

            if (file.attach_by_hash) {
                SleepHqAttachRequest attach;
                attach.import_id = status_.import_id;
                attach.name = file.name;
                attach.path = file.sleep_path;
                attach.content_hash = file.content_hash;
                if (client_.attach_file(attach, result.upload, &operation)) {
                    attached = true;
                }
            }

            if (!attached) {
                stream_ready = upload_reader.open();
                if (!stream_ready) {
                    copy_cstr(result.error,
                              sizeof(result.error),
                              "local_stream_open_failed");
                    return;
                }

                SleepHqUploadRequest request;
                request.import_id = status_.import_id;
                request.name = file.name;
                request.path = file.sleep_path;
                request.content_hash = file.content_hash[0]
                    ? file.content_hash
                    : nullptr;
                request.size = file.size;
                request.read = &SleepHqSyncFile::UploadReader::read_callback;
                request.reset = &SleepHqSyncFile::UploadReader::reset_callback;
                request.ctx = &upload_reader;
                request.operation = &operation;
                if (!client_.upload_file(request, result.upload)) {
                    copy_cstr(result.error,
                              sizeof(result.error),
                              client_.last_error());
                    return;
                }
            }

            current_file_.close(!attached);
            result.ok = true;
            return;
        }

        case WorkPhase::ProcessImport:
            result.performed = true;
            result.ok = client_.process_import(status_.import_id,
                                               nullptr,
                                               &operation);
            if (!result.ok) {
                copy_cstr(result.error,
                          sizeof(result.error),
                          client_.last_error());
            }
            return;

        case WorkPhase::FetchImport:
            result.performed = true;
            result.ok = client_.get_import(status_.import_id,
                                           result.import,
                                           &operation);
            if (!result.ok) {
                copy_cstr(result.error,
                          sizeof(result.error),
                          client_.last_error());
            }
            return;

        case WorkPhase::Idle:
        case WorkPhase::LoadInventory:
        case WorkPhase::LoadDatalogDay:
        case WorkPhase::LoadInflight:
        case WorkPhase::FingerprintDay:
        case WorkPhase::WriteRejection:
        case WorkPhase::VerifyDayFiles:
        case WorkPhase::NextFile:
        case WorkPhase::ReadRebuildMarker:
        case WorkPhase::ResolveRemoteFile:
        case WorkPhase::WaitImport:
        case WorkPhase::WriteInflight:
        case WorkPhase::ValidateStaged:
        case WorkPhase::FlushState:
        case WorkPhase::WriteRebuildMarker:
        case WorkPhase::WriteDoneMarker:
        case WorkPhase::RemoveInflight:
        case WorkPhase::Finish:
            copy_cstr(result.error,
                      sizeof(result.error),
                      "invalid_blocking_phase");
            return;
    }
}

ExportStep SleepHqSyncEngine::publish_blocking_phase_locked(
    WorkPhase phase,
    BlockingResult &result) {
    if (status_.state != SleepHqSyncState::Working || phase_ != phase) {
        current_file_.close(false);
        client_.disconnect();
        return ExportStep::Idle;
    }

    if (!background_operation_result_current(
            result.operation_generation,
            operation_generation_.load(),
            abort_requested_.load()) ||
        pending_config_valid_ ||
        runtime_blocked_.load() ||
        !network_available_.load()) {
        current_file_.close(false);
        fail_locked("preempted");
        apply_pending_config_locked();
        return status_.pending ? ExportStep::Waiting : ExportStep::Idle;
    }

    if (phase == WorkPhase::FetchRemoteFiles &&
        (!result.ok || !remote_files_.merge_from(result.remote_files))) {
        remote_files_.clear();
        remote_file_lookup_failed_ = true;
        if (*pending_remote_day_ && !strcmp(pending_remote_day_, pending_rebuild_day_)) {
            Log::logf(CAT_EXPORT, LOG_WARN,
                      "[SLEEPHQ] rebuilt day verification deferred day=%s error=%s\n",
                      pending_remote_day_, result.ok ? "cache_alloc" : result.error);
            export_planner_.skip_pending_datalog_day();
            pending_remote_day_[0] = pending_rebuild_day_[0] = 0;
            pending_remote_day_local_complete_ = false;
            clear_remote_files_locked();
            phase_ = WorkPhase::NextFile;
            return ExportStep::Working;
        }

        Log::logf(CAT_EXPORT, LOG_WARN,
                  "[SLEEPHQ] remote file lookup skipped; uploading local file: %s\n",
                  result.ok ? "cache_alloc" : result.error);

        if (*pending_remote_day_) return import_partial_day_locked("remote_lookup_failed");
        phase_ = WorkPhase::UploadFile;
        return ExportStep::Working;
    }

    if (!result.ok) {
        current_file_.close(false);
        if (phase == WorkPhase::ReadIdentification) {
            Log::logf(CAT_EXPORT,
                      LOG_WARN,
                      "[SLEEPHQ] remote reconcile disabled: %s\n",
                      result.error[0]
                          ? result.error
                          : "identification_failed");
            remote_reconcile_enabled_ = false;
            remote_serial_[0] = '\0';
            phase_ = WorkPhase::FindRemoteMachine;
            return ExportStep::Working;
        }
        if (phase == WorkPhase::FindRemoteMachine && result.retryable) {
            Log::logf(CAT_EXPORT,
                      LOG_WARN,
                      "[SLEEPHQ] remote machine lookup skipped: %s\n",
                      result.error[0] ? result.error : "machine_list_failed");
            remote_reconcile_enabled_ = false;
            return begin_export_work_locked();
        }

        if (phase == WorkPhase::ResolveDatalogDay && result.retryable) {
            Log::logf(CAT_EXPORT,
                      LOG_DEBUG,
                      "[SLEEPHQ] remote machine-date lookup skipped day=%s error=%s\n",
                      pending_remote_day_,
                      result.error[0]
                          ? result.error
                          : "machine_date_lookup_failed");
            char planner_error[AC_SLEEPHQ_ERROR_MAX] = {};
            if (!export_planner_.resolve_datalog_day_decision(
                    false,
                    planner_error,
                    sizeof(planner_error))) {
                fail_locked(planner_error[0]
                                ? planner_error
                                : "planner_decision_failed");
                return ExportStep::Idle;
            }
            pending_remote_day_[0] = '\0';
            pending_remote_day_local_complete_ = false;
            phase_ = WorkPhase::NextFile;
            return ExportStep::Working;
        }

        if (phase == WorkPhase::FetchImport && resuming_import_ &&
            strcmp(result.error, "http_404") == 0) {
            resuming_import_ = false;
            deferred_files_.clear();
            if (!begin_inflight_remove_locked(
                    InflightRemoveAction::ResumeExport)) {
                fail_locked("inflight_remove_prepare_failed");
                return ExportStep::Idle;
            }
            return ExportStep::Waiting;
        }
        fail_locked(result.error[0] ? result.error : "network_io_failed");
        return ExportStep::Idle;
    }

    switch (phase) {
        case WorkPhase::ReadIdentification:
            if (!result.serial[0]) {
                Log::logf(
                    CAT_EXPORT,
                    LOG_WARN,
                    "[SLEEPHQ] remote reconcile disabled: identification serial missing\n");
                remote_reconcile_enabled_ = false;
            } else {
                copy_cstr(remote_serial_, sizeof(remote_serial_),
                          result.serial);
                remote_reconcile_enabled_ = true;
            }
            phase_ = WorkPhase::FindRemoteMachine;
            return ExportStep::Working;

        case WorkPhase::Connect: {
            status_.team_id = result.team_id;
            if (current_run_kind_ == RunKind::Check) {
                status_.masks = result.masks;
                const char *mask_error = result.masks
                    ? result.masks->error : result.error;
                if (mask_error[0]) {
                    Log::logf(CAT_EXPORT, LOG_WARN,
                              "[SLEEPHQ] mask list unavailable error=%s\n",
                              mask_error);
                }

                finish_check_locked(result.team_id);
                return ExportStep::Idle;
            }
            if (!build_endpoint_state_dir_locked(result.team_id,
                                                 state_dir_,
                                                 sizeof(state_dir_))) {
                fail_locked("state_path_failed");
                return ExportStep::Idle;
            }

            phase_ = WorkPhase::LoadInventory;
            return ExportStep::Working;
        }

        case WorkPhase::FindRemoteMachine:
            if (!result.performed) {
                if (remote_reconcile_enabled_ && remote_serial_[0] &&
                    !remote_machine_id_ && !remote_reconcile_all_missing_ &&
                    remote_machine_pages_loaded_ >=
                        SLEEPHQ_REMOTE_MACHINE_PAGE_LIMIT) {
                    note_remote_machine_missing_locked();
                }
                return begin_export_work_locked();
            }

            remote_machine_pages_loaded_++;
            remote_machine_next_page_++;
            if (result.machine_id) {
                remote_machine_id_ = result.machine_id;
                Log::logf(CAT_EXPORT,
                          LOG_DEBUG,
                          "[SLEEPHQ] remote machine matched serial=%s id=%lu\n",
                          remote_serial_,
                          static_cast<unsigned long>(remote_machine_id_));
                return begin_export_work_locked();
            }
            if (!result.has_more ||
                remote_machine_pages_loaded_ >=
                    SLEEPHQ_REMOTE_MACHINE_PAGE_LIMIT) {
                note_remote_machine_missing_locked();
                return begin_export_work_locked();
            }
            return ExportStep::Working;

        case WorkPhase::ResolveDatalogDay: {
            char error[AC_SLEEPHQ_ERROR_MAX] = {};
            if (!result.remote_date_exists) {
                if (!begin_remote_missing_datalog_day_locked(
                        error, sizeof(error))) {
                    fail_locked(error[0] ? error
                                         : "remote_date_decision_failed");
                    return ExportStep::Idle;
                }
                return phase_ == WorkPhase::ReadRebuildMarker
                    ? ExportStep::Waiting
                    : ExportStep::Working;
            }
            if (!status_.import_id && !followup_active_ &&
                (!pending_remote_day_local_complete_ || *current_datalog_day_filter_)) {
                if (!begin_day_file_verification_locked(error, sizeof(error))) {
                    fail_locked(error);
                    return ExportStep::Idle;
                }
                return ExportStep::Working;
            }
            if (!export_planner_.resolve_datalog_day_decision(
                    false, error, sizeof(error))) {
                fail_locked(error[0] ? error : "planner_decision_failed");
                return ExportStep::Idle;
            }
            pending_remote_day_[0] = '\0';
            pending_remote_day_local_complete_ = false;
            phase_ = WorkPhase::NextFile;
            return ExportStep::Working;
        }

        case WorkPhase::CreateImport:
            if (!result.import.id) {
                fail_locked("import_id_missing");
                return ExportStep::Idle;
            }
            status_.import_id = result.import.id;
            if (!prepare_inflight_write_locked(InflightPhase::Uploading,
                                               WorkPhase::OpenLocal)) {
                fail_locked("inflight_write_failed");
                return ExportStep::Idle;
            }
            return ExportStep::Working;

        case WorkPhase::OpenLocal:
            if (ring_header_check_) {
                if (result.csv_ready) oximetry_plan_.inspect(current_file_.state().path, false);
                ring_header_check_ = nullptr;
                clear_current_file_locked();
                phase_ = WorkPhase::NextFile;
                return ExportStep::Working;
            }
            phase_ = validating_staged_hash_ || *pending_remote_day_ || *first_submission_file_.datalog_day
                ? WorkPhase::HashLocalFile : WorkPhase::ResolveRemoteFile;
            return ExportStep::Working;

        case WorkPhase::HashLocalFile:
            if (*first_submission_file_.datalog_day) {
                FileHash hash{};
                copy_cstr(hash.data(), hash.size(), result.content_hash);
                try {
                    probed_hashes_.push_back(hash);
                } catch (const std::bad_alloc &) {
                    fail_locked("fingerprint_alloc");
                    return ExportStep::Idle;
                }
                fingerprint_ += night_file_digest(current_file_.state().path, result.content_hash);
                ++fingerprint_index_;
                clear_current_file_locked();
                phase_ = WorkPhase::FingerprintDay;
                return ExportStep::Working;
            }
            if (validating_staged_hash_) {
                accept_staged_hash_locked(result.content_hash);
                return ExportStep::Working;
            }
            current_file_.set_content_hash(result.content_hash);
            if (*pending_remote_day_) {
                FileHash hash{};
                copy_cstr(hash.data(), hash.size(), result.content_hash);
                try {
                    probed_hashes_.push_back(hash);
                } catch (const std::bad_alloc &) {
                    return import_partial_day_locked("hash_cache_alloc_failed", current_file_.state().name);
                }

                if (!remote_file_cache_contains_locked()) {
                    const auto &file = current_file_.state();
                    const char *reason = "remote_file_missing";
                    SleepHqRemoteFile remote{};
                    for (size_t i = 0; remote_files_.get(i, remote); ++i) {
                        if (strcmp(remote.name, file.name) || strcmp(remote.path, file.sleep_path)) continue;
                        reason = "remote_file_size_changed";
                        if (remote.size == file.size) {
                            reason = "remote_file_hash_changed";
                            break;
                        }
                    }
                    return import_partial_day_locked(reason, file.name);
                }

                clear_current_file_locked();
                phase_ = WorkPhase::VerifyDayFiles;
                return ExportStep::Working;
            }
            phase_ = WorkPhase::ResolveRemoteFile;
            return ExportStep::Working;

        case WorkPhase::FetchRemoteFiles:
            remote_file_next_page_++;
            remote_file_cache_complete_ = !result.has_more;
            Log::logf(CAT_EXPORT,
                      LOG_DEBUG,
                      "[SLEEPHQ] remote file page loaded page=%lu count=%u total=%u "
                      "complete=%u\n",
                      static_cast<unsigned long>(remote_file_next_page_ - 1),
                      static_cast<unsigned>(result.count),
                      static_cast<unsigned>(remote_files_.size()),
                      remote_file_cache_complete_ ? 1U : 0U);
            if (*pending_remote_day_) {
                phase_ = result.has_more ? WorkPhase::FetchRemoteFiles : WorkPhase::VerifyDayFiles;
            } else {
                phase_ = WorkPhase::ResolveRemoteFile;
            }
            return ExportStep::Working;

        case WorkPhase::FetchImportFiles:
            if (!merge_import_files_locked(result.remote_files)) {
                fail_locked("import_file_reconcile_failed");
                return ExportStep::Idle;
            }
            import_file_next_page_++;
            if (result.has_more) return ExportStep::Working;

            // The remote list, not a possibly interrupted local write, is
            // authoritative for what this import actually contains.
            for (size_t i = 0; i < staged_count_;) {
                if (staged_[i].remote_present) {
                    ++i;
                } else {
                    staged_[i] = staged_[--staged_count_];
                }
            }
            resuming_import_ = false;
            staged_validation_index_ = 0;
            if (oximetry_source_ && oximetry_plan_.collecting() &&
                resumed_import_accepts_files_ && staged_count_) {
                // Reserve the accepted recordings during selection across sources.
                // The upload pass reopens this journal even if nothing else is eligible.
                for (size_t i = 0; i < staged_count_; ++i)
                    oximetry_plan_.inspect(staged_[i].path, true);

                oximetry_plan_.resume_source_on_upload();
                replan_after_import_ = false;
                complete_import_batch_reset_locked();
                return ExportStep::Working;
            }
            if (!prepare_inflight_write_locked(
                    resumed_import_accepts_files_ ? InflightPhase::Uploading
                                                  : InflightPhase::Processing,
                    resumed_import_complete_ ? WorkPhase::ValidateStaged
                        : resumed_import_accepts_files_ ? WorkPhase::NextFile
                                                        : WorkPhase::WaitImport)) {
                fail_locked("inflight_write_failed");
                return ExportStep::Idle;
            }
            return ExportStep::Working;

        case WorkPhase::UploadFile:
            if (!oximetry_source_ && !add_staged_locked(result.upload.content_hash)) {
                fail_locked("staged_alloc");
                return ExportStep::Idle;
            }
            status_.bytes_uploaded += result.upload.bytes;
            status_.files_uploaded++;
            clear_current_file_locked();
            if (oximetry_source_) {
                phase_ = WorkPhase::NextFile;
                return ExportStep::Working;
            }
            if (!prepare_inflight_write_locked(InflightPhase::Uploading,
                                               WorkPhase::NextFile)) {
                fail_locked("inflight_write_failed");
                return ExportStep::Idle;
            }
            return ExportStep::Working;

        case WorkPhase::ProcessImport:
            import_process_started_ms_ = nonzero_millis(millis());
            import_poll_due_ms_ = import_process_started_ms_;
            status_.import_status[0] = '\0';
            if (!prepare_inflight_write_locked(InflightPhase::Processing,
                                               WorkPhase::WaitImport)) {
                fail_locked("inflight_write_failed");
                return ExportStep::Idle;
            }
            return ExportStep::Working;

        case WorkPhase::FetchImport: {
            const uint32_t now = nonzero_millis(millis());
            char previous_status[AC_SLEEPHQ_STATUS_MAX] = {};
            copy_cstr(previous_status,
                      sizeof(previous_status),
                      status_.import_status);
            copy_cstr(status_.import_status,
                      sizeof(status_.import_status),
                      result.import.status);
            if (result.import.id) status_.import_id = result.import.id;
            status_.updated_ms = now;

            const auto kind = sleephq_classify_import_status(result.import.status);
            if (resuming_import_ && kind != SleepHqImportStatusKind::Failure) {
                resumed_import_accepts_files_ = result.import.accepts_files;
                resumed_import_complete_ = kind == SleepHqImportStatusKind::Success;
                phase_ = WorkPhase::FetchImportFiles;
                return ExportStep::Working;
            }

            switch (kind) {
                case SleepHqImportStatusKind::Success:
                    staged_validation_index_ = 0;
                    phase_ = WorkPhase::ValidateStaged;
                    return ExportStep::Working;
                case SleepHqImportStatusKind::Failure:
                    if (!oximetry_source_ && !*submission_key_ && identify_submission_day_locked()) {
                        // A v2 journal identifies submitted files but did not record firmware.
                        uint64_t digest = 0;
                        for (size_t i = 0; i < staged_count_; ++i) {
                            char day[9]{};
                            if (storage_export_datalog_day_from_descendant(staged_[i].path, day, sizeof(day)))
                                digest += night_file_digest(staged_[i].path, staged_[i].content_hash);
                        }
                        snprintf(submission_key_, sizeof(submission_key_), "%016llx/unknown-v2",
                                 static_cast<unsigned long long>(digest));
                    }

                    if (*submission_key_) {
                        pending_state_bytes_.reset();
                        rejection_reason_ = std::move(result.import.failed_reason);
                        if (!queue_datalog_day_load_locked(submission_day_, WorkPhase::WriteRejection)) {
                            fail_locked("rejection_inventory_missing");
                            return ExportStep::Idle;
                        }
                        return ExportStep::Working;
                    }
                    if (!begin_inflight_remove_locked(
                            InflightRemoveAction::Fail,
                            !result.import.failed_reason.empty()
                                ? result.import.failed_reason.c_str()
                                : "import_failed")) {
                        fail_locked("inflight_remove_prepare_failed");
                        return ExportStep::Idle;
                    }
                    return ExportStep::Waiting;
                case SleepHqImportStatusKind::Unknown:
                    if (strcmp(previous_status, result.import.status) != 0) {
                        Log::logf(
                            CAT_EXPORT,
                            LOG_WARN,
                            "[SLEEPHQ] unknown import status treated as transient: %s\n",
                            result.import.status[0]
                                ? result.import.status
                                : "<empty>");
                    }
                    break;
                case SleepHqImportStatusKind::Transient:
                    break;
            }

            if (import_process_started_ms_ == 0 ||
                static_cast<uint32_t>(now - import_process_started_ms_) >=
                    SLEEPHQ_IMPORT_POLL_TIMEOUT_MS) {
                fail_locked("import_process_timeout");
                return ExportStep::Idle;
            }
            import_poll_due_ms_ = now + SLEEPHQ_IMPORT_POLL_INTERVAL_MS;
            phase_ = WorkPhase::WaitImport;
            return ExportStep::Waiting;
        }

        case WorkPhase::Idle:
        case WorkPhase::LoadInventory:
        case WorkPhase::LoadDatalogDay:
        case WorkPhase::LoadInflight:
        case WorkPhase::FingerprintDay:
        case WorkPhase::WriteRejection:
        case WorkPhase::VerifyDayFiles:
        case WorkPhase::NextFile:
        case WorkPhase::ReadRebuildMarker:
        case WorkPhase::ResolveRemoteFile:
        case WorkPhase::WaitImport:
        case WorkPhase::WriteInflight:
        case WorkPhase::ValidateStaged:
        case WorkPhase::FlushState:
        case WorkPhase::WriteRebuildMarker:
        case WorkPhase::WriteDoneMarker:
        case WorkPhase::RemoveInflight:
        case WorkPhase::Finish:
            fail_locked("invalid_blocking_phase");
            return ExportStep::Idle;
    }
    return ExportStep::Idle;
}

ExportStep SleepHqSyncEngine::step_work_phase_locked() {
    switch (phase_) {
        case WorkPhase::Idle:
            phase_ = WorkPhase::Connect;
            return ExportStep::Working;

        case WorkPhase::LoadInventory:
            return step_load_inventory_locked();

        case WorkPhase::LoadDatalogDay:
            return step_load_datalog_day_locked();

        case WorkPhase::LoadInflight:
            return step_load_inflight_locked();

        case WorkPhase::Connect:
        case WorkPhase::ReadIdentification:
        case WorkPhase::FindRemoteMachine:
        case WorkPhase::ResolveDatalogDay:
        case WorkPhase::CreateImport:
        case WorkPhase::OpenLocal:
        case WorkPhase::HashLocalFile:
        case WorkPhase::FetchRemoteFiles:
        case WorkPhase::FetchImportFiles:
        case WorkPhase::UploadFile:
        case WorkPhase::ProcessImport:
        case WorkPhase::FetchImport:
            return ExportStep::Waiting;
        case WorkPhase::FingerprintDay:
            return step_fingerprint_day_locked();
        case WorkPhase::WriteRejection:
            return step_write_rejection_locked();
        case WorkPhase::VerifyDayFiles:
            return step_verify_day_files_locked();
        case WorkPhase::NextFile:
            return next_file_locked() ? ExportStep::Working : ExportStep::Idle;
        case WorkPhase::ReadRebuildMarker:
            return step_read_rebuild_marker_locked();
        case WorkPhase::ResolveRemoteFile:
            return step_resolve_remote_file_locked();
        case WorkPhase::WaitImport:
            return step_wait_import_locked();
        case WorkPhase::WriteInflight:
            return step_write_inflight_locked();
        case WorkPhase::ValidateStaged:
            return step_validate_staged_locked();
        case WorkPhase::FlushState:
            return step_flush_state_locked();
        case WorkPhase::WriteRebuildMarker:
            return step_write_rebuild_marker_locked();
        case WorkPhase::WriteDoneMarker:
            return step_write_done_marker_locked();
        case WorkPhase::RemoveInflight:
            return step_remove_inflight_locked();
        case WorkPhase::Finish:
            return finish_import_or_sync_locked();
    }
    return ExportStep::Idle;
}

ExportStep SleepHqSyncEngine::step() {
    if (!lock(20)) return ExportStep::Waiting;
    const uint32_t now = nonzero_millis(millis());
    apply_pending_config_locked();
    if (cancel_post_therapy_locked()) {
        unlock();
        return ExportStep::Idle;
    }
    queue_retry_locked(now);
    if (abort_requested_.load() &&
        status_.state == SleepHqSyncState::Working) {
        fail_locked("preempted");
        unlock();
        return ExportStep::Idle;
    }
    if (status_.pending && phase_ == WorkPhase::Idle) {
        const StorageWorkloadSnapshot storage =
            StorageService::workload_snapshot();
        if (!storage.valid || storage.maintenance_active) {
            unlock();
            return ExportStep::Waiting;
        }
        if (!begin_run_locked(now)) {
            unlock();
            return status_.pending ? ExportStep::Waiting : ExportStep::Idle;
        }
    }
    if (status_.state != SleepHqSyncState::Working) {
        unlock();
        return ExportStep::Idle;
    }

    const WorkPhase phase = phase_;
    if (!phase_has_blocking_io(phase)) {
        const ExportStep result = step_work_phase_locked();
        unlock();
        return result;
    }

    const uint32_t operation_generation = operation_generation_.load();
    unlock();

    blocking_result_.reset();
    execute_blocking_phase(phase, blocking_result_);
    blocking_result_.operation_generation = operation_generation;

    if (!lock_ || xSemaphoreTake(lock_, portMAX_DELAY) != pdTRUE) {
        blocking_result_.reset();
        current_file_.close(false);
        client_.disconnect();
        Log::logf(CAT_EXPORT,
                  LOG_ERROR,
                  "[SLEEPHQ] state publish lock unavailable phase=%u\n",
                  static_cast<unsigned>(phase));
        return ExportStep::Idle;
    }
    const ExportStep result =
        publish_blocking_phase_locked(phase, blocking_result_);
    blocking_result_.reset();
    unlock();
    return result;
}

SleepHqSyncStatus SleepHqSyncEngine::status() const {
    SleepHqSyncStatus out;
    if (lock(20)) {
        out = status_;
        out.rejected_days = rejected_days_.size();
        out.first_rejected_day = rejected_days_.empty() ? 0 : rejected_days_.front();
        out.retry_due_ms = retry_due_ms_;
        out.retry_attempt = retry_attempt_;
        out.network_available = network_available_.load();
        unlock();
    } else {
        const SleepHqSyncRuntimeStatus runtime = runtime_status();
        out.state = runtime.state;
        out.pending = runtime.pending;
        out.configured = runtime.configured;
        out.network_available = runtime.network_available;
        out.config_generation = runtime.config_generation;
        out.team_id = runtime.team_id;
    }
    if (out.last_sync_epoch != 0 &&
        out.last_sync_epoch > out.last_check_epoch) {
        out.last_check_epoch = out.last_sync_epoch;
    }
    return out;
}

SleepHqSyncRuntimeStatus SleepHqSyncEngine::runtime_status() const {
    SleepHqSyncRuntimeStatus out;
    out.state = static_cast<SleepHqSyncState>(runtime_state_.load());
    out.pending = runtime_pending_.load();
    out.configured = runtime_configured_.load();
    out.network_available = network_available_.load();
    out.config_generation = runtime_config_generation_.load();
    out.team_id = runtime_team_id_.load();
    out.completed_check_generation =
        runtime_completed_check_generation_.load();
    out.oximetry_generation = runtime_oximetry_generation_.load();
    out.prefer_oximetry_bin = runtime_prefer_oximetry_bin_.load();
    out.oximetry_deadline = oximetry_deadline_.load();
    return out;
}

}  // namespace aircannect
