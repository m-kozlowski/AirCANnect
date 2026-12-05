#pragma once

#include <algorithm>
#include <vector>

#include "large_allocator.h"
#include "calendar_utils.h"
#include "sleep_day_id.h"

namespace aircannect {

// Nonempty 32-day blocks only. Finding the next available day does not walk
// the gap, even if a ring has no recording for several years.
struct ReportCalendarDays {
    struct Block { int32_t key; uint32_t bits; };
    std::vector<Block, LargeAllocator<Block>> blocks;
    size_t size() const { return count_; }

    auto locate(int32_t key) const {
        return std::lower_bound(blocks.begin(), blocks.end(), key,
            [](const Block &b, int32_t k) { return b.key < k; });
    }

    bool contains(SleepDayId day) const {
        const auto key = day.epoch_days() >> 5;
        const auto it = locate(key);
        return it != blocks.end() && it->key == key && (it->bits & (1u << (day.epoch_days() & 31)));
    }

    void set(SleepDayId day, bool present) {
        const auto key = day.epoch_days() >> 5;
        const auto bit = 1u << (day.epoch_days() & 31);
        auto it = blocks.begin() + (locate(key) - blocks.cbegin());
        if (it == blocks.end() || it->key != key) {
            if (present) {
                blocks.insert(it, {key, bit});
                ++count_;
            }
        } else if (present && !(it->bits & bit)) {
            it->bits |= bit;
            ++count_;
        } else if (!present && (it->bits & bit)) {
            if (!(it->bits &= ~bit)) blocks.erase(it);
            --count_;
        }
    }

    void set_month_days(unsigned year, unsigned month, uint32_t affected, uint32_t visible) {
        const auto first = calendar_days_from_civil(year, month, 1);
        while (affected) {
            const auto offset = __builtin_ctz(affected);
            const auto bit = uint32_t(1) << offset;
            SleepDayId day;
            SleepDayId::from_epoch_days(first + offset, day);
            set(day, visible & bit);
            affected &= ~bit;
        }
    }

    SleepDayId nearest(int32_t epoch, bool forward) const {
        const auto key = epoch >> 5;
        auto it = locate(key);
        uint32_t bits = 0;
        if (it != blocks.end() && it->key == key) {
            bits = it->bits & (forward ? UINT32_MAX << (epoch & 31) : UINT32_MAX >> (31 - (epoch & 31)));
            if (!bits && forward) ++it;
        }
        if (!bits) {
            if (forward && it == blocks.end()) return {};
            if (!forward && it == blocks.begin()) return {};
            if (!forward) --it;
            bits = it->bits;
        }
        const auto offset = forward ? __builtin_ctz(bits) : 31 - __builtin_clz(bits);
        SleepDayId result;
        SleepDayId::from_epoch_days(it->key * 32 + offset, result);
        return result;
    }

private:
    size_t count_ = 0;
};

}  // namespace aircannect
