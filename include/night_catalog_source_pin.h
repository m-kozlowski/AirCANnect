#pragma once

#include "night_catalog_store_service.h"

namespace aircannect {

// Keep the description selected by the monthly index outside the namespace
// an older firmware rewrites. A missing description is not an empty night.
class NightCatalogSourcePin {
public:
    enum class State { Idle, Check, Legacy, Submit, Write, Ready, Unavailable, Failed };
    ~NightCatalogSourcePin() { cancel(); }
    void begin(StorageReadPort &reads, StorageAtomicWritePort &writes);
    bool start(std::shared_ptr<const NightCatalog> page, SleepDayId day, uint32_t generation,
               bool first_adoption, StorageWritePayload accepted_wire = {});
    bool poll();
    void cancel();
    State state() const { return state_; }
    const char *error() const { return state_ == State::Failed ? error_ : ""; }
    std::shared_ptr<const NightCatalog> take_recovered() { return std::move(recovered_); }

private:
    void finish(State state, const char *error = nullptr);
    NightCatalogStoreService reader_;
    StorageAtomicWritePort *writes_ = nullptr;
    std::shared_ptr<const NightCatalog> page_;
    std::shared_ptr<const NightCatalog> recovered_;
    const NightCatalogRecord *row_ = nullptr;
    StorageAtomicWriteCommand write_;
    OperationTicket ticket_;
    uint32_t generation_ = 0;
    bool requested_ = false;
    bool adopt_external_ = false;
    State state_ = State::Idle;
    char error_[AC_STORAGE_ERROR_MAX] = {};
};

}  // namespace aircannect
