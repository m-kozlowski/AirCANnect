#include "report_signal_store_catalog.h"

#include <algorithm>
#include <new>
#include <utility>

#include "large_allocator.h"

namespace aircannect {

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

void ReportSignalStoreCatalog::assign(const ReportSignalStoreCatalogRecord *rows, size_t count) {
    for (size_t first = 0; first < count;) {
        const auto key = rows[first].sleep_day.epoch_days() >> 5;
        size_t end = first + 1;
        while (end < count && (rows[end].sleep_day.epoch_days() >> 5) == key) ++end;
        blocks_.push_back({key, first, std::allocate_shared<Records>(
            LargeAllocator<Records>(), rows + first, rows + end)});
        first = end;
    }
    record_count_ = count;
}

size_t ReportSignalStoreCatalog::storage_bytes() const {
    return blocks_.capacity() * sizeof(Block) + record_count_ * sizeof(ReportSignalStoreCatalogRecord);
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
    ReportSignalStoreCatalog::Records rows;
    rows.reserve(input_count);
    for (size_t i = 0; i < input_count; ++i) {
        if (!inputs[i].metadata) return {};
        rows.push_back(project(inputs[i]));
        catalog->remember(inputs[i]);
    }
    std::sort(rows.begin(), rows.end(), [](const auto &a, const auto &b) { return b.sleep_day < a.sleep_day; });
    for (size_t i = 1; i < rows.size(); ++i)
        if (rows[i-1].sleep_day == rows[i].sleep_day) return {};
    catalog->assign(rows.data(), rows.size());
    return catalog;
} catch (const std::bad_alloc &) {
    return {};
}

std::shared_ptr<const ReportSignalStoreCatalog>
ReportSignalStoreCatalogBuilder::build_records(
    const ReportSignalStoreCatalogRecord *records, size_t count,
    const ReportSignalStoreCatalog *known) try {
    auto catalog = std::allocate_shared<ReportSignalStoreCatalog>(
        LargeAllocator<ReportSignalStoreCatalog>());
    catalog->assign(records, count);
    if (known) catalog->copy_cache(*known);
    return catalog;
} catch (const std::bad_alloc &) {
    return {};
}

std::shared_ptr<const ReportSignalStoreCatalog>
ReportSignalStoreCatalogBuilder::upsert(
    const ReportSignalStoreCatalog &source,
    const ReportSignalStoreCatalogInput &input) try {
    if (!input.metadata) return {};
    const auto input_record = project(input);

    using Records = ReportSignalStoreCatalog::Records;
    auto catalog = std::allocate_shared<ReportSignalStoreCatalog>(LargeAllocator<ReportSignalStoreCatalog>());
    catalog->blocks_ = source.blocks_;
    catalog->record_count_ = source.record_count_;

    const size_t i = source.block_for(input_record.sleep_day);
    const int32_t key = input_record.sleep_day.epoch_days() >> 5;
    auto rows = std::allocate_shared<Records>(LargeAllocator<Records>());
    if (i < source.blocks_.size() && source.blocks_[i].key == key) {
        const auto &prior = *source.blocks_[i].rows;
        rows->reserve(prior.size() + (source.find(input_record.sleep_day) ? 0 : 1));
        rows->assign(prior.begin(), prior.end());
        catalog->blocks_[i].rows = rows;
    } else {
        const size_t first = i < source.blocks_.size() ? source.blocks_[i].first : source.size();
        catalog->blocks_.insert(catalog->blocks_.begin() + i, {key, first, rows});
    }

    auto pos = std::lower_bound(rows->begin(), rows->end(), input_record.sleep_day,
        [](const auto &row, SleepDayId day) { return day < row.sleep_day; });
    if (pos != rows->end() && pos->sleep_day == input_record.sleep_day) *pos = input_record;
    else {
        rows->insert(pos, input_record);
        ++catalog->record_count_;
        for (size_t j = i + 1; j < catalog->blocks_.size(); ++j) ++catalog->blocks_[j].first;
    }

    catalog->copy_cache(source);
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
    ReportSignalStoreCatalog::Records retained;
    bool removed = false;
    for (size_t i = 0; i < source->size(); ++i) {
        const auto &row = *source->record(i);
        if (!night_catalog.find(row.sleep_day)) {
            if (!removed) for (size_t j = 0; j < i; ++j) retained.push_back(*source->record(j));
            removed = true;
        } else if (removed) retained.push_back(row);
    }
    return removed ? build_records(retained.data(), retained.size(), source.get()) : source;
} catch (const std::bad_alloc &) {
    return {};
}

}  // namespace aircannect
