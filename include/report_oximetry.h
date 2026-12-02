#pragma once

#include <vector>
#include <optional>
#include <string_view>
#include <utility>

#include "report_oximetry_catalog.h"
#include "storage_read_port.h"
#include "storage_scan_port.h"
#include "report_source_change.h"

namespace aircannect {

class NightCatalog;
class ReportRingClockTable;
class ReportOximetrySignalBuilder;

// Resolves originals and publishes their prepared, sleep-day-scoped tracks.
class ReportOximetryArchive {
public:
    void begin(StorageScanPort &scan, StorageReadPort &read);
    void set_signal_builder(ReportOximetrySignalBuilder &builder) { signals_ = &builder; }
    void reset();
    void invalidate(const ReportOximetryChange &change) { pending_.merge(change); }
    bool scan_pending() const { return offsets_dirty_ || pending_.pending || scanning_.pending; }
    bool tracks_pending() const { return prepare_pending_; }
    bool poll(uint32_t now_ms, const NightCatalog *nights = nullptr);
    void night_offsets_changed(int64_t start_ms = INT64_MIN, int64_t end_ms = INT64_MAX);
    bool poll_signals(uint32_t now_ms, bool background_allowed);
    void pause_signals();
    const auto &ring_sources() const { return ring_sources_; }
    auto originals() const {
        return scanning_.pending || pending_.pending ? nullptr : originals_;
    }
    void withdraw(const ReportOximetryRecording &recording);
    std::shared_ptr<const ReportOximetryCatalog> catalog() const { return published_; }

private:
    void release();
    bool step(uint32_t now_ms, const NightCatalog *nights);
    bool consume_file(const StorageScanEntryView &entry, std::string_view source,
                      std::string_view id, const uint8_t *bytes, size_t length);
    void add_file(const StorageScanEntryView &entry, std::string_view source, std::string_view id);

    using ClockTable = std::shared_ptr<ReportRingClockTable>;
    using ClockTables = std::vector<ClockTable, LargeAllocator<ClockTable>>;
    static ReportRingClockTable *clock_table(const ClockTables &tables, std::string_view source);
    ReportRingClockTable &stage_clock(std::string_view source);
    ClockTables clock_tables_, staged_clocks_;

    StorageScanPort *scan_ = nullptr;
    StorageReadPort *read_ = nullptr;
    OperationTicket scan_ticket_, read_ticket_;
    StoragePreparedRead prepared_;
    std::shared_ptr<const StorageScanSnapshot> files_;
    size_t index_ = 0;
    enum class FilePart { Prefix, LiveTail, SFooter };
    FilePart part_ = FilePart::Prefix;
    ReportOximetryRecording metadata_;
    bool clocks_ = false;
    bool ring_changed_ = false;
    ReportOximetrySignalBuilder *signals_ = nullptr;
    bool prepare_pending_ = false, manifest_only_ = true, offsets_dirty_ = false;
    size_t signal_index_ = 0;
    uint32_t signal_retry_at_ = 0;
    std::shared_ptr<ReportOximetryCatalog> preparing_;
    std::optional<ReportOximetryRecording> active_track_;
    bool active_manifest_ = false;
    std::shared_ptr<const ReportOximetryCatalog> ring_sources_;
    std::vector<size_t, LargeAllocator<size_t>> ring_by_start_;
    int64_t offset_start_ms_ = 0, offset_end_ms_ = 0;
    std::shared_ptr<const ReportOximetryCatalog> originals_;
    ReportOximetryChange pending_{true, true}, scanning_;
    uint32_t generation_ = 0, retry_at_ = 0;
    std::shared_ptr<ReportOximetryCatalog> building_;
    std::shared_ptr<const ReportOximetryCatalog> published_;
};

}  // namespace aircannect
