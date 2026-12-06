#pragma once

#include <array>
#include <functional>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include "report_oximetry_catalog.h"
#include "report_oximetry_day_reader.h"
#include "report_oximetry_listing.h"
#include "report_oximetry_recording_update.h"
#include "storage_read_port.h"
#include "storage_scan_port.h"
#include "report_source_change.h"

namespace aircannect {

class NightCatalog;
class OximetryDeviceIdentity;
class ReportRingClockTable;
class ReportOximetrySignalBuilder;

// Resolves originals and publishes their prepared, sleep-day-scoped tracks.
class ReportOximetryArchive {
public:
    void begin(StorageScanPort &scan, StorageReadPort &read,
               StorageAtomicWritePort &writes, StorageRangeWritePort &ranges);
    void set_signal_builder(ReportOximetrySignalBuilder &builder) { signals_ = &builder; }
    void reset();
    void returned_media(bool unchanged);
    void invalidate(const ReportOximetryChange &change);
    bool scan_pending() const {
        return offsets_dirty_ || pending_.pending ||
               paged_work_pending() || month_result_ == MonthResult::Busy;
    }
    bool tracks_pending() const { return prepare_pending_; }
    bool poll(uint32_t now_ms, const NightCatalog *nights = nullptr);
    template<class MonthSource>
    bool poll_indexed(uint32_t now_ms, const MonthSource &source) {
        return poll_nights(now_ms, {nullptr, source.indexed_days_snapshot(),
            [&source](SleepDayId day, bool &pending) { return source.month_snapshot(day, pending); }});
    }

    // The listing and its witness belong to one physical source month.
    // The caller retains the mounted writer and clock evidence until done.
    enum class MonthResult { Idle, Busy, Committed, Failed };
    bool start_month(ReportOximetryPages &writer, StorageAtomicWritePort &writes,
                     StorageRangeWritePort &ranges, const ReportOximetryListing::Month &input,
                     uint64_t projection_evidence,
                     std::shared_ptr<const ReportRingClockTable> clock,
                     std::shared_ptr<const OximetryDeviceIdentity> identity);
    MonthResult month_result() const { return month_result_; }

    void request_days(ReportOximetryCatalog::ReadDays days);
    bool originals_ready() const;
    uint64_t revision() const;
    bool covers(ReportOximetryCatalog::ReadDays days) const;
    ReportOximetryCatalog::ReadDays loaded_days() const;
    std::shared_ptr<const ReportCalendarDays> visible_days() const;
    struct ExportRequest {
        std::string preference, day, after;
        bool operator==(const ExportRequest &r) const {
            return preference == r.preference && day == r.day && after == r.after;
        }
    };
    void request_export(const ExportRequest &request);
    std::shared_ptr<const ReportOximetryExportDay> export_result(const ExportRequest &request) const;
    std::shared_ptr<const ReportOximetryDevices> devices() const;
    enum class CsvDay { Pending, Verified, Retry };
    using CsvConsumer = CsvDay (*)(std::shared_ptr<const ReportOximetryCatalog>);
    void set_csv_consumer(CsvConsumer sink) { csv_consumer_ = sink; }

    void night_offsets_changed(int64_t start_ms = INT64_MIN, int64_t end_ms = INT64_MAX);
    bool poll_signals(uint32_t now_ms, bool background_allowed);
    void pause_signals();
    struct OriginalPublication {
        uint32_t version = 0, retired = 0;
        bool empty = true;
    };
    OriginalPublication original_publication() const;
    template<class Visitor>
    bool visit_original(std::string_view source, std::string_view id, Visitor visit) {
        std::shared_ptr<const ReportOximetryCatalog> ready;
        if (!media_ || !original_day(source, id, ready)) return false;
        if (!ready) return true;
        const auto range = ready->stem_range(source, id);
        for (auto it = range.first; it != range.second && it->id == id; ++it) visit(*it);
        return true;
    }
    void withdraw(const ReportOximetryRecording &recording);
    std::shared_ptr<const ReportOximetryCatalog> catalog() const { return published_; }

private:
    struct NightLookup {
        const NightCatalog *full;
        std::shared_ptr<const ReportCalendarDays> indexed;
        std::function<std::shared_ptr<const NightCatalog>(SleepDayId, bool &)> month;
    };

