#include "storage_internal.h"

#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <esp_vfs_fat.h>

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#include "board.h"
#include "debug_log.h"
#include "string_util.h"
#include "storage_path.h"
#include "oximetry_archive.h"

#if AC_STORAGE_SDMMC_ENABLED
#include "soc/soc_caps.h"
#if SOC_SDMMC_HOST_SUPPORTED
#include <SD_MMC.h>
#include <driver/sdmmc_host.h>
#endif
#endif

#if AC_STORAGE_SPI_SD_ENABLED
#include <SD.h>
#include <SPI.h>
#endif

namespace aircannect {
namespace Storage {
namespace {

StorageStatus owner_status;
StorageStatus published_status;
bool initialized = false;
PathChangeCallback path_change_callback = nullptr;
ReadReleaseCallback read_release_callback = nullptr;

SemaphoreHandle_t status_mutex() {
    static SemaphoreHandle_t m = xSemaphoreCreateMutex();
    return m;
}

bool lock_status(TickType_t wait = portMAX_DELAY) {
    SemaphoreHandle_t mutex = status_mutex();
    return mutex && xSemaphoreTake(mutex, wait) == pdTRUE;
}

void unlock_status() {
    SemaphoreHandle_t mutex = status_mutex();
    if (mutex) xSemaphoreGive(mutex);
}

void publish_status() {
    if (!lock_status()) return;
    published_status = owner_status;
    unlock_status();
}

void reset_status() {
    owner_status = StorageStatus();
    copy_cstr(owner_status.mount_point, sizeof(owner_status.mount_point),
              AC_STORAGE_MOUNT_POINT);
    owner_status.max_open_files = AC_STORAGE_MAX_OPEN_FILES;
}

fs::FS *active_fs() {
    if (!owner_status.mounted) return nullptr;
    switch (owner_status.type) {
        case StorageType::SdMmc:
#if AC_STORAGE_SDMMC_ENABLED && SOC_SDMMC_HOST_SUPPORTED
            return &SD_MMC;
#else
            return nullptr;
#endif
        case StorageType::SpiSd:
#if AC_STORAGE_SPI_SD_ENABLED
            return &SD;
#else
            return nullptr;
#endif
        case StorageType::None:
        default:
            return nullptr;
    }
}

bool native_path(const char *path, char *full_path, size_t capacity) {
    if (!path || path[0] != '/') {
        errno = EINVAL;
        return false;
    }

    const int length = snprintf(full_path, capacity, "%s%s",
                                AC_STORAGE_MOUNT_POINT, path);
    if (length <= 0 || static_cast<size_t>(length) >= capacity) {
        errno = ENAMETOOLONG;
        return false;
    }

    return true;
}

void set_state(StorageType type,
               StorageState state,
               const char *error = nullptr) {
    owner_status.type = type;
    owner_status.state = state;
    owner_status.mounted = state == StorageState::Mounted;
    if (!owner_status.mounted) {
        owner_status.actual_hz = 0;
    }

    copy_cstr(owner_status.last_error, sizeof(owner_status.last_error), error);
    owner_status.last_checked_ms = millis();
}

#if (AC_STORAGE_SDMMC_ENABLED && SOC_SDMMC_HOST_SUPPORTED) || \
    AC_STORAGE_SPI_SD_ENABLED
const char *card_type_name(uint8_t type) {
    switch (type) {
        case CARD_MMC: return "MMC";
        case CARD_SD: return "SDSC";
        case CARD_SDHC: return "SDHC";
        case CARD_NONE:
        default: return "none";
    }
}
#endif

#if AC_STORAGE_SDMMC_ENABLED && SOC_SDMMC_HOST_SUPPORTED
void update_sdmmc_capacity() {
    owner_status.card_size_bytes = SD_MMC.cardSize();
    owner_status.total_bytes = SD_MMC.totalBytes();
    owner_status.used_bytes = SD_MMC.usedBytes();
    owner_status.free_bytes =
        owner_status.total_bytes > owner_status.used_bytes
            ? owner_status.total_bytes - owner_status.used_bytes
            : 0;
    owner_status.last_checked_ms = millis();
}
#endif

#if AC_STORAGE_SPI_SD_ENABLED
void update_spi_sd_capacity() {
    owner_status.card_size_bytes = SD.cardSize();
    owner_status.total_bytes = SD.totalBytes();
    owner_status.used_bytes = SD.usedBytes();
    owner_status.free_bytes =
        owner_status.total_bytes > owner_status.used_bytes
            ? owner_status.total_bytes - owner_status.used_bytes
            : 0;
    owner_status.last_checked_ms = millis();
}
#endif

bool mount_sdmmc() {
#if AC_STORAGE_SDMMC_ENABLED
    owner_status.configured = true;
    owner_status.type = StorageType::SdMmc;
    owner_status.width = AC_SDMMC_WIDTH;
    owner_status.requested_hz = AC_SDMMC_FREQ_KHZ * 1000;
#if !SOC_SDMMC_HOST_SUPPORTED
    set_state(StorageType::SdMmc, StorageState::Error,
              "SDMMC host not supported by this chip");
    return false;
#else
    if (AC_SDMMC_CLK_GPIO < 0 || AC_SDMMC_CMD_GPIO < 0 ||
        AC_SDMMC_D0_GPIO < 0) {
        set_state(StorageType::SdMmc, StorageState::Error,
                  "SDMMC pins are not configured");
        return false;
    }

    const bool mode1bit = AC_SDMMC_WIDTH <= 1;
    bool pins_ok = false;
    if (mode1bit) {
        pins_ok = SD_MMC.setPins(AC_SDMMC_CLK_GPIO, AC_SDMMC_CMD_GPIO,
                                 AC_SDMMC_D0_GPIO);
    } else if (AC_SDMMC_D1_GPIO >= 0 && AC_SDMMC_D2_GPIO >= 0 &&
               AC_SDMMC_D3_GPIO >= 0) {
        pins_ok = SD_MMC.setPins(AC_SDMMC_CLK_GPIO, AC_SDMMC_CMD_GPIO,
                                 AC_SDMMC_D0_GPIO, AC_SDMMC_D1_GPIO,
                                 AC_SDMMC_D2_GPIO, AC_SDMMC_D3_GPIO);
    }
    if (!pins_ok) {
        set_state(StorageType::SdMmc, StorageState::Error,
                  "SDMMC setPins failed");
        return false;
    }

    set_sdmmc_mount_in_progress(true);
    const bool mounted = SD_MMC.begin(AC_STORAGE_MOUNT_POINT, mode1bit, false,
                                      AC_SDMMC_FREQ_KHZ, AC_STORAGE_MAX_OPEN_FILES);
    set_sdmmc_mount_in_progress(false);

    if (!mounted) {
        set_state(StorageType::SdMmc, StorageState::NotPresent,
                  "SDMMC mount failed");
        return false;
    }

    const uint8_t card_type = SD_MMC.cardType();
    copy_cstr(owner_status.card_type, sizeof(owner_status.card_type),
              card_type_name(card_type));
    if (card_type == CARD_NONE) {
        SD_MMC.end();
        set_state(StorageType::SdMmc, StorageState::NotPresent,
                  "no SDMMC card detected");
        return false;
    }

    // Arduino SD_MMC uses slot 1 on esp32-s3. Read its configured dividers.
    int real_freq_khz = 0;
    const esp_err_t clock_result =
        sdmmc_host_get_real_freq(SDMMC_HOST_SLOT_1, &real_freq_khz);

    if (clock_result == ESP_OK && real_freq_khz > 0) {
        owner_status.actual_hz = static_cast<uint32_t>(real_freq_khz) * 1000;
    }

    owner_status.allocation_unit_bound = 128 * SD_MMC.sectorSize();
    update_sdmmc_capacity();
    set_state(StorageType::SdMmc, StorageState::Mounted);
    return true;
#endif
#else
    return false;
#endif
}

bool mount_spi_sd() {
#if AC_STORAGE_SPI_SD_ENABLED
    owner_status.configured = true;
    owner_status.type = StorageType::SpiSd;
    owner_status.width = 1;
    owner_status.requested_hz = AC_SPI_SD_FREQ_HZ;
    if (AC_SPI_SD_CS_GPIO < 0 || AC_SPI_SD_SCK_GPIO < 0 ||
        AC_SPI_SD_MISO_GPIO < 0 || AC_SPI_SD_MOSI_GPIO < 0) {
        set_state(StorageType::SpiSd, StorageState::Error,
                  "SPI SD pins are not configured");
        return false;
    }

    SPI.begin(AC_SPI_SD_SCK_GPIO, AC_SPI_SD_MISO_GPIO,
              AC_SPI_SD_MOSI_GPIO, AC_SPI_SD_CS_GPIO);
    if (!SD.begin(AC_SPI_SD_CS_GPIO, SPI, AC_SPI_SD_FREQ_HZ,
                  AC_STORAGE_MOUNT_POINT, AC_STORAGE_MAX_OPEN_FILES)) {
        set_state(StorageType::SpiSd, StorageState::NotPresent,
                  "SPI SD mount failed");
        return false;
    }

    const uint8_t card_type = SD.cardType();
    copy_cstr(owner_status.card_type, sizeof(owner_status.card_type),
              card_type_name(card_type));
    if (card_type == CARD_NONE) {
        SD.end();
        set_state(StorageType::SpiSd, StorageState::NotPresent,
                  "no SPI SD card detected");
        return false;
    }

    owner_status.allocation_unit_bound = 128 * SD.sectorSize();
    update_spi_sd_capacity();
    set_state(StorageType::SpiSd, StorageState::Mounted);
    return true;
#else
    return false;
#endif
}

bool capacity_update_due(uint32_t now_ms) {
    if (!owner_status.mounted) return false;
    return static_cast<int32_t>(now_ms - owner_status.last_checked_ms) >=
        static_cast<int32_t>(AC_STORAGE_STATUS_POLL_MS);
}

void update_capacity_if_due(uint32_t now_ms) {
    if (!capacity_update_due(now_ms)) return;

    switch (owner_status.type) {
        case StorageType::SdMmc:
#if AC_STORAGE_SDMMC_ENABLED && SOC_SDMMC_HOST_SUPPORTED
            update_sdmmc_capacity();
#endif
            break;
        case StorageType::SpiSd:
#if AC_STORAGE_SPI_SD_ENABLED
            update_spi_sd_capacity();
#endif
            break;
        case StorageType::None:
        default:
            break;
    }
}

bool mount_storage() {
    release_read_handle();
    release_write_handles();
    reset_status();

    bool mounted_now = false;
#if AC_STORAGE_SDMMC_ENABLED
    mounted_now = mount_sdmmc();
#endif
#if AC_STORAGE_SPI_SD_ENABLED
    if (!mounted_now) mounted_now = mount_spi_sd();
#endif

    if (mounted_now) {
        Log::logf(CAT_STORAGE, LOG_INFO,
                  "mounted type=%s card=%s mount=%s "
                  "requested_hz=%lu actual_hz=%lu\n",
                  type_name(owner_status.type), owner_status.card_type,
                  owner_status.mount_point,
                  static_cast<unsigned long>(owner_status.requested_hz),
                  static_cast<unsigned long>(owner_status.actual_hz));
        return true;
    }

    if (!owner_status.configured) {
        set_state(StorageType::None, StorageState::Disabled,
                  "storage backend disabled");
    }
    Log::logf(CAT_STORAGE,
              owner_status.state == StorageState::Error ? LOG_WARN : LOG_DEBUG,
              "unavailable type=%s state=%s error=%s\n",
              type_name(owner_status.type), state_name(owner_status.state),
              owner_status.last_error[0] ? owner_status.last_error : "--");
    return false;
}

}  // namespace

#if AC_STORAGE_SPI_SD_ENABLED
void spi_init_event(uint32_t requested_hz, uint32_t attempt_hz,
                    uint32_t actual_hz, bool selected, const char *reason) {
    const int saved_errno = errno;

    owner_status.requested_hz = requested_hz;
    owner_status.actual_hz = selected ? actual_hz : 0;

    Log::logf_without_file(
        CAT_STORAGE, selected ? LOG_INFO : LOG_WARN,
        "SPI SD init requested_hz=%lu attempt_hz=%lu actual_hz=%lu "
        "result=%s%s%s\n",
        static_cast<unsigned long>(requested_hz),
        static_cast<unsigned long>(attempt_hz),
        static_cast<unsigned long>(actual_hz), selected ? "selected" : "failed",
        selected ? "" : " error=", selected ? "" : reason);

    errno = saved_errno;
}
#endif

void begin() {
    if (initialized) return;

    initialized = true;
    (void)mount_storage();
    publish_status();
}

bool poll(bool allow_capacity_update) {
    if (!initialized || !allow_capacity_update) return false;

    const uint32_t now_ms = millis();
    if (!capacity_update_due(now_ms)) return false;

    update_capacity_if_due(now_ms);
    publish_status();
    return true;
}

bool retry_mount() {
    if (!initialized) initialized = true;

    if (owner_status.mounted) return true;

    const bool mounted_now = mount_storage();
    publish_status();
    return mounted_now;
}

void unmount() {
    release_read_handle();
    release_write_handles();

#if AC_STORAGE_SDMMC_ENABLED && SOC_SDMMC_HOST_SUPPORTED
    SD_MMC.end();
#endif
#if AC_STORAGE_SPI_SD_ENABLED
    SD.end();
#endif

    set_state(owner_status.type, StorageState::NotPresent, "USB owns SD");
    publish_status();
}

StorageSpaceSnapshot refresh_space() {
    static_assert(FF_FS_EXFAT == 0, "revisit the allocation bound for exFAT");
    uint64_t total = 0;
    uint64_t free = 0;
    if (!owner_status.mounted ||
        esp_vfs_fat_info(owner_status.mount_point, &total, &free) != ESP_OK) {
        return {};
    }

    owner_status.total_bytes = total;
    owner_status.free_bytes = free;
    owner_status.used_bytes = total - free;
    owner_status.last_checked_ms = millis();
    publish_status();
    return {true, free, owner_status.allocation_unit_bound};
}

StorageSpaceSnapshot space_snapshot() {
    if (!lock_status()) return {};

    const StorageSpaceSnapshot out{
        published_status.mounted && published_status.total_bytes != 0,
        published_status.free_bytes, published_status.allocation_unit_bound};
    unlock_status();
    return out;
}

StorageStatus status() {
    StorageStatus out;
    if (!lock_status()) return out;

    out = published_status;
    unlock_status();
    return out;
}

bool try_status(StorageStatus &out) {
    if (!lock_status(0)) return false;

    out = published_status;
    unlock_status();
    return true;
}

bool mounted() {
    if (!lock_status()) return false;
    const bool result = published_status.mounted;
    unlock_status();
    return result;
}

bool ensure_dir(const char *path) {
    if (!initialized || !path || !*path) return false;
    fs::FS *fs = active_fs();
    if (!fs) return false;

    struct stat info {};
    if (file_stat(path, info)) return S_ISDIR(info.st_mode);

    char full_path[AC_STORAGE_PATH_MAX + sizeof(AC_STORAGE_MOUNT_POINT)] = {};
    if (!native_path(path, full_path, sizeof(full_path))) return false;

    const bool ok = ::mkdir(full_path, 0777) == 0;
    if (!ok) log_io_error("mkdir", path, errno);
    return ok;
}

bool exists(const char *path) {
    struct stat info {};
    return file_stat(path, info);
}

// Arduino keeps the disk number assigned by FatFs on each mounted SD object.
template <class Card> struct FatDriveAccess : Card {
    static int drive(const Card &card) { return card.*(&FatDriveAccess::_pdrv); }
    static const auto *descriptor(const Card &card) { return card.*(&FatDriveAccess::_card); }
};

uint64_t mounted_sd_identity() {
#if AC_STORAGE_SDMMC_ENABLED && SOC_SDMMC_HOST_SUPPORTED
    if (owner_status.mounted && owner_status.type == StorageType::SdMmc) {
        const auto *card = FatDriveAccess<fs::SDMMCFS>::descriptor(SD_MMC);
        if (card && card->cid.serial)
            return (uint64_t(uint8_t(card->cid.mfg_id)) << 48) |
                   (uint64_t(uint16_t(card->cid.oem_id)) << 32) | uint32_t(card->cid.serial);
    }
#endif
    return 0;
}

int mounted_fat_drive() {
    if (!owner_status.mounted) return -1;
#if AC_STORAGE_SDMMC_ENABLED && SOC_SDMMC_HOST_SUPPORTED
    if (owner_status.type == StorageType::SdMmc) return FatDriveAccess<fs::SDMMCFS>::drive(SD_MMC);
#endif
#if AC_STORAGE_SPI_SD_ENABLED
    if (owner_status.type == StorageType::SpiSd) return FatDriveAccess<fs::SDFS>::drive(SD);
#endif
    return -1;
}

bool file_stat(const char *path, struct stat &info) {
    if (!path || path[0] != '/') { errno = EINVAL; return false; }
    if (!initialized) { errno = ENODEV; return false; }
    fs::FS *fs = active_fs();
    if (!fs) { errno = ENODEV; return false; }

    char full_path[AC_STORAGE_PATH_MAX + sizeof(AC_STORAGE_MOUNT_POINT)] = {};
    if (!native_path(path, full_path, sizeof(full_path))) return false;

    const bool ok = ::stat(full_path, &info) == 0;
    if (!ok) {
        const int error = errno;
        log_io_error("stat", path, error);
        errno = error;
    }
    return ok;
}

int open_descriptor(const char *path, int flags) {
    if (!initialized || !active_fs()) {
        errno = ENODEV;
        return -1;
    }

    char full_path[AC_STORAGE_PATH_MAX + sizeof(AC_STORAGE_MOUNT_POINT)] = {};
    if (!native_path(path, full_path, sizeof(full_path))) return -1;

    if ((flags & O_ACCMODE) != O_RDONLY) release_read_handle(path);

    int descriptor = ::open(full_path, flags, 0666);
    if (descriptor < 0 && (errno == ENFILE || errno == EMFILE || errno == ENOMEM) &&
        (release_read_handle() | release_write_handles())) {
        descriptor = ::open(full_path, flags, 0666);
    }
    if (descriptor < 0) log_io_error("open", path, errno);
    return descriptor;
}

void set_path_change_callback(PathChangeCallback callback) {
    path_change_callback = callback;
}

void set_read_release_callback(ReadReleaseCallback callback) {
    read_release_callback = callback;
}

bool release_read_handle(const char *path) {
    return read_release_callback && read_release_callback(path);
}

bool remove(const char *path, StoragePathChange change) {
    if (!initialized || !path || !*path) return false;
    fs::FS *fs = active_fs();
    if (!fs) return false;

    release_read_handle(path);
    release_write_handle(path);
    if (fs->remove(path)) {
        if (path_change_callback) path_change_callback(path, change);
        return true;
    }
    const int error = errno;
    log_io_error("remove", path, error);
    return !fs->exists(path);
}

bool rmdir(const char *path, StoragePathChange change) {
    if (!initialized || !path || !*path) return false;
    fs::FS *fs = active_fs();
    if (!fs) return false;

    release_read_handle(path);
    release_write_handles();
    if (fs->rmdir(path)) {
        if (path_change_callback) path_change_callback(path, change);
        return true;
    }
    const int error = errno;
    log_io_error("rmdir", path, error);
    return !fs->exists(path);
}

bool rename(const char *from, const char *to, StoragePathChange change) {
    if (!initialized || !from || !*from || !to || !*to) return false;
    fs::FS *fs = active_fs();

    release_read_handle(from);
    release_read_handle(to);
    release_write_handles();
    if (!fs) return false;

    // Advance the source/day revision durably before exposing a final recording.
    // Its length is visible in a shallow listing, even on FAT with coarse mtimes.
    std::string_view source, suffix, id;
    const auto kind = oximetry_archive_path(to, source, suffix)
        ? oximetry_recording_file(source, suffix, id) : OximetryArchiveFile::Other;
    const bool recording = kind != OximetryArchiveFile::Other;
    if (recording) {
        char revision[AC_STORAGE_PATH_MAX];
        snprintf(revision, sizeof(revision), "%.*s%s", int(suffix.data() - to + 8),
                 to, OximetryDayRevisionSuffix);
        const int fd = open_descriptor(revision, O_WRONLY | O_CREAT | O_APPEND);
        if (fd < 0) return false;
        const bool advanced = ::write(fd, "\n", 1) == 1 && ::fsync(fd) == 0;
        if (close_descriptor(revision, fd) != 0 || !advanced) return false;
    }

    if (!fs->rename(from, to)) {
        log_io_error("rename", from, errno);
        return false;
    }

    if (path_change_callback) {
        path_change_callback(from, change);
        path_change_callback(to, change);
    }
    return true;
}

static File open_file(const char *path, const char *mode, struct stat *opened_stat,
                      bool sequential, ShortReadStatus *short_read = nullptr) {
    if (opened_stat) *opened_stat = {};

    if (!initialized || !path || !*path || !mode || !*mode) return File();
    fs::FS *fs = active_fs();
    if (!fs) return File();

    if (mode[0] != 'r' || strchr(mode, '+')) {
        release_read_handle(path);
        release_write_handles();
    } else release_write_handle(path);

    File file = open_observed_file(AC_STORAGE_MOUNT_POINT, path, mode,
                                   opened_stat, sequential, short_read);
    if (!file && (errno == ENFILE || errno == EMFILE || errno == ENOMEM) &&
        (release_read_handle() | release_write_handles())) {
        file = open_observed_file(AC_STORAGE_MOUNT_POINT, path, mode,
                                  opened_stat, sequential, short_read);
    }

    if (!file) log_io_error("open", path, errno);
    return file;
}

File open(const char *path, const char *mode) {
    return open_file(path, mode, nullptr, false);
}

File open(const char *path, const char *mode, struct stat *opened_stat) {
    return open_file(path, mode, opened_stat, false);
}

File open_sequential(const char *path, ShortReadStatus *short_read) {
    return open_file(path, "r", nullptr, true, short_read);
}

const char *type_name(StorageType type) {
    switch (type) {
        case StorageType::SdMmc: return "sdmmc";
        case StorageType::SpiSd: return "spi-sd";
        case StorageType::None:
        default: return "none";
    }
}

const char *state_name(StorageState state) {
    switch (state) {
        case StorageState::NotPresent: return "not_present";
        case StorageState::Mounted: return "mounted";
        case StorageState::Error: return "error";
        case StorageState::Disabled:
        default: return "disabled";
    }
}

}  // namespace Storage
}  // namespace aircannect
