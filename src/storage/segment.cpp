#include "storage/segment.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zstd.h>

#include <algorithm>
#include <cerrno>
#include <unordered_map>

#include "util/crc32c.hpp"
#include "util/text.hpp"

namespace mobs {
namespace {

constexpr std::string_view kMagic = "MOBSSEG1";
constexpr std::string_view kEndMagic = "MOBSEND1";
constexpr std::size_t kTrailerSize = 24;
constexpr std::size_t kMaxBlock = 256u << 20;  // sanity limit when reading

struct CctxDeleter {
    void operator()(ZSTD_CCtx* c) const { ZSTD_freeCCtx(c); }
};
struct DctxDeleter {
    void operator()(ZSTD_DCtx* c) const { ZSTD_freeDCtx(c); }
};

std::string compress(ZSTD_CCtx* ctx, std::string_view data, int level) {
    std::string out(ZSTD_compressBound(data.size()), '\0');
    const std::size_t n = ZSTD_compressCCtx(ctx, out.data(), out.size(), data.data(), data.size(), level);
    if (ZSTD_isError(n)) throw std::runtime_error(std::string("zstd: ") + ZSTD_getErrorName(n));
    out.resize(n);
    return out;
}

struct Postings {
    std::uint32_t count = 0;
    std::uint32_t last = 0;
    ByteWriter deltas;

