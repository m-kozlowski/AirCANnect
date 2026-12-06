#pragma once

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <functional>
#include <iterator>
#include <memory>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "board_oximetry.h"
#include "large_allocator.h"
#include "oximetry_archive.h"
#include "report_calendar_days.h"
#include "ring_bin_layout.h"

namespace aircannect {

struct ReportOximetryPlanes;

struct ReportOximetryDevices {
    struct Entry {
        char source[33], serial[33], device[33];
    };
    std::vector<Entry, LargeAllocator<Entry>> entries;

    // A configured device ID wins over an alias; conflicting aliases select nothing.
    std::string_view selected(std::string_view preference) const;
};

struct ReportRecordingDays {
    ReportCalendarDays days;
    struct Range {
        int64_t start, end, latest_end;
        size_t first, past;
        uint16_t exceptional;
    };
    std::vector<Range, LargeAllocator<Range>> ranges;
    bool has_exceptions = false;
};

struct ReportOximetryRecording : OximetryCsv::Header {
    char source[33]{};
    char device[33]{}; // Resolved when the catalog is published.
    char short_serial[5]{}; // Four decimal digits from the resolved device serial, never its address.
    char id[37]{};
    int64_t start_ms = 0, wall_s = 0, local_start_s = 0, observation_ms = 0;
    uint32_t samples = 0, interval_s = 0;
    RingBinLayout bin;
    uint64_t csv_bytes = 0;
    int64_t csv_end_ms = 0;
    uint64_t modified = 0;
    uint32_t missing_csv_scan = 0; // Last directory scan that did not see the derived CSV.
    bool listed = false;
    bool export_clock_known = false;
    bool identity_conflict = false;
    char day[9]{};
    int64_t noon_s = 0, next_noon_s = 0;
    std::shared_ptr<const ReportOximetryPlanes> planes;
    uint32_t last_track_warning = 0;
    bool invalid_tracks = false;

    std::string path() const;
    std::string_view directory_day() const { return {csv_bytes ? id + 5 : id, 8}; }
    bool exceptional_slice(SleepDayId slice) const {
        if (directory_day() == day) return false;
        SleepDayId following;
        char text[9]{};
        return !SleepDayId::from_epoch_days(slice.epoch_days() + 1, following) ||
               !following.format_yyyymmdd(text, sizeof(text)) || directory_day() != text;
    }
    bool needs_tracks() const { return !planes && !invalid_tracks; }
    auto key() const { return std::make_pair(std::string_view(source), std::string_view(id)); }
    bool same_samples(const ReportOximetryRecording &r) const {
        return key() == r.key() && start_ms == r.start_ms && size() == r.size() &&
               modified == r.modified;
    }
    bool same_track(const ReportOximetryRecording &r) const {
        return same_samples(r) && noon_s == r.noon_s && next_noon_s == r.next_noon_s;
    }
    uint64_t data_end() const { return csv_bytes ? csv_bytes : bin.offset(samples); }
    uint64_t size() const { return csv_bytes ? csv_bytes : data_end() + bin.footer(); }
    int64_t end_ms() const {
        return csv_bytes ? csv_end_ms : start_ms + int64_t(samples) * interval_s * 1000;
    }
    int64_t report_end_ms() const {
        return csv_bytes ? csv_end_ms - 1 + AC_OXIMETRY_SAMPLE_STALE_MS : end_ms();
    }
    bool overlaps(const ReportOximetryRecording &other) const {
        return start_ms < other.end_ms() && other.start_ms < end_ms();
    }
};

struct ReportOximetryExportDay {
    using Row = std::shared_ptr<const ReportOximetryRecording>;
    std::vector<Row, LargeAllocator<Row>> rows;
    char sweep_day[9]{};
};

// Snapshots share blocks. All public iteration is read-only, including on a
// working catalog: looking up a record must never detach it.
class OximetryDeviceIdentity;

class ReportOximetryCatalog {
    using Row = ReportOximetryRecording;
    using Block = std::vector<Row, LargeAllocator<Row>>;
    using BlockPtr = std::shared_ptr<Block>;
    static constexpr size_t BlockRows = 16;
    struct Bounds {
        ReportCalendarDays days;
        int64_t start = INT64_MAX, end = INT64_MIN;
        uint16_t exceptional = 0;
    };
    struct Slot {
        size_t first;
        BlockPtr data;
        std::shared_ptr<const Bounds> bounds;
        uint16_t identity_rows = 0;
        uint32_t track_mask = 0; // Bit 16 means the lower 16 bits are known.
    };
    friend void resolve_oximetry_devices(ReportOximetryCatalog &, const OximetryDeviceIdentity &);

