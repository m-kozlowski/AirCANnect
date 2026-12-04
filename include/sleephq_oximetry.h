#pragma once

#include "oximetry_archive.h"
#include "report_oximetry.h"

namespace aircannect {

struct OximetrySensorDevice;

// Storage receipts are collected before selection, including receipts for a
// different representation of the same ring. No report tiles are needed.
class SleepHqOximetryPlan {
public:
    using Catalog = std::shared_ptr<const ReportOximetryCatalog>;
    using CatalogProvider = Catalog (*)();
    using SavedSensor = OximetrySensorDevice (*)(const char *ble_source_id);
    static constexpr size_t UploadNameSize = sizeof("O2Ring 0000_YYYYMMDDhhmmss.csv");

    void begin(Catalog catalog, std::string_view preference = "auto", std::string_view day = {},
               bool prefer_bin = false);
    const char *next_source();
    const char *inventory_day() const { return inventory_day_[0] ? inventory_day_ : nullptr; }
    void start_uploads();
    void resume_source_on_upload() { files_[cursor_ - 1].resume_import = true; }
    bool inspect(const char *path, bool confirmed);
    const ReportOximetryRecording *ring_csv(const char *path);
    void upload_name(const char *path, char (&name)[UploadNameSize], SavedSensor saved = nullptr);
    bool eligible(const char *path, int64_t now, SavedSensor saved);
    bool collecting() const { return collecting_; }
    int64_t next_deadline() const { return deadline_; }

private:
    struct File {
        const ReportOximetryRecording *record;
        OximetryArchiveFile upload = OximetryArchiveFile::Other;
        bool confirmed = false;
        bool resume_import = false;
    };
    File *find(const char *path, OximetryArchiveFile &kind);

    Catalog catalog_;
    std::vector<File, LargeAllocator<File>> files_;
    size_t cursor_ = 0;
    bool collecting_ = true;
    bool scoped_ = false;
    bool prefer_bin_ = false;
    char inventory_day_[9]{};
    int64_t deadline_ = 0;
};

}  // namespace aircannect
