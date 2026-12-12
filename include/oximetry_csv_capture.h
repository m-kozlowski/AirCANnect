#pragma once

#include "oximetry_hub.h"
#include "report_oximetry.h"

namespace aircannect::OximetryCsv {

// Producer calls do not access the filesystem.
void observe(const OximetrySample &sample, int64_t utc_ms, int32_t device_offset_minutes);
ReportOximetryArchive::CsvDay convert_day(std::shared_ptr<const ReportOximetryCatalog> page);
void pause(bool paused);
bool drained();
uint32_t lost_rows();

}  // namespace aircannect::OximetryCsv
