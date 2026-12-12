#include "edf_stream_assembler.h"

#include <stdio.h>
#include <string.h>

#include "edf_bytes.h"
#include "edf_file_writer.h"
#include "edf_time.h"
#include "memory_manager.h"

#ifdef ARDUINO
#include "debug_log.h"
#endif

namespace aircannect {
namespace {

size_t series_slot_count(size_t signal_count, size_t samples_per_record) {
    return signal_count * samples_per_record;
}

size_t bitset_size(size_t bits) {
    return (bits + 7) / 8;
}

int64_t abs_i64(int64_t value) {
    return value < 0 ? -value : value;
}

void log_alloc_failed(const char *series,
                      const char *buffer,
                      size_t bytes) {
#ifdef ARDUINO
    Log::logf(CAT_EDF,
              LOG_ERROR,
              "assembler allocation failed series=%s buffer=%s bytes=%u\n",
              series ? series : "--",
              buffer ? buffer : "--",
              static_cast<unsigned>(bytes));
#else
    (void)series;
    (void)buffer;
    (void)bytes;
#endif
}

}  // namespace

bool EdfStreamAssembler::begin() {
    return allocate_buffers();
}

void EdfStreamAssembler::reset() {
    reset_session_counters();
    if (!status_.buffers_ready) return;

    size_t count = 0;
    const EdfFileSchema *schemas = edf_numeric_schemas(count);
    for (size_t i = 0; i < count; ++i) {
        SeriesBuffer buffer = series(schemas[i].series);
        reset_record(buffer);
    }
}

void EdfStreamAssembler::release() {
    free_buffers();
    reset_timeline();
    status_ = {};
}

void EdfStreamAssembler::set_record_observer(EdfRecordObserver observer,
                                             void *context) {
    record_observer_ = observer;
    record_observer_context_ = context;
}

bool EdfStreamAssembler::start_session(
    const char *device_start_time,
    const As11ClockTransform &clock_transform,
    EdfSa2Input sa2_input,
    bool awaiting_file_records) {
    if (!allocate_buffers()) return false;
    reset();
    status_.active = true;
    sa2_input_ = sa2_input;
    awaiting_file_records_ = awaiting_file_records;
    clock_transform_ = clock_transform;
    declared_start_epoch_ms_ = 0;
    initial_epoch_rebase_allowed_ = false;
    if (device_start_time && *device_start_time) {
        int64_t start_ms = 0;
        if (edf_parse_as11_utc_ms(device_start_time, clock_transform_,
                                  start_ms)) {
            declared_start_epoch_ms_ = start_ms;
            status_.session_start_epoch_ms =
                edf_floor_epoch_ms_to_second(start_ms);
            initial_epoch_rebase_allowed_ = true;
        }
    }
    return true;
}

void EdfStreamAssembler::set_current_records(
    const uint32_t (&records)[AC_EDF_NUMERIC_SERIES_COUNT]) {
    if (!status_.buffers_ready) return;

    bool have_existing_records = false;
    for (uint32_t count : records) {
        have_existing_records = have_existing_records || count != 0;
    }

    const int64_t persisted_epoch =
        edf_floor_epoch_ms_to_second(declared_start_epoch_ms_);
    const int64_t shift_ms = have_existing_records && awaiting_file_records_
        ? status_.session_start_epoch_ms - persisted_epoch : 0;

    size_t count = 0;
    const EdfFileSchema *schemas = edf_numeric_schemas(count);
    for (size_t i = 0; i < count; ++i) {
        SeriesBuffer buffer = series(schemas[i].series);

        if (records[i] > buffer.status->current_record) {
            if (buffer.id == EdfSeriesId::Sa2) last_local_sa2_ = {};
            reset_record(buffer);
            buffer.status->current_record = records[i];
        } else if (shift_ms > 0 && record_has_samples(buffer)) {
            // Before open completion only the first file minute is accepted.
            // A partially existing file set keeps that minute in empty files.
            const size_t shift = static_cast<size_t>(shift_ms / buffer.sample_ms);
            for (size_t signal = 0; signal < buffer.signal_count; ++signal) {
                const size_t base = signal * buffer.samples_per_record;
                for (size_t slot = buffer.samples_per_record; slot-- > 0;) {
                    const bool present = slot >= shift &&
                        edf_bit_get(buffer.present, base + slot - shift);
                    const bool valid = present &&
                        edf_bit_get(buffer.valid, base + slot - shift);
                    buffer.values[base + slot] = present
                        ? buffer.values[base + slot - shift] : 0.0f;
                    edf_bit_set(buffer.present, base + slot, present);
                    edf_bit_set(buffer.valid, base + slot, valid);
                }
            }
        }
    }

    if (have_existing_records) {
        if (awaiting_file_records_) {
            status_.session_start_epoch_ms = persisted_epoch;
        }
        initial_epoch_rebase_allowed_ = false;
    }
    awaiting_file_records_ = false;
}

EdfFramePrepareStatus EdfStreamAssembler::prepare_frame(
    const StreamFrameData &frame,
    size_t max_records_to_publish) {
    status_.blocked_reason = nullptr;
    if (!status_.active) return EdfFramePrepareStatus::Rejected;
    if (frame_in_progress_) return EdfFramePrepareStatus::Ready;

    int64_t frame_start_ms = 0;
    if (!parse_frame_start_ms(frame, frame_start_ms)) {
        status_.timestamp_errors++;
        set_error("timestamp");
        return EdfFramePrepareStatus::Rejected;
    }
    FrameTiming timing;
    const bool have_timing =
        resolve_frame_timing(frame, frame_start_ms, timing);
    if (have_timing) ensure_session_epoch(frame_start_ms);
    const int64_t effective_start_ms =
        have_timing ? timing.effective_start_ms : frame_start_ms;

    if (awaiting_file_records_) {
        const int64_t limit =
            edf_floor_epoch_ms_to_second(declared_start_epoch_ms_) + AC_EDF_RECORD_MS;

        for (size_t i = 0; i < frame.signal_count; ++i) {
            const StreamSignalSpan &span = frame.signals[i];
            EdfSignalTarget target;
            if (!stream_target(span.id, target)) continue;

            const uint32_t interval = span.sample_interval_ms
                ? span.sample_interval_ms : frame.interval_ms;

            if (span.sample_count && effective_start_ms +
                    static_cast<int64_t>(span.sample_count - 1) * interval >= limit) {
                status_.blocked_reason = "file_open";
                return EdfFramePrepareStatus::Deferred;
            }
        }
    }

    maybe_rebase_initial_epoch(frame, effective_start_ms);

    struct TargetRecord {
        bool seen = false;
        uint32_t record = UINT32_MAX;
    };
    TargetRecord targets[AC_EDF_NUMERIC_SERIES_COUNT];

    for (size_t i = 0; i < frame.signal_count; ++i) {
        const StreamSignalSpan &span = frame.signals[i];
        EdfSignalTarget target;
        if (!stream_target(span.id, target)) continue;

        const uint32_t source_interval =
            span.sample_interval_ms ? span.sample_interval_ms
                                    : frame.interval_ms;
        const uint32_t target_interval =
            target.sample_ms ? target.sample_ms : source_interval;
        if (target_interval == 0) continue;

        for (uint16_t sample = 0; sample < span.sample_count; ++sample) {
            const int64_t sample_ms =
                effective_start_ms +
                static_cast<int64_t>(sample) * source_interval;
            if (sample_ms < status_.session_start_epoch_ms) continue;

            const int64_t relative_ms =
                sample_ms - status_.session_start_epoch_ms;
            const uint32_t record_index =
                static_cast<uint32_t>(relative_ms / AC_EDF_RECORD_MS);
            const uint32_t record_ms =
                static_cast<uint32_t>(relative_ms % AC_EDF_RECORD_MS);
            const uint32_t target_slot = record_ms / target_interval;
            if (!edf_series_id_valid(target.series)) continue;
            SeriesBuffer dst = series(target.series);
            if (target_slot >= dst.samples_per_record) continue;

            TargetRecord &entry = targets[edf_series_index(target.series)];
            if (!entry.seen || record_index < entry.record) {
                entry.seen = true;
                entry.record = record_index;
            }
            break;
        }
    }

    size_t budget = max_records_to_publish;
    SeriesBuffer buffers[AC_EDF_NUMERIC_SERIES_COUNT];
    size_t series_count = 0;
    const EdfFileSchema *schemas = edf_numeric_schemas(series_count);
    for (size_t i = 0; i < series_count; ++i) {
        buffers[i] = series(schemas[i].series);
    }
    for (size_t i = 0; i < series_count; ++i) {
        if (!targets[i].seen) continue;
        if (!advance_to_record(buffers[i], targets[i].record, &budget)) {
            return EdfFramePrepareStatus::Deferred;
        }
    }
    return EdfFramePrepareStatus::Ready;
}

bool EdfStreamAssembler::end_session(int64_t end_epoch_ms) {
    if (frame_in_progress_) return false;
    size_t budget = 1;
    if (!complete_local_sa2_second(end_epoch_ms, budget)) return false;
    if (!flush_partial_records()) return false;

    status_.active = false;
    return true;
}

bool EdfStreamAssembler::ingest_frame(const StreamFrameData &frame) {
    status_.blocked_reason = nullptr;
    if (!status_.active) return true;

    if (!frame_in_progress_) {
        int64_t frame_start_ms = 0;
        if (!parse_frame_start_ms(frame, frame_start_ms)) {
            status_.timestamp_errors++;
            set_error("timestamp");
            return true;
        }
        if (resolve_frame_timing(frame, frame_start_ms, frame_timing_)) {
            ensure_session_epoch(frame_start_ms);
        }
        maybe_rebase_initial_epoch(frame, frame_timing_.effective_start_ms);

        status_.frames++;
        frame_series_ = 0;
        frame_next_record_ = UINT32_MAX;
        frame_in_progress_ = true;

        for (size_t i = 0; i < frame.signal_count; ++i) {
            const StreamSignalSpan &span = frame.signals[i];
            EdfSignalTarget target;
            if (!edf_signal_target_for_stream(span.id, target) &&
                !status_.unmapped_signal[0]) {
                strncpy(status_.unmapped_signal,
                        span.name,
                        sizeof(status_.unmapped_signal) - 1);
            }
        }
    }

    size_t series_count = 0;
    const EdfFileSchema *schemas = edf_numeric_schemas(series_count);
    for (; frame_series_ < series_count; ++frame_series_) {
        SeriesBuffer buffer = series(schemas[frame_series_].series);
        if (!ingest_series_frame(frame, frame_timing_.effective_start_ms, buffer)) {
            return false;
        }
    }

    commit_frame_timing(frame, frame_timing_);
    frame_in_progress_ = false;
    return true;
}

EdfSa2IngestStatus EdfStreamAssembler::ingest_sa2_sample(
    const EdfSa2Sample &sample,
    size_t max_records_to_publish) {
    if (sa2_input_ != EdfSa2Input::LocalOximetry || !status_.active ||
        status_.session_start_epoch_ms <= 0 ||
        sample.epoch_ms < status_.session_start_epoch_ms) {
        return EdfSa2IngestStatus::Rejected;
    }

    if (awaiting_file_records_ && sample.epoch_ms >=
        edf_floor_epoch_ms_to_second(declared_start_epoch_ms_) + AC_EDF_RECORD_MS) {
        return EdfSa2IngestStatus::Deferred;
    }

    const uint64_t relative_ms = static_cast<uint64_t>(
        sample.epoch_ms - status_.session_start_epoch_ms);

    if (!complete_local_sa2_second(sample.epoch_ms, max_records_to_publish)) {
        return EdfSa2IngestStatus::Deferred;
    }

    const auto result = store_local_sa2(sample, relative_ms, max_records_to_publish);
    if (result == EdfSa2IngestStatus::Stored && sample.epoch_ms >= last_local_sa2_.epoch_ms &&
        relative_ms / AC_EDF_RECORD_MS >= status_.for_series(EdfSeriesId::Sa2).current_record) {
        last_local_sa2_ = sample;
    }
    return result;
}

bool EdfStreamAssembler::complete_local_sa2_second(int64_t through_ms, size_t &budget) {
    if (!status_.active || !last_local_sa2_.valid ||
        through_ms <= last_local_sa2_.epoch_ms) return true;

    // Only the following second can still be fresh at its right edge.
    static_assert(AC_OXIMETRY_SAMPLE_STALE_MS < 2 * AC_EDF_SA2_SAMPLE_MS);
    const auto relative = uint64_t(last_local_sa2_.epoch_ms - status_.session_start_epoch_ms);
    const auto age_at_end = 2 * AC_EDF_SA2_SAMPLE_MS - relative % AC_EDF_SA2_SAMPLE_MS;
    if (age_at_end > AC_OXIMETRY_SAMPLE_STALE_MS ||
        uint64_t(through_ms - last_local_sa2_.epoch_ms) < age_at_end) return true;

    const auto next_start = relative + age_at_end - AC_EDF_SA2_SAMPLE_MS;
    if (store_local_sa2(last_local_sa2_, next_start, budget) == EdfSa2IngestStatus::Deferred) {
        return false;
    }
    last_local_sa2_.valid = false;
    return true;
}

EdfSa2IngestStatus EdfStreamAssembler::store_local_sa2(
    const EdfSa2Sample &sample, uint64_t relative_ms, size_t &budget) {
    const uint64_t record_index = relative_ms / AC_EDF_RECORD_MS;
    const uint32_t record_ms = static_cast<uint32_t>(
        relative_ms % AC_EDF_RECORD_MS);
    const uint32_t sample_index = record_ms / AC_EDF_SA2_SAMPLE_MS;
    if (record_index > UINT32_MAX ||
        sample_index >= AC_EDF_SA2_SAMPLES_PER_RECORD) {
        return EdfSa2IngestStatus::Rejected;
    }

    SeriesBuffer buffer = series(EdfSeriesId::Sa2);

    if (!advance_sparse_to_record(buffer,
                                  static_cast<uint32_t>(record_index),
                                  budget)) {
        return EdfSa2IngestStatus::Deferred;
    }

    const uint16_t slot = static_cast<uint16_t>(sample_index);
    store_sample(buffer, 0, static_cast<uint32_t>(record_index), slot,
                 sample.valid, sample.pulse_bpm, true);
    store_sample(buffer, 1, static_cast<uint32_t>(record_index), slot,
                 sample.valid, sample.spo2, true);
    return EdfSa2IngestStatus::Stored;
}

bool EdfStreamAssembler::allocate_buffers() {
    if (status_.buffers_ready) return true;

    size_t count = 0;
    const EdfFileSchema *schemas = edf_numeric_schemas(count);
    for (size_t i = 0; i < count; ++i) {
        const EdfFileSchema &schema = schemas[i];
        const size_t slots = series_slot_count(
            schema.source_signal_count, schema.source_samples_per_record);
        SeriesStorage &storage = series_storage_[i];
        storage.values = static_cast<float *>(
            Memory::calloc_large(slots, sizeof(float), false));
        storage.present = static_cast<uint8_t *>(
            Memory::calloc_large(bitset_size(slots), 1, false));
        storage.valid = static_cast<uint8_t *>(
            Memory::calloc_large(bitset_size(slots), 1, false));

        if (storage.values && storage.present && storage.valid) continue;
        if (!storage.values) {
            log_alloc_failed(schema.suffix, "values", sizeof(float) * slots);
        }
        if (!storage.present) {
            log_alloc_failed(schema.suffix, "present", bitset_size(slots));
        }
        if (!storage.valid) {
            log_alloc_failed(schema.suffix, "valid", bitset_size(slots));
        }

        free_buffers();
        set_error("alloc_failed");
        return false;
    }

    status_.buffers_ready = true;
    reset();
    return true;
}

void EdfStreamAssembler::free_buffers() {
    for (SeriesStorage &storage : series_storage_) {
        Memory::free(storage.values);
        Memory::free(storage.present);
        Memory::free(storage.valid);
        storage = {};
    }
    status_.buffers_ready = false;
}

void EdfStreamAssembler::reset_session_counters() {
    last_local_sa2_ = {};
    const bool buffers_ready = status_.buffers_ready;
    status_ = {};
    status_.buffers_ready = buffers_ready;
    declared_start_epoch_ms_ = 0;
    initial_epoch_rebase_allowed_ = false;
    awaiting_file_records_ = false;
    reset_timeline();
}

void EdfStreamAssembler::reset_timeline() {
    timeline_active_ = false;
    timeline_stream_id_ = 0;
    timeline_next_frame_start_ms_ = 0;
    frame_in_progress_ = false;
    frame_series_ = 0;
    frame_next_record_ = UINT32_MAX;
    frame_timing_ = {};
}

void EdfStreamAssembler::reset_record(SeriesBuffer &series) {
    const size_t slots = series_slot_count(series.signal_count,
                                           series.samples_per_record);
    if (series.values) memset(series.values, 0, sizeof(float) * slots);
    if (series.present) memset(series.present, 0, bitset_size(slots));
    if (series.valid) memset(series.valid, 0, bitset_size(slots));
    if (series.status) series.status->slots_filled = 0;
}

bool EdfStreamAssembler::record_has_samples(
    const SeriesBuffer &series) const {
    return series.status && series.status->slots_filled > 0;
}

bool EdfStreamAssembler::last_present_sample(const SeriesBuffer &series,
                                             uint8_t signal_index,
                                             uint16_t &sample_index) const {
    if (signal_index >= series.signal_count || !series.present) return false;
    const size_t base =
        static_cast<size_t>(signal_index) * series.samples_per_record;
    for (size_t sample = series.samples_per_record; sample > 0; --sample) {
        const size_t index = base + sample - 1;
        if (edf_bit_get(series.present, index)) {
            sample_index = static_cast<uint16_t>(sample - 1);
            return true;
        }
    }
    return false;
}

bool EdfStreamAssembler::record_tail_complete(
    const SeriesBuffer &series) const {
    if (!record_has_samples(series) || series.samples_per_record == 0) {
        return false;
    }

    bool saw_signal = false;
    for (uint8_t signal = 0; signal < series.signal_count; ++signal) {
        uint16_t last = 0;
        if (!last_present_sample(series, signal, last)) continue;
        saw_signal = true;
        const uint16_t final_sample =
            static_cast<uint16_t>(series.samples_per_record - 1);
        if (last != final_sample) return false;
    }
    return saw_signal;
}

uint32_t EdfStreamAssembler::count_missing_record_samples(
    const SeriesBuffer &series) const {
    if (!series.present) return 0;
    const size_t slots = series_slot_count(series.signal_count,
                                           series.samples_per_record);
    uint32_t missing = 0;
    for (size_t slot = 0; slot < slots; ++slot) {
        if (!edf_bit_get(series.present, slot)) missing++;
    }
    return missing;
}

void EdfStreamAssembler::count_late_frame_samples(
    const StreamFrameData &frame,
    int64_t frame_start_ms,
    SeriesBuffer &series) {
    if (!series.status) return;
    const uint32_t current_record = series.status->current_record;
    for (size_t i = 0; i < frame.signal_count; ++i) {
        const StreamSignalSpan &span = frame.signals[i];
        EdfSignalTarget target;
        if (!stream_target(span.id, target) ||
            target.series != series.id) {
            continue;
        }

        const uint32_t source_interval =
            span.sample_interval_ms ? span.sample_interval_ms
                                    : frame.interval_ms;
        const uint32_t target_interval =
            target.sample_ms ? target.sample_ms : source_interval;
        if (target_interval == 0) continue;

        for (uint16_t sample = 0; sample < span.sample_count; ++sample) {
            const int64_t sample_ms =
                frame_start_ms +
                static_cast<int64_t>(sample) * source_interval;
            if (sample_ms < status_.session_start_epoch_ms) continue;
            const int64_t relative_ms =
                sample_ms - status_.session_start_epoch_ms;
            const uint32_t record_index =
                static_cast<uint32_t>(relative_ms / AC_EDF_RECORD_MS);
            if (record_index >= current_record) continue;
            const uint32_t record_ms =
                static_cast<uint32_t>(relative_ms % AC_EDF_RECORD_MS);
            const uint32_t target_slot = record_ms / target_interval;
            if (target_slot >= series.samples_per_record) continue;
            series.status->samples_late++;
        }
    }
}

bool EdfStreamAssembler::ingest_series_frame(const StreamFrameData &frame,
                                             int64_t frame_start_ms,
                                             SeriesBuffer &series) {
    if (!series.values || !series.present || !series.valid || !series.status ||
        series.samples_per_record == 0) {
        set_error("buffer_missing");
        return true;
    }

    if (frame_next_record_ != UINT32_MAX) {
        if (!advance_to_record(series, frame_next_record_)) return false;
        frame_next_record_ = UINT32_MAX;
    } else {
        count_late_frame_samples(frame, frame_start_ms, series);
    }

    while (true) {
        const uint32_t current_record = series.status->current_record;
        bool saw_future = false;
        uint32_t next_record = UINT32_MAX;

        for (size_t i = 0; i < frame.signal_count; ++i) {
            const StreamSignalSpan &span = frame.signals[i];
            EdfSignalTarget target;
            if (!stream_target(span.id, target) ||
                target.series != series.id) {
                continue;
            }

            const uint32_t source_interval =
                span.sample_interval_ms ? span.sample_interval_ms
                                        : frame.interval_ms;
            const uint32_t target_interval =
                target.sample_ms ? target.sample_ms : source_interval;
            if (target_interval == 0) continue;
            const bool count_duplicate =
                source_interval == 0 || source_interval >= target_interval;
            uint32_t last_target_slot = UINT32_MAX;

            for (uint16_t sample = 0; sample < span.sample_count; ++sample) {
                const size_t value_index = span.value_offset + sample;
                if (value_index >= frame.value_count) break;

                const int64_t sample_ms =
                    frame_start_ms +
                    static_cast<int64_t>(sample) * source_interval;
                if (sample_ms < status_.session_start_epoch_ms) continue;
                const int64_t relative_ms =
                    sample_ms - status_.session_start_epoch_ms;
                const uint32_t record_index =
                    static_cast<uint32_t>(relative_ms / AC_EDF_RECORD_MS);
                const uint32_t record_ms =
                    static_cast<uint32_t>(relative_ms % AC_EDF_RECORD_MS);
                const uint32_t target_slot = record_ms / target_interval;
                if (target_slot >= series.samples_per_record) continue;

                if (record_index < current_record) continue;
                if (record_index > current_record) {
                    saw_future = true;
                    if (record_index < next_record) next_record = record_index;
                    continue;
                }
                if (target_slot == last_target_slot) continue;
                last_target_slot = target_slot;

                const bool valid = frame.value_valid(value_index);
                const float value = valid ? frame.values[value_index] : 0.0f;
                store_sample(series, target.signal_index, record_index,
                             static_cast<uint16_t>(target_slot), valid, value,
                             count_duplicate);
            }
        }

        if (!saw_future) return true;
        if (!advance_to_record(series, next_record)) {
            frame_next_record_ = next_record;
            return false;
        }
    }
}

bool EdfStreamAssembler::resolve_frame_timing(
    const StreamFrameData &frame,
    int64_t reported_start_ms,
    FrameTiming &timing) const {
    timing = {};
    timing.reported_start_ms = reported_start_ms;
    timing.effective_start_ms = reported_start_ms;

    uint32_t coverage_ms = 0;
    uint32_t min_interval_ms = UINT32_MAX;

    for (size_t i = 0; i < frame.signal_count; ++i) {
        const StreamSignalSpan &span = frame.signals[i];
        EdfSignalTarget target;
        if (!stream_target(span.id, target)) continue;

        const uint32_t source_interval =
            span.sample_interval_ms ? span.sample_interval_ms
                                    : frame.interval_ms;
        if (source_interval == 0 || span.sample_count == 0) continue;
        if (source_interval < min_interval_ms) {
            min_interval_ms = source_interval;
        }
        const uint64_t span_coverage =
            static_cast<uint64_t>(source_interval) * span.sample_count;
        if (span_coverage > coverage_ms) {
            coverage_ms = span_coverage > UINT32_MAX
                              ? UINT32_MAX
                              : static_cast<uint32_t>(span_coverage);
        }
    }

    if (coverage_ms == 0 || min_interval_ms == UINT32_MAX) {
        return false;
    }

    timing.coverage_ms = coverage_ms;
    timing.tolerance_ms =
        min_interval_ms > 2 ? (min_interval_ms / 2u) - 1u : 0u;
    timing.eligible = true;

    const bool same_stream =
        !timeline_active_ || timeline_stream_id_ == 0 || frame.stream_id == 0 ||
        frame.stream_id == timeline_stream_id_;
    if (!same_stream) {
        return true;
    }

    if (!timeline_active_) return true;

    // AS11 frame startTime wobbles by a few ms around the report cadence.
    // Keep the continuous sample timeline when the error is below half a
    // source sample; larger jumps are treated as real gaps/resyncs.
    const int64_t jitter =
        reported_start_ms - timeline_next_frame_start_ms_;
    if (abs_i64(jitter) <= timing.tolerance_ms) {
        timing.effective_start_ms = timeline_next_frame_start_ms_;
    } else {
        timing.resync = true;
    }
    return true;
}

void EdfStreamAssembler::commit_frame_timing(
    const StreamFrameData &frame,
    const FrameTiming &timing) {
    if (!timing.eligible || timing.coverage_ms == 0) return;

    if (timing.resync) {
        status_.timestamp_resyncs++;
    }

    timeline_active_ = true;
    timeline_stream_id_ = frame.stream_id;
    timeline_next_frame_start_ms_ =
        timing.effective_start_ms + timing.coverage_ms;
}

bool EdfStreamAssembler::initial_epoch_can_rebase() const {
    if (!initial_epoch_rebase_allowed_) return false;
    for (const EdfSeriesAssemblyStatus &series_status : status_.series) {
        if (series_status.current_record != 0 ||
            series_status.records_completed != 0 ||
            series_status.slots_filled != 0) {
            return false;
        }
    }
    return true;
}

void EdfStreamAssembler::maybe_rebase_initial_epoch(
    const StreamFrameData &frame,
    int64_t frame_start_ms) {
    if (!initial_epoch_can_rebase()) return;

    int64_t first_sample_ms = 0;
    bool found = false;
    for (size_t i = 0; i < frame.signal_count; ++i) {
        const StreamSignalSpan &span = frame.signals[i];
        EdfSignalTarget target;
        if (!stream_target(span.id, target)) continue;

        const uint32_t source_interval =
            span.sample_interval_ms ? span.sample_interval_ms
                                    : frame.interval_ms;
        if (source_interval == 0) continue;

        for (uint16_t sample = 0; sample < span.sample_count; ++sample) {
            const size_t value_index = span.value_offset + sample;
            if (value_index >= frame.value_count) break;
            if (!frame.value_valid(value_index)) continue;

            const int64_t sample_ms =
                frame_start_ms +
                static_cast<int64_t>(sample) * source_interval;
            if (declared_start_epoch_ms_ > 0 &&
                sample_ms < declared_start_epoch_ms_) {
                continue;
            }
            if (!found || sample_ms < first_sample_ms) {
                first_sample_ms = sample_ms;
                found = true;
            }
            break;
        }
    }

    if (!found) return;
    status_.session_start_epoch_ms = first_sample_ms;
    initial_epoch_rebase_allowed_ = false;
}

bool EdfStreamAssembler::publish_record(const SeriesBuffer &series) {
    if (!record_observer_ || !series.status) return true;

    EdfCompletedRecordView record;
    record.series = series.id;
    record.record_index = series.status->current_record;
    record.signal_count = series.signal_count;
    record.samples_per_record = series.samples_per_record;
    record.values = series.values;
    record.present = series.present;
    record.valid = series.valid;
    return record_observer_(record_observer_context_, record);
}

bool EdfStreamAssembler::publish_current_record(SeriesBuffer &series) {
    if (!series.status) return true;

    const uint32_t missing = count_missing_record_samples(series);
    if (!publish_record(series)) {
        status_.blocked_reason = "record_sink";
        return false;
    }

    series.status->records_completed++;
    series.status->missing_slots += missing;
    return true;
}

bool EdfStreamAssembler::advance_to_record(SeriesBuffer &series,
                                           uint32_t new_record,
                                           size_t *publish_budget) {
    if (!series.status || new_record <= series.status->current_record) {
        return true;
    }

    while (series.status->current_record < new_record) {
        if (publish_budget && *publish_budget == 0) {
            status_.blocked_reason = "record_budget";
            return false;
        }
        if (!publish_current_record(series)) return false;

        if (publish_budget) --(*publish_budget);
        reset_record(series);
        series.status->current_record++;
    }
    return true;
}

bool EdfStreamAssembler::advance_sparse_to_record(
    SeriesBuffer &series,
    uint32_t new_record,
    size_t &publish_budget) {
    if (!series.status || new_record <= series.status->current_record) {
        return true;
    }

    if (record_has_samples(series)) {
        if (publish_budget == 0 || !publish_current_record(series)) {
            return false;
        }
        --publish_budget;
    }

    reset_record(series);
    series.status->current_record = new_record;
    return true;
}

bool EdfStreamAssembler::flush_partial_records() {
    if (!status_.buffers_ready) return true;

    size_t count = 0;
    const EdfFileSchema *schemas = edf_numeric_schemas(count);
    for (size_t i = 0; i < count; ++i) {
        SeriesBuffer buffer = series(schemas[i].series);
        if (!record_has_samples(buffer)) continue;
        if (record_tail_complete(buffer)) {
            if (!publish_current_record(buffer)) return false;
        }
        reset_record(buffer);
    }
    return true;
}

void EdfStreamAssembler::store_sample(SeriesBuffer &series,
                                      uint8_t signal_index,
                                      uint32_t record_index,
                                      uint16_t sample_index,
                                      bool valid,
                                      float value,
                                      bool count_duplicate) {
    if (signal_index >= series.signal_count ||
        sample_index >= series.samples_per_record || !series.status) {
        return;
    }

    if (record_index < series.status->current_record) {
        series.status->samples_late++;
        return;
    }
    if (record_index != series.status->current_record) {
        advance_to_record(series, record_index);
    }

    const size_t slot =
        static_cast<size_t>(signal_index) * series.samples_per_record +
        sample_index;
    if (edf_bit_get(series.present, slot)) {
        if (count_duplicate) {
            series.status->samples_duplicate++;
        }
        return;
    }

    edf_bit_set(series.present, slot);
    edf_bit_set(series.valid, slot, valid);
    series.values[slot] = value;
    series.status->slots_filled++;
}

EdfStreamAssembler::SeriesBuffer EdfStreamAssembler::series(EdfSeriesId id) {
    const EdfFileSchema *schema = edf_numeric_schema_for_series(id);
    if (!schema) return {};

    const size_t index = edf_series_index(id);
    SeriesStorage &storage = series_storage_[index];
    return {
        id,
        schema->source_signal_count,
        schema->source_samples_per_record,
        schema->source_samples_per_record > 0
            ? static_cast<uint32_t>(
                  AC_EDF_RECORD_MS / schema->source_samples_per_record)
            : 0,
        storage.values,
        storage.present,
        storage.valid,
        &status_.series[index],
    };
}

bool EdfStreamAssembler::stream_target(StreamSignalId id,
                                       EdfSignalTarget &target) const {
    return edf_signal_target_for_stream(id, target) &&
           (target.series != EdfSeriesId::Sa2 || sa2_input_ == EdfSa2Input::As11Stream);
}

bool EdfStreamAssembler::parse_frame_start_ms(const StreamFrameData &frame,
                                              int64_t &start_ms) {
    return edf_parse_as11_utc_ms(frame.start_time, clock_transform_, start_ms);
}

void EdfStreamAssembler::ensure_session_epoch(int64_t frame_start_ms) {
    if (status_.session_start_epoch_ms == 0) {
        status_.session_start_epoch_ms =
            edf_floor_epoch_ms_to_second(frame_start_ms);
    }
}

void EdfStreamAssembler::set_error(const char *error) {
    snprintf(status_.last_error, sizeof(status_.last_error),
             "%s", error ? error : "");
}

}  // namespace aircannect
