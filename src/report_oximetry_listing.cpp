#include "report_oximetry_listing.h"
#include "report_input_signature.h"

namespace aircannect {

uint64_t ReportOximetryListing::Month::witness(uint64_t projection_evidence) const {
    if (!files_ || !projection_evidence) return 0;
    uint64_t sum = 0, count = 0;
    StorageScanEntryView e;
    for (size_t i = 0; i < files_->size(); ++i) {
        std::string_view source, suffix, id;
        if (!files_->entry(i, e)) return 0;
        if (e.directory || !oximetry_archive_path(e.path, source, suffix)) continue;
        const auto kind = oximetry_recording_file(source, suffix, id);
        if (kind != OximetryArchiveFile::LiveCsv && kind != OximetryArchiveFile::RingBin &&
            kind != OximetryArchiveFile::RingCsv) continue;

        uint64_t token = static_cast<unsigned>(kind);
        for (const unsigned char c : id) token = report_input_mix(token, c);
        sum += report_input_mix(token, report_input_mix(e.size, e.modified));
        ++count;
    }

    const uint64_t value = report_input_mix(projection_evidence, report_input_mix(sum, count));
    return value ? value : 1;
}

struct ReportOximetryListing::Dates final : StorageScanVisitor {
    ReportCalendarDays days;
    struct Group { int32_t first; uint64_t token; };
    std::vector<Group, LargeAllocator<Group>> groups;
    bool clock = false, complete = true;

