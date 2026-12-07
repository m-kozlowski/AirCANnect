#include "storage_directory.h"

#include <cerrno>
#include <cstring>
#include <ff.h>

#include "debug_log.h"
#include "large_object.h"
#include "storage_internal.h"

namespace aircannect {
namespace {

time_t entry_mtime(const FILINFO &entry) {
    // Match ESP-IDF update_stat_struct: FAT stores local time, not UTC.
    struct tm local{};
    local.tm_year = 80 + (entry.fdate >> 9);
    local.tm_mon = ((entry.fdate >> 5) & 15) - 1;
    local.tm_mday = entry.fdate & 31;
    local.tm_hour = entry.ftime >> 11;
    local.tm_min = (entry.ftime >> 5) & 63;
    local.tm_sec = (entry.ftime & 31) * 2;
    local.tm_isdst = -1;
    return mktime(&local);
}

int directory_errno(FRESULT result) {
    switch (result) {
        case FR_NO_FILE: case FR_NO_PATH: return ENOENT;
        case FR_NOT_READY: case FR_INVALID_DRIVE: return ENODEV;
        case FR_NOT_ENOUGH_CORE: return ENOMEM;
        case FR_TOO_MANY_OPEN_FILES: return EMFILE;
        case FR_TIMEOUT: return ETIMEDOUT;
        case FR_LOCKED: return EBUSY;
        case FR_DENIED: return EACCES;
        default: return EIO;
    }
}

}  // namespace

struct StorageDirectory::State {
    FF_DIR directory{};
    FILINFO entry{};
    char path[AC_STORAGE_PATH_MAX + 2]{};
};

void StorageDirectory::Close::operator()(State *state) const {
    const auto result = f_closedir(&state->directory);
    if (result != FR_OK) Storage::log_io_error("closedir", state->path + 2, directory_errno(result));
    LargeObject::destroy(state);
}

bool StorageDirectory::open(const char *path) {
    close();
    const int drive = Storage::mounted_fat_drive();
    static_assert(FF_VOLUMES <= 10);
    if (drive < 0 || drive >= FF_VOLUMES || !path || path[0] != '/') {
        errno = drive < 0 || drive >= FF_VOLUMES ? ENODEV : EINVAL;
        return false;
    }
    if (strlen(path) >= AC_STORAGE_PATH_MAX) { errno = ENAMETOOLONG; return false; }

    std::unique_ptr<State, decltype(&LargeObject::destroy<State>)> opening(
        LargeObject::create<State>(), &LargeObject::destroy<State>);

    if (!opening) { errno = ENOMEM; return false; }
    opening->path[0] = '0' + drive;
    opening->path[1] = ':';
    strcpy(opening->path + 2, path);

    const auto result = f_opendir(&opening->directory, opening->path);
    if (result != FR_OK) {
        int error = directory_errno(result);
        if (error == ENOENT) {
            struct stat info{};
            if (!Storage::file_stat(path, info)) error = errno;
            else if (!S_ISDIR(info.st_mode)) error = ENOTDIR;
        }
        Storage::log_io_error("opendir", path, error);
        errno = error;
        return false;
    }
    state_.reset(opening.release());
    return true;
}

DirectoryRead StorageDirectory::next(StorageDirChild *out) {
    if (!state_) { errno = EBADF; return DirectoryRead::Error; }
    auto &entry = state_->entry;
    do {
        const auto result = f_readdir(&state_->directory, &entry);
        if (result != FR_OK) {
            const int error = directory_errno(result);
            Storage::log_io_error("readdir", state_->path + 2, error);
            errno = error;
            return DirectoryRead::Error;
        }
        if (!entry.fname[0]) return DirectoryRead::End;
    } while (!strcmp(entry.fname, ".") || !strcmp(entry.fname, ".."));

    if (strlen(entry.fname) >= sizeof(StorageDirChild::name)) {
        Log::logf(CAT_STORAGE, LOG_WARN, "directory name too long parent='%s' child='%s'\n",
                  state_->path + 2, entry.fname);
        Storage::log_io_error("readdir", state_->path + 2, ENAMETOOLONG);
        errno = ENAMETOOLONG;
        return DirectoryRead::Error;
    }
    if (out) {
        strcpy(out->name, entry.fname);
        out->is_dir = entry.fattrib & AM_DIR;
        out->size = out->is_dir ? 0 : entry.fsize;
        out->last_write = entry_mtime(entry);
    }
    return DirectoryRead::Entry;
}

DirectoryRead StorageDirectory::skip(uint32_t count) {
    while (count--) {
        const auto result = next(nullptr);
        if (result != DirectoryRead::Entry) return result;
    }
    return DirectoryRead::Entry;
}

}  // namespace aircannect
