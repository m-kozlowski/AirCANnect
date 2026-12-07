#include "storage_internal.h"

#include <algorithm>
#include <errno.h>
#include <string.h>
#include <unistd.h>

#include "memory_manager.h"
#include "large_object.h"
#include "string_util.h"
#include "storage_path.h"
#include "storage_range_write_port.h"

namespace aircannect::Storage {

namespace {

struct WriteHandleCache {
    struct Entry {
        char path[AC_STORAGE_PATH_MAX] = {};
        int descriptor = -1;
    };

    static constexpr size_t Capacity = 3;
    Entry entries[Capacity];
    size_t count = 0;

    int take(size_t index) {
        const int descriptor = entries[index].descriptor;
        for (size_t i = index + 1; i < count; ++i) entries[i - 1] = entries[i];
        entries[--count] = {};
        return descriptor;
    }
};

WriteHandleCache *write_handles = nullptr;
bool write_close_failed = false;

void close_cached(size_t index) {
    auto &entry = write_handles->entries[index];
    if (close_descriptor(entry.path, entry.descriptor) != 0) {
        write_close_failed = true;
    }
    (void)write_handles->take(index);
}

}  // namespace

int close_descriptor(const char *path, int descriptor) {
    const int result = ::close(descriptor);
    if (result != 0) log_io_error("close", path, errno);
    return result;
}

int take_write_handle(const char *path, bool reserve) {
    if (!write_handles) return -1;

    for (size_t i = 0; i < write_handles->count; ++i) {
        if (strcmp(write_handles->entries[i].path, path) == 0) {
            return write_handles->take(i);
        }
    }

    if (reserve && write_handles->count == WriteHandleCache::Capacity) {
        close_cached(0);
    }
    return -1;
}

void close_write_handle(const char *path, int descriptor, bool retain) {
    if (descriptor < 0) return;
    if (retain && !write_handles) {
        write_handles = LargeObject::create<WriteHandleCache>();
    }

    if (!retain || !write_handles) {
        if (close_descriptor(path, descriptor) != 0) write_close_failed = true;
        return;
    }

    auto &entry = write_handles->entries[write_handles->count++];
    copy_cstr(entry.path, sizeof(entry.path), path);
    entry.descriptor = descriptor;
}

bool release_write_handles() {
    if (!write_handles) return false;

    const bool released = write_handles->count != 0;
    while (write_handles->count) close_cached(0);
    LargeObject::destroy(write_handles);
    write_handles = nullptr;
    return released;
}

bool finish_write_handles() {
    release_write_handles();
    const bool succeeded = !write_close_failed;
    write_close_failed = false;
    return succeeded;
}

void release_write_handle(const char *path) {
    if (!write_handles) return;
    for (size_t i = 0; i < write_handles->count; ++i) {
        if (strcmp(write_handles->entries[i].path, path) == 0) {
            close_cached(i);
            return;
        }
    }
}

ParentDirectoryStep ensure_parent_directory_step(const char *path,
                                                 ParentDirectoryCursor &cursor) {
    if (!storage_user_path_valid(path) || cursor.offset > strlen(path)) {
        return ParentDirectoryStep::Failed;
    }

    const size_t length = strlen(path);
    if (cursor.offset == length) return ParentDirectoryStep::Done;

    if (cursor.offset == 0) {
        const char *last = strrchr(path, '/');
        if (last == path) {
            cursor.offset = length;
            return ParentDirectoryStep::Done;
        }

        cursor.offset = static_cast<size_t>(last - path);
    }

    char parent[AC_STORAGE_PATH_MAX] = {};
    memcpy(parent, path, cursor.offset);

    if (!cursor.creating) {
        struct stat info {};
        if (!file_stat(parent, info)) {
            if (errno != ENOENT) return ParentDirectoryStep::Failed;

            // Search upward one parent per turn; the mounted root already exists.
            const size_t previous =
                static_cast<size_t>(strrchr(parent, '/') - parent);

            if (previous == 0) cursor.creating = true;
            else cursor.offset = previous;
            return ParentDirectoryStep::More;
        }

        if (!S_ISDIR(info.st_mode)) return ParentDirectoryStep::Failed;
        cursor.creating = true;
    } else if (!ensure_dir(parent)) {
        return ParentDirectoryStep::Failed;
    }

    const char *next = strchr(path + cursor.offset + 1, '/');
    cursor.offset = next ? static_cast<size_t>(next - path) : length;
    return next ? ParentDirectoryStep::More : ParentDirectoryStep::Done;
}

bool ensure_parent_directories(const char *path) {
    ParentDirectoryCursor cursor;
    ParentDirectoryStep result;
    do {
        result = ensure_parent_directory_step(path, cursor);
    } while (result == ParentDirectoryStep::More);

    return result == ParentDirectoryStep::Done;
}

uint64_t file_modified(const char *path) {
    struct stat info {};
    return file_stat(path, info) && S_ISREG(info.st_mode) && info.st_mtime > 0
        ? static_cast<uint64_t>(info.st_mtime) : 0;
}

void observe_short_read(FILE *file, const char *path, size_t actual,
                        size_t requested, ShortReadStatus *status) {
    const int read_errno = errno;
    const bool file_error = ferror(file) != 0;
    if (status) *status = {read_errno, feof(file) != 0, file_error};

    if (file_error) log_io_error("read", path, read_errno, actual, requested);
}

DmaStagingBuffer::~DmaStagingBuffer() {
    reset();
}

uint8_t *DmaStagingBuffer::get(size_t transfer_size) {
    if (!attempted_ && transfer_size >= 1024) {
        attempted_ = true;
        data_ = static_cast<uint8_t *>(Memory::alloc_dma(Capacity));
    }

    return data_;
}

void DmaStagingBuffer::reset() {
    Memory::free(data_);
    data_ = nullptr;
    attempted_ = false;
}

void DmaStagingBuffer::configure_reader(FILE *file, size_t bytes, size_t fallback_size) {
    if (bytes >= Capacity) {
        auto *buffer = reinterpret_cast<char *>(get(Capacity));
        if (buffer && setvbuf(file, buffer, _IOFBF, Capacity) == 0) return;
        reset();
    }

    if (fallback_size) setvbuf(file, nullptr, _IOFBF, fallback_size);
}

bool DmaStagingBuffer::seek_reader(FILE *file, uint32_t offset, uint64_t file_size) const {
    if (offset > INT32_MAX) {
        errno = EOVERFLOW;
        return false;
    }

    const size_t prefix = data_ && offset < file_size ? offset % Capacity : 0;
    if (fseek(file, static_cast<long>(offset - prefix), SEEK_SET) != 0) return false;

    // Consume the prefix through stdio so later refills start on a DMA page.
    uint8_t discard[128];
    for (size_t left = prefix; left;) {
        const size_t count = std::min(left, sizeof(discard));
        if (fread(discard, 1, count, file) != count) return false;
        left -= count;
    }
    return true;
}

namespace {

template <typename Write, typename Span>
size_t write_staged(Write write, Span span, size_t size,
                    DmaStagingBuffer &staging, size_t first_offset = 0) {
    // S3 SDMMC otherwise bounces PSRAM data through one 512-byte DMA sector
    // per transaction. Keep stdio buffers small so they do not undo staging.
    uint8_t *dma = staging.get(size);

    size_t written = 0;
    while (written < size) {
        size_t available = 0;
        const uint8_t *data = span(written, available);
        if (!data || !available) break;

        size_t chunk = std::min(available, size - written);
        const size_t position = first_offset + written;
        constexpr size_t sector = DmaStagingBuffer::SectorBytes;
        alignas(4) uint8_t joined_sector[sector];
        uint8_t *gather = dma;
        if (gather) {
            chunk = std::min(DmaStagingBuffer::Capacity -
                position % DmaStagingBuffer::Capacity, size - written);
        } else if (chunk < size - written) {
            // A payload span may end mid-sector even without DMA staging.
            const size_t suffix = (position + chunk) % sector;
            if (chunk > suffix) {
                chunk -= suffix;
            } else {
                gather = joined_sector;
                chunk = std::min(sector - position % sector, size - written);
            }
        }

        if (gather) {
            size_t copied = 0;
            while (copied < chunk) {
                data = span(written + copied, available);
                if (!data || !available) break;
                const size_t count = std::min(available, chunk - copied);
                memcpy(gather + copied, data, count);
                copied += count;
            }
            if (copied != chunk) break;
            data = gather;
        }
        const size_t part = write(data, chunk);
        written += part;
        if (part != chunk) break;
    }

    return written;
}

}  // namespace

size_t write_buffer(File &file, const uint8_t *data, size_t size,
                    DmaStagingBuffer &staging) {
    return write_staged([&file](const uint8_t *bytes, size_t count) {
        return file.write(bytes, count);
    }, [data, size](size_t offset, size_t &available) {
        available = size - offset;
        return data + offset;
    }, size, staging);
}

size_t write_buffers(int descriptor, const StorageRangeWriteCommand &command,
                     size_t offset, size_t size, DmaStagingBuffer &staging) {
    release_read_handle(command.path.c_str());

    return write_staged([descriptor, &command](const uint8_t *bytes, size_t count) {
        errno = 0;
        const ssize_t written = ::write(descriptor, bytes, count);
        const int error = errno;
        if (written < 0 || static_cast<size_t>(written) != count) {
            log_io_error("write", command.path.c_str(), error,
                         written > 0 ? static_cast<size_t>(written) : 0, count);
        }
        return written > 0 ? static_cast<size_t>(written) : 0;
    }, [&command, offset](size_t position, size_t &available) {
        return command.span(offset + position, available);
    }, size, staging, command.offset + offset);
}

}  // namespace aircannect::Storage
