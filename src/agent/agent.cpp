#include "agent/agent.hpp"

#include <fcntl.h>
#include <fnmatch.h>
#include <glob.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <sstream>

#include "agent/log_line.hpp"
#include "net/api.hpp"
#include "util/crc32c.hpp"
#include "util/json.hpp"

namespace mobs {
namespace {

constexpr std::size_t kRead = 256 * 1024;
constexpr std::size_t kMaxLine = 64 * 1024;   // longer lines are split
constexpr std::size_t kMaxBody = 512 * 1024;  // one more line still fits in a request (1 MiB)
constexpr std::size_t kMaxAccessLine = 8 * 1024;
constexpr std::size_t kHead = 256;
constexpr std::string_view kStateHeader = "miniobserver agent state 1";
constexpr std::chrono::milliseconds kFirstWait{100}, kLongestWait{5000}, kSaveEvery{200};

std::string read_at(int fd, std::uint64_t offset, std::size_t n) {
    std::string out(n, '\0');
    std::size_t done = 0;
    while (done < n) {
        const ssize_t r = ::pread(fd, out.data() + done, n - done, static_cast<off_t>(offset + done));
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) throw_errno("read");
        if (r == 0) break;
        done += static_cast<std::size_t>(r);
    }
    out.resize(done);
    return out;
}

std::uint64_t file_size(int fd) {
    struct stat st{};
    if (::fstat(fd, &st) != 0) throw_errno("stat");
    return static_cast<std::uint64_t>(st.st_size);
}

bool starts_with_head(int fd, std::uint32_t length, std::uint32_t crc) {
    const std::string head = read_at(fd, 0, length);
    return head.size() == length && crc32c(head) == crc;
}

std::vector<std::string> matching_paths(const std::string& pattern) {
    glob_t g{};
    std::vector<std::string> out;
    if (::glob(pattern.c_str(), 0, nullptr, &g) == 0) out.assign(g.gl_pathv, g.gl_pathv + g.gl_pathc);
    ::globfree(&g);
    return out;
}

void say(const std::string& text) {
    std::printf("agent: %s\n", text.c_str());
    std::fflush(stdout);
}

}  // namespace

Agent::Agent(AgentConfig cfg) : cfg_(std::move(cfg)), client_(cfg_.server_host, cfg_.server_port) {
    auto lock_path = cfg_.state;
    lock_path += ".lock";
    lock_ = open_file(lock_path, O_RDWR | O_CREAT);
    if (::flock(lock_.get(), LOCK_EX | LOCK_NB) != 0) {
        throw std::runtime_error("another agent uses " + cfg_.state.string() + "; give this one its own --state");
    }
    load_state();
}

// One line per file: inode, offset, length and checksum of the head, path.
void Agent::load_state() {
    if (!std::filesystem::exists(cfg_.state)) return;
    std::istringstream in(read_file(cfg_.state));
    std::string line;
    std::getline(in, line);
    if (line != kStateHeader) throw std::runtime_error(cfg_.state.string() + " is not an agent state file");
    while (std::getline(in, line)) {
        std::istringstream fields(line);
        File f;
        if (!(fields >> f.ino >> f.offset >> f.head_length >> f.head_crc) || fields.get() != ' ' ||
            !std::getline(fields, f.path) || f.head_length > kHead) {
            throw std::runtime_error(cfg_.state.string() + " is damaged");
        }
        saved_.push_back(std::move(f));
    }
}

void Agent::save_state() {
    std::ostringstream out;
    out << kStateHeader << '\n';
    for (const auto* list : {&files_, &saved_}) {
        for (const File& f : *list) {
            if (list == &files_ && !f.fd) continue;  // finished
            out << f.ino << ' ' << f.offset << ' ' << f.head_length << ' ' << f.head_crc << ' ' << f.path << '\n';
        }
    }
    std::string text = out.str();
    if (text == saved_text_) return;
    write_file_atomically(std::filesystem::absolute(cfg_.state), text);
    saved_text_ = std::move(text);
}

