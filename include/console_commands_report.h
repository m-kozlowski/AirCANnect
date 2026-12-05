#pragma once

#include "report_task.h"

namespace aircannect {

// Presentation cursor for one console session. A pending read does not
// advance next; disconnecting releases the immutable directory.
struct ReportConsoleList {
    std::shared_ptr<const ReportCalendarDays> days;
    SleepDayId next;
    uint32_t session = 0;
    bool single = false;
    ReportMonthRead read{};

    template <class PrintNight>
    const char *poll(ReportTask &report, PrintNight print) {
        bool pending = false;
        const auto month = report.month_snapshot(next, pending, &read);
        const char *error = read.error;
        if (!error && (report.indexed_days_snapshot() != days || (!pending && (!month || !month->find(next)))))
            error = "catalog changed; run report list again";
        if (error) {
            *this = {};
            return error;
        }
        if (month) print_page(*month, print);
        return nullptr;
    }

    template <class PrintNight>
    void print_page(const NightCatalog &month, PrintNight print) {
        for (unsigned lines = 0; lines < 4 && next.valid(); ++lines) {
            const auto *record = month.find(next);
            if (!record) break;

            print(month, *record);
            next = single ? SleepDayId{} : days->nearest(next.epoch_days() - 1, false);
        }
        if (!next.valid()) *this = {};
    }
};

}  // namespace aircannect
