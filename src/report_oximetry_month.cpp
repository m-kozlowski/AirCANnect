#include "report_oximetry_month.h"

#include "calendar_utils.h"
#include "little_endian.h"

namespace aircannect {
namespace {

using namespace LittleEndian;

unsigned day_in_month(std::string_view date, unsigned year, unsigned month) {
    if (date.size() != 8) return 0;
    unsigned value = 0;
    for (const char c : date) {
        if (c < '0' || c > '9') return 0;
        value = value * 10 + unsigned(c - '0');
    }
    return value / 100 == year * 100 + month ? value % 100 : 0;
}

bool valid_id(std::string_view source, std::string_view id, bool live) {
    if (id.size() != (live ? 36 : 14)) return false;
    char path[50];
    memcpy(path, id.data() + (live ? 5 : 0), 8);
    path[8] = '/';
    memcpy(path + 9, id.data(), id.size());
    memcpy(path + 9 + id.size(), live ? ".csv" : ".bin", 4);

    std::string_view parsed;
    return oximetry_recording_file(source, {path, 13 + id.size()}, parsed) ==
        (live ? OximetryArchiveFile::LiveCsv : OximetryArchiveFile::RingBin);
}

void encode_row(uint8_t *p, const ReportOximetryRecording &r) {
    memcpy(p, r.id, 36);
    memcpy(p + 36, r.device, 32);
    memcpy(p + 68, r.serial, 32);
    memcpy(p + 100, r.peer, 17);
    memcpy(p + 117, r.short_serial, 4);
    memcpy(p + 121, r.day, 8);
    p[129] = (r.listed ? 1 : 0) | (r.export_clock_known ? 2 : 0) |
        (r.bin.format == RingBinLayout::O2RingS ? 4 : 0) | (r.identity_conflict ? 8 : 0);

    put_le32(p + 130, r.offset_minutes);
    put_le64(p + 134, r.start_ms);
    put_le64(p + 142, r.wall_s);
    put_le64(p + 150, r.local_start_s);
    put_le64(p + 158, r.observation_ms);
    put_le32(p + 166, r.samples);
    put_le32(p + 170, r.interval_s);
    put_le64(p + 174, r.csv_bytes);
    put_le64(p + 182, r.csv_end_ms);
    put_le64(p + 190, r.modified);
    put_le64(p + 198, r.noon_s);
    put_le64(p + 206, r.next_noon_s);
    put_le32(p + 214, r.missing_csv_scan);
}

}  // namespace

bool ReportOximetryMonth::same_row(const ReportOximetryRecording &left, const ReportOximetryRecording &right) {
    uint8_t a[RowBytes], b[RowBytes];
    encode_row(a, left);
    encode_row(b, right);
    return !memcmp(a, b, sizeof(a));
}

bool ReportOximetryMonth::start(unsigned year, unsigned month) {
    if (!year || year > 9999 || !month || month > 12) return false;
    year_ = year;
    month_ = month;
    last_ = present_ = visible_ = 0;
    previous_day_ = false;
    directories_ = ring_days_ = unlisted_days_ = 0;
    latest_unlisted_ = 0;
    live_serials_.clear();
    ranges_.fill({HeaderBytes, HeaderBytes, HeaderBytes});
    return true;
}

bool ReportOximetryMonth::extend(unsigned day, size_t size, bool reference) {
    if (!month_ || !day || day < last_ || day > calendar_days_in_month(year_, month_))
        return false;
    auto &range = ranges_[day - 1];
    if ((!reference && range.past_rows != range.past) || size > UINT32_MAX - range.past)
        return false;

    last_ = day;
    present_ |= uint32_t(1) << (day - 1);
    range.past += size;
    if (!reference) range.past_rows = range.past;
    std::fill(ranges_.begin() + day, ranges_.end(), Range{range.past, range.past, range.past});
    return true;
}

bool ReportOximetryMonth::append(const ReportOximetryRecording &row, uint8_t (&bytes)[RowBytes]) {
    const auto day = day_in_month(row.directory_day(), year_, month_);
    SleepDayId date;
    if (!SleepDayId::from_yyyymmdd(row.day, date)) return false;
    if (!extend(day, RowBytes, false)) return false;
    directories_ |= uint32_t(1) << (day - 1);
    if (!row.csv_bytes && row.start_ms >= row.noon_s * 1000) {
        ring_days_ |= uint32_t(1) << (day - 1);
        if (!row.listed) {
            unlisted_days_ |= uint32_t(1) << (day - 1);
            latest_unlisted_ = std::max(latest_unlisted_, row.observation_ms ? row.observation_ms : INT64_MAX);
        }
    }
    if (row.csv_bytes && row.start_ms >= row.noon_s * 1000) {
        const auto it = std::find_if(live_serials_.begin(), live_serials_.end(),
            [&](const auto &s) { return !strcmp(s.serial, row.serial); });
        if (it != live_serials_.end()) ++it->files;
        else {
            auto &s = live_serials_.emplace_back();
            strcpy(s.serial, row.serial);
            s.files = 1;
        }
    }
    if (!row.exceptional_slice(date)) {
        const auto target = day_in_month(row.day, year_, month_);
        if (target) visible_ |= uint32_t(1) << (target - 1);
        else previous_day_ = true;
    }
    encode_row(bytes, row);
    return true;
}

size_t ReportOximetryMonth::append_reference(unsigned day, std::string_view id, uint8_t (&bytes)[37]) {
    if ((id.size() != 14 && id.size() != 36) || !extend(day, 1 + id.size(), true)) return 0;
    visible_ |= uint32_t(1) << (day - 1);
    bytes[0] = day | (id.size() == 36 ? 32 : 0);
    memcpy(bytes + 1, id.data(), id.size());
    return id.size() + 1;
}

std::shared_ptr<const LargeByteBuffer> ReportOximetryMonth::header() const {
    if (!present_) return {};
    auto bytes = LargeByteBuffer::allocate_shared(HeaderBytes);
    if (!bytes) return {};

    auto *p = bytes->data();
    memcpy(p, "ACOX", 4);
    p[4] = 1;
    p[5] = month_;
    put_le16(p + 6, year_);
    for (const auto &range : ranges_) {
        auto *wire = p + 8 + (&range - ranges_.data()) * 12;
        put_le32(wire, range.first);
        put_le32(wire + 4, range.past_rows);
        put_le32(wire + 8, range.past);
    }
    return bytes;
}

bool ReportOximetryMonth::open(unsigned year, unsigned month, const uint8_t *p, size_t length,
                               uint64_t file_size) {
    if (!p || length != HeaderBytes || memcmp(p, "ACOX", 4) || p[4] != 1 || !year ||
        month < 1 || month > 12 || p[5] != month || get_le16(p + 6) != year) return false;

    uint32_t next = HeaderBytes, mask = 0;
    std::array<Range, 31> ranges;
    for (auto &r : ranges) {
        const auto *wire = p + 8 + (&r - ranges.data()) * 12;
        r = {get_le32(wire), get_le32(wire + 4), get_le32(wire + 8)};
        if (r.first != next || r.first > r.past_rows || r.past_rows > r.past ||
            (r.past_rows - r.first) % RowBytes) return false;
        if (next != r.past) mask |= uint32_t(1) << (&r - ranges.data());
        next = r.past;
    }
    if (next != file_size || ranges[calendar_days_in_month(year, month) - 1].past != next) return false;
    ranges_ = ranges;
    year_ = year;
    month_ = month;
    present_ = mask;
    last_ = mask ? 32 - __builtin_clz(mask) : 0;
    return true;
}

bool ReportOximetryMonth::decode_row(std::string_view source, const uint8_t *p, size_t length,
                                     ReportOximetryRecording &out) {
    if (!p || length != RowBytes || p[129] > 15 || !oximetry_source_valid(source)) return false;
    ReportOximetryRecording r;
    memcpy(r.source, source.data(), source.size());
    memcpy(r.id, p, 36);
    memcpy(r.device, p + 36, 32);
    memcpy(r.serial, p + 68, 32);
    memcpy(r.peer, p + 100, 17);
    memcpy(r.short_serial, p + 117, 4);
    memcpy(r.day, p + 121, 8);
    r.listed = p[129] & 1;
    r.export_clock_known = p[129] & 2;
    r.identity_conflict = p[129] & 8;
    if (p[129] & 4) r.bin.format = RingBinLayout::O2RingS;
    r.missing_csv_scan = get_le32(p + 214);

    r.offset_minutes = int32_t(get_le32(p + 130));
    r.start_ms = int64_t(get_le64(p + 134));
    r.wall_s = int64_t(get_le64(p + 142));
    r.local_start_s = int64_t(get_le64(p + 150));
    r.observation_ms = int64_t(get_le64(p + 158));
    r.samples = get_le32(p + 166);
    r.interval_s = get_le32(p + 170);
    r.csv_bytes = get_le64(p + 174);
    r.csv_end_ms = int64_t(get_le64(p + 182));
    r.modified = get_le64(p + 190);
    r.noon_s = int64_t(get_le64(p + 198));
    r.next_noon_s = int64_t(get_le64(p + 206));

    SleepDayId day;
    if (!valid_id(source, r.id, r.csv_bytes != 0) || !SleepDayId::from_yyyymmdd(r.day, day) ||
        r.next_noon_s <= r.noon_s || r.noon_s < INT64_MIN / 1000 ||
        r.next_noon_s > INT64_MAX / 1000) return false;

    if (r.csv_bytes) {
        if (r.start_ms >= r.csv_end_ms ||
            r.csv_end_ms > INT64_MAX - AC_OXIMETRY_SAMPLE_STALE_MS) return false;
    } else {
        if (!r.samples || (r.interval_s != 1 && r.interval_s != 2 && r.interval_s != 4) ||
            r.start_ms > INT64_MAX - int64_t(r.samples) * r.interval_s * 1000) return false;
    }
    out = std::move(r);
    return true;
}

size_t ReportOximetryMonth::read_reference(std::string_view source, unsigned day, const uint8_t *p,
                                           size_t length, std::string_view &id) {
    if (!p || !length || !day || day > 31 || (p[0] & ~32u) != day) return 0;
    const bool live = p[0] & 32;
    const size_t size = live ? 36 : 14;
    if (length <= size) return 0;
    std::string_view parsed(reinterpret_cast<const char *>(p + 1), size);
    if (!valid_id(source, parsed, live)) return 0;
    id = parsed;
    return size + 1;
}

bool ReportOximetryYear::open(unsigned expected, const LargeByteBuffer &bytes) {
    const auto *p = bytes.data();
    if (!expected || expected > 9999 || bytes.size() < WireBytes || memcmp(p, "ACOY\3\0", 6) ||
        get_le16(p + 6) != expected) return false;

    ReportOximetryYear next;
    next.year = expected;
    size_t cursor = WireBytes;
    for (unsigned i = 0; i < 12; ++i) {
        const uint8_t *row = p + 8 + MonthBytes * i;
        auto &ref = next.months[i];
        ref.present = get_le32(row);
        ref.visible = get_le32(row + 4);
        ref.previous_day = row[8] != 0;
        ref.slot = row[9];
        ref.version = get_le64(row + 10);
        ref.listing_witness = get_le64(row + 18);
        ref.directories = get_le32(row + 26);
        ref.shallow = get_le64(row + 32);
        ref.conversion_due = get_le32(row + 40);
        ref.ring_days = get_le32(row + 44);
        ref.unlisted_days = get_le32(row + 48);
        ref.latest_unlisted = get_le64(row + 52);
        const size_t count = get_le16(row + 30);
        if ((ref.directories & ~ref.present) || (ref.conversion_due & ~ref.directories) ||
            count > (bytes.size() - cursor) / SerialBytes)
            return false;
        for (size_t j = 0; j < count; ++j, cursor += SerialBytes) {
            auto &s = ref.live_serials.emplace_back();
            memcpy(s.serial, p + cursor, 32);
            s.files = get_le32(p + cursor + 32);
            if (!s.files) return false;
        }

        const uint32_t days = (uint32_t(1) << calendar_days_in_month(expected, i + 1)) - 1;
        if (((ref.present | ref.visible) & ~days) || row[8] > 1 || ref.slot > 2 ||
            bool(ref.slot) != bool(ref.present) || (ref.previous_day && !(ref.present & 1)) ||
            (ref.visible & ~(ref.present | (ref.present >> 1)))) return false;
    }
    if (cursor != bytes.size()) return false;
    *this = std::move(next);
    return true;
}

std::shared_ptr<const LargeByteBuffer> ReportOximetryYear::encode() const {
    size_t size = WireBytes;
    for (const auto &m : months) {
        if (m.live_serials.size() > UINT16_MAX) return {};
        size += m.live_serials.size() * SerialBytes;
    }
    auto bytes = LargeByteBuffer::allocate_shared(size);
    if (!bytes) return {};
    auto *p = bytes->data();
    memcpy(p, "ACOY\3\0", 6);
    put_le16(p + 6, year);
    size_t cursor = WireBytes;
    for (unsigned i = 0; i < 12; ++i) {
        auto *row = p + 8 + MonthBytes * i;
        const auto &ref = months[i];
        put_le32(row, ref.present);
        put_le32(row + 4, ref.visible);
        row[8] = ref.previous_day;
        row[9] = ref.slot;
        put_le64(row + 10, ref.version);
        put_le64(row + 18, ref.listing_witness);
        put_le32(row + 26, ref.directories);
        put_le16(row + 30, ref.live_serials.size());
        put_le64(row + 32, ref.shallow);
        put_le32(row + 40, ref.conversion_due);
        put_le32(row + 44, ref.ring_days);
        put_le32(row + 48, ref.unlisted_days);
        put_le64(row + 52, ref.latest_unlisted);
        for (const auto &s : ref.live_serials) {
            memcpy(p + cursor, s.serial, 32);
            put_le32(p + cursor + 32, s.files);
            cursor += SerialBytes;
        }
    }
    return bytes;
}

void ReportOximetryYear::add_visible_days(ReportCalendarDays &calendar) const {
    for (unsigned i = 0; i < 12; ++i) {
        const auto &ref = months[i];
        calendar.set_month_days(year, i + 1, ref.visible, ref.visible);
        SleepDayId previous;
        if (ref.previous_day && SleepDayId::from_epoch_days(
                calendar_days_from_civil(year, i + 1, 1) - 1, previous)) calendar.set(previous, true);
    }
}

}  // namespace aircannect
