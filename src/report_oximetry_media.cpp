#include "report_oximetry.h"

#include "oximetry_device_identity.h"
#include "report_input_signature.h"
#include "little_endian.h"
#include "report_ring_clock_table.h"
#include "report_oximetry_signals.h"

namespace aircannect {
namespace {
using Rows = ReportOximetryCatalog;
using Page = ReportOximetryPages;
using Reader = ReportOximetryDayReader;
using View = Rows::ReadDays;

bool valid(View days) { return days.first <= days.last; }
constexpr View NoDays{1, 0, false};

struct ClockGroup {
    explicit ClockGroup(std::string_view source) : identity(source) {}
    ReportRingClockTable identity;
    ReportRingClockTable::Bounds bounds;
    unsigned parts = 0;
    uint64_t witness = 0;
    bool seen = false;
    // Validate the old part set before using a per-part difference. A
    // reset can leave new part bytes beside the previous basis.bin.
    unsigned prior_parts = 0;
    uint64_t prior_witness = 0, cached_witness = 0;
    ReportRingClockTable::Bounds prior_bounds;
};

std::string basis_path(const std::string &group, unsigned part) {
    const auto suffix = group.find("/clock", sizeof(OximetryArchiveRoot));
    auto projection = group.substr(sizeof(OximetryArchiveRoot), suffix - sizeof(OximetryArchiveRoot));
    projection += "/basis";
    projection += group.substr(suffix + 6);
    return "/aircannect/report/ox-index-v1/" + projection + "/p" + std::to_string(part) + ".bin";
}

uint64_t clock_witness(const StorageScanSnapshot &batch, size_t first, size_t past) {
    uint64_t sum = 0;
    StorageScanEntryView e;
    for (size_t i = first; i < past && batch.entry(i, e); ++i) {
        uint64_t token = report_input_mix(e.size, e.modified);
        for (const unsigned char c : std::string_view(e.path)) token = report_input_mix(token, c);
        sum += token;
    }
    return sum;
}

struct Source {
    Source(std::string_view id, StorageReadPort &reads, StorageAtomicWritePort &writes)
        : name(id), pages(reads, writes) {
        for (const auto c : name) source_key = report_input_mix(source_key, c);
    }
    std::string name;
    Page pages;
    ReportCalendarDays visible;
    ReportCalendarDays physical;
    ReportCalendarDays convert;
    ReportOximetryMonth::Serials live;
    std::map<int32_t, ReportOximetryMonthRef, std::less<>,
        LargeAllocator<std::pair<const int32_t, ReportOximetryMonthRef>>> months;
    bool reconcile = false;
    size_t ring_months = 0;
    uint64_t source_key = 1, revision = 0;
    bool has_ring() const { return ring_months != 0; }
    std::shared_ptr<ReportRingClockTable> clock;
    std::map<std::string, ClockGroup> groups;
    std::map<int32_t, uint64_t> corrections;
    ReportRingClockTable::Bounds replaced;
    bool clock_changed = false, verified = false;
    static int32_t month_of(SleepDayId day) {
        int year;
        unsigned month, dom;
        calendar_civil_from_days(day.epoch_days(), year, month, dom);
        return int32_t(day.epoch_days() - dom + 1);
    }
    uint64_t evidence(SleepDayId day) const {
        const auto it = corrections.find(month_of(day));
        return it == corrections.end() ? 1 : it->second;
    }
    std::string clock_head() const { return "/aircannect/report/ox-index-v1/" + name + "/basis.bin"; }
    std::shared_ptr<const LargeByteBuffer> encode_groups() const {
        using namespace LittleEndian;
        size_t size = 9 + 12 * corrections.size();
        std::vector<std::shared_ptr<const LargeByteBuffer>> identities;
        for (const auto &[path, group] : groups) {
            identities.push_back(group.identity.encode(0, 0));
            const auto &bytes = identities.back();
            if (!bytes) return {};
            size += 50 + path.size() + bytes->size();
        }
        auto out = LargeByteBuffer::allocate_shared(size);
        if (!out) return {};
        auto p = out->data();
        memcpy(p, "ACG3", 4);
        p[4] = verified;
        put_le32(p+5, corrections.size());
        p += 9;
        for (const auto &[month, version] : corrections) {
            put_le32(p, month);
            put_le64(p+4, version);
            p += 12;
        }
        size_t i = 0;
        for (const auto &[path, group] : groups) {
            const auto &id = identities[i++];
            put_le16(p, path.size());
            put_le32(p+2, id->size());
            put_le32(p+6, group.parts);
            put_le64(p+10, group.witness);
            put_le64(p+18, group.bounds.first_id);
            put_le64(p+26, group.bounds.last_id);
            put_le64(p+34, group.bounds.latest);
            put_le64(p+42, group.bounds.latest_wall);
            p += 50;
            memcpy(p, path.data(), path.size());
            p += path.size();
            memcpy(p, id->data(), id->size());
            p += id->size();
        }
        return out;
    }

    bool open_groups(const LargeByteBuffer &bytes) {
        using namespace LittleEndian;
        const auto *p = bytes.data(), *end = p + bytes.size();
        if (end-p < 9 || memcmp(p, "ACG3", 4) || p[4] > 1) return false;
        const bool complete = p[4];
        const auto count = get_le32(p+5);
        p += 9;
        if (12ULL * count > size_t(end-p)) return false;
        decltype(corrections) evidence;
        for (uint32_t n = 0; n < count; ++n, p += 12) {
            const auto first = int32_t(get_le32(p));
            SleepDayId date;
            if (!SleepDayId::from_epoch_days(first, date) || month_of(date) != first ||
                !get_le64(p+4) || !evidence.emplace(first, get_le64(p+4)).second) return false;
        }
        decltype(groups) accepted;
        const auto root = std::string(OximetryArchiveRoot) + "/" + name + "/clock";
        while (p != end) {
            if (end-p < 50) return false;
            const auto length = get_le16(p);
            const auto evidence = get_le32(p+2);
            if (50ULL + length + evidence > size_t(end-p)) return false;
            std::string path(reinterpret_cast<const char *>(p+50), length);
            if (!storage_user_path_valid(path.c_str()) || path.find('\0') != path.npos ||
                (path != root && path.compare(0, root.size()+1, root + "/"))) return false;
            auto [pos, inserted] = accepted.try_emplace(path, name);
            if (!inserted) return false;
            auto &g = pos->second;
            g.parts = get_le32(p+6);
            g.witness = get_le64(p+10);
            g.bounds = {get_le64(p+18), get_le64(p+26), int64_t(get_le64(p+34)), int64_t(get_le64(p+42))};
            p += 50 + length;
            if (!g.identity.open_identity(p, evidence)) return false;
            p += evidence;
        }
        groups.swap(accepted);
        corrections.swap(evidence);
        verified = complete;
        return true;
    }

