#include "board_storage.h"

#ifdef ARDUINO
#include <ff.h>
#include <diskio_impl.h>
#include <diskio_sdmmc.h>
#include <esp_heap_caps.h>
#if AC_STORAGE_SDMMC_ENABLED
#include <driver/sdmmc_host.h>
#include <esp_memory_utils.h>
#endif

#include <algorithm>
#include <cstring>
#include <iterator>
#include <type_traits>

#include "debug_log.h"
#include "memory_manager.h"
#include "storage_io_diagnostics.h"

extern "C" void __real_ff_diskio_register(BYTE, const ff_diskio_impl_t *);
extern "C" esp_err_t __real_sdmmc_wait_for_idle(sdmmc_card_t *, uint32_t);

extern "C" esp_err_t __real_sdmmc_read_sectors(sdmmc_card_t *, void *, size_t, size_t);
extern "C" esp_err_t __real_sdmmc_write_sectors(sdmmc_card_t *, const void *, size_t, size_t);

namespace aircannect::Storage {
#if AC_STORAGE_SDMMC_ENABLED
namespace {

// Local FAT I/O is serialized by FatFs. USB raw access begins after unregister.
constexpr size_t SectorBytes = 512;
constexpr size_t Slots = 64;
struct Sector {
    LBA_t lba;
    uint32_t age;
};

struct CachedContents {
    uint32_t clock_tick;
    BYTE data[Slots][SectorBytes];
};

Sector sectors[Slots];
CachedContents *contents = nullptr;

// FatFs serializes I/O on this volume, so reads and writes share one DMA sector.
BYTE *dma_sector = nullptr;
BYTE drive = 0xff;
bool mounting = false;
esp_err_t cmd13_error = ESP_OK;
esp_err_t driver_error = ESP_OK;

portMUX_TYPE history_lock = portMUX_INITIALIZER_UNLOCKED;
SdmmcErrors history;
ff_diskio_impl_t physical;

void invalidate() {
    for (size_t i = 0; i < Slots; ++i) sectors[i].age = 0;
    if (contents) contents->clock_tick = 0;
}

void record_failure(bool write, DWORD lba, UINT count) {
    const SdmmcError error{
        millis(), lba, count,
        heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA),
        driver_error, cmd13_error, write
    };

    portENTER_CRITICAL(&history_lock);
    if (history.total == 0) history.first = error;
    const size_t used = std::min<size_t>(history.total, std::size(history.recent) - 1);
    memmove(history.recent + 1, history.recent, used * sizeof(error));
    history.recent[0] = error;
    if (history.total < UINT32_MAX) ++history.total;
    portEXIT_CRITICAL(&history_lock);

    char line[160];
    format_sdmmc_error(line, sizeof(line), error);
    Log::logf_without_file(CAT_STORAGE, LOG_ERROR, "[SDMMC] %s\n", line);
}

DSTATUS initialize(BYTE disk) {
    invalidate();
    return physical.init(disk);
}

DSTATUS status(BYTE disk) {
    const auto result = physical.status(disk);
    if (result) invalidate();
    return result;
}

template <typename Buffer, typename Operation>
DRESULT transfer(BYTE disk, Buffer *data, DWORD lba, UINT count, Operation operation) {
    constexpr bool writing = std::is_const_v<Buffer>;
    const bool stage = dma_sector && count && (
#if !SOC_SDMMC_PSRAM_DMA_CAPABLE
        esp_ptr_external_ram(data) ||
#endif
        !sdmmc_host_check_buffer_alignment(SDMMC_HOST_SLOT_1, data, size_t(count) * SectorBytes));

    const UINT chunk = stage ? 1 : count;
    do {
        if constexpr (writing) {
            if (stage) memcpy(dma_sector, data, SectorBytes);
        }

        driver_error = ESP_OK;
        cmd13_error = ESP_OK;
        const auto io = operation(disk, stage ? dma_sector : data, lba, chunk);
        const auto result = (contents || dma_sector) && cmd13_error != ESP_OK ? RES_ERROR : io;
        if (result != RES_OK) {
            record_failure(writing, lba, chunk);
            return result;
        }

        if (!stage) break;
        if constexpr (!writing) memcpy(data, dma_sector, SectorBytes);

        data += SectorBytes;
        ++lba;
    } while (--count);

    return RES_OK;
}

DRESULT read(BYTE disk, BYTE *output, DWORD lba, UINT count) {
    Sector *victim = nullptr;
    if (contents && count == 1) {
        if (contents->clock_tick == UINT32_MAX) invalidate();
        victim = sectors;

        for (size_t i = 0; i < Slots; ++i) {
            auto &slot = sectors[i];
            if (slot.age && slot.lba == lba) {
                memcpy(output, contents->data[i], SectorBytes);
                slot.age = ++contents->clock_tick;
                return RES_OK;
            }
            if (slot.age < victim->age) victim = &slot;
        }
    }

    const auto result = transfer(disk, output, lba, count, physical.read);
    if (result != RES_OK) {
        invalidate();
    } else if (victim) {
        memcpy(contents->data[victim - sectors], output, SectorBytes);
        victim->lba = lba;
        victim->age = ++contents->clock_tick;
    }
    return result;
}

DRESULT write(BYTE disk, const BYTE *input, DWORD lba, UINT count) {
    const auto result = transfer(disk, input, lba, count, physical.write);
    if (!contents) return result;

    if (result != RES_OK || contents->clock_tick > UINT32_MAX - Slots) {
        invalidate();
        return result;
    }

    for (size_t i = 0; i < Slots; ++i) {
        auto &slot = sectors[i];
        if (slot.age && slot.lba >= lba && slot.lba - lba < count) {
            memcpy(contents->data[i], input + (slot.lba - lba) * SectorBytes, SectorBytes);
            slot.age = ++contents->clock_tick;
        }
    }
    return result;
}

DRESULT ioctl(BYTE disk, BYTE command, void *data) {
    const auto result = physical.ioctl(disk, command, data);
    if (command == CTRL_TRIM || result != RES_OK) invalidate();
    return result;
}

const ff_diskio_impl_t cached = {initialize, status, read, write, ioctl};
}  // namespace