    bool collect(const StorageScanEntryView &e) noexcept override {
        std::string_view source, suffix;
        if (!oximetry_archive_path(e.path, source, suffix)) return false;
        if (e.directory && suffix == "clock") clock = true;
        const bool marker = !e.directory && suffix.size() == 12 && suffix.substr(8) == OximetryDayRevisionSuffix;
        if ((!marker && (!e.directory || suffix.size() != 8))) return false;
        char text[9]{};
        suffix.copy(text, 8);
        SleepDayId day;
        if (!SleepDayId::from_yyyymmdd(text, day)) return false;
        try {
            if (!marker) days.set(day, true);
            const auto first = day.epoch_days() - (text[6] - '0') * 10 - (text[7] - '0') + 1;
            auto it = std::lower_bound(groups.begin(), groups.end(), first,
                [](const auto &g, auto key) { return g.first < key; });
            if (it == groups.end() || it->first != first) it = groups.insert(it, {first, 1});
            it->token += report_input_mix(day.epoch_days() * 2 + marker, report_input_mix(e.size, e.modified));
        } catch (const std::bad_alloc &) { complete = false; }
        return false;
    }
};

void ReportOximetryListing::start(const ReportOximetryChange &scope) {
    *this = {};
    month_ = {};
    source_ = scope.source;
    exact_day_ = scope.directory_day;
    exact_clock_ = scope.clock_file;
    step_ = source_.empty() ? Step::Sources :
        (!exact_day_.empty() || !exact_clock_.empty() ? Step::Exact : Step::Days);
    if (!exact_clock_.empty() && exact_day_.empty()) {
        path_ = std::string(OximetryArchiveRoot) + "/" + source_ + "/" +
            exact_clock_.substr(0, exact_clock_.rfind('/'));
        step_ = Step::ClockDirectory;
    }
}

unsigned ReportOximetryListing::clock_year(std::string_view path) {
    std::string_view source, suffix;
    if (!oximetry_archive_path(path, source, suffix) || suffix.size() < 10 ||
        suffix.substr(0, 6) != "clock/" || (suffix.size() > 10 && suffix[10] != '/')) return 1;
    unsigned year = 0;
    for (const char digit : suffix.substr(6, 4)) {
        if (digit < '0' || digit > '9') return 1;
        year = year * 10 + digit - '0';
    }
    return std::max(1u, year);
}

void ReportOximetryListing::start_clock_year(std::string_view source, unsigned year, bool present) {
    *this = {};
    source_ = source;
    clock_year_ = year;
    path_ = std::string(OximetryArchiveRoot) + "/" + source_ + "/clock";
    if (year != 1) {
        char text[8];
        snprintf(text, sizeof(text), "/%04u", year);
        path_ += text;
    }
    step_ = present ? Step::ClockDirectory : Step::ClockEntries;
}

bool ReportOximetryListing::start_day(std::string_view source, SleepDayId date) {
    if (!oximetry_source_valid(source) || !date.valid()) return false;
    char name[9];
    date.format_yyyymmdd(name, sizeof(name));
    start(ReportOximetryChange::published(true, source, name));
    month_.source_ = source;
    month_.date_ = date;
    month_.single_day_ = true;
    return true;
}

ReportOximetryListing::Result ReportOximetryListing::next(
    StorageScanPort &port, uint32_t generation, OperationTicket &ticket,
    Snapshot &batch, size_t &first, size_t &past) {
    month_.files_.reset();
    if (step_ == Step::End) return Result::End;

    if (step_ == Step::SelectSource) {
        StorageScanEntryView e;
        while (sources_ && sources_->entry(source_index_++, e)) {
            const std::string_view path(e.path);
            if (!e.directory || path.size() <= sizeof(OximetryArchiveRoot)) continue;
            const auto name = path.substr(sizeof(OximetryArchiveRoot));
            if (!oximetry_source_valid(name)) continue;
            source_ = name;
            step_ = Step::Days;
            return Result::Progress;
        }
        step_ = Step::End;
        return Result::End;
    }

    if (step_ == Step::SelectMonth) {
        if (!next_day_.valid()) {
            dates_.reset();
            step_ = Step::SelectSource;
            return Result::Progress;
        }
        int year;
        unsigned month, day;
        calendar_civil_from_days(next_day_.epoch_days(), year, month, day);
        const auto first_day = next_day_.epoch_days() - int(day) + 1;
        month_.source_ = source_;
        month_.date_ = next_day_;
        const auto group = std::lower_bound(dates_->groups.begin(), dates_->groups.end(), first_day,
            [](const auto &g, auto first) { return g.first < first; });
        month_.shallow_ = group == dates_->groups.end() || group->first != first_day ? 0 : group->token;
        if (verified_ && month_.shallow_ && verified_(next_day_, month_.shallow_)) {
            next_day_ = dates_->days.nearest(first_day - 1, false);
            return Result::Progress;
        }

        children_ = std::allocate_shared<StorageScanChildren>(LargeAllocator<StorageScanChildren>());
        do {
            char text[9]{};
            next_day_.format_yyyymmdd(text, sizeof(text));
            children_->emplace_back(text);
            next_day_ = dates_->days.nearest(next_day_.epoch_days() - 1, false);
        } while (next_day_.valid() && next_day_.epoch_days() >= first_day);
        step_ = Step::Month;
    }

    // Keep the original depth-first observation order, including clocks on
    // older cards which are not partitioned by year/month.
    if (step_ == Step::ClockEntries) {
        if (clocks_.empty()) {
            step_ = exact_clock_.empty() && !clock_year_ ? Step::SelectMonth : Step::End;
            return Result::ClocksVerified;
        }
        auto &frame = clocks_.back();
        StorageScanEntryView e;
        const size_t start = frame.cursor;
        size_t bytes = 0;
        while (frame.directory->entry(frame.cursor, e) && !e.directory &&
               frame.cursor - start < 32 && (frame.cursor == start || bytes + e.size <= 32768)) {
            bytes += e.size;
            ++frame.cursor;
        }
        if (frame.cursor != start) {
            if (frame.skip) return Result::Progress;
            batch = frame.directory;
            first = start;
            past = frame.cursor;
            clock_group_ = frame.path;
            clock_part_ = frame.part++;
            return Result::Batch;
        }
        if (frame.directory->entry(frame.cursor, e)) {
            ++frame.cursor;
            if (exact_clock_.empty() && frame.path != e.path &&
                (!clock_year_ || clock_year(e.path) == clock_year_)) {
                path_ = e.path;
                step_ = Step::ClockDirectory;
            }
        } else clocks_.pop_back();
        return Result::Progress;
    }

    if (!ticket.valid()) {
        const std::string root = source_.empty() ? OximetryArchiveRoot :
            std::string(OximetryArchiveRoot) + "/" + source_;
        StorageScanRoot roots[2] = {{root.c_str(), false}};
        size_t count = 1;
        std::string day, clock;
        bool directories = false;
        std::shared_ptr<StorageScanVisitor> visitor;
        switch (step_) {
        case Step::Sources: directories = true; break;
        case Step::Days:
            if (!dates_) dates_ = std::allocate_shared<Dates>(LargeAllocator<Dates>());
            visitor = dates_;
            directories = true;
            break;
        case Step::Month: roots[0].children = children_; break;
        case Step::ClockDirectory: roots[0].path = path_.c_str(); directories = true; break;
        case Step::Exact:
            count = 0;
            if (!exact_day_.empty()) {
                day = root + "/" + exact_day_;
                roots[count++] = {day.c_str(), false};
            }
            if (!exact_clock_.empty()) {
                clock = root + "/" + exact_clock_;
                roots[count++] = {clock.c_str(), false};
            }
            break;
        default: return Result::Failed;
        }
        const auto submit = port.request_scan({roots, count, directories, generation, nullptr, visitor});
        ticket = submit.ticket;
        return submit.accepted() ? Result::Progress :
            submit.admission == OperationAdmission::Busy ? Result::Busy : Result::Failed;
    }

    StorageScanCompletion done;
    if (!port.take_completion(ticket, done)) return Result::Busy;
    ticket = {};
    if (!done.snapshot || done.outcome.disposition != OperationDisposition::Succeeded) return Result::Failed;
    switch (step_) {
    case Step::Sources:
        sources_ = std::move(done.snapshot);
        step_ = Step::SelectSource;
        break;
    case Step::Days:
        if (!dates_->complete) return Result::Failed;
        // A missing physical month has no directory entry to visit. Its
        // old page is checked by the same authoritative listing.
        for (auto day = previous_.nearest(INT32_MIN, true); day.valid();
             day = previous_.nearest(day.epoch_days() + 1, true)) dates_->days.set(day, true);
        next_day_ = dates_->days.nearest(INT32_MAX, false);
        step_ = skip_clock_tree_ ? Step::SelectMonth :
            dates_->clock ? Step::ClockDirectory : Step::ClockEntries;
        if (dates_->clock) path_ = std::string(OximetryArchiveRoot) + "/" + source_ + "/clock";
        break;
    case Step::ClockDirectory: {
        uint64_t witness = 0;
        StorageScanEntryView e;
        for (size_t i = 0; done.snapshot->entry(i, e); ++i) {
            if (e.directory) continue;
            uint64_t token = report_input_mix(e.size, e.modified);
            for (const unsigned char c : std::string_view(e.path)) token = report_input_mix(token, c);
            witness += token;
        }
        const bool skip = verify_clocks_ && verify_clocks_(path_, witness);
        clocks_.push_back({std::move(done.snapshot), 0, path_, 0, skip});
        step_ = Step::ClockEntries;
        break;
    }
    case Step::Month:
    case Step::Exact:
        children_.reset();
        first = 0;
        past = done.snapshot->size();
        batch = std::move(done.snapshot);
        if (step_ == Step::Month || month_.single_day_) month_.files_ = batch;
        step_ = step_ == Step::Month ? Step::SelectMonth : Step::End;
        return Result::Batch;
    default: return Result::Failed;
    }
    return Result::Progress;
}

}  // namespace aircannect
