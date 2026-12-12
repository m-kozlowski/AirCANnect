#include "storage_receipt_migration.h"

#include <cstring>
#include <list>
#include <strings.h>

#include "debug_log.h"
#include "fatfs_cleanup.h"
#include "fatfs_cursor.h"
#include "large_allocator.h"
#include "large_object.h"
#include "oximetry_archive.h"
#include "storage_export_plan.h"
#include "storage_internal.h"
#include "string_util.h"

namespace aircannect::ReceiptMigration {
namespace {

bool missing(FRESULT r) { return r == FR_NO_FILE || r == FR_NO_PATH; }

struct SkippedScope {
    char name[AC_STORAGE_PATH_MAX]{};

    bool contains(const char *path) const {
        char tree[AC_STORAGE_PATH_MAX];
        if (!StorageDayReceipt::tree(name, tree, sizeof(tree))) return false;
        const bool endpoint = strstr(name, "/ox/") == nullptr;
        for (const char *base : {static_cast<const char *>(tree), name}) {
            const size_t n = strlen(base);
            if (strncasecmp(base, path, n) != 0) continue;
            const char *suffix = path + n;
            if (!*suffix) return true;
            if (*suffix == '/' && !(endpoint &&
                (!strcasecmp(suffix, "/ox") || !strncasecmp(suffix, "/ox/", 4)))) return true;
        }
        return false;
    }
};

using Scopes = std::list<SkippedScope, LargeAllocator<SkippedScope>>;
Scopes skipped, changed;

struct Directory {
    FF_DIR handle{};
    bool opened() const { return handle.obj.fs != nullptr; }
    void close() {
        if (opened()) f_closedir(&handle);
        handle = {};
    }
    ~Directory() { close(); }
};

struct Pass {
    enum Phase { Endpoints, Sources, Clean, Copy, Publish, Collect, Delete, Finished };
    Phase phase = Endpoints;
    unsigned backend = 0;
    Directory endpoints, sources, flat;
    FIL input{}, output{}, journal{};
    FILINFO info{};
    FF_DELETE_BATCH batch{};
    DWORD cursor = 0, cluster = 0, input_position = 0;
    bool scan_end = false, saw_legacy = false;
    char volume[4]{}, endpoint[AC_STORAGE_PATH_MAX]{}, scope[AC_STORAGE_PATH_MAX]{};
    char journal_path[AC_STORAGE_PATH_MAX + 3]{};
    char scratch[AC_STORAGE_PATH_MAX + 3]{};
    char peers[FF_DELETE_BATCH_MAX][AC_STORAGE_PATH_MAX + 3]{};
    const TCHAR *peer_paths[FF_DELETE_BATCH_MAX]{};
    UINT peer_count = 0;
    unsigned copied = 0, published = 0, removed = 0;
    bool dirty = false, targeted = false;
    uint8_t bytes[4096];

    ~Pass() {
        close_files();
        if (journal.obj.fs) f_close(&journal);
    }

    FRESULT close_files() {
        const auto w = output.obj.fs ? f_close(&output) : FR_OK;
        const auto r = input.obj.fs ? f_close(&input) : FR_OK;
        output = {};
        input = {};
        return w != FR_OK ? w : r;
    }

    FRESULT open_dir(Directory &dir, const char *path) {
        char fat[AC_STORAGE_PATH_MAX + 3];
        snprintf(fat, sizeof(fat), "%c:%s", volume[0], path);
        return f_opendir(&dir.handle, fat);
    }

    FRESULT start_scope(const char *path) {
        phase = Clean;
        copy_cstr(scope, sizeof(scope), path);
        char tree[AC_STORAGE_PATH_MAX];
        if (!StorageDayReceipt::tree(scope, tree, sizeof(tree))) return FR_INVALID_NAME;
        const int n = snprintf(journal_path, sizeof(journal_path), "%c:%s/migrate.tmp", volume[0], tree);
        if (n <= 0 || size_t(n) >= sizeof(journal_path)) return FR_INVALID_NAME;
        scratch[0] = 0;
        cursor = cluster = 0;
        scan_end = false;
        saw_legacy = false;
        copied = published = removed = peer_count = 0;
        batch = {};
        return FR_OK;
    }

