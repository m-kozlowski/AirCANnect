#include "oximetry_device_identity.h"

#include <cstring>

namespace aircannect {
static const char *recorded_peer(const ReportOximetryRecording &r, char (&ble)[17]) {
    if (r.csv_bytes) return strcmp(r.source, "udp") ? r.source : "";
    return oximetry_ble_source(r.peer, ble) ? ble : "";
}

void OximetryDeviceIdentity::observe(const ReportOximetryRecording &r) {
    char ble[17];
    const char *peer = recorded_peer(r, ble);
    count(r.source, r.serial, peer, 1, r.csv_bytes ? Input::Live : Input::Clock);
}

void OximetryDeviceIdentity::observe(const char *source, const char *serial, const char *peer,
                                     uint32_t files) {
    count(source, serial, peer, files, Input::Clock);
}

void OximetryDeviceIdentity::observe_live(const char *source, const char *serial, uint32_t files) {
    if (strcmp(source, "udp")) count(source, serial, source, files, Input::Live);
}

void OximetryDeviceIdentity::count(const char *source, const char *serial, const char *peer,
                                   uint32_t files, Input input) {
    if (!*source || !*peer || !files) return;
    for (auto &binding : bindings_) {
        if (binding.source != source || binding.serial != serial || binding.peer != peer ||
            binding.input != input) continue;
        binding.files += files;
        return;
    }

    bindings_.push_back({source, serial, peer, files, input});
}

void OximetryDeviceIdentity::forget(const char *source, Input input) {
    bindings_.erase(std::remove_if(bindings_.begin(), bindings_.end(),
        [&](const auto &binding) { return binding.source == source && binding.input == input; }), bindings_.end());
}

void OximetryDeviceIdentity::forget(const ReportOximetryRecording &live) {
    const auto it = std::find_if(bindings_.begin(), bindings_.end(), [&](const auto &binding) {
        return binding.input == Input::Live && binding.source == live.source &&
            binding.serial == live.serial && binding.peer == live.source;
    });
    if (it != bindings_.end() && !--it->files) bindings_.erase(it);
}

OximetryDeviceIdentity::Resolution OximetryDeviceIdentity::resolve(
        const ReportOximetryRecording &r, char (&ble)[17]) const {
    const char *peer = recorded_peer(r, ble);
    // nullptr means conflicting observations, "" means no evidence.
    const auto unique = [&](const std::string Binding::*key, const char *value,
                            const std::string Binding::*target) -> const char * {
        const char *found = "";
        for (const auto &b : bindings_) {
            if (b.*key != value || (b.*target).empty()) continue;
            if (*found && b.*target != found) return nullptr;
            found = (b.*target).c_str();
        }
        return found;
    };

    bool conflict = false;
    if (!r.csv_bytes) {
        const auto archive_peer = unique(&Binding::source, r.source, &Binding::peer);
        if (!archive_peer) return {r.source, "", true};
        if (!*peer) peer = archive_peer;
    }
    const auto peer_serial = *peer ? unique(&Binding::peer, peer, &Binding::serial) : "";
    conflict = !peer_serial;
    const char *serial = *r.serial ? r.serial : peer_serial;

    const char *id = *peer ? peer : r.source;
    const char *suffix = "";
    if (serial && *serial && !(r.csv_bytes && !strcmp(r.source, "udp"))) {
        const char *bound = unique(&Binding::serial, serial, &Binding::peer);
        const auto reverse = bound && *bound ? unique(&Binding::peer, bound, &Binding::serial) : "";
        conflict |= !bound || !reverse;
        id = !bound ? r.source : reverse && !strcmp(reverse, serial) ? bound : serial;

        // Only a live original carries its own SN field. The serial on
        // a BIN row came from the directory or a clock observation.
        const char *number = !conflict ? serial : r.csv_bytes ? r.serial : "";
        const size_t n = strlen(number);
        if (n >= 4 && strspn(number + n - 4, "0123456789") == 4) suffix = number + n - 4;
    }
    return {id, suffix, conflict};
}

std::string_view ReportOximetryDevices::selected(std::string_view preference) const {
    std::string_view match;
    bool ambiguous = false;
    for (const auto &entry : entries) {
        if (preference == entry.device) return entry.device;
        if (preference != entry.source && preference != entry.serial) continue;

        ambiguous |= !match.empty() && match != entry.device;
        match = entry.device;
    }
    return ambiguous ? std::string_view{} : match;
}

void resolve_oximetry_devices(ReportOximetryCatalog &catalog, const OximetryDeviceIdentity &identity) {
    static_assert(ReportOximetryCatalog::BlockRows <= 16);
    const auto representatives = [](const auto &page) {
        uint16_t bits = 0;
        for (size_t i = 0; i < page.size(); ++i) {
            const auto &r = page[i];
            bool known = false;
            for (size_t j = 0; !known && j < i; ++j) {
                if (!(bits & (1u << j))) continue;
                const auto &s = page[j];
                known = bool(r.csv_bytes) == bool(s.csv_bytes) && !strcmp(r.source, s.source) &&
                        !strcmp(r.peer, s.peer) && !strcmp(r.serial, s.serial);
            }
            if (!known) bits |= 1u << i;
        }
        return bits;
    };

    auto devices = std::allocate_shared<ReportOximetryDevices>(LargeAllocator<ReportOximetryDevices>());
    for (size_t p = 0; p < catalog.blocks_.size(); ++p) {
        auto &slot = catalog.blocks_[p];
        auto bits = slot.identity_rows;
        bool dirty = !bits;
        while (bits && !dirty) {
            const auto &r = (*slot.data)[__builtin_ctz(bits)];
            char ble[17];
            dirty = !identity.resolve(r, ble).matches(r);
            bits &= bits - 1;
        }
        const auto keys = slot.identity_rows ? slot.identity_rows : representatives(*slot.data);
        for (size_t i = 0; dirty && i < slot.data->size(); ++i) {
            const auto &r = (*slot.data)[i];
            char ble[17];
            const auto resolved = identity.resolve(r, ble);
            if (!resolved.matches(r)) resolved.apply(catalog.writable(p)[i]);
        }
        slot.identity_rows = keys;

        for (auto rest = keys; rest; rest &= rest - 1) {
            const auto &r = (*slot.data)[__builtin_ctz(rest)];
            const auto known = [&](const auto &entry) {
                return !strcmp(entry.device, r.device) && !strcmp(entry.source, r.source) &&
                       !strcmp(entry.serial, r.serial);
            };
            if (std::none_of(devices->entries.begin(), devices->entries.end(), known)) {
                auto &entry = devices->entries.emplace_back();
                strcpy(entry.source, r.source);
                strcpy(entry.serial, r.serial);
                strcpy(entry.device, r.device);
            }
        }
    }
    catalog.devices_ = std::move(devices);
}

}  // namespace aircannect
