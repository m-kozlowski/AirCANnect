#pragma once

#include <cassert>
#include <cstddef>
#include <freertos/FreeRTOS.h>

#include "operation_outcome.h"

namespace aircannect {

enum class StorageSlotAction : uint8_t { None, Cancel, Abandon };

struct StorageSlotCounts {
    unsigned active = 0;
    unsigned completed = 0;
    unsigned pending = 0;
};

// One entry per outstanding ticket, from admission until collection. This
// lock protects only ticket metadata. The owner never holds it during I/O.
template <size_t Capacity>
class StorageSlotReleases {
public:
    void admit(OperationTicket ticket) {
        portENTER_CRITICAL(&mux_);
        Entry *entry = find({});
        assert(entry);
        *entry = {ticket, StorageSlotAction::None, false};
        portEXIT_CRITICAL(&mux_);
    }

    bool request(OperationTicket ticket,
                 StorageSlotAction action = StorageSlotAction::Abandon) {
        if (!ticket.valid()) return false;
        portENTER_CRITICAL(&mux_);
        Entry *entry = find(ticket);
        const bool accepted = entry &&
            (!entry->completed || action == StorageSlotAction::Abandon);
        if (accepted && entry->action != StorageSlotAction::Abandon) {
            entry->action = action;
        }
        portEXIT_CRITICAL(&mux_);
        return accepted;
    }

    StorageSlotAction action(OperationTicket ticket) {
        portENTER_CRITICAL(&mux_);
        const Entry *entry = find(ticket);
        const auto result = entry ? entry->action : StorageSlotAction::None;
        portEXIT_CRITICAL(&mux_);
        return result;
    }

    // An abandoned job has no recipient. Cancellation still publishes a result.
    StorageSlotAction finish(OperationTicket ticket) {
        portENTER_CRITICAL(&mux_);
        Entry *entry = find(ticket);
        assert(entry);
        const auto result = entry->action;
        if (result == StorageSlotAction::Abandon) {
            *entry = {};
        } else {
            entry->completed = true;
            entry->action = StorageSlotAction::None;
        }
        portEXIT_CRITICAL(&mux_);
        return result;
    }

    // Collection and abandonment compete for the same ticket.
    bool remove(OperationTicket ticket, StorageSlotAction expected) {
        portENTER_CRITICAL(&mux_);
        Entry *entry = find(ticket);
        const bool removed = entry && entry->action == expected;
        if (removed) *entry = {};
        portEXIT_CRITICAL(&mux_);
        return removed;
    }

    StorageSlotCounts counts() const {
        StorageSlotCounts out;
        portENTER_CRITICAL(&mux_);
        for (const auto &entry : entries_) {
            if (!entry.ticket.valid()) continue;
            if (entry.completed) ++out.completed;
            else ++out.active;
            if (entry.action != StorageSlotAction::None) ++out.pending;
        }
        portEXIT_CRITICAL(&mux_);
        return out;
    }

    void reset() {
        portENTER_CRITICAL(&mux_);
        for (auto &entry : entries_) entry = {};
        portEXIT_CRITICAL(&mux_);
    }

private:
    struct Entry {
        OperationTicket ticket;
        StorageSlotAction action;
        bool completed;
    };

    Entry *find(OperationTicket ticket) {
        for (auto &entry : entries_) {
            if (entry.ticket == ticket) return &entry;
        }
        return nullptr;
    }

    mutable portMUX_TYPE mux_ = portMUX_INITIALIZER_UNLOCKED;
    Entry entries_[Capacity]{};
};

}  // namespace aircannect
