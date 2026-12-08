#include "edf_recorder_manager.h"

#include <Arduino.h>

#include <limits.h>
#include <new>
#include <optional>
#include <stdio.h>
#include <string.h>
#include <vector>

#include "as11_rpc.h"
#include "debug_log.h"
#include "edf_event_annotation.h"
#include "edf_identification.h"
#include "edf_numeric_file_layout.h"
#include "edf_session_metadata_publisher.h"
#include "edf_str_record_publisher.h"
#include "edf_storage_catalog.h"
#include "storage_service.h"
#include "edf_stream_signal_table.h"
#include "edf_str_settings.h"
#include "edf_time.h"
#include "memory_manager.h"
#include "large_allocator.h"
#include "report_parser.h"
#include "resmed_device_protocol.h"
#include "string_util.h"
#include "time_sync_service.h"

namespace aircannect {
namespace {

static constexpr uint32_t AC_EDF_STR_SETTINGS_TIMEOUT_MS = 12000;
static constexpr uint32_t AC_EDF_IDENTIFICATION_TIMEOUT_MS = 12000;
static constexpr uint32_t AC_EDF_STR_SUMMARY_BUSY_RETRY_MS = 500;
static constexpr uint32_t AC_EDF_STR_SUMMARY_TRIGGER_WAIT_MS = 20000;
static constexpr uint32_t AC_EDF_STR_SUMMARY_DEADLINE_MS = 60000;
static constexpr int64_t AC_EDF_DAY_MS = 24LL * 60LL * 60LL * 1000LL;
static constexpr int64_t AC_EDF_MINUTE_MS = 60LL * 1000LL;
static constexpr size_t AC_EDF_GAP_RECORD_BUDGET = 3;

const char *const EDF_RECORDING_GATE_DATA_ID = "_ZLE";
const char *const EDF_SUMMARY_NOTIFICATION_DATA_ID = "_SNC";
const char *const EDF_MASK_ON_EVENT = "MaskOn";
const char *const EDF_MASK_OFF_EVENT = "MaskOff";

ResmedDeviceModel recorder_model(const As11DeviceState *state) {
    return state ? state->model() : ResmedDeviceModel::Unknown;
}

const char *edf_capture_event_ids(ResmedDeviceModel model) {
    return model == ResmedDeviceModel::AirMini
        ? "_ZLE,TherapyEvents-RespiratoryEvents"
        : "_ZLE,_SNC,TherapyEvents-RespiratoryEvents";
}

struct StatusCarryover {
    bool enabled = false;
    bool event_observer_registered = false;
    bool event_attached = false;
    EventConsumerHandle event_handle = EVENT_CONSUMER_INVALID;
    uint32_t sessions_started = 0;
    uint32_t sessions_ended = 0;
    uint32_t attach_failures = 0;
    uint32_t recording_gate_recoveries = 0;
    uint32_t recording_gate_bad_events = 0;
    uint32_t mask_bad_events = 0;
};

StatusCarryover preserve_status_carryover(
    const EdfRecorderStatus &status) {
    StatusCarryover out;
    out.enabled = status.enabled;
    out.event_observer_registered = status.event_observer_registered;
    out.event_attached = status.event_attached;
    out.event_handle = status.event_handle;
    out.sessions_started = status.sessions_started;
    out.sessions_ended = status.sessions_ended;
    out.attach_failures = status.attach_failures;
    out.recording_gate_recoveries = status.recording_gate_recoveries;
    out.recording_gate_bad_events = status.recording_gate_bad_events;
    out.mask_bad_events = status.mask_bad_events;
    return out;
}

void restore_status_carryover(EdfRecorderStatus &status,
                              const StatusCarryover &carryover) {
    status.enabled = carryover.enabled;
    status.event_observer_registered = carryover.event_observer_registered;
    status.event_attached = carryover.event_attached;
    status.event_handle = carryover.event_handle;
    status.sessions_started = carryover.sessions_started;
    status.sessions_ended = carryover.sessions_ended;
    status.attach_failures = carryover.attach_failures;
    status.recording_gate_recoveries = carryover.recording_gate_recoveries;
    status.recording_gate_bad_events = carryover.recording_gate_bad_events;
    status.mask_bad_events = carryover.mask_bad_events;
}

const char *open_result_error(const EdfStorageOpenResult &result,
                              const char *fallback) {
    if (result.error[0]) return result.error;
    if (result.superseded) return "open_superseded";
    return fallback;
}

bool edf_event_record_is_mask_event(const As11EventFrame &frame,
                                    const As11EventRecord &record) {
    if (!as11_event_data_id_is_activity(frame.data_id) ||
        record.report_time.empty()) {
        return false;
    }
    return record.name == EDF_MASK_ON_EVENT ||
           record.name == EDF_MASK_OFF_EVENT;
}

bool edf_event_record_is_therapy_stop(const As11EventFrame &frame,
                                      const As11EventRecord &record) {
    return as11_event_data_id_is_activity(frame.data_id) &&
           (record.name == "TherapyStop" ||
            record.name == "StandbyStarted");
}

void format_sleep_day(SleepDayId day, char (&text)[9]) {
    if (!day.format_yyyymmdd(text, sizeof(text))) {
        snprintf(text, sizeof(text), "invalid");
    }
}

void log_str_refresh_result(const EdfStrSummaryRefreshStatus &status) {
    char start[9] = {};
    char end[9] = {};
    format_sleep_day(status.start_day, start);
    format_sleep_day(status.end_day, end);
    if (!status.start_day.valid() && !status.end_day.valid()) {
        snprintf(start, sizeof(start), "all");
        snprintf(end, sizeof(end), "all");
    }

    if (status.state == EdfStrSummaryRefreshState::Complete) {
        Log::logf(CAT_EDF,
                  LOG_INFO,
                  "STR refresh complete start=%s end=%s matched=%lu "
                  "updated=%lu unchanged=%lu missing=%lu",
                  start,
                  end,
                  static_cast<unsigned long>(status.matched),
                  static_cast<unsigned long>(status.updated),
                  static_cast<unsigned long>(status.unchanged),
                  static_cast<unsigned long>(status.missing));
        return;
    }

    if (status.state == EdfStrSummaryRefreshState::Failed) {
        Log::logf(CAT_EDF,
                  LOG_WARN,
                  "STR refresh failed start=%s end=%s error=%s",
                  start,
                  end,
                  status.error[0] ? status.error : "unknown");
    }
}

struct EdfStartupTiming {
    bool active = false;
    uint32_t started_ms = 0;
    int32_t metadata_ms = -1;
    int32_t annotation_ms = -1;
    int32_t stream_ms = -1;
    int32_t numeric_ms = -1;
    int32_t first_frame_ms = -1;
    uint32_t unavailable_reads = 0;
    uint32_t pending_reads = 0;
    uint32_t received_requests[AC_EDF_STORAGE_FILE_COUNT] = {};
    uint32_t receive_max_ms = 0;
    const char *receive_max_file = "--";
};

}  // namespace

struct EdfRecorderManager::ColdState {
    struct CompletedStrDay {
        EdfStrSessionAccumulator record;
        bool summary_found = false;
        bool published = false;
    };

    struct StreamBlock {
        const char *reason = nullptr;
        uint32_t started_ms = 0;
        uint32_t duration_ms = 0;
        int storage_slots = -1;
        char frame_start[AC_STREAM_FRAME_START_TIME_MAX] = {};
    };

    explicit ColdState(RpcRequestPort &rpc) : history(rpc) {}

    EdfSessionMetadataPublisher metadata_publisher;
    EdfStrRecordPublisher str_publisher;
    EdfStrSummaryRefresh str_summary_refresh;
    AirMiniHistoryService history;
    EdfSessionMetadata segment_metadata;
    EdfSessionMetadata pending_final_metadata;
    EdfSessionMetadataPublication metadata_open_publication;
    EdfCatalogRefreshHint latest_catalog_refresh_hint;
    EdfStrSessionAccumulator str_session_checkpoint;
    std::vector<CompletedStrDay, LargeAllocator<CompletedStrDay>> str_completed_days;
    bool segment_metadata_active = false;
    bool pending_final_metadata_valid = false;
    bool str_session_checkpoint_valid = false;

    NumericSchemaState numeric_schemas[AC_EDF_NUMERIC_SERIES_COUNT];
    EdfStartupTiming startup_timing;

