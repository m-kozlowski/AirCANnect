#pragma once

#include "night_catalog.h"
#include "report_oximetry.h"
#include "report_signal_store_catalog.h"

namespace aircannect {

struct ReportCalendarDays;
struct ReportRecordingDays;
enum class ReportSummaryView { Night, Month, Trend };

struct ReportSummaryPage {
    std::vector<uint8_t, LargeAllocator<uint8_t>> bytes;
    char etag[48]{};
};

struct ReportCatalogJson {
    std::shared_ptr<const NightCatalog> catalog;
    std::shared_ptr<const ReportSignalStoreCatalog> store;
    std::shared_ptr<const ReportOximetryCatalog> oximetry;
    std::shared_ptr<const ReportCalendarDays> therapy_days;
    std::shared_ptr<const ReportRecordingDays> recording_days;
    uint64_t oximetry_identity = 0;
    uint32_t generation = 0;

    std::shared_ptr<const ReportSummaryPage> page(SleepDayId anchor, ReportSummaryView view) const;
    const ReportOximetryRecording *recording(std::string_view source, std::string_view id,
                                             int64_t noon_s) const;
};

std::shared_ptr<const ReportCatalogJson> build_report_catalog_json(
    std::shared_ptr<const NightCatalog> catalog,
    std::shared_ptr<const ReportSignalStoreCatalog> store,
    uint32_t generation,
    std::shared_ptr<const ReportCatalogJson> previous = {},
    std::shared_ptr<const ReportOximetryCatalog> oximetry = {});

}  // namespace aircannect
