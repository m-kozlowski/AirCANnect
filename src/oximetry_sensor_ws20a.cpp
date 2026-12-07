#include "ble_sensor_protocols.h"

#if AC_OXIMETRY_BLE_ENABLED
#include <algorithm>
#include <cstring>
#include <numeric>
#include <strings.h>

#include "oximetry_codec.h"

namespace aircannect {

bool BleSensorProtocolEngine::ws20a_name(const char *name) {
    return name && (!strncasecmp(name, "WS20", 4) || !strncasecmp(name, "ACCARE", 6));
}

bool BleSensorProtocolEngine::subscribe_ws20a() {
    auto *write_service = client_->getService(NimBLEUUID("FFE5"));
    if (!write_service) return false;

    auto *write = write_service->getCharacteristic(NimBLEUUID("FFE9"));
    if (!write || !(write->canWrite() || write->canWriteNoResponse())) return false;

    auto *service = client_->getService(NimBLEUUID("FFE0"));
    auto *rx = service ? service->getCharacteristic(NimBLEUUID("FFE4")) : nullptr;
    if (!rx) rx = write_service->getCharacteristic(NimBLEUUID("FFE4"));
    if (!rx || !(rx->canNotify() || rx->canIndicate())) return false;

    const auto notify = [](NimBLERemoteCharacteristic *ch, uint8_t *p, size_t n, bool) {
        if (auto *engine = active_.load(std::memory_order_acquire)) {
            engine->enqueue_notification(ActiveProtocol::Ws20a, ch, p, n);
        }
    };
    if (!rx->subscribe(rx->canNotify(), notify)) return false;

    notify_characteristic_.store(rx, std::memory_order_release);
    static constexpr uint8_t StartMeasurement[] = {0xfe, 0x5a, 6, 0x12, 0, 0x18};
    return write->writeValue(StartMeasurement, sizeof(StartMeasurement), write->canWrite());
}

void BleSensorProtocolEngine::ws20a_notify(const uint8_t *data, size_t len) {
    while (len) {
        const size_t count = std::min(len, sizeof(ws20a_rx_) - ws20a_used_);
        memcpy(ws20a_rx_ + ws20a_used_, data, count);
        ws20a_used_ += count;
        data += count;
        len -= count;

        size_t pos = 0;
        while (pos < ws20a_used_) {
            const uint8_t *frame = ws20a_rx_ + pos;
            const size_t available = ws20a_used_ - pos;
            if (frame[0] != 0xfe || (available >= 2 && frame[1] != 0x5a)) {
                ++pos;
                continue;
            }
            if (available < 3) break;

            const size_t size = frame[2];
            if (size < 5) {
                ++pos;
                continue;
            }
            if (available < size) break;

            const uint8_t sum = std::accumulate(frame + 2, frame + size - 1, uint8_t{0});
            if (sum != frame[size - 1]) {
                ++pos;
                continue;
            }
            pos += size;

            if (frame[3] != 0x10 || size < 20) continue;
            const uint16_t pulse = (frame[4] << 8) | frame[5];
            const uint8_t spo2 = frame[6];
            const uint16_t pi = (frame[7] << 8) | frame[8];

            const bool valid = spo2 >= 50 && spo2 <= 100 && pulse >= 25 && pulse <= 250;
            const float pi_percent = valid && pi != UINT16_MAX ? pi / 1000.0f : -1.0f;

            emit_sample(valid ? spo2 : PLX_SFLOAT_NAN,
                        valid ? pulse : PLX_SFLOAT_NAN,
                        !valid, false, false, false, pi_percent);
        }

        ws20a_used_ -= pos;
        if (pos && ws20a_used_) memmove(ws20a_rx_, ws20a_rx_ + pos, ws20a_used_);
    }
}

}  // namespace aircannect
#endif
