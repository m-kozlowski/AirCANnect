#include "storage_archive_service.h"
#include "storage_access.h"

#include <algorithm>
#include <new>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "crc32.h"
#include "debug_log.h"
#include "little_endian.h"
#include "memory_manager.h"
#include "prepared_byte_transfer.h"
#include "runtime_clock.h"
#include "storage_directory.h"
#include "storage_internal.h"
#include "string_util.h"

namespace aircannect {
namespace {

static constexpr size_t ARCHIVE_RING_BYTES = 256 * 1024;
static constexpr size_t ARCHIVE_PRODUCE_BYTES = 16 * 1024;
static constexpr uint32_t ARCHIVE_PREPARE_SLICE_US = 10 * 1000;
static constexpr size_t ARCHIVE_INITIAL_ENTRY_CAPACITY = 64;
static constexpr size_t ARCHIVE_INITIAL_PATH_BYTES = 4096;
static constexpr size_t ARCHIVE_MAX_DEPTH = 16;
static constexpr uint32_t ARCHIVE_CONSUMER_TIMEOUT_MS = 60UL * 1000UL;
static constexpr uint32_t ZIP32_MAX = 0xFFFFFFFFu;
static constexpr uint32_t ZIP_LOCAL_HEADER_SIZE = 30;
static constexpr uint32_t ZIP_DATA_DESCRIPTOR_SIZE = 16;
static constexpr uint32_t ZIP_CENTRAL_HEADER_SIZE = 46;
static constexpr uint32_t ZIP_EOCD_SIZE = 22;
static constexpr uint16_t ZIP_GENERAL_DATA_DESCRIPTOR = 0x0008;
static constexpr uint16_t ZIP_METHOD_STORE = 0;
static constexpr uint16_t ZIP_DOS_TIME_DEFAULT = 0;
static constexpr uint16_t ZIP_DOS_DATE_DEFAULT = (1u << 5) | 1u;  // 1980-01-01

struct ZipDosTimestamp {
    uint16_t time = ZIP_DOS_TIME_DEFAULT;
    uint16_t date = ZIP_DOS_DATE_DEFAULT;
};

const char *relative_archive_name(const char *source, const char *path) {
    if (!source || !path) return "";
    if (strcmp(source, "/") == 0) {
        return path[0] == '/' ? path + 1 : path;
    }
    const size_t source_len = strlen(source);
    if (strncmp(source, path, source_len) != 0) return "";
    if (path[source_len] == '/') return path + source_len + 1;
    return storage_basename_from_path(path);
}

void put_le16(uint8_t *dst, size_t offset, uint16_t value) {
    LittleEndian::put_le16(dst + offset, value);
}

void put_le32(uint8_t *dst, size_t offset, uint32_t value) {
    LittleEndian::put_le32(dst + offset, value);
}

ZipDosTimestamp zip_dos_timestamp(time_t seconds) {
    ZipDosTimestamp out;
    if (seconds <= 0) return out;
    struct tm tmv;
    if (!localtime_r(&seconds, &tmv)) return out;
    int year = tmv.tm_year + 1900;
    if (year < 1980) return out;
    if (year > 2107) year = 2107;
    int month = tmv.tm_mon + 1;
    if (month < 1) month = 1;
    if (month > 12) month = 12;
    int day = tmv.tm_mday;
    if (day < 1) day = 1;
    if (day > 31) day = 31;
    int hour = tmv.tm_hour;
    if (hour < 0) hour = 0;
    if (hour > 23) hour = 23;
    int minute = tmv.tm_min;
    if (minute < 0) minute = 0;
    if (minute > 59) minute = 59;
    int second = tmv.tm_sec;
    if (second < 0) second = 0;
    if (second > 59) second = 59;

    out.time = static_cast<uint16_t>((hour << 11) |
                                     (minute << 5) |
                                     (second / 2));
    out.date = static_cast<uint16_t>(((year - 1980) << 9) |
                                     (month << 5) |
                                     day);
    return out;
}

void log_archive_alloc_failed(const char *context, size_t bytes) {
    Log::logf(CAT_STORAGE,
              LOG_ERROR,
              "[ARCHIVE] allocation failed context=%s bytes=%u\n",
              context ? context : "--",
              static_cast<unsigned>(bytes));
}

size_t copy_static_bytes(uint8_t *dst,
                         size_t dst_len,
                         size_t &written,
                         const uint8_t *src,
                         size_t src_len,
                         size_t &src_offset) {
    if (!dst || !src || written >= dst_len || src_offset >= src_len) return 0;
    const size_t available = dst_len - written;
    const size_t remaining = src_len - src_offset;
    const size_t n = remaining < available ? remaining : available;
    memcpy(dst + written, src + src_offset, n);
    written += n;
    src_offset += n;
    return n;
}

size_t copy_static_bytes(uint8_t *dst,
                         size_t dst_len,
                         size_t &written,
                         const char *src,
                         size_t src_len,
                         size_t &src_offset) {
    return copy_static_bytes(dst,
                             dst_len,
                             written,
                             reinterpret_cast<const uint8_t *>(src),
                             src_len,
                             src_offset);
}

}  // namespace

struct StorageArchiveService::ArchiveEntry {
    uint32_t path_offset = 0;
    uint32_t size = 0;
    uint32_t crc = 0;
    uint32_t local_header_offset = 0;
    uint16_t mod_time = ZIP_DOS_TIME_DEFAULT;
    uint16_t mod_date = ZIP_DOS_DATE_DEFAULT;
    uint16_t path_len = 0;
    bool directory = false;
};

struct StorageArchiveService::WalkFrame {
    char path[AC_STORAGE_ARCHIVE_PATH_MAX] = {};
    uint32_t next_index = 0;
    bool opened = false;
    StorageDirectory dir;
};

enum class ArchiveStreamPhase : uint8_t {
    EntryHeader,
    EntryName,
    FileData,
    DataDescriptor,
    CentralHeader,
    CentralName,
    Eocd,
    Done,
};

struct StorageArchiveDownload {
    uint32_t id = 0;
    uint64_t expected_size = 0;
    ArchiveStreamPhase phase = ArchiveStreamPhase::EntryHeader;
    size_t phase_offset = 0;
    size_t entry_index = 0;
    size_t central_index = 0;
    uint64_t output_offset = 0;
    uint64_t current_file_offset = 0;
    uint32_t current_crc = 0;
    uint64_t central_start_offset = 0;
    uint64_t central_size = 0;
    uint8_t scratch[ZIP_CENTRAL_HEADER_SIZE] = {};
    size_t scratch_len = 0;

