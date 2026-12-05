#pragma once

#include <stdint.h>

namespace aircannect {
class ReportTask;

namespace ReportFallbackCleanup {
// Report worker, after a durable full reconciliation.
void request(const ReportTask &report);

// Storage worker. All file handles and delete identities belong to one mount.
bool step(uint32_t now_ms);
void release_media();
}
}