void Agent::remember_head(File& f) {
    const auto want = static_cast<std::uint32_t>(std::min<std::uint64_t>(f.offset, kHead));
    if (want == f.head_length) return;
    const std::string head = read_at(f.fd.get(), 0, want);
    if (head.size() != want) return;  // truncated just now; the next round notices
    f.head_length = want;
    f.head_crc = crc32c(head);
}

std::optional<Agent::File> Agent::open(const std::string& path) {
    File f;
    f.fd = UniqueFd(::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK));
    struct stat st{};
    if (!f.fd || ::fstat(f.fd.get(), &st) != 0) {
        if (errno != ENOENT && unreadable_.insert(path).second) {
            std::fprintf(stderr, "agent: cannot read %s: %s\n", path.c_str(), std::generic_category().message(errno).c_str());
        }
        return std::nullopt;
    }
    unreadable_.erase(path);
    f.path = path;
    f.dev = static_cast<std::uint64_t>(st.st_dev);
    f.ino = static_cast<std::uint64_t>(st.st_ino);
    f.last_growth = Clock::now();
    return f;
}

// Continues where an earlier run stopped, unless it is another file that got the same inode.
bool Agent::resume(File& f, const File& saved) {
    if (file_size(f.fd.get()) < saved.offset || !starts_with_head(f.fd.get(), saved.head_length, saved.head_crc)) return false;
    f.path = saved.path;
    f.offset = saved.offset;
    f.head_length = saved.head_length;
    f.head_crc = saved.head_crc;
    return true;
}

void Agent::discover() {
    for (File& f : files_) f.matched = false;
    for (const auto& pattern : cfg_.patterns) {
        for (const auto& path : matching_paths(pattern)) {
            struct stat st{};
            if (::stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) continue;
            const auto known = std::find_if(files_.begin(), files_.end(), [&](const File& f) {
                return f.ino == static_cast<std::uint64_t>(st.st_ino) && f.dev == static_cast<std::uint64_t>(st.st_dev);
            });
            if (known != files_.end()) {
                known->matched = true;
                continue;
            }
            auto f = open(path);
            if (!f) continue;
            const auto saved = std::find_if(saved_.begin(), saved_.end(), [&](const File& s) { return s.ino == f->ino; });
            if (saved != saved_.end()) {
                resume(*f, *saved);
                saved_.erase(saved);
            }
            say("following " + path + " from byte " + std::to_string(f->offset));
            files_.push_back(std::move(*f));
        }
    }
    if (!saved_.empty()) find_renamed();
}

// Files that were renamed while no agent was running: "app.log" is new, and the rest of the
// old one is in "app.log.1".
void Agent::find_renamed() {
    for (const File& s : saved_) {
        const bool wanted = std::any_of(cfg_.patterns.begin(), cfg_.patterns.end(), [&](const std::string& p) {
            return ::fnmatch(p.c_str(), s.path.c_str(), FNM_PATHNAME) == 0;
        });
        if (!wanted) continue;
        const auto dir = std::filesystem::path(s.path).parent_path();
        std::error_code ec;
        for (const auto& entry : std::filesystem::directory_iterator(dir.empty() ? "." : dir, ec)) {
            struct stat st{};
            if (::stat(entry.path().c_str(), &st) != 0 || static_cast<std::uint64_t>(st.st_ino) != s.ino) continue;
            auto f = open(entry.path().string());
            if (!f || !resume(*f, s)) continue;
            f->matched = false;
            say("reading the rest of " + entry.path().string() + " from byte " + std::to_string(f->offset));
            files_.insert(files_.begin(), std::move(*f));  // older lines first
            break;
        }
    }
    saved_.clear();
}

void Agent::append_event(std::string& body, File& f, std::string_view line) const {
    const std::int64_t now = now_ms();
    if (const auto t = find_timestamp(line, now)) f.last_time = *t;
    // A line without a timestamp continues the one before, as in a stack trace.
    const std::int64_t time = f.last_time ? f.last_time : now;
    JsonWriter j;
    j.begin_object();
    j.key("time").number(static_cast<double>(time) / 1000);
    j.key("host").string(cfg_.host);
    j.key("source").string(to_utf8(f.path));
    j.key("sourcetype").string(cfg_.sourcetype);
    if (line.size() <= kMaxAccessLine) {
        if (const auto fields = access_log_fields(line); !fields.empty()) {
            j.key("fields").begin_object();
            for (const auto& [name, value] : fields) j.key(name).string(to_utf8(value));
            j.end_object();
        }
    }
    j.key("event").string(to_utf8(line));
    j.end_object();
    body += j.take();
}

