#include "report_oximetry.h"
#include "report_oximetry_signals.h"
#include "report_ring_clock_table.h"
#include "report_input_signature.h"

#include <algorithm>
#include <charconv>
#include <cstring>
#include <ctime>
#include "calendar_utils.h"
#include "little_endian.h"
#include "edf_time.h"
#include "night_catalog.h"
#include "oximetry_archive.h"
#include "oximetry_device_identity.h"
#include "utc_time.h"

namespace aircannect {
namespace {

// All paths in a snapshot come from the storage owner. Only accept the
// importer's final layout: temporary files and unrelated USB files are not inputs.
bool archive_name(const char *path, bool clock, std::string_view &source, std::string_view &id) {
    std::string_view suffix;
    if (!oximetry_archive_path(path, source, suffix)) return false;
    if (clock) {
        if (suffix.size() <= 16 || suffix.substr(0, 6) != "clock/" ||
            suffix.substr(suffix.size() - 5) != ".json") return false;
        id = suffix.substr(6);
        return true;
    }
    const auto kind = oximetry_recording_file(source, suffix, id);
    return kind == OximetryArchiveFile::LiveCsv || kind == OximetryArchiveFile::RingBin;
}

using LittleEndian::get_le32;
constexpr uint8_t SHeader[] = {1, 3, 0, 0, 0, 0, 0, 0, 4, 0};
static_assert(sizeof(SHeader) == RingBinLayout::SHeader);

bool ring_start(time_t wall, std::string_view id, ReportOximetryRecording &out) {
    struct tm local{};
    char stamp[16];
    if (!gmtime_r(&wall, &local) || local.tm_year < 100 || local.tm_year > 199 ||
        strftime(stamp, sizeof(stamp), "%Y%m%d%H%M%S", &local) != 14 || id != stamp)
        return false;

    local.tm_isdst = -1;
    out.wall_s = wall;
    out.local_start_s = mktime(&local);
    out.start_ms = out.local_start_s * 1000;
    return out.local_start_s >= 0;
}

bool decode_original_header(const uint8_t *p, size_t length, uint64_t size, std::string_view id,
                            ReportOximetryRecording &out) {
    const auto header = out.bin.offset(0);
    if (length != header || (p[0] != 3 && p[0] != 5) || p[1] != 0 || size <= header ||
        size != get_le32(p + 9) || (size - header) % out.bin.stride()) return false;

    const uint32_t samples = (size - header) / out.bin.stride();
    const auto duration = get_le32(p + 13);
    if (duration != samples * 2ULL && duration != samples * 4ULL) return false;

    const int year = p[2] + 256 * p[3];
    if (year < 2000 || year > 2099 || p[4] < 1 || p[4] > 12 || p[5] < 1 ||
        p[5] > calendar_days_in_month(year, p[4]) || p[6] > 23 || p[7] > 59 || p[8] > 59)
        return false;

    out.samples = samples;
    out.interval_s = duration / samples;
    const auto wall = calendar_days_from_civil(year, p[4], p[5]) * 86400 +
                      p[6] * 3600 + p[7] * 60 + p[8];
    return ring_start(wall, id, out);
}

// The writer puts the first UTC millisecond in the name. Only the last
// complete row is needed to locate the other end, even for a full night.
bool live_bounds(std::string_view id, const uint8_t *tail, size_t length,
                 ReportOximetryRecording &out) {
    std::string_view row(reinterpret_cast<const char *>(tail), length);
    if (length < 2 || row.substr(length - 2) != "\r\n") return false;
    row.remove_suffix(2);
    const auto newline = row.rfind('\n');
    if (newline != row.npos) row.remove_prefix(newline + 1);
    const auto pi = row.rfind(',');
    if (pi == row.npos) return false;
    row = row.substr(0, pi);
    const auto utc = row.rfind(',');
    if (utc == row.npos || row.size() - utc - 1 != 24) return false;

    char timestamp[25]{};
    memcpy(timestamp, row.data() + utc + 1, 24);
    int64_t last;
    if (!parse_utc_iso8601_ms(timestamp, last) ||
        std::from_chars(id.data() + 14, id.data() + 27, out.start_ms).ec != std::errc{} ||
        last < out.start_ms || last - out.start_ms > 26LL * 3600000) return false;
    out.csv_end_ms = last + 1; // Exclusive bound, not a fabricated sample duration.
    return true;
}

void local_noons(tm &local, int64_t &start, int64_t &end) {
    local.tm_hour = 12;
    local.tm_min = local.tm_sec = 0;
    local.tm_isdst = -1;
    start = mktime(&local);
    ++local.tm_mday;
    local.tm_isdst = -1;
    end = mktime(&local);
}

bool night_window(time_t sample, ReportOximetryRecording &out) {
    tm local{};
    if (!localtime_r(&sample, &local)) return false;
    if (local.tm_hour < 12) --local.tm_mday;
    local_noons(local, out.noon_s, out.next_noon_s);
    const time_t noon = out.noon_s;
    if (!localtime_r(&noon, &local) || !strftime(out.day, sizeof(out.day), "%Y%m%d", &local)) return false;
    return out.noon_s <= sample && sample < out.next_noon_s;
}

}  // namespace

bool ReportOximetryArchive::ring_offset(int64_t start_ms, const NightLookup &nights, int32_t &offset) {
    if (nights.month && !nights.indexed) return false;

    const int64_t utc_day = start_ms / 86400000;
    for (int delta = -2; delta <= 1; ++delta) {
        SleepDayId day;
        if (!SleepDayId::from_epoch_days(utc_day + delta, day)) continue;

        const auto *record = nights.full ? nights.full->find(day) : nullptr;
        if (nights.month) {
            if (!nights.indexed->contains(day)) continue;

            for (const auto &lease : offset_months_) {
                if (lease && (record = lease->find(day))) break;
            }

            if (!record) {
                bool pending;
                auto lease = nights.month(day, pending);
                if (pending) return false;
                if (!lease) continue;

                offset_months_[1] = std::move(offset_months_[0]);
                offset_months_[0] = std::move(lease);
                record = offset_months_[0]->find(day);
            }
        }

        if (record && record->timezone_offset_valid && record->day_start_ms <= start_ms &&
            start_ms < record->day_end_ms) {
            offset = record->timezone_offset_minutes;
            return true;
        }
    }

    offset = 0;
    edf_configured_timezone_offset_minutes(start_ms, offset);
    return true;
}

std::string ReportOximetryRecording::path() const {
    return std::string(OximetryArchiveRoot) + "/" + source + "/" +
           std::string(directory_day()) + "/" + id + (csv_bytes ? ".csv" : ".bin");
}

ReportOximetryCatalog::ReadDays ReportOximetryCatalog::read_days(SleepDayId night, int64_t start, int64_t end) {
    const int64_t anchor = night.epoch_days();
    if (start >= end) return {anchor, anchor, false};

    const auto oxi_day = [](int64_t ms) -> int64_t {
        const time_t stamp = ms / 1000 - (ms % 1000 < 0);
        tm local{};
        if (!localtime_r(&stamp, &local)) return ms < 0 ? INT32_MIN : INT32_MAX;
        return calendar_days_from_civil(local.tm_year + 1900, local.tm_mon + 1, local.tm_mday)
               - (local.tm_hour < 12);
    };
    const auto first = oxi_day(start), last = oxi_day(end - 1);
    if (last - first < MaxCpapDays) return {first, last, false};

    // Prefer the later day at equal distance (sessions can run past noon).
    const auto begin = std::clamp(anchor - (MaxCpapDays - 1) / 2, first, last - MaxCpapDays + 1);
    return {begin, begin + MaxCpapDays - 1, true};
}

void ReportOximetryCatalog::visit_day_pages(ReadDays days, const PageVisitor &visit) const {
    if (!days_) return;
    for (auto stamp = days.first; stamp <= days.last; ++stamp) {
        SleepDayId day;
        if (!SleepDayId::from_epoch_days(stamp, day) || !days_->days.contains(day)) continue;

        int year;
        unsigned month, dom;
        calendar_civil_from_days(day.epoch_days(), year, month, dom);
        tm local{};
        local.tm_year = year - 1900;
        local.tm_mon = month - 1;
        local.tm_mday = dom;
        DayPage page{day, {}, {}, 0, 0};
        local_noons(local, page.start, page.end);
        page.start *= 1000;
        page.end *= 1000;

        day.format_yyyymmdd(page.directory, sizeof(page.directory));
        SleepDayId following;
        if (SleepDayId::from_epoch_days(day.epoch_days() + 1, following))
            following.format_yyyymmdd(page.following, sizeof(page.following));
        visit(page);
    }
}

void ReportOximetryCatalog::rebase(size_t p) {
    size_t at = p ? blocks_[p-1].first + blocks_[p-1].data->size() : 0;
    for (; p < blocks_.size(); ++p) {
        blocks_[p].first = at;
        at += blocks_[p].data->size();
    }
    size_ = at;
}

size_t ReportOximetryCatalog::next_unprepared(size_t first) {
    if (first >= size_) return size_;
    for (size_t p = page(first); p < blocks_.size(); ++p) {
        auto &slot = blocks_[p];
        if (!slot.track_mask) {
            slot.track_mask = 1u << BlockRows;
            for (size_t i = 0; i < slot.data->size(); ++i)
                if ((*slot.data)[i].needs_tracks()) slot.track_mask |= 1u << i;
        }
        const auto skip = first > slot.first ? first - slot.first : 0;
        const uint16_t pending = slot.track_mask & (~0u << skip);
        if (pending) return slot.first + __builtin_ctz(pending);
    }
    return size_;
}

void ReportOximetryCatalog::insert_sorted(const Row &r) {
    const auto key = std::make_pair(r.key(), r.noon_s);
    auto it = std::lower_bound(begin(), end(), key, [](const auto &row, const auto &wanted) {
        return std::make_pair(row.key(), row.noon_s) < wanted;
    });
    if (it == end()) {
        push_back(r);
        return;
    }

    const size_t index = it - begin(), p = page(index);
    auto &rows = writable(p);
    if (it->key() == r.key() && it->noon_s == r.noon_s) {
        rows[index - blocks_[p].first] = r;
        blocks_[p].bounds.reset();
        return;
    }
    rows.insert(rows.begin() + (index - blocks_[p].first), r);
    blocks_[p].bounds.reset();
    if (rows.size() > BlockRows) {
        auto middle = rows.begin() + BlockRows / 2;
        auto tail = std::allocate_shared<Block>(LargeAllocator<Block>(), middle, rows.end());
        rows.erase(middle, rows.end());
        blocks_.insert(blocks_.begin() + p + 1, {0, std::move(tail), {}});
    }
    rebase(p);
}

void ReportOximetryCatalog::erase_rows(size_t first, size_t past) {
    if (past <= first) return;
    const size_t begin_page = page(first);
    for (size_t p = page(past - 1) + 1; p-- > begin_page;) {
        const auto start = blocks_[p].first, n = blocks_[p].data->size();
        const size_t a = first > start ? first - start : 0, b = std::min(past - start, n);
        if (a == 0 && b == n) blocks_.erase(blocks_.begin() + p);
        else {
            auto &rows = writable(p);
            rows.erase(rows.begin() + a, rows.begin() + b);
            blocks_[p].bounds.reset();
        }
    }
    rebase(begin_page);
}

void ReportOximetryCatalog::index_recording_days() {
    if (empty()) {
        days_.reset();
        return;
    }

    auto index = std::allocate_shared<ReportRecordingDays>(LargeAllocator<ReportRecordingDays>());
    for (auto &slot : blocks_) {
        if (!slot.bounds) {
            auto bounds = std::allocate_shared<Bounds>(LargeAllocator<Bounds>());
            for (size_t i = 0; i < slot.data->size(); ++i) {
                const auto &r = (*slot.data)[i];
                SleepDayId day;
                if (SleepDayId::from_yyyymmdd(r.day, day)) {
                    bounds->days.set(day, true);
                    if (r.exceptional_slice(day)) bounds->exceptional |= uint16_t(1u << i);
                }
                bounds->start = std::min(bounds->start, r.start_ms);
                bounds->end = std::max(bounds->end, r.report_end_ms());
            }
            slot.bounds = std::move(bounds);
        }
        for (const auto &group : slot.bounds->days.blocks) {
            auto &days = index->days.blocks;
            auto it = days.begin() + (index->days.locate(group.key) - days.cbegin());
            if (it != days.end() && it->key == group.key) it->bits |= group.bits;
            else days.insert(it, group);
        }
        index->has_exceptions |= slot.bounds->exceptional != 0;
        index->ranges.push_back({slot.bounds->start, slot.bounds->end, 0,
                                 slot.first, slot.first + slot.data->size(), slot.bounds->exceptional});
    }

    std::sort(index->ranges.begin(), index->ranges.end(), [](const auto &a, const auto &b) {
        return a.start < b.start;
    });
    int64_t latest = INT64_MIN;
    for (auto &range : index->ranges) range.latest_end = latest = std::max(latest, range.end);
    days_ = std::move(index);
}

void ReportOximetryArchive::release() {
    if (month_result_ == MonthResult::Busy) month_result_ = MonthResult::Failed;
    month_.reset();
    if (scan_ticket_.valid()) scan_->abandon(scan_ticket_);
    if (read_ticket_.valid()) read_->abandon(read_ticket_);
    if (prepared_.valid()) read_->release_prepared(prepared_);
    scan_ticket_ = {};
    read_ticket_ = {};
    prepared_ = {};
    decltype(ring_csvs_)().swap(ring_csvs_);
    files_.reset();
    building_.reset();
    staged_clocks_.clear();
    index_ = 0;
    part_ = FilePart::Prefix;
    projected_ = false;
    scan_offset_row_ = 0;
    offset_months_ = {};
}

void ReportOximetryArchive::reset() {
    release();
    forget_pages();
    month_result_ = MonthResult::Idle;
    if (signals_) signals_->reset();
    active_track_.reset();
    preparing_.reset();
    prepare_pending_ = offsets_dirty_ = false;
    signal_retry_at_ = 0;
    published_.reset();
    retry_at_ = 0;
    pending_ = {true, true};
}

bool ReportOximetryArchive::poll(uint32_t now_ms, const NightCatalog *nights) {
    return poll_nights(now_ms, {nights, {}, {}});
}

bool ReportOximetryArchive::poll_nights(uint32_t now_ms, const NightLookup &nights) try {
    if (month_) return poll_month(now_ms, nights);
    return media_ && poll_media(now_ms, nights);
} catch (const std::bad_alloc &) {
    release();
    if (media_) {
        forget_pages();
        pending_ = {true, true};
    }
    retry_at_ = now_ms + 60000;
    return false;
}

bool ReportOximetryArchive::start_month(ReportOximetryPages &writer, StorageAtomicWritePort &writes,
    StorageRangeWritePort &ranges, const ReportOximetryListing::Month &input, uint64_t projection_evidence,
    std::shared_ptr<const ReportRingClockTable> clock,
    std::shared_ptr<const OximetryDeviceIdentity> identity) try {
    const auto &files = input.files();
    const auto date = input.date();
    const auto witness = input.witness(projection_evidence);
    if (!read_ || month_ || building_ || !files || !files->generation() || !identity ||
        !date.valid() || !witness || writer.state() != ReportOximetryPages::State::Ready ||
        input.source() != writer.source() || (clock && clock->source() != writer.source())) return false;

    if (clock) {
        auto facts = std::allocate_shared<OximetryDeviceIdentity>(LargeAllocator<OximetryDeviceIdentity>(), *identity);
        clock->contribute_identity(*facts);
        identity = std::move(facts);
    }

    month_ = std::allocate_shared<MonthJob>(LargeAllocator<MonthJob>(), *read_, writes, writer,
        std::move(clock), std::move(identity));
    month_result_ = MonthResult::Busy;
    const uint64_t shallow = input.shallow() ? report_input_mix(input.shallow(), projection_evidence) : 0;
    if (!(input.single_day() ? month_->update.check_day(writer, ranges, date) :
                               month_->update.check_month(writer, ranges, date, witness, shallow))) {
        release();
        return false;
    }

    files_ = files;
    index_ = 0;
    past_ = files_->size();
    return true;
} catch (const std::bad_alloc &) {
    release();
    return false;
}

bool ReportOximetryArchive::poll_month(uint32_t now_ms, const NightLookup &nights) {
    using Update = ReportOximetryRecordingUpdate::State;
    auto &job = *month_;

    if (job.update.state() == Update::Done || job.update.state() == Update::Failed) {
        if (job.update.state() == Update::Done) month_result_ = MonthResult::Committed;
        release();
        return true;
    }
    if (job.update.state() != Update::NeedRows) return job.update.poll();
    if (!building_) {
        building_ = std::allocate_shared<ReportOximetryCatalog>(LargeAllocator<ReportOximetryCatalog>());
        collect_ring_csvs();
    }
    if (index_ < past_) return read_entry(now_ms);
    if (!projected_) {
        bool worked = false;
        if (!job.clock_done && !resolve_month_clock(worked)) return worked;
        job.clock_done = true;
        if (!project_offsets(nights)) return false;
        const auto count = building_->size();
        for (size_t i = 0; i < count; ++i) {
            auto row = (*building_)[i];
            char ble[17];
            job.identity->resolve(row, ble).apply(row);
            project(std::move(row), i);
        }
        building_->sort([](const auto &a, const auto &b) {
            return a.key() == b.key() ? a.noon_s < b.noon_s : a.key() < b.key();
        });
        projected_ = true;
    }
    if (!job.update.supply_month(std::move(building_))) release();
    return true;
}

void ReportOximetryArchive::project(ReportOximetryRecording slice, size_t index) {
    if (!night_window(slice.start_ms / 1000, slice)) return;
    const auto &old = (*building_)[index];
    if (slice.noon_s != old.noon_s || slice.next_noon_s != old.next_noon_s)
        slice.planes.reset();

    building_->edit(index) = slice;
    while (slice.next_noon_s * 1000 < slice.report_end_ms() && night_window(slice.next_noon_s, slice)) {
        slice.planes.reset();
        building_->push_back(slice);
    }
}

bool ReportOximetryArchive::project_offsets(const NightLookup &nights) {
    for (; scan_offset_row_ < building_->size(); ++scan_offset_row_) {
        const auto &row = (*building_)[scan_offset_row_];
        if (row.csv_bytes) continue;
        const auto &prior = month_->saved_offsets;
        const auto it = std::lower_bound(prior.begin(), prior.end(), scan_offset_row_,
            [](const auto &old, size_t index) { return old.first < index; });
        if (it != prior.end() && it->first == scan_offset_row_ && it->second == row.start_ms) continue;

        int32_t offset;
        if (!ring_offset(row.start_ms, nights, offset)) return false;
        if (offset != row.offset_minutes) building_->edit(scan_offset_row_).offset_minutes = offset;
    }
    return true;
}

void ReportOximetryArchive::night_offsets_changed(int64_t start_ms, int64_t end_ms) {
    if (start_ms >= end_ms) return;
    offset_start_ms_ = offsets_dirty_ ? std::min(offset_start_ms_, start_ms) : start_ms;
    offset_end_ms_ = offsets_dirty_ ? std::max(offset_end_ms_, end_ms) : end_ms;
    offsets_dirty_ = true;

    // A commit can replace a page without changing its presence bits. Restart
    // private projections, but keep the accepted originals and published view.
    scan_offset_row_ = 0;
    offset_months_ = {};
}

void ReportOximetryArchive::collect_ring_csvs() {
    ring_csvs_.clear();
    for (size_t i = index_; i < past_; ++i) {
        StorageScanEntryView e;
        std::string_view source, suffix, id;
        if (files_->entry(i, e) && !e.directory && oximetry_archive_path(e.path, source, suffix) &&
            oximetry_recording_file(source, suffix, id) == OximetryArchiveFile::RingCsv)
            ring_csvs_.push_back(id);
    }
    std::sort(ring_csvs_.begin(), ring_csvs_.end());
}

bool ReportOximetryArchive::read_entry(uint32_t now_ms) {
    StorageScanEntryView entry;
    std::string_view source, id;
    if (!files_->entry(index_, entry)) return false;
    const bool clock_entry = archive_name(entry.path, true, source, id);
    if (entry.directory || !entry.size || (!clock_entry && !archive_name(entry.path, false, source, id)) ||
        (clock_entry && entry.size > 128 * 1024)) {
        ++index_;
        return true;
    }
    if (!prepared_.valid() && !read_ticket_.valid()) {
        // Publishing a live CSV must not reread historical files or rerun the
        // BIN converter. Reuse only immutable files still present on this SD.
        const bool live = !clock_entry && id.substr(0, 5) == "live-";
        if (month_ && !clock_entry && part_ == FilePart::Prefix) {
            auto &job = *month_;
            SleepDayId date;
            char text[9]{};
            id.copy(text, 8, live ? 5 : 0);
            if (!SleepDayId::from_yyyymmdd(text, date)) { ++index_; return true; }
            if (job.directory != date) {
                job.previous.reset();
                if (!job.previous.start(job.source, date, ReportOximetryDayReader::Scope::Directory)) {
                    release();
                    return true;
                }
                job.directory = date;
                job.old.reset();
            }
            if (!job.old) {
                if (job.previous.state() == ReportOximetryDayReader::State::Failed) { release(); return true; }
                if (job.previous.state() != ReportOximetryDayReader::State::Done) return job.previous.poll();
                job.old = job.previous.take();
                if (!job.old) { release(); return true; }
            }
            const auto group = job.old->stem_range(source, id);
            if (group.first != group.second && group.first->size() == entry.size &&
                group.first->modified == entry.modified) {
                metadata_ = *group.first;
                if (live || ring_start(metadata_.wall_s, id, metadata_)) {
                    if (!live) job.saved_offsets.emplace_back(building_->size(), group.first->start_ms);
                    add_file(entry, source, id);
                    ++index_;
                    return true;
                }
            }
        }
        StorageReadCommand cmd;
        cmd.path = entry.path;
        cmd.length = clock_entry ? entry.size : std::min<uint64_t>(entry.size, 40);
        if (live) {
            cmd.length = std::min<uint64_t>(entry.size, part_ == FilePart::LiveTail
                ? OximetryCsv::MaxRow : OximetryCsv::MaxHeader);
            cmd.offset = part_ == FilePart::LiveTail ? entry.size - cmd.length : 0;
        } else if (part_ == FilePart::SFooter) {
            cmd.length = RingBinLayout::SFooter;
            cmd.offset = entry.size - cmd.length;
        }
        cmd.generation = month_ ? files_->generation() : generation_;
        const auto submission = read_->request_read(cmd);
        if (submission.admission == OperationAdmission::Rejected) {
            release();
            retry_at_ = now_ms + 60000;
            return false;
        }
        read_ticket_ = submission.ticket;
        read_length_ = cmd.length;
        return submission.accepted();
    }
    if (!prepared_.valid()) {
        StorageReadCompletion result;
        if (!read_->take_completion(read_ticket_, result)) return false;
        read_ticket_ = {};
        prepared_ = result.prepared;
        if (result.outcome.disposition != OperationDisposition::Succeeded ||
            result.file_size != entry.size || result.modified != entry.modified || !prepared_.valid()) {
            release();
            retry_at_ = now_ms + 10000;
            return false;
        }
    }
    const auto view = read_->view_prepared(prepared_);
    if (view.state == PreparedByteReadState::Retry) return false;
    bool finished = true;
    if (!view.valid() || view.length != read_length_) {
        release();
        retry_at_ = now_ms + 10000;
        return false;
    }
    if (clock_entry) stage_clock(source).read(id, view.data, view.length);
    else finished = consume_file(entry, source, id, view.data, view.length);
    read_->release_prepared(prepared_);
    prepared_ = {};
    if (finished) {
        part_ = FilePart::Prefix;
        ++index_;
    }
    return true;
}

void ReportOximetryArchive::pause_signals() {
    if (signals_ && active_track_ && !active_manifest_) signals_->pause();
}

bool ReportOximetryArchive::poll_signals(uint32_t now_ms, bool background_allowed) try {
    if (!signals_ || !prepare_pending_ || !published_ ||
        (!preparing_ && signal_retry_at_ && int32_t(now_ms - signal_retry_at_) < 0)) return false;
    if (!(active_track_ ? active_manifest_ : manifest_only_) && !background_allowed) {
        pause_signals();
        return false;
    }
    if (!preparing_) {
        preparing_ = published_->fork();
        signal_index_ = 0;
        signal_retry_at_ = 0;
    }

    if (!active_track_) signal_index_ = preparing_->next_unprepared(signal_index_);
    if (signal_index_ == preparing_->size()) {
        prepare_pending_ = signal_retry_at_ != 0 ||
            (manifest_only_ && preparing_->next_unprepared(0) < preparing_->size());
        published_ = std::move(preparing_);
        manifest_only_ = false;
        return true;
    }

    using Mode = ReportOximetrySignalBuilder::Mode;
    if (!active_track_) {
        active_track_ = (*preparing_)[signal_index_];
        active_manifest_ = manifest_only_;
    }
    const bool worked = signals_->step(*active_track_, active_manifest_ ? Mode::Manifest : Mode::Build);
    if (signals_->finished()) {
        if (signals_->source_changed()) {
            const auto &r = *active_track_;
            invalidate(ReportOximetryChange::published(!r.csv_bytes, r.source));
        }
        if (signals_->retryable()) signal_retry_at_ = now_ms + 60000;
        signals_->reset();
        // A scan may have replaced the catalog while this file was being read.
        const auto it = preparing_->find_slice(active_track_->source, active_track_->id, active_track_->noon_s);
        if (it != preparing_->end() && active_track_->same_track(*it)) {
            const size_t index = it - preparing_->begin();
            if (it->planes != active_track_->planes || it->invalid_tracks != active_track_->invalid_tracks ||
                it->last_track_warning != active_track_->last_track_warning) {
                if (!active_manifest_) ++track_revision_;
                auto &r = preparing_->edit(index);
                r.planes = active_track_->planes;
                r.invalid_tracks = active_track_->invalid_tracks;
                r.last_track_warning = active_track_->last_track_warning;
            }
            if (index == signal_index_) ++signal_index_;
        }
        active_track_.reset();
    }
    return worked;
} catch (const std::bad_alloc &) {
    signals_->reset();
    active_track_.reset();
    preparing_.reset();
    signal_retry_at_ = now_ms + 60000;
    return false;
}

void ReportOximetryArchive::withdraw(const ReportOximetryRecording &recording) {
    if (!published_) return;
    const auto it = published_->find_slice(recording.source, recording.id, recording.noon_s);
    if (it != published_->end() && it->planes) {
        auto revised = published_->fork();
        revised->edit(it - published_->begin()).planes.reset();
        ++track_revision_;
        published_ = std::move(revised);
    }

    if (signals_) signals_->reset();
    active_track_.reset();
    preparing_.reset();
    manifest_only_ = false;
    prepare_pending_ = true;
}

bool ReportOximetryArchive::consume_file(const StorageScanEntryView &entry, std::string_view source,
                                         std::string_view id, const uint8_t *bytes, size_t length) {
    auto &r = metadata_;
    if (part_ == FilePart::Prefix) {
        r = {};
        if (id.substr(0, 5) == "live-") {
            r.export_clock_known = OximetryCsv::parse_header(
                {reinterpret_cast<const char *>(bytes), length}, source, id, r);
            part_ = FilePart::LiveTail;
            return false;
        }

        if (length >= sizeof(SHeader) && !memcmp(bytes, SHeader, sizeof(SHeader))) {
            r.bin.format = RingBinLayout::O2RingS;
            if (entry.size < r.bin.offset(1) + r.bin.footer()) return true;

            part_ = FilePart::SFooter;
            return false;
        }
        if (!decode_original_header(bytes, length, entry.size, id, r)) return true;
    } else if (part_ == FilePart::LiveTail) {
        if (!live_bounds(id, bytes, length, r)) return true;
        r.csv_bytes = entry.size;
    } else {
        if (!RingBinLayout::s_footer_matches(bytes, length, entry.size) ||
            !ring_start(get_le32(bytes + 8), id, r)) return true;

        r.samples = get_le32(bytes + 12);
        r.interval_s = 1;
    }

    add_file(entry, source, id);
    return true;
}

void ReportOximetryArchive::add_file(const StorageScanEntryView &entry, std::string_view source,
                                     std::string_view id) {
    auto &r = metadata_;
    memcpy(r.source, source.data(), source.size());
    if (!r.csv_bytes) {
        r.missing_csv_scan = std::binary_search(ring_csvs_.begin(), ring_csvs_.end(), id)
            ? 0 : 1;
    }

    memcpy(r.id, id.data(), id.size());
    r.modified = entry.modified;
    building_->push_back(r);
}

ReportRingClockTable *ReportOximetryArchive::clock_table(const ClockTables &tables, std::string_view source) {
    for (const auto &table : tables)
        if (table->source() == source) return table.get();
    return nullptr;
}

ReportRingClockTable &ReportOximetryArchive::stage_clock(std::string_view source) {
    if (auto *table = clock_table(staged_clocks_, source)) return *table;
    staged_clocks_.push_back(std::allocate_shared<ReportRingClockTable>(LargeAllocator<ReportRingClockTable>(), source));
    return *staged_clocks_.back();
}

}  // namespace aircannect
