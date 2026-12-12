#pragma once

#include <algorithm>
#include <cstddef>
#include <utility>

namespace aircannect {

// Both report catalogs store immutable records in descending sleep-day order.
// Equal addresses belong to the same retained block, even after an insertion
// shifted that block to a different position in the other snapshot.
template<typename Catalog, typename Visitor>
void visit_report_catalog_changes(const Catalog *before, const Catalog *after, Visitor visit) {
    if (before == after) return;

    struct Cursor {
        const Catalog *catalog;
        size_t index = 0, remaining = 0;
        decltype(std::declval<const Catalog &>().record(0)) row = nullptr;

        void advance(size_t count) {
            index += count;
            remaining -= count;
            if (remaining) row += count;
            else row = catalog ? catalog->contiguous_records(index, remaining) : nullptr;
        }
    };

    Cursor old{before}, next{after};
    old.advance(0);
    next.advance(0);
    while (old.row || next.row) {
        if (old.row == next.row) {
            const auto shared = std::min(old.remaining, next.remaining);
            old.advance(shared);
            next.advance(shared);
        } else if (!next.row || (old.row && next.row->sleep_day < old.row->sleep_day)) {
            visit(old.row, decltype(next.row){});
            old.advance(1);
        } else if (!old.row || old.row->sleep_day < next.row->sleep_day) {
            visit(decltype(old.row){}, next.row);
            next.advance(1);
        } else {
            visit(old.row, next.row);
            old.advance(1);
            next.advance(1);
        }
    }
}

}  // namespace aircannect
