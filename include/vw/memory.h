#pragma once
// Guest RAM: one contiguous block at guest-physical address 0.
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace vw {

class GuestMemory {
public:
    // Page-aligned, zeroed host memory. Throws std::runtime_error on failure.
    // size must be a non-zero multiple of 4096 and <= layout::kMaxRam.
    explicit GuestMemory(uint64_t size);   // implemented in src/core/memory.cpp
    ~GuestMemory();
    GuestMemory(const GuestMemory&) = delete;
    GuestMemory& operator=(const GuestMemory&) = delete;

    uint8_t* data() { return base_; }
    uint64_t size() const { return size_; }

    // Host pointer for [gpa, gpa+len), or nullptr if any byte is outside RAM.
    // The ONLY permitted way to turn a guest-supplied address into a pointer.
    uint8_t* translate(uint64_t gpa, uint64_t len) {
        if (gpa > size_ || len > size_ - gpa) return nullptr;
        return base_ + gpa;
    }
    bool write(uint64_t gpa, const void* src, uint64_t len) {
        uint8_t* p = translate(gpa, len);
        if (!p) return false;
        if (len) std::memcpy(p, src, len);
        return true;
    }
    bool read(uint64_t gpa, void* dst, uint64_t len) {
        uint8_t* p = translate(gpa, len);
        if (!p) return false;
        if (len) std::memcpy(dst, p, len);
        return true;
    }
    template <class T> bool store(uint64_t gpa, const T& v) {
        static_assert(std::is_trivially_copyable_v<T>);
        return write(gpa, &v, sizeof v);
    }
    template <class T> bool load(uint64_t gpa, T& v) {
        static_assert(std::is_trivially_copyable_v<T>);
        return read(gpa, &v, sizeof v);
    }

private:
    uint8_t* base_ = nullptr;
    uint64_t size_ = 0;
};

}  // namespace vw
