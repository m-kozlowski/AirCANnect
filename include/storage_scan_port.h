#pragma once

#include <memory>
#include <stddef.h>
#include <stdint.h>
#include <string>
#include <vector>

#include "large_allocator.h"
#include "operation_outcome.h"
#include "storage_path.h"

namespace aircannect {

namespace test {
class StorageScanSnapshotFixture;
}

static constexpr size_t AC_STORAGE_SCAN_ROOT_MAX = 8;

using StorageScanChildren = std::vector<std::string, LargeAllocator<std::string>>;

struct StorageScanRoot {
    const char *path = nullptr;
    bool recursive = false;
    // When set, visit these relative paths, keeping the logical root index.
    std::shared_ptr<const StorageScanChildren> children = {};
};

struct StorageScanEntryView {
    const char *path = nullptr;
    bool directory = false;
    uint8_t root_index = 0;
    uint64_t size = 0;
    uint64_t modified = 0;
};

class StorageScanVisitor {
public:
    virtual ~StorageScanVisitor() = default;
    // Called on the Storage worker. The path is borrowed for this call only.
    // Return true to retain this entry in the scan snapshot.
    virtual bool collect(const StorageScanEntryView &entry) noexcept = 0;
    // Called only for a directory the name filter would descend into.
    virtual bool descend(const StorageScanEntryView &) const noexcept { return true; }
};

struct StorageScanCommand {
    // request_scan() copies every root before returning.
    const StorageScanRoot *roots = nullptr;
    size_t root_count = 0;
    bool include_directories = false;
    uint32_t generation = 0;

    // Optional pruning for recursive scans. Depth 1 is a child of the root.
    enum class Visit { Skip, Descend, Collect, CollectAndDescend };
    using Filter = Visit (*)(size_t depth, const char *name, bool directory);
    Filter filter = nullptr;
    // An optional bounded result in place of collecting every path.
    // Inspect only after successful completion; an abandoned job retains it.
    std::shared_ptr<StorageScanVisitor> visitor = {};

    bool valid() const {
        return roots && root_count > 0 &&
               root_count <= AC_STORAGE_SCAN_ROOT_MAX && generation != 0;
    }
};

class StorageScanSnapshot {
public:
    ~StorageScanSnapshot();

    size_t size() const { return entry_count_; }
    uint32_t generation() const { return generation_; }
    bool entry(size_t index, StorageScanEntryView &out) const;

private:
    friend class StorageScanService;
    friend class test::StorageScanSnapshotFixture;

    struct Entry {
        uint64_t size = 0;
        uint64_t modified = 0;
        uint32_t path_offset = 0;
        bool directory = false;
        uint8_t root_index = 0;
    };

    Entry *entries_ = nullptr;
    size_t entry_count_ = 0;
    size_t entry_capacity_ = 0;
    char *paths_ = nullptr;
    size_t paths_length_ = 0;
    size_t paths_capacity_ = 0;
    uint32_t generation_ = 0;
};

struct StorageScanCompletion {
    OperationTicket ticket;
    OperationOutcome outcome;
    std::shared_ptr<const StorageScanSnapshot> snapshot;
    char error[AC_STORAGE_ERROR_MAX] = {};
};

class StorageScanPort {
public:
    virtual ~StorageScanPort() = default;

    virtual OperationSubmission request_scan(
        const StorageScanCommand &command) = 0;
    virtual bool abandon(OperationTicket ticket) = 0;
    virtual bool take_completion(
        OperationTicket ticket,
        StorageScanCompletion &completion) = 0;
    virtual bool progress(OperationTicket, size_t &) const { return false; }
};

}  // namespace aircannect
