// Thin RAII layer over POSIX files. Errors are reported as std::system_error.
#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace mobs {

class UniqueFd {
public:
    UniqueFd() = default;
    explicit UniqueFd(int fd) : fd_(fd) {}
    UniqueFd(UniqueFd&& o) noexcept : fd_(std::exchange(o.fd_, -1)) {}
    UniqueFd& operator=(UniqueFd&& o) noexcept {
        std::swap(fd_, o.fd_);
        return *this;
    }
    ~UniqueFd();
    int get() const noexcept { return fd_; }
    explicit operator bool() const noexcept { return fd_ >= 0; }

private:
    int fd_ = -1;
};

[[noreturn]] void throw_errno(const std::string& what);

UniqueFd open_file(const std::filesystem::path& p, int flags);
void write_all(int fd, std::string_view data);
std::string read_file(const std::filesystem::path& p);

// Forces data to the device (F_FULLFSYNC on macOS, where fsync stops at the drive cache).
void sync_fd(int fd);
// Makes a create, rename or delete inside `dir` durable.
void sync_dir(const std::filesystem::path& dir);

// Readers see either no file or the complete file, also after a crash.
void write_file_atomically(const std::filesystem::path& p, std::string_view data);

}  // namespace mobs
