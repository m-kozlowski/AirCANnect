#pragma once

#include "night_catalog_month.h"
#include "night_catalog_source_pin.h"
#include "night_catalog_store_service.h"
#include "report_calendar_days.h"
#include "report_signal_store_metadata_loader.h"
#include "storage_bounded_file_loader.h"

namespace aircannect {

struct NightCatalogChangedMonth {
    uint16_t year;
    uint8_t month;
    uint32_t added, changed, removed, visible;
    NightCatalogMonthRef installed;
};

using NightCatalogChangedDates = std::vector<NightCatalogChangedMonth, LargeAllocator<NightCatalogChangedMonth>>;
using NightCatalogRemovedDates = std::vector<SleepDayId, LargeAllocator<SleepDayId>>;
using NightCatalogAvailableYears = std::vector<NightCatalogYear, LargeAllocator<NightCatalogYear>>;

// The Report worker receives ownership of a completed notice. A reader
// loading, releasing or evicting an immutable month does not publish one.
class NightCatalogCommitObserver {
public:
    virtual void months_available(const NightCatalogHead &head, const NightCatalogAvailableYears &years) = 0;
    virtual void dates_committed(const NightCatalogHead &head, NightCatalogChangedDates dates) = 0;
protected:
    ~NightCatalogCommitObserver() = default;
};

// Storage-side reader/transaction for the report index. Only decoded leases,
// never a filename in an inactive slot, can escape to readers.
class NightCatalogPageStorage {
public:
    enum class State { Idle, Head, Availability, Ready, Year, Directory, StartPage, Page, Loaded,
                       ReadStagedDate, PinStagedDate, PinSources, WritePage, CheckVisibility, WriteYear, Staged, WriteHead, Error };

    void begin(StorageReadPort &reads, StorageAtomicWritePort &writes,
               NightCatalogCommitObserver *observer = nullptr);
    // Independent reader of the published slots. Call again on a commit or
    // mount change before polling a read; a private draft is never visible.
    void read_committed(StorageReadPort &reads, const NightCatalogHead &head, uint32_t generation);
    bool mount(uint32_t generation);
    // Fetches presence, visibility and removals, never a month payload.
    bool load_year(unsigned year);
    const NightCatalogYear *directory() const { return state_ == State::Directory ? &year_ : nullptr; }
    bool load(SleepDayId day);
    bool poll();
    void invalidate_index();
    void forget_media();
    ~NightCatalogPageStorage();

    // Stage changed months in descending date order. Writes remain private
    // until commit(), including updates that span two different years.
    bool stage(uint64_t verified_inputs = 0, uint32_t group = 0, uint64_t listing_witness = 0,
               uint32_t metadata_days = 0, uint64_t metadata_listing = 0);
    bool commit();
    // Date repair stores this final write in its existing redo journal.
    // The prepared year/month files are still private at this point.
    const NightCatalogHead &prepared_head() const { return draft_; }
    OperationAdmission resume_prepared(NightCatalogHead head, uint32_t generation);
    State state() const { return state_; }
    const char *error() const { return state_ == State::Error ? error_ : ""; }
    const NightCatalogHead &head() const { return head_; }
    // Matches the published head; never contains dates from a private draft.
    std::shared_ptr<const ReportCalendarDays> visible_days() const { return visible_; }
    std::shared_ptr<const ReportCalendarDays> present_days() const { return present_; }
    bool diagnostic_counts(uint32_t &conflicts, uint32_t &unresolved) const;
    uint64_t month_version(SleepDayId day) const;
    SleepDayId newest_month_with_resolved_night() const;
    const NightCatalogMonthRef *committed_month(SleepDayId day) const;
    const NightCatalogAvailableYears &available_years() const { return available_years_; }
    size_t unavailable_sources() const { return unavailable_; }
    NightCatalogMonth *loaded() { return state_ == State::Loaded ? &page_ : nullptr; }

private:
    friend class NightCatalogMigration;
    friend class NightCatalogPublication;
    friend class NightCatalogStoreService;
    bool stage_layout_source(const NightCatalog &source, StorageWritePayload wire,
                             const ReportSignalStoreCatalog *store, const char *unmoved_winner);
    OperationAdmission read_staged_date(const NightCatalogStagedDate &date,
                                        std::shared_ptr<const ReportSignalStoreCatalog> store);
    bool poll_staged_date();
    void begin_media(uint32_t generation);
    bool install_prepared(NightCatalogHead head);
    void publish_availability();
    void accept_availability();
    bool poll_availability();
    bool select(unsigned year, unsigned month);
    bool start_page();
    void remember_page();
    bool release_cache();
    bool pin_sources();
    bool calendar_visible(const NightCatalogRecord &row, const ReportSignalStoreCatalog *store);
    bool poll_visibility();
    bool stage_year();
    bool complete_write();
    bool schedule_write(const char *path, std::shared_ptr<const LargeByteBuffer> bytes,
                        State phase);
    void fail(const char *error = nullptr);

