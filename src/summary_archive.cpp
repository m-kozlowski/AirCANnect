#include "summary_archive.h"
#include "summary_archive_index.h"
#include "calendar_utils.h"

#include <ArduinoJson.h>
#include <algorithm>
#include <array>
#include <cstring>
#include <map>
#include <new>
#include <optional>

#ifdef ARDUINO
#include "debug_log.h"
#include <mbedtls/sha256.h>
#else
#include <openssl/sha.h>
#endif

#include "hex_util.h"
#include "large_allocator.h"
#include "large_json_allocator.h"
#include "little_endian.h"
#include "memory_manager.h"
#include "report_proto.h"
#include "report_spool_types.h"
#include "storage_bounded_file_loader.h"
#include "string_util.h"

namespace aircannect {
namespace {

using Digest = std::array<uint8_t, 32>;
template <typename K, typename V>
using ArchiveMap = std::map<K, V, std::less<K>,
    LargeAllocator<std::pair<const K, V>>>;
using DayMap = ArchiveMap<int32_t, Digest>;
struct Blob {
    uint64_t offset = 0;
    uint32_t size = 0;
    uint32_t frame = 0;
};
using BlobMap = ArchiveMap<Digest, Blob>;

SummaryArchive::VisitResult read_indexed_day(SummaryArchive::Cursor &, const SummaryIndexedRecord &,
    const std::string &, const std::string &, const SummaryIndexCheckpoint &, uint32_t, int32_t);

constexpr size_t HEADER = 32;
constexpr size_t HEAD = 24;
constexpr size_t SEGMENT_HEAD = HEAD + AC_STORAGE_ERROR_MAX;
constexpr size_t CHUNK = 16384;
constexpr size_t MAX_FRAME = AC_REPORT_MAX_PAYLOAD_BYTES * 2;
constexpr char FRAME_MAGIC[] = "ACSUM001";
constexpr char HEAD_MAGIC[] = "ACSUMHD1";
constexpr char SEGMENT_HEAD_MAGIC[] = "ACSUMHD2";

bool frame_header(const uint8_t *p, uint64_t remaining, size_t &size, size_t &raw) {
    size = LittleEndian::get_le32(p + 8);
    raw = LittleEndian::get_le32(p + 12);
    return !memcmp(p, FRAME_MAGIC, 8) && size >= HEADER && size <= MAX_FRAME &&
        size <= remaining && raw <= size - HEADER &&
        LittleEndian::get_le32(p + 16) == size - HEADER - raw &&
        LittleEndian::get_le32(p + 20) == 0;
}

Digest digest(const void *data, size_t length) {
    Digest out{};
#ifdef ARDUINO
    mbedtls_sha256(static_cast<const uint8_t *>(data), length, out.data(), 0);
#else
    SHA256(static_cast<const unsigned char *>(data), length, out.data());
#endif
    return out;
}

std::string hex(const Digest &value) {
    char text[65];
    hex_encode(value.data(), value.size(), text, sizeof(text), HexCase::Lower);
    return text;
}

bool decode_digest(JsonVariantConst value, Digest &out) {
    const char *text = value.as<const char *>();
    size_t length = 0;
    return text && strlen(text) == 64 &&
        hex_decode(text, 64, out.data(), out.size(), length) && length == out.size();
}

const char *metadata_error(const JsonDocument &doc, const std::string &serial, uint64_t base) {
    const unsigned format = doc["format"] | 1U;
    if ((!doc["format"].isNull() && !doc["format"].is<unsigned>()) || (format != 1 && format != 2))
        return "summary_archive_format_unsupported";

    if (doc["device"] != serial.c_str() || !doc["base"].is<uint64_t>() ||
        doc["base"].as<uint64_t>() != base || !doc["new"].is<JsonArrayConst>() ||
        !doc["put"].is<JsonArrayConst>()) return "summary_archive_metadata_invalid";
    return (format == 1 ? doc["remove"] : doc["days"]).is<JsonArrayConst>()
        ? nullptr : "summary_archive_metadata_invalid";
}

bool blob_entry(JsonArrayConst item, size_t raw_size, Digest &key) {
    const size_t offset = item[1].as<size_t>();
    return item.size() == 3 && decode_digest(item[0], key) && item[1].is<uint32_t>() &&
        item[2].is<uint32_t>() && offset <= raw_size && item[2].as<uint32_t>() <= raw_size-offset;
}

bool mapping_digest(const DayMap &mapping, Digest &out) {
    ReportSpoolBuffer bytes;
    constexpr size_t ROW_SIZE = 36;
    if (mapping.size() > bytes.max_size() / ROW_SIZE) return false;
    if (!bytes.reserve_capacity(mapping.size() * ROW_SIZE)) throw std::bad_alloc();

    for (const auto &entry : mapping) {
        uint8_t row[ROW_SIZE];
        LittleEndian::put_le32(row, static_cast<uint32_t>(entry.first));
        memcpy(row + 4, entry.second.data(), entry.second.size());
        if (!bytes.append(row, sizeof(row))) throw std::bad_alloc();
    }
    out = digest(bytes.data(), bytes.size());
    return true;
}

void encode_clock(JsonObject target, const SummaryClockObservation &clock) {
    target["utc_ms"] = clock.utc_ms;
    target["uptime_ms"] = clock.uptime_ms;
    target["utc_valid"] = clock.utc_valid;
    target["ntp_synced"] = clock.ntp_synced;
    target["clock_source"] = clock.clock_source;
    target["timezone"] = clock.timezone;
    target["timezone_offset_valid"] = clock.timezone_offset_valid;
    target["timezone_offset_min"] = clock.timezone_offset_min;
    target["device_time"] = clock.device_time;
    target["device_sample_age_ms"] = clock.device_sample_age_ms;
    target["device_offset_valid"] = clock.device_offset_valid;
    target["device_minus_utc_ms"] = clock.device_minus_utc_ms;
    target["device_timezone_valid"] = clock.device_timezone_valid;
    target["device_timezone_min"] = clock.device_timezone_min;
}

}  // namespace

struct SummaryArchive::Impl {
    enum class Phase {
        Idle, Discover, Head, CheckNew, Initialize, MountIndex, ResetIndex, Header, Body, UpdateIndex,
        SeekFrame, LoadDays, Prepare, Write, Commit, Failed
    };

    StorageReadPort *read = nullptr;
    StorageRangeWritePort *range = nullptr;
    StorageAtomicWritePort *atomic = nullptr;
    StorageScanPort *scan = nullptr;
    StorageBoundedFileLoader head_loader;
    SummaryIndexPages pages;
    using IndexResult = SummaryIndexPages::Result;
    uint32_t index_revision = 0;
    uint64_t saved_cursor = 0, saved_sequence = 0;
    bool checking_tip = false;
    BlobMap searching;
    ArchiveMap<int32_t, SummaryIndexedRecord> updates;
    int32_t next_page_day = 0;
    bool staging = false;
    uint32_t last_frame = 0;
    bool repair_index = false;
    uint32_t repair_part = 0;
    ArchiveMap<uint32_t, SummaryIndexCheckpoint> parts;
    uint64_t seek_at = 0;
    uint64_t confirmed_end = 0, confirmed_sequence = 0;
    bool gap = false, finish_part = false, short_journal = false;
    char damage[AC_STORAGE_ERROR_MAX] = {};
    OperationTicket ticket;
    StoragePreparedRead prepared;
    size_t prepared_used = 0;
    size_t requested_bytes = 0;
    Phase phase = Phase::Idle;
    SummaryArchiveStatus status;
    ArchiveMap<std::string, const char *> blocked;