    void release();
    bool poll_nights(uint32_t now_ms, const NightLookup &nights);
    bool ring_offset(int64_t start_ms, const NightLookup &nights, int32_t &offset);
    bool consume_file(const StorageScanEntryView &entry, std::string_view source,
                      std::string_view id, const uint8_t *bytes, size_t length);
    void add_file(const StorageScanEntryView &entry, std::string_view source, std::string_view id);
    bool read_entry(uint32_t now_ms);
    void collect_ring_csvs();
    void project(ReportOximetryRecording slice, size_t index);
    bool project_offsets(const NightLookup &nights);
    bool poll_month(uint32_t now_ms, const NightLookup &nights);
    bool resolve_month_clock(bool &worked);
    struct Paged;
    std::shared_ptr<Paged> media_;
    CsvConsumer csv_consumer_ = nullptr;
    bool paged_work_pending() const;
    bool poll_media(uint32_t now_ms, const NightLookup &nights);
    void forget_pages();
    bool original_day(std::string_view source, std::string_view id,
                      std::shared_ptr<const ReportOximetryCatalog> &rows);

    using ClockTable = std::shared_ptr<ReportRingClockTable>;
    using ClockTables = std::vector<ClockTable, LargeAllocator<ClockTable>>;
    static ReportRingClockTable *clock_table(const ClockTables &tables, std::string_view source);
    ReportRingClockTable &stage_clock(std::string_view source);
    ClockTables staged_clocks_;

    StorageScanPort *scan_ = nullptr;
    StorageReadPort *read_ = nullptr;
    OperationTicket scan_ticket_, read_ticket_;
    StoragePreparedRead prepared_;
    struct MonthJob {
        MonthJob(StorageReadPort &reads, StorageAtomicWritePort &writes, ReportOximetryPages &source,
                 std::shared_ptr<const ReportRingClockTable> clock,
                 std::shared_ptr<const OximetryDeviceIdentity> identity)
            : update(reads, writes), previous(reads, writes), source(source),
              clock(std::move(clock)), identity(std::move(identity)) {}
        ReportOximetryRecordingUpdate update;
        ReportOximetryDayReader previous;
        ReportOximetryPages &source;
        SleepDayId directory;
        std::shared_ptr<ReportOximetryCatalog> old;
        std::shared_ptr<const ReportRingClockTable> clock;
        std::shared_ptr<const OximetryDeviceIdentity> identity;
        bool clock_done = false;
        std::vector<std::pair<size_t, int64_t>, LargeAllocator<std::pair<size_t, int64_t>>> saved_offsets;
    };
    std::shared_ptr<MonthJob> month_;
    MonthResult month_result_ = MonthResult::Idle;
    std::shared_ptr<const StorageScanSnapshot> files_;
    std::vector<std::string_view, LargeAllocator<std::string_view>> ring_csvs_;
    size_t index_ = 0, past_ = 0;
    size_t read_length_ = 0;
    enum class FilePart { Prefix, LiveTail, SFooter };
    FilePart part_ = FilePart::Prefix;
    ReportOximetryRecording metadata_;
    ReportOximetrySignalBuilder *signals_ = nullptr;
    uint32_t track_revision_ = 0;
    bool prepare_pending_ = false, manifest_only_ = true;
    size_t signal_index_ = 0;
    uint32_t signal_retry_at_ = 0;
    std::shared_ptr<ReportOximetryCatalog> preparing_;
    std::optional<ReportOximetryRecording> active_track_;
    bool active_manifest_ = false;

    // Export offsets: keep neighboring pages only while a scan or repair needs them.
    bool projected_ = false, offsets_dirty_ = false;
    size_t scan_offset_row_ = 0;
    std::array<std::shared_ptr<const NightCatalog>, 2> offset_months_;
    int64_t offset_start_ms_ = 0, offset_end_ms_ = 0;

    ReportOximetryChange pending_{true, true};
    uint32_t generation_ = 0, retired_ = 0, retry_at_ = 0;
    std::shared_ptr<ReportOximetryCatalog> building_;
    std::shared_ptr<const ReportOximetryCatalog> published_;
};

}  // namespace aircannect
