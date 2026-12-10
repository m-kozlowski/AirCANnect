#include "storage_scan_service.h"
#include "storage_access.h"

#include <algorithm>
#include <new>
#include <string.h>
#include <utility>

#include <FS.h>

#include "debug_log.h"
#include "large_object.h"
#include "memory_manager.h"
#include "storage_directory.h"
#include "storage_internal.h"
#include "string_util.h"

namespace aircannect {
namespace {

static constexpr uint32_t SCAN_STEP_BUDGET_MS = 3;
static constexpr size_t SCAN_MAX_DEPTH = 16;
static constexpr size_t SCAN_INITIAL_ENTRY_CAPACITY = 64;
static constexpr size_t SCAN_INITIAL_PATH_CAPACITY = 4096;

}  // namespace

struct StorageScanService::Job {
    struct Root {
        char path[AC_STORAGE_PATH_MAX] = {};
        bool recursive = false;
        std::shared_ptr<const StorageScanChildren> children;
    };

    struct WalkFrame {
        char path[AC_STORAGE_PATH_MAX] = {};
        bool recursive = false;
        uint8_t root_index = 0;
        StorageDirectory directory;
    };

    bool active = false;
    OperationOutcome failure = OperationOutcome::retry();
    bool include_directories = false;
    StorageScanCommand::Filter filter = nullptr;
    std::shared_ptr<StorageScanVisitor> visitor;
    OperationTicket ticket;
    Root roots[AC_STORAGE_SCAN_ROOT_MAX];
    size_t root_count = 0;
    size_t root_index = 0;
    size_t child_index = 0;
    WalkFrame walk[SCAN_MAX_DEPTH];
    size_t walk_depth = 0;
    std::shared_ptr<StorageScanSnapshot> snapshot;

