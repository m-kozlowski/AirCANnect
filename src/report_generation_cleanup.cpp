#include "report_generation_cleanup.h"

#include <algorithm>
#include <cstring>

#include "night_catalog_store_service.h"
#include "report_catalog_changes.h"
#include "storage_space_policy.h"

#ifdef ARDUINO
#include "debug_log.h"
#endif

namespace aircannect {

ReportGenerationCleanup::~ReportGenerationCleanup() {
    release_readers(nullptr, true);
    if (delete_id_) deletes_->cancel(delete_id_);
    if (scan_ticket_.valid()) scans_->abandon(scan_ticket_);
}

void ReportGenerationCleanup::begin(StorageReadPort &reads,
                                    StorageScanPort &scans,
                                    StorageDeletePort &deletes,
                                    StorageAtomicWritePort *writes) {
    metadata_.begin(reads);
    scans_ = &scans;
    deletes_ = &deletes;
    can_publish_ = writes != nullptr;
    if (writes) publication_.begin(*writes);
}

void ReportGenerationCleanup::publish(
    std::shared_ptr<const ReportSignalStoreCatalog> catalog) {
    if (catalog == catalog_) return;

    release_readers(catalog.get());
    if (catalog_) {
        const auto &link = catalog_->reader_;
        link->catalog = catalog_;
        link->next = std::move(retired_);
        retired_ = link;
    }

    bool changed = !catalog_ || !catalog || catalog_->size() != catalog->size();
    try {
        if (scan_catalog_) rescan_catalog();
        else visit_report_catalog_changes(catalog_.get(), catalog.get(),
            [&](const auto *previous, const auto *next) {
                if (!next || (previous && previous->generation == next->generation)) return;
                pending_.push_back(next->sleep_day);
                changed = true;
            });
    } catch (const std::bad_alloc &) {
        rescan_catalog();
    }
    catalog_ = std::move(catalog);
    restart_ = restart_ || changed;
    if (changed) reclaim_cursor_ = 0;
}

void ReportGenerationCleanup::publish_layout(
    std::shared_ptr<const NightCatalogLayoutIssues> issues) {
    layout_issues_ = std::move(issues);
    restart_ = true;
}

bool ReportGenerationCleanup::forget_media() {
    // The caller has already waited for poll(false) to acknowledge deletion.
    metadata_.cancel();
    if (!discard_scan()) return false;
    if (oximetry_.active()) return false;
    oximetry_.forget_media();
    catalog_.reset();
    layout_issues_.reset();
    release_readers(nullptr, true);
    pending_.clear();
    deferred_.clear();
    entries_.reset();
    night_cursor_ = 0;
    entry_cursor_ = 0;
    day_ = {};
    restart_ = false;
    waiting_for_readers_ = false;
    scan_catalog_ = scan_after_readers_ = false;
    retry_at_ms_ = 0;
    publication_.reset();
    reclaim_requested_ = false;
    reclaim_cursor_ = 0;
    reclaim_phase_ = ReclaimPhase::Idle;
    reclaim_metadata_ = {};
    return true;
}

bool ReportGenerationCleanup::pending() const {
    return oximetry_.active() || pending_generations() || reclaim_phase_ != ReclaimPhase::Idle ||
        (scans_ && deletes_ && catalog_ &&
         can_publish_ && reclaim_requested_ && reclaim_cursor_ < catalog_->size());
}

bool ReportGenerationCleanup::pending_generations() const {
    return (delete_id_ && reclaim_phase_ == ReclaimPhase::Idle) ||
        (scans_ && deletes_ && catalog_ && night_cursor_ < work_size());
}

size_t ReportGenerationCleanup::work_size() const {
    return scan_catalog_ && catalog_ ? catalog_->size() : pending_.size();
}

void ReportGenerationCleanup::rescan_catalog() {
    pending_.clear();
    deferred_.clear();
    night_cursor_ = 0;
    restart_ = scan_catalog_ = true;
}

void ReportGenerationCleanup::release_readers(const ReportSignalStoreCatalog *current, bool forget) {
    bool released = false;
    auto *at = &retired_;
    while (*at) {
        auto &link = **at;
        const auto reader = link.catalog.lock();
        if (!forget && reader && reader.get() != current) {
            at = &link.next;
            continue;
        }
        link.catalog.reset();
        auto next = std::move(link.next);
        *at = std::move(next);
        released = true;
    }
    if (forget || !released) return;
    if (scan_after_readers_ || (scan_catalog_ && !deferred_.empty())) {
        scan_after_readers_ = false;
        rescan_catalog();
    }
    if (deferred_.empty()) return;

    try {
        pending_.insert(pending_.end(), deferred_.begin(), deferred_.end());
        deferred_.clear();
    } catch (const std::bad_alloc &) {
        rescan_catalog();
    }
}

bool ReportGenerationCleanup::protected_generation(uint32_t generation) const {
    const auto protects = [&](const ReportSignalStoreCatalog &catalog) {
        const auto *record = catalog.find(day_);
        return record && record->generation == generation;
    };
    if (generation == disk_generation_ || generation == pinned_generation_ ||
        (catalog_ && protects(*catalog_))) {
        return true;
    }
    for (auto *link = retired_.get(); link; link = link->next.get()) {
        if (const auto catalog = link->catalog.lock()) {
            if (protects(*catalog)) return true;
        }
    }
    return false;
}

bool ReportGenerationCleanup::discard_scan() {
    if (!day_.valid() && !scan_ticket_.valid() && !entries_ &&
        reclaim_phase_ == ReclaimPhase::Idle) return true;

    if (scan_ticket_.valid()) {
        if (!scans_->abandon(scan_ticket_)) return false;
        scan_ticket_ = {};
    }
    entries_.reset();
    entry_cursor_ = 0;
    metadata_.reset();
    publication_.reset();
    reclaim_phase_ = ReclaimPhase::Idle;
    reclaim_metadata_ = {};
    disk_generation_ = 0;
    pinned_generation_ = 0;
    pin_checked_ = false;
    day_ = {};
    waiting_for_readers_ = false;
    return true;
}

void ReportGenerationCleanup::finish_night(const char *error) {
#ifdef ARDUINO
    if (error) {
        char day[9] = {};
        day_.format_yyyymmdd(day, sizeof(day));
        Log::logf(CAT_REPORT, LOG_WARN, "generation cleanup skipped night=%s error=%s",
                  day, error);
    }
#else
    (void)error;
#endif
    if (waiting_for_readers_) {
        try {
            deferred_.push_back(day_);
        } catch (const std::bad_alloc &) {
            scan_after_readers_ = true;
        }
    }
    metadata_.reset();
    entries_.reset();
    entry_cursor_ = 0;
    disk_generation_ = 0;
    pinned_generation_ = 0;
    pin_checked_ = false;
    day_ = {};
    waiting_for_readers_ = false;
    if (night_cursor_ < work_size()) ++night_cursor_;
    if (night_cursor_ == work_size()) {
        pending_.clear();
        scan_catalog_ = false;
        night_cursor_ = 0;
    }
}

bool ReportGenerationCleanup::poll(bool allowed, uint32_t now_ms,
                                  StorageSpaceSnapshot space) {
    if (!scans_ || !deletes_) return false;

    if (space.known && space.free_bytes >= StorageSpacePolicy::ReclaimTarget) {
        reclaim_requested_ = false;
        reclaim_cursor_ = 0;
    } else if (space.known && space.free_bytes < StorageSpacePolicy::ReclaimBelow) {
        reclaim_requested_ = true;
    }

    const bool http_first = reclaim_requested_ && catalog_ && can_publish_ &&
        reclaim_cursor_ < catalog_->size();
    if (oximetry_.active() || (!http_first && !delete_id_ && reclaim_phase_ == ReclaimPhase::Idle &&
        !scan_ticket_.valid() && !day_.valid() && night_cursor_ >= work_size())) {
        const bool worked = oximetry_.poll(allowed && !http_first &&
            (!reclaim_requested_ || space.known), reclaim_requested_, now_ms);
        if (worked || oximetry_.active()) return worked;
    }

    if (delete_id_) {
        if (!allowed || restart_) deletes_->cancel(delete_id_);
        StorageDeleteStatus status;
        if (!deletes_->status(status, 0) ||
            (status.id == delete_id_ && status.state == StorageDeleteState::Deleting)) {
            return false;
        }
        const bool removed_root = status.id == delete_id_ &&
            status.state == StorageDeleteState::Done && status.roots_done == 1;
        delete_id_ = 0;
        if (reclaim_phase_ != ReclaimPhase::Idle) {
            // Reaching the free-space target may leave some sidecars readable.
            if (allowed && !restart_ && removed_root &&
                reclaim_metadata_.view.night.compression_version != REPORT_SIGNAL_STORE_PLANES_ONLY) {
                auto planes = ReportSignalStoreNightCodec::with_compression_version(
                    reclaim_metadata_, REPORT_SIGNAL_STORE_PLANES_ONLY);
                if (planes.metadata && publication_.start_metadata(std::move(planes),
                        operation_generation_, StorageAtomicWriteLane::Maintenance) ==
                        OperationAdmission::Accepted) {
                    reclaim_phase_ = ReclaimPhase::Publish;
                    return true;
                }
                finish_reclaim("metadata_update_rejected");
                return true;
            }
            finish_reclaim(status.state == StorageDeleteState::Error ? status.error : nullptr);
            if (status.state == StorageDeleteState::Cancelled && reclaim_cursor_) {
                --reclaim_cursor_;
            }
            return true;
        }
        ++entry_cursor_;
        if (status.state == StorageDeleteState::Error && !restart_) finish_night(status.error);
        if (status.state == StorageDeleteState::Cancelled) restart_ = true;
        return true;
    }

    if (!allowed || restart_) {
        if (!discard_scan()) return false;
        restart_ = false;
        if (!allowed) return false;
    }
    if (!catalog_) return false;

    if (reclaim_phase_ == ReclaimPhase::Publish) {
        // The deleting turn may already have restored the free-space target.
        // Leave the completed metadata available to ReportTask for this turn.
        if (!publication_.status().terminal()) return publication_.poll();
        finish_reclaim(publication_.status().state == ReportSignalStoreState::Ready
            ? nullptr : publication_.status().error);
        return true;
    }

    if (reclaim_phase_ != ReclaimPhase::Idle ||
        (night_cursor_ >= work_size() && can_publish_ &&
         reclaim_requested_ && reclaim_cursor_ < catalog_->size())) {
        if (!space.known || !reclaim_requested_) {
            if (reclaim_phase_ != ReclaimPhase::Idle) return discard_scan();
            return false;
        }
        return poll_reclaim(now_ms);
    }

    if (!day_.valid()) {
        release_readers();
        if (restart_) return true;
    }

    if (scan_ticket_.valid()) {
        StorageScanCompletion completion;
        if (!scans_->take_completion(scan_ticket_, completion)) return false;
        scan_ticket_ = {};
        if (completion.outcome.disposition != OperationDisposition::Succeeded ||
            !completion.snapshot) {
            finish_night(completion.error[0] ? completion.error : "scan_failed");
        } else {
            entries_ = std::move(completion.snapshot);
        }
        return true;
    }

    if (entries_) {
        if (entry_cursor_ == entries_->size()) {
            finish_night();
            return true;
        }
        StorageScanEntryView entry;
        uint32_t generation = 0;
        if (!entries_->entry(entry_cursor_, entry) ||
            !report_signal_store_generation_directory(entry, base_path_, generation)) {
            ++entry_cursor_;
            return true;
        }
        if (protected_generation(generation)) {
            const auto *current = catalog_->find(day_);
            if (generation != disk_generation_ && generation != pinned_generation_ &&
                (!current || current->generation != generation)) {
                waiting_for_readers_ = true;
            }
            ++entry_cursor_;
            return true;
        }

        if (retry_at_ms_ && static_cast<int32_t>(now_ms - retry_at_ms_) < 0) {
            return false;
        }
        const char *name = storage_basename_from_path(entry.path);
        char error[AC_STORAGE_ERROR_MAX] = {};
        if (!deletes_->start_selected(base_path_, &name, 1, &delete_id_,
                                      error, sizeof(error))) {
            if (strstr(error, "busy") || strstr(error, "unavailable") || !*error) {
                retry_at_ms_ = now_ms + 1000;
            } else {
                finish_night(error);
            }
            return false;
        }
        retry_at_ms_ = 0;
        return true;
    }

    if (metadata_.status().active()) return metadata_.poll();
    if (metadata_.status().terminal()) {
        const bool pin = disk_generation_ != 0;
        const bool missing = metadata_.status().state == StorageBoundedFileLoadState::Missing;
        auto bytes = metadata_.take_completed();
        ReportSignalStoreNightView view;
        const bool valid = bytes && ReportSignalStoreNightCodec::decode(
            bytes->data(), bytes->size(), view) && view.night.sleep_day == day_;
        if (!valid && !(pin && missing)) {
            finish_night(metadata_.status().error[0]
                ? metadata_.status().error : "metadata_unavailable_or_invalid");
            return true;
        }
        if (pin) {
            pinned_generation_ = valid ? view.night.generation : 0;
            pin_checked_ = true;
        } else {
            disk_generation_ = view.night.generation;
        }
        metadata_.reset();
    }

    if (disk_generation_ && !pin_checked_) {
        char path[AC_STORAGE_PATH_MAX] = {};
        report_signal_store_night_path(day_, path, sizeof(path), true);
        if (metadata_.start(path, ReportSignalStoreNightCodec::MaxBytes,
                            operation_generation_, StorageReadLane::Maintenance) ==
            OperationAdmission::Rejected) {
            finish_night("history_metadata_read_rejected");
        }
        return true;
    }

    if (disk_generation_) {
        const StorageScanRoot root{base_path_, false};
        const auto submission = scans_->request_scan(
            {&root, 1, true, operation_generation_});
        if (submission.admission == OperationAdmission::Busy) return false;
        if (submission.admission != OperationAdmission::Accepted) {
            finish_night("scan_rejected");
        } else {
            scan_ticket_ = submission.ticket;
        }
        return true;
    }

    if (night_cursor_ >= work_size()) return false;
    day_ = scan_catalog_ ? catalog_->record(night_cursor_)->sleep_day : pending_[night_cursor_];
    if (layout_issues_ && layout_issues_->blocked(day_)) {
        finish_night("report_layout_night_blocked");
        return true;
    }

    char path[AC_STORAGE_PATH_MAX] = {};
    report_signal_store_night_path(day_, path, sizeof(path));
    const char *slash = strrchr(path, '/');
    const size_t length = static_cast<size_t>(slash - path);
    memcpy(base_path_, path, length);
    base_path_[length] = '\0';
    if (++operation_generation_ == 0) ++operation_generation_;
    if (metadata_.start(path, ReportSignalStoreNightCodec::MaxBytes,
                        operation_generation_, StorageReadLane::Maintenance) ==
        OperationAdmission::Rejected) {
        finish_night("metadata_read_rejected");
    }
    return true;
}

ReportSignalStoreMetadata ReportGenerationCleanup::take_published_metadata() {
    return publication_.take_published_metadata();
}

void ReportGenerationCleanup::finish_reclaim(const char *error) {
#ifdef ARDUINO
    if (error) {
        char day[9] = {};
        day_.format_yyyymmdd(day, sizeof(day));
        Log::logf(CAT_REPORT, LOG_WARN, "HTTP cache cleanup skipped night=%s error=%s",
                  day, error);
    }
#else
    (void)error;
#endif
    (void)discard_scan();
    ++reclaim_cursor_;
}

bool ReportGenerationCleanup::poll_reclaim(uint32_t now_ms) {
    if (reclaim_phase_ == ReclaimPhase::Idle) {
        const auto *record = catalog_->record(catalog_->size() - 1 - reclaim_cursor_);
        day_ = record->sleep_day;
        if (layout_issues_ && layout_issues_->blocked(day_)) {
            finish_reclaim();
            return true;
        }
        char path[AC_STORAGE_PATH_MAX] = {};
        report_signal_store_night_path(day_, path, sizeof(path));
        if (++operation_generation_ == 0) ++operation_generation_;
        const auto admitted = metadata_.start(path, ReportSignalStoreNightCodec::MaxBytes,
            operation_generation_, StorageReadLane::Maintenance);
        if (admitted == OperationAdmission::Rejected) finish_reclaim("metadata_read_rejected");
        else reclaim_phase_ = ReclaimPhase::Metadata;
        return true;
    }

    if (metadata_.status().active()) return metadata_.poll();
    if (reclaim_phase_ == ReclaimPhase::Metadata) {
        reclaim_metadata_ = ReportSignalStoreMetadata(metadata_.take_completed());
        metadata_.reset();
        const auto *current = catalog_->find(day_);
        if (!reclaim_metadata_.metadata || !current ||
            reclaim_metadata_.view.night.sleep_day != day_ ||
            reclaim_metadata_.view.night.generation != current->generation) {
            finish_reclaim("metadata_unavailable_or_changed");
            return true;
        }
        if (reclaim_metadata_.view.night.flags & REPORT_SIGNAL_STORE_NIGHT_OPEN_SESSION) {
            finish_reclaim();
            return true;
        }

        // A clock-conflict pin can refer to the same generation. Leave both
        // copies alone; changing just night.meta would lose its completion state.
        char pin[AC_STORAGE_PATH_MAX] = {};
        report_signal_store_night_path(day_, pin, sizeof(pin), true);
        if (metadata_.start(pin, ReportSignalStoreNightCodec::MaxBytes,
                            operation_generation_, StorageReadLane::Maintenance) ==
            OperationAdmission::Rejected) finish_reclaim("history_metadata_read_rejected");
        else reclaim_phase_ = ReclaimPhase::Pin;
        return true;
    }

    if (reclaim_phase_ == ReclaimPhase::Pin) {
        if (metadata_.status().state != StorageBoundedFileLoadState::Missing) {
            finish_reclaim();
            return true;
        }
        metadata_.reset();
        char generation[AC_STORAGE_PATH_MAX] = {};
        report_signal_store_generation_path(day_, reclaim_metadata_.view.night.generation,
                                            generation, sizeof(generation));
        if (!storage_append_child_path(generation, "signals", base_path_, sizeof(base_path_))) {
            finish_reclaim("signals_path_invalid");
            return true;
        }
        reclaim_phase_ = ReclaimPhase::Scan;
    }

    if (reclaim_phase_ == ReclaimPhase::Scan) {
        if (!scan_ticket_.valid()) {
            const StorageScanRoot root{base_path_, false};
            const auto submitted = scans_->request_scan({&root, 1, true, operation_generation_});
            if (submitted.admission == OperationAdmission::Busy) return false;
            if (!submitted.accepted()) finish_reclaim("signals_scan_rejected");
            else scan_ticket_ = submitted.ticket;
            return true;
        }
        StorageScanCompletion completion;
        if (!scans_->take_completion(scan_ticket_, completion)) return false;
        scan_ticket_ = {};
        if (completion.outcome.disposition != OperationDisposition::Succeeded ||
            !completion.snapshot) {
            finish_reclaim("signals_scan_failed");
            return true;
        }
        entries_ = std::move(completion.snapshot);
        // An append can reuse a generation that still contains legacy tiles.
        if (reclaim_metadata_.view.night.compression_version == REPORT_SIGNAL_STORE_PLANES_ONLY) {
            bool found = false;
            for (size_t i = 0; !found && i < entries_->size(); ++i) {
                StorageScanEntryView entry;
                found = entries_->entry(i, entry) && entry.directory &&
                    strcmp(storage_basename_from_path(entry.path), "http") == 0;
            }
            if (!found) {
                finish_reclaim();
                return true;
            }
        }
        verify_track_ = 0;
        reclaim_phase_ = ReclaimPhase::Verify;
    }

    if (reclaim_phase_ == ReclaimPhase::Verify) {
        const auto &view = reclaim_metadata_.view;
        if (verify_track_ < view.night.track_count) {
            ReportSignalStoreTrack track;
            if (!view.track(verify_track_++, track)) {
                finish_reclaim("track_unavailable");
                return true;
            }
            for (auto level : {ReportSignalStoreLevel::Raw,
                               ReportSignalStoreLevel::OneSecond,
                               ReportSignalStoreLevel::TenSeconds}) {
                if (!track.has_level(level)) continue;

                char path[AC_STORAGE_PATH_MAX] = {};
                ReportSignalStorePlaneRange range;
                report_signal_store_signal_path(track, level, path, sizeof(path));
                const bool ranged = ReportSignalStoreFileCodec::plane_range(track,
                    track.first_block_start_ms, track.block_slot_count, level, range);
                bool present = false;
                for (size_t i = 0; ranged && i < entries_->size(); ++i) {
                    StorageScanEntryView entry;
                    if (entries_->entry(i, entry) && !entry.directory &&
                        strcmp(entry.path, path) == 0 && entry.size >= range.offset + range.length) {
                        present = true;
                        break;
                    }
                }
                if (!present) {
                    finish_reclaim("tile_source_missing_or_short");
                    return true;
                }
            }
            return true;
        }

        entries_.reset();
        reclaim_phase_ = ReclaimPhase::Delete;
        return true;
    }

    if (reclaim_phase_ == ReclaimPhase::Delete) {
        if (retry_at_ms_ && static_cast<int32_t>(now_ms - retry_at_ms_) < 0) return false;
        const char *name = "http";
        char error[AC_STORAGE_ERROR_MAX] = {};
        if (!deletes_->start_selected(base_path_, &name, 1, &delete_id_, error,
                                      sizeof(error), StorageSpacePolicy::ReclaimTarget)) {
            if (strstr(error, "busy") || strstr(error, "unavailable") || !*error) {
                retry_at_ms_ = now_ms + 1000;
            } else finish_reclaim(error);
            return false;
        }
        retry_at_ms_ = 0;
        return true;
    }
    return false;
}

}  // namespace aircannect
