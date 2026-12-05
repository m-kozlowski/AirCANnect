#include "night_catalog_source_pin.h"

#include <cstring>

#include "night_catalog_builder.h"
#include "string_util.h"

namespace aircannect {

void NightCatalogSourcePin::begin(StorageReadPort &reads, StorageAtomicWritePort &writes) {
    cancel();
    reader_.begin(reads);
    writes_ = &writes;
}

void NightCatalogSourcePin::finish(State state, const char *error) {
    if (state == State::Failed) copy_cstr(error_, sizeof(error_), error);

    reader_.forget_media();
    if (writes_ && ticket_.valid()) writes_->abandon(ticket_);
    ticket_ = {};
    write_ = {};
    page_.reset();
    if (state != State::Ready) recovered_.reset();
    row_ = nullptr;
    requested_ = false;
    state_ = state;
}

void NightCatalogSourcePin::cancel() { finish(State::Idle); }

bool NightCatalogSourcePin::start(std::shared_ptr<const NightCatalog> page, SleepDayId day,
                                  uint32_t generation, bool first_adoption, StorageWritePayload accepted_wire) {
    if (!writes_ || page_ || !page || !generation) return false;
    row_ = page->find(day);
    if (!row_) return false;
    page_ = std::move(page);
    generation_ = generation;
    recovered_.reset();
    static_cast<StorageWritePayload &>(write_) = std::move(accepted_wire);
    adopt_external_ = first_adoption && row_->sources_external;
    state_ = adopt_external_ ? State::Legacy : State::Check;
    return true;
}

bool NightCatalogSourcePin::poll() {
    if (!row_) return false;
    if (state_ == State::Check || state_ == State::Legacy) {
        if (!requested_) {
            OperationAdmission result;
            if (state_ == State::Check) {
                result = reader_.request_load_revision(*row_, generation_, StorageReadLane::Maintenance);
            } else {
                char path[AC_STORAGE_PATH_MAX];
                if (!NightCatalogFileCodec::sources_path(row_->sleep_day, path, sizeof(path))) {
                    finish(State::Failed);
                    return true;
                }
                result = reader_.start_load(path, row_->sleep_day, generation_, StorageReadLane::Maintenance,
                                            NightCatalogStoreService::ReadScope::PreserveWire);
            }
            if (result == OperationAdmission::Busy) return false;
            if (result != OperationAdmission::Accepted) finish(State::Failed);
            else requested_ = true;
            return true;
        }

        const bool worked = reader_.poll();
        if (reader_.active()) return worked;
        requested_ = false;
        const bool ready = reader_.status().state == NightCatalogStoreState::Ready;
        // A legacy sources.bin can itself be a compact index row. Preserve
        // the date, but never pin that file as its complete description.
        const bool unusable = state_ == State::Legacy ? reader_.status().unusable_sources()
                                                      : strcmp(reader_.status().error, "read_not_found") == 0;
        if (!ready && !unusable) {
            finish(State::Failed, reader_.status().error);
            return true;
        }

        if (state_ == State::Check) {
            if (ready) { finish(State::Ready); return true; }
            if (!write_.bytes) {
                if (adopt_external_) { finish(State::Unavailable); return true; }
                if (row_->sources_external) {
                    state_ = State::Legacy;
                    return true;
                }

                const auto one = NightCatalogBuilder::select_night(*page_, row_->sleep_day);
                write_.bytes = one ? NightCatalogFileCodec::encode(*one) : nullptr;
            }
        } else {
            const auto loaded = reader_.take_snapshot();
            const auto *actual = ready && loaded ? loaded->record(0) : nullptr;
            if (actual && (actual->source_revision != row_->source_revision ||
                           actual->source_flags != row_->source_flags)) {
                if (!adopt_external_) { finish(State::Unavailable); return true; }

                // Before the first head, v9's atomic same-day description
                // can be ahead of its index. Revisions are identities, not clocks.
                recovered_ = NightCatalogBuilder::index(*loaded, true);
                if (!recovered_) { finish(State::Failed); return true; }
                row_ = recovered_->record(0);
            }

            if (actual) static_cast<StorageWritePayload &>(write_) = reader_.take_preserved_wire();
            if (adopt_external_) {
                state_ = State::Check;
                return true;
            }
            if (!actual) {
                finish(State::Unavailable);
                return true;
            }
        }

        char path[AC_STORAGE_PATH_MAX];
        if (!write_.bytes || !NightCatalogFileCodec::revision_sources_path(row_->sleep_day,
                row_->source_revision, row_->source_flags, path, sizeof(path))) {
            finish(State::Failed);
            return true;
        }
        write_.path = path;
        write_.generation = generation_;
        write_.replace_existing = false;
        state_ = State::Submit;
        return true;
    }

    if (state_ == State::Submit) {
        const auto submission = writes_->request_write(write_);
        if (submission.admission == OperationAdmission::Busy) return false;
        if (!submission.accepted()) finish(State::Failed);
        else { ticket_ = submission.ticket; state_ = State::Write; }
        return true;
    }
    if (state_ != State::Write) return false;
    StorageAtomicWriteCompletion done;
    if (!writes_->take_completion(ticket_, done)) return false;
    ticket_ = {};

    if (done.outcome.disposition != OperationDisposition::Succeeded) finish(State::Failed, done.error);
    else finish(done.bytes_written == write_.size() ? State::Ready : State::Failed);
    return true;
}
}  // namespace aircannect