    uint8_t *ring_storage = nullptr;
    PreparedByteTransfer transfer;

    File input;
    bool input_open = false;
    bool complete = false;

    ~StorageArchiveDownload() {
        if (ring_storage) Memory::free(ring_storage);
    }
};

const char *storage_archive_state_name(StorageArchiveState state) {
    switch (state) {
        case StorageArchiveState::Idle: return "idle";
        case StorageArchiveState::Preparing: return "preparing";
        case StorageArchiveState::Ready: return "ready";
        case StorageArchiveState::Downloading: return "downloading";
        case StorageArchiveState::Error: return "error";
    }
    return "unknown";
}

StorageArchiveService::~StorageArchiveService() {
    if (active_download_) close_download_input_locked(*active_download_);
    release_walk_stack_locked();
    release_build_buffers_locked();
    release_maintenance_locked();
    if (lock_) vSemaphoreDelete(lock_);
}

bool StorageArchiveService::begin(
    WakeCallback wake, ClaimMaintenanceCallback claim_maintenance,
    ReleaseMaintenanceCallback release_maintenance) {
    wake_ = wake;
    claim_maintenance_ = claim_maintenance;
    release_maintenance_ = release_maintenance;
    if (!lock_) lock_ = xSemaphoreCreateMutex();
    if (!lock_ || !published_status_.begin(status_)) {
        Log::logf(CAT_STORAGE, LOG_ERROR,
                  "[ARCHIVE] service unavailable\n");
        return false;
    }
    return true;
}

void StorageArchiveService::set_task_available(bool available) {
    task_available_.store(available);
    if (available) wake();
}

bool StorageArchiveService::ready() const {
    return lock_ && wake_ && claim_maintenance_ && release_maintenance_ &&
           task_available_.load();
}

void StorageArchiveService::set_paused(bool paused) {
    const bool changed = paused_.exchange(paused) != paused;
    if (!changed) return;

    pause_transition_pending_.store(paused);
    wake();
}

void StorageArchiveService::wake() const {
    if (wake_) wake_();
}

bool StorageArchiveService::lock(uint32_t timeout_ms) const {
    return lock_ && xSemaphoreTake(lock_, pdMS_TO_TICKS(timeout_ms));
}

void StorageArchiveService::unlock() const {
    if (status_dirty_ && published_status_.publish(status_)) {
        status_dirty_ = false;
    }
    if (lock_) xSemaphoreGive(lock_);
}

bool StorageArchiveService::claim_maintenance_locked() {
    if (maintenance_claimed_) return true;
    if (!claim_maintenance_ || !claim_maintenance_()) return false;

    maintenance_claimed_ = true;
    return true;
}

void StorageArchiveService::release_maintenance_locked() {
    if (!maintenance_claimed_) return;

    maintenance_claimed_ = false;
    if (release_maintenance_) release_maintenance_();
}

void StorageArchiveService::touch_status_locked() {
    status_.updated_ms = nonzero_millis(millis());
    status_dirty_ = true;
}

void StorageArchiveService::set_error_locked(const char *error) {
    release_walk_stack_locked();
    release_build_buffers_locked();
    active_.store(false);
    release_maintenance_locked();
    status_.state = StorageArchiveState::Error;
    copy_cstr(status_.error, sizeof(status_.error), error);
    touch_status_locked();
    Log::logf(CAT_STORAGE, LOG_WARN, "[ARCHIVE] error=%s\n",
              status_.error[0] ? status_.error : "error");
}

void StorageArchiveService::reset_job_locked(bool keep_status) {
    release_walk_stack_locked();
    release_build_buffers_locked();
    active_.store(false);
    release_maintenance_locked();

    if (!keep_status) {
        status_ = StorageArchiveStatus();
        status_.state = StorageArchiveState::Idle;
        touch_status_locked();
    }
}

void StorageArchiveService::release_selection_locked() {
    if (selection_names_) Memory::free(selection_names_);
    selection_names_ = nullptr;
    selection_count_ = 0;
    selection_index_ = 0;
    selection_base_checked_ = false;
}

void StorageArchiveService::release_build_buffers_locked() {
    release_selection_locked();

    if (entries_) {
        Memory::free(entries_);
        entries_ = nullptr;
    }
    if (path_bytes_) {
        Memory::free(path_bytes_);
        path_bytes_ = nullptr;
    }
    entry_count_ = 0;
    entry_capacity_ = 0;
    path_bytes_len_ = 0;
    path_bytes_capacity_ = 0;
}

void StorageArchiveService::close_walk_files_locked() {
    if (walk_stack_) {
        for (size_t i = 0; i < walk_depth_; ++i) {
            if (walk_stack_[i].opened) {
                walk_stack_[i].dir.close();
                walk_stack_[i].opened = false;
            }
        }
    }
}

void StorageArchiveService::close_walk_locked() {
    close_walk_files_locked();
    walk_depth_ = 0;
}

bool StorageArchiveService::ensure_walk_stack_locked() {
    if (walk_stack_) return true;
    walk_capacity_ = ARCHIVE_MAX_DEPTH;
    walk_stack_ = static_cast<WalkFrame *>(
        Memory::alloc_large(sizeof(WalkFrame) * walk_capacity_, false));
    if (walk_stack_) {
        for (size_t i = 0; i < walk_capacity_; ++i) {
            new (&walk_stack_[i]) WalkFrame();
        }
        return true;
    }
    walk_capacity_ = 0;
    log_archive_alloc_failed("walk_stack",
                             sizeof(WalkFrame) * ARCHIVE_MAX_DEPTH);
    return false;
}

void StorageArchiveService::release_walk_stack_locked() {
    close_walk_locked();
    if (walk_stack_) {
        for (size_t i = 0; i < walk_capacity_; ++i) {
            walk_stack_[i].~WalkFrame();
        }
        Memory::free(walk_stack_);
    }
    walk_stack_ = nullptr;
    walk_capacity_ = 0;
}

void StorageArchiveService::apply_pause_locked() {
    if (status_.state == StorageArchiveState::Preparing) {
        close_walk_files_locked();
        release_maintenance_locked();
        touch_status_locked();
    } else if (status_.state == StorageArchiveState::Downloading &&
               active_download_) {
        std::shared_ptr<StorageArchiveDownload> download = active_download_;
        fail_download_locked(*download, "download_preempted");
    }
}

bool StorageArchiveService::begin_job_locked(const char *source_path,
                                             bool recursive,
                                             const char *filename_base,
                                             char *error_out,
                                             size_t error_out_size) {
    if (status_.state == StorageArchiveState::Preparing ||
        status_.state == StorageArchiveState::Downloading) {
        copy_cstr(error_out, error_out_size, "archive_busy");
        return false;
    }
    const StorageAdmissionResult admission =
        StorageService::storage_request_admission(
            StorageAdmissionKind::Maintenance);
    if (admission != StorageAdmissionResult::Accepted) {
        copy_cstr(error_out, error_out_size,
                  storage_admission_error(admission));
        return false;
    }
    if (!claim_maintenance_locked()) {
        copy_cstr(error_out, error_out_size, "storage_busy");
        return false;
    }

    release_walk_stack_locked();
    release_build_buffers_locked();
    active_.store(false);
    status_ = StorageArchiveStatus();
    status_.state = StorageArchiveState::Idle;
    touch_status_locked();

    if (!ensure_walk_stack_locked()) {
        set_error_locked("metadata_alloc");
        copy_cstr(error_out, error_out_size, status_.error);
        return false;
    }

    status_.state = StorageArchiveState::Preparing;
    status_.id = next_id_++;
    if (status_.id == 0) status_.id = next_id_++;
    status_.recursive = recursive;
    status_.psram_metadata = Memory::psram_available();
    copy_cstr(status_.source_path, sizeof(status_.source_path), source_path);
    storage_normalize_path(status_.source_path);
    const char *base =
        filename_base && *filename_base ? filename_base :
        strcmp(status_.source_path, "/") == 0
            ? "storage"
            : storage_basename_from_path(status_.source_path);
    if (!base || !*base) base = "storage";
    snprintf(status_.filename, sizeof(status_.filename), "%s.zip", base);
    status_.started_ms = nonzero_millis(millis());
    status_.updated_ms = status_.started_ms;
    status_dirty_ = true;
    active_.store(true);
    return true;
}

bool StorageArchiveService::start(const char *path,
                                  bool recursive,
                                  uint32_t *id_out,
                                  char *error_out,
                                  size_t error_out_size) {
    if (id_out) *id_out = 0;
    copy_cstr(error_out, error_out_size, "");
    if (!ready()) {
        copy_cstr(error_out, error_out_size, "archive_unavailable");
        return false;
    }
    if (!storage_user_path_valid(path)) {
        copy_cstr(error_out, error_out_size, "bad_path");
        return false;
    }
    if (storage_path_retained_links(path)) {
        copy_cstr(error_out, error_out_size, "protected_path");
        return false;
    }
    if (!lock(0)) {
        copy_cstr(error_out, error_out_size, "busy");
        return false;
    }
    if (paused_.load() || !storage_local_requests_enabled.load()) {
        copy_cstr(error_out, error_out_size, "storage_busy");
        unlock();
        return false;
    }
    if (!begin_job_locked(path,
                          recursive,
                          nullptr,
                          error_out,
                          error_out_size)) {
        unlock();
        return false;
    }
    if (!push_walk_dir_locked(status_.source_path)) {
        copy_cstr(error_out, error_out_size, status_.error);
        unlock();
        return false;
    }
    if (id_out) *id_out = status_.id;
    unlock();

    wake();
    return true;
}

bool StorageArchiveService::start_selected(const char *base_path,
                                           const char *const *names,
                                           size_t count,
                                           uint32_t *id_out,
                                           char *error_out,
                                           size_t error_out_size) {
    if (id_out) *id_out = 0;
    copy_cstr(error_out, error_out_size, "");
    if (!ready()) {
        copy_cstr(error_out, error_out_size, "archive_unavailable");
        return false;
    }
    if (!storage_user_path_valid(base_path)) {
        copy_cstr(error_out, error_out_size, "bad_path");
        return false;
    }
    if (!names || count == 0 || count > AC_STORAGE_ARCHIVE_MAX_SELECTIONS) {
        copy_cstr(error_out, error_out_size, "bad_selection");
        return false;
    }

    char normalized_base[AC_STORAGE_PATH_MAX];
    copy_cstr(normalized_base, sizeof(normalized_base), base_path);
    storage_normalize_path(normalized_base);

    for (size_t i = 0; i < count; ++i) {
        if (!storage_valid_child_name(names[i]) ||
            strlen(names[i]) >= AC_STORAGE_ARCHIVE_NAME_MAX) {
            copy_cstr(error_out, error_out_size, "bad_name");
            return false;
        }

        char child_path[AC_STORAGE_PATH_MAX];
        if (!storage_append_child_path(normalized_base, names[i], child_path, sizeof(child_path))) {
            copy_cstr(error_out, error_out_size, "bad_child_path");
            return false;
        }
        if (storage_path_retained_links(child_path)) {
            copy_cstr(error_out, error_out_size, "protected_path");
            return false;
        }
    }

    if (!lock(0)) {
        copy_cstr(error_out, error_out_size, "busy");
        return false;
    }
    if (paused_.load() || !storage_local_requests_enabled.load()) {
        copy_cstr(error_out, error_out_size, "storage_busy");
        unlock();
        return false;
    }
    const char *filename_base = count == 1 ? names[0] : nullptr;
    if (!begin_job_locked(base_path,
                          true,
                          filename_base,
                          error_out,
                          error_out_size)) {
        unlock();
        return false;
    }

    const size_t selection_bytes =
        count * AC_STORAGE_ARCHIVE_NAME_MAX;
    selection_names_ = static_cast<char *>(
        Memory::calloc_large(selection_bytes, 1, false));
    if (!selection_names_) {
        set_error_locked("selection_alloc");
        copy_cstr(error_out, error_out_size, status_.error);
        unlock();
        return false;
    }
    for (size_t i = 0; i < count; ++i) {
        copy_cstr(selection_names_ + i * AC_STORAGE_ARCHIVE_NAME_MAX,
                  AC_STORAGE_ARCHIVE_NAME_MAX,
                  names[i]);
    }
    selection_count_ = count;
    selection_index_ = 0;
    selection_base_checked_ = false;

    if (id_out) *id_out = status_.id;
    unlock();
    wake();
    return true;
}

bool StorageArchiveService::status(StorageArchiveStatus &out,
                                   uint32_t timeout_ms) const {
    if (!published_status_.read(out, timeout_ms)) return false;

    const uint32_t progress_id =
        download_progress_id_.load(std::memory_order_acquire);
    if (progress_id != 0 && progress_id == out.id) {
        out.bytes_sent =
            download_bytes_sent_.load(std::memory_order_acquire);
    }
    return true;
}

bool StorageArchiveService::begin_download(
    uint32_t id,
    std::shared_ptr<StorageArchiveDownload> &download_out,
    char *filename_out,
    size_t filename_out_size,
    uint64_t &size_out,
    char *error_out,
    size_t error_out_size) {
    download_out.reset();
    size_out = 0;
    copy_cstr(error_out, error_out_size, "");

    const StorageAdmissionResult admission =
        StorageService::storage_request_admission(
            StorageAdmissionKind::BrowserDownload);
    if (admission != StorageAdmissionResult::Accepted) {
        copy_cstr(error_out, error_out_size,
                  storage_admission_error(admission));
        return false;
    }

    std::shared_ptr<StorageArchiveDownload> download(
        new (std::nothrow) StorageArchiveDownload());
    if (!download) {
        copy_cstr(error_out, error_out_size, "download_alloc");
        return false;
    }

    if (!lock(0)) {
        copy_cstr(error_out, error_out_size, "busy");
        return false;
    }
    if (paused_.load() || !storage_local_requests_enabled.load()) {
        copy_cstr(error_out, error_out_size, "storage_busy");
        unlock();
        return false;
    }
    if (status_.id != id || status_.state != StorageArchiveState::Ready ||
        active_download_) {
        copy_cstr(error_out, error_out_size, "not_ready");
        unlock();
        return false;
    }
    if (!claim_maintenance_locked()) {
        copy_cstr(error_out, error_out_size, "storage_busy");
        unlock();
        return false;
    }

    const size_t ring_bytes =
        Memory::buffer_budget(ARCHIVE_RING_BYTES, 32 * 1024);
    download->ring_storage = static_cast<uint8_t *>(
        Memory::alloc_large(ring_bytes, false));
    if (!download->ring_storage) {
        copy_cstr(error_out, error_out_size, "download_buffer_alloc");
        release_maintenance_locked();
        unlock();
        return false;
    }
    download->transfer.bind(download->ring_storage, ring_bytes);

    status_.state = StorageArchiveState::Downloading;
    status_.bytes_done = 0;
    status_.bytes_sent = 0;
    status_.files_done = 0;
    touch_status_locked();
    download->id = id;
    download->expected_size = status_.estimated_archive_bytes;
    download->transfer.attach(status_.updated_ms);
    copy_cstr(filename_out, filename_out_size, status_.filename);
    size_out = status_.estimated_archive_bytes;
    active_download_ = download;
    download_out = download;
    download_bytes_sent_.store(0, std::memory_order_relaxed);
    download_progress_id_.store(id, std::memory_order_release);
    active_.store(true);
    unlock();

    wake();
    return true;
}

void StorageArchiveService::finish_download(StorageArchiveDownload &download) {
    download.transfer.finish(
        download.transfer.consumed() == download.expected_size);
    wake();
}

bool StorageArchiveService::step() {
    if (!active_.load()) return false;
    if (paused_.load()) {
        if (!pause_transition_pending_.exchange(false)) return false;
        if (!lock(50)) return false;

        apply_pause_locked();
        unlock();
        return true;
    }
    if (!lock(50)) return false;

    if (!claim_maintenance_locked()) {
        unlock();
        return false;
    }

    bool worked = false;
    if (status_.state == StorageArchiveState::Preparing) {
        worked = prepare_step_locked();
    } else if (status_.state == StorageArchiveState::Downloading) {
        worked = download_step_locked();
    }
    release_maintenance_locked();
    unlock();
    return worked;
}

bool StorageArchiveService::reserve_entries_locked(size_t needed) {
    if (needed <= entry_capacity_) return true;
    size_t next = entry_capacity_ ? entry_capacity_ * 2
                                  : ARCHIVE_INITIAL_ENTRY_CAPACITY;
    while (next < needed) next *= 2;
    ArchiveEntry *entries = static_cast<ArchiveEntry *>(
        Memory::calloc_large(next, sizeof(ArchiveEntry), false));
    if (!entries) {
        log_archive_alloc_failed("metadata_entries",
                                 next * sizeof(ArchiveEntry));
        return false;
    }
    if (entries_) {
        memcpy(entries, entries_, entry_count_ * sizeof(ArchiveEntry));
        Memory::free(entries_);
    }
    entries_ = entries;
    entry_capacity_ = next;
    status_.psram_metadata = true;
    return true;
}

bool StorageArchiveService::reserve_path_bytes_locked(size_t needed) {
    if (needed <= path_bytes_capacity_) return true;
    size_t next = path_bytes_capacity_ ? path_bytes_capacity_ * 2
                                       : ARCHIVE_INITIAL_PATH_BYTES;
    while (next < needed) next *= 2;
    char *bytes = static_cast<char *>(Memory::alloc_large(next, false));
    if (!bytes) {
        log_archive_alloc_failed("metadata_paths", next);
        return false;
    }
    if (path_bytes_) {
        memcpy(bytes, path_bytes_, path_bytes_len_);
        Memory::free(path_bytes_);
    }
    path_bytes_ = bytes;
    path_bytes_capacity_ = next;
    status_.psram_metadata = true;
    return true;
}

bool StorageArchiveService::append_entry_locked(const char *path,
                                                uint64_t size,
                                                bool directory,
                                                time_t last_write) {
    if (size > ZIP32_MAX || entry_count_ >= 0xFFFFu) {
        set_error_locked("zip32_limit");
        return false;
    }
    const char *relative = relative_archive_name(status_.source_path, path);
    const size_t relative_len = strlen(relative);
    const bool needs_dir_slash =
        directory && relative_len > 0 && relative[relative_len - 1] != '/';
    const size_t path_len = relative_len + (needs_dir_slash ? 1 : 0);
    if (path_len == 0 || path_len > 0xFFFFu) {
        set_error_locked("bad_entry_path");
        return false;
    }
    if (!reserve_entries_locked(entry_count_ + 1) ||
        !reserve_path_bytes_locked(path_bytes_len_ + path_len + 1)) {
        set_error_locked("metadata_alloc");
        return false;
    }

    ArchiveEntry &entry = entries_[entry_count_++];
    entry.path_offset = static_cast<uint32_t>(path_bytes_len_);
    entry.path_len = static_cast<uint16_t>(path_len);
    entry.size = directory ? 0 : static_cast<uint32_t>(size);
    entry.directory = directory;
    const ZipDosTimestamp timestamp = zip_dos_timestamp(last_write);
    entry.mod_time = timestamp.time;
    entry.mod_date = timestamp.date;
    memcpy(path_bytes_ + path_bytes_len_, relative, relative_len);
    if (needs_dir_slash) path_bytes_[path_bytes_len_ + relative_len] = '/';
    path_bytes_[path_bytes_len_ + path_len] = '\0';
    path_bytes_len_ += path_len + 1;

    if (!directory) {
        status_.files++;
        status_.input_bytes += size;
    }
    status_.estimated_archive_bytes += (directory ? 0 : size) +
        ZIP_LOCAL_HEADER_SIZE +
        (directory ? 0 : ZIP_DATA_DESCRIPTOR_SIZE) +
        ZIP_CENTRAL_HEADER_SIZE + path_len * 2;
    return true;
}

bool StorageArchiveService::push_walk_dir_locked(const char *path) {
    if (!walk_stack_ || walk_depth_ >= walk_capacity_) {
        set_error_locked("max_depth");
        return false;
    }
    WalkFrame &frame = walk_stack_[walk_depth_++];
    frame = WalkFrame();
    copy_cstr(frame.path, sizeof(frame.path), path);
    status_.dirs++;
    return true;
}

bool StorageArchiveService::ensure_walk_dir_open_locked(WalkFrame &frame) {
    if (frame.opened) return true;
    if (!frame.dir.open(frame.path)) {
        set_error_locked(errno == ENOENT ? "not_found" :
                         errno == ENOTDIR ? "not_directory" : "walk_open_failed");
        return false;
    }
    const auto position = frame.dir.skip(frame.next_index);
    if (position != DirectoryRead::Entry) {
        frame.dir.close();
        set_error_locked(position == DirectoryRead::Error ? "walk_read_failed" : "walk_resume_failed");
        return false;
    }
    frame.opened = true;
    return true;
}

bool StorageArchiveService::prepare_selection_step_locked() {
    if (!selection_names_) return true;

    if (!selection_base_checked_) {
        File base = Storage::open(status_.source_path, "r");
        if (!base || !base.isDirectory()) {
            if (base) base.close();
            set_error_locked("not_directory");
            return false;
        }
        base.close();
        selection_base_checked_ = true;
    }

    if (selection_index_ >= selection_count_) {
        release_selection_locked();
        return true;
    }

    const char *name = selection_names_ +
        selection_index_ * AC_STORAGE_ARCHIVE_NAME_MAX;
    char child_path[AC_STORAGE_ARCHIVE_PATH_MAX] = {};
    if (!storage_append_child_path(status_.source_path,
                                   name,
                                   child_path,
                                   sizeof(child_path)) ||
        !storage_user_path_valid(child_path)) {
        set_error_locked("bad_child_path");
        return false;
    }

    bool found = false;
    bool directory = false;
    uint64_t size = 0;
    time_t last_write = 0;
    {
        File child = Storage::open(child_path, "r");
        if (child) {
            found = true;
            directory = child.isDirectory();
            size = directory ? 0 : static_cast<uint64_t>(child.size());
            last_write = child.getLastWrite();
            child.close();
        }
    }
    if (!found) {
        set_error_locked("not_found");
        return false;
    }

    if (!append_entry_locked(child_path, size, directory, last_write)) {
        return false;
    }
    if (directory && !push_walk_dir_locked(child_path)) return false;

    selection_index_++;
    if (selection_index_ >= selection_count_) release_selection_locked();
    touch_status_locked();
    return true;
}

bool StorageArchiveService::prepare_step_locked() {
    if (!Storage::mounted()) {
        set_error_locked("storage_unavailable");
        return false;
    }

    if (selection_names_) {
        if (!prepare_selection_step_locked()) return false;
        if (selection_names_) return true;
    }

    const uint32_t slice_started_us = micros();
    bool first_operation = true;

    while (walk_depth_ > 0 &&
           status_.state == StorageArchiveState::Preparing &&
           (first_operation ||
            static_cast<uint32_t>(micros() - slice_started_us) <
                ARCHIVE_PREPARE_SLICE_US)) {
        first_operation = false;

        WalkFrame &frame = walk_stack_[walk_depth_ - 1];
        if (!ensure_walk_dir_open_locked(frame)) return false;

        StorageDirChild child;
        const auto result = frame.dir.next(&child);
        if (result == DirectoryRead::Error) {
            set_error_locked("walk_read_failed");
            return false;
        }
        if (result == DirectoryRead::End) {
            if (frame.opened) {
                frame.dir.close();
                frame.opened = false;
            }
            walk_depth_--;
            continue;
        }
        frame.next_index++;

        char child_path[AC_STORAGE_ARCHIVE_PATH_MAX] = {};
        const bool path_ok = storage_append_child_path(frame.path,
                                                       child.name,
                                                       child_path,
                                                       sizeof(child_path));

        if (!path_ok) {
            set_error_locked("bad_child_path");
            return false;
        }
        if (!storage_user_path_valid(child_path)) {
            set_error_locked("bad_child_path");
            return false;
        }
        if (storage_path_retained_links(child_path)) continue;

        if (child.is_dir) {
            if (status_.recursive) {
                if (!append_entry_locked(child_path, 0, true,
                                         child.last_write) ||
                    !push_walk_dir_locked(child_path)) {
                    return false;
                }
            }
            continue;
        }
        if (!append_entry_locked(child_path, child.size, false,
                                 child.last_write)) {
            return false;
        }
    }

    if (walk_depth_ == 0 &&
        status_.state == StorageArchiveState::Preparing) {
        return finalize_prepare_locked();
    }
    touch_status_locked();
    return true;
}

bool StorageArchiveService::finalize_prepare_locked() {
    status_.estimated_archive_bytes += ZIP_EOCD_SIZE;
    if (status_.estimated_archive_bytes > ZIP32_MAX) {
        set_error_locked("zip32_limit");
        return false;
    }
    const StorageStatus storage = Storage::status();
    status_.free_bytes_at_start = storage.free_bytes;
    status_.state = StorageArchiveState::Ready;
    active_.store(false);
    release_maintenance_locked();
    status_.archive_bytes = status_.estimated_archive_bytes;
    status_.bytes_done = 0;
    touch_status_locked();
    release_walk_stack_locked();
    Log::logf(CAT_STORAGE,
              LOG_INFO,
              "[ARCHIVE] ready id=%lu path=%s recursive=%u files=%lu "
              "input=%llu bytes=%llu\n",
              static_cast<unsigned long>(status_.id),
              status_.source_path,
              status_.recursive ? 1u : 0u,
              static_cast<unsigned long>(status_.files),
              static_cast<unsigned long long>(status_.input_bytes),
              static_cast<unsigned long long>(status_.estimated_archive_bytes));
    return true;
}

void StorageArchiveService::close_download_input_locked(
    StorageArchiveDownload &download) {
    if (!download.input_open) return;

    download.input.close();
    download.input_open = false;
}

void StorageArchiveService::fail_download_locked(
    StorageArchiveDownload &download,
    const char *error) {
    close_download_input_locked(download);
    download.transfer.mark_producer_done();
    active_download_.reset();
    active_.store(false);
    release_maintenance_locked();

    if (status_.state != StorageArchiveState::Error) {
        set_error_locked(error);
    }
}

bool StorageArchiveService::download_step_locked() {
    std::shared_ptr<StorageArchiveDownload> download = active_download_;
    if (!download || download->id != status_.id) {
        set_error_locked("download_state");
        active_download_.reset();
        return true;
    }

    const uint32_t now = nonzero_millis(millis());
    const bool consumer_expired =
        millis_deadline_reached(now,
                                download->transfer.consumer_activity_ms() +
                                    ARCHIVE_CONSUMER_TIMEOUT_MS);
    if (download->transfer.cancel_requested() || consumer_expired) {
        fail_download_locked(*download, "download_aborted");
        return true;
    }

    if (download->transfer.producer_done()) {
        if (!download->transfer.consumer_closed()) return false;

        const bool complete =
            download->complete &&
            download->output_offset == status_.estimated_archive_bytes &&
            download->transfer.consumed() == status_.estimated_archive_bytes;
        close_download_input_locked(*download);
        active_download_.reset();
        if (complete) {
            reset_job_locked(false);
        } else {
            set_error_locked("download_aborted");
        }
        return true;
    }

    size_t span_length = 0;
    uint8_t *span = download->transfer.write_span(span_length);
    if (!span || span_length == 0) return false;
    span_length = std::min(span_length, ARCHIVE_PRODUCE_BYTES);

    const size_t produced =
        produce_download_locked(*download, span, span_length);
    if (status_.state == StorageArchiveState::Error) {
        fail_download_locked(*download, status_.error);
        return true;
    }
    if (!download->transfer.commit_write(produced)) {
        fail_download_locked(*download, "ring_commit");
        return true;
    }
    if (produced == 0 && !download->complete) {
        fail_download_locked(*download, "archive_stalled");
        return true;
    }

    if (download->complete) {
        if (download->output_offset != status_.estimated_archive_bytes) {
            fail_download_locked(*download, "archive_size_mismatch");
            return true;
        }
        download->transfer.mark_producer_done();
        close_download_input_locked(*download);
    }
    return true;
}

PreparedByteRead StorageArchiveService::read_download(
    StorageArchiveDownload &download,
    uint8_t *buffer,
    size_t max_len,
    size_t offset) {
    PreparedByteRead result = download.transfer.read(
        buffer, max_len, offset, nonzero_millis(millis()));

    if (download_progress_id_.load(std::memory_order_acquire) == download.id) {
        download_bytes_sent_.store(
            static_cast<uint32_t>(download.transfer.consumed()),
            std::memory_order_release);
    }

    if (result.bytes > 0) wake();
    return result;
}

size_t StorageArchiveService::produce_download_locked(
    StorageArchiveDownload &download,
    uint8_t *buffer,
    size_t max_len) {
    size_t written = 0;
    while (written < max_len && download.phase != ArchiveStreamPhase::Done) {
        if (download.phase == ArchiveStreamPhase::EntryHeader) {
            if (download.entry_index >= entry_count_) {
                download.central_start_offset = download.output_offset;
                download.central_index = 0;
                download.phase = ArchiveStreamPhase::CentralHeader;
                download.phase_offset = 0;
                continue;
            }
            ArchiveEntry &entry = entries_[download.entry_index];
            if (download.phase_offset == 0) {
                entry.local_header_offset =
                    static_cast<uint32_t>(download.output_offset);
                entry.crc = 0;
                memset(download.scratch, 0, ZIP_LOCAL_HEADER_SIZE);
                put_le32(download.scratch, 0, 0x04034b50u);
                put_le16(download.scratch, 4, 20);
                put_le16(download.scratch,
                         6,
                         entry.directory ? 0 : ZIP_GENERAL_DATA_DESCRIPTOR);
                put_le16(download.scratch, 8, ZIP_METHOD_STORE);
                put_le16(download.scratch, 10, entry.mod_time);
                put_le16(download.scratch, 12, entry.mod_date);
                put_le32(download.scratch, 14, entry.directory ? entry.crc : 0);
                put_le32(download.scratch, 18, entry.directory ? entry.size : 0);
                put_le32(download.scratch, 22, entry.directory ? entry.size : 0);
                put_le16(download.scratch, 26, entry.path_len);
                download.scratch_len = ZIP_LOCAL_HEADER_SIZE;
            }
            const size_t before = written;
            copy_static_bytes(buffer,
                              max_len,
                              written,
                              download.scratch,
                              download.scratch_len,
                              download.phase_offset);
            download.output_offset += written - before;
            if (download.phase_offset >= download.scratch_len) {
                download.phase = ArchiveStreamPhase::EntryName;
                download.phase_offset = 0;
            }
            continue;
        }

        if (download.phase == ArchiveStreamPhase::EntryName) {
            ArchiveEntry &entry = entries_[download.entry_index];
            const char *name = path_bytes_ + entry.path_offset;
            const size_t before = written;
            copy_static_bytes(buffer,
                              max_len,
                              written,
                              name,
                              entry.path_len,
                              download.phase_offset);
            download.output_offset += written - before;
            if (download.phase_offset >= entry.path_len) {
                if (entry.directory) {
                    download.entry_index++;
                    download.phase = ArchiveStreamPhase::EntryHeader;
                } else {
                    download.current_file_offset = 0;
                    download.current_crc = crc32_ieee_initial_state();
                    download.phase = ArchiveStreamPhase::FileData;
                }
                download.phase_offset = 0;
            }
            continue;
        }

        if (download.phase == ArchiveStreamPhase::FileData) {
            ArchiveEntry &entry = entries_[download.entry_index];
            if (download.current_file_offset >= entry.size) {
                if (download.input_open) {
                    download.input.close();
                    download.input_open = false;
                }
                entry.crc = crc32_ieee_finish_state(download.current_crc);
                download.phase = ArchiveStreamPhase::DataDescriptor;
                download.phase_offset = 0;
                continue;
            }
            if (!download.input_open) {
                const char *name = path_bytes_ + entry.path_offset;
                char absolute[AC_STORAGE_ARCHIVE_PATH_MAX] = {};
                if (strcmp(status_.source_path, "/") == 0) {
                    snprintf(absolute, sizeof(absolute), "/%s", name);
                } else {
                    snprintf(absolute,
                             sizeof(absolute),
                             "%s/%s",
                             status_.source_path,
                             name);
                }
                download.input = Storage::open_sequential(absolute);
                if (!download.input || download.input.isDirectory()) {
                    if (download.input) download.input.close();
                    set_error_locked("input_open");
                    return written;
                }
                download.input_open = true;
            }
            const uint64_t file_remaining =
                entry.size - download.current_file_offset;
            const size_t out_remaining = max_len - written;
            const size_t want = static_cast<size_t>(
                file_remaining < out_remaining ? file_remaining
                                                : out_remaining);
            size_t read = 0;
            {
                read = download.input.read(buffer + written, want);
            }
            if (read == 0) {
                set_error_locked("input_read");
                return written;
            }
            download.current_crc =
                crc32_ieee_update_state(download.current_crc,
                                        buffer + written,
                                        read);
            download.current_file_offset += read;
            download.output_offset += read;
            written += read;
            continue;
        }

        if (download.phase == ArchiveStreamPhase::DataDescriptor) {
            ArchiveEntry &entry = entries_[download.entry_index];
            if (download.phase_offset == 0) {
                memset(download.scratch, 0, ZIP_DATA_DESCRIPTOR_SIZE);
                put_le32(download.scratch, 0, 0x08074b50u);
                put_le32(download.scratch, 4, entry.crc);
                put_le32(download.scratch, 8, entry.size);
                put_le32(download.scratch, 12, entry.size);
                download.scratch_len = ZIP_DATA_DESCRIPTOR_SIZE;
            }
            const size_t before = written;
            copy_static_bytes(buffer,
                              max_len,
                              written,
                              download.scratch,
                              download.scratch_len,
                              download.phase_offset);
            download.output_offset += written - before;
            if (download.phase_offset >= download.scratch_len) {
                status_.files_done++;
                download.entry_index++;
                download.phase = ArchiveStreamPhase::EntryHeader;
                download.phase_offset = 0;
            }
            continue;
        }

        if (download.phase == ArchiveStreamPhase::CentralHeader) {
            if (download.central_index >= entry_count_) {
                download.phase = ArchiveStreamPhase::Eocd;
                download.phase_offset = 0;
                continue;
            }
            const ArchiveEntry &entry = entries_[download.central_index];
            if (download.phase_offset == 0) {
                memset(download.scratch, 0, ZIP_CENTRAL_HEADER_SIZE);
                put_le32(download.scratch, 0, 0x02014b50u);
                put_le16(download.scratch, 4, 20);
                put_le16(download.scratch, 6, 20);
                put_le16(download.scratch,
                         8,
                         entry.directory ? 0 : ZIP_GENERAL_DATA_DESCRIPTOR);
                put_le16(download.scratch, 10, ZIP_METHOD_STORE);
                put_le16(download.scratch, 12, entry.mod_time);
                put_le16(download.scratch, 14, entry.mod_date);
                put_le32(download.scratch, 16, entry.crc);
                put_le32(download.scratch, 20, entry.size);
                put_le32(download.scratch, 24, entry.size);
                put_le16(download.scratch, 28, entry.path_len);
                put_le32(download.scratch, 38, entry.directory ? 0x10u : 0u);
                put_le32(download.scratch, 42, entry.local_header_offset);
                download.scratch_len = ZIP_CENTRAL_HEADER_SIZE;
            }
            const size_t before = written;
            copy_static_bytes(buffer,
                              max_len,
                              written,
                              download.scratch,
                              download.scratch_len,
                              download.phase_offset);
            download.output_offset += written - before;
            if (download.phase_offset >= download.scratch_len) {
                download.phase = ArchiveStreamPhase::CentralName;
                download.phase_offset = 0;
            }
            continue;
        }

        if (download.phase == ArchiveStreamPhase::CentralName) {
            const ArchiveEntry &entry = entries_[download.central_index];
            const char *name = path_bytes_ + entry.path_offset;
            const size_t before = written;
            copy_static_bytes(buffer,
                              max_len,
                              written,
                              name,
                              entry.path_len,
                              download.phase_offset);
            const size_t copied = written - before;
            download.output_offset += copied;
            if (download.phase_offset >= entry.path_len) {
                download.central_size += ZIP_CENTRAL_HEADER_SIZE +
                                         entry.path_len;
                download.central_index++;
                download.phase = ArchiveStreamPhase::CentralHeader;
                download.phase_offset = 0;
            }
            continue;
        }

        if (download.phase == ArchiveStreamPhase::Eocd) {
            if (download.phase_offset == 0) {
                if (entry_count_ > 0xFFFFu ||
                    download.central_start_offset > ZIP32_MAX ||
                    download.central_size > ZIP32_MAX) {
                    set_error_locked("zip32_limit");
                    return written;
                }
                memset(download.scratch, 0, ZIP_EOCD_SIZE);
                put_le32(download.scratch, 0, 0x06054b50u);
                put_le16(download.scratch, 8,
                         static_cast<uint16_t>(entry_count_));
                put_le16(download.scratch, 10,
                         static_cast<uint16_t>(entry_count_));
                put_le32(download.scratch, 12,
                         static_cast<uint32_t>(download.central_size));
                put_le32(download.scratch, 16,
                         static_cast<uint32_t>(download.central_start_offset));
                download.scratch_len = ZIP_EOCD_SIZE;
            }
            const size_t before = written;
            copy_static_bytes(buffer,
                              max_len,
                              written,
                              download.scratch,
                              download.scratch_len,
                              download.phase_offset);
            download.output_offset += written - before;
            if (download.phase_offset >= download.scratch_len) {
                download.phase = ArchiveStreamPhase::Done;
                download.complete = true;
            }
            continue;
        }
    }

    status_.bytes_done = download.output_offset;
    status_.archive_bytes = status_.estimated_archive_bytes;
    touch_status_locked();
    return written;
}

bool StorageArchiveService::release_media() {
    if (!lock(0)) return false;

    if (active_download_) {
        fail_download_locked(*active_download_, "storage_usb");
        close_download_input_locked(*active_download_);
        active_download_.reset();
    }
    reset_job_locked(false);
    unlock();
    return true;
}

}  // namespace aircannect