    void add(std::uint32_t ordinal) {
        if (count > 0 && last == ordinal) return;  // term repeated within one event
        deltas.varint(count == 0 ? ordinal : ordinal - last);
        last = ordinal;
        ++count;
    }
};

class FileSource final : public ByteSource {
public:
    explicit FileSource(const std::filesystem::path& p) : fd_(open_file(p, O_RDONLY)) {
        struct stat st{};
        if (::fstat(fd_.get(), &st) != 0) throw_errno("stat " + p.string());
        size_ = static_cast<std::uint64_t>(st.st_size);
    }
    std::uint64_t size() const override { return size_; }
    std::string read(std::uint64_t offset, std::size_t n) const override {
        if (offset > size_ || n > size_ - offset) throw CorruptData("read past the end of the segment");
        std::string out(n, '\0');
        std::size_t done = 0;
        while (done < n) {
            const ssize_t r = ::pread(fd_.get(), out.data() + done, n - done, static_cast<off_t>(offset + done));
            if (r < 0 && errno == EINTR) continue;
            if (r < 0) throw_errno("pread");
            if (r == 0) throw CorruptData("segment file is shorter than expected");
            done += static_cast<std::size_t>(r);
        }
        return out;
    }

private:
    UniqueFd fd_;
    std::uint64_t size_ = 0;
};

class MemorySource final : public ByteSource {
public:
    explicit MemorySource(std::string d) : data_(std::move(d)) {}
    std::uint64_t size() const override { return data_.size(); }
    std::string read(std::uint64_t offset, std::size_t n) const override {
        if (offset > data_.size() || n > data_.size() - offset) throw CorruptData("read past the end of the segment");
        return data_.substr(offset, n);
    }

private:
    std::string data_;
};

void check_crc([[maybe_unused]] std::string_view data, [[maybe_unused]] std::uint32_t crc) {
#ifndef FUZZING_BUILD_MODE_UNSAFE_FOR_PRODUCTION  // lets the fuzzer reach the code behind it
    if (crc32c(data) != crc) throw CorruptData("segment checksum mismatch");
#endif
}

}  // namespace

std::unique_ptr<ByteSource> file_source(const std::filesystem::path& p) { return std::make_unique<FileSource>(p); }
std::unique_ptr<ByteSource> memory_source(std::string d) { return std::make_unique<MemorySource>(std::move(d)); }

std::string build_segment(std::vector<const Event*> events, std::uint64_t gen, const SegmentOptions& opt) {
    if (events.empty()) throw std::invalid_argument("a segment needs at least one event");
    std::stable_sort(events.begin(), events.end(), [](auto* a, auto* b) { return a->time_ms < b->time_ms; });

    const std::unique_ptr<ZSTD_CCtx, CctxDeleter> ctx(ZSTD_createCCtx());
    std::string file(kMagic);
    ByteWriter footer;
    footer.fixed(gen);
    footer.varint(events.size());
    std::uint64_t raw_bytes = 0;
    for (const Event* e : events) raw_bytes += e->raw.size();
    footer.fixed(raw_bytes);

    const auto put_block = [&](const ByteWriter& block, ByteWriter& table) {
        const std::string z = compress(ctx.get(), block.data(), opt.zstd_level);
        table.fixed<std::uint64_t>(file.size());
        table.fixed(static_cast<std::uint32_t>(z.size()));
        table.fixed(static_cast<std::uint32_t>(block.size()));
        table.fixed(crc32c(z));
        file += z;
    };

    // Events and, along the way, postings.
    std::unordered_map<std::string, Postings> index;
    ByteWriter table;
    std::uint64_t n_blocks = 0;
    ByteWriter block;
    std::uint32_t first = 0;
    FieldList extracted;
    for (std::uint32_t i = 0; i < events.size(); ++i) {
        const Event& e = *events[i];
        encode_event(block, e);

        std::size_t pos = 0;
        for (auto t = next_token(e.raw, pos); !t.empty(); t = next_token(e.raw, pos)) index[word_term(t)].add(i);
        // Every value of a repeated name is indexed although only the first one is visible
        // to queries: extra entries are allowed, missing ones are not.
        const auto add_field = [&](std::string_view k, std::string_view v) { index[field_term(k, v)].add(i); };
        add_field("host", e.host);
        add_field("source", e.source);
        add_field("sourcetype", e.sourcetype);
        for (const auto& [k, v] : e.fields) add_field(k, v);
        extracted.clear();
        extract_fields(e.raw, extracted);
        for (const auto& [k, v] : extracted) add_field(k, v);

        if (block.size() >= opt.block_bytes || i + 1 == events.size()) {
            put_block(block, table);
            table.fixed(first);
            table.fixed(i + 1 - first);
            table.fixed(events[first]->time_ms);
            table.fixed(e.time_ms);
            ++n_blocks;
            first = i + 1;
            block.clear();
        }
    }
    footer.varint(n_blocks);
    footer.raw(table.data());

    // Dictionary.
    std::vector<const std::pair<const std::string, Postings>*> terms;
    terms.reserve(index.size());
    for (const auto& entry : index) terms.push_back(&entry);
    std::sort(terms.begin(), terms.end(), [](auto* a, auto* b) { return a->first < b->first; });

    table.clear();
    std::uint64_t n_term_blocks = 0;
    std::string_view prev, first_term;
    for (std::size_t i = 0; i < terms.size(); ++i) {
        const auto& [term, postings] = *terms[i];
        if (block.size() == 0) {
            prev = {};
            first_term = term;
        }
        const auto common = static_cast<std::size_t>(
            std::mismatch(prev.begin(), prev.end(), term.begin(), term.end()).first - prev.begin());
        block.varint(common);
        block.str(std::string_view(term).substr(common));
        block.varint(postings.count);
        block.str(postings.deltas.data());
        prev = term;
        if (block.size() >= opt.term_block_bytes || i + 1 == terms.size()) {
            put_block(block, table);
            table.str(first_term);
            ++n_term_blocks;
            block.clear();
        }
    }
    footer.varint(n_term_blocks);
    footer.raw(table.data());

    ByteWriter trailer;
    trailer.fixed<std::uint64_t>(file.size());
    trailer.fixed(static_cast<std::uint32_t>(footer.size()));
    trailer.fixed(crc32c(footer.data()));
    trailer.raw(kEndMagic);
    file += footer.data();
    file += trailer.data();
    return file;
}

Segment::Segment(std::unique_ptr<ByteSource> source) : source_(std::move(source)) {
    const std::uint64_t size = source_->size();
    if (size < kMagic.size() + kTrailerSize) throw CorruptData("segment file is too short");
    if (source_->read(0, kMagic.size()) != kMagic) throw CorruptData("not a segment file");

    const std::string trailer = source_->read(size - kTrailerSize, kTrailerSize);
    ByteReader t(trailer);
    const auto footer_offset = t.fixed<std::uint64_t>();
    const auto footer_size = t.fixed<std::uint32_t>();
    const auto footer_crc = t.fixed<std::uint32_t>();
    if (t.bytes(8) != kEndMagic) throw CorruptData("segment file is incomplete");
    const std::string footer = source_->read(footer_offset, footer_size);
    check_crc(footer, footer_crc);

    ByteReader f(footer);
    gen_ = f.fixed<std::uint64_t>();
    const std::uint64_t events = f.varint();
    raw_bytes_ = f.fixed<std::uint64_t>();
    const std::size_t n_blocks = f.count(44);
    blocks_.reserve(n_blocks);
    std::uint64_t next = 0;
    for (std::size_t i = 0; i < n_blocks; ++i) {
        Block b{};
        b.offset = f.fixed<std::uint64_t>();
        b.size = f.fixed<std::uint32_t>();
        b.raw_size = f.fixed<std::uint32_t>();
        b.crc = f.fixed<std::uint32_t>();
        b.first = f.fixed<std::uint32_t>();
        b.count = f.fixed<std::uint32_t>();
        b.min_time = f.fixed<std::int64_t>();
        b.max_time = f.fixed<std::int64_t>();
        if (b.first != next || b.count == 0) throw CorruptData("inconsistent block table");
        next += b.count;
        blocks_.push_back(b);
    }
    if (blocks_.empty() || next != events || events > UINT32_MAX) throw CorruptData("inconsistent event count");
    events_ = static_cast<std::uint32_t>(events);
    min_time_ = blocks_.front().min_time;
    max_time_ = blocks_.back().max_time;

    const std::size_t n_terms = f.count(21);
    term_blocks_.reserve(n_terms);
    for (std::size_t i = 0; i < n_terms; ++i) {
        TermBlock b{};
        b.offset = f.fixed<std::uint64_t>();
        b.size = f.fixed<std::uint32_t>();
        b.raw_size = f.fixed<std::uint32_t>();
        b.crc = f.fixed<std::uint32_t>();
        b.first_term = f.str();
        term_blocks_.push_back(std::move(b));
    }
}

std::string Segment::load(std::uint64_t offset, std::uint32_t size, std::uint32_t raw_size, std::uint32_t crc) const {
    thread_local const std::unique_ptr<ZSTD_DCtx, DctxDeleter> ctx(ZSTD_createDCtx());
    const std::string z = source_->read(offset, size);
    check_crc(z, crc);
    // Compare with the frame's own size before allocating what the table claims.
    if (raw_size > kMaxBlock || ZSTD_getFrameContentSize(z.data(), z.size()) != raw_size) {
        throw CorruptData("wrong block size");
    }
    std::string out(raw_size, '\0');
    const std::size_t n = ZSTD_decompressDCtx(ctx.get(), out.data(), out.size(), z.data(), z.size());
    if (ZSTD_isError(n) || n != raw_size) throw CorruptData("block does not decompress");
    return out;
}

std::unique_ptr<EventBlock> Segment::read_block(std::size_t i) const {
    const Block& b = blocks_.at(i);
    return std::make_unique<EventBlock>(load(b.offset, b.size, b.raw_size, b.crc), b.count);
}

template <class Fn>
void Segment::for_terms(std::string_view from, Fn fn) const {
    // The last block whose first term is <= `from`, or the first block.
    auto it = std::upper_bound(term_blocks_.begin(), term_blocks_.end(), from,
                               [](std::string_view t, const TermBlock& b) { return t < b.first_term; });
    if (it != term_blocks_.begin()) --it;
    std::string term;
    for (; it != term_blocks_.end(); ++it) {
        const std::string data = load(it->offset, it->size, it->raw_size, it->crc);
        ByteReader r(data);
        term.clear();
        while (!r.empty()) {
            const auto shared = r.varint();
            if (shared > term.size()) throw CorruptData("bad term prefix");
            term.resize(shared);
            term += r.str();
            const auto count = r.varint();
            const auto postings = r.str();
            if (term >= from && !fn(std::string_view(term), count, postings)) return;
        }
    }
}

void Segment::decode_postings(std::string_view data, std::size_t count, std::vector<std::uint32_t>& out) const {
    ByteReader r(data);
    if (count > data.size()) throw CorruptData("bad postings count");
    std::uint64_t ordinal = 0;
    for (std::size_t i = 0; i < count; ++i) {
        const auto delta = r.varint();
        if (delta >= events_ || (i > 0 && delta == 0)) throw CorruptData("bad posting");
        ordinal += delta;
        if (ordinal >= events_) throw CorruptData("posting out of range");
        out.push_back(static_cast<std::uint32_t>(ordinal));
    }
}

std::vector<std::uint32_t> Segment::lookup(std::string_view term) const {
    std::vector<std::uint32_t> out;
    for_terms(term, [&](std::string_view t, std::uint64_t count, std::string_view postings) {
        if (t == term) decode_postings(postings, count, out);
        return false;
    });
    return out;
}

std::optional<std::vector<std::uint32_t>> Segment::lookup_prefix(std::string_view prefix,
                                                                 std::size_t max_postings) const {
    std::vector<std::uint32_t> out;
    bool too_many = false;
    for_terms(prefix, [&](std::string_view t, std::uint64_t count, std::string_view postings) {
        if (!t.starts_with(prefix)) return false;
        if (count > max_postings - out.size()) {
            too_many = true;
            return false;
        }
        decode_postings(postings, count, out);
        return true;
    });
    if (too_many) return std::nullopt;
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

}  // namespace mobs
