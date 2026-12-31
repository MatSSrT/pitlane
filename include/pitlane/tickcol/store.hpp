#pragma once

// Append-oriented columnar file store with per-block, per-column zstd
// compression. Files are self-describing (schema + fixed block rows), blocks
// are immutable and published by a commit record, and readers use pread with
// column projection and time-range block skipping so the active memory layer
// receives native uncompressed columns rather than row-serialized records.
//
// File layout:
//   2048-byte header: magic, version, block rows, schema (<=32 int64 cols)
//   block: 64-byte header + 32 x 16-byte column meta + compressed payload
//   commit: 64-byte record with version, blocks, rows, end offset, first/last ts
//
// The compression codec is selected per file (None or Zstd). Zstd is loaded
// dynamically; if a zstd file is opened without libzstd.so.1, open() fails.

#include "pitlane/tickcol/block_codec.hpp"
#include "pitlane/tickcol/columnar.hpp"

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace pitlane {

inline constexpr char kTickStoreMagic[8] = {'P', 'L', 'T', 'K', 'C', '0', '0', '1'};
inline constexpr char kTickBlockMagic[8] = {'P', 'L', 'T', 'K', 'C', 'B', 'L', 'K'};
inline constexpr char kTickCommitMagic[8] = {'P', 'L', 'T', 'K', 'C', 'C', 'M', 'T'};
inline constexpr uint32_t kTickStoreVersion = 1;
inline constexpr uint32_t kTickStoreHeaderBytes = 2048;
inline constexpr uint32_t kTickBlockHeaderBytes = 64;
inline constexpr uint32_t kTickBlockMetaBytes = kTickMaxColumns * 16;
inline constexpr uint32_t kTickBlockPrefixBytes = kTickBlockHeaderBytes + kTickBlockMetaBytes;
inline constexpr uint32_t kTickCommitBytes = 64;
inline constexpr uint32_t kTickBlockRows = 1024;

struct TickStoreOptions {
    TickCompression compression{TickCompression::Zstd};
    int level{1};
    bool append{false};
};

// Partition path convention: <root>/<market>/<instrument>/<freq>.tkc.
// Callers keep one append file per market/instrument/frequency partition.
inline bool tickcol_store_path(const char* root, const char* market, const char* instrument, const char* freq, char* out,
                          std::size_t cap) noexcept {
    if (!root || !market || !instrument || !freq || !out || cap == 0 || !root[0] || !market[0] || !instrument[0] ||
        !freq[0]) {
        return false;
    }
    const char* parts[4] = {root, market, instrument, freq};
    for (int i = 0; i < 4; ++i) {
        for (const char* s = parts[i]; *s; ++s) {
            if (*s == '\n' || *s == '\r' || *s == '\t' || *s == ' ') return false;
        }
    }
    const char* leaf[3] = {market, instrument, freq};
    for (int i = 0; i < 3; ++i) {
        if (std::strchr(leaf[i], '/')) return false;
    }
    const int n = std::snprintf(out, cap, "%s/%s/%s/%s.tkc", root, market, instrument, freq);
    return n > 0 && static_cast<std::size_t>(n) < cap;
}

struct TickStoreMeta {
    uint32_t versions{0};
    uint32_t blocks{0};
    uint16_t columns{0};
    TickCompression compression{TickCompression::None};
    uint32_t level{0};
    uint64_t rows{0};
    uint64_t bytes{0};
    int64_t first_ts{0};
    int64_t last_ts{0};
};

namespace tickcol_detail {

inline bool same8(const char* a, const char* b) noexcept { return std::memcmp(a, b, 8) == 0; }
template <class T>
inline void put(char* d, std::size_t off, T v) noexcept {
    std::memcpy(d + off, &v, sizeof v);
}
template <class T>
inline T get(const char* s, std::size_t off) noexcept {
    T v{};
    std::memcpy(&v, s + off, sizeof v);
    return v;
}
inline bool pwrite_full(int fd, const void* buf, std::size_t n, off_t off) noexcept {
    const char* p = static_cast<const char*>(buf);
    while (n > 0) {
        const ssize_t got = ::pwrite(fd, p, n, off);
        if (got <= 0) return false;
        p += got;
        off += got;
        n -= static_cast<std::size_t>(got);
    }
    return true;
}
inline bool pread_full(int fd, void* buf, std::size_t n, off_t off) noexcept {
    char* p = static_cast<char*>(buf);
    while (n > 0) {
        const ssize_t got = ::pread(fd, p, n, off);
        if (got <= 0) return false;
        p += got;
        off += got;
        n -= static_cast<std::size_t>(got);
    }
    return true;
}
inline bool write_full(int fd, const void* buf, std::size_t n) noexcept {
    const char* p = static_cast<const char*>(buf);
    while (n > 0) {
        const ssize_t got = ::write(fd, p, n);
        if (got <= 0) return false;
        p += got;
        n -= static_cast<std::size_t>(got);
    }
    return true;
}
inline uint64_t hash_bytes(uint64_t h, const void* p, std::size_t n) noexcept {
    const auto* b = static_cast<const unsigned char*>(p);
    for (std::size_t i = 0; i < n; ++i) {
        h ^= b[i];
        h *= 1099511628211ull;
    }
    return h;
}
inline void set_err(char* err, int cap, const char* msg) noexcept {
    if (!err || cap <= 0) return;
    std::snprintf(err, static_cast<std::size_t>(cap), "%s", msg ? msg : "ts store error");
}
inline void write_header(char* h, const TickSchema& schema, TickCompression codec, int level) noexcept {
    std::memset(h, 0, kTickStoreHeaderBytes);
    std::memcpy(h, kTickStoreMagic, 8);
    put<uint32_t>(h, 8, kTickStoreVersion);
    put<uint32_t>(h, 12, kTickBlockRows);
    put<uint16_t>(h, 16, schema.ncols);
    put<uint16_t>(h, 18, static_cast<uint16_t>(codec));
    put<uint32_t>(h, 20, static_cast<uint32_t>(level < 0 ? 0 : level));
    for (uint16_t i = 0; i < schema.ncols; ++i) {
        std::memcpy(h + 64 + static_cast<std::size_t>(i) * sizeof(TickColumnSpec), &schema.cols[i], sizeof(TickColumnSpec));
    }
}
inline bool parse_header(const char* h, TickSchema& schema, TickCompression& codec, int& level,
                         char* err = nullptr, int err_cap = 0) noexcept {
    if (!same8(h, kTickStoreMagic) || get<uint32_t>(h, 8) != kTickStoreVersion ||
        get<uint32_t>(h, 12) != kTickBlockRows) {
        set_err(err, err_cap, "bad ts store header");
        return false;
    }
    const uint16_t ncols = get<uint16_t>(h, 16);
    const uint16_t code = get<uint16_t>(h, 18);
    if (ncols == 0 || ncols > kTickMaxColumns || (code != 0 && code != 1)) {
        set_err(err, err_cap, "bad ts store schema/codec");
        return false;
    }
    codec = static_cast<TickCompression>(code);
    level = static_cast<int>(get<uint32_t>(h, 20));
    schema = TickSchema{};
    schema.ncols = ncols;
    for (uint16_t i = 0; i < ncols; ++i) {
        std::memcpy(&schema.cols[i], h + 64 + static_cast<std::size_t>(i) * sizeof(TickColumnSpec), sizeof(TickColumnSpec));
    }
    if (!schema.valid()) {
        set_err(err, err_cap, "invalid ts store schema");
        return false;
    }
    return true;
}
inline uint64_t commit_hash(const char* rec) noexcept {
    return hash_bytes(1469598103934665603ull, rec, 48);
}
inline void write_commit(char* rec, uint32_t version, uint32_t blocks, uint64_t rows, uint64_t end_off,
                         int64_t first_ts, int64_t last_ts) noexcept {
    std::memset(rec, 0, kTickCommitBytes);
    std::memcpy(rec, kTickCommitMagic, 8);
    put<uint32_t>(rec, 8, version);
    put<uint32_t>(rec, 12, blocks);
    put<uint64_t>(rec, 16, rows);
    put<uint64_t>(rec, 24, end_off);
    put<int64_t>(rec, 32, first_ts);
    put<int64_t>(rec, 40, last_ts);
    put<uint64_t>(rec, 48, commit_hash(rec));
}

} // namespace tickcol_detail

class TickStoreWriter {
public:
    TickStoreWriter() = default;
    TickStoreWriter(const TickStoreWriter&) = delete;
    TickStoreWriter& operator=(const TickStoreWriter&) = delete;
    ~TickStoreWriter() { close(); }

    bool open(const char* path, const TickSchema& schema, const TickStoreOptions& opt = {}) noexcept {
        close();
        err_[0] = '\0';
        if (!path || !path[0] || !schema.valid()) {
            set_err("invalid path or schema");
            return false;
        }
        if (!stage_.init(schema) || !stage_.reserve(kTickBlockRows)) {
            set_err("cannot allocate block staging frame");
            return false;
        }
        schema_ = schema;
        compression_ = opt.compression;
        level_ = opt.level < 1 ? 1 : (opt.level > 19 ? 19 : opt.level);
        if (compression_ != TickCompression::None && compression_ != TickCompression::Zstd) {
            set_err("unsupported compression codec");
            return false;
        }
        if (compression_ == TickCompression::Zstd && !zstd_.open(err_, static_cast<int>(sizeof err_))) return false;
        first_ts_ = 0;
        last_ts_ = 0;
        last_row_ts_ = 0;
        have_ts_ = false;
        rows_written_ = 0;
        committed_rows_ = 0;
        blocks_ = 0;
        versions_ = 0;
        off_ = kTickStoreHeaderBytes;
        pending_ = 0;
        const bool append = opt.append;
        fd_ = ::open(path, O_RDWR | (append ? 0 : (O_CREAT | O_TRUNC)), 0644);
        if (fd_ < 0 && append && errno == ENOENT) {
            fd_ = ::open(path, O_RDWR | O_CREAT | O_EXCL, 0644);
            if (fd_ >= 0) {
                char h[kTickStoreHeaderBytes];
                tickcol_detail::write_header(h, schema_, compression_, level_);
                if (!tickcol_detail::pwrite_full(fd_, h, sizeof h, 0)) {
                    set_err("write header failed");
                    close();
                    return false;
                }
                off_ = kTickStoreHeaderBytes;
                return true;
            }
        }
        if (fd_ < 0) {
            set_err("cannot open store file");
            return false;
        }
        if (!append) {
            char h[kTickStoreHeaderBytes];
            tickcol_detail::write_header(h, schema_, compression_, level_);
            if (!tickcol_detail::pwrite_full(fd_, h, sizeof h, 0)) {
                set_err("write header failed");
                close();
                return false;
            }
            off_ = kTickStoreHeaderBytes;
            return true;
        }
        if (!validate_append()) {
            close();
            return false;
        }
        return true;
    }

    bool append_rows(const TickFrameView& v) noexcept {
        if (fd_ < 0 || !v.valid() || v.schema->ncols != schema_.ncols || !tickcol_schema_equal(*v.schema, schema_)) {
            set_err("append frame schema mismatch");
            return false;
        }
        for (int64_t r = 0; r < v.rows; ++r) {
            const int64_t ts = v.cols[0][r];
            if (have_ts_ && ts < last_row_ts_) {
                set_err("timestamps must be non-decreasing");
                return false;
            }
            for (uint16_t c = 0; c < schema_.ncols; ++c) stage_.cols[c].data()[pending_] = v.cols[c][r];
            if (!have_ts_) first_ts_ = ts;
            last_row_ts_ = ts;
            last_ts_ = ts;
            have_ts_ = true;
            ++pending_;
            if (pending_ == kTickBlockRows) {
                if (!flush_block()) return false;
            }
        }
        stage_.rows = pending_;
        return true;
    }

    bool append_row(const int64_t* vals) noexcept {
        if (!vals) {
            set_err("null row");
            return false;
        }
        const int64_t ts = vals[0];
        if (have_ts_ && ts < last_row_ts_) {
            set_err("timestamps must be non-decreasing");
            return false;
        }
        for (uint16_t c = 0; c < schema_.ncols; ++c) stage_.cols[c].data()[pending_] = vals[c];
        if (!have_ts_) first_ts_ = ts;
        last_row_ts_ = ts;
        last_ts_ = ts;
        have_ts_ = true;
        ++pending_;
        if (pending_ == kTickBlockRows && !flush_block()) return false;
        return true;
    }

    bool commit() noexcept {
        if (fd_ < 0) {
            set_err("writer closed");
            return false;
        }
        if (pending_ > 0 && !flush_block()) return false;
        if (rows_written_ == committed_rows_ && versions_ > 0) {
            set_err("nothing to commit");
            return false;
        }
        if (rows_written_ == 0) {
            set_err("empty commit");
            return false;
        }
        char rec[kTickCommitBytes];
        tickcol_detail::write_commit(rec, versions_ + 1, blocks_, rows_written_, off_ + kTickCommitBytes, first_ts_, last_ts_);
        if (!tickcol_detail::pwrite_full(fd_, rec, sizeof rec, static_cast<off_t>(off_))) {
            set_err("write commit failed");
            return false;
        }
        off_ += kTickCommitBytes;
        ++versions_;
        committed_rows_ = rows_written_;
        if (::fsync(fd_) != 0) {
            set_err("fsync commit failed");
            return false;
        }
        return true;
    }

    bool close() noexcept {
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
        zstd_.close();
        stage_.release();
        pending_ = 0;
        return true;
    }

    uint64_t rows_written() const noexcept { return rows_written_; }
    uint64_t committed_rows() const noexcept { return committed_rows_; }
    uint32_t versions() const noexcept { return versions_; }
    uint64_t bytes_written() const noexcept { return off_; }
    const char* error() const noexcept { return err_; }

private:
    void set_err(const char* msg) noexcept { tickcol_detail::set_err(err_, static_cast<int>(sizeof err_), msg); }

    bool validate_append() noexcept {
        struct stat st {};
        if (::fstat(fd_, &st) != 0 || st.st_size < static_cast<off_t>(kTickStoreHeaderBytes)) {
            set_err("append target is truncated");
            return false;
        }
        const uint64_t size = static_cast<uint64_t>(st.st_size);
        char h[kTickStoreHeaderBytes];
        if (!tickcol_detail::pread_full(fd_, h, sizeof h, 0)) {
            set_err("read header failed");
            return false;
        }
        TickSchema existing{};
        TickCompression codec = TickCompression::None;
        int level = 0;
        if (!tickcol_detail::parse_header(h, existing, codec, level, err_, static_cast<int>(sizeof err_))) return false;
        if (!tickcol_schema_equal(existing, schema_) || codec != compression_) {
            set_err("append schema/codec mismatch");
            return false;
        }
        uint64_t pos = kTickStoreHeaderBytes;
        uint64_t cum_rows = 0;
        bool last_commit = false;
        char rec[kTickCommitBytes];
        while (pos + kTickCommitBytes <= size) {
            if (!tickcol_detail::pread_full(fd_, rec, sizeof rec, static_cast<off_t>(pos))) {
                set_err("append scan read failed");
                return false;
            }
            if (tickcol_detail::same8(rec, kTickBlockMagic)) {
                const uint32_t rows = tickcol_detail::get<uint32_t>(rec, 12);
                const uint32_t seq = tickcol_detail::get<uint32_t>(rec, 8);
                const uint32_t payload = tickcol_detail::get<uint32_t>(rec, 32);
                const uint16_t ncols = tickcol_detail::get<uint16_t>(rec, 36);
                const uint16_t code = tickcol_detail::get<uint16_t>(rec, 38);
                if (rows == 0 || rows > kTickBlockRows || seq != blocks_ || ncols != schema_.ncols ||
                    code != static_cast<uint16_t>(compression_) || payload == 0 ||
                    pos + kTickBlockPrefixBytes + payload > size) {
                    set_err("bad existing block");
                    return false;
                }
                char meta[kTickBlockMetaBytes];
                if (!tickcol_detail::pread_full(fd_, meta, sizeof meta, static_cast<off_t>(pos + kTickBlockHeaderBytes))) {
                    set_err("bad existing block meta");
                    return false;
                }
                uint64_t sum = 0;
                for (uint16_t c = 0; c < schema_.ncols; ++c) {
                    const uint32_t clen = tickcol_detail::get<uint32_t>(meta, static_cast<std::size_t>(c) * 16);
                    const uint32_t rlen = tickcol_detail::get<uint32_t>(meta, static_cast<std::size_t>(c) * 16 + 4);
                    if (rlen != rows * 8u || clen == 0) {
                        set_err("bad existing column meta");
                        return false;
                    }
                    sum += clen;
                }
                if (sum != payload) {
                    set_err("existing payload length mismatch");
                    return false;
                }
                const int64_t fts = tickcol_detail::get<int64_t>(rec, 16);
                const int64_t lts = tickcol_detail::get<int64_t>(rec, 24);
                if (!have_ts_) first_ts_ = fts;
                last_ts_ = lts;
                last_row_ts_ = lts;
                have_ts_ = true;
                cum_rows += rows;
                ++blocks_;
                pos += kTickBlockPrefixBytes + payload;
                last_commit = false;
            } else if (tickcol_detail::same8(rec, kTickCommitMagic)) {
                const uint32_t ver = tickcol_detail::get<uint32_t>(rec, 8);
                const uint32_t blks = tickcol_detail::get<uint32_t>(rec, 12);
                const uint64_t rows = tickcol_detail::get<uint64_t>(rec, 16);
                const uint64_t end = tickcol_detail::get<uint64_t>(rec, 24);
                const uint64_t hash = tickcol_detail::get<uint64_t>(rec, 48);
                if (hash != tickcol_detail::commit_hash(rec) || ver != versions_ + 1 || blks != blocks_ || rows != cum_rows ||
                    rows == 0 || end != pos + kTickCommitBytes || end > size) {
                    set_err("bad existing commit");
                    return false;
                }
                versions_ = ver;
                committed_rows_ = rows;
                off_ = end;
                pos = end;
                last_commit = true;
            } else {
                set_err("unknown record in store");
                return false;
            }
        }
        if (!last_commit || pos != size || versions_ == 0 || blocks_ == 0) {
            set_err("store tail is uncommitted or corrupt");
            return false;
        }
        rows_written_ = cum_rows;
        return true;
    }

    bool flush_block() noexcept {
        if (pending_ == 0) return true;
        const uint32_t rows = pending_;
        const int64_t bfirst = stage_.cols[0].data()[0];
        const int64_t blast = stage_.cols[0].data()[rows - 1];
        std::vector<uint8_t> payload;
        char meta[kTickBlockMetaBytes];
        std::memset(meta, 0, sizeof meta);
        std::vector<uint8_t> comp;
        for (uint16_t c = 0; c < schema_.ncols; ++c) {
            const uint32_t raw_len = rows * 8u;
            const char* raw = reinterpret_cast<const char*>(stage_.cols[c].data());
            const uint8_t* data = nullptr;
            uint32_t clen = 0;
            if (compression_ == TickCompression::None) {
                data = reinterpret_cast<const uint8_t*>(raw);
                clen = raw_len;
            } else {
                if (!zstd_.compress_block(raw, raw_len, comp, level_, err_, static_cast<int>(sizeof err_))) return false;
                data = comp.data();
                clen = static_cast<uint32_t>(comp.size());
            }
            tickcol_detail::put<uint32_t>(meta, static_cast<std::size_t>(c) * 16, clen);
            tickcol_detail::put<uint32_t>(meta, static_cast<std::size_t>(c) * 16 + 4, raw_len);
            tickcol_detail::put<uint64_t>(meta, static_cast<std::size_t>(c) * 16 + 8,
                                     tickcol_detail::hash_bytes(1469598103934665603ull, data, clen));
            payload.insert(payload.end(), data, data + clen);
        }
        if (payload.size() > 0xffffffffull) {
            set_err("block payload too large");
            return false;
        }
        char hdr[kTickBlockHeaderBytes];
        std::memset(hdr, 0, sizeof hdr);
        std::memcpy(hdr, kTickBlockMagic, 8);
        tickcol_detail::put<uint32_t>(hdr, 8, blocks_);
        tickcol_detail::put<uint32_t>(hdr, 12, rows);
        tickcol_detail::put<int64_t>(hdr, 16, bfirst);
        tickcol_detail::put<int64_t>(hdr, 24, blast);
        tickcol_detail::put<uint32_t>(hdr, 32, static_cast<uint32_t>(payload.size()));
        tickcol_detail::put<uint16_t>(hdr, 36, schema_.ncols);
        tickcol_detail::put<uint16_t>(hdr, 38, static_cast<uint16_t>(compression_));
        std::vector<uint8_t> out;
        out.reserve(kTickBlockPrefixBytes + payload.size());
        out.insert(out.end(), hdr, hdr + sizeof hdr);
        out.insert(out.end(), meta, meta + sizeof meta);
        out.insert(out.end(), payload.begin(), payload.end());
        if (!tickcol_detail::pwrite_full(fd_, out.data(), out.size(), static_cast<off_t>(off_))) {
            set_err("write block failed");
            return false;
        }
        off_ += out.size();
        blocks_ += 1;
        rows_written_ += rows;
        pending_ = 0;
        stage_.clear();
        return true;
    }

    TickSchema schema_{};
    TickCompression compression_{TickCompression::None};
    int level_{1};
    TickZstdCodec zstd_{};
    TickFrame stage_{};
    int fd_{-1};
    uint32_t pending_{0};
    uint32_t blocks_{0};
    uint32_t versions_{0};
    uint64_t rows_written_{0};
    uint64_t committed_rows_{0};
    uint64_t off_{kTickStoreHeaderBytes};
    int64_t first_ts_{0};
    int64_t last_ts_{0};
    int64_t last_row_ts_{0};
    bool have_ts_{false};
    char err_[200]{};
};

class TickStoreReader {
public:
    TickStoreReader() = default;
    TickStoreReader(const TickStoreReader&) = delete;
    TickStoreReader& operator=(const TickStoreReader&) = delete;
    ~TickStoreReader() { close(); }

    bool open(const char* path) noexcept {
        close();
        err_[0] = '\0';
        if (!path || !path[0]) {
            set_err("invalid path");
            return false;
        }
        fd_ = ::open(path, O_RDONLY);
        if (fd_ < 0) {
            set_err("cannot open store file");
            return false;
        }
        struct stat st {};
        if (::fstat(fd_, &st) != 0 || st.st_size < static_cast<off_t>(kTickStoreHeaderBytes)) {
            set_err("store file too short");
            close();
            return false;
        }
        size_ = static_cast<uint64_t>(st.st_size);
        char h[kTickStoreHeaderBytes];
        if (!tickcol_detail::pread_full(fd_, h, sizeof h, 0)) {
            set_err("read header failed");
            close();
            return false;
        }
        int level = 0;
        if (!tickcol_detail::parse_header(h, schema_, compression_, level, err_, static_cast<int>(sizeof err_))) {
            close();
            return false;
        }
        level_ = static_cast<uint32_t>(level);
        if (compression_ == TickCompression::Zstd && !zstd_.open(err_, static_cast<int>(sizeof err_))) {
            close();
            return false;
        }
        blocks_.clear();
        commits_.clear();
        uint64_t pos = kTickStoreHeaderBytes;
        uint64_t cum_rows = 0;
        bool last_commit = false;
        while (pos + kTickCommitBytes <= size_) {
            char rec[kTickCommitBytes];
            if (!tickcol_detail::pread_full(fd_, rec, sizeof rec, static_cast<off_t>(pos))) {
                set_err("scan read failed");
                close();
                return false;
            }
            if (tickcol_detail::same8(rec, kTickBlockMagic)) {
                if (pos + kTickBlockPrefixBytes > size_) {
                    set_err("bad block record");
                    close();
                    return false;
                }
                char prefix[kTickBlockPrefixBytes];
                if (!tickcol_detail::pread_full(fd_, prefix, sizeof prefix, static_cast<off_t>(pos))) {
                    set_err("read block prefix failed");
                    close();
                    return false;
                }
                const char* hdr = prefix;
                const char* meta = prefix + kTickBlockHeaderBytes;
                BlockRef b{};
                const uint32_t seq = tickcol_detail::get<uint32_t>(hdr, 8);
                b.rows = tickcol_detail::get<uint32_t>(hdr, 12);
                b.first_ts = tickcol_detail::get<int64_t>(hdr, 16);
                b.last_ts = tickcol_detail::get<int64_t>(hdr, 24);
                const uint32_t payload_bytes = tickcol_detail::get<uint32_t>(hdr, 32);
                b.payload_bytes = payload_bytes;
                const uint16_t ncols = tickcol_detail::get<uint16_t>(hdr, 36);
                const uint16_t code = tickcol_detail::get<uint16_t>(hdr, 38);
                if (b.rows == 0 || b.rows > kTickBlockRows || seq != static_cast<uint32_t>(blocks_.size()) ||
                    ncols != schema_.ncols || code != static_cast<uint16_t>(compression_) || payload_bytes == 0 ||
                    pos + kTickBlockPrefixBytes + payload_bytes > size_) {
                    set_err("bad block record");
                    close();
                    return false;
                }
                uint64_t sum = 0;
                for (uint16_t c = 0; c < schema_.ncols; ++c) {
                    b.comp_len[c] = tickcol_detail::get<uint32_t>(meta, static_cast<std::size_t>(c) * 16);
                    b.raw_len[c] = tickcol_detail::get<uint32_t>(meta, static_cast<std::size_t>(c) * 16 + 4);
                    b.hash[c] = tickcol_detail::get<uint64_t>(meta, static_cast<std::size_t>(c) * 16 + 8);
                    if (b.raw_len[c] != b.rows * 8u || b.comp_len[c] == 0) {
                        set_err("bad block column meta");
                        close();
                        return false;
                    }
                    sum += b.comp_len[c];
                }
                if (sum != payload_bytes) {
                    set_err("block payload size mismatch");
                    close();
                    return false;
                }
                b.payload_off = pos + kTickBlockPrefixBytes;
                b.first_row = cum_rows;
                cum_rows += b.rows;
                blocks_.push_back(b);
                pos += kTickBlockPrefixBytes + payload_bytes;
                last_commit = false;
            } else if (tickcol_detail::same8(rec, kTickCommitMagic)) {
                CommitRef c{};
                const uint32_t version = tickcol_detail::get<uint32_t>(rec, 8);
                const uint32_t cblocks = tickcol_detail::get<uint32_t>(rec, 12);
                c.rows = tickcol_detail::get<uint64_t>(rec, 16);
                const uint64_t end_off = tickcol_detail::get<uint64_t>(rec, 24);
                c.first_ts = tickcol_detail::get<int64_t>(rec, 32);
                c.last_ts = tickcol_detail::get<int64_t>(rec, 40);
                const uint64_t hash = tickcol_detail::get<uint64_t>(rec, 48);
                if (hash != tickcol_detail::commit_hash(rec) || version != commits_.size() + 1 ||
                    cblocks != blocks_.size() || c.rows != cum_rows || c.rows == 0 || cblocks == 0 ||
                    end_off != pos + kTickCommitBytes || end_off > size_) {
                    set_err("bad commit record");
                    close();
                    return false;
                }
                commits_.push_back(c);
                pos = end_off;
                last_commit = true;
            } else {
                set_err("unknown store record");
                close();
                return false;
            }
        }
        if (!last_commit || pos != size_ || commits_.empty()) {
            set_err("store has uncommitted tail or trailing bytes");
            close();
            return false;
        }
        bytes_ = size_;
        commit_bytes_ = pos;
        touched_blocks_ = 0;
        touched_cols_ = 0;
        return true;
    }

    void close() noexcept {
        if (fd_ >= 0) ::close(fd_);
        fd_ = -1;
        zstd_.close();
        size_ = 0;
        bytes_ = 0;
        commit_bytes_ = 0;
        schema_ = TickSchema{};
        blocks_.clear();
        commits_.clear();
        touched_blocks_ = 0;
        touched_cols_ = 0;
    }

    bool ok() const noexcept { return fd_ >= 0 && !commits_.empty(); }
    const char* error() const noexcept { return err_; }
    const TickSchema& schema() const noexcept { return schema_; }
    uint32_t versions() const noexcept { return static_cast<uint32_t>(commits_.size()); }
    uint32_t blocks() const noexcept { return static_cast<uint32_t>(blocks_.size()); }
    // End offset of the last committed version at open time. A snapshot pins
    // this prefix so later appends leave the recorded version readable.
    uint64_t committed_bytes() const noexcept { return commit_bytes_; }
    uint32_t blocks_read() const noexcept { return touched_blocks_; }
    uint32_t columns_read() const noexcept { return touched_cols_; }
    void reset_counters() noexcept {
        touched_blocks_ = 0;
        touched_cols_ = 0;
    }

    bool meta(TickStoreMeta& m) const noexcept {
        if (!ok()) return false;
        const CommitRef& c = commits_.back();
        m.versions = static_cast<uint32_t>(commits_.size());
        m.blocks = static_cast<uint32_t>(blocks_.size());
        m.columns = schema_.ncols;
        m.compression = compression_;
        m.level = level_;
        m.rows = c.rows;
        m.bytes = bytes_;
        m.first_ts = c.first_ts;
        m.last_ts = c.last_ts;
        return true;
    }

    uint64_t rows_of(uint32_t version) const noexcept {
        if (version == 0) version = static_cast<uint32_t>(commits_.size());
        if (version < 1 || version > commits_.size()) return 0;
        return commits_[version - 1].rows;
    }

    bool read_all(uint32_t version, TickFrame& out) noexcept {
        return read_range(version, INT64_MIN, INT64_MAX, out, nullptr, 0);
    }

    // Reads [since, until] inclusive. `cols` projects source column indexes
    // into the output frame in the supplied order; null/0 selects all columns.
    bool read_range(uint32_t version, int64_t since, int64_t until, TickFrame& out, const uint32_t* cols = nullptr,
                    int ncols = 0) noexcept {
        if (!ok()) {
            set_err("reader not open");
            return false;
        }
        if (until < since) {
            set_err("invalid time range");
            return false;
        }
        if (version == 0) version = static_cast<uint32_t>(commits_.size());
        if (version < 1 || version > commits_.size()) {
            set_err("invalid version");
            return false;
        }
        uint32_t map[kTickMaxColumns]{};
        int nout = 0;
        if (!cols || ncols <= 0) {
            nout = schema_.ncols;
            for (int c = 0; c < nout; ++c) map[c] = static_cast<uint32_t>(c);
        } else {
            if (ncols > kTickMaxColumns) {
                set_err("too many projected columns");
                return false;
            }
            nout = ncols;
            for (int c = 0; c < nout; ++c) {
                if (cols[c] >= schema_.ncols) {
                    set_err("projected column out of range");
                    return false;
                }
                for (int j = 0; j < c; ++j) {
                    if (cols[j] == cols[c]) {
                        set_err("duplicate projected column");
                        return false;
                    }
                }
                map[c] = cols[c];
            }
        }
        TickSchema sub{};
        for (int c = 0; c < nout; ++c) {
            TickColumnSpec spec = schema_.cols[map[c]];
            sub.cols[c] = spec;
            sub.ncols = static_cast<uint16_t>(c + 1);
        }
        if (!out.init(sub)) {
            set_err("cannot init output frame");
            return false;
        }
        const uint64_t avail = commits_[version - 1].rows;
        int64_t initial = static_cast<int64_t>(avail < 4096 ? avail : 4096);
        if (initial > 0 && !out.reserve(initial)) {
            set_err("output reserve failed");
            return false;
        }
        alignas(64) int64_t tsbuf[kTickBlockRows];
        alignas(64) int64_t colbuf[kTickBlockRows];
        for (const BlockRef& b : blocks_) {
            if (b.first_row >= avail) break;
            const uint64_t room = avail - b.first_row;
            const uint32_t usable = static_cast<uint32_t>(room < b.rows ? room : b.rows);
            if (b.last_ts < since || b.first_ts > until) continue;
            ++touched_blocks_;
            uint64_t needed_bytes = b.comp_len[0];
            uint32_t needed_cols = 1;
            for (int d = 0; d < nout; ++d) {
                const uint32_t src = map[d];
                if (src != 0) {
                    needed_bytes += b.comp_len[src];
                    ++needed_cols;
                }
            }
            const bool load_payload = needed_cols >= 2 && needed_bytes * 2 >= b.payload_bytes;
            if (load_payload) {
                payload_buf_.resize(b.payload_bytes);
                if (!tickcol_detail::pread_full(fd_, payload_buf_.data(), payload_buf_.size(),
                                           static_cast<off_t>(b.payload_off))) {
                    set_err("read block payload failed");
                    return false;
                }
            }
            if (!decode_col(b, 0, tsbuf, load_payload)) {
                set_err("decode timestamp column failed");
                return false;
            }
            uint32_t lo = 0;
            uint32_t hi = usable;
            if (since != INT64_MIN) {
                uint32_t a = 0;
                uint32_t z = usable;
                while (a < z) {
                    const uint32_t mid = a + (z - a) / 2;
                    if (tsbuf[mid] < since)
                        a = mid + 1;
                    else
                        z = mid;
                }
                lo = a;
            }
            if (until != INT64_MAX) {
                uint32_t a = lo;
                uint32_t z = usable;
                while (a < z) {
                    const uint32_t mid = a + (z - a) / 2;
                    if (tsbuf[mid] <= until)
                        a = mid + 1;
                    else
                        z = mid;
                }
                hi = a;
            }
            if (hi <= lo) continue;
            const int64_t count = static_cast<int64_t>(hi - lo);
            const int64_t old_rows = out.rows;
            if (old_rows + count > out.capacity()) {
                if (!out.reserve(old_rows + count + old_rows / 2 + 64)) {
                    set_err("output growth failed");
                    return false;
                }
            }
            for (int d = 0; d < nout; ++d) {
                const uint32_t src = map[d];
                const int64_t* srcp = nullptr;
                if (src == 0) {
                    srcp = tsbuf;
                } else {
                    if (!decode_col(b, src, colbuf, load_payload)) {
                        set_err("decode column failed");
                        return false;
                    }
                    srcp = colbuf;
                }
                std::memcpy(out.cols[d].data() + old_rows, srcp + lo, static_cast<std::size_t>(count) * sizeof(int64_t));
                out.cols[d].set_size(old_rows + count);
            }
            out.rows = old_rows + count;
        }
        return true;
    }

private:
    struct BlockRef {
        uint64_t payload_off{0};
        uint64_t first_row{0};
        int64_t first_ts{0};
        int64_t last_ts{0};
        uint32_t rows{0};
        uint32_t payload_bytes{0};
        uint32_t comp_len[kTickMaxColumns]{};
        uint32_t raw_len[kTickMaxColumns]{};
        uint64_t hash[kTickMaxColumns]{};
    };
    struct CommitRef {
        uint64_t rows{0};
        int64_t first_ts{0};
        int64_t last_ts{0};
    };

    void set_err(const char* msg) noexcept { tickcol_detail::set_err(err_, static_cast<int>(sizeof err_), msg); }

    bool decode_col(const BlockRef& b, uint32_t c, int64_t* dst, bool payload_loaded) noexcept {
        if (c >= schema_.ncols || !dst) return false;
        uint64_t rel = 0;
        for (uint32_t k = 0; k < c; ++k) rel += b.comp_len[k];
        const uint32_t clen = b.comp_len[c];
        const uint32_t rlen = b.raw_len[c];
        if (rlen != b.rows * 8u || rlen > kTickBlockRows * 8u) return false;
        const uint8_t* comp = nullptr;
        if (payload_loaded) {
            if (rel + clen > payload_buf_.size()) return false;
            comp = payload_buf_.data() + rel;
        } else {
            col_buf_.resize(clen);
            if (!tickcol_detail::pread_full(fd_, col_buf_.data(), col_buf_.size(), static_cast<off_t>(b.payload_off + rel)))
                return false;
            comp = col_buf_.data();
        }
        ++touched_cols_;
        if (tickcol_detail::hash_bytes(1469598103934665603ull, comp, clen) != b.hash[c]) return false;
        if (compression_ == TickCompression::None) {
            if (clen != rlen) return false;
            std::memcpy(dst, comp, clen);
            return true;
        }
        return zstd_.decompress_block(comp, clen, dst, rlen, err_, static_cast<int>(sizeof err_));
    }

    int fd_{-1};
    uint64_t size_{0};
    uint64_t bytes_{0};
    uint64_t commit_bytes_{0};
    uint32_t level_{0};
    TickSchema schema_{};
    TickCompression compression_{TickCompression::None};
    TickZstdCodec zstd_{};
    std::vector<BlockRef> blocks_;
    std::vector<CommitRef> commits_;
    std::vector<uint8_t> payload_buf_;
    std::vector<uint8_t> col_buf_;
    uint32_t touched_blocks_{0};
    uint32_t touched_cols_{0};
    char err_[200]{};
};

} // namespace pitlane