    bool reject_path(const char *&error, const char *reason, const char *parent, const char *child) {
        failure = OperationOutcome::failed();
        error = reason;
        const auto generation = static_cast<unsigned long>(ticket.generation);
        const size_t lengths[] = {strlen(parent), strlen(child)};

        // Leave room for the category, reason, generation and field labels.
        constexpr size_t inline_bytes = 96;
        if (lengths[0] + lengths[1] <= inline_bytes) {
            Log::logf(CAT_STORAGE, LOG_WARN,
                      "[SCAN] %s generation=%lu parent='%s' child='%s'\n",
                      reason, generation, parent, child);
            return false;
        }

        const auto id = static_cast<unsigned long>(ticket.id);
        Log::logf(CAT_STORAGE, LOG_WARN,
                  "[SCAN] %s generation=%lu id=%lu parent_bytes=%zu child_bytes=%zu\n",
                  reason, generation, id, lengths[0], lengths[1]);

        constexpr size_t chunk_bytes = 120;
        const char *parts[] = {parent, child};
        for (size_t i = 0; i < 2; ++i) {
            const char *part = parts[i];
            for (size_t offset = 0; offset < lengths[i];) {
                size_t count = std::min(chunk_bytes, lengths[i] - offset);

                // Keep UTF-8 characters intact across log records.
                while (count > 1 && (static_cast<unsigned char>(part[offset + count]) & 0xc0) == 0x80)
                    --count;

                Log::logf(CAT_STORAGE, LOG_WARN,
                          "[SCAN] id=%lu %s[%zu]='%.*s'\n",
                          id, i == 0 ? "parent" : "child", offset,
                          static_cast<int>(count), part + offset);
                offset += count;
            }
        }
        return false;
    }
};

StorageScanService::~StorageScanService() {
    if (job_) {
        close_directories_locked();
        LargeObject::destroy(job_);
    }
    release_maintenance_locked();
    if (lock_) vSemaphoreDelete(lock_);
}

bool StorageScanService::begin(
    WakeCallback wake,
    ClaimMaintenanceCallback claim_maintenance,
    ReleaseMaintenanceCallback release_maintenance) {
    wake_ = wake;
    claim_maintenance_ = claim_maintenance;
    release_maintenance_ = release_maintenance;
    if (!lock_) lock_ = xSemaphoreCreateMutex();
    if (!lock_) return false;

    if (!job_) {
        job_ = LargeObject::create<Job>();
    }
    if (job_) return true;

    return false;
}

void StorageScanService::set_task_available(bool available) {
    task_available_.store(available, std::memory_order_release);
    if (available) wake();
}

void StorageScanService::set_paused(bool paused) {
    const bool changed =
        paused_.exchange(paused, std::memory_order_acq_rel) != paused;
    if (changed) wake();
}

bool StorageScanService::ready() const {
    return lock_ && job_ &&
           task_available_.load(std::memory_order_acquire);
}

bool StorageScanService::lock(uint32_t timeout_ms) const {
    return lock_ &&
           xSemaphoreTake(lock_, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
}

void StorageScanService::unlock() const {
    if (lock_) xSemaphoreGive(lock_);
}

void StorageScanService::wake() const {
    if (wake_) wake_();
}

bool StorageScanService::claim_maintenance_locked() {
    if (maintenance_claimed_) return true;
    if (!claim_maintenance_ || !claim_maintenance_()) return false;
    maintenance_claimed_ = true;
    return true;
}

void StorageScanService::release_maintenance_locked() {
    if (!maintenance_claimed_) return;
    if (release_maintenance_) release_maintenance_();
    maintenance_claimed_ = false;
}

OperationTicket StorageScanService::next_ticket_locked(
    uint32_t generation) {
    next_ticket_id_++;
    if (next_ticket_id_ == 0) next_ticket_id_++;
    return {next_ticket_id_, generation};
}

OperationSubmission StorageScanService::request_scan(
    const StorageScanCommand &command) {
    if (!command.valid()) return OperationSubmission::rejected();
    for (size_t i = 0; i < command.root_count; ++i) {
        if (!command.roots[i].path ||
            strlen(command.roots[i].path) >= AC_STORAGE_PATH_MAX ||
            !storage_user_path_valid(command.roots[i].path)) {
            Log::logf(CAT_STORAGE, LOG_WARN, "[SCAN] invalid root[%u]='%.*s'\n",
                      static_cast<unsigned>(i), static_cast<int>(AC_STORAGE_PATH_MAX),
                      command.roots[i].path ? command.roots[i].path : "(null)");
            return OperationSubmission::rejected();
        }
    }
    if (!ready()) return OperationSubmission::busy();
    if (!lock()) return OperationSubmission::busy();
    if (!storage_local_requests_enabled.load()) {
        unlock();
        return OperationSubmission::rejected();
    }
    if (job_->active || completion_ready_) {
        unlock();
        return OperationSubmission::busy();
    }

    job_->active = true;
    job_->ticket = next_ticket_locked(command.generation);
    job_->include_directories = command.include_directories;
    job_->filter = command.filter;
    job_->visitor = command.visitor;
    job_->root_count = command.root_count;
    for (size_t i = 0; i < command.root_count; ++i) {
        copy_cstr(job_->roots[i].path,
                  sizeof(job_->roots[i].path),
                  command.roots[i].path);
        job_->roots[i].recursive = command.roots[i].recursive;
        job_->roots[i].children = command.roots[i].children;
    }

    std::shared_ptr<StorageScanSnapshot> snapshot(
        new (std::nothrow) StorageScanSnapshot());
    if (!snapshot) {
        clear_job_locked();
        unlock();
        return OperationSubmission::busy();
    }
    snapshot->generation_ = command.generation;
    job_->snapshot = std::move(snapshot);

    const OperationTicket ticket = job_->ticket;
    releases_.admit(ticket);
    unlock();
    wake();
    return OperationSubmission::accepted(ticket);
}

bool StorageScanService::abandon(OperationTicket ticket) {
    if (!releases_.request(ticket)) return false;
    wake();
    return true;
}

bool StorageScanService::take_completion(
    OperationTicket ticket,
    StorageScanCompletion &completion) {
    if (!ticket.valid() || !lock()) return false;
    if (!completion_ready_ || completion_.ticket != ticket ||
        !releases_.remove(ticket, StorageSlotAction::None)) {
        unlock();
        return false;
    }

    completion = std::move(completion_);
    completion_ = {};
    completion_ready_ = false;
    unlock();
    return true;
}

bool StorageScanService::progress(OperationTicket ticket, size_t &entries) const {
    if (!ticket.valid() || !lock(0)) return false;

    const auto *snapshot = job_ && job_->active && job_->ticket == ticket
        ? job_->snapshot.get()
        : completion_ready_ && completion_.ticket == ticket
            ? completion_.snapshot.get() : nullptr;
    if (snapshot) entries = snapshot->size();
    const bool found = snapshot != nullptr;
    unlock();
    return found;
}

bool StorageScanService::reserve_entries_locked(size_t needed) {
    StorageScanSnapshot &snapshot = *job_->snapshot;
    if (needed <= snapshot.entry_capacity_) return true;

    size_t capacity = snapshot.entry_capacity_
        ? snapshot.entry_capacity_ * 2
        : SCAN_INITIAL_ENTRY_CAPACITY;
    while (capacity < needed) capacity *= 2;

    StorageScanSnapshot::Entry *entries =
        static_cast<StorageScanSnapshot::Entry *>(Memory::calloc_large(
            capacity, sizeof(StorageScanSnapshot::Entry), false));
    if (!entries) return false;

    if (snapshot.entries_) {
        memcpy(entries,
               snapshot.entries_,
               snapshot.entry_count_ * sizeof(*entries));
        Memory::free(snapshot.entries_);
    }
    snapshot.entries_ = entries;
    snapshot.entry_capacity_ = capacity;
    return true;
}

bool StorageScanService::reserve_paths_locked(size_t needed) {
    StorageScanSnapshot &snapshot = *job_->snapshot;
    if (needed <= snapshot.paths_capacity_) return true;

    size_t capacity = snapshot.paths_capacity_
        ? snapshot.paths_capacity_ * 2
        : SCAN_INITIAL_PATH_CAPACITY;
    while (capacity < needed) capacity *= 2;

    char *paths = static_cast<char *>(Memory::alloc_large(capacity, false));
    if (!paths) return false;

    if (snapshot.paths_) {
        memcpy(paths, snapshot.paths_, snapshot.paths_length_);
        Memory::free(snapshot.paths_);
    }
    snapshot.paths_ = paths;
    snapshot.paths_capacity_ = capacity;
    return true;
}

bool StorageScanService::append_entry_locked(const char *path,
                                             bool directory,
                                             uint8_t root_index,
                                             uint64_t size,
                                             uint64_t modified) {
    if (!job_->snapshot || !path || !path[0]) return false;

    if (job_->visitor && !job_->visitor->collect({path, directory, root_index, size, modified})) {
        return true;
    }

    StorageScanSnapshot &snapshot = *job_->snapshot;
    const size_t path_length = strlen(path) + 1;
    if (!reserve_entries_locked(snapshot.entry_count_ + 1) ||
        !reserve_paths_locked(snapshot.paths_length_ + path_length)) {
        return false;
    }

    StorageScanSnapshot::Entry &entry =
        snapshot.entries_[snapshot.entry_count_++];
    entry.path_offset = static_cast<uint32_t>(snapshot.paths_length_);
    entry.directory = directory;
    entry.root_index = root_index;
    entry.size = directory ? 0 : size;
    entry.modified = modified;

    memcpy(snapshot.paths_ + snapshot.paths_length_, path, path_length);
    snapshot.paths_length_ += path_length;
    return true;
}

bool StorageScanService::push_directory_locked(const char *path,
                                               bool recursive,
                                               uint8_t root_index,
                                               const char *&error) {
    if (job_->walk_depth >= SCAN_MAX_DEPTH) {
        return job_->reject_path(error, "scan_depth_exceeded", path, "");
    }

    Job::WalkFrame &frame = job_->walk[job_->walk_depth];
    if (!frame.directory.open(path)) {
        error = "scan_directory_open_failed";
        return false;
    }

    ++job_->walk_depth;
    copy_cstr(frame.path, sizeof(frame.path), path);
    frame.recursive = recursive;
    frame.root_index = root_index;
    return true;
}

bool StorageScanService::start_next_root_locked(const char *&error) {
    while (job_->root_index < job_->root_count) {
        const size_t root_index = job_->root_index;
        const Job::Root &root = job_->roots[root_index];

        char child_path[AC_STORAGE_PATH_MAX] = {};
        const char *path = root.path;
        if (root.children) {
            if (job_->child_index == root.children->size()) {
                ++job_->root_index;
                job_->child_index = 0;
                continue;
            }
            const char *name = (*root.children)[job_->child_index++].c_str();
            if (!*name || *name == '/' || name[strlen(name) - 1] == '/' ||
                !storage_append_child_path(path, name, child_path, sizeof(child_path)) ||
                !storage_user_path_valid(child_path)) {
                return job_->reject_path(error, "scan_child_path_invalid", path, name);
            }
            path = child_path;
        } else {
            ++job_->root_index;
        }

        struct stat info{};
        if (!Storage::file_stat(path, info)) {
            if (errno == ENOENT) return true;
            error = "scan_root_stat_failed";
            return false;
        }
        const bool directory = S_ISDIR(info.st_mode);
        const uint64_t size = directory ? 0 : info.st_size;
        const auto last_write = info.st_mtime;
        const uint64_t modified = last_write > 0
            ? static_cast<uint64_t>(last_write)
            : 0;

        if (directory) {
            if (job_->include_directories &&
                !append_entry_locked(path,
                                     true,
                                     static_cast<uint8_t>(root_index),
                                     0,
                                     modified)) {
                error = "scan_snapshot_alloc_failed";
                return false;
            }
            return push_directory_locked(path,
                                         root.recursive,
                                         static_cast<uint8_t>(root_index),
                                         error);
        }

        if (!append_entry_locked(path,
                                 false,
                                 static_cast<uint8_t>(root_index),
                                 size,
                                 modified)) {
            error = "scan_snapshot_alloc_failed";
            return false;
        }
        return true;
    }
    return false;
}

bool StorageScanService::scan_next_entry_locked(const char *&error) {
    if (job_->walk_depth == 0) return start_next_root_locked(error);

    Job::WalkFrame &frame = job_->walk[job_->walk_depth - 1];
    StorageDirChild child;
    const auto result = frame.directory.next(&child);
    if (result == DirectoryRead::Error) {
        if (errno == ENAMETOOLONG) job_->failure = OperationOutcome::failed();
        error = "scan_directory_read_failed";
        return false;
    }
    if (result == DirectoryRead::End) {
        frame = Job::WalkFrame();
        job_->walk_depth--;
        return true;
    }

    using Visit = StorageScanCommand::Visit;
    const auto visit = job_->filter
        ? job_->filter(job_->walk_depth, child.name, child.is_dir) : Visit::Collect;
    if (visit == Visit::Skip) return true;

    char child_path[AC_STORAGE_PATH_MAX] = {};
    if (!storage_append_child_path(frame.path,
                                   child.name,
                                   child_path,
                                   sizeof(child_path)) ||
        !storage_user_path_valid(child_path)) {
        return job_->reject_path(error, "scan_child_path_invalid", frame.path, child.name);
    }

    const uint64_t modified = child.last_write > 0
        ? static_cast<uint64_t>(child.last_write)
        : 0;
    if (child.is_dir) {
        if ((visit == Visit::Collect || visit == Visit::CollectAndDescend) && job_->include_directories &&
            !append_entry_locked(child_path,
                                 true,
                                 frame.root_index,
                                 0,
                                 modified)) {
            error = "scan_snapshot_alloc_failed";
            return false;
        }
        if (frame.recursive && (!job_->filter || visit == Visit::Descend || visit == Visit::CollectAndDescend)) {
            if (job_->visitor && !job_->visitor->descend({child_path, true, frame.root_index, 0, modified}))
                return true;
            return push_directory_locked(child_path,
                                         true,
                                         frame.root_index,
                                         error);
        }
        return true;
    }

    if (!append_entry_locked(child_path,
                             false,
                             frame.root_index,
                             child.size,
                             modified)) {
        error = "scan_snapshot_alloc_failed";
        return false;
    }
    return true;
}

void StorageScanService::close_directories_locked() {
    if (!job_) return;
    while (job_->walk_depth > 0) {
        Job::WalkFrame &frame = job_->walk[job_->walk_depth - 1];
        if (frame.directory) {
            frame.directory.close();
        }
        frame = Job::WalkFrame();
        job_->walk_depth--;
    }
}

void StorageScanService::clear_job_locked() {
    if (!job_) return;
    close_directories_locked();

    // Reconstruct in place: assigning Job() materializes the 5 KiB walk
    // state on the storage task stack.
    job_->~Job();
    new (job_) Job();

    release_maintenance_locked();
}

void StorageScanService::finish_locked(OperationOutcome outcome,
                                       const char *error) {
    if (releases_.finish(job_->ticket) != StorageSlotAction::Abandon) {
        completion_ = {};
        completion_.ticket = job_->ticket;
        completion_.outcome = outcome;
        if (outcome.disposition == OperationDisposition::Succeeded)
            completion_.snapshot = job_->snapshot;
        copy_cstr(completion_.error, sizeof(completion_.error), error);
        completion_ready_ = true;
    }
    clear_job_locked();
}

bool StorageScanService::step() {
    if (!ready() || !lock()) return false;

    if (completion_ready_ && releases_.remove(completion_.ticket, StorageSlotAction::Abandon)) {
        completion_ = {};
        completion_ready_ = false;
        unlock();
        return true;
    }
    if (job_->active && releases_.remove(job_->ticket, StorageSlotAction::Abandon)) {
        clear_job_locked();
        unlock();
        return true;
    }

    if (paused_.load(std::memory_order_acquire)) {
        const bool released = maintenance_claimed_;
        release_maintenance_locked();
        unlock();
        return released;
    }
    if (!job_->active) {
        release_maintenance_locked();
        unlock();
        return false;
    }
    if (!claim_maintenance_locked()) {
        unlock();
        return false;
    }
    if (!Storage::mounted()) {
        finish_locked(OperationOutcome::retry(), "storage_unavailable");
        unlock();
        return true;
    }

    const uint32_t started_ms = millis();
    bool worked = false;
    do {
        const char *error = nullptr;
        if (!scan_next_entry_locked(error)) {
            if (error) {
                finish_locked(job_->failure, error);
            } else {
                finish_locked(OperationOutcome::succeeded());
            }
            unlock();
            return true;
        }
        worked = true;
    } while (job_->active &&
             static_cast<uint32_t>(millis() - started_ms) <
                 SCAN_STEP_BUDGET_MS);

    release_maintenance_locked();
    unlock();
    return worked;
}

bool StorageScanService::release_media() {
    if (!lock(0)) return false;

    releases_.reset();
    if (job_) clear_job_locked();
    completion_ready_ = false;
    completion_ = {};
    unlock();
    return true;
}

}  // namespace aircannect
