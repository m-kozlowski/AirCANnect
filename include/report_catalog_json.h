#pragma once

#include "night_catalog.h"
#include "report_oximetry.h"
#include "report_signal_store_catalog.h"

namespace aircannect {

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
    std::shared_ptr<const ReportCalendarDays> oximetry_days;
    ReportOximetryCatalog::ReadDays loaded_oximetry{1, 0, false};
    uint64_t oximetry_identity = 0;
    uint32_t generation = 0;

    std::shared_ptr<const ReportSummaryPage> page(SleepDayId anchor, ReportSummaryView view) const;
    // A night or calendar needs one month; a 14-day trend can cross into a second.
    // A visible row outside the supplied months requires I/O, not an empty response.
    std::shared_ptr<const ReportSummaryPage> page(SleepDayId anchor, ReportSummaryView view,
        const NightCatalog *first, const NightCatalog *second, SleepDayId &missing,
        const uint32_t *absent_metadata = nullptr, ReportOximetryCatalog::ReadDays *wanted = nullptr) const;
    std::shared_ptr<const ReportOximetryRecording> recording(
        std::string_view source, std::string_view id, int64_t noon_s) const;
};

std::shared_ptr<const ReportCatalogJson> build_report_catalog_json(
    std::shared_ptr<const NightCatalog> catalog,
    std::shared_ptr<const ReportSignalStoreCatalog> store,
    uint32_t generation,
    std::shared_ptr<const ReportCatalogJson> previous = {},
    std::shared_ptr<const ReportOximetryCatalog> oximetry = {});

// Monthly publication already determined visibility at commit. Rows are
// supplied as immutable page leases to page(), not retained by this directory.
std::shared_ptr<const ReportCatalogJson> build_paged_report_catalog_json(
    std::shared_ptr<const ReportCalendarDays> visible,
    std::shared_ptr<const ReportSignalStoreCatalog> store, uint32_t generation,
    std::shared_ptr<const ReportCatalogJson> previous = {},
    std::shared_ptr<const ReportOximetryCatalog> oximetry = {},
    std::shared_ptr<const ReportCalendarDays> oximetry_days = {},
    ReportOximetryCatalog::ReadDays loaded = {1, 0, false}, uint64_t archive_revision = 0);

}  // namespace aircannect
