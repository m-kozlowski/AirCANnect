#include "live_http_controller.h"

#include <Arduino.h>
#include "http_route_registry.h"

#include "json_util.h"
#include "live_chart_service.h"
#include "string_util.h"

namespace aircannect {
namespace {

static constexpr uint32_t WEB_LIVE_VIEW_LEASE_MS = 12000;
static constexpr uint32_t WEB_LIVE_BACKPRESSURE_GRACE_MS = 2000;

uint32_t fnv1a32_string(const String &text) {
    uint32_t hash = 2166136261u;
    for (size_t i = 0; i < text.length(); ++i) {
        hash ^= static_cast<uint8_t>(text[i]);
        hash *= 16777619u;
    }
    return hash ? hash : 1u;
}

template <typename JsonOut>
void append_json_float_value(JsonOut &json, float value) {
    append_json_float(json, value);
}

template <typename JsonOut>
void append_live_series(JsonOut &json,
                        const char *key,
                        const LiveChartSeriesBatch &series,
                        bool comma = true) {
    if (comma) json += ',';
    json += '"';
    json += key;
    json += "\":[";

    const size_t count =
        series.count <= series.capacity ? series.count : series.capacity;
    for (size_t i = 0; series.values && series.valid && i < count; ++i) {
        if (i) json += ',';
        if (!series.valid[i]) {
            json += "null";
        } else {
            append_json_float_value(json, series.values[i]);
        }
    }
    json += ']';
}

}  // namespace

bool LiveHttpController::begin(LiveChartService &live) {
    live_ = &live;

    if (!lease_mutex_) {
        lease_mutex_ = xSemaphoreCreateMutexStatic(&lease_mutex_storage_);
    }
    if (!lease_mutex_) return false;

    live_json_.reserve(4096);
    return true;
}

void LiveHttpController::stop() {
    if (live_) {
        live_->set_enabled(false);
        live_->clear_batch();
    }

    if (lease_mutex_ &&
        xSemaphoreTake(lease_mutex_, pdMS_TO_TICKS(20)) == pdTRUE) {
        for (LiveViewLease &lease : leases_) lease = {};
        xSemaphoreGive(lease_mutex_);
    }

    last_live_send_ms_ = 0;
    live_backpressure_since_ms_ = 0;
    live_backpressure_active_ = false;
    live_json_.clear();
}

void LiveHttpController::register_routes(HttpRouteRegistry &server) {
    server.on(AsyncURIMatcher::exact("/api/live/view"), HTTP_POST,
              [this](AsyncWebServerRequest *request) {
        send_live_view_state(request);
    });
}

void LiveHttpController::poll(size_t connected_sse_clients,
                              size_t healthy_sse_clients,
                              uint32_t now_ms) {
    if (!live_) return;

    const bool live_requested =
        connected_sse_clients > 0 && live_view_requested(now_ms);
    bool live_needed = live_requested;
    if (!live_requested || healthy_sse_clients > 0) {
        live_backpressure_since_ms_ = 0;
        live_backpressure_active_ = false;
    } else {
        if (!live_backpressure_active_) {
            live_backpressure_since_ms_ = now_ms;
            live_backpressure_active_ = true;
        }
        live_needed =
            static_cast<int32_t>(now_ms - live_backpressure_since_ms_) <
            static_cast<int32_t>(WEB_LIVE_BACKPRESSURE_GRACE_MS);
    }

    live_->set_enabled(live_needed);
    if (!live_needed) {
        live_->clear_batch();
        last_live_send_ms_ = 0;
    } else {
        publish_live_payload(now_ms);
    }
}

bool LiveHttpController::live_payload(const char *&data,
                                      size_t &length,
                                      uint32_t &generation) const {
    if (!live_generation_ || !live_json_.length()) return false;
    data = live_json_.c_str();
    length = live_json_.length();
    generation = live_generation_;
    return true;
}

LiveHttpMemoryStatus LiveHttpController::memory_status() const {
    LiveHttpMemoryStatus out;
    out.live_length = live_json_.length();
    out.live_capacity = live_json_.capacity();
    return out;
}

bool LiveHttpController::live_view_requested(uint32_t now_ms) {
    if (!lease_mutex_ ||
        xSemaphoreTake(lease_mutex_, pdMS_TO_TICKS(2)) != pdTRUE) {
        return false;
    }

    bool requested = false;
    for (LiveViewLease &lease : leases_) {
        if (!lease.client_hash) continue;
        if (static_cast<int32_t>(now_ms - lease.expires_ms) >= 0) {
            lease = {};
            continue;
        }
        requested = true;
    }
    xSemaphoreGive(lease_mutex_);
    return requested;
}

void LiveHttpController::publish_live_payload(uint32_t now_ms) {
    const LiveChartRuntimeStatus &live = live_->status();
    if (!live.desired && !live.state_dirty) return;

    const bool has_samples =
        live.pressure.count || live.flow.count || live.leak.count ||
        live.inspiratory_pressure.count ||
        live.expiratory_pressure.count || live.spo2.count ||
        live.pulse.count;
    const bool interval_due =
        static_cast<int32_t>(now_ms - last_live_send_ms_) >=
        static_cast<int32_t>(AC_WEB_LIVE_PUSH_INTERVAL_MS);
    const bool heartbeat_due =
        static_cast<int32_t>(now_ms - last_live_send_ms_) >=
        static_cast<int32_t>(AC_WEB_SSE_PUSH_INTERVAL_MS);
    if (has_samples && !interval_due) return;
    if (!has_samples && !live.state_dirty && !heartbeat_due) return;

    uint32_t next_generation = live_generation_ + 1;
    if (next_generation == 0) next_generation = 1;
    live_json_ = "{";
    json_add_int(live_json_, "seq",
                 static_cast<long>(next_generation), false);
    json_add_bool(live_json_, "active", live.desired);
    json_add_bool(live_json_, "attached", live.attached);
    json_add_bool(live_json_, "local_oximetry", live.local_oximetry);
    json_add_int(live_json_, "frames", static_cast<long>(live.frames));
    json_add_int(live_json_, "drops", static_cast<long>(live.drops));
    json_add_int(live_json_, "attach_failures",
                 static_cast<long>(live.attach_failures));
    if (live.last_frame_ms) {
        json_add_int(live_json_, "last_age_ms",
                     now_ms - live.last_frame_ms);
    } else {
        live_json_ += ",\"last_age_ms\":null";
    }
    json_add_string(live_json_, "last_error", live.last_error);

    live_json_ += ",\"samples\":{";
    append_live_series(live_json_, "pressure", live.pressure, false);
    append_live_series(live_json_, "flow", live.flow);
    append_live_series(live_json_, "leak", live.leak);
    append_live_series(live_json_, "inspiratory_pressure",
                       live.inspiratory_pressure);
    append_live_series(live_json_, "expiratory_pressure",
                       live.expiratory_pressure);
    append_live_series(live_json_, "spo2", live.spo2);
    append_live_series(live_json_, "pulse", live.pulse);
    live_json_ += "}}";
    if (live_json_.overflowed()) return;

    live_generation_ = next_generation;
    last_live_send_ms_ = now_ms;
    live_->mark_sent();
}

void LiveHttpController::send_live_view_state(
    AsyncWebServerRequest *request) {
    bool active = false;
    if (request->hasArg("active")) {
        parse_bool_yesno(request->arg("active"), active);
    } else if (request->hasArg("enabled")) {
        parse_bool_yesno(request->arg("enabled"), active);
    }
    const uint32_t client_hash =
        request->hasArg("id") ? fnv1a32_string(request->arg("id")) : 1u;
    const uint32_t now_ms = millis();

    if (!lease_mutex_ ||
        xSemaphoreTake(lease_mutex_, pdMS_TO_TICKS(20)) != pdTRUE) {
        request->send(200, "application/json",
                      active ? "{\"ok\":true,\"active\":true}"
                             : "{\"ok\":true,\"active\":false}");
        return;
    }

    LiveViewLease *empty = nullptr;
    LiveViewLease *oldest = nullptr;
    for (LiveViewLease &lease : leases_) {
        if (lease.client_hash == client_hash) {
            if (active) {
                lease.expires_ms = now_ms + WEB_LIVE_VIEW_LEASE_MS;
            } else {
                lease = {};
            }
            xSemaphoreGive(lease_mutex_);
            request->send(200, "application/json",
                          active ? "{\"ok\":true,\"active\":true}"
                                 : "{\"ok\":true,\"active\":false}");
            return;
        }
        if (!lease.client_hash ||
            static_cast<int32_t>(now_ms - lease.expires_ms) >= 0) {
            lease = {};
            if (!empty) empty = &lease;
            continue;
        }
        if (!oldest ||
            static_cast<int32_t>(lease.expires_ms -
                                 oldest->expires_ms) < 0) {
            oldest = &lease;
        }
    }

    if (active) {
        LiveViewLease *slot = empty ? empty : oldest;
        if (slot) {
            slot->client_hash = client_hash;
            slot->expires_ms = now_ms + WEB_LIVE_VIEW_LEASE_MS;
        }
    }
    xSemaphoreGive(lease_mutex_);

    request->send(200, "application/json",
                  active ? "{\"ok\":true,\"active\":true}"
                         : "{\"ok\":true,\"active\":false}");
}

}  // namespace aircannect
