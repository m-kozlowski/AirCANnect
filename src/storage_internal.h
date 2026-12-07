#pragma once

#include <FS.h>
#include <cstdio>
#include <sys/stat.h>

#include "storage_admission.h"
#include "storage_path.h"
#include "storage_manager.h"
#include "storage_io_diagnostics.h"

namespace aircannect { struct StorageRangeWriteCommand; }

namespace aircannect::Storage {

// Explicitly confirmed format, called before begin() and any SD owner starts.
bool format_card_on_boot(char *error, size_t size);

// Storage task only, after all local filesystem users have closed their files.
void unmount();
void set_sdmmc_mount_in_progress(bool mounting);

bool ensure_dir(const char *path);
bool exists(const char *path);
bool file_stat(const char *path, struct stat &info);
int mounted_fat_drive();
// SDMMC manufacturer, OEM and serial from the local mount, or zero if unknown.
uint64_t mounted_sd_identity();
bool remove(const char *path, StoragePathChange change = StoragePathChange::Removal);
bool rmdir(const char *path, StoragePathChange change = StoragePathChange::Removal);
bool rename(const char *from, const char *to, StoragePathChange change = StoragePathChange::InternalMove);
File open(const char *path, const char *mode);
struct ShortReadStatus {
    int error_number = 0;
    bool eof = false;
    bool file_error = false;
};

// Optional output for a short read. Its owner must outlive the open file.
File open_sequential(const char *path, ShortReadStatus *short_read = nullptr);
void observe_short_read(FILE *file, const char *path, size_t actual,
                        size_t requested, ShortReadStatus *status = nullptr);
// Optional output is the VFS constructor's path-stat snapshot. Request it
// only for read-only opens; writes do not refresh it.
File open(const char *path, const char *mode, struct stat *opened_stat);
File open_observed_file(const char *mount_point, const char *path,
                         const char *mode, struct stat *opened_stat = nullptr,
                         bool sequential = false, ShortReadStatus *short_read = nullptr);
int open_descriptor(const char *path, int flags);
int close_descriptor(const char *path, int descriptor);

// Registered before the worker starts; callbacks run on the storage task.
using PathChangeCallback = void (*)(const char *path, StoragePathChange change);
void set_path_change_callback(PathChangeCallback callback);

// Before mutations; nullptr releases the reader for remount/resource pressure.
using ReadReleaseCallback = bool (*)(const char *path);
void set_read_release_callback(ReadReleaseCallback callback);
bool release_read_handle(const char *path = nullptr);

// At most three retained range-write descriptors, including an active retaining
// write. One-shot writes reserve no cache slot; resource pressure evicts on open.
// finish reports errors from earlier closes.
int take_write_handle(const char *path, bool reserve = true);
void close_write_handle(const char *path, int descriptor, bool retain);
bool release_write_handles();
void release_write_handle(const char *path);
bool finish_write_handles();

// Owned by the open reader or active write, not reserved while idle.
class DmaStagingBuffer {
public:
    static constexpr size_t SectorBytes = 512;
    static constexpr size_t Capacity = 4096;
    static_assert(Capacity % SectorBytes == 0);
    DmaStagingBuffer() = default;
    ~DmaStagingBuffer();
    DmaStagingBuffer(const DmaStagingBuffer &) = delete;
    DmaStagingBuffer &operator=(const DmaStagingBuffer &) = delete;

    uint8_t *get(size_t transfer_size);
    void configure_reader(FILE *file, size_t bytes, size_t fallback_size);
    bool seek_reader(FILE *file, uint32_t offset, uint64_t file_size) const;
    void reset();

private:
    uint8_t *data_ = nullptr;
    bool attempted_ = false;
};

size_t write_buffers(int descriptor, const StorageRangeWriteCommand &command,
                     size_t offset, size_t size, DmaStagingBuffer &staging);

// Storage-task file preparation and post-close metadata
enum class ParentDirectoryStep : uint8_t { More, Done, Failed };
struct ParentDirectoryCursor {
    size_t offset = 0;
    bool creating = false;
};

ParentDirectoryStep ensure_parent_directory_step(const char *path,
                                                 ParentDirectoryCursor &cursor);
bool ensure_parent_directories(const char *path);
uint64_t file_modified(const char *path);

size_t write_buffer(File &file, const uint8_t *data, size_t size,
                    DmaStagingBuffer &staging);

// Storage owner only. Arduino's void flush() hides fflush/fsync failures.
bool flush_file(File &file);

bool poll(bool allow_capacity_update);
bool retry_mount();

// Storage task only: refresh FAT free space after deletion or before a
// reserve-limited write. Other tasks consume space_snapshot(), without I/O.
StorageSpaceSnapshot refresh_space();

}  // namespace aircannect::Storage
