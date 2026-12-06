#pragma once

#include "large_byte_buffer.h"
#include "report_oximetry_catalog.h"

namespace aircannect {

// Offsets are relative to the file, so a reader can fetch the directory
// and only the rows/references of a requested day. No pointers on disk.
class ReportOximetryMonth {
public:
    static constexpr size_t HeaderBytes = 8 + 31 * 12;
    static constexpr size_t RowBytes = 218;
    struct Range { uint32_t first, past_rows, past; };
    struct SerialCount { char serial[33]{}; uint32_t files = 0; };
    using Serials = std::vector<SerialCount, LargeAllocator<SerialCount>>;

    // Reserve HeaderBytes, append each day's rows then references, and
    // install the header before publishing the completed staged file.
    bool start(unsigned year, unsigned month);
    bool append(const ReportOximetryRecording &row, uint8_t (&bytes)[RowBytes]);
    size_t append_reference(unsigned day, std::string_view id, uint8_t (&bytes)[37]);
    std::shared_ptr<const LargeByteBuffer> header() const;
    uint32_t present() const { return present_; }
    uint32_t visible() const { return visible_; }
    bool previous_day() const { return previous_day_; }
    const Serials &live_serials() const { return live_serials_; }
    uint32_t directories() const { return directories_; }
    uint32_t ring_days() const { return ring_days_; }
    uint32_t unlisted_days() const { return unlisted_days_; }
    int64_t latest_unlisted() const { return latest_unlisted_; }
    bool open(unsigned year, unsigned month, const uint8_t *header, size_t length, uint64_t file_size);
    Range day(unsigned day) const { return ranges_.at(day - 1); }

    static bool decode_row(std::string_view source, const uint8_t *bytes, size_t length,
                           ReportOximetryRecording &out);
    static bool same_row(const ReportOximetryRecording &left, const ReportOximetryRecording &right);
    // Returns the number of bytes consumed, or zero for an invalid entry.
    static size_t read_reference(std::string_view source, unsigned day, const uint8_t *bytes,
                                 size_t length, std::string_view &id);

private:
    bool extend(unsigned day, size_t size, bool reference);
    unsigned year_ = 0, month_ = 0, last_ = 0;
    uint32_t present_ = 0, visible_ = 0;
    uint32_t directories_ = 0, ring_days_ = 0, unlisted_days_ = 0;
    int64_t latest_unlisted_ = 0;
    Serials live_serials_;
    bool previous_day_ = false;
    std::array<Range, 31> ranges_{};
};

// Presence is about source bytes. Visibility is about resolved noon days.
// In particular, a recording on March 1 can make February 28 visible
// without an exceptional reference or a February file.
struct ReportOximetryMonthRef {
    uint32_t present = 0, visible = 0;
    bool previous_day = false;
    uint8_t slot = 0;
    uint64_t version = 0, listing_witness = 0, shallow = 0;
    uint32_t directories = 0;
    uint32_t conversion_due = 0, ring_days = 0, unlisted_days = 0;
    int64_t latest_unlisted = 0;
    ReportOximetryMonth::Serials live_serials;
};

struct ReportOximetryYear {
    static constexpr size_t MonthBytes = 60, SerialBytes = 36;
    static constexpr size_t WireBytes = 8 + 12 * MonthBytes;
    unsigned year = 0;
    std::array<ReportOximetryMonthRef, 12> months{};
    bool open(unsigned expected, const LargeByteBuffer &bytes);
    std::shared_ptr<const LargeByteBuffer> encode() const;
    void add_visible_days(ReportCalendarDays &calendar) const;
};

}  // namespace aircannect
