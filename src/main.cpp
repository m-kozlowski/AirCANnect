#include <Arduino.h>

#include <freertos/task.h>

#include <new>
#include <string.h>
#include <sys/time.h>
#include <esp_random.h>
#include <esp_timer.h>

#include "as11_ble_recovery.h"
#include "as11_ble_rpc_link.h"
#include "as11_device_service.h"
#include "as11_service_manager.h"
#include "as11_settings.h"
#include "as11_settings_manager.h"
#include "alert_manager.h"
#include "alert_telemetry_adapter.h"
#include "audible_alert_sink.h"
#include "audible_output.h"
#include "ble_sensor_source.h"
#include "board.h"
#include "can_driver.h"
#include "can_rpc_link.h"
#include "psu_can_identity.h"
#include "config_backup.h"
#include "backup_http_controller.h"
#include "config_http_controller.h"
#include "config_service.h"
#include "console_command_router.h"
#include "console_commands.h"
#include "crash_diagnostics.h"
#include "crash_http_controller.h"
#include "debug_log.h"
#include "device_http_controller.h"
#include "display_manager.h"
#include "display_snapshot.h"
#include "display_telemetry_adapter.h"
#include "edf_recorder_manager.h"
#include "edf_time.h"
#include "event_broker.h"
#include "export_coordinator.h"
#include "export_endpoint_config.h"
#include "export_http_controller.h"
#include "export_task.h"
#include "firmware_installer.h"
#include "factory_reset.h"
#include "firmware_url_source.h"
#include "http_route_module.h"
#include "live_http_controller.h"
#include "live_chart_service.h"
#include "local_input_controller.h"
#include "management_console.h"
#include "memory_manager.h"
#include "irq_block_probe.h"
#include "ota_http_controller.h"
#include "ble_runtime.h"
#include "oximetry_hub.h"
#include "oximetry_csv_capture.h"
#include "oximetry_http_controller.h"
#include "plx_peripheral.h"
#include "provisioning.h"
#include "report_http_controller.h"
#include "report_preferences_service.h"
#include "report_spool_service.h"
#include "report_task.h"
#include "report_fallback_cleanup.h"
#include "resmed_firmware_http_controller.h"
#include "resmed_firmware_preparer.h"
#include "resmed_firmware_repository.h"
#include "resmed_ota_manager.h"
#include "rpc_transport.h"
#include "rpc_link_selector.h"
#include "rpc_quiesce_coordinator.h"
#include "session_manager.h"
#include "settings_http_controller.h"
#include "storage_http_controller.h"
#include "storage_upload_http_controller.h"
#include "storage_manager.h"
#include "storage_space_policy.h"
#include "storage_service.h"
#include "storage_usb.h"
#include "storage_usb_device.h"
#include "status_http_controller.h"
#include "string_util.h"
#include "stream_broker.h"
#include "therapy_telemetry_broker.h"
#if AC_STACK_PROFILE_ENABLED
#include "stack_profiler.h"
#include <lwip/opt.h>
#endif
#include "system_status_snapshot.h"
#include "tcp_bridge.h"
#include "telnet_console.h"
#include "time_sync_service.h"
#include "tls_memory.h"
#include "update_checker.h"
#include "udp_oximeter_source.h"
#include "version.h"
#include "web_ui.h"
#include "wifi_manager.h"
#include "wireguard_service.h"
#include "wifi_http_controller.h"

using namespace aircannect;

namespace {

class AlertLogSink final : public AlertSink {
public:
    void accept(const AlertEvent &event) override {
        if (event.kind == AlertKind::LowStorage) {
            if (event.state != AlertState::Cleared) {
                Log::logf(CAT_STORAGE, LOG_WARN,
                          "low space free_mib=%.1f\n", event.value);
            } else if (event.clear_reason == AlertClearReason::Recovered) {
                Log::logf(CAT_STORAGE, LOG_INFO,
                          "space recovered free_mib=%.1f\n", event.value);
            }
            return;
        }

        if (event.state != AlertState::Cleared) {
            Log::logf(CAT_GENERAL, LOG_WARN,
                      "[ALERT] %s kind=%s incident=%lu value=%.1f "
                      "threshold=%.1f\n",
                      event.state == AlertState::Raised ? "raised" : "reminder",
                      alert_kind_name(event.kind),
                      static_cast<unsigned long>(event.incident_id),
                      event.value, event.threshold);
            return;
        }

        Log::logf(CAT_GENERAL, LOG_INFO,
                  "[ALERT] cleared kind=%s incident=%lu reason=%s\n",
                  alert_kind_name(event.kind),
                  static_cast<unsigned long>(event.incident_id),
                  alert_clear_reason_name(event.clear_reason));
    }
};

}  // namespace

static CanDriver can_driver;
static CanRpcLink can_rpc_link(can_driver);
static PsuCanIdentity psu_can_identity(can_rpc_link);
static BleRuntime ble_runtime;
static As11BleRpcLink as11_ble_rpc_link(ble_runtime);
static RpcLinkSelector rpc_link_selector(can_rpc_link, as11_ble_rpc_link);
static EventBroker event_broker;
static StreamBroker stream_broker;
static RpcTransport rpc_transport(rpc_link_selector);
static As11ServiceManager as11_service_manager(can_driver);
static RpcQuiesceCoordinator rpc_quiesce_coordinator(
    rpc_transport, can_rpc_link, event_broker, stream_broker);
static As11DeviceService as11_device_service;
static As11BleRecovery as11_ble_recovery;
static As11SettingsManager as11_settings_manager;
static ManagementConsole serial_management_console;
static WifiManager wifi_manager;
static WireguardService wireguard_service;
static TcpBridge tcp_bridge(as11_service_manager, can_rpc_link);
static TelnetConsole telnet_console;
static ConfigService config_service;
static ConfigBackup config_backup;
static SettingsBackupService settings_backup_service;
static BackupHttpController backup_http_controller;
static CrashDiagnostics crash_diagnostics;
static CrashHttpController crash_http_controller(crash_diagnostics);
static WebUI web_ui;
static TimeSyncService time_sync_service;
static FirmwareInstaller firmware_installer;
static FirmwareUrlSource firmware_url_source(firmware_installer);
static UpdateChecker update_checker;
static ResmedOtaManager resmed_ota_manager;
static ResmedFirmwarePreparer resmed_firmware_preparer;
static SessionManager session_manager;
static DisplayManager display_manager;
static ActionSchedule action_schedule;
static LocalActionRouter local_actions;
static LocalInputController local_inputs(local_actions);
static LiveChartService live_chart_service;
static TherapyTelemetryBroker therapy_telemetry_broker;
static DisplayTelemetryAdapter display_telemetry_adapter;
static AlertManager alert_manager;
static AlertTelemetryAdapter alert_telemetry_adapter;
static AlertLogSink alert_log_sink;
static AudibleAlertSink audible_alert_sink;
static EdfRecorderManager edf_recorder_manager(rpc_transport);
static OximetryHub oximetry_hub;
static UdpOximeterSource oximetry_udp_source;
static BleSensorSource oximetry_sensor_source(ble_runtime);
static PlxPeripheral plx_peripheral(ble_runtime);
static ReportSpoolService report_spool_service(rpc_transport);
static ReportTask report_task;
static ReportPreferencesService report_preferences_service;
static ReportHttpController report_http_controller;
static StorageHttpController storage_http_controller;
static StorageUploadHttpController storage_upload_http_controller;
static ResmedFirmwareRepository resmed_firmware_repository;
static ResmedFirmwareHttpController resmed_firmware_http_controller;
static ExportHttpController export_http_controller;
static OtaHttpController ota_http_controller;
static SettingsHttpController settings_http_controller;
static ConfigHttpController config_http_controller;
static DeviceHttpController device_http_controller;
static OximetryHttpController oximetry_http_controller;
static WifiHttpController wifi_http_controller;
static StatusHttpController status_http_controller;
static LiveHttpController live_http_controller;
static HttpRouteModule *web_route_modules[] = {
    &report_http_controller,
    &storage_http_controller,
    &storage_upload_http_controller,
    &resmed_firmware_http_controller,
    &export_http_controller,
    &ota_http_controller,
    &settings_http_controller,
    &config_http_controller,
    &backup_http_controller,
    &device_http_controller,
    &oximetry_http_controller,
    &wifi_http_controller,
    &crash_http_controller,
    &status_http_controller,
    &live_http_controller,
};
static ExportTask export_task;
static ExportCoordinator export_coordinator;
static bool connect_cpap(void *context, uint32_t now_ms);
static bool disconnect_cpap(void *context, uint32_t now_ms);

static CanConsoleCommands can_console_commands(
    rpc_transport, can_rpc_link, can_driver, event_broker, stream_broker);
static As11DeviceConsoleCommands as11_device_console_commands(
    rpc_transport, rpc_transport, as11_device_service, as11_settings_manager,
    time_sync_service, as11_ble_rpc_link, rpc_link_selector,
    connect_cpap, disconnect_cpap);
static NetworkConsoleCommands network_console_commands(wifi_manager);
static CoreDiagnosticsConsoleCommands core_console_commands(
    crash_diagnostics, firmware_installer);
static SystemConsoleCommands system_console_commands(firmware_installer);
static StorageConsoleCommands storage_console_commands(
    config_service,
    StorageService::read_port(),
    StorageService::browser_port(),
    StorageService::path_port(),
    StorageService::delete_port());
static RuntimeConsoleCommands runtime_console_commands(session_manager,
                                                       live_chart_service,
                                                       therapy_telemetry_broker);
static EdfConsoleCommands edf_console_commands(edf_recorder_manager);
static OximetryConsoleCommands oximetry_console_commands(
    oximetry_hub, oximetry_udp_source, oximetry_sensor_source,
    plx_peripheral, config_service);
static ReportConsoleCommands report_console_commands(report_task);
static ExportConsoleCommands export_console_commands(export_coordinator);
static ConfigConsoleCommands config_console_commands(config_service,
                                                     wifi_manager);
static OtaConsoleCommands ota_console_commands(firmware_installer,
                                               firmware_url_source,
                                               update_checker,
                                               resmed_firmware_preparer,
                                               resmed_ota_manager,
                                               resmed_firmware_repository);
