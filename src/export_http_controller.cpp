#include "export_http_controller.h"

#include "http_route_registry.h"

#include <algorithm>

#include "export_coordinator.h"
#include "report_task.h"
#include "ble_sensor_source.h"
#include "oximetry_archive.h"
#include "http_response_utils.h"
#include "json_util.h"
#include "large_text_buffer.h"

namespace aircannect {
namespace {

static constexpr size_t SMB_STATUS_JSON_RESERVE = 1536;
static constexpr size_t SLEEPHQ_STATUS_JSON_RESERVE = 1024;

void append_smb_sync_json(LargeTextBuffer &json,
                          const ExportSmbStatusSnapshot &snapshot) {
    const StorageSyncStatus &status = snapshot.sync;
    json_add_bool(json, "ok", true, false);
    json_add_string(json, "state", storage_sync_state_name(status.state));
    json_add_bool(json, "enabled", status.enabled);
    json_add_bool(json, "configured", status.configured);
    json_add_string(json, "endpoint", snapshot.smb_endpoint);
    json_add_bool(json, "network_available", status.network_available);
    json_add_bool(json, "pending", status.pending);
    json_add_bool(json, "last_run_verify", status.last_run_verify);
    json_add_bool(json, "last_run_reconcile", status.last_run_reconcile);
    json_add_string(json, "pending_reason", status.pending_reason);
    json_add_string(json, "error", status.last_error);
    json_add_string(json, "current_path", status.current_path);
    json_add_int(json, "files_seen", static_cast<long>(status.files_seen));
    json_add_int(json, "files_uploaded",
                 static_cast<long>(status.files_uploaded));
    json_add_int(json, "files_skipped",
                 static_cast<long>(status.files_skipped));
    json_add_int(json, "files_failed",
                 static_cast<long>(status.files_failed));
    json_add_uint64(json, "bytes_uploaded", status.bytes_uploaded);
    json_add_uint64(json, "last_sync_epoch", status.last_sync_epoch);
    json_add_int(json, "last_sync_files_seen",
                 static_cast<long>(status.last_sync_files_seen));
    json_add_int(json, "last_sync_files_uploaded",
                 static_cast<long>(status.last_sync_files_uploaded));
    json_add_int(json, "last_sync_files_skipped",
                 static_cast<long>(status.last_sync_files_skipped));
    json_add_int(json, "last_sync_files_failed",
                 static_cast<long>(status.last_sync_files_failed));
    json_add_uint64(json, "last_sync_bytes_uploaded",
                    status.last_sync_bytes_uploaded);
    json_add_uint64(json, "last_verify_epoch", status.last_verify_epoch);
    json_add_int(json, "last_verify_files_seen",
                 static_cast<long>(status.last_verify_files_seen));
    json_add_uint64(json, "last_reconcile_epoch",
                    status.last_reconcile_epoch);
    json_add_int(json, "last_reconcile_files_seen",
                 static_cast<long>(status.last_reconcile_files_seen));
    json_add_uint64(json, "last_failure_epoch", status.last_failure_epoch);
    json_add_string(json, "last_failure_error", status.last_failure_error);
    json_add_int(json, "started_ms", static_cast<long>(status.started_ms));
    json_add_int(json, "updated_ms", static_cast<long>(status.updated_ms));
    json_add_int(json, "retry_due_ms",
                 static_cast<long>(status.retry_due_ms));
    json_add_int(json, "retry_attempt",
                 static_cast<long>(status.retry_attempt));
}

void append_sleephq_sync_json(LargeTextBuffer &json,
                              const SleepHqSyncStatus &status,
                              const char *configured_team_id,
                              const char *device_id) {
    json_add_bool(json, "ok", true, false);
    json_add_string(json, "state", sleephq_sync_state_name(status.state));
    json_add_bool(json, "configured", status.configured);
    json_add_bool(json, "network_available", status.network_available);
    json_add_bool(json, "pending", status.pending);
    json_add_string(json, "pending_reason", status.pending_reason);
    json_add_string(json, "error", status.last_error);
    json_add_string(json, "current_path", status.current_path);
    json_add_string(json, "configured_team_id", configured_team_id);
    json_add_string(json, "device_id", device_id);
    json_add_string(json, "masks_error", status.masks ? status.masks->error : "");
    json += ",\"masks\":";
    if (status.masks && !status.masks->error[0]) {
        json += "[";
        bool first = true;
        for (const auto &mask : status.masks->entries) {
            if (!first) json += ",";
            first = false;
            json += "{";
            json_add_uint64(json, "id", mask.id, false);
            json_add_string(json, "name", mask.name);
            json += "}";
        }
        json += "]";
    } else {
        json += "null";
    }

    json_add_int(json, "team_id", static_cast<long>(status.team_id));
    json_add_int(json, "import_id", static_cast<long>(status.import_id));
    json_add_string(json, "import_status", status.import_status);
    json_add_int(json, "rejected_days", status.rejected_days);
    json_add_int(json, "first_rejected_day", status.first_rejected_day);
    json_add_int(json, "files_seen", static_cast<long>(status.files_seen));
    json_add_int(json, "files_uploaded",
                 static_cast<long>(status.files_uploaded));
    json_add_int(json, "files_skipped",
                 static_cast<long>(status.files_skipped));
    json_add_int(json, "files_failed",
                 static_cast<long>(status.files_failed));
    json_add_uint64(json, "bytes_uploaded", status.bytes_uploaded);
    json_add_uint64(json, "last_check_epoch", status.last_check_epoch);
    json_add_uint64(json, "last_sync_epoch", status.last_sync_epoch);
    json_add_int(json, "last_sync_files_seen",
                 static_cast<long>(status.last_sync_files_seen));
    json_add_int(json, "last_sync_files_uploaded",
                 static_cast<long>(status.last_sync_files_uploaded));
    json_add_int(json, "last_sync_files_failed",
                 static_cast<long>(status.last_sync_files_failed));
    json_add_uint64(json, "last_sync_bytes_uploaded",
                    status.last_sync_bytes_uploaded);
    json_add_uint64(json, "last_failure_epoch", status.last_failure_epoch);
    json_add_int(json, "retry_due_ms",
                 static_cast<long>(status.retry_due_ms));
    json_add_int(json, "retry_attempt",
                 static_cast<long>(status.retry_attempt));
    json_add_int(json, "started_ms", static_cast<long>(status.started_ms));
    json_add_int(json, "updated_ms", static_cast<long>(status.updated_ms));
}

bool send_status_json(AsyncWebServerRequest *request, LargeTextBuffer &json) {
    if (json.overflowed()) {
        request->send(503, "application/json",
                      "{\"ok\":false,\"error\":\"status_alloc\"}");
        return false;
    }

    AsyncWebServerResponse *response = nullptr;
    if (!http_prepare_json_response(json, response)) {
        request->send(503, "application/json",
                      "{\"ok\":false,\"error\":\"response_alloc\"}");
        return false;
    }

    request->send(response);
    return true;
}

}  // namespace

bool ExportHttpController::begin(ExportCoordinator &coordinator, ReportTask &reports, BleSensorSource &sensors) {
    reports_ = &reports;
    sensors_ = &sensors;
    coordinator_ = &coordinator;
    return true;
}

void ExportHttpController::register_routes(HttpRouteRegistry &server) {
    server.on(AsyncURIMatcher::exact("/api/storage/sync/start"), HTTP_POST,
              [this](AsyncWebServerRequest *request) {
        send_smb_sync_start(request);
    });

    server.on(AsyncURIMatcher::exact("/api/storage/sync/verify"), HTTP_POST,
              [this](AsyncWebServerRequest *request) {
        send_smb_sync_verify(request);
    });

    server.on(AsyncURIMatcher::exact("/api/storage/sync/status"), HTTP_GET,
              [this](AsyncWebServerRequest *request) {
        send_smb_sync_status(request);
    });

    server.on(AsyncURIMatcher::exact("/api/sleephq/sync/start"), HTTP_POST,
              [this](AsyncWebServerRequest *request) {
        send_sleephq_sync_start(request);
    });

    server.on(AsyncURIMatcher::exact("/api/sleephq/sync/check"), HTTP_POST,
              [this](AsyncWebServerRequest *request) {
        send_sleephq_sync_check(request);
    });

    server.on(AsyncURIMatcher::exact("/api/sleephq/sync/status"), HTTP_GET,
              [this](AsyncWebServerRequest *request) {
        send_sleephq_sync_status(request);
    });
}

bool ExportHttpController::build_status_snapshot(
    LargeTextBuffer &json) const {
    if (!coordinator_) return false;

    const ExportStatusSnapshot status =
        coordinator_->endpoint_status_snapshot();

    json.clear();
    json = "{\"smb\":{";
    append_smb_sync_json(json, status.smb);
    json += "},\"sleephq\":{";
    append_sleephq_sync_json(json, status.sleephq.sync,
                             status.sleephq.sleephq_team_id,
                             status.sleephq.sleephq_device_id);
    json += "}}";
    return !json.overflowed();
}

void ExportHttpController::send_smb_sync_start(
    AsyncWebServerRequest *request) const {
    if (!coordinator_) {
        request->send(503, "application/json",
                      "{\"ok\":false,\"error\":\"sync_unavailable\"}");
        return;
    }

    if (!coordinator_->request(
            {ExportEndpoint::Smb, ExportOperation::Sync, ExportReason::Manual})) {
        request->send(409, "application/json",
                      "{\"ok\":false,\"error\":\"sync_not_ready\"}");
        return;
    }

    request->send(202, "application/json",
                  "{\"ok\":true,\"queued\":true}");
}

void ExportHttpController::send_smb_sync_verify(
    AsyncWebServerRequest *request) const {
    if (!coordinator_) {
        request->send(503, "application/json",
                      "{\"ok\":false,\"error\":\"sync_unavailable\"}");
        return;
    }

    const char *error = nullptr;
    if (!coordinator_->request(
            {ExportEndpoint::Smb, ExportOperation::Reconcile, ExportReason::Manual}, &error)) {
        auto response = http_json_error_response(409, error ? error : "sync_not_ready");
        if (response) request->send(response.release());
        else request->send(503);
        return;
    }

    request->send(202, "application/json",
                  "{\"ok\":true,\"queued\":true}");
}

void ExportHttpController::send_smb_sync_status(
    AsyncWebServerRequest *request) const {
    if (!coordinator_) {
        request->send(503, "application/json",
                      "{\"ok\":false,\"error\":\"sync_unavailable\"}");
        return;
    }

    const ExportSmbStatusSnapshot snapshot = coordinator_->smb_snapshot();
    LargeTextBuffer json;
    json.reserve(SMB_STATUS_JSON_RESERVE);
    json = "{";
    append_smb_sync_json(json, snapshot);
    json += '}';

    (void)send_status_json(request, json);
}

void ExportHttpController::send_sleephq_sync_start(
    AsyncWebServerRequest *request) const {
    if (!coordinator_) {
        request->send(503, "application/json",
                      "{\"ok\":false,\"error\":\"sleephq_unavailable\"}");
        return;
    }

    if (!coordinator_->request(
            {ExportEndpoint::SleepHq, ExportOperation::Sync, ExportReason::Manual})) {
        request->send(409, "application/json",
                      "{\"ok\":false,\"error\":\"sync_not_ready\"}");
        return;
    }

    request->send(200, "application/json",
                  "{\"ok\":true,\"queued\":true}");
}

void ExportHttpController::send_sleephq_sync_check(
    AsyncWebServerRequest *request) const {
    if (!coordinator_) {
        request->send(503, "application/json",
                      "{\"ok\":false,\"error\":\"sleephq_unavailable\"}");
        return;
    }

    if (!coordinator_->request(
            {ExportEndpoint::SleepHq, ExportOperation::Check, ExportReason::Manual})) {
        request->send(409, "application/json",
                      "{\"ok\":false,\"error\":\"check_not_ready\"}");
        return;
    }

    request->send(200, "application/json",
                  "{\"ok\":true,\"queued\":true}");
}

void ExportHttpController::send_sleephq_sync_status(
    AsyncWebServerRequest *request) const {
    if (!coordinator_) {
        request->send(503, "application/json",
                      "{\"ok\":false,\"error\":\"sleephq_unavailable\"}");
        return;
    }

    const ExportSleepHqStatusSnapshot snapshot =
        coordinator_->sleephq_snapshot();
    const SleepHqSyncStatus &status = snapshot.sync;
    LargeTextBuffer json;
    json.reserve(SLEEPHQ_STATUS_JSON_RESERVE);
    json = "{";
    append_sleephq_sync_json(json, status,
                             snapshot.sleephq_team_id,
                             snapshot.sleephq_device_id);
    if (request->hasParam("sources")) {
        json += ",\"oximetry_sources\":[";
        OximetrySensorDevice known[AC_OXIMETRY_SENSOR_MAX_KNOWN];
        const size_t count = sensors_->known_sensors(known, AC_OXIMETRY_SENSOR_MAX_KNOWN);
        std::vector<std::string, LargeAllocator<std::string>> ids;
        auto add = [&](const char *id, const char *label) {
            if (strcmp(id, "udp") == 0 || std::find(ids.begin(), ids.end(), id) != ids.end()) return;
            if (!ids.empty()) json += ',';
            ids.emplace_back(id);
            json += '{';
            json_add_string(json, "id", id, false);
            json_add_string(json, "name", label[0] ? label : id);
            json += '}';
        };
        try {
            char id[17];
            for (size_t i = 0; i < count; ++i)
                if (oximetry_ble_source(known[i].addr, id)) add(id, known[i].name);
            const auto devices = reports_->oximetry_devices();
            if (devices) for (const auto &entry : devices->entries)
                add(entry.device, entry.serial);
        } catch (const std::bad_alloc &) {
            request->send(503);
            return;
        }
        json += ']';
    }
    json += '}';

    (void)send_status_json(request, json);
}

}  // namespace aircannect
