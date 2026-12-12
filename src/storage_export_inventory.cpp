#include "storage_export_inventory.h"

#include <algorithm>

#include <limits.h>
#include <new>
#include <stdio.h>
#include <string.h>

#include "memory_manager.h"
#include "oximetry_archive.h"
#include "string_util.h"

namespace aircannect {
namespace {

static constexpr size_t STATE_PARSE_BUDGET_BYTES = 4096;
static constexpr size_t STATE_READ_CHUNK_BYTES = 1024;
static constexpr size_t RECEIPT_SCAN_DAYS = 16;

uint32_t path_hash(const char *path) {
    uint32_t hash = 2166136261u;
    for (const unsigned char *p =
             reinterpret_cast<const unsigned char *>(path ? path : "");
         *p;
         ++p) {
        hash ^= *p;
        hash *= 16777619u;
    }
    return hash;
}

bool path_has_suffix(const char *path, const char *suffix) {
    if (!path || !suffix) return false;
    const size_t path_length = strlen(path);
    const size_t suffix_length = strlen(suffix);
    return path_length >= suffix_length &&
           strcmp(path + path_length - suffix_length, suffix) == 0;
}

class CatalogEntries final : public StorageScanVisitor {
public:
    CatalogEntries(uint64_t now, bool oxi, bool scoped) :
        now_(now), oxi_(oxi), scoped_(scoped) {}

