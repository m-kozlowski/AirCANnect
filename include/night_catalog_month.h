#pragma once

#include "large_byte_buffer.h"
#include "night_catalog.h"

namespace aircannect {

// Only clock corrections crossing a month boundary need entries. An
// unmentioned month publishes independently.
class NightCatalogMonthGroups {
public:
    void link(SleepDayId a, SleepDayId b);
    uint32_t group(SleepDayId day) const;
    struct Review {
        SleepDayId first;
        uint64_t signature, base_version;
        uint32_t metadata_days = 0;
        uint64_t metadata_listing = 0;
    };
    std::vector<Review, LargeAllocator<Review>> reviewed;
    std::vector<uint32_t, LargeAllocator<uint32_t>> unresolved_groups;
    uint64_t listing_witness = 0;
    bool listing_unchanged = false;
    template <class Visit> void visit_group(uint32_t key, Visit visit) const {
        visit((key - 1) / 12, (key - 1) % 12 + 1);
        for (const auto &member : members_) {
            if (member.group == key) visit((member.month - 1) / 12, (member.month - 1) % 12 + 1);
        }
    }

private:
    struct Member { uint32_t month, group; };
    std::vector<Member, LargeAllocator<Member>> members_;
};

// The year directory selects the page and retains negative decisions even
// when a month no longer has any rows. Visibility is not source ownership.
struct NightCatalogMonthRef {
    uint32_t present = 0;
    uint32_t removed = 0;
    uint32_t visible = 0;
    uint8_t slot = 0;
    uint8_t conflicts = 0, unresolved = 0;
    uint64_t version = 0;
    // Zero means no complete source verification for this version.
    uint64_t input_signature = 0;
    uint32_t input_group = 0;
    uint64_t listing_witness = 0;
    uint32_t local_days = 0, ready_days = 0;
    // Unknown on older directories, not proof that there is no work.
    int64_t remote_end_ms = INT64_MIN;
    uint64_t metadata_listing = 0;
};

struct NightCatalogYear {
    static constexpr size_t MonthBytes = 67;
    static constexpr size_t WireBytes = 8 + 12 * MonthBytes;

    uint16_t year = 0;
    NightCatalogMonthRef months[12] = {};

    static bool decode(unsigned year, const uint8_t *bytes, size_t size,
                       NightCatalogYear &out);
    std::shared_ptr<const LargeByteBuffer> encode() const;
};

// Two bits per civil year (absent, first slot, second slot). Only the head
// is replaced to publish a group of new month and year files together.
class NightCatalogHead {
public:
    static constexpr size_t WireBytes = 8 + 2500;
    static constexpr const char *Root = "/aircannect/report/index-v1";
    static constexpr const char *Path = "/aircannect/report/index-v1/head.bin";

    bool open(std::shared_ptr<const LargeByteBuffer> bytes);
    uint8_t slot(unsigned year) const;
    bool select(unsigned year, uint8_t slot);
    const std::shared_ptr<const LargeByteBuffer> &bytes() const { return bytes_; }

    static bool year_path(unsigned year, uint8_t slot, char *out, size_t size,
                          const char *root = Root);
    static bool month_path(unsigned year, unsigned month, uint8_t slot,
                           char *out, size_t size, const char *root = Root);

    // Base is the published head, even when staging a second month of
    // the same year. Both months must stay private until the head write.
    bool prepare_year(const NightCatalogHead &base, unsigned year,
                      char *out, size_t size, const char *root = Root);

private:
    std::shared_ptr<const LargeByteBuffer> bytes_;
};

// A loaded page or a month known to be absent in an accepted directory.
// The caller must not substitute a failed read for the latter.
class NightCatalogMonth {
public:
    bool open(unsigned year, unsigned month, const NightCatalogMonthRef &ref,
              std::shared_ptr<const NightCatalog> records);

    // Merge only legacy dates without a newer row or an explicit removal.
    // A migrated date can be hidden from the calendar and still own its row.
    bool import_missing(std::shared_ptr<const NightCatalog> legacy,
                        uint32_t legacy_visible);
    bool recover_imported_source(const NightCatalog &row, bool visible);
    bool apply_changes(const NightCatalog &rows, uint32_t upserts,
                       uint32_t removals, uint32_t visible_upserts);
    bool set_visible(SleepDayId day, bool visible);

    const NightCatalogMonthRef &ref() const { return ref_; }
    const std::shared_ptr<const NightCatalog> &records() const { return records_; }
    bool needs_pin(SleepDayId day) const;
    bool removed(SleepDayId day) const;
    bool imported() const { return from_legacy_; }
    uint32_t written_days() const { return written_days_; }

private:
    friend class NightCatalogPageStorage;
    bool apply_pinned(const NightCatalog &row, bool visible);
    bool replace(std::shared_ptr<const NightCatalog> records, uint32_t visible,
                 uint32_t confirmed_removals);
    SleepDayId first_;
    uint32_t valid_days_ = 0;
    uint8_t committed_slot_ = 0;
    uint32_t pin_days_ = 0;
    uint32_t written_days_ = 0;
    bool from_legacy_ = false;
    NightCatalogMonthRef ref_;
    std::shared_ptr<const NightCatalog> records_;
};

}  // namespace aircannect
