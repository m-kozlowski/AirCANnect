#pragma once

#include "report_oximetry_catalog.h"

namespace aircannect {

// Evidence has device/peer cardinality, not recording cardinality.
// Collect the accepted evidence before resolving rows from separate months.
class OximetryDeviceIdentity {
public:
    void observe(const ReportOximetryRecording &row);
    void observe(const char *source, const char *serial, const char *peer, uint32_t files);
    void observe_live(const char *source, const char *serial, uint32_t files);
    enum class Input { Clock, Live };
    void forget(const char *source, Input input);
    void forget(const ReportOximetryRecording &live);
    struct Resolution {
        const char *device, *number;
        bool conflict;
        bool matches(const ReportOximetryRecording &row) const {
            return !strcmp(row.device, device) && !strcmp(row.short_serial, number) &&
                row.identity_conflict == conflict;
        }
        void apply(ReportOximetryRecording &row) const {
            strcpy(row.device, device);
            strcpy(row.short_serial, number);
            row.identity_conflict = conflict;
        }
    };
    Resolution resolve(const ReportOximetryRecording &row, char (&ble)[17]) const;

private:
    struct Binding {
        std::string source, serial, peer;
        uint32_t files;
        Input input;
    };
    void count(const char *source, const char *serial, const char *peer, uint32_t files, Input input);
    std::vector<Binding, LargeAllocator<Binding>> bindings_;
};

void resolve_oximetry_devices(ReportOximetryCatalog &catalog, const OximetryDeviceIdentity &identity);

}  // namespace aircannect
