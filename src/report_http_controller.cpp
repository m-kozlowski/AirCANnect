#include "report_http_controller.h"
#include "report_oximetry_signals.h"
#include "storage_usb.h"

#include "http_route_registry.h"
#include <WebResponseImpl.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#include <algorithm>
#include <limits.h>
#include <memory>
#include <new>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <string_view>
#include <utility>

#include "async_prepared_response.h"
#include "async_deferred_response.h"
#include "http_request_utils.h"
#include "http_response_utils.h"
#include "json_util.h"
#include "large_allocator.h"
#include "night_catalog.h"
#include "report_signal_tile.h"
#include "report_signal_store.h"
#include "report_preferences_service.h"
#include "report_task.h"
#include "runtime_clock.h"
#include "storage_stream_port.h"
#include "string_util.h"

namespace aircannect {
namespace {

constexpr size_t REPORT_HTTP_ETAG_BYTES = 128;
constexpr size_t REPORT_HTTP_PENDING_CAPACITY = 6;
constexpr uint32_t REPORT_HTTP_PENDING_TIMEOUT_MS = 30000;
constexpr size_t REPORT_COMPLETION_JSON_RESERVE = 320;
constexpr size_t REPORT_PREFERENCES_MAX_BODY_BYTES = 2048;

constexpr const char *REPORT_SOURCE_REVISION_HEADER =
    "X-Report-Source-Revision";
constexpr const char *REPORT_GENERATION_HEADER = "X-Report-Generation";
constexpr const char *REPORT_TRACK_HEADER = "X-Report-Track";
constexpr const char *REPORT_LEVEL_HEADER = "X-Report-Level";
constexpr const char *REPORT_FIRST_BLOCK_HEADER = "X-Report-First-Block";
constexpr const char *REPORT_BLOCK_COUNT_HEADER = "X-Report-Block-Count";
constexpr const char *REPORT_PRESENT_BLOCKS_HEADER =
    "X-Report-Present-Blocks";
constexpr const char *REPORT_INTERVAL_HEADER = "X-Report-Interval-Ms";
constexpr const char *REPORT_SCALE_HEADER = "X-Report-Value-Scale";
constexpr const char *REPORT_OFFSET_HEADER = "X-Report-Value-Offset";
constexpr const char *REPORT_PHASE_HEADER = "X-Report-Grid-Phase-Ms";
constexpr const char *REPORT_ENVELOPE_HEADER = "X-Report-Envelope";

enum class PendingKind : uint8_t {
    Summary,
    Events,
    Signal,
    Oximetry,
};

void send_json_error(AsyncWebServerRequest *request,
                     int status,
                     const char *error) {
    if (!request) return;

    auto response = http_json_error_response(status, error);
    if (response) {
        request->send(response.release());
    } else {
        request->send(status);
    }
}

void send_preparing(AsyncWebServerRequest *request) {
    if (!request) return;

    AsyncWebServerResponse *response = request->beginResponse(
        202,
        "application/json",
        "{\"ok\":true,\"state\":\"preparing\"}");
    if (!response) {
        request->send(202,
                      "application/json",
                      "{\"ok\":true,\"state\":\"preparing\"}");
        return;
    }

    response->addHeader("Cache-Control", "no-store");
    response->addHeader("Retry-After", "1");
    request->send(response);
}

void send_night_failure(AsyncWebServerRequest *request,
                        const ReportNightFailureStatus &failure) {
    if (!request || !failure.valid()) return;

    char body[256] = {};
    snprintf(body,
             sizeof(body),
             "{\"ok\":false,\"state\":\"failed\",\"error\":\"%s\","
             "\"source_preservation_failed\":%s}",
             failure.error, failure.source_preservation_failed ? "true" : "false");
    const int status = failure.retryable ? 503 : 404;
    AsyncWebServerResponse *response = request->beginResponse(
        status, "application/json", body);
    if (!response) {
        request->send(status, "application/json", body);
        return;
    }

    response->addHeader("Cache-Control", "no-store");
    if (failure.retryable) {
        char retry_after[12] = {};
        snprintf(retry_after,
                 sizeof(retry_after),
                 "%lu",
                 static_cast<unsigned long>(
                     (failure.retry_after_ms + 999) / 1000));
        response->addHeader("Retry-After", retry_after);
    }
    request->send(response);
}

bool parse_sleep_day(AsyncWebServerRequest *request, SleepDayId &sleep_day) {
    sleep_day = {};
    if (!request || !request->hasArg("night")) return false;

    const String value = request->arg("night");
    return value.length() == 8 &&
           SleepDayId::from_yyyymmdd(value.c_str(), sleep_day);
}

bool parse_uint64_arg(AsyncWebServerRequest *request,
                      const char *name,
                      uint64_t maximum,
                      uint64_t &value) {
    value = 0;
    if (!request || !name || !request->hasArg(name)) return false;

    const String text = request->arg(name);
    if (!text.length()) return false;

    uint64_t parsed = 0;
    for (size_t i = 0; i < text.length(); ++i) {
        const char ch = text.charAt(i);
        if (ch < '0' || ch > '9') return false;

        const uint8_t digit = static_cast<uint8_t>(ch - '0');
        if (parsed > (maximum - digit) / 10) return false;
        parsed = parsed * 10 + digit;
    }

    value = parsed;
    return true;
}

bool parse_level(AsyncWebServerRequest *request,
                 ReportSignalStoreLevel &level,
                 const char *&name) {
    level = ReportSignalStoreLevel::Raw;
    name = "raw";
    if (!request || !request->hasArg("level")) return true;

    const String value = request->arg("level");
    if (value == "raw") return true;
    if (value == "1s") {
        level = ReportSignalStoreLevel::OneSecond;
        name = "1s";
        return true;
    }
    if (value == "10s") {
        level = ReportSignalStoreLevel::TenSeconds;
        name = "10s";
        return true;
    }
    return false;
}

bool etag_matches(const String &values, const char *etag) {
    if (!etag || !etag[0]) return false;
    int start = 0;
    while (start < static_cast<int>(values.length())) {
        int end = values.indexOf(',', start);
        if (end < 0) end = values.length();

        String candidate = values.substring(start, end);
        candidate.trim();
        if (candidate == "*" || candidate == etag) return true;

        // If-None-Match uses weak comparison, so accept either spelling.
        if (candidate.startsWith("W/") && candidate.substring(2) == etag) {
            return true;
        }
        if (strncmp(etag, "W/", 2) == 0 && candidate == etag + 2) {
            return true;
        }
        start = end + 1;
    }
    return false;
}

bool request_etag_matches(AsyncWebServerRequest *request, const char *etag) {
    return request && request->hasHeader("If-None-Match") &&
        etag_matches(request->getHeader("If-None-Match")->value(), etag);
}

std::string_view trim_view(std::string_view value) {
    const size_t first = value.find_first_not_of(" \t");
    if (first == std::string_view::npos) return {};

    const size_t last = value.find_last_not_of(" \t");
    return value.substr(first, last - first + 1);
}

bool encoding_token(std::string_view token, const char *expected) {
    const size_t length = strlen(expected);
    return token.size() == length &&
        strncasecmp(token.data(), expected, length) == 0;
}

float encoding_quality(std::string_view parameters) {
    while (!parameters.empty()) {
        const size_t separator = parameters.find(';');
        const std::string_view parameter = trim_view(
            parameters.substr(0, separator));
        const size_t equals = parameter.find('=');
        if (equals != std::string_view::npos &&
            encoding_token(trim_view(parameter.substr(0, equals)), "q")) {
            const std::string quality(trim_view(parameter.substr(equals + 1)));
            char *end = nullptr;
            const float value = strtof(quality.c_str(), &end);
            if (end != quality.c_str() && *end == '\0' &&
                value >= 0.0f && value <= 1.0f) {
                return value;
            }
            return 0.0f;
        }
        if (separator == std::string_view::npos) break;
        parameters.remove_prefix(separator + 1);
    }
    return 1.0f;
}

bool accepts_deflate(AsyncWebServerRequest *request) {
    if (!request || !request->hasHeader("Accept-Encoding")) return false;

    const AsyncWebHeader *header = request->getHeader("Accept-Encoding");
    if (!header) return false;

    const String value = header->value();
    std::string_view encodings(value.c_str(), value.length());
    bool explicit_deflate = false;
    bool deflate_accepted = false;
    bool wildcard_accepted = false;
    while (!encodings.empty()) {
        const size_t separator = encodings.find(',');
        const std::string_view item = encodings.substr(0, separator);
        const size_t parameters = item.find(';');
        const std::string_view token = trim_view(item.substr(0, parameters));
        const float quality = encoding_quality(
            parameters == std::string_view::npos ? std::string_view()
                                                  : item.substr(parameters + 1));
        if (encoding_token(token, "deflate")) {
            explicit_deflate = true;
            deflate_accepted = quality > 0.0f;
        } else if (encoding_token(token, "*")) {
            wildcard_accepted = quality > 0.0f;
        }
        if (separator == std::string_view::npos) break;
        encodings.remove_prefix(separator + 1);
    }
    return explicit_deflate ? deflate_accepted : wildcard_accepted;
}

void add_common_headers(AsyncWebServerResponse *response,
                        const char *etag,
                        SourceRevision source_revision,
                        uint32_t generation,
                        bool versioned = false,
                        bool vary_accept_encoding = false) {
    if (!response) return;

    response->addHeader("Cache-Control", versioned
        ? "private, max-age=86400, immutable" : "no-cache");
    response->addHeader("Accept-Ranges", "none");
    if (etag && etag[0]) response->addHeader("ETag", etag);
    if (vary_accept_encoding) {
        response->addHeader("Vary", "Accept-Encoding");
    }

    if (source_revision.valid()) {
        char revision[17] = {};
        snprintf(revision,
                 sizeof(revision),
                 "%016llx",
                 static_cast<unsigned long long>(source_revision.value()));
        response->addHeader(REPORT_SOURCE_REVISION_HEADER, revision);
    }
    if (generation != 0) {
        char value[12] = {};
        snprintf(value,
                 sizeof(value),
                 "%lu",
                 static_cast<unsigned long>(generation));
        response->addHeader(REPORT_GENERATION_HEADER, value);
    }
}

void add_signal_headers(AsyncWebServerResponse *response,
                        uint16_t track_index,
                        const char *level,
                        int64_t first_block_start_ms,
                        size_t block_count,
                        const char *present_blocks,
                        uint32_t interval_ms,
                        float value_scale,
                        float value_offset,
                        uint32_t grid_phase_ms,
                        bool envelope) {
    if (!response) return;

    char number[32] = {};
    snprintf(number, sizeof(number), "%u", track_index);
    response->addHeader(REPORT_TRACK_HEADER, number);
    response->addHeader(REPORT_LEVEL_HEADER, level ? level : "raw");
    snprintf(number,
             sizeof(number),
             "%lld",
             static_cast<long long>(first_block_start_ms));
    response->addHeader(REPORT_FIRST_BLOCK_HEADER, number);
    snprintf(number,
             sizeof(number),
             "%u",
             static_cast<unsigned>(block_count));
    response->addHeader(REPORT_BLOCK_COUNT_HEADER, number);
    response->addHeader(
        REPORT_PRESENT_BLOCKS_HEADER, present_blocks ? present_blocks : "");
    snprintf(number, sizeof(number), "%lu",
             static_cast<unsigned long>(interval_ms));
    response->addHeader(REPORT_INTERVAL_HEADER, number);
    snprintf(number, sizeof(number), "%.9g", static_cast<double>(value_scale));
    response->addHeader(REPORT_SCALE_HEADER, number);
    snprintf(number, sizeof(number), "%.9g", static_cast<double>(value_offset));
    response->addHeader(REPORT_OFFSET_HEADER, number);
    snprintf(number, sizeof(number), "%lu",
             static_cast<unsigned long>(grid_phase_ms));
    response->addHeader(REPORT_PHASE_HEADER, number);
    response->addHeader(REPORT_ENVELOPE_HEADER, envelope ? "1" : "0");
}

std::unique_ptr<AsyncWebServerResponse> summary_response(
        std::shared_ptr<const ReportSummaryPage> page, const String &conditional) {
    std::unique_ptr<AsyncWebServerResponse> response;
    if (etag_matches(conditional, page->etag)) {
        response.reset(new (std::nothrow) AsyncBasicResponse(304, "", ""));
    } else {
        response.reset(new (std::nothrow) AsyncPreparedResponse(
            "application/json", page->bytes.size(),
            [page](uint8_t *buffer, size_t capacity, size_t offset) -> size_t {
                if (offset >= page->bytes.size()) return 0;
                const auto count = std::min(capacity, page->bytes.size() - offset);
                memcpy(buffer, page->bytes.data() + offset, count);
                return count;
            }));
    }

    if (!response) return http_json_error_response(503, "response_alloc");
    add_common_headers(response.get(), page->etag, {}, 0);
    return response;
}

void send_not_modified(AsyncWebServerRequest *request,
                       const char *etag,
                       SourceRevision source_revision,
                       uint32_t generation,
                       bool versioned = false,
                       bool vary_accept_encoding = false,
                       const char *update = nullptr) {
    AsyncWebServerResponse *response = request->beginResponse(304);
    if (!response) {
        request->send(304);
        return;
    }

    add_common_headers(response,
                       etag,
                       source_revision,
                       generation,
                       versioned,
                       vary_accept_encoding);
    if (update) response->addHeader("X-Report-Update", update);
    request->send(response);
}

bool plot_version_matches(AsyncWebServerRequest *request,
                          SourceRevision revision,
                          uint32_t generation) {
    if (!request->hasArg("v")) return true;

    char version[32] = {};
    snprintf(version, sizeof(version), "%lu.%016llx",
             static_cast<unsigned long>(generation),
             static_cast<unsigned long long>(revision.value()));
    if (request->arg("v") == version) return true;

    send_json_error(request, 409, "report_version_changed");
    return false;
}

bool format_night_etag(const ReportNightQuery &query,
                       char *out,
                       size_t out_size) {
    char day[9] = {};
    if (query.state != ReportStoreQueryState::Ready ||
        !query.sleep_day.format_yyyymmdd(day, sizeof(day))) {
        return false;
    }

    const int written = snprintf(
        out,
        out_size,
        "\"night-%s-%016llx-%08lx-%u\"",
        day,
        static_cast<unsigned long long>(query.source_revision.value()),
        static_cast<unsigned long>(query.generation),
        static_cast<unsigned>(query.view.night.compression_version));
    return written > 0 && static_cast<size_t>(written) < out_size;
}

bool format_events_etag(const ReportEventFileQuery &query,
                        char *out,
                        size_t out_size) {
    char day[9] = {};
    if (query.state != ReportStoreQueryState::Ready ||
        !query.sleep_day.format_yyyymmdd(day, sizeof(day))) {
        return false;
    }

    const int written = snprintf(
        out,
        out_size,
        "\"events-%s-%016llx-%08lx\"",
        day,
        static_cast<unsigned long long>(query.source_revision.value()),
        static_cast<unsigned long>(query.generation));
    return written > 0 && static_cast<size_t>(written) < out_size;
}

bool format_signal_etag(const ReportSignalRangeQuery &query,
                        char *out,
                        size_t out_size) {
    char day[9] = {};
    if (query.state != ReportStoreQueryState::Ready ||
        !query.track.sleep_day.format_yyyymmdd(day, sizeof(day))) {
        return false;
    }

    const int written = snprintf(
        out,
        out_size,
        "W/\"signal-%s-%016llx-%08lx-%u-%u-%lu-%u-%lld-%u\"",
        day,
        static_cast<unsigned long long>(
            query.track.source_revision.value()),
        static_cast<unsigned long>(query.track.generation),
        static_cast<unsigned>(query.track.signal),
        static_cast<unsigned>(query.track.track_index),
        static_cast<unsigned long>(query.track.sample_interval_ms),
        static_cast<unsigned>(query.level),
        static_cast<long long>(query.first_block_start_ms),
        static_cast<unsigned>(query.block_count));
    return written > 0 && static_cast<size_t>(written) < out_size;
}

bool report_task_available(AsyncWebServerRequest *request,
                           const ReportTask &report_task) {
    if (StorageUsb::suspended()) {
        send_json_error(request, 503, "storage_usb");
        return false;
    }
    const ReportTaskControlSnapshot status = report_task.control_snapshot();
    if (!status.initialized) {
        send_json_error(request, 503, "report_unavailable");
        return false;
    }
    if (!report_task.storage_available()) {
        send_json_error(request, 503, "storage_unavailable");
        return false;
    }

    if (!status.task_started) {
        send_preparing(request);
        return false;
    }
    return true;
}

bool begin_missing_night(AsyncWebServerRequest *request,
                         ReportTask &report_task,
                         SleepDayId sleep_day,
                         uint32_t generation,
                         bool metadata_pending = false) {
    const auto intent = metadata_pending
        ? ReportRequestIntent::LoadMetadata : ReportRequestIntent::Build;
    ReportNightFailureStatus failure;
    if (report_task.night_failure(sleep_day, failure, 20, intent)) {
        send_night_failure(request, failure);
        return false;
    }

    if (!metadata_pending && report_task.control_snapshot().builds_deferred) {
        send_json_error(request, 507, "report_storage_low_space");
        return false;
    }

    const OperationAdmission admitted = report_task.request_night(
        sleep_day,
        ReportRequestPriority::Foreground,
        generation,
        false,
        intent);
    if (admitted == OperationAdmission::Busy) {
        send_json_error(request, 503, "report_queue_busy");
        return false;
    }

    if (admitted == OperationAdmission::Rejected) {
        send_json_error(request, 503, "report_queue_unavailable");
        return false;
    }

    send_preparing(request);
    return false;
}

bool handle_query_state(AsyncWebServerRequest *request,
                        ReportTask &report_task,
                        SleepDayId sleep_day,
                        ReportStoreQueryState state,
                        uint32_t generation) {
    switch (state) {
        case ReportStoreQueryState::Ready:
            return true;
        case ReportStoreQueryState::Unavailable:
            send_json_error(request, 503, "report_unavailable");
            return false;
        case ReportStoreQueryState::CatalogPending:
            send_preparing(request);
            return false;
        case ReportStoreQueryState::NightMissing:
            send_json_error(request, 404, "no_such_night");
            return false;
        case ReportStoreQueryState::HistoryTimeUnresolved:
            send_json_error(request, 409, "report_history_time_unresolved");
            return false;
        case ReportStoreQueryState::LayoutBlocked:
            send_json_error(request, 409, "report_layout_night_blocked");
            return false;
        case ReportStoreQueryState::StorePending:
            return begin_missing_night(
                request, report_task, sleep_day, generation);
        case ReportStoreQueryState::MetadataPending:
            return begin_missing_night(
                request, report_task, sleep_day, generation, true);
        case ReportStoreQueryState::TrackMissing:
            send_json_error(request, 404, "signal_not_available");
            return false;
        case ReportStoreQueryState::InvalidRange:
            send_json_error(request, 400, "bad_signal_range");
            return false;
    }
    send_json_error(request, 500, "report_query_invalid");
    return false;
}

size_t track_first_slot(const ReportSignalStoreTrack &track,
                        int64_t first_block_start_ms) {
    return static_cast<size_t>(
        (first_block_start_ms - track.first_block_start_ms) /
        REPORT_SIGNAL_STORE_BLOCK_MS);
}

bool track_block_present(const ReportSignalStoreTrack &track, size_t slot) {
    return slot < track.block_slot_count &&
        (track.present_blocks[slot / 8] & (1u << (slot % 8))) != 0;
}

bool format_present_blocks(const ReportSignalRangeQuery &query,
                           char *out,
                           size_t out_size) {
    if (!out || out_size <= query.block_count) return false;

    const size_t first_slot = track_first_slot(
        query.track, query.first_block_start_ms);
    for (size_t i = 0; i < query.block_count; ++i) {
        out[i] = track_block_present(query.track, first_slot + i) ? '1' : '0';
    }
    out[query.block_count] = '\0';
    return true;
}

struct HttpStreamRef {
    std::shared_ptr<const ReportSignalStoreCatalog> generation_owner;
    StorageStreamPort *port = nullptr;
    std::shared_ptr<StorageByteStream> stream;
    size_t size = 0;
    size_t source_offset = 0;
    bool finished = false;