SdmmcErrors sdmmc_errors() {
    portENTER_CRITICAL(&history_lock);
    const auto snapshot = history;
    portEXIT_CRITICAL(&history_lock);
    return snapshot;
}

void format_sdmmc_error(char *line, size_t capacity, const SdmmcError &error) {
    snprintf(line, capacity,
             "ms=%lu op=%s lba=%lu count=%lu driver=0x%x cmd13=0x%x largest_dma=%lu",
             (unsigned long)error.occurred_ms, error.write ? "write" : "read",
             (unsigned long)error.lba, (unsigned long)error.count,
             (unsigned)error.driver_error, (unsigned)error.cmd13_error,
             (unsigned long)error.largest_dma);
}

void set_sdmmc_mount_in_progress(bool value) {
    mounting = value;
}
#endif

extern "C" esp_err_t __wrap_sdmmc_read_sectors(sdmmc_card_t *card, void *data,
                                               size_t sector, size_t count) {
    const auto error = __real_sdmmc_read_sectors(card, data, sector, count);
#if AC_STORAGE_SDMMC_ENABLED
    if (error != ESP_OK && drive != 0xff && ff_diskio_get_pdrv_card(card) == drive) {
        driver_error = error;
    }
#endif
    return error;
}

extern "C" esp_err_t __wrap_sdmmc_write_sectors(sdmmc_card_t *card, const void *data,
                                                size_t sector, size_t count) {
    const auto error = __real_sdmmc_write_sectors(card, data, sector, count);
#if AC_STORAGE_SDMMC_ENABLED
    if (error != ESP_OK && drive != 0xff && ff_diskio_get_pdrv_card(card) == drive) {
        driver_error = error;
    }
#endif
    return error;
}

extern "C" esp_err_t __wrap_sdmmc_wait_for_idle(sdmmc_card_t *card, uint32_t status) {
    const auto error = __real_sdmmc_wait_for_idle(card, status);
#if AC_STORAGE_SDMMC_ENABLED
    // IDF can return the data command's earlier success on a failed CMD13.
    if (error != ESP_OK && drive != 0xff && ff_diskio_get_pdrv_card(card) == drive) {
        cmd13_error = error;
        invalidate();
    }
#endif
    return error;
}

extern "C" void __wrap_ff_diskio_register(BYTE disk, const ff_diskio_impl_t *ops) {
#if AC_STORAGE_SDMMC_ENABLED
    if (disk == drive) {
        Memory::free(dma_sector);
        dma_sector = nullptr;
        Memory::free(contents);
        contents = nullptr;
        drive = 0xff;
    }

    WORD bytes = 0;
    if (mounting && ops && ops->ioctl(disk, GET_SECTOR_SIZE, &bytes) == RES_OK &&
        bytes == SectorBytes) {
        contents = static_cast<CachedContents *>(Memory::alloc_large(sizeof(CachedContents), false));
        dma_sector = static_cast<BYTE *>(Memory::alloc_dma(SectorBytes));
        if (!dma_sector) {
            Log::logf_without_file(CAT_STORAGE, LOG_WARN,
                                  "[SDMMC] DMA sector unavailable; using SDK allocation\n");
        }

        physical = *ops;
        drive = disk;
        invalidate();
        ops = &cached;
    }
#endif

    __real_ff_diskio_register(disk, ops);
}
}  // namespace aircannect::Storage
#endif