    template<class Owner> class Cursor {
    public:
        using iterator_category = std::random_access_iterator_tag;
        using difference_type = std::ptrdiff_t;
        using value_type = Row;
        using pointer = std::conditional_t<std::is_const_v<Owner>, const Row *, Row *>;
        using reference = decltype(*std::declval<pointer>());

        Cursor() = default;
        Cursor(Owner &owner, difference_type i) : owner_(&owner), i_(i) {}

        reference operator*() const { return owner_->row(i_); }
        pointer operator->() const { return &**this; }
        reference operator[](difference_type n) const { return *(*this + n); }

        Cursor &operator++() { ++i_; return *this; }
        Cursor &operator--() { --i_; return *this; }
        Cursor operator++(int) { auto prev = *this; ++*this; return prev; }
        Cursor operator--(int) { auto prev = *this; --*this; return prev; }
        Cursor &operator+=(difference_type n) { i_ += n; return *this; }
        Cursor &operator-=(difference_type n) { i_ -= n; return *this; }
        friend Cursor operator+(Cursor p, difference_type n) { return p += n; }
        friend Cursor operator+(difference_type n, Cursor p) { return p += n; }
        friend Cursor operator-(Cursor p, difference_type n) { return p -= n; }
        friend difference_type operator-(Cursor a, Cursor b) { return a.i_ - b.i_; }

        friend bool operator==(Cursor a, Cursor b) { return a.owner_ == b.owner_ && a.i_ == b.i_; }
        friend bool operator!=(Cursor a, Cursor b) { return !(a == b); }
        friend bool operator<(Cursor a, Cursor b) { return a.i_ < b.i_; }
        friend bool operator>(Cursor a, Cursor b) { return b < a; }
        friend bool operator<=(Cursor a, Cursor b) { return !(b < a); }
        friend bool operator>=(Cursor a, Cursor b) { return !(a < b); }

    private:
        Owner *owner_ = nullptr;
        difference_type i_ = 0;
    };

public:
    using const_iterator = Cursor<const ReportOximetryCatalog>;
    size_t size() const { return size_; }
    bool empty() const { return size_ == 0; }
    const Row &operator[](size_t i) const { return row(i); }
    const Row &front() const { return row(0); }
    const Row &back() const { return row(size_ - 1); }
    const_iterator begin() const { return {*this, 0}; }
    const_iterator end() const { return {*this, static_cast<std::ptrdiff_t>(size_)}; }

    // A pending SD read pins its row's block, not all recordings.
    std::shared_ptr<const Row> lease(const_iterator it) const {
        if (it == end()) return {};
        const auto &block = blocks_[page(it - begin())].data;
        return {block, &*it};
    }

    auto stem_range(std::string_view source, std::string_view prefix = {}) const {
        const auto key = std::make_pair(source, prefix);
        const auto first = std::lower_bound(begin(), end(), key,
            [](const Row &r, const auto &wanted) { return r.key() < wanted; });
        const auto past = std::upper_bound(first, end(), key, [&](const auto &wanted, const Row &r) {
            return wanted < std::make_pair(std::string_view(r.source),
                                           std::string_view(r.id).substr(0, prefix.size()));
        });
        return std::make_pair(first, past);
    }

    // Built after the scan assigns final row positions and civil noon windows.
    // Updating track availability does not change either.
    void index_recording_days();
    const ReportRecordingDays *recording_days() const { return days_.get(); }
    const auto &devices() const { return devices_; }
    ReportOximetryExportDay export_day(std::string_view preference, std::string_view day = {},
                                       std::string_view after = {}) const;

    // OXI-only reads name a day. CPAP reads use the stored UTC interval.
    struct DayPage {
        SleepDayId day;
        char directory[9], following[9];
        int64_t start, end;
    };
    using PageVisitor = std::function<void(const DayPage &)>;
    struct ReadDays {
        int64_t first, last;
        bool partial;
    };
    // The widest captured CPAP window (2026-06-12) was 24h02m34s.
    // Allow four local noon days for zone differences, DST and late sessions.
    static constexpr int MaxCpapDays = 4;
    static ReadDays read_days(SleepDayId night, int64_t start = 0, int64_t end = 0);
    void visit_day_pages(ReadDays days, const PageVisitor &visit) const;

