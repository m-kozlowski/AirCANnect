#pragma once

#include <stddef.h>
#include <stdint.h>

#include "report_spool_port.h"
#include "report_spool_runtime.h"
#include "rpc_request_port.h"
#include "resmed_device_model.h"

#ifdef ARDUINO
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#endif

namespace aircannect {

class ReportSpoolService final : public ReportSpoolPort {
public:
    explicit ReportSpoolService(RpcRequestPort &rpc) : runtime_(rpc) {}
    ~ReportSpoolService() override;

    ReportSpoolService(const ReportSpoolService &) = delete;
    ReportSpoolService &operator=(const ReportSpoolService &) = delete;

    bool begin();

    OperationSubmission request_fetch(
        const ReportSpoolFetchCommand &command) override;
    bool cancel(OperationTicket ticket) override;
    bool take_round(OperationTicket ticket,
                    ReportSpoolFetchRound &round) override;
    bool take_completion(
        OperationTicket ticket,
        ReportSpoolFetchCompletion &completion) override;

    bool enqueue_notification(const RpcPayloadRef &payload);
    bool poll(bool normal_rpc_available,
              bool transport_backpressure_active,
              uint32_t rx_queue_full_alerts,
              ResmedDeviceModel model = ResmedDeviceModel::AirSense11);
    bool active() const;

    // Called on the RPC owner before transfer and after a complete Summary.
    // A null result marks transfer start. Observers must not perform I/O.
    using SummaryObserver = void (*)(void *, const ReportSpoolFetchCommand &,
                                     const ReportSpoolResult *);
    void set_summary_observer(SummaryObserver observer, void *context) {
        summary_observer_ = observer;
        summary_context_ = context;
    }

private:
    bool lock(uint32_t timeout_ms = 10) const;
    void unlock() const;

    bool take_queued(ReportSpoolFetchCommand &command);
    bool publish_completed_round();
    bool finish_if_ready(ResmedDeviceModel model);

    // A request can fail before the runtime starts. The RPC owner keeps this
    // reason until it can publish the completion.
    const char *start_error_ = nullptr;
    ReportSpoolRuntime runtime_;
    ReportSpoolFetchCommand queued_command_;
    OperationTicket queued_ticket_;
    OperationTicket active_ticket_;
    OperationTicket cancel_ticket_;
    ReportSpoolFetchRound round_;
    ReportSpoolFetchCompletion completion_;
    uint32_t next_ticket_id_ = 1;
    bool queued_ = false;
    bool round_ready_ = false;
    bool completion_ready_ = false;
    bool initialized_ = false;

    SummaryObserver summary_observer_ = nullptr;
    void *summary_context_ = nullptr;
    ReportSpoolFetchCommand observed_command_;
    bool observing_summary_ = false;

#ifdef ARDUINO
    mutable SemaphoreHandle_t mutex_ = nullptr;
#endif
};

}  // namespace aircannect
