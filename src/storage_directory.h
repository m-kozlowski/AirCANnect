#pragma once

#include <memory>
#include <stdint.h>
#include <time.h>

#include "storage_path.h"

namespace aircannect {

struct StorageDirChild {
    char name[AC_STORAGE_PATH_MAX] = {};
    bool is_dir = false;
    uint64_t size = 0;
    time_t last_write = 0;
};

enum class DirectoryRead { Entry, End, Error };

class StorageDirectory {
public:
    bool open(const char *path);
    void close() { state_.reset(); }
    explicit operator bool() const { return bool(state_); }

    DirectoryRead next(StorageDirChild *out);
    // End means the directory was shortened before the saved position.
    DirectoryRead skip(uint32_t count);

private:
    struct State;
    struct Close { void operator()(State *) const; };
    std::unique_ptr<State, Close> state_;
};

}  // namespace aircannect
