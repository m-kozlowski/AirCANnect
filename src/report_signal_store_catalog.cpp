#include "report_signal_store_catalog.h"

#include <algorithm>
#include <iterator>
#include <new>
#include <utility>

#include "large_allocator.h"

namespace aircannect {

bool report_calendar_saved_night_visible(SourceRevision revision,
                                         const ReportSignalStoreCatalogRecord &saved) {
    constexpr uint8_t summary = NIGHT_CATALOG_SOURCE_SUMMARY_FALLBACK | NIGHT_CATALOG_SOURCE_SUMMARY_EXPIRED;
    return !(saved.flags & REPORT_SIGNAL_STORE_NIGHT_TIME_UNRESOLVED) &&
        ((saved.source_flags & ~summary) || saved.source_revision != revision);
}

bool report_calendar_night_visible(const NightCatalogRecord &night,
                                   const ReportSignalStoreCatalog *store, bool *needs_metadata) {
    if (needs_metadata) *needs_metadata = false;
    if (night.unresolved_history) return false;
    if ((night.source_flags & ~NIGHT_CATALOG_SOURCE_SUMMARY_EXPIRED) != NIGHT_CATALOG_SOURCE_SUMMARY_FALLBACK ||
        night.session_count || night.metrics.valid_mask) return true;

    const auto *stored = store ? store->find(night.sleep_day) : nullptr;
    if (needs_metadata) *needs_metadata = !stored;
    return stored && report_calendar_saved_night_visible(night.source_revision, *stored);
}

ReportSignalStoreCatalogRecord ReportSignalStoreCatalogBuilder::project(
    const ReportSignalStoreMetadata &input) {
    ReportSignalStoreCatalogRecord record;
    const auto &night = input.view.night;
    record.sleep_day = night.sleep_day;
    record.source_revision = night.source_revision;
    record.generation = night.generation;
    record.rejected_source_revision = night.rejected_source_revision;
    record.flags = night.flags;
    record.metadata_size = input.metadata ? input.metadata->size() : 0;
    record.compression_version = night.compression_version;
    record.source_flags = night.source_flags;
    record.checkpoint_slot = night.checkpoint_slot;

    const auto &m = night.metrics;
    const auto &s = night.statistics;
    record.duration_minutes =
        (m.valid_mask & (1u << static_cast<unsigned>(NightCatalogMetric::DurationMinutes)))
        ? m.duration_minutes : (night.closed_therapy_duration_ms + 30000) / 60000;

    const int32_t values[] = {m.ahi_milli, m.ipap_mean_milli,
        m.leak_mean_milli, s.tidal_volume.mean_milli, s.minute_ventilation.mean_milli};
    const bool valid[] = {(m.valid_mask & 1u) != 0,
        (m.valid_mask & REPORT_NIGHT_METRIC_IPAP_MEAN) != 0,
        (m.valid_mask & REPORT_NIGHT_METRIC_LEAK_MEAN) != 0,
        s.tidal_volume.valid, s.minute_ventilation.valid};
    for (size_t i = 0; i < 5; ++i) {
        record.trend_values[i] = values[i];
        if (valid[i]) record.trend_valid_mask |= 1u << i;
    }
    return record;
}

bool ReportSignalStoreCatalog::put(const ReportSignalStoreCatalogRecord &record, bool replace) {
    const auto day = record.sleep_day;
    const auto key = day.epoch_days() >> 5;
    const size_t i = block_for(day);

    if (i == blocks_.size() || blocks_[i].key != key) {
        const size_t first = i == blocks_.size() ? size() : blocks_[i].first;
        auto rows = std::allocate_shared<Records>(LargeAllocator<Records>());
        blocks_.insert(blocks_.begin() + i, {key, first, std::move(rows)});
    }

    auto &rows = blocks_[i].rows;
    if (!rows.unique()) rows = std::allocate_shared<Records>(LargeAllocator<Records>(), *rows);

    auto pos = std::lower_bound(rows->begin(), rows->end(), day,
        [](const auto &row, SleepDayId id) { return id < row.sleep_day; });
    if (pos != rows->end() && pos->sleep_day == day) {
        if (replace) *pos = record;
        return replace;
    }

    rows->insert(pos, record);
    ++record_count_;
    for (size_t j = i + 1; j < blocks_.size(); ++j) ++blocks_[j].first;
    return true;
}

size_t ReportSignalStoreCatalog::storage_bytes() const {
    size_t bytes = blocks_.capacity() * sizeof(Block);
    for (const auto &block : blocks_) bytes += block.rows->capacity() * sizeof(ReportSignalStoreCatalogRecord);
    return bytes;
}

size_t ReportSignalStoreCatalog::block_for(SleepDayId day) const {
    return std::lower_bound(blocks_.begin(), blocks_.end(), day.epoch_days() >> 5,
        [](const Block &b, int32_t key) { return b.key > key; }) - blocks_.begin();
}

const ReportSignalStoreCatalogRecord *ReportSignalStoreCatalog::record(size_t index) const {
    size_t count;
    return contiguous_records(index, count);
}

const ReportSignalStoreCatalogRecord *ReportSignalStoreCatalog::contiguous_records(
    size_t index, size_t &count) const {
    count = 0;
    if (index >= size()) return nullptr;
    auto b = std::upper_bound(blocks_.begin(), blocks_.end(), index,
        [](size_t i, const Block &block) { return i < block.first; });
    --b;
    count = b->rows->size() - (index - b->first);
    return &(*b->rows)[index - b->first];
}

const ReportSignalStoreCatalogRecord *ReportSignalStoreCatalog::find(SleepDayId day) const {
    const auto i = block_for(day);
    if (i == blocks_.size() || blocks_[i].key != (day.epoch_days() >> 5)) return nullptr;
    const auto &rows = *blocks_[i].rows;
    const auto it = std::lower_bound(rows.begin(), rows.end(), day,
        [](const auto &row, SleepDayId key) { return key < row.sleep_day; });
    return it != rows.end() && it->sleep_day == day ? &*it : nullptr;
}

bool ReportSignalStoreCatalog::ready(
    SleepDayId sleep_day,
    SourceRevision source_revision) const {
    const ReportSignalStoreCatalogRecord *record = find(sleep_day);
    return record && record->source_revision == source_revision &&
        !(record->flags & REPORT_SIGNAL_STORE_NIGHT_TIME_UNRESOLVED);
}

const ReportSignalStoreMetadata *ReportSignalStoreCatalog::cached(SleepDayId day) const {
    for (const auto &entry : cache_) {
        if (entry && entry->view.night.sleep_day == day) return entry.get();
    }
    return nullptr;
}

size_t ReportSignalStoreCatalog::metadata_bytes() const {
    size_t bytes = 0;
    for (const auto &entry : cache_) {
        if (entry) bytes += entry->metadata->size() + sizeof(*entry);
    }
    return bytes;
}

void ReportSignalStoreCatalog::copy_cache(const ReportSignalStoreCatalog &source) {
    size_t count = 0;
    for (const auto &entry : source.cache_) {
        if (entry && find(entry->view.night.sleep_day)) cache_[count++] = entry;
    }
}

void ReportSignalStoreCatalog::remember(const ReportSignalStoreMetadata &metadata) {
    if (!metadata.metadata) return;

    const auto day = metadata.view.night.sleep_day;
    for (auto &entry : cache_) {
        if (entry && entry->view.night.sleep_day == day) entry.reset();
    }
    // The newest accepted night always fits; older cache entries are optional.
    auto next = std::allocate_shared<ReportSignalStoreMetadata>(
        LargeAllocator<ReportSignalStoreMetadata>(), metadata);
    size_t bytes = metadata.metadata->size();
    size_t output = 1;
    for (size_t i = 0; i < CacheEntries; ++i) {
        auto entry = std::move(cache_[i]);
        if (!entry || output >= CacheEntries ||
            bytes + entry->metadata->size() > CacheBytes) continue;
        bytes += entry->metadata->size();
        // Compact towards the front, then shift once to insert the new entry.
        cache_[output - 1] = std::move(entry);
        ++output;
    }
    for (size_t i = output - 1; i > 0; --i) cache_[i] = std::move(cache_[i - 1]);
    cache_[0] = std::move(next);
    for (size_t i = output; i < CacheEntries; ++i) cache_[i].reset();
}

std::shared_ptr<const ReportSignalStoreCatalog>
ReportSignalStoreCatalogBuilder::build(
    const ReportSignalStoreCatalogInput *inputs,
    size_t input_count) try {
    if (input_count > 0 && !inputs) return {};

    auto catalog = std::allocate_shared<ReportSignalStoreCatalog>(
        LargeAllocator<ReportSignalStoreCatalog>());
    for (size_t i = 0; i < input_count; ++i) {
        if (!inputs[i].metadata || !catalog->put(project(inputs[i]), false)) return {};
        catalog->remember(inputs[i]);
    }
    return catalog;
} catch (const std::bad_alloc &) {
    return {};
}

bool ReportSignalStoreCatalogBuilder::begin_load(const ReportSignalStoreCatalog *known) try {
    loading_ = std::allocate_shared<ReportSignalStoreCatalog>(LargeAllocator<ReportSignalStoreCatalog>());
    if (known) {
        loading_->blocks_ = known->blocks_;
        loading_->record_count_ = known->record_count_;
        loading_->copy_cache(*known);
    }
    return true;
} catch (const std::bad_alloc &) {
    loading_.reset();
    return false;
}

bool ReportSignalStoreCatalogBuilder::add_loaded(const ReportSignalStoreMetadata &metadata) try {
    return loading_ && loading_->put(project(metadata), false);
} catch (const std::bad_alloc &) {
    return false;
}

std::shared_ptr<const ReportSignalStoreCatalog> ReportSignalStoreCatalogBuilder::take_loaded() {
    return std::move(loading_);
}

std::shared_ptr<const ReportSignalStoreCatalog>
ReportSignalStoreCatalogBuilder::upsert(
    const ReportSignalStoreCatalog &source,
    const ReportSignalStoreCatalogInput &input) try {
    if (!input.metadata) return {};
    ReportSignalStoreCatalogBuilder builder;
    if (!builder.begin_load(&source)) return {};
    auto catalog = std::move(builder.loading_);
    catalog->put(project(input), true);
    catalog->remember(input);
    return catalog;
} catch (const std::bad_alloc &) {
    return {};
}

std::shared_ptr<const ReportSignalStoreCatalog>
ReportSignalStoreCatalogBuilder::reconcile(
    std::shared_ptr<const ReportSignalStoreCatalog> source,
    const NightCatalog &night_catalog) try {
    if (!source) return {};

    // Stale metadata retains generation history, but ready() checks revision.
    std::shared_ptr<ReportSignalStoreCatalog> result;
    const auto present = [&](const auto &row) { return night_catalog.find(row.sleep_day) != nullptr; };
    for (auto it = source->blocks_.begin(); it != source->blocks_.end(); ++it) {
        const auto &block = *it;
        const auto &previous = *block.rows;
        auto missing = std::find_if_not(previous.begin(), previous.end(), present);
        auto rows = block.rows;

        if (missing != previous.end()) {
            if (!result) {
                result = std::allocate_shared<ReportSignalStoreCatalog>(LargeAllocator<ReportSignalStoreCatalog>());
                result->blocks_.assign(source->blocks_.begin(), it);
                result->record_count_ = block.first;
            }

            using Records = ReportSignalStoreCatalog::Records;
            rows = std::allocate_shared<Records>(LargeAllocator<Records>(), previous.begin(), missing);
            std::copy_if(missing + 1, previous.end(), std::back_inserter(*rows), present);
        }

        if (result && !rows->empty()) {
            result->blocks_.push_back({block.key, result->size(), rows});
            result->record_count_ += rows->size();
        }
    }

    if (!result) return source;
    result->copy_cache(*source);
    return result;
} catch (const std::bad_alloc &) {
    return {};
}

}  // namespace aircannect
