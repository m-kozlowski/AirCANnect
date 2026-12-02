#pragma once

#include <map>
#include <string_view>

#include "large_allocator.h"

namespace aircannect {

struct ReportOximetryRecording;

// One ring on one mounted card. Keep offsets and the earliest listing per
// recording, not the JSON documents or a copy of every historical FileList.
class ReportRingClockTable {
public:
    explicit ReportRingClockTable(std::string_view source);
    std::string_view source() const { return source_; }
    void read(const uint8_t *bytes, size_t length);
    void append(ReportRingClockTable &addition);
    static void resolve(const ReportRingClockTable *table, ReportOximetryRecording &recording);

private:
    struct Observation {
        int64_t utc = 0, delta = 0;
    };
    template <class Key, class Value>
    using Map = std::map<Key, Value, std::less<>, LargeAllocator<std::pair<const Key, Value>>>;

    char source_[33]{};
    std::multimap<int64_t, int64_t, std::less<>,
        LargeAllocator<std::pair<const int64_t, int64_t>>> by_time_;
    Map<uint64_t, Observation> first_listing_;
    char peer_[18]{};
    bool serial_known_ = false;
};

}  // namespace aircannect