    void watch_clocks(ReportOximetryListing &walk, bool exact) {
        replaced = {};
        if (!exact) for (auto &[path, g] : groups) g.seen = false;
        walk.verify_clocks([this](const std::string &path, uint64_t witness) {
            auto it = groups.find(path);
            if (!witness && it == groups.end()) return true;
            if (it != groups.end() && it->second.witness == witness) {
                it->second.seen = true;
                return true;
            }
            ClockGroup next(name);
            if (it != groups.end()) {
                next.prior_parts = it->second.parts;
                next.prior_witness = it->second.witness;
                next.prior_bounds = it->second.bounds;
            }
            auto &g = groups.insert_or_assign(path, std::move(next)).first->second;
            g.seen = true;
            g.witness = witness;
            clock_changed = true;
            return false;
        });
    }
    void refresh_identity(OximetryDeviceIdentity &identity) {
        clock = std::allocate_shared<ReportRingClockTable>(LargeAllocator<ReportRingClockTable>(), name);
        clock_input = 1;
        for (const auto &[path, group] : groups) {
            clock->add_identity(group.identity);
            clock_input += group.witness;
        }
        clock->contribute_identity(identity);
    }
    uint64_t clock_input = 1;
    uint32_t conversion_retry = 0;
    void start_verification(ReportOximetryListing &walk, bool deep) {
        walk.start(ReportOximetryChange::published(true, name));
        watch_clocks(walk, false);
        for (const auto &[first, ref] : months) {
            SleepDayId date;
            if (ref.directories && SleepDayId::from_epoch_days(first, date))
                walk.verify_previous_month(date);
        }
        if (deep) return;
        walk.skip_verified([this](SleepDayId day, uint64_t witness) {
            int year;
            unsigned month, dom;
            calendar_civil_from_days(day.epoch_days(), year, month, dom);
            const auto first = int32_t(day.epoch_days() - dom + 1);
            const auto it = months.find(first);
            return it != months.end() && it->second.shallow == report_input_mix(witness, evidence(day));
        });
    }

    void accept(unsigned year, unsigned month, const ReportOximetryMonthRef &ref) {
        const auto first = int32_t(calendar_days_from_civil(year, month, 1));
        const auto key = [&](const auto &record) {
            return report_input_mix(source_key, report_input_mix(first, record.version));
        };
        const auto it = months.find(first);
        const auto add_serials = [&](const auto &record, bool add) {
            for (const auto &count : record.live_serials) {
                auto serial = std::find_if(live.begin(), live.end(), [&](const auto &c) {
                    return !strcmp(c.serial, count.serial);
                });
                if (serial == live.end()) {
                    if (add) live.push_back(count);
                } else if (add) serial->files += count.files;
                else if (!(serial->files -= count.files)) live.erase(serial);
            }
        };
        if (it != months.end()) {
            revision -= key(it->second);
            ring_months -= bool(it->second.ring_days);
            add_serials(it->second, false);
        }
        revision += key(ref);
        ring_months += bool(ref.ring_days);
        add_serials(ref, true);
        months[first] = ref;
        const auto count = calendar_days_in_month(year, month);
        const auto all = (uint32_t(1) << count) - 1;
        const auto following = months.find(first + count);
        const uint32_t carry = following != months.end() && following->second.previous_day ?
            uint32_t(1) << (count - 1) : 0;
        visible.set_month_days(year, month, all, ref.visible | carry);
        physical.set_month_days(year, month, all, ref.directories);
        convert.set_month_days(year, month, all, ref.conversion_due);
        SleepDayId previous;
        int y;
        unsigned m, d;
        if (SleepDayId::from_epoch_days(first - 1, previous) &&
            calendar_civil_from_days(first - 1, y, m, d)) {
            const auto prior = months.find(first - int32_t(d));
            const auto bit = uint32_t(1) << (d - 1);
            visible.set(previous, ref.previous_day || (prior != months.end() && (prior->second.visible & bit)));
        }
    }

    void count_serials(OximetryDeviceIdentity &identity) {
        identity.forget(name.c_str(), OximetryDeviceIdentity::Input::Live);
        for (const auto &serial : live) identity.observe_live(name.c_str(), serial.serial, serial.files);
    }
};

enum class Read { Waiting, Progress, Done, Failed };
Read gather(Reader &reader, const Source &source, SleepDayId date, Reader::Scope scope, Rows &rows) {
    const auto &days = scope == Reader::Scope::Directory ? source.physical : source.visible;
    if (!days.contains(date)) return Read::Done;
    if (reader.state() == Reader::State::Idle)
        return reader.start(source.pages, date, scope) ? Read::Progress : Read::Failed;
    if (reader.state() == Reader::State::Failed) return Read::Failed;
    if (reader.state() != Reader::State::Done) return reader.poll() ? Read::Progress : Read::Waiting;
    auto part = reader.take();
    if (!part) return Read::Failed;
    for (auto row : *part) {
        if (!row.csv_bytes && source.clock) source.clock->identify(row);
        rows.insert_sorted(row);
    }
    return Read::Done;
}
}

// Report worker state. Readers and writers never share a mutable cursor.
// Only source heads, visibility bits, and the requested view outlive a job.
struct ReportOximetryArchive::Paged {
    Paged(StorageReadPort &reads, StorageAtomicWritePort &writes, StorageRangeWritePort &ranges)
        : writes(writes), ranges(ranges), directory(reads, writes), reader(reads, writes),
          export_reader(reads, writes), csv_reader(reads, writes), cleanup_reader(reads, writes),
          offset_reader(reads, writes), offset_update(reads, writes) { basis.begin(reads); }
    StorageAtomicWritePort &writes;
    StorageRangeWritePort &ranges;
    Page directory;
    Reader reader;
    std::vector<std::shared_ptr<Source>, LargeAllocator<std::shared_ptr<Source>>> sources;
    std::shared_ptr<const ReportCalendarDays> visible;
    bool deep = false;
    uint64_t revision = 0;
    std::shared_ptr<OximetryDeviceIdentity> identity;
    std::shared_ptr<const ReportOximetryDevices> devices;
    Reader export_reader;
    ExportRequest export_request;
    std::shared_ptr<const ReportOximetryExportDay> exported;
    std::shared_ptr<Rows> export_rows;
    ReportCalendarDays overlap_days;
    SleepDayId export_directory, overlap;
    size_t export_source = 0;
    bool counterparts = false;
    std::vector<std::pair<size_t, SleepDayId>, LargeAllocator<std::pair<size_t, SleepDayId>>> originals;
    bool collected_originals = false;
    Reader csv_reader;
    std::shared_ptr<Rows> csv_page;
    SleepDayId csv_day;
    bool csv_loaded = false, csv_confirmed = false;
    Reader cleanup_reader;
    std::shared_ptr<Rows> cleanup_rows;
    std::string cleanup_source;
    SleepDayId cleanup_day;
    bool cleanup_loaded = false;
    Reader offset_reader;
    ReportOximetryRecordingUpdate offset_update;
    std::shared_ptr<Rows> offset_rows, physical_rows;
    View offsets = NoDays;
    int64_t start_ms = 0, end_ms = 0;
    size_t offset_source = 0, offset_row = 0;
    SleepDayId offset_date;
    bool offset_loaded = false;

