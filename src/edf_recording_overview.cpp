#include "edf_recording_overview.h"

#include <stdio.h>
#include <string.h>

#include "edf_file_inventory.h"
#include "sleep_day_id.h"
#include "string_util.h"

namespace aircannect {
namespace {

constexpr uint32_t RETRY_MS = 10000;

int session_file_index(EdfInventoryFileKind kind) {
    switch (kind) {
        case EdfInventoryFileKind::Brp: return 0;
        case EdfInventoryFileKind::Pld: return 1;
        case EdfInventoryFileKind::Sa2: return 2;
        case EdfInventoryFileKind::Tcv: return 3;
        case EdfInventoryFileKind::Eve: return 4;
        case EdfInventoryFileKind::Csl: return 5;
        default: return -1;
    }
}

bool datalog_day(const char *path) {
    SleepDayId day;
    return path && strncmp(path, "/DATALOG/", 9) == 0 &&
           SleepDayId::from_yyyymmdd(path + 9, day);
}

StorageScanCommand::Visit visit_older_files(size_t depth, const char *name, bool directory) {
    using Visit = StorageScanCommand::Visit;
    SleepDayId day;
    if (depth == 1 && directory && SleepDayId::from_yyyymmdd(name, day)) return Visit::Descend;
    return depth == 2 && !directory ? Visit::Collect : Visit::Skip;
}

}  // namespace

bool EdfRecordingOverview::Session::note_file(const char *path, uint64_t bytes, char *selected_day) {
    EdfInventoryEntry entry;
    if (!edf_inventory_describe_path(path, entry)) return false;

    const int slot = session_file_index(entry.kind);
    if (slot < 0) return false;

    if (selected_day) {
        const int by_day = strcmp(entry.sleep_day, selected_day);
        if (by_day < 0) return false;
        if (by_day > 0) {
            *this = {};
            copy_cstr(selected_day, sizeof(entry.sleep_day), entry.sleep_day);
        }
    }

    const int order = strcmp(entry.session_stamp, stamp);
    if (order < 0) return false;
    if (order > 0) {
        *this = {};
        copy_cstr(stamp, sizeof(stamp), entry.session_stamp);
    }

    const uint8_t bit = static_cast<uint8_t>(1u << slot);
    if ((present & bit) && sizes[slot] == bytes) return false;

    present |= bit;
    sizes[slot] = bytes;
    return true;
}

bool EdfRecordingOverview::ScanResult::collect(const StorageScanEntryView &entry) noexcept {
    if (phase != Phase::Root) {
        if (!entry.directory) session.note_file(entry.path, entry.size, day);
        return false;
    }

    if (entry.directory && datalog_day(entry.path) && strcmp(entry.path + 9, day) > 0) {
        copy_cstr(day, sizeof(day), entry.path + 9);
    }
    return false;
}

void EdfRecordingOverview::publish_session(bool refreshing) {
    snapshot_.ready = true;
    snapshot_.refreshing = refreshing;
    copy_cstr(snapshot_.session, sizeof(snapshot_.session), latest_.stamp);
    snapshot_.file_count = 0;
    snapshot_.bytes = 0;
    snapshot_.error[0] = '\0';

    for (size_t i = 0; i < 6; ++i) {
        if (!(latest_.present & (1u << i))) continue;

        ++snapshot_.file_count;
        snapshot_.bytes += latest_.sizes[i];
    }
    ++snapshot_.revision;
}

void EdfRecordingOverview::request_refresh() {
    restart_ = true;
    retry_at_ms_ = 0;
    if (!snapshot_.refreshing || snapshot_.error[0]) {
        snapshot_.refreshing = true;
        snapshot_.error[0] = '\0';
        ++snapshot_.revision;
    }
}

void EdfRecordingOverview::note_file(const char *path, uint64_t bytes) {
    if (!latest_.note_file(path, bytes)) return;

    mounted_ = true;
    // A boot scan must not overwrite newer writes with an older listing.
    if (phase_ != Phase::Idle || restart_) request_refresh();
    publish_session(snapshot_.refreshing);
}

void EdfRecordingOverview::path_changed(const char *path) {
    if (!path) return;
    if (strcmp(path, "/DATALOG") == 0 || datalog_day(path)) {
        request_refresh();
        return;
    }

    EdfInventoryEntry entry;
    if (edf_inventory_describe_path(path, entry) &&
        session_file_index(entry.kind) >= 0) {
        request_refresh();
    }
}

bool EdfRecordingOverview::discard_scan() {
    if (ticket_.valid() && !scan_.abandon(ticket_)) return false;

    ticket_ = {};
    result_.reset();
    day_[0] = '\0';
    phase_ = Phase::Root;
    restart_ = false;
    return true;
}

void EdfRecordingOverview::fail(const char *error, uint32_t now_ms) {
    copy_cstr(snapshot_.error, sizeof(snapshot_.error), error);
    snapshot_.refreshing = false;
    ++snapshot_.revision;
    retry_at_ms_ = now_ms + RETRY_MS;
    restart_ = true;
}

bool EdfRecordingOverview::request_scan(uint32_t now_ms) {
    char path[18] = "/DATALOG";
    if (phase_ == Phase::Day) {
        snprintf(path, sizeof(path), "/DATALOG/%s", day_);
    }

    const StorageScanRoot root{path, phase_ == Phase::OlderDays};
    StorageScanCommand command;
    command.roots = &root;
    command.root_count = 1;
    command.include_directories = phase_ == Phase::Root;
    if (phase_ == Phase::OlderDays) command.filter = visit_older_files;
    try {
        if (!result_) result_ = std::make_shared<ScanResult>(phase_);
    } catch (const std::bad_alloc &) {
        fail("edf_overview_scan_alloc_failed", now_ms);
        return true;
    }
    command.visitor = result_;
    command.generation = ++generation_;
    if (!command.generation) command.generation = ++generation_;

    const OperationSubmission submission = scan_.request_scan(command);
    if (submission.admission == OperationAdmission::Busy) return false;
    if (!submission.accepted()) {
        fail("edf_overview_scan_rejected", now_ms);
        return true;
    }

    ticket_ = submission.ticket;
    if (!snapshot_.refreshing || snapshot_.error[0]) {
        snapshot_.refreshing = true;
        snapshot_.error[0] = '\0';
        ++snapshot_.revision;
    }
    return true;
}

bool EdfRecordingOverview::poll(bool mounted, bool allow_scan, uint32_t now_ms) {
    if (!mounted) {
        if (mounted_ || snapshot_.refreshing || snapshot_.ready) {
            latest_ = {};
            snapshot_.ready = false;
            snapshot_.refreshing = false;
            snapshot_.session[0] = '\0';
            snapshot_.file_count = 0;
            snapshot_.bytes = 0;
            copy_cstr(snapshot_.error, sizeof(snapshot_.error),
                      "storage_unavailable");
            ++snapshot_.revision;
            restart_ = true;
        }
        mounted_ = false;
        if (restart_) return discard_scan();
        return false;
    }
    if (!mounted_) {
        mounted_ = true;
        request_refresh();
    }

    if (restart_ && !discard_scan()) return false;
    if (!allow_scan || phase_ == Phase::Idle ||
        (retry_at_ms_ && static_cast<int32_t>(now_ms - retry_at_ms_) < 0)) {
        return false;
    }

    if (ticket_.valid()) {
        StorageScanCompletion completion;
        if (!scan_.take_completion(ticket_, completion)) return false;

        ticket_ = {};
        if (completion.outcome.disposition != OperationDisposition::Succeeded ||
            !completion.snapshot) {
            fail(completion.error[0] ? completion.error : "edf_overview_scan_failed",
                 now_ms);
        } else if (phase_ == Phase::Root && result_->day[0]) {
            copy_cstr(day_, sizeof(day_), result_->day);
            phase_ = Phase::Day;
        } else if (phase_ == Phase::Day && !result_->session.present) {
            phase_ = Phase::OlderDays;
        } else {
            latest_ = result_->session;
            publish_session(false);
            phase_ = Phase::Idle;
        }
        result_.reset();
        return true;
    }

    return request_scan(now_ms);
}

}  // namespace aircannect
