#include "report_task.h"
#include "report_oximetry_signals.h"

#include <algorithm>
#include <atomic>
#include <new>
#include <string.h>
#include <utility>
#include <string_view>
#include <vector>

#include "board_report.h"
#include "edf_file_inventory.h"
#include "large_allocator.h"
#include "large_scratch_array.h"
#include "night_catalog_builder.h"
#include "night_catalog_capture.h"
#include "night_catalog_page_storage.h"
#include "report_catalog_changes.h"
#include "report_fallback_artifact.h"
#include "report_generation_cleanup.h"
#include "storage_space_policy.h"
#include "report_spool_availability.h"
#include "storage_service.h"
#include "string_util.h"
#include "utc_time.h"

#ifdef ARDUINO
#include <Arduino.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/idf_additions.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include "debug_log.h"
#include "memory_manager.h"
#else
#include <chrono>
#include <mutex>
#endif

namespace aircannect {

const char *report_wait_reason_name(ReportTaskWaitReason reason) {
    switch (reason) {
        case ReportTaskWaitReason::Startup: return "startup";
        case ReportTaskWaitReason::Queue: return "queue";
        case ReportTaskWaitReason::Catalog: return "catalog";
        case ReportTaskWaitReason::Retry: return "retry";
        case ReportTaskWaitReason::Therapy: return "therapy";
        case ReportTaskWaitReason::RealtimeStream: return "stream";
        case ReportTaskWaitReason::ForegroundRequest: return "foreground_request";
        case ReportTaskWaitReason::Ota: return "ota";
        case ReportTaskWaitReason::Export: return "export";
        case ReportTaskWaitReason::As11Unavailable: return "as11_unavailable";
        case ReportTaskWaitReason::StorageUnavailable: return "storage_unavailable";
        case ReportTaskWaitReason::StorageLowSpace: return "storage_low_space";
        case ReportTaskWaitReason::None:
        default: return "--";
    }
}

namespace {

constexpr uint32_t CATALOG_STORE_GENERATION = 1;
constexpr uint32_t CATALOG_SESSION_SETTLE_MS = 5000;
constexpr uint32_t CATALOG_RECONCILE_IDLE_MS = 5 * 60 * 1000;
constexpr uint32_t CATALOG_RETRY_MIN_MS = 1000;
constexpr uint32_t CATALOG_RETRY_MAX_MS = 30000;
constexpr uint32_t MATERIALIZE_RETRY_MS = 10 * 60 * 1000;
constexpr uint32_t SPOOL_AVAILABILITY_RETRY_MS = 10 * 60 * 1000;

enum class ReportTaskCommandKind : uint8_t {
    MaterializeNight,
    Rebuild,
    Period,
    PreviewDates,
    RepairDates,
};

struct ReportTaskCommand {
    ReportTaskCommandKind kind = ReportTaskCommandKind::MaterializeNight;
    SleepDayId sleep_day;
    ReportRequestPriority priority = ReportRequestPriority::Foreground;
    bool force_rebuild = false;
    ReportRequestIntent intent = ReportRequestIntent::Build;
    uint32_t generation = 0;
    SleepDayId first_day;
    SleepDayId last_day;
    ReportPeriodKey period;
};

struct PendingCatalogRefresh {
    uint32_t generation = 0;
    uint32_t due_ms = 0;
    bool current_offset_valid = false;
    int32_t current_offset_minutes = 0;
    bool summary_attempted = false;
    bool post_therapy = false;
    bool source_change = false;
    NightCatalogRefreshTarget target;

    bool valid() const { return generation != 0; }
    void clear() { *this = {}; }
};

struct PendingSessionEnded {
    bool pending = false;
    bool full_reconcile = false;
    NightCatalogRefreshTarget target;
};

struct ReportNightFailureEntry {
    SleepDayId sleep_day;
    SourceRevision source_revision;
    char error[AC_STORAGE_ERROR_MAX] = {};
    uint32_t retry_at_ms = 0;
    bool retryable = true;
    bool source_preservation_failed = false;

    bool valid() const {
        return sleep_day.valid() && source_revision.valid() && error[0];
    }
};

struct ReportPublishedState {
    std::shared_ptr<const NightCatalog> catalog;
    std::shared_ptr<const ReportSignalStoreCatalog> store_catalog;
    std::shared_ptr<const ReportCatalogJson> catalog_json;
    std::shared_ptr<const NightCatalogLayoutIssues> layout_issues;
    std::shared_ptr<const ReportOximetryDevices> oximetry_devices;
    std::shared_ptr<const ReportCalendarDays> indexed_days;
    std::shared_ptr<const NightCatalog> months[2];
    uint32_t absent_metadata[2]{};
    bool migrating = false;

    uint64_t period_inputs(const ReportPeriodKey &key) const {
        // Catalog-only periods depend on committed nights, not plot metadata.
        if (key.latest_catalog) return 0;
        if (indexed_days) {
            return report_period_store_revision(key, *indexed_days, store_catalog.get(), layout_issues.get());
        }
        return catalog ? report_period_revision(key, *catalog, store_catalog.get(), layout_issues.get()) : 0;
    }

    const NightCatalog *month_for(SleepDayId day) const {
        for (const auto &month : months) {
            if (month && month->find(day)) return month.get();
        }
        return nullptr;
    }
};

struct PeriodWindow {
    // Bounds are worker-only. Cached inputs and mode are installed with the
    // result under the command mutex. Only invalidation crosses it.
    SleepDayId first, last;
    uint64_t inputs = 0;
    bool monthly = false;
    bool moving_end = false;
    std::atomic<bool> stale{true};

    void set(const ReportPeriodKey &key, uint64_t stamp, bool paged, SleepDayId resolved_end = {}) {
        moving_end = key.latest_catalog;
        first = moving_end ? ReportPeriodKey{resolved_end, key.days}.first() : key.first();
        last = key.end;
        inputs = stamp;
        monthly = paged;
        stale = false;
    }

    void changed(SleepDayId day) {
        if (!day.valid() || (!(day < first) && (moving_end || !(last < day)))) stale = true;
    }
};

enum class CatalogStorePurpose : uint8_t {
    None,
    Save,
    SourceUpdate,
    RebuildLoad,
    StageCleanup,
    StageNight,
    Install,
};

uint32_t increment_generation(uint32_t generation) {
    ++generation;
    return generation == 0 ? 1 : generation;
}

uint32_t monotonic_generation(uint32_t requested, uint32_t current) {
    if (current == 0 || static_cast<int32_t>(requested - current) > 0) {
        return requested;
    }
    return increment_generation(current);
}

bool deadline_due(uint32_t now_ms, uint32_t deadline_ms) {
    return deadline_ms == 0 ||
           static_cast<int32_t>(now_ms - deadline_ms) >= 0;
}

uint32_t earlier_deadline(uint32_t left, uint32_t right) {
    if (left == 0 || right == 0) return 0;
    return static_cast<int32_t>(left - right) < 0 ? left : right;
}

// The main loop is the only producer (and requests USB suspension).
// Only the Report worker consumes slots or inspects their published payloads.
class SummaryInbox {
public:
    bool push(SummaryObservation &&value) {
        const uint32_t end = written_.load(std::memory_order_relaxed);
        if (end - read_.load(std::memory_order_acquire) == slots_.size()) return false;

        slots_[end % slots_.size()] = std::move(value);
        written_.store(end + 1, std::memory_order_release);
        return true;
    }

    bool empty() const {
        return read_.load(std::memory_order_relaxed) == written_.load(std::memory_order_acquire);
    }

    bool pop(SummaryObservation &value) {
        const uint32_t start = read_.load(std::memory_order_relaxed);
        if (start == written_.load(std::memory_order_acquire)) return false;

        auto &slot = slots_[start % slots_.size()];
        value = std::move(slot);
        slot = {};
        read_.store(start + 1, std::memory_order_release);
        return true;
    }

    std::shared_ptr<const LargeByteBuffer> newest_session_payload() const {
        const uint32_t start = read_.load(std::memory_order_relaxed);
        for (auto end = written_.load(std::memory_order_acquire); end != start; --end) {
            const auto &slot = slots_[(end - 1) % slots_.size()];
            if (slot.reason == SummaryFetchReason::PostTherapy && slot.payload) return slot.payload;
        }
        return {};
    }

private:
    std::array<SummaryObservation, 2> slots_;
    std::atomic<uint32_t> written_{0}, read_{0};
};

bool same_refresh_target(const NightCatalogRefreshTarget &left,
                         const NightCatalogRefreshTarget &right) {
    return left.valid() && right.valid() &&
           left.sleep_day == right.sleep_day &&
           left.all_datalog_days == right.all_datalog_days &&
           strcmp(left.datalog_sleep_day, right.datalog_sleep_day) == 0;
}

uint32_t deadline_remaining(uint32_t now_ms, uint32_t deadline_ms) {
    return deadline_due(now_ms, deadline_ms) ? 0 : deadline_ms - now_ms;
}

uint32_t retry_delay(uint8_t attempt) {
    uint32_t delay = CATALOG_RETRY_MIN_MS;
    for (uint8_t i = 0; i < attempt && delay < CATALOG_RETRY_MAX_MS; ++i) {
        delay = std::min(delay * 2, CATALOG_RETRY_MAX_MS);
    }
    return delay;
}

void advance_retry(uint8_t &attempt) {
    if (attempt < 5) ++attempt;
}

NightCatalogRefreshTarget source_change_target(
    const NightCatalog *catalog,
    SleepDayId day) {
    NightCatalogRefreshTarget target;
    target.sleep_day = day;

    // Canonical sleep days and device DATALOG directories can differ. Keep
    // the existing EDF directory when this night already has EDF provenance.
    const NightCatalogRecord *night = catalog ? catalog->find(day) : nullptr;
    if (night && (night->source_flags & NIGHT_CATALOG_SOURCE_EDF) &&
        night->sources_external) {
        return target;
    }
    size_t file_count = 0;
    const NightCatalogSourceFile *files = night && catalog
        ? catalog->files(*night, file_count) : nullptr;
    for (size_t i = 0; files && i < file_count; ++i) {
        const char *path = catalog->path(files[i]);
        EdfInventoryEntry entry;
        if (!path || !edf_inventory_describe_path(path, entry) ||
            entry.sleep_day[0] == '\0') continue;
        if (target.datalog_sleep_day[0] == '\0') {
            copy_cstr(target.datalog_sleep_day,
                      sizeof(target.datalog_sleep_day), entry.sleep_day);
        } else if (strcmp(target.datalog_sleep_day, entry.sleep_day) != 0) {
            // One canonical night can span multiple raw DATALOG directories.
            // A targeted scan cannot represent that without dropping files.
            target.datalog_sleep_day[0] = '\0';
            return target;
        }
    }

    if (target.datalog_sleep_day[0] != '\0') return target;

    if (night && (night->source_flags & NIGHT_CATALOG_SOURCE_EDF)) {
        return target;
    }

    if (!day.format_yyyymmdd(target.datalog_sleep_day,
                             sizeof(target.datalog_sleep_day))) {
        target = {};
    }
    return target;
}

int64_t align_block_start(int64_t timestamp_ms) {
    int64_t remainder = timestamp_ms % REPORT_SIGNAL_STORE_BLOCK_MS;
    if (remainder < 0) remainder += REPORT_SIGNAL_STORE_BLOCK_MS;
    return timestamp_ms - remainder;
}

}  // namespace

struct ReportTask::Runtime : NightCatalogCommitObserver {
    enum WakeInput : uint32_t {
        Command = 1, Activity = 2, Capture = 4, RefreshInputs = 8, Sources = 16,
        Summary = 32, Archive = 64, Media = 128, Status = 256,
    };
    enum class Continuation { None, Engine };

    explicit Runtime(ReportTask &owner) : task_owner(owner),
        engine(build_slots, AC_REPORT_TASK_BUILD_CAPACITY) {}

    void record_failure(const char *operation, const char *error,
                        SleepDayId sleep_day = {}, uint32_t retry_ms = 0,
                        bool log = true, bool source_preservation_failed = false) {
        status_pending = true;
        ++command_failures;
        copy_cstr(last_failure.operation, sizeof(last_failure.operation), operation);
        copy_cstr(last_failure.error, sizeof(last_failure.error),
                  error && error[0] ? error : "report_operation_failed");
        last_failure.sleep_day = sleep_day;
        last_failure.occurred_ms = last_step_ms;
        last_failure.retry_ms = retry_ms;

#ifdef ARDUINO
        if (log) {
            char day[9] = "--";
            if (sleep_day.valid()) sleep_day.format_yyyymmdd(day, sizeof(day));
            Log::logf(CAT_REPORT, LOG_WARN,
                      "failed op=%s night=%s error=%s retry_ms=%lu%s",
                      last_failure.operation, day, last_failure.error,
                      static_cast<unsigned long>(retry_ms),
                      source_preservation_failed
                          ? " source_preservation=failed risk=spool_expiration" : "");
        }
#else
        (void)log;
        (void)source_preservation_failed;
#endif
    }

