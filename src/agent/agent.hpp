// Follows log files and sends new lines to a HEC endpoint.
//
// Delivery is at-least-once: the position in a file moves only after the server has
// accepted the lines, and is written to the state file every 200 ms. The log files
// themselves are the queue while the server is busy or down.
#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <set>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <vector>

#include "net/http_client.hpp"
#include "util/file.hpp"

namespace mobs {

struct AgentConfig {
    std::vector<std::string> patterns;  // paths, may contain * ? [ ]
    std::string server_host = "127.0.0.1";
    std::uint16_t server_port = 8088;
    std::string token;
    std::string host;  // "host" of the events
    std::string sourcetype = "log";
    std::filesystem::path state = "agent.state";
    std::chrono::milliseconds poll{250};
    // How long a renamed or deleted file is still read: its writer may not have noticed yet.
    std::chrono::milliseconds linger{60'000};
};

// The server refuses the events for a reason that waiting does not remove.
struct AgentRejected : std::runtime_error {
    using std::runtime_error::runtime_error;
};

class Agent {
public:
    // Reads the state file. Throws if another agent uses it.
    explicit Agent(AgentConfig cfg);

    // Sends until stopped. Waits and repeats while the server cannot be reached or is busy.
    void run(std::stop_token stop);

    // One round: looks for files and sends at most one batch of each. Returns true if some
    // file has more to send. Throws HttpError if the server did not take a batch.
    bool step();
    void save_state();

    std::uint64_t sent() const noexcept { return sent_; }

private:
    using Clock = std::chrono::steady_clock;
    // A file is recognized by its inode and a checksum of its first bytes, so a renamed file
    // continues where it was, and a new file in its place starts at 0.
    struct File {
        std::string path;  // where it was found first
        std::uint64_t dev = 0, ino = 0;
        std::uint64_t offset = 0;  // everything before it was accepted by the server
        std::uint32_t head_length = 0, head_crc = 0;
        std::int64_t last_time = 0;  // timestamp found last, 0 = none yet
        UniqueFd fd;
        bool matched = true;  // still found under a pattern
        Clock::time_point last_growth{};
    };
    struct Batch {
        std::string body;
        std::uint64_t events = 0, end = 0;
        bool more = false;
    };

    void load_state();
    void discover();
    void find_renamed();
    std::optional<File> open(const std::string& path);
    static bool resume(File& f, const File& saved);
    static void remember_head(File& f);
    Batch read_batch(File& f, bool flush);
    void send(const Batch& b);
    void append_event(std::string& body, File& f, std::string_view line) const;

    AgentConfig cfg_;
    UniqueFd lock_;
    HttpClient client_;
    std::vector<File> files_;
    std::vector<File> saved_;  // from the state file, not found yet
    std::set<std::string> unreadable_;
    std::string saved_text_;
    std::uint64_t sent_ = 0;
};

}  // namespace mobs
