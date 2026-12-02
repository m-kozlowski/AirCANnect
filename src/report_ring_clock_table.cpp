#include "report_ring_clock_table.h"

#include <algorithm>
#include <charconv>
#include <cstring>

#include "large_json_allocator.h"
#include "report_oximetry.h"

namespace aircannect {
namespace {

uint64_t recording_number(std::string_view name) {
    uint64_t number = 0;
    if (name.size() != 14) return 0;
    const auto end = name.data() + name.size();
    const auto parsed = std::from_chars(name.data(), end, number);
    return parsed.ec == std::errc{} && parsed.ptr == end ? number : 0;
}

}  // namespace

ReportRingClockTable::ReportRingClockTable(std::string_view source) {
    source.copy(source_, sizeof(source_) - 1);
}

void ReportRingClockTable::read(const uint8_t *bytes, size_t length) {
    LargeJsonAllocator allocator;
    JsonDocument doc(&allocator);
    const auto err = deserializeJson(doc, bytes, length);
    if (err == DeserializationError::NoMemory) throw std::bad_alloc();
    const JsonString names = doc["FileList"].as<JsonString>();
    const int64_t utc = doc["utc_ms"], delta = doc["ring_minus_utc_s"];
    if (err || names.isNull() || !doc["utc_ms"].is<int64_t>() || !doc["ring_minus_utc_s"].is<int64_t>() ||
        utc < 1704067200000LL || utc > 4102444800000LL || delta < -3155760000LL || delta > 3155760000LL) {
        return;
    }

    by_time_.emplace(utc, delta);
    const char *peer = doc["ble"] | "";
    if (strlen(peer) == 17 && strspn(peer, "0123456789abcdefABCDEF:") == 17) strcpy(peer_, peer);
    serial_known_ |= source() == (doc["serial"] | "");

    std::string_view list(names.c_str(), names.size());
    while (!list.empty()) {
        const auto comma = list.find(',');
        if (const auto id = recording_number(list.substr(0, comma))) {
            auto [it, inserted] = first_listing_.emplace(id, Observation{utc, delta});
            if (!inserted && utc < it->second.utc) it->second = {utc, delta};
        }
        if (comma == list.npos) break;
        list.remove_prefix(comma + 1);
    }
}

void ReportRingClockTable::append(ReportRingClockTable &addition) {
    // A retry can deliver the same append again. A foreign file may also
    // have the same timestamp but a different offset; retain both in order.
    for (auto it = addition.by_time_.begin(); it != addition.by_time_.end();) {
        const auto current = it++;
        const auto range = by_time_.equal_range(current->first);
        const auto duplicate = std::find(range.first, range.second, *current);
        if (duplicate == range.second) by_time_.insert(addition.by_time_.extract(current));
    }
    first_listing_.merge(addition.first_listing_);
    for (const auto &[id, observation] : addition.first_listing_) {
        auto &old = first_listing_.find(id)->second;
        if (observation.utc < old.utc) old = observation;
    }
    if (addition.peer_[0]) strcpy(peer_, addition.peer_);
    serial_known_ |= addition.serial_known_;
}

void ReportRingClockTable::resolve(const ReportRingClockTable *table, ReportOximetryRecording &r) {
    const std::string_view source(r.source);
    const bool ambiguous = source.size() == 12 && source.find_first_not_of("0123456789abcdefABCDEF") == source.npos;
    strcpy(r.serial, !ambiguous || (table && table->serial_known_) ? r.source : "");
    strcpy(r.peer, table ? table->peer_ : "");
    r.start_ms = r.local_start_s * 1000;
    r.observation_ms = 0;
    r.listed = false;
    if (!table) return;

    const auto listed = table->first_listing_.find(recording_number(r.id));
    if (listed != table->first_listing_.end()) {
        r.listed = true;
        r.observation_ms = listed->second.utc;
        r.start_ms = (r.wall_s - listed->second.delta) * 1000;
        return;
    }

    const auto first = table->by_time_.lower_bound((r.local_start_s + 1) * 1000);
    for (auto it = first; it != table->by_time_.end(); ++it) {
        if (r.wall_s - it->second >= it->first / 1000) continue;
        r.observation_ms = it->first;
        r.start_ms = (r.wall_s - it->second) * 1000;
        break;
    }
}

}  // namespace aircannect
