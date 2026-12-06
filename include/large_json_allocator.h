#pragma once

#include <ArduinoJson.h>

#include "memory_manager.h"

namespace aircannect {

class LargeJsonAllocator final : public ArduinoJson::Allocator {
public:
    bool allocation_failed() const { return failed_; }

    void *allocate(size_t size) override {
        auto *p = Memory::alloc_large(size, false);
        if (size && !p) failed_ = true;
        return p;
    }

    void deallocate(void *pointer) override {
        Memory::free(pointer);
    }

    void *reallocate(void *pointer, size_t size) override {
        auto *p = Memory::realloc_large(pointer, size, false);
        if (size && !p) failed_ = true;
        return p;
    }

private:
    bool failed_ = false;
};

}  // namespace aircannect