    ~HttpStreamRef() { finish(false); }

    void finish(bool complete) {
        if (finished || !port || !stream) return;
        port->finish(*stream, complete);
        finished = true;
    }
};

}  // namespace

struct ReportHttpController::PendingResponses {
    struct Entry {
        std::shared_ptr<const ReportSignalStoreCatalog> generation_owner;
        std::shared_ptr<const ReportOximetryCatalog> archive;
        const ReportOximetryRecording *recording = nullptr;
        PendingKind kind = PendingKind::Events;
        ReportSummaryView view = ReportSummaryView::Night;
        String conditional;
        std::shared_ptr<AsyncDeferredResponse::State> response;
        StorageStreamCommand command;
        std::shared_ptr<StorageByteStream> stream;
        StorageStreamCommand sidecar_command;
        std::shared_ptr<StorageByteStream> sidecar_stream;
        uint32_t deadline_ms = 0;
        uint64_t response_size = 0;
        uint64_t raw_response_size = 0;
        SleepDayId sleep_day;
        SourceRevision source_revision;
        uint32_t generation = 0;
        bool versioned = false;
        bool raw_attached = false;
        bool deflate_active = false;
        bool sidecar_attached = false;
        size_t header_used = 0;
        uint16_t track_index = 0;
        uint32_t interval_ms = 0;
        float value_scale = 0;
        float value_offset = 0;
        uint32_t grid_phase_ms = 0;
        int64_t first_block_start_ms = 0;
        size_t block_count = 0;
        bool envelope = false;
        uint8_t tile_header[ReportSignalTile::HeaderBytes] = {};
        uint8_t sidecar_header[ReportSignalTile::HeaderBytes] = {};
        char etag[REPORT_HTTP_ETAG_BYTES] = {};
        char level[8] = {};
        char present_blocks[REPORT_SIGNAL_STORE_MAX_BLOCKS + 1] = {};