static WebDiagnosticsConsoleCommands web_console_commands(web_ui);
static ConsoleCommandGroup *console_command_groups[] = {
    &can_console_commands,
    &as11_device_console_commands,
    &network_console_commands,
    &core_console_commands,
    &system_console_commands,
    &storage_console_commands,
    &runtime_console_commands,
    &edf_console_commands,
    &oximetry_console_commands,
    &report_console_commands,
    &export_console_commands,
    &config_console_commands,
    &ota_console_commands,
    &web_console_commands,
};
static ConsoleCommandRouter console_router;
#if AC_STACK_PROFILE_ENABLED
static StackProfiler stack_profiler;
#endif
static uint32_t rpc_transport_generation_seen = 0;
static ActivitySnapshot storage_activity;
static NetworkSnapshot runtime_network;
static bool runtime_activity_published = false;
static bool ota_storage_upload_active_published = false;
static bool runtime_network_published = false;
static bool export_config_pending = true;
static bool local_poweroff_requested = false;
static bool local_poweroff_attempted = false;
static bool local_poweroff_backlight_was_on = false;

static bool is_rpc_event(RpcEventKind kind) {
    return kind == RpcEventKind::RpcResponse ||
           kind == RpcEventKind::RpcNotification ||
           kind == RpcEventKind::RpcUnmatched;
}

static void note_session_stream_frame(void *context,
                                      const StreamFrameData &frame,
                                      uint32_t now_ms) {
    static_cast<SessionManager *>(context)->note_stream_frame(frame, now_ms);
}

template <LocalActionId Action>
static const char *set_display_backlight(void *, ActionInvocation) {
    if (!display_manager.available()) return "display_unavailable";

    if constexpr (Action == LocalActionId::DisplayToggleBacklight) {
        display_manager.toggle_backlight();
    } else {
        display_manager.set_backlight(Action == LocalActionId::DisplayBacklightOn);
    }
    return nullptr;
}

static const char *display_previous_page(void *, ActionInvocation call) {
    return display_manager.previous_page(call.source == ActionSource::Button)
        ? nullptr : "display_unavailable";
}

static const char *display_next_page(void *, ActionInvocation call) {
    return display_manager.next_page(call.source == ActionSource::Button)
        ? nullptr : "display_unavailable";
}

template <LocalActionId Action>
static const char *set_therapy(void *, ActionInvocation call) {
    const bool running = Action == LocalActionId::TherapyToggle
        ? as11_device_service.state().therapy_state() != As11TherapyState::Running
        : Action == LocalActionId::TherapyStart;

    const auto result = as11_device_service.set_therapy_running(
        rpc_transport, running, RpcSource::Internal, call.now_ms);

    if (result == OperationAdmission::Accepted) return nullptr;
    return result == OperationAdmission::Busy ? "busy" : "therapy_rejected";
}

template <LocalActionId Action>
static const char *set_warmup(void *, ActionInvocation) {
    const auto &device = as11_device_service.state();
    const auto state = device.warmup_state();
    if (state == As11WarmupState::Unknown) return "warmup_state_unknown";

    const bool active = state == As11WarmupState::Active;
    const bool enable = Action == LocalActionId::WarmupToggle
        ? !active : Action == LocalActionId::WarmupStart;
    if (enable == active) return nullptr;

    const auto submission = as11_settings_manager.request_warmup(
        rpc_transport, device, enable, RpcSource::Internal);
    if (submission.accepted()) return nullptr;
    return submission.admission == OperationAdmission::Busy ? "busy" : "warmup_rejected";
}

static void poll_scheduled_actions(uint32_t now_ms) {
    static uint32_t last_check = 0;
    if (now_ms - last_check < 1000) return;
    last_check = now_ms;

    const time_t now = time_sync_service.esp_clock_valid() ? time(nullptr) : 0;
    const uint8_t due = action_schedule.take_due(now, esp_timer_get_time() / 1000);
    if (!due) return;

    const auto &rules = config_service.data().schedule;
    for (size_t i = 0; i < rules.size(); ++i) {
        if (!(due & (1u << i))) continue;
        const auto action = rules[i].action;
        const char *error = local_actions.dispatch(action, {ActionSource::Schedule, now_ms});
        if (!action_schedule.should_log_result(i, error)) continue;

        const auto level = error ? LOG_WARN : rules[i].interval_s ? LOG_DEBUG : LOG_INFO;
        Log::logf(CAT_GENERAL, level,
                  "[SCHEDULE] slot=%u action=%s result=%s\n",
                  unsigned(i + 1), local_action_find(action)->name,
                  error ? error : "accepted");
    }
}

static const char *power_off_aircannect(void *, ActionInvocation) {
    if (!board_power_off_supported() || local_poweroff_requested ||
        StorageUsb::suspended() ||
        firmware_installer.active() || resmed_ota_manager.active()) {
        return "power_off_unavailable";
    }

    local_poweroff_backlight_was_on = display_manager.backlight_on();
    display_manager.set_backlight(false);
    local_poweroff_requested = true;
    local_poweroff_attempted = false;
    return nullptr;
}

static const char *restart_aircannect(void *, ActionInvocation) {
    if (StorageUsb::suspended() || firmware_installer.active() ||
        resmed_ota_manager.active()) {
        return "usb_or_update_active";
    }

    firmware_installer.schedule_reboot(500);
    return nullptr;
}

static const char *factory_reset_blocked() {
    if (session_manager.status().state == SessionState::Active ||
        as11_device_service.state().therapy_state() == As11TherapyState::Running ||
        edf_recorder_manager.status().active) return "therapy_active";

    if (local_poweroff_requested) return "poweroff_pending";
    if (resmed_ota_manager.active()) return "resmed_ota_active";
    if (as11_service_manager.exclusive_requested()) return "resmed_service_active";
    return nullptr;
}

static const char *trigger_export_sync(void *, ActionInvocation) {
    return export_coordinator.request_sync() ? nullptr : "sync_unavailable";
}

static bool disconnect_cpap(void *, uint32_t) {
    if (rpc_link_selector.selected() != As11Transport::Ble ||
        local_poweroff_requested ||
        firmware_installer.active() || resmed_ota_manager.active()) {
        return false;
    }
    if (rpc_quiesce_coordinator.connection_held()) return true;
    if (!rpc_link_selector.status().ready ||
        rpc_quiesce_coordinator.requested()) {
        return false;
    }

    rpc_quiesce_coordinator.request_connection_hold();
    return true;
}

static const char *ble_pairing_blocker() {
    if (local_poweroff_requested) return "poweroff_pending";
    if (firmware_installer.active()) return "esp_ota_active";
    if (resmed_ota_manager.active()) return "resmed_ota_active";
    if (as11_service_manager.exclusive_requested()) return "resmed_service_active";
    return nullptr;
}

static const char *prepare_ble_pairing(void *) {
    if (const char *error = ble_pairing_blocker()) return error;

    rpc_quiesce_coordinator.release_connection_hold();
    return nullptr;
}

static bool connect_cpap(void *, uint32_t) {
    if (rpc_link_selector.selected() != As11Transport::Ble || ble_pairing_blocker() ||
        (rpc_quiesce_coordinator.requested() &&
         !rpc_quiesce_coordinator.connection_held())) {
        return false;
    }
    if (!as11_ble_rpc_link.request_reconnect()) return false;

    rpc_quiesce_coordinator.release_connection_hold();
    return true;
}

static void note_as11_device_event(void *context,
                                   const As11EventFrame &frame,
                                   uint32_t now_ms) {
    static_cast<As11DeviceService *>(context)->apply_activity_event_frame(
        frame, now_ms);
}

static void note_as11_ble_recovery_event(void *context,
                                         const As11EventFrame &frame,
                                         uint32_t now_ms) {
    (void)now_ms;
    static_cast<As11BleRecovery *>(context)->observe_event(frame);
}

static void note_as11_settings_history(void *context, uint32_t now_ms) {
    (void)now_ms;
    static_cast<As11SettingsManager *>(context)->note_history_change();
}

static void route_oximetry_sample(void *context,
                                  const OximetrySample &sample) {
    EdfRecorderManager *recorder =
        static_cast<EdfRecorderManager *>(context);
    if (!recorder) return;

    recorder->accept_oximetry_sample(sample);
}

static void route_event_notification(void *context,
                                     RpcPayloadView payload,
                                     uint32_t now_ms) {
    EventBroker *events = static_cast<EventBroker *>(context);
    if (!events) return;

    As11EventFrame frame;
    (void)events->publish_notification(payload, now_ms, frame);
}

static void route_stream_notification(void *context,
                                      RpcPayloadView payload,
                                      uint32_t now_ms) {
    StreamBroker *stream = static_cast<StreamBroker *>(context);
    if (!stream) return;

    (void)stream->publish_stream_data(payload, now_ms);
}

static void route_spool_notification(void *context,
                                     const RpcPayloadRef &payload,
                                     uint32_t now_ms) {
    (void)now_ms;
    ReportSpoolService *spool = static_cast<ReportSpoolService *>(context);
    if (!spool) return;

    (void)spool->enqueue_notification(payload);
}

static void route_history_notification(void *context,
                                       const RpcPayloadRef &payload,
                                       uint32_t now_ms) {
    (void)now_ms;
    static_cast<EdfRecorderManager *>(context)->enqueue_history_notification(
        payload);
}

static SummaryClockObservation observe_summary_clock() {
    SummaryClockObservation out;
    timeval now{};
    gettimeofday(&now, nullptr);
    out.utc_ms = static_cast<int64_t>(now.tv_sec) * 1000 + now.tv_usec / 1000;
    out.uptime_ms = millis();
    out.utc_valid = time_sync_service.esp_clock_valid();
    out.ntp_synced = time_sync_service.ntp_synced();
    out.clock_source = time_sync_service.esp_clock_source_name();
    out.timezone = config_service.data().timezone.c_str();
    out.timezone_offset_valid = out.utc_valid &&
        edf_configured_timezone_offset_minutes(out.utc_ms, out.timezone_offset_min);

    const auto &device = as11_device_service.state();
    if (device.clock_valid()) {
        out.device_time = device.device_datetime();
        out.device_sample_age_ms = out.uptime_ms - device.clock_sample_ms();
    }
    out.device_offset_valid = device.clock_offset_valid();
    out.device_minus_utc_ms = device.clock_offset_ms();
    out.device_timezone_valid = device.timezone_offset_valid();
    out.device_timezone_min = device.timezone_offset_minutes();
    return out;
}

static void observe_summary_transfer(void *, const ReportSpoolFetchCommand &command,
                                     const ReportSpoolResult *result) {
    static SummaryObservation observation;
    static const uint32_t boot_id = esp_random();
    if (!result) {
        observation = {};
        observation.device_serial = as11_device_service.state().serial_number();
        observation.firmware = aircannect_version();
        observation.device_firmware = as11_device_service.state().software_identifier();
        observation.boot_id = boot_id;
        observation.reason = command.summary_reason;
        observation.from_ms = command.from_ms;
        observation.started = observe_summary_clock();

        if (command.summary_reason == SummaryFetchReason::PostTherapy) {
            const auto &session = session_manager.status();
            observation.session_id = session.session_id;
            observation.session_start = session.start_device_time;
            observation.session_end = session.end_device_time;
        }
        return;
    }

    observation.finished = observe_summary_clock();
    if (observation.device_serial != as11_device_service.state().serial_number())
        observation.device_serial.clear();

    observation.empty_payload = result->payload.size() == 0;
    observation.payload = LargeByteBuffer::copy_and_freeze(
        result->payload.data(), result->payload.size());

    if (const char *reason = report_task.publish_summary_observation(std::move(observation)))
        Log::logf(CAT_REPORT, LOG_WARN, "Summary archive observation not queued: %s", reason);
    observation = {};
}

