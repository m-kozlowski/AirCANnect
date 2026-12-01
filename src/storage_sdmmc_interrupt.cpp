#include "storage_io_diagnostics.h"

#if AC_STORAGE_SDMMC_ENABLED
#include <atomic>
#include <esp_intr_alloc.h>
#include <esp_ipc.h>
#include <freertos/FreeRTOS.h>
#include <soc/interrupts.h>

extern "C" esp_err_t __real_esp_intr_alloc(int, int, intr_handler_t, void *, intr_handle_t *);

namespace aircannect::Storage {
namespace {

constexpr int InterruptCore = 0;
std::atomic<int> last_core{-1};

struct Allocation {
    int flags;
    intr_handler_t handler;
    void *arg;
    intr_handle_t *handle;
    esp_err_t result = ESP_FAIL;
};

void allocate_sdmmc_interrupt(void *context) {
    auto &a = *static_cast<Allocation *>(context);
    a.result = __real_esp_intr_alloc(ETS_SDIO_HOST_INTR_SOURCE, a.flags,
                                     a.handler, a.arg, a.handle);
}

}  // namespace

int last_sdmmc_irq_core() {
    return last_core.load(std::memory_order_relaxed);
}

extern "C" esp_err_t __wrap_esp_intr_alloc(int source, int flags, intr_handler_t handler,
                                          void *arg, intr_handle_t *handle) {
    if (source != ETS_SDIO_HOST_INTR_SOURCE)
        return __real_esp_intr_alloc(source, flags, handler, arg, handle);

    Allocation a{flags, handler, arg, handle};
    if (xPortGetCoreID() == InterruptCore) {
        allocate_sdmmc_interrupt(&a);
    } else {
        const auto err = esp_ipc_call_blocking(InterruptCore, allocate_sdmmc_interrupt, &a);
        if (err != ESP_OK) return err;
    }

    if (a.result == ESP_OK && handle) {
        last_core.store(esp_intr_get_cpu(*handle), std::memory_order_relaxed);
    }
    return a.result;
}

}  // namespace aircannect::Storage
#endif