    // At most one targeted verification publishes a negative result at a time.
    // Re-select the row after any in-flight observation has finished.
    struct Damage {
        int32_t day;
        Cursor::Location copy;
        enum Step { Select, Stage, Commit } step = Select;
        std::shared_ptr<SummaryIndexPages> editor;
        bool write_failed = false;
    };
    std::optional<Damage> suspect;
    // If a second bad copy displaces an unpersisted marker, verify matching
    // incoming days in that bucket. A collision costs a read, not a rewrite.
    uint32_t verify_buckets = 0;
    std::shared_ptr<Cursor> verify_cursor;

    void note_damage(int32_t day, Cursor::Location copy) {
        if (suspect) verify_buckets |= 1u << (unsigned(suspect->day) % 32);
        suspect.emplace(Damage{day, copy, Damage::Select, {}, false});
        ++status.damaged_records;
#ifdef ARDUINO
        char date[9]{};
        SleepDayId id;
        SleepDayId::from_epoch_days(day, id);
        id.format_yyyymmdd(date, sizeof(date));
        Log::logf(CAT_REPORT, LOG_WARN,
            "Summary archive damaged day=%s segment=%lu offset=%lu; awaiting a fresh copy\n",
            date, static_cast<unsigned long>(copy.segment), static_cast<unsigned long>(copy.record.offset));
#endif
    }

    bool mark_damage() try {
        if (!suspect || suspect->write_failed || status.active || !loaded) return false;
        auto &bad = *suspect;
        const auto part = parts.find(bad.copy.segment);
        if (part == parts.end()) { suspect.reset(); return true; }
        const auto &cp = part->first == segment ? pages.checkpoint() : part->second;
        if (!bad.editor) {
            bad.editor = std::allocate_shared<SummaryIndexPages>(LargeAllocator<SummaryIndexPages>());
            bad.editor->begin(*read, *atomic);
            bad.editor->bind(part_path(part->first) + ".index", cp, generation);
        }

        IndexResult result;
        if (bad.step == Damage::Select) {
            int year;
            unsigned month, day;
            calendar_civil_from_days(bad.day, year, month, day);
            result = bad.editor->select(year, month);
            if (result == IndexResult::Ready) {
                const auto *r = bad.editor->get(day);
                const auto &copy = bad.copy.record;
                if (!r || r->length != copy.length || r->offset != copy.offset ||
                    r->digest != copy.digest || r->put_frame != copy.put_frame || r->frame != copy.frame) {
                    suspect.reset();
                    return true;
                }
                auto marked = copy;
                marked.length = 0; // A raw record cannot be empty. Keep the day present but unavailable.
                bad.editor->put(day, marked);
                bad.step = Damage::Stage;
                return true;
            }
        } else if (bad.step == Damage::Stage) {
            result = bad.editor->stage();
            if (result == IndexResult::Ready) { bad.step = Damage::Commit; return true; }
        } else {
            result = bad.editor->commit(cp.sequence, cp.end, cp.last_frame, cp.incomplete);
            if (result == IndexResult::Ready) {
                part->second = bad.editor->checkpoint();
                if (part->first == segment) pages.bind(path + ".index", part->second, generation);
                ++index_revision;
                suspect.reset();
                return true;
            }
        }

        if (result == IndexResult::Waiting) return false;
        // Keep the rejection in RAM. A new response can repair the day
        // even when we could not publish the derived marker.
        bad.editor.reset();
        bad.write_failed = true;
        return true;
    } catch (const std::bad_alloc &) {
        suspect->editor.reset();
        suspect->write_failed = true;
        return true;
    }

    SummaryObservation observation;
    std::string serial;
    std::string base_path;
    std::string path;
    uint32_t segment = 0;
    char recovery_reason[AC_STORAGE_ERROR_MAX] = {};

    DayMap known_days;
    // Pending response until its head commits.
    DayMap next;
    struct Slice { int32_t day; uint32_t offset, length; };
    std::vector<Slice, LargeAllocator<Slice>> slices;
    BlobMap blobs;
    BlobMap added;
    uint64_t end = 0;
    uint64_t sequence = 0;
    uint64_t cursor = 0;
    uint64_t replay_sequence = 0;
    bool loaded = false;

    uint32_t generation = 0;
    size_t frame_size = 0;
    size_t raw_size = 0;
    size_t progress = 0;
    ReportSpoolBuffer input;
    std::shared_ptr<const LargeByteBuffer> output;

    Impl() { input.set_max_size(MAX_FRAME); }

    ~Impl() { cancel(); }

    void cancel() {
        ++index_revision;
        verify_cursor.reset();
        pages.reset();
        head_loader.reset();
        if (prepared.valid()) read->release_prepared(prepared);
        prepared = {};
        prepared_used = 0;
        if (ticket.valid()) {
            if (phase == Phase::Discover) scan->abandon(ticket);
            else if (phase == Phase::Write) range->abandon(ticket);
            else if (phase == Phase::Commit || phase == Phase::Initialize) atomic->abandon(ticket);
            else read->abandon(ticket);
        }
        ticket = {};
        if (read && (phase == Phase::Header || phase == Phase::Body)) read->release_handle();
    }

    bool fail(const char *error, SummaryArchiveFailure scope = SummaryArchiveFailure::Retryable) {
        if (scope == SummaryArchiveFailure::Archive)
            status.last_block_reason = blocked.emplace(serial, error).first->second;
        status.failure = scope;
        status.blocked_archives = blocked.size();
        copy_cstr(status.error, sizeof(status.error), error);
        cancel();
        status.active = false;
        phase = Phase::Failed;
        loaded = false;
        observation = {};
        output.reset();
        input.clear();
        next.clear();
        added.clear();
        return true;
    }

    void forget() {
        cancel();
        phase = Phase::Idle;
        status.active = false;
        loaded = false;
        observation = {};
        input.clear();
        output.reset();
        known_days.clear();
        updates.clear();
        searching.clear();
        saved_cursor = saved_sequence = 0;
        next_page_day = 0;
        staging = checking_tip = false;
        next.clear();
        decltype(slices){}.swap(slices);
        blobs.clear();
        added.clear();
    }

    std::string part_path(uint32_t number) const {
        return number ? base_path + "." + std::to_string(number) : base_path;
    }

    void enter_part(uint32_t number) {
        auto current = std::move(observation);
        forget();
        observation = std::move(current);
        gap = finish_part = short_journal = false;
        damage[0] = 0;
        status.active = true;
        sequence = end = cursor = replay_sequence = 0;
        confirmed_end = confirmed_sequence = 0;
        segment = number;
        path = part_path(number);
        status.segment = segment;
        status.sequence = status.committed_bytes = status.records = 0;
        phase = Phase::Head;
    }

    bool await_new_observation(const char *reason) {
        // Index recovery cannot create a journal or a continuation without source bytes.
        forget();
        copy_cstr(status.recovery_reason, sizeof(status.recovery_reason), reason);
        return true;
    }

