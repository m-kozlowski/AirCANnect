#pragma once

#include "report_oximetry_pages.h"

namespace aircannect {

// Reads one source at a pinned publication. Ordinary slices are in D or
// D+1. Follow only the exceptional IDs named by the D page.
class ReportOximetryDayReader final : private ReportOximetryPages::Visitor {
public:
    ReportOximetryDayReader(StorageReadPort &reads, StorageAtomicWritePort &writes)
        : local_(reads, writes), foreign_(reads, writes) {}
    enum class State { Idle, Select, Start, Read, Done, Failed };
    enum class Scope { SleepDay, Directory };
    bool start(const ReportOximetryPages &source, SleepDayId day, Scope scope = Scope::SleepDay);
    bool poll();
    void reset();
    State state() const { return state_; }
    std::shared_ptr<ReportOximetryCatalog> take();

private:
    bool recording(const ReportOximetryRecording &row) override;
    bool reference(std::string_view id) override;
    bool pause_references() const override;
    void finish(State state);

    ReportOximetryPages local_, foreign_;
    State state_ = State::Idle;
    State local_resume_ = State::Idle;
    SleepDayId day_, directory_;
    char name_[9]{};
    struct Ref { char id[37]; SleepDayId directory; bool found; };
    static constexpr size_t Batch = 16;
    std::array<Ref, Batch> refs_{};
    size_t count_ = 0;
    bool following_ = false, foreign_read_ = false;
    Scope scope_ = Scope::SleepDay;
    std::shared_ptr<ReportOximetryCatalog> result_;
};

}  // namespace aircannect
