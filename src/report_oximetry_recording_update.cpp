#include "report_oximetry_recording_update.h"

namespace aircannect {
namespace {

unsigned month_and_day(SleepDayId date, unsigned &dom) {
    int year;
    unsigned month;
    return date.valid() && calendar_civil_from_days(date.epoch_days(), year, month, dom)
        ? unsigned(year) * 100 + month : 0;
}

}  // namespace

bool ReportOximetryRecordingUpdate::start(ReportOximetryPages &source, StorageRangeWritePort &ranges,
    std::string_view id, std::shared_ptr<const ReportOximetryCatalog> slices) try {
    if (state_ != State::Idle || source.state() != ReportOximetryPages::State::Ready ||
        (id.size() != 14 && id.size() != 36)) return false;
    char name[9]{};
    memcpy(name, id.data() + (id.size() == 36 ? 5 : 0), 8);
    SleepDayId date;
    if (!SleepDayId::from_yyyymmdd(name, date)) return false;
    id_ = id;
    return begin(source, ranges, date) && index_rows(std::move(slices));
} catch (const std::bad_alloc &) { finish(State::Failed); return false; }

bool ReportOximetryRecordingUpdate::check_month(ReportOximetryPages &source,
    StorageRangeWritePort &ranges, SleepDayId date, uint64_t witness, uint64_t shallow) try {
    char name[9];
    if (state_ != State::Idle || source.state() != ReportOximetryPages::State::Ready ||
        !witness || !date.format_yyyymmdd(name, sizeof(name))) return false;

    month_prefix_.assign(name, 6);
    verified_ = witness;
    checked_shallow_ = shallow;
    return begin(source, ranges, date);
} catch (const std::bad_alloc &) { finish(State::Failed); return false; }

bool ReportOximetryRecordingUpdate::supply_month(std::shared_ptr<const ReportOximetryCatalog> rows) try {
    if (state_ != State::NeedRows || !rows) return false;
    if (!reader_.current() || !index_rows(std::move(rows)) || !inspect_day()) {
        finish(State::Failed);
        return false;
    }
    state_ = State::Inspect;
    return true;
} catch (const std::bad_alloc &) { finish(State::Failed); return false; }

bool ReportOximetryRecordingUpdate::check_day(ReportOximetryPages &source, StorageRangeWritePort &ranges,
    SleepDayId date) try {
    char name[9];
    if (state_ != State::Idle || source.state() != ReportOximetryPages::State::Ready ||
        !date.format_yyyymmdd(name, sizeof(name))) return false;
    month_prefix_ = name;
    return begin(source, ranges, date);
} catch (const std::bad_alloc &) { finish(State::Failed); return false; }

bool ReportOximetryRecordingUpdate::replaces(std::string_view id) const {
    if (month_prefix_.empty()) return id == id_;
    return id.substr(id.size() == 36 ? 5 : 0, month_prefix_.size()) == month_prefix_;
}

bool ReportOximetryRecordingUpdate::begin(ReportOximetryPages &source, StorageRangeWritePort &ranges,
    SleepDayId date) {
    if (!reader_.read_committed(source)) { finish(State::Failed); return false; }

    writer_ = &source;
    ranges_ = &ranges;
    source_month_ = month_and_day(date, source_day_);
    if (!reader_.select(source_month_ / 100, source_month_ % 100)) {
        finish(State::Failed);
        return false;
    }
    state_ = State::InspectYear;
    return true;
}

bool ReportOximetryRecordingUpdate::index_rows(std::shared_ptr<const ReportOximetryCatalog> slices) {
    slices_ = std::move(slices);
    affected_.push_back({source_month_, 0});
    if (slices_) {
        for (const auto &row : *slices_) {
            if (writer_->source() != row.source || !replaces(row.id) || !note_slice(row, true)) {
                finish(State::Failed);
                return false;
            }
            const auto directory = row.directory_day();
            const unsigned day = (directory[6] - '0') * 10 + directory[7] - '0';
            if (!day || day > 31) { finish(State::Failed); return false; }
            if (!row.csv_bytes && row.start_ms >= row.noon_s * 1000) ++changed_bins_[day-1];
            rows_.push_back({source_month_ * 100 + day, rows_.size()});
            incoming_days_ |= uint32_t(1) << (day - 1);
        }
    }
    const auto ordered = [](const Incoming &a, const Incoming &b) {
        return a.date == b.date ? a.index < b.index : a.date < b.date;
    };
    std::sort(rows_.begin(), rows_.end(), ordered);
    std::sort(refs_.begin(), refs_.end(), ordered);

    return true;
}

bool ReportOximetryRecordingUpdate::note_slice(const ReportOximetryRecording &row, bool incoming) {
    SleepDayId day;
    if (!SleepDayId::from_yyyymmdd(row.day, day)) return false;
    if (!row.exceptional_slice(day)) return true;
    unsigned dom;
    const auto month = month_and_day(day, dom);
    auto it = std::lower_bound(affected_.begin(), affected_.end(), month,
        [](const Affected &a, unsigned m) { return a.month < m; });
    if (it == affected_.end() || it->month != month) it = affected_.insert(it, {month, 0});
    if (incoming) {
        it->refs |= uint32_t(1) << (dom - 1);
        refs_.push_back({month * 100 + dom, rows_.size()});
    }
    return true;
}

bool ReportOximetryRecordingUpdate::recording(const ReportOximetryRecording &row) {
    if (state_ != State::Inspect) {
        if (!replaces(row.id)) copy_rows_.push_back(row);
        return true;
    }
    if (!replaces(row.id)) return true;
    if (!note_slice(row, false)) return false;
    if (!slices_) changed_ = true;
    else {
        const auto it = slices_->find_slice(row.source, row.id, row.noon_s);
        if (it == slices_->end() || !ReportOximetryMonth::same_row(row, *it)) changed_ = true;
        else if (!row.csv_bytes && row.start_ms >= row.noon_s * 1000) {
            const auto directory = row.directory_day();
            const auto day = unsigned(directory[6]-'0')*10 + unsigned(directory[7]-'0');
            if (changed_bins_[day-1]) --changed_bins_[day-1];
        }
    }
    ++matched_;
    return true;
}

bool ReportOximetryRecordingUpdate::reference(std::string_view id) {
    if (!replaces(id)) memcpy(copy_refs_.emplace_back().data(), id.data(), id.size());
    return true;
}

bool ReportOximetryRecordingUpdate::pause_references() const { return copy_refs_.size() == 16; }

void ReportOximetryRecordingUpdate::finish(State next) {
    const bool own_draft = drafting_ && writer_ && reader_.current();
    reader_.release();
    if (own_draft && next != State::Done) writer_->release();
    drafting_ = false;
    writer_ = nullptr;
    ranges_ = nullptr;
    slices_.reset();
    decltype(copy_rows_)().swap(copy_rows_);
    decltype(copy_refs_)().swap(copy_refs_);
    decltype(affected_)().swap(affected_);
    decltype(rows_)().swap(rows_);
    decltype(refs_)().swap(refs_);
    id_.clear();
    month_prefix_.clear();
    verified_ = inspect_days_ = incoming_days_ = 0;
    changed_bins_.fill(0);
    checked_shallow_ = 0;
    matched_ = incoming_ = queued_ = next_ = ref_ = 0;
    state_ = next;
}

void ReportOximetryRecordingUpdate::cancel() {
    finish(State::Idle);
    changed_ = false;
}

bool ReportOximetryRecordingUpdate::inspect_day() {
    if (!inspect_days_) return true;
    const unsigned day = __builtin_ctz(inspect_days_) + 1;
    inspect_days_ &= inspect_days_ - 1;
    return reader_.select(source_month_ / 100, source_month_ % 100) &&
           reader_.read_day(day, *this, false);
}

bool ReportOximetryRecordingUpdate::poll() try {
    using Page = ReportOximetryPages::State;
    if (!writer_) return false;
    if (writer_->state() == Page::Failed || reader_.state() == Page::Failed || !reader_.current()) {
        finish(State::Failed);
        return true;
    }
    if (writer_->state() == Page::Flush) return writer_->poll();

    switch (state_) {
    case State::InspectYear:
        if (reader_.state() != Page::Selected) return reader_.poll();
        if (verified_ && verified_ == reader_.selected()->listing_witness &&
            checked_shallow_ == reader_.selected()->shallow) {
            finish(State::Done);
            return true;
        }
        inspect_days_ = month_prefix_.size() == 6 ? reader_.selected()->present :
                                                  uint32_t(1) << (source_day_ - 1);
        if (!month_prefix_.empty()) { state_ = State::NeedRows; return true; }
        if (!inspect_day()) break;
        state_ = State::Inspect;
        return true;
    case State::NeedRows: return false;
    case State::Inspect:
        if (reader_.state() != Page::Selected && reader_.state() != Page::DayReady) return reader_.poll();
        if (inspect_days_) {
            if (!inspect_day()) break;
            return true;
        }
        changed_ |= matched_ != (slices_ ? slices_->size() : 0);
        if (!changed_ && !verified_) finish(State::Done);
        else state_ = State::Month;
        return true;
    case State::Month:
        month_ = affected_[next_].month;
        if (!writer_->select(month_ / 100, month_ % 100) ||
            !reader_.select(month_ / 100, month_ % 100)) break;
        drafting_ = true;
        state_ = State::LoadMonth;
        return true;
    case State::LoadMonth:
        if (writer_->state() != Page::Selected) return writer_->poll();
        if (reader_.state() != Page::Selected) return reader_.poll();
        old_days_ = reader_.selected()->present;
        days_ = old_days_ | affected_[next_].refs;
        if (source_month_ == month_) days_ |= incoming_days_;
        witness_ = source_month_ == month_ ? verified_ : reader_.selected()->listing_witness;
        shallow_ = source_month_ == month_ ? checked_shallow_ : reader_.selected()->shallow;
        if (!writer_->begin_page(*ranges_)) break;
        state_ = State::Day;
        return true;
    case State::Day:
        if (!days_) { state_ = State::Seal; return true; }
        day_ = __builtin_ctz(days_) + 1;
        days_ &= days_ - 1;
        state_ = State::AddRows;
        return true;
    case State::AddRows:
        if (incoming_ < rows_.size() && rows_[incoming_].date == month_ * 100 + day_) {
            const auto admitted = writer_->append((*slices_)[rows_[incoming_].index]);
            if (admitted == OperationAdmission::Rejected) break;
            if (admitted == OperationAdmission::Accepted) ++incoming_;
            return true;
        }
        if (!(old_days_ & (uint32_t(1) << (day_ - 1)))) { state_ = State::AddRefs; return true; }
        if (reader_.state() != Page::Selected && !reader_.select(month_ / 100, month_ % 100)) break;
        if (!reader_.read_day(day_, *this)) break;
        state_ = State::Copy;
        return true;
    case State::Copy:
        if (!copy_rows_.empty() || !copy_refs_.empty()) {
            const bool rows = !copy_rows_.empty();
            const auto admitted = rows ? writer_->append(copy_rows_[queued_]) :
                writer_->append_reference(day_, copy_refs_[queued_].data());
            if (admitted == OperationAdmission::Rejected) break;
            if (admitted == OperationAdmission::Accepted &&
                ++queued_ == (rows ? copy_rows_.size() : copy_refs_.size())) {
                queued_ = 0;
                copy_rows_.clear();
                copy_refs_.clear();
            }
            return true;
        }
        if (reader_.state() != Page::DayReady) return reader_.poll();
        state_ = State::AddRefs;
        return true;
    case State::AddRefs:
        if (ref_ < refs_.size() && refs_[ref_].date == month_ * 100 + day_) {
            const auto admitted = writer_->append_reference(day_, (*slices_)[refs_[ref_].index].id);
            if (admitted == OperationAdmission::Busy) return true;
            if (admitted == OperationAdmission::Rejected) break;
            ++ref_;
            return true;
        }
        state_ = State::Day;
        return true;
    case State::Seal: {
        uint32_t verify_csv = 0;
        if (month_ == source_month_) for (unsigned d = 0; d < changed_bins_.size(); ++d)
            if (changed_bins_[d]) verify_csv |= uint32_t(1) << d;
        if (!writer_->finish_page(witness_, shallow_, verify_csv)) break;
        state_ = State::Staged;
        return true;
    }
    case State::Staged:
        if (writer_->state() != Page::Staged) return writer_->poll();
        if (++next_ < affected_.size()) { state_ = State::Month; return true; }
        if (!writer_->commit()) break;
        state_ = State::Commit;
        return true;
    case State::Commit: {
        if (writer_->state() != Page::HeadWrite) break;
        const auto worked = writer_->poll();
        if (writer_->state() == Page::Ready) finish(State::Done);
        return worked;
    }
    default: return false;
    }

    finish(State::Failed);
    return true;
} catch (const std::bad_alloc &) { finish(State::Failed); return true; }

}  // namespace aircannect