    template<class Visitor>
    void visit_page(const DayPage &page, Visitor visit) const {
        for (auto source = begin(); source != end(); source = stem_range(source->source).second) {
            for (const char *directory : {page.directory, page.following}) {
                if (!*directory) continue;
                const std::string live = std::string("live-") + directory;
                for (std::string_view prefix : {std::string_view(directory), std::string_view(live)}) {
                    const auto range = stem_range(source->source, prefix);
                    for (auto it = range.first; it != range.second; ++it)
                        if (!strcmp(it->day, page.directory)) visit(size_t(it - begin()), *it);
                }
            }
        }

        if (!days_ || !days_->has_exceptions) return;
        visit_ranges(page.start, page.end, true, [&](size_t i, const auto &r) {
            if (!strcmp(r.day, page.directory)) visit(i, r);
        });
    }

    template<class Visitor>
    void visit_window(int64_t start, int64_t end, Visitor visitor) const {
        visit_ranges(start, end, false, visitor);
    }

private:
    template<class Visitor>
    void visit_ranges(int64_t start, int64_t end, bool exceptions_only, Visitor visitor) const {
        if (start >= end) return;
        const auto inspect = [&](size_t i) {
            const auto &r = row(i);
            if (r.start_ms < end && r.report_end_ms() > start) visitor(i, r);
        };
        if (!days_) {
            for (size_t i = 0; i < size_; ++i) inspect(i);
            return;
        }
        const auto &ranges = days_->ranges;
        auto it = std::upper_bound(ranges.begin(), ranges.end(), start,
            [](int64_t t, const auto &range) { return t < range.latest_end; });
        for (; it != ranges.end() && it->start < end; ++it) {
            if (it->end <= start) continue;
            if (!exceptions_only) {
                for (size_t i = it->first; i < it->past; ++i) inspect(i);
            } else {
                for (auto bits = it->exceptional; bits; bits &= bits - 1)
                    inspect(it->first + __builtin_ctz(bits));
            }
        }
    }

public:
    const_iterator find_slice(std::string_view source, std::string_view id, int64_t noon) const {
        const auto key = std::make_pair(std::make_pair(source, id), noon);
        const auto it = std::lower_bound(begin(), end(), key,
            [](const Row &r, const auto &target) { return std::make_pair(r.key(), r.noon_s) < target; });

        return it != end() && it->key() == key.first && it->noon_s == noon ? it : end();
    }

    std::shared_ptr<ReportOximetryCatalog> fork() const {
        return std::allocate_shared<ReportOximetryCatalog>(LargeAllocator<ReportOximetryCatalog>(), *this);
    }
    Row &edit(size_t i) {
        const auto p = page(i);
        return writable(p)[i - blocks_[p].first];
    }

    // Replace sorted rows of a scoped scan without moving any unrelated page.
    void insert_sorted(const Row &r);
    void erase_rows(size_t first, size_t past);
    size_t next_unprepared(size_t first);

    template<class... Args> Row &emplace_back(Args&&... args) {
        if (blocks_.empty() || blocks_.back().data->size() == BlockRows) {
            auto page = std::allocate_shared<Block>(LargeAllocator<Block>());
            page->emplace_back(std::forward<Args>(args)...);
            blocks_.push_back({size_, std::move(page), {}});
        } else {
            blocks_.back().bounds.reset();
            writable(blocks_.size() - 1).emplace_back(std::forward<Args>(args)...);
        }
        ++size_;
        return blocks_.back().data->back();
    }
    void push_back(const Row &r) { emplace_back(r); }

    template<class Less> void sort(Less less) {
        for (size_t i = 0; i < blocks_.size(); ++i) {
            blocks_[i].bounds.reset();
            writable(i);
        }
        using Iter = Cursor<ReportOximetryCatalog>;
        std::sort(Iter(*this, 0), Iter(*this, size_), less);
    }

private:
    Block &writable(size_t page) {
        blocks_[page].identity_rows = 0;
        blocks_[page].track_mask = 0;
        auto &block = blocks_[page].data;
        if (block.use_count() != 1)
            block = std::allocate_shared<Block>(LargeAllocator<Block>(), *block);
        return *block;
    }
    size_t page(size_t i) const {
        const auto end = std::upper_bound(blocks_.begin(), blocks_.end(), i,
            [](size_t index, const Slot &slot) { return index < slot.first; });
        return size_t(end - blocks_.begin() - 1);
    }
    void rebase(size_t p);
    Row &row(size_t i) {
        const auto &slot = blocks_[page(i)];
        return (*slot.data)[i - slot.first];
    }
    const Row &row(size_t i) const {
        const auto &slot = blocks_[page(i)];
        return (*slot.data)[i - slot.first];
    }

    std::vector<Slot, LargeAllocator<Slot>> blocks_;
    size_t size_ = 0;
    std::shared_ptr<const ReportRecordingDays> days_;
    std::shared_ptr<const ReportOximetryDevices> devices_;
};


}  // namespace aircannect
