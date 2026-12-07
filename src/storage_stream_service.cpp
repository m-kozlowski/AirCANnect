#include "storage_stream_service.h"
#include "storage_access.h"

#include <algorithm>
#include <atomic>
#include <errno.h>
#include <new>
#include <string.h>

#include <Arduino.h>
#include <FS.h>

#include "debug_log.h"
#include "memory_manager.h"
#include "prepared_byte_transfer.h"
#include "runtime_clock.h"
#include "storage_internal.h"
#include "string_util.h"

namespace aircannect {
namespace {

static constexpr size_t STREAM_RING_BYTES = 64 * 1024;
static constexpr size_t STREAM_READ_BYTES = 16 * 1024;
static constexpr size_t STREAM_READY_BYTES = 16 * 1024;
static constexpr uint32_t STREAM_CONSUMER_TIMEOUT_MS = 60 * 1000;

uint64_t range_end(uint64_t offset, uint64_t length) {
    return length > UINT64_MAX - offset ? UINT64_MAX : offset + length;
}

bool ranges_overlap(uint64_t first_offset,
                    uint64_t first_length,
                    uint64_t second_offset,
                    uint64_t second_length) {
    if (!first_length || !second_length) return false;

    return first_offset < range_end(second_offset, second_length) &&
           second_offset < range_end(first_offset, first_length);
}

uint64_t file_modified(File &file) {
    const time_t modified = file.getLastWrite();
    return modified > 0 ? static_cast<uint64_t>(modified) : 0;
}

bool path_matches(const char *root, const char *path, bool subtree) {
    if (!subtree) return strcmp(root, path) == 0;
    const size_t length = strlen(root);
    return strncmp(root, path, length) == 0 &&
           (path[length] == '\0' || path[length] == '/' ||
            (length == 1 && root[0] == '/'));
}

}  // namespace

struct StorageByteStream {
    char path[AC_STORAGE_PATH_MAX] = {};
    char error[AC_STORAGE_ERROR_MAX] = {};
    StorageStreamLane lane = StorageStreamLane::Export;
    uint64_t expected_size = 0;
    uint64_t expected_modified = 0;
    uint64_t source_offset = 0;
    uint64_t source_length = 0;
    uint64_t size = 0;
    uint64_t source_size = 0;
    uint64_t modified = 0;
    uint64_t produced = 0;
    uint32_t ready_ms = 0;
    StorageStreamVerification verification = StorageStreamVerification::None;
    bool missing_ok = false;
    bool metadata_ready = false;
    bool input_open = false;

    uint8_t *ring_storage = nullptr;
    PreparedByteTransfer transfer;
    Storage::ShortReadStatus short_read;
    File input;
    std::atomic<StorageStreamState> state{StorageStreamState::Preparing};

