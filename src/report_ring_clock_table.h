#pragma once

#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "large_allocator.h"
#include "large_byte_buffer.h"
#include "report_calendar_days.h"

namespace aircannect {

struct ReportOximetryRecording;
class OximetryDeviceIdentity;

// One ring on one mounted card. Keep offsets and the earliest listing per
// recording, not the JSON documents or a copy of every historical FileList.
class ReportRingClockTable {
public:
    explicit ReportRingClockTable(std::string_view source);
    std::string_view source() const { return source_; }
    void read(std::string_view file, const uint8_t *bytes, size_t length);
    void append(ReportRingClockTable &addition);
    void listed_days(ReportCalendarDays &days) const;
    int64_t changed_projection(const ReportRingClockTable &previous, ReportCalendarDays &listed) const;
    int64_t earliest() const { return by_time_.empty() ? INT64_MAX : by_time_.begin()->first; }
    // A prepared part is bounded by the input batch. Only compact identity
    // votes and month bounds are kept when the part is evicted.
    struct Bounds {
        uint64_t first_id = UINT64_MAX, last_id = 0;
        int64_t latest = 0, latest_wall = INT64_MIN;
        void include(const Bounds &other);
        bool might_resolve(const ReportOximetryRecording &r) const;
    };
    Bounds bounds() const;
    void add_identity(const ReportRingClockTable &part);
    bool subtract_identity(const ReportRingClockTable &part);
    bool serial_confirmed() const { return serial_known_; }
    void set_serial_confirmed(bool confirmed) { serial_known_ = confirmed; }
    void identify(ReportOximetryRecording &r) const;
    bool consider(ReportOximetryRecording &r, bool wins_equal_time = false) const;
    std::shared_ptr<const LargeByteBuffer> encode(uint64_t witness, uint32_t files) const;
    bool open(const LargeByteBuffer &bytes, uint64_t &witness, uint32_t &files);
    bool open_identity(const uint8_t *bytes, size_t length);
    void contribute_identity(OximetryDeviceIdentity &identity) const;
    static void resolve(const ReportRingClockTable *table, ReportOximetryRecording &recording);

private:
    struct Observation {
        int64_t utc = 0, delta = 0;
    };
    template <class Key, class Value>
    using Map = std::map<Key, Value, std::less<>, LargeAllocator<std::pair<const Key, Value>>>;

    struct File {
        int64_t delta;
        uint32_t name, peer;
    };
    using Name = std::basic_string<char, std::char_traits<char>, LargeAllocator<char>>;
    struct Peer { char address[18]; uint32_t files; };
    using Times = std::multimap<int64_t, File, std::less<>,
        LargeAllocator<std::pair<const int64_t, File>>>;
    void insert_file(int64_t utc, int64_t delta, std::string_view file, const char *address);
    static const char *serial(const char *source, bool confirmed);

    char source_[33]{};
    std::vector<Name, LargeAllocator<Name>> names_;
    std::vector<Peer, LargeAllocator<Peer>> peers_;
    Times by_time_;
    Map<uint64_t, Observation> first_listing_;
    bool serial_known_ = false;
};

}  // namespace aircannect
