#include "night_catalog_store_service.h"
#include "night_catalog_page_storage.h"

#include <algorithm>
#include <string.h>
#include <stdio.h>
#include <new>
#include <utility>
#include <vector>

#include "large_byte_buffer.h"
#include "large_allocator.h"
#include "large_object.h"
#include "night_catalog_builder.h"
#include "report_signal_store.h"
#include "report_signal_store_catalog_service.h"
#include "string_util.h"

#ifdef ARDUINO
#include "debug_log.h"
#endif

namespace aircannect {
namespace {

constexpr const char *CATALOG_STAGING_ROOT =
    "/aircannect/report/catalog-staging";
constexpr const char *CATALOG_INDEX_STAGING_PATH =
    "/aircannect/report/catalog-staging/.index.bin";
constexpr const char *FLAT_NIGHTS_ROOT =
    "/aircannect/report/v9/nights-flat";

enum class StoreWriteKind : uint8_t {
    None,
    Archive,
    SaveSource,
    StageSource,
    InstallSource,
    Index,
};

bool layout_root_child(const StorageScanEntryView &entry, const char *root,
                       const char **name) {
    const size_t root_length = strlen(root);
    if (!entry.path || strlen(entry.path) <= root_length ||
        strncmp(entry.path, root, root_length) != 0 ||
        entry.path[root_length] != '/') {
        return false;
    }

    const char *relative = entry.path + root_length + 1;
    if (!relative[0] || strchr(relative, '/')) return false;
    if (name) *name = relative;
    return true;
}

bool layout_year_directory(const char *name) {
    return name && strlen(name) == 4 && strspn(name, "0123456789") == 4;
}

}  // namespace

bool NightCatalogStoreStatus::unusable_sources() const {
    return strcmp(error, "read_not_found") == 0 ||
        strcmp(error, "night_catalog_load_header_invalid") == 0 ||
        strcmp(error, "night_catalog_load_decode_failed") == 0 ||
        strcmp(error, "night_catalog_load_night_mismatch") == 0 ||
        strcmp(error, "night_catalog_load_night_sources_external") == 0;
}

bool NightCatalogLayoutIssues::blocked(SleepDayId day) const {
    return std::find(days.begin(), days.end(), day) != days.end();
}

bool NightCatalogLayoutIssues::intersects(SleepDayId first,
                                          SleepDayId last) const {
    if (!first.valid() || !last.valid() || last < first) return false;

    for (SleepDayId day : days) {
        if (!(day < first) && !(last < day)) return true;
    }
    return false;
}

struct NightCatalogStoreRuntime {
    enum class Phase : uint8_t {
        Idle,
        LayoutInspect,
        LayoutScan,
        LayoutRenameRoot,
        LayoutSelectNight,
        LayoutEnsureParent,
        LayoutMoveNight,
        LayoutLoadIndex,
        LayoutLoadRetained,
        LayoutLoadFlat,
        LayoutCompareScan,
        LayoutCompareFiles,
        LayoutRestoreIndex,
        LayoutDeleteFlat,
        LayoutParkParent,
        LayoutParkInspect,
        LayoutParkMove,
        LayoutRemoveRoot,
        CleanupStartDelete,
        CleanupWaitDelete,
        WaitHeader,
        SubmitBody,
        WaitBody,
        PrepareWrite,
        SubmitWrite,
        WaitWrite,
        PrepareIndexChunk,
        SubmitIndexChunk,
        WaitIndexChunk,
        SubmitIndexFinish,
        WaitIndexFinish,
        PublishMonths,
        Ready,
        Error,
    };

    Phase phase = Phase::Idle;
    OperationTicket read_ticket;
    OperationTicket write_ticket;
    OperationTicket range_ticket;

    // Layout discovery and directory moves.
    OperationTicket layout_scan_ticket;
    OperationTicket layout_path_ticket;
    std::shared_ptr<const StorageScanSnapshot> layout_scan;
    size_t layout_cursor = 0;
    SleepDayId layout_day;
    SleepDayId layout_parent_day;
    uint8_t layout_parent_depth = 0;
    bool layout_ready = false;
    bool layout_backup_exists = false;
    bool layout_unknown_entries = false;
    uint8_t layout_source_root_index = 0;
    uint8_t layout_scan_root = 1;

    // One conflicting night; the index is restored before its flat entry moves.
    char layout_flat[AC_STORAGE_PATH_MAX] = {};
    char layout_retained[AC_STORAGE_PATH_MAX] = {};
    char layout_park[AC_STORAGE_PATH_MAX] = {};
    std::shared_ptr<const NightCatalog> layout_index;
    std::shared_ptr<const NightCatalog> layout_retained_catalog;
    bool layout_io_started = false;
    bool layout_replace_retained = false;
    uint32_t layout_park_slot = 0;

    std::shared_ptr<const StorageScanSnapshot> layout_compare_scan;
    std::vector<StorageScanEntryView, LargeAllocator<StorageScanEntryView>> layout_entries[2];
    std::shared_ptr<LargeByteBuffer> layout_compare_bytes;
    size_t layout_compare_cursor = 0;
    uint64_t layout_compare_offset = 0;
    uint8_t layout_compare_side = 0;
    bool layout_equal = false;

    uint32_t delete_id = 0;
    bool cleanup_cancelled = false;

    // Catalog reads and persistence.
    StoragePreparedRead prepared;
    NightCatalogFileInfo file_info;
    SleepDayId loading_day;
    StorageReadLane read_lane = StorageReadLane::Report;
    char path[AC_STORAGE_PATH_MAX] = {};
    char staged_path[AC_STORAGE_PATH_MAX] = {};
    uint8_t header[NightCatalogFileCodec::HeaderBytes] = {};
    NightCatalogFileDecoder decoder;
    NightCatalogMonthInput months;
    ReportSignalStoreMetadataLoader calendar_metadata;
    std::shared_ptr<NightCatalog> legacy_index;
    using ReadScope = NightCatalogStoreService::ReadScope;
    ReadScope scope = ReadScope::Snapshot;
    bool uses_month_input() const { return !loading_day.valid() && scope != ReadScope::Page; }
    SleepDayId selected_month;
    std::shared_ptr<const ReportSignalStoreCatalog> directory_store;
    bool require_revision = false;
    SourceRevision expected_revision;
    uint8_t expected_flags = 0;
    StorageWritePayload wire, accepted_wire;
    std::shared_ptr<StorageWriteBuffers> wire_body;
    size_t read_offset = 0;
    size_t read_length = 0;
    uint64_t read_file_size = 0;
    uint64_t read_modified = 0;
    bool retained_read = false;

