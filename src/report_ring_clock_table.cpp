#include "report_ring_clock_table.h"

#include <algorithm>
#include <charconv>
#include <cstring>

#include "large_json_allocator.h"
#include "little_endian.h"
#include "oximetry_device_identity.h"
#include "report_oximetry.h"

namespace aircannect {
namespace {

uint64_t recording_number(std::string_view name) {
    uint64_t number = 0;
    if (name.size() != 14) return 0;
    const auto end = name.data() + name.size();
    const auto parsed = std::from_chars(name.data(), end, number);
    return parsed.ec == std::errc{} && parsed.ptr == end ? number : 0;
}

}  // namespace

ReportRingClockTable::ReportRingClockTable(std::string_view source) {
    source.copy(source_, sizeof(source_) - 1);
}

void ReportRingClockTable::insert_file(int64_t utc, int64_t delta, std::string_view file,
                                      const char *address) {
    const auto name = std::find(names_.begin(), names_.end(), file);
    const auto key = uint32_t(name - names_.begin());
    const auto range = by_time_.equal_range(utc);
    for (auto it = range.first; it != range.second; ++it)
        if (it->second.name == key) return;

    if (name == names_.end()) names_.emplace_back(file);
    uint32_t peer_key = UINT32_MAX;
    if (address) {
        const auto peer = std::find_if(peers_.begin(), peers_.end(),
            [&](const Peer &known) { return !strcmp(known.address, address); });
        peer_key = uint32_t(peer - peers_.begin());
        if (peer == peers_.end()) peers_.reserve(peers_.size() + 1);
    }

    by_time_.emplace_hint(range.second, utc, File{delta, key, peer_key});
    if (peer_key == peers_.size()) {
        Peer added{};
        strcpy(added.address, address);
        peers_.push_back(added);
    }
    if (address) ++peers_[peer_key].files;
}

void ReportRingClockTable::read(std::string_view file, const uint8_t *bytes, size_t length) {
    LargeJsonAllocator allocator;
    JsonDocument doc(&allocator);
    const auto err = deserializeJson(doc, bytes, length);
    if (err == DeserializationError::NoMemory) throw std::bad_alloc();
    const JsonString names = doc["FileList"].as<JsonString>();
    const int64_t utc = doc["utc_ms"], delta = doc["ring_minus_utc_s"];
    if (err || names.isNull() || !doc["utc_ms"].is<int64_t>() || !doc["ring_minus_utc_s"].is<int64_t>() ||
        utc < 1704067200000LL || utc > 4102444800000LL || delta < -3155760000LL || delta > 3155760000LL) {
        return;
    }

    // The usual stem is already the UTC key. Retain the directory (also
    // distinguishes flat legacy files) without allocating another path.
    const auto stem = file.find_last_of('/') + 1;
    char timestamp[20];
    const auto digits = std::to_chars(timestamp, timestamp + sizeof(timestamp), utc).ptr - timestamp;
    if (file.size() - stem == size_t(digits) + 5 && file.substr(stem, digits) == std::string_view(timestamp, digits)
        && file.substr(stem + digits) == ".json") file = file.substr(0, stem);
    const char *address = doc["ble"] | "";
    char ble[17], normalized[18]{};
    if (oximetry_ble_source(address, ble)) {
        for (size_t i = 0; i < 17; ++i) normalized[i] = std::tolower(static_cast<unsigned char>(address[i]));
    }
    insert_file(utc, delta, file, *normalized ? normalized : nullptr);
    serial_known_ |= source() == (doc["serial"] | "");

    std::string_view list(names.c_str(), names.size());
    while (!list.empty()) {
        const auto comma = list.find(',');
        if (const auto id = recording_number(list.substr(0, comma))) {
            auto [it, inserted] = first_listing_.emplace(id, Observation{utc, delta});
            if (!inserted && utc < it->second.utc) it->second = {utc, delta};
        }
        if (comma == list.npos) break;
        list.remove_prefix(comma + 1);
    }
}

static void add_listed_day(ReportCalendarDays &days, uint64_t id) {
    char date[9]{};
    const auto written = std::to_chars(date, date + 8, id / 1000000);
    SleepDayId day;
    if (written.ec == std::errc{} && written.ptr == date + 8 &&
        SleepDayId::from_yyyymmdd(date, day)) days.set(day, true);
}

void ReportRingClockTable::listed_days(ReportCalendarDays &days) const {
    for (const auto &[id, observation] : first_listing_) add_listed_day(days, id);
}

int64_t ReportRingClockTable::changed_projection(const ReportRingClockTable &old,
                                                 ReportCalendarDays &listed) const {
    auto a = first_listing_.begin(), b = old.first_listing_.begin();
    while (a != first_listing_.end() || b != old.first_listing_.end()) {
        if (b == old.first_listing_.end() || (a != first_listing_.end() && a->first < b->first))
            add_listed_day(listed, (a++)->first);
        else if (a == first_listing_.end() || b->first < a->first)
            add_listed_day(listed, (b++)->first);
        else {
            if (a->second.utc != b->second.utc || a->second.delta != b->second.delta)
                add_listed_day(listed, a->first);
            ++a;
            ++b;
        }
    }

    // Unlisted BINs use the first matching (UTC, delta) in time order.
    // A winner before the first difference cannot be displaced.
    auto current = by_time_.begin(), previous = old.by_time_.begin();
    while (current != by_time_.end() && previous != old.by_time_.end() &&
           current->first == previous->first && current->second.delta == previous->second.delta) {
        ++current;
        ++previous;
    }
    return std::min(current == by_time_.end() ? INT64_MAX : current->first,
                    previous == old.by_time_.end() ? INT64_MAX : previous->first);
}

void ReportRingClockTable::append(ReportRingClockTable &addition) {
    // A retry can deliver the same append again. A foreign file may also
    // have the same timestamp but a different offset; retain both in order.
    for (const auto &[utc, file] : addition.by_time_) {
        insert_file(utc, file.delta, addition.names_[file.name],
                    file.peer == UINT32_MAX ? nullptr : addition.peers_[file.peer].address);
    }
    first_listing_.merge(addition.first_listing_);
    for (const auto &[id, observation] : addition.first_listing_) {
        auto &old = first_listing_.find(id)->second;
        if (observation.utc < old.utc) old = observation;
    }
    serial_known_ |= addition.serial_known_;
}

const char *ReportRingClockTable::serial(const char *name, bool confirmed) {
    const std::string_view source(name);
    const bool ambiguous = source.size() == 12 && source.find_first_not_of("0123456789abcdefABCDEF") == source.npos;
    return !ambiguous || confirmed ? name : "";
}

void ReportRingClockTable::contribute_identity(OximetryDeviceIdentity &identity) const {
    identity.forget(source_, OximetryDeviceIdentity::Input::Clock);
    for (const auto &peer : peers_) {
        char ble[17];
        if (peer.files && oximetry_ble_source(peer.address, ble))
            identity.observe(source_, serial(source_, serial_known_), ble, peer.files);
    }
}

void ReportRingClockTable::resolve(const ReportRingClockTable *table, ReportOximetryRecording &r) {
    strcpy(r.serial, serial(r.source, table && table->serial_known_));
    strcpy(r.peer, table && table->peers_.size() == 1 ? table->peers_.front().address : "");
    r.start_ms = r.local_start_s * 1000;
    r.observation_ms = 0;
    r.listed = false;
    if (!table) return;

    const auto listed = table->first_listing_.find(recording_number(r.id));
    if (listed != table->first_listing_.end()) {
        r.listed = true;
        r.observation_ms = listed->second.utc;
        r.start_ms = (r.wall_s - listed->second.delta) * 1000;
        return;
    }

    const auto first = table->by_time_.lower_bound((r.local_start_s + 1) * 1000);
    for (auto it = first; it != table->by_time_.end(); ++it) {
        if (r.wall_s - it->second.delta >= it->first / 1000) continue;
        r.observation_ms = it->first;
        r.start_ms = (r.wall_s - it->second.delta) * 1000;
        break;
    }
}

void ReportRingClockTable::Bounds::include(const Bounds &other) {
    first_id = std::min(first_id, other.first_id);
    last_id = std::max(last_id, other.last_id);
    latest = std::max(latest, other.latest);
    latest_wall = std::max(latest_wall, other.latest_wall);
}

bool ReportRingClockTable::Bounds::might_resolve(const ReportOximetryRecording &r) const {
    const auto id = recording_number(r.id);
    return !r.csv_bytes && ((id >= first_id && id <= last_id) ||
        (!r.listed && latest >= (r.local_start_s + 1) * 1000 && latest_wall > r.wall_s));
}

ReportRingClockTable::Bounds ReportRingClockTable::bounds() const {
    Bounds b;
    if (!first_listing_.empty()) {
        b.first_id = first_listing_.begin()->first;
        b.last_id = first_listing_.rbegin()->first;
    }
    for (const auto &[utc, file] : by_time_) {
        b.latest = utc;
        b.latest_wall = std::max(b.latest_wall, utc/1000 + file.delta);
    }
    return b;
}

void ReportRingClockTable::add_identity(const ReportRingClockTable &part) {
    serial_known_ |= part.serial_known_;
    for (const auto &other : part.peers_) {
        const auto it = std::find_if(peers_.begin(), peers_.end(), [&](const Peer &known) {
            return !strcmp(known.address, other.address);
        });
        if (it == peers_.end()) peers_.push_back(other);
        else it->files += other.files;
    }
}

bool ReportRingClockTable::subtract_identity(const ReportRingClockTable &part) {
    for (const auto &old : part.peers_) {
        const auto it = std::find_if(peers_.begin(), peers_.end(), [&](const Peer &known) {
            return !strcmp(known.address, old.address);
        });
        if (it == peers_.end() || it->files < old.files) return false;
        if (!(it->files -= old.files)) peers_.erase(it);
    }
    return true;
}

void ReportRingClockTable::identify(ReportOximetryRecording &r) const {
    strcpy(r.serial, serial(r.source, serial_known_));
    strcpy(r.peer, peers_.size() == 1 ? peers_.front().address : "");
}

bool ReportRingClockTable::consider(ReportOximetryRecording &r, bool wins_equal_time) const {
    auto candidate = r;
    resolve(this, candidate);
    if (!candidate.observation_ms || (!candidate.listed && r.listed) ||
        (candidate.listed == r.listed && r.observation_ms &&
         (r.observation_ms < candidate.observation_ms ||
          (r.observation_ms == candidate.observation_ms && !wins_equal_time)))) return false;
    r.observation_ms = candidate.observation_ms;
    r.start_ms = candidate.start_ms;
    r.listed = candidate.listed;
    return true;
}

std::shared_ptr<const LargeByteBuffer> ReportRingClockTable::encode(uint64_t witness, uint32_t files) const {
    using namespace LittleEndian;
    size_t size = 32 + 22 * peers_.size() + 24 * (by_time_.size() + first_listing_.size());
    for (const auto &name : names_) size += 2 + name.size();
    auto bytes = LargeByteBuffer::allocate_shared(size);
    if (!bytes) return {};
    auto *p = bytes->data();
    memcpy(p, "ACCL\1", 5);
    p[5] = serial_known_;
    put_le16(p+6, peers_.size());
    put_le64(p+8, witness);
    put_le32(p+16, files);
    put_le32(p+20, names_.size());
    put_le32(p+24, by_time_.size());
    put_le32(p+28, first_listing_.size());
    p += 32;
    for (const auto &peer : peers_) {
        memcpy(p, peer.address, 18);
        put_le32(p+18, peer.files);
        p += 22;
    }
    for (const auto &name : names_) {
        put_le16(p, name.size());
        memcpy(p+2, name.data(), name.size());
        p += 2 + name.size();
    }
    for (const auto &[utc, file] : by_time_) {
        put_le64(p, utc);
        put_le64(p+8, file.delta);
        put_le32(p+16, file.name);
        put_le32(p+20, file.peer);
        p += 24;
    }
    for (const auto &[id, observation] : first_listing_) {
        put_le64(p, id);
        put_le64(p+8, observation.utc);
        put_le64(p+16, observation.delta);
        p += 24;
    }
    return bytes;
}

bool ReportRingClockTable::open(const LargeByteBuffer &bytes, uint64_t &witness, uint32_t &files) {
    using namespace LittleEndian;
    const auto *p = bytes.data(), *end = p + bytes.size();
    if (bytes.size() < 32 || memcmp(p, "ACCL\1", 5) || p[5] > 1) return false;
    ReportRingClockTable part{source()};
    part.serial_known_ = p[5];
    const auto peers = get_le16(p+6);
    witness = get_le64(p+8);
    files = get_le32(p+16);
    const auto names = get_le32(p+20), times = get_le32(p+24), listed = get_le32(p+28);
    p += 32;
    if (times > files || names > times || peers > times || 22ULL * peers > size_t(end-p)) return false;
    for (unsigned i = 0; i < peers; ++i, p += 22) {
        Peer peer{};
        memcpy(peer.address, p, 17);
        peer.files = get_le32(p+18);
        char address[17];
        if (!peer.files || !oximetry_ble_source(peer.address, address)) return false;
        part.peers_.push_back(peer);
    }
    for (size_t i = 0; i < names; ++i) {
        if (end-p < 2) return false;
        const auto size = get_le16(p);
        p += 2;
        if (end-p < size) return false;
        part.names_.emplace_back(reinterpret_cast<const char *>(p), size);
        p += size;
    }
    if (24ULL * times + 24ULL * listed != size_t(end-p)) return false;
    const auto valid = [](int64_t utc, int64_t delta) {
        return utc >= 1704067200000LL && utc <= 4102444800000LL &&
            delta >= -3155760000LL && delta <= 3155760000LL;
    };
    for (size_t i = 0; i < times; ++i, p += 24) {
        const auto utc = int64_t(get_le64(p));
        File f{int64_t(get_le64(p+8)), get_le32(p+16), get_le32(p+20)};
        if (!valid(utc, f.delta) || f.name >= names || (f.peer != UINT32_MAX && f.peer >= peers)) return false;
        part.by_time_.emplace_hint(part.by_time_.end(), utc, f);
    }
    for (size_t i = 0; i < listed; ++i, p += 24) {
        const auto id = get_le64(p);
        const Observation o{int64_t(get_le64(p+8)), int64_t(get_le64(p+16))};
        if (!id || !valid(o.utc, o.delta)) return false;
        part.first_listing_.emplace_hint(part.first_listing_.end(), id, o);
    }
    *this = std::move(part);
    return true;
}

bool ReportRingClockTable::open_identity(const uint8_t *p, size_t length) {
    using namespace LittleEndian;
    if (length < 32 || memcmp(p, "ACCL\1", 5) || p[5] > 1 || get_le32(p+20) ||
        get_le32(p+24) || get_le32(p+28) || length != 32u + 22u * get_le16(p+6)) return false;
    serial_known_ = p[5];
    peers_.clear();
    for (size_t i = 32; i < length; i += 22) {
        Peer peer{};
        memcpy(peer.address, p+i, 17);
        peer.files = get_le32(p+i+18);
        char address[17];
        if (!peer.files || !oximetry_ble_source(peer.address, address)) return false;
        peers_.push_back(peer);
    }
    return true;
}

}  // namespace aircannect