    ~StorageByteStream() {
        if (ring_storage) Memory::free(ring_storage);
    }
};

StorageStreamService::~StorageStreamService() {
    if (lock(20)) {
        for (std::shared_ptr<StorageByteStream> &stream : streams_) {
            if (stream) close_input_locked(*stream);
            stream.reset();
        }
        unlock();
    }
    if (lock_) vSemaphoreDelete(lock_);
}

bool StorageStreamService::begin(WakeCallback wake) {
    if (!lock_) lock_ = xSemaphoreCreateMutex();
    wake_ = wake;
    return lock_ != nullptr;
}

void StorageStreamService::set_task_available(bool available) {
    task_available_ = available;
}

bool StorageStreamService::ready() const {
    return lock_ && task_available_;
}

bool StorageStreamService::lock(uint32_t timeout_ms) const {
    return lock_ &&
        xSemaphoreTake(lock_, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
}

void StorageStreamService::unlock() const {
    if (lock_) xSemaphoreGive(lock_);
}

void StorageStreamService::wake() const {
    if (wake_) wake_();
}

bool StorageStreamService::request_stream(
    const StorageStreamCommand &command,
    std::shared_ptr<StorageByteStream> &stream_out,
    char *error_out,
    size_t error_out_size) {
    stream_out.reset();
    copy_cstr(error_out, error_out_size, "");

    if (!ready()) {
        copy_cstr(error_out, error_out_size, "service_unavailable");
        return false;
    }
    if (!command.valid() ||
        command.path.size() >= AC_STORAGE_PATH_MAX ||
        command.path.find('\0') != std::string::npos ||
        !storage_user_path_valid(command.path.c_str())) {
        copy_cstr(error_out, error_out_size, "bad_path");
        return false;
    }

    std::shared_ptr<StorageByteStream> stream(
        new (std::nothrow) StorageByteStream());
    if (!stream) {
        copy_cstr(error_out, error_out_size, "stream_alloc");
        return false;
    }

    copy_cstr(stream->path, sizeof(stream->path), command.path.c_str());
    stream->lane = command.lane;
    stream->expected_size = command.expected_size;
    stream->expected_modified = command.expected_modified;
    stream->source_offset = command.source_offset;
    stream->source_length = command.source_length;
    stream->verification = command.verification;
    stream->missing_ok = command.missing_ok;

    if (!lock(0)) {
        copy_cstr(error_out, error_out_size, "stream_busy");
        return false;
    }

    if (!storage_local_requests_enabled.load() ||
        writer_conflicts_locked(command.path.c_str(),
                                command.source_offset,
                                command.source_length)) {
        unlock();
        copy_cstr(error_out, error_out_size, "stream_busy");
        return false;
    }

    size_t free_index = SIZE_MAX;
    size_t export_streams = 0;
    for (size_t i = 0; i < STREAM_CAPACITY; ++i) {
        if (streams_[i] && streams_[i]->lane == StorageStreamLane::Export) {
            export_streams++;
        }
        if (!streams_[i]) {
            free_index = i;
        }
    }
    const bool export_slot_reserved =
        command.lane == StorageStreamLane::Export &&
        export_streams >= 1;
    if (free_index == SIZE_MAX || export_slot_reserved) {
        unlock();
        copy_cstr(error_out, error_out_size, "stream_slots_full");
        return false;
    }

    streams_[free_index] = stream;
    stream_out = stream;
    unlock();

    wake();
    return true;
}

bool StorageStreamService::status(
    const StorageByteStream &stream,
    StorageStreamStatus &status_out) const {
    status_out = StorageStreamStatus();
    if (!ready() || !lock(0)) return false;

    status_out.state = stream.state.load(std::memory_order_acquire);
    status_out.size = stream.size;
    status_out.modified = stream.modified;
    copy_cstr(status_out.error, sizeof(status_out.error), stream.error);
    unlock();
    return true;
}

bool StorageStreamService::attach(StorageByteStream &stream) {
    if (!ready() || !lock(0)) return false;

    const bool can_attach =
        stream.state.load(std::memory_order_acquire) ==
            StorageStreamState::Ready &&
        !stream.transfer.consumer_attached() &&
        !stream.transfer.consumer_closed();
    if (can_attach) stream.transfer.attach(nonzero_millis(millis()));
    unlock();

    if (can_attach) wake();
    return can_attach;
}

StorageStreamRead StorageStreamService::read(
    StorageByteStream &stream,
    uint8_t *buffer,
    size_t max_length,
    size_t offset) {
    StorageStreamRead result;
    if (!ready()) {
        result.state = StorageStreamReadState::Error;
        return result;
    }

    const PreparedByteRead prepared = stream.transfer.read(
        buffer, max_length, offset, nonzero_millis(millis()));
    result.bytes = prepared.bytes;
    if (prepared.state == PreparedByteReadState::Data) {
        result.state = StorageStreamReadState::Data;
        wake();
        return result;
    }
    if (prepared.state == PreparedByteReadState::Retry) {
        result.state = StorageStreamReadState::Retry;
        result.wait = prepared.wait;
        return result;
    }

    const StorageStreamState state =
        stream.state.load(std::memory_order_acquire);
    result.state = state == StorageStreamState::Error
        ? StorageStreamReadState::Error
        : StorageStreamReadState::End;
    return result;
}

void StorageStreamService::finish(StorageByteStream &stream, bool complete) {
    if (!ready()) return;

    stream.transfer.finish(complete);
    wake();
}

bool StorageStreamService::try_begin_write(const void *owner,
                                           const char *path,
                                           uint64_t offset,
                                           uint64_t length,
                                           bool subtree) {
    if (!owner || !lock(0)) return false;

    if (write_owner_ == owner) {
        unlock();
        return true;
    }

    if (!path || !path[0] || length == 0 ||
        strlen(path) >= sizeof(write_path_) || write_owner_ ||
        read_conflicts_locked(path, offset, length, subtree)) {
        unlock();
        return false;
    }

    write_owner_ = owner;
    copy_cstr(write_path_, sizeof(write_path_), path);
    write_offset_ = offset;
    write_length_ = length;
    write_subtree_ = subtree;
    unlock();
    return true;
}

void StorageStreamService::end_write(const void *owner) {
    if (!owner || !lock_ ||
        xSemaphoreTake(lock_, UINT32_MAX) != pdTRUE) {
        return;
    }

    if (write_owner_ == owner) {
        write_owner_ = nullptr;
        write_path_[0] = '\0';
        write_offset_ = 0;
        write_length_ = 0;
        write_subtree_ = false;
    }

    unlock();
    wake();
}

bool StorageStreamService::read_conflicts_locked(const char *path,
                                                  uint64_t offset,
                                                  uint64_t length,
                                                  bool subtree) const {
    if (!path || !path[0] || length == 0) return false;

    for (const std::shared_ptr<StorageByteStream> &stream : streams_) {
        if (!stream || stream->transfer.producer_done() ||
            !path_matches(path, stream->path, subtree)) {
            continue;
        }

        uint64_t read_length = stream->source_length;
        if (read_length == 0) {
            read_length = stream->metadata_ready
                ? stream->source_size - stream->source_offset
                : UINT64_MAX - stream->source_offset;
        }

        if (ranges_overlap(offset, length, stream->source_offset,
                           read_length)) {
            return true;
        }
    }

    return false;
}

bool StorageStreamService::writer_conflicts_locked(const char *path,
                                                    uint64_t offset,
                                                    uint64_t length) const {
    return write_owner_ && path_matches(write_path_, path, write_subtree_) &&
           ranges_overlap(offset,
                          length ? length : UINT64_MAX - offset,
                          write_offset_, write_length_);
}

void StorageStreamService::close_input_locked(StorageByteStream &stream) {
    if (!stream.input_open) return;

    stream.input.close();
    stream.input_open = false;
}

void StorageStreamService::fail_locked(StorageByteStream &stream,
                                       const char *error) {
    copy_cstr(stream.error, sizeof(stream.error), error);
    stream.ready_ms = nonzero_millis(millis());
    stream.state.store(StorageStreamState::Error,
                       std::memory_order_release);
    stream.transfer.mark_producer_done();
    close_input_locked(stream);
}

bool StorageStreamService::open_locked(StorageByteStream &stream) {
    const size_t ring_bytes =
        Memory::buffer_budget(STREAM_RING_BYTES, STREAM_READY_BYTES);
    stream.ring_storage = static_cast<uint8_t *>(
        Memory::alloc_large(ring_bytes, false));
    if (!stream.ring_storage) {
        fail_locked(stream, "stream_buffer_alloc");
        return false;
    }

    {
        errno = 0;
        stream.input = Storage::open_sequential(stream.path, &stream.short_read);
        const int open_error = errno;
        if (!stream.input &&
            !(stream.missing_ok && open_error == ENOENT)) {
            Log::logf(CAT_STORAGE, LOG_WARN,
                      "stream open failed errno=%d path=%s\n",
                      open_error, stream.path);
        }

        if (stream.input && !stream.input.isDirectory()) {
            stream.source_size = static_cast<uint64_t>(stream.input.size());
            stream.modified = file_modified(stream.input);
            stream.input_open = true;
        } else if (stream.input) {
            stream.input.close();
        }
    }

    if (!stream.input_open) {
        fail_locked(stream, "stream_open_failed");
        return false;
    }
    const bool size_changed =
        stream.verification != StorageStreamVerification::None &&
        stream.source_size != stream.expected_size;
    const bool modified_changed =
        stream.verification == StorageStreamVerification::SizeAndModified &&
        stream.modified != stream.expected_modified;
    if (size_changed || modified_changed) {
        fail_locked(stream, "snapshot_changed");
        return false;
    }

    if (stream.source_offset > stream.source_size ||
        stream.source_offset > UINT32_MAX) {
        fail_locked(stream, "stream_range_invalid");
        return false;
    }

    const uint64_t available = stream.source_size - stream.source_offset;
    stream.size = stream.source_length == 0
        ? available
        : stream.source_length;
    if (stream.size > available ||
        (stream.source_offset != 0 &&
         !stream.input.seek(static_cast<uint32_t>(stream.source_offset),
                            SeekSet))) {
        fail_locked(stream, "stream_range_invalid");
        return false;
    }

    stream.transfer.bind(stream.ring_storage, ring_bytes);
    stream.metadata_ready = true;
    stream.ready_ms = nonzero_millis(millis());
    if (stream.size == 0) {
        stream.transfer.mark_producer_done();
        stream.state.store(StorageStreamState::Ready,
                           std::memory_order_release);
        close_input_locked(stream);
    }
    return true;
}

bool StorageStreamService::produce_locked(StorageByteStream &stream) {
    if (!stream.metadata_ready) return open_locked(stream);
    if (stream.transfer.producer_done()) return false;

    size_t span_length = 0;
    uint8_t *span = stream.transfer.write_span(span_length);
    if (!span || span_length == 0) return false;

    span_length = std::min(span_length, STREAM_READ_BYTES);
    const uint64_t remaining = stream.size - stream.produced;
    const size_t wanted = remaining < span_length
        ? static_cast<size_t>(remaining)
        : span_length;

    size_t bytes_read = 0;
    if (wanted > 0) {
        bytes_read = stream.input.read(span, wanted);
    }
    if (wanted > 0 && bytes_read != wanted) {
        Log::logf(CAT_STORAGE, LOG_WARN,
                  "stream short read offset=%llu expected=%u read=%u errno=%d eof=%u ferror=%u path=%s\n",
                  static_cast<unsigned long long>(stream.source_offset + stream.produced),
                  static_cast<unsigned>(wanted), static_cast<unsigned>(bytes_read),
                  stream.short_read.error_number, static_cast<unsigned>(stream.short_read.eof),
                  static_cast<unsigned>(stream.short_read.file_error), stream.path);
        fail_locked(stream, "stream_read_short");
        return true;
    }
    if (!stream.transfer.commit_write(bytes_read)) {
        fail_locked(stream, "stream_ring_commit");
        return true;
    }

    stream.produced += bytes_read;
    if (stream.produced >= stream.size) {
        uint64_t final_size = 0;
        uint64_t final_modified = 0;
        {
            final_size = static_cast<uint64_t>(stream.input.size());
            final_modified = file_modified(stream.input);
        }
        const bool size_changed =
            stream.verification != StorageStreamVerification::None &&
            final_size != stream.expected_size;
        const bool modified_changed =
            stream.verification == StorageStreamVerification::SizeAndModified &&
            final_modified != stream.expected_modified;
        if (size_changed || modified_changed) {
            fail_locked(stream, "snapshot_changed");
            return true;
        }

        stream.transfer.mark_producer_done();
        close_input_locked(stream);
    }

    const bool ready =
        stream.transfer.readable() >= STREAM_READY_BYTES ||
        stream.transfer.producer_done();
    if (ready) {
        stream.state.store(StorageStreamState::Ready,
                           std::memory_order_release);
    }
    return true;
}

void StorageStreamService::retire_locked(size_t index,
                                         StorageStreamState state) {
    if (index >= STREAM_CAPACITY || !streams_[index]) return;

    StorageByteStream &stream = *streams_[index];
    close_input_locked(stream);
    stream.state.store(state, std::memory_order_release);
    streams_[index].reset();
}

bool StorageStreamService::step_stream_locked(size_t index) {
    if (index >= STREAM_CAPACITY || !streams_[index]) return false;

    StorageByteStream &stream = *streams_[index];
    const uint32_t now_ms = nonzero_millis(millis());
    if (stream.transfer.cancel_requested()) {
        retire_locked(index, StorageStreamState::Cancelled);
        return true;
    }

    const StorageStreamState state =
        stream.state.load(std::memory_order_acquire);
    if (state == StorageStreamState::Error) {
        const bool expired = millis_deadline_reached(
            now_ms, stream.ready_ms + STREAM_CONSUMER_TIMEOUT_MS);
        if (stream.transfer.consumer_closed() || expired) {
            retire_locked(index, StorageStreamState::Error);
            return true;
        }
        return false;
    }

    const bool attach_expired =
        stream.metadata_ready &&
        !stream.transfer.consumer_attached() &&
        millis_deadline_reached(
            now_ms, stream.ready_ms + STREAM_CONSUMER_TIMEOUT_MS);
    if (attach_expired) {
        retire_locked(index, StorageStreamState::Cancelled);
        return true;
    }

    const bool inactive =
        stream.transfer.consumer_attached() &&
        !stream.transfer.consumer_closed() &&
        millis_deadline_reached(
            now_ms,
            stream.transfer.consumer_activity_ms() +
                STREAM_CONSUMER_TIMEOUT_MS);
    if (inactive) {
        retire_locked(index, StorageStreamState::Cancelled);
        return true;
    }

    if (stream.transfer.producer_done()) {
        const bool complete = stream.transfer.consumed() == stream.size;
        if (stream.transfer.consumer_closed()) {
            retire_locked(index,
                          complete ? StorageStreamState::Ready
                                   : StorageStreamState::Cancelled);
            return true;
        }
        return false;
    }

    return produce_locked(stream);
}

bool StorageStreamService::step_lane_locked(StorageStreamLane lane) {
    const size_t start_index = next_stream_;
    for (size_t offset = 0; offset < STREAM_CAPACITY; ++offset) {
        const size_t index = (start_index + offset) % STREAM_CAPACITY;
        if (!streams_[index] || streams_[index]->lane != lane) continue;

        next_stream_ = (index + 1) % STREAM_CAPACITY;
        if (step_stream_locked(index)) return true;
    }
    return false;
}

bool StorageStreamService::step() {
    if (!ready() || !lock(20)) return false;

    const bool worked = step_lane_locked(StorageStreamLane::Foreground) ||
                        step_lane_locked(StorageStreamLane::Export);
    unlock();
    return worked;
}

bool StorageStreamService::release_media() {
    if (!lock(0)) return false;

    for (size_t i = 0; i < STREAM_CAPACITY; ++i) {
        if (streams_[i]) retire_locked(i, StorageStreamState::Cancelled);
    }
    const bool idle = write_owner_ == nullptr;
    unlock();
    return idle;
}

}  // namespace aircannect
