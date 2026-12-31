#pragma once

// Dynamic zstd codec for columnar store blocks. The library has no build-time
// zstd dependency: it loads libzstd.so.1 when a zstd-compressed store is opened
// and fails explicitly when the runtime library is absent. There is no silent
// fallback to uncompressed writes when zstd was requested.

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <vector>

namespace pitlane {

enum class TickCompression : uint16_t { None = 0, Zstd = 1 };

class TickZstdCodec {
public:
    using CompressBoundFn = std::size_t (*)(std::size_t);
    using CompressFn = std::size_t (*)(void*, std::size_t, const void*, std::size_t, int);
    using DecompressFn = std::size_t (*)(void*, std::size_t, const void*, std::size_t);
    using IsErrorFn = unsigned (*)(std::size_t);
    using ErrorNameFn = const char* (*)(std::size_t);

    TickZstdCodec() = default;
    TickZstdCodec(const TickZstdCodec&) = delete;
    TickZstdCodec& operator=(const TickZstdCodec&) = delete;
    ~TickZstdCodec() { close(); }

    bool open(char* err = nullptr, int err_cap = 0) noexcept {
        close();
        handle_ = ::dlopen("libzstd.so.1", RTLD_NOW | RTLD_LOCAL);
        if (!handle_) handle_ = ::dlopen("libzstd.so", RTLD_NOW | RTLD_LOCAL);
        if (!handle_) {
            set_err(err, err_cap, "zstd runtime library libzstd.so.1 not found");
            return false;
        }
        if (!load(compress_bound_, "ZSTD_compressBound") || !load(compress_, "ZSTD_compress") ||
            !load(decompress_, "ZSTD_decompress") || !load(is_error_, "ZSTD_isError") ||
            !load(error_name_, "ZSTD_getErrorName")) {
            close();
            set_err(err, err_cap, "zstd runtime symbols missing");
            return false;
        }
        return true;
    }

    void close() noexcept {
        if (handle_) ::dlclose(handle_);
        handle_ = nullptr;
        compress_bound_ = nullptr;
        compress_ = nullptr;
        decompress_ = nullptr;
        is_error_ = nullptr;
        error_name_ = nullptr;
    }

    bool ok() const noexcept { return handle_ != nullptr && compress_ != nullptr; }

    bool compress_block(const void* src, std::size_t src_n, std::vector<uint8_t>& out, int level,
                        char* err = nullptr, int err_cap = 0) const noexcept {
        if (!ok() || !src || src_n == 0) {
            set_err(err, err_cap, "zstd codec not open or empty input");
            return false;
        }
        const std::size_t bound = compress_bound_(src_n);
        out.resize(bound);
        const std::size_t got = compress_(out.data(), out.size(), src, src_n, level);
        if (is_error_(got)) {
            set_err(err, err_cap, error_name_(got));
            out.clear();
            return false;
        }
        out.resize(got);
        return true;
    }

    bool decompress_block(const void* src, std::size_t src_n, void* dst, std::size_t dst_n, char* err = nullptr,
                          int err_cap = 0) const noexcept {
        if (!ok() || !src || !dst || src_n == 0 || dst_n == 0) {
            set_err(err, err_cap, "zstd codec not open or empty input");
            return false;
        }
        const std::size_t got = decompress_(dst, dst_n, src, src_n);
        if (is_error_(got) || got != dst_n) {
            set_err(err, err_cap, is_error_(got) ? error_name_(got) : "zstd decompressed size mismatch");
            return false;
        }
        return true;
    }

private:
    template <class Fn>
    bool load(Fn& fn, const char* name) noexcept {
        void* sym = ::dlsym(handle_, name);
        if (!sym) return false;
        static_assert(sizeof(Fn) == sizeof(sym), "function pointer and dlsym handle sizes differ");
        std::memcpy(&fn, &sym, sizeof(fn));
        return true;
    }

    static void set_err(char* err, int cap, const char* msg) noexcept {
        if (!err || cap <= 0) return;
        std::snprintf(err, static_cast<std::size_t>(cap), "%s", msg ? msg : "zstd error");
    }

    void* handle_{nullptr};
    CompressBoundFn compress_bound_{nullptr};
    CompressFn compress_{nullptr};
    DecompressFn decompress_{nullptr};
    IsErrorFn is_error_{nullptr};
    ErrorNameFn error_name_{nullptr};
};

} // namespace pitlane