    bool next_part(const char *reason) {
        auto &part = parts[segment];
        part = pages.checkpoint();
        part.incomplete |= gap;
        const auto following = parts.upper_bound(segment);
        if (following != parts.end()) {
            enter_part(following->first);
            return true;
        }
        if (status.committed && reason) return await_new_observation(reason);
        if (!reason || observation.device_serial.empty()) return fail("summary_archive_no_observation");
        if (segment == UINT32_MAX) return fail("summary_archive_segment_limit", SummaryArchiveFailure::Archive);
        copy_cstr(recovery_reason, sizeof(recovery_reason), reason);
        parts.try_emplace(segment + 1);
        enter_part(segment + 1);
        copy_cstr(status.recovery_reason, sizeof(status.recovery_reason), recovery_reason);
        return true;
    }

    void record_gap(const char *reason) {
#ifdef ARDUINO
        if (!gap) Log::logf(CAT_REPORT, LOG_WARN,
            "Summary archive damaged segment=%lu offset=%llu reason=%s\n",
            static_cast<unsigned long>(segment), static_cast<unsigned long long>(cursor), reason);
#else
        (void)reason;
#endif
        gap = true;
    }

    bool close_damaged_part(const char *reason) {
        record_gap(reason);
        if (!updates.empty() && cursor && !saved_cursor) {
            cursor = confirmed_end;
            replay_sequence = confirmed_sequence;
            if (reason != damage) copy_cstr(damage, sizeof(damage), reason);
            finish_part = true;
            phase = Phase::UpdateIndex;
            return true;
        }
        return next_part(reason);
    }

    bool continue_segment(const char *reason) {
        // A checkpoint is derived. Confirm the damage from a journal boundary
        // obtained from the source, not from a possibly incorrect page offset.
        if (checking_tip) return rebuild_index();
        if ((phase == Phase::Header || phase == Phase::Body) &&
            strcmp(reason, "summary_archive_journal_truncated") && cursor < end) {
            record_gap(reason);
            copy_cstr(damage, sizeof(damage), reason);
            seek_at = cursor + 1;
            rewind_reader(cursor, replay_sequence);
            read->release_handle();
            blobs.clear();
            if (!saved_cursor) searching.clear();
            phase = Phase::SeekFrame;
            return true;
        }
        return close_damaged_part(reason);
    }

    bool seek_frame() {
        const uint64_t limit = saved_cursor ? saved_cursor : end;
        if (seek_at >= limit || limit - seek_at < HEADER) {
            if (saved_cursor) {
                rewind_reader(saved_cursor, saved_sequence);
                saved_cursor = saved_sequence = 0;
                searching.clear();
                return continue_segment("summary_archive_reference_invalid");
            }
            return close_damaged_part(damage);
        }
        const size_t count = std::min<uint64_t>(CHUNK, limit - seek_at);
        if (head_loader.status().state == StorageBoundedFileLoadState::Idle &&
            head_loader.start((path+".journal").c_str(), count, generation,
                              StorageReadLane::Maintenance, false, seek_at) != OperationAdmission::Accepted)
            return fail("summary_archive_seek_rejected");
        const bool worked = head_loader.poll();
        if (head_loader.status().active()) return worked;
        auto block = head_loader.take_completed();
        if (!block || block->size() != count) return fail("summary_archive_seek_failed");
        for (size_t i=0; i+HEADER<=count; ++i) {
            const auto *p = block->data()+i;
            if (*p != FRAME_MAGIC[0]) continue;
            size_t size, raw;
            const auto seq = LittleEndian::get_le64(p+24);
            if (seq <= (saved_cursor ? replay_sequence : confirmed_sequence) || seq > sequence ||
                !frame_header(p, limit-seek_at-i, size, raw)) continue;
            rewind_reader(seek_at+i, seq-1);
            return true;
        }
        seek_at += count-HEADER+1;
        return true;
    }

    bool discover() {
        if (!ticket.valid()) {
            const StorageScanRoot root{SUMMARY_ARCHIVE_ROOT, false};
            const StorageScanCommand command{&root, 1, false, generation};
            const auto submitted = scan->request_scan(command);
            if (submitted.admission == OperationAdmission::Busy) return false;
            if (!submitted.accepted()) return fail("summary_archive_scan_rejected");
            ticket = submitted.ticket;
            return true;
        }

        StorageScanCompletion completion;
        if (!scan->take_completion(ticket, completion)) return false;
        ticket = {};
        if (completion.outcome.disposition != OperationDisposition::Succeeded || !completion.snapshot)
            return fail("summary_archive_scan_failed");

        const std::string prefix = base_path + ".";
        parts.clear();
        for (size_t i = 0; i < completion.snapshot->size(); ++i) {
            StorageScanEntryView entry;
            if (!completion.snapshot->entry(i, entry) || entry.directory) continue;
            const std::string name = entry.path;
            if (name.compare(0, prefix.size(), prefix) != 0) continue;
            const auto dot = name.rfind('.');
            const auto extension = name.substr(dot);
            if (extension != ".head" && extension != ".journal") continue;
            if (dot == base_path.size()) {
                parts.try_emplace(0);
                continue;
            }
            if (dot < prefix.size()) continue;

            const auto number = name.substr(prefix.size(), dot - prefix.size());
            uint32_t candidate = 0;
            if (parse_uint32_decimal(number.c_str(), candidate) &&
                number == std::to_string(candidate)) parts.try_emplace(candidate);
        }

        if (parts.empty()) parts.try_emplace(0);
        enter_part(parts.begin()->first);
        return true;
    }

    bool start(const SummaryObservation &value, bool index_only = false) {
        if (!read || status.active || (!index_only && !value.payload && !value.empty_payload) ||
            value.device_serial.empty()) return false;
        if (blocked.count(value.device_serial)) return false;
        if (value.payload && value.payload->size() > AC_REPORT_MAX_PAYLOAD_BYTES) return false;

        if (!loaded || serial != value.device_serial) {
            if (serial != value.device_serial) {
                repair_index = false;
                suspect.reset();
                verify_buckets = 0;
            }
            forget();
            serial = value.device_serial;
            base_path = std::string(SUMMARY_ARCHIVE_ROOT) + "/" + hex(digest(serial.data(), serial.size()));
            segment = 0;
            recovery_reason[0] = '\0';
            sequence = end = cursor = replay_sequence = 0;
        }

        observation = value;
        const size_t records = loaded ? status.records : 0;
        const auto damaged = status.damaged_records;
        const auto last_block = status.last_block_reason;
        status = {};
        status.last_block_reason = last_block;
        status.committed = index_only;
        status.blocked_archives = blocked.size();
        status.damaged_records = damaged;
        status.active = true;
        status.reason = observation.reason;
        status.from_ms = observation.from_ms;
        status.sequence = sequence;
        status.committed_bytes = end;
        status.records = records;
        status.segment = segment;
        copy_cstr(status.recovery_reason, sizeof(status.recovery_reason), recovery_reason);
        if (++generation == 0) ++generation;
        phase = loaded ? Phase::LoadDays : Phase::Discover;
        return true;
    }