    enum Phase { Roots, Mount, Years, LoadBasis, Ready, Listing, SaveBasis, Install, Convert };
    Phase phase = Roots;
    size_t cursor = 0;
    unsigned year = 0;
    ReportOximetryListing walk;
    ReportOximetryChange work;
    struct Paused { ReportOximetryListing listing; ReportOximetryChange work; size_t source; };
    std::optional<Paused> paused;
    ReportCalendarDays clock_days;
    bool clock_append = false;
    StorageBoundedFileLoader basis;
    StorageAtomicWriteCommand clock_write;
    OperationTicket clock_ticket;
    std::shared_ptr<ReportRingClockTable> part, prior_part;
    bool part_observed = false;
    size_t part_start = 0;
    bool cache_check = false, write_part = false;
    uint64_t part_witness = 0;
    std::string resolve_group;
    unsigned resolve_part = 0;
    bool resolving = false;
    std::shared_ptr<Rows> reading;
    size_t read_source = 0;
    int64_t read_day = 0;
    View wanted = NoDays, loaded = NoDays;

    void stop_read() {
        reader.reset();
        reading.reset();
        read_source = 0;
        read_day = wanted.first;
    }

    void collect_days(const Page::Changes *changes = nullptr) {
        std::shared_ptr<ReportCalendarDays> days;
        if (!visible) days = std::allocate_shared<ReportCalendarDays>(LargeAllocator<ReportCalendarDays>());
        if (changes && visible) {
            for (const auto &c : *changes) {
                const auto first = calendar_days_from_civil(c.year, c.month, 1);
                for (int i = -1; i < int(calendar_days_in_month(c.year, c.month)); ++i) {
                    SleepDayId date;
                    if (!SleepDayId::from_epoch_days(first+i, date)) continue;
                    const bool present = std::any_of(sources.begin(), sources.end(),
                        [&](const auto &s) { return s->visible.contains(date); });
                    if (present == visible->contains(date)) continue;
                    if (!days) days = std::allocate_shared<ReportCalendarDays>(
                        LargeAllocator<ReportCalendarDays>(), *visible);
                    days->set(date, present);
                }
            }
        }
        Rows roster;
        uint64_t checksum = 1;
        for (const auto &s : sources) {
            checksum += s->revision;
            if (s->physical.size()) {
                ReportOximetryRecording row;
                strcpy(row.source, s->name.c_str());
                if (s->has_ring()) {
                    ReportRingClockTable::resolve(s->clock.get(), row);
                    roster.push_back(row);
                }
                for (const auto &binding : s->live) {
                    row.csv_bytes = 1;
                    strcpy(row.serial, binding.serial);
                    roster.push_back(row);
                }
            }
            if (!visible) for (const auto &b : s->visible.blocks) {
                for (auto bits = b.bits; bits; bits &= bits - 1) {
                    SleepDayId date;
                    SleepDayId::from_epoch_days(int64_t(b.key) * 32 + __builtin_ctz(bits), date);
                    days->set(date, true);
                }
            }
        }
        resolve_oximetry_devices(roster, *identity);
        devices = roster.devices();
        if (days) visible = std::move(days);
        revision = checksum;
    }

    void reset_export() {
        export_reader.reset();
        exported.reset();
        export_rows.reset();
        overlap_days = {};
        export_directory = overlap = {};
        export_source = 0;
        counterparts = collected_originals = false;
        originals.clear();
    }

    bool complete() const {
        return visible && std::all_of(sources.begin(), sources.end(), [](const auto &s) { return s->verified; });
    }

    bool save_basis(Source &s, uint32_t generation) {
        clock_write.bytes = s.encode_groups();
        if (!clock_write.bytes) return false;
        clock_write.path = s.clock_head();
        clock_write.generation = generation;
        phase = SaveBasis;
        return true;
    }

    void reset_offsets() {
        offset_update.cancel();
        offset_reader.reset();
        offset_rows.reset();
        physical_rows.reset();
        offsets = NoDays;
        offset_source = offset_row = 0;
        offset_date = {};
        offset_loaded = false;
    }

    void refresh_view_identity(const Source &source, const Rows *view) {
        if (!valid(loaded) || !view) return;
        for (const auto &row : *view) {
            auto candidate = row;
            if (!row.csv_bytes && source.name == row.source && source.clock)
                source.clock->identify(candidate);

            char ble[17];
            if (!strcmp(candidate.peer, row.peer) && !strcmp(candidate.serial, row.serial) &&
                identity->resolve(candidate, ble).matches(row)) continue;
            loaded = NoDays;
            break;
        }
    }

    bool apply(Source &s, const Rows *view) {
        auto changes = s.pages.take_changes();
        if (changes.empty()) return false;
        for (const auto &change : changes) s.accept(change.year, change.month, change.ref);
        s.count_serials(*identity);
        collect_days(&changes);
        refresh_view_identity(s, view);

        // The completed view owns its rows. Only its days, a referenced
        // original, or new identity evidence can invalidate those rows.
        for (const auto &change : changes) {
            if (!valid(loaded)) break;
            const auto first = calendar_days_from_civil(change.year, change.month, 1);
            const auto end = first + calendar_days_in_month(change.year, change.month);
            if (first <= loaded.last + 1 && end > loaded.first) {
                loaded = NoDays;
                break;
            }

            if (!view) continue;
            char month[8];
            snprintf(month, sizeof(month), "%04u%02u", change.year, change.month);
            for (const auto &row : *view) {
                if (s.name == row.source && row.directory_day().substr(0, 6) == month) {
                    loaded = NoDays;
                    break;
                }
            }
        }

        // An in-flight reader, unlike a completed view, borrows a head.
        stop_read();
        reset_export();
        cleanup_reader.reset();
        cleanup_rows.reset();
        return true;
    }