    std::shared_ptr<const LargeByteBuffer> encoded;
    NightCatalogFileIndexReader index_reader;
    std::shared_ptr<LargeByteBuffer> index_chunk;
    size_t index_size = 0;
    size_t index_offset = 0;
    size_t index_chunk_size = 0;
    bool index_stage_complete = false;
    bool index_stage_touched = false;
    std::shared_ptr<const NightCatalog> saving;
    std::shared_ptr<const NightCatalog> save_baseline;
    SleepDayId durable_sources_day;
    std::shared_ptr<const NightCatalog> index;
    NightCatalogStagedDates staged;
    size_t install_stage_index = 0;
    uint64_t install_size = 0;
    NightCatalogStagedDate pending_stage;
    bool pending_stage_valid = false;
    size_t next_record = 0;
    size_t history_record = 0;
    NightCatalogStoreService history_loader;
    NightCatalogPublication publication;
    SleepDayId history_sources_day;
    bool history_sources_requested = false;
    StoreWriteKind write_kind = StoreWriteKind::None;
    uint32_t staging_generation = 0;
    bool staging = false;
    bool staging_parked = false;
    bool staging_ready = false;
    bool installing = false;
    bool cleanup_pending = false;
    bool staging_root_clean = false;
};

NightCatalogStoreService::~NightCatalogStoreService() {
    cancel();
    if (runtime_ && runtime_->delete_id && delete_port_) {
        (void)delete_port_->cancel(runtime_->delete_id);
    }
    LargeObject::destroy(runtime_);
}

void NightCatalogStoreService::begin(StorageReadPort &read_port) {
    cancel();
    pages_ = nullptr;
    materialized_.reset();
    if (!runtime_) runtime_ = LargeObject::create<NightCatalogStoreRuntime>();

    read_port_ = &read_port;
    if (runtime_) runtime_->calendar_metadata.begin(read_port);
    range_write_port_ = nullptr;
    write_port_ = nullptr;
    if (!runtime_ || runtime_->delete_id == 0) delete_port_ = nullptr;
}

void NightCatalogStoreService::begin(
    StorageReadPort &read_port,
    StorageRangeWritePort &range_write_port,
    StorageAtomicWritePort &write_port,
    StorageDeletePort *delete_port) {
    begin(read_port);
    range_write_port_ = &range_write_port;
    write_port_ = &write_port;
    delete_port_ = delete_port;
    if (runtime_ && delete_port_) {
        runtime_->cleanup_pending = true;
        runtime_->staging_root_clean = false;
    }
}

bool NightCatalogStoreService::active() const {
    if (!runtime_) return false;
    return runtime_->phase != NightCatalogStoreRuntime::Phase::Idle &&
           runtime_->phase != NightCatalogStoreRuntime::Phase::Ready &&
           runtime_->phase != NightCatalogStoreRuntime::Phase::Error;
}

bool NightCatalogStoreService::staging() const {
    return runtime_ && runtime_->staging;
}

bool NightCatalogStoreService::installing() const {
    return runtime_ && runtime_->installing;
}

bool NightCatalogStoreService::cleanup_pending() const {
    return runtime_ && !runtime_->staging_parked && runtime_->cleanup_pending;
}

bool NightCatalogStoreService::staging_parked() const {
    return runtime_ && runtime_->staging_parked;
}

bool NightCatalogStoreService::park_staging() {
    if (!staging() || !runtime_->staging_ready) return false;
    if (installing()) {
        if (!runtime_->publication.park(runtime_->staged)) return false;
        runtime_->installing = false;
        runtime_->phase = NightCatalogStoreRuntime::Phase::Ready;
        status_.state = NightCatalogStoreState::Ready;
    } else if (active()) return false;
    runtime_->staging = false;
    runtime_->staging_parked = true;
    return true;
}

bool NightCatalogStoreService::resume_staging(uint32_t generation) {
    if (!staging_parked() || active() || !generation) return false;
    runtime_->staging_parked = false;
    runtime_->staging = true;
    runtime_->staging_generation = generation;
    return true;
}

void NightCatalogStoreService::discard_parked_staging() {
    if (!staging_parked()) return;
    clear_staging();
    runtime_->cleanup_pending = !runtime_->staging_root_clean;
}

void NightCatalogStoreService::discard_parked_group(const NightCatalogMonthGroups &groups, uint32_t key) {
    if (!staging_parked()) return;
    auto &dates = runtime_->staged;
    dates.erase(std::remove_if(dates.begin(), dates.end(),
        [&](const auto &date) { return groups.group(date.sleep_day) == key; }), dates.end());
}

void NightCatalogStoreService::reset_operation() {
    if (!runtime_) return;

    if (pages_ && runtime_->layout_io_started &&
        runtime_->phase == NightCatalogStoreRuntime::Phase::LayoutRestoreIndex) pages_->forget_media();
    runtime_->publication.cancel();
    if (read_port_ && runtime_->read_ticket.valid()) {
        (void)read_port_->abandon(runtime_->read_ticket);
    }
    if (write_port_ && runtime_->write_ticket.valid()) {
        (void)write_port_->abandon(runtime_->write_ticket);
    }
    if (range_write_port_ && runtime_->range_ticket.valid()) {
        (void)range_write_port_->abandon(runtime_->range_ticket);
    }
    if (read_port_ && runtime_->prepared.valid()) {
        read_port_->release_prepared(runtime_->prepared);
    }
    if (read_port_ && runtime_->retained_read) read_port_->release_handle();
    if (layout_scans_ && runtime_->layout_scan_ticket.valid()) {
        (void)layout_scans_->abandon(runtime_->layout_scan_ticket);
    }
    if (layout_paths_ && runtime_->layout_path_ticket.valid()) {
        (void)layout_paths_->abandon(runtime_->layout_path_ticket);
    }

    runtime_->layout_scan_ticket = {};
    runtime_->layout_path_ticket = {};
    runtime_->layout_scan.reset();
    runtime_->layout_cursor = 0;
    runtime_->layout_day = {};
    runtime_->layout_parent_day = {};
    runtime_->layout_parent_depth = 0;
    runtime_->layout_backup_exists = false;
    runtime_->layout_unknown_entries = false;
    runtime_->layout_source_root_index = 0;
    runtime_->layout_scan_root = 1;
    runtime_->layout_flat[0] = runtime_->layout_retained[0] = runtime_->layout_park[0] = '\0';
    runtime_->layout_index.reset();
    runtime_->layout_retained_catalog.reset();
    release_layout_comparison();
    runtime_->layout_compare_cursor = 0;
    runtime_->layout_compare_offset = 0;
    runtime_->layout_compare_side = 0;
    runtime_->layout_park_slot = 0;
    runtime_->layout_equal = false;
    runtime_->layout_io_started = false;
    runtime_->layout_replace_retained = false;

    runtime_->read_ticket = {};
    runtime_->write_ticket = {};
    runtime_->range_ticket = {};
    runtime_->prepared = {};
    runtime_->file_info = {};
    runtime_->loading_day = {};
    runtime_->scope = ReadScope::Snapshot;
    runtime_->selected_month = {};
    runtime_->directory_store.reset();
    runtime_->require_revision = false;
    runtime_->wire.reset();
    runtime_->wire_body.reset();
    runtime_->read_lane = StorageReadLane::Report;
    runtime_->path[0] = '\0';
    runtime_->staged_path[0] = '\0';
    memset(runtime_->header, 0, sizeof(runtime_->header));
    runtime_->decoder.reset();
    runtime_->months.reset();
    runtime_->calendar_metadata.reset();
    runtime_->legacy_index.reset();
    runtime_->read_offset = runtime_->read_length = 0;
    runtime_->read_file_size = runtime_->read_modified = 0;
    runtime_->retained_read = false;
    runtime_->encoded.reset();
    runtime_->index_reader.reset();
    runtime_->index_chunk.reset();
    runtime_->index_size = 0;
    runtime_->index_offset = 0;
    runtime_->index_chunk_size = 0;
    runtime_->index_stage_complete = false;
    runtime_->saving.reset();
    runtime_->save_baseline.reset();
    runtime_->durable_sources_day = {};
    runtime_->index.reset();
    runtime_->install_stage_index = 0;
    runtime_->install_size = 0;
    runtime_->pending_stage = {};
    runtime_->pending_stage_valid = false;
    runtime_->next_record = 0;
    runtime_->history_record = 0;
    runtime_->history_loader.forget_media();
    runtime_->history_sources_day = {};
    runtime_->history_sources_requested = false;
    runtime_->write_kind = StoreWriteKind::None;
}

void NightCatalogStoreService::use_month_index(NightCatalogPageStorage &pages,
        std::shared_ptr<const ReportSignalStoreCatalog> store) {
    pages_ = &pages;
    materialized_ = std::move(store);
}

bool NightCatalogStoreService::start_month_publication() {
    auto compact = NightCatalogBuilder::index(*runtime_->saving, true);
    if (!compact || !runtime_->publication.start(*pages_, runtime_->saving, {}, materialized_)) {
        fail("night_catalog_month_save_failed");
        return false;
    }

    runtime_->index = std::move(compact);
    runtime_->phase = NightCatalogStoreRuntime::Phase::PublishMonths;
    return true;
}

void NightCatalogStoreService::finish_index_save() {
    runtime_->index_stage_touched = false;
    const bool installed_staging = runtime_->installing;
    if (!installed_staging || !pages_) {
        published_ = runtime_->index;
        stored_ = published_;
    }

    reset_operation();
    if (installed_staging) {
        if (!pages_) {
            missing_first_ = missing_last_ = {};
            runtime_->staging_root_clean = true;
        }
        // The monthly installer copies accepted scratch bytes into immutable
        // names. Scratch is disposable only after commit (or abandonment).
        runtime_->cleanup_pending = !runtime_->staging_root_clean;
        clear_staging();
    }
    runtime_->phase = NightCatalogStoreRuntime::Phase::Ready;
    status_.state = NightCatalogStoreState::Ready;
    status_.error[0] = '\0';
}

void NightCatalogStoreService::clear_staging() {
    if (!runtime_) return;

    NightCatalogStagedDates empty;
    runtime_->staged.swap(empty);
    runtime_->staging = false;
    runtime_->staging_parked = false;
    runtime_->staging_ready = false;
    runtime_->installing = false;
    runtime_->staging_generation = 0;
}

void NightCatalogStoreService::fail(const char *error) {
    if (!runtime_) return;

    // Resetting the operation also releases the publication that reported the error.
    copy_cstr(status_.error, sizeof(status_.error), error ? error : "night_catalog_store_failed");

    const bool failed_staging = runtime_->staging;
    const bool cleanup_index_stage = runtime_->index_stage_touched;
    const bool close_index_handle = cleanup_index_stage &&
                                    !runtime_->index_stage_complete;
    reset_operation();
    if (close_index_handle && range_write_port_) {
        range_write_port_->release_handles();
    }
    if (failed_staging || (cleanup_index_stage && delete_port_)) {
        runtime_->cleanup_pending = true;
        runtime_->staging_root_clean = false;
    }
    if (failed_staging) {
        clear_staging();
    }
    runtime_->phase = NightCatalogStoreRuntime::Phase::Error;
    status_.state = NightCatalogStoreState::Error;
}

OperationAdmission NightCatalogStoreService::reject_staging(
    uint32_t generation,
    const char *error) {
    if (!runtime_) return OperationAdmission::Rejected;

    status_ = {};
    status_.state = NightCatalogStoreState::Error;
    status_.generation = generation;
    copy_cstr(status_.error,
              sizeof(status_.error),
              error ? error : "night_catalog_staging_rejected");
    return OperationAdmission::Rejected;
}

OperationAdmission NightCatalogStoreService::reject_save(
    uint32_t generation,
    const char *error) {
    reset_operation();
    runtime_->phase = NightCatalogStoreRuntime::Phase::Error;
    status_ = {};
    status_.state = NightCatalogStoreState::Error;
    status_.generation = generation;
    copy_cstr(status_.error,
              sizeof(status_.error),
              error ? error : "night_catalog_save_rejected");
    return OperationAdmission::Rejected;
}

OperationAdmission NightCatalogStoreService::request_load(
    uint32_t generation) {
    return start_load(NIGHT_CATALOG_STORE_PATH, {}, generation,
                      StorageReadLane::Report);
}

OperationAdmission NightCatalogStoreService::request_load_night(
    SleepDayId sleep_day,
    uint32_t generation,
    StorageReadLane lane) {
    if (active() || staging()) return OperationAdmission::Busy;

    char path[AC_STORAGE_PATH_MAX] = {};

    if (!sleep_day.valid() ||
        !NightCatalogFileCodec::sources_path(sleep_day, path, sizeof(path))) {
        return OperationAdmission::Rejected;
    }

    return start_load(path, sleep_day, generation, lane);
}

OperationAdmission NightCatalogStoreService::request_legacy_months(uint32_t generation) {
    return start_load(NIGHT_CATALOG_STORE_PATH, {}, generation,
                      StorageReadLane::Maintenance, ReadScope::LegacyMonths);
}

OperationAdmission NightCatalogStoreService::read_legacy_directory(uint32_t generation,
        std::shared_ptr<const ReportSignalStoreCatalog> store) {
    const auto admitted = start_load(NIGHT_CATALOG_STORE_PATH, {}, generation,
                                     StorageReadLane::Foreground, ReadScope::LegacyDirectory);
    if (admitted == OperationAdmission::Accepted) runtime_->directory_store = std::move(store);
    return admitted;
}

OperationAdmission NightCatalogStoreService::read_legacy_month(uint32_t generation, SleepDayId day) {
    if (!legacy_directory_ || !day.valid()) return OperationAdmission::Rejected;
    const auto admitted = start_load(NIGHT_CATALOG_STORE_PATH, {}, generation,
                                     StorageReadLane::Foreground, ReadScope::LegacyMonth);
    if (admitted == OperationAdmission::Accepted) runtime_->selected_month = day;
    return admitted;
}

OperationAdmission NightCatalogStoreService::request_load_night(const NightCatalogRecord &night,
        uint32_t generation, StorageReadLane lane) {
    return night.revision_sources ? request_load_revision(night, generation, lane)
                                  : request_load_night(night.sleep_day, generation, lane);
}

OperationAdmission NightCatalogStoreService::request_load_revision(const NightCatalogRecord &night,
        uint32_t generation, StorageReadLane lane) {
    char path[AC_STORAGE_PATH_MAX];
    if (!NightCatalogFileCodec::revision_sources_path(night.sleep_day, night.source_revision,
            night.source_flags, path, sizeof(path))) return OperationAdmission::Rejected;

    const auto admission = start_load(path, night.sleep_day, generation, lane);
    if (admission == OperationAdmission::Accepted) {
        runtime_->require_revision = true;
        runtime_->expected_revision = night.source_revision;
        runtime_->expected_flags = night.source_flags;
    }
    return admission;
}

StorageWritePayload NightCatalogStoreService::take_preserved_wire() {
    return runtime_ ? std::move(runtime_->accepted_wire) : StorageWritePayload{};
}

std::shared_ptr<const NightCatalog> NightCatalogStoreService::take_legacy_month() {
    if (!runtime_ || runtime_->scope != ReadScope::LegacyMonths) return {};
    return runtime_->months.take_month();
}

OperationAdmission NightCatalogStoreService::start_load(
    const char *path,
    SleepDayId sleep_day,
    uint32_t generation,
    StorageReadLane lane, ReadScope scope) {
    if (!runtime_ || !read_port_ || active() || staging() || !layout_ready()) {
        return OperationAdmission::Busy;
    }
    if (generation == 0) return OperationAdmission::Rejected;

    reset_operation();

    StorageReadCommand command;
    command.path = path;
    command.length = NightCatalogFileCodec::HeaderBytes;
    command.retain_handle = true;
    command.lane = lane;
    command.generation = generation;

    const OperationSubmission submission = read_port_->request_read(command);
    if (!submission.accepted()) return submission.admission;

    runtime_->retained_read = true;
    copy_cstr(runtime_->path, sizeof(runtime_->path), path);
    runtime_->loading_day = sleep_day;
    runtime_->scope = scope;
    runtime_->accepted_wire.reset();
    runtime_->read_lane = lane;
    runtime_->read_ticket = submission.ticket;
    runtime_->phase = NightCatalogStoreRuntime::Phase::WaitHeader;
    status_ = {};
    status_.state = NightCatalogStoreState::Loading;
    status_.generation = generation;
    return OperationAdmission::Accepted;
}

void NightCatalogStoreService::finish_load(
    std::shared_ptr<const NightCatalog> catalog) {
    if (!catalog) {
        fail(runtime_->decoder.allocation_failed()
             ? "night_catalog_load_alloc_failed" : "night_catalog_load_decode_failed");
        return;
    }

    if (runtime_->loading_day.valid()) {
        const NightCatalogRecord *record =
            catalog->find(runtime_->loading_day);

        if (catalog->size() != 1 || !record) {
            fail("night_catalog_load_night_mismatch");
            return;
        }

        if (record->sources_external) {
            fail("night_catalog_load_night_sources_external");
            return;
        }
        if (runtime_->require_revision && (record->source_revision != runtime_->expected_revision ||
            record->source_flags != runtime_->expected_flags)) {
            fail("night_catalog_sources_revision_mismatch");
            return;
        }
    } else if (runtime_->scope != ReadScope::LegacyMonth) {
        stored_ = catalog;
    }

    if (runtime_->scope == ReadScope::PreserveWire) runtime_->accepted_wire = std::move(runtime_->wire);
    published_ = std::move(catalog);
    reset_operation();
    runtime_->phase = NightCatalogStoreRuntime::Phase::Ready;
    status_.state = NightCatalogStoreState::Ready;
    status_.error[0] = '\0';
}

void NightCatalogStoreService::invalidate_sources(SleepDayId first, SleepDayId last) {
    if (!first.valid()) return;
    if (!missing_first_.valid() || first < missing_first_) missing_first_ = first;
    if (!missing_last_.valid() || missing_last_ < last) missing_last_ = last;
}

bool NightCatalogStoreService::sources_stored(
    const NightCatalogRecord &record) const {
    if (runtime_ && runtime_->durable_sources_day.valid() &&
        runtime_->durable_sources_day == record.sleep_day) {
        return true;
    }

    if (missing_first_.valid() && !(record.sleep_day < missing_first_) &&
        !(missing_last_ < record.sleep_day)) return false;

    const auto &baseline = runtime_ && runtime_->save_baseline ? runtime_->save_baseline : stored_;
    const NightCatalogRecord *previous =
        baseline ? baseline->find(record.sleep_day) : nullptr;

    // A legacy full snapshot does not prove that sources.bin exists yet.
    return previous && previous->sources_external &&
           previous->source_revision == record.source_revision &&
           previous->source_flags == record.source_flags;
}

bool NightCatalogStoreService::blocked_layout_sources_unchanged(
    const NightCatalog &catalog) const {
    if (!layout_issues_) return true;

    const auto &baseline = runtime_ && runtime_->save_baseline ? runtime_->save_baseline : stored_;
    for (SleepDayId day : layout_issues_->days) {
        const NightCatalogRecord *previous = baseline ? baseline->find(day) : nullptr;
        const NightCatalogRecord *next = catalog.find(day);
        if (previous && (!next || !next->sources_external ||
                         !sources_stored(*next))) {
            return false;
        }
        if (!previous && next) return false;
    }
    return true;
}

bool NightCatalogStoreService::prepare_index_stream(
    std::shared_ptr<const NightCatalog> compact_index) {
    if (!runtime_ || !range_write_port_ || !write_port_ || !compact_index ||
        !runtime_->index_reader.start(compact_index)) {
        return false;
    }

    const size_t size = runtime_->index_reader.size();
    if (size == 0 || size > UINT32_MAX) {
        runtime_->index_reader.reset();
        return false;
    }

    runtime_->index = std::move(compact_index);
    runtime_->index_size = size;
    runtime_->index_offset = 0;
    runtime_->index_chunk_size = 0;
    runtime_->index_chunk.reset();
    runtime_->index_stage_complete = false;
    return true;
}

bool NightCatalogStagedDate::scratch_path(SleepDayId day, char *out, size_t out_size) {
    char day_text[9] = {};
    if (!day.format_yyyymmdd(day_text, sizeof(day_text))) return false;

    const int written = snprintf(out, out_size, "%s/%.4s/%.2s/%s.sources.bin",
                                 CATALOG_STAGING_ROOT, day_text, day_text + 4, day_text);
    return written > 0 && static_cast<size_t>(written) < out_size;
}

namespace {

size_t find_staged_night(const NightCatalogStagedDates &staged,
                         const NightCatalogRecord &record) {
    for (size_t i = 0; i < staged.size(); ++i) {
        const auto &candidate = staged[i];
        if (candidate.sleep_day == record.sleep_day &&
            candidate.source_revision == record.source_revision.value() &&
            candidate.source_flags == record.source_flags &&
            (candidate.installed || candidate.size > 0)) {
            return i;
        }
    }
    return staged.size();
}

bool remember_staged_night(NightCatalogStagedDates &staged, const NightCatalogStagedDate &entry, bool replace) {
    if (replace) {
        for (auto &night : staged) {
            if (night.sleep_day != entry.sleep_day) continue;
            night = entry;
            return true;
        }
    }

    try {
        staged.push_back(entry);
        return true;
    } catch (const std::bad_alloc &) {
        return false;
    }
}

}  // namespace

OperationAdmission NightCatalogStoreService::begin_staging(uint32_t generation) {
    if (!layout_ready()) return OperationAdmission::Busy;
    if (!runtime_ || !read_port_ || !range_write_port_ || !write_port_ ||
        !delete_port_ || generation == 0) {
        return reject_staging(generation, "night_catalog_staging_unavailable");
    }
    if (active() || staging() || staging_parked()) return OperationAdmission::Busy;

    reset_operation();

    clear_staging();
    runtime_->staging = true;
    runtime_->staging_generation = generation;
    const bool root_clean = runtime_->staging_root_clean &&
                            !runtime_->cleanup_pending;
    runtime_->cleanup_pending = !root_clean;
    if (root_clean) {
        runtime_->staging_ready = true;
        runtime_->phase = NightCatalogStoreRuntime::Phase::Ready;
    } else {
        runtime_->phase = NightCatalogStoreRuntime::Phase::CleanupStartDelete;
    }
    status_ = {};
    status_.state = root_clean ? NightCatalogStoreState::Ready
                               : NightCatalogStoreState::Saving;
    status_.generation = generation;
    return OperationAdmission::Accepted;
}

OperationAdmission NightCatalogStoreService::request_stage(
    std::shared_ptr<const NightCatalog> single_night,
    uint32_t generation,
    std::shared_ptr<const NightCatalog> loaded_sources, std::shared_ptr<const NightCatalog> previous_date,
    bool historical_only) {
    if (!runtime_ || !read_port_ || !range_write_port_ || !write_port_ ||
        !delete_port_) {
        return OperationAdmission::Rejected;
    }
    if (active()) return OperationAdmission::Busy;
    if (!staging() || !runtime_->staging_ready || runtime_->installing) {
        return OperationAdmission::Rejected;
    }
    if (generation == 0 || generation != runtime_->staging_generation) {
        return reject_staging(generation,
                              "night_catalog_staging_generation_mismatch");
    }
    if (!single_night || single_night->size() != 1 ||
        !single_night->record(0) ||
        !single_night->record(0)->sleep_day.valid()) {
        return reject_staging(generation, "night_catalog_stage_invalid");
    }
    if (layout_issues_ &&
        layout_issues_->blocked(single_night->record(0)->sleep_day)) {
        return reject_staging(generation, "report_layout_night_blocked");
    }

    const auto &night = *single_night->record(0);
    if (pages_ && (!previous_date || previous_date->size() > 1 ||
        (previous_date->size() && !previous_date->find(night.sleep_day)))) {
        return reject_staging(generation, "night_catalog_scope_missing");
    }

    const auto *loaded = loaded_sources ? loaded_sources->find(night.sleep_day) : nullptr;
    if (loaded && !loaded->sources_external && loaded->source_revision == night.source_revision &&
        loaded->source_flags == night.source_flags) {
        // The per-night file was read from its final path in this refresh.
        // Only the missing index entry needs to be installed.
        if (!remember_staged_night(runtime_->staged, {night.sleep_day, night.source_revision.value(),
                                                     night.source_flags, 0, true, historical_only, 0,
                                                     pages_ ? pages_->month_version(night.sleep_day) : 0}, !pages_)) {
            return reject_staging(generation, "night_catalog_staging_ledger_alloc_failed");
        }
        return OperationAdmission::Accepted;
    }

    reset_operation();
    runtime_->saving = std::move(single_night);
    runtime_->save_baseline = std::move(previous_date);
    runtime_->pending_stage.historical_only = historical_only;
    runtime_->pending_stage.base_version = pages_ ? pages_->month_version(night.sleep_day) : 0;
    runtime_->phase = NightCatalogStoreRuntime::Phase::PrepareWrite;
    status_ = {};
    status_.state = NightCatalogStoreState::Saving;
    status_.generation = generation;
    return OperationAdmission::Accepted;
}

OperationAdmission NightCatalogStoreService::request_install(uint32_t generation, const NightCatalogMonthGroups *groups) {
    if (active()) return OperationAdmission::Busy;
    if (!pages_ || !staging() || !runtime_->staging_ready || runtime_->installing ||
        !generation || generation != runtime_->staging_generation) {
        return reject_staging(generation, "night_catalog_install_invalid");
    }

    reset_operation();
    if (groups) {
        if (groups->listing_unchanged) runtime_->staged.clear();
        for (auto &date : runtime_->staged) date.publication_group = groups->group(date.sleep_day);
        const auto &unresolved = groups->unresolved_groups;
        if (!unresolved.empty()) {
            auto &dates = runtime_->staged;
            dates.erase(std::remove_if(dates.begin(), dates.end(), [&](const auto &date) {
                return std::binary_search(unresolved.begin(), unresolved.end(), date.publication_group);
            }), dates.end());
        }

        try {
            for (const auto &review : groups->reviewed) {
                NightCatalogStagedDate marker{review.first};
                marker.publication_group = groups->group(review.first);
                marker.base_version = review.base_version;
                marker.verified_inputs = review.signature;
                marker.metadata_days = review.metadata_days;
                marker.metadata_listing = review.metadata_listing;
                runtime_->staged.push_back(marker);
            }
        } catch (const std::bad_alloc &) {
            return reject_staging(generation, "night_catalog_staging_ledger_alloc_failed");
        }
    }

    if (!runtime_->publication.start_staged(*pages_, std::move(runtime_->staged), materialized_,
                                             groups ? groups->listing_witness : 0)) {
        return reject_staging(generation, "night_catalog_staged_publication_failed");
    }

    runtime_->installing = true;
    runtime_->phase = NightCatalogStoreRuntime::Phase::PublishMonths;
    status_ = {};
    status_.state = NightCatalogStoreState::Saving;
    status_.generation = generation;
    return OperationAdmission::Accepted;
}

OperationAdmission NightCatalogStoreService::request_install(
    std::shared_ptr<const NightCatalog> compact_index,
    uint32_t generation) {
    if (!runtime_ || !read_port_ || !range_write_port_ || !write_port_ ||
        !delete_port_) {
        return OperationAdmission::Rejected;
    }
    if (active()) return OperationAdmission::Busy;
    if (!staging() || !runtime_->staging_ready || runtime_->installing) {
        return OperationAdmission::Rejected;
    }
    if (generation == 0 || generation != runtime_->staging_generation) {
        return reject_staging(generation,
                              "night_catalog_staging_generation_mismatch");
    }
    if (pages_ || !compact_index) {
        return reject_staging(generation, "night_catalog_install_invalid");
    }
    if (!blocked_layout_sources_unchanged(*compact_index)) {
        return reject_staging(generation, "report_layout_night_blocked");
    }

    for (size_t i = 0; i < compact_index->size(); ++i) {
        const NightCatalogRecord *record = compact_index->record(i);
        if (record->sources_external && !sources_stored(*record) &&
            find_staged_night(runtime_->staged, *record) ==
                runtime_->staged.size()) {
            return reject_staging(
                generation, "night_catalog_install_sources_missing_or_stale");
        }
    }

    reset_operation();
    if (!prepare_index_stream(compact_index)) {
        reset_operation();
        return reject_staging(generation,
                              "night_catalog_install_encode_failed");
    }

    runtime_->saving = compact_index;
    runtime_->installing = true;
    runtime_->phase = NightCatalogStoreRuntime::Phase::PrepareIndexChunk;
    status_ = {};
    status_.state = NightCatalogStoreState::Saving;
    status_.generation = generation;
    status_.bytes = runtime_->index_size;
    return OperationAdmission::Accepted;
}

OperationAdmission NightCatalogStoreService::request_save(
    std::shared_ptr<const NightCatalog> catalog,
    uint32_t generation,
    SleepDayId durable_sources_day,
    std::shared_ptr<const NightCatalog> persisted_index) {
    if (!layout_ready()) return OperationAdmission::Busy;
    if (!runtime_ || !read_port_ || !range_write_port_ || !write_port_) {
        return OperationAdmission::Rejected;
    }
    if (active() || staging()) return OperationAdmission::Busy;
    if (pages_ && !persisted_index) return reject_save(generation, "night_catalog_scope_missing");
    if (!catalog || generation == 0 ||
        (durable_sources_day.valid() && !catalog->find(durable_sources_day))) {
        return reject_save(generation, "night_catalog_save_invalid");
    }

    reset_operation();
    runtime_->save_baseline = persisted_index ? std::move(persisted_index) : stored_;
    if (!blocked_layout_sources_unchanged(*catalog)) {
        return reject_save(generation, "report_layout_night_blocked");
    }

    runtime_->durable_sources_day = durable_sources_day;

    // Reject dangling references before submitting any persistent writes.
    for (size_t i = 0; i < catalog->size(); ++i) {
        const NightCatalogRecord *record = catalog->record(i);
        if (!record) {
            return reject_save(generation, "night_catalog_save_invalid");
        }

        if (record->sources_external && !sources_stored(*record)) {
            return reject_save(generation,
                               "night_catalog_save_sources_missing_or_stale");
        }
    }

    runtime_->saving = std::move(catalog);
    runtime_->phase = NightCatalogStoreRuntime::Phase::PrepareWrite;
    status_ = {};
    status_.state = NightCatalogStoreState::Saving;
    status_.generation = generation;
    return OperationAdmission::Accepted;
}

namespace {

PreparedByteRead read_exact(StorageReadPort &read_port,
                            StoragePreparedRead prepared,
                            uint8_t *out,
                            size_t expected) {
    if (!prepared.valid() || prepared.length != expected ||
        (expected > 0 && !out)) {
        return {};
    }
    if (expected == 0) return {};
    return read_port.read_prepared(prepared, 0, out, expected);
}

}  // namespace

void NightCatalogStoreService::configure_layout(
    StorageScanPort &scans, StoragePathPort &paths) {
    layout_scans_ = &scans;
    layout_paths_ = &paths;
    if (runtime_) runtime_->layout_ready = false;
}

bool NightCatalogStoreService::layout_ready() const {
    return !layout_paths_ || (runtime_ && runtime_->layout_ready);
}

OperationAdmission NightCatalogStoreService::prepare_layout(uint32_t generation) {
    if (!runtime_ || !layout_paths_ || !layout_scans_ || !generation) {
        return OperationAdmission::Rejected;
    }
    if (active() || staging()) return OperationAdmission::Busy;

    reset_operation();
    layout_issues_building_.reset();
    runtime_->layout_ready = false;
    runtime_->phase = NightCatalogStoreRuntime::Phase::LayoutInspect;
    status_ = {};
    status_.state = NightCatalogStoreState::Loading;
    status_.generation = generation;
    return OperationAdmission::Accepted;
}

NightCatalogStoreService::LayoutPathResult
NightCatalogStoreService::poll_layout_path(
    StoragePathOperation operation, const char *source, const char *destination,
    StoragePathCompletion &out) {
    if (!runtime_->layout_path_ticket.valid()) {
        StoragePathCommand command;
        command.operation = operation;
        command.source = source;
        if (destination) command.destination = destination;
        command.generation = status_.generation;
        const auto submitted = layout_paths_->request(command);
        if (submitted.admission == OperationAdmission::Busy) {
            return LayoutPathResult::Pending;
        }
        if (!submitted.accepted()) {
            out = {};
            out.outcome = OperationOutcome::failed();
            copy_cstr(out.error, sizeof(out.error),
                      "report_layout_path_rejected");
            return LayoutPathResult::Failed;
        }
        runtime_->layout_path_ticket = submitted.ticket;
        return LayoutPathResult::Pending;
    }

    if (!layout_paths_->take_completion(runtime_->layout_path_ticket, out)) {
        return LayoutPathResult::Pending;
    }
    runtime_->layout_path_ticket = {};
    if (out.outcome.disposition != OperationDisposition::Succeeded) {
        return LayoutPathResult::Failed;
    }
    return LayoutPathResult::Succeeded;
}

bool NightCatalogStoreService::record_layout_issue(SleepDayId day,
                                                  const char *error) {
    if (!day.valid()) return false;
    if (layout_issues_building_ && layout_issues_building_->blocked(day)) {
        return true;
    }

    try {
        if (!layout_issues_building_) {
            layout_issues_building_ =
                std::make_shared<NightCatalogLayoutIssues>();
        }
        layout_issues_building_->days.push_back(day);
        layout_issues_building_->retryable = true;
    } catch (...) {
        return false;
    }

#ifdef ARDUINO
    char date[9] = {};
    day.format_yyyymmdd(date, sizeof(date));
    Log::logf(CAT_REPORT, LOG_WARN, "layout blocked night=%s error=%s",
              date, error && error[0] ? error : "report_layout_path_failed");
#else
    (void)error;
#endif
    return true;
}

void NightCatalogStoreService::release_layout_comparison() {
    for (auto &entries : runtime_->layout_entries) {
        std::vector<StorageScanEntryView, LargeAllocator<StorageScanEntryView>>().swap(entries);
    }
    runtime_->layout_compare_scan.reset();
    runtime_->layout_compare_bytes.reset();
}

void NightCatalogStoreService::skip_layout_conflict(const char *error) {
    // The loader's error may be borrowed; preserve it before resetting its state.
    char detail[AC_STORAGE_ERROR_MAX];
    copy_cstr(detail, sizeof(detail), error);
    runtime_->history_loader.forget_media();
    runtime_->layout_io_started = false;
    runtime_->layout_index.reset();
    runtime_->layout_retained_catalog.reset();
    release_layout_comparison();

    if (!record_layout_issue(runtime_->layout_day, detail)) {
        fail("report_layout_issues_unavailable");
    } else {
        runtime_->phase = NightCatalogStoreRuntime::Phase::LayoutSelectNight;
    }
}

void NightCatalogStoreService::finish_layout() {
    reset_operation();
    published_ = stored_;
    layout_issues_ = std::move(layout_issues_building_);
    runtime_->layout_ready = true;
    runtime_->phase = NightCatalogStoreRuntime::Phase::Ready;
    status_.state = NightCatalogStoreState::Ready;
    status_.error[0] = '\0';
}

bool NightCatalogStoreService::poll(bool allow_layout_mutation) {
    if (!runtime_ || !read_port_) return false;

    if (!layout_ready() && write_port_ &&
        !write_port_->recovery_complete()) return false;

    const bool layout_mutation =
        runtime_->phase == NightCatalogStoreRuntime::Phase::LayoutRenameRoot ||
        runtime_->phase == NightCatalogStoreRuntime::Phase::LayoutEnsureParent ||
        runtime_->phase == NightCatalogStoreRuntime::Phase::LayoutMoveNight ||
        runtime_->phase == NightCatalogStoreRuntime::Phase::LayoutRestoreIndex ||
        runtime_->phase == NightCatalogStoreRuntime::Phase::LayoutDeleteFlat ||
        runtime_->phase == NightCatalogStoreRuntime::Phase::LayoutParkParent ||
        runtime_->phase == NightCatalogStoreRuntime::Phase::LayoutParkMove ||
        runtime_->phase == NightCatalogStoreRuntime::Phase::LayoutRemoveRoot;

    if (layout_mutation && !allow_layout_mutation) return false;

    switch (runtime_->phase) {
        case NightCatalogStoreRuntime::Phase::LayoutInspect: {
            StoragePathCompletion completion;
            const LayoutPathResult result = poll_layout_path(
                StoragePathOperation::Stat, FLAT_NIGHTS_ROOT, nullptr,
                completion);
            if (result == LayoutPathResult::Pending) return false;
            if (result == LayoutPathResult::Failed) {
                fail(completion.error[0] ? completion.error
                                         : "report_layout_path_failed");
                return true;
            }

            if (completion.exists && !completion.directory) {
                fail("report_layout_backup_not_directory");
                return true;
            }
            runtime_->layout_backup_exists = completion.exists;
            runtime_->phase = NightCatalogStoreRuntime::Phase::LayoutScan;
            return true;
        }

        case NightCatalogStoreRuntime::Phase::LayoutScan: {
            if (!runtime_->layout_scan_ticket.valid()) {
                const StorageScanRoot roots[] = {
                    {REPORT_SIGNAL_STORE_ROOT, false}, {FLAT_NIGHTS_ROOT, false}};
                StorageScanCommand command;
                command.roots = roots;
                command.root_count = runtime_->layout_backup_exists ? 2 : 1;
                command.include_directories = true;
                command.generation = status_.generation;
                const auto submitted = layout_scans_->request_scan(command);
                if (submitted.admission == OperationAdmission::Busy) return false;
                if (!submitted.accepted()) {
                    fail("report_layout_scan_rejected");
                    return true;
                }
                runtime_->layout_scan_ticket = submitted.ticket;
                return true;
            }

            StorageScanCompletion completion;
            if (!layout_scans_->take_completion(runtime_->layout_scan_ticket, completion)) return false;
            runtime_->layout_scan_ticket = {};
            if (completion.outcome.disposition != OperationDisposition::Succeeded ||
                !completion.snapshot) {
                fail(completion.error[0] ? completion.error : "report_layout_scan_failed");
                return true;
            }

            runtime_->layout_scan = std::move(completion.snapshot);
            bool flat = false;
            bool years = false;
            for (size_t i = 0; i < runtime_->layout_scan->size(); ++i) {
                StorageScanEntryView entry;
                runtime_->layout_scan->entry(i, entry);
                const char *name = nullptr;
                if (entry.root_index != 0 || !entry.directory ||
                    !layout_root_child(entry, REPORT_SIGNAL_STORE_ROOT,
                                       &name)) {
                    continue;
                }

                SleepDayId day;
                flat |= entry.directory && SleepDayId::from_yyyymmdd(name, day);
                years |= layout_year_directory(name);
            }

            runtime_->layout_cursor = 0;
            runtime_->layout_scan_root = runtime_->layout_backup_exists ? 1 : 0;
            runtime_->layout_unknown_entries = false;
            if (!runtime_->layout_backup_exists && flat && !years) {
                runtime_->phase = NightCatalogStoreRuntime::Phase::LayoutRenameRoot;
            } else if (runtime_->layout_backup_exists || flat) {
                runtime_->phase = NightCatalogStoreRuntime::Phase::LayoutSelectNight;
            } else {
                finish_layout();
            }
            return true;
        }

        case NightCatalogStoreRuntime::Phase::LayoutRenameRoot: {
            StoragePathCompletion completion;
            const LayoutPathResult result = poll_layout_path(
                StoragePathOperation::Move, REPORT_SIGNAL_STORE_ROOT,
                FLAT_NIGHTS_ROOT, completion);
            if (result == LayoutPathResult::Pending) return false;
            if (result == LayoutPathResult::Failed) {
                fail(completion.error[0] ? completion.error
                                         : "report_layout_path_failed");
                return true;
            }

            runtime_->layout_backup_exists = true;
            runtime_->layout_scan.reset();
            runtime_->layout_cursor = 0;
            runtime_->phase = NightCatalogStoreRuntime::Phase::LayoutScan;
            return true;
        }

        case NightCatalogStoreRuntime::Phase::LayoutSelectNight: {
            if (runtime_->layout_cursor == runtime_->layout_scan->size()) {
                if (runtime_->layout_scan_root == 1) {
                    runtime_->layout_scan_root = 0;
                    runtime_->layout_cursor = 0;
                    return true;
                }

                if (runtime_->layout_unknown_entries ||
                    (layout_issues_building_ &&
                     !layout_issues_building_->days.empty())) {
                    finish_layout();
                } else if (runtime_->layout_backup_exists) {
                    runtime_->phase = NightCatalogStoreRuntime::Phase::LayoutRemoveRoot;
                } else {
                    finish_layout();
                }
                return true;
            }

            StorageScanEntryView entry;
            runtime_->layout_scan->entry(runtime_->layout_cursor++, entry);
            if (entry.root_index != runtime_->layout_scan_root) return true;

            const char *root = entry.root_index == 0
                ? REPORT_SIGNAL_STORE_ROOT
                : entry.root_index == 1 ? FLAT_NIGHTS_ROOT : nullptr;
            const char *name = nullptr;
            if (!root || !layout_root_child(entry, root, &name)) return true;

            if (!entry.directory ||
                !SleepDayId::from_yyyymmdd(name, runtime_->layout_day)) {
                if (entry.root_index == 0 && entry.directory &&
                    layout_year_directory(name)) {
                    return true;
                }
                runtime_->layout_unknown_entries = true;
                return true;
            }

            if (layout_issues_building_ &&
                layout_issues_building_->blocked(runtime_->layout_day)) {
                return true;
            }

            runtime_->layout_source_root_index = entry.root_index;
            char previous[9] = {};
            char current[9] = {};
            runtime_->layout_parent_day.format_yyyymmdd(previous, sizeof(previous));
            runtime_->layout_day.format_yyyymmdd(current, sizeof(current));
            runtime_->layout_parent_depth = !previous[0] ? 0 :
                (strncmp(previous, current, 4) == 0 ? 2 : 1);
            runtime_->phase = previous[0] && strncmp(previous, current, 6) == 0
                ? NightCatalogStoreRuntime::Phase::LayoutMoveNight
                : NightCatalogStoreRuntime::Phase::LayoutEnsureParent;
            return true;
        }

        case NightCatalogStoreRuntime::Phase::LayoutEnsureParent:
        case NightCatalogStoreRuntime::Phase::LayoutMoveNight: {
            char destination[AC_STORAGE_PATH_MAX];
            if (!report_signal_store_night_directory(runtime_->layout_day,
                                                     destination, sizeof(destination))) {
                fail("report_layout_path_invalid");
                return true;
            }

            StoragePathCompletion completion;
            if (runtime_->phase == NightCatalogStoreRuntime::Phase::LayoutEnsureParent) {
                const size_t suffix[] = {0, 5, 8};
                destination[strlen(REPORT_SIGNAL_STORE_ROOT) +
                    suffix[runtime_->layout_parent_depth]] = '\0';
                const LayoutPathResult result = poll_layout_path(
                    StoragePathOperation::EnsureDirectory, destination,
                    nullptr, completion);
                if (result == LayoutPathResult::Pending) return false;
                if (result == LayoutPathResult::Failed) {
                    if (!record_layout_issue(runtime_->layout_day, completion.error)) {
                        fail("report_layout_issues_unavailable");
                    } else {
                        runtime_->phase =
                            NightCatalogStoreRuntime::Phase::LayoutSelectNight;
                    }
                    return true;
                }

                if (++runtime_->layout_parent_depth == 3) {
                    runtime_->layout_parent_day = runtime_->layout_day;
                    runtime_->phase = NightCatalogStoreRuntime::Phase::LayoutMoveNight;
                }
            } else {
                char day[9];
                char source[AC_STORAGE_PATH_MAX];
                runtime_->layout_day.format_yyyymmdd(day, sizeof(day));
                const char *source_root = runtime_->layout_source_root_index == 0
                    ? REPORT_SIGNAL_STORE_ROOT
                    : FLAT_NIGHTS_ROOT;
                storage_append_child_path(source_root, day, source,
                                          sizeof(source));
                const LayoutPathResult result = poll_layout_path(
                    StoragePathOperation::Move, source, destination,
                    completion);
                if (result == LayoutPathResult::Pending) return false;
                if (result == LayoutPathResult::Failed) {
                    if (strcmp(completion.error, "destination_exists") == 0 &&
                        range_write_port_ && write_port_ && delete_port_) {
                        copy_cstr(runtime_->layout_flat, sizeof(runtime_->layout_flat), source);
                        copy_cstr(runtime_->layout_retained, sizeof(runtime_->layout_retained), destination);
                        runtime_->layout_io_started = false;
                        runtime_->layout_replace_retained = false;
                        runtime_->phase = NightCatalogStoreRuntime::Phase::LayoutLoadIndex;
                        return true;
                    }

                    if (!record_layout_issue(runtime_->layout_day, completion.error)) {
                        fail("report_layout_issues_unavailable");
                    } else {
                        runtime_->phase =
                            NightCatalogStoreRuntime::Phase::LayoutSelectNight;
                    }
                    return true;
                }

                runtime_->phase = NightCatalogStoreRuntime::Phase::LayoutSelectNight;
            }
            return true;
        }

        case NightCatalogStoreRuntime::Phase::LayoutLoadIndex:
        case NightCatalogStoreRuntime::Phase::LayoutLoadRetained:
        case NightCatalogStoreRuntime::Phase::LayoutLoadFlat: {
            auto &loader = runtime_->history_loader;
            const bool index = runtime_->phase == NightCatalogStoreRuntime::Phase::LayoutLoadIndex;
            const bool flat = runtime_->phase == NightCatalogStoreRuntime::Phase::LayoutLoadFlat;
            if (index && pages_) {
                using Page = NightCatalogPageStorage::State;
                if (!runtime_->layout_io_started) {
                    if (!pages_->load(runtime_->layout_day)) {
                        skip_layout_conflict("report_layout_month_unavailable");
                    } else runtime_->layout_io_started = true;
                    return true;
                }
                if (pages_->state() == Page::Error) {
                    skip_layout_conflict("report_layout_month_unavailable");
                    return true;
                }
                if (pages_->state() != Page::Loaded) return pages_->poll();

                const auto &month = *pages_->loaded();
                runtime_->layout_io_started = false;
                if (month.removed(runtime_->layout_day)) {
                    runtime_->layout_parent_depth = 0;
                    runtime_->layout_park_slot = 0;
                    runtime_->phase = NightCatalogStoreRuntime::Phase::LayoutParkParent;
                } else {
                    runtime_->layout_index = month.records();
                    runtime_->phase = NightCatalogStoreRuntime::Phase::LayoutLoadRetained;
                }
                return true;
            }
            if (!runtime_->layout_io_started) {
                if (index && stored_) {
                    runtime_->layout_index = stored_;
                    runtime_->phase = NightCatalogStoreRuntime::Phase::LayoutLoadRetained;
                    return true;
                }

                loader.begin(*read_port_, *range_write_port_, *write_port_);
                char path[AC_STORAGE_PATH_MAX];
                storage_append_child_path(flat ? runtime_->layout_flat : runtime_->layout_retained,
                                          "sources.bin", path, sizeof(path));
                const auto admitted = index ? loader.request_load(status_.generation)
                    : loader.start_load(path, runtime_->layout_day, status_.generation, StorageReadLane::Report,
                                        pages_ ? ReadScope::PreserveWire : ReadScope::Snapshot);
                if (admitted == OperationAdmission::Busy) return false;
                if (admitted != OperationAdmission::Accepted) {
                    skip_layout_conflict("report_layout_read_rejected");
                    return true;
                }
                runtime_->layout_io_started = true;
            }

            const bool worked = loader.poll();
            if (loader.active()) return worked;
            if (loader.status().state != NightCatalogStoreState::Ready) {
                if (!index && loader.status().unusable_sources()) {
                    loader.forget_media();
                    runtime_->layout_io_started = false;
                    if (!flat) {
                        runtime_->phase = NightCatalogStoreRuntime::Phase::LayoutLoadFlat;
                    } else {
                        // Neither directory is proven rebuildable. Preserve both
                        // without keeping the night behind a migration retry gate.
                        runtime_->layout_parent_depth = 0;
                        runtime_->layout_park_slot = 0;
                        runtime_->phase = NightCatalogStoreRuntime::Phase::LayoutParkParent;
                    }
                    return true;
                }
                skip_layout_conflict(loader.status().error);
                return true;
            }

            runtime_->layout_io_started = false;
            if (index) {
                runtime_->layout_index = loader.take_snapshot();
                stored_ = runtime_->layout_index;
                runtime_->phase = NightCatalogStoreRuntime::Phase::LayoutLoadRetained;
            } else {
                runtime_->layout_retained_catalog = loader.take_snapshot();
                if (!pages_) loader.forget_media();
                runtime_->layout_replace_retained = flat;
                runtime_->phase = flat ? NightCatalogStoreRuntime::Phase::LayoutRestoreIndex
                                      : NightCatalogStoreRuntime::Phase::LayoutCompareScan;
            }
            return true;
        }

        case NightCatalogStoreRuntime::Phase::LayoutCompareScan: {
            if (!runtime_->layout_scan_ticket.valid()) {
                const StorageScanRoot roots[] = {
                    {runtime_->layout_flat, true}, {runtime_->layout_retained, true}};
                StorageScanCommand command;
                command.roots = roots;
                command.root_count = 2;
                command.include_directories = true;
                command.generation = status_.generation;
                const auto submitted = layout_scans_->request_scan(command);
                if (submitted.admission == OperationAdmission::Busy) return false;
                if (!submitted.accepted()) {
                    skip_layout_conflict("report_layout_compare_scan_rejected");
                    return true;
                }
                runtime_->layout_scan_ticket = submitted.ticket;
                return true;
            }

            StorageScanCompletion completion;
            if (!layout_scans_->take_completion(runtime_->layout_scan_ticket, completion)) return false;
            runtime_->layout_scan_ticket = {};
            if (completion.outcome.disposition != OperationDisposition::Succeeded || !completion.snapshot) {
                skip_layout_conflict(completion.error[0] ? completion.error : "report_layout_compare_scan_failed");
                return true;
            }

            runtime_->layout_compare_scan = std::move(completion.snapshot);
            try {
                for (size_t i = 0; i < runtime_->layout_compare_scan->size(); ++i) {
                    StorageScanEntryView entry;
                    runtime_->layout_compare_scan->entry(i, entry);
                    runtime_->layout_entries[entry.root_index].push_back(entry);
                }
                for (auto &entries : runtime_->layout_entries) {
                    std::sort(entries.begin(), entries.end(), [](const auto &a, const auto &b) {
                        return strcmp(a.path, b.path) < 0;
                    });
                }
            } catch (const std::bad_alloc &) {
                skip_layout_conflict("report_layout_compare_alloc_failed");
                return true;
            }

            runtime_->layout_equal = runtime_->layout_entries[0].size() == runtime_->layout_entries[1].size();
            runtime_->layout_compare_cursor = 0;
            runtime_->layout_compare_offset = 0;
            runtime_->layout_compare_side = 0;
            runtime_->phase = NightCatalogStoreRuntime::Phase::LayoutCompareFiles;
            return true;
        }

        case NightCatalogStoreRuntime::Phase::LayoutCompareFiles: {
            if (!runtime_->layout_equal ||
                runtime_->layout_compare_cursor == runtime_->layout_entries[0].size()) {
                release_layout_comparison();
                runtime_->phase = NightCatalogStoreRuntime::Phase::LayoutRestoreIndex;
                return true;
            }

            const auto &a = runtime_->layout_entries[0][runtime_->layout_compare_cursor];
            const auto &b = runtime_->layout_entries[1][runtime_->layout_compare_cursor];
            if (a.directory != b.directory || (!a.directory && a.size != b.size) ||
                strcmp(a.path + strlen(runtime_->layout_flat),
                       b.path + strlen(runtime_->layout_retained)) != 0) {
                runtime_->layout_equal = false;
                return true;
            }
            if (a.directory || runtime_->layout_compare_offset == a.size) {
                ++runtime_->layout_compare_cursor;
                runtime_->layout_compare_offset = 0;
                return true;
            }

            const auto &entry = runtime_->layout_compare_side == 0 ? a : b;
            const size_t length = static_cast<size_t>(std::min<uint64_t>(
                AC_STORAGE_RANGE_WRITE_STEP_BYTES, entry.size - runtime_->layout_compare_offset));
            if (!runtime_->read_ticket.valid() && !runtime_->prepared.valid()) {
                StorageReadCommand command;
                command.path = entry.path;
                command.offset = runtime_->layout_compare_offset;
                command.length = length;
                command.generation = status_.generation;
                const auto submitted = read_port_->request_read(command);
                if (submitted.admission == OperationAdmission::Busy) return false;
                if (!submitted.accepted()) {
                    skip_layout_conflict("report_layout_compare_read_rejected");
                    return true;
                }
                runtime_->read_ticket = submitted.ticket;
                return true;
            }

            if (runtime_->read_ticket.valid()) {
                StorageReadCompletion completion;
                if (!read_port_->take_completion(runtime_->read_ticket, completion)) return false;
                runtime_->read_ticket = {};
                runtime_->prepared = completion.prepared;
                if (completion.outcome.disposition != OperationDisposition::Succeeded ||
                    completion.file_size != entry.size || completion.modified != entry.modified) {
                    if (runtime_->prepared.valid()) read_port_->release_prepared(runtime_->prepared);
                    runtime_->prepared = {};
                    skip_layout_conflict(completion.error[0] ? completion.error : "report_layout_compare_changed");
                    return true;
                }
            }

            const auto view = read_port_->view_prepared(runtime_->prepared);
            if (view.state == PreparedByteReadState::Retry) return false;
            bool accepted = view.valid() && view.length == length;
            if (accepted && runtime_->layout_compare_side == 0) {
                if (!runtime_->layout_compare_bytes) {
                    runtime_->layout_compare_bytes = LargeByteBuffer::allocate_shared(AC_STORAGE_RANGE_WRITE_STEP_BYTES);
                }
                accepted = runtime_->layout_compare_bytes != nullptr;
                if (accepted) memcpy(runtime_->layout_compare_bytes->data(), view.data, length);
            } else if (accepted) {
                runtime_->layout_equal = memcmp(runtime_->layout_compare_bytes->data(), view.data, length) == 0;
            }
            read_port_->release_prepared(runtime_->prepared);
            runtime_->prepared = {};
            if (!accepted) {
                skip_layout_conflict("report_layout_compare_read_failed");
                return true;
            }

            runtime_->layout_compare_side ^= 1;
            if (runtime_->layout_compare_side == 0) runtime_->layout_compare_offset += length;
            return true;
        }

        case NightCatalogStoreRuntime::Phase::LayoutRestoreIndex: {
            auto &writer = runtime_->history_loader;
            if (pages_ && !runtime_->layout_io_started) {
                const auto *installed = runtime_->layout_index
                    ? runtime_->layout_index->find(runtime_->layout_day) : nullptr;
                if (installed) {
                    // The pinned monthly decision wins over either layout,
                    // including a different sources.bin left by a downgrade.
                    const auto *source = runtime_->layout_retained_catalog->find(runtime_->layout_day);
                    const bool matches = installed->source_revision == source->source_revision &&
                                         installed->source_flags == source->source_flags;
                    if (!matches) runtime_->layout_replace_retained = false;
                    writer.forget_media();
                    runtime_->layout_retained_catalog.reset();
                    runtime_->layout_index.reset();
                    runtime_->layout_parent_depth = 0;
                    runtime_->layout_park_slot = 0;
                    runtime_->phase = matches && !runtime_->layout_equal && !runtime_->layout_replace_retained
                        ? NightCatalogStoreRuntime::Phase::LayoutDeleteFlat
                        : NightCatalogStoreRuntime::Phase::LayoutParkParent;
                    return true;
                }
                const auto *unmoved_winner = runtime_->layout_replace_retained ? runtime_->layout_flat : nullptr;
                if (!pages_->stage_layout_source(*runtime_->layout_retained_catalog, writer.take_preserved_wire(),
                                                 materialized_.get(), unmoved_winner)) {
                    skip_layout_conflict("report_layout_index_restore_failed");
                    return true;
                }
                runtime_->layout_io_started = true;
                runtime_->layout_index.reset();
                runtime_->layout_retained_catalog.reset();
            } else if (!runtime_->layout_io_started) {
                const auto restored = NightCatalogBuilder::upsert_night(
                    *runtime_->layout_index, *runtime_->layout_retained_catalog, runtime_->layout_day);

                // The winner stays discoverable until the final directory move.
                // Other embedded legacy sources still need externalization.
                if (!restored ||
                    writer.request_save(restored, status_.generation,
                                        runtime_->layout_day, runtime_->layout_index) !=
                        OperationAdmission::Accepted) {
                    skip_layout_conflict("report_layout_index_restore_failed");
                    return true;
                }
                runtime_->layout_io_started = true;
                runtime_->layout_index.reset();
                runtime_->layout_retained_catalog.reset();
            }

            if (pages_) {
                using Page = NightCatalogPageStorage::State;
                if (pages_->state() == Page::Staged) {
                    if (!pages_->commit()) skip_layout_conflict("report_layout_month_commit_failed");
                    return true;
                }
                if (pages_->state() == Page::Error) {
                    skip_layout_conflict("report_layout_month_unavailable");
                    return true;
                }
                if (pages_->state() != Page::Ready) return pages_->poll();
            } else {
                const bool worked = writer.poll();
                if (writer.active()) return worked;
                if (writer.status().state != NightCatalogStoreState::Ready) {
                    skip_layout_conflict(writer.status().error);
                    return true;
                }
                published_ = stored_ = writer.take_snapshot();
            }

            writer.forget_media();
            runtime_->layout_io_started = false;
            runtime_->layout_parent_depth = 0;
            runtime_->layout_park_slot = 0;
            runtime_->phase = runtime_->layout_equal || runtime_->layout_replace_retained
                ? NightCatalogStoreRuntime::Phase::LayoutParkParent
                : NightCatalogStoreRuntime::Phase::LayoutDeleteFlat;
            return true;
        }

        case NightCatalogStoreRuntime::Phase::LayoutDeleteFlat: {
            if (!runtime_->delete_id) {
                const char *name = strrchr(runtime_->layout_flat, '/') + 1;
                const char *root = runtime_->layout_source_root_index == 0
                    ? REPORT_SIGNAL_STORE_ROOT : FLAT_NIGHTS_ROOT;
                char error[AC_STORAGE_ERROR_MAX] = {};
                if (!delete_port_->start_selected(root, &name, 1, &runtime_->delete_id, error, sizeof(error))) {
                    if (delete_port_->active()) return false;
                    skip_layout_conflict(error[0] ? error : "report_layout_delete_rejected");
                }
                return true;
            }

            StorageDeleteStatus status;
            if (!delete_port_->status(status, 0) || status.id != runtime_->delete_id ||
                status.state == StorageDeleteState::Deleting) return false;
            runtime_->delete_id = 0;
            if (status.state != StorageDeleteState::Done) {
                skip_layout_conflict(status.error[0] ? status.error : "report_layout_delete_failed");
            } else {
                runtime_->layout_parent_day = {};
                runtime_->phase = NightCatalogStoreRuntime::Phase::LayoutSelectNight;
            }
            return true;
        }

        case NightCatalogStoreRuntime::Phase::LayoutParkParent:
        case NightCatalogStoreRuntime::Phase::LayoutParkInspect:
        case NightCatalogStoreRuntime::Phase::LayoutParkMove: {
            char day[9];
            runtime_->layout_day.format_yyyymmdd(day, sizeof(day));
            snprintf(runtime_->layout_park, sizeof(runtime_->layout_park), "%s/%.4s/%.2s/%.2s/%lu",
                     AC_STORAGE_RETAINED_LINKS_ROOT, day, day + 4, day + 6,
                     static_cast<unsigned long>(runtime_->layout_park_slot));

            StoragePathCompletion completion;
            const auto phase = runtime_->phase;
            LayoutPathResult result;
            if (phase == NightCatalogStoreRuntime::Phase::LayoutParkParent) {
                const size_t suffix[] = {0, 5, 8, 11};
                runtime_->layout_park[strlen(AC_STORAGE_RETAINED_LINKS_ROOT) + suffix[runtime_->layout_parent_depth]] = '\0';
                result = poll_layout_path(StoragePathOperation::EnsureDirectory,
                    runtime_->layout_park, nullptr, completion);
            } else if (phase == NightCatalogStoreRuntime::Phase::LayoutParkInspect) {
                result = poll_layout_path(StoragePathOperation::Stat,
                    runtime_->layout_park, nullptr, completion);
            } else {
                result = poll_layout_path(StoragePathOperation::Move,
                    runtime_->layout_replace_retained ? runtime_->layout_retained : runtime_->layout_flat,
                    runtime_->layout_park, completion);
            }
            if (result == LayoutPathResult::Pending) return false;
            if (result == LayoutPathResult::Failed) {
                skip_layout_conflict(completion.error);
                return true;
            }

            if (phase == NightCatalogStoreRuntime::Phase::LayoutParkParent) {
                if (++runtime_->layout_parent_depth == 4) {
                    runtime_->phase = NightCatalogStoreRuntime::Phase::LayoutParkInspect;
                }
            } else if (phase == NightCatalogStoreRuntime::Phase::LayoutParkInspect) {
                if (!completion.exists) {
                    runtime_->phase = NightCatalogStoreRuntime::Phase::LayoutParkMove;
                } else if (++runtime_->layout_park_slot == 0) {
                    skip_layout_conflict("report_layout_park_slots_exhausted");
                }
            } else {
                runtime_->layout_parent_day = {};
                runtime_->phase = runtime_->layout_replace_retained
                    ? NightCatalogStoreRuntime::Phase::LayoutMoveNight
                    : NightCatalogStoreRuntime::Phase::LayoutSelectNight;
            }
            return true;
        }

        case NightCatalogStoreRuntime::Phase::LayoutRemoveRoot: {
            StoragePathCompletion completion;
            const LayoutPathResult result = poll_layout_path(
                StoragePathOperation::RemoveEmptyDirectory, FLAT_NIGHTS_ROOT,
                nullptr, completion);
            if (result == LayoutPathResult::Pending) return false;
            if (result == LayoutPathResult::Failed) {
                fail(completion.error[0] ? completion.error
                                         : "report_layout_path_failed");
                return true;
            }

            finish_layout();
            return true;
        }

        case NightCatalogStoreRuntime::Phase::Idle:
        case NightCatalogStoreRuntime::Phase::Ready:
        case NightCatalogStoreRuntime::Phase::Error:
            if (runtime_->cleanup_pending && delete_port_) {
                runtime_->phase = NightCatalogStoreRuntime::Phase::CleanupStartDelete;
                status_.state = NightCatalogStoreState::Saving;
                status_.bytes = 0;
                status_.error[0] = '\0';
                return true;
            }
            return false;

        case NightCatalogStoreRuntime::Phase::CleanupStartDelete: {
            if (!delete_port_) {
                if (runtime_->staging) {
                    fail("night_catalog_staging_cleanup_unavailable");
                } else {
                    runtime_->cleanup_pending = false;
                    runtime_->phase = published_
                        ? NightCatalogStoreRuntime::Phase::Ready
                        : NightCatalogStoreRuntime::Phase::Idle;
                }
                return true;
            }
            if (delete_port_->active()) return false;

            const char *names[] = {"catalog-staging"};
            char error[AC_STORAGE_ERROR_MAX] = {};
            if (!delete_port_->start_selected(
                    "/aircannect/report", names, 1,
                    &runtime_->delete_id, error, sizeof(error))) {
                if (delete_port_->active() || !error[0] ||
                    strstr(error, "busy") ||
                    strstr(error, "unavailable")) {
                    return false;
                }
                if (runtime_->staging) {
                    fail(error[0] ? error : "night_catalog_staging_cleanup_failed");
                } else {
                    runtime_->phase = NightCatalogStoreRuntime::Phase::Error;
                    status_.state = NightCatalogStoreState::Error;
                    copy_cstr(status_.error, sizeof(status_.error), error);
                }
                return true;
            }

            runtime_->cleanup_cancelled = false;
            runtime_->phase = NightCatalogStoreRuntime::Phase::CleanupWaitDelete;
            return true;
        }

        case NightCatalogStoreRuntime::Phase::CleanupWaitDelete: {
            StorageDeleteStatus deletion;
            if (!delete_port_->status(deletion, 0)) return false;
            if (deletion.id != runtime_->delete_id) {
                if (delete_port_->active()) return false;
                runtime_->delete_id = 0;
                fail("night_catalog_staging_cleanup_status_lost");
                return true;
            }
            if (deletion.state == StorageDeleteState::Deleting) return false;

            runtime_->delete_id = 0;
            if (runtime_->cleanup_cancelled) {
                runtime_->cleanup_cancelled = false;
                runtime_->phase = NightCatalogStoreRuntime::Phase::Ready;
                status_.state = NightCatalogStoreState::Ready;
                status_.bytes = 0;
                status_.error[0] = '\0';
                return true;
            }
            if (deletion.state != StorageDeleteState::Done) {
                // The delete service reports a missing fixed base as
                // not_directory. No staging child can exist in that case.
                if (deletion.state == StorageDeleteState::Error &&
                    strcmp(deletion.error, "not_directory") == 0) {
                    runtime_->cleanup_pending = false;
                    runtime_->staging_root_clean = true;
                    runtime_->index_stage_touched = false;
                    runtime_->staging_ready = runtime_->staging;
                    runtime_->phase = NightCatalogStoreRuntime::Phase::Ready;
                    status_.state = NightCatalogStoreState::Ready;
                    status_.error[0] = '\0';
                    return true;
                }
                if (runtime_->staging) {
                    fail(deletion.error[0]
                             ? deletion.error
                             : "night_catalog_staging_cleanup_failed");
                } else {
                    runtime_->phase = NightCatalogStoreRuntime::Phase::Error;
                    status_.state = NightCatalogStoreState::Error;
                    copy_cstr(status_.error, sizeof(status_.error),
                              deletion.error[0]
                                  ? deletion.error
                                  : "night_catalog_staging_cleanup_failed");
                }
                return true;
            }

            runtime_->cleanup_pending = false;
            runtime_->staging_root_clean = true;
            runtime_->index_stage_touched = false;
            runtime_->staging_ready = runtime_->staging;
            runtime_->phase = NightCatalogStoreRuntime::Phase::Ready;
            status_.state = NightCatalogStoreState::Ready;
            status_.error[0] = '\0';
            return true;
        }

        case NightCatalogStoreRuntime::Phase::WaitHeader: {
            if (!runtime_->prepared.valid()) {
                StorageReadCompletion completion;
                if (!read_port_->take_completion(runtime_->read_ticket,
                                                  completion)) {
                    return false;
                }
                runtime_->read_ticket = {};

                if (completion.outcome.disposition !=
                        OperationDisposition::Succeeded ||
                    !completion.prepared.valid()) {
                    if (completion.prepared.valid()) {
                        read_port_->release_prepared(completion.prepared);
                    }
                    fail(completion.error[0]
                             ? completion.error
                             : "night_catalog_load_header_failed");
                    return true;
                }
                runtime_->prepared = completion.prepared;
                runtime_->read_file_size = completion.file_size;
                runtime_->read_modified = completion.modified;
            }

            const PreparedByteRead read = read_exact(
                *read_port_, runtime_->prepared, runtime_->header,
                sizeof(runtime_->header));
            if (read.state == PreparedByteReadState::Retry) return false;

            read_port_->release_prepared(runtime_->prepared);
            runtime_->prepared = {};
            if (runtime_->read_file_size < sizeof(runtime_->header)) {
                fail("night_catalog_load_header_invalid");
                return true;
            }
            if (read.state != PreparedByteReadState::Data || read.bytes != sizeof(runtime_->header)) {
                fail("night_catalog_load_header_failed");
                return true;
            }
            if (!NightCatalogFileCodec::inspect(runtime_->header,
                                                sizeof(runtime_->header),
                                                runtime_->file_info) ||
                runtime_->file_info.total_bytes != runtime_->read_file_size) {
                fail("night_catalog_load_header_invalid");
                return true;
            }

            if (runtime_->scope == ReadScope::Page && runtime_->file_info.record_count > 31) {
                fail("night_catalog_load_header_invalid");
                return true;
            }
            if (runtime_->scope == ReadScope::PreserveWire) {
                runtime_->wire.bytes = LargeByteBuffer::copy_and_freeze(runtime_->header, sizeof(runtime_->header));
                try {
                    runtime_->wire_body = std::allocate_shared<StorageWriteBuffers>(
                        LargeAllocator<StorageWriteBuffers>());
                } catch (const std::bad_alloc &) {
                    fail("night_catalog_load_alloc_failed");
                    return true;
                }
                const size_t chunks = runtime_->file_info.body_bytes / (16 * 1024) +
                    (runtime_->file_info.body_bytes % (16 * 1024) != 0);
                if (!runtime_->wire.bytes || !runtime_->wire_body || !runtime_->wire_body->allocate(chunks)) {
                    fail("night_catalog_load_alloc_failed");
                    return true;
                }
                runtime_->wire.buffers = runtime_->wire_body;
            }
            if (runtime_->scope == ReadScope::LegacyDirectory) {
                runtime_->months.start_directory(runtime_->file_info, std::move(runtime_->directory_store));
            } else if (runtime_->scope == ReadScope::LegacyMonth) {
                if (legacy_directory_->size_ != runtime_->read_file_size ||
                    legacy_directory_->modified_ != runtime_->read_modified) {
                    legacy_directory_.reset();
                    fail("night_catalog_legacy_directory_stale");
                    return true;
                }

                if (!runtime_->months.select(runtime_->file_info, *legacy_directory_, runtime_->selected_month)) {
                    auto empty = NightCatalogBuilder::build({});
                    if (!empty) fail("night_catalog_load_alloc_failed");
                    else finish_load(std::move(empty));
                    return true;
                }
            } else if (runtime_->uses_month_input()) {
                if (runtime_->scope == ReadScope::Snapshot) {
                    runtime_->legacy_index = NightCatalog::create();
                    if (!runtime_->legacy_index) {
                        fail("night_catalog_load_alloc_failed");
                        return true;
                    }
                }
                runtime_->months.start(runtime_->file_info);
            } else if (!runtime_->decoder.begin_page(runtime_->file_info, nullptr, runtime_->scope == ReadScope::Page)) {
                fail(runtime_->decoder.allocation_failed()
                     ? "night_catalog_load_alloc_failed" : "night_catalog_load_decode_failed");
                return true;
            }
            runtime_->phase = NightCatalogStoreRuntime::Phase::SubmitBody;
            status_.bytes = runtime_->file_info.total_bytes;
            return true;
        }

        case NightCatalogStoreRuntime::Phase::SubmitBody: {
            if (runtime_->uses_month_input()) {
                using State = NightCatalogMonthInput::State;
                auto &months = runtime_->months;
                if (const auto *row = months.unchecked_summary()) {
                    if (runtime_->retained_read) {
                        read_port_->release_handle();
                        runtime_->retained_read = false;
                    }

                    ReportCalendarLookup result;
                    const bool worked = poll_report_calendar_lookup(runtime_->calendar_metadata, row->day,
                        row->revision, status_.generation, runtime_->read_lane, result);

                    if (result == ReportCalendarLookup::Pending) return worked;
                    if (result == ReportCalendarLookup::Failed) {
                        const auto *error = runtime_->calendar_metadata.status().error;
                        fail(error[0] ? error : "night_catalog_calendar_metadata_read_failed");
                    } else months.finish_summary(result == ReportCalendarLookup::Visible);
                    return true;
                }

                if (months.state() == State::Month) {
                    if (runtime_->scope == ReadScope::LegacyMonths) return false;
                    if (runtime_->scope == ReadScope::LegacyMonth) {
                        finish_load(months.take_month());
                        return true;
                    }
                    if (!runtime_->legacy_index->append_block(months.take_month())) {
                        fail("night_catalog_load_alloc_failed");
                    }
                    return true;
                }
                if (months.state() == State::End) {
                    if (runtime_->scope == ReadScope::LegacyDirectory) {
                        auto dir = months.take_directory();
                        dir->size_ = runtime_->read_file_size;
                        dir->modified_ = runtime_->read_modified;
                        legacy_directory_ = std::move(dir);
                    }
                    if (!runtime_->legacy_index) {
                        reset_operation();
                        runtime_->phase = NightCatalogStoreRuntime::Phase::Ready;
                        status_.state = NightCatalogStoreState::Ready;
                    } else {
                        finish_load(std::move(runtime_->legacy_index));
                    }
                    return true;
                }
                if (months.state() != State::Read) {
                    fail(months.state() == State::NoMemory
                         ? "night_catalog_load_alloc_failed" : "night_catalog_load_decode_failed");
                    return true;
                }
            } else if (runtime_->read_offset == runtime_->file_info.body_bytes) {
                finish_load(runtime_->decoder.take_result());
                return true;
            }

            StorageReadCommand command;
            command.path = runtime_->path;
            command.offset = NightCatalogFileCodec::HeaderBytes + runtime_->read_offset;
            command.length = std::min<size_t>(16 * 1024,
                runtime_->file_info.body_bytes - runtime_->read_offset);
            if (runtime_->uses_month_input()) {
                const auto range = runtime_->months.range();
                command.offset = range.offset;
                command.length = range.length;
            }
            command.retain_handle = true;
            command.lane = runtime_->read_lane;
            command.generation = status_.generation;

            const OperationSubmission submission =
                read_port_->request_read(command);
            if (submission.admission == OperationAdmission::Busy) return false;
            if (!submission.accepted()) {
                fail("night_catalog_load_body_rejected");
                return true;
            }

            runtime_->read_ticket = submission.ticket;
            runtime_->retained_read = true;
            runtime_->read_length = command.length;
            runtime_->phase = NightCatalogStoreRuntime::Phase::WaitBody;
            return true;
        }

        case NightCatalogStoreRuntime::Phase::WaitBody: {
            if (!runtime_->prepared.valid()) {
                StorageReadCompletion completion;
                if (!read_port_->take_completion(runtime_->read_ticket,
                                                  completion)) {
                    return false;
                }
                runtime_->read_ticket = {};

                if (completion.outcome.disposition !=
                        OperationDisposition::Succeeded ||
                    !completion.prepared.valid() ||
                    completion.prepared.length != runtime_->read_length ||
                    completion.file_size != runtime_->read_file_size ||
                    completion.modified != runtime_->read_modified) {
                    if (completion.prepared.valid()) {
                        read_port_->release_prepared(completion.prepared);
                    }
                    fail(completion.error[0]
                             ? completion.error
                             : "night_catalog_load_body_failed");
                    return true;
                }
                runtime_->prepared = completion.prepared;
            }

            const auto read = read_port_->view_prepared(runtime_->prepared);
            if (read.state == PreparedByteReadState::Retry) return false;

            if (!read.valid() || read.length != runtime_->read_length) {
                fail("night_catalog_load_body_failed");
                return true;
            }
            if (runtime_->uses_month_input()) {
                runtime_->months.accept(read.data, read.length);
                read_port_->release_prepared(runtime_->prepared);
                runtime_->prepared = {};
                runtime_->phase = NightCatalogStoreRuntime::Phase::SubmitBody;
                return true;
            }
            const bool accepted = runtime_->decoder.append(read.data, read.length);
            if (accepted && runtime_->scope == ReadScope::PreserveWire) {
                auto *slot = runtime_->wire_body->append();
                if (!slot || !(*slot = LargeByteBuffer::copy_and_freeze(read.data, read.length))) {
                    fail("night_catalog_load_alloc_failed");
                    return true;
                }
            }
            read_port_->release_prepared(runtime_->prepared);
            runtime_->prepared = {};
            if (!accepted) {
                fail(runtime_->decoder.allocation_failed()
                     ? "night_catalog_load_alloc_failed" : "night_catalog_load_decode_failed");
                return true;
            }
            runtime_->read_offset += runtime_->read_length;
            if (runtime_->read_offset == runtime_->file_info.body_bytes) {
                finish_load(runtime_->decoder.take_result());
            } else {
                runtime_->phase = NightCatalogStoreRuntime::Phase::SubmitBody;
            }
            return true;
        }

        case NightCatalogStoreRuntime::Phase::PrepareWrite: {
            if (!runtime_->saving) {
                fail("night_catalog_save_not_ready");
                return true;
            }

            // Archive the old interpretation before any sources or index
            // replacement. Revision-specific names make restart idempotent.
            if (runtime_->history_sources_day.valid()) {
                auto &loader = runtime_->history_loader;
                if (!runtime_->history_sources_requested) {
                    loader.begin(*read_port_);
                    const auto &baseline = runtime_->save_baseline ? runtime_->save_baseline : stored_;
                    const auto *old = baseline ? baseline->find(runtime_->history_sources_day) : nullptr;
                    if (!old) {
                        fail("night_catalog_history_sources_unavailable");
                        return true;
                    }

                    const auto admitted = loader.request_load_night(*old, status_.generation);
                    if (admitted == OperationAdmission::Busy) return false;
                    if (admitted != OperationAdmission::Accepted) {
                        fail("night_catalog_history_sources_read_rejected");
                        return true;
                    }
                    runtime_->history_sources_requested = true;
                    return true;
                }

                const bool worked = loader.poll();
                if (loader.active()) return worked;
                if (loader.status().state != NightCatalogStoreState::Ready) {
                    if (strcmp(loader.status().error, "read_not_found") != 0) {
                        fail("night_catalog_history_sources_unavailable");
                        return true;
                    }
                    runtime_->history_sources_day = {};
                    runtime_->history_sources_requested = false;
                    return true;
                }

                const auto sources = loader.take_snapshot();
                runtime_->encoded = sources ? NightCatalogFileCodec::encode(*sources) : nullptr;
                if (!runtime_->encoded) {
                    fail("night_catalog_history_sources_encode_failed");
                    return true;
                }
                const auto &old = *sources->record(0);
                char day[9] = {};
                old.sleep_day.format_yyyymmdd(day, sizeof(day));
                snprintf(runtime_->path, sizeof(runtime_->path),
                         "/aircannect/report/v9/history/%s-%016llx.sources.bin", day,
                         static_cast<unsigned long long>(old.source_revision.value()));
                runtime_->history_sources_day = {};
                runtime_->history_sources_requested = false;
                status_.bytes += runtime_->encoded->size();
                runtime_->write_kind = StoreWriteKind::Archive;
                runtime_->phase = NightCatalogStoreRuntime::Phase::SubmitWrite;
                return true;
            }

            const auto &baseline = runtime_->save_baseline ? runtime_->save_baseline : stored_;
            while ((!runtime_->staging || runtime_->installing ||
                    (pages_ && runtime_->save_baseline && !sources_stored(*runtime_->saving->record(0)))) && baseline &&
                   runtime_->history_record < baseline->size()) {
                const auto &old = *baseline->record(runtime_->history_record++);
                if (!old.unresolved_history) continue;
                if (old.sources_external) runtime_->history_sources_day = old.sleep_day;

                auto history = NightCatalogBuilder::select_night(*baseline, old.sleep_day);
                runtime_->encoded = history ? NightCatalogFileCodec::encode(*history) : nullptr;
                if (!runtime_->encoded) {
                    fail("night_catalog_history_preserve_failed");
                    return true;
                }

                char day[9] = {};
                old.sleep_day.format_yyyymmdd(day, sizeof(day));
                snprintf(runtime_->path, sizeof(runtime_->path),
                         "/aircannect/report/v9/history/%s-%016llx.bin", day,
                         static_cast<unsigned long long>(old.source_revision.value()));
                status_.bytes += runtime_->encoded->size();
                runtime_->write_kind = StoreWriteKind::Archive;
                runtime_->phase = NightCatalogStoreRuntime::Phase::SubmitWrite;
                return true;
            }

            const NightCatalogRecord *record = nullptr;
            std::shared_ptr<const NightCatalog> next;

            if (runtime_->installing) {
                while (runtime_->next_record < runtime_->saving->size()) {
                    record = runtime_->saving->record(runtime_->next_record++);
                    if (!record) {
                        fail("night_catalog_install_invalid");
                        return true;
                    }
                    if (sources_stored(*record)) {
                        record = nullptr;
                        continue;
                    }

                    const size_t staged_index =
                        find_staged_night(runtime_->staged, *record);
                    if (staged_index == runtime_->staged.size()) {
                        fail("night_catalog_install_sources_missing_or_stale");
                        return true;
                    }

                    auto &staged = runtime_->staged[staged_index];
                    if (staged.installed) {
                        record = nullptr;
                        continue;
                    }
                    if (!NightCatalogFileCodec::sources_path(
                            record->sleep_day, runtime_->path,
                            sizeof(runtime_->path))) {
                        fail("night_catalog_install_path_invalid");
                        return true;
                    }

                    char scratch[AC_STORAGE_PATH_MAX] = {};
                    if (!NightCatalogStagedDate::scratch_path(staged.sleep_day, scratch,
                                     sizeof(scratch))) {
                        fail("night_catalog_staging_path_invalid");
                        return true;
                    }

                    runtime_->install_stage_index = staged_index;
                    runtime_->install_size = staged.size;
                    runtime_->write_kind = StoreWriteKind::InstallSource;
                    copy_cstr(runtime_->staged_path,
                              sizeof(runtime_->staged_path), scratch);
                    runtime_->phase = NightCatalogStoreRuntime::Phase::SubmitWrite;
                    return true;
                }

                if (!runtime_->index_stage_complete) {
                    fail("night_catalog_install_index_stage_incomplete");
                    return true;
                }

                runtime_->write_kind = StoreWriteKind::Index;
                copy_cstr(runtime_->path, sizeof(runtime_->path),
                          NIGHT_CATALOG_STORE_PATH);
                copy_cstr(runtime_->staged_path,
                          sizeof(runtime_->staged_path),
                          CATALOG_INDEX_STAGING_PATH);
                runtime_->phase = NightCatalogStoreRuntime::Phase::SubmitWrite;
                return true;
            } else if (runtime_->staging) {
                record = runtime_->saving->record(0);
                if (!record) {
                    fail("night_catalog_stage_invalid");
                    return true;
                }

                if (sources_stored(*record)) {
                    reset_operation();
                    runtime_->phase = NightCatalogStoreRuntime::Phase::Ready;
                    status_.state = NightCatalogStoreState::Ready;
                    status_.error[0] = '\0';
                    return true;
                }
                if (record->sources_external) {
                    fail("night_catalog_stage_sources_missing_or_stale");
                    return true;
                }

                if (!NightCatalogStagedDate::scratch_path(record->sleep_day, runtime_->path,
                                 sizeof(runtime_->path))) {
                    fail("night_catalog_staging_path_invalid");
                    return true;
                }

                next = runtime_->saving;
                runtime_->write_kind = StoreWriteKind::StageSource;
            } else {
                while (runtime_->next_record < runtime_->saving->size()) {
                    record = runtime_->saving->record(runtime_->next_record++);

                    if (!record) {
                        fail("night_catalog_save_invalid");
                        return true;
                    }

                    if (!sources_stored(*record)) break;
                    record = nullptr;
                }

                if (record) {
                    if (record->sources_external) {
                        fail("night_catalog_save_sources_missing_or_stale");
                        return true;
                    }

                    if (!NightCatalogFileCodec::sources_path(
                            record->sleep_day, runtime_->path,
                            sizeof(runtime_->path))) {
                        fail("night_catalog_save_path_invalid");
                        return true;
                    }

                    next = NightCatalogBuilder::select_night(
                        *runtime_->saving, record->sleep_day);
                    runtime_->write_kind = StoreWriteKind::SaveSource;
                } else {
                    if (pages_) {
                        start_month_publication();
                        return true;
                    }
                    // The streamed index remains private until every sources
                    // file is saved, then becomes the commit point.
                    if (!runtime_->index_stage_complete) {
                        runtime_->index =
                            NightCatalogBuilder::index(*runtime_->saving);
                        if (!runtime_->index ||
                            !prepare_index_stream(runtime_->index)) {
                            fail("night_catalog_save_encode_failed");
                            return true;
                        }

                        status_.bytes += runtime_->index_size;
                        runtime_->phase =
                            NightCatalogStoreRuntime::Phase::PrepareIndexChunk;
                        return true;
                    }

                    runtime_->write_kind = StoreWriteKind::Index;
                    copy_cstr(runtime_->path, sizeof(runtime_->path),
                              NIGHT_CATALOG_STORE_PATH);
                    copy_cstr(runtime_->staged_path,
                              sizeof(runtime_->staged_path),
                              CATALOG_INDEX_STAGING_PATH);
                    runtime_->phase =
                        NightCatalogStoreRuntime::Phase::SubmitWrite;
                    return true;
                }
            }

            if (!next) {
                fail("night_catalog_save_prepare_failed");
                return true;
            }

            runtime_->encoded = NightCatalogFileCodec::encode(*next);
            if (!runtime_->encoded) {
                fail("night_catalog_save_encode_failed");
                return true;
            }

            status_.bytes += runtime_->encoded->size();
            if (runtime_->write_kind == StoreWriteKind::StageSource) {
                runtime_->pending_stage.sleep_day = record->sleep_day;
                runtime_->pending_stage.source_revision =
                    record->source_revision.value();
                runtime_->pending_stage.source_flags = record->source_flags;
                runtime_->pending_stage.size = runtime_->encoded->size();
                runtime_->pending_stage.installed = false;
                runtime_->pending_stage_valid = true;
            }
            runtime_->phase = NightCatalogStoreRuntime::Phase::SubmitWrite;
            return true;
        }

        case NightCatalogStoreRuntime::Phase::SubmitWrite: {
            if (!runtime_->saving ||
                (runtime_->write_kind != StoreWriteKind::InstallSource &&
                 runtime_->write_kind != StoreWriteKind::Index &&
                 !runtime_->encoded)) {
                fail("night_catalog_save_not_ready");
                return true;
            }

            StorageAtomicWriteCommand command;
            command.path = runtime_->path;
            if (runtime_->write_kind == StoreWriteKind::InstallSource) {
                command.staged_path = runtime_->staged_path;
                command.staged_size = runtime_->install_size;
            } else if (runtime_->write_kind == StoreWriteKind::Index) {
                if (!runtime_->index_stage_complete ||
                    runtime_->index_size == 0) {
                    fail("night_catalog_save_index_stage_incomplete");
                    return true;
                }
                command.staged_path = runtime_->staged_path;
                command.staged_size = runtime_->index_size;
            } else {
                command.bytes = runtime_->encoded;
            }
            command.lane = StorageAtomicWriteLane::Foreground;
            command.generation = status_.generation;

            const OperationSubmission submission =
                write_port_->request_write(command);
            if (submission.admission == OperationAdmission::Busy) return false;
            if (!submission.accepted()) {
                fail("night_catalog_save_rejected");
                return true;
            }

            runtime_->write_ticket = submission.ticket;
            if (runtime_->write_kind == StoreWriteKind::StageSource) {
                runtime_->staging_root_clean = false;
            }
            runtime_->phase = NightCatalogStoreRuntime::Phase::WaitWrite;
            return true;
        }

        case NightCatalogStoreRuntime::Phase::WaitWrite: {
            StorageAtomicWriteCompletion completion;
            if (!write_port_->take_completion(runtime_->write_ticket,
                                               completion)) {
                return false;
            }
            runtime_->write_ticket = {};

            const uint64_t expected_bytes =
                runtime_->write_kind == StoreWriteKind::InstallSource
                    ? runtime_->install_size
                    : runtime_->write_kind == StoreWriteKind::Index
                        ? runtime_->index_size
                        : runtime_->encoded ? runtime_->encoded->size() : 0;
            if (completion.outcome.disposition !=
                    OperationDisposition::Succeeded ||
                expected_bytes == 0 ||
                completion.bytes_written != expected_bytes) {
                fail(completion.error[0]
                         ? completion.error
                         : "night_catalog_save_failed");
                return true;
            }

            if (runtime_->write_kind == StoreWriteKind::StageSource) {
                if (!runtime_->pending_stage_valid) {
                    fail("night_catalog_staging_ledger_invalid");
                    return true;
                }

                if (!remember_staged_night(runtime_->staged, runtime_->pending_stage, !pages_)) {
                    fail("night_catalog_staging_ledger_alloc_failed");
                    return true;
                }

                runtime_->pending_stage_valid = false;
                reset_operation();
                runtime_->phase = NightCatalogStoreRuntime::Phase::Ready;
                status_.state = NightCatalogStoreState::Ready;
                status_.error[0] = '\0';
                return true;
            }

            if (runtime_->write_kind == StoreWriteKind::InstallSource) {
                if (runtime_->install_stage_index >= runtime_->staged.size()) {
                    fail("night_catalog_install_ledger_invalid");
                    return true;
                }

                runtime_->staged[runtime_->install_stage_index].installed = true;
                status_.bytes += runtime_->install_size;
                runtime_->encoded.reset();
                runtime_->phase = NightCatalogStoreRuntime::Phase::PrepareWrite;
                return true;
            }

            if (runtime_->write_kind == StoreWriteKind::Archive ||
                runtime_->write_kind == StoreWriteKind::SaveSource) {
                runtime_->encoded.reset();
                runtime_->write_kind = StoreWriteKind::None;
                runtime_->phase = NightCatalogStoreRuntime::Phase::PrepareWrite;
                return true;
            }

            if (runtime_->write_kind != StoreWriteKind::Index ||
                !runtime_->index) {
                fail("night_catalog_save_state_invalid");
                return true;
            }

            finish_index_save();
            return true;
        }

        case NightCatalogStoreRuntime::Phase::PublishMonths: {
            using State = NightCatalogPublication::State;
            auto &publication = runtime_->publication;
            if (publication.state() == State::Failed) {
                const char *error = publication.error();
                fail(error[0] ? error : "night_catalog_month_save_failed");
            } else if (publication.state() == State::Done) finish_index_save();
            else if (publication.state() == State::Prepared) publication.commit();
            else return publication.poll();
            return true;
        }

        case NightCatalogStoreRuntime::Phase::PrepareIndexChunk: {
            if (!runtime_->index || runtime_->index_size == 0 ||
                runtime_->index_offset >= runtime_->index_size) {
                fail("night_catalog_index_stream_state_invalid");
                return true;
            }

            const size_t remaining =
                runtime_->index_size - runtime_->index_offset;
            const size_t length = std::min(
                remaining, AC_STORAGE_RANGE_WRITE_STEP_BYTES);
            auto chunk = LargeByteBuffer::allocate_shared(length);
            if (!chunk) {
                fail("night_catalog_index_chunk_alloc_failed");
                return true;
            }

            const size_t read =
                runtime_->index_reader.read(chunk->data(), length);
            if (read != length) {
                fail("night_catalog_index_stream_short");
                return true;
            }

            runtime_->index_chunk = std::move(chunk);
            runtime_->index_chunk_size = length;
            runtime_->phase =
                NightCatalogStoreRuntime::Phase::SubmitIndexChunk;
            return true;
        }

        case NightCatalogStoreRuntime::Phase::SubmitIndexChunk: {
            if (!runtime_->index_chunk || runtime_->index_chunk_size == 0 ||
                runtime_->index_offset >= runtime_->index_size) {
                fail("night_catalog_index_chunk_state_invalid");
                return true;
            }

            StorageRangeWriteCommand command;
            command.path = CATALOG_INDEX_STAGING_PATH;
            command.bytes = runtime_->index_chunk;
            command.offset = runtime_->index_offset;
            command.truncate = runtime_->index_offset == 0;
            command.sync_on_close = true;
            command.retain_handle = true;
            command.generation = status_.generation;
            command.lane = StorageAtomicWriteLane::Foreground;

            const OperationSubmission submission =
                range_write_port_->request_write(command);
            if (submission.admission == OperationAdmission::Busy) return false;
            if (!submission.accepted()) {
                fail("night_catalog_index_range_write_rejected");
                return true;
            }

            runtime_->index_stage_touched = true;
            runtime_->range_ticket = submission.ticket;
            runtime_->phase =
                NightCatalogStoreRuntime::Phase::WaitIndexChunk;
            return true;
        }

        case NightCatalogStoreRuntime::Phase::WaitIndexChunk: {
            StorageRangeWriteCompletion completion;
            if (!range_write_port_->take_completion(runtime_->range_ticket,
                                                     completion)) {
                return false;
            }
            runtime_->range_ticket = {};

            if (completion.outcome.disposition !=
                    OperationDisposition::Succeeded ||
                completion.bytes_written != runtime_->index_chunk_size) {
                fail(completion.error[0]
                         ? completion.error
                         : "night_catalog_index_range_write_failed");
                return true;
            }

            runtime_->index_offset += runtime_->index_chunk_size;
            runtime_->index_chunk.reset();
            runtime_->index_chunk_size = 0;
            runtime_->phase = runtime_->index_offset < runtime_->index_size
                ? NightCatalogStoreRuntime::Phase::PrepareIndexChunk
                : NightCatalogStoreRuntime::Phase::SubmitIndexFinish;
            return true;
        }

        case NightCatalogStoreRuntime::Phase::SubmitIndexFinish: {
            if (runtime_->index_offset != runtime_->index_size) {
                fail("night_catalog_index_finish_before_end");
                return true;
            }

            StorageRangeWriteCommand command;
            command.finish = true;
            command.generation = status_.generation;
            command.lane = StorageAtomicWriteLane::Foreground;

            const OperationSubmission submission =
                range_write_port_->request_write(command);
            if (submission.admission == OperationAdmission::Busy) return false;
            if (!submission.accepted()) {
                fail("night_catalog_index_finish_rejected");
                return true;
            }

            runtime_->range_ticket = submission.ticket;
            runtime_->phase =
                NightCatalogStoreRuntime::Phase::WaitIndexFinish;
            return true;
        }

        case NightCatalogStoreRuntime::Phase::WaitIndexFinish: {
            StorageRangeWriteCompletion completion;
            if (!range_write_port_->take_completion(runtime_->range_ticket,
                                                     completion)) {
                return false;
            }
            runtime_->range_ticket = {};

            if (completion.outcome.disposition !=
                OperationDisposition::Succeeded) {
                fail(completion.error[0]
                         ? completion.error
                         : "night_catalog_index_finish_failed");
                return true;
            }

            runtime_->index_stage_complete = true;
            runtime_->phase = NightCatalogStoreRuntime::Phase::PrepareWrite;
            return true;
        }
    }
    return false;
}

void NightCatalogStoreService::cancel() {
    if (!runtime_) return;

    const uint32_t delete_id = runtime_->delete_id;
    const bool cancel_cleanup = delete_id != 0 && delete_port_;
    const bool discard_ledger = runtime_->staging;
    const bool cleanup_index_stage = runtime_->index_stage_touched;
    const bool close_index_handle = cleanup_index_stage &&
                                    !runtime_->index_stage_complete;
    reset_operation();
    if (close_index_handle && range_write_port_) {
        range_write_port_->release_handles();
    }

    if (discard_ledger || (cleanup_index_stage && delete_port_)) {
        runtime_->cleanup_pending = true;
        runtime_->staging_root_clean = false;
    }
    if (discard_ledger) {
        clear_staging();
    }

    if (cancel_cleanup) {
        (void)delete_port_->cancel(delete_id);
        runtime_->cleanup_cancelled = true;
        runtime_->phase = NightCatalogStoreRuntime::Phase::CleanupWaitDelete;
        status_.state = NightCatalogStoreState::Saving;
        status_.error[0] = '\0';
        return;
    }

    runtime_->cleanup_cancelled = false;
    runtime_->phase = published_ ? NightCatalogStoreRuntime::Phase::Ready
                                 : NightCatalogStoreRuntime::Phase::Idle;
    status_.state = published_ ? NightCatalogStoreState::Ready
                               : NightCatalogStoreState::Idle;
    status_.bytes = 0;
    status_.error[0] = '\0';
}

void NightCatalogStoreService::forget_media() {
    discard_parked_staging();
    missing_first_ = missing_last_ = {};
    cancel();
    if (runtime_) runtime_->accepted_wire.reset();

    if (runtime_) runtime_->layout_ready = false;
    layout_issues_building_.reset();
    layout_issues_.reset();

    if (runtime_ && delete_port_) {
        runtime_->cleanup_pending = true;
        runtime_->staging_root_clean = false;
    }

    stored_.reset();
    legacy_directory_.reset();
    published_.reset();
    status_ = {};
}

}  // namespace aircannect