    void pause_io() {
        if (!flat.opened()) return;
        // A partly copied file starts again at its listed entry. Its old
        // receipt remains authoritative until the whole day is installed.
        cursor = input.obj.fs ? input_position :
            (flat.handle.sect ? flat.handle.dptr : UINT32_MAX);
        cluster = flat.handle.obj.sclust;
        if (close_files() != FR_OK) dirty = true;
        flat.close();
    }

    FRESULT discover() {
        if (phase == Sources) {
            if (!sources.opened()) {
                char path[AC_STORAGE_PATH_MAX];
                if (!storage_append_child_path(endpoint, "ox", path, sizeof(path))) return FR_INVALID_NAME;
                const auto r = open_dir(sources, path);
                if (missing(r)) { phase = Endpoints; return FR_OK; }
                if (r != FR_OK) return r;
            }
            const auto r = f_readdir(&sources.handle, &info);
            if (r != FR_OK) return r;
            if (!info.fname[0]) { sources.close(); phase = Endpoints; return FR_OK; }
            if (!(info.fattrib & AM_DIR) || !oximetry_source_valid(info.fname)) return FR_OK;
            char path[AC_STORAGE_PATH_MAX];
            const int n = snprintf(path, sizeof(path), "%s/ox/%s", endpoint, info.fname);
            return n > 0 && size_t(n) < sizeof(path) ? start_scope(path) : FR_INVALID_NAME;
        }

        static constexpr const char *roots[] = {"/aircannect/sync/smb", "/aircannect/sync/sleephq"};
        if (backend == 2) { phase = Finished; return FR_OK; }
        if (!endpoints.opened()) {
            const auto r = open_dir(endpoints, roots[backend]);
            if (missing(r)) { ++backend; return FR_OK; }
            if (r != FR_OK) return r;
        }
        const auto r = f_readdir(&endpoints.handle, &info);
        if (r != FR_OK) return r;
        if (!info.fname[0]) { endpoints.close(); ++backend; return FR_OK; }
        if (!(info.fattrib & AM_DIR) || strlen(info.fname) != 8 ||
            strspn(info.fname, "0123456789abcdefABCDEF") != 8) return FR_OK;
        if (!storage_append_child_path(roots[backend], info.fname, endpoint, sizeof(endpoint))) return FR_INVALID_NAME;
        return start_scope(endpoint);
    }

    // Only the two receipts in a private day directory belong to this pass.
    // Never descend into an alias of the installed day after a torn rename.
    FRESULT stage_day(const StorageDayReceipt &receipt) {
        char path[AC_STORAGE_PATH_MAX], relative[12];
        if (!receipt.path(scope, path, sizeof(path))) return FR_INVALID_NAME;
        char temp[AC_STORAGE_PATH_MAX + 3], day[AC_STORAGE_PATH_MAX + 3];
        snprintf(day, sizeof(day), "%c:%s", volume[0], path);
        if (!receipt.path("", relative, sizeof(relative)) ||
            !storage_append_child_path(scratch, relative, temp, sizeof(temp))) return FR_INVALID_NAME;
        auto staged = f_stat(temp, &info);
        if (missing(staged) && phase == Clean) return prune_parents(temp);
        if (staged != FR_OK || !(info.fattrib & AM_DIR))
            return staged == FR_OK ? FR_INVALID_OBJECT : staged;
        const auto exists = f_stat(day, &info);
        if (!missing(exists) && exists != FR_OK) return exists;
        if (phase == Publish && missing(exists)) {
            if (!Storage::ensure_parent_directories(path)) return FR_DISK_ERR;
            const auto r = f_rename(temp, day);
            if (r == FR_OK) ++published;
            return r == FR_OK ? prune_parents(temp) : r;
        }
        if (exists == FR_OK) {
            Directory a, b;
            auto r = f_opendir(&a.handle, temp);
            if (r == FR_OK) r = f_opendir(&b.handle, day);
            if (r != FR_OK) return r;
            if (a.handle.obj.sclust == b.handle.obj.sclust) return FR_INT_ERR;
        }
        for (auto part : {"state", "done"}) {
            char path[sizeof(temp) + 7];
            snprintf(path, sizeof(path), "%s/%s", temp, part);
            const auto r = f_unlink(path);
            if (r != FR_OK && !missing(r)) return r;
        }
        const auto r = f_unlink(temp);
        return r == FR_OK ? prune_parents(temp) : r;
    }

