#include "status_http_controller.h"

#include "http_route_registry.h"
#include <stdio.h>
#include <string_view>

#include "board.h"
#include "json_util.h"
#include "storage_manager.h"
#include "system_status_snapshot.h"

namespace aircannect {
namespace {

bool motor_hours(std::string_view iso_duration,
                 char *out,
                 size_t out_size) {
    if (!out || out_size == 0) return false;
    out[0] = 0;
    if (iso_duration.size() < 4 || iso_duration.substr(0, 2) != "PT") {
        return false;
    }

    const size_t start = 2;
    const size_t end = iso_duration.find('S', start);
    if (end == std::string_view::npos || end == start) return false;

    uint64_t seconds = 0;
    for (size_t i = start; i < end; ++i) {
        const char c = iso_duration[i];
        if (c < '0' || c > '9') return false;
        seconds = seconds * 10 + static_cast<unsigned>(c - '0');
    }

    const unsigned long hours =
        static_cast<unsigned long>((seconds + 1800) / 3600);
    snprintf(out, out_size, "%lu", hours);
    return true;
}

bool build_status_json(LargeTextBuffer &json,
                       const SystemStatusSnapshot &snap,
                       const char *hostname) {
    const MemoryStatus &mem = snap.memory;
    const StorageStatus &storage = snap.storage;
    const WifiStatusSnapshot &wifi = snap.wifi;
    const As11StatusSnapshot &as11 = snap.as11;
    const OximetryRuntimeStatus &oxi = snap.oximetry;
    const TimeStatusSnapshot &time = snap.time;

    json = "{";
    json_add_string(json, "version", snap.version, false);
    json_add_string(json, "built", snap.built);
    json_add_string(json, "hostname", hostname ? hostname : "");
    json_add_bool(json, "onboarding_complete", snap.onboarding_complete);
    json_add_string(json, "ui_language", snap.ui_language);
    json_add_int(json, "uptime", snap.uptime_s);
    json_add_int(json, "heap", static_cast<long>(mem.heap_free));
    json_add_bool(json, "psram_available", mem.psram_available);
    json_add_int(json, "psram_free", static_cast<long>(mem.psram_free));
    json_add_string(json, "storage_state",
                    Storage::state_name(storage.state));
    json_add_uint64(json, "storage_total", storage.total_bytes);
    json_add_uint64(json, "storage_used", storage.used_bytes);
    json_add_bool(json, "storage_low_space", snap.storage_low_space);
    json_add_uint64(json, "storage_requested_hz", storage.requested_hz);
    json_add_uint64(json, "storage_actual_hz", storage.actual_hz);
    json_add_string_view(json, "wifi_state", wifi.state);
    json_add_string_view(json, "wifi_ssid", wifi.ssid);
    json_add_bool(json, "wifi_softap", wifi.softap_running);
    json_add_string(json, "wifi_ip", wifi.ip);
    json_add_int(json, "wifi_rssi", wifi.rssi);
    json_add_int(json, "wifi_channel", wifi.channel);
    json_add_string(json, "wifi_bssid", wifi.bssid);
    json_add_int(json, "wifi_profile", wifi.active_profile);
    json_add_bool(json, "wifi_roam", wifi.roaming_enabled);
    json_add_string(json, "vpn_mode", wireguard_mode_name(snap.vpn.mode));
    json_add_string(json, "vpn_state",
                    wireguard_state_name(snap.vpn.state));
    json_add_bool(json, "vpn_default_route", snap.vpn.default_route);
    json_add_int(json, "vpn_handshake_age", snap.vpn.handshake_age_s);
    json_add_string(json, "vpn_error", snap.vpn.error);
    json_add_bool(json, "update_checking", snap.update.checking);
    json_add_bool(json, "update_available", snap.update.available);
    json_add_string(json, "update_version", snap.update.version);
    json_add_string(json, "as11_state",
                    As11DeviceState::availability_name(as11.availability));
    json_add_string(json, "as11_transport",
                    as11_transport_name(as11.transport));
    json_add_string(json, "as11_link_state", as11.link_state);
    json_add_bool(json, "as11_link_connected", as11.link_connected);
    json_add_bool(json, "as11_link_authenticated",
                  as11.link_authenticated);
    json_add_int(json, "as11_link_rssi", as11.link_rssi);
    json_add_string(json, "as11_link_error", as11.link_error);
    json_add_string_view(json, "device_name", as11.product_name);
    json_add_string_view(json, "serial", as11.serial_number);
    json_add_string_view(json, "software_id", as11.software_identifier);
    json_add_bool(json, "warmup_supported", as11.warmup_supported);
    json_add_string(json, "warmup_status", as11.warmup_status);
    if (as11.warmup_state == As11WarmupState::Unknown) {
        json += ",\"warmup_active\":null";
    } else {
        json_add_bool(json, "warmup_active",
                      as11.warmup_state == As11WarmupState::Active);
    }
    json_add_string(json, "therapy",
                    As11DeviceState::therapy_state_name(as11.therapy_state));
    json_add_string(json, "therapy_pending",
                    As11DeviceState::therapy_target_name(
                        as11.pending_therapy_target));
    if (snap.therapy_elapsed_valid) {
        json_add_int(json, "therapy_elapsed_s", snap.therapy_elapsed_s);
    } else {
        json += ",\"therapy_elapsed_s\":null";
    }
    json_add_string_view(json, "profile", as11.active_therapy_profile);

    char hours[16];
    motor_hours(as11.motor_run_meter, hours, sizeof(hours));
    json_add_string(json, "motor_hours", hours);

    json += ",\"edf\":{";
    json_add_bool(json, "ready", snap.edf.ready, false);
    json_add_bool(json, "refreshing", snap.edf.refreshing);
    json_add_string(json, "session", snap.edf.session);
    json_add_int(json, "file_count", snap.edf.file_count);
    json_add_uint64(json, "bytes", snap.edf.bytes);
    json_add_string(json, "error", snap.edf.error);
    json_add_bool(json, "storage_blocked", snap.edf_storage_blocked);
    json_add_string(json, "storage_error", snap.edf_storage_error);
    json += '}';

    json += ",\"oximetry\":{";
    json_add_bool(json, "enabled", oxi.enabled, false);
    json_add_uint64(json, "csv_lost", oxi.csv_lost);
    json_add_bool(json, "airsense_integration_available",
                  oxi.airsense_integration_available);
    json_add_string(json, "source", oximetry_source_name(oxi.source));
    json_add_string(json, "source_detail", oxi.source_detail);
    json_add_bool(json, "source_present", oxi.source_present);
    json_add_bool(json, "source_fresh", oxi.source_fresh);
    json_add_bool(json, "valid", oxi.reading.valid);
    json_add_bool(json, "contact_known", oxi.reading.contact_known);
    json_add_bool(json, "contact_present", oxi.reading.contact_present);
    if (oxi.reading.spo2 >= 0) json_add_int(json, "spo2", oxi.reading.spo2);
    else json += ",\"spo2\":null";

    if (oxi.reading.pulse_bpm >= 0) json_add_int(json, "pulse_bpm", oxi.reading.pulse_bpm);
    else json += ",\"pulse_bpm\":null";

    if (oxi.reading.pi_percent >= 0) {
        json_add_float(json, "pi_percent", oxi.reading.pi_percent);
    }
    json_add_int(json, "source_age_ms", oxi.last_source_age_ms);
    json_add_string(json, "advertise_mode",
                    oximetry_advertise_mode_name(oxi.advertise_mode));
    json_add_bool(json, "manual_advertising_requested",
                  oxi.manual_advertising_requested);
    json_add_bool(json, "ble_available", oxi.ble_available);
    json_add_bool(json, "advertising", oxi.advertising);
    json_add_bool(json, "connected", oxi.connected);
    json_add_bool(json, "subscribed", oxi.subscribed);
    json_add_bool(json, "pairing_active", oxi.pairing_active);
    json_add_int(json, "pairing_left_ms", oxi.pairing_left_ms);
    json_add_string(json, "ble_name", oxi.ble_name);
    json_add_string(json, "ble_peer", oxi.ble_peer);
    json += '}';

    json_add_string_view(json, "device_datetime", as11.device_datetime);
    if (as11.clock_valid) {
        json_add_int(json, "device_datetime_age_ms",
                     snap.now_ms - as11.clock_sample_ms);
    } else {
        json += ",\"device_datetime_age_ms\":null";
    }
    json_add_bool(json, "resmed_time_sync_enabled",
                  time.resmed_time_sync_enabled);
    json_add_bool(json, "resmed_time_write_supported",
                  time.resmed_time_write_supported);
    json_add_bool(json, "ntp_synced", time.ntp_synced);
    json_add_bool(json, "esp_time_valid", time.esp_time_valid);
    json_add_string_view(json, "esp_time_source", time.esp_time_source);
    json_add_string(json, "esp_datetime", time.esp_datetime);
    json += '}';
    return !json.overflowed();
}

}  // namespace

bool StatusHttpController::begin() {
    return snapshot_.begin(AC_WEB_STATUS_JSON_RESERVE) &&
           build_json_.reserve(AC_WEB_STATUS_JSON_RESERVE);
}

void StatusHttpController::register_routes(HttpRouteRegistry &server) {
    server.on(AsyncURIMatcher::exact("/api/status"), HTTP_GET,
              [this](AsyncWebServerRequest *request) {
        send_snapshot(request);
    });
}

bool StatusHttpController::refresh_due(uint32_t device_revision,
                                       uint32_t config_revision,
                                       uint32_t now_ms) const {
    if (snapshot_.revision() == 0) return true;
    if (observed_device_revision_ != device_revision ||
        observed_config_revision_ != config_revision) {
        return true;
    }

    const bool periodic_due =
        static_cast<int32_t>(now_ms - last_snapshot_ms_) >=
        static_cast<int32_t>(AC_WEB_SSE_PUSH_INTERVAL_MS);
    return periodic_due;
}

bool StatusHttpController::copy_snapshot(LargeTextBuffer &out,
                                         uint32_t &revision) const {
    return snapshot_.copy(out, revision);
}

bool StatusHttpController::publish_snapshot(
    const SystemStatusSnapshot &snapshot,
    const char *hostname,
    uint32_t device_revision,
    uint32_t config_revision) {
    build_json_.clear();
    if (!build_status_json(build_json_, snapshot, hostname)) {
        return false;
    }

    if (!snapshot_.replace(build_json_)) return false;

    ui_language_.store(snapshot.ui_language, std::memory_order_release);
    observed_device_revision_ = device_revision;
    observed_config_revision_ = config_revision;
    last_snapshot_ms_ = snapshot.now_ms;
    return true;
}

void StatusHttpController::send_snapshot(
    AsyncWebServerRequest *request) const {
    AsyncWebServerResponse *response = nullptr;
    const JsonSnapshotResponse result =
        snapshot_.prepare_response(response);
    if (result == JsonSnapshotResponse::Busy) {
        request->send(503, "application/json",
                      "{\"ok\":false,\"error\":\"cache_busy\"}");
        return;
    }
    if (result != JsonSnapshotResponse::Ready) {
        request->send(503, "application/json",
                      "{\"ok\":false,\"error\":\"response_alloc\"}");
        return;
    }
    request->send(response);
}

}  // namespace aircannect