    bool collect(const StorageScanEntryView &entry) noexcept override {
        const char *name = storage_basename_from_path(entry.path);
        const auto n = strlen(name);
        if (entry.root_index != 0) return true;
        if (entry.directory) return n == 8 && recent(name);
        if (oxi_) return n == 8 + sizeof(OximetryDayRevisionSuffix) - 1 &&
            !strcmp(name + 8, OximetryDayRevisionSuffix) && recent(name);
        return !scoped_;
    }

private:
    bool recent(const char *name) const {
        char day[9]{};
        memcpy(day, name, 8);
        return storage_export_datalog_day_allowed_at(day, now_);
    }
    uint64_t now_;
    bool oxi_, scoped_;
};

}  // namespace

StorageExportInventory::~StorageExportInventory() {
    Memory::free(source_indices_);
    Memory::free(path_index_);
    Memory::free(receipts_);
    Memory::free(datalog_days_);
}

size_t StorageExportInventory::source_size() const {
    return source_count_;
}

bool StorageExportInventory::entry(
    size_t source_index,
    StorageExportInventoryEntryView &out) const {
    out = StorageExportInventoryEntryView();
    if (!scan_ || !source_indices_ || source_index >= source_count_) {
        return false;
    }

    StorageScanEntryView source;
    if (!scan_->entry(source_indices_[source_index], source) ||
        source.directory || source.root_index >= export_root_count_) {
        return false;
    }

    out.path = source.path;
    out.info.exists = true;
    out.info.is_dir = false;
    out.info.size = source.size;
    out.info.mtime = source.modified;
    out.source_index = source_index;
    out.root_index = source.root_index;
    out.local_state_complete = receipts_ && receipts_[source_index] == Receipt::Current;
    out.local_state_stale = receipts_ && receipts_[source_index] == Receipt::Stale;
    return true;
}

bool StorageExportInventory::find_source_index(
    const char *path,
    size_t &source_index) const {
    if (!path || !path_index_ ||
        source_count_ == 0) {
        return false;
    }

    const uint32_t hash = path_hash(path);
    size_t low = 0;
    size_t high = source_count_;
    while (low < high) {
        const size_t mid = low + (high - low) / 2;
        if (path_index_[mid].hash < hash) {
            low = mid + 1;
        } else {
            high = mid;
        }
    }

    for (size_t i = low;
         i < source_count_ && path_index_[i].hash == hash;
         ++i) {
        StorageExportInventoryEntryView candidate;
        if (entry(path_index_[i].source_index, candidate) &&
            strcmp(candidate.path, path) == 0) {
            source_index = path_index_[i].source_index;
            return true;
        }
    }
    return false;
}

bool StorageExportInventory::find_file(
    const char *path,
    StorageExportInventoryEntryView &out) const {
    size_t source_index = 0;
    if (find_source_index(path, source_index)) {
        return entry(source_index, out);
    }

    out = StorageExportInventoryEntryView();
    return false;
}

const char *StorageExportInventory::datalog_day_at(size_t index) const {
    return index < datalog_day_count_ ? datalog_days_[index].name : nullptr;
}

StorageExportInventory::DatalogDay *StorageExportInventory::find_datalog_day(
    const char *day) {
    return const_cast<DatalogDay *>(
        static_cast<const StorageExportInventory *>(this)->find_datalog_day(
            day));
}

const StorageExportInventory::DatalogDay *
StorageExportInventory::find_datalog_day(const char *day) const {
    if (!day || !datalog_days_) return nullptr;

    size_t low = 0;
    size_t high = datalog_day_count_;
    while (low < high) {
        const size_t mid = low + (high - low) / 2;
        const int comparison = strcmp(datalog_days_[mid].name, day);
        if (comparison == 0) return &datalog_days_[mid];
        if (comparison > 0) {
            low = mid + 1;
        } else {
            high = mid;
        }
    }
    return nullptr;
}

bool StorageExportInventory::datalog_day_done(const char *day) const {
    const DatalogDay *entry = find_datalog_day(day);
    return entry && entry->done;
}

bool StorageExportInventory::datalog_day_has_pending(const char *day) const {
    const DatalogDay *entry = find_datalog_day(day);
    return entry && entry->pending_count != 0;
}

const char *StorageExportInventory::latest_datalog_day() const {
    return datalog_day_count_ != 0 ? datalog_days_[0].name : "";
}

const char *StorageExportInventory::next_oximetry_source(size_t &cursor) const {
    while (cursor < scan_->size()) {
        StorageScanEntryView entry;
        if (scan_->entry(cursor++, entry) && entry.directory && entry.root_index == state_root_index_) {
            const char *name = storage_basename_from_path(entry.path);
            if (strcmp(entry.path, OximetryArchiveRoot) != 0 && oximetry_source_valid(name)) return name;
        }
    }
    return nullptr;
}

uint64_t StorageExportInventory::day_revision(const char *day) const {
    const auto *entry = find_datalog_day(day);
    return entry ? entry->revision : 0;
}

bool StorageExportInventory::receipt_path(const char *logical, char *out, size_t capacity) const {
    StorageDayReceipt receipt;
    if (!receipt.parse(state_dir_, logical)) {
        if (!logical || strlen(logical) >= capacity) return false;
        copy_cstr(out, capacity, logical);
        return true;
    }

    const auto *day = find_datalog_day(receipt.day);
    if (!day) return false;
    receipt.flat = day->legacy;
    return receipt.path(state_dir_, out, capacity);
}

bool StorageExportInventory::source_file(const StorageScanEntryView &entry) const {
    if (entry.directory || entry.root_index >= export_root_count_) return false;
    if (!oximetry_) return true;
    std::string_view source, suffix, id;
    return kind_ == StorageExportInventoryKind::DatalogDay &&
           oximetry_archive_path(entry.path, source, suffix) &&
           oximetry_recording_file(source, suffix, id) != OximetryArchiveFile::Other;
}

bool StorageExportInventory::build_sources() {
    if (!scan_) return false;

    for (size_t i = 0; i < scan_->size(); ++i) {
        StorageScanEntryView source;
        if (scan_->entry(i, source) && source_file(source)) {
            source_count_++;
        }
    }
    if (source_count_ == 0) return true;
    if (source_count_ > UINT32_MAX) return false;

    source_indices_ = static_cast<uint32_t *>(
        Memory::calloc_large(source_count_, sizeof(uint32_t), false));
    path_index_ = static_cast<PathIndexEntry *>(
        Memory::calloc_large(source_count_, sizeof(PathIndexEntry), false));
    receipts_ = static_cast<Receipt *>(
        Memory::calloc_large(source_count_, sizeof(Receipt), false));
    if (!source_indices_ || !path_index_ || !receipts_) return false;

    size_t source_index = 0;
    for (size_t i = 0; i < scan_->size(); ++i) {
        StorageScanEntryView source;
        if (!scan_->entry(i, source) || !source_file(source)) {
            continue;
        }

        source_indices_[source_index] = static_cast<uint32_t>(i);
        path_index_[source_index].hash = path_hash(source.path);
        path_index_[source_index].source_index =
            static_cast<uint32_t>(source_index);
        source_index++;
    }
    if (source_index != source_count_) return false;

    qsort(path_index_,
          source_count_,
          sizeof(PathIndexEntry),
          [](const void *left, const void *right) {
              const auto &a = *static_cast<const PathIndexEntry *>(left);
              const auto &b = *static_cast<const PathIndexEntry *>(right);
              if (a.hash < b.hash) return -1;
              if (a.hash > b.hash) return 1;
              if (a.source_index < b.source_index) return -1;
              if (a.source_index > b.source_index) return 1;
              return 0;
          });
    return true;
}

bool StorageExportInventory::build_catalog_days(uint64_t now_epoch) {
    auto eligible_day = [&](const StorageScanEntryView &entry) -> const char * {
        if (!entry.directory || entry.root_index != 0) return nullptr;
        char day[9];
        std::string_view source, suffix;
        if (oximetry_ ? !(oximetry_archive_path(entry.path, source, suffix) && suffix.size() == 8)
                      : !storage_export_datalog_day_from_path(entry.path, day, sizeof(day))) {
            return nullptr;
        }
        const char *name = storage_basename_from_path(entry.path);
        return storage_export_datalog_day_allowed_at(name, now_epoch) ? name : nullptr;
    };

    if (!scan_) return false;

    size_t capacity = 0;
    for (size_t i = 0; i < scan_->size(); ++i) {
        StorageScanEntryView entry;
        if (scan_->entry(i, entry) && eligible_day(entry)) {
            capacity++;
        }
    }
    if (capacity == 0) return true;

    datalog_days_ = static_cast<DatalogDay *>(
        Memory::calloc_large(capacity, sizeof(DatalogDay), false));
    if (!datalog_days_) return false;

    for (size_t i = 0; i < scan_->size(); ++i) {
        StorageScanEntryView entry;
        if (!scan_->entry(i, entry)) continue;
        const char *name = eligible_day(entry);
        if (!name) continue;

        copy_cstr(datalog_days_[datalog_day_count_].name,
                  sizeof(datalog_days_[datalog_day_count_].name),
                  name);
        datalog_day_count_++;
    }

    qsort(datalog_days_,
          datalog_day_count_,
          sizeof(DatalogDay),
          [](const void *left, const void *right) {
              const auto &a = *static_cast<const DatalogDay *>(left);
              const auto &b = *static_cast<const DatalogDay *>(right);
              return strcmp(b.name, a.name);
          });

    size_t unique_count = 0;
    for (size_t i = 0; i < datalog_day_count_; ++i) {
        if (unique_count != 0 &&
            strcmp(datalog_days_[unique_count - 1].name,
                   datalog_days_[i].name) == 0) {
            continue;
        }
        if (unique_count != i) datalog_days_[unique_count] = datalog_days_[i];
        unique_count++;
    }
    datalog_day_count_ = unique_count;

    for (size_t i = 0; oximetry_ && i < scan_->size(); ++i) {
        StorageScanEntryView entry;
        char day[9] = {};
        if (!scan_->entry(i, entry) || entry.directory) continue;
        const char *name = storage_basename_from_path(entry.path);
        if (entry.root_index == 0 && strlen(name) == 8 + sizeof(OximetryDayRevisionSuffix) - 1 &&
            strcmp(name + 8, OximetryDayRevisionSuffix) == 0) {
            memcpy(day, name, 8);
            if (auto *d = find_datalog_day(day)) d->revision = entry.size;
        }
    }
    return true;
}

bool StorageExportInventory::build_datalog_day(const char *day) {
    if (!scan_ || !storage_export_is_datalog_day_name(day)) return false;

    datalog_days_ = static_cast<DatalogDay *>(
        Memory::calloc_large(1, sizeof(DatalogDay), false));
    if (!datalog_days_) return false;

    datalog_day_count_ = 1;
    copy_cstr(datalog_days_[0].name, sizeof(datalog_days_[0].name), day);
    copy_cstr(loaded_datalog_day_, sizeof(loaded_datalog_day_), day);
    datalog_days_[0].file_count = static_cast<uint32_t>(source_count_);
    datalog_days_[0].pending_count = static_cast<uint32_t>(source_count_);

    for (size_t i = 0; !oximetry_ && i < source_count_; ++i) {
        StorageExportInventoryEntryView source;
        char source_day[9] = {};
        if (!entry(i, source) ||
            !storage_export_datalog_day_from_descendant(source.path,
                                                        source_day,
                                                        sizeof(source_day)) ||
            strcmp(source_day, day) != 0) {
            return false;
        }
    }

    return true;
}

std::shared_ptr<StorageExportInventory>
StorageExportInventory::create_catalog(
    std::shared_ptr<const StorageScanSnapshot> scan,
    size_t export_root_count,
    size_t state_root_index,
    const char *state_dir,
    uint64_t now_epoch, bool oximetry) {
    if (!scan || export_root_count == 0 || !state_dir || !state_dir[0]) {
        return {};
    }

    std::shared_ptr<StorageExportInventory> inventory(
        new (std::nothrow) StorageExportInventory());
    if (!inventory) return {};

    inventory->scan_ = std::move(scan);
    inventory->export_root_count_ = export_root_count;
    inventory->state_root_index_ = state_root_index;
    inventory->generation_ = inventory->scan_->generation();
    inventory->kind_ = StorageExportInventoryKind::Catalog;
    inventory->oximetry_ = oximetry;
    copy_cstr(inventory->state_dir_,
              sizeof(inventory->state_dir_),
              state_dir);

    if (!inventory->build_sources() ||
        !inventory->build_catalog_days(now_epoch)) {
        return {};
    }
    return inventory;
}

std::shared_ptr<StorageExportInventory>
StorageExportInventory::create_datalog_day(
    std::shared_ptr<const StorageScanSnapshot> scan,
    size_t state_root_index,
    const char *state_dir,
    const char *day, bool oximetry) {
    if (!scan || !state_dir || !state_dir[0] ||
        !storage_export_is_datalog_day_name(day)) {
        return {};
    }

    std::shared_ptr<StorageExportInventory> inventory(
        new (std::nothrow) StorageExportInventory());
    if (!inventory) return {};

    inventory->scan_ = std::move(scan);
    inventory->export_root_count_ = 1;
    inventory->state_root_index_ = state_root_index;
    inventory->generation_ = inventory->scan_->generation();
    inventory->kind_ = StorageExportInventoryKind::DatalogDay;
    inventory->oximetry_ = oximetry;
    copy_cstr(inventory->state_dir_,
              sizeof(inventory->state_dir_),
              state_dir);

    if (!inventory->build_sources() ||
        !inventory->build_datalog_day(day)) {
        return {};
    }
    return inventory;
}

bool StorageExportInventory::mark_complete(const char *state_path,
                                           const char *local_path,
                                           uint64_t size,
                                           uint64_t mtime) {
    if (!state_path || !local_path || !receipts_) return false;

    size_t source_index = 0;
    StorageExportInventoryEntryView candidate;
    if (!find_source_index(local_path, source_index) ||
        !entry(source_index, candidate)) {
        return false;
    }

    char expected_state_path[AC_STORAGE_PATH_MAX] = {};
    char physical[AC_STORAGE_PATH_MAX];
    if (!storage_export_build_state_path(state_dir_,
                                         local_path,
                                         expected_state_path,
                                         sizeof(expected_state_path)) ||
        !receipt_path(expected_state_path, physical, sizeof(physical)) ||
        strcmp(physical, state_path) != 0) {
        return false;
    }
    if (candidate.local_state_complete) return true;

    if (candidate.info.size != size || candidate.info.mtime != mtime) {
        receipts_[source_index] = Receipt::Stale;
        return false;
    }

    receipts_[source_index] = Receipt::Current;
    if (kind_ == StorageExportInventoryKind::DatalogDay && datalog_days_[0].pending_count) {
        datalog_days_[0].pending_count--;
    }
    return true;
}

StorageExportInventoryLoader::~StorageExportInventoryLoader() {
    reset();
}

void StorageExportInventoryLoader::begin(StorageScanPort &scan_port,
                                         StorageReadPort &read_port) {
    reset();
    scan_port_ = &scan_port;
    read_port_ = &read_port;
}

bool StorageExportInventoryLoader::active() const {
    return phase_ != Phase::Idle && phase_ != Phase::Ready &&
           phase_ != Phase::Error;
}

bool StorageExportInventoryLoader::configure_roots(const char *state_dir, const char *source) {
    if (!state_dir || state_dir[0] != '/' || strlen(state_dir) >= sizeof(state_dir_)) return false;
    if (source && (!oximetry_source_valid(source) ||
        !storage_append_child_path(OximetryArchiveRoot, source, daily_root_, sizeof(daily_root_)))) return false;
    if (!source) copy_cstr(daily_root_, sizeof(daily_root_), storage_export_root_at(0).path);
    copy_cstr(state_dir_, sizeof(state_dir_), state_dir);
    oximetry_ = source != nullptr;
    return true;
}

OperationAdmission StorageExportInventoryLoader::request(
    const char *state_dir,
    uint32_t generation,
    uint64_t now_epoch, const char *oximetry_source, bool discover_oximetry,
    const char *only_day, const StorageScanChildren *session_days) try {
    if (!scan_port_ || !read_port_ || active()) {
        return OperationAdmission::Busy;
    }
    reset();
    if (generation == 0 || !configure_roots(state_dir, oximetry_source)) {
        return OperationAdmission::Rejected;
    }

    generation_ = generation;
    now_epoch_ = now_epoch != 0
        ? now_epoch
        : storage_export_current_epoch_seconds_or_zero();
    request_kind_ = RequestKind::Catalog;

    const size_t export_root_count = oximetry_ ? 1 : storage_export_root_count();
    const size_t root_count = export_root_count + size_t(discover_oximetry);
    if (root_count > AC_STORAGE_SCAN_ROOT_MAX) {
        fail("export_scan_root_limit");
        return OperationAdmission::Rejected;
    }

    StorageScanRoot roots[AC_STORAGE_SCAN_ROOT_MAX] = {};
    roots[0] = {daily_root_, false};
    for (size_t i = 1; i < export_root_count; ++i) {
        const StorageExportRoot &root = storage_export_root_at(i);
        roots[i] = {root.path, root.recursive};
    }
    state_root_index_ = export_root_count;
    if (discover_oximetry) roots[state_root_index_] = {OximetryArchiveRoot, false};

    const bool single_day = only_day && *only_day;
    if (session_days) {
        roots[0].children = std::allocate_shared<StorageScanChildren>(
            LargeAllocator<StorageScanChildren>(), *session_days);
    } else if (single_day) {
        if (!storage_export_is_datalog_day_name(only_day)) return OperationAdmission::Rejected;
        copy_cstr(requested_day_, sizeof(requested_day_), only_day);
        auto source = std::allocate_shared<StorageScanChildren>(LargeAllocator<StorageScanChildren>());
        source->emplace_back(only_day);
        if (oximetry_) source->push_back(std::string(only_day) + OximetryDayRevisionSuffix);
        roots[0].children = std::move(source);
    }

    StorageScanCommand command;
    command.roots = roots;
    command.root_count = root_count;
    command.include_directories = true;
    command.generation = generation_;
    command.visitor = std::allocate_shared<CatalogEntries>(
        LargeAllocator<CatalogEntries>(), now_epoch_, oximetry_, single_day || session_days != nullptr);
    const OperationSubmission submission = scan_port_->request_scan(command);
    if (!submission.accepted()) {
        phase_ = Phase::Idle;
        request_kind_ = RequestKind::None;
        return submission.admission;
    }

    scan_ticket_ = submission.ticket;
    phase_ = Phase::Scan;
    return OperationAdmission::Accepted;
} catch (const std::bad_alloc &) {
    reset();
    return OperationAdmission::Rejected;
}

OperationAdmission StorageExportInventoryLoader::request_datalog_day(
    const char *state_dir, const char *oximetry_source,
    const char *day,
    uint32_t generation) {
    if (!scan_port_ || !read_port_ || active()) {
        return OperationAdmission::Busy;
    }
    if (!storage_export_is_datalog_day_name(day) || generation == 0 ||
        !configure_roots(state_dir, oximetry_source)) {
        return OperationAdmission::Rejected;
    }

    char datalog_path[AC_STORAGE_PATH_MAX] = {};
    const int datalog_length = snprintf(datalog_path,
                                        sizeof(datalog_path),
                                        "%s/%s",
                                        daily_root_, day);
    if (datalog_length <= 0 || static_cast<size_t>(datalog_length) >= sizeof(datalog_path)) {
        fail("export_day_path_failed");
        return OperationAdmission::Rejected;
    }

    StorageScanRoot roots[] = {
        {datalog_path, !oximetry_},
    };
    StorageScanCommand command;
    command.roots = roots;
    command.root_count = sizeof(roots) / sizeof(roots[0]);
    command.include_directories = false;
    command.generation = generation;
    const OperationSubmission submission = scan_port_->request_scan(command);
    if (!submission.accepted()) return submission.admission;

    reset_operation();
    generation_ = generation;
    request_kind_ = RequestKind::DatalogDay;
    copy_cstr(requested_day_, sizeof(requested_day_), day);
    state_root_index_ = 1;
    scan_ticket_ = submission.ticket;
    phase_ = Phase::Scan;
    return OperationAdmission::Accepted;
}

bool StorageExportInventoryLoader::state_file_matches_request(
    const char *path) const {
    StorageDayReceipt receipt;
    if (receipt.parse(state_dir_, path)) {
        if (request_kind_ == RequestKind::DatalogDay) {
            return receipt.part == ReceiptPart::State && !strcmp(receipt.day, requested_day_);
        }
        return oximetry_ && receipt.part == ReceiptPart::Done;
    }
    return !oximetry_ && request_kind_ == RequestKind::Catalog && !legacy_pass_ &&
           path_has_suffix(path, ".state") && !strchr(path + strlen(state_dir_) + 1, '/');
}

bool StorageExportInventoryLoader::select_next_state_file() {
    while (scan_ && state_scan_index_ < scan_->size()) {
        StorageScanEntryView entry;
        const size_t index = state_scan_index_++;
        if (!scan_->entry(index, entry) || entry.directory ||
            entry.size == 0 ||
            entry.size > SIZE_MAX ||
            !state_file_matches_request(entry.path)) {
            continue;
        }

        copy_cstr(state_path_, sizeof(state_path_), entry.path);
        state_file_size_ = static_cast<size_t>(entry.size);
        return true;
    }

    state_path_[0] = '\0';
    state_file_size_ = 0;
    return false;
}

bool StorageExportInventoryLoader::start_state_read(
    char *error_out,
    size_t error_out_size) {
    if (!state_path_[0] || state_file_size_ == 0) {
        phase_ = Phase::SelectStateFile;
        return true;
    }

    StorageReadCommand command;
    command.path = state_path_;
    command.mode = StorageReadMode::Range;
    command.length = state_file_size_;
    command.lane = StorageReadLane::Export;
    command.generation = generation_;
    const OperationSubmission submission = read_port_->request_read(command);
    if (submission.admission == OperationAdmission::Busy) return false;
    if (!submission.accepted()) {
        copy_cstr(error_out, error_out_size, "export_state_read_rejected");
        fail("export_state_read_rejected");
        return false;
    }

    read_ticket_ = submission.ticket;
    phase_ = Phase::ReadStateFile;
    return true;
}

bool StorageExportInventoryLoader::finish_state_read() {
    StorageReadCompletion completion;
    if (!read_port_->take_completion(read_ticket_, completion)) return false;

    read_ticket_ = {};
    if (completion.outcome.disposition != OperationDisposition::Succeeded ||
        !completion.prepared.valid() || completion.prepared.length != state_file_size_) {
        if (completion.prepared.valid()) read_port_->release_prepared(completion.prepared);
        phase_ = Phase::SelectStateFile;
        return true;
    }

    prepared_ = completion.prepared;
    prepared_offset_ = 0;
    state_line_length_ = 0;
    state_line_overflow_ = false;
    phase_ = Phase::ParseStateFile;
    return true;
}

void StorageExportInventoryLoader::parse_state_line() {
    if (!state_line_overflow_) {
        state_line_[state_line_length_] = '\0';

        if (oximetry_ && request_kind_ == RequestKind::Catalog) {
            StorageDayReceipt receipt;
            if (receipt.parse(state_dir_, state_path_) && receipt.part == ReceiptPart::Done) {
                auto *d = inventory_->find_datalog_day(receipt.day);
                char expected[24];
                const int n = snprintf(expected, sizeof(expected), "%llu",
                                       static_cast<unsigned long long>(d->revision));
                d->done = state_line_length_ == size_t(n) && state_file_size_ == size_t(n + 1) &&
                          memcmp(expected, state_line_, state_line_length_) == 0;
            }
            state_line_length_ = 0;
            return;
        }
        // A rejection header identifies the submitted firmware and night contents.
        // The following JSON line contains the import details for inspection.
        if (request_kind_ == RequestKind::DatalogDay && !oximetry_ &&
            strncmp(state_line_, "failed\t", 7) == 0) {
            if (StorageDayReceipt::valid_submission_key(state_line_ + 7)) {
                copy_cstr(inventory_->rejected_submission_, sizeof(inventory_->rejected_submission_),
                          state_line_ + 7);
            } else {
                inventory_->rejected_submission_[0] = 0;
            }
        }

        uint64_t size = 0;
        uint64_t mtime = 0;
        const char *path = nullptr;
        if (storage_export_parse_state_line(state_line_, size, mtime, path)) {
            (void)inventory_->mark_complete(state_path_, path, size, mtime);
        }
    }

    state_line_length_ = 0;
    state_line_overflow_ = false;
}

bool StorageExportInventoryLoader::parse_state_bytes() {
    uint8_t bytes[STATE_READ_CHUNK_BYTES] = {};
    size_t budget = STATE_PARSE_BUDGET_BYTES;

    while (budget > 0 && prepared_offset_ < prepared_.length) {
        const size_t wanted =
            prepared_.length - prepared_offset_ < sizeof(bytes)
                ? prepared_.length - prepared_offset_
                : sizeof(bytes);
        const PreparedByteRead read = read_port_->read_prepared(
            prepared_, prepared_offset_, bytes, wanted);
        if (read.state == PreparedByteReadState::Retry) return false;
        if (read.state != PreparedByteReadState::Data || !read.bytes || read.bytes > wanted) {
            // A partial receipt cannot suppress a new submission.
            inventory_->rejected_submission_[0] = 0;
            read_port_->release_prepared(prepared_);
            prepared_ = {};
            phase_ = Phase::SelectStateFile;
            return true;
        }
        prepared_offset_ += read.bytes;
        budget = read.bytes < budget ? budget - read.bytes : 0;

        for (size_t i = 0; i < read.bytes; ++i) {
            const char ch = static_cast<char>(bytes[i]);
            if (ch == '\n') {
                parse_state_line();
            } else if (state_line_overflow_) {
                continue;
            } else if (state_line_length_ + 1 < sizeof(state_line_)) {
                state_line_[state_line_length_++] = ch;
            } else {
                state_line_length_ = 0;
                state_line_overflow_ = true;
            }
        }
    }

    if (prepared_offset_ < prepared_.length) return false;
    if (state_line_length_ != 0) parse_state_line();
    read_port_->release_prepared(prepared_);
    prepared_ = {};
    phase_ = Phase::SelectStateFile;
    return true;
}

void StorageExportInventoryLoader::fail(const char *error) {
    copy_cstr(error_, sizeof(error_), error ? error : "export_inventory_failed");
    phase_ = Phase::Error;
}

bool StorageExportInventoryLoader::queue_receipts(bool legacy) {
    legacy_pass_ = legacy;
    auto names = std::allocate_shared<StorageScanChildren>(LargeAllocator<StorageScanChildren>());
    if (!legacy && !receipt_first_ && !oximetry_ && request_kind_ == RequestKind::Catalog) {
        for (size_t i = 0; i < inventory_->source_size(); ++i) {
            StorageExportInventoryEntryView e;
            char path[AC_STORAGE_PATH_MAX];
            if (!inventory_->entry(i, e) ||
                !storage_export_build_state_path(state_dir_, e.path, path, sizeof(path))) return false;
            names->emplace_back(storage_basename_from_path(path));
        }
        std::sort(names->begin(), names->end());
        names->erase(std::unique(names->begin(), names->end()), names->end());
        common_names_ = std::move(names);
        names = std::allocate_shared<StorageScanChildren>(LargeAllocator<StorageScanChildren>());
    }

    const size_t end = std::min(receipt_first_ + RECEIPT_SCAN_DAYS, inventory_->datalog_day_count());
    for (size_t i = receipt_first_; i < end; ++i) {
        const auto &day = inventory_->datalog_days_[i];
        if (legacy && day.installed) continue;

        if (legacy) {
            names->push_back(std::string(day.name) + ".state");
            names->push_back(std::string(day.name) + ".done");
        } else {
            StorageDayReceipt receipt;
            memcpy(receipt.day, day.name, sizeof(receipt.day));
            char path[12];
            if (!receipt.path("", path, sizeof(path))) return false;
            names->emplace_back(path);
        }
    }

    scan_.reset();
    state_scan_index_ = 0;
    state_root_index_ = 0;
    const bool empty = names->empty() && (!common_names_ || common_names_->empty());
    receipt_names_ = std::move(names);
    phase_ = empty ? Phase::SelectStateFile : Phase::RequestReceipts;
    return true;
}

bool StorageExportInventoryLoader::apply_receipts() {
    for (size_t i = 0; i < scan_->size(); ++i) {
        StorageScanEntryView e;
        StorageDayReceipt receipt;
        if (!scan_->entry(i, e)) return false;
        if (!receipt.parse(state_dir_, e.path)) continue;
        auto *day = inventory_->find_datalog_day(receipt.day);
        if (!day || e.directory != (receipt.part == ReceiptPart::Directory)) return false;

        if (receipt.flat) day->legacy = true;
        else day->installed = true;
        if (receipt.part == ReceiptPart::Done && (!oximetry_ || request_kind_ == RequestKind::DatalogDay)) {
            day->done = true;
        }
    }
    return true;
}

StorageExportInventoryLoadResult StorageExportInventoryLoader::poll(
    char *error_out,
    size_t error_out_size) try {
    if (phase_ == Phase::Ready) return StorageExportInventoryLoadResult::Ready;
    if (phase_ == Phase::Error) {
        copy_cstr(error_out, error_out_size, error_);
        return StorageExportInventoryLoadResult::Error;
    }
    if (phase_ == Phase::Idle) {
        copy_cstr(error_out, error_out_size, "export_inventory_not_requested");
        return StorageExportInventoryLoadResult::Error;
    }

    if (phase_ == Phase::RequestReceipts) {
        char tree[AC_STORAGE_PATH_MAX];
        if (!StorageDayReceipt::tree(state_dir_, tree, sizeof(tree))) {
            fail("export_receipt_path_failed");
            copy_cstr(error_out, error_out_size, error_);
            return StorageExportInventoryLoadResult::Error;
        }
        StorageScanRoot roots[] = {{legacy_pass_ ? state_dir_ : tree, false, receipt_names_},
                                   {state_dir_, false, common_names_}};
        const size_t count = common_names_ && !common_names_->empty() ? 2 : 1;
        const auto submission = scan_port_->request_scan({roots, count, true, generation_});
        if (submission.admission == OperationAdmission::Busy)
            return StorageExportInventoryLoadResult::Waiting;
        if (!submission.accepted()) {
            fail("export_receipt_scan_rejected");
            copy_cstr(error_out, error_out_size, error_);
            return StorageExportInventoryLoadResult::Error;
        }
        scan_ticket_ = submission.ticket;
        phase_ = Phase::ScanReceipts;
    }

    if (phase_ == Phase::Scan || phase_ == Phase::ScanReceipts) {
        StorageScanCompletion completion;
        if (!scan_port_->take_completion(scan_ticket_, completion)) {
            return StorageExportInventoryLoadResult::Waiting;
        }
        scan_ticket_ = {};
        if (completion.outcome.disposition != OperationDisposition::Succeeded ||
            !completion.snapshot) {
            fail(completion.error[0] ? completion.error : "export_scan_failed");
            copy_cstr(error_out, error_out_size, error_);
            return StorageExportInventoryLoadResult::Error;
        }

        scan_ = std::move(completion.snapshot);
        if (phase_ == Phase::ScanReceipts) {
            receipt_names_.reset();
            common_names_.reset();
            if (!apply_receipts()) {
                fail("export_invalid_receipt");
                copy_cstr(error_out, error_out_size, error_);
                return StorageExportInventoryLoadResult::Error;
            }
            phase_ = Phase::SelectStateFile;
        } else {
            if (request_kind_ == RequestKind::Catalog) {
                inventory_ = StorageExportInventory::create_catalog(
                    scan_, state_root_index_, state_root_index_, state_dir_,
                    now_epoch_, oximetry_);
            } else {
                inventory_ = StorageExportInventory::create_datalog_day(
                    scan_, state_root_index_, state_dir_, requested_day_, oximetry_);
            }
            if (!inventory_ || !queue_receipts(false)) {
                fail("export_inventory_build_failed");
                copy_cstr(error_out, error_out_size, error_);
                return StorageExportInventoryLoadResult::Error;
            }
            return StorageExportInventoryLoadResult::Waiting;
        }
    }

    if (phase_ == Phase::SelectStateFile) {
        if (!select_next_state_file()) {
            if (legacy_pass_) receipt_first_ += RECEIPT_SCAN_DAYS;
            if (!legacy_pass_ || receipt_first_ < inventory_->datalog_day_count()) {
                if (!queue_receipts(!legacy_pass_)) {
                    fail("export_receipt_path_failed");
                    copy_cstr(error_out, error_out_size, error_);
                    return StorageExportInventoryLoadResult::Error;
                }
                return StorageExportInventoryLoadResult::Waiting;
            }
            phase_ = Phase::Ready;
            return StorageExportInventoryLoadResult::Ready;
        }
        if (!start_state_read(error_out, error_out_size)) {
            return phase_ == Phase::Error
                ? StorageExportInventoryLoadResult::Error
                : StorageExportInventoryLoadResult::Waiting;
        }
    }

    if (phase_ == Phase::ReadStateFile && !finish_state_read()) {
        return StorageExportInventoryLoadResult::Waiting;
    }
    if (phase_ == Phase::ParseStateFile && !parse_state_bytes()) {
        return StorageExportInventoryLoadResult::Waiting;
    }
    return phase_ == Phase::Ready ? StorageExportInventoryLoadResult::Ready
                                  : StorageExportInventoryLoadResult::Waiting;
} catch (const std::bad_alloc &) {
    fail("export_inventory_alloc_failed");
    copy_cstr(error_out, error_out_size, error_);
    return StorageExportInventoryLoadResult::Error;
}

void StorageExportInventoryLoader::reset_operation() {
    if (scan_port_ && scan_ticket_.valid()) {
        (void)scan_port_->abandon(scan_ticket_);
    }
    if (read_port_ && read_ticket_.valid()) {
        (void)read_port_->abandon(read_ticket_);
    }
    if (read_port_ && prepared_.valid()) {
        read_port_->release_prepared(prepared_);
    }

    scan_ticket_ = {};
    read_ticket_ = {};
    prepared_ = {};
    scan_.reset();
    inventory_.reset();
    receipt_names_.reset();
    common_names_.reset();
    legacy_pass_ = false;
    receipt_first_ = 0;
    phase_ = Phase::Idle;
    state_root_index_ = 0;
    state_scan_index_ = 0;
    state_file_size_ = 0;
    prepared_offset_ = 0;
    state_line_length_ = 0;
    state_line_overflow_ = false;
    generation_ = 0;
    now_epoch_ = 0;
    request_kind_ = RequestKind::None;
    requested_day_[0] = '\0';
    state_path_[0] = '\0';
    state_line_[0] = '\0';
    error_[0] = '\0';
}

void StorageExportInventoryLoader::reset() {
    reset_operation();
    state_dir_[0] = '\0';
    daily_root_[0] = '\0';
    oximetry_ = false;
}

}  // namespace aircannect
