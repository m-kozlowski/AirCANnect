#pragma once

#include "night_catalog_month.h"
#include "storage_atomic_write_port.h"
#include "storage_bounded_file_loader.h"

#include <array>

namespace aircannect {

struct SummaryIndexedRecord {
    std::array<uint8_t, 32> digest{};
    uint32_t offset = 0, length = 0;
    uint32_t frame = UINT32_MAX, put_frame = UINT32_MAX;
};

struct SummaryIndexCheckpoint {
    NightCatalogHead head;
    uint64_t sequence = 0;
    uint32_t end = 0, last_frame = 0;
    bool incomplete = false;
};

// One selected month at a time. A missing slot is a known absence; a
// missing or unreadable file selected by a slot is an unavailable index.
class SummaryIndexPages {
public:
    enum class Result { Waiting, Ready, Missing, Invalid, Unavailable };

    void begin(StorageReadPort &read, StorageAtomicWritePort &write);
    ~SummaryIndexPages();
    void reset();
    void bind(std::string root, SummaryIndexCheckpoint checkpoint, uint32_t generation);
    Result mount();
    Result select(unsigned year, unsigned month);

    const SummaryIndexCheckpoint &checkpoint() const { return base_; }
    const SummaryIndexedRecord *get(unsigned day) const;
    void put(unsigned day, const SummaryIndexedRecord &row);
    Result stage();
    Result commit(uint64_t sequence, uint32_t end, uint32_t last_frame, bool incomplete = false);

private:
    Result load(const char *path, size_t size, std::shared_ptr<const LargeByteBuffer> &out);
    Result save(const char *path, std::shared_ptr<const LargeByteBuffer> bytes);

    StorageBoundedFileLoader reader_;
    StorageAtomicWritePort *writes_ = nullptr;
    OperationTicket ticket_;
    std::string root_;
    uint32_t generation_ = 0;

    SummaryIndexCheckpoint base_;
    NightCatalogHead draft_;
    NightCatalogYear year_;
    unsigned month_ = 0;
    std::array<SummaryIndexedRecord, 31> rows_{};
    uint32_t present_ = 0;
    bool leaf_staged_ = false;
    std::shared_ptr<const LargeByteBuffer> pending_;
};

}  // namespace aircannect
