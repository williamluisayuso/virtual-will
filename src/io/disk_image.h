#pragma once
// Private to src/io: a raw disk image of fixed size.
#include <cstdint>
#include <string>

namespace vw {

class DiskImage {
public:
    static constexpr uint64_t kSector = 512;

    // Throws std::runtime_error. No other process can write or resize the file
    // while it is open, so the size read here stays true.
    DiskImage(const std::string& utf8_path, bool read_only);
    ~DiskImage();
    DiskImage(const DiskImage&) = delete;
    DiskImage& operator=(const DiskImage&) = delete;

    uint64_t size() const { return size_; }
    bool read_only() const { return read_only_; }

    // The whole range must lie inside the image, otherwise nothing happens and
    // the result is false. Writes therefore never extend the file.
    bool read(uint64_t offset, void* dst, uint64_t len);
    bool write(uint64_t offset, const void* src, uint64_t len);
    bool flush();

private:
    bool in_range(uint64_t offset, uint64_t len) const {
        return offset <= size_ && len <= size_ - offset;
    }
    void* handle_;
    uint64_t size_ = 0;
    bool read_only_;
    bool dirty_ = false;
};

}  // namespace vw
