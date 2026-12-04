#pragma once

#include <stdint.h>

namespace aircannect::ReceiptMigration {

// Called only by the Storage worker, between foreground operations.
bool step(uint32_t now_ms);
void path_changed(const char *path);
void pause();
void release_media();

}  // namespace aircannect::ReceiptMigration
