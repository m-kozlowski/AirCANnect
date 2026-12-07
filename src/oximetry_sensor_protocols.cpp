#include "ble_sensor_protocols.h"

#include <string.h>

#include "debug_log.h"
#include "memory_manager.h"
#include "o2ring_recording_import.h"
#include "oximetry_codec.h"

namespace aircannect {

bool BleSensorProtocolEngine::begin() {
#if AC_OXIMETRY_BLE_ENABLED
    if (notification_queue_) return true;

    notification_queue_ = static_cast<NotificationSlot *>(
        Memory::calloc_large(NotificationQueueCapacity,
                             sizeof(NotificationSlot), false));
    return notification_queue_ != nullptr;
#else
    return true;
#endif
}

void BleSensorProtocolEngine::set_sample_callback(SampleCallback callback,
                                                   void *context) {
    sample_callback_ = callback;
    sample_context_ = context;
}

void BleSensorProtocolEngine::emit_sample(uint16_t spo2_raw,
                                          uint16_t pulse_raw,
                                          bool invalid,
                                          bool contact_known,
                                          bool contact_present,
                                          bool charging, float pi_percent, int16_t motion) {
    if (!sample_callback_) return;

    sample_callback_(sample_context_, spo2_raw, pulse_raw, invalid,
                     contact_known, contact_present, charging, pi_percent, motion,
                     observed_ms_);
}

#if AC_OXIMETRY_BLE_ENABLED
std::atomic<BleSensorProtocolEngine *> BleSensorProtocolEngine::active_ =
    nullptr;

bool BleSensorProtocolEngine::observe_wear(bool evidence, bool charging, uint32_t now_ms) {
    // A brief loss of the optical signal is not a new recording or an import window.
    constexpr uint32_t grace_ms = 3000;
    if (evidence && !charging) last_worn_ms_ = now_ms;
    worn_ = !charging && (evidence || (worn_ && now_ms - last_worn_ms_ < grace_ms));

    if (recordings_) recordings_->observe_contact(worn_, charging, now_ms);
    return worn_;
}

bool BleSensorProtocolEngine::matches(
    const NimBLEAdvertisedDevice *device) const {
    if (!device) return false;

    const std::string name = device->getName();
    bool oxyii_manufacturer = false;
    for (uint8_t i = 0; i < device->getManufacturerDataCount(); ++i) {
        const std::string data = device->getManufacturerData(i);
        if (data.size() < 2) continue;

        const uint16_t company =
            static_cast<uint8_t>(data[0]) |
            (static_cast<uint16_t>(static_cast<uint8_t>(data[1])) << 8);
        if (company == 0x036f || company == 0xf34e) {
            oxyii_manufacturer = true;
            break;
        }
    }

#if AC_WS20A_DISCOVERY_ENABLED
    if (ws20a_name(name.c_str())) return true;
#endif

    return oxyii_manufacturer ||
           device->isAdvertisingService(NimBLEUUID("1822")) ||
           device->isAdvertisingService(NimBLEUUID(
               "46A970E0-0D5F-11E2-8B5E-0002A5D5C51B")) ||
           device->isAdvertisingService(NimBLEUUID(
               "14839AC4-7D7E-415C-9A42-167340CF2339")) ||
           device->isAdvertisingService(NimBLEUUID(
               "E8FB0001-A14B-98F9-831B-4E2941D01248")) ||
           name.rfind("Nonin", 0) == 0 ||
           name.rfind("O2 ", 0) == 0 ||
           name.rfind("O2Ring", 0) == 0 ||
           name.rfind("O2M", 0) == 0 ||
           name.rfind("S8-AW", 0) == 0 ||
           name.rfind("T8520_", 0) == 0 ||
           name.rfind("CheckMe", 0) == 0 ||
           name.rfind("Checkme", 0) == 0 ||
           name.rfind("CheckO2", 0) == 0 ||
           name.rfind("SleepU", 0) == 0 ||
           name.rfind("SleepO2", 0) == 0 ||
           name.rfind("WearO2", 0) == 0 ||
           name.rfind("KidsO2", 0) == 0 ||
           name.rfind("BabyO2", 0) == 0 ||
           name.rfind("OxyLink", 0) == 0 ||
           name.rfind("Oxylink", 0) == 0 ||
           pc60fw_name(name.c_str());
}

bool BleSensorProtocolEngine::subscribe(NimBLEClient *client, const char *name) {
    reset();
    if (!client || !notification_queue_) return false;

    client_ = client;
    notification_worker_.store(xTaskGetCurrentTaskHandle(), std::memory_order_release);
    active_.store(this, std::memory_order_release);
    active_protocol_ = ActiveProtocol::Plx;
    if (subscribe_plx()) {
        return true;
    }
    active_protocol_ = ActiveProtocol::Nonin;
    if (subscribe_nonin()) {
        return true;
    }
    // Some newer sensors also expose legacy Viatom GATT, but use OxyII for live data.
    active_protocol_ = ActiveProtocol::Oxyii;
    if (subscribe_oxyii()) {
        return true;
    }
    active_protocol_ = ActiveProtocol::Viatom;
    if (subscribe_viatom()) {
        return true;
    }

    // Nordic UART alone does not identify an oximeter.
    if (pc60fw_name(name)) {
        active_protocol_ = ActiveProtocol::Pc60fw;
        if (subscribe_pc60fw()) return true;
    }

    if (ws20a_name(name)) {
        active_protocol_ = ActiveProtocol::Ws20a;
        if (subscribe_ws20a()) return true;
    }

    reset();
    return false;
}
#endif

void BleSensorProtocolEngine::invalidate_connection() {
#if AC_OXIMETRY_BLE_ENABLED
    BleSensorProtocolEngine *expected = this;
    (void)active_.compare_exchange_strong(
        expected, nullptr, std::memory_order_acq_rel);
    notify_characteristic_.store(nullptr, std::memory_order_release);
    connection_generation_.fetch_add(1, std::memory_order_acq_rel);
#endif
}

#if AC_OXIMETRY_BLE_ENABLED
bool BleSensorProtocolEngine::LivePoll::take(uint32_t now) {
    if (armed && static_cast<int32_t>(now - deadline) < 0) return false;

    // Absorb normal scheduling jitter. After a stall start a fresh period
    // rather than following the overdue query with another almost immediately.
    deadline = (armed && now - deadline < Period / 2 ? deadline : now) + Period;
    armed = true;
    return true;
}
#endif

void BleSensorProtocolEngine::on_connected() {
#if AC_OXIMETRY_BLE_ENABLED
    live_poll_ = {};
    switch (active_protocol_) {
        case ActiveProtocol::Viatom:
            viatom_on_connected();
            break;
        case ActiveProtocol::Oxyii:
            oxyii_on_connected();
            break;
        case ActiveProtocol::None:
        case ActiveProtocol::Plx:
        case ActiveProtocol::Nonin:
        case ActiveProtocol::Pc60fw:
        case ActiveProtocol::Ws20a:
            break;
    }
#endif
}

void BleSensorProtocolEngine::reset() {
#if AC_OXIMETRY_BLE_ENABLED
    worn_ = false;
    invalidate_connection();
    viatom_reset();
    oxyii_reset();
    pc60fw_used_ = 0;
    ws20a_used_ = 0;
    client_ = nullptr;
#endif
    active_protocol_ = ActiveProtocol::None;
}

void BleSensorProtocolEngine::poll(uint32_t now_ms, O2RingRecordingImport *recordings,
                                   bool history_ring) {
#if AC_OXIMETRY_BLE_ENABLED
    recordings_ = recordings;
    history_ring_ = history_ring || recordings;
    drain_notifications();
    if (!client_ || !client_->isConnected()) return;

    switch (active_protocol_) {
        case ActiveProtocol::Viatom:
            viatom_poll(now_ms);
            break;
        case ActiveProtocol::Oxyii:
            oxyii_poll(now_ms);
            break;
        case ActiveProtocol::None:
        case ActiveProtocol::Plx:
        case ActiveProtocol::Nonin:
        case ActiveProtocol::Pc60fw:
        case ActiveProtocol::Ws20a:
            break;
    }
#else
    (void)now_ms;
    (void)recordings;
    (void)history_ring;
#endif
}

#if AC_OXIMETRY_BLE_ENABLED
bool BleSensorProtocolEngine::enqueue_notification(
    ActiveProtocol protocol,
    NimBLERemoteCharacteristic *characteristic,
    const uint8_t *data,
    size_t len) {
    const uint32_t generation =
        connection_generation_.load(std::memory_order_acquire);
    if (!notification_queue_ || !data || !len ||
        len > NotificationMaxBytes) {
        notification_drops_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    const uint32_t write =
        notification_write_sequence_.load(std::memory_order_relaxed);
    const uint32_t read =
        notification_read_sequence_.load(std::memory_order_acquire);
    if (write - read >= NotificationQueueCapacity) {
        notification_drops_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    NotificationSlot &slot =
        notification_queue_[write % NotificationQueueCapacity];
    slot.generation = generation;
    slot.observed_ms = millis();
    slot.preceding_drops = notification_drops_.load(std::memory_order_relaxed);
    slot.protocol = protocol;
    slot.characteristic = characteristic;
    slot.length = static_cast<uint16_t>(len);
    memcpy(slot.bytes, data, len);
    notification_write_sequence_.store(write + 1,
                                       std::memory_order_release);
    xTaskNotifyGive(notification_worker_.load(std::memory_order_acquire));
    return true;
}

void BleSensorProtocolEngine::drain_notifications() {
    if (!notification_queue_) return;

    uint32_t read =
        notification_read_sequence_.load(std::memory_order_relaxed);
    const uint32_t write =
        notification_write_sequence_.load(std::memory_order_acquire);
    while (read != write) {
        const NotificationSlot &notification =
            notification_queue_[read % NotificationQueueCapacity];
        process_notification(notification);
        ++read;
        notification_read_sequence_.store(read, std::memory_order_release);
    }

    const uint32_t drops =
        notification_drops_.load(std::memory_order_relaxed);
    if (drops != reported_notification_drops_) {
        Log::logf(CAT_OXI, LOG_WARN,
                  "Sensor BLE notification drops total=%lu\n",
                  static_cast<unsigned long>(drops));
        reported_notification_drops_ = drops;
    }
}

void BleSensorProtocolEngine::process_notification(
    const NotificationSlot &notification) {
    const uint32_t generation =
        connection_generation_.load(std::memory_order_acquire);
    if (notification.generation != generation ||
        notification.protocol != active_protocol_ ||
        notification.characteristic !=
            notify_characteristic_.load(std::memory_order_acquire)) {
        return;
    }

    if (notification.preceding_drops != consumed_drops_) {
        reset_fragment_assemblers();
        consumed_drops_ = notification.preceding_drops;
    }

    observed_ms_ = notification.observed_ms;
    switch (notification.protocol) {
        case ActiveProtocol::Plx:
            process_plx_notification(notification.bytes,
                                     notification.length);
            break;
        case ActiveProtocol::Nonin:
            process_nonin_notification(notification.bytes,
                                       notification.length);
            break;
        case ActiveProtocol::Viatom:
            viatom_notify(notification.bytes, notification.length);
            break;
        case ActiveProtocol::Oxyii:
            oxyii_notify(notification.bytes, notification.length);
            break;
        case ActiveProtocol::Pc60fw:
            pc60fw_notify(notification.bytes, notification.length);
            break;
        case ActiveProtocol::Ws20a:
            ws20a_notify(notification.bytes, notification.length);
            break;
        case ActiveProtocol::None:
            break;
    }
}

void BleSensorProtocolEngine::reset_fragment_assemblers() {
    viatom_reset_rx();
    oxyii_reset_rx();
    pc60fw_used_ = 0;
    ws20a_used_ = 0;
}
#endif

}  // namespace aircannect