static OperationAdmission route_report_source_change(
    void *context,
    const ReportSourceChange &change) {
    ReportTask *task = static_cast<ReportTask *>(context);
    if (!task) return OperationAdmission::Busy;
    const OperationAdmission admission = task->publish_source_change(change);
    if (admission == OperationAdmission::Accepted && (change.removals.owners & RemovedStorageFiles::Firmware))
        resmed_firmware_repository.notify_removal();
    return admission == OperationAdmission::Rejected
        ? OperationAdmission::Busy : admission;
}

static OperationAdmission route_storage_source_change(
    void *context, const ReportSourceChange &change, const OximetryPublicationDays &days) {
    const auto admission = route_report_source_change(context, change);
    if (admission == OperationAdmission::Accepted && days.pending())
        export_coordinator.oximetry_published(change.oximetry, days);

    return admission;
}

static bool history_transfer_active(void *context) {
    const auto *recorder = static_cast<const EdfRecorderManager *>(context);
    return recorder && recorder->history_active();
}

static void route_tcp_raw_request(void *context,
                                  JsonVariantConst request,
                                  RpcSource source,
                                  uint32_t now_ms) {
    StreamBroker *stream = static_cast<StreamBroker *>(context);
    if (!stream || source != RpcSource::Tcp) return;

    stream->observe_external_request(request, now_ms);
}

static void route_as11_service_frame(void *context,
                                     const RawCanFrame &frame,
                                     uint32_t now_ms) {
    As11ServiceManager *service =
        static_cast<As11ServiceManager *>(context);
    if (!service) return;

    service->accept_can_frame(frame, now_ms);
}

static void sync_rpc_transport_generation(uint32_t now_ms) {
    const uint32_t generation = rpc_transport.transport_generation();
    if (generation == rpc_transport_generation_seen) return;

    event_broker.transport_reset(rpc_transport, now_ms);
    stream_broker.transport_reset(rpc_transport, now_ms);
    as11_device_service.refresh_warmup_state(now_ms);
    rpc_transport_generation_seen = generation;
}

