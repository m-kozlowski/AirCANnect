#include "report_fallback_cleanup.h"

#include <atomic>
#include <cstring>

#include "debug_log.h"
#include "fatfs_cleanup.h"
#include "fatfs_cursor.h"
#include "large_object.h"
#include "report_fallback_artifact.h"
#include "report_task.h"
#include "storage_internal.h"

namespace aircannect::ReportFallbackCleanup {
namespace {

struct Entry {
    FF_LISTED_FILE seen{};
    SleepDayId day;
};

struct Pass {
    const ReportTask *report = nullptr;
    FF_DIR directory{};
    FIL input{};
    FF_DELETE_BATCH batch{};
    Entry entries[FF_DELETE_BATCH_MAX]{};
    Entry next{};
    ReportMonthRead month;
    ReportFallbackArtifactView view;
    char volume[4]{}, path[AC_STORAGE_PATH_MAX + 3]{};
    uint8_t bytes[ReportFallbackArtifactCodec::MaxMetadataBytes];
    bool deleting = false, end = false, waiting = false;
    unsigned removed = 0;

    ~Pass() { if (directory.obj.fs) f_closedir(&directory); }

    bool approved(const Entry &entry, bool &pending) {
        const auto page = report->month_snapshot(entry.day, pending, &month);
        if (pending) return false;
        month = {};
        const auto *night = page ? page->find(entry.day) : nullptr;
        return night && !(night->source_flags & NIGHT_CATALOG_SOURCE_SPOOL_FALLBACK) && view.redundant_for(*page);
    }

    FRESULT inspect(const Entry &entry, FF_DELETE_ITEM &item, bool &empty) {
        empty = false;
        auto r = f_open_listed(&input, volume, &entry.seen);
        if (r != FR_OK) return r;

        const auto size = f_size(&input);
        UINT read = 0;
        if (size >= ReportFallbackArtifactCodec::HeaderBytes && size <= sizeof(bytes)) {
            r = f_read(&input, bytes, size, &read);
            if (r == FR_OK && read != size) r = FR_DISK_ERR;
        }
        item.sector = input.dir_sect;
        item.slot = input.dir_ptr - input.obj.fs->win;
        item.cluster = input.obj.sclust;
        item.bytes = size;
        const auto closed = f_close(&input);
        if (r != FR_OK || closed != FR_OK) return r != FR_OK ? r : closed;

        view = {};
        empty = read && ReportFallbackArtifactCodec::decode_metadata(bytes, read, view) &&
            view.empty_acquisition && view.info.total_bytes == size && view.info.sleep_day == entry.day;
        return FR_OK;
    }

    FRESULT tick(bool &pending) {
        if (deleting) {
            if (batch.phase == 2) {
                // A writer could have replaced the file since selection. Reopen
                // the listed entry and verify its current bytes on the same
                // Storage step as unlink. Never approve a different file.
                const auto &entry = entries[batch.removed];
                FF_DELETE_ITEM current{};
                bool empty = false;
                const auto r = inspect(entry, current, empty);
                if (r != FR_OK) return r;
                if (!empty || !approved(entry, pending)) {
                    if (!pending) { batch = {}; deleting = false; }
                    return FR_OK;
                }
            }
            const auto prior = batch.removed;
            const auto r = f_delete_batch_step(path, nullptr, 0, &batch);
            removed += batch.removed - prior;
            if (batch.phase == 3) { batch = {}; deleting = false; }
            return r;
        }

        if (!waiting) {
            if (!directory.obj.fs) {
                const auto r = f_opendir(&directory, path);
                if (r == FR_NO_PATH || r == FR_NO_FILE) { end = true; return FR_OK; }
                if (r != FR_OK) return r;
            }
            FILINFO info{};
            const auto r = f_readdir_listed(&directory, &info, &next.seen);
            if (r != FR_OK) return r;
            if (!info.fname[0]) { end = true; deleting = batch.count != 0; return FR_OK; }
            if ((info.fattrib & (AM_DIR | AM_RDO)) || !next.seen.filesystem ||
                info.fsize > sizeof(bytes) || strlen(info.fname) != 12 || strcmp(info.fname + 8, ".bin")) return FR_OK;
            info.fname[8] = 0;
            if (!SleepDayId::from_yyyymmdd(info.fname, next.day)) return FR_OK;

            bool empty = false;
            const auto checked = inspect(next, batch.files[batch.count], empty);
            if (checked != FR_OK || !empty) return checked;
            waiting = true;
        }

        if (approved(next, pending)) {
            entries[batch.count++] = next;
            deleting = batch.count == FF_DELETE_BATCH_MAX;
        }
        waiting = pending;
        return FR_OK;
    }
};

std::atomic<const ReportTask *> requested{nullptr};
Pass *pass = nullptr;
uint32_t retry_at = 0;
}

void request(const ReportTask &report) {
    requested.store(&report);
}

void release_media() {
    requested.store(nullptr);
    LargeObject::destroy(pass);
    pass = nullptr;
    retry_at = 0;
}

bool step(uint32_t now_ms) {
    if (retry_at && int32_t(now_ms - retry_at) < 0) return false;
    if (!pass) {
        const auto *report = requested.exchange(nullptr);
        if (!report) return false;
        const int drive = Storage::mounted_fat_drive();
        if (drive < 0) return false;
        pass = LargeObject::create<Pass>();
        if (!pass) {
            requested.store(report);
            retry_at = now_ms + 1000;
            return false;
        }
        pass->report = report;
        snprintf(pass->volume, sizeof(pass->volume), "%d:/", drive);
        snprintf(pass->path, sizeof(pass->path), "%d:%s", drive, REPORT_FALLBACK_ARTIFACT_ROOT);
    }

    if (!pass->report->fallback_cleanup_allowed()) return false;

    bool pending = false;
    const auto r = pass->tick(pending);
    if (r != FR_OK || (pass->end && !pass->deleting)) {
        if (r != FR_OK || pass->removed)
            Log::logf(CAT_REPORT, r == FR_OK ? LOG_INFO : LOG_WARN,
                      "empty fallback cleanup removed=%u fat=%u", pass->removed, unsigned(r));
        LargeObject::destroy(pass);
        pass = nullptr;
    }
    retry_at = pending ? now_ms + 20 : 0;
    return !pending;
}
}