// Complete lines after the current position. `flush`: the last line may lack its newline.
Agent::Batch Agent::read_batch(File& f, bool flush) {
    const std::uint64_t size = file_size(f.fd.get());
    if (size < f.offset || !starts_with_head(f.fd.get(), f.head_length, f.head_crc)) {
        say(f.path + " was truncated, reading it from the start");
        f.offset = f.head_length = f.head_crc = 0;
        f.last_time = 0;
    }
    Batch b;
    b.end = f.offset;
    const std::string data = read_at(f.fd.get(), f.offset, static_cast<std::size_t>(std::min<std::uint64_t>(size - f.offset, kRead)));
    const bool at_end = f.offset + data.size() >= size;
    std::size_t pos = 0;
    while (pos < data.size() && b.body.size() < kMaxBody) {
        const std::size_t newline = data.find('\n', pos);
        std::size_t end = std::min(newline, data.size()), next = end + 1;
        if (end - pos > kMaxLine) {
            next = end = pos + kMaxLine;
        } else if (newline == std::string::npos) {
            if (!flush || !at_end) break;
            next = end;
        }
        std::string_view line = std::string_view(data).substr(pos, end - pos);
        if (line.ends_with('\r')) line.remove_suffix(1);
        if (!line.empty()) {
            append_event(b.body, f, line);
            ++b.events;
        }
        pos = next;
    }
    b.end += pos;
    b.more = pos > 0 && b.end < size;
    return b;
}

void Agent::send(const Batch& b) {
    const auto r = client_.request("POST", "/services/collector/event", b.body, std::chrono::seconds(10),
                                   {{"Authorization", "Splunk " + cfg_.token}});
    if (r.status == 200) {
        sent_ += b.events;
        return;
    }
    const std::string what = "the server answered HTTP " + std::to_string(r.status) + ": " + r.body;
    if (r.status >= 500) throw HttpError(what);
    throw AgentRejected(what);
}

bool Agent::step() {
    std::erase_if(files_, [](const File& f) { return !f.fd; });
    discover();
    bool more = false;
    for (File& f : files_) {
        const bool leave = !f.matched && Clock::now() - f.last_growth >= cfg_.linger;
        const Batch b = read_batch(f, leave);
        if (!b.body.empty()) send(b);
        if (b.end != f.offset) {
            f.offset = b.end;
            f.last_growth = Clock::now();
            remember_head(f);
        } else if (leave) {
            f.fd = {};  // removed from the list by the next round
        }
        more = more || b.more;
    }
    return more;
}

void Agent::run(std::stop_token stop) {
    std::mutex mu;
    std::condition_variable_any cv;
    const auto wait = [&](std::chrono::milliseconds t) {
        std::unique_lock lock(mu);
        cv.wait_for(lock, stop, t, [] { return false; });
    };
    Clock::time_point last_save{};
    int failures = 0;
    while (!stop.stop_requested()) {
        try {
            const bool more = step();
            if (failures > 1) std::fprintf(stderr, "agent: sending again\n");
            failures = 0;
            if (Clock::now() - last_save >= kSaveEvery) {
                save_state();
                last_save = Clock::now();
            }
            if (!more) wait(cfg_.poll);
        } catch (const HttpError& e) {
            // A single failure is normal: the server closes connections that were idle.
            if (++failures == 2) std::fprintf(stderr, "agent: %s; will keep trying\n", e.what());
            wait(std::min(kLongestWait, kFirstWait * (1 << std::min(failures - 1, 6))));
        } catch (...) {
            save_state();
            throw;
        }
    }
    save_state();
}

}  // namespace mobs
