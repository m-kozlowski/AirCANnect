#pragma once

#include <array>
#include <memory>
#include <string>

#include "large_byte_buffer.h"
#include "sleep_day_id.h"
#include "storage_atomic_write_port.h"
#include "storage_range_write_port.h"
#include "storage_read_port.h"
#include "storage_scan_port.h"
#include "summary_fetch_reason.h"
#include "summary_archive_index.h"

namespace aircannect {
inline constexpr char SUMMARY_ARCHIVE_ROOT[] = "/aircannect/as11/summary";

// Facts observed at each end of a transfer, not inferred historical timezone.
struct SummaryClockObservation {
    int64_t utc_ms = 0;
    uint32_t uptime_ms = 0;
    bool utc_valid = false;
    bool ntp_synced = false;
    std::string clock_source;
    std::string timezone;
    int32_t timezone_offset_min = 0;
    bool timezone_offset_valid = false;
    std::string device_time;
    uint32_t device_sample_age_ms = 0;
    bool device_offset_valid = false;
    int64_t device_minus_utc_ms = 0;
    bool device_timezone_valid = false;
    int32_t device_timezone_min = 0;
};

struct SummaryObservation {
    std::string device_serial;
    std::string firmware;
    std::string device_firmware;
    uint32_t boot_id = 0;
    SummaryFetchReason reason = SummaryFetchReason::Unspecified;
    uint32_t session_id = 0;
    std::string session_start;
    std::string session_end;
    int64_t from_ms = 0;
    SummaryClockObservation started;
    SummaryClockObservation finished;
    std::shared_ptr<const LargeByteBuffer> payload;
    bool empty_payload = false;
};

enum class SummaryArchiveFailure : uint8_t { Retryable, Observation, Archive };

struct SummaryArchiveStatus {
    bool active = false;
    bool committed = false;
    SummaryArchiveFailure failure = SummaryArchiveFailure::Retryable;
    size_t blocked_archives = 0;
    const char *last_block_reason = nullptr;
    SummaryFetchReason reason = SummaryFetchReason::Unspecified;
    int64_t from_ms = 0;
    uint32_t segment = 0;
    uint64_t sequence = 0;
    uint64_t committed_bytes = 0;
    size_t records = 0;
    size_t new_records = 0;
    size_t changed = 0;
    uint32_t damaged_records = 0;
    char error[AC_STORAGE_ERROR_MAX] = {};
    char recovery_reason[AC_STORAGE_ERROR_MAX] = {};
};

// Source archive, independent of report generations and their cleanup.
// One worker owns the index; all filesystem access goes through storage ports.
class SummaryArchive {
public:
    SummaryArchive();
    ~SummaryArchive();
    SummaryArchive(const SummaryArchive &) = delete;
    SummaryArchive &operator=(const SummaryArchive &) = delete;

    void begin(StorageReadPort &read, StorageRangeWritePort &range,
               StorageAtomicWritePort &atomic, StorageScanPort &scan);
    bool start(const SummaryObservation &observation);
    bool resume_index();
    const char *blocked_reason(const std::string &serial) const;
    bool poll();
    void forget_media();
    const SummaryArchiveStatus &status() const;

    // Enumerate candidate days from all committed segments of the observed
    // AS11. A single-day read returns verified record_bytes; its callback
    // is optional. Paths passed to the callback are borrowed.
    using VisitRecord = void (*)(void *, const std::string &, int32_t,
                                 uint64_t, uint32_t, const std::array<uint8_t, 32> &);
    struct Cursor {
        SummaryIndexPages pages;
        uint32_t revision = 0;
        unsigned year = 1970, month = 1;
        uint32_t part = 0, present = 0;
        struct Location { SummaryIndexedRecord record; uint32_t segment; };
        std::array<Location, 31> rows{};
        bool found = false, bound = false, incomplete = false, damaged = false;

        // A targeted visit checks the originating frame and returns the same
        // accepted bytes to the report consumer.
        StorageBoundedFileLoader reader;
        enum class Check { None, Header, Metadata, PutHeader, PutMetadata, Payload } check = Check::None;
        uint32_t search_end = 0, frame = 0, meta = 0, meta_length = 0;
        uint64_t frame_sequence = 0;
        std::shared_ptr<const LargeByteBuffer> record_bytes;
    };
    using VisitResult = SummaryIndexPages::Result;
    VisitResult visit_committed_days(Cursor &cursor, void *context, VisitRecord visit,
                                     SleepDayId only = {}) const;
    std::shared_ptr<const LargeByteBuffer> pending_session_payload() const;

private:
    struct Impl;
    Impl *impl_ = nullptr;
};

}  // namespace aircannect
