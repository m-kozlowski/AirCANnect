#pragma once
#include "ff.h"
#ifdef __cplusplus
extern "C" {
#endif
/* Same read/locking/LFN implementation as f_readdir; exports the entry's
 * cluster before advancing to the next physical directory offset. */
FRESULT f_readdir_cluster(FF_DIR *directory, FILINFO *entry, DWORD *cluster);
/* Only for the current FAT mount and a directory owned by the caller.
 * The token identifies the SFN actually returned by the listing. It must
 * not be persisted or used after a namespace change. */
typedef struct {
    FATFS *filesystem;
    WORD mount;
    DWORD parent, offset;
    LBA_t sector;
    BYTE sfn[32];
} FF_LISTED_FILE;
FRESULT f_readdir_listed(FF_DIR *directory, FILINFO *entry, FF_LISTED_FILE *listed);
FRESULT f_open_listed(FIL *file, const TCHAR *volume, const FF_LISTED_FILE *listed);
/* Read-only. A zero parent resolves path and returns its containing cluster.
 * A subsequent read may use leaf only while that same directory is unchanged. */
FRESULT f_open_sibling(FIL *file, const TCHAR *path, const TCHAR *leaf, DWORD *parent);
/* volume must name the FAT root (e.g. "0:/"). The namespace must be unchanged.
 * Validates . and .. or reopens path and checks its cluster before seeking.
 * parent=0 always uses path. UINT32_MAX means end of directory.
 * replaced distinguishes a changed path cluster from other invalid objects. */
FRESULT f_opendir_cursor(FF_DIR *directory, const TCHAR *volume, const TCHAR *path,
                         DWORD cluster, DWORD parent, DWORD offset, int *replaced);
#ifdef __cplusplus
}
#endif
