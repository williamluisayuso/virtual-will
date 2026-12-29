#include "disk_image.h"

#include <windows.h>
#include <algorithm>
#include <stdexcept>

namespace vw {
namespace {

constexpr uint64_t kMaxChunk = 1ull << 30;   // ReadFile/WriteFile take a DWORD

std::wstring widen(const std::string& s) {
    if (s.empty() || s.size() > 32767 || s.find('\0') != std::string::npos)
        throw std::runtime_error("invalid disk image path");
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), int(s.size()), nullptr, 0);
    if (n <= 0) throw std::runtime_error("disk image path is not valid UTF-8");
    std::wstring w(size_t(n), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), int(s.size()), w.data(), n);
    return w;
}

OVERLAPPED at(uint64_t offset) {   // explicit offset on a synchronous handle
    OVERLAPPED o{};
    o.Offset = DWORD(offset);
    o.OffsetHigh = DWORD(offset >> 32);
    return o;
}

}  // namespace

DiskImage::DiskImage(const std::string& path, bool read_only) : read_only_(read_only) {
    std::wstring wide = widen(path);
    handle_ = CreateFileW(wide.c_str(), read_only ? GENERIC_READ : GENERIC_READ | GENERIC_WRITE,
                          FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle_ == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        std::string why = e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND ? "file not found"
                        : e == ERROR_SHARING_VIOLATION ? "in use by another program"
                        : e == ERROR_ACCESS_DENIED ? "access denied"
                        : "Windows error " + std::to_string(e);
        throw std::runtime_error("cannot open disk image '" + path + "': " + why);
    }
    LARGE_INTEGER size{};
    const char* bad = nullptr;
    if (GetFileType(handle_) != FILE_TYPE_DISK || !GetFileSizeEx(handle_, &size))
        bad = "is not a regular file";
    else if (size.QuadPart <= 0 || size.QuadPart % kSector)
        bad = "must have a size that is a non-zero multiple of 512 bytes";
    if (bad) {
        CloseHandle(handle_);
        throw std::runtime_error("disk image '" + path + "' " + bad);
    }
    size_ = uint64_t(size.QuadPart);
}

DiskImage::~DiskImage() { CloseHandle(handle_); }

bool DiskImage::read(uint64_t offset, void* dst, uint64_t len) {
    if (!in_range(offset, len)) return false;
    auto* p = static_cast<uint8_t*>(dst);
    while (len) {
        OVERLAPPED o = at(offset);
        DWORD done = 0;
        if (!ReadFile(handle_, p, DWORD(std::min(len, kMaxChunk)), &done, &o) || !done) return false;
        p += done, offset += done, len -= done;
    }
    return true;
}

bool DiskImage::write(uint64_t offset, const void* src, uint64_t len) {
    if (read_only_ || !in_range(offset, len)) return false;
    auto* p = static_cast<const uint8_t*>(src);
    while (len) {
        OVERLAPPED o = at(offset);
        DWORD done = 0;
        dirty_ = true;
        if (!WriteFile(handle_, p, DWORD(std::min(len, kMaxChunk)), &done, &o) || !done) return false;
        p += done, offset += done, len -= done;
    }
    return true;
}

bool DiskImage::flush() {
    if (!dirty_) return true;   // nobody else can write, so nothing to flush
    if (!FlushFileBuffers(handle_)) return false;
    dirty_ = false;
    return true;
}

}  // namespace vw
