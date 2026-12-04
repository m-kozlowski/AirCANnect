#include "report_oximetry.h"

#include <cstring>
#include <map>

namespace aircannect {
namespace {
// An empty value is conflicting evidence, never a last-observation-wins link.
using Links = std::map<std::string, std::string, std::less<>,
                       LargeAllocator<std::pair<const std::string, std::string>>>;

void link(Links &links, const char *key, const char *value) {
    if (!*key || !*value) return;
    auto it = links.lower_bound(key);
    if (it == links.end() || it->first != key) links.emplace_hint(it, key, value);
    else if (it->second != value) it->second.clear();
}

const char *lookup(const Links &links, const char *key) {
    const auto it = links.find(key);
    return it == links.end() ? "" : it->second.c_str();
}

const char *recorded_peer(const ReportOximetryRecording &r, char (&ble)[17]) {
    if (r.csv_bytes) return strcmp(r.source, "udp") ? r.source : "";
    return oximetry_ble_source(r.peer, ble) ? ble : "";
}
}  // namespace

void resolve_oximetry_devices(ReportOximetryCatalog &catalog) {
    Links peer_for_archive, peer_for_serial, serial_for_peer;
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

    for (const auto &slot : catalog.blocks_) {
        auto bits = slot.identity_rows ? slot.identity_rows : representatives(*slot.data);
        for (; bits; bits &= bits - 1) {
            const auto &r = (*slot.data)[__builtin_ctz(bits)];
            char ble[17];
            const char *peer = recorded_peer(r, ble);
            if (!r.csv_bytes) link(peer_for_archive, r.source, peer);
            link(peer_for_serial, r.serial, peer);
            link(serial_for_peer, peer, r.serial);
        }
    }

    const auto resolve = [&](const auto &r, char (&ble)[17]) {
        const char *peer = recorded_peer(r, ble);
        if (!r.csv_bytes && !*peer) peer = lookup(peer_for_archive, r.source);
        const char *serial = r.serial;
        if (!*serial && *peer) serial = lookup(serial_for_peer, peer);

        const char *id = *peer ? peer : r.source;
        const char *suffix = "";
        if (*serial && !(r.csv_bytes && !strcmp(r.source, "udp"))) {
            const char *bound = lookup(peer_for_serial, serial);
            id = *bound && !strcmp(lookup(serial_for_peer, bound), serial) ? bound : serial;

            const size_t n = strlen(serial);
            if (n >= 4 && strspn(serial + n - 4, "0123456789") == 4)
                suffix = serial + n - 4;
        }
        return std::make_pair(id, suffix);
    };

    for (size_t p = 0; p < catalog.blocks_.size(); ++p) {
        auto &slot = catalog.blocks_[p];
        auto bits = slot.identity_rows;
        bool dirty = !bits;
        while (bits && !dirty) {
            const auto &r = (*slot.data)[__builtin_ctz(bits)];
            char ble[17];
            const auto [id, suffix] = resolve(r, ble);
            dirty = strcmp(r.device, id) || strcmp(r.short_serial, suffix);
            bits &= bits - 1;
        }
        if (!dirty) continue;

        const auto keys = slot.identity_rows ? slot.identity_rows : representatives(*slot.data);
        for (size_t i = 0; i < slot.data->size(); ++i) {
            const auto &r = (*slot.data)[i];
            char ble[17];
            const auto [id, suffix] = resolve(r, ble);
            if (!strcmp(r.device, id) && !strcmp(r.short_serial, suffix)) continue;
            auto &updated = catalog.writable(p)[i];
            strcpy(updated.device, id);
            strcpy(updated.short_serial, suffix);
        }
        slot.identity_rows = keys;
    }
}
}  // namespace aircannect
