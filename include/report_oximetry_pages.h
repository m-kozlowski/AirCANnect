#pragma once

#include "night_catalog_month.h"
#include "report_oximetry_month.h"
#include "storage_atomic_write_port.h"
#include "storage_bounded_file_loader.h"
#include "storage_range_write_port.h"

namespace aircannect {

// Single writer per source. Only head.bin publishes: month and year files
// in the other slot can be abandoned without touching a published month.
class ReportOximetryPages {
public:
    enum class State { Idle, Head, Ready, Year, Selected, DayHeader, Rows, Refs, DayReady,
                       Building, Flush, Tail, HeaderWrite, LeafWrite, YearWrite, Staged, HeadWrite, Failed };

    ReportOximetryPages(StorageReadPort &reads, StorageAtomicWritePort &writes);
    ~ReportOximetryPages();
    bool mount(std::string_view source, uint32_t generation);
    // Both cursors belong to the same worker; writer outlives the read.
    // A changed publication/media invalidates all borrowed slot paths.
    bool read_committed(const ReportOximetryPages &writer);
    bool current() const { return !publisher_ || publisher_->revision_ == borrowed_revision_; }
    std::string_view source() const { return std::string_view(root_).substr(root_.rfind('/') + 1); }
    void release();
    bool poll();
    State state() const { return state_; }

    // Load only the directory of the requested month. A referenced but
    // unreadable year is a failure, never an empty year.
    bool select(unsigned year, unsigned month);
    const ReportOximetryMonthRef *selected() const;
    unsigned next_year(unsigned after) const;
    const ReportOximetryYear *selected_year() const;

    // Visitors build a private result. It can be installed only at
    // DayReady, not after a partial read or cancellation.
    struct Visitor {
        virtual bool recording(const ReportOximetryRecording &row) = 0;
        virtual bool reference(std::string_view id) = 0;
        virtual bool pause_references() const { return false; }
    protected:
        ~Visitor() = default;
    };
    bool read_day(unsigned day, Visitor &visitor, bool references = true);

    bool begin_page(StorageRangeWritePort &ranges);
    OperationAdmission append(const ReportOximetryRecording &row);
    OperationAdmission append_reference(unsigned target_day, std::string_view id);
    bool finish_page(uint64_t verified_listing, uint64_t shallow = 0, uint32_t verify_csv = UINT32_MAX);

    // A group stages each affected month once, in ascending order. The
    // writer assembles dense months on SD in bounded pieces.
    bool commit();
    bool converted(unsigned day, uint64_t expected_version);
    struct Change { unsigned year, month; ReportOximetryMonthRef ref; };
    using Changes = std::vector<Change, LargeAllocator<Change>>;
    Changes take_changes() { return std::exchange(committed_, {}); }

private:
    std::string leaf_path() const;
    bool stage(StorageAtomicWriteCommand page, uint32_t days, uint64_t verified_listing);
    bool read_directory(const std::string &path, size_t limit, State phase);
    bool write_year();
    OperationAdmission reserve(size_t bytes);
    void submit_range(State phase, std::shared_ptr<const LargeByteBuffer> bytes);
    bool poll_range();
    bool install_leaf();
    bool poll_day();
    bool accept_range(const uint8_t *bytes, size_t length);
    void start_day_ranges();
    void fail();

    StorageReadPort &reads_;
    StorageAtomicWritePort &writes_;
    StorageBoundedFileLoader loader_;
    State state_ = State::Idle;
    std::string root_;
    uint32_t generation_ = 0;
    unsigned month_ = 0, last_ = 0;
    NightCatalogHead base_, draft_;
    ReportOximetryYear year_;
    Changes staged_, committed_;
    StorageAtomicWriteCommand write_;
    OperationTicket ticket_;
    uint64_t expected_ = 0;
    Visitor *visitor_ = nullptr;
    bool references_ = false, read_only_ = false;
    const ReportOximetryPages *publisher_ = nullptr;
    uint64_t revision_ = 0, borrowed_revision_ = 0;
    ReportOximetryMonth::Range range_{};
    ReportOximetryMonth directory_;
    bool directory_loaded_ = false;
    StorageReadCommand range_read_;
    StorageReadCompletion range_done_;
    unsigned day_ = 0;
    char directory_day_[9]{};
    uint32_t position_ = 0;
    StorageRangeWritePort *ranges_ = nullptr;
    ReportOximetryMonth building_;
    std::shared_ptr<LargeByteBuffer> chunk_;
    size_t used_ = 0;
    uint64_t flushed_ = 0, listing_ = 0, shallow_ = 0;
    uint32_t verify_csv_ = 0;
    StorageRangeWriteCommand chunk_write_;
};

}  // namespace aircannect
