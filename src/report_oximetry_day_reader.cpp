#include "report_oximetry_day_reader.h"

namespace aircannect {

bool ReportOximetryDayReader::start(const ReportOximetryPages &source, SleepDayId day, Scope scope) {
    if (state_ != State::Idle || !day.valid() || !day.format_yyyymmdd(name_, sizeof(name_)))
        return false;
    if (!local_.read_committed(source) || !foreign_.read_committed(source)) {
        finish(State::Failed);
        return false;
    }

    try {
        result_ = std::allocate_shared<ReportOximetryCatalog>(LargeAllocator<ReportOximetryCatalog>());
    } catch (const std::bad_alloc &) { finish(State::Failed); return false; }
    directory_ = day_ = day;
    scope_ = scope;
    state_ = State::Select;
    return true;
}

void ReportOximetryDayReader::finish(State next) {
    if (next != State::Done) {
        local_.release();
        foreign_.release();
    }
    count_ = 0;
    following_ = foreign_read_ = false;
    if (next != State::Done) result_.reset();
    state_ = next;
}

void ReportOximetryDayReader::reset() { finish(State::Idle); }

std::shared_ptr<ReportOximetryCatalog> ReportOximetryDayReader::take() {
    if (state_ != State::Done) return {};
    auto rows = local_.current() ? std::move(result_) : nullptr;
    reset();
    return rows;
}

bool ReportOximetryDayReader::recording(const ReportOximetryRecording &row) {
    if (scope_ == Scope::SleepDay && strcmp(row.day, name_)) return true;
    if (foreign_read_) {
        bool wanted = false;
        for (size_t i = 0; i < count_; ++i) {
            if (strcmp(refs_[i].id, row.id)) continue;
            refs_[i].found = wanted = true;
        }
        if (!wanted) return true;
    }
    result_->insert_sorted(row);
    return true;
}

bool ReportOximetryDayReader::reference(std::string_view id) {
    if (count_ == Batch) return false;
    auto &ref = refs_[count_++];
    ref = {};
    memcpy(ref.id, id.data(), id.size());
    char date[9]{};
    memcpy(date, ref.id + (id.size() == 36 ? 5 : 0), 8);
    return SleepDayId::from_yyyymmdd(date, ref.directory);
}

bool ReportOximetryDayReader::pause_references() const { return count_ == Batch; }

bool ReportOximetryDayReader::poll() try {
    using Page = ReportOximetryPages::State;
    if (state_ == State::Idle || state_ == State::Done || state_ == State::Failed) return false;
    auto &cursor = foreign_read_ ? foreign_ : local_;
    if (cursor.state() == Page::Failed || !cursor.current()) { finish(State::Failed); return true; }

    int year;
    unsigned month, dom;
    calendar_civil_from_days(directory_.epoch_days(), year, month, dom);
    if (state_ == State::Select) {
        if (!cursor.select(year, month)) { finish(State::Failed); return true; }
        state_ = State::Start;
        return true;
    }
    if (state_ == State::Start) {
        if (cursor.state() != Page::Selected) return cursor.poll();
        if (!cursor.read_day(dom, *this, scope_ == Scope::SleepDay && !following_ && !foreign_read_))
            finish(State::Failed);
        else state_ = State::Read;
        return true;
    }

    if (!foreign_read_ && count_) {
        local_resume_ = state_;
        foreign_read_ = true;
        directory_ = refs_[0].directory;
        state_ = State::Select;
        return true;
    }
    if (cursor.state() != Page::DayReady) return cursor.poll();

    if (foreign_read_) {
        size_t remain = 0;
        for (size_t i = 0; i < count_; ++i) {
            if (refs_[i].directory != directory_) refs_[remain++] = refs_[i];
            else if (!refs_[i].found) { finish(State::Failed); return true; }
        }
        count_ = remain;
        if (count_) {
            directory_ = refs_[0].directory;
            state_ = State::Select;
        } else {
            foreign_read_ = false;
            directory_ = day_;
            state_ = local_resume_;
        }
    } else if (scope_ == Scope::SleepDay && !following_ &&
               SleepDayId::from_epoch_days(day_.epoch_days() + 1, directory_)) {
        following_ = true;
        state_ = State::Select;
    } else {
        result_->index_recording_days();
        finish(State::Done);
    }
    return true;
} catch (const std::bad_alloc &) {
    finish(State::Failed);
    return true;
}

}  // namespace aircannect