    FRESULT prune_parents(char *path) {
        for (unsigned level = 0; level < 2; ++level) {
            *strrchr(path, '/') = 0;
            const auto r = f_unlink(path);
            if (r == FR_DENIED) break; // Other days remain in this month or year.
            if (r != FR_OK && !missing(r)) return r;
        }
        return FR_OK;
    }

    bool scratch_path(const char *name) {
        const size_t parent = strrchr(journal_path, '/') - journal_path;
        const int n = snprintf(scratch, sizeof(scratch), "%.*s/%s", int(parent), journal_path, name);
        return n > 0 && size_t(n) < sizeof(scratch);
    }

    FRESULT walk_dates() {
        if (!journal.obj.fs) {
            const auto r = f_open(&journal, journal_path, FA_READ);
            if (missing(r)) { phase = phase == Clean ? Copy : Collect; return FR_OK; }
            if (r != FR_OK) return r;
            UINT read = 0;
            char name[9]{};
            const auto header = f_read(&journal, name, 8, &read);
            if (header != FR_OK) return header;
            if (read == 8) {
                if (name[0] != 'W' || strspn(name + 1, "0123456789ABCDEF") != 7 ||
                    !scratch_path(name)) return FR_INVALID_OBJECT;
            } else if (phase != Clean) return FR_INT_ERR;
        }
        StorageDayReceipt receipt;
        UINT read = 0;
        auto r = f_read(&journal, receipt.day, 8, &read);
        if (r != FR_OK) return r;
        if (read == 8) return stage_day(receipt);
        // A torn final append cannot have admitted its directory creation.
        if (read && phase != Clean) return FR_INT_ERR;
        r = f_close(&journal);
        if (r == FR_OK && scratch[0]) {
            r = f_unlink(scratch);
            if (missing(r)) r = FR_OK;
        }
        if (r == FR_OK) r = f_unlink(journal_path);
        scratch[0] = 0;
        phase = phase == Clean ? Copy : Collect;
        return r;
    }

    FRESULT append_journal(const char *data) {
        UINT written = 0;
        auto r = f_write(&journal, data, 8, &written);
        if (r != FR_OK || written != 8) return r == FR_OK ? FR_DISK_ERR : r;
        return f_sync(&journal);
    }

    FRESULT fresh_journal() {
        if (journal.obj.fs) return FR_OK;
        if (!Storage::ensure_parent_directories(journal_path + 2)) return FR_DISK_ERR;
        for (unsigned i = 0; i < 32; ++i) {
            char name[9];
            snprintf(name, sizeof(name), "W%07X", i);
            if (!scratch_path(name)) return FR_INVALID_NAME;
            auto r = f_stat(scratch, &info);
            if (r == FR_OK) continue;
            if (!missing(r)) return r;

            r = f_open(&journal, journal_path, FA_CREATE_NEW | FA_WRITE);
            if (r == FR_OK) r = append_journal(name);
            return r == FR_OK ? f_mkdir(scratch) : r;
        }
        return FR_EXIST;
    }

    FRESULT transfer() {
        UINT read = 0, written = 0;
        auto r = f_read(&input, bytes, sizeof(bytes), &read);
        if (r != FR_OK) return r;
        if (read) {
            r = f_write(&output, bytes, read, &written);
            if (r != FR_OK || written != read) return r != FR_OK ? r : FR_DISK_ERR;
        }
        if (!f_eof(&input)) return read ? FR_OK : FR_DISK_ERR;
        if (f_size(&input) != f_size(&output)) return FR_DISK_ERR;
        r = close_files();
        if (r == FR_OK) ++copied;
        return r;
    }

    void finish_scope() {
        if (copied || published || removed)
            Log::logf(CAT_STORAGE, LOG_INFO, "[RECEIPTS] scope=%s copied=%u days=%u removed=%u\n",
                      scope, copied, published, removed);
        phase = targeted ? Finished : Sources;
    }