    bool load_head() {
        const size_t head_size = segment ? SEGMENT_HEAD : HEAD;
        if (head_loader.status().state == StorageBoundedFileLoadState::Idle) {
            if (head_loader.start((path + ".head").c_str(), head_size, generation,
                                  StorageReadLane::Maintenance) != OperationAdmission::Accepted) return false;
        }
        const bool worked = head_loader.poll();
        if (head_loader.status().active()) return worked;
        const auto state = head_loader.status().state;
        if (state == StorageBoundedFileLoadState::Missing) {
            head_loader.reset();
            phase = Phase::CheckNew;
            return true;
        }
        if (state != StorageBoundedFileLoadState::Ready) {
            if (strcmp(head_loader.status().error, "storage_file_size_invalid") == 0)
                return continue_segment("summary_archive_head_invalid");
            return fail(head_loader.status().error);
        }

        const auto file_size = head_loader.status().file_size;
        auto bytes = head_loader.take_completed();
        head_loader.reset();
        if (!bytes) return fail("summary_archive_memory");
        if (bytes->size() != head_size || file_size != head_size ||
            memcmp(bytes->data(), segment ? SEGMENT_HEAD_MAGIC : HEAD_MAGIC, 8))
            return continue_segment("summary_archive_head_invalid");

        if (segment) {
            const char *reason = reinterpret_cast<const char *>(bytes->data() + HEAD);
            if (!reason[0] || !memchr(reason, '\0', AC_STORAGE_ERROR_MAX))
                return continue_segment("summary_archive_head_invalid");
            copy_cstr(recovery_reason, sizeof(recovery_reason), reason);
            copy_cstr(status.recovery_reason, sizeof(status.recovery_reason), reason);
        }

        end = LittleEndian::get_le64(bytes->data() + 8);
        sequence = LittleEndian::get_le64(bytes->data() + 16);
        if ((end == 0) != (sequence == 0) || end > UINT32_MAX || (end && end < HEADER))
            return continue_segment("summary_archive_head_invalid");
        pages.bind(path + ".index", {}, generation);
        phase = Phase::MountIndex;
        return true;
    }

    bool mount_index() {
        const auto result = pages.mount();
        if (result == IndexResult::Waiting) return false;
        if (result == IndexResult::Unavailable) return fail("summary_index_unavailable");
        const auto cp = pages.checkpoint();
        gap = cp.incomplete;
        if ((repair_index && repair_part == segment) || result == IndexResult::Invalid || (cp.sequence &&
            (cp.sequence > sequence || cp.end > end || (cp.sequence == sequence && cp.end != end))))
            return rebuild_index();
        if (cp.sequence) {
            cursor = cp.last_frame;
            replay_sequence = cp.sequence - 1;
            checking_tip = true;
        }
        loaded = !end;
        if (loaded) caught_up();
        else phase = Phase::Header;
        return true;
    }

    bool rebuild_index() {
        auto current = std::move(observation);
        forget();
        status.active = true;
        observation = std::move(current);
        pages.bind(path + ".index", {}, generation);
        cursor = replay_sequence = 0;
        confirmed_end = confirmed_sequence = 0;
        gap = short_journal = finish_part = false;
        repair_index = true;
        repair_part = segment;
        phase = Phase::ResetIndex;
        return true;
    }

    bool reset_index() {
        // Invalidate the old selector durably before reusing any of its slots.
        const auto result = pages.commit(0, 0, 0);
        if (result == IndexResult::Waiting) return false;
        if (result != IndexResult::Ready) return fail("summary_index_checkpoint_failed");
        repair_index = false;
        if (end) phase = Phase::Header;
        else caught_up();
        return true;
    }

    void caught_up() {
        if (parts.upper_bound(segment) != parts.end()) {
            next_part(nullptr);
            return;
        }
        loaded = true;
        if (status.committed) {
            if (suspect) {
                suspect->write_failed = false;
                suspect->step = Damage::Select;
            }
            status.active = false;
            observation = {};
            phase = Phase::Idle;
        } else phase = Phase::LoadDays;
    }

    void rewind_reader(uint64_t position, uint64_t seq) {
        if (prepared.valid()) read->release_prepared(prepared);
        prepared = {};
        prepared_used = 0;
        input.clear();
        cursor = position;
        replay_sequence = seq;
        phase = Phase::Header;
    }

    bool check_new() {
        if (head_loader.status().state == StorageBoundedFileLoadState::Idle) {
            if (head_loader.start((path + ".journal").c_str(), 1, generation,
                                  StorageReadLane::Maintenance) != OperationAdmission::Accepted) return false;
        }
        const bool worked = head_loader.poll();
        if (head_loader.status().active()) return worked;
        const auto state = head_loader.status().state;
        if (state == StorageBoundedFileLoadState::Ready ||
            strcmp(head_loader.status().error, "storage_file_size_invalid") == 0)
            return continue_segment("summary_archive_missing_head");
        if (state != StorageBoundedFileLoadState::Missing) return fail(head_loader.status().error);
        if (parts.upper_bound(segment) != parts.end())
            return close_damaged_part("summary_archive_missing_head");

        head_loader.reset();
        if (status.committed) return await_new_observation("summary_archive_missing_head");
        phase = Phase::Initialize;
        return true;
    }

    bool read_part(size_t wanted) {
        if (!ticket.valid() && !prepared.valid()) {
            StorageReadCommand command;
            command.path = path + ".journal";
            command.offset = cursor + input.size() + (phase == Phase::Body ? raw_size : 0);
            command.length = std::min<uint64_t>(CHUNK, end - command.offset);
            command.generation = generation;
            command.lane = StorageReadLane::Maintenance;
            command.retain_handle = true;
            const auto submitted = read->request_read(command);
            if (submitted.admission == OperationAdmission::Busy) return false;
            if (!submitted.accepted()) return fail("summary_archive_read_rejected");
            requested_bytes = command.length;
            ticket = submitted.ticket;
            return true;
        }
        if (ticket.valid()) {
            StorageReadCompletion completion;
            if (!read->take_completion(ticket, completion)) return false;
            ticket = {};
            prepared = completion.prepared;
            prepared_used = 0;
            if (strcmp(completion.error, "read_not_found") == 0 ||
                strcmp(completion.error, "read_offset_out_of_range") == 0)
                return continue_segment("summary_archive_journal_truncated");
            if (completion.outcome.disposition == OperationDisposition::Succeeded && completion.file_size < end) {
                if (checking_tip) return rebuild_index();
                record_gap("summary_archive_journal_truncated");
                short_journal = true;
                end = completion.file_size;
                const uint64_t pos = cursor + input.size() + (phase == Phase::Body ? raw_size : 0);
                if (pos >= end || (phase == Phase::Header && end-cursor < HEADER))
                    return close_damaged_part("summary_archive_journal_truncated");
                requested_bytes = std::min<uint64_t>(requested_bytes, end-pos);
            }
            if (completion.outcome.disposition != OperationDisposition::Succeeded || !prepared.valid())
                return fail("summary_archive_read_failed");
            if (prepared.length != requested_bytes) return fail("summary_archive_read_short");
        }
        const auto view = read->view_prepared(prepared);
        if (view.state == PreparedByteReadState::Retry) return false;

        if (!view.valid() || view.length != requested_bytes || prepared_used > view.length)
            return fail("summary_archive_read_short");
        const size_t bytes = std::min(view.length - prepared_used, wanted - input.size());
        if (!input.append(view.data + prepared_used, bytes)) return fail("summary_archive_memory");
        prepared_used += bytes;
        if (prepared_used == view.length) {
            read->release_prepared(prepared);
            prepared = {};
        }
        return true;
    }

