// MVVM hetGPU snapshot ("MVVMHG"): the state of a wasm32 guest that drives
// PTX kernels through the `hetgpu` imports, stopped by Asyncify before one of
// its suspension points. Plain little-endian binary so the native runner
// (src/hetgpu_runner.cpp) and the browser host (web/mvvm-hetgpu.js) read and
// write the same bytes:
//
//   "MVVMHG\0\1"  u32 version(=1)  u8[32] sha256(guest .wasm)
//   str producer  str entry  u32 n, i32 args[n]
//   str pending_import  u64 calls  u32 async_data
//   u32 n, { str name, u8 kind(0 i32,1 i64,2 f32,3 f64), u64 bits }[n]
//   u64 memory_bytes  u32 n, { u64 offset, u64 len, u8[len] }[n]   (non-zero runs)
//   u64 heap_bytes  u32 next_handle
//   u32 n, { u32 handle, str ptx }[n]                 (modules)
//   u32 n, { u32 handle, u32 module, str name }[n]    (functions)
//   u32 n, { u64 dptr, u64 bytes, u8[bytes] }[n]      (device allocations)
//   u8[32] sha256(everything above)
//
// where str = u32 length + UTF-8 bytes.
//
// A reactor guest (no Asyncify; mvvm_hetgpu_runner --reactor) is
// snapshotted between two calls of its `entry` export (render_frame):
// pending_import is empty, async_data is 0 and `calls` is the number of
// entry calls made so far, i.e. the next frame to render.
#pragma once

#include <openssl/evp.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace mvvm::hetgpu {

inline constexpr char kMagic[8] = {'M', 'V', 'V', 'M', 'H', 'G', '\0', '\1'};
inline constexpr std::uint32_t kVersion = 1;
inline constexpr std::size_t kPage = 4096;

using Digest = std::array<std::uint8_t, 32>;

inline Digest sha256(std::span<const std::uint8_t> data) {
    Digest d{};
    unsigned int n = 0;
    if (!EVP_Digest(data.data(), data.size(), d.data(), &n, EVP_sha256(), nullptr) || n != d.size())
        throw std::runtime_error("SHA-256 failed");
    return d;
}

struct Global {
    std::string name;
    std::uint8_t kind = 0;
    std::uint64_t bits = 0;
};

struct Chunk {
    std::uint64_t offset = 0;
    std::vector<std::uint8_t> bytes;
};

struct Module {
    std::uint32_t handle = 0;
    std::string ptx;
};

struct Function {
    std::uint32_t handle = 0, module = 0;
    std::string name;
};

struct Allocation {
    std::uint64_t dptr = 0;
    std::vector<std::uint8_t> bytes;
};

struct Snapshot {
    Digest wasm_sha256{};
    std::string producer, entry;
    std::vector<std::int32_t> args;
    std::string pending_import;
    std::uint64_t calls = 0;
    std::uint32_t async_data = 0;
    std::vector<Global> globals;
    std::uint64_t memory_bytes = 0;
    std::vector<Chunk> memory;
    std::uint64_t heap_bytes = 0;
    std::uint32_t next_handle = 1;
    std::vector<Module> modules;
    std::vector<Function> functions;
    std::vector<Allocation> allocations;
};

/// Splits linear memory into runs of non-zero pages.
inline std::vector<Chunk> chunk_memory(std::span<const std::uint8_t> mem) {
    std::vector<Chunk> out;
    auto zero = [&](std::size_t at) {
        auto end = std::min(at + kPage, mem.size());
        for (auto i = at; i < end; ++i)
            if (mem[i]) return false;
        return true;
    };
    for (std::size_t at = 0; at < mem.size();) {
        if (zero(at)) {
            at += kPage;
            continue;
        }
        auto start = at;
        while (at < mem.size() && !zero(at)) at += kPage;
        auto end = std::min(at, mem.size());
        out.push_back({start, {mem.begin() + start, mem.begin() + end}});
    }
    return out;
}

class Writer {
public:
    std::vector<std::uint8_t> out;
    void raw(const void* p, std::size_t n) {
        auto b = static_cast<const std::uint8_t*>(p);
        out.insert(out.end(), b, b + n);
    }
    template <class T> void num(T v) {
        std::uint8_t b[sizeof(T)];
        for (std::size_t i = 0; i < sizeof(T); ++i) b[i] = static_cast<std::uint8_t>(static_cast<std::uint64_t>(v) >> (8 * i));
        raw(b, sizeof b);
    }
    void str(std::string_view s) {
        num<std::uint32_t>(static_cast<std::uint32_t>(s.size()));
        raw(s.data(), s.size());
    }
};

class Reader {
public:
    explicit Reader(std::span<const std::uint8_t> in) : in_(in) {}
    std::span<const std::uint8_t> raw(std::size_t n) {
        if (n > in_.size() - at_) throw std::runtime_error("snapshot is truncated");
        auto s = in_.subspan(at_, n);
        at_ += n;
        return s;
    }
    template <class T> T num() {
        auto b = raw(sizeof(T));
        std::uint64_t v = 0;
        for (std::size_t i = 0; i < sizeof(T); ++i) v |= static_cast<std::uint64_t>(b[i]) << (8 * i);
        return static_cast<T>(v);
    }
    std::string str() {
        auto s = raw(num<std::uint32_t>());
        return {s.begin(), s.end()};
    }
    std::uint32_t count(std::size_t min_item) {
        auto n = num<std::uint32_t>();
        if (min_item && n > (in_.size() - at_) / min_item) throw std::runtime_error("snapshot count is out of range");
        return n;
    }
    std::size_t remaining() const { return in_.size() - at_; }

private:
    std::span<const std::uint8_t> in_;
    std::size_t at_ = 0;
};

