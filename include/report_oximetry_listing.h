#pragma once

#include <functional>
#include "report_calendar_days.h"
#include "report_source_change.h"
#include "storage_scan_port.h"

namespace aircannect {

// Walk the existing source/YYYYMMDD layout. A batch owns the path strings
// borrowed by its entries and covers at most one source month.
class ReportOximetryListing {
public:
    enum class Result { Busy, Progress, Batch, ClocksVerified, End, Failed };
    using Snapshot = std::shared_ptr<const StorageScanSnapshot>;
    // Only a successful listing of all physical day directories in this
    // month is authority to replace its page, including confirmed removals.
    class Month {
    public:
        std::string_view source() const { return source_; }
        SleepDayId date() const { return date_; }
        const Snapshot &files() const { return files_; }
        uint64_t witness(uint64_t projection_evidence) const;
        uint64_t shallow() const { return shallow_; }
        bool single_day() const { return single_day_; }
    private:
        friend class ReportOximetryListing;
        std::string source_;
        SleepDayId date_;
        Snapshot files_;
        uint64_t shallow_ = 0;
        bool single_day_ = false;
    };
    const Month &completed_month() const { return month_; }
    void start(const ReportOximetryChange &scope);
    // A closed original invalidates its physical directory, not its siblings.
    bool start_day(std::string_view source, SleepDayId date);
    // The paged archive verifies clocks before walking recording months.
    void recordings_only() { skip_clock_tree_ = true; }
    void start_clock_year(std::string_view source, unsigned year, bool present);
    static unsigned clock_year(std::string_view path);
    SleepDayId selecting_month() const { return step_ == Step::SelectMonth ? next_day_ : SleepDayId{}; }
    const std::string &clock_group() const { return clock_group_; }
    unsigned clock_part() const { return clock_part_; }
    using Verified = std::function<bool(SleepDayId, uint64_t)>;
    using ClockVerified = std::function<bool(const std::string &, uint64_t)>;
    void skip_verified(Verified verified) { verified_ = std::move(verified); }
    void verify_clocks(ClockVerified verified) { verify_clocks_ = std::move(verified); }
    void verify_previous_month(SleepDayId first) { previous_.set(first, true); }
    Result next(StorageScanPort &port, uint32_t generation, OperationTicket &ticket,
                Snapshot &batch, size_t &first, size_t &past);

private:
    struct Dates;
    enum class Step { Sources, SelectSource, Days, SelectMonth, Month,
                      ClockDirectory, ClockEntries, Exact, End };
    struct Frame { Snapshot directory; size_t cursor; std::string path; unsigned part = 0; bool skip = false; };

    Step step_ = Step::End;
    std::string path_, source_, exact_day_, exact_clock_;
    std::string clock_group_;
    unsigned clock_part_ = 0;
    unsigned clock_year_ = 0;
    bool skip_clock_tree_ = false;
    Verified verified_;
    ClockVerified verify_clocks_;
    ReportCalendarDays previous_;
    Snapshot sources_;
    size_t source_index_ = 0;
    std::shared_ptr<Dates> dates_;
    SleepDayId next_day_;
    Month month_;
    std::shared_ptr<StorageScanChildren> children_;
    std::vector<Frame, LargeAllocator<Frame>> clocks_;
};

}  // namespace aircannect
