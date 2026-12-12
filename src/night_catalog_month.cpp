#include "night_catalog_month.h"

#include <cstring>
#include <cstdio>

#include "calendar_utils.h"
#include "little_endian.h"
#include "night_catalog_builder.h"

namespace aircannect {
namespace {

constexpr uint8_t year_magic[] = {'A', 'C', 'Y', 'R'};
constexpr uint8_t head_magic[] = {'A', 'C', 'N', 'I', 1, 0, 0, 0};

uint32_t calendar_bits(unsigned year, unsigned month) {
    if (!year || year > 9999 || !month || month > 12) return 0;
    return (uint32_t(1) << calendar_days_in_month(year, month)) - 1;
}

bool valid_ref(const NightCatalogMonthRef &ref, uint32_t days) {
    return days && !(ref.present & ref.removed) &&
        !((ref.present | ref.removed) & ~days) && !(ref.visible & ~ref.present) &&
        ref.slot <= 2 && (ref.slot != 0) == (ref.present != 0);
}

bool valid_counts(const NightCatalogMonthRef &ref) {
    return ref.unresolved <= ref.conflicts && ref.conflicts <= __builtin_popcount(ref.present);
}

bool page_bits(const NightCatalog &page, SleepDayId first, uint32_t days,
               uint32_t &bits) {
    bits = 0;
    if (page.size() > 31) return false;
    for (size_t i = 0; i < page.size(); ++i) {
        const auto day = page.record(i)->sleep_day;
        const int offset = day.epoch_days() - first.epoch_days();
        if (offset < 0 || offset >= 31) return false;
        const uint32_t bit = uint32_t(1) << offset;
        if (!(days & bit) || (bits & bit)) return false;
        bits |= bit;
    }
    return true;
}

}  // namespace

uint32_t NightCatalogMonthGroups::group(SleepDayId day) const {
    int year;
    unsigned month, dom;
    if (!day.valid() || !calendar_civil_from_days(day.epoch_days(), year, month, dom)) return 0;
    const auto key = unsigned(year) * 12 + month;
    for (const auto &member : members_) if (member.month == key) return member.group;
    return key;
}

void NightCatalogMonthGroups::link(SleepDayId a, SleepDayId b) {
    const auto left = group(a), right = group(b);
    if (!left || !right || left == right) return;

    const auto newest = std::max(left, right), older = std::min(left, right);
    // Append first: an allocation failure leaves the existing links intact.
    members_.push_back({older, newest});
    for (auto &member : members_) if (member.group == older) member.group = newest;
}

bool NightCatalogHead::open(std::shared_ptr<const LargeByteBuffer> bytes) {
    if (!bytes || bytes->size() != WireBytes ||
        memcmp(bytes->data(), head_magic, sizeof(head_magic))) return false;

    const uint8_t *slots = bytes->data() + sizeof(head_magic);
    if (slots[0] & 3) return false; // There is no civil year zero.
    for (size_t i = 0; i < WireBytes - sizeof(head_magic); ++i) {
        if (slots[i] & (slots[i] >> 1) & 0x55) return false;
    }
    bytes_ = std::move(bytes);
    return true;
}

uint8_t NightCatalogHead::slot(unsigned year) const {
    if (!bytes_ || !year || year > 9999) return 0;
    return (bytes_->data()[sizeof(head_magic) + year / 4] >> (2 * (year % 4))) & 3;
}

bool NightCatalogHead::select(unsigned year, uint8_t slot) {
    if (!year || year > 9999 || !slot || slot > 2) return false;
    if (this->slot(year) == slot) return true;

    auto next = LargeByteBuffer::allocate_shared(WireBytes);
    if (!next) return false;
    if (bytes_) {
        memcpy(next->data(), bytes_->data(), WireBytes);
    } else {
        memcpy(next->data(), head_magic, sizeof(head_magic));
        memset(next->data() + sizeof(head_magic), 0, WireBytes - sizeof(head_magic));
    }

    const unsigned shift = 2 * (year % 4);
    auto &entry = next->data()[sizeof(head_magic) + year / 4];
    entry = (entry & ~(3u << shift)) | (slot << shift);
    bytes_ = std::move(next);
    return true;
}

bool NightCatalogHead::year_path(unsigned year, uint8_t slot, char *out, size_t size,
                                 const char *root) {
    if (!out || !year || year > 9999 || !slot || slot > 2) return false;
    const int n = snprintf(out, size, "%s/%04u/y%u.bin", root, year, slot);
    return n > 0 && size_t(n) < size;
}

bool NightCatalogHead::month_path(unsigned year, unsigned month, uint8_t slot,
                                  char *out, size_t size, const char *root) {
    if (!out || !calendar_bits(year, month) || !slot || slot > 2) return false;
    const int n = snprintf(out, size, "%s/%04u/%02u/%u.bin", root, year, month, slot);
    return n > 0 && size_t(n) < size;
}

bool NightCatalogHead::prepare_year(const NightCatalogHead &base, unsigned year,
                                    char *out, size_t size, const char *root) {
    const uint8_t next = base.slot(year) == 1 ? 2 : 1;
    return year_path(year, next, out, size, root) && select(year, next);
}

bool NightCatalogYear::decode(unsigned expected, const uint8_t *bytes,
                              size_t size, NightCatalogYear &out) {
    if (!bytes || size < 8 ||
        memcmp(bytes, year_magic, sizeof(year_magic)) ||
        LittleEndian::get_le16(bytes + 6) != expected) return false;

    const auto format = LittleEndian::get_le16(bytes + 4);
    const size_t stride = format == 2 ? 15 : format == 3 ? 23 : format == 4 ? 43 : MonthBytes;
    if (format < 2 || format > 5 || size != 8 + 12 * stride) return false;

    NightCatalogYear accepted;
    accepted.year = expected;
    for (unsigned i = 0; i < 12; ++i) {
        const uint8_t *row = bytes + 8 + stride * i;
        auto &ref = accepted.months[i];
        ref.present = LittleEndian::get_le32(row);
        ref.removed = LittleEndian::get_le32(row + 4);
        ref.visible = LittleEndian::get_le32(row + 8);
        ref.slot = row[12];
        ref.conflicts = row[13];
        ref.unresolved = row[14];
        if (format >= 3) ref.version = LittleEndian::get_le64(row + 15);
        if (format >= 4) {
            ref.input_signature = LittleEndian::get_le64(row + 23);
            ref.input_group = LittleEndian::get_le32(row + 31);
            ref.listing_witness = LittleEndian::get_le64(row + 35);
            if ((ref.input_signature && !ref.input_group) ||
                (ref.input_group && (ref.input_group < expected * 12 + i + 1 ||
                                     ref.input_group > 9999 * 12 + 12))) return false;
        }
        if (format >= 5) {
            ref.local_days = LittleEndian::get_le32(row + 43);
            ref.ready_days = LittleEndian::get_le32(row + 47);
            ref.remote_end_ms = int64_t(LittleEndian::get_le64(row + 51));
            ref.metadata_listing = LittleEndian::get_le64(row + 59);
            if ((ref.local_days | ref.ready_days) & ~ref.present) return false;
        }
        if (!valid_ref(ref, calendar_bits(expected, i + 1)) || !valid_counts(ref)) return false;
    }
    out = accepted;
    return true;
}

std::shared_ptr<const LargeByteBuffer> NightCatalogYear::encode() const {
    auto bytes = LargeByteBuffer::allocate_shared(WireBytes);
    if (!bytes) return {};
    memcpy(bytes->data(), year_magic, sizeof(year_magic));
    LittleEndian::put_le16(bytes->data() + 4, 5);
    LittleEndian::put_le16(bytes->data() + 6, year);

    for (unsigned i = 0; i < 12; ++i) {
        const auto &ref = months[i];
        if (!valid_ref(ref, calendar_bits(year, i + 1)) || !valid_counts(ref)) return {};
        uint8_t *row = bytes->data() + 8 + MonthBytes * i;
        LittleEndian::put_le32(row, ref.present);
        LittleEndian::put_le32(row + 4, ref.removed);
        LittleEndian::put_le32(row + 8, ref.visible);
        row[12] = ref.slot;
        row[13] = ref.conflicts;
        row[14] = ref.unresolved;
        LittleEndian::put_le64(row + 15, ref.version);
        LittleEndian::put_le64(row + 23, ref.input_signature);
        LittleEndian::put_le32(row + 31, ref.input_group);
        LittleEndian::put_le64(row + 35, ref.listing_witness);
        LittleEndian::put_le32(row + 43, ref.local_days);
        LittleEndian::put_le32(row + 47, ref.ready_days);
        LittleEndian::put_le64(row + 51, uint64_t(ref.remote_end_ms));
        LittleEndian::put_le64(row + 59, ref.metadata_listing);
    }
    return bytes;
}

bool NightCatalogMonth::open(unsigned year, unsigned month,
                             const NightCatalogMonthRef &ref,
                             std::shared_ptr<const NightCatalog> records) {
    const uint32_t days = calendar_bits(year, month);
    SleepDayId first;
    if (!valid_ref(ref, days) ||
        !SleepDayId::from_epoch_days(calendar_days_from_civil(year, month, 1), first)) return false;

    uint32_t present = 0;
    if ((records && !page_bits(*records, first, days, present)) ||
        present != ref.present) return false;

    first_ = first;
    valid_days_ = days;
    committed_slot_ = ref.slot;
    pin_days_ = written_days_ = 0;
    from_legacy_ = false;
    ref_ = ref;
    records_ = std::move(records);
    return true;
}

bool NightCatalogMonth::import_missing(std::shared_ptr<const NightCatalog> legacy,
                                      uint32_t legacy_visible) {
    uint32_t old_days = 0;
    if (!first_.valid() || !legacy ||
        !page_bits(*legacy, first_, valid_days_, old_days) ||
        (legacy_visible & ~old_days)) return false;

    const uint32_t added = old_days & ~(ref_.present | ref_.removed);
    if (!added) return true;

    std::shared_ptr<const NightCatalog> merged;
    if (!records_ && added == old_days) {
        merged = std::move(legacy);
    } else {
        auto base = records_ ? records_ : NightCatalogBuilder::build({});
        if (!base) return false;

        SleepDayId dates[31];
        size_t count = 0;
        for (size_t i = 0; i < legacy->size(); ++i) {
            const auto day = legacy->record(i)->sleep_day;
            if (added & (uint32_t(1) << (day.epoch_days() - first_.epoch_days()))) {
                dates[count++] = day;
            }
        }

        NightCatalogBuilder builder;
        if (!builder.begin_merge(*base, *legacy, dates, count)) return false;
        while (builder.active()) builder.poll();
        merged = builder.take_result();
        if (!merged) return false;
    }

    records_ = std::move(merged);
    ref_.present |= added;
    written_days_ |= added;
    pin_days_ |= added;
    from_legacy_ = true;
    ref_.visible |= added & legacy_visible;
    ref_.slot = committed_slot_ == 1 ? 2 : 1;
    return true;
}

bool NightCatalogMonth::recover_imported_source(const NightCatalog &row, bool visible) {
    if (!from_legacy_ || row.size() != 1) return false;
    const auto day = row.record(0)->sleep_day;
    if (!needs_pin(day)) return false;

    auto next = NightCatalogBuilder::upsert_night(*records_, row, day);
    if (!next) return false;
    records_ = std::move(next);
    return set_visible(day, visible);
}

bool NightCatalogMonth::apply_changes(const NightCatalog &rows, uint32_t upserts,
                                      uint32_t removals, uint32_t visible_upserts) {
    if (!first_.valid() || ((upserts | removals) & ~valid_days_) ||
        (upserts & removals) || (visible_upserts & ~upserts)) return false;

    removals &= ~ref_.removed;
    const uint32_t changed = upserts | removals;
    if (!changed) return true;

    SleepDayId days[31];
    size_t count = 0;
    for (uint32_t bits = changed; bits;) {
        const auto offset = 31 - __builtin_clz(bits);
        const uint32_t bit = uint32_t(1) << offset;
        bits &= ~bit;
        SleepDayId::from_epoch_days(first_.epoch_days() + offset, days[count]);
        if (bool(rows.find(days[count])) != bool(upserts & bit)) return false;
        ++count;
    }

    const auto base = records_ ? records_ : NightCatalogBuilder::build({});
    NightCatalogBuilder builder;
    if (!base || !builder.begin_changes(*base, rows, days, count)) return false;
    while (builder.active()) builder.poll();
    auto next = builder.take_result();
    if (!next) return false;

    if (!replace(std::move(next), (ref_.visible & ~changed) | visible_upserts, removals)) return false;
    written_days_ = (written_days_ | upserts) & ~removals;
    return true;
}

bool NightCatalogMonth::apply_pinned(const NightCatalog &row, bool visible) {
    const auto &next = *row.record(0);
    const auto offset = next.sleep_day.epoch_days() - first_.epoch_days();
    if (offset < 0 || offset >= 31) return false;

    const auto *old = records_ ? records_->find(next.sleep_day) : nullptr;
    if (old && old->revision_sources && old->source_revision == next.source_revision &&
        old->source_flags == next.source_flags) {
        return set_visible(next.sleep_day, visible);
    }

    const auto bit = uint32_t(1) << offset;
    if (!apply_changes(row, bit, 0, visible ? bit : 0)) return false;
    pin_days_ &= ~bit;
    return true;
}

bool NightCatalogMonth::replace(std::shared_ptr<const NightCatalog> records,
                                uint32_t visible, uint32_t confirmed_removals) {
    uint32_t present = 0;
    if (!first_.valid() || (confirmed_removals & ~valid_days_) ||
        (records && !page_bits(*records, first_, valid_days_, present)) ||
        (ref_.present & ~present & ~confirmed_removals) ||
        (present & confirmed_removals) || (visible & ~present)) return false;

    for (size_t i = 0; records && i < records->size(); ++i) {
        const auto *r = records->record(i);
        const auto *old = records_ ? records_->find(r->sleep_day) : nullptr;
        if (!old || old->source_revision != r->source_revision || old->source_flags != r->source_flags) {
            pin_days_ |= uint32_t(1) << (r->sleep_day.epoch_days() - first_.epoch_days());
        }
    }
    pin_days_ &= present;
    from_legacy_ = false;
    ref_.present = present;
    ref_.visible = visible;
    ref_.removed = (ref_.removed | confirmed_removals) & ~present;
    ref_.slot = present ? (committed_slot_ == 1 ? 2 : 1) : 0;
    records_ = std::move(records);
    return true;
}

bool NightCatalogMonth::set_visible(SleepDayId day, bool visible) {
    if (!day.valid() || !first_.valid()) return false;
    const int offset = day.epoch_days() - first_.epoch_days();
    if (offset < 0 || offset >= 31) return false;

    const uint32_t bit = uint32_t(1) << offset;
    if (!(ref_.present & bit)) return false;
    if (visible) ref_.visible |= bit;
    else ref_.visible &= ~bit;
    return true;
}

bool NightCatalogMonth::needs_pin(SleepDayId day) const {
    if (!day.valid() || !first_.valid()) return false;
    const int offset = day.epoch_days() - first_.epoch_days();
    return offset >= 0 && offset < 31 && (pin_days_ & (uint32_t(1) << offset));
}

bool NightCatalogMonth::removed(SleepDayId day) const {
    if (!day.valid() || !first_.valid()) return false;
    const int offset = day.epoch_days() - first_.epoch_days();
    return offset >= 0 && offset < 31 && (ref_.removed & (uint32_t(1) << offset));
}

}  // namespace aircannect
