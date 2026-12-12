#pragma once

#include <memory>
#include <stddef.h>
#include <stdint.h>

#include "large_byte_buffer.h"
#include "night_catalog.h"
#include "report_calendar_days.h"

namespace aircannect {

struct NightCatalogFileInfo {
    uint16_t version = 0;
    uint16_t record_bytes = 0;
    uint32_t record_count = 0;
    uint32_t session_count = 0;
    uint32_t mask_window_count = 0;
    uint32_t file_count = 0;
    uint32_t coverage_count = 0;
    uint32_t signal_layout_count = 0;
    uint32_t fallback_file_count = 0;
    uint32_t fallback_section_count = 0;
    uint32_t path_bytes = 0;
    size_t body_bytes = 0;
    size_t total_bytes = 0;
};

class NightCatalogFileCodec {
public:
    static constexpr uint16_t LegacyVersion = 11;
    static constexpr uint16_t Version = 17;
    static constexpr size_t HeaderBytes = 88;

    static bool sources_path(SleepDayId sleep_day,
                             char *out,
                             size_t out_size);
    static bool revision_sources_path(SleepDayId day, SourceRevision revision, uint8_t flags,
                                      char *out, size_t size);

    static bool inspect(const uint8_t *header,
                        size_t header_length,
                        NightCatalogFileInfo &info);
    static std::shared_ptr<const LargeByteBuffer> encode(
        const NightCatalog &catalog);
    static std::shared_ptr<const NightCatalog> decode(
        const uint8_t *header,
        size_t header_length,
        const uint8_t *body,
        size_t body_length);
};

// Incremental input boundary for the existing table-ordered wire format.
// Owns the unpublished result; no input pointer survives append().
class NightCatalogFileDecoder {
public:
    NightCatalogFileDecoder() = default;
    ~NightCatalogFileDecoder();
    NightCatalogFileDecoder(const NightCatalogFileDecoder &) = delete;
    NightCatalogFileDecoder &operator=(const NightCatalogFileDecoder &) = delete;

    bool begin(const uint8_t *header, size_t header_length);
    bool append(const uint8_t *bytes, size_t length);
    std::shared_ptr<const NightCatalog> take_result();
    void reset();
    bool allocation_failed() const;

private:
    friend class NightCatalogMonthInput;
    friend class NightCatalogStoreService;
    bool begin_page(const NightCatalogFileInfo &info,
                    const NightCatalogFileInfo *base = nullptr,
                    bool revision_sources = false);
    struct Runtime;
    Runtime *runtime_ = nullptr;
    bool allocation_failed_ = false;
};

class ReportSignalStoreCatalog;

// Navigation over one accepted legacy record table. No night or source
// table is retained. Only the storage reader binds this to a file version.
class NightCatalogLegacyDirectory {
public:
    ReportCalendarDays present, visible;
    SleepDayId latest_resolved;

private:
    friend class NightCatalogMonthInput;
    friend class NightCatalogStoreService;
    struct Cursor { uint32_t records, sessions, masks, files, fallbacks; };
    struct Month { int32_t first_day; Cursor start; };
    std::vector<Month, LargeAllocator<Month>> months_;
    Cursor next_{};
    uint64_t size_ = 0, modified_ = 0;
};

// Reads consecutive calendar months or a selected range from the legacy file.
// Storage supplies the requested range; no prepared slot is retained here.
class NightCatalogMonthInput {
public:
    enum class State { Read, Month, End, Invalid, NoMemory };
    struct Range { size_t offset = 0, length = 0; };
    struct EmptySummary { SleepDayId day; SourceRevision revision; };

    void start(const NightCatalogFileInfo &file);
    void start_directory(const NightCatalogFileInfo &file,
                         std::shared_ptr<const ReportSignalStoreCatalog> store);
    const EmptySummary *unchecked_summary() const;
    void finish_summary(bool visible);
    std::shared_ptr<NightCatalogLegacyDirectory> take_directory();
    bool select(const NightCatalogFileInfo &file, const NightCatalogLegacyDirectory &directory,
                SleepDayId day);
    Range range() const;
    State state() const { return state_; }
    void accept(const uint8_t *bytes, size_t length);
    std::shared_ptr<const NightCatalog> take_month();
    void reset();

private:
    enum Table { Records, Sessions, Masks, Files, Coverage, Layouts,
                 Fallbacks, Sections, Paths, TableCount };
    enum class Phase { Directory, Boundary, FirstFile, FirstFallback, NextFile, NextFallback, Payload };
    void directory_rows(const uint8_t *bytes, size_t length);
    void resolve_children(bool first, bool file_done = false, bool fallback_done = false);
    void prepare_page();
    void advance_payload();

    NightCatalogFileInfo file_;
    NightCatalogFileDecoder decoder_;
    std::shared_ptr<const NightCatalog> month_;
    std::shared_ptr<NightCatalogLegacyDirectory> directory_;
    std::shared_ptr<const ReportSignalStoreCatalog> directory_store_;
    std::vector<EmptySummary, LargeAllocator<EmptySummary>> unchecked_;
    size_t offsets_[TableCount]{}, widths_[TableCount]{};
    uint32_t totals_[TableCount]{}, first_[TableCount]{}, end_[TableCount]{};
    SleepDayId previous_;
    int32_t selected_first_ = 0, selected_end_ = 0;
    State state_ = State::End;
    Phase phase_ = Phase::Boundary;
    size_t table_ = 0, consumed_ = 0;
};

class NightCatalogFileIndexReader {
public:
    bool start(std::shared_ptr<const NightCatalog> compact_index);
    size_t size() const { return total_bytes_; }
    size_t read(uint8_t *buffer, size_t length);
    void reset();

private:
    enum class Section : uint8_t {
        Records,
        Sessions,
        Masks,
        Done,
    };

    bool prepare_next();
    bool prepare_next_range();
    void begin_range_section(bool masks);

    // Immutable input and output length.
    std::shared_ptr<const NightCatalog> catalog_;
    size_t total_bytes_ = 0;
    size_t emitted_bytes_ = 0;
    Section section_ = Section::Done;

    // Current record and range-table cursors.
    size_t record_cursor_ = 0;
    uint32_t next_session_ = 0;
    uint32_t next_mask_ = 0;
    size_t range_record_cursor_ = 0;
    const NightCatalogRecord *range_record_ = nullptr;
    const NightCatalogTimeRange *ranges_ = nullptr;
    size_t range_count_ = 0;
    size_t range_cursor_ = 0;
    bool range_masks_ = false;

    // One wire record at most; partial reads resume within this scratch.
    static constexpr size_t ScratchBytes = 512;
    uint8_t scratch_[ScratchBytes] = {};
    size_t scratch_size_ = 0;
    size_t scratch_cursor_ = 0;
};

}  // namespace aircannect