    Read poll_export() {
        if (!export_rows) {
            export_rows = std::allocate_shared<Rows>(LargeAllocator<Rows>());
            if (!export_request.day.empty()) {
                if (!SleepDayId::from_yyyymmdd(export_request.day.c_str(), export_directory)) return Read::Failed;
            } else {
                SleepDayId after;
                SleepDayId::from_yyyymmdd(export_request.after.c_str(), after);
                for (const auto &s : sources) {
                    const auto next = s->physical.nearest(after.valid() ? after.epoch_days() + 1 : INT32_MIN, true);
                    if (next.valid() && (!export_directory.valid() || next < export_directory)) export_directory = next;
                }
            }
        }
        if (export_directory.valid() && export_source < sources.size()) {
            const auto part = gather(export_reader, *sources[export_source],
                counterparts ? overlap : export_directory,
                counterparts ? Reader::Scope::SleepDay : Reader::Scope::Directory, *export_rows);
            if (part != Read::Done) return part;
            ++export_source;
            return Read::Progress;
        }
        if (!counterparts) {
            for (const auto &r : *export_rows) {
                SleepDayId day;
                if (SleepDayId::from_yyyymmdd(r.day, day)) overlap_days.set(day, true);
            }
            counterparts = true;
        }
        if (!collected_originals)
            overlap = overlap_days.nearest(overlap.valid() ? overlap.epoch_days() + 1 : INT32_MIN, true);
        if (overlap.valid()) {
            export_source = 0;
            return Read::Progress;
        }

        // A counterpart can overlap only after its first noon. Receipts use
        // the original's first slice, even in this case.
        if (!collected_originals) {
            for (const auto &row : *export_rows) {
                if (row.start_ms >= row.noon_s * 1000) continue;
                const auto group = export_rows->stem_range(row.source, row.id);
                if (group.first->start_ms >= group.first->noon_s * 1000) continue;
                const auto source = std::find_if(sources.begin(), sources.end(),
                    [&](const auto &s) { return s->name == row.source; });
                char text[9]{};
                row.directory_day().copy(text, 8);
                SleepDayId day;
                if (source == sources.end() || !SleepDayId::from_yyyymmdd(text, day)) return Read::Failed;
                const auto key = std::make_pair(size_t(source - sources.begin()), day);
                if (std::find(originals.begin(), originals.end(), key) == originals.end())
                    originals.push_back(key);
            }
            collected_originals = true;
        }
        if (!originals.empty()) {
            const auto [source, day] = originals.back();
            const auto step = gather(export_reader, *sources[source], day, Reader::Scope::Directory, *export_rows);
            if (step != Read::Done) return step;
            originals.pop_back();
            return Read::Progress;
        }

        export_rows->index_recording_days();
        resolve_oximetry_devices(*export_rows, *identity);
        std::string_view preference = export_request.preference;
        if (preference != "auto") preference = devices->selected(preference);
        char day[9]{};
        export_directory.format_yyyymmdd(day, sizeof(day));
        auto result = std::allocate_shared<ReportOximetryExportDay>(LargeAllocator<ReportOximetryExportDay>());
        if (*day) {
            *result = export_rows->export_day(preference, day);
            if (export_request.day.empty()) strcpy(result->sweep_day, day);
        }
        exported = std::move(result);
        export_rows.reset();
        return Read::Done;
    }
};

void ReportOximetryArchive::begin(StorageScanPort &scan, StorageReadPort &read,
                                   StorageAtomicWritePort &writes, StorageRangeWritePort &ranges) {
    scan_ = &scan;
    read_ = &read;
    media_ = std::allocate_shared<Paged>(LargeAllocator<Paged>(), read, writes, ranges);
}

void ReportOximetryArchive::forget_pages() {
    if (!media_) return;
    auto &m = *media_;
    m.stop_read();
    m.reset_offsets();
    m.cleanup_reader.reset();
    m.cleanup_rows.reset();
    m.cleanup_loaded = false;
    m.reset_export();
    m.csv_reader.reset();
    m.csv_page.reset();
    m.csv_loaded = m.csv_confirmed = false;
    m.devices.reset();
    m.directory.release();
    m.sources.clear();
    m.visible.reset();
    m.identity.reset();
    m.phase = Paged::Roots;
    m.cursor = m.year = 0;
    m.walk = {};
    m.paused.reset();
    m.basis.reset();
    if (m.clock_ticket.valid()) m.writes.abandon(m.clock_ticket);
    m.clock_ticket = {};
    m.clock_write = {};
    m.part.reset();
    m.cache_check = m.write_part = m.resolving = false;
    m.resolve_group.clear();
    m.resolve_part = 0;
    m.work = {};
    m.clock_days = {};
    m.clock_append = false;
    m.wanted = m.loaded = NoDays;
}

ReportOximetryArchive::OriginalPublication ReportOximetryArchive::original_publication() const {
    if (!originals_ready() || media_->phase != Paged::Ready) return {};
    return {generation_, retired_, !media_->visible->size()};
}

bool ReportOximetryArchive::original_day(std::string_view name, std::string_view id,
                                         std::shared_ptr<const Rows> &rows) {
    auto &m = *media_;
    if (m.phase != Paged::Ready) return false;
    if (id.size() != 14 && id.size() != 36) return true;
    char text[9]{};
    id.copy(text, 8, id.size() == 36 ? 5 : 0);
    SleepDayId date;
    if (!SleepDayId::from_yyyymmdd(text, date)) return true;
    const auto it = std::find_if(m.sources.begin(), m.sources.end(),
        [&](const auto &s) { return s->name == name; });
    if (it == m.sources.end()) return true;
    if (!m.cleanup_rows || m.cleanup_day != date || m.cleanup_source != name) {
        m.cleanup_reader.reset();
        m.cleanup_rows = std::allocate_shared<Rows>(LargeAllocator<Rows>());
        m.cleanup_source = name;
        m.cleanup_day = date;
        m.cleanup_loaded = false;
    }
    if (!m.cleanup_loaded) {
        const auto part = gather(m.cleanup_reader, **it, date, Reader::Scope::Directory, *m.cleanup_rows);
        if (part == Read::Failed) {
            m.cleanup_reader.reset();
            m.cleanup_rows.reset();
            return true; // No verified original: retain derived files.
        }
        if (part != Read::Done) return false;
        m.cleanup_loaded = true;
    }
    rows = m.cleanup_rows;
    return true;
}

void ReportOximetryArchive::request_export(const ExportRequest &request) {
    if (!media_ || media_->export_request == request) return;
    media_->reset_export();
    media_->export_request = request;
}

std::shared_ptr<const ReportOximetryExportDay> ReportOximetryArchive::export_result(
    const ExportRequest &request) const {
    return media_ && media_->export_request == request ? media_->exported : nullptr;
}

std::shared_ptr<const ReportOximetryDevices> ReportOximetryArchive::devices() const {
    return media_ ? media_->devices : nullptr;
}

void ReportOximetryArchive::invalidate(const ReportOximetryChange &change) {
    pending_.merge(change);
}

bool ReportOximetryArchive::paged_work_pending() const {
    return media_ && (media_->phase != Paged::Ready || !covers(media_->wanted) || valid(media_->offsets) ||
        std::any_of(media_->sources.begin(), media_->sources.end(), [](const auto &s) { return s->reconcile; }) ||
        (csv_consumer_ && std::any_of(media_->sources.begin(), media_->sources.end(),
            [](const auto &s) { return s->convert.size() != 0; })) ||
        (!media_->export_request.preference.empty() && !media_->exported));
}

uint64_t ReportOximetryArchive::revision() const {
    return media_ && media_->visible ? report_input_mix(media_->revision, track_revision_) : 0;
}

bool ReportOximetryArchive::originals_ready() const {
    return media_ && media_->visible && !pending_.pending && !offsets_dirty_ && !valid(media_->offsets) &&
        (media_->phase == Paged::Ready || media_->phase == Paged::Convert) &&
        !media_->paused && std::none_of(media_->sources.begin(), media_->sources.end(),
            [](const auto &s) { return s->reconcile; });
}

bool ReportOximetryArchive::covers(View days) const {
    return !media_ || !valid(days) || (valid(media_->loaded) &&
        media_->loaded.first <= days.first && media_->loaded.last >= days.last);
}

ReportOximetryCatalog::ReadDays ReportOximetryArchive::loaded_days() const {
    // The day page and the retained signal manifests make up one HTTP
    // view. Do not present an unread manifest as a recording with no channels.
    auto view = media_ && !(signals_ && prepare_pending_ && manifest_only_) ? media_->loaded : NoDays;
    view.partial = media_ && !media_->complete();
    return view;
}

std::shared_ptr<const ReportCalendarDays> ReportOximetryArchive::visible_days() const {
    return media_ ? media_->visible : nullptr;
}

void ReportOximetryArchive::request_days(View days) {
    if (!media_ || !valid(days) || days.last - days.first >= Rows::MaxCpapDays) return;
    auto &m = *media_;
    if (m.wanted.first == days.first && m.wanted.last == days.last) return;
    m.wanted = days;
    m.stop_read();
}

void ReportOximetryArchive::returned_media(bool unchanged) {
    if (media_) media_->deep = !unchanged;
}

bool ReportOximetryArchive::resolve_month_clock(bool &worked) {
    auto &m = *media_;
    const bool disk = m.phase == Paged::Install;
    if (!m.resolving) {
        for (size_t i = 0; i < building_->size(); ++i) {
            if ((*building_)[i].csv_bytes) continue;
            ReportRingClockTable::resolve(month_->clock.get(), building_->edit(i));
        }
        if (!disk || building_->empty()) return true;
        m.resolving = true;
        m.resolve_group.clear();
        m.resolve_part = 0;
    }

    auto &s = *m.sources[m.cursor];
    auto group = s.groups.lower_bound(m.resolve_group);
    if (group == s.groups.end()) {
        m.resolving = false;
        return true;
    }
    if (m.resolve_part >= group->second.parts ||
        std::none_of(building_->begin(), building_->end(), [&](const auto &row) {
            return group->second.bounds.might_resolve(row);
        })) {
        if (++group == s.groups.end()) {
            m.resolving = false;
            return true;
        }
        m.resolve_group = group->first;
        m.resolve_part = 0;
        worked = true;
        return false;
    }
    using Load = StorageBoundedFileLoadState;
    if (m.basis.status().state == Load::Idle) {
        const auto path = basis_path(group->first, m.resolve_part);
        if (m.basis.start(path.c_str(), AC_STORAGE_PREPARED_READ_MAX_BYTES,
                files_->generation(), StorageReadLane::Maintenance) == OperationAdmission::Accepted) {
            worked = true;
            return false;
        }
    } else if (m.basis.status().active()) {
        worked = m.basis.poll();
        return false;
    } else if (m.basis.status().state == Load::Ready) {
        auto bytes = m.basis.take_completed();
        m.basis.reset();
        ReportRingClockTable part(s.name);
        uint64_t witness;
        uint32_t files;
        if (bytes && part.open(*bytes, witness, files)) {
            for (size_t i = 0; i < building_->size(); ++i)
                if (!(*building_)[i].csv_bytes) part.consider(building_->edit(i));
            ++m.resolve_part;
            worked = true;
            return false;
        }
    }
    release();
    worked = true;
    return false;
}

bool ReportOximetryArchive::poll_media(uint32_t now, const NightLookup &nights) {
    auto &m = *media_;
    if (retry_at_ && int32_t(now - retry_at_) < 0) return false;
    const auto retry = [&] {
        pending_.merge(m.work);
        release();
        forget_pages();
        retry_at_ = now + 10000;
        return true;
    };

    if (m.phase == Paged::Roots) {
        if (!m.writes.recovery_complete()) return false;
        if (!scan_ticket_.valid()) {
            if (!++generation_) ++generation_;
            const StorageScanRoot root{OximetryArchiveRoot, false};
            const auto sent = scan_->request_scan({&root, 1, true, 1});
            if (sent.accepted()) scan_ticket_ = sent.ticket;
            else if (sent.admission != OperationAdmission::Busy) return retry();
            return sent.accepted();
        }
        StorageScanCompletion result;
        if (!scan_->take_completion(scan_ticket_, result)) return false;
        scan_ticket_ = {};
        if (!result.snapshot || result.outcome.disposition != OperationDisposition::Succeeded) return retry();
        StorageScanEntryView e;
        for (size_t i = 0; result.snapshot->entry(i, e); ++i) {
            const std::string_view path(e.path);
            if (!e.directory || path.size() <= sizeof(OximetryArchiveRoot)) continue;
            const auto id = path.substr(sizeof(OximetryArchiveRoot));
            if (oximetry_source_valid(id))
                m.sources.emplace_back(std::allocate_shared<Source>(LargeAllocator<Source>(), id, *read_, m.writes));
        }
        m.identity = std::allocate_shared<OximetryDeviceIdentity>(LargeAllocator<OximetryDeviceIdentity>());
        for (auto &s : m.sources)
            s->reconcile = pending_.pending && (!*pending_.source || s->name == pending_.source);
        pending_ = {};
        m.phase = Paged::Mount;
        return true;
    }

    if (m.phase == Paged::Mount) {
        if (m.cursor == m.sources.size()) {
            m.collect_days();
            m.phase = Paged::Ready;
            m.cursor = 0;
            if (!published_) published_ = std::allocate_shared<Rows>(LargeAllocator<Rows>());
            return true;
        }
        auto &s = *m.sources[m.cursor];
        if (s.pages.state() == Page::State::Idle) {
            if (!s.pages.mount(s.name, std::max(uint32_t(1), generation_))) return retry();
            return true;
        }
        if (s.pages.state() == Page::State::Failed) return retry();
        if (s.pages.state() != Page::State::Ready) return s.pages.poll();

        if (!m.directory.read_committed(s.pages)) return retry();
        s.visible = {};
        s.physical = {};
        s.convert = {};
        s.live.clear();
        s.months.clear();
        s.ring_months = s.revision = 0;
        m.identity->forget(s.name.c_str(), OximetryDeviceIdentity::Input::Live);
        m.year = 0;
        m.phase = Paged::Years;
        return true;
    }

    if (m.phase == Paged::Years) {
        auto &s = *m.sources[m.cursor];
        if (m.directory.state() == Page::State::Failed) return retry();
        if (m.directory.state() == Page::State::Year) return m.directory.poll();
        if (m.year) {
            const auto &year = *m.directory.selected_year();
            for (unsigned i = 0; i < year.months.size(); ++i) {
                const auto &month = year.months[i];
                if (month.version) s.accept(year.year, i + 1, month);
            }
        }
        m.year = m.directory.next_year(m.year);
        if (m.year) {
            if (!m.directory.select(m.year, 1)) return retry();
            return true;
        }
        m.directory.release();
        s.count_serials(*m.identity);
        if (m.basis.start(s.clock_head().c_str(), AC_STORAGE_PREPARED_READ_MAX_BYTES,
                generation_, StorageReadLane::Maintenance) != OperationAdmission::Accepted) return retry();
        m.phase = Paged::LoadBasis;
        return true;
    }

    if (m.phase == Paged::LoadBasis) {
        auto &s = *m.sources[m.cursor];
        if (m.basis.status().active()) return m.basis.poll();
        if (m.basis.status().state == StorageBoundedFileLoadState::Ready) {
            auto bytes = m.basis.take_completed();
            if (!bytes || !s.open_groups(*bytes)) s.reconcile = true;
        } else if (m.basis.status().state != StorageBoundedFileLoadState::Missing) return retry();
        m.basis.reset();
        s.refresh_identity(*m.identity);
        if (m.deep) s.verified = false;
        ++m.cursor;
        m.phase = Paged::Mount;
        return true;
    }

    if (m.visible && !covers(m.wanted) && !read_ticket_.valid() && !prepared_.valid() &&
        m.phase != Paged::Install) {
        if (!m.reading) {
            m.reading = std::allocate_shared<Rows>(LargeAllocator<Rows>());
            m.read_day = m.wanted.first;
        }
        if (m.read_source == m.sources.size()) {
            const auto prior = preparing_ ? preparing_ : published_;
            // Both views are bounded by the requested night. Retain the
            // verified manifest and any in-flight build for the same bytes.
            if (prior) {
                for (size_t i = 0; i < m.reading->size(); ++i) {
                    const auto &r = (*m.reading)[i];
                    const auto old = prior->find_slice(r.source, r.id, r.noon_s);
                    if (old == prior->end() || !old->same_track(r)) continue;
                    auto &next = m.reading->edit(i);
                    next.planes = old->planes;
                    next.invalid_tracks = old->invalid_tracks;
                    next.last_track_warning = old->last_track_warning;
                }
            }
            resolve_oximetry_devices(*m.reading, *m.identity);
            if (prior && m.reading->size() == prior->size() &&
                std::equal(prior->begin(), prior->end(), m.reading->begin(), [](const auto &a, const auto &b) {
                    return !strcmp(a.device, b.device) && ReportOximetryMonth::same_row(a, b) &&
                        a.planes == b.planes;
                })) {
                m.loaded = m.wanted;
                m.stop_read();
                return true;
            }
            if (prior && !prior->empty()) {
                auto merged = prior->fork();
                for (size_t i = merged->size(); i > 0; --i) {
                    const auto &r = (*merged)[i-1];
                    if (m.reading->find_slice(r.source, r.id, r.noon_s) == m.reading->end())
                        merged->erase_rows(i-1, i);
                }
                for (const auto &r : *m.reading) {
                    const auto old = merged->find_slice(r.source, r.id, r.noon_s);
                    if (old == merged->end() || !ReportOximetryMonth::same_row(*old, r) ||
                        strcmp(old->device, r.device) || old->planes != r.planes)
                        merged->insert_sorted(r);
                }
                m.reading = std::move(merged);
            }
            m.reading->index_recording_days();
            if (active_track_) {
                const auto it = m.reading->find_slice(active_track_->source, active_track_->id, active_track_->noon_s);
                if (it == m.reading->end() || !active_track_->same_track(*it)) {
                    signals_->reset();
                    active_track_.reset();
                }
            }
            preparing_.reset();
            published_ = std::move(m.reading);
            prepare_pending_ = !published_->empty();
            manifest_only_ = true;
            m.loaded = m.wanted;
            m.stop_read();
            return true;
        }
        auto &s = *m.sources[m.read_source];
        SleepDayId day;
        SleepDayId::from_epoch_days(m.read_day, day);
        const auto part = gather(m.reader, s, day, Reader::Scope::SleepDay, *m.reading);
        if (part == Read::Failed) return retry();
        if (part != Read::Done) return part == Read::Progress;
        if (++m.read_day > m.wanted.last) { ++m.read_source; m.read_day = m.wanted.first; }
        return true;
    }

    if (!m.export_request.preference.empty() && !m.exported && originals_ready()) {
        const auto step = m.poll_export();
        if (step == Read::Failed) return retry();
        return step != Read::Waiting;
    }

    if (m.phase == Paged::Ready) {
        if (m.paused && !pending_.pending) {
            m.walk = std::move(m.paused->listing);
            m.work = m.paused->work;
            m.cursor = m.paused->source;
            m.paused.reset();
            m.phase = Paged::Listing;
            return true;
        }
        if (offsets_dirty_ && !valid(m.offsets)) {
            m.reset_offsets();
            m.start_ms = offset_start_ms_;
            m.end_ms = offset_end_ms_;
            SleepDayId anchor;
            SleepDayId::from_epoch_days(0, anchor);
            m.offsets.first = m.start_ms == INT64_MIN ? INT32_MIN :
                Rows::read_days(anchor, m.start_ms, m.start_ms + 1).first;
            m.offsets.last = m.end_ms == INT64_MAX ? INT32_MAX :
                Rows::read_days(anchor, m.end_ms - 1, m.end_ms).last;
            offsets_dirty_ = false;
        }
        if (valid(m.offsets)) {
            if (m.offset_source == m.sources.size()) {
                m.reset_offsets();
                return true;
            }
            auto &s = *m.sources[m.offset_source];
            if (!m.offset_rows) {
                const auto next = s.visible.nearest(m.offset_date.valid() ?
                    m.offset_date.epoch_days() + 1 : m.offsets.first, true);
                if (!next.valid() || next.epoch_days() > m.offsets.last) {
                    ++m.offset_source;
                    m.offset_date = {};
                    return true;
                }
                m.offset_date = next;
                m.offset_rows = std::allocate_shared<Rows>(LargeAllocator<Rows>());
                m.offset_loaded = false;
                m.offset_row = 0;
            }
            if (!m.offset_loaded) {
                const auto part = gather(m.offset_reader, s, m.offset_date, Reader::Scope::SleepDay, *m.offset_rows);
                if (part == Read::Failed) return retry();
                if (part != Read::Done) return part == Read::Progress;
                m.offset_loaded = true;
            }
            using Update = ReportOximetryRecordingUpdate::State;
            if (m.offset_update.state() != Update::Idle) {
                if (m.offset_update.state() == Update::Failed) return retry();
                if (m.offset_update.state() != Update::Done) return m.offset_update.poll();
                m.offset_update.cancel();
                if (m.apply(s, (preparing_ ? preparing_ : published_).get())) retired_ = ++generation_;
                ++m.offset_row;
                return true;
            }
            if (m.offset_row == m.offset_rows->size()) {
                m.offset_rows.reset();
                return true;
            }
            const auto &r = (*m.offset_rows)[m.offset_row];
            if (r.csv_bytes || r.start_ms < r.noon_s * 1000 ||
                r.start_ms < m.start_ms || r.start_ms >= m.end_ms) {
                ++m.offset_row;
                return true;
            }
            int32_t offset;
            if (!ring_offset(r.start_ms, nights, offset)) return false;
            if (offset == r.offset_minutes) {
                ++m.offset_row;
                return true;
            }
            SleepDayId directory;
            char text[9]{};
            r.directory_day().copy(text, 8);
            if (!SleepDayId::from_yyyymmdd(text, directory)) return retry();
            if (!m.physical_rows) m.physical_rows = std::allocate_shared<Rows>(LargeAllocator<Rows>());
            const auto part = gather(m.offset_reader, s, directory, Reader::Scope::Directory, *m.physical_rows);
            if (part == Read::Failed) return retry();
            if (part != Read::Done) return part == Read::Progress;

            auto slices = std::allocate_shared<Rows>(LargeAllocator<Rows>());
            for (auto row : *m.physical_rows) if (row.key() == r.key()) {
                row.offset_minutes = offset;
                slices->push_back(row);
            }
            m.physical_rows.reset();
            if (slices->empty() || !m.offset_update.start(s.pages, m.ranges, r.id, slices)) return retry();
            return true;
        }
        if (!pending_.pending) {
            for (size_t i = 0; i < m.sources.size(); ++i) {
                auto &s = *m.sources[i];
                if (!s.reconcile) continue;
                m.cursor = i;
                m.work = ReportOximetryChange::published(true, s.name);
                s.start_verification(m.walk, m.deep);
                m.phase = Paged::Listing;
                s.reconcile = false;
                return true;
            }
        }
        if (!pending_.pending) {
            if (!csv_consumer_) return false;
            for (size_t i = 0; i < m.sources.size(); ++i) {
                auto &source = *m.sources[i];
                if (source.conversion_retry && int32_t(now - source.conversion_retry) < 0) continue;
                m.csv_day = source.convert.nearest(INT32_MAX, false);
                if (!m.csv_day.valid()) continue;
                m.cursor = i;
                m.csv_loaded = m.csv_confirmed = false;
                m.csv_page = std::allocate_shared<Rows>(LargeAllocator<Rows>());
                m.phase = Paged::Convert;
                return true;
            }
            return false;
        }
        m.work = std::exchange(pending_, {});
        const auto it = std::find_if(m.sources.begin(), m.sources.end(), [&](const auto &s) {
            return s->name == m.work.source;
        });
        if (it == m.sources.end()) {
            if (oximetry_source_valid(m.work.source)) {
                m.cursor = m.sources.size();
                auto source = std::allocate_shared<Source>(LargeAllocator<Source>(), m.work.source, *read_, m.writes);
                source->reconcile = true;
                m.sources.emplace_back(std::move(source));
                m.phase = Paged::Mount;
            } else {
                const auto wanted = m.wanted;
                forget_pages();
                m.wanted = wanted;
                pending_ = {true, true};
            }
            return true;
        }
        m.cursor = it - m.sources.begin();
        SleepDayId day;
        if (m.work.clock_file[0]) {
            auto clock = m.work;
            clock.directory_day[0] = 0;
            m.walk.start(clock);
            (*it)->watch_clocks(m.walk, true);
            m.clock_append = true;
        } else if (SleepDayId::from_yyyymmdd(m.work.directory_day, day)) {
            if (!m.walk.start_day(m.work.source, day)) return retry();
        } else {
            (*it)->start_verification(m.walk, m.deep);
        }
        m.phase = Paged::Listing;
        return true;
    }

    auto &s = *m.sources[m.cursor];
    if (m.phase == Paged::SaveBasis) {
        if (!m.clock_ticket.valid()) {
            const auto sent = m.writes.request_write(m.clock_write);
            if (sent.accepted()) m.clock_ticket = sent.ticket;
            else if (sent.admission != OperationAdmission::Busy) return retry();
            return sent.accepted();
        }
        StorageAtomicWriteCompletion done;
        if (!m.writes.take_completion(m.clock_ticket, done)) return false;
        m.clock_ticket = {};
        if (done.outcome.disposition != OperationDisposition::Succeeded ||
            done.bytes_written != m.clock_write.bytes->size()) return retry();
        m.clock_write = {};
        s.clock_changed = false;
        m.phase = Paged::Listing;
        return true;
    }
    if (m.phase == Paged::Convert) {
        int year;
        unsigned month, day;
        calendar_civil_from_days(m.csv_day.epoch_days(), year, month, day);
        if (!m.csv_loaded) {
            const auto part = gather(m.csv_reader, s, m.csv_day, Reader::Scope::Directory, *m.csv_page);
            if (part == Read::Failed) return retry();
            if (part != Read::Done) return part == Read::Progress;
            m.csv_loaded = true;
        }
        if (!m.csv_confirmed) {
            const auto result = csv_consumer_(m.csv_page);
            if (result == CsvDay::Pending) return false;
            m.csv_page.reset();
            if (result == CsvDay::Retry) {
                s.conversion_retry = now + 60000;
                m.phase = Paged::Ready;
                return true;
            }
            if (!s.pages.select(year, month)) return retry();
            m.csv_confirmed = true;
        }
        if (s.pages.state() == Page::State::Selected) {
            if (!s.pages.converted(day, s.pages.selected()->version)) return retry();
        } else if (s.pages.state() == Page::State::Staged) {
            if (!s.pages.commit()) return retry();
        } else if (s.pages.state() == Page::State::Ready) {
            for (const auto &change : s.pages.take_changes()) s.accept(change.year, change.month, change.ref);
            m.phase = Paged::Ready;
        } else if (s.pages.state() == Page::State::Failed) return retry();
        else return s.pages.poll();
        return true;
    }
    if (m.phase == Paged::Install) {
        if (month_) return poll_month(now, nights);
        if (month_result_ != MonthResult::Committed) return retry();
        if (m.apply(s, (preparing_ ? preparing_ : published_).get())) retired_ = ++generation_;
        if (!m.paused && !m.clock_append && !*m.work.directory_day && !*m.work.clock_file &&
            pending_.source[0] && (pending_.directory_day[0] || pending_.clock_file[0])) {
            m.paused.emplace(Paged::Paused{std::move(m.walk), m.work, m.cursor});
            m.phase = Paged::Ready;
            return true;
        }
        m.phase = Paged::Listing;
        return true;
    }

    using Load = StorageBoundedFileLoadState;
    if (m.cache_check) {
        if (m.basis.status().active()) return m.basis.poll();
        if (m.basis.status().state == Load::Ready) {
            auto bytes = m.basis.take_completed();
            uint64_t witness;
            uint32_t count;
            const bool decoded = bytes && m.part->open(*bytes, witness, count);
            auto &group = s.groups.at(m.walk.clock_group());
            if (decoded && m.walk.clock_part() < group.prior_parts) {
                m.prior_part = m.part;
                group.cached_witness += witness;
            }
            if (decoded && count <= past_ - index_ &&
                witness == clock_witness(*files_, index_, index_ + count)) {
                index_ += count;
            } else {
                m.part = std::allocate_shared<ReportRingClockTable>(LargeAllocator<ReportRingClockTable>(), s.name);
            }
        } else if (m.basis.status().state != Load::Missing) return retry();
        m.write_part = index_ != past_;
        m.basis.reset();
        m.cache_check = false;
        return true;
    }

    if (files_ && index_ < past_) {
        const auto worked = read_entry(now);
        // read_entry releases the private batch on I/O failure. A partial
        // clock observation set must never replace the committed evidence.
        return files_ ? worked : retry();
    }
    if (m.part) {
        const auto &path = m.walk.clock_group();
        auto &g = s.groups.try_emplace(path, s.name).first->second;
        if (!m.part_observed) {
            ReportCalendarDays listed;
            int64_t first = INT64_MAX;
            const bool prefix = m.prior_part == m.part;
            if (!staged_clocks_.empty()) {
                auto &added = *staged_clocks_.front();
                if (prefix) {
                    added.listed_days(listed);
                    first = added.earliest();
                }
                m.part->append(added);
                staged_clocks_.clear();
            }
            if (!m.prior_part) {
                m.part->listed_days(listed);
                first = m.part->earliest();
            } else if (!prefix) first = m.part->changed_projection(*m.prior_part, listed);
            m.prior_part.reset();
            for (auto day = listed.nearest(INT32_MIN, true); day.valid();
                 day = listed.nearest(day.epoch_days() + 1, true))
                if (s.physical.contains(day)) m.clock_days.set(day, true);
            if (first != INT64_MAX) for (const auto &[month, ref] : s.months) {
                if (ref.latest_unlisted < first) continue;
                for (auto bits = ref.unlisted_days; bits; bits &= bits-1) {
                    SleepDayId day;
                    if (SleepDayId::from_epoch_days(month + __builtin_ctz(bits), day))
                        m.clock_days.set(day, true);
                }
            }
            m.part_observed = true;
        }
        if (m.write_part) {
            if (!m.clock_ticket.valid()) {
                if (!m.clock_write.bytes) {
                    m.clock_write.bytes = m.part->encode(m.part_witness, past_ - m.part_start);
                    if (!m.clock_write.bytes) return retry();
                    m.clock_write.path = basis_path(path, m.walk.clock_part());
                    m.clock_write.generation = files_->generation();
                }
                const auto sent = m.writes.request_write(m.clock_write);
                if (sent.accepted()) m.clock_ticket = sent.ticket;
                else if (sent.admission != OperationAdmission::Busy) return retry();
                return sent.accepted();
            }
            StorageAtomicWriteCompletion done;
            if (!m.writes.take_completion(m.clock_ticket, done)) return false;
            m.clock_ticket = {};
            if (done.outcome.disposition != OperationDisposition::Succeeded ||
                done.bytes_written != m.clock_write.bytes->size()) return retry();
            m.clock_write = {};
            m.write_part = false;
        }
        g.parts = m.walk.clock_part() + 1;
        g.bounds.include(m.part->bounds());
        g.identity.add_identity(*m.part);
        m.part.reset();
    }
    files_.reset();
    using Result = ReportOximetryListing::Result;
    switch (m.walk.next(*scan_, std::max(uint32_t(1), generation_), scan_ticket_, files_, index_, past_)) {
    case Result::Busy: return false;
    case Result::Progress: return true;
    case Result::Failed: return retry();
    case Result::ClocksVerified:
        for (auto &[path, group] : s.groups) if (group.prior_parts) {
            if (group.prior_parts > group.parts || group.prior_witness != group.cached_witness) {
                s.replaced.include(group.prior_bounds);
                s.replaced.include(group.bounds);
            }
            group.prior_parts = 0;
        }
        if (!m.clock_append) {
            for (auto it = s.groups.begin(); it != s.groups.end();) {
                if (it->second.seen) { ++it; continue; }
                s.replaced.include(it->second.bounds);
                it = s.groups.erase(it);
                s.clock_changed = true;
            }
        }
        s.refresh_identity(*m.identity);
        if (s.clock_changed) {
            m.refresh_view_identity(s, (preparing_ ? preparing_ : published_).get());
            m.reset_export();
            if (s.replaced.latest) {
                for (const auto &[first, ref] : s.months) {
                    for (auto bits = ref.ring_days; bits; bits &= bits-1) {
                        const auto i = __builtin_ctz(bits);
                        SleepDayId date;
                        if (!SleepDayId::from_epoch_days(first+i, date)) return retry();
                        char name[9]{};
                        date.format_yyyymmdd(name, sizeof(name));
                        const uint64_t id = strtoul(name, nullptr, 10) * UINT64_C(1000000);
                        if ((s.replaced.first_id <= id+235959 && s.replaced.last_id >= id) ||
                            (ref.unlisted_days & (uint32_t(1) << i))) m.clock_days.set(date, true);
                    }
                }
            }
            for (auto d = m.clock_days.nearest(INT32_MIN, true); d.valid();
                 d = m.clock_days.nearest(d.epoch_days()+1, true))
                s.corrections[s.month_of(d)] = s.clock_input ? s.clock_input : 1;
            if (!m.clock_append) m.clock_days = {}; // The source walk visits these months next.
            if (!m.save_basis(s, generation_)) return retry();
        }
        return true;
    case Result::End: {
        if (!s.verified && !*m.work.directory_day && !*m.work.clock_file) {
            s.verified = true;
            if (!m.save_basis(s, generation_)) return retry();
            return true;
        }
        if (m.clock_append) {
            SleepDayId changed;
            if (SleepDayId::from_yyyymmdd(m.work.directory_day, changed))
                m.clock_days.set(changed, true);
            m.clock_append = false;
        }
        const auto day = m.clock_days.nearest(INT32_MAX, false);
        if (day.valid()) {
            m.clock_days.set(day, false);
            if (!m.walk.start_day(s.name, day)) return retry();
            return true;
        }
        m.collect_days();
        m.phase = Paged::Ready;
        return true;
    }
    case Result::Batch:
        if (m.walk.completed_month().files()) {
            if (!start_month(s.pages, m.writes, m.ranges, m.walk.completed_month(),
                             s.evidence(m.walk.completed_month().date()), s.clock, m.identity)) return retry();
            m.phase = Paged::Install;
        } else {
            if (index_ != past_) {
                m.part_start = index_;
                m.prior_part.reset();
                m.part_observed = false;
                m.part_witness = clock_witness(*files_, index_, past_);
                m.part = std::allocate_shared<ReportRingClockTable>(LargeAllocator<ReportRingClockTable>(), s.name);
                const auto path = basis_path(m.walk.clock_group(), m.walk.clock_part());
                if (m.basis.start(path.c_str(), AC_STORAGE_PREPARED_READ_MAX_BYTES, files_->generation(),
                        StorageReadLane::Maintenance) != OperationAdmission::Accepted) return retry();
                m.cache_check = true;
            }
        }
        return true;
    }
    return false;
}

}  // namespace aircannect
