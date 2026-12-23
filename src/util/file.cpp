#include "util/file.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <system_error>

namespace mobs {

UniqueFd::~UniqueFd() {
    if (fd_ >= 0) ::close(fd_);
}

void throw_errno(const std::string& what) {
    throw std::system_error(errno, std::generic_category(), what);
}

UniqueFd open_file(const std::filesystem::path& p, int flags) {
    UniqueFd fd(::open(p.c_str(), flags | O_CLOEXEC, 0644));
    if (!fd) throw_errno("open " + p.string());
    return fd;
}

void write_all(int fd, std::string_view data) {
    while (!data.empty()) {
        const ssize_t n = ::write(fd, data.data(), data.size());
        if (n < 0) {
            if (errno == EINTR) continue;
            throw_errno("write");
        }
        data.remove_prefix(static_cast<std::size_t>(n));
    }
}

std::string read_file(const std::filesystem::path& p) {
    const UniqueFd fd = open_file(p, O_RDONLY);
    struct stat st{};
    if (::fstat(fd.get(), &st) != 0) throw_errno("stat " + p.string());
    std::string out(static_cast<std::size_t>(st.st_size), '\0');
    std::size_t done = 0;
    while (done < out.size()) {
        const ssize_t n = ::read(fd.get(), out.data() + done, out.size() - done);
        if (n < 0) {
            if (errno == EINTR) continue;
            throw_errno("read " + p.string());
        }
        if (n == 0) break;
        done += static_cast<std::size_t>(n);
    }
    out.resize(done);
    return out;
}

void sync_fd(int fd) {
#ifdef F_FULLFSYNC
    if (::fcntl(fd, F_FULLFSYNC) == 0) return;  // unsupported on some file systems: fall back
#endif
    if (::fsync(fd) != 0) throw_errno("fsync");
}

void sync_dir(const std::filesystem::path& dir) {
    const UniqueFd fd = open_file(dir, O_RDONLY | O_DIRECTORY);
    sync_fd(fd.get());
}

void write_file_atomically(const std::filesystem::path& p, std::string_view data) {
    auto tmp = p;
    tmp += ".tmp";
    {
        const UniqueFd fd = open_file(tmp, O_WRONLY | O_CREAT | O_TRUNC);
        write_all(fd.get(), data);
        sync_fd(fd.get());
    }
    std::filesystem::rename(tmp, p);
    sync_dir(p.parent_path());
}

}  // namespace mobs