        bool used() const { return kind == PendingKind::Summary || raw_response_size != 0; }
    };

    StaticSemaphore_t mutex_storage = {};
    SemaphoreHandle_t mutex = nullptr;
    Entry entries[REPORT_HTTP_PENDING_CAPACITY] = {};
    void submit(AsyncWebServerRequest *request, Entry entry, uint32_t media_revision);
};

ReportHttpController::ReportHttpController() = default;
ReportHttpController::~ReportHttpController() = default;

void ReportHttpController::register_routes(HttpRouteRegistry &server) {
    server.on(AsyncURIMatcher::exact("/api/report/summary"), HTTP_GET,
              [this](AsyncWebServerRequest *request) {
        send_summary(request);
    });
    server.on(AsyncURIMatcher::exact("/api/report/result"), HTTP_GET,
              [this](AsyncWebServerRequest *request) {
        send_result(request);
    });
    server.on(AsyncURIMatcher::exact("/api/report/plot"), HTTP_GET,
              [this](AsyncWebServerRequest *request) {
        send_plot(request);
    });
    server.on(AsyncURIMatcher::exact("/api/report/preferences"), HTTP_GET,
              [this](AsyncWebServerRequest *request) {
        send_preferences(request);
    });
    server.on(
        AsyncURIMatcher::exact("/api/report/preferences"), HTTP_POST,
        [this](AsyncWebServerRequest *request) {
            send_preferences_update(request);
        },
        nullptr, http_request_body_handler);
}

void ReportHttpController::begin(ReportTask &report_task,
                                 ReportPreferencesService &preferences,
                                 StorageStreamPort &stream_port) {
    report_task_ = &report_task;
    preferences_ = &preferences;
    stream_port_ = &stream_port;
    observed_oximetry_identity_ = 0;
    completion_serial_ = 0;

    if (completion_snapshot_.begin(REPORT_COMPLETION_JSON_RESERVE) &&
        completion_json_.reserve(REPORT_COMPLETION_JSON_RESERVE)) {
        completion_json_ = "{\"serial\":0}";
        (void)completion_snapshot_.replace(completion_json_);
    }

    if (!pending_) pending_.reset(new (std::nothrow) PendingResponses());
    if (pending_ && !pending_->mutex) {
        pending_->mutex =
            xSemaphoreCreateMutexStatic(&pending_->mutex_storage);
    }
    (void)preference_commands_.begin();
}

bool ReportHttpController::release_media() {
    poll_preference_commands();
    if (!pending_ || !pending_->mutex) return true;
    if (xSemaphoreTake(pending_->mutex, 0) != pdTRUE) return false;

    for (auto &entry : pending_->entries) {
        if (!entry.used()) continue;
        if (entry.stream) stream_port_->finish(*entry.stream, false);
        if (entry.sidecar_stream) stream_port_->finish(*entry.sidecar_stream, false);
        entry.response->publish(http_json_error_response(503, "storage_usb"));
        entry = {};
    }
    xSemaphoreGive(pending_->mutex);
    return true;
}

void ReportHttpController::poll() {
    if (StorageUsb::suspended()) {
        (void)release_media();
        return;
    }
    publish_completion();
    poll_preference_commands();

    if (!stream_port_ || !pending_ || !pending_->mutex) return;

    const uint32_t now_ms = millis();
    for (PendingResponses::Entry &slot : pending_->entries) {
        if (xSemaphoreTake(pending_->mutex, 0) != pdTRUE) return;
        if (!slot.used()) {
            xSemaphoreGive(pending_->mutex);
            continue;
        }

        // Moving leaves the raw response size in the slot, reserving it while poll
        // consults storage without holding the HTTP admission mutex.
        PendingResponses::Entry entry = std::move(slot);
        xSemaphoreGive(pending_->mutex);

        auto finish_stream = [this](
                                 std::shared_ptr<StorageByteStream> &stream) {
            if (stream) stream_port_->finish(*stream, false);
        };

        const bool expired = entry.response->cancelled();
        if (expired) {
            finish_stream(entry.stream);
            finish_stream(entry.sidecar_stream);
        }

        const bool timed_out =
            millis_deadline_reached(now_ms, entry.deadline_ms);
        if (entry.kind == PendingKind::Summary) {
            bool waiting = false;
            const auto page = expired || timed_out ? nullptr :
                report_task_->summary_page(entry.sleep_day, entry.view, waiting);
            xSemaphoreTake(pending_->mutex, portMAX_DELAY);
            if (waiting) slot = std::move(entry);
            else slot = {};
            xSemaphoreGive(pending_->mutex);

            if (!expired && !waiting) {
                entry.response->publish(page ? summary_response(page, entry.conditional) :
                    http_json_error_response(503, timed_out ? "report_month_timeout" : "summary_alloc"));
            }
            continue;
        }
        StorageStreamStatus status;
        bool waiting = false;

        auto fallback_to_raw = [&] {
            finish_stream(entry.sidecar_stream);
            entry.sidecar_stream.reset();
            entry.sidecar_attached = false;
            entry.deflate_active = false;
            entry.sidecar_command = {};
            entry.header_used = 0;
            entry.response_size = entry.raw_response_size;
            status = StorageStreamStatus();
        };

        if (!expired && !timed_out && !entry.sidecar_command.path.empty()) {
            if (!entry.sidecar_stream) {
                if (!stream_port_->request_stream(
                        entry.sidecar_command,
                        entry.sidecar_stream,
                        status.error,
                        sizeof(status.error))) {
                    if (strcmp(status.error, "stream_busy") == 0 ||
                        strcmp(status.error, "stream_slots_full") == 0) {
                        waiting = true;
                    } else {
                        fallback_to_raw();
                    }
                }
            }

            if (!waiting && entry.sidecar_stream &&
                !stream_port_->status(*entry.sidecar_stream, status)) {
                waiting = true;
            }

            if (!waiting) {
                if (status.state == StorageStreamState::Preparing) {
                    waiting = true;
                } else if (status.state == StorageStreamState::Error ||
                           status.state == StorageStreamState::Cancelled) {
                    fallback_to_raw();
                } else if (status.state != StorageStreamState::Ready) {
                    fallback_to_raw();
                } else if (status.size <= ReportSignalTile::HeaderBytes) {
                    fallback_to_raw();
                } else if (!entry.sidecar_attached) {
                    if (!stream_port_->attach(*entry.sidecar_stream)) {
                        waiting = true;
                    } else {
                        entry.sidecar_attached = true;
                    }
                }
            }

            if (!waiting && !entry.deflate_active && !entry.sidecar_command.path.empty() &&
                entry.sidecar_attached) {
                if (entry.header_used < ReportSignalTile::HeaderBytes) {
                    const StorageStreamRead read = stream_port_->read(
                        *entry.sidecar_stream,
                        entry.sidecar_header + entry.header_used,
                        ReportSignalTile::HeaderBytes - entry.header_used,
                        entry.header_used);
                    if (read.state == StorageStreamReadState::Data &&
                        read.bytes > 0) {
                        entry.header_used += read.bytes;
                        if (entry.header_used < ReportSignalTile::HeaderBytes) {
                            waiting = true;
                        }
                    } else if (read.state == StorageStreamReadState::Retry) {
                        waiting = true;
                    } else {
                        StorageStreamStatus read_status;
                        if (stream_port_->status(*entry.sidecar_stream,
                                                 read_status)) {
                            status = read_status;
                        }
                        fallback_to_raw();
                    }
                }

                if (!waiting && !entry.sidecar_command.path.empty() &&
                    entry.header_used == ReportSignalTile::HeaderBytes) {
                    ReportSignalTile expected_tile;
                    memcpy(expected_tile.header,
                           entry.tile_header,
                           ReportSignalTile::HeaderBytes);
                    if (!expected_tile.matches(entry.sidecar_header,
                                               entry.header_used,
                                               status.size)) {
                        fallback_to_raw();
                    } else {
                        entry.deflate_active = true;
                        entry.response_size =
                            status.size - entry.header_used;
                    }
                }
            }
        }

        if (!expired && !timed_out && !waiting &&
            !entry.deflate_active) {
            if (!entry.stream) {
                if (!stream_port_->request_stream(entry.command,
                                                  entry.stream,
                                                  status.error,
                                                  sizeof(status.error))) {
                    if (strcmp(status.error, "stream_busy") != 0 &&
                        strcmp(status.error, "stream_slots_full") != 0) {
                        status.state = StorageStreamState::Error;
                    }
                }
            }
            if (entry.stream) {
                (void)stream_port_->status(*entry.stream, status);
            }
            if (status.state == StorageStreamState::Preparing) {
                waiting = true;
            } else if (status.state == StorageStreamState::Ready &&
                       entry.stream && status.size == entry.raw_response_size) {
                if (!entry.raw_attached) entry.raw_attached = stream_port_->attach(*entry.stream);
                waiting = !entry.raw_attached;
            }
        }

        // Admission now protects the source range. Check its version after
        // admission so a concurrent append cannot enter under an old cache key.
        const bool admitted = !expired && !timed_out && !waiting &&
            status.state == StorageStreamState::Ready && (entry.raw_attached || entry.deflate_active);
        bool version_changed = false;
        if (admitted && entry.kind == PendingKind::Oximetry) {
            const auto current = report_task_->catalog_json_snapshot();
            version_changed = !current || !current->oximetry;
            if (!version_changed && current->oximetry != entry.archive) {
                const auto &previous = *entry.recording;
                const auto *r = current->recording(previous.source, previous.id, previous.noon_s);
                version_changed = !r || !r->planes || !r->same_track(previous);
            }
        } else if (admitted) {
            const ReportNightQuery current = report_task_->query_night(entry.sleep_day);
            if (current.state == ReportStoreQueryState::CatalogPending) {
                // query_night queued the missing page. Keep the protected range
                // and its original version until the worker can answer.
                waiting = true;
            } else {
                version_changed = current.state != ReportStoreQueryState::Ready ||
                    current.source_revision != entry.source_revision || current.generation != entry.generation;
            }
        }

        const bool keep_pending = !expired && !timed_out &&
            !version_changed && waiting;

        xSemaphoreTake(pending_->mutex, portMAX_DELAY);
        if (keep_pending) slot = std::move(entry);
        else slot = {};
        xSemaphoreGive(pending_->mutex);

        if (keep_pending || expired) continue;

        PendingResponses::Entry ready = std::move(entry);
        if (version_changed) {
            finish_stream(ready.stream);
            finish_stream(ready.sidecar_stream);
            ready.response->publish(
                http_json_error_response(409, "report_version_changed"));
            return;
        }
        if (timed_out) {
            finish_stream(ready.stream);
            finish_stream(ready.sidecar_stream);
            ready.response->publish(
                http_json_error_response(503, "report_stream_timeout"));
            return;
        }
        if (status.state == StorageStreamState::Error ||
            status.state == StorageStreamState::Cancelled) {
            finish_stream(ready.stream);
            finish_stream(ready.sidecar_stream);
            ready.response->publish(http_json_error_response(
                503, status.error[0] ? status.error : "report_stream_failed"));
            return;
        }
        const bool use_deflate = ready.deflate_active;
        const uint64_t source_size = use_deflate
            ? ready.response_size + ready.header_used
            : ready.raw_response_size;
        std::shared_ptr<StorageByteStream> *output_stream = use_deflate
            ? &ready.sidecar_stream : &ready.stream;
        const bool output_attached = use_deflate
            ? ready.sidecar_attached
            : ready.raw_attached;
        if (source_size > static_cast<uint64_t>(SIZE_MAX) ||
            status.state != StorageStreamState::Ready ||
            status.size != source_size || !*output_stream ||
            !output_attached) {
            finish_stream(ready.stream);
            finish_stream(ready.sidecar_stream);
            ready.response->publish(
                http_json_error_response(503, "report_stream_unavailable"));
            return;
        }

        std::shared_ptr<HttpStreamRef> ref = std::make_shared<HttpStreamRef>();
        if (!ref) {
            finish_stream(ready.stream);
            finish_stream(ready.sidecar_stream);
            ready.response->publish(http_json_error_response(503, "response_alloc"));
            return;
        }
        ref->port = stream_port_;
        ref->generation_owner = std::move(ready.generation_owner);
        ref->stream = use_deflate
            ? std::move(ready.sidecar_stream)
            : std::move(ready.stream);
        ref->size = static_cast<size_t>(ready.response_size);
        ref->source_offset = use_deflate ? ReportSignalTile::HeaderBytes : 0;

        AsyncWebServerResponse *response = new (std::nothrow)
            AsyncPreparedResponse(
                "application/octet-stream",
                static_cast<size_t>(ready.response_size),
                [ref](uint8_t *buffer,
                      size_t max_length,
                      size_t offset) -> PreparedByteRead {
                    if (!buffer || !ref || !ref->port || !ref->stream) {
                        return {};
                    }

                    const StorageStreamRead read = ref->port->read(
                        *ref->stream,
                        buffer,
                        max_length,
                        ref->source_offset + offset);
                    if (read.state == StorageStreamReadState::Retry) {
                        return {PreparedByteReadState::Retry, 0, read.wait};
                    }
                    if (read.state != StorageStreamReadState::Data) return {};
                    if (offset <= ref->size &&
                        read.bytes >= ref->size - offset) {
                        ref->finish(true);
                    }
                    return {PreparedByteReadState::Data, read.bytes};
                });
        if (!response) {
            ref->finish(false);
            finish_stream(ready.stream);
            finish_stream(ready.sidecar_stream);
            ready.response->publish(http_json_error_response(503, "response_alloc"));
            return;
        }

        add_common_headers(response,
                           ready.etag,
                           ready.source_revision,
                           ready.generation,
                           ready.versioned,
                           ready.kind == PendingKind::Signal || ready.kind == PendingKind::Oximetry);
        if (use_deflate) response->addHeader("Content-Encoding", "deflate");
        if (ready.kind == PendingKind::Signal) {
            add_signal_headers(response,
                               ready.track_index,
                               ready.level,
                               ready.first_block_start_ms,
                               ready.block_count,
                               ready.present_blocks,
                               ready.interval_ms,
                               ready.value_scale,
                               ready.value_offset,
                               ready.grid_phase_ms,
                               ready.envelope);
        }
        ready.response->publish(
            std::unique_ptr<AsyncWebServerResponse>(response));
        return;
    }

}

const PublishedJsonSnapshot &
ReportHttpController::preferences_snapshot() const {
    return preferences_->snapshot();
}

uint32_t ReportHttpController::next_preference_request_id() {
    uint32_t id = next_preference_request_.fetch_add(
        1, std::memory_order_relaxed);
    if (id != 0) return id;

    id = next_preference_request_.fetch_add(1, std::memory_order_relaxed);
    return id == 0 ? 1 : id;
}

void ReportHttpController::poll_preference_commands() {
    if (!preferences_) return;

    if (pending_preference_command_.request_id == 0 &&
        !preference_commands_.pop(pending_preference_command_)) {
        return;
    }
    if (StorageUsb::suspended() ||
        pending_preference_command_.media_revision != StorageUsb::status().revision) {
        if (!preferences_->reject_update(pending_preference_command_.request_id,
                                          "storage_usb")) return;
        pending_preference_command_ = {};
        return;
    }
    if (!preferences_->ready_for_update()) return;

    const OperationAdmission admission = preferences_->update(
        pending_preference_command_.body.data(),
        pending_preference_command_.body.size(),
        pending_preference_command_.request_id);
    if (admission == OperationAdmission::Busy) return;

    pending_preference_command_ = {};
}

void ReportHttpController::send_preferences(
    AsyncWebServerRequest *request) const {
    if (StorageUsb::suspended()) {
        send_json_error(request, 503, "storage_usb");
        return;
    }
    if (!request || !preferences_) {
        send_json_error(request, 503, "preferences_unavailable");
        return;
    }

    AsyncWebServerResponse *response = nullptr;
    const JsonSnapshotResponse result =
        preferences_->snapshot().prepare_response(response);
    if (result == JsonSnapshotResponse::Busy) {
        send_json_error(request, 503, "preferences_busy");
        return;
    }
    if (result != JsonSnapshotResponse::Ready) {
        send_json_error(request, 503, "response_alloc");
        return;
    }

    response->addHeader("Cache-Control", "no-store");
    request->send(response);
}

void ReportHttpController::send_preferences_update(
    AsyncWebServerRequest *request) {
    if (StorageUsb::suspended()) {
        send_json_error(request, 503, "storage_usb");
        return;
    }
    const uint32_t media_revision = StorageUsb::status().revision;
    JsonDocument document;
    std::string body;
    if (!http_parse_json_body(request, document, body) ||
        !document.is<JsonObject>() || body.empty() ||
        body.size() > REPORT_PREFERENCES_MAX_BODY_BYTES) {
        send_json_error(request, 400, "bad_preferences");
        return;
    }

    PreferenceCommand command;
    command.request_id = next_preference_request_id();
    command.media_revision = media_revision;
    command.body = std::move(body);
    const uint32_t request_id = command.request_id;
    if (!preference_commands_.push(std::move(command))) {
        send_json_error(request, 503, "preferences_queue_full");
        return;
    }

    char response[96] = {};
    snprintf(response, sizeof(response),
             "{\"ok\":true,\"queued\":true,\"request\":%lu}",
             static_cast<unsigned long>(request_id));
    request->send(202, "application/json", response);
}

void ReportHttpController::send_summary(
    AsyncWebServerRequest *request) const {
    const auto media_revision = StorageUsb::status().revision;
    if (!report_task_ || !report_task_available(request, *report_task_)) return;

    if (request->hasArg("days") || request->hasArg("sessions")) {
        uint64_t days = 0;
        SleepDayId end;
        if (!parse_sleep_day(request, end)) {
            send_json_error(request, 400, "bad_period");
            return;
        }
        ReportPeriodKey key;
        key.end = end;
        if (request->hasArg("sessions")) {
            if (request->hasArg("days") || !request->hasArg("v")) {
                send_json_error(request, 400, "bad_session_selection");
                return;
            }
            const auto night = report_task_->query_night(end);
            if (night.state != ReportStoreQueryState::Ready) {
                send_json_error(request, 409, "session_statistics_report_unavailable");
                return;
            }
            if (!plot_version_matches(request, night.source_revision, night.generation)) return;

            key.days = 1;
            key.source_revision = night.source_revision;
            key.generation = night.generation;
            try {
                auto selection = std::make_shared<ReportSessionSelection>();
                const String value = request->arg("sessions");
                const char *p = value.c_str();
                while (*p) {
                    char *end = nullptr;
                    if (*p < '0' || *p > '9') break;
                    const unsigned long index = strtoul(p, &end, 10);
                    if (index > UINT16_MAX || (*end && *end != ',') ||
                        (*end == ',' && !end[1]) ||
                        (!selection->empty() && index <= selection->back())) break;
                    selection->push_back(index);
                    p = *end ? end + 1 : end;
                }
                if (*p || selection->empty()) {
                    send_json_error(request, 400, "bad_session_selection");
                    return;
                }
                key.sessions = std::move(selection);
            } catch (const std::bad_alloc &) {
                send_json_error(request, 503, "session_statistics_alloc");
                return;
            }
        } else {
            if (!parse_uint64_arg(request, "days", 365, days)) {
                send_json_error(request, 400, "bad_period");
                return;
            }
            key.days = days;
        }
        if (!key.valid()) { send_json_error(request, 400, "bad_period"); return; }
        std::shared_ptr<const ReportPeriodResult> period;
        const bool retry = request->hasHeader("X-Report-Retry") &&
            request->getHeader("X-Report-Retry")->value() == "1";

        if (report_task_->request_period(key, &period, retry) != OperationAdmission::Accepted) {
            send_json_error(request, 503, "period_busy");
            return;
        }

        if (!period) {
            send_preparing(request);
            return;
        }
        if (period->error[0]) { send_json_error(request, 503, period->error); return; }
        char etag[64];
        snprintf(etag, sizeof(etag), "\"period-v3-%08ld-%u-%016llx\"",
                 static_cast<long>(end.epoch_days()), key.days,
                 static_cast<unsigned long long>(period->revision));
        if (request_etag_matches(request, etag)) { send_not_modified(request, etag, {}, 0); return; }
        auto *response = new (std::nothrow) AsyncPreparedResponse("application/json", period->body.length(),
            [period](uint8_t *buffer, size_t capacity, size_t offset) -> size_t {
                if (!buffer || offset >= period->body.length()) return 0;
                const size_t count = std::min(capacity, period->body.length() - offset);
                memcpy(buffer, period->body.c_str() + offset, count);
                return count;
            });
        if (!response) { send_json_error(request, 503, "response_alloc"); return; }
        add_common_headers(response, etag, {}, 0);
        request->send(response);
        return;
    }

    report_task_->request_oximetry_index();
    const auto summary = report_task_->catalog_json_snapshot();
    if (!summary) {
        if (report_task_->indexed_days_snapshot()) {
            send_json_error(request, 503, "summary_alloc");
        } else {
            send_preparing(request);
        }
        return;
    }
    const auto view = request->hasArg("month") ? ReportSummaryView::Month :
                      request->hasArg("trend") ? ReportSummaryView::Trend : ReportSummaryView::Night;
    SleepDayId day;
    if (unsigned(request->hasArg("month")) + request->hasArg("trend") + request->hasArg("night") > 1 ||
        (view == ReportSummaryView::Month && !SleepDayId::from_yyyymmdd(request->arg("month").c_str(), day)) ||
        (view == ReportSummaryView::Trend && !SleepDayId::from_yyyymmdd(request->arg("trend").c_str(), day)) ||
        (request->hasArg("night") && !parse_sleep_day(request, day))) {
        send_json_error(request, 400, "bad_report_date");
        return;
    }
    bool awaiting_month = false;
    const auto page = report_task_->summary_page(day, view, awaiting_month);
    const String conditional = request->hasHeader("If-None-Match")
        ? request->getHeader("If-None-Match")->value() : String();
    if (!page) {
        if (!awaiting_month || !pending_) {
            send_json_error(request, 503, "response_alloc");
            return;
        }
        PendingResponses::Entry entry;
        entry.kind = PendingKind::Summary;
        entry.sleep_day = day;
        entry.view = view;
        entry.conditional = conditional;
        pending_->submit(request, std::move(entry), media_revision);
        return;
    }
    auto response = summary_response(page, conditional);
    if (response) request->send(response.release());
    else request->send(503);
}

void ReportHttpController::send_result(AsyncWebServerRequest *request) {
    if (!report_task_ || !report_task_available(request, *report_task_)) return;

    SleepDayId sleep_day;
    if (!parse_sleep_day(request, sleep_day)) {
        send_json_error(request, 400, "bad_night");
        return;
    }

    const ReportNightQuery query = report_task_->query_night(sleep_day);
    if (!handle_query_state(request,
                            *report_task_,
                            sleep_day,
                            query.state,
                            next_generation())) {
        return;
    }

    ReportNightFailureStatus failure;
    const bool failed = report_task_->night_failure(sleep_day, failure);
    const bool deferred = report_task_->control_snapshot().builds_deferred;
    const char *update = failed ? failure.error : query.outdated
        ? deferred ? "report_storage_low_space" : "pending" : "";
    if (query.outdated && !failed && !deferred) {
        (void)report_task_->request_night(
            sleep_day, ReportRequestPriority::Foreground, next_generation(), false);
    }

    char etag[REPORT_HTTP_ETAG_BYTES] = {};
    (void)format_night_etag(query, etag, sizeof(etag));
    if (request_etag_matches(request, etag)) {
        send_not_modified(
            request, etag, query.source_revision, query.generation, false, false, update);
        return;
    }

    const std::shared_ptr<const LargeByteBuffer> metadata = query.metadata;
    AsyncWebServerResponse *response = new (std::nothrow)
        AsyncPreparedResponse(
            "application/octet-stream",
            metadata->size(),
            [metadata](uint8_t *buffer,
                       size_t max_length,
                       size_t offset) -> size_t {
                if (!buffer || offset >= metadata->size()) return 0;

                const size_t copied = std::min(
                    max_length, metadata->size() - offset);
                memcpy(buffer, metadata->data() + offset, copied);
                return copied;
            });
    if (!response) {
        send_json_error(request, 503, "response_alloc");
        return;
    }

    add_common_headers(
        response, etag, query.source_revision, query.generation);
    response->addHeader("X-Report-Update", update);
    request->send(response);
}

void ReportHttpController::send_plot(AsyncWebServerRequest *request) {
    const uint32_t media_revision = StorageUsb::status().revision;
    if (!report_task_ || !stream_port_) {
        send_json_error(request, 503, "report_unavailable");
        return;
    }
    if (!report_task_available(request, *report_task_)) {
        return;
    }

    SleepDayId sleep_day;
    if (!parse_sleep_day(request, sleep_day)) {
        send_json_error(request, 400, "bad_night");
        return;
    }
    if (!request->hasArg("part")) {
        send_json_error(request, 400, "missing_plot_part");
        return;
    }

    PendingResponses::Entry pending;
    pending.sleep_day = sleep_day;
    pending.versioned = request->hasArg("v");
    StorageStreamCommand command;
    command.lane = StorageStreamLane::Foreground;
    command.verification = StorageStreamVerification::Size;

    const String part = request->arg("part");
    if (part == "signal" && request->hasArg("source")) {
        const auto summary = report_task_->catalog_json_snapshot();
        const String source = request->arg("source"), id = request->arg("id");
        const String slice = request->arg("slice"), level = request->arg("level");
        uint64_t modified, start, size, noon, end;
        if (!summary || !summary->oximetry || !parse_uint64_arg(request, "mtime", UINT64_MAX, modified) ||
            !parse_uint64_arg(request, "start", INT64_MAX, start) ||
            !parse_uint64_arg(request, "size", UINT32_MAX, size) ||
            !parse_uint64_arg(request, "noon", INT64_MAX, noon) ||
            !parse_uint64_arg(request, "end", INT64_MAX, end)) {
            send_json_error(request, 400, "bad_signal_request");
            return;
        }
        const auto *file = summary->recording(source.c_str(), id.c_str(), noon / 1000);
        if (!file || slice != file->day || file->modified != modified || file->start_ms != int64_t(start) ||
            file->size() != size || file->noon_s * 1000 != int64_t(noon) ||
            file->next_noon_s * 1000 != int64_t(end) || !file->planes) {
            send_json_error(request, 409, "report_version_changed");
            return;
        }
        pending.kind = PendingKind::Oximetry;
        pending.archive = summary->oximetry;
        pending.recording = &*file;
        const auto &p = *file->planes;
        if (level == "index") {
            command.path = report_oximetry_signal_path(*file, "index");
            command.source_length = command.expected_size = p.index_bytes;
        } else if (level == "histogram") {
            uint64_t offset, bytes;
            if (!parse_uint64_arg(request, "offset", UINT32_MAX, offset) ||
                !parse_uint64_arg(request, "bytes", 65536, bytes) || !bytes ||
                offset + bytes > p.histogram_bytes) {
                send_json_error(request, 400, "bad_signal_range");
                return;
            }
            command.path = report_oximetry_signal_path(*file, "histograms");
            command.expected_size = p.histogram_bytes;
            command.source_offset = offset;
            command.source_length = bytes;
        } else if (level == "raw") {
            uint64_t first, count;
            if (!parse_uint64_arg(request, "first", UINT32_MAX, first) ||
                !parse_uint64_arg(request, "count", 4096, count) || !count || first + count > p.rows) {
                send_json_error(request, 400, "bad_signal_range");
                return;
            }
            command.path = report_oximetry_signal_path(*file, "raw");
            command.expected_size = uint64_t(p.rows) * 16;
            command.source_offset = first * 16;
            command.source_length = count * 16;
        } else if (level == "10s") {
            uint64_t channel;
            if (!parse_uint64_arg(request, "channel", 3, channel) || !p.plane_bytes[channel]) {
                send_json_error(request, 400, "bad_signal_request");
                return;
            }
            command.path = report_oximetry_signal_path(*file, ReportOximetryChannels[channel]);
            command.source_length = command.expected_size = p.plane_bytes[channel];
            ReportSignalTile tile;
            if (p.compressed_bytes[channel] && accepts_deflate(request) &&
                report_oximetry_overview_tile(*file, tile)) {
                memcpy(pending.tile_header, tile.header, sizeof(tile.header));
                pending.sidecar_command.path = command.path + ".deflate";
                pending.sidecar_command.lane = StorageStreamLane::Foreground;
                pending.sidecar_command.missing_ok = true;
                pending.sidecar_command.verification = StorageStreamVerification::None;
            }
        } else {
            send_json_error(request, 400, "bad_signal_level");
            return;
        }
        pending.response_size = pending.raw_response_size = command.source_length;
    } else if (part == "events") {
        const ReportEventFileQuery query =
            report_task_->query_events(sleep_day);
        if (!handle_query_state(request,
                                *report_task_,
                                sleep_day,
                                query.state,
                                next_generation())) {
            return;
        }

        pending.kind = PendingKind::Events;
        pending.response_size = query.file_size;
        pending.raw_response_size = query.file_size;
        pending.source_revision = query.source_revision;
        pending.generation = query.generation;
        pending.generation_owner = query.generation_owner;
        (void)format_events_etag(query, pending.etag, sizeof(pending.etag));

        if (!plot_version_matches(request, pending.source_revision,
                                   pending.generation)) return;

        if (request_etag_matches(request, pending.etag)) {
            send_not_modified(request,
                              pending.etag,
                              query.source_revision,
                              query.generation,
                              pending.versioned,
                              false);
            return;
        }

        command.path = query.path;
        command.expected_size = query.file_size;
        command.source_length = query.file_size;
    } else if (part == "signal") {
        uint64_t track_index = 0;
        uint64_t from = 0;
        uint64_t to = 0;
        ReportSignalStoreLevel level;
        const char *level_name = nullptr;
        if (!parse_uint64_arg(request, "track", UINT16_MAX, track_index) ||
            !parse_uint64_arg(request, "from", INT64_MAX, from) ||
            !parse_uint64_arg(request, "to", INT64_MAX, to) ||
            to <= from ||
            from % REPORT_SIGNAL_STORE_BLOCK_MS != 0 ||
            to % REPORT_SIGNAL_STORE_BLOCK_MS != 0 ||
            !parse_level(request, level, level_name)) {
            send_json_error(request, 400, "bad_signal_request");
            return;
        }

        const uint64_t block_count =
            (to - from) / REPORT_SIGNAL_STORE_BLOCK_MS;
        if (block_count == 0 ||
            block_count > REPORT_SIGNAL_STORE_MAX_BLOCKS) {
            send_json_error(request, 400, "bad_signal_range");
            return;
        }

        const ReportSignalRangeQuery query = report_task_->query_signal(
            sleep_day,
            static_cast<size_t>(track_index),
            static_cast<int64_t>(from),
            static_cast<size_t>(block_count),
            level);
        if (!handle_query_state(request,
                                *report_task_,
                                sleep_day,
                                query.state,
                                next_generation())) {
            return;
        }

        pending.kind = PendingKind::Signal;
        pending.response_size = query.range.length;
        pending.raw_response_size = query.range.length;
        pending.source_revision = query.track.source_revision;
        pending.generation = query.track.generation;
        pending.generation_owner = query.generation_owner;
        pending.track_index = query.track.track_index;
        pending.interval_ms = query.range.interval_ms;
        pending.value_scale = query.track.value_scale;
        pending.value_offset = query.track.value_offset;
        pending.grid_phase_ms = query.track.grid_phase_ms;
        pending.first_block_start_ms = query.first_block_start_ms;
        pending.block_count = query.block_count;
        pending.envelope = query.range.envelope;
        copy_cstr(pending.level, sizeof(pending.level), level_name);
        if (!format_present_blocks(
                query,
                pending.present_blocks,
                sizeof(pending.present_blocks)) ||
            !format_signal_etag(query, pending.etag, sizeof(pending.etag))) {
            send_json_error(request, 500, "signal_response_invalid");
            return;
        }

        if (!plot_version_matches(request, pending.source_revision,
                                   pending.generation)) return;

        if (request_etag_matches(request, pending.etag)) {
            send_not_modified(request,
                              pending.etag,
                              pending.source_revision,
                              pending.generation,
                              pending.versioned,
                              true);
            return;
        }

        if (query.range.length == 0) {
            AsyncWebServerResponse *response = request->beginResponse(204);
            if (!response) {
                request->send(204);
                return;
            }
            add_common_headers(response,
                               pending.etag,
                               pending.source_revision,
                               pending.generation,
                               pending.versioned,
                               true);
            add_signal_headers(response,
                               pending.track_index,
                               pending.level,
                               pending.first_block_start_ms,
                               pending.block_count,
                               pending.present_blocks,
                               pending.interval_ms,
                               pending.value_scale,
                               pending.value_offset,
                               pending.grid_phase_ms,
                               pending.envelope);
            request->send(response);
            return;
        }

        command.path = query.path;
        command.expected_size = query.file_size;
        // Appends may grow the file after this metadata snapshot was taken.
        // The selected closed range stays at the same offset and length.
        command.verification = StorageStreamVerification::None;
        command.source_offset = query.range.offset;
        command.source_length = query.range.length;

        ReportSignalTile tile;
        char sidecar_path[AC_STORAGE_PATH_MAX] = {};
        const size_t first_slot = track_first_slot(
            query.track, query.first_block_start_ms);
        if (query.compression_version != REPORT_SIGNAL_STORE_PLANES_ONLY &&
            accepts_deflate(request) &&
            ReportSignalTile::describe(
                query.track, level, first_slot, tile, query.compression_version) &&
            tile.start_ms == static_cast<int64_t>(from) &&
            tile.end_ms == static_cast<int64_t>(to) &&
            tile.range.offset == query.range.offset &&
            tile.range.length == query.range.length &&
            query.range.length >= ReportSignalTile::MinRawBytes &&
            tile.path(query.track,
                      level,
                      sidecar_path,
                      sizeof(sidecar_path),
                      query.compression_version)) {
            memcpy(pending.tile_header,
                   tile.header,
                   ReportSignalTile::HeaderBytes);
            pending.sidecar_command.path = sidecar_path;
            pending.sidecar_command.lane = StorageStreamLane::Foreground;
            pending.sidecar_command.verification =
                StorageStreamVerification::None;
            pending.sidecar_command.missing_ok = true;
        }
    } else {
        send_json_error(request, 400, "bad_plot_part");
        return;
    }

    if (!pending_) {
        send_json_error(request, 503, "report_stream_slots_full");
        return;
    }

    pending.command = std::move(command);
    pending_->submit(request, std::move(pending), media_revision);
}

void ReportHttpController::PendingResponses::submit(
        AsyncWebServerRequest *request, Entry pending, uint32_t media_revision) {
    if (!mutex) {
        send_json_error(request, 503, "report_stream_slots_full");
        return;
    }

    pending.response = std::make_shared<AsyncDeferredResponse::State>();
    auto *response = new (std::nothrow) AsyncDeferredResponse(pending.response);
    if (!response) {
        send_json_error(request, 503, "response_alloc");
        return;
    }

    if (xSemaphoreTake(mutex, pdMS_TO_TICKS(2)) != pdTRUE) {
        delete response;
        send_json_error(request, 503, "stream_busy");
        return;
    }

    PendingResponses::Entry *slot = nullptr;
    if (StorageUsb::suspended() ||
        StorageUsb::status().revision != media_revision) {
        xSemaphoreGive(mutex);
        delete response;
        send_json_error(request, 503, "storage_usb");
        return;
    }
    for (auto &entry : entries) {
        if (!entry.used()) {
            slot = &entry;
            break;
        }
    }
    if (!slot) {
        xSemaphoreGive(mutex);
        delete response;
        send_json_error(request, 503, "report_stream_slots_full");
        return;
    }

    pending.deadline_ms = millis() + REPORT_HTTP_PENDING_TIMEOUT_MS;
    *slot = std::move(pending);
    xSemaphoreGive(mutex);

    request->send(response);
}

void ReportHttpController::publish_completion() {
    if (!report_task_) return;

    uint32_t serial;
    ReportEngineCompletion night;
    if (!report_task_->completion_snapshot(serial, night)) return;

    const auto catalog = report_task_->catalog_json_snapshot();
    const uint64_t ox = catalog ? catalog->oximetry_identity : observed_oximetry_identity_;
    if (serial == completion_serial_ && ox == observed_oximetry_identity_) return;

    char revision[17];
    snprintf(revision, sizeof(revision), "%016llx", static_cast<unsigned long long>(ox));
    completion_json_ = "{";
    json_add_uint64(completion_json_, "serial", serial, false);
    json_add_string(completion_json_, "oximetry_revision", revision);

    char day[9];
    if (night.valid() && night.request.artifact.sleep_day.format_yyyymmdd(day, sizeof(day))) {
        const char *error = night.error;
        if (!error[0] && night.outcome.disposition == OperationDisposition::Cancelled) error = "cancelled";

        snprintf(revision, sizeof(revision), "%016llx",
                 static_cast<unsigned long long>(night.request.artifact.source_revision.value()));
        json_add_uint64(completion_json_, "night_ticket", night.request.ticket.id);
        json_add_string(completion_json_, "night", day);
        json_add_bool(completion_json_, "success", night.outcome.disposition == OperationDisposition::Succeeded);
        json_add_bool(completion_json_, "source_preservation_failed", night.source_preservation_failed);
        json_add_bool(completion_json_, "forced", night.request.force_rebuild);
        json_add_uint64(completion_json_, "generation", night.store_generation);
        json_add_string(completion_json_, "source_revision", revision);
        json_add_string(completion_json_, "error", error);
    }
    completion_json_ += '}';

    if (!completion_json_.overflowed() && completion_snapshot_.replace(completion_json_)) {
        completion_serial_ = serial;
        observed_oximetry_identity_ = ox;
    }
}

uint32_t ReportHttpController::next_generation() const {
    uint32_t generation = next_generation_.fetch_add(
        1, std::memory_order_relaxed);
    if (generation != 0) return generation;

    generation = next_generation_.fetch_add(1, std::memory_order_relaxed);
    return generation == 0 ? 1 : generation;
}

}  // namespace aircannect