#if AC_STACK_PROFILE_ENABLED
static void log_memory_profile_checkpoint(const char *phase) {
    static size_t previous_internal_free = 0;
    static size_t previous_psram_free = 0;
    static bool previous_valid = false;

    const MemoryRegionStatus internal =
        Memory::region_status(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    const MemoryRegionStatus psram =
        Memory::region_status(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);

    const int internal_delta = previous_valid
        ? static_cast<int>(internal.free_bytes) -
              static_cast<int>(previous_internal_free)
        : 0;
    const int psram_delta = previous_valid
        ? static_cast<int>(psram.free_bytes) -
              static_cast<int>(previous_psram_free)
        : 0;

    Log::logf(CAT_GENERAL,
              LOG_INFO,
              "[HEAP] init phase=%s internal_free=%u delta=%d "
              "internal_allocated=%u internal_blocks=%u psram_free=%u "
              "delta=%d psram_allocated=%u\n",
              phase ? phase : "?",
              static_cast<unsigned>(internal.free_bytes),
              internal_delta,
              static_cast<unsigned>(internal.allocated_bytes),
              static_cast<unsigned>(internal.allocated_blocks),
              static_cast<unsigned>(psram.free_bytes),
              psram_delta,
              static_cast<unsigned>(psram.allocated_bytes));

    previous_internal_free = internal.free_bytes;
    previous_psram_free = psram.free_bytes;
    previous_valid = true;
}

static StackProfileSamples collect_stack_profile() {
    const TaskHandle_t async_tcp_task = xTaskGetHandle("async_tcp");
    const TaskHandle_t tcpip_task = xTaskGetHandle(TCPIP_THREAD_NAME);
    const TaskHandle_t nimble_host_task = xTaskGetHandle("nimble_host");
    const TaskHandle_t as11_ble_task = xTaskGetHandle("as11_ble");
    const TaskHandle_t report_task_handle = xTaskGetHandle("ac_report");
    const TaskHandle_t display_task = xTaskGetHandle("ac_display");

    const uint32_t oxi_stack =
        oximetry_sensor_source.task_stack_high_water_bytes();

    return {{
        {StackProfileTask::Loop, true, uxTaskGetStackHighWaterMark(nullptr)},
        {StackProfileTask::AsyncTcp,
         async_tcp_task != nullptr,
         async_tcp_task ? uxTaskGetStackHighWaterMark(async_tcp_task) : 0},
        {StackProfileTask::Tcpip,
         tcpip_task != nullptr,
         tcpip_task ? uxTaskGetStackHighWaterMark(tcpip_task) : 0},
        {StackProfileTask::NimbleHost,
         nimble_host_task != nullptr,
         nimble_host_task
             ? uxTaskGetStackHighWaterMark(nimble_host_task)
             : 0},
        {StackProfileTask::As11Ble,
         as11_ble_task != nullptr,
         as11_ble_task ? uxTaskGetStackHighWaterMark(as11_ble_task) : 0},
        {StackProfileTask::ReportTask,
         report_task_handle != nullptr,
         report_task_handle
             ? uxTaskGetStackHighWaterMark(report_task_handle)
             : 0},
        {StackProfileTask::DisplayTask,
         display_task != nullptr,
         display_task ? uxTaskGetStackHighWaterMark(display_task) : 0},
        {StackProfileTask::ExportTask,
         true,
         export_task.stack_high_water_bytes()},
        {StackProfileTask::StorageTask,
         true,
         StorageService::stack_high_water_bytes()},
        {StackProfileTask::OximetrySensor,
         oximetry_sensor_source.status().task_started, oxi_stack},
    }};
}

static void poll_stack_profiler(uint32_t now_ms) {
    stack_profiler.poll(now_ms, collect_stack_profile);
}

#else
static void log_memory_profile_checkpoint(const char *) {}

static void poll_stack_profiler(uint32_t now_ms) {
    (void)now_ms;
}
#endif

static void publish_runtime_activity(bool foreground_report_demand,
                                     bool realtime_stream_active,
                                     bool export_work_claimed,
                                     bool ota_install_active,
                                     bool manual_update_check_active,
                                     bool ota_storage_upload_active,
                                     bool therapy_active,
                                     bool as11_rpc_available) {
    StorageUsb::set_entry_allowed(!therapy_active && !ota_install_active &&
                                  !local_poweroff_requested &&
                                  !ota_storage_upload_active && Storage::mounted());
    const bool supports_as11_spools =
        as11_device_service.state().model() == ResmedDeviceModel::AirSense11;
    const bool edf_finalization_pending = edf_recorder_manager.finalization_pending();
    const bool storage_low_space = alert_manager.active(AlertKind::LowStorage);
    const bool changed =
        !runtime_activity_published ||
        storage_activity.foreground_report_demand != foreground_report_demand ||
        storage_activity.realtime_stream_active != realtime_stream_active ||
        storage_activity.export_work_claimed != export_work_claimed ||
        storage_activity.ota_install_active != ota_install_active ||
        storage_activity.manual_update_check_active != manual_update_check_active ||
        ota_storage_upload_active_published != ota_storage_upload_active ||
        storage_activity.therapy_active != therapy_active ||
        storage_activity.edf_finalization_pending != edf_finalization_pending ||
        storage_activity.storage_low_space != storage_low_space ||
        storage_activity.as11_rpc_available != as11_rpc_available ||
        storage_activity.supports_as11_spools != supports_as11_spools;
    if (!changed) return;

    storage_activity.foreground_report_demand = foreground_report_demand;
    storage_activity.realtime_stream_active = realtime_stream_active;
    storage_activity.export_work_claimed = export_work_claimed;
    storage_activity.ota_install_active = ota_install_active;
    storage_activity.manual_update_check_active = manual_update_check_active;
    storage_activity.therapy_active = therapy_active;
    storage_activity.edf_finalization_pending = edf_finalization_pending;
    storage_activity.storage_low_space = storage_low_space;
    storage_activity.as11_rpc_available = as11_rpc_available;
    storage_activity.supports_as11_spools = supports_as11_spools;
    ota_storage_upload_active_published = ota_storage_upload_active;
    storage_activity.generation++;
    if (storage_activity.generation == 0) storage_activity.generation++;
    runtime_activity_published = true;

    StorageService::publish_activity(storage_activity,
                                     ota_storage_upload_active);
    report_task.publish_activity(storage_activity);
    runtime_activity_published = export_task.publish_activity(storage_activity);
    resmed_firmware_preparer.publish_activity(storage_activity);
    resmed_firmware_repository.publish_activity(storage_activity);
}

static void publish_runtime_network() {
    NetworkSnapshot next;
    const WifiModeState mode = wifi_manager.mode_state();

    next.associated = mode == WifiModeState::StaConnected ||
                      mode == WifiModeState::StaAssociated ||
                      mode == WifiModeState::StaRoamScanning;
    next.ipv4_ready = wifi_manager.sta_ipv4_online();
    next.management_reachable = wifi_manager.management_reachable();
    next.active_profile = wifi_manager.active_profile_index();
    if (next.associated) (void)wifi_manager.copy_bssid(next.bssid);

    const bool changed =
        !runtime_network_published ||
        runtime_network.associated != next.associated ||
        runtime_network.ipv4_ready != next.ipv4_ready ||
        runtime_network.management_reachable != next.management_reachable ||
        runtime_network.active_profile != next.active_profile ||
        memcmp(runtime_network.bssid, next.bssid,
               sizeof(runtime_network.bssid)) != 0;
    if (!changed) return;

    next.generation = runtime_network.generation + 1;
    if (next.generation == 0) next.generation = 1;
    runtime_network = next;
    runtime_network_published = true;
    export_task.publish_network(runtime_network);
}

static void poll_storage_upload_publication() {
    static char pending_path[AC_STORAGE_PATH_MAX] = {};
    if (StorageUsb::suspended()) {
        pending_path[0] = '\0';
        return;
    }
    if (!pending_path[0]) {
        (void)StorageService::take_uploaded_path(pending_path,
                                                 sizeof(pending_path));
    }
    if (pending_path[0] &&
        resmed_firmware_repository.consume_file_published(pending_path)) {
        pending_path[0] = '\0';
    }
}

static void publish_export_config() {
    if (!export_config_pending) return;

    if (export_task.publish_config(
            make_export_endpoint_config(config_service.data()))) {
        export_config_pending = false;
    }
}

static void sync_network_services() {
    const bool should_run_tcp =
        config_service.data().tcp_bridge_enabled &&
        wifi_manager.network_available();
    const bool should_run_telnet =
        config_service.data().telnet_console_enabled &&
        wifi_manager.network_available();

    if (should_run_tcp) {
        if (!tcp_bridge.started()) {
            tcp_bridge.begin(config_service.data().tcp_bridge_port);
        } else if (tcp_bridge.port() !=
                   config_service.data().tcp_bridge_port) {
            tcp_bridge.restart(config_service.data().tcp_bridge_port);
        }
    } else if (tcp_bridge.started()) {
        tcp_bridge.stop();
    }

    if (should_run_telnet) {
        if (!telnet_console.started()) {
            telnet_console.begin(config_service.data().telnet_console_port);
        } else if (telnet_console.port() !=
                   config_service.data().telnet_console_port) {
            telnet_console.restart(config_service.data().telnet_console_port,
                                   console_router);
        }
    } else if (telnet_console.started()) {
        telnet_console.stop(console_router);
    }
}

static void configure_oximetry(const AppConfigData &config) {
    const bool local_sa2 = config.as11_transport == As11Transport::Ble ||
        as11_device_service.state().model() == ResmedDeviceModel::AirMini;

    edf_recorder_manager.set_sa2_input(
        local_sa2 ? EdfSa2Input::LocalOximetry
                  : EdfSa2Input::As11Stream);
    oximetry_hub.set_enabled(config.oximetry_enabled);
    oximetry_udp_source.configure(config.oximetry_enabled,
                                  config.oximetry_udp_port);
    oximetry_sensor_source.configure(config.oximetry_enabled,
                                     config.hostname.c_str());
    plx_peripheral.configure(config.oximetry_enabled, !local_sa2,
                             config.oximetry_advertise_mode,
                             config.hostname.c_str());
}

static void configure_alerts(const AppConfigData &config, uint32_t now_ms) {
    AlertThresholdRule storage;
    storage.kind = AlertKind::LowStorage;
    storage.metric = AlertMetric::StorageFreeMiB;
    storage.scope = AlertScope::System;
    storage.direction = AlertDirection::Below;
    // TODO should be configurable or calculated
    storage.raise_threshold = StorageSpacePolicy::WarnBelow / StorageSpacePolicy::MiB;
    storage.clear_threshold = StorageSpacePolicy::ClearWarningAt / StorageSpacePolicy::MiB;
    storage.reminder_interval_ms = 24UL * 60 * 60 * 1000;
    storage.enabled = true;
    if (!alert_manager.configure_threshold(storage, now_ms)) {
        Log::logf(CAT_GENERAL, LOG_ERROR,
                  "[ALERT] failed to configure low storage rule\n");
    }

    AlertThresholdRule leak;
    leak.kind = AlertKind::HighLeak;
    leak.metric = AlertMetric::Leak;
    leak.scope = AlertScope::TherapySession;
    leak.severity = AlertSeverity::Warning;
    leak.direction = AlertDirection::Above;
    leak.raise_threshold = config.alert_leak_threshold_l_min;
    leak.clear_threshold =
        config.alert_leak_threshold_l_min > 3
            ? config.alert_leak_threshold_l_min - 3
            : 0;
    leak.raise_delay_ms =
        static_cast<uint32_t>(config.alert_leak_delay_s) * 1000UL;
    leak.clear_delay_ms = 5000;
    leak.enabled = config.alert_leak_enabled;
    if (!alert_manager.configure_threshold(leak, now_ms)) {
        Log::logf(CAT_GENERAL, LOG_ERROR,
                  "[ALERT] failed to configure high leak rule\n");
    }

    if (!alert_telemetry_adapter.set_leak_enabled(
            config.alert_leak_enabled)) {
        Log::logf(CAT_GENERAL, LOG_ERROR,
                  "[ALERT] failed to subscribe to leak telemetry\n");
    }

    AudibleOutput *output = board_audible_output();
    audible_alert_sink.set_volume(
        static_cast<uint8_t>(config.alert_audible_volume_percent));
    if (output && config.alert_audible_enabled &&
        config.alert_leak_enabled) {
        (void)audible_alert_sink.begin(*output, now_ms);
    }
    audible_alert_sink.set_enabled(config.alert_audible_enabled);
}

static void poll_oximetry(bool network_available, uint32_t now_ms) {
    const OximetryHubSnapshot before = oximetry_hub.snapshot(now_ms);
    OximetryHubAction actions = oximetry_udp_source.poll(
        network_available, now_ms, oximetry_hub);

    BleSensorEvent event;
    while (oximetry_sensor_source.take_event(event)) {
        if (event.kind == BleSensorEventKind::Sample) {
            OximetryHubAction sample_actions = OximetryHubAction::None;
            (void)oximetry_hub.ingest(event.sample, now_ms, sample_actions);
            actions = actions | sample_actions;
        } else if (event.kind == BleSensorEventKind::Disconnected) {
            oximetry_hub.source_disconnected(OximetrySource::Ble);
        }
    }

    actions = actions | oximetry_hub.poll(now_ms);
    const OximetryHubSnapshot after = oximetry_hub.snapshot(now_ms);

    oximetry_sensor_source.set_auto_allowed(
        after.enabled &&
        (!after.source_present || after.source == OximetrySource::Ble));

    if (oximetry_action_has(actions, OximetryHubAction::DisconnectBleSensor)) {
        oximetry_sensor_source.request_live_disconnect();
    }
    if (oximetry_action_has(actions, OximetryHubAction::SourceBecameStale)) {
        Log::logf(CAT_OXI, LOG_INFO, "source stale\n");
    }
    if (after.source_present &&
        (!before.source_present || before.source != after.source)) {
        Log::logf(CAT_OXI, LOG_INFO,
                  "source active type=%s detail=%s valid=%s\n",
                  oximetry_source_name(after.source),
                  after.source_detail[0] ? after.source_detail : "--",
                  after.reading.valid ? "yes" : "no");
    }

    plx_peripheral.poll(after, now_ms);
    const PlxPeripheralStatus peripheral = plx_peripheral.status(now_ms);

    live_chart_service.update_local_oximetry(after, peripheral.subscribed);
}

static bool store_as11_ble_credentials(void *context,
                                       const char *address,
                                       const char *client_id,
                                       const char *master_key_hex) {
    auto *config = static_cast<ConfigService *>(context);
    return config && config->replace_as11_ble_credentials(
                         address, client_id, master_key_hex);
}

static bool configure_as11_transport(const AppConfigData &config) {
    if (!as11_transport_supported(config.as11_transport)) return false;

    const bool use_ble = config.as11_transport == As11Transport::Ble;

    as11_ble_rpc_link.configure(
        use_ble, config.hostname.c_str(), config.as11_ble_address.c_str(),
        config.as11_ble_client_id.c_str(),
        config.as11_ble_master_key.c_str());

    const As11Transport previous_transport = rpc_link_selector.selected();
    const bool selected = rpc_link_selector.select(config.as11_transport);
    if (rpc_link_selector.selected() != previous_transport) {
        // The new peer may be the same model with different applied patches.
        as11_settings_manager.set_device_model(ResmedDeviceModel::Unknown);
    }

    time_sync_service.note_as11_connection_reset();
    if (use_ble) {
        resmed_ota_manager.set_can_available(false);
        as11_service_manager.set_available(false);
        can_rpc_link.set_application_enabled(false);
        const bool stopped = can_rpc_link.set_physical_enabled(false);
        return selected && stopped;
    }

    const bool started = can_rpc_link.set_physical_enabled(true);
    can_rpc_link.set_application_enabled(started);
    as11_service_manager.set_available(started);
    resmed_ota_manager.set_can_available(started);
    return selected && started;
}

static void apply_config_runtime_effects(void *,
                                         const AppConfigData &config,
                                         uint32_t dirty) {
    bool reconnect_wifi = false;

    if (dirty & AC_CONFIG_DIRTY_HOSTNAME) {
        wifi_manager.set_hostname(config.hostname);
    }
    if (dirty & AC_CONFIG_DIRTY_SOFTAP) {
        const bool retry_sta =
            wifi_manager.mode_state() == WifiModeState::SoftAp &&
            wifi_manager.has_sta_config() &&
            config.softap_mode == SoftApMode::Auto;

        wifi_manager.set_softap_mode(config.softap_mode);
        wifi_manager.apply_softap_mode();
        reconnect_wifi = reconnect_wifi || retry_sta;
    }
    if (dirty & AC_CONFIG_DIRTY_WIFI_COUNTRY) {
        wifi_manager.set_country_code(config.wifi_country);
        reconnect_wifi = true;
    }
    if (dirty & AC_CONFIG_DIRTY_EDF_CAPTURE) {
        edf_recorder_manager.set_enabled(config.edf_capture_enabled);
    }
    if (dirty & AC_CONFIG_DIRTY_SCHEDULE) {
        action_schedule.configure(config.schedule, time(nullptr), esp_timer_get_time() / 1000);
    }
    if (dirty & AC_CONFIG_DIRTY_KEYBINDINGS) {
        if (!local_inputs.apply_config(config.keybindings, millis())) {
            Log::logf(CAT_CONFIG, LOG_ERROR,
                      "failed to apply local input bindings\n");
        }
    }
    if (dirty & AC_CONFIG_DIRTY_DISPLAY) {
        display_manager.configure(config.display_orientation,
                                  config.display_auto_rotate,
                                  config.display_timeout);
    }
    if (dirty & AC_CONFIG_DIRTY_ALERTS) {
        configure_alerts(config, millis());
    }
    if (dirty & (AC_CONFIG_DIRTY_AS11_TRANSPORT |
                 AC_CONFIG_DIRTY_HOSTNAME)) {
        if (!configure_as11_transport(config)) {
            Log::logf(CAT_RPC, LOG_ERROR,
                      "AS11 transport failed to start mode=%s\n",
                      as11_transport_name(config.as11_transport));
        }
    }
    if (dirty & AC_CONFIG_DIRTY_PSU_90W) {
        psu_can_identity.set_enabled(config.psu_90w_enabled);
    }
    if (dirty & (AC_CONFIG_DIRTY_HOSTNAME |
                 AC_CONFIG_DIRTY_OXIMETRY |
                 AC_CONFIG_DIRTY_AS11_TRANSPORT)) {
        configure_oximetry(config);
    }
    if (dirty & AC_CONFIG_DIRTY_UPDATE_URL) {
        update_checker.mark_config_dirty();
    }
    if (dirty & (AC_CONFIG_DIRTY_SMB_SYNC |
                 AC_CONFIG_DIRTY_SLEEPHQ_SYNC)) {
        export_config_pending = true;
    }
    if (dirty & AC_CONFIG_DIRTY_VPN) {
        wireguard_service.configure(config.wireguard);
    }
    if (dirty & (AC_CONFIG_DIRTY_HTTP_AUTH |
                 AC_CONFIG_DIRTY_AUTH_WHITELIST)) {
        web_ui.apply_auth_config(config);
    }

    if (reconnect_wifi) wifi_manager.reconnect();
    if (dirty & (AC_CONFIG_DIRTY_TCP | AC_CONFIG_DIRTY_TELNET)) {
        sync_network_services();
    }
}

static void publish_report_catalog_inputs() {
    EdfSessionMetadata capture;
    (void)edf_recorder_manager.active_segment_metadata(capture);
    report_task.publish_capture_session(capture);

    const uint32_t sessions_ended = edf_recorder_manager.sessions_ended();
    EdfCatalogRefreshHint hint;
    NightCatalogRefreshTarget target;
    if (edf_recorder_manager.latest_catalog_refresh_hint(hint)) {
        target.sleep_day = hint.sleep_day;
        copy_cstr(target.datalog_sleep_day,
                  sizeof(target.datalog_sleep_day),
                  hint.datalog_sleep_day);
    }

    (void)report_task.publish_session_ended(
        sessions_ended, target, edf_recorder_manager.finalization_pending());

    const bool offset_valid =
        as11_device_service.state().timezone_offset_valid();
    const int32_t offset_minutes = offset_valid
        ? as11_device_service.state().timezone_offset_minutes() : 0;
    (void)report_task.publish_timezone_change(
        time_sync_service.timezone_revision(), offset_valid, offset_minutes);
}

static void drain_rpc_events() {
    RpcEvent event;
    while (rpc_transport.next_event(event)) {
        if (event.kind == RpcEventKind::BootNotification) {
            as11_service_manager.note_device_boot(millis());
            as11_device_service.device_reset(rpc_transport, millis());
            time_sync_service.note_as11_connection_reset();
            rpc_transport.set_as11_unavailable(false);
            as11_settings_manager.device_reset(rpc_transport);
        }

        if (event.kind == RpcEventKind::RpcResponse &&
            event.source == RpcSource::Tcp && event.payload) {
            stream_broker.observe_external_response(
                rpc_payload_view(event.payload), millis());
        }

        // Framing failures already reach Serial and persistent sinks through
        // Log. Keep the event for Telnet and WebUI without printing it twice.
        if (event.kind != RpcEventKind::FramingError &&
            StorageUsbDevice::serial_available()) {
            serial_management_console.handle_event(Serial, event);
        }
        telnet_console.handle_event(event);
        web_ui.handle_event(event);
        if (event.kind == RpcEventKind::BootNotification) {
            session_manager.note_device_boot(millis());
        }
        if (is_rpc_event(event.kind) && event.payload) {
            tcp_bridge.broadcast_rpc_payload(event.payload);
        }
    }
}

static void poll_as11_ble_recovery(uint32_t now_ms) {
    const bool ble_selected =
        rpc_link_selector.selected() == As11Transport::Ble;
    const bool authenticated =
        ble_selected && as11_ble_rpc_link.ble_status().authenticated;

    as11_ble_recovery.observe_link(
        ble_selected, authenticated, as11_device_service.state(), now_ms);
    if (rpc_quiesce_coordinator.requested()) return;

    as11_ble_recovery.poll(now_ms);

    const As11BleRecoveryActions actions =
        as11_ble_recovery.take_actions();
    if (actions.boot_confirmed) {
        rpc_transport.accept_boot_notification(
            "AS11 PowerUp after BLE reconnect");
        return;
    }
    if (!actions.refresh) return;

    rpc_transport.set_as11_unavailable(false);
    time_sync_service.note_as11_connection_reset();
    (void)as11_device_service.request_healthcheck(
        rpc_transport, RpcSource::Scheduler, now_ms);
    as11_settings_manager.invalidate(
        rpc_transport, RpcSource::Scheduler, now_ms);
}

static void drain_can_side_events() {
    CanSideEvent event;
    while (can_rpc_link.take_side_event(event)) {
        switch (event.kind) {
            case CanSideEventKind::DebugPayload:
                rpc_transport.accept_debug_payload(event.payload);
                break;
            case CanSideEventKind::DebugFramingError:
                rpc_transport.accept_debug_framing_error(event.detail.c_str());
                break;
            case CanSideEventKind::BootNotification:
                psu_can_identity.note_device_boot();
                rpc_transport.accept_boot_notification(event.detail.c_str());
                break;
            case CanSideEventKind::ApplicationReset:
                if (rpc_link_selector.can_selected()) {
                    rpc_transport.accept_link_reset(event.detail.c_str());
                }
                break;
        }
    }
}

static void drain_can_rx() {
    if (!can_rpc_link.physical_enabled()) return;

    can_rpc_link.drain_rx();
    drain_can_side_events();
}

static void refresh_status_presentations(uint32_t now_ms) {
    const uint32_t device_revision = as11_device_service.revision();
    const uint32_t config_revision = config_service.revision();
    const bool http_due = status_http_controller.refresh_due(
        device_revision, config_revision, now_ms);
    const bool display_due = display_manager.snapshot_due(now_ms);
    if (!http_due && !display_due) return;

    const AppConfigData &config = config_service.data();
    SystemStatusSnapshot snapshot = collect_system_status(
        {
            as11_device_service,
            wifi_manager,
            config,
            time_sync_service,
            firmware_installer,
            update_checker,
            oximetry_hub,
            oximetry_udp_source,
            plx_peripheral,
        },
        drain_can_rx);

    snapshot.therapy_elapsed_valid = session_manager.elapsed_seconds(
        snapshot.now_ms, snapshot.therapy_elapsed_s);
    snapshot.as11.warmup_supported =
        as11_settings_manager.warmup_supported(as11_device_service.state());
    snapshot.as11.warmup_status = as11_settings_manager.warmup_status();

    alert_manager.observe(
        AlertMetric::StorageFreeMiB,
        snapshot.storage.mounted && snapshot.storage.total_bytes != 0,
        static_cast<float>(snapshot.storage.free_bytes) / (1024 * 1024),
        now_ms);
    snapshot.storage_low_space = alert_manager.active(AlertKind::LowStorage);

    const auto &recording = edf_recorder_manager.status();
    snapshot.edf_storage_blocked = recording.storage_blocked;
    copy_cstr(snapshot.edf_storage_error, sizeof(snapshot.edf_storage_error),
              recording.storage_error);

    snapshot.vpn = wireguard_service.status();
    snapshot.as11.transport = rpc_link_selector.selected();
    if (snapshot.as11.transport == As11Transport::Ble) {
        const As11BleLinkStatus link = as11_ble_rpc_link.ble_status();
        snapshot.as11.link_state = as11_ble_link_state_name(link.state);
        snapshot.as11.link_connected = link.connected;
        snapshot.as11.link_authenticated = link.authenticated;
        snapshot.as11.link_rssi = link.rssi;
        strncpy(snapshot.as11.link_error, link.error,
                sizeof(snapshot.as11.link_error) - 1);
    }

    if (display_due) {
        const int therapy_mode =
            as11_settings_manager.state().mode_index_from_device_value(
                as11_device_service.state().active_therapy_profile());

        const DisplaySnapshot display_snapshot = compose_display_snapshot(
            snapshot,
            session_manager.status(),
            therapy_telemetry_broker.snapshot(snapshot.now_ms),
            export_coordinator.status_snapshot(),
            therapy_mode,
            report_task.request_latest_summary());
        display_manager.publish(display_snapshot, now_ms);
    }

    if (http_due) {
        (void)status_http_controller.publish_snapshot(
            snapshot, config.hostname.c_str(), device_revision,
            config_revision);
    }
}

void setup() {
    board_power_begin();

    // Serial bootstrap
    StorageUsbDevice::begin();
    Serial.begin(AC_SERIAL_BAUD);
    delay(500);
    while (Serial.available()) Serial.read();

    // Core services
    Memory::begin();
    Log::init();
    const bool crash_diagnostics_ready = crash_diagnostics.begin();

    if (!FactoryReset::run_pending_on_boot(crash_diagnostics)) {
        Serial.printf("[RESET] boot stopped error=%s\n", FactoryReset::status().error);
        for (;;) delay(1000);
    }

    FactoryReset::begin(firmware_installer, factory_reset_blocked);
    Log::bind_file_log_sink(StorageService::file_log_port());

    const bool tls_allocator_ready = TlsMemory::begin();
    const TlsMemoryStatus tls_mem = TlsMemory::status();

    Log::logf(CAT_GENERAL,
              tls_allocator_ready ? LOG_INFO : LOG_WARN,
              "[TLS] mbedTLS allocator installed=%u psram=%u "
              "large_threshold=%u result=%d\n",
              tls_mem.installed ? 1u : 0u,
              tls_mem.psram_enabled ? 1u : 0u,
              static_cast<unsigned>(tls_mem.large_threshold),
              tls_mem.install_result);

    config_service.begin();
    as11_ble_rpc_link.set_credential_store(
        store_as11_ble_credentials, &config_service);
    as11_ble_rpc_link.set_pairing_admission(prepare_ble_pairing, nullptr);
    time_sync_service.initialize_timezone(config_service.data());
    log_memory_profile_checkpoint("core");

    if (!ble_runtime.begin()) {
        Log::logf(CAT_BLE, LOG_ERROR, "runtime init failed\n");
    }
    log_memory_profile_checkpoint("ble_runtime");

    display_manager.configure(config_service.data().display_orientation,
                              config_service.data().display_auto_rotate,
                              config_service.data().display_timeout);
    if (!display_manager.begin()) {
        Log::logf(CAT_GENERAL, LOG_ERROR,
                  "[INIT] display manager failed to start\n");
    }

    action_schedule.configure(config_service.data().schedule, time(nullptr), esp_timer_get_time() / 1000);
    local_inputs.set_interaction_handler([](void *) {
        display_manager.note_interaction();
    }, nullptr);

    (void)local_actions.register_handler(
        LocalActionId::DisplayPreviousPage,
        display_previous_page, nullptr);
    (void)local_actions.register_handler(
        LocalActionId::DisplayNextPage,
        display_next_page, nullptr);
    (void)local_actions.register_handler(LocalActionId::DisplayBacklightOn,
        set_display_backlight<LocalActionId::DisplayBacklightOn>, nullptr);
    (void)local_actions.register_handler(LocalActionId::DisplayBacklightOff,
        set_display_backlight<LocalActionId::DisplayBacklightOff>, nullptr);
    (void)local_actions.register_handler(LocalActionId::DisplayToggleBacklight,
        set_display_backlight<LocalActionId::DisplayToggleBacklight>, nullptr);

    (void)local_actions.register_handler(LocalActionId::TherapyStart,
        set_therapy<LocalActionId::TherapyStart>, nullptr);
    (void)local_actions.register_handler(LocalActionId::TherapyStop,
        set_therapy<LocalActionId::TherapyStop>, nullptr);
    (void)local_actions.register_handler(LocalActionId::TherapyToggle,
        set_therapy<LocalActionId::TherapyToggle>, nullptr);

    (void)local_actions.register_handler(
        LocalActionId::PowerOff, power_off_aircannect, nullptr);
    (void)local_actions.register_handler(
        LocalActionId::RestartAirCANnect, restart_aircannect, nullptr);
    (void)local_actions.register_handler(
        LocalActionId::TriggerSync, trigger_export_sync, nullptr);
    (void)local_actions.register_handler(
        LocalActionId::DisconnectCpap, [](void *ctx, ActionInvocation call) -> const char * {
            return disconnect_cpap(ctx, call.now_ms) ? nullptr : "disconnect_unavailable";
        }, nullptr);
    (void)local_actions.register_handler(LocalActionId::WarmupStart,
        set_warmup<LocalActionId::WarmupStart>, nullptr);
    (void)local_actions.register_handler(LocalActionId::WarmupStop,
        set_warmup<LocalActionId::WarmupStop>, nullptr);
    (void)local_actions.register_handler(LocalActionId::WarmupToggle,
        set_warmup<LocalActionId::WarmupToggle>, nullptr);

    if (!local_inputs.begin() ||
        !local_inputs.apply_config(config_service.data().keybindings,
                                   millis())) {
        Log::logf(CAT_GENERAL, LOG_ERROR,
                  "[INIT] local inputs failed to start\n");
    }
    log_memory_profile_checkpoint("display_inputs");

    // Boot diagnostics
    const MemoryStatus mem = Memory::status();

    Log::logf(CAT_GENERAL, LOG_INFO,
              "[BOOT] version=%s build=%s reset_reason=%s\n",
              aircannect_version(),
              aircannect_build_date(),
              system_reset_reason_name());

    if (!crash_diagnostics_ready) {
        Log::logf(CAT_GENERAL, LOG_ERROR,
                  "[INIT] crash diagnostics failed to start\n");
    } else {
        crash_diagnostics.log_previous_crash();
    }

    Log::logf(CAT_GENERAL, LOG_INFO,
              "[INIT] chip=%s heap_free=%u heap_total=%u\n",
              ESP.getChipModel(),
              static_cast<unsigned>(mem.heap_free),
              static_cast<unsigned>(mem.heap_total));

    if (mem.psram_available) {
        Log::logf(CAT_GENERAL, LOG_INFO,
                  "[INIT] psram=yes psram_free=%u psram_total=%u\n",
                  static_cast<unsigned>(mem.psram_free),
                  static_cast<unsigned>(mem.psram_total));
    } else {
        Log::logf(CAT_GENERAL, LOG_INFO, "[INIT] psram=no\n");
    }
    if (!rpc_transport.reserve_reassembly_buffers()) {
        Log::logf(CAT_RPC, LOG_WARN,
                  "[INIT] datagram reassembly buffer prealloc failed\n");
    }
    log_memory_profile_checkpoint("rpc_buffers");

    // Persistent storage
    Storage::begin();
    StorageService::begin();
    log_memory_profile_checkpoint("storage");

    const StorageStatus storage = Storage::status();

    if (storage.mounted) {
        Log::logf(CAT_STORAGE, LOG_INFO,
                  "[INIT] storage=%s/%s free_bytes=%llu\n",
                  Storage::type_name(storage.type),
                  Storage::state_name(storage.state),
                  static_cast<unsigned long long>(storage.free_bytes));
    } else if (storage.last_error[0]) {
        Log::logf(CAT_STORAGE, LOG_INFO,
                  "[INIT] storage=%s/%s error=%s\n",
                  Storage::type_name(storage.type),
                  Storage::state_name(storage.state),
                  storage.last_error);
    } else {
        Log::logf(CAT_STORAGE, LOG_INFO, "[INIT] storage=%s/%s\n",
                  Storage::type_name(storage.type),
                  Storage::state_name(storage.state));
    }

    // Management console
    if (!console_router.begin(
            console_command_groups,
            sizeof(console_command_groups) /
                sizeof(console_command_groups[0]))) {
        Log::logf(CAT_GENERAL, LOG_ERROR,
                  "[INIT] management CLI router failed to start\n");
    }
    serial_management_console.begin(Serial);
    Log::logf(CAT_GENERAL, LOG_INFO, "[INIT] management CLI ready\n");

    // Export task
    const ExportEndpointConfig export_config =
        make_export_endpoint_config(config_service.data());

    const bool export_started = export_task.begin(
        export_config,
        StorageService::scan_port(),
        StorageService::read_port(),
        StorageService::stream_port(),
        StorageService::atomic_write_port(),
        StorageService::path_port(),
        [](std::string_view preference, std::string_view day, std::string_view after) {
            return report_task.oximetry_export_day(preference, day, after);
        },
        [](const char *ble_source_id) {
            OximetrySensorDevice known[AC_OXIMETRY_SENSOR_MAX_KNOWN];
            const auto count = oximetry_sensor_source.known_sensors(known, AC_OXIMETRY_SENSOR_MAX_KNOWN);
            for (size_t i = 0; i < count; ++i) {
                char id[17];
                if (oximetry_ble_source(known[i].addr, id) && !strcmp(id, ble_source_id))
                    return known[i];
            }
            return OximetrySensorDevice{};
        });
    if (!export_started) {
        Log::logf(CAT_GENERAL, LOG_ERROR,
                  "[INIT] export task failed to start\n");
    }

    export_coordinator.begin(export_task);
    export_http_controller.begin(export_coordinator, report_task, oximetry_sensor_source);

    const bool storage_http_started = storage_http_controller.begin(
        StorageService::read_port(),
        StorageService::browser_port(),
        StorageService::path_port(),
        StorageService::archive_port(),
        StorageService::delete_port());
    if (!storage_http_started) {
        Log::logf(CAT_GENERAL, LOG_ERROR,
                  "[INIT] storage HTTP controller failed to start\n");
    }

    const bool storage_upload_http_started =
        storage_upload_http_controller.begin(
            StorageService::upload_port());
    if (!storage_upload_http_started) {
        Log::logf(CAT_GENERAL, LOG_ERROR,
                  "[INIT] storage upload HTTP controller failed to start\n");
    }

    if (!resmed_firmware_repository.begin(StorageService::scan_port(),
                                          StorageService::read_port(),
                                          StorageService::path_port(),
                                          StorageService::atomic_write_port())) {
        Log::logf(CAT_GENERAL, LOG_ERROR,
                  "[INIT] ResMed firmware repository failed to start\n");
    }
    if (!resmed_firmware_http_controller.begin(
            resmed_firmware_repository)) {
        Log::logf(CAT_GENERAL, LOG_ERROR,
                  "[INIT] ResMed firmware HTTP controller failed to start\n");
    }
    if (!resmed_firmware_preparer.begin(StorageService::stream_port(),
                                        StorageService::upload_port(),
                                        StorageService::path_port())) {
        Log::logf(CAT_GENERAL, LOG_ERROR,
                  "[INIT] ResMed firmware preparer failed to start\n");
    }

    const FactoryReset::Status reset_status = FactoryReset::status();
    if (reset_status.scope != FactoryReset::Scope::All ||
        reset_status.state == FactoryReset::State::Idle) {
        apply_storage_provisioning(config_service,
                                   wifi_manager,
                                   &oximetry_sensor_source,
                                   StorageService::read_port(),
                                   StorageService::path_port());
    }

    log_memory_profile_checkpoint("storage_services");

    // Device/session/report managers
    session_manager.begin();

    stream_broker.set_frame_observer(note_session_stream_frame,
                                     &session_manager);
    (void)event_broker.add_frame_observer(note_as11_device_event,
                                          &as11_device_service);
    (void)event_broker.add_frame_observer(
        note_as11_ble_recovery_event, &as11_ble_recovery);
    event_broker.set_settings_history_observer(
        note_as11_settings_history, &as11_settings_manager);
    rpc_transport.set_event_notification_observer(route_event_notification,
                                                  &event_broker);
    rpc_transport.set_stream_notification_observer(route_stream_notification,
                                                   &stream_broker);
    rpc_transport.set_spool_notification_observer(route_spool_notification,
                                                  &report_spool_service);
    rpc_transport.set_history_notification_observer(route_history_notification,
                                                    &edf_recorder_manager);
    can_rpc_link.set_service_frame_observer(
        route_as11_service_frame, &as11_service_manager);
    rpc_transport.set_raw_request_observer(route_tcp_raw_request,
                                            &stream_broker);
    rpc_transport_generation_seen = rpc_transport.transport_generation();

    live_chart_service.begin(stream_broker, as11_device_service.state(),
                             session_manager);
    therapy_telemetry_broker.begin(stream_broker,
                                   as11_device_service.state(),
                                   session_manager);
    if (!display_telemetry_adapter.begin(
            therapy_telemetry_broker, display_manager,
            as11_device_service.state(), as11_settings_manager.state())) {
        Log::logf(CAT_GENERAL, LOG_ERROR,
                  "[DISPLAY] failed to subscribe to therapy telemetry\n");
    }
    alert_telemetry_adapter.begin(therapy_telemetry_broker,
                                  alert_manager, session_manager);

    (void)alert_manager.add_sink(alert_log_sink);
    if (board_audible_output()) {
        (void)alert_manager.add_sink(audible_alert_sink);
    }
    configure_alerts(config_service.data(), millis());

    if (!report_spool_service.begin()) {
        Log::logf(CAT_REPORT, LOG_ERROR,
                  "report spool service failed to start\n");
    }

    edf_recorder_manager.begin(event_broker, stream_broker,
                               as11_device_service.state(), session_manager,
                               time_sync_service,
                               StorageService::read_port(),
                               StorageService::atomic_write_port(),
                               StorageService::path_port(),
                               report_spool_service);
    oximetry_hub.set_sample_observer(route_oximetry_sample,
                                     &edf_recorder_manager);
    oximetry_hub.set_archive_observer([](void *, const OximetrySample &sample) {
        timeval tv{};
        gettimeofday(&tv, nullptr);
        const uint32_t delay = sample.observed_ms ? millis() - sample.observed_ms : 0;
        const int64_t utc_ms = time_sync_service.esp_clock_valid()
            ? int64_t(tv.tv_sec) * 1000 + tv.tv_usec / 1000 - delay : 0;
        int32_t offset = INT32_MIN;
        const auto &device = as11_device_service.state();
        if (!edf_recorder_manager.session_offset_minutes(offset) &&
            device.timezone_offset_valid()) offset = device.timezone_offset_minutes();

        OximetryCsv::observe(sample, utc_ms, offset);
    }, nullptr);
    edf_recorder_manager.set_enabled(
        config_service.data().edf_capture_enabled);

    const AppConfigData &config = config_service.data();
    const bool local_sa2 = config.as11_transport == As11Transport::Ble;

    edf_recorder_manager.set_sa2_input(
        local_sa2 ? EdfSa2Input::LocalOximetry
                  : EdfSa2Input::As11Stream);
    oximetry_hub.set_enabled(config.oximetry_enabled);
    oximetry_udp_source.configure(config.oximetry_enabled,
                                  config.oximetry_udp_port);
    (void)oximetry_sensor_source.begin(config.oximetry_enabled,
                                       config.hostname.c_str());
    if (!plx_peripheral.begin(config.oximetry_enabled, !local_sa2,
                              config.oximetry_advertise_mode,
                              config.hostname.c_str())) {
        Log::logf(CAT_OXI, LOG_ERROR,
                  "PLX BLE peripheral failed to start\n");
    }

    if (!as11_ble_recovery.begin(report_spool_service)) {
        Log::logf(CAT_BLE, LOG_ERROR,
                  "AS11 reconnect recovery failed to start\n");
    }
    report_task.set_oximetry_csv_consumer(OximetryCsv::convert_day);
    report_task.set_fallback_cleanup_request(ReportFallbackCleanup::request);
    if (!report_task.begin(StorageService::read_port(),
                           StorageService::atomic_write_port(),
                           StorageService::scan_port(),
                           report_spool_service,
                           StorageService::range_write_port(),
                           StorageService::status_port(),
                           &StorageService::delete_port(),
                           &StorageService::path_port())) {
        Log::logf(CAT_REPORT, LOG_ERROR,
                  "report task failed to start\n");
    }
    report_spool_service.set_summary_observer(observe_summary_transfer, nullptr);
    if (!StorageService::set_report_source_change_callback(
            route_storage_source_change, &report_task)) {
        Log::logf(CAT_REPORT, LOG_ERROR,
                  "report source change callback registration failed\n");
    }
    StorageService::set_completion_callback([]() {
        report_task.notify_storage_completion();
    });
    edf_recorder_manager.set_str_summary_refresh_source_change_callback(
        route_report_source_change, &report_task);
    if (!report_preferences_service.begin(
            StorageService::read_port(),
            StorageService::atomic_write_port())) {
        Log::logf(CAT_REPORT, LOG_ERROR,
                  "report preferences failed to start\n");
    }
    report_http_controller.begin(
        report_task, report_preferences_service,
        StorageService::stream_port());
    log_memory_profile_checkpoint("therapy_reports");

    if (!resmed_ota_manager.begin(rpc_transport, as11_device_service,
                                  as11_service_manager,
                                  resmed_firmware_preparer,
                                  StorageService::stream_port(),
                                  StorageService::path_port(),
                                  StorageService::upload_port(),
                                  config.as11_ota_key)) {
        Log::logf(CAT_OTA, LOG_ERROR,
                  "ResMed OTA manager failed to start\n");
    }
    time_sync_service.begin(config_service.data(), wifi_manager, rpc_transport,
                            as11_device_service);
    time_sync_service.set_history_transfer_activity_callback(
        history_transfer_active, &edf_recorder_manager);
    firmware_installer.begin();
    firmware_url_source.begin();
    update_checker.begin(config_service.data(), export_task, [](const String &url) {
        ConfigTransactionResult result;
        config_service.set_value("update_url", url, false, &result);
        return result.persisted && result.changed_fields != 0;
    });
    config_backup.begin(config_service, wifi_manager,
                        &oximetry_sensor_source);
    settings_backup_service.begin(config_backup, as11_settings_manager,
        as11_device_service, rpc_transport, StorageService::read_port(),
        StorageService::atomic_write_port(), StorageService::path_port());
    if (!backup_http_controller.begin(settings_backup_service)) {
        Log::logf(CAT_GENERAL, LOG_ERROR, "[INIT] backup HTTP controller failed to start\n");
    }

    if (!config_http_controller.begin(config_service)) {
        Log::logf(CAT_GENERAL, LOG_ERROR,
                  "[INIT] config HTTP controller failed to start\n");
    }
    if (!ota_http_controller.begin(firmware_installer, firmware_url_source,
                                   update_checker,
                                   resmed_firmware_preparer,
                                   resmed_ota_manager)) {
        Log::logf(CAT_GENERAL, LOG_ERROR,
                  "[INIT] OTA HTTP controller failed to start\n");
    }
    if (!settings_http_controller.begin(rpc_transport,
                                        as11_device_service,
                                        as11_settings_manager)) {
        Log::logf(CAT_GENERAL, LOG_ERROR,
                  "[INIT] settings HTTP controller failed to start\n");
    }
    if (!device_http_controller.begin(rpc_transport,
                                      as11_device_service,
                                      as11_settings_manager,
                                      time_sync_service,
                                      as11_ble_rpc_link,
                                      connect_cpap)) {
        Log::logf(CAT_GENERAL, LOG_ERROR,
                  "[INIT] device HTTP controller failed to start\n");
    }
    if (!oximetry_http_controller.begin(oximetry_hub,
                                        oximetry_sensor_source,
                                        plx_peripheral,
                                        config_service)) {
        Log::logf(CAT_GENERAL, LOG_ERROR,
                  "[INIT] oximetry HTTP controller failed to start\n");
    }
    log_memory_profile_checkpoint("http_controllers");
    // Network configuration
    wifi_manager.set_hostname(config_service.data().hostname);
    wifi_manager.set_softap_mode(config_service.data().softap_mode);
    wifi_manager.set_country_code(config_service.data().wifi_country);

    // AS11 transport and network frontends
    if (!configure_as11_transport(config_service.data())) {
        Log::logf(CAT_GENERAL, LOG_ERROR,
                  "[INIT] AS11 transport failed to start; management CLI "
                  "still active on serial\n");
    }
    log_memory_profile_checkpoint("as11_transport");

    psu_can_identity.set_enabled(config_service.data().psu_90w_enabled);
    psu_can_identity.poll(false);
    can_rpc_link.poll_physical(millis());

    wifi_manager.begin();
    log_memory_profile_checkpoint("wifi");
    if (!wifi_http_controller.begin(wifi_manager)) {
        Log::logf(CAT_GENERAL, LOG_ERROR,
                  "[INIT] Wi-Fi HTTP controller failed to start\n");
    }

    if (!config_service.data().tcp_bridge_enabled) {
        Log::logf(CAT_TCP, LOG_INFO,
                  "raw bridge disabled by config\n");
    }

    sync_network_services();

    wireguard_service.configure(config_service.data().wireguard);
    config_service.set_runtime_effects(apply_config_runtime_effects, nullptr);
    config_service.activate_runtime_effects(false);

    if (!status_http_controller.begin()) {
        Log::logf(CAT_GENERAL, LOG_ERROR,
                  "[INIT] status HTTP controller failed to start\n");
    }
    refresh_status_presentations(millis());

    if (!live_http_controller.begin(live_chart_service)) {
        Log::logf(CAT_GENERAL, LOG_ERROR,
                  "[INIT] live HTTP controller failed to start\n");
    }

    web_ui.begin(status_http_controller, export_http_controller,
                 config_http_controller, device_http_controller,
                 oximetry_http_controller,
                 settings_http_controller,
                 ota_http_controller,
                 resmed_firmware_http_controller,
                 storage_http_controller,
                 report_http_controller,
                 live_http_controller, console_router, config_service.data(),
                 web_route_modules,
                 sizeof(web_route_modules) / sizeof(web_route_modules[0]));
    log_memory_profile_checkpoint("web");
    irq_block_probe_begin();
}

static void poll_usb_storage() {
    static bool suspended = false;
    if (!suspended && !StorageUsb::suspended()) return;
    const auto usb = StorageUsb::status();
    const StorageUsbState state = usb.state;
    if (state == StorageUsbState::Preparing && !suspended &&
        (session_manager.status().state == SessionState::Active ||
         as11_device_service.state().therapy_state() == As11TherapyState::Running ||
         local_poweroff_requested ||
         edf_recorder_manager.status().active || firmware_installer.active() ||
         resmed_ota_manager.active())) {
        StorageUsb::reject_entry("therapy or update active");
        return;
    }

    if (state == StorageUsbState::Restoring) {
        StorageUsb::resume_local();
        export_coordinator.storage_returned();
    }

    const bool requested = StorageUsb::suspended();
    if (!requested && !suspended) return;

    edf_recorder_manager.set_storage_suspended(requested);
    if (requested) settings_backup_service.set_storage_available(false);
    report_task.set_storage_suspended(requested, !requested && usb.returned_unchanged);
    export_task.set_storage_suspended(requested);
    report_preferences_service.set_storage_suspended(requested);
    const bool repository = resmed_firmware_repository.set_storage_suspended(requested);
    const bool preparer = resmed_firmware_preparer.set_storage_suspended(requested);
    const bool http = !requested || report_http_controller.release_media();

    if (requested && !StorageUsb::producers_stopped()) {
        StorageUsb::set_producers_stopped(
            edf_recorder_manager.storage_quiesced() &&
            report_task.storage_quiesced() && export_task.storage_quiesced() &&
            report_preferences_service.storage_quiesced() &&
            repository && preparer && http);
    }
    suspended = requested || !repository || !preparer;
}

void loop() {
    irq_block_probe_poll();

    const uint32_t now_ms = millis();
    poll_usb_storage();
    crash_diagnostics.poll();

    // RPC and OTA ingress
    const bool esp_ota_quiesce_requested =
        firmware_installer.as11_quiesce_required();
    oximetry_sensor_source.set_suspended(esp_ota_quiesce_requested);
    OximetryCsv::pause(esp_ota_quiesce_requested);
    plx_peripheral.set_suspended(esp_ota_quiesce_requested);

    const bool esp_reboot_pending = firmware_installer.reboot_pending();
    const bool as11_service_exclusive =
        as11_service_manager.exclusive_requested();
    const bool external_quiesce = esp_ota_quiesce_requested || local_poweroff_requested;
    as11_ble_rpc_link.set_pairing_blocker(ble_pairing_blocker());
    rpc_quiesce_coordinator.update(
        external_quiesce || as11_service_exclusive,
        esp_reboot_pending || local_poweroff_requested,
        rpc_link_selector.selected() == As11Transport::Ble,
        now_ms,
        esp_ota_quiesce_requested && !as11_service_exclusive
            ? RpcQuiesceMode::CanAckOnly : RpcQuiesceMode::RemoteStop);

    const bool as11_application_quiesce_requested =
        rpc_quiesce_coordinator.requested();

    const bool resmed_ota_transport_active =
        resmed_ota_manager.transport_active();

    const bool raw_tcp_connected = tcp_bridge.raw_client_connected();
    rpc_transport.set_raw_rpc_forwarding_enabled(raw_tcp_connected);
    stream_broker.set_external_transport_connected(raw_tcp_connected,
                                                   now_ms);

    can_rpc_link.poll_physical(now_ms);
    rpc_transport.poll();
    const bool as11_link_ready = rpc_link_selector.status().ready;
    poll_as11_ble_recovery(now_ms);
    drain_can_side_events();
    psu_can_identity.poll(as11_application_quiesce_requested ||
                          resmed_ota_transport_active);

    as11_service_manager.poll_preparation(
        rpc_transport,
        rpc_quiesce_coordinator.requested() && rpc_quiesce_coordinator.complete(),
        rpc_quiesce_coordinator.timed_out(), now_ms);
    as11_service_manager.poll(now_ms);
    sync_rpc_transport_generation(now_ms);
    as11_device_service.poll(
        rpc_transport, now_ms,
        as11_application_quiesce_requested ||
            resmed_ota_transport_active || !as11_link_ready);
    const ResmedDeviceModel device_model = as11_device_service.state().model();
    rpc_transport.set_device_model(device_model);
    stream_broker.set_device_model(device_model);
    event_broker.set_device_model(device_model);
    as11_settings_manager.set_device_model(device_model);
    as11_service_manager.set_device_model(device_model);
    static ResmedDeviceModel oximetry_device_model = ResmedDeviceModel::Unknown;
    if (device_model != oximetry_device_model) {
        oximetry_device_model = device_model;
        configure_oximetry(config_service.data());
    }

    if (!rpc_quiesce_coordinator.can_ack_only()) {
        stream_broker.poll(rpc_transport, now_ms);
        event_broker.poll(rpc_transport, now_ms,
                          resmed_ota_transport_active ||
                              !as11_link_ready ||
                              as11_device_service.unavailable());
    }
    const bool as11_device_unavailable =
        as11_device_service.unavailable();
    const bool as11_rpc_available =
        as11_link_ready && !as11_device_unavailable &&
        device_model != ResmedDeviceModel::Unknown;
    rpc_transport.set_as11_unavailable(!as11_rpc_available);

    resmed_firmware_preparer.publish_device_identifier(
        as11_device_service.state().software_identifier().c_str());
    as11_settings_manager.poll(
        rpc_transport, now_ms,
        as11_application_quiesce_requested ||
            resmed_ota_transport_active || !as11_rpc_available);
    as11_device_service.set_warmup_supported(
        as11_settings_manager.warmup_supported(as11_device_service.state()), now_ms);

    settings_backup_service.set_storage_available(
        Storage::mounted() && !StorageUsb::suspended() && !esp_ota_quiesce_requested &&
        !resmed_ota_transport_active);
    backup_http_controller.poll();
    config_http_controller.poll();
    settings_http_controller.poll();
    ota_http_controller.poll();
    device_http_controller.poll();
    oximetry_http_controller.poll();
    wifi_http_controller.poll();

    firmware_installer.poll_prepare(
        esp_ota_quiesce_requested &&
            !as11_service_exclusive &&
            rpc_quiesce_coordinator.complete(),
        esp_ota_quiesce_requested &&
            !as11_service_exclusive &&
            rpc_quiesce_coordinator.timed_out(),
        oximetry_sensor_source.suspended() && plx_peripheral.suspended() &&
            OximetryCsv::drained());

    drain_can_rx();

    // Report RPC adapter and ResMed OTA
    edf_recorder_manager.set_history_activity(
        as11_rpc_available && device_model == ResmedDeviceModel::AirMini,
        as11_application_quiesce_requested || resmed_ota_transport_active);
    report_spool_service.poll(
        as11_rpc_available,
        rpc_transport.background_backpressure_active(),
        can_driver.stats().rx_queue_full_alerts, device_model);
    poll_as11_ble_recovery(now_ms);
    drain_can_rx();

    const bool fgbl_service_reported =
        as11_rpc_available && as11_settings_manager.state().fgbl_service_reported();
    resmed_ota_manager.poll(fgbl_service_reported);
    drain_can_rx();

    // Oximetry samples must reach the recorder before a closing ZLE event.
    poll_oximetry(wifi_manager.network_available(), now_ms);
    drain_can_rx();

    // RPC event fanout before services that depend on fresh state.
    drain_rpc_events();
    drain_can_rx();

    // Session and EDF capture
    session_manager.poll(as11_device_service.state(), now_ms);

    local_inputs.poll(now_ms);
    poll_scheduled_actions(now_ms);
    drain_can_rx();

    edf_recorder_manager.poll(now_ms);
    drain_can_rx();

    publish_report_catalog_inputs();
    drain_can_rx();

    // Therapy telemetry and live charts
    alert_telemetry_adapter.poll(now_ms);
    therapy_telemetry_broker.poll(now_ms);
    live_chart_service.poll(now_ms);
    audible_alert_sink.poll(now_ms);

    // Wi-Fi and network services
    const bool stream_blocks_roaming = stream_broker.activity_active(
        now_ms, AC_WIFI_ROAM_STREAM_QUIET_MS);

    wifi_manager.set_roaming_suspended(stream_blocks_roaming ||
                                       firmware_installer.active() ||
                                       resmed_ota_transport_active);

    wifi_manager.poll();
    drain_can_rx();

    publish_runtime_network();

    wireguard_service.poll(wifi_manager.sta_ipv4_online(),
                           wifi_manager.sta_ssid(),
                           time_sync_service.ntp_synced(), now_ms);

    sync_network_services();
    drain_can_rx();

    // Log and time services
    Log::poll(wifi_manager.sta_ipv4_online());
    drain_can_rx();

    if (!resmed_ota_transport_active &&
        !as11_application_quiesce_requested) {
        time_sync_service.poll(session_manager.idle_for(now_ms, 10 * 1000));
        oximetry_sensor_source.publish_clock_source(time_sync_service.esp_clock_source_name());
    }

    drain_can_rx();

    // ESP OTA
    const FirmwareInstallStatus install_status = firmware_installer.status();
    const bool esp_reboot_allowed =
        !install_status.reboot_pending ||
        rpc_quiesce_coordinator.reboot_allowed();

    if (local_poweroff_requested && !local_poweroff_attempted &&
        rpc_quiesce_coordinator.shutdown_allowed()) {
        local_poweroff_attempted = true;
        Log::logf(CAT_GENERAL, LOG_INFO, "[POWER] powering off\n");
        delay(50);
        if (!board_power_off()) {
            Log::logf(CAT_GENERAL, LOG_ERROR,
                      "[POWER] power off failed\n");
            if (local_poweroff_backlight_was_on) {
                display_manager.set_backlight(true);
            }
            local_poweroff_requested = false;
            local_poweroff_attempted = false;
        }
    }

    const bool therapy_active =
        session_manager.status().state == SessionState::Active ||
        as11_device_service.state().therapy_state() ==
            As11TherapyState::Running;
    const ReportTaskControlSnapshot report_status =
        report_task.control_snapshot();
    const bool update_check_allowed = !report_status.foreground_active;

    update_checker.poll(runtime_network,
                        update_check_allowed &&
                            !resmed_ota_transport_active,
                        firmware_installer.active(),
                        therapy_active,
                        resmed_ota_transport_active ? "waiting_resmed_ota" :
                        report_status.foreground_active ? "waiting_report" :
                        "runtime_busy",
                        session_manager.idle_for(now_ms, 60 * 1000) &&
                            !export_coordinator.post_therapy_pending());
    firmware_installer.poll(esp_reboot_allowed, therapy_active);

    drain_can_rx();

    resmed_ota_manager.poll(fgbl_service_reported);
    drain_can_rx();

    // Storage and exports
    ExportReportActivity report_activity;
    if (export_coordinator.post_therapy_pending()) {
        report_activity.session_days = StorageService::edf_session_directories(session_manager.status().session_id);
    }
    report_activity.foreground_active = report_status.foreground_active;
    report_activity.background_active = report_status.background_active;
    report_activity.post_therapy_settle_pending =
        report_status.post_therapy_settle_pending;

    const bool foreground_report_active = report_status.foreground_active;
    const bool export_work_claimed =
        export_coordinator.endpoint_work_claimed();
    const bool esp_ota_install_active = firmware_installer.active();
    const bool storage_ota_active =
        esp_ota_install_active || resmed_ota_manager.transport_active();
    const bool ota_storage_upload_active =
        resmed_ota_manager.storage_upload_active();

    publish_runtime_activity(foreground_report_active,
                             stream_broker.realtime_active(),
                             export_work_claimed,
                             storage_ota_active,
                             update_checker.manual_check_active(),
                             ota_storage_upload_active,
                             therapy_active,
                             as11_rpc_available);

    publish_export_config();

    export_coordinator.poll(report_activity, storage_activity, now_ms);
    drain_can_rx();

    poll_storage_upload_publication();
    resmed_firmware_repository.poll();
    resmed_firmware_http_controller.poll();
    drain_can_rx();

    // Web, TCP, and console frontends
    refresh_status_presentations(now_ms);
    drain_can_rx();

    report_preferences_service.poll();
    report_http_controller.poll();
    drain_can_rx();

    storage_http_controller.poll();
    drain_can_rx();

    web_ui.poll(drain_can_rx);
    drain_can_rx();

    // The service owner checks its own session when TCP submits the packet.
    const bool service_entry_allowed =
        !external_quiesce && !rpc_quiesce_coordinator.connection_held() &&
        !firmware_installer.active() &&
        !resmed_ota_manager.active();
    tcp_bridge.poll(rpc_transport, service_entry_allowed);
    telnet_console.poll(config_service.data(), console_router);
    if (StorageUsbDevice::serial_available()) {
        serial_management_console.poll(Serial, Serial, console_router);
    } else {
        serial_management_console.stop(console_router);
    }

    drain_can_rx();

    // RPC event fanout after network and console frontends.
    drain_rpc_events();
    drain_can_rx();

    poll_stack_profiler(now_ms);

    delay(0);
}
