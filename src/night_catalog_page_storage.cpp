#include "night_catalog_page_storage.h"

#include <algorithm>
#include <cstring>

#include "calendar_utils.h"
#include "memory_manager.h"
#include "night_catalog_builder.h"
#include "report_signal_store_catalog_service.h"
#include "string_util.h"

namespace aircannect {

void NightCatalogPageCursor::reset() {
    storage_ = nullptr;
    first_ = month_ = 0;
    directory_ = {};
    pending_.reset();
    state_ = State::Idle;
}

bool NightCatalogPageCursor::start(NightCatalogPageStorage &storage, SleepDayId first, SleepDayId last) {
    using Page = NightCatalogPageStorage::State;
    if (storage.state() != Page::Ready && storage.state() != Page::Directory &&
        storage.state() != Page::Loaded) return false;
    if (first.valid() && last.valid() && last < first) return false;

    reset();
    const auto key = [](SleepDayId day, unsigned fallback) {
        int year;
        unsigned month, dom;
        if (!day.valid()) return fallback;
        calendar_civil_from_days(day.epoch_days(), year, month, dom);
        return unsigned(year) * 12 + month - 1;
    };
    first_ = key(first, 12);
    month_ = key(last, 9999 * 12 + 11);
    storage_ = &storage;
    state_ = State::Select;
    return true;
}

bool NightCatalogPageCursor::poll() {
    using Page = NightCatalogPageStorage::State;
    if (!storage_ || state_ == State::End || state_ == State::Failed || state_ == State::Available) return false;
    if (storage_->state() == Page::Error) { state_ = State::Failed; return true; }
    if (state_ == State::Year) {
        if (!storage_->directory()) return storage_->poll();
        directory_ = *storage_->directory();
        state_ = State::Select;
    }
    if (state_ == State::Read) {
        if (!storage_->loaded()) return storage_->poll();
        pending_ = storage_->loaded()->records();
        state_ = pending_ ? State::Available : State::Failed;
        return true;
    }

    while (month_ >= first_) {
        const unsigned year = month_ / 12;
        if (directory_.year != year) {
            if (!storage_->head().slot(year)) {
                month_ = year * 12 - 1;
                continue;
            }
            state_ = storage_->load_year(year) ? State::Year : State::Failed;
            return true;
        }
        const unsigned month = month_-- % 12 + 1;
        if (!directory_.months[month - 1].present) continue;

        SleepDayId day;
        SleepDayId::from_epoch_days(calendar_days_from_civil(year, month, 1), day);
        state_ = storage_->load(day) ? State::Read : State::Failed;
        return true;
    }
    state_ = State::End;
    return true;
}

std::shared_ptr<const NightCatalog> NightCatalogPageCursor::take() {
    if (state_ != State::Available) return {};
    state_ = State::Select;
    return std::move(pending_);
}

NightCatalogPageStorage::~NightCatalogPageStorage() {
    forget_media();
}

void NightCatalogPageStorage::forget_media() {
    directory_.reset();
    calendar_metadata_.reset();
    unchecked_visibility_ = unchecked_metadata_ = 0;
    leaf_.forget_media();
    pin_.cancel();
    pinned_date_.reset();
    staged_store_.reset();
    reading_date_ = {};
    layout_wire_.reset();
    first_v9_adoption_ = false;
    import_store_.reset();
    pin_started_ = false;
    source_cursor_ = unavailable_ = 0;
    if (ticket_.valid() && writes_) writes_->abandon(ticket_);
    ticket_ = {};
    write_ = {};
    head_ = draft_ = {};
    available_ = false;
    visible_.reset();
    draft_visible_.reset();
    present_.reset();
    draft_present_.reset();
    counts_ = draft_counts_ = {};
    next_year_ = 1;
    NightCatalogAvailableYears().swap(available_years_);
    NightCatalogChangedDates().swap(staged_changes_);
    release_cache();
    year_ = {};
    page_ = {};
    month_ = last_staged_ = generation_ = 0;
    state_ = State::Idle;
}

void NightCatalogPageStorage::invalidate_index() {
    // On the same card a missing committed head is not a first upgrade.
    auto head = head_;
    forget_media();
    head_ = std::move(head);
}

void NightCatalogPageStorage::begin(StorageReadPort &reads, StorageAtomicWritePort &writes,
                                    NightCatalogCommitObserver *observer) {
    forget_media();
    reads_ = &reads;
    writes_ = &writes;
    observer_ = observer;
    directory_.begin(reads);
}

void NightCatalogPageStorage::read_committed(StorageReadPort &reads, const NightCatalogHead &head,
                                            uint32_t generation) {
    forget_media();
    reads_ = &reads;
    writes_ = nullptr;
    observer_ = nullptr;
    directory_.begin(reads);
    leaf_.begin(reads);

    generation_ = generation;
    head_ = draft_ = head;
    state_ = State::Ready;
}

void NightCatalogPageStorage::publish_availability() {
    // The old snapshot remains readable, but cannot satisfy a remount if
    // reading this head's selected directories fails halfway through.
    available_ = false;
    available_years_.clear();
    next_year_ = 1;
    draft_counts_ = {};
    if (observer_) {
        try {
            draft_visible_ = std::allocate_shared<ReportCalendarDays>(LargeAllocator<ReportCalendarDays>());
            draft_present_ = std::allocate_shared<ReportCalendarDays>(LargeAllocator<ReportCalendarDays>());
        } catch (const std::bad_alloc &) { fail(); return; }
    }
    if (observer_ && head_.bytes()) {
        state_ = State::Availability;
        return;
    }

    accept_availability();
}

void NightCatalogPageStorage::accept_availability() {
    available_ = true;
    visible_ = std::move(draft_visible_);
    present_ = std::move(draft_present_);
    counts_ = draft_counts_;
    if (observer_) observer_->months_available(head_, available_years_);
}

SleepDayId NightCatalogPageStorage::newest_month_with_resolved_night() const {
    SleepDayId newest;
    unsigned newest_year = 0;
    for (const auto &year : available_years_) {
        if (year.year <= newest_year) continue;
        for (unsigned m = 12; m; --m) {
            const auto &ref = year.months[m - 1];
            if (__builtin_popcount(ref.present) <= ref.unresolved) continue;

            const auto last_present = 32 - __builtin_clz(ref.present);
            SleepDayId::from_epoch_days(calendar_days_from_civil(year.year, m, last_present), newest);
            newest_year = year.year;
            break;
        }
    }
    return newest;
}

uint64_t NightCatalogPageStorage::month_version(SleepDayId day) const {
    const auto *ref = committed_month(day);
    return ref ? ref->version : 0;
}

const NightCatalogMonthRef *NightCatalogPageStorage::committed_month(SleepDayId day) const {
    int year;
    unsigned month, dom;
    if (!day.valid() || !calendar_civil_from_days(day.epoch_days(), year, month, dom)) return nullptr;
    for (const auto &directory : available_years_) {
        if (directory.year == year) return &directory.months[month - 1];
    }
    return nullptr;
}

bool NightCatalogPageStorage::diagnostic_counts(uint32_t &conflicts, uint32_t &unresolved) const {
    if (!present_) return false;
    conflicts = counts_.conflicts;
    unresolved = counts_.unresolved;
    return true;
}

bool NightCatalogPageStorage::poll_availability() {
    if (directory_.status().state != StorageBoundedFileLoadState::Idle) {
        const bool worked = directory_.poll();
        if (!directory_.status().terminal()) return worked;

        const auto size = directory_.status().file_size;
        auto bytes = directory_.take_completed();
        NightCatalogYear accepted;
        if (!bytes || size != bytes->size() ||
            !NightCatalogYear::decode(next_year_, bytes->data(), bytes->size(), accepted)) {
            fail();
            return true;
        }

        try {
            available_years_.push_back(accepted);
            for (unsigned m = 0; m < 12; ++m) {
                const auto &ref = accepted.months[m];
                draft_counts_.conflicts += ref.conflicts;
                draft_counts_.unresolved += ref.unresolved;

                const auto present = ref.present;
                if (present) draft_present_->set_month_days(next_year_, m + 1, present, present);
                const auto mask = accepted.months[m].visible;
                if (mask) draft_visible_->set_month_days(next_year_, m + 1, mask, mask);
            }
        }
        catch (const std::bad_alloc &) { fail(); return true; }
        ++next_year_;
    }

    while (next_year_ <= 9999 && !head_.slot(next_year_)) ++next_year_;
    if (next_year_ > 9999) {
        state_ = State::Ready;
        accept_availability();
        return true;
    }

    char path[AC_STORAGE_PATH_MAX];
    if (!NightCatalogHead::year_path(next_year_, head_.slot(next_year_), path, sizeof(path)) ||
        directory_.start(path, NightCatalogYear::WireBytes, generation_,
                         StorageReadLane::Report, true) != OperationAdmission::Accepted) fail();
    return true;
}

bool NightCatalogPageStorage::mount(uint32_t generation) {
    if ((state_ != State::Idle && state_ != State::Error) ||
        !writes_ || !writes_->recovery_complete()) return false;
    if (directory_.start(NightCatalogHead::Path, NightCatalogHead::WireBytes, generation,
                         StorageReadLane::Report, true) != OperationAdmission::Accepted) return false;

    begin_media(generation);
    state_ = State::Head;
    return true;
}

void NightCatalogPageStorage::begin_media(uint32_t generation) {
    leaf_.begin(*reads_);
    calendar_metadata_.begin(*reads_);
    pin_.begin(*reads_, *writes_);
    generation_ = generation;
}

bool NightCatalogPageStorage::load(SleepDayId day) {
    int year;
    unsigned month, dom;
    if (!day.valid() || !calendar_civil_from_days(day.epoch_days(), year, month, dom)) return false;
    if (last_staged_ && unsigned(year) * 12 + month >= last_staged_) return false;

    return select(year, month);
}

bool NightCatalogPageStorage::load_year(unsigned year) {
    return year && year <= 9999 && select(year, 0);
}

bool NightCatalogPageStorage::select(unsigned year, unsigned month) {
    if (state_ != State::Ready && state_ != State::Directory &&
        state_ != State::Loaded && state_ != State::Staged) return false;

    page_ = {};
    month_ = month;
    unchecked_visibility_ = unchecked_metadata_ = 0;
    if (year_.year == year) return start_page();
    year_ = {};
    year_.year = year;

    const uint8_t slot = draft_.slot(year);
    if (!slot) return start_page();

    char path[AC_STORAGE_PATH_MAX];
    if (!NightCatalogHead::year_path(year, slot, path, sizeof(path)) ||
        directory_.start(path, NightCatalogYear::WireBytes, generation_,
                         StorageReadLane::Report, true) != OperationAdmission::Accepted) {
        fail();
        return false;
    }
    state_ = State::Year;
    return true;
}

bool NightCatalogPageStorage::start_page() {
    if (!month_) {
        state_ = State::Directory;
        return true;
    }
    const auto &ref = year_.months[month_ - 1];
    if (ref.slot) {
        const unsigned key = year_.year * 12u + month_;
        for (const auto &cached : cache_) {
            if (cached.key == key && cached.records &&
                page_.open(year_.year, month_, ref, cached.records)) {
                state_ = State::Loaded;
                return true;
            }
        }
        state_ = State::StartPage;
    } else if (page_.open(year_.year, month_, ref, {})) {
        state_ = State::Loaded;
    } else {
        fail();
        return false;
    }
    return true;
}

bool NightCatalogPageStorage::release_cache() {
    bool released = false;
    for (auto &entry : cache_) {
        if (entry.records) released = true;
        entry = {};
    }
    return released;
}

void NightCatalogPageStorage::remember_page() {
    const auto &records = page_.records();
    const size_t budget = Memory::buffer_budget(64 * 1024, 16 * 1024);
    if (!records || last_staged_ || records->storage_bytes() > budget) return;

    size_t retained = records->storage_bytes();
    for (size_t i = 0; i + 1 < 3; ++i) {
        if (cache_[i].records) retained += cache_[i].records->storage_bytes();
        if (retained > budget) cache_[i] = {};
    }
    cache_[2] = std::move(cache_[1]);
    cache_[1] = std::move(cache_[0]);
    cache_[0] = {year_.year * 12u + month_, records};
}

void NightCatalogPageStorage::fail(const char *error) {
    copy_cstr(error_, sizeof(error_), error);

    // Keep serving the last accepted directory. The head must be reread
    // before reusing a slot whose write might have reached the card.
    auto head = head_;
    auto years = std::move(available_years_);
    auto present = present_, visible = visible_;
    const auto counts = counts_;
    const auto generation = generation_;
    const bool available = available_;
    forget_media();
    head_ = draft_ = std::move(head);
    available_years_ = std::move(years);
    visible_ = std::move(visible);
    present_ = std::move(present);
    counts_ = draft_counts_ = counts;
    available_ = available;
    generation_ = generation;
    state_ = State::Error;
}

bool NightCatalogPageStorage::schedule_write(const char *path,
        std::shared_ptr<const LargeByteBuffer> bytes, State phase) {
    if (!bytes) { fail(); return false; }

    write_ = {};
    write_.path = path;
    write_.bytes = std::move(bytes);
    write_.generation = generation_;
    write_.lane = StorageAtomicWriteLane::Maintenance;
    state_ = phase;
    return true;
}

bool NightCatalogPageStorage::stage_layout_source(const NightCatalog &source, StorageWritePayload wire,
        const ReportSignalStoreCatalog *store, const char *unmoved_winner) {
    if (state_ != State::Loaded || source.size() != 1 || !wire.bytes) return false;
    const auto &row = *source.record(0);
    if (page_.removed(row.sleep_day) || (page_.records() && page_.records()->find(row.sleep_day))) return false;

    const auto offset = row.sleep_day.epoch_days() - calendar_days_from_civil(year_.year, month_, 1);
    if (offset < 0 || offset >= 31) return false;
    const auto bit = uint32_t(1) << offset;
    auto compact = NightCatalogBuilder::index(source, true);
    const bool visible = calendar_visible(row, unmoved_winner ? nullptr : store);
    if (!compact || !page_.apply_changes(*compact, bit, 0, visible ? bit : 0)) {
        return false;
    }

    // The canonical directory still belongs to the loser until layout moves it.
    if (unmoved_winner && (unchecked_visibility_ & bit) &&
        calendar_metadata_.start(row.sleep_day, generation_, StorageReadLane::Maintenance,
                                 true, unmoved_winner) != OperationAdmission::Accepted) {
        fail();
        return false;
    }

    layout_wire_ = std::move(wire);
    return stage();
}

OperationAdmission NightCatalogPageStorage::read_staged_date(
        const NightCatalogStagedDate &date, std::shared_ptr<const ReportSignalStoreCatalog> store) {
    if (state_ != State::Loaded) return OperationAdmission::Rejected;
    if (date.historical_only && page_.removed(date.sleep_day)) return OperationAdmission::Accepted;

    char path[AC_STORAGE_PATH_MAX];
    const bool named = date.size ? NightCatalogStagedDate::scratch_path(date.sleep_day, path, sizeof(path))
        : NightCatalogFileCodec::sources_path(date.sleep_day, path, sizeof(path));
    if (!named) return OperationAdmission::Rejected;

    const auto admission = leaf_.start_load(path, date.sleep_day, generation_, StorageReadLane::Maintenance,
                                            NightCatalogStoreService::ReadScope::PreserveWire);
    if (admission == OperationAdmission::Accepted) {
        reading_date_ = date;
        staged_store_ = std::move(store);
        state_ = State::ReadStagedDate;
    }
    return admission;
}

bool NightCatalogPageStorage::poll_staged_date() {
    if (state_ == State::ReadStagedDate) {
        const bool worked = leaf_.poll();
        if (leaf_.active()) return worked;

        auto source = leaf_.take_snapshot();
        auto wire = leaf_.take_preserved_wire();
        const auto *row = source ? source->record(0) : nullptr;

        if (leaf_.status().state != NightCatalogStoreState::Ready || !row || !wire.bytes ||
            (reading_date_.size && wire.size() != reading_date_.size) ||
            row->source_revision.value() != reading_date_.source_revision ||
            row->source_flags != reading_date_.source_flags) {
            fail();
            return true;
        }

        // Pin the bytes we just accepted, including an older v9 encoding.
        // Only the compact row survives the immutable description write.
        pinned_date_ = NightCatalogBuilder::index(*source, true);
        if (!pinned_date_ || !pin_.start(pinned_date_, row->sleep_day, generation_, false, std::move(wire))) {
            fail();
        } else state_ = State::PinStagedDate;
        return true;
    }

    const bool worked = pin_.poll();
    using Pin = NightCatalogSourcePin::State;
    if (pin_.state() == Pin::Failed || pin_.state() == Pin::Unavailable) {
        fail(pin_.error());
        return true;
    }
    if (pin_.state() != Pin::Ready) return worked;

    const bool visible = calendar_visible(*pinned_date_->record(0), staged_store_.get());
    if (!page_.apply_pinned(*pinned_date_, visible)) { fail(); return true; }
    pinned_date_.reset();
    staged_store_.reset();
    state_ = State::Loaded;
    return true;
}

bool NightCatalogPageStorage::stage(uint64_t verified_inputs, uint32_t group, uint64_t listing_witness,
                                    uint32_t metadata_days, uint64_t metadata_listing) {
    if (!writes_ || state_ != State::Loaded) return false;
    auto &ref = page_.ref_;
    const auto &old = year_.months[month_ - 1];
    const bool page_changed = ref.slot != old.slot;
    if ((verified_inputs == 0) != (group == 0)) return false;
    ref.ready_days &= ref.present & ~page_.written_days();
    if (verified_inputs) {
        ref.ready_days = 0;
        ref.metadata_listing = metadata_listing;
        unchecked_metadata_ = metadata_days & ref.present;
    }
    if (verified_inputs || page_changed || ref.removed != old.removed || ref.visible != old.visible) {
        ref.input_signature = verified_inputs;
        // A foreground edit invalidates the proof, not the dependency. If
        // the old clock link went away its other end still has to be checked.
        ref.input_group = verified_inputs ? group : old.input_group;
        ref.listing_witness = listing_witness;
    }
    if (!page_changed && ref.removed == old.removed && ref.visible == old.visible) return stage_year();

    // Layout can create the first head before legacy migration on this mount.
    // An ordinary publication is not part of that recovery.
    if (!page_.imported() && !layout_wire_.bytes) first_v9_adoption_ = false;
    if (!ref.slot || !page_changed) return stage_year();

    state_ = State::PinSources;
    source_cursor_ = 0;
    return true;
}

bool NightCatalogPageStorage::calendar_visible(const NightCatalogRecord &row, const ReportSignalStoreCatalog *store) {
    const int offset = row.sleep_day.epoch_days() - page_.first_.epoch_days();
    if (offset < 0 || offset >= 31) return false;
    const auto bit = uint32_t(1) << offset;

    bool needs_metadata;
    const bool visible = report_calendar_night_visible(row, store, &needs_metadata);
    if (needs_metadata) unchecked_visibility_ |= bit;
    else unchecked_visibility_ &= ~bit;
    return visible;
}

bool NightCatalogPageStorage::poll_visibility() {
    const unsigned offset = __builtin_ctz(unchecked_visibility_ | unchecked_metadata_);
    const uint32_t bit = uint32_t(1) << offset;
    SleepDayId day;
    SleepDayId::from_epoch_days(page_.first_.epoch_days() + offset, day);
    const auto *row = page_.records() ? page_.records()->find(day) : nullptr;
    if (!row) { fail(); return true; }

    ReportCalendarLookup result;
    bool ready = false;
    const bool worked = poll_report_calendar_lookup(calendar_metadata_, day, row->source_revision,
        generation_, StorageReadLane::Maintenance, result, &ready);

    if (result == ReportCalendarLookup::Pending) return worked;
    if (result == ReportCalendarLookup::Failed || ((unchecked_visibility_ & bit) &&
        !page_.set_visible(day, result == ReportCalendarLookup::Visible))) {
        fail();
        return true;
    }

    if (ready) page_.ref_.ready_days |= bit;
    unchecked_visibility_ &= ~bit;
    unchecked_metadata_ &= ~bit;
    if (!(unchecked_visibility_ | unchecked_metadata_)) stage_year();
    return true;
}

bool NightCatalogPageStorage::stage_year() {
    // First-adoption pinning can recover a different row. Publish the
    // visibility of the final page rather than the stale v9 index row.
    if (unchecked_visibility_ | unchecked_metadata_) {
        state_ = State::CheckVisibility;
        return true;
    }

    auto ref = page_.ref();
    const auto &records = page_.records();
    ref.conflicts = records ? records->time_conflict_nights() : 0;
    ref.unresolved = records ? records->unresolved_history_nights() : 0;
    ref.local_days = 0;
    ref.remote_end_ms = ref.present ? 0 : INT64_MIN;
    for (size_t i = 0; records && i < records->size(); ++i) {
        const auto &row = *records->record(i);
        const auto bit = uint32_t(1) << (row.sleep_day.epoch_days() - page_.first_.epoch_days());
        if (row.local_source_available()) ref.local_days |= bit;
        else if (!(bit & ref.ready_days)) ref.remote_end_ms = std::max(ref.remote_end_ms, row.day_end_ms);
    }

    const auto &old = year_.months[month_ - 1];
    const auto visibility_changed = old.visible ^ ref.visible;
    if (ref.slot == old.slot && ref.removed == old.removed && !visibility_changed &&
        ref.input_signature == old.input_signature && ref.input_group == old.input_group &&
        ref.listing_witness == old.listing_witness && ref.local_days == old.local_days &&
        ref.ready_days == old.ready_days && ref.remote_end_ms == old.remote_end_ms &&
        ref.metadata_listing == old.metadata_listing) {
        state_ = State::Staged;
        return true;
    }

    last_staged_ = unsigned(year_.year) * 12 + month_;
    if (old.version == UINT64_MAX) { fail("night_catalog_month_version_exhausted"); return false; }
    ref.version = old.version + 1;
    if (observer_ && available_) {
        draft_counts_.conflicts += ref.conflicts;
        draft_counts_.unresolved += ref.unresolved;
        draft_counts_.conflicts -= old.conflicts;
        draft_counts_.unresolved -= old.unresolved;

        const auto written = page_.written_days();
        try {
            if (std::none_of(available_years_.begin(), available_years_.end(),
                             [&](const auto &y) { return y.year == year_.year; })) {
                available_years_.emplace_back();
                available_years_.back().year = year_.year;
            }
            staged_changes_.push_back({year_.year, uint8_t(month_), written & ~old.present,
                                       (written | visibility_changed) & old.present & ref.present,
                                       ref.removed & ~old.removed, ref.visible & (written | visibility_changed),
                                       ref});
            if (const auto changed = old.present ^ ref.present) {
                if (!draft_present_) draft_present_ = std::allocate_shared<ReportCalendarDays>(
                    LargeAllocator<ReportCalendarDays>(), *present_);
                draft_present_->set_month_days(year_.year, month_, changed, ref.present);
            }
            if (visibility_changed) {
                if (!draft_visible_) draft_visible_ = std::allocate_shared<ReportCalendarDays>(
                    LargeAllocator<ReportCalendarDays>(), *visible_);
                draft_visible_->set_month_days(year_.year, month_, visibility_changed, ref.visible);
            }
        } catch (const std::bad_alloc &) { fail(); return false; }
    }

    year_.months[month_ - 1] = ref;
    char path[AC_STORAGE_PATH_MAX];
    if (!draft_.prepare_year(head_, year_.year, path, sizeof(path))) { fail(); return false; }

    return schedule_write(path, year_.encode(), State::WriteYear);
}

bool NightCatalogPageStorage::pin_sources() {
    using Pin = NightCatalogSourcePin::State;
    if (pin_started_) {
        const bool worked = pin_.poll();
        if (pin_.state() == Pin::Failed || (pin_.state() == Pin::Unavailable && !page_.imported())) {
            fail(pin_.error());
            return true;
        }
        if (pin_.state() != Pin::Ready && pin_.state() != Pin::Unavailable) return worked;
        if (pin_.state() == Pin::Unavailable) ++unavailable_;
        if (const auto recovered = pin_.take_recovered()) {
            const auto visible = calendar_visible(*recovered->record(0), import_store_.get());
            if (!page_.recover_imported_source(*recovered, visible)) { fail(); return true; }
        }
        pin_started_ = false;
        return true;
    }
    const auto &records = page_.records();
    while (records && source_cursor_ < records->size()) {
        const auto day = records->record(source_cursor_++)->sleep_day;
        if (!page_.needs_pin(day)) continue;
        pin_started_ = pin_.start(records, day, generation_, page_.imported() && first_v9_adoption_,
                                  std::move(layout_wire_));
        if (!pin_started_) fail();
        return true;
    }

    char path[AC_STORAGE_PATH_MAX];
    if (!NightCatalogHead::month_path(year_.year, month_, page_.ref().slot, path, sizeof(path)) ||
        !records) { fail(); return true; }

    schedule_write(path, NightCatalogFileCodec::encode(*records), State::WritePage);
    return true;
}

bool NightCatalogPageStorage::commit() {
    if (state_ != State::Staged && state_ != State::Ready && state_ != State::Directory) return false;
    if (!last_staged_) {
        state_ = State::Ready;
        return true;
    }

    return install_prepared(draft_);
}

bool NightCatalogPageStorage::install_prepared(NightCatalogHead head) {
    if (!writes_ || (state_ != State::Ready && state_ != State::Loaded && state_ != State::Staged && state_ != State::Directory) ||
        !head.bytes()) return false;

    draft_ = std::move(head);
    return schedule_write(NightCatalogHead::Path, draft_.bytes(), State::WriteHead);
}

OperationAdmission NightCatalogPageStorage::resume_prepared(NightCatalogHead head, uint32_t generation) {
    if (!head.bytes() || !generation || !reads_ || !writes_) return OperationAdmission::Rejected;
    if (!writes_->recovery_complete()) return OperationAdmission::Busy;

    // The redo journal is authoritative. Do not mount and publish the old
    // head between replaying its source-file jobs and installing the new one.
    if (state_ == State::Idle) {
        begin_media(generation);
        state_ = State::Ready;
    }

    first_v9_adoption_ = false;
    return install_prepared(std::move(head)) ? OperationAdmission::Accepted : OperationAdmission::Rejected;
}

bool NightCatalogPageStorage::complete_write() {
    if (!ticket_.valid()) {
        const auto submission = writes_->request_write(write_);
        if (submission.admission == OperationAdmission::Busy) return false;
        if (!submission.accepted()) fail();
        else ticket_ = submission.ticket;
        return true;
    }

    StorageAtomicWriteCompletion done;
    if (!writes_->take_completion(ticket_, done)) return false;
    ticket_ = {};

    if (done.outcome.disposition != OperationDisposition::Succeeded) {
        fail(done.error);
        return true;
    }
    if (done.bytes_written != write_.bytes->size()) { fail(); return true; }
    write_ = {};

    if (state_ == State::WritePage) {
        stage_year();
    } else if (state_ == State::WriteYear) {
        state_ = State::Staged;
    } else {
        // A replayed journal chooses a complete head, but this boot did not
        // observe its individual edits. Republish availability in that case.
        const bool announce_months = !available_ || !last_staged_;
        head_ = draft_;
        release_cache();
        year_ = {};
        page_ = {};
        last_staged_ = 0;
        state_ = State::Ready;
        if (announce_months) publish_availability();
        else if (observer_) {
            for (const auto &change : staged_changes_) {
                for (auto &directory : available_years_) {
                    if (directory.year == change.year) {
                        directory.months[change.month - 1] = change.installed;
                        break;
                    }
                }
            }
            counts_ = draft_counts_;
            staged_changes_.erase(std::remove_if(staged_changes_.begin(), staged_changes_.end(),
                [](const auto &month) { return !(month.added | month.changed | month.removed); }),
                staged_changes_.end());
            if (draft_visible_) visible_ = std::move(draft_visible_);
            if (draft_present_) present_ = std::move(draft_present_);
            if (!staged_changes_.empty())
                observer_->dates_committed(head_, std::move(staged_changes_));
        }
        NightCatalogChangedDates().swap(staged_changes_);
    }
    return true;
}

bool NightCatalogPublication::begin(NightCatalogPageStorage &target,
                                   std::shared_ptr<const ReportSignalStoreCatalog> store) {
    using Page = NightCatalogPageStorage::State;
    if (target_) return false;
    if (target.state() == Page::Error) {
        if (!target.mount(target.generation_)) return false;
    } else if (target.state() != Page::Ready && target.state() != Page::Loaded &&
               target.state() != Page::Directory) return false;

    store_ = std::move(store);
    target_ = &target;
    row_ = removal_ = 0;
    state_ = State::Select;
    return true;
}

bool NightCatalogPublication::start(NightCatalogPageStorage &target,
        std::shared_ptr<const NightCatalog> upserts, NightCatalogRemovedDates removals,
        std::shared_ptr<const ReportSignalStoreCatalog> store) {
    if (!upserts || std::any_of(removals.begin(), removals.end(), [](auto day) { return !day.valid(); }) ||
        !begin(target, std::move(store))) return false;

    std::sort(removals.begin(), removals.end(), [](auto a, auto b) { return b < a; });
    removals.erase(std::unique(removals.begin(), removals.end()), removals.end());
    removals_ = std::move(removals);
    upserts_ = std::move(upserts);
    if (!next_day().valid()) finish(State::Done);
    return true;
}

bool NightCatalogPublication::start_staged(NightCatalogPageStorage &target, NightCatalogStagedDates dates,
                                           std::shared_ptr<const ReportSignalStoreCatalog> store,
                                           uint64_t listing_witness) {
    if (target_) return false;
    if (dates.empty()) {
        finish(State::Done);
        return true;
    }

    // EDF and deferred Summary rows arrive in different passes. Only keys
    // need sorting; the private transaction visits each month exactly once.
    std::sort(dates.begin(), dates.end(), [](const auto &a, const auto &b) {
        if (a.publication_group != b.publication_group) return a.publication_group > b.publication_group;
        if (a.sleep_day != b.sleep_day) return b.sleep_day < a.sleep_day;
        return !a.verified_inputs && b.verified_inputs;
    });
    if (std::adjacent_find(dates.begin(), dates.end(), [](const auto &a, const auto &b) {
            return a.sleep_day == b.sleep_day && bool(a.verified_inputs) == bool(b.verified_inputs);
        }) != dates.end() || !begin(target, std::move(store))) return false;

    staged_ = std::move(dates);
    listing_witness_ = listing_witness;
    begin_group();
    return true;
}

void NightCatalogPublication::begin_group() {
    group_start_ = row_;
    group_end_ = row_ + 1;
    while (group_end_ < staged_.size() &&
           staged_[group_end_].publication_group == staged_[row_].publication_group) ++group_end_;
    staged_base_ = target_->head();
    state_ = State::Select;
}

SleepDayId NightCatalogPublication::next_day() const {
    if (!staged_.empty()) return row_ < group_end_ ? staged_[row_].sleep_day : SleepDayId{};
    const auto *r = upserts_->record(row_);
    const auto erased = removal_ < removals_.size() ? removals_[removal_] : SleepDayId{};
    return r && erased < r->sleep_day ? r->sleep_day : erased;
}

void NightCatalogPublication::finish(State state) {
    if (target_ && state != State::Done && target_->state() != NightCatalogPageStorage::State::Error)
        target_->fail();
    if (state == State::Failed) copy_cstr(error_, sizeof(error_), target_ ? target_->error() : nullptr);

    target_ = nullptr;
    NightCatalogStagedDates().swap(staged_);
    staged_base_ = {};
    NightCatalogRemovedDates().swap(removals_);
    upserts_.reset();
    store_.reset();
    state_ = state;
}

void NightCatalogPublication::cancel() { finish(State::Idle); }

bool NightCatalogPublication::park(NightCatalogStagedDates &remaining) {
    using Page = NightCatalogPageStorage::State;
    if (!target_ || staged_.empty() || !staged_.front().publication_group) return false;
    auto &pages = *target_;
    if (pages.state() != Page::Ready && pages.state() != Page::Loaded &&
        pages.state() != Page::Staged) return false;

    // Let an admitted head write finish before giving the writer away.
    if (state_ == State::Commit) {
        if (pages.state() != Page::Ready || row_ == staged_.size()) return false;
        group_start_ = row_;
    }

    pages.draft_ = pages.head_;
    pages.year_ = {};
    pages.page_ = {};
    pages.last_staged_ = pages.unchecked_visibility_ = pages.unchecked_metadata_ = 0;
    pages.draft_visible_.reset();
    pages.draft_present_.reset();
    pages.draft_counts_ = pages.counts_;
    pages.staged_changes_.clear();
    pages.state_ = Page::Ready;

    staged_.erase(staged_.begin(), staged_.begin() + group_start_);
    // The resumed discovery verifies the inputs again. Only source rows
    // can be resumed from scratch; a proof from the old scan cannot.
    staged_.erase(std::remove_if(staged_.begin(), staged_.end(),
        [](const auto &row) { return row.verified_inputs != 0; }), staged_.end());
    remaining = std::move(staged_);
    target_ = nullptr;
    finish(State::Idle);
    return true;
}

bool NightCatalogPublication::commit() {
    if (state_ != State::Prepared || !target_) return false;
    if (!target_->commit()) { finish(State::Failed); return false; }
    state_ = State::Commit;
    return true;
}

bool NightCatalogPublication::poll() {
    using Page = NightCatalogPageStorage::State;
    if (!target_) return false;
    if (target_->state() == Page::Error) { finish(State::Failed); return true; }

    if (state_ == State::Select) {
        if (target_->state() == Page::Head || target_->state() == Page::Availability)
            return target_->poll();

        // A remount after an uncertain head write can select a newer base.
        // An identical accepted head retains its immutable owner.
        if (!staged_.empty() && staged_base_.bytes() != target_->head().bytes()) {
            finish(State::Failed);
            return true;
        }

        const auto day = next_day();
        if (day.valid()) {
            int year;
            unsigned month, dom;
            calendar_civil_from_days(day.epoch_days(), year, month, dom);
            month_first_ = day.epoch_days() - static_cast<int32_t>(dom) + 1;
            if (!target_->load(day)) finish(State::Failed);
            else state_ = State::Load;
        } else state_ = State::Prepared;
        return true;
    }

    if (state_ == State::Load && target_->state() == Page::Loaded) {
        const auto first = month_first_;
        if (!staged_.empty()) {
            if (next_day().epoch_days() >= first) {
                if (staged_[row_].publication_group &&
                    target_->loaded()->ref().version != staged_[row_].base_version) {
                    target_->fail("night_catalog_refresh_base_changed");
                    finish(State::Failed);
                    return true;
                }
                if (staged_[row_].verified_inputs) {
                    const auto &review = staged_[row_++];
                    const auto witness = row_ == staged_.size() ? listing_witness_ : 0;
                    if (review.sleep_day.epoch_days() != first ||
                        !target_->stage(review.verified_inputs, review.publication_group, witness,
                                        review.metadata_days, review.metadata_listing))
                        finish(State::Failed);
                    else state_ = State::Stage;
                    return true;
                }
                const auto admitted = target_->read_staged_date(staged_[row_], store_);
                if (admitted == OperationAdmission::Busy) return false;
                if (admitted == OperationAdmission::Accepted) ++row_;
                else finish(State::Failed);
            } else if (target_->stage()) state_ = State::Stage;
            else finish(State::Failed);
            return true;
        }

        uint32_t written = 0, removed = 0, visible = 0;

        do {
            const auto day = next_day();
            const auto bit = uint32_t(1) << (day.epoch_days() - first);
            const auto *row = upserts_->record(row_);
            if (row && row->sleep_day == day) {
                written |= bit;
                if (target_->calendar_visible(*row, store_.get())) visible |= bit;
                ++row_;
            } else {
                removed |= bit;
            }
            if (removal_ < removals_.size() && removals_[removal_] == day) ++removal_;
        } while (next_day().epoch_days() >= first);

        if (!target_->loaded()->apply_changes(*upserts_, written, removed, visible) || !target_->stage()) {
            finish(State::Failed);
        } else state_ = State::Stage;
        return true;
    }

    if (state_ == State::Stage && target_->state() == Page::Staged) {
        state_ = State::Select;
        return true;
    }
    if (state_ == State::Commit && target_->state() == Page::Ready) {
        if (row_ < staged_.size()) begin_group();
        else finish(State::Done);
        return true;
    }
    if (state_ == State::Prepared) return false;
    return target_->poll();
}

bool NightCatalogMigration::start(NightCatalogStoreService &source, NightCatalogPageStorage &target,
        uint32_t generation, std::shared_ptr<const ReportSignalStoreCatalog> store) {
    using Page = NightCatalogPageStorage::State;
    const auto phase = target.state();
    if (source_ || target.last_staged_ ||
        (phase != Page::Ready && phase != Page::Loaded && phase != Page::Directory && phase != Page::Staged) ||
        source.request_legacy_months(generation) != OperationAdmission::Accepted) return false;

    target.page_ = {};
    target.state_ = Page::Ready;
    source_ = &source;
    target_ = &target;
    store_ = std::move(store);
    state_ = State::Copy;
    if (target_->first_v9_adoption_) target_->import_store_ = store_;
    return true;
}

bool NightCatalogMigration::first_adoption() const {
    return target_ && !target_->head().bytes() && target_->state() != NightCatalogPageStorage::State::Error &&
        target_->state() != NightCatalogPageStorage::State::Idle;
}

OperationAdmission NightCatalogMigration::request_directory(NightCatalogStoreService &reader) const {
    if (!first_adoption() || &reader == source_) return OperationAdmission::Rejected;
    return reader.read_legacy_directory(target_->generation_, store_);
}

OperationAdmission NightCatalogMigration::request_month(NightCatalogStoreService &reader, SleepDayId day) const {
    if (!first_adoption() || &reader == source_) return OperationAdmission::Rejected;
    return reader.read_legacy_month(target_->generation_, day);
}

void NightCatalogMigration::finish(State state) {
    if (target_) {
        target_->first_v9_adoption_ = false;
        target_->import_store_.reset();
    }
    if (state == State::Done && target_ && !target_->available_) {
        target_->publish_availability();
        if (target_->state() == NightCatalogPageStorage::State::Error) state = State::Failed;
    }
    if (state != State::Done) {
        if (source_) source_->cancel();
        if (target_) target_->forget_media();
    }
    source_ = nullptr;
    target_ = nullptr;
    pending_.reset();
    store_.reset();
    checking_year_ = false;
    state_ = state;
}

void NightCatalogMigration::cancel() {
    finish(State::Idle);
}

bool NightCatalogMigration::poll() {
    using Page = NightCatalogPageStorage::State;
    if (!source_) return false;

    const auto phase = target_->state();
    if (phase == Page::Error) { finish(State::Failed); return true; }
    if (phase != Page::Ready && phase != Page::Staged && phase != Page::Loaded && phase != Page::Directory) {
        return target_->poll();
    }
    if (state_ == State::Commit) { finish(State::Done); return true; }

    if (pending_) {
        if (checking_year_) {
            const auto *dir = target_->directory();
            if (!dir) { finish(State::Failed); return true; }
            int year;
            unsigned month, day;
            calendar_civil_from_days(pending_->record(0)->sleep_day.epoch_days(), year, month, day);
            const auto &ref = dir->months[month - 1];
            const auto first = calendar_days_from_civil(year, month, 1);
            const auto decided = ref.present | ref.removed;
            checking_year_ = false;

            for (size_t i = 0; i < pending_->size(); ++i) {
                const auto id = pending_->record(i)->sleep_day;
                if (!(decided & (uint32_t(1) << (id.epoch_days() - first)))) {
                    if (!target_->load(id)) finish(State::Failed);
                    return true;
                }
            }
            pending_.reset();
            return true;
        }
        auto *page = target_->loaded();
        if (!page) { finish(State::Failed); return true; }
        const auto decided = page->ref().present | page->ref().removed;
        uint32_t visible = 0;
        for (size_t i = 0; i < pending_->size(); ++i) {
            const auto &row = *pending_->record(i);
            int year;
            unsigned month, day;
            calendar_civil_from_days(row.sleep_day.epoch_days(), year, month, day);
            const auto bit = uint32_t(1) << (day - 1);
            if (!(decided & bit) && target_->calendar_visible(row, store_.get())) visible |= bit;
        }
        if (!page->import_missing(std::move(pending_), visible) || !target_->stage()) {
            finish(State::Failed);
        }
        return true;
    }

    pending_ = source_->take_legacy_month();
    if (pending_) {
        int year;
        unsigned month, day;
        calendar_civil_from_days(pending_->record(0)->sleep_day.epoch_days(), year, month, day);
        checking_year_ = true;
        if (!target_->load_year(year)) finish(State::Failed);
        return true;
    }
    if (source_->active()) return source_->poll();
    if (source_->status().state != NightCatalogStoreState::Ready) {
        if (!source_->status().bytes && !strcmp(source_->status().error, "read_not_found")) {
            finish(State::Done);
            return true;
        }
        finish(State::Failed);
        return true;
    }

    if (!target_->commit()) finish(State::Failed);
    else state_ = State::Commit;
    return true;
}

bool NightCatalogPageStorage::poll() {
    if (state_ == State::ReadStagedDate || state_ == State::PinStagedDate) return poll_staged_date();
    if (state_ == State::Availability) return poll_availability();
    if (state_ == State::PinSources) return pin_sources();
    if (state_ == State::CheckVisibility) return poll_visibility();
    if (state_ == State::WritePage || state_ == State::WriteYear || state_ == State::WriteHead) {
        return complete_write();
    }
    if (state_ == State::Head || state_ == State::Year) {
        const bool worked = directory_.poll();
        const auto &status = directory_.status();
        if (!status.terminal()) return worked;

        if (state_ == State::Head && status.state == StorageBoundedFileLoadState::Missing) {
            if (head_.bytes()) { fail(); return true; }
            directory_.reset();
            first_v9_adoption_ = true;
            state_ = State::Ready;
            return true;
        }

        const auto size = status.file_size;
        if (status.state != StorageBoundedFileLoadState::Ready) {
            fail();
            return true;
        }
        auto bytes = directory_.take_completed();
        if (!bytes || size != bytes->size() ||
            (state_ == State::Head && size != NightCatalogHead::WireBytes)) { fail(); return true; }
        if (state_ == State::Head) {
            if (available_ && head_.bytes() && bytes &&
                memcmp(head_.bytes()->data(), bytes->data(), NightCatalogHead::WireBytes) == 0) {
                state_ = State::Ready;
                return true;
            }
            if (!head_.open(std::move(bytes))) { fail(); return true; }
            draft_ = head_;
            state_ = State::Ready;
            publish_availability();
        } else {
            if (!bytes || !NightCatalogYear::decode(year_.year, bytes->data(), bytes->size(), year_)) {
                fail();
                return true;
            }
            start_page();
        }
        return true;
    }

    if (state_ == State::StartPage) {
        char path[AC_STORAGE_PATH_MAX];
        const auto slot = year_.months[month_ - 1].slot;
        if (!NightCatalogHead::month_path(year_.year, month_, slot, path, sizeof(path))) {
            fail();
            return true;
        }
        const auto admission = leaf_.start_load(path, {}, generation_, StorageReadLane::Report,
                                               NightCatalogStoreService::ReadScope::Page);
        if (admission == OperationAdmission::Busy) return false;
        if (admission == OperationAdmission::Accepted) state_ = State::Page;
        else fail();
        return true;
    }
    if (state_ != State::Page) return false;

    const bool worked = leaf_.poll();
    if (leaf_.active()) return worked;
    if (leaf_.status().state == NightCatalogStoreState::Error &&
        !strcmp(leaf_.status().error, "night_catalog_load_alloc_failed") && release_cache()) {
        leaf_.forget_media();
        state_ = State::StartPage;
    } else if (leaf_.status().state != NightCatalogStoreState::Ready ||
        !page_.open(year_.year, month_, year_.months[month_ - 1], leaf_.take_snapshot())) {
        fail();
    } else {
        leaf_.forget_media();
        remember_page();
        state_ = State::Loaded;
    }
    return true;
}

}  // namespace aircannect