    bool lock(uint32_t timeout_ms = 10) const {
#ifdef ARDUINO
        return mutex &&
               xSemaphoreTake(mutex, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
#else
        return timeout_ms == 0 ? mutex.try_lock()
            : mutex.try_lock_for(std::chrono::milliseconds(timeout_ms));
#endif
    }

    void unlock() const {
#ifdef ARDUINO
        if (mutex) xSemaphoreGive(mutex);
#else
        mutex.unlock();
#endif
    }

    void wake(WakeInput input) {
        task_owner.wake_inputs_.fetch_or(input);
        notify_task();
    }

    void notify_task() {
#ifdef ARDUINO
        if (task) xTaskNotifyGive(task);
#endif
    }

    OperationAdmission enqueue(
        ReportTaskCommand command,
        std::shared_ptr<const ReportPeriodResult> *period_ready = nullptr,
        bool retry_failed = false) {
        if (!(command.period.latest_catalog ? lock(0) : lock())) return OperationAdmission::Busy;
        if (storage_suspend_requested.load()) {
            unlock();
            return OperationAdmission::Rejected;
        }

        const auto published = published_state();
        const auto issues = published ? published->layout_issues : nullptr;
        if (issues) {
            bool blocked = false;
            switch (command.kind) {
                case ReportTaskCommandKind::Rebuild:
                    blocked = issues->intersects(command.first_day, command.last_day);
                    break;
                case ReportTaskCommandKind::Period:
                    break;
                case ReportTaskCommandKind::PreviewDates:
                case ReportTaskCommandKind::RepairDates:
                    blocked = !issues->days.empty();
                    break;
                default:
                    blocked = issues->blocked(command.sleep_day);
                    break;
            }

            if (blocked) {
                unlock();
                return OperationAdmission::Rejected;
            }
        }

        std::shared_ptr<const ReportPeriodResult> *retry_slot = nullptr;
        if (command.kind == ReportTaskCommandKind::Period) {
            const auto &key = command.period;
            if (key.latest_catalog && (!published || (!published->indexed_days && !published->catalog))) {
                unlock();
                return OperationAdmission::Busy;
            }
            if (period_running && period_key == key) {
                unlock();
                return OperationAdmission::Accepted;
            }

            if (auto *slot = cached_period_locked(key, published)) {
                if (retry_failed && (*slot)->error[0]) retry_slot = slot;
                else {
                    if (period_ready) *period_ready = *slot;
                    unlock();
                    return OperationAdmission::Accepted;
                }
            }
        }

        if (command.kind == ReportTaskCommandKind::Rebuild && rebuild.active) {
            unlock();
            return OperationAdmission::Busy;
        }

        const auto rebuild_state = command.kind == ReportTaskCommandKind::Rebuild
            ? published_state() : nullptr;
        if (command.kind == ReportTaskCommandKind::Rebuild &&
            (!rebuild_state || !rebuild_state->indexed_days)) {
            unlock();
            return OperationAdmission::Rejected;
        }

        // An open Reports page can ask for the newly refreshed revision while
        // rebuild is saving it. The accepted rebuild already owns that work.
        if (command.kind == ReportTaskCommandKind::MaterializeNight &&
            !command.force_rebuild && rebuild.active &&
            !(command.sleep_day < rebuild.first_day) &&
            !(rebuild.last_day < command.sleep_day)) {
            unlock();
            return OperationAdmission::Accepted;
        }

        for (size_t i = 0; i < command_count; ++i) {
            ReportTaskCommand &queued = commands[i];
            if (queued.kind != command.kind) continue;
            if (queued.kind == ReportTaskCommandKind::Period && !(queued.period == command.period)) continue;
            if (queued.sleep_day == command.sleep_day) {
                if (queued.intent == ReportRequestIntent::Build &&
                    command.intent == ReportRequestIntent::LoadMetadata) {
                    unlock();
                    return OperationAdmission::Accepted;
                }

                queued.force_rebuild =
                    queued.force_rebuild || command.force_rebuild;
                if (command.intent == ReportRequestIntent::Build) {
                    queued.intent = command.intent;
                }
                if (report_request_priority_higher(
                        command.priority, queued.priority)) {
                    queued.priority = command.priority;
                }
                queued.generation = command.generation;
                unlock();
                wake(Command);
                return OperationAdmission::Accepted;
            }
        }

        if (command_count >= AC_REPORT_TASK_COMMAND_CAPACITY) {
            ++command_drops;
            unlock();
            wake(Status);
            return OperationAdmission::Busy;
        }
        if (retry_slot) retry_slot->reset();

        if (command.kind == ReportTaskCommandKind::Rebuild) {
            rebuild_days = rebuild_state->indexed_days;
            rebuild = {};
            rebuild.generation = command.generation;
            rebuild.active = true;
            rebuild.first_day = command.first_day;
            rebuild.last_day = command.last_day;
            rebuild_next = rebuild_days->nearest(command.last_day.epoch_days(), false);
        }

        commands[command_count++] = command;
        unlock();
        wake(Command);
        return OperationAdmission::Accepted;
    }

    bool pop(ReportTaskCommand &command, bool read_only = false) {
        if (!lock()) return false;
        if (command_count == 0) {
            unlock();
            return false;
        }

        size_t selected = SIZE_MAX;
        for (size_t i = 0; i < command_count; ++i) {
            if (read_only && (commands[i].kind != ReportTaskCommandKind::MaterializeNight ||
                             commands[i].intent != ReportRequestIntent::LoadMetadata)) continue;
            if (commands[i].kind == ReportTaskCommandKind::PreviewDates ||
                commands[i].kind == ReportTaskCommandKind::RepairDates) {
                if (!catalog || local_background_work_blocked() ||
                    catalog_load_pending || store_catalog_load_pending ||
                    catalog_store.active() || pending_catalog_save ||
                    catalog_refresh.active() || store_catalog_loader.status().active() ||
                    capture_sources.active() || period_running || rebuild.active ||
                    !engine.idle() || generation_cleanup.deleting()) continue;
            }
            if (commands[i].kind == ReportTaskCommandKind::Period) {
                if (period_running || activity.ota_install_active) continue;
                if (!catalog_pages.present_days() &&
                    (!catalog || store_catalog_load_pending || store_catalog_loader.status().active())) continue;
            }
            if (selected == SIZE_MAX) selected = i;
            if (commands[i].priority == ReportRequestPriority::Foreground) {
                selected = i;
                break;
            }
        }
        if (selected == SIZE_MAX) { unlock(); return false; }

        command = commands[selected];
        for (size_t i = selected + 1; i < command_count; ++i) {
            commands[i - 1] = commands[i];
        }
        commands[--command_count] = {};
        if (command.kind == ReportTaskCommandKind::Period) {
            period_running = true;
            period_key = command.period;
        }
        unlock();
        return true;
    }

    std::shared_ptr<const ReportPeriodResult> *cached_period_locked(
            const ReportPeriodKey &key, const std::shared_ptr<const ReportPublishedState> &state) {
        if (!state || (!state->indexed_days && !state->catalog)) return nullptr;

        const size_t first = key.latest_catalog ? WebPeriodSlots : 0;
        const size_t end = key.latest_catalog ? WebPeriodSlots + 1 : WebPeriodSlots;
        for (size_t i = first; i < end; ++i) {
            if (!period_cache[i] || !(period_cache[i]->key == key)) continue;
            const auto &window = period_windows[i];
            if (window.monthly == bool(state->indexed_days) &&
                window.inputs == state->period_inputs(key) && !window.stale) return &period_cache[i];
        }
        return nullptr;
    }

    void start_period(const std::shared_ptr<const ReportPublishedState> &state) {
        period_month_read = {};
        period_completed.reset();
        const auto revision = state ? state->period_inputs(period_key) : 0;
        current_period.set(period_key, revision, state && state->indexed_days);

        if (state && state->indexed_days && period_key.latest_catalog) {
            const auto legacy = legacy_view.legacy_directory();
            const auto candidate = !catalog_pages.present_days() && legacy ? legacy->latest_resolved :
                catalog_pages.newest_month_with_resolved_night();
            if (period_service.start_latest_months(state->indexed_days, candidate)) return;
        } else if (state && (state->indexed_days
                ? period_service.start_months(period_key, state->indexed_days, state->store_catalog,
                                              state->layout_issues)
                : period_service.start(period_key, state->catalog, state->store_catalog, revision,
                                       state->layout_issues))) return;

        auto failed = std::make_shared<ReportPeriodResult>();
        failed->key = period_key;
        failed->revision = revision;
        copy_cstr(failed->error, sizeof(failed->error), "period_alloc");
        period_completed = std::move(failed);
    }

    // Called on the worker for committed dates, or with no date on mount/replay.
    void report_consumer_dates_changed(SleepDayId day = {}) {
        current_period.changed(day);
        for (auto &window : period_windows) window.changed(day);
    }

    bool layout_blocked(SleepDayId day) const {
        const auto issues = catalog_store.layout_issues();
        return issues && issues->blocked(day);
    }

    bool layout_blocks_refresh(const NightCatalogRefreshTarget &target) const {
        return target.valid() && layout_blocked(target.sleep_day);
    }

    void publish_activity(const ActivitySnapshot &next) {
        if (!lock()) return;

        pending_activity = next;
        activity_pending = true;
        unlock();
        wake(Activity);
    }

    void publish_capture_session(const EdfSessionMetadata &metadata) {
        if (!lock()) return;

        const bool changed =
            pending_capture.raw_segment_start_ms != metadata.raw_segment_start_ms ||
            pending_capture.capture_session_id != metadata.capture_session_id;
        if (changed) {
            pending_capture = metadata;
            capture_pending = true;
        }
        unlock();
        if (changed) wake(Capture);
    }

    // Both callers hold the publication lock. Release it before cancelling I/O.
    void replace_capture_session_and_unlock() {
        capture_session = pending_capture;
        capture_pending = false;
        unlock();

        (void)engine.cancel_background();
        capture_build = {};
        capture_evaluated_end_ms = 0;
        capture_attempt_end_ms = 0;
        capture_retry_at_ms = 0;
        capture_checked_revision = 0;
        capture_input.reset();
        capture_progress.reset();
        capture_attempt_progress.reset();
    }

    bool apply_capture_session() {
        if (!lock()) return false;
        if (!capture_pending) {
            unlock();
            return false;
        }

        // The recorder briefly has no active metadata between closing the old
        // files and opening the next segment. Keep their identity across it.
        if (activity.therapy_active && !pending_capture.raw_segment_start_ms) {
            capture_pending = false;
            unlock();
            return true;
        }
        if (rollover_session.raw_segment_start_ms && activity.therapy_active) {
            unlock();
            return false;
        }

        if (capture_session.raw_segment_start_ms &&
            pending_capture.raw_segment_start_ms &&
            capture_session.capture_session_id == pending_capture.capture_session_id &&
            capture_session.canonical_sleep_day < pending_capture.canonical_sleep_day) {
            rollover_session = capture_session;
            rollover_sources_ready = false;
        }

        replace_capture_session_and_unlock();
        return true;
    }

    bool capture_storage_ready() const {
        if (!storage_status || activity.ota_install_active ||
            activity.manual_update_check_active ||
            activity.export_work_claimed) return false;

        const StorageWorkloadSnapshot workload =
            storage_status->workload_snapshot();
        return workload.valid && workload.available && !workload.busy &&
               workload.edf_queued == 0 && !workload.maintenance_active;
    }

    bool schedule_capture(uint32_t now_ms) {
        if (activity.storage_low_space ||
            !activity.therapy_active || !capture_session.raw_segment_start_ms ||
            layout_blocked(capture_session.canonical_sleep_day) ||
            capture_build.valid() || catalog_load_pending ||
            store_purpose != CatalogStorePurpose::None ||
            !engine.idle() ||
            !capture_storage_ready() ||
            !deadline_due(now_ms, capture_retry_at_ms)) return false;

        const auto day = rollover_session.raw_segment_start_ms
            ? rollover_session.canonical_sleep_day : capture_session.canonical_sleep_day;
        if (catalog_pages.present_days() && !select_work_scope(day)) return false;

        if (rollover_session.raw_segment_start_ms) {
            if (layout_blocked(rollover_session.canonical_sleep_day)) {
                record_failure("capture", "report_layout_night_blocked",
                               rollover_session.canonical_sleep_day);
                rollover_session = {};
                rollover_sources_ready = false;
                return true;
            }

            if (edf_finalization_pending.load() || !catalog || pending_catalog_save ||
                refresh_generation || catalog_refresh.active() ||
                summary_acquisition.active()) return false;

            if (!rollover_sources_ready) {
                NightCatalogRefreshTarget target;
                target.sleep_day = rollover_session.canonical_sleep_day;
                copy_cstr(target.datalog_sleep_day, sizeof(target.datalog_sleep_day),
                          rollover_session.datalog_sleep_day);

                const uint32_t generation = next_catalog_generation();
                const auto admitted = catalog_refresh.request_refresh(
                    {}, true, rollover_session.timezone_offset_minutes,
                    generation, catalog, target, catalog_store.layout_issues());

                if (admitted == OperationAdmission::Accepted) {
                    refresh_generation = generation;
                    refresh_base_generation = catalog_generation;
                    refresh_target = target;
                    refresh_rollover = true;
                } else if (admitted == OperationAdmission::Rejected) {
                    capture_retry_at_ms = now_ms + CATALOG_RETRY_MAX_MS;
                    record_failure("capture", "report_sources_refresh_rejected",
                                   target.sleep_day, CATALOG_RETRY_MAX_MS);
                }
                return admitted == OperationAdmission::Accepted;
            }

            const auto *night = catalog->find(rollover_session.canonical_sleep_day);
            if (!night) {
                record_failure("capture", "report_night_missing",
                               rollover_session.canonical_sleep_day);
                rollover_session = {};
                rollover_sources_ready = false;
                return true;
            }

            ReportNightFailureStatus failure;
            if (find_failure(night->sleep_day, failure, 0) && !failure.retryable) {
                rollover_session = {};
                rollover_sources_ready = false;
                return true;
            }

            const auto key = ReportArtifactKey::result(night->sleep_day, night->source_revision);
            const auto request = engine.request(key, ReportRequestPriority::Reconcile,
                                                catalog_generation);

            if (request.status == ReportRequestEnqueueStatus::Full ||
                request.status == ReportRequestEnqueueStatus::Invalid) {
                capture_retry_at_ms = now_ms + CATALOG_RETRY_MAX_MS;
                return false;
            }
            capture_build = key;
            return true;
        }

        const auto progress = storage_status->edf_progress_snapshot();
        if (!progress) return false;

        const bool progress_changed = capture_checked_revision != progress->revision;
        if (progress_changed) {
            if (!capture_input.prepare(capture_session, progress)) {
                capture_retry_at_ms = now_ms + CATALOG_RETRY_MAX_MS;
                return false;
            }
            capture_checked_revision = progress->revision;
        }
        const int64_t end_ms = capture_input.closed_end();
        if (end_ms <= capture_session.canonical_segment_start_ms ||
            (end_ms <= capture_evaluated_end_ms && !progress_changed)) return false;

        if (!capture_sources_ready(now_ms)) return false;

        bool rewritten = false;
        if (!capture_input.publication_due(catalog, capture_evaluated_end_ms,
                                           capture_progress.get(), rewritten)) {
            return false;
        }

        const auto previous = catalog_pages.present_days() && catalog
            ? catalog->find(day) ? NightCatalogBuilder::select_night(*catalog, day) : empty_scope
            : catalog;
        if (catalog && !previous) return false;
        const auto next = capture_input.build(previous, end_ms);
        if (!next) {
            capture_checked_revision = 0;
            capture_retry_at_ms = now_ms + CATALOG_RETRY_MAX_MS;
            return false;
        }

        const auto *night = next->find(capture_session.canonical_sleep_day);
        if (!night) return false;

        const ReportArtifactKey key = ReportArtifactKey::result(
            night->sleep_day, night->source_revision);
        const auto *current = catalog ? catalog->find(night->sleep_day) : nullptr;
        ReportNightFailureStatus failure;
        if (!rewritten && current &&
            current->source_revision == night->source_revision &&
            find_failure(night->sleep_day, failure, 0) && !failure.retryable) {
            capture_evaluated_end_ms = end_ms;
            capture_progress = progress;
            return false;
        }

        const uint32_t generation = next_catalog_generation();
        accept_catalog(next, generation, false);
        pending_catalog_save = next;
        pending_catalog_save_generation = catalog_generation;
        const auto request = engine.request(
            key, ReportRequestPriority::Reconcile, generation, rewritten);
        if (request.status == ReportRequestEnqueueStatus::Full ||
            request.status == ReportRequestEnqueueStatus::Invalid) {
            capture_checked_revision = 0;
            capture_retry_at_ms = now_ms + CATALOG_RETRY_MAX_MS;
            return false;
        }

        capture_build = key;
        capture_attempt_end_ms = end_ms;
        capture_attempt_progress = progress;
        return true;
    }

    OperationAdmission publish_session_ended(
        uint32_t sessions_ended,
        const NightCatalogRefreshTarget &target,
        bool finalization_pending) {
        // Publish the storage gate even when the session-hint mutex is busy.
        if (edf_finalization_pending.exchange(finalization_pending) != finalization_pending) {
            wake(RefreshInputs);
        }

        if (sessions_ended == 0) return OperationAdmission::Accepted;
        if (!lock()) return OperationAdmission::Busy;

        if (last_sessions_ended != 0 &&
            static_cast<int32_t>(sessions_ended - last_sessions_ended) <= 0) {
            unlock();
            return OperationAdmission::Accepted;
        }

        const bool count_gap =
            (last_sessions_ended == 0 && sessions_ended != 1) ||
            (last_sessions_ended != 0 &&
             sessions_ended != last_sessions_ended + 1);
        if (pending_session_ended.pending) {
            pending_session_ended.full_reconcile =
                pending_session_ended.full_reconcile || count_gap ||
                !target.valid() ||
                !same_refresh_target(pending_session_ended.target, target);
            if (!pending_session_ended.full_reconcile) {
                pending_session_ended.target = target;
            }
        } else {
            pending_session_ended.pending = true;
            pending_session_ended.full_reconcile = count_gap ||
                !target.valid();
            pending_session_ended.target =
                pending_session_ended.full_reconcile
                    ? NightCatalogRefreshTarget{} : target;
        }
        last_sessions_ended = sessions_ended;
        control.background_active = true;
        control.post_therapy_settle_pending = true;
        unlock();
        wake(RefreshInputs);
        return OperationAdmission::Accepted;
    }

    OperationAdmission publish_timezone_change(uint32_t revision,
                                                bool offset_valid,
                                                int32_t offset_minutes) {
        if (!lock()) return OperationAdmission::Busy;

        const bool changed = timezone_seen &&
            revision != timezone_revision;
        timezone_seen = true;
        timezone_revision = revision;
        timezone_offset_valid = offset_valid;
        timezone_offset_minutes = offset_minutes;
        if (!changed) {
            unlock();
            return OperationAdmission::Accepted;
        }

        pending_timezone_change = true;
        control.background_active = true;
        unlock();
        wake(RefreshInputs);
        return OperationAdmission::Accepted;
    }

    OperationAdmission publish_source_change(
        const ReportSourceChange &change) {
        if (!change.removals.owners && !change.valid() && !change.oximetry.pending)
            return OperationAdmission::Rejected;
        if (!change.removals.owners && !change.valid() && !change.oximetry.refresh_originals)
            return OperationAdmission::Accepted;
        if (!lock()) return OperationAdmission::Busy;

        pending_removals.merge(change.removals);
        if (change.oximetry.pending && change.oximetry.refresh_originals) {
            originals_dirty.store(true);
            oximetry_export_result.reset();
            pending_oximetry_change.merge(change.oximetry);
        }

        if (change.valid()) {
            ReportSourceChange stamped = change;
            source_change_revision = increment_generation(source_change_revision);
            stamped.revision = source_change_revision;
            merge_report_source_change(pending_source_changes, pending_source_change_count, stamped);
        }

        if (change.valid() || change.removals.owners) control.background_active = true;
        unlock();
        wake(Sources);
        return OperationAdmission::Accepted;
    }

    bool apply_pending_source_changes(uint32_t now_ms) {
        if (!lock()) return false;
        if (!pending_source_change_count && !pending_oximetry_change.pending && !pending_removals.owners) {
            unlock();
            return false;
        }

        ReportSourceChange pending[AC_REPORT_SOURCE_CHANGE_CAPACITY];
        const size_t pending_count = pending_source_change_count;
        for (size_t i = 0; i < pending_count; ++i) {
            pending[i] = pending_source_changes[i];
        }
        pending_source_change_count = 0;
        const auto oximetry = pending_oximetry_change;
        pending_oximetry_change = {};
        auto removals = pending_removals;
        if (catalog_store.active() || catalog_store.staging()) removals.owners &= ~RemovedStorageFiles::NightStore;
        if (catalog_store.active() || catalog_store.staging() || catalog_refresh.active() ||
            date_repair.active() || pending_catalog_save || pending_source_update) {
            removals.owners &= ~RemovedStorageFiles::MonthlyIndex;
        }
        if (summary_archive.status().active) removals.owners &= ~RemovedStorageFiles::SummaryJournal;
        pending_removals.owners &= ~removals.owners;
        if (!(pending_removals.owners & RemovedStorageFiles::NightStore))
            pending_removals.first_source = pending_removals.last_source = {};
        if (removals.owners & RemovedStorageFiles::MonthlyIndex) {
            requested_month = {};
            requested_month_signal.reset();
            failed_month = 0;
            clear_period_cache();
        }
        unlock();

        if (removals.owners & (RemovedStorageFiles::NightStore | RemovedStorageFiles::NightSources |
                               RemovedStorageFiles::MonthlyIndex | RemovedStorageFiles::SummaryJournal)) {
            history_source_changed(removals.first_source, removals.last_source, now_ms);
        }
        if (removals.owners & RemovedStorageFiles::MonthlyIndex) invalidate_month_index();
        if (removals.owners & RemovedStorageFiles::SummaryJournal) summary_archive.forget_media();
        if (removals.owners & RemovedStorageFiles::NightStore)
            catalog_store.invalidate_sources(removals.first_source, removals.last_source);
        if (removals.owners & (RemovedStorageFiles::NightSources | RemovedStorageFiles::NightStore))
            schedule_reconcile(now_ms, false);

        oximetry_archive.invalidate(oximetry);
        for (size_t i = 0; i < pending_count; ++i) {
            history_source_changed(pending[i].first_day, pending[i].last_day, now_ms);
            merge_report_source_change(source_changes,
                                       source_change_count,
                                       pending[i]);
        }
        return pending_count != 0 || oximetry.pending || removals.owners;
    }

    std::shared_ptr<const ReportPublishedState> published_state() const {
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
        return std::atomic_load_explicit(
            &published, std::memory_order_acquire);
#pragma GCC diagnostic pop
    }

    void clear_period_cache() {
        for (auto &entry : period_cache) entry.reset();
        publish_latest_success({});
    }

    void publish_latest_success(std::shared_ptr<const ReportPeriodResult> result) {
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
        std::atomic_store_explicit(&latest_success, std::move(result), std::memory_order_release);
#pragma GCC diagnostic pop
    }

    static unsigned month_key(SleepDayId day) {
        int year;
        unsigned month, dom;
        return day.valid() && calendar_civil_from_days(day.epoch_days(), year, month, dom)
            ? unsigned(year) * 12 + month : 0;
    }

    void request_month(SleepDayId day, ReportMonthRead *read = nullptr) {
        if (!day.valid() || !lock()) return;
        const bool admitted = !requested_month.valid() ||
            (failed_month && month_key(requested_month) == failed_month && month_key(day) != failed_month);
        if (admitted) {
            requested_month = day;
            requested_month_signal.reset();
        }
        if (read && month_key(requested_month) == month_key(day)) {
            if (!requested_month_signal) {
                try {
                    requested_month_signal = read->signal ? read->signal :
                        std::make_shared<ReportMonthRead::Signal>(nullptr);
                } catch (const std::bad_alloc &) { read->error = "report_month_alloc_failed"; }
            }
            read->signal = requested_month_signal;
        }
        unlock();
        if (admitted) wake(Command);
    }

    void request_directory() {
        if (!legacy_view_requested.exchange(true)) wake(Command);
    }

    void admit_night_command(const ReportTaskCommand &command) {
        const auto state = published_state();
        bool pending = false;
        auto scope = state && state->indexed_days ? task_owner.month_snapshot(command.sleep_day, pending)
                                                  : catalog;
        if (!scope || pending) {
            if (pending || !catalog) (void)enqueue(command);
            return;
        }

        const auto *night = scope->find(command.sleep_day);
        if (!night || layout_blocked(command.sleep_day)) return;
        const auto intent = command.intent;
        engine.use_month(scope);
        const auto queued = engine.request(ReportArtifactKey::result(command.sleep_day, night->source_revision),
                                           command.priority, command.generation, command.force_rebuild, intent);
        engine.use_month(catalog);

        if (queued.status == ReportRequestEnqueueStatus::Full) (void)enqueue(command);
        else if (queued.status == ReportRequestEnqueueStatus::Invalid)
            record_failure("queue_build", "report_request_rejected", command.sleep_day);
        else if (intent == ReportRequestIntent::Build) clear_failure(command.sleep_day);
    }

    void months_available(const NightCatalogHead &head, const NightCatalogAvailableYears &) override {
        legacy_view.forget_media();
        legacy_view_requested = false;
        month_reader.read_committed(*catalog_reads, head, CATALOG_STORE_GENERATION);
        resident_months[0].reset();
        resident_months[1].reset();
        reading_month = {};
        settled = false;
        empty_scope = NightCatalogBuilder::build({});
        durable_scope = empty_scope;
        catalog = durable_scope;

        record_durable_catalog_generation(next_catalog_generation());
        catalog_generation = durable_catalog_generation;
        const auto present = catalog_pages.present_days();
        initial_scope = present ? present->nearest(INT32_MAX, false) : SleepDayId{};
        if (initial_scope.valid()) request_month(initial_scope);
        report_consumer_dates_changed();
        publish_state();
    }

    void invalidate_month_index() {
        catalog_migration.cancel();
        legacy_view.forget_media();
        legacy_reader.forget_media();
        legacy_view_requested = false;
        month_reader.forget_media();
        reading_month = {};
        reading_month_signal.reset();
        for (auto &month : resident_months) month.reset();
        initial_scope = {};
        durable_scope.reset();
        catalog.reset();
        catalog_pages.invalidate_index();
        engine.clear();
        engine.use_month({});

        period_service.cancel();
        period_service.clear_cache();
        catalog_store.forget_media();
        store_catalog_loader.cancel();
        store_catalog_loader.reset();
        store_catalog_load_pending = true;
        catalog_load_pending = true;
        index_mounted = false;
        month_retry_at = catalog_store_retry_at_ms = 0;
        publish_state();
    }

    bool poll_index_start(uint32_t now_ms) {
        using Page = NightCatalogPageStorage::State;
        using Migration = NightCatalogMigration::State;
        if (!deadline_due(now_ms, catalog_store_retry_at_ms)) return false;

        const auto phase = catalog_migration.state();
        if (phase == Migration::Failed || catalog_pages.state() == Page::Error) {
            catalog_migration.cancel();
            catalog_pages.invalidate_index();
            index_mounted = false;
            catalog_store_retry_at_ms = now_ms + retry_delay(catalog_store_retry_attempt);
            advance_retry(catalog_store_retry_attempt);
            record_failure("load_catalog", "report_index_migration_failed", {},
                           deadline_remaining(now_ms, catalog_store_retry_at_ms));
            return true;
        }

        if (phase == Migration::Copy || phase == Migration::Commit) return catalog_migration.poll();
        if (phase == Migration::Idle) {
            if (!index_mounted) {
                if (catalog_pages.state() == Page::Idle) return catalog_pages.mount(CATALOG_STORE_GENERATION);
                if (catalog_pages.state() != Page::Ready) return catalog_pages.poll();
                catalog_store.use_month_index(catalog_pages, store_catalog);
                index_mounted = true;
                return true;
            }
            return catalog_migration.start(legacy_reader, catalog_pages,
                                           CATALOG_STORE_GENERATION, store_catalog);
        }

        catalog_load_pending = false;
        catalog_store_retry_attempt = 0;
        catalog_store_retry_at_ms = 0;
        oximetry_clock_catalog_ready = true;
        catalog_store.use_month_index(catalog_pages, store_catalog);
        // A missing head after migration means there is no index to serve
        // while waiting for the ordinary history refresh deadline.
        if (!catalog_pages.head().bytes()) schedule_reconcile(now_ms, false);
        publish_state();
        return true;
    }

    void dates_committed(const NightCatalogHead &head, NightCatalogChangedDates changes) override {
        month_reader.read_committed(*catalog_reads, head, CATALOG_STORE_GENERATION);
        if (reading_month.valid()) request_month(reading_month);
        reading_month = {};

        for (const auto &month : changes) {
            const auto first = calendar_days_from_civil(month.year, month.month, 1);
            const auto last = first + calendar_days_in_month(month.year, month.month);
            if (catalog_store.staging_parked()) {
                SleepDayId day;
                SleepDayId::from_epoch_days(first, day);
                catalog_refresh.revisit_parked_month(day, catalog_store);
            }
            for (auto bits = month.added | month.changed | month.removed; bits; bits &= bits - 1) {
                SleepDayId day;
                SleepDayId::from_epoch_days(first + __builtin_ctz(bits), day);
                report_consumer_dates_changed(day);
                const bool removed = month.removed & (1u << __builtin_ctz(bits));
                try {
                    if (removed) changed_idle_days.set(day, false);
                    else if ((day.epoch_days() > idle_bound || refresh_target.directory_day.valid()) &&
                             !(pending_source_update && pending_source_update->find(day)))
                        changed_idle_days.set(day, true);
                } catch (const std::bad_alloc &) {
                    reset_background_pass();
                }
                if (removed) engine.publish_date(day, {});
                else if (pending_source_update && pending_source_update->find(day))
                    engine.publish_date(day, pending_source_update);
                else if (pending_catalog_save && pending_catalog_save->find(day))
                    engine.publish_date(day, pending_catalog_save);
                else {
                    // This commit changed the day, even when its new page
                    // isn't resident. Work pinned to its old source must stop.
                    engine.publish_date(day, {});
                }

                // ring_offset considers UTC date minus two through plus one.
                const int64_t utc = int64_t(day.epoch_days()) * 86400000;
                oximetry_archive.night_offsets_changed(utc - 86400000, utc + 3 * 86400000);
            }
            for (auto &lease : resident_months) {
                if (!lease || !lease->size()) continue;
                const auto day = lease->record(0)->sleep_day;
                if (day.epoch_days() < first || day.epoch_days() >= last) continue;
                lease.reset();
                if (catalog_pages.present_days()->contains(day)) request_month(day);
            }
        }

        if (catalog_store.active()) record_durable_catalog_generation(catalog_store.status().generation);
        else record_durable_catalog_generation(next_catalog_generation());
        catalog_generation = durable_catalog_generation;
        settled = false;
        publish_state();
    }

    bool select_work_scope(SleepDayId day) {
        if (!day.valid() || pending_catalog_save || catalog_refresh.active() ||
            refresh_generation || store_purpose != CatalogStorePurpose::None) return false;

        bool pending;
        auto scope = task_owner.month_snapshot(day, pending);
        if (pending) return false;
        if (!scope) scope = empty_scope;
        if (!scope) return false;

        if (scope == durable_scope && catalog) return true;
        durable_scope = scope;
        catalog = std::move(scope);
        engine.use_month(catalog);
        store_catalog_loader.cancel();
        store_catalog_loader.reset();
        store_catalog_load_pending = true;
        store_catalog_load_generation = catalog_generation;
        return true;
    }

    std::shared_ptr<const ReportCalendarDays> indexed_dates(bool visible) const {
        auto days = visible ? catalog_pages.visible_days() : catalog_pages.present_days();
        if (days) return days;
        const auto dir = legacy_view.legacy_directory();
        return dir ? std::shared_ptr<const ReportCalendarDays>(dir, visible ? &dir->visible : &dir->present)
                   : nullptr;
    }

    bool poll_requested_month(uint32_t now_ms) {
        if (!deadline_due(now_ms, month_retry_at)) return false;
        const bool legacy = catalog_migration.first_adoption() && !catalog_pages.present_days();
        if (legacy && !legacy_view.legacy_directory() && legacy_view_requested.load()) {
            if (legacy_view.active()) {
                const bool worked = legacy_view.poll();
                if (legacy_view.legacy_directory()) {
                    if (!catalog) catalog = NightCatalogBuilder::build({});
                    if (!catalog_generation) catalog_generation = next_catalog_generation();
                    publish_state();
                } else if (!legacy_view.active()) month_retry_at = now_ms + CATALOG_RETRY_MIN_MS;
                return worked;
            }
            return catalog_migration.request_directory(legacy_view) == OperationAdmission::Accepted;
        }
        const auto dates = indexed_dates(false);
        if (!dates) return false;
        using Page = NightCatalogPageStorage::State;
        if (!reading_month.valid()) {
            if (!lock(0)) return false;
            if (failed_month && month_key(requested_month) == failed_month) {
                if (!deadline_due(now_ms, failed_month_retry_at)) { unlock(); return false; }
                failed_month = 0;
            }
            reading_month = requested_month;
            requested_month = {};
            reading_month_signal = std::move(requested_month_signal);
            unlock();
            if (!reading_month.valid()) return false;

            if (!dates->contains(reading_month) ||
                (resident_months[0] && resident_months[0]->find(reading_month)) ||
                (resident_months[1] && resident_months[1]->find(reading_month))) {
                reading_month = {};
                return true;
            }
            // A listing-only commit can select a new year without changing any night.
            if (!legacy && month_reader.head().bytes() != catalog_pages.head().bytes())
                month_reader.read_committed(*catalog_reads, catalog_pages.head(), CATALOG_STORE_GENERATION);

            if (legacy ? catalog_migration.request_month(legacy_view, reading_month) == OperationAdmission::Accepted
                       : month_reader.load(reading_month)) return true;
        } else if (legacy && legacy_view.active()) {
            return legacy_view.poll();
        } else if (legacy ? legacy_view.status().state == NightCatalogStoreState::Ready :
                            month_reader.state() == Page::Loaded) {
            auto next = legacy ? legacy_view.take_snapshot() : month_reader.loaded()->records();
            if (next && next->find(reading_month)) {
                resident_months[1] = std::move(resident_months[0]);
                absent_metadata[1] = absent_metadata[0];
                absent_metadata[0] = 0;
                resident_months[0] = std::move(next);
                reading_month = {};
                month_retry_at = 0;
                publish_state();
                if (initial_scope.valid() && resident_months[0]->find(initial_scope) &&
                    select_work_scope(initial_scope)) {
                    initial_scope = {};
                    publish_state();
                }
                return true;
            }
        } else if (!legacy && month_reader.state() != Page::Error) {
            return month_reader.poll();
        }

        if (!lock(0)) return false;
        const char *error = "report_month_load_failed";
        failed_month = month_key(reading_month);
        failed_month_retry_at = now_ms + CATALOG_RETRY_MIN_MS;
        if (reading_month_signal) reading_month_signal->store(error);
        // Pollers may already have requested another day in this same page.
        // Finish that wait too, but leave a different pending month alone.
        if (month_key(requested_month) == failed_month) {
            if (requested_month_signal) requested_month_signal->store(error);
            requested_month_signal.reset();
            requested_month = {};
        }
        unlock();

        record_failure("load_month", error, reading_month, CATALOG_RETRY_MIN_MS);
        if (!legacy) month_reader.read_committed(*catalog_reads, catalog_pages.head(), CATALOG_STORE_GENERATION);
        reading_month = {};
        reading_month_signal.reset();
        return true;
    }

    bool publish_state() {
        presentation_pending = true;
        const auto previous = published_state();
        const auto visible = indexed_dates(true);
        const auto json = build_paged_report_catalog_json(visible, store_catalog,
            durable_catalog_generation, previous ? previous->catalog_json : nullptr,
            oximetry_archive.catalog(), oximetry_archive.visible_days(), oximetry_archive.loaded_days(),
            oximetry_archive.revision());

        std::shared_ptr<const ReportPublishedState> next =
            std::make_shared<ReportPublishedState>(ReportPublishedState{
                catalog, store_catalog, json,
                catalog_store.layout_issues(), oximetry_archive.devices(), indexed_dates(false),
                {resident_months[0], resident_months[1]},
                {absent_metadata[0], absent_metadata[1]}, catalog_load_pending});
        if (!next) return false;

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
        std::atomic_store_explicit(
            &published, std::move(next), std::memory_order_release);
#pragma GCC diagnostic pop
        // A request waiting for the directory or a month has no engine ticket.
        if (catalog && (!previous || !previous->catalog ||
                        (resident_months[0] && resident_months[0] != previous->months[0]))) {
            catalog_page_completed = true;
            status_pending = true;
        }
        presentation_pending = catalog && !json;
        return !presentation_pending;
    }

    void accept_store_catalog(
        std::shared_ptr<const ReportSignalStoreCatalog> next) {
        if (!next) return;

        store_catalog = std::move(next);
        if (catalog_pages.present_days()) catalog_store.use_month_index(catalog_pages, store_catalog);
        generation_cleanup.publish(store_catalog);
        engine.publish_store_catalog(store_catalog);
        if (!publish_state()) {
            record_failure("publish_status", "report_snapshot_alloc_failed");
        }
    }

    void accept_store_metadata(const ReportSignalStoreMetadata &metadata) {
        // A scan started from the old projection cannot supersede a newer
        // metadata read or build that completed while it was running.
        if (store_catalog_loader.status().active()) {
            store_catalog_loader.cancel();
            store_catalog_loader.reset();
            store_catalog_load_pending = true;
        }
        auto next = store_catalog
            ? ReportSignalStoreCatalogBuilder::upsert(*store_catalog, metadata)
            : ReportSignalStoreCatalogBuilder::build(&metadata, 1);

        if (next) {
            accept_store_catalog(std::move(next));
        } else {
            // The file is already committed. Do not reuse the stale RAM copy
            // on discovery; readers keep their previous published owner.
            store_catalog.reset();
            engine.publish_store_catalog({});
            store_catalog_load_pending = catalog != nullptr;
            store_catalog_load_generation = catalog_generation;
            store_catalog_load_retry_at_ms = 0;
            store_catalog_load_retry_attempt = 0;

            record_failure("publish_metadata", "report_store_catalog_alloc_failed",
                           metadata.view.night.sleep_day);
        }
    }

    void accept_catalog(std::shared_ptr<const NightCatalog> next,
                        uint32_t generation,
                        bool discover_stored_nights = true) {
        if (!next || generation == 0) return;
        settled = false;

        observe_catalog_generation(generation);
        catalog_generation = monotonic_generation(
            generation, catalog_generation);
        const bool reconcile_store = !catalog_pages.present_days() && (!catalog || discover_stored_nights);

        catalog = std::move(next);
        oximetry_clock_catalog_ready = true;
        if (!catalog_pages.present_days()) {
            // Legacy publication replaces the catalog without a changed-date list.
            if (current_period.moving_end) current_period.changed({});
            for (auto &window : period_windows) if (window.moving_end) window.changed({});
        }
        if (catalog_pages.present_days()) engine.use_month(catalog);
        else engine.publish_catalog(catalog);

        if (!catalog_pages.present_days() && !summary_acquisition.snapshot()) {
            summary_acquisition.seed(
                NightCatalogSummarySnapshot::from_catalog(*catalog));
        }

        if (store_catalog && reconcile_store) {
            std::shared_ptr<const ReportSignalStoreCatalog> reconciled =
                ReportSignalStoreCatalogBuilder::reconcile(
                    store_catalog, *catalog);
            if (reconciled) {
                store_catalog = std::move(reconciled);
            } else {
                record_failure("reconcile_metadata", "report_store_catalog_alloc_failed");
            }
        } else if (!store_catalog) {
            store_catalog = ReportSignalStoreCatalogBuilder::build(
                nullptr, 0);
        }
        generation_cleanup.publish(store_catalog);
        engine.publish_store_catalog(store_catalog);

        store_catalog_loader.cancel();
        store_catalog_loader.reset();
        store_catalog_load_pending = discover_stored_nights;
        store_catalog_load_generation = catalog_generation;
        store_catalog_load_retry_at_ms = 0;
        store_catalog_load_retry_attempt = 0;

        if (!catalog_pages.present_days()) reset_background_pass();
        if (!publish_state()) {
            record_failure("publish_status", "report_snapshot_alloc_failed");
        }
    }

    bool merge_loaded_sources(std::shared_ptr<const NightCatalog> loaded,
                              SourceRevision expected_revision,
                              uint8_t expected_source_flags) {
        const auto *night = loaded && loaded->size() == 1
            ? loaded->record(0) : nullptr;
        const auto *current = night && catalog
            ? catalog->find(night->sleep_day) : nullptr;
        if (!current || !current->sources_external || night->sources_external ||
            current->source_revision != expected_revision ||
            current->source_flags != expected_source_flags) {
            return false;
        }

        const bool changed = current->source_revision != night->source_revision ||
                             current->source_flags != night->source_flags;
        if (changed && catalog_store.installing()) return false;

        const auto merged = NightCatalogBuilder::upsert_night(
            *catalog, *loaded, night->sleep_day);
        if (!merged) {
            record_failure("merge_sources", "report_catalog_merge_failed",
                           night->sleep_day);
            return false;
        }

        if (changed) {
            const auto summary = summary_acquisition.snapshot();
            const auto repaired_summary = summary
                ? NightCatalogSummarySnapshot::replace_night(
                      *summary, *loaded, current->summary_identity)
                : NightCatalogSummarySnapshot::from_catalog(*merged);
            if (!repaired_summary) {
                record_failure("merge_summary", "report_summary_merge_failed",
                               night->sleep_day);
                return false;
            }

            // A sources write can complete before a reboot interrupts the index
            // write. Recover that night from its complete, atomic source file.
            const bool post_therapy = post_therapy_build.sleep_day == night->sleep_day;
            summary_acquisition.seed(repaired_summary);
            accept_catalog(merged, next_catalog_generation(), false);
            pending_catalog_save = catalog_pages.present_days() ? loaded : catalog;
            pending_catalog_save_generation = catalog_generation;
            if (post_therapy) {
                post_therapy_build = ReportArtifactKey::result(
                    night->sleep_day, night->source_revision);
            }
        } else {
            catalog = merged;
            if (catalog_pages.present_days()) engine.use_month(catalog);
            else engine.publish_catalog(catalog);
            if (!publish_state()) {
                record_failure("publish_status", "report_snapshot_alloc_failed");
            }
        }
        return true;
    }

    bool capture_sources_ready(uint32_t now_ms) {
        const auto *night = catalog
            ? catalog->find(capture_session.canonical_sleep_day) : nullptr;
        if (!night || !night->sources_external) return true;
        if (capture_sources_pending) return false;

        const auto admitted = capture_sources.request_load_night(
            *night, catalog_generation);
        if (admitted == OperationAdmission::Accepted) {
            capture_sources_pending = true;
            capture_sources_revision = night->source_revision;
            capture_sources_flags = night->source_flags;
        } else if (admitted == OperationAdmission::Rejected) {
            capture_retry_at_ms = now_ms + CATALOG_RETRY_MAX_MS;
            record_failure("load_capture_sources", "report_sources_load_rejected",
                           night->sleep_day, CATALOG_RETRY_MAX_MS);
        }
        return false;
    }

    bool observe_capture_sources(uint32_t now_ms) {
        if (!capture_sources_pending) return false;
        if (catalog_store.installing()) return false;
        if (capture_sources.active()) return capture_sources.poll();

        capture_sources_pending = false;
        capture_checked_revision = 0;
        const auto *current = catalog
            ? catalog->find(capture_session.canonical_sleep_day) : nullptr;
        auto loaded = capture_sources.take_snapshot();
        if (!current || !current->sources_external ||
            current->source_revision != capture_sources_revision ||
            current->source_flags != capture_sources_flags) return true;

        if (capture_sources.status().state != NightCatalogStoreState::Ready) {
            capture_retry_at_ms = now_ms + CATALOG_RETRY_MAX_MS;
            record_failure("load_capture_sources", capture_sources.status().error,
                           current->sleep_day, CATALOG_RETRY_MAX_MS);
        } else if (!merge_loaded_sources(std::move(loaded), capture_sources_revision,
                                         capture_sources_flags)) {
            capture_retry_at_ms = now_ms + CATALOG_RETRY_MAX_MS;
        }
        return true;
    }

    void release_loaded_sources() {
        if (pending_catalog_save || catalog_store.active() ||
            catalog_store.status().generation != catalog_generation) return;

        const auto index = catalog_store.snapshot();
        if (!index || index == catalog ||
            (index->size() && !index->record(0)->sources_external)) return;

        catalog = index;
        if (catalog_pages.present_days()) {
            durable_scope = index;
            engine.use_month(catalog);
        } else engine.publish_catalog(catalog);
        if (!publish_state()) {
            record_failure("publish_status", "report_snapshot_alloc_failed");
        }
    }

    void discard_refresh_stage() {
        if (!staging_generation || catalog_store.installing()) return;

        catalog_store.cancel();
        if (resuming_history) forget_history_checkpoint();
        if (store_purpose == CatalogStorePurpose::StageCleanup ||
            store_purpose == CatalogStorePurpose::StageNight) {
            store_purpose = CatalogStorePurpose::None;
        }
        staging_generation = 0;
        refresh_candidate.reset();
        refresh_install_complete = false;
    }

    void remember_failure(const ReportEngineCompletion &completion,
                          uint32_t now_ms) {
        if (!completion.valid() || completion.error[0] == '\0' ||
            !lock(20)) {
            return;
        }

        ReportNightFailureEntry *entry = nullptr;
        const bool metadata_only =
            completion.request.intent == ReportRequestIntent::LoadMetadata;
        auto &entries = metadata_only ? metadata_failures : failures;
        auto &cursor = metadata_only ? metadata_failure_cursor : failure_cursor;

        for (ReportNightFailureEntry &candidate : entries) {
            if (candidate.valid() &&
                candidate.sleep_day ==
                    completion.request.artifact.sleep_day) {
                entry = &candidate;
                break;
            }
        }
        if (!entry) {
            entry = &entries[cursor++ % AC_REPORT_TASK_BUILD_CAPACITY];
        }

        entry->sleep_day = completion.request.artifact.sleep_day;
        entry->source_revision =
            completion.request.artifact.source_revision;
        copy_cstr(entry->error, sizeof(entry->error), completion.error);
        entry->source_preservation_failed = completion.source_preservation_failed;
        entry->retryable =
            strcmp(completion.error, "report_source_expired") != 0 &&
            strcmp(completion.error, "report_source_changed_incomplete") != 0 &&
            strcmp(completion.error, "report_local_fallback_unavailable") != 0 &&
            strcmp(completion.error, "report_fallback_clock_or_sessions_changed") != 0;
        entry->retry_at_ms = entry->retryable
            ? now_ms + MATERIALIZE_RETRY_MS : 0;
        unlock();
    }

    void clear_failure(SleepDayId sleep_day,
                       ReportRequestIntent intent = ReportRequestIntent::Build) {
        if (!lock(20)) return;
        auto &entries = intent == ReportRequestIntent::LoadMetadata
            ? metadata_failures : failures;

        for (ReportNightFailureEntry &entry : entries) {
            if (entry.sleep_day == sleep_day) entry = {};
        }
        unlock();
    }

    bool find_failure(SleepDayId sleep_day,
                      ReportNightFailureStatus &out,
                      uint32_t timeout_ms,
                      ReportRequestIntent intent = ReportRequestIntent::Build) const {
        out = {};
        if (!sleep_day.valid() || !lock(timeout_ms)) return false;

        const auto state = published_state();
        const auto *month = state && state->indexed_days ? state->month_for(sleep_day)
            : state ? state->catalog.get() : nullptr;
        const NightCatalogRecord *night = month ? month->find(sleep_day) : nullptr;
        const auto &entries = intent == ReportRequestIntent::LoadMetadata
            ? metadata_failures : failures;

        for (const ReportNightFailureEntry &entry : entries) {
            if (!entry.valid() || entry.sleep_day != sleep_day ||
                !night || entry.source_revision != night->source_revision) {
                continue;
            }

            if (intent == ReportRequestIntent::LoadMetadata && entry.retryable &&
                deadline_due(last_step_ms, entry.retry_at_ms)) {
                continue;
            }

            copy_cstr(out.error, sizeof(out.error), entry.error);
            out.retryable = entry.retryable;
            out.source_preservation_failed = entry.source_preservation_failed;
            out.retry_after_ms = entry.retryable
                ? deadline_remaining(last_step_ms, entry.retry_at_ms) : 0;
            unlock();
            return true;
        }
        unlock();
        if (intent == ReportRequestIntent::LoadMetadata) return false;

        const auto *stored = state && state->store_catalog
            ? state->store_catalog->find(sleep_day) : nullptr;
        if (night && stored && stored->rejected_source_revision ==
                                   night->source_revision) {
            copy_cstr(out.error, sizeof(out.error), "report_source_changed_incomplete");
            out.retryable = false;
            return true;
        }
        return false;
    }

    bool device_work_blocks_reports() const {
        return edf_finalization_pending.load() ||
               activity.therapy_active || activity.realtime_stream_active ||
               activity.ota_install_active || activity.export_work_claimed ||
               activity.manual_update_check_active;
    }

    bool local_background_work_blocked() const {
        return device_work_blocks_reports() || activity.foreground_report_demand ||
               engine.foreground_active() || period_running;
    }

    // Only park a completed pass. A false poll from an owner waiting on I/O
    // or admission is not proof of quiescence.
    bool completed_pass() {
        if (!catalog || next_idle_day().valid() || reading_month.valid() || idle_pass_failed ||
            catalog_load_pending || store_catalog_load_pending || layout_retry_at_ms ||
            catalog_store.cleanup_pending() || capture_sources_pending || capture_build.valid() ||
            status_pending || presentation_pending ||
            !generation_cleanup.settled() || !archiving_summary.device_serial.empty() ||
            summary_archive.status().active || summary_retry_attempt || originals_dirty.load() ||
            oximetry_archive.scan_pending() || oximetry_archive.tracks_pending() ||
            (spool_availability_needed && activity.supports_as11_spools && activity.as11_rpc_available))
            return false;

        if (!lock(0)) return false;
        const bool ready = published_operational.condition == ReportTaskCondition::Complete &&
            !control.background_active && !queued_inputs() && !requested_month.valid();
        unlock();
        return ready;
    }

    // The exchange at dispatch transfers ownership of the hints; it does not
    // acknowledge them. A busy mailbox stays pending across subsequent passes.
    void acknowledge_inputs(bool archive_observed) {
        if (!pending_inputs || !lock(0)) return;
        if (!command_count) pending_inputs &= ~Command;
        if (!activity_pending) pending_inputs &= ~Activity;
        if (!capture_pending) pending_inputs &= ~Capture;
        if (!pending_session_ended.pending && !pending_timezone_change) pending_inputs &= ~RefreshInputs;
        if (!pending_source_change_count && !pending_oximetry_change.pending && !pending_removals.owners)
            pending_inputs &= ~Sources;
        if (pending_summary.empty()) pending_inputs &= ~Summary;
        if (!status_pending) pending_inputs &= ~Status;
        if (archive_observed) pending_inputs &= ~Archive;
        pending_inputs &= ~Media;
        unlock();
    }

    bool poll_engine(uint32_t now_ms, size_t record_budget, bool &internal_progress) {
        const auto phase = engine.state();
        const auto execution = phase == ReportEngineState::Executing
            ? engine.execution_progress() : ReportExecutorStatus{};

        const auto before = engine.storage_wait();
        const uint32_t revision = task_owner.storage_revision_.load();
        const bool progress = engine.poll(now_ms, activity.therapy_active
            ? 1 : std::max<size_t>(record_budget, 1));

        observe_wait(Continuation::Engine, before, engine.storage_wait(), revision);

        if (phase == engine.state() && (phase == ReportEngineState::Publishing ||
            (phase == ReportEngineState::Executing && execution == engine.execution_progress()))) {
            internal_progress |= progress;
            return false;
        }
        return progress;
    }

    Continuation next_continuation() const {
        if (activity.therapy_active || activity.ota_install_active || activity.storage_low_space ||
            period_running || date_repair.active() || !catalog_store.layout_ready() ||
            catalog_store.active() || store_catalog_loader.status().active() ||
            catalog_refresh.active() || capture_sources.active() || summary_acquisition.active() ||
            summary_archive.status().active || spool_availability_probe.status().active() ||
            generation_cleanup.waiting_for_storage() || generation_cleanup.deleting() ||
            oximetry_archive.scan_pending() || presentation_pending) return Continuation::None;

        if (engine.building_signals()) return Continuation::Engine;
        return Continuation::None;
    }

    void observe_wait(Continuation owner, OperationTicket before,
                      OperationTicket after, uint32_t revision) {
        if (before != after) {
            waiting_owner = owner;
            waiting_ticket = after;
            waiting_revision = revision;
        } else if (owner == waiting_owner && after != waiting_ticket) {
            waiting_ticket = {};
        }
        // An unchanged ticket on a failed try-lock is never armed again:
        // its completion may already have been published.
    }

    bool queued_inputs() const {
        return command_count || activity_pending || capture_pending || !pending_summary.empty() ||
            pending_timezone_change || pending_session_ended.pending || pending_removals.owners ||
            pending_source_change_count || pending_oximetry_change.pending;
    }

    bool poll_generation_cleanup(bool catalog_current, bool startup_allowed,
                                 uint32_t now_ms) {
        const bool allowed = catalog_current && startup_allowed &&
            !local_background_work_blocked() &&
            engine.idle() &&
            !rebuild_started && !capture_build.valid() &&
            (activity.storage_low_space || !post_therapy_build.valid()) &&
            (activity.storage_low_space || !store_catalog_load_pending) &&
            !store_catalog_loader.status().active();

        const auto space = storage_status ? storage_status->space_snapshot() : StorageSpaceSnapshot{};
        if (!allowed) return generation_cleanup.poll(false, now_ms, space);

        const auto before = oximetry_archive.catalog();
        const bool worked = generation_cleanup.poll(true, now_ms, space);
        if (before != oximetry_archive.catalog()) publish_state();
        auto metadata = generation_cleanup.take_published_metadata();
        if (metadata.metadata) accept_store_metadata(metadata);
        return worked;
    }

    void reset_background_pass() {
        changed_idle_days = {};
        idle_cursor = 0;
        idle_bound = INT32_MAX;
        idle_retry_at_ms = 0;
        idle_pass_failed = false;
        idle_generation = increment_generation(idle_generation);
    }

    void invalidate_spool_availability() {
        spool_availability_needed = true;
        spool_availability_retry_at_ms = 0;
        spool_availability_terminal_handled = false;
        spool_availability_probe.cancel();
        engine.publish_spool_availability({}, false);
    }

    bool apply_pending_activity() {
        ActivitySnapshot next;
        if (!lock()) return false;
        if (!activity_pending) {
            unlock();
            return false;
        }

        next = pending_activity;
        activity_pending = false;

        const bool therapy_ended = activity.therapy_active && !next.therapy_active;
        if (therapy_ended && !pending_capture.raw_segment_start_ms &&
            (capture_session.raw_segment_start_ms || capture_pending)) {
            // The recorder can close before the stop, and the next pass may see a restart.
            replace_capture_session_and_unlock();
        } else {
            unlock();
        }

        const bool became_blocked =
            (!background_suspended &&
             (next.therapy_active || next.realtime_stream_active ||
              next.foreground_report_demand || next.ota_install_active ||
              next.manual_update_check_active || next.export_work_claimed)) ||
            (!activity.manual_update_check_active &&
             next.manual_update_check_active);
        const bool rpc_became_available =
            !activity.as11_rpc_available && next.as11_rpc_available;
        const bool spool_support_changed =
            activity.supports_as11_spools != next.supports_as11_spools;
        const bool storage_recovered = activity.storage_low_space && !next.storage_low_space;

        if (next.ota_install_active || next.manual_update_check_active || next.export_work_claimed) {
            capture_input.reset();
            capture_checked_revision = 0;
        }

        if (therapy_ended) {
            rollover_session = {};
            rollover_sources_ready = false;
        }

        if (capture_build.valid() &&
            (next.ota_install_active || next.manual_update_check_active ||
             next.export_work_claimed)) {
            (void)engine.cancel_background();
            capture_build = {};
            capture_attempt_progress.reset();
            capture_checked_revision = 0;
        }

        activity = next;
        engine.publish_storage_low_space(activity.storage_low_space);
        period_service.publish_storage_low_space(activity.storage_low_space);
        if (capture_sources_pending &&
            (!next.therapy_active || next.ota_install_active ||
             next.manual_update_check_active ||
             next.export_work_claimed)) {
            capture_sources.cancel();
            capture_sources_pending = false;
        }

        background_suspended =
            activity.therapy_active || activity.realtime_stream_active ||
            activity.foreground_report_demand ||
            activity.ota_install_active || activity.manual_update_check_active ||
            activity.export_work_claimed;

        if (therapy_ended || spool_support_changed) invalidate_spool_availability();
        if (rpc_became_available || storage_recovered) reset_background_pass();
        if (!became_blocked) return true;

        (void)engine.cancel_background();
        capture_build = {};
        capture_attempt_progress.reset();
        capture_checked_revision = 0;
        summary_acquisition.cancel();
        spool_availability_probe.cancel();
        if (catalog_refresh.active() && !full_discovery()) {
            if (refresh_rollover) {
                refresh_rollover = false;
            } else if (refresh_rebuild) {
                refresh_rebuild = false;
            } else if (!pending_refresh.valid()) {
                pending_refresh.generation = refresh_generation;
                pending_refresh.due_ms = 0;
                pending_refresh.current_offset_valid = refresh_offset_valid;
                pending_refresh.current_offset_minutes =
                    refresh_offset_minutes;
                pending_refresh.target = refresh_target;
                pending_refresh.summary_attempted = true;
                pending_refresh.post_therapy = refresh_post_therapy;
                pending_refresh.source_change = refresh_source_change;
            } else {
                pending_refresh.post_therapy =
                    pending_refresh.post_therapy || refresh_post_therapy;
                pending_refresh.source_change =
                    pending_refresh.source_change || refresh_source_change;
            }
            catalog_refresh.cancel();
            discard_refresh_stage();
            refresh_generation = 0;
            refresh_post_therapy = false;
            refresh_source_change = false;
        }
        if (store_catalog_loader.status().active()) {
            store_catalog_loader.cancel();
            store_catalog_loader.reset();
            store_catalog_load_pending = catalog != nullptr;
            store_catalog_load_retry_at_ms = 0;
        }
        // Pausing for export or a foreground read does not change any date.
        // Cancelled work has not advanced the cursor and resumes there.
        return true;
    }

    bool full_discovery() const {
        return staging_generation && !refresh_target.directory_day.valid() &&
               !refresh_target.valid() && !refresh_rebuild && !refresh_rollover;
    }

    bool historical_discovery() const {
        return full_discovery() && !refresh_post_therapy && !refresh_source_change;
    }

    void forget_history_checkpoint() {
        catalog_store.discard_parked_staging();
        catalog_refresh.forget_history();
        resuming_history = false;
    }

    void history_source_changed(SleepDayId first, SleepDayId last, uint32_t now_ms) {
        catalog_refresh.resume_media(false);
        const bool parked = catalog_store.staging_parked() || resuming_history;
        if (!parked && (!historical_discovery() || !refresh_generation ||
                        catalog_store.installing() || refresh_install_complete)) return;
        if (first.valid() && !catalog_refresh.history_touches(first, last, parked)) return;

        if (catalog_store.staging_parked() && first.valid() && !(last < first)) {
            for (auto day = first; ;) {
                catalog_refresh.revisit_parked_month(day, catalog_store);
                int year;
                unsigned month, dom;
                calendar_civil_from_days(day.epoch_days(), year, month, dom);
                const int32_t next = day.epoch_days() + calendar_days_in_month(year, month) - dom + 1;
                if (next > last.epoch_days() || !SleepDayId::from_epoch_days(next, day)) break;
            }
            schedule_reconcile(now_ms, false);
            return;
        }

        if (parked) forget_history_checkpoint();
        if (!parked || (staging_generation && !refresh_generation)) {
            catalog_refresh.cancel();
            discard_refresh_stage();
            refresh_generation = 0;
        }
        schedule_reconcile(now_ms, false);
    }

    bool park_history_for_writer(uint32_t now_ms) {
        if (!full_discovery() || refresh_post_therapy || refresh_install_complete ||
            (!catalog_refresh.active() && !catalog_refresh.completed_month_groups()) ||
            (store_purpose != CatalogStorePurpose::None && store_purpose != CatalogStorePurpose::Install) ||
            !catalog_store.park_staging()) return false;
        if (!catalog_refresh.park_history()) {
            forget_history_checkpoint();
            catalog_refresh.cancel();
        }
        staging_generation = refresh_generation = 0;
        store_purpose = CatalogStorePurpose::None;
        refresh_candidate.reset();
        resuming_history = false;
        schedule_reconcile(now_ms + (activity.therapy_active || pending_refresh.post_therapy
                ? CATALOG_RECONCILE_IDLE_MS : 0), false);
        return true;
    }

    bool catalog_storage_ready() const {
        if (!storage_status) return false;
        const StorageWorkloadSnapshot workload =
            storage_status->workload_snapshot();
        return workload.valid && !workload.busy &&
               workload.edf_queued == 0 && workload.open_file_count == 0;
    }

    void observe_catalog_generation(uint32_t generation) {
        if (generation == 0) return;

        if (catalog_request_generation == 0 ||
            static_cast<int32_t>(generation - catalog_request_generation) > 0) {
            catalog_request_generation = generation;
        }
    }

    uint32_t next_catalog_generation() {
        observe_catalog_generation(catalog_generation);
        observe_catalog_generation(durable_catalog_generation);
        observe_catalog_generation(refresh_generation);
        observe_catalog_generation(pending_refresh.generation);
        catalog_request_generation = increment_generation(
            catalog_request_generation);
        return catalog_request_generation;
    }

    void record_durable_catalog_generation(uint32_t generation) {
        if (generation == 0) return;

        if (durable_catalog_generation == 0 ||
            static_cast<int32_t>(generation - durable_catalog_generation) > 0) {
            durable_catalog_generation = generation;
        }
        observe_catalog_generation(generation);
    }

    void schedule_reconcile(uint32_t due_ms,
                            bool post_therapy,
                            bool reset_post_therapy_deadline = false) {
        if (reset_post_therapy_deadline && post_therapy) {
            reconcile_due_ms = due_ms;
        } else if (!reconcile_pending ||
            earlier_deadline(due_ms, reconcile_due_ms) == due_ms) {
            reconcile_due_ms = due_ms;
        }
        reconcile_pending = true;
        reconcile_post_therapy =
            reconcile_post_therapy || post_therapy;
        reconcile_deadline_initialized = true;
    }

    void schedule_refresh(uint32_t due_ms,
                          bool offset_valid,
                          int32_t offset_minutes,
                          const NightCatalogRefreshTarget &target,
                          bool post_therapy,
                          bool source_change = false,
                          bool reset_post_therapy_deadline = false) {
        if (layout_blocks_refresh(target)) {
            record_failure("refresh_catalog", "report_layout_night_blocked", target.sleep_day);
            return;
        }

        if (pending_refresh.valid()) {
            const bool same_target = same_refresh_target(
                pending_refresh.target, target);
            const bool keep_target = target.valid() && same_target;
            if (!keep_target) {
                pending_refresh.target = {};
                pending_refresh.summary_attempted = false;
            }
            pending_refresh.due_ms =
                reset_post_therapy_deadline && post_therapy
                    ? due_ms
                    : earlier_deadline(pending_refresh.due_ms, due_ms);
            pending_refresh.current_offset_valid = offset_valid;
            pending_refresh.current_offset_minutes = offset_minutes;
            pending_refresh.post_therapy =
                pending_refresh.post_therapy || post_therapy;
            pending_refresh.source_change =
                pending_refresh.source_change || source_change;
            return;
        }

        pending_refresh.generation = next_catalog_generation();
        pending_refresh.due_ms = due_ms;
        pending_refresh.current_offset_valid = offset_valid;
        pending_refresh.current_offset_minutes = offset_minutes;
        pending_refresh.summary_attempted = source_change ||
            (target.valid() && catalog);
        pending_refresh.post_therapy = post_therapy;
        pending_refresh.source_change = source_change;
        pending_refresh.target = target;
    }

    bool schedule_source_change_refresh(uint32_t now_ms,
                                        bool local_blocked,
                                        bool startup_allowed) {
        if (rebuild_started || source_change_count == 0 ||
            local_blocked || !startup_allowed ||
            !catalog || pending_refresh.valid() || refresh_generation != 0 ||
            summary_acquisition.active() || catalog_refresh.active() ||
            catalog_load_pending || !catalog_storage_ready() ||
            pending_catalog_save || pending_catalog_save_source_change ||
            store_purpose != CatalogStorePurpose::None) {
            return false;
        }

        const auto day = source_changes[0].first_day;
        const bool paged = catalog_pages.present_days() != nullptr;
        if (paged && source_changes[0].datalog_directory) {
            if (catalog_store.staging_parked()) {
                schedule_reconcile(now_ms, false);
                return false;
            }
            NightCatalogRefreshTarget target;
            target.directory_day = day;
            if (!lock()) return false;
            const bool valid_offset = timezone_offset_valid;
            const int32_t offset = timezone_offset_minutes;
            unlock();

            (void)engine.cancel_background();
            schedule_refresh(now_ms, valid_offset, offset, target, false, true);
            refresh_source_change_covered = {day, day, source_changes[0].revision};
            return true;
        }
        if (paged && !select_work_scope(day)) return false;

        ReportSourceChange covered = source_changes[0];
        bool full_local_refresh = false;
        for (size_t i = 0; i < source_change_count; ++i) {
            const ReportSourceChange &change = source_changes[i];
            covered.merge(change);

            // Only the first pending date has a loaded baseline. Other
            // notifications will select their own month when consumed.
            if (paged && i) continue;
            const NightCatalogRefreshTarget candidate =
                source_change_target(catalog.get(), change.first_day);
            if (candidate.sleep_day.valid() && !candidate.valid()) {
                full_local_refresh = true;
            }
        }

        NightCatalogRefreshTarget target =
            source_change_target(catalog.get(), source_changes[0].first_day);
        if (!target.sleep_day.valid()) {
            consume_source_change_coverage(source_changes[0]);
            return true;
        }

        if (full_local_refresh) {
            // A canonical night can map to more than one raw DATALOG day, or
            // the catalog may keep its EDF files outside the runtime index.
            // One local scan covers all notifications accepted in this pass;
            // do not turn a multi-day range into one full scan per day.
            source_changes[0] = covered;
            source_change_count = 1;
            target = {};
        }

        if (layout_blocks_refresh(target)) {
            // Preserve blocked dates in the full sweep instead of keeping the
            // first notification at the head of the queue indefinitely.
            target = {};
            full_local_refresh = true;
        }

        (void)engine.cancel_background();

        bool offset_valid = false;
        int32_t offset_minutes = 0;
        if (lock()) {
            offset_valid = timezone_offset_valid;
            offset_minutes = timezone_offset_minutes;
            unlock();
        }
        schedule_refresh(now_ms,
                         offset_valid,
                         offset_minutes,
                         target,
                         false,
                         true);
        refresh_source_change_covered = full_local_refresh
            ? covered
            : ReportSourceChange{source_changes[0].first_day,
                                  source_changes[0].first_day,
                                  source_changes[0].revision};
        return true;
    }

    bool apply_pending_refresh_inputs(uint32_t now_ms) {
        PendingSessionEnded session;
        bool timezone_changed = false;
        bool offset_valid = false;
        int32_t offset_minutes = 0;
        if (!lock()) return false;

        session = pending_session_ended;
        pending_session_ended = {};
        timezone_changed = pending_timezone_change;
        pending_timezone_change = false;
        offset_valid = timezone_offset_valid;
        offset_minutes = timezone_offset_minutes;
        unlock();

        if (!session.pending && !timezone_changed) return false;

        (void)engine.cancel_background();
        if (session.pending) {
            if (session.full_reconcile) {
                schedule_reconcile(
                    now_ms + CATALOG_SESSION_SETTLE_MS,
                    true,
                    true);
            } else {
                // Historical discovery must not widen the ended-night refresh.
                if (catalog) {
                    if (pending_refresh.valid() &&
                        !pending_refresh.target.valid() &&
                        !pending_refresh.post_therapy) {
                        summary_acquisition.cancel();
                        pending_refresh.clear();
                        schedule_reconcile(now_ms + CATALOG_RECONCILE_IDLE_MS, false);
                    }

                    if (refresh_generation != 0 &&
                        !refresh_target.valid() && !refresh_post_therapy &&
                        !catalog_store.installing()) {
                        if (!historical_discovery()) {
                            catalog_refresh.cancel();
                            discard_refresh_stage();
                            refresh_generation = 0;
                            schedule_reconcile(now_ms + CATALOG_RECONCILE_IDLE_MS, false);
                        }
                    }

                    if (!reconcile_post_therapy) {
                        reconcile_due_ms = now_ms + CATALOG_RECONCILE_IDLE_MS;
                    }
                }

                schedule_refresh(
                    now_ms + CATALOG_SESSION_SETTLE_MS,
                    offset_valid,
                    offset_minutes,
                    session.target,
                    true,
                    false,
                    true);
            }
        }
        if (timezone_changed) {
            oximetry_archive.invalidate(ReportOximetryChange::published(true));
            schedule_reconcile(now_ms,
                               false);
        }
        return true;
    }

    bool materialize_due_reconcile(uint32_t now_ms) {
        if (rebuild_started || !reconcile_pending ||
            !deadline_due(now_ms, reconcile_due_ms) ||
            pending_refresh.valid() || refresh_generation != 0 ||
            (!reconcile_post_therapy &&
             (pending_catalog_save_post_therapy || post_therapy_build.valid())) ||
            catalog_refresh.active() || catalog_load_pending) {
            return false;
        }

        const bool post_therapy = reconcile_post_therapy;
        if (!lock()) return false;
        const bool offset_valid = timezone_offset_valid;
        const int32_t offset_minutes = timezone_offset_minutes;
        unlock();

        reconcile_pending = false;
        reconcile_post_therapy = false;
        schedule_refresh(
            0,
            offset_valid,
            offset_minutes,
            {},
            post_therapy);
        return true;
    }

    bool post_therapy_settle_pending() const {
        return edf_finalization_pending.load() ||
               (pending_refresh.valid() && pending_refresh.post_therapy) ||
               (reconcile_pending && reconcile_post_therapy) ||
               refresh_post_therapy || pending_catalog_save_post_therapy ||
               post_therapy_build.valid();
    }

    bool startup_idle_allowed(uint32_t now_ms) {
        if (startup_idle_grace_complete ||
            activity.foreground_report_demand) {
            return true;
        }
        if (!deadline_due(now_ms, AC_RUNTIME_STARTUP_IDLE_GRACE_MS)) {
            return false;
        }

        startup_idle_grace_complete = true;
        status_pending = true;
        return true;
    }

    bool start_store_catalog_load(uint32_t now_ms) {
        if (!store_catalog_load_pending || !catalog ||
            post_therapy_build.valid() ||
            store_catalog_loader.status().active() ||
            !deadline_due(now_ms, store_catalog_load_retry_at_ms)) {
            return false;
        }

        if (!engine.idle()) {
            return false;
        }

        const OperationAdmission admitted = store_catalog_loader.start(
            catalog, store_catalog_load_generation, store_catalog, !catalog_pages.present_days());
        if (admitted == OperationAdmission::Busy) return false;

        if (admitted == OperationAdmission::Accepted) {
            store_catalog_load_pending = false;
            return true;
        }

        store_catalog_load_retry_at_ms =
            now_ms + retry_delay(store_catalog_load_retry_attempt);
        advance_retry(store_catalog_load_retry_attempt);
        record_failure("load_metadata", "report_store_catalog_load_rejected", {},
                       deadline_remaining(now_ms, store_catalog_load_retry_at_ms));
        return true;
    }

    bool observe_store_catalog_load(uint32_t now_ms) {
        const ReportSignalStoreCatalogLoadStatus status =
            store_catalog_loader.status();
        if (!status.terminal()) return false;

        if (status.state == ReportSignalStoreCatalogLoadState::Ready) {
            std::shared_ptr<const ReportSignalStoreCatalog> loaded =
                store_catalog_loader.take_completed();
            if (loaded) {
                accept_store_catalog(std::move(loaded));
                store_catalog_load_retry_at_ms = 0;
                store_catalog_load_retry_attempt = 0;
            } else {
                record_failure("load_metadata", "report_store_catalog_missing");
            }
        } else if (status.state ==
                   ReportSignalStoreCatalogLoadState::Failed) {
            store_catalog_loader.reset();
            store_catalog_load_pending = catalog != nullptr;
            store_catalog_load_retry_at_ms =
                now_ms + retry_delay(store_catalog_load_retry_attempt);
            advance_retry(store_catalog_load_retry_attempt);
            record_failure("load_metadata", status.error, {},
                           deadline_remaining(now_ms, store_catalog_load_retry_at_ms));
        } else {
            store_catalog_loader.reset();
        }
        return true;
    }

    bool start_spool_probe(uint32_t now_ms) {
        if (!spool_availability_needed || !activity.supports_as11_spools ||
            !activity.as11_rpc_available ||
            spool_availability_probe.status().active() ||
            !deadline_due(now_ms, spool_availability_retry_at_ms)) {
            return false;
        }

        if (!engine.idle()) {
            return false;
        }

        spool_availability_generation = increment_generation(
            spool_availability_generation);
        const OperationAdmission admitted = spool_availability_probe.request(
            spool_availability_generation);
        if (admitted == OperationAdmission::Busy) return false;
        if (admitted == OperationAdmission::Rejected) {
            spool_availability_retry_at_ms =
                now_ms + SPOOL_AVAILABILITY_RETRY_MS;
            record_failure("probe_spools", "report_spool_probe_rejected", {},
                           SPOOL_AVAILABILITY_RETRY_MS);
            return true;
        }

        spool_availability_terminal_handled = false;
        engine.publish_spool_availability({}, false);
        return true;
    }

    bool observe_spool_probe(uint32_t now_ms) {
        const ReportSpoolAvailabilityProbeStatus status =
            spool_availability_probe.status();
        if (!status.terminal() || spool_availability_terminal_handled) {
            return false;
        }

        spool_availability_terminal_handled = true;
        const bool complete =
            status.state == ReportSpoolAvailabilityProbeState::Ready;
        engine.publish_spool_availability(
            spool_availability_probe.availability(), complete);
        if (complete) {
            spool_availability_needed = false;
            spool_availability_retry_at_ms = 0;
        } else {
            spool_availability_retry_at_ms =
                now_ms + SPOOL_AVAILABILITY_RETRY_MS;
            record_failure("probe_spools", status.error, {}, SPOOL_AVAILABILITY_RETRY_MS);
        }
        return true;
    }

    bool schedule_post_therapy_build() {
        if (!post_therapy_build.valid()) {
            return false;
        }

        if (layout_blocked(post_therapy_build.sleep_day)) {
            record_failure("post_therapy", "report_layout_night_blocked",
                           post_therapy_build.sleep_day);
            post_therapy_build = {};
            return true;
        }

        const auto day = post_therapy_build.sleep_day;
        if (catalog_pages.present_days() && !select_work_scope(day)) return false;

        const NightCatalogRecord *night = catalog ? catalog->find(day) : nullptr;
        if (!night) {
            post_therapy_build = {};
            return true;
        }

        post_therapy_build.source_revision = night->source_revision;
        if (store_catalog &&
            store_catalog->ready(night->sleep_day, night->source_revision)) {
            post_therapy_build = {};
            return true;
        }

        if (!engine.idle()) {
            return false;
        }

        const ReportRequestEnqueueResult queued = engine.request(
            post_therapy_build, ReportRequestPriority::Reconcile,
            catalog_generation);
        if (queued.status == ReportRequestEnqueueStatus::Full) return false;
        if (queued.status == ReportRequestEnqueueStatus::Invalid) {
            record_failure("queue_post_therapy", "report_request_rejected",
                           night->sleep_day);
            post_therapy_build = {};
        }
        return true;
    }

    void clear_failures(ReportSourceChange covered) {
        if (!covered.valid() || !lock(20)) return;

        for (const auto intent : {ReportRequestIntent::Build,
                                  ReportRequestIntent::LoadMetadata}) {
            auto &entries = intent == ReportRequestIntent::LoadMetadata
                ? metadata_failures : failures;

            for (ReportNightFailureEntry &entry : entries) {
                if (!entry.valid() || !entry.sleep_day.valid() ||
                    entry.sleep_day < covered.first_day ||
                    covered.last_day < entry.sleep_day) {
                    continue;
                }
                entry = {};
            }
        }
        unlock();
    }

    bool consume_source_change_coverage(ReportSourceChange covered) {
        if (!covered.valid()) return false;

        size_t write = 0;
        bool consumed = false;
        for (size_t i = 0; i < source_change_count; ++i) {
            ReportSourceChange change = source_changes[i];
            if (change.revision > covered.revision ||
                change.last_day < covered.first_day ||
                covered.last_day < change.first_day) {
                source_changes[write++] = change;
                continue;
            }

            if (!(change.first_day < covered.first_day) &&
                !(covered.last_day < change.last_day)) {
                consumed = true;
                continue;
            }

            if (change.first_day < covered.first_day &&
                covered.last_day < change.last_day) {
                // The worker normally consumes a queue prefix. Preserve the
                // conservative whole entry if a future producer creates an
                // interior overlap rather than splitting the bounded queue.
                source_changes[write++] = change;
                continue;
            }

            if (change.first_day < covered.first_day) {
                SleepDayId last;
                if (SleepDayId::from_epoch_days(
                        covered.first_day.epoch_days() - 1, last)) {
                    change.last_day = last;
                    source_changes[write++] = change;
                    consumed = true;
                } else {
                    source_changes[write++] = change;
                }
                continue;
            }

            SleepDayId first;
            if (SleepDayId::from_epoch_days(
                    covered.last_day.epoch_days() + 1, first)) {
                change.first_day = first;
                source_changes[write++] = change;
                consumed = true;
            } else {
                source_changes[write++] = change;
            }
        }
        for (size_t i = write; i < source_change_count; ++i) {
            source_changes[i] = {};
        }
        source_change_count = write;
        return consumed;
    }

    SleepDayId next_idle_day() const {
        if (changed_idle_days.size()) return changed_idle_days.nearest(INT32_MAX, false);
        const auto days = catalog_pages.present_days();
        if (days) {
            for (auto day = days->nearest(idle_bound, false); day.valid();) {
                const auto *ref = catalog_pages.committed_month(day);
                int year;
                unsigned month, dom;
                calendar_civil_from_days(day.epoch_days(), year, month, dom);
                const int32_t first = day.epoch_days() + 1 - int(dom);
                if (!ref || ref->remote_end_ms == INT64_MIN) {
                    if (mount_work_reviewed) return day;
                    day = days->nearest(first - 1, false);
                    continue;
                }
                const bool remote = activity.as11_rpc_available && activity.supports_as11_spools &&
                    ref->remote_end_ms && (spool_availability_needed ||
                    !spool_availability_probe.availability().excludes_all(ref->remote_end_ms));
                const auto candidates = (remote ? ref->present : ref->local_days) &
                    ~ref->ready_days & (UINT32_MAX >> (32 - dom));
                if (candidates) {
                    SleepDayId::from_epoch_days(first + 31 - __builtin_clz(candidates), day);
                    return day;
                }

                day = days->nearest(first - 1, false);
            }
            return {};
        }
        const auto *row = catalog ? catalog->record(idle_cursor) : nullptr;
        return row ? row->sleep_day : SleepDayId{};
    }

    void advance_idle(SleepDayId day) {
        if (changed_idle_days.contains(day)) {
            changed_idle_days.set(day, false);
            return;
        }
        idle_bound = day.epoch_days() - 1;
        ++idle_cursor;
    }

    bool schedule_background(uint32_t now_ms) {
        if (!catalog || store_catalog_load_pending ||
            post_therapy_build.valid() ||
            store_catalog_loader.status().active() ||
            local_background_work_blocked()) {
            return false;
        }

        const auto day = next_idle_day();
        if (!day.valid()) {
            if (catalog_pages.present_days()) idle_bound = INT32_MIN;
            if (!idle_pass_failed ||
                !deadline_due(now_ms, idle_retry_at_ms)) {
                return false;
            }
            reset_background_pass();
            return true;
        }

        if (!engine.idle()) {
            return false;
        }

        const auto indexed = catalog_pages.present_days();
        if (indexed && !indexed->contains(day)) {
            advance_idle(day);
            return true;
        }
        if (indexed && !changed_idle_days.contains(day) && spool_availability_needed &&
            activity.supports_as11_spools && activity.as11_rpc_available) {
            const auto *ref = catalog_pages.committed_month(day);
            int year;
            unsigned month, dom;
            if (ref && ref->remote_end_ms != INT64_MIN &&
                calendar_civil_from_days(day.epoch_days(), year, month, dom) &&
                !(ref->local_days & (uint32_t(1) << (dom - 1)))) return false;
        }
        if (indexed && (changed_idle_days.contains(day) || !catalog->find(day))) {
            // A reindexed night can still be present in the old work scope.
            if (!select_work_scope(day)) return false;
            if (store_catalog_load_pending) return true;
        }
        const NightCatalogRecord *night = catalog->find(day);
        if (night && layout_blocked(night->sleep_day)) {
            advance_idle(day);
            return true;
        }
        if (night && night->unresolved_history) {
            advance_idle(day);
            record_failure("build_background", "report_history_time_unresolved", night->sleep_day);
            return true;
        }
        if (!night || !night->sleep_day.valid() ||
            !night->source_revision.valid()) {
            advance_idle(day);
            record_failure("queue_background", "report_catalog_night_invalid",
                           night ? night->sleep_day : SleepDayId{});
            return true;
        }
        const bool ready = store_catalog &&
            store_catalog->ready(night->sleep_day, night->source_revision);
        if (ready) {
            advance_idle(day);
            return true;
        }

        ReportNightFailureStatus failure;
        if (find_failure(night->sleep_day, failure, 0) &&
            (!failure.retryable || failure.retry_after_ms != 0)) {
            advance_idle(day);
            return true;
        }
        if (activity.supports_as11_spools && spool_availability_needed &&
            !night->local_source_available()) {
            return false;
        }
        if ((!activity.as11_rpc_available || !activity.supports_as11_spools ||
             spool_availability_probe.availability().excludes_all(night->day_end_ms)) &&
            !night->local_source_available()) {
            advance_idle(day);
            return true;
        }

        const ReportRequestPriority priority = idle_cursor == 0
            ? ReportRequestPriority::Reconcile
            : ReportRequestPriority::Idle;
        const ReportRequestEnqueueResult queued = engine.request(
            ReportArtifactKey::result(
                night->sleep_day, night->source_revision),
            priority,
            idle_generation);
        if (queued.status == ReportRequestEnqueueStatus::Full) return false;
        if (queued.status == ReportRequestEnqueueStatus::Invalid) {
            advance_idle(day);
            record_failure("queue_background", "report_request_rejected", night->sleep_day);
        }
        return true;
    }

    bool handle_source_update() {
        if (!engine.catalog_update_required() ||
            store_purpose != CatalogStorePurpose::None || pending_catalog_save ||
            catalog_refresh.active() || capture_sources_pending) return false;

        const auto replacement = engine.catalog_replacement();
        const ReportEngineStatus status = engine.status();
        std::shared_ptr<const NightCatalog> updated;
        auto baseline = durable_scope;
        const char *error = nullptr;
        if (!catalog) {
            error = "fallback_catalog_missing";
        } else if (!replacement) {
            error = "fallback_replacement_missing";
        } else if (catalog_pages.present_days()) {
            const auto &key = status.active_request.artifact;
            if (!select_work_scope(key.sleep_day)) return false;

            baseline = durable_scope;
            const auto *prior = baseline ? baseline->find(key.sleep_day) : nullptr;
            if (!prior || prior->source_revision != key.source_revision) {
                error = "report_source_revision_stale";
            } else {
                updated = replacement->size() == 1 ? replacement :
                    NightCatalogBuilder::select_night(*replacement, key.sleep_day);
                if (!updated) error = "fallback_catalog_replace_failed";
            }
        } else {
            updated = NightCatalogBuilder::upsert_night(
                *catalog, *replacement, status.active_request.artifact.sleep_day);
            if (!updated) error = "fallback_catalog_replace_failed";
        }

        if (!updated) {
            engine.catalog_update_failed(error);
            return true;
        }

        const uint32_t generation = next_catalog_generation();
        const auto admitted = catalog_store.request_save(updated, generation, {}, baseline);
        if (admitted == OperationAdmission::Busy) return false;
        if (admitted != OperationAdmission::Accepted) {
            engine.catalog_update_failed("fallback_catalog_save_rejected");
            return true;
        }

        store_purpose = CatalogStorePurpose::SourceUpdate;
        pending_source_update = updated;
        source_update_from_rpc =
            status.fallback.state == ReportFallbackAcquisitionState::Ready;
        return true;
    }

    SleepDayId selected_rebuild_day() const {
        return rebuild_next < rebuild.first_day ? SleepDayId{} : rebuild_next;
    }

    void advance_rebuild_day() {
        if (rebuild_days) rebuild_next = rebuild_days->nearest(rebuild_next.epoch_days() - 1, false);
    }

    bool advance_rebuild() {
        if (!rebuild_started || !lock()) return false;
        if (!rebuild.active || rebuild_ticket.valid()) {
            unlock();
            return false;
        }

        if (const auto day = selected_rebuild_day(); day.valid()) {
            if (rebuild_days && catalog_pages.present_days()->contains(day) &&
                (!durable_scope || !durable_scope->find(day))) {
                unlock();
                return select_work_scope(day);
            }
            const auto *selected_row = catalog ? catalog->find(day) : nullptr;
            const ReportArtifactKey selected = ReportArtifactKey::result(
                day, selected_row ? selected_row->source_revision : SourceRevision{});

            if (layout_blocked(selected.sleep_day)) {
                unlock();
                return fail_rebuild("report_layout_night_blocked");
            }

            // Keep the requested days fixed, but use the latest source revision.
            const NightCatalogRecord *current = catalog
                ? catalog->find(selected.sleep_day) : nullptr;

            if (!rebuild_sources_ready) {
                if (local_background_work_blocked() || !catalog_storage_ready() ||
                    catalog_load_pending || pending_catalog_save ||
                    store_purpose != CatalogStorePurpose::None ||
                    catalog_refresh.active() || refresh_generation != 0 ||
                    !engine.idle()) {
                    unlock();
                    return false;
                }

                if (rebuild_previous_sources &&
                    (!current || rebuild_previous_index != ReportArtifactKey::result(
                         current->sleep_day, current->source_revision) ||
                     rebuild_previous_flags != current->source_flags)) {
                    rebuild_previous_sources.reset();
                }

                if (current && current->sources_external && !rebuild_previous_sources) {
                    const auto admission = catalog_store.request_load_night(
                        *current, rebuild.generation);
                    if (admission == OperationAdmission::Accepted) {
                        rebuild_previous_index = ReportArtifactKey::result(
                            current->sleep_day, current->source_revision);
                        rebuild_previous_flags = current->source_flags;
                        store_purpose = CatalogStorePurpose::RebuildLoad;
                    }
                    unlock();
                    if (admission == OperationAdmission::Rejected) {
                        return fail_rebuild("report_sources_read_rejected");
                    }
                    return admission == OperationAdmission::Accepted;
                }

                if (current) {
                    if (!rebuild_previous_sources) {
                        rebuild_previous_sources = NightCatalogBuilder::select_night(
                            *catalog, selected.sleep_day);
                        if (!rebuild_previous_sources) {
                            unlock();
                            return fail_rebuild("report_rebuild_alloc_failed");
                        }
                        rebuild_previous_index = ReportArtifactKey::result(
                            current->sleep_day, current->source_revision);
                        rebuild_previous_flags = current->source_flags;
                    }

                    const auto *previous = rebuild_previous_sources->record(0);
                    auto target = source_change_target(
                        rebuild_previous_sources.get(), selected.sleep_day);
                    if (!target.valid()) {
                        target.sleep_day.format_yyyymmdd(
                            target.datalog_sleep_day, sizeof(target.datalog_sleep_day));
                        target.all_datalog_days = true;
                    }

                    const uint32_t generation = next_catalog_generation();
                    const auto admission = catalog_refresh.request_refresh(
                        {}, previous->timezone_offset_valid || timezone_offset_valid,
                        previous->timezone_offset_valid ? previous->timezone_offset_minutes
                                                        : timezone_offset_minutes,
                        generation, rebuild_previous_sources, target,
                        catalog_store.layout_issues());
                    if (admission == OperationAdmission::Accepted) {
                        refresh_generation = generation;
                        refresh_target = target;
                        refresh_rebuild = true;
                    }
                    unlock();
                    if (admission == OperationAdmission::Rejected) {
                        return fail_rebuild("report_sources_refresh_rejected");
                    }
                    return admission == OperationAdmission::Accepted;
                }
                unlock();
                return fail_rebuild("report_night_missing");
            }

            if (local_background_work_blocked() || pending_catalog_save ||
                store_purpose != CatalogStorePurpose::None) {
                unlock();
                return false;
            }

            const ReportArtifactKey key = ReportArtifactKey::result(
                selected.sleep_day,
                current ? current->source_revision : selected.source_revision);
            const ReportRequestEnqueueResult queued = engine.request(
                key, ReportRequestPriority::Foreground,
                rebuild.generation, true);
            if (queued.status == ReportRequestEnqueueStatus::Full) {
                unlock();
                return false;
            }

            advance_rebuild_day();
            rebuild_sources_ready = false;
            rebuild_previous_sources.reset();
            if (queued.status == ReportRequestEnqueueStatus::Invalid) {
                ++rebuild.completed;
                ++rebuild.failed;
                rebuild.last_completion = {};
                rebuild.last_completion.request.artifact = key;
                copy_cstr(rebuild.last_completion.error,
                          sizeof(rebuild.last_completion.error),
                          "report_request_rejected");
                unlock();
                record_failure("queue_rebuild", "report_request_rejected",
                               selected.sleep_day);
                return true;
            }

            rebuild_ticket = queued.ticket;
            unlock();
#ifdef ARDUINO
            char date[9] = {};
            key.sleep_day.format_yyyymmdd(date, sizeof(date));
            Log::logf(CAT_REPORT, LOG_INFO, "rebuild started night=%s", date);
#endif
            clear_failure(key.sleep_day);
            return true;
        }

        rebuild.active = false;
        rebuild_days.reset();
        rebuild_previous_sources.reset();
        rebuild_started = false;
        unlock();
        return true;
    }

    bool fail_rebuild(const char *error) {
        if (!lock()) return false;
        const auto day = selected_rebuild_day();
        if (!rebuild_started || !day.valid()) {
            unlock();
            return false;
        }

        const auto *row = catalog ? catalog->find(day) : nullptr;
        const auto selected = ReportArtifactKey::result(day, row ? row->source_revision : SourceRevision{});
        advance_rebuild_day();
        rebuild_sources_ready = false;
        rebuild_previous_sources.reset();
        ++rebuild.completed;
        ++rebuild.failed;
        rebuild.last_completion = {};
        rebuild.last_completion.request.artifact = selected;
        rebuild.last_completion.request.force_rebuild = true;
        rebuild.last_completion.outcome.disposition = OperationDisposition::Failed;
        copy_cstr(rebuild.last_completion.error,
                  sizeof(rebuild.last_completion.error), error);
        unlock();
        record_failure("rebuild", error, selected.sleep_day);
        return true;
    }

    const char *rebuild_source_error(const NightCatalog &updated) const {
        const auto *current = catalog ? catalog->find(refresh_target.sleep_day) : nullptr;
        if (!current || rebuild_previous_index != ReportArtifactKey::result(
                current->sleep_day, current->source_revision) ||
            current->source_flags != rebuild_previous_flags) {
            return "report_sources_index_changed";
        }

        const auto *previous = rebuild_previous_sources
            ? rebuild_previous_sources->find(refresh_target.sleep_day) : nullptr;
        const auto *next = updated.find(refresh_target.sleep_day);
        if (!previous || !next) return "report_rebuild_sources_incomplete";

        // Missing historical inputs must not replace the only saved description.
        constexpr uint8_t physical_sources = NIGHT_CATALOG_SOURCE_EDF |
            NIGHT_CATALOG_SOURCE_STR | NIGHT_CATALOG_SOURCE_SPOOL_FALLBACK |
            NIGHT_CATALOG_SOURCE_LOCAL_HISTORY;
        const uint8_t required = previous->source_flags & physical_sources;
        if ((next->source_flags & required) != required) return "report_rebuild_sources_incomplete";

        size_t count = 0;
        const auto *files = updated.files(*next, count);
        LargeScratchArray<std::string_view> paths;
        if (!paths.allocate(count)) return "report_rebuild_alloc_failed";
        for (size_t i = 0; i < count; ++i) *paths.append() = updated.path(files[i]);
        if (count > 1) std::sort(paths.data(), paths.data() + count);

        files = rebuild_previous_sources->files(*previous, count);
        for (size_t i = 0; i < count; ++i) {
            if (paths.size() == 0 || !std::binary_search(
                    paths.data(), paths.data() + paths.size(),
                    std::string_view(rebuild_previous_sources->path(files[i])))) {
                return "report_rebuild_sources_incomplete";
            }
        }
        return nullptr;
    }

    bool observe_engine(uint32_t now_ms) {
        bool worked = false;
        ReportSignalStoreCatalogInput published_input =
            engine.take_published();
        if (published_input.metadata) {
            accept_store_metadata(published_input);
            worked = true;
        }

        const auto &latest = engine.last_completion();
        if (!latest.valid() || latest.request.ticket == observed_engine_completion) {
            return worked;
        }
        const auto completion = latest;
        observed_engine_completion = completion.request.ticket;
        release_loaded_sources();

        // Cache reads do not complete a build or consume its retry state.
        if (completion.request.intent == ReportRequestIntent::LoadMetadata) {
            const auto day = completion.request.artifact.sleep_day;
            if (completion.outcome.disposition == OperationDisposition::Succeeded) {
                clear_failure(day, ReportRequestIntent::LoadMetadata);
            } else if (strcmp(completion.error, "report_store_metadata_missing") == 0 &&
                       (!store_catalog || !store_catalog->find(day))) {
                for (unsigned i = 0; i < 2; ++i) {
                    if (resident_months[i] && resident_months[i]->find(day))
                        absent_metadata[i] |= uint32_t(1) << (day.epoch_days() & 31);
                }
                publish_state();
            } else if (completion.outcome.disposition == OperationDisposition::Failed) {
                remember_failure(completion, now_ms);
                record_failure("load_metadata", completion.error,
                               completion.request.artifact.sleep_day);
            }
            return true;
        }

        const bool retained = completion.retained_for_missing_sources();
        const bool deferred = completion.deferred_for_low_space();
        bool rebuilding = false;
        if (rebuild_started) {
            if (!lock()) {
                observed_engine_completion = {};
                return worked;
            }
            if (rebuild.active && completion.request.ticket == rebuild_ticket) {
                rebuilding = true;
                rebuild.last_completion = completion;
                ++rebuild.completed;
                if (retained) {
                    ++rebuild.retained;
                } else if (completion.outcome.disposition !=
                    OperationDisposition::Succeeded) {
                    ++rebuild.failed;
                }
                rebuild_ticket = {};
#ifdef ARDUINO
                char day[9] = {};
                completion.request.artifact.sleep_day.format_yyyymmdd(
                    day, sizeof(day));
                if (completion.outcome.disposition ==
                    OperationDisposition::Succeeded) {
                    Log::logf(CAT_REPORT, LOG_INFO,
                              "rebuild complete night=%s", day);
                }
#endif
            }
            unlock();
        }

        const SleepDayId completed_day =
            completion.request.artifact.sleep_day;
        const bool succeeded =
            completion.outcome.disposition ==
            OperationDisposition::Succeeded;
        const bool post_therapy = completion.request.artifact == post_therapy_build;
        const bool capture = completion.request.artifact == capture_build;
        if (capture) {
            const bool rollover = rollover_session.raw_segment_start_ms &&
                completed_day == rollover_session.canonical_sleep_day;
            if (rollover && (succeeded || retained || deferred)) {
                rollover_session = {};
                rollover_sources_ready = false;
            } else if (!rollover && (succeeded || retained || deferred)) {
                // A refusal consumes this input revision, not the saved report.
                // New closed data or a rewrite can trigger the next attempt.
                capture_evaluated_end_ms = capture_attempt_end_ms;
                capture_progress = std::move(capture_attempt_progress);
            }
            capture_retry_at_ms = succeeded || retained || deferred
                ? 0 : now_ms + CATALOG_RETRY_MAX_MS;
            if (!succeeded && !retained && !deferred) capture_checked_revision = 0;
            capture_build = {};
        }

        if (post_therapy && (deferred ||
            completion.outcome.disposition != OperationDisposition::Cancelled)) {
            post_therapy_build = {};
#ifdef ARDUINO
            char day[9] = {};
            completed_day.format_yyyymmdd(day, sizeof(day));
            if (succeeded) {
                Log::logf(CAT_REPORT, LOG_INFO,
                          "post-therapy report ready night=%s error=--", day);
            } else if (deferred) {
                Log::logf(CAT_REPORT, LOG_INFO,
                          "post-therapy report deferred night=%s reason=storage_low_space", day);
            }
#endif
        }

        if (succeeded) {
            clear_failure(completed_day);
            clear_failure(completed_day, ReportRequestIntent::LoadMetadata);
        } else if (completion.outcome.disposition !=
                   OperationDisposition::Cancelled) {
            remember_failure(completion, now_ms);
            ReportNightFailureStatus failure;
            find_failure(completed_day, failure, 0);
            const char *operation = rebuilding ? "rebuild" :
                post_therapy ? "post_therapy" :
                capture ? "capture" :
                completion.request.priority == ReportRequestPriority::Foreground
                    ? "build" : "build_background";
            if (retained) {
#ifdef ARDUINO
                char day[9] = {};
                completed_day.format_yyyymmdd(day, sizeof(day));
                Log::logf(CAT_REPORT, LOG_INFO,
                          "saved report kept op=%s night=%s reason=sources_incomplete",
                          operation, day);
#endif
            } else {
                const uint32_t retry_ms = capture && failure.retryable
                    ? CATALOG_RETRY_MAX_MS : failure.retry_after_ms;
                record_failure(operation, completion.error,
                               completed_day, retry_ms, true,
                               completion.source_preservation_failed);
            }
        }

        if (completion.request.priority !=
                ReportRequestPriority::Foreground &&
            (deferred || completion.outcome.disposition !=
                OperationDisposition::Cancelled)) {
            if (next_idle_day() == completed_day) advance_idle(completed_day);
            if (!succeeded && !retained && !deferred) {
                idle_pass_failed = true;
                idle_retry_at_ms = now_ms + MATERIALIZE_RETRY_MS;
            }
        }
        return true;
    }

    ReportTaskWaitReason date_repair_wait_reason() const {
        if (!storage_status || !storage_status->mounted()) return ReportTaskWaitReason::StorageUnavailable;
        if (activity.therapy_active) return ReportTaskWaitReason::Therapy;
        if (activity.realtime_stream_active) return ReportTaskWaitReason::RealtimeStream;
        if (activity.ota_install_active || activity.manual_update_check_active) return ReportTaskWaitReason::Ota;
        if (activity.export_work_claimed) return ReportTaskWaitReason::Export;
        return ReportTaskWaitReason::None;
    }

    void log_date_repair() {
#ifdef ARDUINO
        const auto &status = date_repair.status();
        if (!date_repair_request_generation && !status.durable) return;

        const auto wait = date_repair.active() ? date_repair_wait_reason() : ReportTaskWaitReason::None;
        const bool changed = date_log_generation != date_repair_request_generation ||
            date_log_state != status.state || date_log_wait != wait;
        if (!changed && (!date_repair.active() || last_step_ms - date_log_ms < 5000)) return;

        Log::logf(CAT_REPORT, status.error[0] ? LOG_WARN : LOG_INFO,
                  "date repair state=%s wait=%s scanned=%lu inspected=%lu "
                  "candidates=%lu files=%lu restored=%lu archived=%lu error=%s",
                  report_date_repair_state_name(status.state), report_wait_reason_name(wait),
                  static_cast<unsigned long>(status.scanned_files),
                  static_cast<unsigned long>(status.inspected_files),
                  static_cast<unsigned long>(status.candidates),
                  static_cast<unsigned long>(status.completed_files),
                  static_cast<unsigned long>(status.restored),
                  static_cast<unsigned long>(status.archived), status.error[0] ? status.error : "--");

        date_log_generation = date_repair_request_generation;
        date_log_state = status.state;
        date_log_wait = wait;
        date_log_ms = last_step_ms;
#endif
    }

    ReportTaskWaitReason activity_wait_reason() const {
        if (activity.therapy_active) return ReportTaskWaitReason::Therapy;
        if (activity.realtime_stream_active) {
            return ReportTaskWaitReason::RealtimeStream;
        }
        if (activity.foreground_report_demand) {
            return ReportTaskWaitReason::ForegroundRequest;
        }
        if (activity.ota_install_active || activity.manual_update_check_active) {
            return ReportTaskWaitReason::Ota;
        }
        if (activity.export_work_claimed) return ReportTaskWaitReason::Export;
        if (!activity.as11_rpc_available) {
            return ReportTaskWaitReason::As11Unavailable;
        }
        return ReportTaskWaitReason::None;
    }

    ReportTaskOperationalSnapshot operational(
        const ReportEngineStatus &engine_status, size_t queued_commands) const {
        ReportTaskOperationalSnapshot out;
        out.preserved_source_nights = catalog_refresh.status().preserved_nights;
        copy_cstr(out.warning, sizeof(out.warning), catalog_refresh.status().warning);
        const auto issues = catalog_store.layout_issues();
        if (issues && !issues->days.empty()) {
            copy_cstr(out.warning, sizeof(out.warning), "report_layout_night_blocked");
        }
        out.catalog_nights = catalog_pages.present_days() ? catalog_pages.present_days()->size()
                                                         : catalog ? catalog->size() : 0;
        out.materialized_nights = store_catalog ? store_catalog->size() : 0;
        if (!initialized) return out;

        out.condition = ReportTaskCondition::Working;
        if (date_repair.active()) {
            out.operation = ReportTaskOperation::RepairingDates;
            out.wait_reason = date_repair_wait_reason();
            if (out.wait_reason != ReportTaskWaitReason::None) out.condition = ReportTaskCondition::Waiting;
            return out;
        }
        if (date_repair.status().durable && date_repair.status().state == ReportDateRepairState::Failed) {
            out.operation = ReportTaskOperation::RepairingDates;
            out.condition = ReportTaskCondition::Failed;
            copy_cstr(out.error, sizeof(out.error), date_repair.status().error);
            return out;
        }
        if (!catalog_store.layout_ready()) {
            out.operation = ReportTaskOperation::LoadingCatalog;
            if (catalog_store.status().state == NightCatalogStoreState::Error) {
                out.condition = ReportTaskCondition::Waiting;
                out.wait_reason = ReportTaskWaitReason::Retry;
                out.retry_in_ms = deadline_remaining(last_step_ms, catalog_store_retry_at_ms);
                copy_cstr(out.error, sizeof(out.error), catalog_store.status().error);
            } else if (activity.therapy_active || activity.ota_install_active) {
                out.condition = ReportTaskCondition::Waiting;
                out.wait_reason = activity.therapy_active
                    ? ReportTaskWaitReason::Therapy : ReportTaskWaitReason::Ota;
            }
            return out;
        }
        if (period_running) {
            out.operation = ReportTaskOperation::Building;
            out.sleep_day = period_key.end;
            return out;
        }
        if (catalog_store.active()) {
            out.operation = store_purpose == CatalogStorePurpose::Save ||
                            store_purpose == CatalogStorePurpose::SourceUpdate ||
                            store_purpose == CatalogStorePurpose::StageNight ||
                            store_purpose == CatalogStorePurpose::Install
                ? ReportTaskOperation::SavingCatalog
                : ReportTaskOperation::LoadingCatalog;
            return out;
        }
        if (store_catalog_loader.status().active()) {
            out.operation = ReportTaskOperation::LoadingStoreCatalog;
            return out;
        }
        if (summary_acquisition.active() || catalog_refresh.active()) {
            out.operation = ReportTaskOperation::RefreshingCatalog;
            out.sleep_day = refresh_target.sleep_day;
            return out;
        }
        if (spool_availability_probe.status().active()) {
            out.operation = ReportTaskOperation::CheckingSpools;
            return out;
        }

        out.sleep_day = engine_status.active_request.artifact.sleep_day;
        switch (engine_status.state) {
            case ReportEngineState::AcquiringFallback:
            case ReportEngineState::Executing:
                out.operation = ReportTaskOperation::Building;
                return out;
            case ReportEngineState::Publishing:
                out.operation = ReportTaskOperation::Publishing;
                return out;
            case ReportEngineState::Queued:
                out.condition = ReportTaskCondition::Waiting;
                out.wait_reason = ReportTaskWaitReason::Queue;
                return out;
            case ReportEngineState::WaitingForCatalog:
                out.condition = ReportTaskCondition::Waiting;
                out.wait_reason = ReportTaskWaitReason::Catalog;
                return out;
            case ReportEngineState::Idle:
                break;
        }

        out.condition = ReportTaskCondition::Waiting;
        if (queued_commands > 0) {
            out.wait_reason = ReportTaskWaitReason::Queue;
            return out;
        }

        if (pending_catalog_save) {
            out.operation = ReportTaskOperation::SavingCatalog;
            const NightCatalogStoreStatus status = catalog_store.status();
            out.wait_reason = status.state == NightCatalogStoreState::Error
                ? ReportTaskWaitReason::Retry : ReportTaskWaitReason::Catalog;
            out.retry_in_ms = deadline_remaining(
                last_step_ms, catalog_store_retry_at_ms);
            copy_cstr(out.error, sizeof(out.error), status.error);
            return out;
        }

        if (pending_refresh.valid() && catalog_refresh_error[0]) {
            out.operation = ReportTaskOperation::RefreshingCatalog;
            out.sleep_day = pending_refresh.target.sleep_day;
            out.wait_reason = ReportTaskWaitReason::Retry;
            out.retry_in_ms = deadline_remaining(
                last_step_ms, catalog_refresh_retry_at_ms);
            copy_cstr(out.error, sizeof(out.error), catalog_refresh_error);
            return out;
        }

        out.wait_reason = activity_wait_reason();
        if (out.wait_reason != ReportTaskWaitReason::None) return out;
        if (pending_refresh.valid()) {
            out.operation = ReportTaskOperation::RefreshingCatalog;
            out.sleep_day = pending_refresh.target.sleep_day;
            out.wait_reason = ReportTaskWaitReason::Catalog;
            return out;
        }
        if (!startup_idle_grace_complete) {
            out.wait_reason = ReportTaskWaitReason::Startup;
            return out;
        }
        if (!catalog) {
            out.condition = ReportTaskCondition::Failed;
            copy_cstr(out.error,
                      sizeof(out.error),
                      catalog_store.status().error[0]
                          ? catalog_store.status().error
                          : "report_catalog_unavailable");
            return out;
        }
        if (idle_pass_failed && idle_retry_at_ms != 0) {
            out.wait_reason = ReportTaskWaitReason::Retry;
            out.retry_in_ms = deadline_remaining(
                last_step_ms, idle_retry_at_ms);
            copy_cstr(out.error,
                      sizeof(out.error),
                      engine_status.last_completion.error);
            return out;
        }

        if (activity.storage_low_space) {
            out.wait_reason = ReportTaskWaitReason::StorageLowSpace;
            return out;
        }

        out.condition = ReportTaskCondition::Complete;
        out.wait_reason = ReportTaskWaitReason::None;
        return out;
    }

    ReportTaskDiagnosticSnapshot diagnostic(
        const ReportEngineStatus &engine_status) const {
        const auto &fallback = engine_status.fallback;
        const auto &catalog_status = catalog_refresh.status();
        const auto &store_status = store_catalog_loader.status();

        ReportTaskDiagnosticSnapshot out;
        out.summary_archive = summary_archive.status();
        out.summary_archive_drops = summary_archive_drops.load();
        out.summary_archive_retries = summary_archive_retries;
        out.summary_permanent_drops = summary_permanent_drops;
        copy_cstr(out.summary_last_rejection, sizeof(out.summary_last_rejection), summary_last_rejection);
        out.date_repair = date_repair.status();
        out.date_repair_wait_reason = date_repair.active()
            ? date_repair_wait_reason() : ReportTaskWaitReason::None;
        out.date_repair_request_generation = date_repair_request_generation;
        out.date_repair_request_rejected = date_repair_request_rejected;
        out.task_started = task_started;
        out.catalog_nights = catalog_pages.present_days() ? catalog_pages.present_days()->size()
                                                         : catalog ? catalog->size() : 0;
        out.materialized_nights = store_catalog ? store_catalog->size() : 0;
        out.command_failures = command_failures;
        out.last_failure = last_failure;
        out.catalog_generation = catalog_generation;
        out.durable_catalog_generation = durable_catalog_generation;
        out.foreground_active = engine_status.foreground_active || period_running;
        out.background_suspended = background_suspended;

        out.engine_state = engine_status.state;
        out.engine_queued = engine_status.queued;
        out.engine_sleep_day = engine_status.active_request.artifact.sleep_day;
        out.executor_state = engine_status.executor.state;
        out.executor_operation_index = engine_status.executor.operation_index;
        out.executor_operation_count = engine_status.executor.operation_count;
        out.executor_record_index = engine_status.executor.record_index;
        out.executor_record_count = engine_status.executor.record_count;
        copy_cstr(out.engine_error, sizeof(out.engine_error),
                  engine_status.last_completion.error);

        out.fallback_state = fallback.state;
        out.fallback_source = fallback.source;
        out.fallback_sources_total = fallback.sources_total;
        out.fallback_sources_completed = fallback.sources_completed;
        out.fallback_sections_added = fallback.sections_added;
        out.fallback_unavailable_added = fallback.unavailable_added;
        copy_cstr(out.fallback_error, sizeof(out.fallback_error), fallback.error);

        out.catalog_state = catalog_status.state;
        out.catalog_files_seen = catalog_status.files_seen;
        out.catalog_files_indexed = catalog_status.files_indexed;
        out.catalog_sessions = catalog_status.sessions;
        out.summary_rejected_records = summary_acquisition.status().rejected_records;
        if (catalog_pages.present_days()) {
            out.history_counts_known = catalog_pages.diagnostic_counts(
                out.time_conflict_nights, out.unresolved_history_nights);
        } else if (catalog && !catalog_load_pending && !catalog_migration.first_adoption()) {
            out.history_counts_known = true;
            out.time_conflict_nights = catalog->time_conflict_nights();
            out.unresolved_history_nights = catalog->unresolved_history_nights();
        }
        copy_cstr(out.catalog_error, sizeof(out.catalog_error),
                  pending_refresh.valid() && catalog_refresh_error[0]
                      ? catalog_refresh_error : catalog_status.error);

        out.store_catalog_state = store_status.state;
        out.store_catalog_checked = store_status.nights_checked;
        out.store_catalog_loaded = store_status.nights_loaded;
        out.store_catalog_skipped = store_status.nights_skipped;
        copy_cstr(out.store_catalog_error, sizeof(out.store_catalog_error),
                  store_status.error);

        return out;
    }

    void publish_status() {
        status_pending = true;
        log_date_repair();
        if (!lock(0)) return;
        const size_t queued_commands = command_count;
        const uint32_t drops = command_drops;
        const bool pending_source_changes = pending_source_change_count != 0;
        unlock();

        ReportTaskControlSnapshot next;
        next.initialized = initialized;
        next.task_started = task_started;
        next.catalog_generation = catalog_generation;
        next.durable_catalog_generation = durable_catalog_generation;
        next.builds_deferred = activity.storage_low_space;
        next.catalog_refresh_state = catalog_refresh.status().state;
        next.catalog_refresh_generation =
            catalog_refresh.status().generation;
        next.catalog_refresh_retryable =
            catalog_refresh.status().retryable ||
            (pending_refresh.valid() && catalog_refresh_retry_at_ms != 0 &&
             catalog_refresh_error[0]);

        const ReportEngineStatus engine_status = engine.status();
        next.foreground_active = engine_status.foreground_active || period_running;

        const bool refresh_work_ready = (pending_refresh.valid() || source_change_count != 0) &&
            (!pending_refresh.valid() || deadline_due(last_step_ms, catalog_refresh_retry_at_ms));

        next.background_active =
            date_repair.active() || period_running || rebuild_started || engine_status.queued > 0 ||
            catalog_store.active() ||
            engine_status.state != ReportEngineState::Idle ||
            store_catalog_loader.status().active() ||
            catalog_refresh.active() || summary_acquisition.active() ||
            spool_availability_probe.status().active() ||
            pending_catalog_save != nullptr || refresh_work_ready ||
            post_therapy_build.valid() ||
            rollover_session.raw_segment_start_ms != 0 ||
            pending_source_changes ||
            pending_catalog_save_source_change;

        if (!initialized) {
            next.state = ReportTaskState::Stopped;
        } else if (date_repair.active()) {
            next.state = ReportTaskState::RepairingDates;
        } else if (catalog_load_pending ||
                   store_purpose == CatalogStorePurpose::RebuildLoad ||
                   store_catalog_loader.status().active()) {
            next.state = ReportTaskState::LoadingCatalog;
        } else if (catalog_refresh.active() || pending_refresh.valid() ||
                   summary_acquisition.active()) {
            next.state = ReportTaskState::RefreshingCatalog;
        } else {
            switch (engine_status.state) {
                case ReportEngineState::AcquiringFallback:
                case ReportEngineState::Executing:
                    next.state = ReportTaskState::Building;
                    break;
                case ReportEngineState::Publishing:
                    next.state = ReportTaskState::Publishing;
                    break;
                case ReportEngineState::Queued:
                case ReportEngineState::WaitingForCatalog:
                    next.state = ReportTaskState::Queued;
                    break;
                case ReportEngineState::Idle:
                    next.state = ReportTaskState::Idle;
                    break;
            }
        }

        const auto next_operational = operational(engine_status, queued_commands);
        auto next_diagnostic = diagnostic(engine_status);
        next_diagnostic.commands_queued = queued_commands;
        next_diagnostic.command_drops = drops;

        if (!lock(0)) return;
        if (next.state == ReportTaskState::Idle && command_count != 0) {
            next.state = ReportTaskState::Queued;
        }
        const bool pending_inputs = pending_session_ended.pending &&
            !pending_session_ended.full_reconcile;
        next.background_active = next.background_active || pending_inputs;
        if (pending_inputs && next.state == ReportTaskState::Idle) {
            next.state = ReportTaskState::RefreshingCatalog;
        }
        next.post_therapy_settle_pending =
            pending_session_ended.pending || post_therapy_settle_pending();
        next_diagnostic.state = next.state;
        next_diagnostic.background_active = next.background_active;

        control = next;
        published_operational = next_operational;
        published_diagnostic = next_diagnostic;
        published_date_preview = date_repair.preview();
        const auto &night = engine_status.last_completion;
        const bool night_completed = night.valid() && night.request.ticket != published_completion.request.ticket;
        if (catalog_page_completed || night_completed) {
            catalog_page_completed = false;
            completion_serial = increment_generation(completion_serial);
        }
        published_completion = night;
        status_pending = false;
        unlock();
    }

    void reject_summary(const char *reason) {
        copy_cstr(summary_last_rejection, sizeof(summary_last_rejection), reason);
        ++summary_permanent_drops;
        ++summary_archive_drops;
        archiving_summary = {};
    }

    void forget_summary_media() {
        if (!archiving_summary.device_serial.empty()) ++summary_archive_drops;
        archiving_summary = {};
        summary_retry_attempt = 0;
        summary_archive.forget_media();
    }

    bool poll_storage_pause(uint32_t now_ms) {
        if (!storage_pause_started) {
            if (!lock(0)) return true;

            if (source_change_count || pending_source_change_count || pending_removals.owners ||
                capture_pending || pending_session_ended.pending)
                catalog_refresh.resume_media(false);

            command_count = 0;
            requested_month = {};
            requested_month_signal.reset();
            failed_month = 0;
            for (auto &command : commands) command = {};
            rebuild = {};
            period_running = false;
            period_key = {};
            clear_period_cache();
            period_completed.reset();
            for (auto &failure : failures) failure = {};
            for (auto &failure : metadata_failures) failure = {};
            unlock();

            SummaryObservation discarded;
            while (pending_summary.pop(discarded)) ++summary_archive_drops;

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
            std::atomic_store_explicit(&published,
                std::shared_ptr<const ReportPublishedState>{},
                std::memory_order_release);
#pragma GCC diagnostic pop

            engine.clear();
            period_service.cancel();
            oximetry_archive.reset();
            oximetry_clock_catalog_ready = false;
            period_service.clear_cache();
            catalog_refresh.cancel();
            forget_history_checkpoint();
            date_repair.forget_media();
            date_repair_observed = false;
            date_preview_generation = 0;
            date_preview_store.reset();
            catalog_store.forget_media();
            catalog_migration.cancel();
            legacy_reader.forget_media();
            legacy_view.forget_media();
            legacy_view_requested = false;
            index_mounted = false;
            month_reader.forget_media();
            resident_months[0].reset();
            resident_months[1].reset();
            durable_scope.reset();
            empty_scope.reset();
            initial_scope = {};
            reading_month = {};
            month_retry_at = 0;
            catalog_pages.forget_media();
            saved_summary_checked = false;
            mount_work_reviewed = false;
            capture_sources.forget_media();
            summary_acquisition.cancel();
            forget_summary_media();
            spool_availability_probe.cancel();
            store_catalog_loader.cancel();
            store_catalog_loader.reset();
            storage_pause_started = true;
        }

        bool worked = engine.poll(now_ms, 1);
        worked = catalog_refresh.poll() || worked;
        if (catalog_store.active()) {
            worked = catalog_store.poll() || worked;
        }
        worked = summary_acquisition.poll() || worked;
        worked = spool_availability_probe.poll() || worked;
        worked = generation_cleanup.poll(false, now_ms) || worked;

        if (!engine.idle() ||
            catalog_refresh.active() || summary_acquisition.active() ||
            catalog_store.active() ||
            spool_availability_probe.status().active() ||
            generation_cleanup.deleting()) return worked;

        if (!storage_paused.load()) {
            catalog.reset();
            store_catalog.reset();
            engine.publish_catalog({});
            engine.publish_store_catalog({});
            summary_acquisition.seed({});
            if (!generation_cleanup.forget_media()) return worked;
            rebuild_days.reset();
            rebuild_started = false;
            rebuild_ticket = {};
            rebuild_sources_ready = false;
            rebuild_previous_sources.reset();
            refresh_rebuild = false;
            pending_catalog_save.reset();
            pending_source_update.reset();
            pending_catalog_save_source_change = false;
            pending_catalog_save_post_therapy = false;
            pending_refresh = {};
            refresh_generation = 0;
            staging_generation = 0;
            refresh_candidate.reset();
            refresh_install_complete = false;
            refresh_stage_error[0] = '\0';
            refresh_post_therapy = false;
            refresh_source_change = false;
            store_purpose = CatalogStorePurpose::None;
            post_therapy_build = {};
            capture_input.reset();
            capture_progress.reset();
            capture_attempt_progress.reset();
            capture_build = {};
            capture_session = {};
            rollover_session = {};
            rollover_sources_ready = false;
            refresh_rollover = false;
            capture_checked_revision = 0;
            capture_sources_pending = false;
            source_change_count = 0;
            store_catalog_load_pending = false;
            catalog_generation = 0;
            durable_catalog_generation = 0;
            catalog_store_retry_at_ms = 0;
            layout_retry_at_ms = 0;
            catalog_refresh_retry_at_ms = 0;
            catalog_refresh_error[0] = '\0';
            store_catalog_load_retry_at_ms = 0;
            reset_background_pass();
            invalidate_spool_availability();
            observed_engine_completion = {};
            (void)publish_state();
            storage_paused.store(true);
            publish_status();
        }
        return worked;
    }

    ReportTask &task_owner;
    std::atomic<bool> storage_suspend_requested{false};
    std::atomic<bool> returned_unchanged{false};
    std::atomic<bool> storage_paused{false};
    bool storage_pause_started = false;

    ReportArtifactRequest build_slots[AC_REPORT_TASK_BUILD_CAPACITY] = {};
    ReportEngine engine;
    ReportSummaryAcquisition summary_acquisition;
    ReportSpoolAvailabilityProbe spool_availability_probe;
    NightCatalogRefreshService catalog_refresh;
    NightCatalogPageStorage catalog_pages;
    StorageReadPort *catalog_reads = nullptr;
    NightCatalogPageStorage month_reader;
    NightCatalogStoreService legacy_reader;
    NightCatalogStoreService legacy_view;
    std::atomic<bool> legacy_view_requested{false};
    bool index_mounted = false;
    NightCatalogMigration catalog_migration;
    std::shared_ptr<const NightCatalog> resident_months[2];
    std::shared_ptr<const NightCatalog> durable_scope;
    std::shared_ptr<const NightCatalog> empty_scope;
    SleepDayId initial_scope;
    SleepDayId requested_month, reading_month;
    std::shared_ptr<ReportMonthRead::Signal> requested_month_signal, reading_month_signal;
    unsigned failed_month = 0;
    uint32_t failed_month_retry_at = 0;
    uint32_t absent_metadata[2]{};
    uint32_t month_retry_at = 0;
    NightCatalogStoreService catalog_store;
    NightCatalogStoreService capture_sources;
    ReportSignalStoreCatalogLoadService store_catalog_loader;
    ReportGenerationCleanup generation_cleanup;
    ReportDateRepairService date_repair;
    uint32_t date_repair_request_generation = 0;
    bool date_repair_request_rejected = false;
    bool date_repair_observed = false;
#ifdef ARDUINO
    uint32_t date_log_generation = 0;
    uint32_t date_log_ms = 0;
    ReportDateRepairState date_log_state = ReportDateRepairState::Idle;
    ReportTaskWaitReason date_log_wait = ReportTaskWaitReason::None;
#endif
    std::shared_ptr<const LargeByteBuffer> published_date_preview;
    // Preview identity checks must not pin retired report generations.
    uint32_t date_preview_generation = 0;
    std::weak_ptr<const ReportSignalStoreCatalog> date_preview_store;
    ReportPeriodService period_service;
    ReportMonthRead period_month_read;
    ReportOximetrySignalBuilder oximetry_signals;
    ReportOximetryArchive oximetry_archive;
    bool oximetry_clock_catalog_ready = false;
    std::atomic<bool> oximetry_requested{false};
    ReportOximetryCatalog::ReadDays requested_oximetry_days{1, 0, false};
    using ExportRequest = ReportOximetryArchive::ExportRequest;
    std::shared_ptr<const ExportRequest> oximetry_export_request;
    std::shared_ptr<const ReportOximetryExportDay> oximetry_export_result;
    ReportPeriodKey period_key;
    static constexpr size_t WebPeriodSlots = 5;
    PeriodWindow current_period, period_windows[WebPeriodSlots + 1];
    bool period_running = false;
    std::shared_ptr<const ReportPeriodResult> period_cache[WebPeriodSlots + 1];
    std::shared_ptr<const ReportPeriodResult> latest_success;
    std::shared_ptr<const ReportPeriodResult> period_completed;
    size_t period_cache_cursor = 0;

    ReportTaskCommand commands[AC_REPORT_TASK_COMMAND_CAPACITY] = {};
    ReportRebuildStatus rebuild;
    std::shared_ptr<const ReportCalendarDays> rebuild_days;
    SleepDayId rebuild_next;
    bool rebuild_started = false;
    OperationTicket rebuild_ticket;
    bool rebuild_sources_ready = false;
    std::shared_ptr<const NightCatalog> rebuild_previous_sources;
    ReportArtifactKey rebuild_previous_index;
    uint8_t rebuild_previous_flags = 0;
    bool refresh_rebuild = false;
    size_t command_count = 0;
    uint32_t command_drops = 0;
    uint32_t command_failures = 0;
    ReportTaskFailure last_failure;

    std::shared_ptr<const NightCatalog> catalog;
    std::shared_ptr<const ReportSignalStoreCatalog> store_catalog;
    std::shared_ptr<const ReportPublishedState> published;
    bool presentation_pending = false;
    bool settled = false;
    bool status_pending = true;
    bool catalog_page_completed = false;
    uint32_t pending_inputs = 0;
    uint32_t last_full_ms = 0;
    Continuation continuation = Continuation::None;
    Continuation waiting_owner = Continuation::None;
    OperationTicket waiting_ticket;
    uint32_t waiting_revision = 0;
    std::shared_ptr<const NightCatalog> pending_catalog_save;
    std::shared_ptr<const NightCatalog> pending_source_update;
    bool source_update_from_rpc = false;
    uint32_t pending_catalog_save_generation = 0;
    bool pending_catalog_save_post_therapy = false;
    uint32_t catalog_store_save_generation = 0;
    ReportArtifactKey post_therapy_build;

    EdfSessionMetadata capture_session;
    EdfSessionMetadata pending_capture;
    EdfSessionMetadata rollover_session;
    bool rollover_sources_ready = false;
    bool capture_pending = false;
    bool capture_sources_pending = false;
    SourceRevision capture_sources_revision;
    uint8_t capture_sources_flags = 0;
    ReportArtifactKey capture_build;
    int64_t capture_evaluated_end_ms = 0;
    int64_t capture_attempt_end_ms = 0;
    uint32_t capture_retry_at_ms = 0;
    uint64_t capture_checked_revision = 0;
    NightCatalogCapture capture_input;
    std::shared_ptr<const EdfStorageProgress> capture_progress;
    std::shared_ptr<const EdfStorageProgress> capture_attempt_progress;

    PendingCatalogRefresh pending_refresh;
    ReportSourceChange pending_source_changes[
        AC_REPORT_SOURCE_CHANGE_CAPACITY] = {};
    size_t pending_source_change_count = 0;
    ReportOximetryChange pending_oximetry_change;
    RemovedStorageFiles pending_removals;
    std::atomic<bool> originals_dirty{true};
    ReportSourceChange source_changes[AC_REPORT_SOURCE_CHANGE_CAPACITY] = {};
    size_t source_change_count = 0;
    bool pending_catalog_save_source_change = false;
    ReportSourceChange pending_catalog_save_source;
    ReportSourceChange refresh_source_change_covered;
    uint32_t source_change_revision = 0;
    PendingSessionEnded pending_session_ended;
    std::atomic<bool> edf_finalization_pending{false};
    bool pending_timezone_change = false;
    uint32_t last_sessions_ended = 0;
    bool timezone_seen = false;
    uint32_t timezone_revision = 0;
    bool timezone_offset_valid = false;
    int32_t timezone_offset_minutes = 0;
    bool reconcile_pending = false;
    bool reconcile_post_therapy = false;
    uint32_t reconcile_due_ms = 0;
    bool reconcile_deadline_initialized = false;
    uint32_t refresh_generation = 0;
    bool resuming_history = false;
    uint32_t refresh_base_generation = 0;
    uint32_t staging_generation = 0;
    uint8_t refresh_conflict_attempt = 0;
    bool refresh_install_complete = false;
    std::shared_ptr<const NightCatalog> refresh_candidate;
    char refresh_stage_error[AC_STORAGE_ERROR_MAX] = {};
    bool refresh_offset_valid = false;
    int32_t refresh_offset_minutes = 0;
    NightCatalogRefreshTarget refresh_target;
    bool refresh_post_therapy = false;
    bool refresh_source_change = false;
    bool refresh_rollover = false;
    uint32_t catalog_refresh_retry_at_ms = 0;
    uint8_t catalog_refresh_retry_attempt = 0;
    char catalog_refresh_error[AC_STORAGE_ERROR_MAX] = {};

    CatalogStorePurpose store_purpose = CatalogStorePurpose::None;
    bool catalog_load_pending = true;
    uint32_t catalog_store_retry_at_ms = 0;
    uint32_t layout_retry_at_ms = 0;
    uint8_t catalog_store_retry_attempt = 0;
    uint32_t catalog_generation = 0;
    uint32_t durable_catalog_generation = 0;
    uint32_t catalog_request_generation = 0;

    StorageStatusPort *storage_status = nullptr;

    SummaryArchive summary_archive;
    SummaryInbox pending_summary;
    SummaryObservation archiving_summary;
    uint32_t summary_permanent_drops = 0;
    char summary_last_rejection[AC_STORAGE_ERROR_MAX] = {};

    uint32_t summary_archive_retries = 0;
    uint32_t summary_retry_at = 0;
    uint8_t summary_retry_attempt = 0;
    std::atomic<uint32_t> summary_archive_drops{0};
    bool summary_media_available = false;
    bool saved_summary_checked = false;
    bool mount_work_reviewed = false;

    bool store_catalog_load_pending = false;
    uint32_t store_catalog_load_generation = 0;
    uint32_t store_catalog_load_retry_at_ms = 0;
    uint8_t store_catalog_load_retry_attempt = 0;

    size_t idle_cursor = 0;
    ReportCalendarDays changed_idle_days;
    int32_t idle_bound = INT32_MAX;
    uint32_t idle_generation = 0x80000000u;
    uint32_t idle_retry_at_ms = 0;
    bool idle_pass_failed = false;
    bool startup_idle_grace_complete = false;

    uint32_t spool_availability_generation = 0;
    uint32_t spool_availability_retry_at_ms = 0;
    bool spool_availability_needed = true;
    bool spool_availability_terminal_handled = false;

    ReportNightFailureEntry failures[AC_REPORT_TASK_BUILD_CAPACITY] = {};
    size_t failure_cursor = 0;
    ReportNightFailureEntry metadata_failures[AC_REPORT_TASK_BUILD_CAPACITY] = {};
    size_t metadata_failure_cursor = 0;
    OperationTicket observed_engine_completion;
    uint32_t last_step_ms = 0;

    ActivitySnapshot activity;
    ActivitySnapshot pending_activity;
    bool activity_pending = false;
    bool background_suspended = false;

    bool initialized = false;
    bool task_started = false;
    ReportTaskControlSnapshot control;
    ReportTaskOperationalSnapshot published_operational;
    ReportTaskDiagnosticSnapshot published_diagnostic;
    ReportEngineCompletion published_completion;
    uint32_t completion_serial = 0;

#ifdef ARDUINO
    mutable SemaphoreHandle_t mutex = nullptr;
    TaskHandle_t task = nullptr;
    bool task_stack_external = false;
#else
    mutable std::timed_mutex mutex;
#endif
};

ReportTask::~ReportTask() {
    if (!runtime_) return;

#ifdef ARDUINO
    if (runtime_->task) {
        if (runtime_->task_stack_external) {
            vTaskDeleteWithCaps(runtime_->task);
        } else {
            vTaskDelete(runtime_->task);
        }
        runtime_->task = nullptr;
    }
    if (runtime_->mutex) {
        vSemaphoreDelete(runtime_->mutex);
        runtime_->mutex = nullptr;
    }
    runtime_->~Runtime();
    Memory::free(runtime_);
#else
    delete runtime_;
#endif
    runtime_ = nullptr;
}

bool ReportTask::begin(StorageReadPort &read_port,
                       StorageAtomicWritePort &write_port,
                       StorageScanPort &scan_port,
                       ReportSpoolPort &spool_port,
                       StorageRangeWritePort &range_write_port,
                       StorageStatusPort &status_port,
                       StorageDeletePort *delete_port,
                       StoragePathPort *path_port) {
    if (runtime_) return runtime_->initialized;

#ifdef ARDUINO
    void *memory = Memory::alloc_large(sizeof(Runtime), false);
    runtime_ = memory ? new (memory) Runtime(*this) : nullptr;
#else
    runtime_ = new (std::nothrow) Runtime(*this);
#endif
    if (!runtime_) return false;

    runtime_->storage_status = &status_port;

#ifdef ARDUINO
    runtime_->mutex = xSemaphoreCreateMutex();
    if (!runtime_->mutex) {
        runtime_->~Runtime();
        Memory::free(runtime_);
        runtime_ = nullptr;
        return false;
    }
#endif

    runtime_->catalog_refresh.begin(scan_port, read_port);
    runtime_->catalog_reads = &read_port;
    runtime_->catalog_pages.begin(read_port, write_port, runtime_);
    runtime_->legacy_reader.begin(read_port);
    runtime_->legacy_view.begin(read_port);
    runtime_->catalog_store.begin(
        read_port, range_write_port, write_port, delete_port);
    if (path_port) runtime_->catalog_store.configure_layout(scan_port, *path_port);
    runtime_->capture_sources.begin(read_port);
    runtime_->summary_acquisition.begin(spool_port);
    runtime_->summary_archive.begin(read_port, range_write_port, write_port, scan_port);
    runtime_->spool_availability_probe.begin(spool_port);
    runtime_->store_catalog_loader.begin(read_port);
    runtime_->period_service.begin(read_port, write_port);
    runtime_->oximetry_archive.begin(scan_port, read_port, write_port, range_write_port);
    runtime_->oximetry_archive.set_csv_consumer(oximetry_consumer_);
    runtime_->oximetry_signals.begin(read_port, range_write_port, write_port);
    runtime_->oximetry_archive.set_signal_builder(runtime_->oximetry_signals);
    if (delete_port) {
        runtime_->generation_cleanup.begin(read_port, scan_port, *delete_port, &write_port);
        if (path_port) runtime_->generation_cleanup.oximetry().begin(runtime_->oximetry_archive,
            scan_port, read_port, range_write_port, write_port, *delete_port, *path_port);
        runtime_->date_repair.begin(read_port, write_port, range_write_port, scan_port, *delete_port,
                                    &runtime_->catalog_pages);
    }
    runtime_->engine.begin(read_port, write_port, spool_port, range_write_port);
    runtime_->store_catalog = ReportSignalStoreCatalogBuilder::build(
        nullptr, 0);
    runtime_->engine.publish_store_catalog(runtime_->store_catalog);
    runtime_->generation_cleanup.publish(runtime_->store_catalog);
    runtime_->initialized = runtime_->store_catalog != nullptr;
    runtime_->publish_state();
    runtime_->publish_status();

#ifdef ARDUINO
    BaseType_t created = pdFAIL;
    if (runtime_->initialized && Memory::psram_available()) {
        created = xTaskCreatePinnedToCoreWithCaps(
            task_entry,
            "ac_report",
            AC_REPORT_TASK_STACK,
            this,
            AC_REPORT_TASK_PRIO,
            &runtime_->task,
            AC_REPORT_TASK_CORE,
            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        runtime_->task_stack_external =
            created == pdPASS && runtime_->task != nullptr;
    }

    if (runtime_->initialized && !runtime_->task_stack_external) {
        runtime_->task = nullptr;
        created = xTaskCreatePinnedToCore(
            task_entry,
            "ac_report",
            AC_REPORT_TASK_STACK,
            this,
            AC_REPORT_TASK_PRIO,
            &runtime_->task,
            AC_REPORT_TASK_CORE);
    }

    if (!runtime_->initialized || created != pdPASS || !runtime_->task) {
        runtime_->initialized = false;
        runtime_->publish_status();
        if (runtime_->mutex) vSemaphoreDelete(runtime_->mutex);
        runtime_->mutex = nullptr;
        runtime_->~Runtime();
        Memory::free(runtime_);
        runtime_ = nullptr;
        return false;
    }
#endif
    return runtime_->initialized;
}

void ReportTask::set_storage_suspended(bool suspended, bool returned_unchanged) {
    if (!runtime_) return;
    if (!suspended) runtime_->returned_unchanged.store(returned_unchanged);
    if (runtime_->storage_suspend_requested.exchange(suspended) != suspended) {
        runtime_->wake(Runtime::Media);
    }
}

bool ReportTask::storage_quiesced() const {
    return !runtime_ || runtime_->storage_paused.load();
}

bool ReportTask::storage_available() const {
    return runtime_ && runtime_->storage_status &&
           runtime_->storage_status->mounted();
}

OperationAdmission ReportTask::request_rebuild(
    SleepDayId first_day, SleepDayId last_day, uint32_t generation) {
    if (!runtime_ || !runtime_->initialized || generation == 0 ||
        !first_day.valid() || !last_day.valid() || last_day < first_day) {
        return OperationAdmission::Rejected;
    }

    ReportTaskCommand command;
    command.kind = ReportTaskCommandKind::Rebuild;
    command.first_day = first_day;
    command.last_day = last_day;
    command.generation = generation;
    return runtime_->enqueue(command);
}

OperationAdmission ReportTask::request_date_repair(bool apply, uint32_t generation) {
    if (!runtime_ || !runtime_->initialized || !generation) return OperationAdmission::Rejected;
    ReportTaskCommand command;
    command.kind = apply ? ReportTaskCommandKind::RepairDates : ReportTaskCommandKind::PreviewDates;
    command.generation = generation;
    return runtime_->enqueue(command);
}

std::shared_ptr<const LargeByteBuffer> ReportTask::date_repair_preview() const {
    if (!runtime_ || !runtime_->lock(0)) return {};
    auto preview = runtime_->published_date_preview;
    runtime_->unlock();
    return preview;
}

ReportRebuildStatus ReportTask::rebuild_status() const {
    if (!runtime_ || !runtime_->lock()) return {};
    const ReportRebuildStatus result = runtime_->rebuild;
    runtime_->unlock();
    return result;
}

OperationAdmission ReportTask::request_period(
    ReportPeriodKey key,
    std::shared_ptr<const ReportPeriodResult> *ready, bool retry_failed) {
    if (ready) ready->reset();
    if (!runtime_ || !runtime_->initialized || !key.valid()) return OperationAdmission::Rejected;

    ReportTaskCommand command;
    command.kind = ReportTaskCommandKind::Period;
    command.sleep_day = key.end;
    command.period = std::move(key);
    return runtime_->enqueue(command, ready, retry_failed);
}

std::shared_ptr<const ReportPeriodResult> ReportTask::period_snapshot(ReportPeriodKey key) const {
    if (!runtime_ || !key.valid()) return {};
    if (!runtime_->lock(0)) return {};
    const auto *slot = runtime_->cached_period_locked(key, runtime_->published_state());
    const auto result = slot ? *slot : nullptr;
    runtime_->unlock();
    return result;
}

ReportCatalogSummary ReportTask::request_latest_summary() {
    if (!runtime_ || runtime_->storage_suspend_requested.load()) return {};
    request_period(ReportPeriodKey::latest_30_days());
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
    const auto last = std::atomic_load_explicit(&runtime_->latest_success, std::memory_order_acquire);
#pragma GCC diagnostic pop
    return last ? last->summary : ReportCatalogSummary{};
}

bool ReportTask::completion_snapshot(uint32_t &serial, ReportEngineCompletion &night) const {
    if (!runtime_ || !runtime_->lock(0)) return false;
    serial = runtime_->completion_serial;
    night = runtime_->published_completion;
    runtime_->unlock();
    return true;
}

OperationAdmission ReportTask::request_night(
    SleepDayId sleep_day,
    ReportRequestPriority priority,
    uint32_t generation,
    bool force_rebuild,
    ReportRequestIntent intent) {
    if (!runtime_ || !runtime_->initialized || !sleep_day.valid() ||
        generation == 0 ||
        (intent == ReportRequestIntent::LoadMetadata && force_rebuild)) {
        return OperationAdmission::Rejected;
    }

    ReportTaskCommand command;
    command.sleep_day = sleep_day;
    command.priority = priority;
    command.force_rebuild = force_rebuild;
    command.intent = intent;
    command.generation = generation;
    return runtime_->enqueue(command);
}

OperationAdmission ReportTask::publish_session_ended(
    uint32_t sessions_ended,
    const NightCatalogRefreshTarget &target,
    bool finalization_pending) {
    if (!runtime_ || !runtime_->initialized) {
        return OperationAdmission::Rejected;
    }
    return runtime_->publish_session_ended(sessions_ended, target, finalization_pending);
}

OperationAdmission ReportTask::publish_timezone_change(
    uint32_t revision,
    bool offset_valid,
    int32_t offset_minutes) {
    if (!runtime_ || !runtime_->initialized) {
        return OperationAdmission::Rejected;
    }
    return runtime_->publish_timezone_change(
        revision, offset_valid, offset_minutes);
}

OperationAdmission ReportTask::publish_source_change(
    const ReportSourceChange &change) {
    if (!runtime_ || !runtime_->initialized) {
        return OperationAdmission::Rejected;
    }
    return runtime_->publish_source_change(change);
}

void ReportTask::publish_activity(const ActivitySnapshot &activity) {
    if (runtime_ && runtime_->initialized) {
        runtime_->publish_activity(activity);
    }
}

void ReportTask::publish_capture_session(const EdfSessionMetadata &metadata) {
    if (runtime_) runtime_->publish_capture_session(metadata);
}

const char *ReportTask::publish_summary_observation(SummaryObservation observation) {
    if (!runtime_ || !runtime_->initialized) return "report_not_ready";
    const char *reason = nullptr;
    if (observation.device_serial.empty()) reason = "missing_serial";
    else if (!observation.payload && !observation.empty_payload) reason = "missing_payload";
    else if (observation.payload && observation.payload->size() > AC_REPORT_MAX_PAYLOAD_BYTES) reason = "payload_limit";
    else if (runtime_->storage_suspend_requested.load()) reason = "storage_suspended";
    else if (!runtime_->pending_summary.push(std::move(observation))) reason = "queue_full";

    if (reason) {
        ++runtime_->summary_archive_drops;
        runtime_->wake(Runtime::Status);
        return reason;
    }

    runtime_->wake(Runtime::Summary);
    return nullptr;
}

bool ReportTask::fallback_cleanup_allowed() const {
    if (!runtime_ || runtime_->edf_finalization_pending.load() || !runtime_->lock(0)) return false;
    const bool allowed = !runtime_->control.post_therapy_settle_pending;
    runtime_->unlock();
    return allowed;
}

ReportTaskControlSnapshot ReportTask::control_snapshot() const {
    if (!runtime_ || !runtime_->lock(20)) return {};
    const ReportTaskControlSnapshot out = runtime_->control;
    runtime_->unlock();
    return out;
}

bool ReportTask::operational_snapshot(ReportTaskOperationalSnapshot &out) const {
    if (!runtime_ || !runtime_->lock(0)) return false;

    out = runtime_->published_operational;
    runtime_->unlock();
    return true;
}

bool ReportTask::diagnostic_snapshot(ReportTaskDiagnosticSnapshot &out) const {
    if (!runtime_ || !runtime_->lock(0)) return false;

    out = runtime_->published_diagnostic;
    runtime_->unlock();
    return true;
}

ReportEngineCompletion ReportTask::last_completion() const {
    if (!runtime_ || !runtime_->lock(0)) return {};
    const ReportEngineCompletion out = runtime_->published_completion;
    runtime_->unlock();
    return out;
}

std::shared_ptr<const ReportCalendarDays> ReportTask::indexed_days_snapshot(bool request_if_missing) const {
    const auto state = runtime_ ? runtime_->published_state() : nullptr;
    if (runtime_ && request_if_missing && (!state || !state->indexed_days)) runtime_->request_directory();
    return state ? state->indexed_days : nullptr;
}

std::shared_ptr<const NightCatalog> ReportTask::month_snapshot(SleepDayId day, bool &pending,
                                                             ReportMonthRead *read) const {
    if (read && read->signal && (read->error = read->signal->load())) {
        pending = false;
        return {};
    }
    const auto state = runtime_ ? runtime_->published_state() : nullptr;
    pending = !state || !state->indexed_days;
    if (pending && runtime_) runtime_->request_directory();
    if (pending || !day.valid()) return {};

    int year;
    unsigned month, dom;
    calendar_civil_from_days(day.epoch_days(), year, month, dom);
    const auto first = day.epoch_days() - static_cast<int32_t>(dom) + 1;
    const auto indexed = state->indexed_days->nearest(first, true);
    if (!indexed.valid() || indexed.epoch_days() >= first + int(calendar_days_in_month(year, month))) return {};

    for (const auto &lease : state->months) {
        if (lease && lease->find(indexed)) {
            if (read) *read = {};
            return lease;
        }
    }

    pending = true;
    runtime_->request_month(indexed, read);
    if (read && read->error) pending = false;
    return {};
}

std::shared_ptr<const ReportCatalogJson>
ReportTask::catalog_json_snapshot() const {
    if (!runtime_) return {};
    const auto state = runtime_->published_state();
    if (!state || !state->catalog_json) runtime_->request_directory();
    return state ? state->catalog_json : nullptr;
}

std::shared_ptr<const ReportSummaryPage> ReportTask::summary_page(
        SleepDayId day, ReportSummaryView view, bool &awaiting_month, bool accept_partial_oximetry) const {
    awaiting_month = false;
    const auto state = runtime_ ? runtime_->published_state() : nullptr;
    if (!state || !state->catalog_json) return {};
    if (!state->indexed_days) return state->catalog_json->page(day, view);

    SleepDayId missing;
    ReportOximetryCatalog::ReadDays wanted{1, 0, false};
    auto page = state->catalog_json->page(day, view, state->months[0].get(),
                                          state->months[1].get(), missing, state->absent_metadata, &wanted);
    if (wanted.first <= wanted.last && runtime_->lock()) {
        runtime_->requested_oximetry_days = wanted;
        runtime_->unlock();
        runtime_->wake(Runtime::Archive);
        if (!accept_partial_oximetry) {
            awaiting_month = true;
            return {};
        }
    }
    if (missing.valid()) {
        if (state->month_for(missing)) {
            ReportNightFailureStatus failure;
            if (runtime_->find_failure(missing, failure, 20, ReportRequestIntent::LoadMetadata)) return {};
            runtime_->task_owner.request_night(missing, ReportRequestPriority::Foreground,
                std::max(uint32_t{1}, state->catalog_json->generation), false, ReportRequestIntent::LoadMetadata);
        } else runtime_->request_month(missing);
        awaiting_month = true;
    }
    return page;
}

void ReportTask::request_oximetry_index() {
    if (runtime_ && !runtime_->oximetry_requested.exchange(true)) runtime_->wake(Runtime::Archive);
}

std::optional<ReportOximetryExportDay> ReportTask::oximetry_export_day(
        std::string_view preference, std::string_view day, std::string_view after) const {
    if (preference.empty()) return ReportOximetryExportDay{};
    if (!runtime_) return std::nullopt;
    const Runtime::ExportRequest key{std::string(preference), std::string(day), std::string(after)};
    if (!runtime_->lock()) return std::nullopt;
    const auto requested = runtime_->oximetry_export_request;
    const auto result = runtime_->originals_dirty.load() ? nullptr : runtime_->oximetry_export_result;
    runtime_->unlock();
    if (requested && *requested == key)
        return result ? std::optional<ReportOximetryExportDay>(*result) : std::nullopt;

    auto next = std::make_shared<Runtime::ExportRequest>(key);
    if (runtime_->lock()) {
        runtime_->oximetry_export_request = std::move(next);
        runtime_->oximetry_export_result.reset();
        runtime_->unlock();
        runtime_->wake(Runtime::Archive);
    }
    return std::nullopt;
}

std::shared_ptr<const ReportOximetryDevices> ReportTask::oximetry_devices() const {
    const auto state = runtime_ && !runtime_->originals_dirty.load() ? runtime_->published_state() : nullptr;
    return state ? state->oximetry_devices : nullptr;
}

std::shared_ptr<const ReportSignalStoreCatalog>
ReportTask::store_catalog_snapshot() const {
    if (!runtime_) return {};
    const std::shared_ptr<const ReportPublishedState> state =
        runtime_->published_state();
    return state ? state->store_catalog : nullptr;
}

ReportMemoryUsage ReportTask::memory_usage() const {
    ReportMemoryUsage out;
    const auto state = runtime_ ? runtime_->published_state() : nullptr;
    if (!state) return out;

    if (state->catalog) {
        out.nights = state->indexed_days ? state->indexed_days->size() : state->catalog->size();
        out.night_catalog_bytes = state->catalog->storage_bytes();
    }
    if (state->store_catalog) {
        out.metadata_records_bytes = state->store_catalog->storage_bytes();
        out.metadata_cache_bytes = state->store_catalog->metadata_bytes();
    }
    if (state->catalog_json) out.summary_bytes = sizeof(ReportCatalogJson);
    return out;
}

ReportNightQuery ReportTask::query_night(SleepDayId sleep_day) const {
    ReportNightQuery out;
    out.sleep_day = sleep_day;
    if (!runtime_ || !runtime_->initialized || !sleep_day.valid()) return out;

    const std::shared_ptr<const ReportPublishedState> state =
        runtime_->published_state();
    if (!state || !state->catalog) {
        runtime_->request_directory();
        out.state = ReportStoreQueryState::CatalogPending;
        return out;
    }

    if (state->layout_issues && state->layout_issues->blocked(sleep_day)) {
        out.state = ReportStoreQueryState::LayoutBlocked;
        return out;
    }

    const auto *month = state->indexed_days ? state->month_for(sleep_day) : state->catalog.get();
    const NightCatalogRecord *source = month ? month->find(sleep_day) : nullptr;
    if (!source) {
        if (state->indexed_days && state->indexed_days->contains(sleep_day)) {
            runtime_->request_month(sleep_day);
            out.state = ReportStoreQueryState::CatalogPending;
        } else out.state = ReportStoreQueryState::NightMissing;
        return out;
    }
    out.source_revision = source->source_revision;
    if (source->unresolved_history) {
        out.state = ReportStoreQueryState::HistoryTimeUnresolved;
        return out;
    }

    const ReportSignalStoreCatalogRecord *stored = state->store_catalog
        ? state->store_catalog->find(sleep_day) : nullptr;
    const auto *metadata = stored ? state->store_catalog->cached(sleep_day) : nullptr;
    if (!stored ||
        (stored->flags & REPORT_SIGNAL_STORE_NIGHT_TIME_UNRESOLVED)) {
        out.state = !stored && state->migrating ? ReportStoreQueryState::MetadataPending :
                                                  ReportStoreQueryState::StorePending;
        return out;
    }

    if (!metadata) {
        out.state = ReportStoreQueryState::MetadataPending;
        return out;
    }

    out.outdated = stored->source_revision != source->source_revision;
    if (out.outdated && (source->source_flags & NIGHT_CATALOG_SOURCE_EDF) &&
        (stored->source_flags & NIGHT_CATALOG_SOURCE_EDF)) {
        // An EDF append may update the published generation's tail in place.
        // This failure is detected before any write, so its old data is intact.
        ReportNightFailureStatus failure;
        if (!runtime_->find_failure(sleep_day, failure, 0) ||
            strcmp(failure.error, "report_source_changed_incomplete") != 0) {
            out.state = ReportStoreQueryState::StorePending;
            return out;
        }
    }

    out.state = ReportStoreQueryState::Ready;
    out.source_revision = stored->source_revision;
    out.generation = stored->generation;
    out.metadata = metadata->metadata;
    out.generation_owner = state->store_catalog;
    out.view = metadata->view;
    return out;
}

ReportSignalRangeQuery ReportTask::query_signal(
    SleepDayId sleep_day,
    size_t metadata_track_index,
    int64_t first_block_start_ms,
    size_t block_count,
    ReportSignalStoreLevel level) const {
    ReportSignalRangeQuery out;
    out.level = level;
    out.first_block_start_ms = first_block_start_ms;
    out.block_count = block_count;

    const ReportNightQuery night = query_night(sleep_day);
    out.generation_owner = night.generation_owner;
    out.state = night.state;
    if (night.state != ReportStoreQueryState::Ready || !night.metadata) {
        return out;
    }

    if (!night.view.track(metadata_track_index, out.track)) {
        out.state = ReportStoreQueryState::TrackMissing;
        return out;
    }

    out.compression_version = night.view.night.compression_version;
    size_t file_size = 0;
    if (block_count == 0 ||
        !ReportSignalStoreFileCodec::plane_range(
            out.track,
            first_block_start_ms,
            block_count,
            level,
            out.range) ||
        !ReportSignalStoreFileCodec::file_size(out.track, level, file_size) ||
        !report_signal_store_signal_path(
            out.track, level, out.path, sizeof(out.path))) {
        out.state = ReportStoreQueryState::InvalidRange;
        return out;
    }

    out.file_size = file_size;
    out.state = ReportStoreQueryState::Ready;
    return out;
}

ReportEventFileQuery ReportTask::query_events(SleepDayId sleep_day) const {
    ReportEventFileQuery out;
    out.sleep_day = sleep_day;
    const ReportNightQuery night = query_night(sleep_day);
    out.generation_owner = night.generation_owner;
    out.state = night.state;
    if (night.state != ReportStoreQueryState::Ready || !night.metadata) {
        return out;
    }

    const ReportSignalStoreNightView &view = night.view;
    const int64_t first_block = align_block_start(view.night.day_start_ms);
    const int64_t last_block = align_block_start(view.night.day_end_ms - 1);
    const int64_t block_count =
        (last_block - first_block) / REPORT_SIGNAL_STORE_BLOCK_MS + 1;
    size_t file_size = 0;
    if (block_count <= 0 || block_count > UINT16_MAX ||
        !ReportSignalStoreEventCodec::file_size(
            static_cast<uint16_t>(block_count),
            view.night.event_count,
            file_size) ||
        !report_signal_store_events_path(
            sleep_day, view.night.generation,
            out.path, sizeof(out.path))) {
        out.state = ReportStoreQueryState::InvalidRange;
        return out;
    }

    out.state = ReportStoreQueryState::Ready;
    out.source_revision = view.night.source_revision;
    out.generation = view.night.generation;
    out.file_size = file_size;
    out.event_count = view.night.event_count;
    return out;
}

bool ReportTask::night_failure(SleepDayId sleep_day,
                               ReportNightFailureStatus &failure,
                               uint32_t lock_timeout_ms,
                               ReportRequestIntent intent) const {
    if (!runtime_) {
        failure = {};
        return false;
    }

    const auto state = runtime_->published_state();
    if (state && state->layout_issues && state->layout_issues->blocked(sleep_day)) {
        failure = {};
        failure.retryable = true;
        failure.retry_after_ms = CATALOG_RECONCILE_IDLE_MS;
        copy_cstr(failure.error, sizeof(failure.error), "report_layout_night_blocked");
        return true;
    }

    return runtime_->find_failure(sleep_day, failure, lock_timeout_ms, intent);
}

bool ReportTask::step(uint32_t now_ms, size_t record_budget) {
    if (!runtime_ || !runtime_->initialized) return false;
    Runtime &runtime = *runtime_;
    runtime.last_step_ms = now_ms;

    if (runtime.storage_suspend_requested.load()) {
        runtime.continuation = Runtime::Continuation::None;
        return runtime.poll_storage_pause(now_ms);
    }
    if (runtime.storage_pause_started) {
        runtime.settled = false;
        // Drop notifications captured before the host's edits. Discovery and
        // loading now establish the new card contents, not saved RAM cursors.
        if (!runtime.lock(0)) return false;
        const bool clean_listing = runtime.returned_unchanged.load() && !runtime.pending_source_change_count &&
            !runtime.pending_removals.owners && !runtime.capture_pending && !runtime.pending_session_ended.pending;
        runtime.pending_capture = {};
        runtime.capture_pending = false;
        runtime.pending_session_ended = {};
        runtime.pending_source_change_count = 0;
        runtime.unlock();
        runtime.catalog_refresh.resume_media(clean_listing);
        runtime.oximetry_archive.returned_media(runtime.returned_unchanged.load());
        runtime.storage_pause_started = false;
        runtime.storage_paused.store(false);
        runtime.catalog_load_pending = true;
        runtime.reconcile_deadline_initialized = true;
        runtime.schedule_reconcile(now_ms, false);
    }

    if (!wake_inputs_.load() && !runtime.pending_inputs &&
        !(runtime.reconcile_pending && !runtime.rebuild_started && deadline_due(now_ms, runtime.reconcile_due_ms))) {
        const auto owner = runtime.continuation;
        if (owner == Runtime::Continuation::None && runtime.settled) {
            const auto space = runtime.storage_status->space_snapshot();
            if (space.known && space.free_bytes >= StorageSpacePolicy::ReclaimTarget) return false;
        }

        if (owner != Runtime::Continuation::None &&
            now_ms - runtime.last_full_ms < AC_REPORT_TASK_FULL_PASS_MS) {
            if (runtime.waiting_owner == owner && runtime.waiting_ticket.valid() &&
                storage_revision_.load() == runtime.waiting_revision) return false;

            bool progress = false;
            const bool needs_full = runtime.poll_engine(now_ms, record_budget, progress) ||
                                    !runtime.engine.building_signals();
            if (needs_full) {
                runtime.continuation = Runtime::Continuation::None;
                // Consume this publication before the next full pass can start another job.
                runtime.observe_engine(now_ms);
                runtime.status_pending = true;
            }
            return progress || needs_full;
        }
    }

    runtime.last_full_ms = now_ms;
    runtime.pending_inputs |= wake_inputs_.exchange(0);
    const bool input_changed = runtime.pending_inputs != 0;
    runtime.settled = false;

    runtime.continuation = Runtime::Continuation::None;
    bool worked = runtime.apply_pending_refresh_inputs(now_ms);
    worked = runtime.apply_pending_source_changes(now_ms) || worked;
    if (!runtime.reconcile_deadline_initialized) {
        runtime.reconcile_pending = true;
        runtime.reconcile_due_ms = now_ms + CATALOG_RECONCILE_IDLE_MS;
        runtime.reconcile_deadline_initialized = true;
        worked = true;
    }
    worked = runtime.apply_pending_activity() || worked;
    if (runtime.store_purpose == CatalogStorePurpose::StageCleanup &&
        !runtime.catalog_store.staging() && runtime.post_therapy_settle_pending()) {
        runtime.catalog_store.cancel();
        runtime.store_purpose = CatalogStorePurpose::None;
    }
    if (runtime.activity.therapy_active || runtime.edf_finalization_pending.load() ||
        (runtime.catalog_store.installing() && runtime.local_background_work_blocked()) ||
        runtime.engine.catalog_update_required() ||
        (runtime.pending_refresh.valid() && runtime.pending_refresh.post_therapy && runtime.pending_refresh.target.valid()))
        worked = runtime.park_history_for_writer(now_ms) || worked;
    if (runtime.local_background_work_blocked()) runtime.oximetry_archive.pause_signals();

    if (runtime.staging_generation && !runtime.refresh_generation &&
        (runtime.rebuild_started ||
         !runtime.pending_refresh.valid() || runtime.pending_refresh.target.valid() ||
         runtime.pending_catalog_save ||
         static_cast<int32_t>(runtime.pending_refresh.generation -
                              runtime.staging_generation) > 0)) {
        runtime.discard_refresh_stage();
    }

    const bool summary_media_available = runtime.storage_status && runtime.storage_status->mounted();
    if ((oximetry_consumer_ || runtime.oximetry_requested.load()) && summary_media_available &&
        !runtime.activity.ota_install_active && !runtime.activity.realtime_stream_active &&
        !runtime.activity.therapy_active && !runtime.post_therapy_settle_pending()) {
        if (runtime.lock()) {
            const auto wanted = runtime.requested_oximetry_days;
            runtime.requested_oximetry_days = {1, 0, false};
            const auto request = runtime.oximetry_export_request;
            runtime.unlock();
            runtime.oximetry_archive.request_days(wanted);
            if (request) runtime.oximetry_archive.request_export(*request);
        }
        if (runtime.oximetry_archive.scan_pending() && runtime.oximetry_clock_catalog_ready &&
            !runtime.catalog_load_pending) {
            const auto before = runtime.oximetry_archive.catalog();
            const auto days = runtime.oximetry_archive.visible_days();
            const auto view = runtime.oximetry_archive.loaded_days();
            const auto revision = runtime.oximetry_archive.revision();
            worked = runtime.oximetry_archive.poll_indexed(now_ms, *this) || worked;
            const auto loaded = runtime.oximetry_archive.loaded_days();
            if (revision != runtime.oximetry_archive.revision() || before != runtime.oximetry_archive.catalog() ||
                days != runtime.oximetry_archive.visible_days() ||
                view.first != loaded.first || view.last != loaded.last || view.partial != loaded.partial)
                runtime.publish_state();
        }
        if (runtime.lock()) {
            if (!runtime.pending_oximetry_change.pending && runtime.oximetry_archive.originals_ready() &&
                runtime.oximetry_archive.devices()) {
                runtime.originals_dirty.store(false);
                if (runtime.oximetry_export_request)
                    runtime.oximetry_export_result = runtime.oximetry_archive.export_result(*runtime.oximetry_export_request);
            }
            runtime.unlock();
        }
    }
    if (runtime.summary_media_available && !summary_media_available) {
        runtime.saved_summary_checked = false;
        runtime.oximetry_clock_catalog_ready = false;
        runtime.oximetry_archive.reset();
        runtime.originals_dirty.store(true);
        runtime.forget_summary_media();
    }
    runtime.summary_media_available = summary_media_available;

    // Source preservation runs on this worker, never on RPC/main-loop dispatch.
    // Leave archive work pending during realtime, OTA and unavailable storage.
    if (summary_media_available &&
        !runtime.activity.therapy_active && !runtime.activity.realtime_stream_active &&
        !runtime.activity.ota_install_active) {
        auto &observation = runtime.archiving_summary;
        if (observation.device_serial.empty()) runtime.pending_summary.pop(observation);

        if (!observation.device_serial.empty()) {
            if (const char *blocked = runtime.summary_archive.blocked_reason(observation.device_serial)) {
                runtime.reject_summary(blocked);
                worked = true;
            }
        }

        bool failed = false;
        const auto &archive = runtime.summary_archive.status();
        if (!archive.active && (!runtime.summary_retry_attempt || deadline_due(now_ms, runtime.summary_retry_at))) {
            if (!observation.device_serial.empty())
                failed = !runtime.summary_archive.start(observation);
            else if (runtime.summary_retry_attempt && archive.committed)
                failed = !runtime.summary_archive.resume_index();
        }

        const bool archive_active = archive.active;
        const bool was_committed = archive.committed;
        worked = runtime.summary_archive.poll() || worked;
        if (!was_committed && archive.committed) {
            observation = {};
            runtime.summary_retry_attempt = 0;
        }
        if (archive_active && !archive.active) {
            failed = archive.error[0] && archive.failure == SummaryArchiveFailure::Retryable;
            if (!failed) runtime.summary_retry_attempt = 0;
            if (archive.error[0] && !failed && !archive.committed)
                runtime.reject_summary(archive.error);
#ifdef ARDUINO
            char from[32] = "--";
            format_utc_iso8601_ms(archive.from_ms, from, sizeof(from));

            Log::logf(CAT_REPORT, archive.error[0] ? LOG_WARN : LOG_INFO,
                      "Summary archive reason=%s from=%s segment=%lu sequence=%llu records=%u "
                      "new=%u changed=%u recovery=%s error=%s",
                      summary_fetch_reason_name(archive.reason), from,
                      static_cast<unsigned long>(archive.segment),
                      static_cast<unsigned long long>(archive.sequence),
                      static_cast<unsigned>(archive.records),
                      static_cast<unsigned>(archive.new_records),
                      static_cast<unsigned>(archive.changed),
                      archive.recovery_reason[0] ? archive.recovery_reason : "--",
                      archive.error[0] ? archive.error : "--");
#endif
        }
        if (failed) {
            ++runtime.summary_archive_retries;
            runtime.summary_retry_at = now_ms + retry_delay(runtime.summary_retry_attempt);
            advance_retry(runtime.summary_retry_attempt);
            worked = true;
        }
    }

    // A committed repair journal owns report files across reboot. No catalog
    // refresh, build, or cleanup may run between its individual publications.
    if (runtime.date_repair.active() || (runtime.date_repair.status().durable &&
        runtime.date_repair.status().state == ReportDateRepairState::Failed)) {
        worked = runtime.generation_cleanup.poll(false, now_ms) || worked;
        worked = runtime.date_repair.poll(
            runtime.date_repair_wait_reason() == ReportTaskWaitReason::None) || worked;
        runtime.publish_status();
        return worked;
    }
    if (runtime.date_repair.status().state == ReportDateRepairState::Complete &&
        !runtime.date_repair_observed) {
        if (!runtime.lock(0)) return worked;
        runtime.clear_period_cache();
        runtime.unlock();

        runtime.date_repair_observed = true;
        runtime.date_preview_generation = 0;
        runtime.date_preview_store.reset();
        runtime.invalidate_month_index();
        runtime.schedule_reconcile(now_ms, false);
    }
    // Recover old date-repair journals before moving paths they may reference.
    // No report reader or writer may interpret an unfinished move as missing data.
    if (!runtime.catalog_store.layout_ready()) {
        if (summary_media_available) {
            if (!runtime.index_mounted) {
                worked = runtime.poll_index_start(now_ms) || worked;
            } else if (runtime.catalog_store.active()) {
                worked = runtime.catalog_store.poll(
                    !runtime.activity.therapy_active &&
                    !runtime.activity.ota_install_active) || worked;
                if (runtime.catalog_store.status().state == NightCatalogStoreState::Error) {
                    runtime.catalog_store_retry_at_ms =
                        now_ms + retry_delay(runtime.catalog_store_retry_attempt);
                    advance_retry(runtime.catalog_store_retry_attempt);
                    runtime.record_failure("layout", runtime.catalog_store.status().error, {},
                        deadline_remaining(now_ms, runtime.catalog_store_retry_at_ms));
                } else if (runtime.catalog_store.layout_ready()) {
                    const bool retried = runtime.layout_retry_at_ms != 0;
                    const auto issues = runtime.catalog_store.layout_issues();
                    runtime.layout_retry_at_ms = issues && issues->retryable
                        ? now_ms + CATALOG_RECONCILE_IDLE_MS : 0;
                    runtime.catalog_store_retry_at_ms = 0;
                    runtime.catalog_store_retry_attempt = 0;
                    runtime.generation_cleanup.publish_layout(
                        issues);
                    if (retried && runtime.catalog) {
                        runtime.store_catalog_load_pending = true;
                        runtime.reset_background_pass();
                        runtime.schedule_reconcile(now_ms, false);
                    }
                    if (runtime.pending_refresh.valid() &&
                        runtime.layout_blocks_refresh(runtime.pending_refresh.target)) {
                        runtime.record_failure("refresh_catalog", "report_layout_night_blocked",
                                               runtime.pending_refresh.target.sleep_day);
                        runtime.pending_refresh.clear();
                    }
                    runtime.publish_state();
                }
            } else if (deadline_due(now_ms, runtime.catalog_store_retry_at_ms)) {
                worked = runtime.catalog_store.prepare_layout(CATALOG_STORE_GENERATION) ==
                    OperationAdmission::Accepted || worked;
            }
        }
        runtime.publish_status();
        return worked;
    }

    worked = runtime.apply_capture_session() || worked;
    const bool startup_allowed = runtime.startup_idle_allowed(now_ms);
    const bool local_blocked = runtime.local_background_work_blocked();
    const bool catalog_load_allowed = !runtime.activity.ota_install_active &&
        (!runtime.activity.manual_update_check_active || runtime.activity.foreground_report_demand);

    if (catalog_load_allowed) worked = runtime.poll_requested_month(now_ms) || worked;
    if (runtime.catalog_load_pending && runtime.store_purpose == CatalogStorePurpose::None) {
        if (catalog_load_allowed && summary_media_available) {
            worked = runtime.poll_index_start(now_ms) || worked;
            if (runtime.indexed_dates(false) && !runtime.device_work_blocks_reports()) {
                ReportTaskCommand command;
                if (runtime.pop(command, true)) {
                    runtime.admit_night_command(command);
                    worked = true;
                }
                worked = runtime.engine.poll(now_ms, 1) || worked;
                worked = runtime.observe_engine(now_ms) || worked;
            }
        }
        runtime.publish_status();
        return worked;
    }

    if (runtime.layout_retry_at_ms && deadline_due(now_ms, runtime.layout_retry_at_ms) &&
        startup_allowed && !local_blocked && runtime.catalog_storage_ready() &&
        runtime.store_purpose == CatalogStorePurpose::None &&
        !runtime.pending_catalog_save && !runtime.catalog_store.active() &&
        !runtime.catalog_store.staging() && !runtime.refresh_generation &&
        !runtime.catalog_refresh.active() && !runtime.store_catalog_loader.status().active() &&
        !runtime.capture_sources.active() && !runtime.summary_acquisition.active() &&
        !runtime.rebuild_started &&
        !runtime.generation_cleanup.deleting()) {
        if (runtime.engine.idle() &&
            runtime.catalog_store.prepare_layout(CATALOG_STORE_GENERATION) ==
                OperationAdmission::Accepted) {
            runtime.publish_status();
            return true;
        }
    }

    ReportTaskCommand command;
    if (runtime.pop(command)) {
        if (command.kind == ReportTaskCommandKind::PreviewDates ||
            command.kind == ReportTaskCommandKind::RepairDates) {
            const bool apply = command.kind == ReportTaskCommandKind::RepairDates;
            const auto issues = runtime.catalog_store.layout_issues();
            const bool blocked = issues && !issues->days.empty();
            const bool accepted = !blocked && (apply
                ? runtime.date_preview_generation && runtime.date_preview_generation == runtime.catalog_generation &&
                  runtime.date_preview_store.lock() == runtime.store_catalog && runtime.date_repair.apply()
                : runtime.date_repair.start_months(runtime.store_catalog));

            runtime.date_repair_request_generation = command.generation;
            runtime.date_repair_request_rejected = !accepted;

            if (accepted && !apply) {
                runtime.date_preview_generation = runtime.catalog_generation;
                runtime.date_preview_store = runtime.store_catalog;
            }
            if (accepted && apply) runtime.date_repair_observed = false;
            if (!accepted) runtime.record_failure("repair_dates", blocked
                ? "report_layout_night_blocked" : "date_repair_not_ready", {});
            runtime.publish_status();
            return true;
        } else if (command.kind == ReportTaskCommandKind::Period) {
            runtime.start_period(runtime.published_state());
        } else if (command.kind == ReportTaskCommandKind::Rebuild) {
            runtime.rebuild_started = true;
            runtime.rebuild_sources_ready = false;
            runtime.rebuild_previous_sources.reset();
            (void)runtime.engine.cancel_background();
        } else {
            runtime.admit_night_command(command);
        }
        worked = true;
    }

    if (runtime.catalog_store.active()) {
        worked = runtime.catalog_store.poll() || worked;
    }
    if (runtime.store_purpose != CatalogStorePurpose::None &&
        !runtime.catalog_store.active()) {
        const NightCatalogStoreStatus status =
            runtime.catalog_store.status();
        if (status.state == NightCatalogStoreState::Ready ||
            status.state == NightCatalogStoreState::Error) {
            const CatalogStorePurpose completed = runtime.store_purpose;
            runtime.store_purpose = CatalogStorePurpose::None;
            if (completed == CatalogStorePurpose::StageCleanup ||
                completed == CatalogStorePurpose::StageNight ||
                completed == CatalogStorePurpose::Install) {
                if (completed == CatalogStorePurpose::StageCleanup &&
                    !runtime.catalog_store.staging() &&
                    !runtime.staging_generation) {
                    // Deferred scratch cleanup is best effort. Keep its pending
                    // flag so an idle pass can retry after storage resumes.
                } else if (status.state == NightCatalogStoreState::Error) {
                    if (runtime.refresh_generation != 0) {
                        copy_cstr(runtime.refresh_stage_error, sizeof(runtime.refresh_stage_error),
                                  status.error);
                        runtime.catalog_refresh.cancel();
                    } else {
                        runtime.catalog_refresh_retry_at_ms =
                            now_ms + retry_delay(runtime.catalog_refresh_retry_attempt);
                        advance_retry(runtime.catalog_refresh_retry_attempt);
                        runtime.record_failure("stage_catalog", status.error, {},
                            deadline_remaining(now_ms, runtime.catalog_refresh_retry_at_ms));
                        copy_cstr(runtime.catalog_refresh_error,
                                  sizeof(runtime.catalog_refresh_error), status.error);
                        runtime.discard_refresh_stage();
                    }
                } else if (completed == CatalogStorePurpose::StageNight) {
                    (void)runtime.catalog_refresh.accept_night();
                } else if (completed == CatalogStorePurpose::Install) {
                    runtime.catalog_refresh.release_discovery();
                    runtime.refresh_install_complete = true;
                }
            } else if (completed == CatalogStorePurpose::RebuildLoad) {
                auto loaded = runtime.catalog_store.take_snapshot();
                const auto *prior = runtime.catalog
                    ? runtime.catalog->find(runtime.rebuild_previous_index.sleep_day) : nullptr;
                if (status.state != NightCatalogStoreState::Ready) {
                    runtime.fail_rebuild(status.error);
                } else if (!loaded) {
                    runtime.fail_rebuild("report_sources_load_failed");
                } else if (!prior || prior->source_revision !=
                               runtime.rebuild_previous_index.source_revision ||
                           prior->source_flags != runtime.rebuild_previous_flags) {
                    runtime.fail_rebuild("report_sources_index_changed");
                } else {
                    runtime.rebuild_previous_sources = std::move(loaded);
                }
            } else if (completed == CatalogStorePurpose::SourceUpdate) {
                const auto replacement = std::move(runtime.pending_source_update);
                const SleepDayId day = replacement->record(0)->sleep_day;
                const auto *prior = runtime.catalog ? runtime.catalog->find(day) : nullptr;
#ifdef ARDUINO
                const SourceRevision prior_revision = prior ? prior->source_revision : SourceRevision{};
#endif
                if (status.state == NightCatalogStoreState::Ready) {
                    runtime.record_durable_catalog_generation(status.generation);
                    const auto saved = runtime.catalog_store.snapshot();
                    const auto *night = saved->find(day);
                    const auto summary = runtime.summary_acquisition.snapshot();
                    if (summary && prior) {
                        const auto repaired = NightCatalogSummarySnapshot::replace_night(
                            *summary, *replacement, prior->summary_identity);
                        if (repaired) {
                            runtime.summary_acquisition.seed(repaired);
                        } else {
                            runtime.record_failure(
                                "merge_summary", "report_summary_merge_failed", day);
                        }
                    }

                    if (night && runtime.post_therapy_build.sleep_day == day) {
                        runtime.post_therapy_build = ReportArtifactKey::result(
                            day, night->source_revision);
                    }
                    if (runtime.catalog_pages.present_days()) runtime.durable_scope = saved;
                    runtime.accept_catalog(saved, status.generation, false);
                } else if (runtime.engine.catalog_update_required() &&
                           runtime.engine.status().active_request.artifact.sleep_day == day) {
                    runtime.engine.catalog_update_failed(status.error);
                }
#ifdef ARDUINO
                char text[9] = "--";
                day.format_yyyymmdd(text, sizeof(text));
                const auto *updated = replacement->record(0);
                Log::logf(CAT_REPORT, status.state == NightCatalogStoreState::Ready
                              ? LOG_INFO : LOG_WARN,
                          "sources night=%s revision=%016llx->%016llx via=%s error=%s",
                          text,
                          static_cast<unsigned long long>(prior_revision.value()),
                          static_cast<unsigned long long>(
                              updated ? updated->source_revision.value() : 0),
                          runtime.source_update_from_rpc ? "rpc" : "local",
                          status.error[0] ? status.error : "--");
#endif
            } else if (status.state == NightCatalogStoreState::Ready) {
                runtime.record_durable_catalog_generation(status.generation);
                const bool saved_latest =
                    runtime.pending_catalog_save &&
                    runtime.pending_catalog_save_generation ==
                        runtime.catalog_store_save_generation &&
                    status.generation == runtime.catalog_store_save_generation;
                if (saved_latest) {
                    const bool source_change_saved =
                        runtime.pending_catalog_save_source_change;
                    const ReportSourceChange source_change =
                        runtime.pending_catalog_save_source;
                    runtime.pending_catalog_save.reset();
                    runtime.pending_catalog_save_generation = 0;
                    runtime.pending_catalog_save_post_therapy = false;
                    runtime.pending_catalog_save_source_change = false;
                    runtime.pending_catalog_save_source = {};
                    runtime.release_loaded_sources();
                    if (source_change_saved) {
                        runtime.clear_failures(source_change);
                        runtime.consume_source_change_coverage(source_change);
                        runtime.refresh_source_change_covered = {};
                        if (!runtime.catalog_pages.present_days()) runtime.reset_background_pass();
                    }
                }
                runtime.catalog_store_retry_at_ms = 0;
                runtime.catalog_store_retry_attempt = 0;
            } else {
                if (runtime.rebuild_sources_ready) runtime.fail_rebuild(status.error);
                runtime.catalog_store_retry_at_ms =
                    now_ms + retry_delay(runtime.catalog_store_retry_attempt);
                advance_retry(runtime.catalog_store_retry_attempt);
                runtime.record_failure("save_catalog", status.error,
                                       runtime.post_therapy_build.sleep_day,
                                       deadline_remaining(now_ms, runtime.catalog_store_retry_at_ms));
            }
            worked = true;
        }
    }

    if (!runtime.local_background_work_blocked() &&
        runtime.store_purpose == CatalogStorePurpose::None &&
        !runtime.catalog_load_pending && !runtime.refresh_generation &&
        !runtime.post_therapy_settle_pending() &&
        runtime.catalog_store.cleanup_pending() &&
        !runtime.catalog_store.staging() &&
        runtime.catalog_store.status().state != NightCatalogStoreState::Error) {
        (void)runtime.catalog_store.poll();
        if (runtime.catalog_store.active()) {
            runtime.store_purpose = CatalogStorePurpose::StageCleanup;
        }
        worked = true;
    }

    worked = runtime.observe_capture_sources(now_ms) || worked;
    if (runtime.store_catalog_loader.status().active() &&
        (!runtime.engine.idle() ||
         runtime.post_therapy_build.valid())) {
        // Requested-night discovery reads only its night. Resume inventory later,
        // so a late full-catalog snapshot cannot overwrite its publication.
        runtime.store_catalog_loader.cancel();
        runtime.store_catalog_loader.reset();
        runtime.store_catalog_load_pending = true;
    }

    if (runtime.store_catalog_loader.status().active()) {
        worked = runtime.store_catalog_loader.poll() || worked;
    }
    worked = runtime.observe_store_catalog_load(now_ms) || worked;
    if (catalog_load_allowed && !runtime.catalog_load_pending) {
        worked = runtime.start_store_catalog_load(now_ms) || worked;
    }

    worked = runtime.materialize_due_reconcile(now_ms) || worked;
    worked = runtime.schedule_source_change_refresh(
        now_ms, local_blocked, startup_allowed) || worked;

    if (runtime.summary_acquisition.active()) {
        worked = runtime.summary_acquisition.poll() || worked;
        if (runtime.summary_acquisition.status().state == ReportSummaryAcquisitionState::Error) {
            runtime.record_failure("fetch_summary", runtime.summary_acquisition.status().error,
                                   runtime.pending_refresh.target.sleep_day);
        }
    }
    if (runtime.pending_refresh.valid() &&
        !runtime.layout_blocks_refresh(runtime.pending_refresh.target) &&
        !runtime.rebuild_started &&
        !runtime.pending_refresh.summary_attempted &&
        !runtime.summary_acquisition.active() &&
        !local_blocked && startup_allowed &&
        runtime.catalog_storage_ready() &&
        deadline_due(now_ms, runtime.pending_refresh.due_ms)) {
        if (!runtime.activity.as11_rpc_available ||
            !runtime.activity.supports_as11_spools) {
            runtime.pending_refresh.summary_attempted = true;
        } else {
            const OperationAdmission admitted =
                runtime.summary_acquisition.request(
                    runtime.pending_refresh.generation,
                    runtime.pending_refresh.post_therapy ? SummaryFetchReason::PostTherapy
                                                         : SummaryFetchReason::Catalog);
            if (admitted == OperationAdmission::Accepted) {
                runtime.pending_refresh.summary_attempted = true;
            } else if (admitted == OperationAdmission::Rejected) {
                runtime.pending_refresh.summary_attempted = true;
                runtime.record_failure("fetch_summary", "report_summary_request_rejected",
                                       runtime.pending_refresh.target.sleep_day);
            }
        }
        worked = true;
    }

    if (runtime.refresh_generation && runtime.staging_generation &&
        runtime.catalog_generation != runtime.refresh_base_generation &&
        !runtime.catalog_store.installing() && !runtime.refresh_install_complete) {
        copy_cstr(runtime.refresh_stage_error, sizeof(runtime.refresh_stage_error),
                  "night_catalog_refresh_base_changed");
        runtime.catalog_refresh.cancel();
        runtime.discard_refresh_stage();
    }

    const bool history_yields = runtime.full_discovery() && local_blocked;
    if (history_yields) {
        worked = runtime.catalog_refresh.drain_io() || worked;
    } else if (runtime.catalog_refresh.active() &&
        (!runtime.refresh_rollover || runtime.capture_storage_ready())) {
        const auto day = runtime.catalog_refresh.requested_scope_day();
        if (day.valid()) {
            bool pending = false;
            auto month = runtime.task_owner.month_snapshot(day, pending);
            if (!pending) {
                runtime.catalog_refresh.supply_month(std::move(month));
                worked = true;
            }
        } else {
            worked = runtime.catalog_refresh.poll() || worked;
        }
    }

    if (!history_yields && runtime.catalog_refresh.pending_night() && !runtime.catalog_refresh.requested_scope_day().valid() &&
        runtime.store_purpose == CatalogStorePurpose::None) {
        const auto admitted = runtime.catalog_refresh.stage_pending_night(runtime.catalog_store, runtime.empty_scope);
        if (admitted == OperationAdmission::Accepted) {
            runtime.store_purpose = CatalogStorePurpose::StageNight;
        } else if (admitted == OperationAdmission::Rejected) {
            copy_cstr(runtime.refresh_stage_error, sizeof(runtime.refresh_stage_error),
                      runtime.catalog_store.status().error);
            runtime.catalog_refresh.cancel();
        }
        worked = true;
    }

    if (!history_yields && runtime.refresh_generation != 0 &&
        !runtime.catalog_refresh.active() &&
        runtime.store_purpose != CatalogStorePurpose::Install) {
        NightCatalogRefreshStatus status =
            runtime.catalog_refresh.status();
        if (runtime.refresh_stage_error[0]) {
            status.state = NightCatalogRefreshState::Error;
            status.retryable = true;
            copy_cstr(status.error, sizeof(status.error), runtime.refresh_stage_error);
        }

        if (status.state == NightCatalogRefreshState::Ready ||
            status.state == NightCatalogRefreshState::NoCompleteRecords ||
            status.state == NightCatalogRefreshState::Error) {
            if (!runtime.refresh_candidate) {
                runtime.refresh_candidate = runtime.catalog_refresh.take_snapshot();
            }
            auto refreshed_catalog = runtime.refresh_candidate;
            const auto target_day = runtime.refresh_target.sleep_day;
            const auto indexed = runtime.task_owner.indexed_days_snapshot();
            const bool monthly_target = target_day.valid() && indexed;
            const bool monthly_install = runtime.refresh_install_complete && indexed;

            if (status.state == NightCatalogRefreshState::Ready &&
                runtime.staging_generation && !runtime.refresh_install_complete) {
                const auto admitted = runtime.catalog_store.request_install(runtime.refresh_generation,
                    runtime.full_discovery() ? runtime.catalog_refresh.completed_month_groups() : nullptr);
                if (admitted == OperationAdmission::Accepted) {
                    runtime.store_purpose = CatalogStorePurpose::Install;
                } else if (admitted == OperationAdmission::Rejected) {
                    copy_cstr(runtime.refresh_stage_error, sizeof(runtime.refresh_stage_error),
                              runtime.catalog_store.status().error);
                }
                return true;
            }

            std::shared_ptr<const NightCatalog> post_therapy_page;
            SleepDayId post_therapy_day = target_day;
            if (monthly_install && runtime.refresh_post_therapy && status.state == NightCatalogRefreshState::Ready) {
                post_therapy_day = indexed->nearest(INT32_MAX, false);
                bool pending = false;
                if (post_therapy_day.valid()) post_therapy_page = runtime.task_owner.month_snapshot(post_therapy_day, pending);
                if (pending) return worked;
            }

            const char *rebuild_error = nullptr;
            if (runtime.refresh_rebuild) {
                const bool str_warning =
                    strcmp(status.warning, "night_catalog_str_read_failed") == 0 ||
                    strcmp(status.warning, "night_catalog_str_layout_invalid") == 0;
                rebuild_error = status.state == NightCatalogRefreshState::NoCompleteRecords
                    ? "night_catalog_no_complete_records"
                    : status.error[0] ? status.error : status.warning[0] && !str_warning
                    ? status.warning : runtime.rebuild_source_error(*refreshed_catalog);

                if (!rebuild_error && !monthly_target) {
                    refreshed_catalog = NightCatalogBuilder::upsert_night(
                        *runtime.catalog, *refreshed_catalog, runtime.refresh_target.sleep_day);
                    if (!refreshed_catalog) rebuild_error = "report_rebuild_alloc_failed";
                }
            }

            if (monthly_target && !rebuild_error && status.state == NightCatalogRefreshState::Ready) {
                bool pending = false;
                const auto month = runtime.task_owner.month_snapshot(target_day, pending);
                if (pending) return worked;

                auto base = runtime.empty_scope;
                if (indexed->contains(target_day)) {
                    base = month ? NightCatalogBuilder::select_night(*month, target_day) : nullptr;
                }
                if (refreshed_catalog && refreshed_catalog->size() != 1) {
                    refreshed_catalog = NightCatalogBuilder::select_night(*refreshed_catalog, target_day);
                }

                if (base && refreshed_catalog && refreshed_catalog->find(target_day)) {
                    runtime.durable_scope = base;
                } else {
                    status.state = NightCatalogRefreshState::Error;
                    status.retryable = true;
                    copy_cstr(status.error, sizeof(status.error), "night_catalog_refresh_scope_unavailable");
                    if (runtime.refresh_rebuild) rebuild_error = status.error;
                }
            }
            if (runtime.refresh_rebuild) runtime.rebuild_previous_sources.reset();

            if (rebuild_error) {
                runtime.fail_rebuild(rebuild_error);
            } else if (status.state == NightCatalogRefreshState::NoCompleteRecords) {
                if (runtime.refresh_rollover) {
                    runtime.rollover_session = {};
                    runtime.rollover_sources_ready = false;
                }
#ifdef ARDUINO
                char day[9] = {};
                runtime.refresh_target.sleep_day.format_yyyymmdd(day, sizeof(day));
                Log::logf(CAT_REPORT, LOG_INFO,
                          "refresh skipped night=%s reason=no_complete_records\n", day);
#endif

                if (runtime.refresh_source_change) {
                    runtime.consume_source_change_coverage(
                        runtime.refresh_source_change_covered);
                }
                runtime.catalog_refresh_retry_at_ms = 0;
                runtime.catalog_refresh_retry_attempt = 0;
                runtime.catalog_refresh_error[0] = '\0';
            } else if (status.state == NightCatalogRefreshState::Ready) {
                if (runtime.refresh_rollover) runtime.rollover_sources_ready = true;
#ifdef ARDUINO
                if (status.warning[0]) {
                    Log::logf(CAT_REPORT, LOG_WARN,
                              "catalog refreshed warning=%s preserved_nights=%lu\n",
                              status.warning, static_cast<unsigned long>(status.preserved_nights));
                }
#endif
                if (!monthly_target && !monthly_install) {
                    runtime.accept_catalog(refreshed_catalog, runtime.refresh_generation,
                        !runtime.refresh_rollover && (!runtime.refresh_target.valid() ||
                        runtime.store_catalog_load_pending || runtime.store_catalog_loader.status().active()));
                }
                if (runtime.refresh_install_complete && !runtime.refresh_source_change)
                    runtime.saved_summary_checked = true;
                if (monthly_install && !target_day.valid()) {
                    runtime.mount_work_reviewed = true;
                    runtime.idle_bound = INT32_MAX;
                    if (fallback_cleanup_) fallback_cleanup_(*this);
                }
                if (!runtime.refresh_install_complete) {
                    runtime.pending_catalog_save = refreshed_catalog;
                    runtime.pending_catalog_save_generation = monthly_target
                        ? runtime.refresh_generation : runtime.catalog_generation;
                    runtime.pending_catalog_save_post_therapy =
                        runtime.pending_catalog_save_post_therapy || runtime.refresh_post_therapy;
                }

                if (runtime.refresh_post_therapy) {
                    const auto &scope = monthly_install ? post_therapy_page : refreshed_catalog;
                    const auto *night = !scope ? nullptr : post_therapy_day.valid()
                        ? scope->find(post_therapy_day) : scope->record(0);
                    runtime.post_therapy_build =
                        night && (night->local_source_available() || (post_therapy_day.valid() && night->session_count))
                        ? ReportArtifactKey::result(
                              night->sleep_day, night->source_revision)
                        : ReportArtifactKey{};
                }

                if (runtime.refresh_source_change) {
                    if (runtime.refresh_install_complete) {
                        runtime.clear_failures(runtime.refresh_source_change_covered);
                        runtime.consume_source_change_coverage(runtime.refresh_source_change_covered);
                        runtime.refresh_source_change_covered = {};
                        if (!runtime.catalog_pages.present_days()) runtime.reset_background_pass();
                    } else {
                        runtime.pending_catalog_save_source_change = true;
                        runtime.pending_catalog_save_source = runtime.refresh_source_change_covered;
                    }
                }

                runtime.refresh_conflict_attempt = 0;
                runtime.catalog_refresh_retry_at_ms = 0;
                runtime.catalog_refresh_retry_attempt = 0;
                runtime.catalog_refresh_error[0] = '\0';
                if (runtime.refresh_rebuild) runtime.rebuild_sources_ready = true;
            } else if (runtime.refresh_rollover) {
                if (status.retryable) {
                    runtime.capture_retry_at_ms = now_ms + CATALOG_RETRY_MAX_MS;
                    runtime.catalog_refresh_retry_at_ms = runtime.capture_retry_at_ms;
                } else {
                    runtime.rollover_session = {};
                    runtime.rollover_sources_ready = false;
                    runtime.catalog_refresh_retry_at_ms = 0;
                }
            } else if (status.retryable) {
                if (!runtime.pending_refresh.valid()) {
                    runtime.pending_refresh.generation =
                        runtime.refresh_generation;
                    runtime.pending_refresh.due_ms = 0;
                    runtime.pending_refresh.current_offset_valid =
                        runtime.refresh_offset_valid;
                    runtime.pending_refresh.current_offset_minutes =
                        runtime.refresh_offset_minutes;
                    runtime.pending_refresh.target = runtime.refresh_target;
                    runtime.pending_refresh.summary_attempted = true;
                    runtime.pending_refresh.post_therapy =
                        runtime.refresh_post_therapy;
                    runtime.pending_refresh.source_change =
                        runtime.refresh_source_change;
                } else {
                    runtime.pending_refresh.post_therapy =
                        runtime.pending_refresh.post_therapy ||
                        runtime.refresh_post_therapy;
                    runtime.pending_refresh.source_change =
                        runtime.pending_refresh.source_change ||
                        runtime.refresh_source_change;
                }
                runtime.catalog_refresh_retry_at_ms =
                    now_ms + retry_delay(
                                 runtime.catalog_refresh_retry_attempt);
                advance_retry(runtime.catalog_refresh_retry_attempt);
                if (strcmp(status.error, "night_catalog_refresh_base_changed") == 0) {
                    runtime.pending_refresh.generation = runtime.next_catalog_generation();
                    ++runtime.refresh_conflict_attempt;
                    if (runtime.refresh_conflict_attempt >= 3) {
                        runtime.catalog_refresh_retry_at_ms = now_ms + CATALOG_RECONCILE_IDLE_MS;
                        runtime.refresh_conflict_attempt = 0;
                    }
                }
            } else if (status.scan_rejected) {
                if (runtime.refresh_source_change) {
                    runtime.consume_source_change_coverage(runtime.refresh_source_change_covered);
                    runtime.refresh_source_change_covered = {};
                }
                runtime.catalog_refresh_retry_at_ms = 0;
                runtime.catalog_refresh_retry_attempt = 0;
            } else if (runtime.refresh_source_change) {
                if (!runtime.pending_refresh.valid()) {
                    runtime.pending_refresh.generation = runtime.refresh_generation;
                    runtime.pending_refresh.due_ms =
                        now_ms + CATALOG_RETRY_MAX_MS;
                    runtime.pending_refresh.current_offset_valid =
                        runtime.refresh_offset_valid;
                    runtime.pending_refresh.current_offset_minutes =
                        runtime.refresh_offset_minutes;
                    runtime.pending_refresh.summary_attempted = true;
                    runtime.pending_refresh.source_change = true;
                    runtime.pending_refresh.target = runtime.refresh_target;
                }
                runtime.catalog_refresh_retry_at_ms =
                    now_ms + CATALOG_RETRY_MAX_MS;
            } else {
                if (runtime.refresh_post_therapy ||
                    runtime.refresh_target.valid()) {
                    runtime.schedule_reconcile(
                        now_ms,
                        true,
                        false);
                }
            }

            if (!runtime.refresh_rebuild && status.state == NightCatalogRefreshState::Error) {
                runtime.record_failure("refresh_catalog", status.error,
                                       runtime.refresh_target.sleep_day,
                                       deadline_remaining(now_ms, runtime.catalog_refresh_retry_at_ms),
                                       strcmp(status.error, "night_catalog_refresh_base_changed") == 0 ||
                                       strcmp(runtime.catalog_refresh_error, status.error) != 0);
                copy_cstr(runtime.catalog_refresh_error,
                          sizeof(runtime.catalog_refresh_error), status.error);
            }

            runtime.discard_refresh_stage();
            runtime.refresh_candidate.reset();
            runtime.refresh_stage_error[0] = '\0';
            runtime.refresh_install_complete = false;
            runtime.refresh_generation = 0;
            runtime.refresh_rebuild = false;
            runtime.refresh_target = {};
            runtime.refresh_post_therapy = false;
            runtime.refresh_source_change = false;
            runtime.refresh_rollover = false;
            worked = true;
        }
    }

    const bool full_refresh_idle = runtime.engine.idle();

    if (runtime.pending_refresh.valid() &&
        !runtime.rebuild_started &&
        runtime.pending_refresh.summary_attempted &&
        (runtime.pending_refresh.target.valid() || runtime.pending_refresh.source_change ||
         !runtime.summary_archive.status().active) &&
        !runtime.layout_blocks_refresh(runtime.pending_refresh.target) &&
        (runtime.pending_refresh.target.valid() || full_refresh_idle) &&
        runtime.store_purpose == CatalogStorePurpose::None &&
        !runtime.pending_catalog_save &&
        !runtime.summary_acquisition.active() &&
        !runtime.catalog_refresh.active() &&
        runtime.refresh_generation == 0 &&
        !runtime.catalog_load_pending && !local_blocked &&
        startup_allowed &&
        runtime.catalog_storage_ready() &&
        deadline_due(now_ms, runtime.pending_refresh.due_ms) &&
        deadline_due(now_ms, runtime.catalog_refresh_retry_at_ms)) {
        const auto indexed = runtime.task_owner.indexed_days_snapshot();
        if (!runtime.pending_refresh.target.valid() && !indexed) return worked;

        if (!runtime.pending_refresh.target.valid() && runtime.staging_generation &&
            static_cast<int32_t>(runtime.staging_generation - runtime.catalog_generation) <= 0) {
            runtime.discard_refresh_stage();
        }

        if (!runtime.pending_refresh.target.valid() && !runtime.staging_generation) {
            uint32_t generation = runtime.pending_refresh.generation;
            if (static_cast<int32_t>(generation - runtime.catalog_generation) <= 0) {
                generation = runtime.next_catalog_generation();
            }

            if (runtime.catalog_store.staging_parked()) {
                const auto summary = runtime.summary_acquisition.snapshot();
                const auto status = runtime.summary_acquisition.status();
                const bool fresh = status.state == ReportSummaryAcquisitionState::Ready &&
                    status.generation == runtime.pending_refresh.generation;
                if (!runtime.pending_refresh.source_change && runtime.catalog_refresh.history_matches(
                        summary, fresh, runtime.pending_refresh.current_offset_valid,
                        runtime.pending_refresh.current_offset_minutes, &runtime.catalog_store)) {
                    if (!runtime.catalog_store.resume_staging(generation)) return worked;
                    runtime.staging_generation = generation;
                    runtime.resuming_history = true;
                    return true;
                }
                runtime.forget_history_checkpoint();
            }
            const auto admitted = runtime.catalog_store.begin_staging(generation);
            if (admitted == OperationAdmission::Accepted) {
                runtime.staging_generation = generation;
                runtime.store_purpose = CatalogStorePurpose::StageCleanup;
            } else if (admitted == OperationAdmission::Rejected) {
                runtime.catalog_refresh_retry_at_ms = now_ms + retry_delay(runtime.catalog_refresh_retry_attempt);
                advance_retry(runtime.catalog_refresh_retry_attempt);
                runtime.record_failure("stage_catalog", runtime.catalog_store.status().error, {},
                    deadline_remaining(now_ms, runtime.catalog_refresh_retry_at_ms));
                copy_cstr(runtime.catalog_refresh_error,
                          sizeof(runtime.catalog_refresh_error),
                          runtime.catalog_store.status().error);
            }
            return true;
        }

        const auto target_day = runtime.pending_refresh.target.sleep_day;
        auto previous = target_day.valid() ? runtime.catalog : nullptr;
        if (target_day.valid() && indexed) {
            if (!runtime.select_work_scope(target_day)) return worked;

            previous = indexed->contains(target_day)
                ? NightCatalogBuilder::select_night(*runtime.catalog, target_day) : runtime.empty_scope;
            if (!previous) {
                runtime.catalog_refresh_retry_at_ms = now_ms + retry_delay(runtime.catalog_refresh_retry_attempt);
                advance_retry(runtime.catalog_refresh_retry_attempt);
                runtime.record_failure("refresh_catalog", "night_catalog_refresh_scope_unavailable", target_day,
                    deadline_remaining(now_ms, runtime.catalog_refresh_retry_at_ms));
                return true;
            }
        }

        std::shared_ptr<const NightCatalogSummarySnapshot> summary =
            runtime.pending_refresh.source_change || target_day.valid()
                ? nullptr : runtime.summary_acquisition.snapshot();
        const bool fresh_summary = summary &&
            runtime.summary_acquisition.status().state ==
                ReportSummaryAcquisitionState::Ready &&
            runtime.summary_acquisition.status().generation ==
                runtime.pending_refresh.generation;

        std::shared_ptr<const LargeByteBuffer> queued_session_summary;
        if (target_day.valid() && runtime.pending_refresh.post_therapy) {
            queued_session_summary = runtime.pending_summary.newest_session_payload();
            if (!queued_session_summary && runtime.archiving_summary.reason == SummaryFetchReason::PostTherapy)
                queued_session_summary = runtime.archiving_summary.payload;
        }

        // Keep the Summary request identity when renewing a queued publication.
        const uint32_t refresh_generation = runtime.staging_generation
            ? runtime.staging_generation : runtime.pending_refresh.generation;
        const OperationAdmission admitted =
            runtime.catalog_refresh.request_refresh(
                summary,
                runtime.pending_refresh.current_offset_valid,
                runtime.pending_refresh.current_offset_minutes,
                refresh_generation,
                previous,
                runtime.pending_refresh.target,
                runtime.catalog_store.layout_issues(),
                !target_day.valid() || runtime.pending_refresh.post_therapy ? &runtime.summary_archive : nullptr,
                !runtime.saved_summary_checked && !runtime.pending_refresh.source_change,
                target_day.valid() ? nullptr : indexed, fresh_summary, runtime.resuming_history,
                std::move(queued_session_summary), runtime.index_mounted ? &runtime.catalog_pages : nullptr);
        if (admitted == OperationAdmission::Accepted) {
            runtime.resuming_history = false;
            runtime.refresh_base_generation = runtime.catalog_generation;
            if (runtime.pending_refresh.post_therapy) {
                ReportSourceChange covered;
                const SleepDayId day = runtime.pending_refresh.target.sleep_day;
                for (size_t i = 0; i < runtime.source_change_count; ++i) {
                    const auto &change = runtime.source_changes[i];
                    if (!day.valid()) {
                        covered.merge(change);
                    } else if (!(day < change.first_day) && !(change.last_day < day)) {
                        covered.merge({day, day, change.revision});
                    }
                }
                if (covered.valid()) {
                    runtime.pending_refresh.source_change = true;
                    runtime.refresh_source_change_covered = covered;
                }
            }

            runtime.refresh_generation = refresh_generation;
            runtime.refresh_offset_valid =
                runtime.pending_refresh.current_offset_valid;
            runtime.refresh_offset_minutes =
                runtime.pending_refresh.current_offset_minutes;
            runtime.refresh_target = runtime.pending_refresh.target;
            runtime.refresh_post_therapy =
                runtime.pending_refresh.post_therapy;
            runtime.refresh_source_change =
                runtime.pending_refresh.source_change;
            runtime.pending_refresh.clear();
            runtime.catalog_refresh_retry_at_ms = 0;
        } else if (admitted == OperationAdmission::Rejected) {
            runtime.catalog_refresh_retry_at_ms =
                now_ms + retry_delay(runtime.catalog_refresh_retry_attempt);
            advance_retry(runtime.catalog_refresh_retry_attempt);
            runtime.record_failure("refresh_catalog", runtime.catalog_refresh.status().error,
                                   runtime.pending_refresh.target.sleep_day,
                                   deadline_remaining(now_ms, runtime.catalog_refresh_retry_at_ms));
            copy_cstr(runtime.catalog_refresh_error,
                      sizeof(runtime.catalog_refresh_error),
                      runtime.catalog_refresh.status().error);
        }
        worked = true;
    }

    worked = runtime.handle_source_update() || worked;

    if ((!local_blocked || runtime.engine.catalog_update_required() ||
         (runtime.capture_session.raw_segment_start_ms &&
                           runtime.capture_storage_ready())) &&
        runtime.pending_catalog_save &&
        !runtime.staging_generation &&
        runtime.store_purpose == CatalogStorePurpose::None &&
        deadline_due(now_ms, runtime.catalog_store_retry_at_ms)) {
        const OperationAdmission admitted =
            runtime.catalog_store.request_save(
                runtime.pending_catalog_save,
                runtime.pending_catalog_save_generation, {}, runtime.durable_scope);
        if (admitted == OperationAdmission::Accepted) {
            runtime.store_purpose = CatalogStorePurpose::Save;
            runtime.catalog_store_save_generation =
                runtime.pending_catalog_save_generation;
        } else if (admitted == OperationAdmission::Rejected) {
            runtime.catalog_store_retry_at_ms =
                now_ms + retry_delay(runtime.catalog_store_retry_attempt);
            advance_retry(runtime.catalog_store_retry_attempt);
            runtime.record_failure("save_catalog", runtime.catalog_store.status().error,
                                   runtime.post_therapy_build.sleep_day,
                                   deadline_remaining(now_ms, runtime.catalog_store_retry_at_ms));
        }
        worked = true;
    }

    if (runtime.spool_availability_probe.status().active()) {
        worked = runtime.spool_availability_probe.poll() || worked;
    }
    worked = runtime.observe_spool_probe(now_ms) || worked;

    const bool catalog_current = runtime.catalog &&
        !runtime.catalog_load_pending &&
        !runtime.pending_refresh.valid() &&
        runtime.refresh_generation == 0 &&
        !runtime.catalog_refresh.active() &&
        !runtime.summary_acquisition.active() &&
        !runtime.engine.catalog_update_required();

    if (runtime.oximetry_archive.tracks_pending() &&
        summary_media_available && !runtime.activity.ota_install_active &&
        !runtime.activity.realtime_stream_active) {
        const auto before = runtime.oximetry_archive.catalog();
        const bool idle = startup_allowed && !local_blocked && !runtime.activity.storage_low_space &&
            !runtime.rebuild_started && !runtime.capture_build.valid() && !runtime.post_therapy_build.valid() &&
            !runtime.generation_cleanup.deleting() &&
            runtime.engine.idle();
        worked = runtime.oximetry_archive.poll_signals(now_ms, idle) || worked;
        if (before != runtime.oximetry_archive.catalog()) runtime.publish_state();
    }

    if (runtime.activity.storage_low_space) {
        worked = runtime.poll_generation_cleanup(
            catalog_current, startup_allowed, now_ms) || worked;
    }
    const bool cleanup_first = runtime.activity.storage_low_space &&
        runtime.generation_cleanup.pending();

    if (catalog_current && !runtime.rebuild_started && !local_blocked && startup_allowed) {
        // Source preservation and report deferral release post-therapy exports;
        // they must not wait for the emergency tile reclamation pass.
        if (!runtime.activity.storage_low_space ||
            !runtime.generation_cleanup.pending_generations()) {
            worked = runtime.schedule_post_therapy_build() || worked;
        }
        if (!cleanup_first && runtime.store_purpose == CatalogStorePurpose::None &&
            !runtime.pending_catalog_save && !runtime.store_catalog_load_pending &&
            !runtime.store_catalog_loader.status().active()) {
            worked = runtime.start_spool_probe(now_ms) || worked;
            worked = runtime.schedule_background(now_ms) || worked;
        }
    }

    worked = runtime.schedule_capture(now_ms) || worked;

    bool internal_progress = false;

    if (!runtime.activity.storage_low_space) {
        worked = runtime.poll_generation_cleanup(
            catalog_current, startup_allowed, now_ms) || worked;
    }

    if (!runtime.generation_cleanup.deleting() &&
        (!runtime.activity.therapy_active || runtime.capture_storage_ready())) {
        worked = runtime.poll_engine(now_ms, record_budget, internal_progress) || worked;
    }
    if (!runtime.catalog_store.installing()) {
        SourceRevision loaded_revision;
        uint8_t loaded_flags = 0;
        if (auto loaded = runtime.engine.take_loaded_sources(loaded_revision, loaded_flags)) {
            worked = runtime.merge_loaded_sources(
                std::move(loaded), loaded_revision, loaded_flags) || worked;
        }
    }

    worked = runtime.observe_engine(now_ms) || worked;
    worked = runtime.advance_rebuild() || worked;
    if (runtime.period_running) {
        if (runtime.current_period.stale) runtime.start_period(runtime.published_state());

        const auto day = runtime.period_service.needed_month();
        if (day.valid()) {
            bool pending = false;
            const auto page = month_snapshot(day, pending, &runtime.period_month_read);
            if (page) runtime.period_service.supply_month(page);
            else if (!pending) runtime.period_service.fail_month(runtime.period_month_read.error);
        }
        worked = runtime.period_service.poll() || worked;
        if (!runtime.period_completed) runtime.period_completed = runtime.period_service.take_completed();

        if (runtime.period_completed && (runtime.current_period.monthly ||
            strcmp(runtime.period_completed->error, "report_store_metadata_changed") == 0)) {
            const auto state = runtime.published_state();
            if (state && (runtime.current_period.monthly != bool(state->indexed_days) ||
                runtime.current_period.inputs != state->period_inputs(runtime.period_key))) {
                runtime.start_period(state);
                worked = true;
            }
        }

        if (runtime.period_completed && runtime.lock(0)) {
            size_t index = Runtime::WebPeriodSlots;
            if (!runtime.period_key.latest_catalog) {
                for (index = 0; index < Runtime::WebPeriodSlots; ++index) {
                    const auto &cached = runtime.period_cache[index];
                    if (cached && cached->key == runtime.period_key) break;
                }
                if (index == Runtime::WebPeriodSlots) index = runtime.period_cache_cursor++ % Runtime::WebPeriodSlots;
            }
            auto *slot = &runtime.period_cache[index];
            runtime.period_windows[slot - runtime.period_cache].set(
                runtime.period_key, runtime.current_period.inputs, runtime.current_period.monthly,
                runtime.period_completed->summary.latest.day);
            *slot = runtime.period_completed;
            if (runtime.period_key.latest_catalog && !runtime.period_completed->error[0])
                runtime.publish_latest_success(runtime.period_completed);

            runtime.completion_serial = increment_generation(runtime.completion_serial);
            runtime.period_running = false;
            runtime.unlock();
            if (runtime.period_completed->error[0]) {
                runtime.record_failure("period", runtime.period_completed->error, runtime.period_key.end);
            }
            runtime.period_completed.reset();
            worked = true;
        }
    }
    if (worked || runtime.status_pending || input_changed ||
        runtime.published_operational.retry_in_ms) runtime.publish_status();

    if (runtime.presentation_pending) {
        // Retry failed presentation allocation on the worker's existing cadence.
        runtime.publish_state();
    }

    runtime.acknowledge_inputs(summary_media_available && !runtime.activity.ota_install_active &&
                               !runtime.activity.realtime_stream_active);
    runtime.continuation = runtime.next_continuation();
    if (worked || internal_progress) return true;
    runtime.settled = runtime.completed_pass();
    return false;
}

void ReportTask::notify_storage_completion() {
    if (!runtime_) return;
    storage_revision_.fetch_add(1);
    runtime_->notify_task();
}

void ReportTask::task_entry(void *context) {
    ReportTask *self = static_cast<ReportTask *>(context);
    if (self) self->run();
#ifdef ARDUINO
    vTaskDelete(nullptr);
#endif
}

void ReportTask::run() {
    if (!runtime_) return;

    runtime_->task_started = true;
    runtime_->publish_status();

#ifdef ARDUINO
    uint32_t batch_started_us = micros();
    size_t batch_steps = 0;

    for (;;) {
        const bool worked = step(
            millis(), AC_REPORT_FOREGROUND_RECORD_BUDGET);

        if (worked) {
            // Every step still observes activity and cancellation; bound the
            // batch between steps, without spinning when progress needs I/O.
            if (report_work_batch_can_continue(
                    ++batch_steps, micros() - batch_started_us)) {
                continue;
            }

            vTaskDelay(pdMS_TO_TICKS(AC_REPORT_TASK_WORK_TICK_MS));
        } else {
            uint32_t wait = AC_REPORT_TASK_IDLE_TICK_MS;
            if (!runtime_->settled || runtime_->storage_suspend_requested.load()) {
                if (runtime_->continuation != Runtime::Continuation::None) {
                    const uint32_t elapsed = millis() - runtime_->last_full_ms;
                    wait = elapsed < AC_REPORT_TASK_FULL_PASS_MS
                        ? std::min(AC_REPORT_TASK_WAIT_TICK_MS, AC_REPORT_TASK_FULL_PASS_MS - elapsed) : 0;
                } else if (control_snapshot().background_active || runtime_->generation_cleanup.waiting_for_storage()) {
                    wait = AC_REPORT_TASK_WAIT_TICK_MS;
                }
            }

            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(wait));
        }

        batch_started_us = micros();
        batch_steps = 0;
    }
#endif
}

}  // namespace aircannect
