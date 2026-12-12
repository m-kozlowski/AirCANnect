#include "summary_archive_index.h"

#include "little_endian.h"
#include <cstring>

namespace aircannect {
namespace {
using namespace LittleEndian;

constexpr size_t CheckpointHeader = 24;
constexpr size_t LeafHeader = 16;
constexpr size_t LegacyRowBytes = 40;
constexpr size_t RowBytes = 48;
}

void SummaryIndexPages::begin(StorageReadPort &read, StorageAtomicWritePort &write) {
    reader_.begin(read);
    writes_ = &write;
}

SummaryIndexPages::~SummaryIndexPages() { reset(); }

void SummaryIndexPages::reset() {
    reader_.reset();
    if (ticket_.valid()) writes_->abandon(ticket_);
    ticket_ = {};
    pending_.reset();
    generation_ = month_ = present_ = 0;
    leaf_staged_ = false;
    year_ = {};
    base_ = {};
    draft_ = {};
}

void SummaryIndexPages::bind(std::string root, SummaryIndexCheckpoint checkpoint, uint32_t generation) {
    reset();
    root_ = std::move(root);
    generation_ = generation;
    base_ = std::move(checkpoint);
    draft_ = base_.head;
}

SummaryIndexPages::Result SummaryIndexPages::load(
    const char *path, size_t size, std::shared_ptr<const LargeByteBuffer> &out) {
    using State = StorageBoundedFileLoadState;
    if (reader_.status().state == State::Idle &&
        reader_.start(path, size, generation_, StorageReadLane::Maintenance) != OperationAdmission::Accepted)
        return Result::Unavailable;

    reader_.poll();
    if (reader_.status().active()) return Result::Waiting;
    const auto state = reader_.status().state;
    const bool invalid = reader_.status().file_size > size ||
        !strcmp(reader_.status().error, "storage_file_size_invalid");
    out = reader_.take_completed();
    reader_.reset();
    if (state == State::Missing) return Result::Missing;
    if (invalid) return Result::Invalid;
    return out && state == State::Ready ? Result::Ready : Result::Unavailable;
}

SummaryIndexPages::Result SummaryIndexPages::mount() {
    std::shared_ptr<const LargeByteBuffer> bytes;
    auto result = load((root_ + "/head.bin").c_str(), CheckpointHeader + NightCatalogHead::WireBytes, bytes);
    if (result != Result::Ready) return result;

    SummaryIndexCheckpoint found;
    if (bytes->size() < CheckpointHeader) return Result::Invalid;
    found.incomplete = !memcmp(bytes->data(), "ACSUIGP1", 8);
    if (!found.incomplete && memcmp(bytes->data(), "ACSUIDX1", 8)) return Result::Invalid;
    found.sequence = get_le64(bytes->data() + 8);
    found.end = get_le32(bytes->data() + 16);
    found.last_frame = get_le32(bytes->data() + 20);
    if (!found.sequence) return !found.end && !found.last_frame && bytes->size() == CheckpointHeader
        ? Result::Missing : Result::Invalid;
    if (found.last_frame >= found.end) return Result::Invalid;
    if (bytes->size() != CheckpointHeader) {
        auto slots = LargeByteBuffer::slice(bytes, CheckpointHeader, bytes->size() - CheckpointHeader);
        if (!slots) return Result::Unavailable;
        if (!found.head.open(std::move(slots))) return Result::Invalid;
    }

    base_ = std::move(found);
    draft_ = base_.head;
    return Result::Ready;
}

SummaryIndexPages::Result SummaryIndexPages::select(unsigned year, unsigned month) {
    if (!year || year > 9999 || !month || month > 12) return Result::Unavailable;
    if (year != year_.year) {
        const auto slot = draft_.slot(year);
        if (slot) {
            char path[AC_STORAGE_PATH_MAX];
            std::shared_ptr<const LargeByteBuffer> bytes;
            if (!NightCatalogHead::year_path(year, slot, path, sizeof(path), root_.c_str()))
                return Result::Unavailable;
            const auto result = load(path, NightCatalogYear::WireBytes, bytes);
            if (result == Result::Waiting || result == Result::Unavailable) return result;
            if (result != Result::Ready || !NightCatalogYear::decode(year, bytes->data(), bytes->size(), year_))
                return Result::Invalid;
        } else {
            year_ = {};
            year_.year = year;
        }
        month_ = 0;
    }

    if (month_ == month) return Result::Ready;
    const auto &ref = year_.months[month - 1];
    if (ref.slot) {
        char path[AC_STORAGE_PATH_MAX];
        std::shared_ptr<const LargeByteBuffer> bytes;
        if (!NightCatalogHead::month_path(year, month, ref.slot, path, sizeof(path), root_.c_str()))
            return Result::Unavailable;
        const auto result = load(path, LeafHeader + 31 * RowBytes, bytes);
        if (result == Result::Waiting || result == Result::Unavailable) return result;
        if (result != Result::Ready || bytes->size() < LeafHeader)
            return Result::Invalid;
        const auto *p = bytes->data();
        const auto stride = !memcmp(p, "ACSUMPG1", 8) ? LegacyRowBytes : RowBytes;
        if ((stride == RowBytes && memcmp(p, "ACSUMPG2", 8)) ||
            bytes->size() != LeafHeader + stride * __builtin_popcount(ref.present) ||
            get_le32(p + 8) != year * 100 + month ||
            get_le32(p + 12) != ref.present) return Result::Invalid;
        p += LeafHeader;
        for (unsigned i = 0; i < 31; ++i) {
            if (!(ref.present & (1u << i))) continue;
            auto &row = rows_[i];
            memcpy(row.digest.data(), p, 32);
            row.offset = get_le32(p + 32);
            row.length = get_le32(p + 36);
            row.frame = stride == RowBytes ? get_le32(p + 40) : UINT32_MAX;
            row.put_frame = stride == RowBytes ? get_le32(p + 44) : UINT32_MAX;
            if (row.offset > base_.end || row.length > base_.end - row.offset)
                return Result::Invalid;
            p += stride;
        }
    }
    present_ = ref.present;
    month_ = month;
    return Result::Ready;
}

const SummaryIndexedRecord *SummaryIndexPages::get(unsigned day) const {
    if (!month_ || !day || day > 31 || !(present_ & (1u << (day - 1)))) return nullptr;
    return &rows_[day - 1];
}

void SummaryIndexPages::put(unsigned day, const SummaryIndexedRecord &row) {
    rows_[day - 1] = row;
    present_ |= 1u << (day - 1);
}

SummaryIndexPages::Result SummaryIndexPages::save(
    const char *path, std::shared_ptr<const LargeByteBuffer> bytes) {
    if (!ticket_.valid()) {
        if (!bytes) return Result::Unavailable;
        StorageAtomicWriteCommand command;
        command.generation = generation_;
        command.path = path;
        command.bytes = bytes;
        const auto submitted = writes_->request_write(command);
        if (submitted.admission == OperationAdmission::Busy) return Result::Waiting;
        if (!submitted.accepted()) return Result::Unavailable;
        ticket_ = submitted.ticket;
        return Result::Waiting;
    }
    StorageAtomicWriteCompletion done;
    if (!writes_->take_completion(ticket_, done)) return Result::Waiting;
    ticket_ = {};
    const bool saved = done.outcome.disposition == OperationDisposition::Succeeded &&
        done.bytes_written == bytes->size();
    pending_.reset();
    return saved ? Result::Ready : Result::Unavailable;
}

SummaryIndexPages::Result SummaryIndexPages::stage() {
    char path[AC_STORAGE_PATH_MAX];
    auto &ref = year_.months[month_ - 1];
    if (!leaf_staged_) {
        const auto slot = ref.slot == 1 ? 2 : 1;
        if (!NightCatalogHead::month_path(year_.year, month_, slot, path, sizeof(path), root_.c_str()))
            return Result::Unavailable;

        if (!pending_) {
            auto bytes = LargeByteBuffer::allocate_shared(LeafHeader + RowBytes * __builtin_popcount(present_));
            if (!bytes) return Result::Unavailable;
            auto *p = bytes->data();
            memcpy(p, "ACSUMPG2", 8);
            put_le32(p + 8, year_.year * 100 + month_);
            put_le32(p + 12, present_);
            p += LeafHeader;
            for (unsigned i = 0; i < 31; ++i) {
                if (!(present_ & (1u << i))) continue;
                const auto &row = rows_[i];
                memcpy(p, row.digest.data(), 32);
                put_le32(p + 32, row.offset);
                put_le32(p + 36, row.length);
                put_le32(p + 40, row.frame);
                put_le32(p + 44, row.put_frame);
                p += RowBytes;
            }
            pending_ = std::move(bytes);
        }
        const auto result = save(path, pending_);
        if (result != Result::Ready) return result;
        ref.present = present_;
        ref.slot = slot;
        leaf_staged_ = true;
    }

    if (!draft_.prepare_year(base_.head, year_.year, path, sizeof(path), root_.c_str()))
        return Result::Unavailable;
    if (!pending_) pending_ = year_.encode();
    const auto result = save(path, pending_);
    if (result == Result::Ready) leaf_staged_ = false;
    return result;
}

SummaryIndexPages::Result SummaryIndexPages::commit(uint64_t sequence, uint32_t end, uint32_t last_frame,
                                                   bool incomplete) {
    if (!pending_) {
        const auto &slots = draft_.bytes();
        auto bytes = LargeByteBuffer::allocate_shared(CheckpointHeader + (slots ? slots->size() : 0));
        if (!bytes) return Result::Unavailable;
        memcpy(bytes->data(), incomplete ? "ACSUIGP1" : "ACSUIDX1", 8);
        put_le64(bytes->data() + 8, sequence);
        put_le32(bytes->data() + 16, end);
        put_le32(bytes->data() + 20, last_frame);
        if (slots) memcpy(bytes->data() + CheckpointHeader, slots->data(), slots->size());
        pending_ = std::move(bytes);
    }
    const auto result = save((root_ + "/head.bin").c_str(), pending_);
    if (result == Result::Ready) base_ = {draft_, sequence, end, last_frame, incomplete};
    return result;
}

}  // namespace aircannect