    void skip_failed(FRESULT error) {
        if (phase == Endpoints || phase == Sources) {
            const bool source_listing = phase == Sources;
            Log::logf(CAT_STORAGE, LOG_WARN,
                      "[RECEIPTS] cannot list %s FAT=%u; skipping directory\n",
                      source_listing ? endpoint : (backend ? "sleephq" : "smb"), unsigned(error));
            if (source_listing) sources.close();
            else { endpoints.close(); ++backend; }
            phase = Endpoints;
            return;
        }

        flat.close();
        close_files();
        if (journal.obj.fs) f_close(&journal);
        journal = {};
        dirty = false;

        bool watching = true;
        if (targeted) skipped.splice(skipped.end(), changed, changed.begin());
        else {
            try {
                skipped.emplace_back();
                copy_cstr(skipped.back().name, sizeof(skipped.back().name), scope);
            } catch (const std::bad_alloc &) {
                watching = false;
            }
        }
        Log::logf(CAT_STORAGE, LOG_WARN,
                  "[RECEIPTS] scope=%s phase=%u FAT=%u; skipped until %s\n",
                  scope, unsigned(phase), unsigned(error), watching ? "path change or mount" : "mount (no memory)");
        phase = targeted ? Finished : Sources;
    }

    FRESULT next_file() {
        char root[AC_STORAGE_PATH_MAX + 3];
        snprintf(root, sizeof(root), "%c:%s", volume[0], scope);
        if (!flat.opened()) {
            int replaced = 0;
            const auto r = cluster ? f_opendir_cursor(&flat.handle, volume, root, cluster,
                                                       0, cursor, &replaced)
                                   : f_opendir(&flat.handle, root);
            if (targeted && phase == Copy && missing(r)) { finish_scope(); return FR_OK; }
            if (r != FR_OK) return r;
        }
        FF_LISTED_FILE seen{};
        input_position = flat.handle.dptr;
        auto r = f_readdir_listed(&flat.handle, &info, &seen);
        if (r != FR_OK) return r;
        if (!info.fname[0]) {
            flat.close();
            cursor = cluster = 0;
            if (phase == Copy) {
                if (!saw_legacy) { finish_scope(); return FR_OK; }
                if (journal.obj.fs && (r = f_close(&journal)) != FR_OK) return r;
                phase = Publish;
            } else if (batch.count) {
                scan_end = true;
                phase = Delete;
            } else finish_scope();
            return FR_OK;
        }
        if (!seen.filesystem || (info.fattrib & AM_DIR)) return FR_OK;
        char path[AC_STORAGE_PATH_MAX];
        if (!storage_append_child_path(scope, info.fname, path, sizeof(path))) return FR_INVALID_NAME;
        StorageDayReceipt receipt;
        if (!receipt.parse(scope, path) || !receipt.flat) return FR_OK;
        saw_legacy = true;
        const auto part = receipt.part;
        receipt.flat = false;
        receipt.part = ReceiptPart::Directory;
        if (!receipt.path(scope, path, sizeof(path))) return FR_INVALID_NAME;

        char canonical[AC_STORAGE_PATH_MAX + 3];
        snprintf(canonical, sizeof(canonical), "%c:%s", volume[0], path);
        const auto exists = f_stat(canonical, &info);
        if (exists == FR_OK && !(info.fattrib & AM_DIR)) return FR_INVALID_OBJECT;
        if (!missing(exists) && exists != FR_OK) return exists;
        if (phase == Copy && exists == FR_OK) return FR_OK;
        if (phase == Collect && exists != FR_OK) return FR_INVALID_OBJECT;
        r = f_open_listed(&input, volume, &seen);
        if (r != FR_OK) return r;

        if (phase == Copy) {
            r = fresh_journal();
            if (r != FR_OK) return r;
            char relative[12];
            if (!receipt.path("", relative, sizeof(relative))) return FR_INVALID_NAME;
            char file[AC_STORAGE_PATH_MAX];
            const int n = snprintf(file, sizeof(file), "%s/%s/%s", scratch + 2, relative,
                                   part == ReceiptPart::State ? "state" : "done");
            if (n <= 0 || size_t(n) >= sizeof(file)) return FR_INVALID_NAME;
            snprintf(canonical, sizeof(canonical), "%c:%s", volume[0], file);
            *strrchr(canonical, '/') = 0;
            const auto stage = f_stat(canonical, &info);
            if (missing(stage)) {
                r = append_journal(receipt.day);
                if (r != FR_OK) return r;
            } else if (stage != FR_OK || !(info.fattrib & AM_DIR)) {
                return stage != FR_OK ? stage : FR_INVALID_OBJECT;
            }
            if (!Storage::ensure_parent_directories(file)) return FR_DISK_ERR;
            snprintf(canonical, sizeof(canonical), "%c:%s", volume[0], file);
            return f_open(&output, canonical, FA_WRITE | FA_CREATE_ALWAYS);
        }

        auto &item = batch.files[batch.count++];
        item.sector = input.dir_sect;
        item.slot = input.dir_ptr - input.obj.fs->win;
        item.cluster = input.obj.sclust;
        item.bytes = f_size(&input);
        r = close_files();
        if (r != FR_OK) return r;
        UINT i = 0;
        while (i < peer_count && strcmp(peers[i], canonical)) ++i;
        if (i == peer_count) {
            copy_cstr(peers[i], sizeof(peers[i]), canonical);
            peer_paths[i] = peers[i];
            ++peer_count;
        }
        if (batch.count == FF_DELETE_BATCH_MAX) {
            cursor = flat.handle.sect ? flat.handle.dptr : UINT32_MAX;
            cluster = flat.handle.obj.sclust;
            flat.close();
            phase = Delete;
        }
        return FR_OK;
    }