inline std::vector<std::uint8_t> encode(const Snapshot& s) {
    Writer w;
    w.raw(kMagic, sizeof kMagic);
    w.num<std::uint32_t>(kVersion);
    w.raw(s.wasm_sha256.data(), s.wasm_sha256.size());
    w.str(s.producer);
    w.str(s.entry);
    w.num<std::uint32_t>(static_cast<std::uint32_t>(s.args.size()));
    for (auto a : s.args) w.num<std::uint32_t>(static_cast<std::uint32_t>(a));
    w.str(s.pending_import);
    w.num<std::uint64_t>(s.calls);
    w.num<std::uint32_t>(s.async_data);
    w.num<std::uint32_t>(static_cast<std::uint32_t>(s.globals.size()));
    for (auto& g : s.globals) {
        w.str(g.name);
        w.num<std::uint8_t>(g.kind);
        w.num<std::uint64_t>(g.bits);
    }
    w.num<std::uint64_t>(s.memory_bytes);
    w.num<std::uint32_t>(static_cast<std::uint32_t>(s.memory.size()));
    for (auto& c : s.memory) {
        w.num<std::uint64_t>(c.offset);
        w.num<std::uint64_t>(c.bytes.size());
        w.raw(c.bytes.data(), c.bytes.size());
    }
    w.num<std::uint64_t>(s.heap_bytes);
    w.num<std::uint32_t>(s.next_handle);
    w.num<std::uint32_t>(static_cast<std::uint32_t>(s.modules.size()));
    for (auto& m : s.modules) {
        w.num<std::uint32_t>(m.handle);
        w.str(m.ptx);
    }
    w.num<std::uint32_t>(static_cast<std::uint32_t>(s.functions.size()));
    for (auto& f : s.functions) {
        w.num<std::uint32_t>(f.handle);
        w.num<std::uint32_t>(f.module);
        w.str(f.name);
    }
    w.num<std::uint32_t>(static_cast<std::uint32_t>(s.allocations.size()));
    for (auto& a : s.allocations) {
        w.num<std::uint64_t>(a.dptr);
        w.num<std::uint64_t>(a.bytes.size());
        w.raw(a.bytes.data(), a.bytes.size());
    }
    auto d = sha256(w.out);
    w.raw(d.data(), d.size());
    return std::move(w.out);
}

inline Snapshot decode(std::span<const std::uint8_t> in) {
    if (in.size() < sizeof kMagic + 4 + 32 + 32 || std::memcmp(in.data(), kMagic, sizeof kMagic))
        throw std::runtime_error("not an MVVM hetGPU snapshot");
    auto body = in.first(in.size() - 32);
    auto want = sha256(body);
    if (std::memcmp(want.data(), in.data() + body.size(), want.size()))
        throw std::runtime_error("snapshot checksum mismatch (corrupt or truncated)");
    Reader r(body);
    r.raw(sizeof kMagic);
    if (auto v = r.num<std::uint32_t>(); v != kVersion)
        throw std::runtime_error("unsupported snapshot version " + std::to_string(v));
    Snapshot s;
    auto d = r.raw(32);
    std::memcpy(s.wasm_sha256.data(), d.data(), 32);
    s.producer = r.str();
    s.entry = r.str();
    for (auto n = r.count(4); n--;) s.args.push_back(static_cast<std::int32_t>(r.num<std::uint32_t>()));
    s.pending_import = r.str();
    s.calls = r.num<std::uint64_t>();
    s.async_data = r.num<std::uint32_t>();
    for (auto n = r.count(13); n--;) {
        Global g;
        g.name = r.str();
        g.kind = r.num<std::uint8_t>();
        g.bits = r.num<std::uint64_t>();
        if (g.kind > 3) throw std::runtime_error("bad global kind in snapshot");
        s.globals.push_back(std::move(g));
    }
    s.memory_bytes = r.num<std::uint64_t>();
    for (auto n = r.count(16); n--;) {
        Chunk c;
        c.offset = r.num<std::uint64_t>();
        auto len = r.num<std::uint64_t>();
        if (c.offset > s.memory_bytes || len > s.memory_bytes - c.offset) throw std::runtime_error("memory chunk outside memory");
        auto b = r.raw(len);
        c.bytes.assign(b.begin(), b.end());
        s.memory.push_back(std::move(c));
    }
    s.heap_bytes = r.num<std::uint64_t>();
    s.next_handle = r.num<std::uint32_t>();
    for (auto n = r.count(8); n--;) {
        Module m;
        m.handle = r.num<std::uint32_t>();
        m.ptx = r.str();
        s.modules.push_back(std::move(m));
    }
    for (auto n = r.count(12); n--;) {
        Function f;
        f.handle = r.num<std::uint32_t>();
        f.module = r.num<std::uint32_t>();
        f.name = r.str();
        s.functions.push_back(std::move(f));
    }
    for (auto n = r.count(16); n--;) {
        Allocation a;
        a.dptr = r.num<std::uint64_t>();
        auto b = r.raw(r.num<std::uint64_t>());
        a.bytes.assign(b.begin(), b.end());
        s.allocations.push_back(std::move(a));
    }
    if (r.remaining()) throw std::runtime_error("trailing bytes in snapshot");
    return s;
}

}  // namespace mvvm::hetgpu
