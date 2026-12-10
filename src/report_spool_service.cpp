#include "report_spool_service.h"

#include <stdio.h>
#include <string>
#include <time.h>
#include <utility>

#include "board_report.h"
#include "report_sources.h"

namespace aircannect {
namespace {

bool format_utc_ms_iso(int64_t time_ms, std::string &out) {
    if (time_ms <= 0) return false;

    const time_t seconds = static_cast<time_t>(time_ms / 1000);
    struct tm value;
    if (!gmtime_r(&seconds, &value)) return false;

    char text[32] = {};
    if (!strftime(text, sizeof(text), "%Y-%m-%dT%H:%M:%S", &value)) {
        return false;
    }

    out = text;
    out += ".000Z";
    return true;
}

}  // namespace

ReportSpoolService::~ReportSpoolService() {
#ifdef ARDUINO
    if (mutex_) {
        vSemaphoreDelete(mutex_);
        mutex_ = nullptr;
    }
#endif
}

bool ReportSpoolService::begin() {
    if (initialized_) return true;

#ifdef ARDUINO
    mutex_ = xSemaphoreCreateMutex();
    if (!mutex_) return false;
#endif

    initialized_ = true;
    return true;
}

OperationSubmission ReportSpoolService::request_fetch(
    const ReportSpoolFetchCommand &command) {
    if (!initialized_ || !command.valid() || !lock()) {
        return OperationSubmission::rejected();
    }
    if (queued_ || active_ticket_.valid() || round_ready_ ||
        completion_ready_) {
        unlock();
        return OperationSubmission::busy();
    }

    uint32_t ticket_id = next_ticket_id_++;
    if (ticket_id == 0) ticket_id = next_ticket_id_++;

    queued_command_ = command;
    queued_ticket_ = {ticket_id, command.generation};
    queued_ = true;
    const OperationTicket ticket = queued_ticket_;
    unlock();
    return OperationSubmission::accepted(ticket);
}

bool ReportSpoolService::cancel(OperationTicket ticket) {
    if (!initialized_ || !ticket.valid() || !lock()) return false;

    if (queued_ && queued_ticket_ == ticket) {
        queued_ = false;
        queued_command_ = {};
        queued_ticket_ = {};
        completion_.clear();
        completion_.ticket = ticket;
        completion_.outcome = OperationOutcome::cancelled();
        completion_ready_ = true;
        unlock();
        return true;
    }
    if (active_ticket_ == ticket && !cancel_ticket_.valid()) {
        cancel_ticket_ = ticket;
        unlock();
        return true;
    }

    unlock();
    return false;
}

bool ReportSpoolService::take_round(OperationTicket ticket,
                                    ReportSpoolFetchRound &round) {
    if (!initialized_ || !ticket.valid() || !lock()) return false;
    if (!round_ready_ || round_.ticket != ticket) {
        unlock();
        return false;
    }

    round.move_from(round_);
    round_ready_ = false;
    unlock();
    return true;
}

bool ReportSpoolService::take_completion(
    OperationTicket ticket,
    ReportSpoolFetchCompletion &completion) {
    if (!initialized_ || !ticket.valid() || !lock()) return false;
    if (!completion_ready_ || completion_.ticket != ticket) {
        unlock();
        return false;
    }

    completion.move_from(completion_);
    completion_ready_ = false;
    unlock();
    return true;
}

bool ReportSpoolService::enqueue_notification(const RpcPayloadRef &payload) {
    return initialized_ && runtime_.enqueue_notification(payload);
}

bool ReportSpoolService::poll(bool normal_rpc_available,
                              bool transport_backpressure_active,
                              uint32_t rx_queue_full_alerts,
                              ResmedDeviceModel model) {
    if (!initialized_) return false;

    if (finish_if_ready(model)) return true;

    ReportSpoolFetchCommand command;
    if (take_queued(command)) {
        observing_summary_ = false;
        if (model != ResmedDeviceModel::AirSense11) {
            start_error_ = "device_spools_unsupported";
            return finish_if_ready(model);
        }

        if (!normal_rpc_available) {
            start_error_ = "as11_unavailable";
            return finish_if_ready(model);
        }

        const ReportSourceDef *source =
            command.kind != ReportSpoolFetchKind::SystemActivity
                ? report_source_def(command.source)
                : nullptr;
        const char *spool_type =
            command.kind == ReportSpoolFetchKind::SystemActivity
                ? AC_SYSTEM_ACTIVITY_SPOOL_TYPE
                : source ? source->spool_type : nullptr;
        std::string from_dt;
        if (!spool_type || !spool_type[0] ||
            !format_utc_ms_iso(command.from_ms, from_dt)) {
            start_error_ = "spool_request_invalid";
            return finish_if_ready(model);
        }

        SpoolClientRequest request;
        request.spool_type = spool_type;
        request.from_dt = std::move(from_dt);
        const bool availability_probe =
            command.kind == ReportSpoolFetchKind::AvailabilityProbe;
        const bool complete_payload = availability_probe ||
            command.kind == ReportSpoolFetchKind::SystemActivity ||
            command.source == ReportSourceId::Summary;

        request.max_size = availability_probe
            ? AC_REPORT_AVAILABILITY_PROBE_BYTES
            : complete_payload ? AC_REPORT_SUMMARY_SPOOL_ROUND_BYTES
                               : AC_REPORT_CACHE_SPOOL_ROUND_BYTES;
        request.fragment_max = AC_REPORT_SPOOL_FRAGMENT_MAX_BYTES;
        request.max_notifications =
            AC_REPORT_SPOOL_MAX_NOTIFICATIONS_PER_PULL;
        request.max_rounds = availability_probe
            ? 1
            : complete_payload ? 64 : 128;
        request.pace_on_backpressure = true;
        request.stream_rounds = !complete_payload;
        if (!runtime_.begin(request)) {
            start_error_ = "spool_start_failed";
            return finish_if_ready(model);
        }
        observing_summary_ = summary_observer_ &&
            command.kind == ReportSpoolFetchKind::ReportSource &&
            command.source == ReportSourceId::Summary;
        if (observing_summary_) {
            observed_command_ = command;
            summary_observer_(summary_context_, command, nullptr);
        }
    }

    if (!runtime_.active() && !runtime_.complete() && !runtime_.failed()) {
        runtime_.observe_idle(rx_queue_full_alerts);
        return false;
    }

    const bool drained = runtime_.drain_notification();
    runtime_.poll(transport_backpressure_active, rx_queue_full_alerts);

    if (publish_completed_round()) return true;

    if (finish_if_ready(model)) return true;

    return drained || runtime_.active();
}

bool ReportSpoolService::active() const {
    if (!initialized_ || !lock()) return false;
    const bool value = queued_ || active_ticket_.valid() || round_ready_;
    unlock();
    return value;
}

bool ReportSpoolService::lock(uint32_t timeout_ms) const {
#ifdef ARDUINO
    return mutex_ &&
           xSemaphoreTake(mutex_, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
#else
    (void)timeout_ms;
    return true;
#endif
}

void ReportSpoolService::unlock() const {
#ifdef ARDUINO
    if (mutex_) xSemaphoreGive(mutex_);
#endif
}

bool ReportSpoolService::take_queued(ReportSpoolFetchCommand &command) {
    if (!lock()) return false;
    if (!queued_ || active_ticket_.valid()) {
        unlock();
        return false;
    }

    command = queued_command_;
    active_ticket_ = queued_ticket_;
    queued_command_ = {};
    queued_ticket_ = {};
    queued_ = false;
    unlock();
    return true;
}

bool ReportSpoolService::publish_completed_round() {
    if (!lock()) return false;
    if (round_ready_ || !active_ticket_.valid()) {
        unlock();
        return false;
    }

    ReportSpoolResult result;
    if (!runtime_.take_completed_round(result)) {
        unlock();
        return false;
    }

    round_.clear();
    round_.ticket = active_ticket_;
    round_.result.move_from(result);
    round_ready_ = true;
    unlock();
    return true;
}

bool ReportSpoolService::finish_if_ready(ResmedDeviceModel model) {
    // All terminal state stays owned by the RPC worker until publication.
    if (!lock(0)) return true;
    if (!active_ticket_.valid()) {
        unlock();
        return false;
    }

    const bool cancelled = cancel_ticket_.valid() ||
        (!start_error_ && model != ResmedDeviceModel::AirSense11);
    const bool done = runtime_.complete();
    if (!cancelled && round_ready_) {
        unlock();
        return true;
    }
    if (!cancelled && !done && !start_error_ && !runtime_.failed()) {
        unlock();
        return false;
    }

    if (!cancelled && done && observing_summary_) {
        // Observers may enqueue other report work. The runtime keeps the
        // payload until the next poll publishes it to the waiting consumer.
        observing_summary_ = false;
        unlock();

        const auto &result = runtime_.result();
        if (result.complete && result.sha_ok && !result.truncated) {
            summary_observer_(summary_context_, observed_command_, &result);
        }
        return true;
    }

    completion_.clear();
    completion_.ticket = active_ticket_;
    if (cancelled) {
        round_.clear();
        round_ready_ = false;
        completion_.outcome = OperationOutcome::cancelled();
    } else if (done) {
        runtime_.move_result_to(completion_.result);
        completion_.outcome = OperationOutcome::succeeded();
    } else {
        const auto status = runtime_.status();
        const char *error = start_error_ ? start_error_ :
            status.error.empty() ? "spool_fetch_failed" : status.error.c_str();
        snprintf(completion_.error, sizeof(completion_.error), "%s", error);
        completion_.outcome = OperationOutcome::failed();
    }

    completion_ready_ = true;
    active_ticket_ = {};
    cancel_ticket_ = {};
    unlock();

    start_error_ = nullptr;
    observing_summary_ = false;
    runtime_.reset();
    return true;
}

}  // namespace aircannect
