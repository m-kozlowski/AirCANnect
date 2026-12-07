#include "oximetry_hub.h"

#include <string.h>

#include "board_oximetry.h"

namespace aircannect {

const char *oximetry_source_name(OximetrySource source) {
    switch (source) {
        case OximetrySource::None: return "none";
        case OximetrySource::Udp: return "udp";
        case OximetrySource::Ble: return "ble";
    }
    return "unknown";
}

void OximetryHub::set_enabled(bool enabled) {
    enabled_ = enabled;
    if (!enabled_) clear_source();
}

void OximetryHub::set_sample_observer(OximetrySampleObserver observer,
                                      void *context) {
    sample_observer_ = observer;
    sample_observer_context_ = context;
}

bool OximetryHub::ingest(const OximetrySample &sample,
                         uint32_t now_ms,
                         OximetryHubAction &actions) {
    actions = OximetryHubAction::None;
    if (!enabled_ || sample.source == OximetrySource::None) return false;
    if (archive_observer_) archive_observer_(archive_context_, sample);

    if (source_present_ && source_ != sample.source) return false;
    if (!source_present_ && sample.source != OximetrySource::Ble &&
        !sample.valid && sample.spo2 < 0 && sample.pulse_bpm < 0) {
        return false;
    }

    source_present_ = true;
    source_ = sample.source;
    const uint32_t observed_ms = sample.observed_ms
        ? sample.observed_ms
        : now_ms;
    last_source_ms_ = observed_ms;
    strncpy(source_detail_, sample.detail, sizeof(source_detail_) - 1);
    source_detail_[sizeof(source_detail_) - 1] = 0;

    reading_.spo2 = sample.spo2;
    reading_.pulse_bpm = sample.pulse_bpm;
    reading_.pi_percent = sample.contact_known && !sample.contact_present ? -1 : sample.pi_percent;
    reading_.valid = sample.valid;
    reading_.contact_known = sample.contact_known;
    reading_.contact_present = sample.contact_present;
    reading_.timestamp_ms = observed_ms;

    if (sample_observer_) {
        OximetrySample accepted = sample;
        accepted.observed_ms = observed_ms;
        sample_observer_(sample_observer_context_, accepted);
    }

    if (sample.source != OximetrySource::Ble || sample.valid || sample.contact_present ||
        sample.spo2 >= 0 || sample.pulse_bpm >= 0) {
        ble_invalid_since_ms_ = 0;
        return true;
    }

    if (!ble_invalid_since_ms_) ble_invalid_since_ms_ = now_ms;
    if (static_cast<int32_t>(now_ms - ble_invalid_since_ms_) >=
        static_cast<int32_t>(AC_OXIMETRY_SENSOR_INVALID_DISCONNECT_MS)) {
        actions = OximetryHubAction::DisconnectBleSensor;
        ble_invalid_since_ms_ = now_ms;
    }
    return true;
}

OximetryHubAction OximetryHub::poll(uint32_t now_ms) {
    if (!enabled_ || !source_present_ || source_alive(now_ms)) {
        return OximetryHubAction::None;
    }

    const bool disconnect_ble = source_ == OximetrySource::Ble;
    clear_source();
    return OximetryHubAction::SourceBecameStale |
           (disconnect_ble ? OximetryHubAction::DisconnectBleSensor
                           : OximetryHubAction::None);
}

void OximetryHub::source_disconnected(OximetrySource source) {
    if (source_present_ && source_ == source) clear_source();
}

OximetryHubSnapshot OximetryHub::snapshot(uint32_t now_ms) const {
    OximetryHubSnapshot out;
    out.enabled = enabled_;
    out.source_present = source_present_;
    out.source_fresh = sample_fresh(now_ms);
    out.source = source_;
    out.reading = reading_;
    out.last_source_age_ms = source_present_ ? now_ms - last_source_ms_ : 0;
    strncpy(out.source_detail, source_detail_, sizeof(out.source_detail) - 1);
    out.source_detail[sizeof(out.source_detail) - 1] = 0;
    return out;
}

void OximetryHub::clear_source() {
    source_present_ = false;
    source_ = OximetrySource::None;
    reading_ = OximetryReading{};
    source_detail_[0] = 0;
    last_source_ms_ = 0;
    ble_invalid_since_ms_ = 0;
}

bool OximetryHub::source_alive(uint32_t now_ms) const {
    const uint32_t timeout =
        source_ == OximetrySource::Ble
            ? AC_OXIMETRY_SENSOR_NOTIFY_TIMEOUT_MS
            : AC_OXIMETRY_SOURCE_TIMEOUT_MS;
    return static_cast<int32_t>(now_ms - last_source_ms_) <
           static_cast<int32_t>(timeout);
}

bool OximetryHub::sample_fresh(uint32_t now_ms) const {
    return source_present_ &&
           static_cast<int32_t>(now_ms - last_source_ms_) <
               static_cast<int32_t>(AC_OXIMETRY_SAMPLE_STALE_MS);
}

}  // namespace aircannect