    StorageReadPort *reads_ = nullptr;
    StorageAtomicWritePort *writes_ = nullptr;
    StorageBoundedFileLoader directory_;
    NightCatalogStoreService leaf_;
    NightCatalogSourcePin pin_;
    StorageWritePayload layout_wire_;
    NightCatalogStagedDate reading_date_;
    std::shared_ptr<const NightCatalog> pinned_date_;
    std::shared_ptr<const ReportSignalStoreCatalog> staged_store_;
    bool first_v9_adoption_ = false;
    std::shared_ptr<const ReportSignalStoreCatalog> import_store_;
    size_t source_cursor_ = 0, unavailable_ = 0;
    bool pin_started_ = false;
    StorageAtomicWriteCommand write_;
    OperationTicket ticket_;
    State state_ = State::Idle;
    char error_[AC_STORAGE_ERROR_MAX] = {};
    uint32_t generation_ = 0;

    NightCatalogHead head_, draft_;
    NightCatalogCommitObserver *observer_ = nullptr;
    NightCatalogChangedDates staged_changes_;
    NightCatalogAvailableYears available_years_;
    std::shared_ptr<const ReportCalendarDays> visible_;
    std::shared_ptr<ReportCalendarDays> draft_visible_;
    std::shared_ptr<const ReportCalendarDays> present_;
    std::shared_ptr<ReportCalendarDays> draft_present_;
    struct Counts {
        uint32_t conflicts = 0, unresolved = 0;
    };
    Counts counts_, draft_counts_;
    unsigned next_year_ = 1;
    bool available_ = false;
    NightCatalogYear year_;
    unsigned month_ = 0, last_staged_ = 0;
    NightCatalogMonth page_;
    uint32_t unchecked_visibility_ = 0;
    uint32_t unchecked_metadata_ = 0;
    ReportSignalStoreMetadataLoader calendar_metadata_;
    struct CachedPage {
        unsigned key = 0;
        std::shared_ptr<const NightCatalog> records;
    };
    CachedPage cache_[3];
};

class ReportSignalStoreCatalog;

// A caller consumes or releases one immutable month before advancing.
// The directory can skip an empty year or month without opening a page.
class NightCatalogPageCursor {
public:
    enum class State { Idle, Select, Year, Read, Available, End, Failed };
    bool start(NightCatalogPageStorage &storage, SleepDayId first = {}, SleepDayId last = {});
    bool poll();
    void reset();
    std::shared_ptr<const NightCatalog> take();
    State state() const { return state_; }

private:
    NightCatalogPageStorage *storage_ = nullptr;
    unsigned first_ = 0, month_ = 0;
    NightCatalogYear directory_;
    std::shared_ptr<const NightCatalog> pending_;
    State state_ = State::Idle;
};

// Rows are explicit writes, not a catalog snapshot. Only an explicit
// removal can install a tombstone; a corrected row wins in a move chain.
class NightCatalogPublication {
public:
    enum class State { Idle, Select, Load, Stage, Prepared, Commit, Done, Failed };
    bool start(NightCatalogPageStorage &target, std::shared_ptr<const NightCatalog> upserts,
               NightCatalogRemovedDates removals,
               std::shared_ptr<const ReportSignalStoreCatalog> store);
    bool start_staged(NightCatalogPageStorage &target, NightCatalogStagedDates dates,
                      std::shared_ptr<const ReportSignalStoreCatalog> store, uint64_t listing_witness = 0);
    bool poll();
    bool commit();
    void cancel();
    bool park(NightCatalogStagedDates &remaining);
    State state() const { return state_; }
    const char *error() const { return state_ == State::Failed ? error_ : ""; }

private:
    bool begin(NightCatalogPageStorage &target, std::shared_ptr<const ReportSignalStoreCatalog> store);
    void finish(State state);
    SleepDayId next_day() const;
    void begin_group();

    NightCatalogPageStorage *target_ = nullptr;
    std::shared_ptr<const NightCatalog> upserts_;
    NightCatalogRemovedDates removals_;
    NightCatalogStagedDates staged_;
    NightCatalogHead staged_base_;
    uint64_t listing_witness_ = 0;
    int32_t month_first_ = 0;
    size_t row_ = 0, removal_ = 0;
    size_t group_start_ = 0, group_end_ = 0;
    std::shared_ptr<const ReportSignalStoreCatalog> store_;
    State state_ = State::Idle;
    char error_[AC_STORAGE_ERROR_MAX] = {};
};

// Drives the existing legacy reader and page transaction; neither the full
// legacy index nor an array of all the pages is a migration work buffer.
class NightCatalogMigration {
public:
    enum class State { Idle, Copy, Commit, Done, Failed };
    ~NightCatalogMigration() { cancel(); }
    NightCatalogMigration() = default;
    NightCatalogMigration(const NightCatalogMigration &) = delete;
    NightCatalogMigration &operator=(const NightCatalogMigration &) = delete;
    bool start(NightCatalogStoreService &source, NightCatalogPageStorage &target,
               uint32_t generation, std::shared_ptr<const ReportSignalStoreCatalog> store);
    // Only while the mounted card has no committed monthly head. Drive a
    // separate read-only service; drop this view on commit or media change.
    bool first_adoption() const;
    OperationAdmission request_directory(NightCatalogStoreService &reader) const;
    OperationAdmission request_month(NightCatalogStoreService &reader, SleepDayId day) const;
    bool poll();
    void cancel();
    State state() const { return state_; }

private:
    void finish(State state);

    NightCatalogStoreService *source_ = nullptr;
    NightCatalogPageStorage *target_ = nullptr;
    State state_ = State::Idle;
    std::shared_ptr<const NightCatalog> pending_;
    std::shared_ptr<const ReportSignalStoreCatalog> store_;
    bool checking_year_ = false;
};

}  // namespace aircannect
