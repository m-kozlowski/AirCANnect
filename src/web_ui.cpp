#include "web_ui.h"

#include <ArduinoJson.h>
#include "http_route_registry.h"
#include <algorithm>
#include <array>
#include <memory>
#include <new>
#include <stdio.h>
#include <string.h>
#include <utility>

#include "auth_utils.h"
#include "async_prepared_response.h"
#include "board.h"
#include "config_http_controller.h"
#include "debug_log.h"
#include "device_http_controller.h"
#include "export_http_controller.h"
#include "http_route_module.h"
#include "http_request_utils.h"
#include "large_allocator.h"
#include "json_util.h"
#include "live_http_controller.h"
#include "memory_manager.h"
#include "oximetry_http_controller.h"
#include "ota_http_controller.h"
#include "report_http_controller.h"
#include "resmed_firmware_http_controller.h"
#include "rpc_transport_ports.h"
#include "settings_http_controller.h"
#include "status_http_controller.h"
#include "storage_http_controller.h"
#include "string_util.h"
#include "string_print.h"
#include "web_ui_html.h"

namespace aircannect {

namespace {

static constexpr size_t WEB_EXPORT_STATUS_JSON_RESERVE = 3072;

const char *web_command_name(uint8_t kind) {
    switch (kind) {
        case WebCommandConsoleLine: return "console_line";
        case WebCommandConsoleClear: return "console_clear";
        default: return "unknown";
    }
}

void send_web_ui(AsyncWebServerRequest *request, const char *language) {
    String cookie = "ac_ui_language=";
    cookie += language;
    cookie += "; Path=/; SameSite=Lax";

    AsyncWebServerResponse *response = request->beginResponse(
        200, "text/html", HTML_PAGE_GZ, HTML_PAGE_GZ_SIZE);

    response->addHeader("Content-Encoding", "gzip");
    response->addHeader("Cache-Control", "private, no-cache");
    response->addHeader("Set-Cookie", cookie);
    request->send(response);
}

}  // namespace

bool WebUI::begin(StatusHttpController &status,
                  ExportHttpController &exports,
                  ConfigHttpController &config_http,
                  DeviceHttpController &device_http,
                  OximetryHttpController &oximetry_http,
                  SettingsHttpController &settings_http,
                  OtaHttpController &ota_http,
                  ResmedFirmwareHttpController &resmed_firmware_http,
                  StorageHttpController &storage_http,
                  ReportHttpController &report_http,
                  LiveHttpController &live,
                  ConsoleCommandRouter &console_router,
                  const AppConfigData &config,
                  HttpRouteModule *const *route_modules,
                  size_t route_module_count,
                  uint16_t port) {
    if (started_) return true;
    stop();
    status_ = &status;
    exports_ = &exports;
    live_ = &live;
    ota_http_ = &ota_http;
    console_router_ = &console_router;
    bind_snapshot_channels(config_http, device_http, oximetry_http,
                           settings_http, ota_http,
                           resmed_firmware_http, storage_http,
                           report_http);

    if (!command_mutex_) {
        command_mutex_ = xSemaphoreCreateMutexStatic(&command_mutex_storage_);
    }
    if (!cache_mutex_) {
        cache_mutex_ = xSemaphoreCreateMutexStatic(&cache_mutex_storage_);
    }
    if (!sse_mutex_) {
        sse_mutex_ = xSemaphoreCreateMutexStatic(&sse_mutex_storage_);
    }
    if (!console_log_mutex_) {
        console_log_mutex_ =
            xSemaphoreCreateMutexStatic(&console_log_mutex_storage_);
    }
    if (!command_mutex_ || !cache_mutex_ || !sse_mutex_ ||
        !console_log_mutex_) {
        stop();
        return false;
    }
    reserve_cached_json();
    apply_auth_config(config);

    server_ = new AsyncWebServer(port);
    if (!server_) {
        stop();
        return false;
    }
    server_->addMiddleware([this](AsyncWebServerRequest *request,
                                 ArMiddlewareNext next) {
        const bool allowed = request_allowed_cached(request);
        if (allowed) {
            next();
        } else {
            request->requestAuthentication(AsyncAuthType::AUTH_BASIC,
                                           "AirCANnect");
        }
    });
    events_ = new AsyncEventSource("/api/events");
    if (events_) {
        events_->onConnect([this](AsyncEventSourceClient *client) {
            handle_sse_connect(client);
        });
        events_->onDisconnect([this](AsyncEventSourceClient *client) {
            handle_sse_disconnect(client);
        });
        server_->addHandler(events_);
    }
    if (!register_routes(route_modules, route_module_count)) {
        Log::logf(CAT_GENERAL, LOG_ERROR,
                  "[WEB] route allocation failed\n");
        stop();
        return false;
    }

    publish_snapshots(true);
    server_->begin();
    started_ = true;
    Log::logf(CAT_GENERAL, LOG_INFO, "[WEB] listening on port %u\n", port);
    return true;
}

void WebUI::bind_snapshot_channels(
    ConfigHttpController &config_http,
    DeviceHttpController &device_http,
    OximetryHttpController &oximetry_http,
    SettingsHttpController &settings_http,
    OtaHttpController &ota_http,
    ResmedFirmwareHttpController &resmed_firmware_http,
    StorageHttpController &storage_http,
    ReportHttpController &report_http) {
    auto bind = [this](SnapshotChannelId id,
                       const PublishedJsonSnapshot &source,
                       const char *event,
                       uint16_t mask,
                       size_t reserve) {
        SnapshotChannel &channel = snapshot_channel(id);
        channel.source = &source;
        channel.event = event;
        channel.mask = mask;
        channel.reserve = reserve;
    };

    bind(SnapshotChannelId::Config, config_http.update_snapshot(),
         "config", SNAPSHOT_CONFIG, 256);
    bind(SnapshotChannelId::As11Ble, device_http.ble_pairing_snapshot(),
         "as11_ble", SNAPSHOT_AS11_BLE, AC_WEB_AS11_BLE_STATUS_JSON_RESERVE);
    bind(SnapshotChannelId::Oximetry, oximetry_http.snapshot(),
         "oximetry", SNAPSHOT_OXIMETRY, AC_WEB_OXIMETRY_SENSORS_JSON_RESERVE);
    bind(SnapshotChannelId::Settings, settings_http.snapshot(),
         "settings", SNAPSHOT_SETTINGS, AC_WEB_SETTINGS_JSON_RESERVE);
    bind(SnapshotChannelId::Ota, ota_http.snapshot(),
         "ota", SNAPSHOT_OTA, AC_WEB_OTA_JSON_RESERVE);
    bind(SnapshotChannelId::ResmedOta, ota_http.resmed_snapshot(),
         "resmed_ota", SNAPSHOT_RESMED_OTA, AC_WEB_RESMED_OTA_JSON_RESERVE);
    bind(SnapshotChannelId::ResmedRepository,
         resmed_firmware_http.status_snapshot(),
         "resmed_repository", SNAPSHOT_RESMED_REPOSITORY,
         AC_WEB_RESMED_REPOSITORY_JSON_RESERVE);
    bind(SnapshotChannelId::StorageOperation,
         storage_http.operation_snapshot(),
         "storage_operation", SNAPSHOT_STORAGE_OPERATION,
         AC_WEB_STORAGE_OPERATION_JSON_RESERVE);
    bind(SnapshotChannelId::Report,
         report_http.completion_snapshot(),
         "report", SNAPSHOT_REPORT, 384);
    bind(SnapshotChannelId::ReportPreferences,
         report_http.preferences_snapshot(),
         "report_preferences", SNAPSHOT_REPORT_PREFERENCES, 3072);
}

void WebUI::reserve_cached_json() {
    cached_status_json_.reserve(AC_WEB_STATUS_JSON_RESERVE);
    next_status_json_.reserve(AC_WEB_STATUS_JSON_RESERVE);
    cached_exports_json_.reserve(WEB_EXPORT_STATUS_JSON_RESERVE);
    next_exports_json_.reserve(WEB_EXPORT_STATUS_JSON_RESERVE);

    for (SnapshotChannel &channel : snapshot_channels_) {
        channel.cached.reserve(channel.reserve);
        channel.next.reserve(channel.reserve);
    }
}

WebUiMemoryStatus WebUI::memory_status() {
    auto capture = [](const LargeTextBuffer &buffer) {
        WebUiBufferMemoryStatus out;
        out.length = buffer.length();
        out.capacity = buffer.capacity();
        return out;
    };

    WebUiMemoryStatus out;
    out.started = started_;
    if (sse_mutex_ && xSemaphoreTake(sse_mutex_, pdMS_TO_TICKS(2)) == pdTRUE) {
        for (SseClientRef &ref : sse_clients_) {
            AsyncEventSourceClient *client = ref.client;
            if (!client) continue;
            if (!client->connected()) {
                ref = {};
                continue;
            }
            const size_t pending = client->packetsWaiting();
            out.sse_clients++;
            out.sse_pending_total += pending;
            if (pending > out.sse_pending_worst) {
                out.sse_pending_worst = pending;
            }
        }
        xSemaphoreGive(sse_mutex_);
    } else {
        out.sse_clients = events_ ? events_->count() : 0;
    }
    if (live_) {
        const LiveHttpMemoryStatus live = live_->memory_status();
        out.live.length = live.live_length;
        out.live.capacity = live.live_capacity;
    }
    if (console_log_mutex_ &&
        xSemaphoreTake(console_log_mutex_, pdMS_TO_TICKS(2)) == pdTRUE) {
        out.console.length = console_log_length_;
        out.console.capacity = console_log_capacity_;
        out.console_log_length = console_log_length_;
        xSemaphoreGive(console_log_mutex_);
    }

    if (!cache_mutex_ ||
        xSemaphoreTake(cache_mutex_, pdMS_TO_TICKS(5)) != pdTRUE) {
        return out;
    }
    out.status = capture(cached_status_json_);
    out.exports = capture(cached_exports_json_);
    out.config = capture(
        snapshot_channel(SnapshotChannelId::Config).cached);
    out.as11_ble = capture(
        snapshot_channel(SnapshotChannelId::As11Ble).cached);
    out.oximetry = capture(
        snapshot_channel(SnapshotChannelId::Oximetry).cached);
    out.settings = capture(
        snapshot_channel(SnapshotChannelId::Settings).cached);
    out.ota = capture(snapshot_channel(SnapshotChannelId::Ota).cached);
    out.resmed_ota = capture(
        snapshot_channel(SnapshotChannelId::ResmedOta).cached);
    out.resmed_repository = capture(
        snapshot_channel(SnapshotChannelId::ResmedRepository).cached);
    out.storage_operation = capture(
        snapshot_channel(SnapshotChannelId::StorageOperation).cached);
    out.report = capture(
        snapshot_channel(SnapshotChannelId::Report).cached);
    out.report_preferences = capture(
        snapshot_channel(SnapshotChannelId::ReportPreferences).cached);
    xSemaphoreGive(cache_mutex_);
    return out;
}

void WebUI::stop() {
    if (live_) live_->stop();
    if (console_router_) web_console_.stop(*console_router_);
    if (events_) {
        events_->close();
    }
    if (server_) {
        server_->end();
        delete server_;
        server_ = nullptr;
    } else if (events_) {
        delete events_;
    }
    events_ = nullptr;

    if (command_mutex_) {
        if (xSemaphoreTake(command_mutex_, pdMS_TO_TICKS(50)) == pdTRUE) {
            command_queue_.clear();
            xSemaphoreGive(command_mutex_);
        } else {
            command_queue_.clear();
        }
    }

    if (sse_mutex_) {
        if (xSemaphoreTake(sse_mutex_, pdMS_TO_TICKS(50)) == pdTRUE) {
            for (SseClientRef &ref : sse_clients_) ref = {};
            xSemaphoreGive(sse_mutex_);
        }
    } else {
        for (SseClientRef &ref : sse_clients_) ref = {};
    }

    sse_enforce_needed_ = false;
    ota_ready_delivery_ = {};
    ota_http_ = nullptr;
    if (console_log_mutex_) {
        xSemaphoreTake(console_log_mutex_, portMAX_DELAY);
    }
    Memory::free(console_log_);
    console_log_ = nullptr;
    console_log_capacity_ = 0;
    console_log_start_ = 0;
    console_log_length_ = 0;
    console_log_escaped_length_ = 0;
    console_log_write_pos_ = 0;
    console_log_epoch_++;
    console_sse_pos_ = 0;
    console_sse_reset_pending_ = false;
    if (console_log_mutex_) {
        xSemaphoreGive(console_log_mutex_);
    }
    last_console_sse_ms_ = 0;
    snapshots_dirty_mask_ = SNAPSHOT_ALL;
    observed_status_revision_ = 0;
    for (SnapshotChannel &channel : snapshot_channels_) {
        channel.source = nullptr;
        channel.observed_revision = 0;
    }
    observed_live_generation_ = 0;
    last_snapshot_ms_ = 0;
    last_sse_push_ms_ = 0;
    sse_push_requested_.store(false, std::memory_order_release);
    status_ = nullptr;
    exports_ = nullptr;
    live_ = nullptr;
    console_router_ = nullptr;
    started_ = false;
}

void WebUI::poll(ServicePendingWork service_pending_work) {
    if (!started_) return;
    publish_pending_auth_config();

    if (status_ && observed_status_revision_ != status_->revision()) {
        mark_snapshots_dirty(SNAPSHOT_STATUS);
    }
    for (const SnapshotChannel &channel : snapshot_channels_) {
        if (channel.source &&
            channel.observed_revision != channel.source->revision()) {
            mark_snapshots_dirty(channel.mask);
        }
    }

    if (console_router_ && web_console_.pending_output(*console_router_)) {
        StringPrint capture(AC_FILE_LOG_TAIL_READ_CHUNK);
        web_console_.poll_pending(capture, *console_router_);
        if (capture.text().length()) append_console_log(capture.text());
    }

    drain_commands();
    if (service_pending_work) service_pending_work();
    enforce_sse_limits();
    if (service_pending_work) service_pending_work();

    size_t connected_sse_clients = 0;
    size_t healthy_sse_clients = 0;
    count_sse_clients(connected_sse_clients, healthy_sse_clients);
    poll_live_transport(connected_sse_clients, healthy_sse_clients);
    if (service_pending_work) service_pending_work();

    publish_snapshots(false, service_pending_work);
    if (service_pending_work) service_pending_work();

    observe_ota_ready_delivery(connected_sse_clients);
    if (!events_ || events_->count() == 0) return;

    const uint32_t now_ms = millis();
    const bool status_push_due =
        sse_push_requested_.load(std::memory_order_acquire) ||
        static_cast<int32_t>(now_ms - last_sse_push_ms_) >=
            static_cast<int32_t>(AC_WEB_SSE_PUSH_INTERVAL_MS);
    bool console_push_due = false;
    if (console_log_mutex_ &&
        xSemaphoreTake(console_log_mutex_, 0) == pdTRUE) {
        console_push_due =
            console_sse_seq_ != console_seq_ &&
            static_cast<int32_t>(now_ms - last_console_sse_ms_) >=
                static_cast<int32_t>(AC_WEB_CONSOLE_PUSH_INTERVAL_MS);
        xSemaphoreGive(console_log_mutex_);
    }
    if (!status_push_due && !console_push_due) {
        if (service_pending_work) service_pending_work();
        return;
    }
    if (!cache_mutex_ || xSemaphoreTake(cache_mutex_, 0) != pdTRUE) {
        if (service_pending_work) service_pending_work();
        return;
    }

    const uint32_t event_id = now_ms;
    bool sse_backpressure = false;

    if (status_push_due) {
        last_sse_push_ms_ = now_ms;
        (void)sse_push_requested_.exchange(false,
                                           std::memory_order_acq_rel);

        if (send_sse_to_clients(cached_status_json_.c_str(), "status",
                                event_id, true) == SseSendResult::Failed) {
            sse_backpressure = true;
        }

        if (cached_exports_json_.length() &&
            send_sse_to_clients(cached_exports_json_.c_str(), "exports",
                                event_id, false) == SseSendResult::Failed) {
            sse_backpressure = true;
        }

        for (size_t i = 0; i < SnapshotChannelCount; ++i) {
            const SseSendResult result =
                send_snapshot_to_clients(i, event_id);
            if (result == SseSendResult::Failed) {
                sse_backpressure = true;
            }
        }
    }

    if (console_push_due) {
        last_console_sse_ms_ = now_ms;
        LargeTextBuffer console_json;
        uint32_t sent_seq = 0;
        uint64_t sent_end = 0;
        uint64_t sent_epoch = 0;
        if (build_console_sse_json(console_json, sent_seq, sent_end,
                                   sent_epoch)) {
            const SseSendResult console_result =
                console_json.overflowed()
                    ? SseSendResult::Failed
                    : send_sse_to_clients(console_json.c_str(), "console",
                                          event_id, false);
            if (console_result == SseSendResult::Failed) {
                sse_backpressure = true;
            } else if (console_result == SseSendResult::Sent) {
                note_console_sse_sent(sent_seq, sent_end, sent_epoch);
            }
        }
    }
    xSemaphoreGive(cache_mutex_);
    if (service_pending_work) service_pending_work();
    if (sse_backpressure) {
        sse_enforce_needed_ = true;
        enforce_sse_limits();
        if (service_pending_work) service_pending_work();
    }
}

void WebUI::apply_auth_config(const AppConfigData &config) {
    pending_http_auth_required_ = network_auth_required(config);
    pending_http_user_ = config.http_user;
    pending_http_password_ = config.http_password;
    pending_auth_whitelist_ = config.auth_whitelist;
    auth_config_pending_ = true;
    publish_pending_auth_config();
}

void WebUI::publish_pending_auth_config() {
    if (!auth_config_pending_ || !cache_mutex_ ||
        xSemaphoreTake(cache_mutex_, 0) != pdTRUE) {
        return;
    }

    cached_http_auth_required_ = pending_http_auth_required_;
    cached_http_user_ = pending_http_user_;
    cached_http_password_ = pending_http_password_;
    cached_auth_whitelist_ = pending_auth_whitelist_;
    auth_config_pending_ = false;
    xSemaphoreGive(cache_mutex_);
}

void WebUI::handle_sse_connect(AsyncEventSourceClient *client) {
    if (!client || !sse_mutex_) return;

    bool stored = false;
    if (xSemaphoreTake(sse_mutex_, portMAX_DELAY) == pdTRUE) {
        for (SseClientRef &ref : sse_clients_) {
            if (ref.client && !ref.client->connected()) {
                ref = {};
            }
        }
        for (SseClientRef &ref : sse_clients_) {
            if (ref.client == client) {
                stored = true;
                break;
            }
        }
        if (!stored) {
            for (SseClientRef &ref : sse_clients_) {
                if (ref.client) continue;
                ref = {};
                ref.client = client;
                ref.connected_ms = millis();
                stored = true;
                break;
            }
        }
        sse_enforce_needed_ = true;
        xSemaphoreGive(sse_mutex_);
    }

    if (!stored) {
        client->close();
        return;
    }

    request_sse_push();
}

void WebUI::handle_sse_disconnect(AsyncEventSourceClient *client) {
    if (!client || !sse_mutex_) return;

    if (xSemaphoreTake(sse_mutex_, portMAX_DELAY) == pdTRUE) {
        for (SseClientRef &ref : sse_clients_) {
            if (ref.client != client) continue;
            ref = {};
            break;
        }
        xSemaphoreGive(sse_mutex_);
    }
}

void WebUI::enforce_sse_limits() {
    if (!sse_mutex_) return;

    while (true) {
        AsyncEventSourceClient *drop = nullptr;
        size_t connected_count = 0;
        size_t worst_pending = 0;
        uint32_t oldest_ms = 0;

        if (xSemaphoreTake(sse_mutex_, 0) != pdTRUE) return;
        for (SseClientRef &ref : sse_clients_) {
            AsyncEventSourceClient *client = ref.client;
            if (!client) continue;
            if (!client->connected()) {
                ref = {};
                continue;
            }

            connected_count++;
            const size_t pending = client->packetsWaiting();
            const bool worse_pending = pending > worst_pending;
            const bool older_tie =
                pending == worst_pending &&
                (!oldest_ms ||
                 static_cast<int32_t>(ref.connected_ms - oldest_ms) < 0);
            if (!drop || worse_pending || older_tie) {
                drop = client;
                worst_pending = pending;
                oldest_ms = ref.connected_ms;
            }
        }

        const bool overflow = connected_count > AC_WEB_SSE_CLIENTS_MAX;
        const bool slow = worst_pending > AC_WEB_SSE_CLIENT_PENDING_HARD_MAX;
        if (!overflow && !slow) {
            sse_enforce_needed_ = false;
            xSemaphoreGive(sse_mutex_);
            return;
        }
        xSemaphoreGive(sse_mutex_);

        if (!drop) return;
        Log::logf(CAT_GENERAL, LOG_DEBUG,
                  "[WEB] closing SSE client count=%u pending=%u\n",
                  static_cast<unsigned>(connected_count),
                  static_cast<unsigned>(worst_pending));
        drop->close();
    }
}

void WebUI::count_sse_clients(size_t &connected, size_t &healthy) {
    connected = 0;
    healthy = 0;
    if (!sse_mutex_) return;

    if (xSemaphoreTake(sse_mutex_, pdMS_TO_TICKS(2)) != pdTRUE) {
        connected = events_ ? events_->count() : 0;
        healthy = connected;
        return;
    }
    for (SseClientRef &ref : sse_clients_) {
        AsyncEventSourceClient *client = ref.client;
        if (!client) continue;
        if (!client->connected()) {
            ref = {};
            continue;
        }
        connected++;
        if (client->packetsWaiting() <= AC_WEB_SSE_CLIENT_PENDING_MAX) {
            healthy++;
        }
    }
    xSemaphoreGive(sse_mutex_);
}

WebUI::SseSendResult WebUI::send_sse_to_clients(const char *payload,
                                                const char *event,
                                                uint32_t id,
                                                bool status_heartbeat) {
    if (!payload || !event || !sse_mutex_) return SseSendResult::Skipped;

    const uint32_t now = millis();
    SseSendResult result = SseSendResult::Skipped;
    if (xSemaphoreTake(sse_mutex_, pdMS_TO_TICKS(2)) != pdTRUE) {
        return SseSendResult::Failed;
    }

    for (SseClientRef &ref : sse_clients_) {
        AsyncEventSourceClient *client = ref.client;
        if (!client) continue;
        if (!client->connected()) {
            ref = {};
            continue;
        }

        const size_t pending = client->packetsWaiting();
        if (pending > AC_WEB_SSE_CLIENT_PENDING_MAX) {
            if (!status_heartbeat) continue;
            if (ref.last_status_ms &&
                static_cast<int32_t>(now - ref.last_status_ms) <
                    static_cast<int32_t>(AC_WEB_SSE_BACKPRESSURE_STATUS_MS)) {
                continue;
            }
        }

        if (!client->send(payload, event, id)) {
            result = SseSendResult::Failed;
            continue;
        }
        if (result != SseSendResult::Failed) result = SseSendResult::Sent;
        if (status_heartbeat) ref.last_status_ms = now;
    }

    xSemaphoreGive(sse_mutex_);
    return result;
}

void WebUI::observe_ota_ready_delivery(size_t connected_clients) {
    const uint32_t revision = ota_http_->upload_ready_revision();
    auto &delivery = ota_ready_delivery_;
    if (revision != delivery.revision) {
        if (delivery.revision) {
            Log::logf(CAT_OTA, LOG_INFO,
                      "HTTP ready SSE rev=%lu cached=%u peak_clients=%u queued=%u "
                      "last_queued_event=%lu backpressure=%u send_failed=%u lock_busy=%u\n",
                      static_cast<unsigned long>(delivery.revision),
                      delivery.cached ? 1u : 0u, static_cast<unsigned>(delivery.peak_clients),
                      delivery.queued, static_cast<unsigned long>(delivery.last_queued_event),
                      delivery.backpressure, delivery.send_failed, delivery.lock_busy);
        }
        delivery = {};
        delivery.revision = revision;
    }

    if (!revision) return;
    delivery.peak_clients = std::max(delivery.peak_clients, connected_clients);
    delivery.cached |= snapshot_channel(SnapshotChannelId::Ota).observed_revision == revision;
}

WebUI::SseSendResult WebUI::send_snapshot_to_clients(
    size_t channel_index, uint32_t id) {
    if (channel_index >= SnapshotChannelCount || !sse_mutex_) {
        return SseSendResult::Skipped;
    }

    const SnapshotChannel &channel = snapshot_channels_[channel_index];
    if (!channel.cached.length() || !channel.event ||
        !channel.observed_revision) {
        return SseSendResult::Skipped;
    }

    auto *delivery = channel_index == static_cast<size_t>(SnapshotChannelId::Ota) &&
                     channel.observed_revision == ota_ready_delivery_.revision
        ? &ota_ready_delivery_ : nullptr;

    if (xSemaphoreTake(sse_mutex_, pdMS_TO_TICKS(2)) != pdTRUE) {
        if (delivery) ++delivery->lock_busy;
        return SseSendResult::Failed;
    }

    SseSendResult result = SseSendResult::Skipped;
    for (SseClientRef &ref : sse_clients_) {
        AsyncEventSourceClient *client = ref.client;
        if (!client) continue;
        if (!client->connected()) {
            ref = {};
            continue;
        }
        if (ref.sent_snapshot_revisions[channel_index] ==
            channel.observed_revision) {
            continue;
        }
        if (client->packetsWaiting() > AC_WEB_SSE_CLIENT_PENDING_MAX) {
            if (delivery) ++delivery->backpressure;
            continue;
        }

        if (!client->send(channel.cached.c_str(), channel.event, id)) {
            if (delivery) ++delivery->send_failed;
            result = SseSendResult::Failed;
            continue;
        }

        if (delivery) {
            ++delivery->queued;
            delivery->last_queued_event = id;
        }
        ref.sent_snapshot_revisions[channel_index] =
            channel.observed_revision;
        if (result != SseSendResult::Failed) result = SseSendResult::Sent;
    }

    xSemaphoreGive(sse_mutex_);
    return result;
}

void WebUI::poll_live_transport(size_t connected_clients,
                                size_t healthy_clients) {
    if (!live_) return;

    const uint32_t now_ms = millis();
    live_->poll(connected_clients, healthy_clients, now_ms);

    const char *payload = nullptr;
    size_t length = 0;
    uint32_t generation = observed_live_generation_;
    if (!live_->live_payload(payload, length, generation) || !length ||
        generation == observed_live_generation_) {
        return;
    }

    observed_live_generation_ = generation;
    if (events_ &&
        send_sse_to_clients(payload, "live", now_ms, false) ==
            SseSendResult::Failed) {
        sse_enforce_needed_ = true;
    }
}

void WebUI::handle_event(const RpcEvent &event) {
    if (event.kind == RpcEventKind::BootNotification) {
        if (events_ &&
            send_sse_to_clients("{}", "device_boot", millis(),
                                true) == SseSendResult::Failed) {
            sse_enforce_needed_ = true;
        }
    }

    if (!ManagementConsole::event_has_output(event)) return;

    StringPrint capture(AC_WEB_CONSOLE_COMMAND_OUTPUT_MAX);
    web_console_.handle_event(capture, event);
    if (!capture.text().length()) return;
    append_console_log(capture.text());
}

void WebUI::append_console_log(const String &text) {
    if (!text.length()) return;

    if (console_log_mutex_) {
        xSemaphoreTake(console_log_mutex_, portMAX_DELAY);
    }

    reserve_console_log();
    const char *data = text.c_str();
    const size_t original_len = text.length();
    size_t len = original_len;
    if (console_log_ && console_log_capacity_) {
        if (len >= console_log_capacity_) {
            data += len - console_log_capacity_;
            len = console_log_capacity_;
            console_log_start_ = 0;
            console_log_length_ = len;
            console_log_escaped_length_ = json_escaped_length(data, len);
            memcpy(console_log_, data, len);
        } else {
            const size_t free_space =
                console_log_capacity_ - console_log_length_;
            const size_t overflow = len > free_space ? len - free_space : 0;
            if (overflow) {
                size_t removed_first =
                    console_log_capacity_ - console_log_start_;
                if (removed_first > overflow) removed_first = overflow;
                const size_t removed_escaped =
                    json_escaped_length(console_log_ + console_log_start_,
                                        removed_first) +
                    json_escaped_length(console_log_,
                                        overflow - removed_first);
                console_log_escaped_length_ -= removed_escaped;
                console_log_start_ =
                    (console_log_start_ + overflow) % console_log_capacity_;
                console_log_length_ -= overflow;
            }

            size_t write_at =
                (console_log_start_ + console_log_length_) %
                console_log_capacity_;
            size_t first = console_log_capacity_ - write_at;
            if (first > len) first = len;
            memcpy(console_log_ + write_at, data, first);
            if (len > first) {
                memcpy(console_log_, data + first, len - first);
            }
            console_log_length_ += len;
            console_log_escaped_length_ += json_escaped_length(data, len);
        }
    }
    console_log_write_pos_ += original_len;
    console_seq_++;

    if (console_log_mutex_) {
        xSemaphoreGive(console_log_mutex_);
    }
}

void WebUI::reserve_console_log() {
    if (console_log_ || AC_WEB_CONSOLE_LOG_MAX == 0) return;
    console_log_ = static_cast<char *>(
        Memory::alloc_large(AC_WEB_CONSOLE_LOG_MAX));
    if (console_log_) {
        console_log_capacity_ = AC_WEB_CONSOLE_LOG_MAX;
    }
}

void WebUI::clear_console_log() {
    if (console_log_mutex_) {
        xSemaphoreTake(console_log_mutex_, portMAX_DELAY);
    }

    Memory::free(console_log_);
    console_log_ = nullptr;
    console_log_capacity_ = 0;
    console_log_start_ = 0;
    console_log_length_ = 0;
    console_log_escaped_length_ = 0;
    console_log_write_pos_++;
    console_log_epoch_++;
    console_seq_++;
    console_sse_reset_pending_ = true;

    if (console_log_mutex_) {
        xSemaphoreGive(console_log_mutex_);
    }
}

uint64_t WebUI::console_log_begin_pos() const {
    return console_log_write_pos_ - console_log_length_;
}

bool WebUI::append_console_log_json_range(LargeTextBuffer &json,
                                         uint64_t from,
                                         uint64_t to,
                                         uint64_t epoch) const {
    static constexpr size_t CONSOLE_SSE_READ_CHUNK = 512;
    char chunk[CONSOLE_SSE_READ_CHUNK];

    while (from < to) {
        if (!console_log_mutex_ ||
            xSemaphoreTake(console_log_mutex_, pdMS_TO_TICKS(5)) != pdTRUE) {
            return false;
        }

        const uint64_t begin = console_log_begin_pos();
        if (console_log_epoch_ != epoch || from < begin ||
            to > console_log_write_pos_ || !console_log_ ||
            !console_log_capacity_) {
            xSemaphoreGive(console_log_mutex_);
            return false;
        }

        const size_t len = static_cast<size_t>(std::min<uint64_t>(
            to - from, CONSOLE_SSE_READ_CHUNK));
        const size_t offset = static_cast<size_t>(from - begin);
        const size_t read_at =
            (console_log_start_ + offset) % console_log_capacity_;
        size_t first = console_log_capacity_ - read_at;
        if (first > len) first = len;
        memcpy(chunk, console_log_ + read_at, first);
        if (len > first) memcpy(chunk + first, console_log_, len - first);

        xSemaphoreGive(console_log_mutex_);

        append_json_escaped(json, chunk, len);
        if (json.overflowed()) return false;
        from += len;
    }

    return true;
}

bool WebUI::build_console_sse_json(LargeTextBuffer &json,
                                   uint32_t &seq,
                                   uint64_t &end,
                                   uint64_t &epoch) const {
    if (!console_log_mutex_ ||
        xSemaphoreTake(console_log_mutex_, pdMS_TO_TICKS(5)) != pdTRUE) {
        return false;
    }

    const uint64_t begin = console_log_begin_pos();
    end = console_log_write_pos_;
    seq = console_seq_;
    epoch = console_log_epoch_;
    const uint64_t sse_pos = console_sse_pos_;
    const bool reset_pending = console_sse_reset_pending_;
    const bool reset = reset_pending ||
                       sse_pos < begin || sse_pos > end;

    xSemaphoreGive(console_log_mutex_);

    json = "{";
    json_add_uint64(json, "seq", seq, false);
    if (reset) {
        json_add_bool(json, "reset", true);
        json_add_uint64(json, "begin", begin);
        json_add_uint64(json, "end", end);
        json += ",\"log\":\"";
        if (!append_console_log_json_range(json, begin, end, epoch)) {
            return false;
        }
    } else {
        json_add_uint64(json, "from", sse_pos);
        json_add_uint64(json, "to", end);
        json += ",\"append\":\"";
        if (!append_console_log_json_range(json, sse_pos, end, epoch)) {
            return false;
        }
    }
    json += "\"}";
    return !json.overflowed();
}

void WebUI::note_console_sse_sent(uint32_t seq,
                                 uint64_t end,
                                 uint64_t epoch) {
    if (!console_log_mutex_ ||
        xSemaphoreTake(console_log_mutex_, pdMS_TO_TICKS(5)) != pdTRUE) {
        return;
    }

    console_sse_seq_ = seq;
    console_sse_pos_ = end;
    console_sse_reset_pending_ = epoch != console_log_epoch_;

    xSemaphoreGive(console_log_mutex_);
}

void WebUI::send_console_snapshot(AsyncWebServerRequest *request) const {
    struct ConsoleReaderState {
        uint64_t end = 0;
        uint64_t epoch = 0;
        uint64_t cursor = 0;
        size_t escaped_length = 0;
        size_t response_length = 0;
        std::array<char, 128> prefix = {};
        size_t prefix_length = 0;
        size_t encoded_cursor = 0;
        std::array<char, 512> raw_chunk = {};
        size_t raw_length = 0;
        size_t raw_offset = 0;
        std::array<char, 6> pending_escape = {};
        size_t pending_length = 0;
        size_t pending_offset = 0;
    };

    if (!console_log_mutex_ ||
        xSemaphoreTake(console_log_mutex_, pdMS_TO_TICKS(50)) != pdTRUE) {
        request->send(503, "application/json",
                      "{\"ok\":false,\"error\":\"console busy\"}");
        return;
    }

    const uint64_t begin = console_log_begin_pos();
    const uint64_t end = console_log_write_pos_;
    const uint64_t epoch = console_log_epoch_;
    const uint32_t seq = console_seq_;
    const size_t escaped_length = console_log_escaped_length_;
    xSemaphoreGive(console_log_mutex_);

    std::shared_ptr<ConsoleReaderState> reader;
    try {
        reader = std::allocate_shared<ConsoleReaderState>(
            LargeAllocator<ConsoleReaderState>());
    } catch (const std::bad_alloc &) {
        request->send(503, "application/json",
                      "{\"ok\":false,\"error\":\"response alloc\"}");
        return;
    }

    const int prefix_length = snprintf(
        reader->prefix.data(), reader->prefix.size(),
        "{\"seq\":%u,\"begin\":%llu,\"end\":%llu,\"log\":\"",
        static_cast<unsigned>(seq),
        static_cast<unsigned long long>(begin),
        static_cast<unsigned long long>(end));
    if (prefix_length < 0 ||
        static_cast<size_t>(prefix_length) >= reader->prefix.size() ||
        escaped_length > static_cast<size_t>(-1) -
                             static_cast<size_t>(prefix_length) - 2) {
        request->send(503, "application/json",
                      "{\"ok\":false,\"error\":\"console length\"}");
        return;
    }

    reader->end = end;
    reader->epoch = epoch;
    reader->cursor = begin;
    reader->escaped_length = escaped_length;
    reader->prefix_length = static_cast<size_t>(prefix_length);
    reader->response_length = reader->prefix_length + escaped_length + 2;

    AsyncPreparedResponse *response = nullptr;
    try {
        AwsResponseFiller content =
            [this, reader](uint8_t *buffer,
                           size_t capacity,
                           size_t offset) -> size_t {
            ConsoleReaderState &state = *reader;
            if (offset >= state.response_length || !capacity) {
                return 0;
            }

            size_t written = 0;
            size_t position = offset;
            if (position < state.prefix_length) {
                const size_t count = std::min(
                    capacity, state.prefix_length - position);
                memcpy(buffer, state.prefix.data() + position, count);
                written += count;
                position += count;
            }

            if (position >= state.prefix_length &&
                position < state.prefix_length + state.escaped_length) {
                const size_t expected_encoded =
                    position - state.prefix_length;
                if (expected_encoded != state.encoded_cursor) {
                    return 0;
                }

                const size_t prefix_written = written;
                bool stale = false;
                bool busy = false;
                bool copied_chunk = state.raw_offset < state.raw_length;

                while (state.encoded_cursor < state.escaped_length &&
                       written < capacity) {
                    if (state.pending_offset < state.pending_length) {
                        const size_t count = std::min(
                            capacity - written,
                            state.pending_length - state.pending_offset);
                        memcpy(buffer + written,
                               state.pending_escape.data() +
                                   state.pending_offset,
                               count);
                        state.pending_offset += count;
                        written += count;
                        state.encoded_cursor += count;
                        if (state.pending_offset == state.pending_length) {
                            state.pending_offset = 0;
                            state.pending_length = 0;
                        }
                        continue;
                    }

                    if (state.raw_offset < state.raw_length) {
                        state.pending_length = json_escape_byte(
                            static_cast<unsigned char>(
                                state.raw_chunk[state.raw_offset++]),
                            state.pending_escape.data());
                        continue;
                    }

                    if (copied_chunk || state.cursor >= state.end) break;

                    if (!console_log_mutex_ ||
                        xSemaphoreTake(console_log_mutex_, 0) != pdTRUE) {
                        busy = true;
                        break;
                    }

                    const uint64_t live_begin = console_log_begin_pos();
                    stale = console_log_epoch_ != state.epoch ||
                            state.cursor < live_begin ||
                            state.cursor > state.end ||
                            state.end > console_log_write_pos_ ||
                            !console_log_ || !console_log_capacity_;
                    if (!stale) {
                        state.raw_length = static_cast<size_t>(
                            std::min<uint64_t>(
                                state.end - state.cursor,
                                state.raw_chunk.size()));
                        const size_t ring_offset =
                            static_cast<size_t>(state.cursor - live_begin);
                        const size_t ring_at =
                            (console_log_start_ + ring_offset) %
                            console_log_capacity_;
                        size_t first = console_log_capacity_ - ring_at;
                        if (first > state.raw_length) {
                            first = state.raw_length;
                        }
                        memcpy(state.raw_chunk.data(),
                               console_log_ + ring_at, first);
                        if (state.raw_length > first) {
                            memcpy(state.raw_chunk.data() + first,
                                   console_log_, state.raw_length - first);
                        }
                        state.cursor += state.raw_length;
                        state.raw_offset = 0;
                        copied_chunk = true;
                    }

                    xSemaphoreGive(console_log_mutex_);
                    if (stale) break;
                }

                position += written - prefix_written;
                if (stale) return written;
                if (busy && !written) return RESPONSE_TRY_AGAIN;
            }

            if (state.encoded_cursor == state.escaped_length &&
                state.pending_offset == state.pending_length &&
                written < capacity &&
                position >= state.prefix_length + state.escaped_length) {
                const size_t suffix_offset =
                    position - state.prefix_length - state.escaped_length;
                static constexpr char suffix[] = "\"}";
                const size_t count = std::min(
                    capacity - written,
                    sizeof(suffix) - 1 - suffix_offset);
                memcpy(buffer + written, suffix + suffix_offset, count);
                written += count;
            }

            return written;
        };

        response = new (std::nothrow) AsyncPreparedResponse(
            "application/json", reader->response_length,
            std::move(content));
    } catch (const std::bad_alloc &) {
        response = nullptr;
    }

    if (!response || !response->_sourceValid()) {
        delete response;
        request->send(503, "application/json",
                      "{\"ok\":false,\"error\":\"response alloc\"}");
        return;
    }

    request->send(response);
}

void WebUI::mark_snapshots_dirty(uint16_t mask) {
    snapshots_dirty_mask_ |= mask;
}

void WebUI::request_sse_push() {
    sse_push_requested_.store(true, std::memory_order_release);
}

String WebUI::queued_json(const char *result) const {
    String json = "{";
    json_add_bool(json, "ok", true, false);
    json_add_bool(json, "queued", true);
    json_add_string(json, "result", result ? result : "queued");
    json += '}';
    return json;
}

void WebUI::send_queue_result(AsyncWebServerRequest *request,
                              bool queued,
                              const char *result) const {
    if (queued) {
        request->send(202, "application/json", queued_json(result));
        return;
    }
    request->send(503, "application/json",
                  "{\"ok\":false,\"queued\":false,"
                  "\"error\":\"web command queue full\"}");
}

bool WebUI::request_allowed_cached(AsyncWebServerRequest *request) const {
    bool required = true;
    String user;
    String password;
    String whitelist;
    if (cache_mutex_ &&
        xSemaphoreTake(cache_mutex_, pdMS_TO_TICKS(50)) == pdTRUE) {
        required = cached_http_auth_required_;
        user = cached_http_user_;
        password = cached_http_password_;
        whitelist = cached_auth_whitelist_;
        xSemaphoreGive(cache_mutex_);
    }
    if (!required) return true;
    if (request && request->client() &&
        auth_whitelist_matches(request->client()->remoteIP(), whitelist)) {
        return true;
    }
    return request && request->authenticate(user.c_str(), password.c_str());
}

bool WebUI::enqueue_command(WebCommand &&command) {
    const uint8_t kind = command.kind;
    if (!command_mutex_) {
        Log::logf(CAT_GENERAL, LOG_WARN,
                  "[WEB] command queue unavailable kind=%s\n",
                  web_command_name(kind));
        return false;
    }

    if (xSemaphoreTake(command_mutex_, pdMS_TO_TICKS(5)) != pdTRUE) {
        Log::logf(CAT_GENERAL, LOG_WARN,
                  "[WEB] command queue busy kind=%s\n",
                  web_command_name(kind));
        return false;
    }
    const bool queued = command_queue_.push(std::move(command));
    xSemaphoreGive(command_mutex_);
    if (!queued) {
        Log::logf(CAT_GENERAL, LOG_WARN,
                  "[WEB] command queue full kind=%s\n",
                  web_command_name(kind));
    }
    return queued;
}

bool WebUI::enqueue_simple_command(uint8_t kind) {
    WebCommand command;
    command.kind = kind;
    return enqueue_command(std::move(command));
}

void WebUI::drain_commands() {
    if (!command_mutex_) return;
    for (size_t i = 0; i < AC_WEB_COMMANDS_PER_POLL; ++i) {
        WebCommand command;
        if (xSemaphoreTake(command_mutex_, pdMS_TO_TICKS(2)) != pdTRUE) {
            return;
        }
        const bool has_command = command_queue_.pop(command);
        xSemaphoreGive(command_mutex_);
        if (!has_command) break;
        execute_command(command);
    }
}

void WebUI::publish_snapshots(bool force,
                              ServicePendingWork service_pending_work) {
    const uint32_t now = millis();
    const bool periodic_due =
        static_cast<int32_t>(now - last_snapshot_ms_) >=
        static_cast<int32_t>(AC_WEB_SSE_PUSH_INTERVAL_MS);

    uint16_t rebuild_mask = snapshots_dirty_mask_;
    if (force) {
        rebuild_mask |= SNAPSHOT_ALL;
    } else if (periodic_due) {
        rebuild_mask |= SNAPSHOT_PERIODIC;
    }
    if (!rebuild_mask) return;

    next_status_json_.clear();
    next_exports_json_.clear();
    for (SnapshotChannel &channel : snapshot_channels_) {
        channel.next.clear();
    }
    uint16_t completed_mask = 0;
    uint32_t next_status_revision = observed_status_revision_;
    uint32_t next_channel_revisions[SnapshotChannelCount] = {};

    if (rebuild_mask & SNAPSHOT_STATUS) {
        if (status_ && status_->copy_snapshot(next_status_json_,
                                             next_status_revision)) {
            completed_mask |= SNAPSHOT_STATUS;
        }
        if (service_pending_work) service_pending_work();
    }

    if (rebuild_mask & SNAPSHOT_EXPORTS) {
        if (exports_ && exports_->build_status_snapshot(next_exports_json_)) {
            completed_mask |= SNAPSHOT_EXPORTS;
        }
        if (service_pending_work) service_pending_work();
    }

    for (size_t i = 0; i < SnapshotChannelCount; ++i) {
        SnapshotChannel &channel = snapshot_channels_[i];
        if (!(rebuild_mask & channel.mask)) continue;

        if (channel.source &&
            channel.source->copy(channel.next, next_channel_revisions[i])) {
            completed_mask |= channel.mask;
        }
        if (service_pending_work) service_pending_work();
    }
    if (!completed_mask || !cache_mutex_ ||
        xSemaphoreTake(cache_mutex_, 0) != pdTRUE) {
        return;
    }

    bool changed = false;
    if (completed_mask & SNAPSHOT_STATUS) {
        cached_status_json_.swap(next_status_json_);
        changed = observed_status_revision_ != next_status_revision;
        observed_status_revision_ = next_status_revision;
    }
    if (completed_mask & SNAPSHOT_EXPORTS) {
        cached_exports_json_.swap(next_exports_json_);
    }

    for (size_t i = 0; i < SnapshotChannelCount; ++i) {
        SnapshotChannel &channel = snapshot_channels_[i];
        if (completed_mask & channel.mask) {
            channel.cached.swap(channel.next);
            changed |= channel.observed_revision != next_channel_revisions[i];
            channel.observed_revision = next_channel_revisions[i];
        }
    }
    snapshots_dirty_mask_ &= ~completed_mask;
    if (force || periodic_due || (completed_mask & SNAPSHOT_PERIODIC)) {
        last_snapshot_ms_ = now;
    }
    xSemaphoreGive(cache_mutex_);
    if (changed) request_sse_push();
}

void WebUI::execute_command(WebCommand &command) {
    switch (command.kind) {
        case WebCommandConsoleLine:
            execute_console_line(command.text);
            break;
        case WebCommandConsoleClear:
            clear_console_log();
            break;
        default:
            break;
    }
}

void WebUI::execute_console_line(const std::string &line) {
    String command(line.c_str());
    command.trim();
    if (!command.length()) return;
    if (!console_router_) return;

    StringPrint capture(AC_WEB_CONSOLE_COMMAND_OUTPUT_MAX);
    web_console_.execute_line(command, capture, *console_router_);
    String entry = "> ";
    entry += command;
    entry += "\n";
    entry += capture.text();
    append_console_log(entry);
}

bool WebUI::register_routes(HttpRouteModule *const *route_modules,
                            size_t route_module_count) {
    HttpRouteRegistry routes(*server_);

    // Static UI and snapshots
    const auto send_ui = [this](AsyncWebServerRequest *request) {
        send_web_ui(request, status_->ui_language());
    };

    routes.on("/", HTTP_GET, send_ui);
    routes.on(AsyncURIMatcher::exact("/wizard"), HTTP_GET, send_ui);
    for (const auto &asset : WEB_UI_LANGUAGES) {
        routes.on(
            AsyncURIMatcher::exact(asset.url), HTTP_GET,
            [data = asset.data, size = asset.size](AsyncWebServerRequest *request) {
                auto *response = request->beginResponse(
                    200, "application/json", data, size);
                response->addHeader("Content-Encoding", "gzip");
                response->addHeader("Cache-Control", "private, max-age=31536000, immutable");
                request->send(response);
            });
    }

    // Web console and file log
    routes.on(
        AsyncURIMatcher::exact("/api/console"), HTTP_GET,
        [this](AsyncWebServerRequest *request) {
            send_console_snapshot(request);
        });

    routes.on(
        AsyncURIMatcher::exact("/api/console"), HTTP_POST,
        [this](AsyncWebServerRequest *request) {
            JsonDocument doc;
            std::string body;

            if (!http_parse_json_body(request, doc, body)) {
                request->send(400, "application/json",
                              "{\"ok\":false,\"error\":\"bad json\"}");
                return;
            }

            String command;

            if (!json_variant_to_string(doc["cmd"], command)) {
                request->send(400, "application/json",
                              "{\"ok\":false,\"error\":\"missing cmd\"}");
                return;
            }

            command.trim();

            if (!command.length()) {
                request->send(400, "application/json",
                              "{\"ok\":false,\"error\":\"empty cmd\"}");
                return;
            }

            WebCommand queued;
            queued.kind = WebCommandConsoleLine;
            queued.text = command.c_str();

            send_queue_result(request, enqueue_command(std::move(queued)));
        },
        nullptr, http_request_body_handler);

    routes.on(
        AsyncURIMatcher::exact("/api/console/clear"), HTTP_POST,
        [this](AsyncWebServerRequest *request) {
            send_queue_result(request,
                              enqueue_simple_command(WebCommandConsoleClear));
        });

    for (size_t i = 0; i < route_module_count; ++i) {
        if (route_modules && route_modules[i]) {
            route_modules[i]->register_routes(routes);
        }
    }

    server_->onNotFound([](AsyncWebServerRequest *request) {
        request->send(404, "application/json",
                      "{\"ok\":false,\"error\":\"not found\"}");
    });
    return routes.ready();
}

}  // namespace aircannect