    bool replay() {
        if (phase == Phase::Header) {
            if (input.size() != HEADER) return read_part(HEADER);
            const auto *p = input.data();
            if (!frame_header(p, end - cursor, frame_size, raw_size) ||
                LittleEndian::get_le64(p + 24) != replay_sequence + 1)
                return continue_segment("summary_archive_frame_invalid");

            // The durable index already names each blob. Skip its payload,
            // including bytes already in the read-ahead buffer.
            if (prepared.valid()) {
                prepared_used += std::min(raw_size, prepared.length - prepared_used);
                if (prepared_used == prepared.length) {
                    read->release_prepared(prepared);
                    prepared = {};
                }
            }

            if (!input.reserve_capacity(frame_size - raw_size)) return fail("summary_archive_memory");

            phase = Phase::Body;
            return true;
        }
        if (input.size() != frame_size - raw_size) return read_part(frame_size - raw_size);

        LargeJsonAllocator allocator;
        JsonDocument doc(&allocator);
        const auto decoded = deserializeJson(doc, input.data() + HEADER, frame_size - HEADER - raw_size);
        if (decoded == DeserializationError::NoMemory) return fail("summary_archive_memory");
        if (decoded) return continue_segment("summary_archive_metadata_invalid");
        if (const auto *error = metadata_error(doc, serial, replay_sequence))
            return !strcmp(error, "summary_archive_format_unsupported")
                ? fail(error, SummaryArchiveFailure::Archive) : continue_segment(error);

        for (JsonArrayConst item : doc["new"].as<JsonArrayConst>()) {
            Digest key;
            const size_t offset = item[1].as<size_t>();
            const size_t size = item[2].as<size_t>();
            if (!blob_entry(item, raw_size, key))
                return continue_segment("summary_archive_record_invalid");
            Blob blob{cursor + HEADER + offset, static_cast<uint32_t>(size), static_cast<uint32_t>(cursor)};
            if (saved_cursor) {
                const auto it = searching.find(key);
                if (it != searching.end()) it->second = blob;
            } else blobs[key] = blob;
        }
        if (saved_cursor) {
            const auto next_pos = cursor + frame_size;
            if (std::all_of(searching.begin(), searching.end(), [](const auto &row) {
                    return row.second.offset != 0;
                })) {
                blobs.merge(searching);
                rewind_reader(saved_cursor, saved_sequence);
                saved_cursor = saved_sequence = 0;
            } else if (next_pos >= saved_cursor) return continue_segment("summary_archive_reference_invalid");
            else {
                ++replay_sequence;
                cursor = next_pos;
                input.clear();
                phase = Phase::Header;
            }
            return true;
        }
        ArchiveMap<int32_t, SummaryIndexedRecord> frame_updates;
        for (JsonArrayConst item : doc["put"].as<JsonArrayConst>()) {
            Digest key;
            if (item.size() != 2 || !item[0].is<int32_t>() || !decode_digest(item[1], key))
                return continue_segment("summary_archive_reference_invalid");

            const int32_t day = item[0].as<int32_t>();
            if (checking_tip) continue;
            auto blob = blobs.find(key);
            if (blob == blobs.end()) searching.try_emplace(key);
            else if (day >= 0) frame_updates[day] = {
                key, uint32_t(blob->second.offset), blob->second.size, blob->second.frame, uint32_t(cursor)};
        }
        // Legacy puts can reference any earlier frame, not just this day's
        // latest version. Resolve only the missing keys of this frame.
        if (!searching.empty()) {
            if (!cursor) return continue_segment("summary_archive_reference_invalid");
            saved_cursor = cursor;
            saved_sequence = replay_sequence;
            rewind_reader(0, 0);
            return true;
        }

        if (!short_journal && cursor+frame_size == end && replay_sequence+1 != sequence)
            return continue_segment("summary_archive_sequence_invalid");
        for (const auto &row : frame_updates) updates[row.first] = row.second;
        last_frame = cursor;
        cursor += frame_size;
        ++replay_sequence;
        confirmed_end = cursor;
        confirmed_sequence = replay_sequence;
        input.clear();
        if (checking_tip) {
            if (cursor != pages.checkpoint().end) return continue_segment("summary_archive_frame_invalid");
            checking_tip = false;
        }
        blobs.clear();
        if (cursor == end) {
            if (short_journal) return close_damaged_part("summary_archive_journal_truncated");
            read->release_handle();
            status.sequence = sequence;
            status.committed_bytes = end;
        } else if (end - cursor < HEADER) return continue_segment("summary_archive_truncated_header");
        const bool checkpoint_due = updates.size() >= 64 ||
            replay_sequence - pages.checkpoint().sequence >= 32 || cursor == end;
        if (checkpoint_due && replay_sequence != pages.checkpoint().sequence) phase = Phase::UpdateIndex;
        else if (cursor == end) caught_up();
        else phase = Phase::Header;
        return true;
    }

    bool update_index() {
        if (staging) {
            const auto result = pages.stage();
            if (result == IndexResult::Waiting) return false;
            if (result != IndexResult::Ready) return fail("summary_index_stage_failed");
            staging = false;
        }
        while (!updates.empty()) {
            int year;
            unsigned month, day;
            auto it = updates.begin();
            if (!calendar_civil_from_days(it->first, year, month, day) || year < 1 || year > 9999) {
                updates.erase(it);
                continue;
            }
            const auto result = pages.select(year, month);
            if (result == IndexResult::Waiting) return false;
            if (result == IndexResult::Invalid) return rebuild_index();
            if (result != IndexResult::Ready) return fail("summary_index_page_unavailable");
            const int32_t first = it->first - int32_t(day - 1);
            const int32_t cutoff = first + calendar_days_in_month(year, month);
            do {
                pages.put(it->first - first + 1, it->second);
                it = updates.erase(it);
            } while (it != updates.end() && it->first < cutoff);
            staging = true;
            return true;
        }
        const auto result = pages.commit(replay_sequence, cursor, last_frame, gap);
        if (result == IndexResult::Waiting) return false;
        if (result != IndexResult::Ready) return fail("summary_index_checkpoint_failed");
        ++index_revision;
        if (finish_part) return next_part(damage);
        if (cursor == end) caught_up();
        else phase = Phase::Header;
        return true;
    }

    void accept_record(const uint8_t *bytes, size_t length) {
        int32_t day = -static_cast<int32_t>(slices.size() + 1);
        struct Context { int32_t day = -1; size_t count = 0; } context;
        report_parse_summary_records(bytes, length,
            [](void *opaque, const ReportSummaryRecord &record) {
                auto &value = *static_cast<Context *>(opaque);
                ++value.count;
                report_summary_sleep_day_epoch_days(record, value.day);
                return true;
            }, &context, nullptr, 0);
        if (context.count == 1 && context.day >= 0 && !next.count(context.day)) day = context.day;
        next[day] = digest(bytes, length);
        slices.push_back({day, uint32_t(bytes - observation.payload->data()), uint32_t(length)});
    }