    EdfStorageEnqueueBlock record_block;
    StreamBlock stream_block;
    StreamBlock longest_stream_block;
    uint32_t stream_block_count = 0;
    uint32_t stream_block_ms = 0;
    bool stream_loss_logged = false;
    bool session_had_numeric_frames = false;
    struct BrokerState {
        explicit BrokerState(const StreamBroker &broker)
            : active(broker.actual_active()), pending(broker.pending()),
              error(broker.error_command()), command_errors(broker.command_errors()),
              payloads(broker.published_payloads()) {}
        bool active;
        bool pending;
        StreamCommandType error;
        uint32_t command_errors;
        uint32_t payloads;
    };
    std::optional<BrokerState> last_detach;
};

void EdfRecorderManager::begin(EventBroker &events,
                               StreamBroker &stream,
                               const As11DeviceState &device_state,
                               SessionManager &session,
                               TimeSyncService &time_sync,
                               StorageReadPort &storage_read,
                               StorageAtomicWritePort &metadata_storage,
                               StoragePathPort &storage_path,
                               ReportSpoolPort &report_spool) {
    if (initialized_) return;

    void *memory = Memory::alloc_large(sizeof(ColdState), false);
    if (!memory) {
        set_error("cold_state_allocation_failed");
        Log::logf(CAT_EDF, LOG_ERROR,
                  "recorder cold state allocation failed\n");
        return;
    }
    cold_ = new (memory) ColdState(rpc_);

    events_ = &events;
    stream_ = &stream;
    device_state_ = &device_state;
    session_ = &session;
    time_sync_ = &time_sync;
    report_spool_ = &report_spool;
    cold_->metadata_publisher.begin(metadata_storage);
    cold_->str_publisher.begin(StorageService::edf_str_port());
    cold_->str_summary_refresh.begin(report_spool,
                                     storage_read,
                                     metadata_storage,
                                     storage_path);
    cold_->history.begin(storage_read, metadata_storage,
                         StorageService::scan_port());

    // EdfRecorderManager is a program-lifetime singleton; this observer hook
    // intentionally stays registered until reboot.
    status_.event_observer_registered =
        events_->add_frame_observer(event_frame_observer, this);
    if (!status_.event_observer_registered) {
        set_error("event_observer_register_failed");
    }
    assembler_.set_record_observer(record_observer, this);
    (void)assembler_.begin();
    initialized_ = true;
}

void EdfRecorderManager::poll(uint32_t now_ms) {
    if (!initialized_ || !cold_ || !events_ || !stream_ || !device_state_ ||
        !session_ || !time_sync_) {
        return;
    }
    if (!storage_suspended_ &&
        recorder_model(device_state_) == ResmedDeviceModel::Unknown) {
        cold_->history.cancel("history_device_unknown");
        post_therapy_history_pending_ = false;
        release_stream();
        return;
    }

    (void)queue_pending_final_metadata();
    cold_->metadata_publisher.poll(now_ms);

    const bool therapy_starting =
        !status_.active && session_->status().state == SessionState::Active;
    EdfStrSummaryRefresh &str_refresh = cold_->str_summary_refresh;
    const bool str_refresh_was_active = str_refresh.status().active();
    if (therapy_starting && str_refresh.status().active() &&
        str_refresh.status().state != EdfStrSummaryRefreshState::WritingFile) {
        str_refresh.abort("str_refresh_therapy_started");
    }
    str_refresh.poll();
    if (str_refresh_was_active && !str_refresh.status().active()) {
        log_str_refresh_result(str_refresh.status());
    }
    if (therapy_starting && str_refresh.status().active()) return;

    poll_rpc_completions();
    (void)publish_completed_str_days(false);
    poll_str_summary_fetch(now_ms);
    if (str_record_pending_write_ && !str_summary_.active()) {
        (void)write_str_day_record();
    }
    cold_->str_publisher.poll(now_ms);
    if (cold_->str_publisher.last_error()[0]) {
        set_error(cold_->str_publisher.last_error());
    }
    if (storage_suspended_) {
        cold_->history.cancel("storage_usb");
        if (status_.active) {
            end_session(session_->status(), now_ms, "storage_usb");
        } else if (segment_close_pending_ && close_recording_segment()) {
            segment_close_pending_ = false;
        }
        return;
    }
    poll_airmini_history(now_ms);
    poll_capture_storage(now_ms);
    dispatch_session_edges(now_ms);

    if (segment_close_pending_ && close_recording_segment()) {
        segment_close_pending_ = false;
    }

    if (status_.enabled && !status_.event_attached) {
        attach_events();
    }

    update_event_coverage();

    if (!status_.enabled || !status_.active) {
        release_stream();
        return;
    }

    if (str_start_pending_ && session_clock_frozen_) {
        (void)ensure_str_session_started(now_ms);
    }
    apply_pending_mask_event(now_ms);

    if (capture_fault_.paused || segment_close_pending_) {
        release_stream();
        return;
    }

    if (!recording_gate_open_ && !recording_gate_recovery_pending_) {
        release_stream();
        return;
    }

    if (annotation_open_pending_ && !segment_restart_pending_) {
        (void)ensure_annotation_files_open(now_ms);
    }

    if (!numeric_files_open_ &&
        !assembler_.status().active &&
        static_cast<int32_t>(now_ms - next_numeric_open_ms_) < 0) {
        release_stream();
        sync_annotation_open_status();
        return;
    }

    sync_annotation_open_status();
    attach_stream(now_ms);
    update_stream_queue_drops();
    const bool numeric_ready =
        (numeric_files_open_ || open_numeric_files_from_stream(now_ms)) &&
        sync_numeric_open_status(now_ms);

    if (numeric_ready) log_startup_timing("ready");

    if (assembler_.status().active) {
        drain_stream(now_ms);
        drain_local_sa2();
    }
    if (!numeric_ready) buffer_numeric_open_stream();
}

OperationAdmission EdfRecorderManager::request_str_summary_refresh(
    SleepDayId start_day,
    SleepDayId end_day,
    uint32_t generation) {
    if (storage_suspended_ ||
        recorder_model(device_state_) != ResmedDeviceModel::AirSense11) {
        return OperationAdmission::Rejected;
    }
    if (!initialized_ || !cold_ || status_.active ||
        str_record_pending_write_ || str_summary_.active()) {
        return OperationAdmission::Busy;
    }

    const OperationAdmission admission = cold_->str_summary_refresh.request(
        start_day, end_day, generation);
    if (admission != OperationAdmission::Accepted) return admission;

    char start[9] = {};
    char end[9] = {};
    format_sleep_day(start_day, start);
    format_sleep_day(end_day, end);
    if (!start_day.valid() && !end_day.valid()) {
        snprintf(start, sizeof(start), "all");
        snprintf(end, sizeof(end), "all");
    }
    Log::logf(CAT_EDF,
              LOG_INFO,
              "STR refresh started start=%s end=%s",
              start,
              end);
    return admission;
}

void EdfRecorderManager::set_str_summary_refresh_source_change_callback(
    ReportSourceChangeCallback callback,
    void *context) {
    if (cold_) {
        cold_->str_summary_refresh.set_source_change_callback(callback,
                                                              context);
    }
}

const EdfStrSummaryRefreshStatus &
EdfRecorderManager::str_summary_refresh_status() const {
    static const EdfStrSummaryRefreshStatus unavailable;
    return cold_ ? cold_->str_summary_refresh.status() : unavailable;
}

OperationAdmission EdfRecorderManager::request_airmini_history(
    SleepDayId start_day, SleepDayId end_day, uint32_t generation) {
    if (storage_suspended_ || !cold_ ||
        recorder_model(device_state_) != ResmedDeviceModel::AirMini) {
        return OperationAdmission::Rejected;
    }
    if (status_.active || history_suspended_ ||
        time_sync_->clock_write_active() ||
        session_->status().state == SessionState::Active) {
        return OperationAdmission::Busy;
    }

    int32_t timezone = 0;
    int64_t noon = 0;
    if (!start_day.local_noon_epoch_ms(noon) ||
        !edf_configured_timezone_offset_minutes(noon, timezone)) {
        return OperationAdmission::Rejected;
    }
    return cold_->history.request(start_day, end_day, generation, millis(),
                                  0, timezone);
}

const AirMiniHistoryStatus &EdfRecorderManager::history_status() const {
    static const AirMiniHistoryStatus idle;
    return cold_ ? cold_->history.status() : idle;
}

bool EdfRecorderManager::history_active() const {
    return history_status().active();
}

uint32_t EdfRecorderManager::sessions_ended() const {
    return post_therapy_history_pending_ && status_.sessions_ended
        ? status_.sessions_ended - 1 : status_.sessions_ended;
}

bool EdfRecorderManager::finalization_pending() const {
    return cold_ && (segment_close_pending_ ||
        cold_->pending_final_metadata_valid || !cold_->metadata_publisher.idle() ||
        str_record_pending_write_ || str_summary_.active() ||
        !cold_->str_publisher.idle() || str_settings_rpc_.active() ||
        identification_rpc_.active() || history_active() ||
        cold_->str_summary_refresh.status().active());
}

void EdfRecorderManager::set_history_activity(bool rpc_available,
                                             bool suspended) {
    history_rpc_available_ = rpc_available;
    history_suspended_ = suspended;
}

void EdfRecorderManager::enqueue_history_notification(
    const RpcPayloadRef &payload) {
    if (cold_) cold_->history.enqueue_notification(payload);
}

void EdfRecorderManager::poll_airmini_history(uint32_t now_ms) {
    const bool was_active = history_active();
    if (recorder_model(device_state_) != ResmedDeviceModel::AirMini) {
        cold_->history.cancel("history_device_model");
        post_therapy_history_pending_ = false;
    } else if (history_suspended_) {
        cold_->history.cancel("history_suspended");
    } else if (!time_sync_->clock_write_active()) {
        cold_->history.poll(now_ms, history_rpc_available_,
                            session_->status().state == SessionState::Active);
    }

    const EdfStrSessionAccumulator *record = cold_->history.record();
    if (record && write_str_day_record(*record, true)) {
        cold_->history.record_published();
    }
    if (was_active && !history_active()) {
        const AirMiniHistoryStatus &result = history_status();
        Log::logf(CAT_EDF,
                  result.phase == AirMiniHistoryPhase::Complete
                      ? LOG_INFO : LOG_WARN,
                  "AirMini history %s records_queued=%lu error=%s",
                  airmini_history_phase_name(result.phase),
                  static_cast<unsigned long>(result.records_queued),
                  result.error[0] ? result.error : "--");
        post_therapy_history_pending_ = false;
    }
}

void EdfRecorderManager::set_storage_suspended(bool suspended) {
    if (storage_suspended_ == suspended) return;

    storage_suspended_ = suspended;
    if (!cold_) return;
    if (suspended) {
        if (status_.active && session_) {
            end_session(session_->status(), millis(), "storage_usb");
        }
        release_stream();
        cold_->history.cancel("storage_usb");
        post_therapy_history_pending_ = false;
        cold_->str_summary_refresh.abort("storage_usb");
    } else {
        str_ = {};
        if (session_) {
            seen_session_starts_ = session_->status().start_count;
            seen_session_ends_ = session_->status().end_count;
        }
        if (status_.enabled && session_ &&
            session_->status().state == SessionState::Active) {
            start_session(session_->status(), millis(), "storage_returned");
        }
    }
}

bool EdfRecorderManager::storage_quiesced() const {
    return storage_suspended_ && (!cold_ ||
        (!status_.active && !segment_close_pending_ &&
         !cold_->pending_final_metadata_valid && cold_->metadata_publisher.idle() &&
         cold_->str_publisher.idle() &&
         !str_record_pending_write_ && !str_summary_.active() &&
         !str_settings_rpc_.active() && !identification_rpc_.active() &&
         !cold_->str_summary_refresh.status().active() && !history_active()));
}

void EdfRecorderManager::set_enabled(bool enabled) {
    if (enabled && !cold_) {
        status_.enabled = false;
        set_error("cold_state_unavailable");
        return;
    }

    if (status_.enabled == enabled) return;
    status_.enabled = enabled;
    if (enabled) {
        attach_events();
    } else {
        release_events();
    }
    if (!enabled) {
        if (session_) end_session(session_->status(), millis(), "disabled");
        release_stream();
        return;
    }
    if (!storage_suspended_ && session_ &&
        session_->status().state == SessionState::Active) {
        start_session(session_->status(), millis(), "enabled_active");
    }
}

void EdfRecorderManager::set_sa2_input(EdfSa2Input input) {
    desired_sa2_input_ = input;
    if (!recording_gate_open_) active_sa2_input_ = input;
}

void EdfRecorderManager::accept_oximetry_sample(
    const OximetrySample &sample) {
    if (!status_.enabled || !status_.active || !recording_gate_open_ ||
        active_sa2_input_ != EdfSa2Input::LocalOximetry ||
        !local_sa2_clock_.valid) {
        return;
    }

    LocalSa2Sample queued;
    queued.observed_ms = sample.observed_ms;
    queued.spo2 = sample.spo2;
    queued.pulse_bpm = sample.pulse_bpm;
    queued.valid = sample.valid;
    if (!local_sa2_queue_.push(queued)) {
        status_.local_sa2_queue_drops++;
    }
}

const EdfRecorderStatus &EdfRecorderManager::status() const {
    status_.annotation_files_open = files_open_;
    status_.numeric_files_open = numeric_files_open_;
    status_.recording_gate_is_open = recording_gate_open_;
    status_.recording_gate_is_closed = recording_gate_closed_;
    status_.recording_gate_recovery_is_pending =
        recording_gate_recovery_pending_;
    status_.annotation_open_is_pending = annotation_open_pending_;
    status_.local_sa2_active =
        active_sa2_input_ == EdfSa2Input::LocalOximetry;
    status_.storage_blocked = storage_issue_active_;
    if (capture_fault_.active) {
        copy_cstr(status_.storage_error, sizeof(status_.storage_error),
                  capture_fault_.error);
    } else if (!storage_issue_active_) {
        status_.storage_error[0] = 0;
    }
    status_.event_coverage_session_gap_count =
        event_coverage_session_gaps();
    return status_;
}

bool EdfRecorderManager::active_segment_metadata(EdfSessionMetadata &out) const {
    out = {};
    if (!cold_ || !cold_->segment_metadata_active) return false;

    out = cold_->segment_metadata;
    return true;
}

bool EdfRecorderManager::latest_catalog_refresh_hint(
    EdfCatalogRefreshHint &out) const {
    out = {};
    if (!cold_ ||
        cold_->latest_catalog_refresh_hint.sessions_ended !=
            status_.sessions_ended ||
        !cold_->latest_catalog_refresh_hint.valid()) {
        return false;
    }

    out = cold_->latest_catalog_refresh_hint;
    return true;
}

bool EdfRecorderManager::handle_recording_gate_frame(
    const As11EventFrame &frame,
    uint32_t now_ms) {
    if (recorder_model(device_state_) == ResmedDeviceModel::Unknown) {
        return false;
    }
    if (frame.data_id != EDF_RECORDING_GATE_DATA_ID) return false;

    for (size_t i = 0; i < frame.event_count; ++i) {
        const As11EventRecord &record = frame.events[i];
        int32_t gate_value = 0;
        if (!as11_event_record_value_change(record, gate_value) ||
            record.report_time.empty()) {
            status_.recording_gate_bad_events++;
            continue;
        }

        if (gate_value != 0) {
            if (!status_.active && session_ &&
                session_->status().state == SessionState::Active) {
                start_session(session_->status(), now_ms, "zle_rise");
            }
            if (status_.active) {
                begin_recording_gate(record.report_time.c_str(), now_ms);
            }
        } else {
            close_recording_gate(record.report_time.c_str(), now_ms);
        }
    }
    return true;
}

bool EdfRecorderManager::handle_mask_event_frame(const As11EventFrame &frame,
                                                 uint32_t now_ms) {
    if (!as11_event_data_id_is_activity(frame.data_id)) return false;

    bool handled = false;
    for (size_t i = 0; i < frame.event_count; ++i) {
        const As11EventRecord &record = frame.events[i];
        if (!edf_event_record_is_mask_event(frame, record)) continue;
        handled = true;
        if (record.name == EDF_MASK_ON_EVENT) {
            begin_mask_event(record.report_time.c_str(), now_ms);
        } else {
            finish_mask_event(record.report_time.c_str(), now_ms);
        }
    }
    return handled;
}

void EdfRecorderManager::begin_mask_event(const char *start_time,
                                          uint32_t now_ms) {
    if (!start_time || !start_time[0]) {
        status_.mask_bad_events++;
        return;
    }

    if (!status_.active || !session_clock_frozen_) {
        copy_cstr(pending_mask_event_start_time_,
                  sizeof(pending_mask_event_start_time_),
                  start_time);
        return;
    }

    EdfLocalDateTime start;
    if (!parse_session_local_time(start_time, start)) {
        status_.mask_bad_events++;
        set_error("bad_mask_on_time");
        return;
    }

    if (!advance_str_day(start)) return;

    EdfStrSessionStatus str_status = EdfStrSessionStatus::Ok;
    if (!str_.begin_mask_event(start, str_status)) {
        status_.mask_bad_events++;
        switch (str_status) {
            case EdfStrSessionStatus::MaskEventsFull:
                set_error("str_mask_events_full");
                break;
            case EdfStrSessionStatus::OffsetError:
                set_error("str_offset_failed");
                break;
            case EdfStrSessionStatus::BadSleepDay:
            default:
                set_error("bad_mask_on_sleep_day");
                break;
        }
        return;
    }

    copy_cstr(status_.last_mask_event_time,
              sizeof(status_.last_mask_event_time),
              start_time);
}

void EdfRecorderManager::finish_mask_event(const char *end_time,
                                           uint32_t now_ms) {
    if (!end_time || !end_time[0]) {
        status_.mask_bad_events++;
        return;
    }

    if (!session_clock_frozen_) freeze_session_clock(now_ms);
    if (str_start_pending_) (void)ensure_str_session_started(now_ms);
    apply_pending_mask_event(now_ms);
    if (!str_.active()) return;

    EdfLocalDateTime end;
    if (!parse_session_local_time(end_time, end)) {
        status_.mask_bad_events++;
        set_error("bad_mask_off_time");
        return;
    }

    if ((end.hour != 12 || end.minute != 0 || end.second != 0) &&
        !advance_str_day(end)) return;

    EdfStrSessionStatus str_status = EdfStrSessionStatus::Ok;
    if (!str_.finish_mask_event(end, str_status)) {
        status_.mask_bad_events++;
        switch (str_status) {
            case EdfStrSessionStatus::MaskEventsFull:
                set_error("str_mask_events_full");
                break;
            case EdfStrSessionStatus::OffsetError:
                set_error("str_offset_failed");
                break;
            case EdfStrSessionStatus::BadSleepDay:
            default:
                set_error("bad_mask_off_sleep_day");
                break;
        }
        return;
    }

    copy_cstr(status_.last_mask_event_time,
              sizeof(status_.last_mask_event_time),
              end_time);

    if (!str_.therapy_open()) {
        if (str_summary_.active()) {
            str_record_pending_write_ = true;
        } else {
            (void)write_str_day_record();
        }
    }
}

bool EdfRecorderManager::ensure_annotation_files_open(uint32_t now_ms) {
    if (capture_fault_.paused || segment_restart_pending_) return false;
    if (!status_.active || !status_.recording_start_time[0]) return false;
    if (!annotation_open_pending_ && files_open_) return true;
    if (static_cast<int32_t>(now_ms - next_annotation_open_ms_) < 0) {
        return false;
    }
    if (!session_timezone_frozen_) freeze_session_timezone();
    if (!as11_timezone_ready()) {
        next_annotation_open_ms_ = now_ms + AC_EDF_ATTACH_RETRY_MS;
        set_error("timezone_unavailable");
        return false;
    }
    if (!ensure_segment_metadata_published(status_.recording_start_time,
                                           now_ms)) {
        if (!cold_->segment_metadata_active) {
            next_annotation_open_ms_ = now_ms + AC_EDF_ATTACH_RETRY_MS;
        }
        return false;
    }

    EdfStartupTiming &timing = cold_->startup_timing;
    if (timing.active && timing.metadata_ms < 0) {
        timing.metadata_ms = millis() - timing.started_ms;
    }

    bool ok = true;
    if (!open_session_annotation_files(status_.recording_start_time)) {
        ok = false;
    }
    if (!ok) {
        next_annotation_open_ms_ = now_ms + AC_EDF_SESSION_RETRY_MS;
        return false;
    }

    annotation_open_pending_ = false;
    if (timing.active && timing.annotation_ms < 0) {
        timing.annotation_ms = millis() - timing.started_ms;
    }
    return true;
}

void EdfRecorderManager::begin_recording_gate(const char *start_time,
                                              uint32_t now_ms) {
    if (recorder_model(device_state_) == ResmedDeviceModel::Unknown ||
        !start_time || !start_time[0]) {
        status_.recording_gate_bad_events++;
        return;
    }

    cold_->startup_timing = {};
    cold_->startup_timing.active = true;
    cold_->startup_timing.started_ms = millis();

    if (cold_->segment_metadata_active && recording_gate_closed_ &&
        status_.recording_end_time[0]) {
        finalize_segment_metadata(status_.recording_end_time,
                                  status_.recording_end_time,
                                  now_ms);
    }

    if (!session_clock_frozen_) freeze_session_clock(now_ms);
    if (!session_timezone_frozen_) {
        int64_t start_epoch_ms = 0;
        if (parse_session_utc_time(start_time, start_epoch_ms)) {
            freeze_session_timezone(start_epoch_ms);
        }
    }
    if (str_start_pending_) (void)ensure_str_session_started(now_ms);
    apply_pending_mask_event(now_ms);

    active_sa2_input_ = desired_sa2_input_;
    local_sa2_queue_.clear();
    local_sa2_clock_ = {};
    if (active_sa2_input_ == EdfSa2Input::LocalOximetry) {
        int64_t start_epoch_ms = 0;
        if (!parse_session_utc_time(start_time, start_epoch_ms)) {
            status_.recording_gate_bad_events++;
            set_error("local_sa2_clock_failed");
        } else {
            local_sa2_clock_.valid = true;
            local_sa2_clock_.observed_ms = now_ms;
            local_sa2_clock_.epoch_ms = start_epoch_ms;
        }
    }

    recording_gate_open_ = true;
    recording_gate_closed_ = false;
    copy_cstr(status_.recording_start_time,
              sizeof(status_.recording_start_time),
              start_time);
    status_.recording_end_time[0] = 0;
    pending_stream_frame_.reset();
    numeric_open_frame_buffer_.clear();
    next_numeric_open_ms_ = now_ms;
    annotation_open_pending_ = true;
    next_annotation_open_ms_ = now_ms;
    (void)ensure_annotation_files_open(now_ms);
}

void EdfRecorderManager::close_recording_gate(const char *end_time,
                                              uint32_t now_ms) {
    (void)now_ms;

    if (!end_time || !end_time[0]) {
        status_.recording_gate_bad_events++;
        return;
    }

    recording_gate_open_ = false;
    recording_gate_closed_ = true;
    copy_cstr(status_.recording_end_time,
              sizeof(status_.recording_end_time),
              end_time);

    drain_local_sa2();
    segment_close_pending_ = !close_recording_segment();
}

bool EdfRecorderManager::close_recording_segment() {
    log_startup_timing("closed_before_ready");
    release_stream();
    if (assembler_.frame_in_progress() && pending_stream_frame_) {
        cold_->record_block = {};
        if (!assembler_.ingest_frame(*pending_stream_frame_)) {
            note_stream_block(*pending_stream_frame_,
                              assembler_.status().blocked_reason);
            return false;
        }
    }
    pending_stream_frame_.reset();
    finish_stream_block();
    drain_local_sa2();

    int64_t end_ms = 0;
    if (active_sa2_input_ == EdfSa2Input::LocalOximetry) {
        const char *end = status_.recording_end_time;
        if (!*end && session_ && session_->status().session_id == status_.session_id &&
            session_->status().state != SessionState::Active) {
            end = session_->status().end_device_time;
        }
        if (*end) (void)parse_session_utc_time(end, end_ms);
    }

    if (!assembler_.end_session(end_ms)) {
        if (!numeric_open_synced_) {
            const uint32_t now_ms = millis();
            if (ensure_annotation_files_open(now_ms) &&
                ensure_numeric_files_open(now_ms, status_.recording_start_time)) {
                (void)sync_numeric_open_status(now_ms);
            }
        }
        return false;
    }

    const bool closed = close_session_files();
    if (!closed) return false;

    annotation_start_epoch_ms_ = 0;
    next_annotation_open_ms_ = 0;
    annotation_open_pending_ = false;
    numeric_open_frame_buffer_.clear();
    local_sa2_queue_.clear();
    local_sa2_clock_ = {};
    return true;
}

void EdfRecorderManager::poll_capture_storage(uint32_t now_ms) {
    EdfCaptureFault fault;
    if (!StorageService::try_edf_capture_fault(fault)) return;

    const bool failed = fault.sequence != capture_fault_.sequence;
    const bool written = fault.write_sequence != capture_fault_.write_sequence;
    capture_fault_ = fault;

    if (failed) {
        // Drop only volatile work. Storage has already closed the damaged files.
        release_stream();
        assembler_.reset();
        local_sa2_queue_.clear();
        segment_close_pending_ = !close_recording_segment();
        segment_restart_pending_ = status_.active;
        next_storage_retry_ms_ = now_ms + AC_EDF_STORAGE_RETRY_MS;
    }

    if (fault.paused && cold_->segment_metadata_active) {
        if (fault.committed_duration_ms != 0) {
            const int64_t end = cold_->segment_metadata.raw_segment_start_ms +
                                static_cast<int64_t>(fault.committed_duration_ms);
            (void)finalize_segment_metadata_at(end, end, now_ms);
        } else {
            // No numeric record was committed. Keep the original provenance
            // file, without inventing an end time for an empty segment.
            cold_->segment_metadata_active = false;
            cold_->metadata_open_publication = {};
        }
    }

    const bool metadata_failed = status_.active && cold_->segment_metadata_active &&
        !cold_->metadata_publisher.completed(cold_->metadata_open_publication) &&
        cold_->metadata_publisher.last_error()[0];
    if (metadata_failed) {
        metadata_write_failed_ = true;
        copy_cstr(status_.storage_error, sizeof(status_.storage_error),
                  cold_->metadata_publisher.last_error());
    } else if (written) {
        metadata_write_failed_ = false;
    }
    const bool blocked = fault.active || metadata_write_failed_;
    if (blocked && !storage_issue_active_) {
        Log::logf(CAT_EDF, LOG_WARN, "recording suspended error=%s\n",
                  fault.active ? fault.error : cold_->metadata_publisher.last_error());
    } else if (!blocked && storage_issue_active_) {
        Log::logf(CAT_EDF, LOG_INFO, "recording resumed in new files\n");
    }
    storage_issue_active_ = blocked;

    if (!fault.paused || !status_.active ||
        (!recording_gate_open_ && !recording_gate_recovery_pending_) ||
        segment_close_pending_ || cold_->segment_metadata_active ||
        static_cast<int32_t>(now_ms - next_storage_retry_ms_) < 0) return;

    next_storage_retry_ms_ = now_ms + AC_EDF_STORAGE_RETRY_MS;
    if (StorageService::retry_edf_capture(fault.sequence)) {
        capture_fault_.paused = false;
        segment_restart_pending_ = true;
        next_attach_ms_ = now_ms;
        next_numeric_open_ms_ = now_ms;
    }
}

bool EdfRecorderManager::ensure_segment_metadata_published(
    const char *start_time,
    uint32_t now_ms) {
    if (cold_->segment_metadata_active) {
        const bool ready =
            cold_->metadata_publisher.completed(cold_->metadata_open_publication);
        if (!ready && cold_->metadata_publisher.last_error()[0]) {
            set_error(cold_->metadata_publisher.last_error());
        }
        return ready;
    }
    if (!queue_pending_final_metadata()) return false;

    EdfSessionMetadata metadata;
    if (!build_segment_metadata(start_time, metadata)) {
        set_error("session_metadata_invalid");
        return false;
    }

    const EdfSessionMetadataPublication publication =
        cold_->metadata_publisher.publish(metadata);
    if (!publication.valid()) {
        set_error("session_metadata_queue_full");
        return false;
    }

    cold_->segment_metadata = metadata;
    cold_->metadata_open_publication = publication;
    cold_->segment_metadata_active = true;
    cold_->metadata_publisher.poll(now_ms);
    return cold_->metadata_publisher.completed(cold_->metadata_open_publication);
}

bool EdfRecorderManager::build_segment_metadata(
    const char *start_time,
    EdfSessionMetadata &metadata) const {
    if (!session_clock_frozen_ || !session_timezone_frozen_ || !session_) {
        return false;
    }

    int64_t raw_segment_start_ms = 0;
    if (!parse_session_raw_time(start_time, raw_segment_start_ms)) {
        return false;
    }

    const SessionStatus &session = session_->status();
    int64_t raw_therapy_start_ms = raw_segment_start_ms;
    if (session.start_device_time[0] &&
        !parse_session_raw_time(session.start_device_time,
                                raw_therapy_start_ms)) {
        return false;
    }

    return edf_session_metadata_begin(
        raw_segment_start_ms,
        raw_therapy_start_ms,
        session_clock_,
        session_timezone_offset_minutes_,
        status_.session_id,
        metadata);
}

bool EdfRecorderManager::finalize_segment_metadata(
    const char *segment_end_time,
    const char *therapy_end_time,
    uint32_t now_ms,
    EdfSessionMetadata *finalized_metadata) {
    if (!cold_->segment_metadata_active) return false;

    int64_t raw_segment_end_ms = 0;
    int64_t raw_therapy_end_ms = 0;
    if (!parse_session_raw_time(segment_end_time, raw_segment_end_ms) ||
        !parse_session_raw_time(therapy_end_time, raw_therapy_end_ms)) {
        set_error("session_metadata_end_invalid");
        cold_->segment_metadata_active = false;
        cold_->metadata_open_publication = {};
        return false;
    }

    return finalize_segment_metadata_at(raw_segment_end_ms,
                                        raw_therapy_end_ms,
                                        now_ms,
                                        finalized_metadata);
}

bool EdfRecorderManager::finalize_segment_metadata_at(
    int64_t raw_segment_end_ms,
    int64_t raw_therapy_end_ms,
    uint32_t now_ms,
    EdfSessionMetadata *finalized_metadata) {
    if (!cold_->segment_metadata_active) return false;

    EdfSessionMetadata finalized = cold_->segment_metadata;
    if (!edf_session_metadata_finalize(finalized,
                                       raw_segment_end_ms,
                                       raw_therapy_end_ms)) {
        set_error("session_metadata_finalize_failed");
        cold_->segment_metadata_active = false;
        cold_->metadata_open_publication = {};
        return false;
    }

    if (cold_->pending_final_metadata_valid) {
        set_error("session_metadata_finalize_queue_full");
        return false;
    }

    cold_->pending_final_metadata = finalized;
    cold_->pending_final_metadata_valid = true;
    cold_->segment_metadata_active = false;
    cold_->metadata_open_publication = {};
    (void)queue_pending_final_metadata();
    cold_->metadata_publisher.poll(now_ms);
    if (finalized_metadata) *finalized_metadata = finalized;
    return true;
}

bool EdfRecorderManager::queue_pending_final_metadata() {
    if (!cold_->pending_final_metadata_valid) return true;

    const EdfSessionMetadataPublication publication =
        cold_->metadata_publisher.publish(cold_->pending_final_metadata);
    if (!publication.valid()) return false;

    cold_->pending_final_metadata = {};
    cold_->pending_final_metadata_valid = false;
    return true;
}

void EdfRecorderManager::handle_event_frame(const As11EventFrame &frame,
                                            uint32_t now_ms) {
    if (storage_suspended_ || !status_.enabled ||
        recorder_model(device_state_) == ResmedDeviceModel::Unknown) {
        return;
    }

    observe_str_summary_event(frame, now_ms);
    (void)handle_mask_event_frame(frame, now_ms);
    const bool recording_gate_frame =
        handle_recording_gate_frame(frame, now_ms);
    if (!status_.active) return;

    status_.event_records += frame.event_count;

    for (size_t i = 0; i < frame.event_count; ++i) {
        const As11EventRecord &record = frame.events[i];
        if (!recording_gate_frame &&
            !edf_event_record_is_mask_event(frame, record) &&
            edf_event_frame_is_respiratory(frame)) {
            (void)enqueue_event_annotation(EdfAnnotationKind::Eve, record);
            if (edf_event_record_is_csr(record)) {
                (void)enqueue_event_annotation(EdfAnnotationKind::Csl, record);
            }
        }
    }
}

void EdfRecorderManager::event_frame_observer(
    void *context,
    const As11EventFrame &frame,
    uint32_t now_ms) {
    static_cast<EdfRecorderManager *>(context)->handle_event_frame(frame,
                                                                   now_ms);
}

bool EdfRecorderManager::record_observer(
    void *context,
    const EdfCompletedRecordView &record) {
    return static_cast<EdfRecorderManager *>(context)
        ->handle_completed_record(record);
}

void EdfRecorderManager::dispatch_session_edges(uint32_t now_ms) {
    const SessionStatus &session = session_->status();

    if (session.start_count != seen_session_starts_) {
        seen_session_starts_ = session.start_count;
        if (status_.enabled) start_session(session, now_ms, "session_start");
    }

    if (session.end_count != seen_session_ends_) {
        seen_session_ends_ = session.end_count;
        end_session(session, now_ms, "session_end");
    }

    if (status_.enabled && session.state == SessionState::Active &&
        !status_.active &&
        !recording_gate_closed_ &&
        static_cast<int32_t>(now_ms - next_session_start_ms_) >= 0) {
        start_session(session, now_ms, "active_session");
    }
    if (status_.active &&
        (!status_.enabled || session.state != SessionState::Active)) {
        end_session(session, now_ms,
                    status_.enabled ? "session_idle" : "disabled");
    }
}

void EdfRecorderManager::start_session(const SessionStatus &session,
                                       uint32_t now_ms,
                                       const char *reason) {
    if (status_.active && status_.session_id == session.session_id) return;
    if (recorder_model(device_state_) == ResmedDeviceModel::Unknown) {
        next_session_start_ms_ = now_ms + AC_EDF_SESSION_RETRY_MS;
        return;
    }

    if (cold_->segment_metadata_active && session.start_device_time[0]) {
        finalize_segment_metadata(session.start_device_time,
                                  session.start_device_time,
                                  now_ms);
    }

    if (!flush_pending_str_record(reason ? reason : "session_start")) {
        Log::logf(CAT_EDF, LOG_WARN,
                  "pending STR record flush failed before session start "
                  "id=%lu error=%s\n",
                  static_cast<unsigned long>(status_.session_id),
                  status_.last_error[0] ? status_.last_error : "--");
        next_session_start_ms_ = now_ms + AC_EDF_SESSION_RETRY_MS;
        return;
    }

    cold_->str_session_checkpoint = str_;
    cold_->str_session_checkpoint_valid = true;

    release_stream();
    const StatusCarryover carryover = preserve_status_carryover(status_);
    assembler_.reset();

    cold_->record_block = {};
    cold_->stream_block = {};
    cold_->longest_stream_block = {};
    cold_->stream_block_count = 0;
    cold_->stream_block_ms = 0;
    cold_->stream_loss_logged = false;
    cold_->session_had_numeric_frames = false;
    cold_->last_detach.reset();

    status_ = {};
    restore_status_carryover(status_, carryover);
    status_.stream_handle = STREAM_CONSUMER_INVALID;
    status_.active = true;
    status_.session_id = session.session_id;
    status_.sessions_started++;
    (void)time_sync_->refresh_as11_clock_reference();
    session_clock_ = {};
    session_clock_frozen_ = false;
    session_timezone_offset_minutes_ = 0;
    session_timezone_frozen_ = false;
    active_sa2_input_ = desired_sa2_input_;
    local_sa2_clock_ = {};
    local_sa2_queue_.clear();
    status_.clock_correction_applied = false;
    status_.clock_correction_ms = 0;
    annotation_start_epoch_ms_ = 0;
    next_annotation_open_ms_ = now_ms;
    recording_gate_open_ = false;
    recording_gate_closed_ = false;
    segment_close_pending_ = false;
    segment_restart_pending_ = false;
    recording_gate_recovery_pending_ =
        session.recovered_active_start ||
        (reason && (strcmp(reason, "enabled_active") == 0 ||
                    strcmp(reason, "active_session") == 0));
    if (recording_gate_recovery_pending_) freeze_session_clock(now_ms);
    numeric_files_open_ = false;
    annotation_open_synced_ = false;
    numeric_open_synced_ = false;
    numeric_segment_day_ = 0;
    pending_stream_frame_.reset();
    numeric_open_frame_buffer_.clear();
    reset_numeric_schemas();
    next_attach_ms_ = now_ms;
    next_numeric_open_ms_ = now_ms;
    cancel_session_rpc_requests();
    str_summary_stop_notification_generation_ =
        str_summary_notification_generation_;
    str_summary_stop_session_id_ = 0;
    str_start_pending_ = false;
    pending_str_start_time_[0] = 0;
    snapshot_event_coverage();

    begin_str_session(session.start_device_time, now_ms);
    apply_pending_mask_event(now_ms);

    Log::logf(CAT_EDF, LOG_DEBUG,
              "recorder session start id=%lu reason=%s\n",
              static_cast<unsigned long>(status_.session_id),
              reason ? reason : "--");
}

void EdfRecorderManager::end_session(const SessionStatus &session,
                                     uint32_t now_ms,
                                     const char *reason,
                                     const char *recording_end_time) {
    if (!status_.active) return;
    update_event_coverage();

    const bool recording_gate_seen = status_.recording_start_time[0] != 0;
    if (recording_gate_seen) {
        if (!session_clock_frozen_) freeze_session_clock(now_ms);
        if (str_start_pending_) (void)ensure_str_session_started(now_ms);
        apply_pending_mask_event(now_ms);
    } else {
        cancel_session_rpc_requests();
        if (cold_->str_session_checkpoint_valid) {
            str_ = cold_->str_session_checkpoint;
        }
        decltype(cold_->str_completed_days){}.swap(cold_->str_completed_days);
        str_start_pending_ = false;
        pending_str_start_time_[0] = 0;
        pending_mask_event_start_time_[0] = 0;
    }

    recording_gate_open_ = false;
    if (!close_recording_segment()) {
        segment_close_pending_ = true;
        return;
    }
    segment_close_pending_ = false;

    if (recording_gate_seen &&
        !finish_str_session(session, now_ms, recording_end_time)) {
        Log::logf(CAT_EDF, LOG_WARN,
                  "STR session end skipped id=%lu error=%s\n",
                  static_cast<unsigned long>(status_.session_id),
                  status_.last_error[0] ? status_.last_error : "--");
    }
    cold_->str_session_checkpoint_valid = false;

    const char *segment_end = recording_end_time && recording_end_time[0]
        ? recording_end_time
        : (status_.recording_end_time[0]
               ? status_.recording_end_time
               : session.end_device_time);
    const char *therapy_end = session.end_device_time[0]
        ? session.end_device_time
        : segment_end;
    EdfSessionMetadata finalized_metadata;
    bool metadata_finalized = false;
    if (segment_end && segment_end[0] && therapy_end && therapy_end[0]) {
        metadata_finalized = finalize_segment_metadata(
            segment_end,
            therapy_end,
            now_ms,
            &finalized_metadata);
    }

    status_.active = false;
    recording_gate_recovery_pending_ = false;
    annotation_open_pending_ = false;
    str_start_pending_ = false;
    pending_str_start_time_[0] = 0;
    pending_mask_event_start_time_[0] = 0;
    numeric_open_frame_buffer_.clear();
    status_.sessions_ended++;
    if (recording_gate_seen && str_.active() &&
        recorder_model(device_state_) == ResmedDeviceModel::AirMini) {
        SleepDayId day;
        (void)SleepDayId::from_epoch_days(str_.day_epoch_days(), day);
        if (++history_generation_ == 0) ++history_generation_;

        post_therapy_history_pending_ = cold_->history.request(
            day, day, history_generation_, now_ms,
            AC_EDF_STR_SUMMARY_TRIGGER_WAIT_MS,
            session_timezone_offset_minutes_, session_clock_) ==
            OperationAdmission::Accepted;
    }
    cold_->latest_catalog_refresh_hint = {};
    if (metadata_finalized) {
        EdfCatalogRefreshHint &hint =
            cold_->latest_catalog_refresh_hint;
        hint.sessions_ended = status_.sessions_ended;
        hint.sleep_day = finalized_metadata.canonical_sleep_day;
        copy_cstr(hint.datalog_sleep_day,
                  sizeof(hint.datalog_sleep_day),
                  finalized_metadata.datalog_sleep_day);
    }
    status_.event_coverage_session_gap_count =
        event_coverage_session_gaps();

    const uint32_t enqueue_failures =
        status_.record_enqueue_failures +
        status_.annotation_enqueue_failures +
        status_.str_enqueue_failures;
    const uint32_t stream_queue_drops =
        status_.frame_drops >= status_.numeric_open_buffer_drops
            ? status_.frame_drops - status_.numeric_open_buffer_drops
            : status_.frame_drops;

    if (!cold_->session_had_numeric_frames && !assembler_.status().frames) {
        const auto broker = cold_->last_detach ? *cold_->last_detach : ColdState::BrokerState(*stream_);
        Log::logf(CAT_EDF, LOG_WARN,
                  "session ended without numeric frames id=%lu gate_seen=%s attach_failures=%lu "
                  "broker_at=%s active=%u pending=%u error_cmd=%s command_errors=%lu payloads=%lu\n",
                  static_cast<unsigned long>(status_.session_id), recording_gate_seen ? "yes" : "no",
                  static_cast<unsigned long>(status_.attach_failures), cold_->last_detach ? "detach" : "end",
                  unsigned(broker.active), unsigned(broker.pending),
                  broker.error == StreamCommandType::Start ? "start" :
                  broker.error == StreamCommandType::Stop ? "stop" : "none",
                  static_cast<unsigned long>(broker.command_errors), static_cast<unsigned long>(broker.payloads));
    }

    Log::logf(CAT_EDF, LOG_DEBUG,
              "recorder session end id=%lu reason=%s frames=%lu events=%lu\n",
              static_cast<unsigned long>(status_.session_id),
              reason ? reason : "--",
              static_cast<unsigned long>(assembler_.status().frames),
              static_cast<unsigned long>(status_.event_records));

    if (status_.frame_drops || status_.numeric_open_buffer_drops ||
        status_.numeric_record_drops || status_.local_sa2_queue_drops ||
        enqueue_failures) {
        Log::logf(CAT_EDF, LOG_WARN,
                  "recorder data loss id=%lu queue_drops=%lu "
                  "open_buffer_drops=%lu sa2_queue_drops=%lu "
                  "numeric_drops=%lu "
                  "enqueue_failures=%lu\n",
                  static_cast<unsigned long>(status_.session_id),
                  static_cast<unsigned long>(stream_queue_drops),
                  static_cast<unsigned long>(
                      status_.numeric_open_buffer_drops),
                  static_cast<unsigned long>(
                      status_.local_sa2_queue_drops),
                  static_cast<unsigned long>(status_.numeric_record_drops),
                  static_cast<unsigned long>(enqueue_failures));
    }
    if (cold_->stream_block_count) {
        const ColdState::StreamBlock &longest = cold_->longest_stream_block;
        Log::logf(CAT_EDF, stream_queue_drops ? LOG_WARN : LOG_DEBUG,
                  "recorder waits id=%lu count=%lu ms=%lu max_ms=%lu "
                  "reason=%s slots=%d frame=%s\n",
                  static_cast<unsigned long>(status_.session_id),
                  static_cast<unsigned long>(cold_->stream_block_count),
                  static_cast<unsigned long>(cold_->stream_block_ms),
                  static_cast<unsigned long>(longest.duration_ms),
                  longest.reason, longest.storage_slots, longest.frame_start);
    }
    if (status_.file_open_failures) {
        Log::logf(CAT_EDF, LOG_WARN,
                  "recorder open attempts failed id=%lu count=%lu "
                  "last_error=%.64s\n",
                  static_cast<unsigned long>(status_.session_id),
                  static_cast<unsigned long>(status_.file_open_failures),
                  status_.last_error[0] ? status_.last_error : "--");
    }
    if (status_.event_coverage_session_gap_count) {
        Log::logf(CAT_EDF, LOG_WARN,
                  "recorder event coverage gaps id=%lu count=%lu\n",
                  static_cast<unsigned long>(status_.session_id),
                  static_cast<unsigned long>(
                      status_.event_coverage_session_gap_count));
    }
    if (status_.metadata_failures) {
        Log::logf(CAT_EDF, LOG_WARN,
                  "recorder metadata failures id=%lu count=%lu "
                  "last_error=%.64s\n",
                  static_cast<unsigned long>(status_.session_id),
                  static_cast<unsigned long>(status_.metadata_failures),
                  status_.last_error[0] ? status_.last_error : "--");
    }
}

bool EdfRecorderManager::open_session_annotation_files(
    const char *annotation_start_time) {
    if (files_open_) return true;

    int64_t annotation_start_ms = 0;
    if (!parse_session_utc_time(annotation_start_time,
                                annotation_start_ms)) {
        status_.file_open_failures++;
        set_error("bad_annotation_epoch");
        return false;
    }

    EdfLocalDateTime start;
    if (!parse_session_local_time(annotation_start_time, start)) {
        status_.file_open_failures++;
        set_error("bad_annotation_time");
        return false;
    }

    return open_session_annotation_files_at(start, annotation_start_ms);
}

bool EdfRecorderManager::open_session_annotation_files_at(
    const EdfLocalDateTime &start,
    int64_t annotation_start_ms) {
    if (files_open_) return true;
    if (!cold_->segment_metadata_active ||
        !cold_->metadata_publisher.completed(cold_->metadata_open_publication)) {
        set_error("session_metadata_not_durable");
        return false;
    }

    char date[9] = {};
    char time[9] = {};
    if (!edf_header_date(start, date, sizeof(date)) ||
        !edf_header_time(start, time, sizeof(time))) {
        status_.file_open_failures++;
        set_error("bad_edf_time");
        return false;
    }

    char recording_id[AC_EDF_STORAGE_RECORDING_ID_MAX] = {};
    if (!build_recording_id(start, recording_id, sizeof(recording_id))) {
        status_.file_open_failures++;
        set_error("identity_unavailable");
        return false;
    }
    EdfHeaderInfo info;
    info.patient_id = "AirCANnect";
    info.recording_id = recording_id;
    info.start_date = date;
    info.start_time = time;
    info.record_count = 0;

    char path[AC_STORAGE_WRITE_PATH_MAX] = {};
    const bool eve_open = enqueue_annotation_file_open(
        EdfAnnotationKind::Eve, start, info, path, sizeof(path),
        eve_open_handle_);
    if (!eve_open) {
        status_.file_open_failures++;
        return false;
    }
    const bool csl_open = enqueue_annotation_file_open(
        EdfAnnotationKind::Csl, start, info, path, sizeof(path),
        csl_open_handle_);
    if (!csl_open) {
        (void)StorageService::enqueue_edf_close_annotation(
            EdfAnnotationKind::Eve);
        eve_open_handle_ = {};
        status_.file_open_failures++;
        return false;
    }

    files_open_ = true;
    annotation_start_epoch_ms_ =
        edf_floor_epoch_ms_to_second(annotation_start_ms);
    return true;
}

bool EdfRecorderManager::build_recording_id(const EdfLocalDateTime &start,
                                            char *dst,
                                            size_t dst_size) const {
    if (!device_state_) return false;
    const As11DeviceState &state = *device_state_;
    if (state.serial_number().empty() || !state.platform_id_valid() ||
        !state.variant_id_valid()) {
        return false;
    }
    return edf_recording_id(start,
                            state.serial_number().c_str(),
                            state.platform_id(),
                            state.variant_id(),
                            dst,
                            dst_size);
}

bool EdfRecorderManager::enqueue_numeric_file_open(
    const EdfFileSchema &schema,
    const EdfLocalDateTime &start,
    const EdfHeaderInfo &info,
    char *path,
    size_t path_size,
    EdfStorageOpenHandle &handle) {
    handle = {};
    if (!edf_datalog_path(schema.kind, start, path, path_size)) {
        set_error("path_failed");
        return false;
    }

    if (!StorageService::enqueue_edf_open_numeric(path, schema, info, status_.session_id,
                                                  &handle)) {
        char error[80] = {};
        snprintf(error, sizeof(error), "open_queue_%s",
                 edf_file_tag(schema.kind));
        set_error(error);
        return false;
    }
    return true;
}

void EdfRecorderManager::reset_numeric_schemas() {
    for (NumericSchemaState &state : cold_->numeric_schemas) {
        state.open = false;
        state.open_handle = {};
        edf_reset_numeric_file_layout(state.layout);
    }
}

void EdfRecorderManager::enqueue_numeric_file_closes() {
    for (NumericSchemaState &state : cold_->numeric_schemas) {
        if (!state.open) continue;

        (void)StorageService::enqueue_edf_close_numeric(
            state.layout.schema.kind);
        state.open = false;
    }
}

bool EdfRecorderManager::build_numeric_schemas() {
    reset_numeric_schemas();
    const char *accepted = stream_
                               ? stream_->accepted_data_ids_csv().c_str()
                               : "";
    bool any_enabled = false;
    const ResmedDeviceModel model = recorder_model(device_state_);
    size_t count = 0;
    const EdfFileSchema *schemas = edf_numeric_schemas(count);
    for (size_t i = 0; i < count; ++i) {
        NumericSchemaState &state = cold_->numeric_schemas[i];
        const bool local_sa2 = schemas[i].series == EdfSeriesId::Sa2 &&
            active_sa2_input_ == EdfSa2Input::LocalOximetry;
        const bool built = local_sa2
            ? edf_build_full_numeric_file_layout(schemas[i].kind,
                                                 state.layout)
            : edf_build_numeric_file_layout(schemas[i].kind,
                                            accepted,
                                            state.layout,
                                            model);
        if (!built) {
            set_error("numeric_schema_failed");
            return false;
        }
        any_enabled = any_enabled || state.layout.enabled;
    }
    if (!any_enabled) {
        set_error("no_accepted_numeric_streams");
        return false;
    }
    return true;
}

bool EdfRecorderManager::numeric_stream_ready() const {
    if (!stream_ || status_.stream_handle == STREAM_CONSUMER_INVALID) {
        return false;
    }
    if (!stream_->consumer_active(status_.stream_handle)) {
        return false;
    }
    if (!stream_->actual_active()) {
        return false;
    }

    return edf_numeric_stream_available(
        stream_->accepted_data_ids_csv().c_str(),
        recorder_model(device_state_));
}

bool EdfRecorderManager::open_numeric_files_from_stream(uint32_t now_ms) {
    if (numeric_files_open_) return true;
    if (static_cast<int32_t>(now_ms - next_numeric_open_ms_) < 0) {
        return false;
    }
    if (!numeric_stream_ready()) {
        return false;
    }

    EdfStartupTiming &timing = cold_->startup_timing;
    if (timing.active && timing.stream_ms < 0) {
        timing.stream_ms = millis() - timing.started_ms;
    }

    if (segment_restart_pending_ ||
        !recording_gate_open_ || !status_.recording_start_time[0]) {
        if (!segment_restart_pending_ && !recording_gate_recovery_pending_) {
            StreamFrameRef discarded;
            while (stream_->next_frame(status_.stream_handle, discarded)) {
            }
            pending_stream_frame_.reset();
            return false;
        }

        if (!take_numeric_open_stream_frame(pending_stream_frame_)) {
            return false;
        }
        if (!pending_stream_frame_) return false;
        if (!pending_stream_frame_->start_time[0]) {
            pending_stream_frame_.reset();
            status_.file_open_failures++;
            next_numeric_open_ms_ = now_ms + AC_EDF_SESSION_RETRY_MS;
            set_error("missing_recovery_start_time");
            return false;
        }

        StreamFrameRef recovery_frame = pending_stream_frame_;
        const bool restarting = segment_restart_pending_;
        segment_restart_pending_ = false;
        recording_gate_recovery_pending_ = false;
        if (!restarting) status_.recording_gate_recoveries++;
        begin_recording_gate(recovery_frame->start_time, now_ms);
        pending_stream_frame_ = recovery_frame;
        Log::logf(CAT_EDF, restarting ? LOG_DEBUG : LOG_INFO,
                  "recording gate recovered id=%lu start=%s\n",
                  static_cast<unsigned long>(status_.session_id),
                  status_.recording_start_time[0]
                      ? status_.recording_start_time
                      : "--");
    }

    if (!assembler_.status().active) {
        if (!session_timezone_frozen_) return false;
        if (!take_numeric_open_stream_frame(pending_stream_frame_)) return false;

        if (!pending_stream_frame_->start_time[0]) {
            pending_stream_frame_.reset();
            status_.file_open_failures++;
            next_numeric_open_ms_ = now_ms + AC_EDF_SESSION_RETRY_MS;
            set_error("missing_numeric_start_time");
            return false;
        }

        EdfLocalDateTime start;
        const bool have_start =
            parse_session_local_time(status_.recording_start_time, start) &&
            edf_sleep_day_epoch_days(start, numeric_segment_day_);

        if (!have_start) set_error("bad_numeric_start_time");
        if (!have_start || !build_numeric_schemas()) {
            status_.file_open_failures++;
            next_numeric_open_ms_ = now_ms + AC_EDF_SESSION_RETRY_MS;
            return false;
        }

        if (!assembler_.start_session(status_.recording_start_time,
                                      session_clock_, active_sa2_input_, true)) {
            set_error(assembler_.status().last_error);
            status_.file_open_failures++;
            next_numeric_open_ms_ = now_ms + AC_EDF_SESSION_RETRY_MS;
            return false;
        }
        numeric_open_synced_ = false;
    }

    if (!ensure_annotation_files_open(now_ms)) return false;

    return ensure_numeric_files_open(now_ms, status_.recording_start_time);
}

bool EdfRecorderManager::ensure_numeric_files_open(
    uint32_t now_ms,
    const char *numeric_start_time) {
    if (numeric_files_open_) return true;
    if (static_cast<int32_t>(now_ms - next_numeric_open_ms_) < 0) {
        return false;
    }

    EdfLocalDateTime numeric_start;
    if (!parse_session_local_time(numeric_start_time, numeric_start)) {
        status_.file_open_failures++;
        next_numeric_open_ms_ = now_ms + AC_EDF_SESSION_RETRY_MS;
        set_error("bad_numeric_start_time");
        return false;
    }
    uint16_t numeric_day = 0;
    if (!edf_sleep_day_epoch_days(numeric_start, numeric_day)) {
        status_.file_open_failures++;
        next_numeric_open_ms_ = now_ms + AC_EDF_SESSION_RETRY_MS;
        set_error("bad_numeric_sleep_day");
        return false;
    }

    char date[9] = {};
    char time[9] = {};
    if (!edf_header_date(numeric_start, date, sizeof(date)) ||
        !edf_header_time(numeric_start, time, sizeof(time))) {
        status_.file_open_failures++;
        next_numeric_open_ms_ = now_ms + AC_EDF_SESSION_RETRY_MS;
        set_error("bad_numeric_edf_time");
        return false;
    }

    char recording_id[AC_EDF_STORAGE_RECORDING_ID_MAX] = {};
    if (!build_recording_id(numeric_start, recording_id,
                            sizeof(recording_id))) {
        status_.file_open_failures++;
        next_numeric_open_ms_ = now_ms + AC_EDF_SESSION_RETRY_MS;
        set_error("numeric_identity_unavailable");
        return false;
    }

    numeric_open_synced_ = false;

    EdfHeaderInfo info;
    info.patient_id = "AirCANnect";
    info.recording_id = recording_id;
    info.start_date = date;
    info.start_time = time;
    info.record_count = 0;

    char path[AC_STORAGE_WRITE_PATH_MAX] = {};
    numeric_files_open_ = false;
    for (NumericSchemaState &state : cold_->numeric_schemas) {
        if (!state.layout.enabled) continue;

        if (!enqueue_numeric_file_open(state.layout.schema,
                                       numeric_start,
                                       info,
                                       path,
                                       sizeof(path),
                                       state.open_handle)) {
            enqueue_numeric_file_closes();
            status_.file_open_failures++;
            next_numeric_open_ms_ = now_ms + AC_EDF_SESSION_RETRY_MS;
            numeric_files_open_ = false;
            return false;
        }
        state.open = true;
        numeric_files_open_ = true;
    }

    numeric_segment_day_ = numeric_day;
    if (numeric_files_open_) {
        EdfStartupTiming &timing = cold_->startup_timing;
        if (timing.active && timing.numeric_ms < 0) {
            timing.numeric_ms = millis() - timing.started_ms;
        }

        const NumericSchemaState *numeric = cold_->numeric_schemas;
        Log::logf(CAT_EDF, LOG_DEBUG,
                  "numeric files open start=%s accepted=%s brp=%u "
                  "pld=%u sa2=%u tcv=%u\n",
                  numeric_start_time ? numeric_start_time : "--",
                  stream_->accepted_data_ids_csv().c_str(),
                  static_cast<unsigned>(
                      numeric[edf_series_index(EdfSeriesId::Brp)]
                          .layout.schema.source_signal_count),
                  static_cast<unsigned>(
                      numeric[edf_series_index(EdfSeriesId::Pld)]
                          .layout.schema.source_signal_count),
                  static_cast<unsigned>(
                      numeric[edf_series_index(EdfSeriesId::Sa2)]
                          .layout.schema.source_signal_count),
                  static_cast<unsigned>(
                      numeric[edf_series_index(EdfSeriesId::Tcv)]
                          .layout.schema.source_signal_count));
    }
    return true;
}

bool EdfRecorderManager::enqueue_annotation_file_open(
    EdfAnnotationKind kind,
    const EdfLocalDateTime &start,
    const EdfHeaderInfo &info,
    char *path,
    size_t path_size,
    EdfStorageOpenHandle &handle) {
    handle = {};
    if (!edf_datalog_annotation_path(kind, start, path, path_size)) {
        set_error("annotation_path_failed");
        return false;
    }

    if (!StorageService::enqueue_edf_open_annotation(path, kind, info, status_.session_id,
                                                     &handle)) {
        char error[80] = {};
        snprintf(error, sizeof(error), "open_queue_%s",
                 edf_annotation_file_tag(kind));
        set_error(error);
        return false;
    }
    return true;
}

bool EdfRecorderManager::close_session_files() {
    if (!files_open_ && !numeric_files_open_) {
        return true;
    }

    if (StorageService::enqueue_edf_close_all(&cold_->record_block) !=
        EdfStorageEnqueueResult::Accepted) {
        return false;
    }

    numeric_files_open_ = false;
    files_open_ = false;
    annotation_open_synced_ = false;
    numeric_open_synced_ = false;
    eve_open_handle_ = {};
    csl_open_handle_ = {};
    numeric_segment_day_ = 0;
    pending_stream_frame_.reset();
    numeric_open_frame_buffer_.clear();
    reset_numeric_schemas();
    return true;
}

void EdfRecorderManager::sync_annotation_open_status() {
    if (!status_.active || !files_open_ || annotation_open_synced_) return;

    EdfStorageOpenResult eve;
    EdfStorageOpenResult csl;
    const EdfStorageOpenRead eve_read =
        StorageService::edf_open_result(eve_open_handle_, eve);
    const EdfStorageOpenRead csl_read =
        StorageService::edf_open_result(csl_open_handle_, csl);

    observe_startup_open(eve_open_handle_, eve_read, eve, "EVE");
    observe_startup_open(csl_open_handle_, csl_read, csl, "CSL");

    const bool eve_known = eve_read == EdfStorageOpenRead::Known;
    const bool csl_known = csl_read == EdfStorageOpenRead::Known;
    if (eve_read == EdfStorageOpenRead::Unavailable ||
        csl_read == EdfStorageOpenRead::Unavailable ||
        (eve_known && !eve.complete) || (csl_known && !csl.complete)) {
        return;
    }

    if (eve_known && csl_known &&
        eve.success && csl.success &&
        eve.open && csl.open) {
        annotation_open_synced_ = true;
        if (status_.eve_records < eve.record_count) {
            status_.eve_records = eve.record_count;
        }
        if (status_.csl_records < csl.record_count) {
            status_.csl_records = csl.record_count;
        }
        return;
    }

    status_.file_open_failures++;
    if (eve_known && !eve.success) {
        set_error(open_result_error(eve, "annotation_open_failed"));
    } else if (csl_known && !csl.success) {
        set_error(open_result_error(csl, "annotation_open_failed"));
    } else {
        set_error("annotation_open_failed");
    }

    (void)StorageService::enqueue_edf_close_annotation(EdfAnnotationKind::Eve);
    (void)StorageService::enqueue_edf_close_annotation(EdfAnnotationKind::Csl);
    files_open_ = false;
    annotation_open_synced_ = true;
    eve_open_handle_ = {};
    csl_open_handle_ = {};
}

bool EdfRecorderManager::sync_numeric_open_status(uint32_t now_ms) {
    if (!numeric_files_open_) return true;
    if (numeric_open_synced_) return true;

    EdfStorageOpenResult results[AC_EDF_NUMERIC_SERIES_COUNT];
    bool known[AC_EDF_NUMERIC_SERIES_COUNT] = {};
    bool all_ready = true;
    for (size_t i = 0; i < AC_EDF_NUMERIC_SERIES_COUNT; ++i) {
        const NumericSchemaState &state = cold_->numeric_schemas[i];
        if (!state.open) {
            known[i] = true;
            continue;
        }

        const EdfStorageOpenRead read = StorageService::edf_open_result(
            state.open_handle, results[i]);

        observe_startup_open(state.open_handle, read, results[i],
                             edf_file_tag(state.layout.schema.kind));

        known[i] = read == EdfStorageOpenRead::Known;
        if (read == EdfStorageOpenRead::Unavailable ||
            (known[i] && !results[i].complete)) {
            return false;
        }

        const bool ready = known[i] && results[i].success && results[i].open;
        all_ready = all_ready && ready;
    }

    if (!all_ready) {
        status_.file_open_failures++;
        const char *error = "numeric_open_failed";
        for (size_t i = 0; i < AC_EDF_NUMERIC_SERIES_COUNT; ++i) {
            if (cold_->numeric_schemas[i].open && known[i] &&
                !results[i].success) {
                error = open_result_error(results[i], error);
                break;
            }
        }
        set_error(error);

        enqueue_numeric_file_closes();
        numeric_files_open_ = false;
        numeric_open_synced_ = false;
        next_numeric_open_ms_ = now_ms + AC_EDF_SESSION_RETRY_MS;
        return false;
    }

    uint32_t records[AC_EDF_NUMERIC_SERIES_COUNT] = {};
    for (size_t i = 0; i < AC_EDF_NUMERIC_SERIES_COUNT; ++i) {
        if (cold_->numeric_schemas[i].open) {
            records[i] = results[i].record_count;
        }
        status_.numeric_records[i] = records[i];
    }
    assembler_.set_current_records(records);
    numeric_open_synced_ = true;
    return true;
}

void EdfRecorderManager::observe_startup_open(
    const EdfStorageOpenHandle &handle,
    EdfStorageOpenRead read,
    const EdfStorageOpenResult &result,
    const char *tag) {
    EdfStartupTiming &timing = cold_->startup_timing;
    if (!timing.active) return;

    if (read == EdfStorageOpenRead::Unavailable) {
        timing.unavailable_reads++;
        return;
    }
    if (read != EdfStorageOpenRead::Known) return;
    if (!result.complete) {
        timing.pending_reads++;
        return;
    }
    if (result.superseded) return;

    uint32_t &received = timing.received_requests[
        edf_storage_file_index(handle.file)];
    if (received == handle.request_id) return;

    received = handle.request_id;
    const uint32_t receive_ms = millis() - result.published_ms;
    if (receive_ms >= timing.receive_max_ms) {
        timing.receive_max_ms = receive_ms;
        timing.receive_max_file = tag;
    }
}

void EdfRecorderManager::log_startup_timing(const char *outcome) {
    EdfStartupTiming &timing = cold_->startup_timing;
    if (!timing.active) return;
    timing.active = false;

    Log::logf(CAT_EDF, LOG_DEBUG,
              "startup id=%lu result=%s total_ms=%lu buffer=%u drops=%lu "
              "unavailable=%lu pending=%lu\n",
              static_cast<unsigned long>(status_.session_id), outcome,
              static_cast<unsigned long>(millis() - timing.started_ms),
              static_cast<unsigned>(numeric_open_frame_buffer_.count()),
              static_cast<unsigned long>(status_.numeric_open_buffer_drops),
              static_cast<unsigned long>(timing.unavailable_reads),
              static_cast<unsigned long>(timing.pending_reads));
    Log::logf(CAT_EDF, LOG_DEBUG,
              "startup gates ms metadata=%ld annotation=%ld stream=%ld "
              "numeric=%ld frame=%ld receive_max=%lu file=%s\n",
              static_cast<long>(timing.metadata_ms),
              static_cast<long>(timing.annotation_ms),
              static_cast<long>(timing.stream_ms),
              static_cast<long>(timing.numeric_ms),
              static_cast<long>(timing.first_frame_ms),
              static_cast<unsigned long>(timing.receive_max_ms),
              timing.receive_max_file);
}

void EdfRecorderManager::freeze_session_clock(uint32_t now_ms) {
    if (session_clock_frozen_) return;

    session_clock_ = time_sync_ ? time_sync_->as11_clock_transform()
                                : As11ClockTransform{};
    session_clock_frozen_ = true;
    freeze_session_timezone();
    status_.clock_correction_applied =
        session_clock_.externally_referenced;
    status_.clock_correction_ms = session_clock_.device_minus_utc_ms;
    const uint32_t sample_age_ms =
        session_clock_.sampled_ms != 0
            ? now_ms - session_clock_.sampled_ms
            : 0;

    if (session_clock_.externally_referenced) {
        Log::logf(CAT_EDF, LOG_DEBUG,
                  "session clock corrected offset_ms=%lld "
                  "sample_age_ms=%lu\n",
                  static_cast<long long>(
                      session_clock_.device_minus_utc_ms),
                  static_cast<unsigned long>(sample_age_ms));
        return;
    }

    Log::logf(CAT_EDF, LOG_WARN,
              "session clock has no trusted UTC reference; preserving "
              "AS11 timestamps\n");
}

void EdfRecorderManager::freeze_session_timezone(int64_t session_epoch_ms) {
    if (session_timezone_frozen_) return;

    if (recorder_model(device_state_) == ResmedDeviceModel::AirMini) {
        int32_t offset_minutes = 0;
        if (session_epoch_ms <= 0 ||
            !edf_configured_timezone_offset_minutes(session_epoch_ms,
                                                    offset_minutes)) {
            return;
        }
        session_timezone_offset_minutes_ = offset_minutes;
        session_timezone_frozen_ = true;
        return;
    }

    if (!device_state_ || !device_state_->timezone_offset_valid()) return;

    session_timezone_offset_minutes_ =
        device_state_->timezone_offset_minutes();
    session_timezone_frozen_ = true;
}

void EdfRecorderManager::apply_pending_mask_event(uint32_t now_ms) {
    if (!session_clock_frozen_ || !str_.active() ||
        !pending_mask_event_start_time_[0]) {
        return;
    }

    char start_time[sizeof(pending_mask_event_start_time_)] = {};
    copy_cstr(start_time, sizeof(start_time), pending_mask_event_start_time_);
    pending_mask_event_start_time_[0] = 0;
    begin_mask_event(start_time, now_ms);
}

bool EdfRecorderManager::parse_session_utc_time(
    const char *text,
    int64_t &epoch_ms) const {
    if (!session_clock_frozen_) return false;
    return edf_parse_as11_utc_ms(text, session_clock_, epoch_ms);
}

bool EdfRecorderManager::parse_session_raw_time(
    const char *text,
    int64_t &epoch_ms) const {
    return edf_parse_utc_ms(text, epoch_ms);
}

bool EdfRecorderManager::as11_timezone_ready() const {
    return session_timezone_frozen_;
}

bool EdfRecorderManager::parse_session_local_time(
    const char *text,
    EdfLocalDateTime &out) const {
    if (!text || !text[0]) return false;

    int64_t epoch_ms = 0;
    if (!parse_session_utc_time(text, epoch_ms)) return false;
    if (!session_timezone_frozen_) return false;
    return edf_epoch_ms_to_local_datetime(
        epoch_ms, session_timezone_offset_minutes_, out);
}

void EdfRecorderManager::begin_str_session(const char *session_start_time,
                                           uint32_t now_ms) {
    if (!session_start_time || !session_start_time[0]) {
        set_error("missing_str_start_time");
        return;
    }
    copy_cstr(pending_str_start_time_,
              sizeof(pending_str_start_time_),
              session_start_time);
    str_start_pending_ = true;
    if (session_clock_frozen_) (void)ensure_str_session_started(now_ms);
}

bool EdfRecorderManager::ensure_str_session_started(uint32_t now_ms) {
    if (!str_start_pending_) return true;

    EdfLocalDateTime start;
    if (!parse_session_local_time(pending_str_start_time_, start)) {
        set_error("bad_str_start_time");
        return false;
    }

    if (!begin_str_session_at(start, now_ms)) return false;
    str_start_pending_ = false;
    pending_str_start_time_[0] = 0;
    return true;
}

bool EdfRecorderManager::begin_str_session_at(const EdfLocalDateTime &start,
                                              uint32_t now_ms) {
    if (!flush_pending_str_record("str_session_start")) return false;

    EdfStrSessionStatus str_status = EdfStrSessionStatus::Ok;
    if (!str_.begin_therapy(start, str_status)) {
        switch (str_status) {
            case EdfStrSessionStatus::MaskEventsFull:
                set_error("str_mask_events_full");
                break;
            case EdfStrSessionStatus::OffsetError:
                set_error("str_offset_failed");
                break;
            case EdfStrSessionStatus::BadSleepDay:
            default:
                set_error("bad_str_sleep_day");
                break;
        }
        return false;
    }

    if (recorder_model(device_state_) != ResmedDeviceModel::AirMini) {
        (void)request_str_settings();
    }
    (void)request_identification();
    return true;
}

bool EdfRecorderManager::advance_str_day(const EdfLocalDateTime &time) {
    if (!str_.active() || !str_.therapy_open()) return true;

    uint16_t target_day = 0;
    if (!edf_sleep_day_epoch_days(time, target_day)) return false;

    while (str_.day_epoch_days() < target_day) {
        SleepDayId next_day;
        int64_t noon_ms = 0;
        EdfLocalDateTime boundary;
        if (!SleepDayId::from_epoch_days(str_.day_epoch_days() + 1, next_day) ||
            !next_day.local_noon_epoch_ms(noon_ms) ||
            !edf_epoch_ms_to_local_datetime(noon_ms, 0, boundary)) {
            set_error("bad_str_rollover_day");
            return false;
        }

        EdfStrSessionAccumulator next = str_;
        ColdState::CompletedStrDay completed;
        EdfStrSessionStatus result;
        if (!next.roll_day(boundary, completed.record, result)) {
            set_error("str_rollover_failed");
            return false;
        }

        const bool retain = str_.therapy_open() &&
            recorder_model(device_state_) == ResmedDeviceModel::AirSense11;
        if (retain) {
            try {
                cold_->str_completed_days.push_back(completed);
            } catch (const std::bad_alloc &) {
                set_error("str_rollover_memory_failed");
                return false;
            }
        }

        // A busy publisher must not discard the MaskOff that triggered this
        // rollover. Retained days are submitted by poll, then filled by Summary.
        if (!retain && !write_str_day_record(completed.record)) {
            return false;
        }

        str_ = next;
        if (recorder_model(device_state_) != ResmedDeviceModel::AirMini) {
            (void)request_str_settings();
        }
        (void)request_identification();
    }
    return true;
}

bool EdfRecorderManager::request_str_settings() {
    if (recorder_model(device_state_) == ResmedDeviceModel::AirMini) {
        return false;
    }
    if (str_settings_rpc_.active()) return false;

    const std::string names = edf_str_setting_get_names();
    if (names.empty()) return false;

    RpcRequestCommand command;
    command.method = "Get";
    command.params_json = build_get_params(names);
    command.source = RpcSource::EdfRecorder;
    command.timeout_ms = AC_EDF_STR_SETTINGS_TIMEOUT_MS;
    command.generation = str_settings_rpc_.next_generation();

    const OperationSubmission submission = rpc_.request(command);
    if (!submission.accepted()) {
        status_.metadata_failures++;
        set_error("str_settings_queue_failed");
        return false;
    }

    str_settings_rpc_.mark(submission.ticket);
    return true;
}

bool EdfRecorderManager::request_identification() {
    const ResmedDeviceProtocol *protocol =
        resmed_device_protocol(recorder_model(device_state_));
    if (!protocol) return false;
    if (identification_rpc_.active()) return false;

    RpcRequestCommand command;
    command.method = "Get";
    command.params_json = protocol->identification_params_json();
    command.source = RpcSource::EdfRecorder;
    command.timeout_ms = AC_EDF_IDENTIFICATION_TIMEOUT_MS;
    command.generation = identification_rpc_.next_generation();

    const OperationSubmission submission = rpc_.request(command);
    if (!submission.accepted()) {
        status_.metadata_failures++;
        set_error("identification_queue_failed");
        return false;
    }

    identification_rpc_.mark(submission.ticket);
    return true;
}

void EdfRecorderManager::poll_rpc_completions() {
    poll_str_settings_completion();
    poll_identification_completion();
}

void EdfRecorderManager::poll_str_settings_completion() {
    if (!str_settings_rpc_.active()) return;

    RpcRequestCompletion completion;
    if (!rpc_.take_completion(str_settings_rpc_.ticket, completion)) return;

    str_settings_rpc_.clear();
    if (completion.cause == RpcCompletionCause::Response) {
        handle_str_settings_response(rpc_payload_view(completion.payload));
        return;
    }

    status_.metadata_failures++;
    if (completion.cause == RpcCompletionCause::Timeout) {
        set_error("str_settings_timeout");
    } else if (completion.cause == RpcCompletionCause::DispatchFailure) {
        set_error("str_settings_dispatch_failed");
    } else {
        set_error("str_settings_cancelled");
    }
}

void EdfRecorderManager::poll_identification_completion() {
    if (!identification_rpc_.active()) return;

    RpcRequestCompletion completion;
    if (!rpc_.take_completion(identification_rpc_.ticket, completion)) return;

    identification_rpc_.clear();
    if (completion.cause == RpcCompletionCause::Response) {
        handle_identification_response(rpc_payload_view(completion.payload));
        return;
    }

    status_.metadata_failures++;
    if (completion.cause == RpcCompletionCause::Timeout) {
        set_error("identification_timeout");
    } else if (completion.cause == RpcCompletionCause::DispatchFailure) {
        set_error("identification_dispatch_failed");
    } else {
        set_error("identification_cancelled");
    }
}

void EdfRecorderManager::cancel_pending_rpc(PendingRpc &pending) {
    if (!pending.active()) return;

    const OperationTicket ticket = pending.ticket;
    (void)rpc_.cancel(ticket);

    RpcRequestCompletion completion;
    (void)rpc_.take_completion(ticket, completion);
    pending.clear();
}

void EdfRecorderManager::cancel_session_rpc_requests() {
    cancel_pending_rpc(str_settings_rpc_);
    cancel_pending_rpc(identification_rpc_);
}

bool EdfRecorderManager::begin_str_summary_wait(
    const SessionStatus &session,
    uint32_t now_ms) {
    if (recorder_model(device_state_) != ResmedDeviceModel::AirSense11) {
        return false;
    }
    if (!report_spool_ || str_summary_.active() ||
        !str_record_pending_write_) {
        return false;
    }

    int64_t session_start_ms = 0;
    int64_t session_end_ms = 0;
    if (!parse_session_raw_time(session.start_device_time,
                                session_start_ms) ||
        !parse_session_raw_time(session.end_device_time,
                                session_end_ms) ||
        session_start_ms <= 0 || session_end_ms <= session_start_ms) {
        finish_str_summary_without_data("str_summary_session_invalid");
        return true;
    }

    const uint16_t first_day = cold_->str_completed_days.empty()
        ? str_.day_epoch_days()
        : cold_->str_completed_days.front().record.day_epoch_days();
    const int64_t local_day_start_ms =
        static_cast<int64_t>(first_day) * AC_EDF_DAY_MS;
    const int64_t timezone_offset_ms =
        static_cast<int64_t>(session_timezone_offset_minutes_) *
        AC_EDF_MINUTE_MS;
    const int64_t from_ms = local_day_start_ms - timezone_offset_ms -
        AC_EDF_DAY_MS;
    if (from_ms <= 0) return false;

    str_summary_.from_ms = from_ms;
    str_summary_.session_start_ms =
        static_cast<uint64_t>(session_start_ms);
    str_summary_.session_end_ms = static_cast<uint64_t>(session_end_ms);
    str_summary_.timezone_offset_minutes = session_timezone_offset_minutes_;
    str_summary_.notification_generation =
        str_summary_stop_session_id_ == session.session_id
            ? str_summary_stop_notification_generation_
            : str_summary_notification_generation_;
    str_summary_.fallback_at_ms =
        now_ms + AC_EDF_STR_SUMMARY_TRIGGER_WAIT_MS;
    str_summary_.deadline_ms = now_ms + AC_EDF_STR_SUMMARY_DEADLINE_MS;
    str_summary_.awaiting_notification = true;
    arm_str_summary_after_notification(now_ms);
    return true;
}

bool EdfRecorderManager::submit_str_summary_fetch(uint32_t now_ms) {
    if (recorder_model(device_state_) != ResmedDeviceModel::AirSense11 ||
        !report_spool_ || !str_summary_.waiting ||
        static_cast<int32_t>(now_ms - str_summary_.retry_at_ms) < 0) {
        return false;
    }

    ReportSpoolFetchCommand command;
    command.source = ReportSourceId::Summary;
    command.summary_reason = SummaryFetchReason::PostTherapy;
    command.from_ms = str_summary_.from_ms;
    command.generation = str_summary_.next_generation();

    const OperationSubmission submission =
        report_spool_->request_fetch(command);
    if (submission.accepted()) {
        str_summary_.ticket = submission.ticket;
        str_summary_.fetch_notification_generation =
            str_summary_notification_generation_;
        str_summary_.waiting = false;
        return true;
    }
    if (submission.admission == OperationAdmission::Busy) {
        str_summary_.retry_at_ms =
            now_ms + AC_EDF_STR_SUMMARY_BUSY_RETRY_MS;
        return false;
    }

    str_summary_.clear();
    finish_str_summary_without_data("str_summary_spool_rejected");
    return false;
}

bool EdfRecorderManager::apply_str_summary_record(
    void *context, const ReportSummaryRecord &record) {
    auto &self = *static_cast<EdfRecorderManager *>(context);
    int32_t day = 0;
    if (!report_summary_sleep_day_epoch_days(record, day)) return true;

    EdfStrSessionAccumulator *target = nullptr;
    bool *found = nullptr;
    bool *published = nullptr;
    if (day == self.str_.day_epoch_days()) {
        target = &self.str_;
        found = &self.str_summary_.record_found;
    } else {
        for (auto &completed : self.cold_->str_completed_days) {
            if (day != completed.record.day_epoch_days()) continue;

            target = &completed.record;
            found = &completed.summary_found;
            published = &completed.published;
            break;
        }
    }
    if (!target || *found) return true;

    if (!edf_str_summary_contains_session(
            record, target->day_epoch_days(), self.str_summary_.session_start_ms,
            self.str_summary_.session_end_ms,
            self.str_summary_.timezone_offset_minutes)) return true;

    EdfStrSettingsApplyResult applied;
    if (!edf_str_apply_summary_record(record, *target, applied)) return false;

    *found = true;
    if (published) *published = false;
    Log::logf(CAT_EDF, LOG_DEBUG,
              "STR summary sleep_day=%ld values=%lu missing=%lu unmapped=%lu\n",
              static_cast<long>(day), static_cast<unsigned long>(applied.values),
              static_cast<unsigned long>(applied.missing),
              static_cast<unsigned long>(applied.unmapped));
    return true;
}

void EdfRecorderManager::poll_str_summary_fetch(uint32_t now_ms) {
    if (recorder_model(device_state_) != ResmedDeviceModel::AirSense11 ||
        !str_summary_.active() || !report_spool_) {
        return;
    }

    if (str_summary_.ticket.valid()) {
        ReportSpoolFetchRound round;
        if (report_spool_->take_round(str_summary_.ticket, round)) {
            round.clear();
            (void)report_spool_->cancel(str_summary_.ticket);
            str_summary_.discard_completion = true;
            finish_str_summary_without_data("str_summary_round_unexpected");
            return;
        }

        ReportSpoolFetchCompletion completion;
        if (report_spool_->take_completion(str_summary_.ticket, completion)) {
            const bool discard = str_summary_.discard_completion;
            str_summary_.ticket = {};
            str_summary_.discard_completion = false;
            if (discard) {
                str_summary_.clear();
                return;
            }

            if (completion.outcome.disposition !=
                OperationDisposition::Succeeded) {
                const char *error = completion.error[0]
                    ? completion.error : "str_summary_spool_failed";
                str_summary_.clear();
                finish_str_summary_without_data(error);
                return;
            }

            char error[64] = {};
            const bool parsed = report_parse_summary_spool(
                completion.result, apply_str_summary_record, this,
                error, sizeof(error));
            completion.clear();
            if (!parsed) {
                str_summary_.clear();
                finish_str_summary_without_data(error);
                return;
            }

            bool complete = str_summary_.record_found;
            for (const auto &day : cold_->str_completed_days) {
                complete = complete && day.summary_found;
            }
            if (complete) {
                str_summary_.clear();
                (void)write_str_day_record();
                return;
            }

            str_summary_.notification_generation =
                str_summary_.fetch_notification_generation;
            str_summary_.awaiting_notification = true;
            arm_str_summary_after_notification(now_ms);
        }
    }

    if (static_cast<int32_t>(now_ms - str_summary_.deadline_ms) >= 0) {
        if (str_summary_.ticket.valid()) {
            (void)report_spool_->cancel(str_summary_.ticket);
            str_summary_.discard_completion = true;
            str_summary_.waiting = false;
        } else {
            str_summary_.clear();
        }
        finish_str_summary_without_data("str_summary_unavailable");
        return;
    }

    if (str_summary_.awaiting_notification &&
        str_summary_.fallback_at_ms != 0 &&
        static_cast<int32_t>(now_ms - str_summary_.fallback_at_ms) >= 0) {
        str_summary_.fallback_at_ms = 0;
        str_summary_.awaiting_notification = false;
        str_summary_.waiting = true;
        str_summary_.retry_at_ms = now_ms;
    }

    (void)submit_str_summary_fetch(now_ms);
}

void EdfRecorderManager::observe_str_summary_event(
    const As11EventFrame &frame,
    uint32_t now_ms) {
    if (recorder_model(device_state_) != ResmedDeviceModel::AirSense11) {
        return;
    }
    for (size_t i = 0; i < frame.event_count; ++i) {
        const As11EventRecord &record = frame.events[i];
        if (status_.active &&
            str_summary_stop_session_id_ != status_.session_id &&
            edf_event_record_is_therapy_stop(frame, record)) {
            str_summary_stop_session_id_ = status_.session_id;
            str_summary_stop_notification_generation_ =
                str_summary_notification_generation_;
        }

        if (frame.data_id != EDF_SUMMARY_NOTIFICATION_DATA_ID) continue;

        int32_t value = 0;
        if (!as11_event_record_value_change(record, value) ||
            (str_summary_notification_value_valid_ &&
             value == str_summary_notification_value_)) {
            continue;
        }

        str_summary_notification_value_ = value;
        str_summary_notification_value_valid_ = true;
        str_summary_notification_generation_++;
        if (str_summary_notification_generation_ == 0) {
            str_summary_notification_generation_++;
        }
    }

    arm_str_summary_after_notification(now_ms);
}

void EdfRecorderManager::arm_str_summary_after_notification(
    uint32_t now_ms) {
    if (!str_summary_.active() ||
        str_summary_notification_generation_ <=
            str_summary_.notification_generation) {
        return;
    }

    str_summary_.fallback_at_ms = 0;
    if (!str_summary_.awaiting_notification) return;

    str_summary_.awaiting_notification = false;
    str_summary_.waiting = true;
    str_summary_.retry_at_ms = now_ms;
}

void EdfRecorderManager::finish_str_summary_without_data(
    const char *error) {
    if (!str_record_pending_write_) return;

    status_.metadata_failures++;
    set_error(error ? error : "str_summary_unavailable");
    Log::logf(CAT_EDF, LOG_WARN,
              "STR summary unavailable sleep_day=%u error=%s\n",
              static_cast<unsigned>(str_.day_epoch_days()),
              status_.last_error);

    (void)write_str_day_record();
}

void EdfRecorderManager::cancel_str_summary_fetch() {
    if (!str_summary_.active()) return;

    str_summary_.awaiting_notification = false;
    str_summary_.waiting = false;
    if (str_summary_.ticket.valid()) {
        (void)report_spool_->cancel(str_summary_.ticket);
        str_summary_.discard_completion = true;
    } else {
        str_summary_.clear();
    }
}

bool EdfRecorderManager::flush_pending_str_record(const char *reason) {
    if (!str_record_pending_write_ && cold_->str_completed_days.empty()) return true;

    const bool summary_was_pending = str_summary_.active();
    cancel_str_summary_fetch();

    if (!write_str_day_record()) {
        return false;
    }

    if (summary_was_pending) {
        Log::logf(CAT_EDF, LOG_WARN,
                  "STR record flushed without summary reason=%s\n",
                  reason ? reason : "--");
    }
    return true;
}

void EdfRecorderManager::handle_str_settings_response(
    RpcPayloadView payload) {
    EdfStrSettingsApplyResult result;
    if (!edf_str_apply_settings_response(payload, str_, result)) {
        status_.metadata_failures++;
        set_error(result.error);
        return;
    }

    Log::logf(CAT_EDF, LOG_DEBUG,
              "STR settings values=%lu missing=%lu unmapped=%lu\n",
              static_cast<unsigned long>(result.values),
              static_cast<unsigned long>(result.missing),
              static_cast<unsigned long>(result.unmapped));

    if (str_.active() && !str_.therapy_open() && !str_record_pending_write_ &&
        !str_summary_.active()) {
        (void)write_str_day_record();
    }
}

void EdfRecorderManager::handle_identification_response(
    RpcPayloadView payload) {
    std::string json;
    if (!edf_build_identification_json(payload,
                                       json,
                                       recorder_model(device_state_))) {
        status_.metadata_failures++;
        set_error("identification_json_failed");
        return;
    }
    if (!StorageService::enqueue_edf_identification_files(json)) {
        status_.metadata_failures++;
        set_error("identification_queue_failed");
        return;
    }

    Log::logf(CAT_EDF,
              LOG_DEBUG,
              "identification bytes=%u\n",
              static_cast<unsigned>(json.size()));
}

bool EdfRecorderManager::finish_str_session(const SessionStatus &session,
                                            uint32_t now_ms,
                                            const char *recording_end_time) {
    (void)recording_end_time;
    if (str_start_pending_) {
        if (!ensure_str_session_started(now_ms)) return false;
    }
    if (!str_.active() || !str_.therapy_open()) return true;

    EdfLocalDateTime end;
    if (!parse_session_local_time(session.end_device_time, end) &&
        !parse_session_local_time(session.last_stream_start_time, end) &&
        !parse_session_local_time(session.start_device_time, end)) {
        set_error("bad_str_end_time");
        return false;
    }

    if ((end.hour != 12 || end.minute != 0 || end.second != 0) &&
        !advance_str_day(end)) return false;

    return finish_str_session_at(end, now_ms, &session);
}

bool EdfRecorderManager::finish_str_session_at(const EdfLocalDateTime &end,
                                               uint32_t now_ms,
                                               const SessionStatus *summary_session) {
    if (!str_.active() || !str_.therapy_open()) return true;

    bool record_ready = false;
    EdfStrSessionStatus str_status = EdfStrSessionStatus::Ok;
    if (!str_.finish_therapy(end, record_ready, str_status)) {
        switch (str_status) {
            case EdfStrSessionStatus::MaskEventsFull:
                set_error("str_mask_events_full");
                break;
            case EdfStrSessionStatus::OffsetError:
                set_error("str_offset_failed");
                break;
            case EdfStrSessionStatus::BadSleepDay:
            default:
                set_error("bad_str_end_sleep_day");
                break;
        }
        return false;
    }
    if (!record_ready) return true;

    str_record_pending_write_ = true;
    if (summary_session &&
        recorder_model(device_state_) == ResmedDeviceModel::AirSense11 &&
        begin_str_summary_wait(*summary_session, now_ms)) {
        return true;
    }

    return write_str_day_record();
}

bool EdfRecorderManager::publish_completed_str_days(bool release) {
    if (status_.active && !status_.recording_start_time[0] &&
        !cold_->str_completed_days.empty()) return false;

    for (auto &day : cold_->str_completed_days) {
        if (day.published) continue;
        if (!write_str_day_record(day.record)) return false;

        day.published = true;
    }
    if (release) {
        decltype(cold_->str_completed_days){}.swap(cold_->str_completed_days);
    }
    return true;
}

bool EdfRecorderManager::write_str_day_record() {
    if (!publish_completed_str_days(true)) {
        str_record_pending_write_ = true;
        return false;
    }

    const bool accepted = write_str_day_record(str_);
    str_record_pending_write_ = !accepted;
    return accepted;
}

bool EdfRecorderManager::write_str_day_record(
    const EdfStrSessionAccumulator &accumulator,
    bool replace_existing) {
    char date[9] = {};
    char time[9] = {};
    if (!edf_header_date(accumulator.day_start(), date, sizeof(date)) ||
        !edf_header_time(accumulator.day_start(), time, sizeof(time))) {
        set_error("bad_str_header_time");
        return false;
    }

    char recording_id[AC_EDF_STORAGE_RECORDING_ID_MAX] = {};
    if (!build_recording_id(accumulator.day_start(), recording_id,
                            sizeof(recording_id))) {
        set_error("str_identity_unavailable");
        return false;
    }

    EdfHeaderInfo info;
    info.patient_id = "AirCANnect";
    info.recording_id = recording_id;
    info.start_date = date;
    info.start_time = time;
    info.record_count = 0;

    if (!cold_->str_publisher.publish(accumulator, info, replace_existing)) {
        status_.str_enqueue_failures++;
        set_error("str_queue_failed");
        return false;
    }

    status_.str_records++;
    return true;
}

void EdfRecorderManager::attach_events() {
    if (recorder_model(device_state_) == ResmedDeviceModel::Unknown) {
        status_.event_attached = false;
        status_.event_handle = EVENT_CONSUMER_INVALID;
        return;
    }
    if (!events_) {
        status_.event_attached = false;
        status_.event_handle = EVENT_CONSUMER_INVALID;
        return;
    }
    if (status_.event_handle != EVENT_CONSUMER_INVALID &&
        events_->consumer_active(status_.event_handle)) {
        status_.event_attached =
            status_.event_handle != EVENT_CONSUMER_INVALID;
        return;
    }

    EventAcquireResult result = events_->acquire(
        edf_capture_event_ids(recorder_model(device_state_)));
    if (result.status == EventAcquireStatus::Acquired ||
        result.status == EventAcquireStatus::AlreadyActive) {
        status_.event_handle = result.handle;
        status_.event_attached = true;
        return;
    }

    status_.event_handle = EVENT_CONSUMER_INVALID;
    status_.event_attached = false;
    set_error("event_attach_failed");
}

void EdfRecorderManager::release_events() {
    if (!events_ || status_.event_handle == EVENT_CONSUMER_INVALID) {
        status_.event_attached = false;
        status_.event_handle = EVENT_CONSUMER_INVALID;
        return;
    }
    events_->release(status_.event_handle);
    status_.event_handle = EVENT_CONSUMER_INVALID;
    status_.event_attached = false;
}

uint32_t EdfRecorderManager::event_coverage_session_gaps() const {
    if (!events_) return 0;

    const uint32_t gap_count = events_->status().coverage_gap_count;
    if (gap_count >= session_event_coverage_gap_count_) {
        return gap_count - session_event_coverage_gap_count_;
    }
    return gap_count;
}

void EdfRecorderManager::snapshot_event_coverage() {
    if (!events_) {
        session_event_subscription_generation_ = 0;
        session_event_coverage_gap_count_ = 0;
        status_.event_coverage_uncertain = true;
        return;
    }

    const EventBrokerStatus event = events_->status();
    session_event_subscription_generation_ = event.subscription_generation;
    session_event_coverage_gap_count_ = event.coverage_gap_count;
    status_.event_coverage_uncertain =
        !status_.event_attached || !event.subscription_active;
}

void EdfRecorderManager::update_event_coverage() {
    if (!status_.active || !events_) return;

    const EventBrokerStatus event = events_->status();
    if (!status_.event_attached || !event.subscription_active ||
        event.coverage_gap_count != session_event_coverage_gap_count_ ||
        event.subscription_generation !=
            session_event_subscription_generation_) {
        status_.event_coverage_uncertain = true;
    }
}

void EdfRecorderManager::attach_stream(uint32_t now_ms) {
    const ResmedDeviceModel model = recorder_model(device_state_);
    if (model == ResmedDeviceModel::Unknown) return;
    if (status_.stream_handle != STREAM_CONSUMER_INVALID &&
        stream_->consumer_active(status_.stream_handle)) {
        status_.stream_attached = true;
        return;
    }

    status_.stream_handle = STREAM_CONSUMER_INVALID;
    status_.stream_attached = false;
    if (static_cast<int32_t>(now_ms - next_attach_ms_) < 0) return;

    next_attach_ms_ = now_ms + AC_EDF_ATTACH_RETRY_MS;

    const EdfSeriesId excluded_series =
        active_sa2_input_ == EdfSa2Input::LocalOximetry
            ? EdfSeriesId::Sa2
            : EdfSeriesId::Count;
    const std::string data_ids = edf_stream_ids_csv_excluding(
        excluded_series, false, model);
    StreamSubscription subscription;
    subscription.data_ids_csv = data_ids;
    subscription.sample_ms = 40;
    subscription.report_ms = 200;
    StreamAcquireResult result =
        stream_->acquire(subscription, RpcSource::EdfRecorder);
    if (result.status == StreamAcquireStatus::Acquired ||
        result.status == StreamAcquireStatus::AlreadyActive) {
        status_.stream_handle = result.handle;
        status_.stream_attached = true;
        last_queue_drops_ = 0;
        return;
    }

    status_.attach_failures++;
    set_error(stream_acquire_status_name(result.status));
}

void EdfRecorderManager::release_stream() {
    if (!stream_) return;
    if (status_.stream_handle != STREAM_CONSUMER_INVALID &&
        stream_->consumer_active(status_.stream_handle)) {
        update_stream_queue_drops();
        if (status_.active) cold_->last_detach.emplace(*stream_);
        stream_->release(status_.stream_handle);
    }
    status_.stream_handle = STREAM_CONSUMER_INVALID;
    status_.stream_attached = false;
    last_queue_drops_ = 0;
    // A partially consumed frame still belongs to the assembler until close.
    if (!assembler_.frame_in_progress()) {
        pending_stream_frame_.reset();
        finish_stream_block();
    }
    numeric_open_frame_buffer_.clear();
}

void EdfRecorderManager::update_stream_queue_drops() {
    if (status_.stream_handle == STREAM_CONSUMER_INVALID ||
        !stream_->consumer_active(status_.stream_handle)) {
        status_.stream_attached = false;
        return;
    }

    const uint32_t queue_drops =
        stream_->consumer_queue_drops(status_.stream_handle);
    if (queue_drops < last_queue_drops_) {
        last_queue_drops_ = queue_drops;
    } else if (queue_drops != last_queue_drops_) {
        const uint32_t delta = queue_drops - last_queue_drops_;
        last_queue_drops_ = queue_drops;
        status_.frame_drops += delta;
        if (!cold_->stream_loss_logged) {
            cold_->stream_loss_logged = true;
            const ColdState::StreamBlock &block = cold_->stream_block;
            Log::logf(CAT_EDF, LOG_WARN,
                      "recorder stream loss id=%lu drops=%lu wait=%s "
                      "ms=%lu slots=%d frame=%s\n",
                      static_cast<unsigned long>(status_.session_id),
                      static_cast<unsigned long>(delta),
                      block.reason ? block.reason : "not_drained",
                      static_cast<unsigned long>(
                          block.reason ? millis() - block.started_ms : 0),
                      block.storage_slots, block.frame_start);
        }
    }
}

void EdfRecorderManager::buffer_numeric_open_stream() {
    if (status_.stream_handle == STREAM_CONSUMER_INVALID ||
        !stream_->consumer_active(status_.stream_handle)) {
        status_.stream_attached = false;
        return;
    }

    update_stream_queue_drops();

    for (size_t i = 0; i < AC_EDF_NUMERIC_OPEN_FRAME_BUFFER_DEPTH; ++i) {
        StreamFrameRef frame;
        if (!stream_->next_frame(status_.stream_handle, frame)) {
            break;
        }
        if (!frame) continue;
        EdfStartupTiming &timing = cold_->startup_timing;
        if (timing.active && timing.first_frame_ms < 0) {
            timing.first_frame_ms = millis() - timing.started_ms;
        }
        if (!numeric_open_frame_buffer_.push(std::move(frame))) {
            if (status_.numeric_open_buffer_drops == 0) {
                const char *waiting = !numeric_stream_ready()
                    ? "stream_acceptance"
                    : (annotation_open_pending_ ? "annotation"
                       : (numeric_files_open_ ? "numeric_open" : "numeric_setup"));

                Log::logf(CAT_EDF, LOG_WARN,
                          "startup buffer full id=%lu waiting=%s "
                          "frame_start=%s buffered=%u\n",
                          static_cast<unsigned long>(status_.session_id),
                          waiting, frame->start_time,
                          static_cast<unsigned>(numeric_open_frame_buffer_.count()));
            }

            status_.numeric_open_buffer_drops++;
            status_.frame_drops++;
            break;
        }
    }
}

bool EdfRecorderManager::take_numeric_open_stream_frame(
    StreamFrameRef &frame) {
    if (frame) return true;
    if (numeric_open_frame_buffer_.pop(frame)) {
        return static_cast<bool>(frame);
    }
    if (!stream_ || status_.stream_handle == STREAM_CONSUMER_INVALID) {
        return false;
    }

    const bool received = stream_->next_frame(status_.stream_handle, frame) &&
                          static_cast<bool>(frame);
    EdfStartupTiming &timing = cold_->startup_timing;
    if (received && timing.active && timing.first_frame_ms < 0) {
        timing.first_frame_ms = millis() - timing.started_ms;
    }
    return received;
}

void EdfRecorderManager::drain_stream(uint32_t now_ms) {
    if (status_.stream_handle == STREAM_CONSUMER_INVALID ||
        !stream_->consumer_active(status_.stream_handle)) {
        status_.stream_attached = false;
        return;
    }

    update_stream_queue_drops();

    for (size_t i = 0; i < AC_EDF_STREAM_FRAME_BUDGET; ++i) {
        StreamFrameRef frame = pending_stream_frame_;
        if (frame) {
            pending_stream_frame_.reset();
        } else if (numeric_open_frame_buffer_.pop(frame)) {
        } else if (!stream_->next_frame(status_.stream_handle, frame)) {
            break;
        }
        if (!frame) continue;
        cold_->record_block = {};
        if (!roll_segment_if_needed(*frame, now_ms)) {
            pending_stream_frame_ = frame;
            note_stream_block(*frame, "segment_rollover");
            break;
        }
        const EdfFramePrepareStatus prepared =
            assembler_.prepare_frame(*frame, AC_EDF_GAP_RECORD_BUDGET);
        if (prepared == EdfFramePrepareStatus::Deferred) {
            pending_stream_frame_ = frame;
            note_stream_block(*frame, assembler_.status().blocked_reason);
            break;
        }
        if (prepared == EdfFramePrepareStatus::Rejected) {
            finish_stream_block();
            continue;
        }
        const bool consumed = assembler_.ingest_frame(*frame);
        cold_->session_had_numeric_frames |= assembler_.status().frames != 0;
        if (!consumed) {
            pending_stream_frame_ = frame;
            note_stream_block(*frame, assembler_.status().blocked_reason);
            break;
        }
        finish_stream_block();
    }
}

void EdfRecorderManager::note_stream_block(const StreamFrameData &frame,
                                           const char *reason) {
    if (cold_->record_block.reason) reason = cold_->record_block.reason;
    if (!reason) reason = "unknown";
    ColdState::StreamBlock &block = cold_->stream_block;
    if (block.reason && strcmp(block.reason, reason) == 0) return;

    finish_stream_block();
    block.reason = reason;
    block.started_ms = millis();
    block.storage_slots = cold_->record_block.used_slots;
    copy_cstr(block.frame_start, sizeof(block.frame_start), frame.start_time);
    cold_->stream_block_count++;
}

void EdfRecorderManager::finish_stream_block() {
    if (!cold_ || !cold_->stream_block.reason) return;

    ColdState::StreamBlock &block = cold_->stream_block;
    block.duration_ms = millis() - block.started_ms;
    cold_->stream_block_ms += block.duration_ms;
    if (!cold_->longest_stream_block.reason ||
        block.duration_ms >= cold_->longest_stream_block.duration_ms) {
        cold_->longest_stream_block = block;
    }
    block = {};
}

void EdfRecorderManager::drain_local_sa2() {
    if (active_sa2_input_ != EdfSa2Input::LocalOximetry ||
        !assembler_.status().active ||
        !local_sa2_clock_.valid) {
        return;
    }

    for (size_t i = 0; i < AC_EDF_LOCAL_SA2_QUEUE_DEPTH; ++i) {
        LocalSa2Sample queued;
        if (!local_sa2_queue_.pop(queued)) break;

        EdfSa2Sample sample;
        sample.pulse_bpm = static_cast<float>(queued.pulse_bpm);
        sample.spo2 = static_cast<float>(queued.spo2);
        sample.valid = queued.valid;
        if (!local_sa2_epoch_ms(queued.observed_ms, sample.epoch_ms)) {
            continue;
        }

        const EdfSa2IngestStatus ingested = assembler_.ingest_sa2_sample(
            sample, AC_EDF_GAP_RECORD_BUDGET);
        if (ingested == EdfSa2IngestStatus::Deferred) {
            (void)local_sa2_queue_.push_front(queued);
            break;
        }
    }
}

bool EdfRecorderManager::local_sa2_epoch_ms(uint32_t observed_ms,
                                            int64_t &epoch_ms) const {
    if (!local_sa2_clock_.valid) return false;

    const int32_t elapsed_ms = static_cast<int32_t>(
        observed_ms - local_sa2_clock_.observed_ms);
    if (elapsed_ms < 0 &&
        local_sa2_clock_.epoch_ms < INT64_MIN - elapsed_ms) {
        return false;
    }
    if (elapsed_ms > 0 &&
        local_sa2_clock_.epoch_ms > INT64_MAX - elapsed_ms) {
        return false;
    }
    epoch_ms = local_sa2_clock_.epoch_ms + elapsed_ms;
    return true;
}

bool EdfRecorderManager::frame_sleep_day(const StreamFrameData &frame,
                                         EdfLocalDateTime &local,
                                         uint16_t &sleep_day) const {
    if (!frame.start_time[0] || !parse_session_local_time(frame.start_time,
                                                          local)) {
        return false;
    }
    return edf_sleep_day_epoch_days(local, sleep_day);
}

bool EdfRecorderManager::sleep_day_boundary_epoch_ms(
    const StreamFrameData &frame,
    const EdfLocalDateTime &local,
    int64_t &boundary_ms) const {
    int64_t frame_ms = 0;
    uint16_t minute = 0;
    if (!parse_session_utc_time(frame.start_time, frame_ms) ||
        !edf_sleep_day_minute(local, minute)) {
        return false;
    }

    int64_t millisecond = frame_ms % 1000;
    if (millisecond < 0) millisecond += 1000;
    const int64_t elapsed_ms =
        static_cast<int64_t>(minute) * 60 * 1000 +
        static_cast<int64_t>(local.second) * 1000 +
        millisecond;
    boundary_ms = frame_ms - elapsed_ms;
    return true;
}

bool EdfRecorderManager::roll_segment_if_needed(
    const StreamFrameData &frame,
    uint32_t now_ms) {
    if (!assembler_.status().active) return true;

    EdfLocalDateTime frame_local;
    uint16_t frame_day = 0;
    if (!frame_sleep_day(frame, frame_local, frame_day)) {
        return true;
    }
    if (frame_day == numeric_segment_day_) return true;
    if (frame_day < numeric_segment_day_) return true;

    if (!numeric_files_open_ || !numeric_open_synced_) return false;

    EdfLocalDateTime boundary;
    if (!edf_sleep_day_start(frame_local, boundary)) {
        set_error("bad_segment_boundary");
        return false;
    }
    int64_t boundary_ms = 0;
    if (!sleep_day_boundary_epoch_ms(frame, frame_local, boundary_ms)) {
        set_error("bad_segment_boundary_epoch");
        return false;
    }

    int64_t raw_boundary_ms = boundary_ms;
    if (session_clock_.externally_referenced) {
        const int64_t correction = session_clock_.device_minus_utc_ms;
        if ((correction > 0 && boundary_ms > INT64_MAX - correction) ||
            (correction < 0 && boundary_ms < INT64_MIN - correction)) {
            set_error("bad_raw_segment_boundary");
            return false;
        }
        raw_boundary_ms += correction;
    }

    Log::logf(CAT_EDF, LOG_INFO,
              "segment rollover old_day=%u new_day=%u frame=%s\n",
              static_cast<unsigned>(numeric_segment_day_),
              static_cast<unsigned>(frame_day),
              frame.start_time);

    if (!advance_str_day(boundary)) return false;

    if (!assembler_.end_session(boundary_ms)) return false;

    if (!close_session_files()) return false;

    finalize_segment_metadata_at(raw_boundary_ms,
                                 raw_boundary_ms,
                                 now_ms);
    status_.segment_rollovers++;

    copy_cstr(status_.recording_start_time,
              sizeof(status_.recording_start_time),
              frame.start_time);
    status_.recording_end_time[0] = 0;
    annotation_open_pending_ = true;
    next_annotation_open_ms_ = now_ms;
    next_numeric_open_ms_ = now_ms;
    (void)ensure_annotation_files_open(now_ms);
    return false;
}

bool EdfRecorderManager::handle_completed_record(
    const EdfCompletedRecordView &record) {
    if (!numeric_files_open_ || !numeric_open_synced_) {
        cold_->record_block = {"file_open", -1};
        return false;
    }

    const size_t index = edf_series_index(record.series);
    const NumericSchemaState *state = edf_series_id_valid(record.series)
        ? &cold_->numeric_schemas[index]
        : nullptr;
    if (numeric_files_open_ && state && state->open) {
        const EdfStorageEnqueueResult result =
            StorageService::enqueue_edf_numeric_record(state->layout.schema,
                                                       record,
                                                       &cold_->record_block);
        if (result == EdfStorageEnqueueResult::Busy) return false;
        if (result == EdfStorageEnqueueResult::Rejected) {
            status_.record_enqueue_failures++;
            set_error("record_snapshot_failed");
            return true;
        }

        status_.numeric_records[index]++;
        return true;
    }

    status_.numeric_record_drops++;
    return true;
}

bool EdfRecorderManager::enqueue_event_annotation(
    EdfAnnotationKind kind,
    const As11EventRecord &record) {
    if (!files_open_ || annotation_start_epoch_ms_ <= 0) return false;

    EdfAnnotationRecord annotation;
    EdfEventAnnotationResult result;
    if (!edf_build_event_annotation(kind, record, session_clock_,
                                    annotation_start_epoch_ms_, annotation,
                                    result)) {
        if (result.status != EdfEventAnnotationStatus::TimeError) {
            return false;
        }
        status_.annotation_enqueue_failures++;
        set_error(result.error);
        return false;
    }
    if (!StorageService::enqueue_edf_annotation_record(kind, annotation)) {
        status_.annotation_enqueue_failures++;
        set_error("event_queue_failed");
        return false;
    }

    if (kind == EdfAnnotationKind::Eve) {
        status_.eve_records++;
    } else if (kind == EdfAnnotationKind::Csl) {
        status_.csl_records++;
    }
    return true;
}

void EdfRecorderManager::set_error(const char *error) {
    copy_cstr(status_.last_error, sizeof(status_.last_error), error);
}

}  // namespace aircannect