    FRESULT tick() {
        if (dirty) {
            pause_io();
            if (journal.obj.fs && f_close(&journal) != FR_OK) return FR_DISK_ERR;
            dirty = false;
            char current[sizeof(scope)];
            copy_cstr(current, sizeof(current), scope);
            return start_scope(current);
        }
        if (phase == Endpoints || phase == Sources) return discover();
        if (phase == Clean || phase == Publish) return walk_dates();
        if (phase == Delete) {
            char root[AC_STORAGE_PATH_MAX + 3];
            snprintf(root, sizeof(root), "%c:%s", volume[0], scope);
            const auto r = f_delete_batch_step(root, peer_paths, peer_count, &batch);
            if (r == FR_OK && batch.phase == 3) {
                removed += batch.removed;
                batch = {};
                peer_count = 0;
                if (scan_end) finish_scope();
                else phase = Collect;
            }
            return r;
        }
        if (input.obj.fs) return transfer();
        return next_file();
    }
};

Pass *pass;
uint32_t retry;
bool complete;

}  // namespace

void release_media() {
    LargeObject::destroy(pass);
    pass = nullptr;
    complete = false;
    retry = 0;
    skipped.clear();
    changed.clear();
}

void path_changed(const char *path) {
    for (auto it = skipped.begin(); it != skipped.end();) {
        auto current = it++;
        if (current->contains(path)) changed.splice(changed.end(), skipped, current);
    }
    if (!pass || pass->phase == Pass::Endpoints || pass->phase == Pass::Sources) return;
    StorageDayReceipt receipt;
    if (receipt.parse(pass->scope, path) && receipt.flat) pass->dirty = true;
}

void pause() {
    if (pass) pass->pause_io();
}

bool step(uint32_t now_ms) {
    if ((complete && changed.empty()) || (retry && int32_t(now_ms - retry) < 0)) return false;
    if (!pass) {
        const int drive = Storage::mounted_fat_drive();
        if (drive < 0) return false;
        pass = LargeObject::create<Pass>();
        if (!pass) { retry = now_ms + 60000; return false; }
        snprintf(pass->volume, sizeof(pass->volume), "%d:/", drive);
        if (complete) {
            pass->targeted = true;
            const auto r = pass->start_scope(changed.front().name);
            if (r != FR_OK) pass->skip_failed(r);
        }
    }
    if (pass->phase != Pass::Finished) {
        const auto r = pass->tick();
        if (r != FR_OK) pass->skip_failed(r);
        else if (pass->targeted && pass->phase == Pass::Finished) changed.pop_front();
    }
    if (pass->phase == Pass::Finished) {
        LargeObject::destroy(pass);
        pass = nullptr;
        complete = true;
    }
    return true;
}

}  // namespace aircannect::ReceiptMigration