    bool load_days() {
        const auto &payload = observation.payload;
        if (slices.empty() && payload && payload->size()) {
            if (report_proto_all_length_fields(payload->data(), payload->size(), 2)) {
                size_t index = 0;
                ReportProtoField field;
                while (report_proto_next(payload->data(), payload->size(), index, field))
                    accept_record(field.data, field.len);
            } else accept_record(payload->data(), payload->size());
        }
        auto it = next.lower_bound(next_page_day);
        while (it != next.end()) {
            int year;
            unsigned month, day;
            if (calendar_civil_from_days(it->first, year, month, day) && year >= 1 && year <= 9999) {
                const auto result = pages.select(year, month);
                if (result == IndexResult::Waiting) return false;
                if (result == IndexResult::Invalid) return rebuild_index();
                if (result != IndexResult::Ready) return fail("summary_index_page_unavailable");
                if (const auto *row = pages.get(day); row && row->length) {
                    if (row->digest == it->second && (verify_buckets & (1u << (unsigned(it->first) % 32)))) {
                        if (!verify_cursor) {
                            verify_cursor = std::allocate_shared<Cursor>(LargeAllocator<Cursor>());
                            verify_cursor->reader.begin(*read);
                        }
                        const auto checked = read_indexed_day(*verify_cursor, *row, path + ".journal",
                            serial, pages.checkpoint(), generation, it->first);
                        if (checked == IndexResult::Waiting) return false;
                        verify_cursor.reset();
                        if (checked == IndexResult::Unavailable) return fail("summary_archive_read_failed");
                        if (checked == IndexResult::Ready) known_days[it->first] = row->digest;
                    } else known_days[it->first] = row->digest;
                }
            }
            ++it;
            if (it != next.end()) next_page_day = it->first;
        }
        next_page_day = 0;
        phase = Phase::Prepare;
        return true;
    }

    bool prepare() {
        LargeJsonAllocator allocator;
        JsonDocument doc(&allocator);
        doc["format"] = 2;
        doc["base"] = sequence;
        doc["segment"] = segment;
        if (segment && !sequence) doc["recovery_reason"] = recovery_reason;
        doc["device"] = serial;
        doc["firmware"] = observation.firmware;
        doc["device_firmware"] = observation.device_firmware;
        doc["boot_id"] = observation.boot_id;
        doc["reason"] = static_cast<unsigned>(observation.reason);
        doc["session_id"] = observation.session_id;
        doc["session_start"] = observation.session_start;
        doc["session_end"] = observation.session_end;
        doc["from_ms"] = observation.from_ms;
        encode_clock(doc["started"].to<JsonObject>(), observation.started);
        encode_clock(doc["finished"].to<JsonObject>(), observation.finished);
        auto additions = doc["new"].to<JsonArray>();
        auto changes = doc["put"].to<JsonArray>();
        auto days = doc["days"].to<JsonArray>();
        ReportSpoolBuffer raw;
        added.clear();
        for (const auto &slice : slices) {
            const auto day = slice.day;
            const auto length = slice.length;
            const auto *bytes = observation.payload->data() + slice.offset;
            const auto &key = next.at(day);
            const auto previous = known_days.find(day);
            const bool changed = previous == known_days.end() || previous->second != key ||
                (suspect && suspect->copy.segment == segment && suspect->day == day);
            if (changed && !added.count(key)) {
                const size_t offset = raw.size();
                if (!raw.append(bytes, length)) throw std::bad_alloc();
                added[key] = {end + HEADER + offset, static_cast<uint32_t>(length)};
                auto item = additions.add<JsonArray>();
                item.add(hex(key));
                item.add(offset);
                item.add(length);
            }

            if (changed) {
                if (day >= 0) {
                    const auto &blob = added.at(key);
                    updates[day] = {key, uint32_t(blob.offset), blob.size, uint32_t(end), uint32_t(end)};
                }
                auto item = changes.add<JsonArray>();
                item.add(day);
                item.add(hex(key));
                if (day >= 0) ++status.changed;
            }
        }
        decltype(slices){}.swap(slices);

        JsonArray span;
        int64_t previous_day = -2;
        for (auto day = next.lower_bound(0); day != next.end(); ++day) {
            if (day->first != previous_day + 1) {
                span = days.add<JsonArray>();
                span.add(day->first);
                span.add(day->first);
            } else {
                span[1] = day->first;
            }
            previous_day = day->first;
        }

        Digest mapping;
        if (!mapping_digest(next, mapping))
            return fail("summary_archive_mapping_limit", SummaryArchiveFailure::Observation);
        doc["mapping"] = hex(mapping);
        status.new_records = added.size();
        const size_t json_size = measureJson(doc);
        const size_t total = HEADER + raw.size() + json_size;
        if (doc.overflowed()) {
            if (allocator.allocation_failed()) return fail("summary_archive_memory");
            return fail("summary_archive_encode", SummaryArchiveFailure::Observation);
        }
        if (total > MAX_FRAME) return fail("summary_archive_frame_limit", SummaryArchiveFailure::Observation);
        if (end > UINT32_MAX - total) return fail("summary_archive_offset_limit", SummaryArchiveFailure::Archive);
        if (sequence == UINT64_MAX) return fail("summary_archive_sequence_limit", SummaryArchiveFailure::Archive);

        auto bytes = LargeByteBuffer::allocate(total);
        if (!bytes) return fail("summary_archive_memory");
        memset(bytes->data(), 0, HEADER);
        memcpy(bytes->data(), FRAME_MAGIC, 8);
        LittleEndian::put_le32(bytes->data() + 8, total);
        LittleEndian::put_le32(bytes->data() + 12, raw.size());
        LittleEndian::put_le32(bytes->data() + 16, json_size);
        LittleEndian::put_le64(bytes->data() + 24, sequence + 1);
        if (raw.size()) memcpy(bytes->data() + HEADER, raw.data(), raw.size());
        if (serializeJson(doc, bytes->data() + HEADER + raw.size(), json_size) != json_size)
            return fail("summary_archive_encode", SummaryArchiveFailure::Observation);

        output = LargeByteBuffer::freeze(std::move(bytes));
        // A newly closed session can need this response before its journal head is durable.
        if (observation.reason != SummaryFetchReason::PostTherapy) observation = {};
        progress = 0;
        phase = Phase::Write;
        return true;
    }

    bool write() {
        if (!ticket.valid()) {
            StorageRangeWriteCommand command;
            command.path = path + ".journal";
            command.offset = end + progress;
            command.bytes = LargeByteBuffer::slice(output, progress, std::min(CHUNK, output->size() - progress));
            command.generation = generation;
            const auto submitted = range->request_write(command);
            if (submitted.admission == OperationAdmission::Busy) return false;
            if (!submitted.accepted()) return fail("summary_archive_write_rejected");
            ticket = submitted.ticket;
            return true;
        }

        StorageRangeWriteCompletion completion;
        if (!range->take_completion(ticket, completion)) return false;
        ticket = {};
        const size_t expected = std::min(CHUNK, output->size() - progress);
        if (completion.outcome.disposition != OperationDisposition::Succeeded || completion.bytes_written != expected)
            return fail("summary_archive_write_failed");
        progress += expected;
        if (progress == output->size()) phase = Phase::Commit;
        return true;
    }

