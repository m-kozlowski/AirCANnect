#pragma once

#include "report_oximetry_pages.h"

namespace aircannect {

// Replace a closed original or the result of a verified source month
// listing. Exceptional target months share the same head commit.
class ReportOximetryRecordingUpdate final : private ReportOximetryPages::Visitor {
public:
    ReportOximetryRecordingUpdate(StorageReadPort &reads, StorageAtomicWritePort &writes)
        : reader_(reads, writes) {}
    ~ReportOximetryRecordingUpdate() { cancel(); }
    enum class State { Idle, InspectYear, NeedRows, Inspect, Month, LoadMonth, Day, AddRows,
                       Copy, AddRefs, Seal, Staged, Commit, Done, Failed };
    bool start(ReportOximetryPages &source, StorageRangeWritePort &ranges,
               std::string_view id, std::shared_ptr<const ReportOximetryCatalog> slices);
    bool check_month(ReportOximetryPages &source, StorageRangeWritePort &ranges,
                     SleepDayId date, uint64_t witness, uint64_t shallow = 0);
    bool check_day(ReportOximetryPages &source, StorageRangeWritePort &ranges, SleepDayId date);
    bool supply_month(std::shared_ptr<const ReportOximetryCatalog> rows);
    bool poll();
    void cancel();
    State state() const { return state_; }
    bool changed() const { return changed_; }

private:
    bool recording(const ReportOximetryRecording &row) override;
    bool reference(std::string_view id) override;
    bool pause_references() const override;
    bool begin(ReportOximetryPages &source, StorageRangeWritePort &ranges, SleepDayId date);
    bool index_rows(std::shared_ptr<const ReportOximetryCatalog> rows);
    bool replaces(std::string_view id) const;
    bool note_slice(const ReportOximetryRecording &row, bool incoming);
    bool inspect_day();
    void finish(State next);

    ReportOximetryPages reader_;
    ReportOximetryPages *writer_ = nullptr;
    StorageRangeWritePort *ranges_ = nullptr;
    State state_ = State::Idle;
    std::shared_ptr<const ReportOximetryCatalog> slices_;
    std::string id_, month_prefix_;
    unsigned source_month_ = 0, source_day_ = 0, month_ = 0, day_ = 0;
    uint32_t days_ = 0, old_days_ = 0;
    std::array<unsigned, 31> changed_bins_{};
    uint32_t inspect_days_ = 0, incoming_days_ = 0;
    uint64_t witness_ = 0, verified_ = 0, shallow_ = 0, checked_shallow_ = 0;
    size_t matched_ = 0, incoming_ = 0, queued_ = 0;
    bool changed_ = false, drafting_ = false;
    // At most the months touched by this original; never the archive's
    // source months. The map value selects days with new exceptions.
    struct Affected { unsigned month; uint32_t refs; };
    std::vector<Affected, LargeAllocator<Affected>> affected_;
    size_t next_ = 0;
    // Index into this input month only. Keep the immutable rows in their
    // catalog (sorted by recording ID) for comparison with the old page.
    struct Incoming { unsigned date; size_t index; };
    std::vector<Incoming, LargeAllocator<Incoming>> rows_, refs_;
    size_t ref_ = 0;
    std::vector<ReportOximetryRecording, LargeAllocator<ReportOximetryRecording>> copy_rows_;
    using Id = std::array<char, 37>;
    std::vector<Id, LargeAllocator<Id>> copy_refs_;
};

}  // namespace aircannect
