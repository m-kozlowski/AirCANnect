#include "report_signal_store_catalog_service.h"

#include <new>
#include <string.h>
#include <utility>

#include "report_signal_store.h"
#include "string_util.h"

namespace aircannect {

namespace {
bool no_usable_metadata(const StorageBoundedFileLoadStatus &load) {
    return load.state == StorageBoundedFileLoadState::Missing ||
        (load.state == StorageBoundedFileLoadState::Failed &&
         strcmp(load.error, "report_store_metadata_invalid") == 0);
}
}

bool poll_report_calendar_lookup(ReportSignalStoreMetadataLoader &loader, SleepDayId day,
                                 SourceRevision revision, uint32_t generation, StorageReadLane lane,
                                 ReportCalendarLookup &result, bool *ready) {
    result = ReportCalendarLookup::Pending;
    if (ready) *ready = false;
    if (loader.status().state == StorageBoundedFileLoadState::Idle) {
        const auto admitted = loader.start(day, generation, lane, true);
        if (admitted == OperationAdmission::Busy) return false;
        if (admitted != OperationAdmission::Accepted) result = ReportCalendarLookup::Failed;
        return true;
    }

    const bool worked = loader.poll();
    const auto &load = loader.status();
    if (!load.terminal()) return worked;

    if (load.state == StorageBoundedFileLoadState::Ready) {
        const auto saved = ReportSignalStoreCatalogBuilder::project(loader.take_completed());
        if (ready) *ready = saved.ready(revision);
        result = report_calendar_saved_night_visible(revision, saved)
            ? ReportCalendarLookup::Visible : ReportCalendarLookup::Hidden;
    } else if (no_usable_metadata(load)) {
        result = ReportCalendarLookup::Hidden;
    } else {
        result = ReportCalendarLookup::Failed;
        return true;
    }

    loader.reset();
    return true;
}

struct ReportSignalStoreCatalogLoadService::Runtime {
    std::shared_ptr<const NightCatalog> source;
    std::shared_ptr<const ReportSignalStoreCatalog> known;
    ReportSignalStoreCatalogBuilder builder;
    std::shared_ptr<const ReportSignalStoreCatalog> completed;
    size_t cursor = 0;
};

ReportSignalStoreCatalogLoadService::~ReportSignalStoreCatalogLoadService() {
    cancel();
    delete runtime_;
}

void ReportSignalStoreCatalogLoadService::begin(StorageReadPort &read_port) {
    loader_.begin(read_port);
    if (!runtime_) runtime_ = new (std::nothrow) Runtime();
}

OperationAdmission ReportSignalStoreCatalogLoadService::start(
    std::shared_ptr<const NightCatalog> source,
    uint32_t generation,
    std::shared_ptr<const ReportSignalStoreCatalog> known, bool complete_catalog) {
    if (!runtime_ || status_.active()) return OperationAdmission::Busy;
    if (!source || generation == 0) return OperationAdmission::Rejected;

    reset();
    runtime_->source = std::move(source);
    status_.generation = generation;

    if (known) {
        runtime_->known = complete_catalog ? ReportSignalStoreCatalogBuilder::reconcile(
            std::move(known), *runtime_->source) : std::move(known);
        if (!runtime_->known) {
            fail("report_store_catalog_allocation_failed");
            return OperationAdmission::Rejected;
        }

        if (complete_catalog && runtime_->known->size() == runtime_->source->size()) {
            runtime_->completed = std::move(runtime_->known);
            status_.nights_checked = runtime_->source->size();
            status_.nights_loaded = status_.nights_checked;
            status_.state = ReportSignalStoreCatalogLoadState::Ready;
            return OperationAdmission::Accepted;
        }
    }

    if (!runtime_->builder.begin_load(runtime_->known.get())) {
        fail("report_store_catalog_allocation_failed");
        return OperationAdmission::Rejected;
    }

    status_.state = ReportSignalStoreCatalogLoadState::Loading;
    if (runtime_->source->size() == 0) {
        return finish_catalog() ? OperationAdmission::Accepted
                                : OperationAdmission::Rejected;
    }
    return OperationAdmission::Accepted;
}

bool ReportSignalStoreCatalogLoadService::start_current() {
    if (!runtime_ || !runtime_->source ||
        runtime_->cursor >= runtime_->source->size()) {
        return finish_catalog();
    }

    const NightCatalogRecord *night =
        runtime_->source->record(runtime_->cursor);
    const auto *known = night && runtime_->known
        ? runtime_->known->find(night->sleep_day) : nullptr;
    if (known) {
        ++runtime_->cursor;
        ++status_.nights_checked;
        ++status_.nights_loaded;
        return true;
    }

    if (!night || !night->sleep_day.valid()) {
        ++runtime_->cursor;
        ++status_.nights_checked;
        ++status_.nights_skipped;
        return true;
    }

    const OperationAdmission admitted = loader_.start(
        night->sleep_day,
        status_.generation,
        StorageReadLane::Maintenance);
    if (admitted == OperationAdmission::Busy) return false;
    if (admitted == OperationAdmission::Rejected) {
        fail("report_store_catalog_read_rejected");
    }
    return true;
}

bool ReportSignalStoreCatalogLoadService::finish_current() {
    if (!runtime_ || !runtime_->source ||
        runtime_->cursor >= runtime_->source->size()) {
        fail("report_store_catalog_state_invalid");
        return true;
    }

    const StorageBoundedFileLoadStatus load = loader_.status();
    if (!load.terminal()) return false;

    if (load.state == StorageBoundedFileLoadState::Ready) {
        const auto metadata = loader_.take_completed();
        // Keep prior generations in the index without retaining their bytes.
        if (!runtime_->builder.add_loaded(metadata)) {
            fail("report_store_catalog_build_failed");
            return true;
        }
        ++status_.nights_loaded;
        loader_.reset();
    } else if (no_usable_metadata(load)) {
        ++status_.nights_skipped;
        loader_.reset();
    } else if (load.state == StorageBoundedFileLoadState::Failed) {
        fail(load.error[0]
                 ? load.error
                 : "report_store_catalog_read_failed");
        return true;
    } else if (load.state == StorageBoundedFileLoadState::Cancelled) {
        status_.state = ReportSignalStoreCatalogLoadState::Cancelled;
        return true;
    }

    ++runtime_->cursor;
    ++status_.nights_checked;
    if (runtime_->cursor >= runtime_->source->size()) {
        return finish_catalog();
    }
    return true;
}

bool ReportSignalStoreCatalogLoadService::finish_catalog() {
    if (!runtime_) {
        fail("report_store_catalog_state_invalid");
        return false;
    }

    runtime_->completed = runtime_->builder.take_loaded();
    if (!runtime_->completed) {
        fail("report_store_catalog_build_failed");
        return false;
    }

    status_.state = ReportSignalStoreCatalogLoadState::Ready;
    status_.error[0] = '\0';
    return true;
}

bool ReportSignalStoreCatalogLoadService::poll() {
    if (!status_.active() || !runtime_) return false;

    const StorageBoundedFileLoadStatus load = loader_.status();
    if (load.state == StorageBoundedFileLoadState::Idle) {
        return start_current();
    }
    if (load.active()) return loader_.poll();
    return finish_current();
}

void ReportSignalStoreCatalogLoadService::fail(const char *error) {
    char failure[AC_STORAGE_ERROR_MAX] = {};
    copy_cstr(failure, sizeof(failure), error);

    loader_.reset();
    if (runtime_) runtime_->builder = {};
    status_.state = ReportSignalStoreCatalogLoadState::Failed;
    copy_cstr(status_.error, sizeof(status_.error), failure);
}

void ReportSignalStoreCatalogLoadService::cancel() {
    if (!status_.active()) return;

    loader_.cancel();
    status_.state = ReportSignalStoreCatalogLoadState::Cancelled;
}

void ReportSignalStoreCatalogLoadService::reset() {
    loader_.reset();
    if (runtime_) *runtime_ = {};
    status_ = {};
}

std::shared_ptr<const ReportSignalStoreCatalog>
ReportSignalStoreCatalogLoadService::take_completed() {
    if (!runtime_ ||
        status_.state != ReportSignalStoreCatalogLoadState::Ready) {
        return {};
    }

    std::shared_ptr<const ReportSignalStoreCatalog> completed =
        std::move(runtime_->completed);
    runtime_->source.reset();
    runtime_->known.reset();
    runtime_->cursor = 0;
    status_ = {};
    return completed;
}

}  // namespace aircannect
