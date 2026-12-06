#include "report_oximetry_pages.h"

#include "calendar_utils.h"
#include "oximetry_archive.h"

namespace aircannect {

ReportOximetryPages::ReportOximetryPages(StorageReadPort &reads, StorageAtomicWritePort &writes)
    : reads_(reads), writes_(writes) {
    loader_.begin(reads);
}

ReportOximetryPages::~ReportOximetryPages() { release(); }

void ReportOximetryPages::release() {
    ++revision_;
    publisher_ = nullptr;
    loader_.reset();
    if (ticket_.valid()) {
        if (visitor_) reads_.abandon(ticket_);
        else if (ranges_) ranges_->abandon(ticket_);
        else writes_.abandon(ticket_);
    }
    if (range_done_.prepared.valid()) reads_.release_prepared(range_done_.prepared);
    range_done_ = {};
    range_read_ = {};
    directory_loaded_ = false;
    visitor_ = nullptr;
    read_only_ = false;
    ranges_ = nullptr;
    chunk_.reset();
    chunk_write_ = {};
    ticket_ = {};
    write_ = {};
    base_ = {};
    draft_ = {};
    year_ = {};
    staged_.clear();
    committed_.clear();
    last_ = month_ = generation_ = 0;
    state_ = State::Idle;
}

void ReportOximetryPages::fail() {
    release();
    state_ = State::Failed;
}

bool ReportOximetryPages::read_directory(const std::string &path, size_t limit, State phase) {
    loader_.reset();
    if (loader_.start(path.c_str(), limit, generation_, StorageReadLane::Maintenance)
        != OperationAdmission::Accepted) {
        fail();
        return false;
    }

    state_ = phase;
    return true;
}

bool ReportOximetryPages::mount(std::string_view source, uint32_t generation) {
    if (state_ != State::Idle || !generation || !oximetry_source_valid(source) ||
        !writes_.recovery_complete()) return false;

    root_ = "/aircannect/report/ox-index-v1/";
    root_.append(source);
    generation_ = generation;
    return read_directory(root_ + "/head.bin", NightCatalogHead::WireBytes, State::Head);
}

bool ReportOximetryPages::select(unsigned year, unsigned month) {
    if ((state_ != State::Ready && state_ != State::Staged && state_ != State::Selected &&
         state_ != State::DayReady) ||
        !year || year > 9999 || !month || month > 12 ||
        (last_ && year * 12 + month <= last_)) return false;

    month_ = month;
    if (year_.year == year) {
        state_ = State::Selected;
        return true;
    }

    year_ = {};
    year_.year = year;
    const auto slot = draft_.slot(year);
    if (!slot) {
        state_ = State::Selected;
        return true;
    }

    char path[AC_STORAGE_PATH_MAX];
    if (!NightCatalogHead::year_path(year, slot, path, sizeof(path), root_.c_str())) return false;
    return read_directory(path, AC_STORAGE_PREPARED_READ_MAX_BYTES, State::Year);
}

bool ReportOximetryPages::read_committed(const ReportOximetryPages &writer) {
    if (&writer == this || state_ != State::Idle || !writer.generation_ ||
        writer.state_ == State::Head || writer.read_only_) return false;
    publisher_ = &writer;
    borrowed_revision_ = writer.revision_;
    root_ = writer.root_;
    generation_ = writer.generation_;
    draft_ = base_ = writer.base_;
    read_only_ = true;
    state_ = State::Ready;
    return true;
}

const ReportOximetryMonthRef *ReportOximetryPages::selected() const {
    return state_ == State::Selected ? &year_.months[month_ - 1] : nullptr;
}

unsigned ReportOximetryPages::next_year(unsigned after) const {
    if (after >= 9999 || !base_.bytes() || !current()) return 0;
    for (unsigned year = after + 1; year <= 9999; ++year)
        if (base_.slot(year)) return year;
    return 0;
}

const ReportOximetryYear *ReportOximetryPages::selected_year() const {
    return !last_ && current() && selected() ? &year_ : nullptr;
}

std::string ReportOximetryPages::leaf_path() const {
    char path[AC_STORAGE_PATH_MAX];
    const auto *ref = selected();
    if (!ref || !NightCatalogHead::month_path(year_.year, month_, ref->slot,
                                              path, sizeof(path), root_.c_str())) return {};
    return path;
}

bool ReportOximetryPages::read_day(unsigned day, Visitor &visitor, bool references) {
    if (!selected() || !day || day > calendar_days_in_month(year_.year, month_) || last_) return false;
    if (!(selected()->present & (uint32_t(1) << (day - 1)))) {
        state_ = State::DayReady;
        return true;
    }

    const auto path = leaf_path();
    SleepDayId date;
    if (!SleepDayId::from_epoch_days(calendar_days_from_civil(year_.year, month_, day), date) ||
        !date.format_yyyymmdd(directory_day_, sizeof(directory_day_))) return false;
    const bool reuse = directory_loaded_ && range_read_.path == path;
    range_read_.path = path;
    range_read_.generation = generation_;
    range_read_.lane = StorageReadLane::Report;
    day_ = day;
    references_ = references;
    visitor_ = &visitor;
    if (reuse) start_day_ranges();
    else {
        directory_loaded_ = false;
        state_ = State::DayHeader;
    }
    return true;
}

bool ReportOximetryPages::poll_day() {
    if (!ticket_.valid() && !range_done_.prepared.valid()) {
        constexpr size_t Chunk = ReportOximetryMonth::RowBytes * 16;
        range_read_.offset = state_ == State::DayHeader ? 0 : position_;
        range_read_.length = state_ == State::DayHeader ? ReportOximetryMonth::HeaderBytes :
            std::min<size_t>(Chunk, (state_ == State::Rows ? range_.past_rows : range_.past) - position_);
        const auto submission = reads_.request_read(range_read_);
        if (submission.admission == OperationAdmission::Busy) return false;
        if (!submission.accepted()) fail();
        else ticket_ = submission.ticket;
        return true;
    }

    if (ticket_.valid()) {
        if (!reads_.take_completion(ticket_, range_done_)) return false;
        ticket_ = {};
        if (range_done_.outcome.disposition != OperationDisposition::Succeeded ||
            !range_done_.prepared.valid()) { fail(); return true; }
    }

    const auto view = reads_.view_prepared(range_done_.prepared);
    if (view.state == PreparedByteReadState::Retry) return false;
    const bool ok = view.valid() && view.length == range_read_.length &&
                    accept_range(view.data, view.length);
    reads_.release_prepared(range_done_.prepared);
    range_done_ = {};
    if (!ok) fail();
    return true;
}

void ReportOximetryPages::start_day_ranges() {
    range_ = directory_.day(day_);
    position_ = range_.first;
    state_ = position_ < range_.past_rows ? State::Rows :
        references_ && position_ < range_.past ? State::Refs : State::DayReady;
    if (state_ == State::DayReady) visitor_ = nullptr;
}

bool ReportOximetryPages::accept_range(const uint8_t *bytes, size_t length) {
    const auto name = source();
    if (state_ == State::DayHeader) {
        if (!directory_.open(year_.year, month_, bytes, length, range_done_.file_size) ||
            directory_.present() != year_.months[month_ - 1].present) return false;
        directory_loaded_ = true;
        start_day_ranges();
        return true;
    } else if (state_ == State::Rows) {
        for (size_t i = 0; i < length; i += ReportOximetryMonth::RowBytes) {
            ReportOximetryRecording row;
            if (!ReportOximetryMonth::decode_row(name, bytes + i, ReportOximetryMonth::RowBytes, row) ||
                row.directory_day() != directory_day_ || !visitor_->recording(row)) return false;
        }
        position_ += length;
    } else {
        size_t used = 0;
        while (used < length) {
            // A reference can straddle the chunk boundary. Re-read only
            // that entry's prefix on the next step.
            if (length - used < ((bytes[used] & 32) ? 37u : 15u) &&
                position_ + length < range_.past) break;
            std::string_view id;
            const auto n = ReportOximetryMonth::read_reference(name, day_, bytes + used, length - used, id);
            if (!n || !visitor_->reference(id)) return false;
            used += n;
            if (visitor_->pause_references()) break;
        }
        if (!used) return false;
        position_ += used;
    }

    state_ = position_ < range_.past_rows ? State::Rows :
        references_ && position_ < range_.past ? State::Refs : State::DayReady;
    if (state_ == State::DayReady) visitor_ = nullptr;
    return true;
}

bool ReportOximetryPages::begin_page(StorageRangeWritePort &ranges) {
    if (read_only_ || !selected() || !building_.start(year_.year, month_)) return false;
    chunk_.reset();
    ranges_ = &ranges;
    used_ = ReportOximetryMonth::HeaderBytes;
    flushed_ = listing_ = 0;
    state_ = State::Building;
    return true;
}

OperationAdmission ReportOximetryPages::reserve(size_t bytes) {
    if (state_ == State::Flush) return OperationAdmission::Busy;
    if (state_ != State::Building) return OperationAdmission::Rejected;
    if (!chunk_) {
        chunk_ = LargeByteBuffer::allocate_shared(4096);
        if (!chunk_) { fail(); return OperationAdmission::Rejected; }
        if (!flushed_) memset(chunk_->data(), 0, used_);
    }

    if (bytes <= chunk_->size() - used_) return OperationAdmission::Accepted;
    chunk_->truncate(used_);
    submit_range(State::Flush, std::move(chunk_));
    return OperationAdmission::Busy;
}

OperationAdmission ReportOximetryPages::append(const ReportOximetryRecording &row) {
    uint8_t bytes[ReportOximetryMonth::RowBytes];
    if (source() != row.source) return OperationAdmission::Rejected;
    const auto admission = reserve(sizeof(bytes));
    if (admission != OperationAdmission::Accepted) return admission;
    if (!building_.append(row, bytes)) return OperationAdmission::Rejected;
    memcpy(chunk_->data() + used_, bytes, sizeof(bytes));
    used_ += sizeof(bytes);
    return OperationAdmission::Accepted;
}

OperationAdmission ReportOximetryPages::append_reference(unsigned target_day, std::string_view id) {
    uint8_t bytes[37];
    const auto admission = reserve(sizeof(bytes));
    if (admission != OperationAdmission::Accepted) return admission;
    const auto n = building_.append_reference(target_day, id, bytes);
    if (!n) return OperationAdmission::Rejected;
    memcpy(chunk_->data() + used_, bytes, n);
    used_ += n;
    return OperationAdmission::Accepted;
}

void ReportOximetryPages::submit_range(State phase, std::shared_ptr<const LargeByteBuffer> bytes) {
    chunk_write_ = {};
    chunk_write_.bytes = std::move(bytes);
    chunk_write_.generation = generation_;
    chunk_write_.path = root_ + "/work.bin";
    chunk_write_.offset = phase == State::HeaderWrite ? 0 : flushed_;
    chunk_write_.truncate = !flushed_;
    state_ = phase;
}

bool ReportOximetryPages::finish_page(uint64_t verified_listing, uint64_t shallow, uint32_t verify_csv) {
    if (state_ != State::Building) return false;
    listing_ = verified_listing;
    verify_csv_ = verify_csv;
    shallow_ = shallow;
    if (!flushed_) {
        StorageAtomicWriteCommand page;
        if (building_.present()) {
            const auto header = building_.header();
            if (!header) { fail(); return false; }
            memcpy(chunk_->data(), header->data(), header->size());
            chunk_->truncate(used_);
            page.bytes = std::move(chunk_);
        }
        ranges_ = nullptr;
        state_ = State::Selected;
        return stage(std::move(page), building_.present(), listing_);
    }

    if (!used_) return install_leaf();
    chunk_->truncate(used_);
    submit_range(State::Tail, std::move(chunk_));
    return true;
}

bool ReportOximetryPages::install_leaf() {
    const auto header = building_.header();
    if (!header) { fail(); return false; }
    submit_range(State::HeaderWrite, header);
    return true;
}

bool ReportOximetryPages::poll_range() {
    if (!ticket_.valid()) {
        const auto submission = ranges_->request_write(chunk_write_);
        if (submission.admission == OperationAdmission::Busy) return false;
        if (!submission.accepted()) fail();
        else ticket_ = submission.ticket;
        return true;
    }

    StorageRangeWriteCompletion done;
    if (!ranges_->take_completion(ticket_, done)) return false;
    ticket_ = {};
    if (done.outcome.disposition != OperationDisposition::Succeeded ||
        done.bytes_written != chunk_write_.size()) { fail(); return true; }
    chunk_write_ = {};
    if (state_ == State::HeaderWrite) {
        StorageAtomicWriteCommand page;
        page.staged_path = root_ + "/work.bin";
        page.staged_size = flushed_;
        ranges_ = nullptr;
        state_ = State::Selected;
        if (!stage(std::move(page), building_.present(), listing_)) fail();
    } else {
        flushed_ += done.bytes_written;
        used_ = 0;
        if (state_ == State::Tail) install_leaf();
        else state_ = State::Building;
    }
    return true;
}

bool ReportOximetryPages::stage(StorageAtomicWriteCommand page, uint32_t days,
                                uint64_t verified_listing) {
    if (!selected()) return false;
    const auto valid_days = (uint32_t(1) << calendar_days_in_month(year_.year, month_)) - 1;
    if ((days & ~valid_days) || (!days && (page.bytes || page.buffers || !page.staged_path.empty())))
        return false;

    auto &ref = year_.months[month_ - 1];
    if (ref.version == UINT64_MAX) return false;
    const uint8_t slot = days ? (ref.slot == 1 ? 2 : 1) : 0;
    if (days) {
        char path[AC_STORAGE_PATH_MAX];
        if (!NightCatalogHead::month_path(year_.year, month_, slot, path, sizeof(path),
                                          root_.c_str())) return false;
        page.path = path;
        page.generation = generation_;
        if (!page.valid(expected_)) return false;
        write_ = std::move(page);
    }

    ++ref.version;
    ref.present = days;
    ref.directories = building_.directories();
    ref.ring_days = building_.ring_days();
    ref.unlisted_days = building_.unlisted_days();
    ref.latest_unlisted = building_.latest_unlisted();
    ref.conversion_due = (ref.conversion_due | verify_csv_) & ref.ring_days;
    ref.live_serials = building_.live_serials();
    ref.visible = building_.visible();
    ref.previous_day = building_.previous_day();
    ref.slot = slot;
    ref.listing_witness = verified_listing;
    ref.shallow = shallow_;
    staged_.push_back({year_.year, month_, ref});
    last_ = year_.year * 12 + month_;
    if (!days) return write_year();
    state_ = State::LeafWrite;
    return true;
}

bool ReportOximetryPages::write_year() {
    char path[AC_STORAGE_PATH_MAX];
    write_ = {};
    if (!draft_.prepare_year(base_, year_.year, path, sizeof(path), root_.c_str()) ||
        !(write_.bytes = year_.encode())) {
        fail();
        return false;
    }

    write_.path = path;
    write_.generation = generation_;
    expected_ = write_.bytes->size();
    state_ = State::YearWrite;
    return true;
}

bool ReportOximetryPages::commit() {
    if (state_ != State::Staged || !last_) return false;
    write_ = {};
    write_.bytes = draft_.bytes();
    write_.path = root_ + "/head.bin";
    write_.generation = generation_;
    expected_ = NightCatalogHead::WireBytes;
    state_ = State::HeadWrite;
    return true;
}

bool ReportOximetryPages::converted(unsigned day, uint64_t expected_version) {
    if (read_only_ || !selected() || !day || day > 31) return false;
    auto &ref = year_.months[month_ - 1];
    const uint32_t bit = uint32_t(1) << (day - 1);
    if (ref.version != expected_version || !(ref.conversion_due & bit)) return false;
    ref.conversion_due &= ~bit;
    staged_.push_back({year_.year, month_, ref});
    last_ = year_.year * 12 + month_;
    return write_year();
}

bool ReportOximetryPages::poll() {
    if (!current()) { fail(); return true; }
    if (visitor_) return poll_day();
    if (ranges_ && state_ != State::Building) return poll_range();
    if (state_ == State::Head || state_ == State::Year) {
        const bool progress = loader_.poll();
        const auto loaded = loader_.status();
        if (!loaded.terminal()) return progress;

        const auto bytes = loader_.take_completed();
        if (state_ == State::Head && (loaded.state == StorageBoundedFileLoadState::Missing ||
            (bytes && base_.open(bytes)))) {
            draft_ = base_;
            state_ = State::Ready;
        } else if (state_ == State::Year && bytes && year_.open(year_.year, *bytes)) {
            state_ = State::Selected;
        } else fail();
        return true;
    }

    if (state_ != State::LeafWrite && state_ != State::YearWrite && state_ != State::HeadWrite)
        return false;
    if (!ticket_.valid()) {
        const auto submitted = writes_.request_write(write_);
        if (submitted.admission == OperationAdmission::Busy) return false;
        if (!submitted.accepted()) fail();
        else ticket_ = submitted.ticket;
        return true;
    }

    StorageAtomicWriteCompletion done;
    if (!writes_.take_completion(ticket_, done)) return false;
    ticket_ = {};
    write_ = {};
    if (done.outcome.disposition != OperationDisposition::Succeeded || done.bytes_written != expected_) {
        fail();
    } else if (state_ == State::LeafWrite) {
        write_year();
    } else if (state_ == State::YearWrite) {
        state_ = State::Staged;
    } else {
        base_ = draft_;
        committed_ = std::move(staged_);
        directory_loaded_ = false;
        ++revision_;
        last_ = 0;
        state_ = State::Ready;
    }
    return true;
}

}  // namespace aircannect