    bool commit() {
        const bool initialize = phase == Phase::Initialize;
        if (!ticket.valid()) {
            auto bytes = LargeByteBuffer::allocate(segment ? SEGMENT_HEAD : HEAD);
            if (!bytes) return fail("summary_archive_memory");
            memcpy(bytes->data(), segment ? SEGMENT_HEAD_MAGIC : HEAD_MAGIC, 8);
            if (segment) memcpy(bytes->data() + HEAD, recovery_reason, AC_STORAGE_ERROR_MAX);
            LittleEndian::put_le64(bytes->data() + 8, initialize ? 0 : end + output->size());
            LittleEndian::put_le64(bytes->data() + 16, initialize ? 0 : sequence + 1);
            StorageAtomicWriteCommand command;
            command.path = path + ".head";
            command.bytes = LargeByteBuffer::freeze(std::move(bytes));
            command.generation = generation;
            const auto submitted = atomic->request_write(command);
            if (submitted.admission == OperationAdmission::Busy) return false;
            if (!submitted.accepted()) return fail("summary_archive_commit_rejected");
            ticket = submitted.ticket;
            return true;
        }

        StorageAtomicWriteCompletion completion;
        if (!atomic->take_completion(ticket, completion)) return false;
        ticket = {};
        if (completion.outcome.disposition != OperationDisposition::Succeeded)
            return fail("summary_archive_commit_failed");

        if (initialize) {
            loaded = true;
            pages.bind(path + ".index", {}, generation);
            phase = Phase::LoadDays;
            return true;
        }

        last_frame = end;
        end += output->size();
        ++sequence;
        status.records = next.size();
        known_days.clear();
        added.clear();
        output.reset();
        status.sequence = sequence;
        status.committed_bytes = end;
        next.clear();
        status.committed = true;
        cursor = end;
        replay_sequence = sequence;
        phase = Phase::UpdateIndex;
        return true;
    }
};

SummaryArchive::SummaryArchive() {
    void *memory = Memory::alloc_large(sizeof(Impl), false);
    if (memory) impl_ = new (memory) Impl();
}

SummaryArchive::~SummaryArchive() {
    if (impl_) {
        impl_->~Impl();
        Memory::free(impl_);
    }
}

void SummaryArchive::begin(StorageReadPort &read, StorageRangeWritePort &range,
                           StorageAtomicWritePort &atomic, StorageScanPort &scan) {
    if (!impl_) return;
    impl_->read = &read;
    impl_->range = &range;
    impl_->atomic = &atomic;
    impl_->scan = &scan;
    impl_->head_loader.begin(read);
    impl_->pages.begin(read, atomic);
}

bool SummaryArchive::start(const SummaryObservation &observation) {
    if (!impl_) return false;

    try {
        if (impl_->suspect && impl_->suspect->editor) return false;
        return impl_->start(observation);
    } catch (const std::bad_alloc &) {
        impl_->fail("summary_archive_memory");
        return false;
    }
}

bool SummaryArchive::poll() {
    if (!impl_) return false;
    try {
        if (!impl_->status.active && impl_->suspect) return impl_->mark_damage();
        switch (impl_->phase) {
            case Impl::Phase::Discover: return impl_->discover();
            case Impl::Phase::Head: return impl_->load_head();
            case Impl::Phase::SeekFrame: return impl_->seek_frame();
            case Impl::Phase::MountIndex: return impl_->mount_index();
            case Impl::Phase::ResetIndex: return impl_->reset_index();
            case Impl::Phase::UpdateIndex: return impl_->update_index();
            case Impl::Phase::LoadDays: return impl_->load_days();
            case Impl::Phase::CheckNew: return impl_->check_new();
            case Impl::Phase::Header:
            case Impl::Phase::Body: return impl_->replay();
            case Impl::Phase::Prepare: return impl_->prepare();
            case Impl::Phase::Write: return impl_->write();
            case Impl::Phase::Initialize:
            case Impl::Phase::Commit: return impl_->commit();
            default: return false;
        }
    } catch (const std::bad_alloc &) {
        return impl_->fail("summary_archive_memory");
    }
}

const char *SummaryArchive::blocked_reason(const std::string &serial) const {
    if (!impl_) return nullptr;
    const auto found = impl_->blocked.find(serial);
    return found == impl_->blocked.end() ? nullptr : found->second;
}

bool SummaryArchive::resume_index() {
    if (!impl_ || !impl_->status.committed || impl_->status.active) return false;
    try {
        SummaryObservation identity;
        identity.device_serial = impl_->serial;
        return impl_->start(identity, true);
    } catch (const std::bad_alloc &) {
        impl_->fail("summary_archive_memory");
        return false;
    }
}

void SummaryArchive::forget_media() {
    if (impl_) {
        impl_->suspect.reset();
        impl_->verify_buckets = 0;
        impl_->forget();
        impl_->parts.clear();
        impl_->blocked.clear();
        impl_->status.blocked_archives = 0;
        impl_->status.last_block_reason = nullptr;
        impl_->status.committed = false;
        impl_->repair_index = false;
        impl_->status.error[0] = '\0';
    }
}

namespace {
using Visit = SummaryArchive::VisitResult;

// Old month pages contain a blob offset, not a frame offset. Look backwards
// by no more than one maximum frame, then verify the journal's own blob key.
Visit read_indexed_day(SummaryArchive::Cursor &c, const SummaryIndexedRecord &row,
                      const std::string &path, const std::string &serial,
                      const SummaryIndexCheckpoint &cp, uint32_t generation, int32_t day) {
    using Check = SummaryArchive::Cursor::Check;
    if (row.offset < HEADER || !row.length || row.offset > cp.end || row.length > cp.end-row.offset)
        return Visit::Invalid;
    if (c.check == Check::None) {
        c.check = Check::Header;
        c.search_end = row.offset;
    }

    const uint32_t floor = row.offset > MAX_FRAME ? row.offset-MAX_FRAME : 0;
    uint32_t pos, size;
    if (c.check == Check::Header) {
        if (row.frame != UINT32_MAX) {
            if (row.frame > row.offset-HEADER || row.frame < floor) return Visit::Invalid;
            size = HEADER;
            pos = row.frame;
        } else {
            if (c.search_end < floor + HEADER) return Visit::Invalid;
            size = std::min<uint32_t>(c.search_end-floor, c.search_end == row.offset ? HEADER : CHUNK);
            pos = c.search_end-size;
        }
    } else if (c.check == Check::PutHeader) {
        pos = row.put_frame;
        size = HEADER;
        if (pos > cp.end || size > cp.end-pos) return Visit::Invalid;
    } else if (c.check == Check::Metadata || c.check == Check::PutMetadata) {
        pos = c.meta;
        size = c.meta_length;
    } else {
        pos = row.offset;
        size = row.length;
    }

    if (c.reader.status().state == StorageBoundedFileLoadState::Idle &&
        c.reader.start(path.c_str(), size, generation, StorageReadLane::Maintenance,
                       false, pos) != OperationAdmission::Accepted) return Visit::Unavailable;
    c.reader.poll();
    if (c.reader.status().active()) return Visit::Waiting;
    auto bytes = c.reader.take_completed();
    if (!bytes || bytes->size() != size) return Visit::Unavailable;

    if (c.check == Check::Header || c.check == Check::PutHeader) {
        for (size_t i = size-HEADER+1; i-- > 0;) {
            const auto *p = bytes->data()+i;
            const size_t start = pos+i;
            size_t total, raw;
            if (*p != FRAME_MAGIC[0] || !frame_header(p, cp.end-start, total, raw) ||
                (c.check == Check::Header && start+HEADER+raw < uint64_t(row.offset)+row.length)) continue;
            const auto seq = LittleEndian::get_le64(p+24);
            if (!seq || seq > cp.sequence) continue;
            c.frame = start;
            c.meta = start+HEADER+raw;
            c.meta_length = total-HEADER-raw;
            c.frame_sequence = seq;
            if (!c.meta_length) return Visit::Invalid;
            c.check = c.check == Check::PutHeader ? Check::PutMetadata : Check::Metadata;
            return Visit::Waiting;
        }
        if (row.frame != UINT32_MAX || c.check == Check::PutHeader) return Visit::Invalid;
        c.search_end = pos+HEADER-1;
        return Visit::Waiting;
    }
    if (c.check == Check::Metadata || c.check == Check::PutMetadata) {
        LargeJsonAllocator allocator;
        JsonDocument doc(&allocator);
        const auto decoded = deserializeJson(doc, bytes->data(), bytes->size());
        if (decoded == DeserializationError::NoMemory) return Visit::Unavailable;
        if (decoded) return Visit::Invalid;
        if (const char *error = metadata_error(doc, serial, c.frame_sequence - 1))
            return !strcmp(error, "summary_archive_format_unsupported") ? Visit::Unavailable : Visit::Invalid;
        bool matched = false, bound = false;
        for (JsonArrayConst item : doc["new"].as<JsonArrayConst>()) {
            Digest key;
            if (!blob_entry(item, c.meta-c.frame-HEADER, key)) return Visit::Invalid;
            if (item[1].as<uint32_t>() == row.offset-c.frame-HEADER &&
                item[2].as<uint32_t>() == row.length && key == row.digest) matched = true;
        }
        for (JsonArrayConst item : doc["put"].as<JsonArrayConst>()) {
            Digest key;
            if (item.size()!=2 || !item[0].is<int32_t>() || !decode_digest(item[1], key))
                return Visit::Invalid;
            if (item[0].as<int32_t>() == day && key == row.digest) bound = true;
        }
        if ((c.check == Check::Metadata && !matched) ||
            (row.put_frame == c.frame && !bound)) return Visit::Invalid;
        c.check = c.check == Check::Metadata && row.put_frame != UINT32_MAX && row.put_frame != c.frame
            ? Check::PutHeader : Check::Payload;
        return Visit::Waiting;
    }

    if (digest(bytes->data(), bytes->size()) != row.digest) return Visit::Invalid;
    c.record_bytes = std::move(bytes);
    return Visit::Ready;
}
}  // namespace

SummaryArchive::VisitResult SummaryArchive::visit_committed_days(
    Cursor &c, void *context, VisitRecord visit, SleepDayId only) const {
    if (impl_ && only.valid() && impl_->loaded && impl_->suspect && !impl_->suspect->write_failed) {
        if (!impl_->status.active) impl_->mark_damage();
        return VisitResult::Waiting;
    }
    if (c.damaged) return VisitResult::Unavailable;
    if (!impl_ || !impl_->loaded || (!visit && !only.valid()) ||
        impl_->pages.checkpoint().sequence != impl_->sequence)
        return VisitResult::Unavailable;
    if (!c.revision) {
        c.reader.begin(*impl_->read);
        c.pages.begin(*impl_->read, *impl_->atomic);
        c.revision = impl_->index_revision;
        if (only.valid()) {
            int year;
            unsigned day;
            if (!calendar_civil_from_days(only.epoch_days(), year, c.month, day)) return VisitResult::Unavailable;
            c.year = year;
            c.part = impl_->parts.rbegin()->first;
        }
    }
    if (c.revision != impl_->index_revision) return VisitResult::Unavailable;

    const auto checkpoint = [&](const auto &part) -> const SummaryIndexCheckpoint & {
        return part.first == impl_->segment ? impl_->pages.checkpoint() : part.second;
    };
    // Enumerate a month oldest first; for one date, stop at its newest put.
    // A day not mentioned in a continuation is not a deletion.
    const int32_t first = calendar_days_from_civil(c.year, c.month, 1);
    if (c.check == Cursor::Check::None) {
        auto part = impl_->parts.lower_bound(c.part);
        while (part != impl_->parts.end()) {
            const auto &cp = checkpoint(*part);
            c.incomplete |= cp.incomplete;
            if (cp.head.slot(c.year)) {
                if (!c.bound) {
                    c.pages.bind(impl_->part_path(part->first)+".index", cp, impl_->generation);
                    c.bound = true;
                }
                const auto result = c.pages.select(c.year, c.month);
                if (result == VisitResult::Invalid) {
                    // The marker must reselect its assignment after the index is rebuilt.
                    if (impl_->suspect) {
                        impl_->suspect->editor.reset();
                        impl_->suspect->step = Impl::Damage::Select;
                    }
#ifdef ARDUINO
                    Log::logf(CAT_REPORT, LOG_WARN,
                        "Summary archive invalid index segment=%lu month=%04u%02u; rebuilding\n",
                        static_cast<unsigned long>(part->first), unsigned(c.year), c.month);
#endif
                    impl_->repair_index = true;
                    impl_->repair_part = part->first;
                    impl_->loaded = false;
                    return VisitResult::Unavailable;
                }
                if (result != VisitResult::Ready) return result;
                for (unsigned d=1; d<=31; ++d) {
                    if (const auto *row = c.pages.get(d)) {
                        c.rows[d-1] = {*row, part->first};
                        c.present |= 1U << (d-1);
                    }
                }
            }
            c.bound = false;
            if (only.valid()) {
                if ((c.present & (1U << (only.epoch_days() - first))) || part == impl_->parts.begin()) break;
                --part;
            } else if (++part == impl_->parts.end()) break;
            c.part = part->first;
        }
    }

    for (unsigned i=0; i<31; ++i) {
        if (!(c.present & (1U<<i)) || (only.valid() && first+int(i) != only.epoch_days())) continue;
        const auto &loc = c.rows[i];
        const auto path = impl_->part_path(loc.segment)+".journal";
        if (only.valid()) {
            if (!loc.record.length) {
                c.damaged = true;
                return VisitResult::Unavailable;
            }
            const auto verified = read_indexed_day(c, loc.record, path, impl_->serial,
                checkpoint(*impl_->parts.find(loc.segment)), impl_->generation, only.epoch_days());
            if (verified == VisitResult::Invalid) {
                c.damaged = true;
                if (!impl_->suspect || impl_->suspect->day != first+int(i) ||
                    impl_->suspect->copy.segment != loc.segment ||
                    impl_->suspect->copy.record.offset != loc.record.offset) {
                    impl_->note_damage(first+i, loc);
                    return VisitResult::Waiting;
                }
                return VisitResult::Unavailable;
            }
            if (verified != VisitResult::Ready) return verified;
        }
        if (visit) visit(context, path, first+i, loc.record.offset, loc.record.length, loc.record.digest);
        c.found = true;
    }
    if (only.valid()) {
        c.damaged = !c.found && c.incomplete;
        return c.found ? VisitResult::Ready : c.damaged ? VisitResult::Unavailable : VisitResult::Missing;
    }

    c.part = c.present = 0;
    if (++c.month == 13) { c.month = 1; ++c.year; }
    while (c.year <= 9999 && std::none_of(impl_->parts.begin(), impl_->parts.end(),
           [&](const auto &p){ return checkpoint(p).head.slot(c.year); })) {
        ++c.year;
        c.month = 1;
    }
    if (c.year > 9999) return c.found || c.incomplete ? VisitResult::Ready : VisitResult::Missing;
    return VisitResult::Waiting;
}

std::shared_ptr<const LargeByteBuffer> SummaryArchive::pending_session_payload() const {
    if (!impl_ || !impl_->status.active ||
        impl_->observation.reason != SummaryFetchReason::PostTherapy) return {};
    return impl_->observation.payload;
}

const SummaryArchiveStatus &SummaryArchive::status() const {
    static const SummaryArchiveStatus unavailable = [] {
        SummaryArchiveStatus status;
        copy_cstr(status.error, sizeof(status.error), "summary_archive_memory");
        return status;
    }();
    return impl_ ? impl_->status : unavailable;
}

}  // namespace aircannect
