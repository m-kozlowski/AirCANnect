#include <vfs_api.h>
#include <errno.h>
#include <string.h>

#include "storage_io_diagnostics.h"
#include "storage_path.h"
#include "storage_internal.h"

namespace aircannect::Storage {
namespace {

// Keep Arduino's File interface and buffering, but observe errors that its
// void flush/close API discards. No extra I/O is needed on successful transfers.
class ObservedFile final : public VFSFileImpl {
public:
    ObservedFile(VFSImpl *fs, const char *path, const char *mode, bool sequential,
                 ShortReadStatus *short_read)
        : VFSFileImpl(fs, path, mode), short_read_(short_read) {
        if (sequential && _f) staging_.configure_reader(_f, _stat.st_size, 512);
    }

    ~ObservedFile() override { close(); }

    size_t read(uint8_t *data, size_t size) override {
        errno = 0;
        const size_t actual = VFSFileImpl::read(data, size);
        if (actual < size && _f) {
            observe_short_read(_f, _path, actual, size, short_read_);
        }
        return actual;
    }

    size_t write(const uint8_t *data, size_t size) override {
        release_read_handle(_path);
        errno = 0;
        const size_t actual = VFSFileImpl::write(data, size);
        if (actual < size) log_io_error("write", _path, errno, actual, size);
        return actual;
    }

    bool seek(uint32_t offset, SeekMode mode) override {
        errno = 0;
        const bool ok = _f && mode == SeekSet && offset <= INT32_MAX
            ? staging_.seek_reader(_f, offset, _stat.st_size)
            : VFSFileImpl::seek(offset, mode);
        if (!ok) log_io_error("seek", _path, errno);
        return ok;
    }

    size_t size() const override {
        errno = 0;
        const size_t result = VFSFileImpl::size();
        if (errno) log_io_error("stat", _path, errno);
        return result;
    }

    time_t getLastWrite() override {
        errno = 0;
        const time_t result = VFSFileImpl::getLastWrite();
        if (errno) log_io_error("stat", _path, errno);
        return result;
    }

    void flush() override {
        if (!_f) return;

        if (fflush(_f) != 0) log_io_error("fflush", _path, errno);
        if (fsync(fileno(_f)) != 0) log_io_error("fsync", _path, errno);
    }

    void close() override {
        if (_f) {
            if (fclose(_f) != 0) log_io_error("close", _path, errno);
            _f = nullptr;
            staging_.reset();
        }
        if (_d) {
            if (closedir(_d) != 0) log_io_error("closedir", _path, errno);
            _d = nullptr;
        }

        VFSFileImpl::close();
    }

    bool next_dir_entry(char *path, size_t path_size, bool *is_dir) {
        if (!_d || !path || path_size == 0) return false;

        struct dirent *entry;
        do {
            errno = 0;
            entry = readdir(_d);
            if (!entry) {
                if (errno) log_io_error("readdir", _path, errno);
                return false;
            }
        } while ((entry->d_type != DT_REG && entry->d_type != DT_DIR) ||
                 strcmp(entry->d_name, ".") == 0 ||
                 strcmp(entry->d_name, "..") == 0);

        const char *separator = _path[strlen(_path) - 1] == '/' ? "" : "/";
        const int length = snprintf(path,
                                    path_size,
                                    "%s%s%s",
                                    _path,
                                    separator,
                                    entry->d_name);
        if (length < 0 || static_cast<size_t>(length) >= path_size) {
            log_io_error("open", _path, ENAMETOOLONG);
            return false;
        }

        if (is_dir) *is_dir = entry->d_type == DT_DIR;
        return true;
    }

    FileImplPtr openNextFile(const char *mode) override {
        char path[AC_STORAGE_PATH_MAX] = {};
        if (!next_dir_entry(path, sizeof(path), nullptr)) return {};

        auto file = open_observed(_fs, path, mode, nullptr);
        if (!*file) log_io_error("open", path, errno);
        return file;
    }

    String getNextFileName(bool *is_dir) override {
        char path[AC_STORAGE_PATH_MAX] = {};
        if (!next_dir_entry(path, sizeof(path), is_dir)) return String();
        return String(path);
    }

    static FileImplPtr open_observed(VFSImpl *fs, const char *path,
                                     const char *mode,
                                     struct stat *opened_stat, bool sequential = false,
                                     ShortReadStatus *short_read = nullptr) {
        errno = 0;
        auto file = std::make_shared<ObservedFile>(fs, path, mode, sequential, short_read);
        if (opened_stat) {
            *opened_stat = {};
            if (static_cast<bool>(*file)) {
                file->_getStat();  // FAT descriptor metadata has no modification time.
                *opened_stat = file->_stat;
            }
        }
        return file;
    }

private:
    DmaStagingBuffer staging_;
    ShortReadStatus *short_read_;
};

}  // namespace

bool flush_file(File &file) {
    if (!file) return false;

    const uint32_t errors = io_error_count();
    file.flush();
    return io_error_count() == errors;
}

File open_observed_file(const char *mount_point, const char *path,
                         const char *mode, struct stat *opened_stat, bool sequential,
                         ShortReadStatus *short_read) {
    static VFSImpl backend;
    backend.mountpoint(mount_point);
    return File(ObservedFile::open_observed(&backend, path, mode,
                                            opened_stat, sequential, short_read));
}

}  // namespace aircannect::Storage
