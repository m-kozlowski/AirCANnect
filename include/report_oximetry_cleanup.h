#pragma once

#include "report_oximetry_signals.h"
#include "storage_delete_port.h"
#include "storage_path_port.h"
#include "storage_bounded_file_loader.h"

namespace aircannect {

// Oximetry pass of report generation cleanup. Never enumerate the contents
// of unrelated CPAP generations or delete a path in the originals tree.
class ReportOximetryCleanup {
public:
    void begin(ReportOximetryArchive &archive, StorageScanPort &scans,
               StorageReadPort &reads, StorageRangeWritePort &ranges,
               StorageAtomicWritePort &writes, StorageDeletePort &deletes, StoragePathPort &paths);
    bool poll(bool allowed, bool pressure, uint32_t now_ms);
    bool active() const { return scan_.valid() || levels_[0].listing || entries_ || delete_id_; }
    bool deleting() const { return delete_id_ != 0 || remove_directory_.valid(); }
    bool settled() const {
        return !active() && !deleting() && (!due_ || (publication_.version && publication_.empty));
    }
    void forget_media();

private:
    enum class Phase { Select, Contents, Manifest, Verify, Delete, EmptyDirectory };
    void next();
    bool cancel();

    ReportOximetryArchive *archive_ = nullptr;
    StorageScanPort *scans_ = nullptr;
    StorageDeletePort *deletes_ = nullptr;
    StoragePathPort *paths_ = nullptr;
    ReportOximetrySignalBuilder verifier_;
    StorageBoundedFileLoader manifest_reader_;

    ReportOximetryArchive::OriginalPublication publication_;
    struct Level {
        std::shared_ptr<const StorageScanSnapshot> listing;
        size_t next = 0;
    };
    std::array<Level, 3> levels_; // years, months, days
    size_t depth_ = 0;
    std::shared_ptr<const StorageScanSnapshot> entries_, contents_;
    OperationTicket scan_, remove_directory_;
    size_t cursor_ = 0;
    uint32_t delete_id_ = 0;
    bool due_ = false, pressure_ = false, current_ = false, manifest_ = false;
    bool retry_ = false;
    uint32_t failed_at_ms_ = 0;
    bool copies_only_ = false;
    ReportOximetryPlanes planes_;
    Phase phase_ = Phase::Select;
    std::string directory_;
    ReportOximetryRecording original_;
};

}  // namespace aircannect
