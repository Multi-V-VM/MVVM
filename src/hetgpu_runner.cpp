// mvvm_hetgpu_runner: runs a wasm32 guest that calls PTX kernels through the
// `hetgpu` imports, on WAMR (interpreter or AOT) with hetGPU's wgpu runtime
// (PTX -> WGSL on Vulkan / Metal / DX12 / GL) as the GPU backend.
//
// Checkpoints use Asyncify (the guest is built with wasm-opt --asyncify, see
// test/hetgpu/build.sh): before the N-th suspension point (any hetgpu.* call
// or mvvm.frame) the runner unwinds the guest, then writes linear memory,
// exported mutable globals, the PTX modules, kernel handles and every device
// allocation to an MVVMHG snapshot (include/mvvm/hetgpu_snapshot.hpp). The
// snapshot can be resumed by this runner on any adapter, or by the browser
// host (web/mvvm-hetgpu.js) on WebGPU, and vice versa.
//
// --reactor runs a WASI reactor guest instead (e.g. one that paints with
// hgc, test/hetgpu/hgc): _initialize, init(args...), then
// render_frame(frame, time_ms) once per frame. Such a guest has no Asyncify;
// it is snapshotted between frames, and mvvm.present shows its framebuffer
// (here: hashed, and saved as PNG with --frame-png).
#include "mvvm/hetgpu_snapshot.hpp"

#include "hetgpu.h"
#include "wasm_export.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <format>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

namespace hg = mvvm::hetgpu;
using Clock = std::chrono::steady_clock;

constexpr std::uint64_t kDefaultHeap = 64ull << 20;
constexpr int kInvalidValue = HETGPU_ERROR_INVALID_VALUE;

double ms_since(Clock::time_point t) { return std::chrono::duration<double, std::milli>(Clock::now() - t).count(); }

std::vector<std::uint8_t> read_file(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) throw std::runtime_error(std::format("cannot open {}", path));
    return {std::istreambuf_iterator<char>(f), {}};
}

void write_file(const std::string& path, const std::vector<std::uint8_t>& data) {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    f.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    if (!f) throw std::runtime_error(std::format("cannot write {}", path));
}

std::string json_escape(std::string_view s) {
    std::string o;
    for (char c : s) {
        if (c == '"' || c == '\\') o += '\\', o += c;
        else if (static_cast<unsigned char>(c) < 0x20) o += std::format("\\u{:04x}", c);
        else o += c;
    }
    return o;
}

struct Options {
    std::string wasm, aot, entry = "run", snapshot, restore, frame_png;
    std::vector<std::int32_t> args;
    std::uint64_t checkpoint_at = 0, heap = kDefaultHeap, frames = 1;
    bool keep_going = false, quiet = false, reactor = false;
};

// Everything the imports need; one guest per process.
struct Host {
    Options opt;
    hg::Digest wasm_sha{};
    hetgpu_runtime* rt = nullptr;
    std::string device;
    wasm_module_inst_t inst = nullptr;
    wasm_exec_env_t env = nullptr;
    wasm_function_inst_t start_unwind = nullptr, stop_unwind = nullptr, start_rewind = nullptr, stop_rewind = nullptr,
                         get_state = nullptr, async_data_fn = nullptr;

    // Guest-visible handles stay stable across restore; the runtime's own
    // handles are an implementation detail of this process.
    struct Mod {
        std::string ptx;
        std::uint32_t rt = 0;
    };
    struct Fn {
        std::uint32_t module = 0, rt = 0;
        std::string name;
    };
    std::map<std::uint32_t, Mod> modules;
    std::map<std::uint32_t, Fn> functions;
    std::uint32_t next_handle = 1;

    std::uint64_t calls = 0, launches = 0, frames = 0, presents = 0;
    struct Present {
        std::uint64_t fb = 0;
        std::uint32_t w = 0, h = 0, stride = 0, frame = 0;
    } present;
    bool rewinding = false, checkpointed = false;
    std::string pending_import;
    std::uint32_t async_data = 0;
    std::string error;
    double checkpoint_ms = 0, restore_ms = 0, init_ms = 0;
    std::size_t snapshot_bytes = 0;
};

Host host;

std::uint32_t call_wasm(wasm_function_inst_t f, std::vector<std::uint32_t> argv, const char* what) {
    if (argv.empty()) argv.push_back(0);
    if (!wasm_runtime_call_wasm(host.env, f, static_cast<std::uint32_t>(argv.size()), argv.data()))
        throw std::runtime_error(std::format("{}: {}", what, wasm_runtime_get_exception(host.inst)));
    return argv[0];
}

int fail_status(int rc, const char* what) {
    if (rc && !host.opt.quiet) std::fprintf(stderr, "hetgpu: %s -> %d: %s\n", what, rc, hetgpu_last_error());
    return rc;
}

// Called first by every suspension-point import. Returns true when the import
// must return at once because the guest is being unwound for a checkpoint.
bool suspend(const char* name) {
    if (host.opt.reactor) return false;
    if (host.rewinding) {
        // The only import reached while rewinding is the one that unwound:
        // finish the rewind and perform the call for real.
        host.rewinding = false;
        call_wasm(host.stop_rewind, {}, "asyncify_stop_rewind");
        return false;
    }
    ++host.calls;
    if (host.opt.checkpoint_at && host.calls == host.opt.checkpoint_at && !host.checkpointed) {
        host.pending_import = name;
        host.async_data = call_wasm(host.async_data_fn, {}, "mvvm_async_data");
        call_wasm(host.start_unwind, {host.async_data}, "asyncify_start_unwind");
        return true;
    }
    return false;
}

template <class T> T* guest_ptr(std::uint32_t addr, std::uint64_t bytes) {
    if (!wasm_runtime_validate_app_addr(host.inst, addr, bytes)) return nullptr;
    return static_cast<T*>(wasm_runtime_addr_app_to_native(host.inst, addr));
}

// ------------------------------------------------------------ hetgpu.*

std::int32_t n_module_load(wasm_exec_env_t, std::uint32_t out, std::uint32_t ptx, std::uint32_t len) {
    if (suspend("hetgpu.module_load")) return 0;
    auto* o = guest_ptr<std::uint32_t>(out, 4);
    auto* p = guest_ptr<const char>(ptx, len);
    if (!o || !p) return kInvalidValue;
    std::uint32_t m = 0;
    if (int rc = hetgpu_module_load(host.rt, p, len, &m)) return fail_status(rc, "module_load");
    auto h = host.next_handle++;
    host.modules[h] = {std::string(p, len), m};
    *o = h;
    return 0;
}

std::int32_t n_module_get_function(wasm_exec_env_t, std::uint32_t out, std::uint32_t module, std::uint32_t name,
                                   std::uint32_t len) {
    if (suspend("hetgpu.module_get_function")) return 0;
    auto* o = guest_ptr<std::uint32_t>(out, 4);
    auto* n = guest_ptr<const char>(name, len);
    auto m = host.modules.find(module);
    if (!o || !n || m == host.modules.end()) return kInvalidValue;
    std::uint32_t f = 0;
    if (int rc = hetgpu_module_get_function(host.rt, m->second.rt, n, len, &f)) return fail_status(rc, "module_get_function");
    auto h = host.next_handle++;
    host.functions[h] = {module, f, std::string(n, len)};
    *o = h;
    return 0;
}

std::int32_t n_mem_alloc(wasm_exec_env_t, std::uint32_t out, std::uint64_t bytes) {
    if (suspend("hetgpu.mem_alloc")) return 0;
    auto* o = guest_ptr<std::uint64_t>(out, 8);
    if (!o) return kInvalidValue;
    std::uint64_t d = 0;
    if (int rc = hetgpu_mem_alloc(host.rt, bytes, &d)) return fail_status(rc, "mem_alloc");
    std::memcpy(o, &d, 8);
    return 0;
}

std::int32_t n_mem_free(wasm_exec_env_t, std::uint64_t dptr) {
    if (suspend("hetgpu.mem_free")) return 0;
    return fail_status(hetgpu_mem_free(host.rt, dptr), "mem_free");
}

std::int32_t n_memcpy_htod(wasm_exec_env_t, std::uint64_t dst, std::uint32_t src, std::uint32_t n) {
    if (suspend("hetgpu.memcpy_htod")) return 0;
    auto* s = guest_ptr<const void>(src, n);
    if (!s) return kInvalidValue;
    return fail_status(hetgpu_memcpy_htod(host.rt, dst, s, n), "memcpy_htod");
}

std::int32_t n_memcpy_dtoh(wasm_exec_env_t, std::uint32_t dst, std::uint64_t src, std::uint32_t n) {
    if (suspend("hetgpu.memcpy_dtoh")) return 0;
    auto* d = guest_ptr<void>(dst, n);
    if (!d) return kInvalidValue;
    return fail_status(hetgpu_memcpy_dtoh(host.rt, d, src, n), "memcpy_dtoh");
}

std::int32_t n_memset_d8(wasm_exec_env_t, std::uint64_t dst, std::uint32_t value, std::uint32_t n) {
    if (suspend("hetgpu.memset_d8")) return 0;
    return fail_status(hetgpu_memset_d8(host.rt, dst, static_cast<std::uint8_t>(value), n), "memset_d8");
}

std::int32_t n_launch_kernel(wasm_exec_env_t, std::uint32_t f, std::uint32_t gx, std::uint32_t gy, std::uint32_t gz,
                             std::uint32_t bx, std::uint32_t by, std::uint32_t bz, std::uint32_t shared,
                             std::uint32_t params) {
    if (suspend("hetgpu.launch_kernel")) return 0;
    auto fn = host.functions.find(f);
    if (fn == host.functions.end()) return kInvalidValue;
    std::uint32_t count = 0;
    if (int rc = hetgpu_function_param_count(host.rt, fn->second.rt, &count)) return fail_status(rc, "launch_kernel");
    auto* table = guest_ptr<const std::uint32_t>(params, 4ull * count);
    if (count && !table) return kInvalidValue;
    std::vector<const void*> args(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        std::uint32_t size = 0;
        if (int rc = hetgpu_function_param_size(host.rt, fn->second.rt, i, &size)) return fail_status(rc, "launch_kernel");
        args[i] = guest_ptr<const void>(table[i], size);
        if (!args[i]) return kInvalidValue;
    }
    ++host.launches;
    return fail_status(hetgpu_launch_kernel(host.rt, fn->second.rt, gx, gy, gz, bx, by, bz, shared, args.data()),
                       "launch_kernel");
}

std::int32_t n_synchronize(wasm_exec_env_t) {
    if (suspend("hetgpu.synchronize")) return 0;
    return fail_status(hetgpu_synchronize(host.rt), "synchronize");
}

// ------------------------------------------------------------ mvvm.*

void n_log(wasm_exec_env_t, std::uint32_t msg, std::uint32_t len) {
    if (auto* p = guest_ptr<const char>(msg, len)) std::cout << std::string_view(p, len) << '\n' << std::flush;
}

std::uint64_t n_now_ns(wasm_exec_env_t) {
    timespec ts{};
    clock_gettime(CLOCK_REALTIME, &ts);
    return static_cast<std::uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<std::uint64_t>(ts.tv_nsec);
}

std::int32_t n_frame(wasm_exec_env_t, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t) {
    if (suspend("mvvm.frame")) return 0;
    ++host.frames;
    return 0;
}

std::int32_t n_present(wasm_exec_env_t, std::uint64_t fb, std::uint32_t w, std::uint32_t h, std::uint32_t stride,
                       std::uint32_t frame) {
    if (!w || !h || stride < w || stride % 64) return kInvalidValue;
    host.present = {fb, w, h, stride, frame};
    ++host.presents;
    return 0;
}

std::uint32_t n_device_name(wasm_exec_env_t, std::uint32_t buf, std::uint32_t cap) {
    auto n = static_cast<std::uint32_t>(std::min<std::size_t>(host.device.size(), cap));
    if (auto* p = guest_ptr<char>(buf, n)) std::memcpy(p, host.device.data(), n);
    return n;
}

#define NATIVE(name, fn, sig) NativeSymbol{name, reinterpret_cast<void*>(fn), sig, nullptr}

std::vector<NativeSymbol> hetgpu_natives = {
    NATIVE("module_load", n_module_load, "(iii)i"),
    NATIVE("module_get_function", n_module_get_function, "(iiii)i"),
    NATIVE("mem_alloc", n_mem_alloc, "(iI)i"),
    NATIVE("mem_free", n_mem_free, "(I)i"),
    NATIVE("memcpy_htod", n_memcpy_htod, "(Iii)i"),
    NATIVE("memcpy_dtoh", n_memcpy_dtoh, "(iIi)i"),
    NATIVE("memset_d8", n_memset_d8, "(Iii)i"),
    NATIVE("launch_kernel", n_launch_kernel, "(iiiiiiiii)i"),
    NATIVE("synchronize", n_synchronize, "()i"),
};

std::vector<NativeSymbol> mvvm_natives = {
    NATIVE("log", n_log, "(ii)"),
    NATIVE("now_ns", n_now_ns, "()I"),
    NATIVE("frame", n_frame, "(iiii)i"),
    NATIVE("device_name", n_device_name, "(ii)i"),
    NATIVE("present", n_present, "(Iiiii)i"),
};

// ------------------------------------------------------------ snapshots

std::span<std::uint8_t> linear_memory() {
    auto mem = wasm_runtime_get_default_memory(host.inst);
    if (!mem) throw std::runtime_error("guest has no linear memory");
    auto bytes = wasm_memory_get_cur_page_count(mem) * wasm_memory_get_bytes_per_page(mem);
    return {static_cast<std::uint8_t*>(wasm_memory_get_base_address(mem)), static_cast<std::size_t>(bytes)};
}

template <class F> void for_each_mutable_global(wasm_module_t module, F&& f) {
    for (int32_t i = 0, n = wasm_runtime_get_export_count(module); i < n; ++i) {
        wasm_export_t e{};
        wasm_runtime_get_export_type(module, i, &e);
        if (e.kind != WASM_IMPORT_EXPORT_KIND_GLOBAL) continue;
        wasm_global_inst_t g{};
        if (!wasm_runtime_get_export_global_inst(host.inst, e.name, &g) || !g.is_mutable) continue;
        if (g.kind > WASM_F64) throw std::runtime_error(std::format("global {} has an unsupported type", e.name));
        f(e.name, g);
    }
}

std::vector<std::uint8_t> take_snapshot(wasm_module_t module) {
    hg::Snapshot s;
    s.wasm_sha256 = host.wasm_sha;
    s.producer = std::format("mvvm_hetgpu_runner on {}", host.device);
    s.entry = host.opt.entry;
    s.args = host.opt.args;
    s.pending_import = host.pending_import;
    s.calls = host.calls;
    s.async_data = host.async_data;
    for_each_mutable_global(module, [&](const char* name, const wasm_global_inst_t& g) {
        std::uint64_t bits = 0;
        std::memcpy(&bits, g.global_data, g.kind == WASM_I32 || g.kind == WASM_F32 ? 4 : 8);
        s.globals.push_back({name, static_cast<std::uint8_t>(g.kind), bits});
    });
    auto mem = linear_memory();
    s.memory_bytes = mem.size();
    s.memory = hg::chunk_memory(mem);
    s.heap_bytes = hetgpu_heap_bytes(host.rt);
    s.next_handle = host.next_handle;
    for (auto& [h, m] : host.modules) s.modules.push_back({h, m.ptx});
    for (auto& [h, f] : host.functions) s.functions.push_back({h, f.module, f.name});
    if (int rc = hetgpu_synchronize(host.rt)) throw std::runtime_error(std::format("synchronize: {}", hetgpu_last_error()));
    for (std::uint64_t i = 0, n = hetgpu_mem_count(host.rt); i < n; ++i) {
        hg::Allocation a;
        std::uint64_t bytes = 0;
        if (hetgpu_mem_get(host.rt, i, &a.dptr, &bytes)) throw std::runtime_error(hetgpu_last_error());
        a.bytes.resize(bytes);
        if (bytes && hetgpu_memcpy_dtoh(host.rt, a.bytes.data(), a.dptr, bytes))
            throw std::runtime_error(std::format("reading device memory: {}", hetgpu_last_error()));
        s.allocations.push_back(std::move(a));
    }
    return hg::encode(s);
}

void restore_snapshot(wasm_module_t module, const hg::Snapshot& s) {
    if (s.wasm_sha256 != host.wasm_sha) throw std::runtime_error("snapshot was taken from a different guest .wasm");
    auto mem = linear_memory();
    if (s.memory_bytes > mem.size()) {
        auto page = wasm_memory_get_bytes_per_page(wasm_runtime_get_default_memory(host.inst));
        if (!wasm_runtime_enlarge_memory(host.inst, (s.memory_bytes - mem.size() + page - 1) / page))
            throw std::runtime_error("cannot grow linear memory to the snapshot's size");
        mem = linear_memory();
    }
    if (s.memory_bytes != mem.size()) throw std::runtime_error("snapshot memory size does not match the guest");
    std::memset(mem.data(), 0, mem.size());
    for (auto& c : s.memory) std::memcpy(mem.data() + c.offset, c.bytes.data(), c.bytes.size());
    std::map<std::string, const hg::Global*> globals;
    for (auto& g : s.globals) globals[g.name] = &g;
    std::size_t restored = 0;
    for_each_mutable_global(module, [&](const char* name, const wasm_global_inst_t& g) {
        auto it = globals.find(name);
        if (it == globals.end()) throw std::runtime_error(std::format("snapshot lacks global {}", name));
        if (it->second->kind != g.kind) throw std::runtime_error(std::format("global {} changed type", name));
        std::memcpy(g.global_data, &it->second->bits, g.kind == WASM_I32 || g.kind == WASM_F32 ? 4 : 8);
        ++restored;
    });
    if (restored != s.globals.size()) throw std::runtime_error("snapshot has globals the guest does not export");
    for (auto& a : s.allocations) {
        if (int rc = hetgpu_mem_alloc_at(host.rt, a.dptr, a.bytes.size()))
            throw std::runtime_error(std::format("restoring allocation: {} ({})", hetgpu_last_error(), rc));
        if (!a.bytes.empty() && hetgpu_memcpy_htod(host.rt, a.dptr, a.bytes.data(), a.bytes.size()))
            throw std::runtime_error(std::format("restoring device memory: {}", hetgpu_last_error()));
    }
    for (auto& m : s.modules) {
        std::uint32_t rt = 0;
        if (hetgpu_module_load(host.rt, m.ptx.data(), m.ptx.size(), &rt))
            throw std::runtime_error(std::format("reloading PTX module {}: {}", m.handle, hetgpu_last_error()));
        host.modules[m.handle] = {m.ptx, rt};
    }
    for (auto& f : s.functions) {
        auto m = host.modules.find(f.module);
        std::uint32_t rt = 0;
        if (m == host.modules.end() ||
            hetgpu_module_get_function(host.rt, m->second.rt, f.name.data(), f.name.size(), &rt))
            throw std::runtime_error(std::format("resolving kernel {}: {}", f.name, hetgpu_last_error()));
        host.functions[f.handle] = {f.module, rt, f.name};
    }
    host.next_handle = s.next_handle;
    host.calls = s.calls;
    host.async_data = s.async_data;
    host.opt.entry = s.entry;
    host.opt.args = s.args;
}

wasm_function_inst_t export_fn(const char* name) {
    auto f = wasm_runtime_lookup_function(host.inst, name);
    if (!f)
        throw std::runtime_error(host.opt.reactor ? std::format("guest does not export {}", name)
                                                  : std::format("guest does not export {} (build it with wasm-opt --asyncify)", name));
    return f;
}

// ------------------------------------------------------------ reactor guests

// The last presented frame: w*h RGBA8 rows without the stride padding.
std::vector<std::uint8_t> read_frame() {
    auto& p = host.present;
    std::vector<std::uint8_t> padded(std::size_t{p.stride} * p.h * 4), out(std::size_t{p.w} * p.h * 4);
    if (hetgpu_synchronize(host.rt) || hetgpu_memcpy_dtoh(host.rt, padded.data(), p.fb, padded.size()))
        throw std::runtime_error(std::format("reading the framebuffer: {}", hetgpu_last_error()));
    for (std::size_t y = 0; y < p.h; ++y)
        std::memcpy(out.data() + y * p.w * 4, padded.data() + y * p.stride * 4, std::size_t{p.w} * 4);
    return out;
}

std::string hex(std::span<const std::uint8_t> bytes) {
    std::string s;
    for (auto b : bytes) s += std::format("{:02x}", b);
    return s;
}

// An uncompressed (stored-deflate) RGBA PNG.
std::vector<std::uint8_t> encode_png(const std::vector<std::uint8_t>& rgba, std::uint32_t w, std::uint32_t h) {
    std::uint32_t crc_table[256];
    for (std::uint32_t n = 0; n < 256; ++n) {
        std::uint32_t c = n;
        for (int k = 0; k < 8; ++k) c = c & 1 ? 0xedb88320u ^ (c >> 1) : c >> 1;
        crc_table[n] = c;
    }
    std::vector<std::uint8_t> png = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
    auto be32 = [](std::vector<std::uint8_t>& v, std::uint32_t x) {
        for (int s = 24; s >= 0; s -= 8) v.push_back(static_cast<std::uint8_t>(x >> s));
    };
    auto chunk = [&](const char* type, const std::vector<std::uint8_t>& data) {
        be32(png, static_cast<std::uint32_t>(data.size()));
        auto start = png.size();
        png.insert(png.end(), type, type + 4);
        png.insert(png.end(), data.begin(), data.end());
        std::uint32_t c = 0xffffffffu;
        for (auto i = start; i < png.size(); ++i) c = crc_table[(c ^ png[i]) & 255] ^ (c >> 8);
        be32(png, c ^ 0xffffffffu);
    };
    std::vector<std::uint8_t> ihdr;
    be32(ihdr, w);
    be32(ihdr, h);
    ihdr.insert(ihdr.end(), {8, 6, 0, 0, 0});
    chunk("IHDR", ihdr);
    std::vector<std::uint8_t> raw;
    raw.reserve(std::size_t{h} * (w * 4 + 1));
    for (std::size_t y = 0; y < h; ++y) {
        raw.push_back(0);
        raw.insert(raw.end(), rgba.begin() + y * w * 4, rgba.begin() + (y + 1) * w * 4);
    }
    std::vector<std::uint8_t> z = {0x78, 0x01};
    std::size_t pos = 0;
    do {
        auto n = std::min<std::size_t>(65535, raw.size() - pos);
        z.push_back(pos + n == raw.size());
        z.insert(z.end(), {static_cast<std::uint8_t>(n), static_cast<std::uint8_t>(n >> 8),
                           static_cast<std::uint8_t>(~n), static_cast<std::uint8_t>(~n >> 8)});
        z.insert(z.end(), raw.begin() + pos, raw.begin() + pos + n);
        pos += n;
    } while (pos < raw.size());
    std::uint32_t a = 1, b = 0;
    for (auto x : raw) a = (a + x) % 65521, b = (b + a) % 65521;
    be32(z, b << 16 | a);
    chunk("IDAT", z);
    chunk("IEND", {});
    return png;
}

std::int32_t render_frame(wasm_function_inst_t f, std::uint64_t frame) {
    wasm_val_t args[2]{}, result{};
    args[0].kind = WASM_I32;
    args[0].of.i32 = static_cast<std::int32_t>(frame);
    args[1].kind = WASM_F64;
    args[1].of.f64 = static_cast<double>(frame) * 1000.0 / 60.0;
    result.kind = WASM_I32;
    if (!wasm_runtime_call_wasm_a(host.env, f, 1, &result, 2, args))
        throw std::runtime_error(std::format("render_frame({}): {}", frame, wasm_runtime_get_exception(host.inst)));
    return result.of.i32;
}

// Runs frames [next, --frames); a snapshot (--checkpoint-at N) is taken after
// N frames. Returns the guest's last status; `stopped` if it checkpointed and
// stopped.
std::int32_t run_reactor(wasm_module_t module, const std::optional<hg::Snapshot>& snap, bool& stopped,
                         Clock::time_point& t_run) {
    auto render = export_fn("render_frame");
    std::uint64_t frame = 0;
    if (snap) {
        if (snap->entry != "render_frame" || !snap->pending_import.empty())
            throw std::runtime_error("the snapshot is not of a reactor guest (taken without --reactor?)");
        auto t = Clock::now();
        restore_snapshot(module, *snap);
        host.restore_ms = ms_since(t);
        frame = host.calls;
    } else {
        if (auto f = wasm_runtime_lookup_function(host.inst, "_initialize")) call_wasm(f, {}, "_initialize");
        std::vector<std::uint32_t> argv32(host.opt.args.begin(), host.opt.args.end());
        if (auto rc = static_cast<std::int32_t>(call_wasm(export_fn("init"), argv32, "init")))
            throw std::runtime_error(std::format("init returned {}", rc));
        host.init_ms = ms_since(t_run);
    }
    host.opt.entry = "render_frame";
    t_run = Clock::now();
    std::int32_t rc = 0;
    for (; frame < host.opt.frames; ++frame) {
        if ((rc = render_frame(render, frame))) throw std::runtime_error(std::format("render_frame({}) returned {}", frame, rc));
        ++host.frames;
        host.calls = frame + 1;
        if (host.opt.checkpoint_at && host.calls == host.opt.checkpoint_at && !host.checkpointed) {
            auto t = Clock::now();
            auto bytes = take_snapshot(module);
            write_file(host.opt.snapshot, bytes);
            host.checkpoint_ms = ms_since(t);
            host.snapshot_bytes = bytes.size();
            host.checkpointed = true;
            if (!host.opt.keep_going) {
                stopped = true;
                break;
            }
        }
    }
    return rc;
}

void usage() {
    std::cerr << "usage: mvvm_hetgpu_runner [options] guest.wasm [i32 args...]\n"
                 "  --aot FILE           execute this AOT build of guest.wasm\n"
                 "  --entry NAME         export to call (default run)\n"
                 "  --checkpoint-at N    stop before the N-th hetgpu.*/mvvm.frame call\n"
                 "  --snapshot FILE      where --checkpoint-at writes the snapshot\n"
                 "  --continue           keep running after writing the snapshot\n"
                 "  --restore FILE       resume a snapshot (entry and args come from it)\n"
                 "  --heap BYTES         device heap size (default 64 MiB)\n"
                 "  --reactor            WASI reactor guest: init(args...), then render_frame per frame;\n"
                 "                       --checkpoint-at N snapshots after N frames\n"
                 "  --frames N           frames to render in total (--reactor; default 1)\n"
                 "  --frame-png FILE     save the last presented frame (--reactor)\n"
                 "  --quiet              no hetgpu error details on stderr\n"
                 "adapter: WGPU_BACKEND=vulkan|metal|dx12|gl, WGPU_ADAPTER_NAME=substring\n";
}

Options parse(int argc, char** argv) {
    Options o;
    auto next = [&](int& i) -> std::string {
        if (i + 1 >= argc) throw std::runtime_error(std::format("{} needs a value", argv[i]));
        return argv[++i];
    };
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--aot") o.aot = next(i);
        else if (a == "--entry") o.entry = next(i);
        else if (a == "--checkpoint-at") o.checkpoint_at = std::stoull(next(i));
        else if (a == "--snapshot") o.snapshot = next(i);
        else if (a == "--continue") o.keep_going = true;
        else if (a == "--restore") o.restore = next(i);
        else if (a == "--heap") o.heap = std::stoull(next(i));
        else if (a == "--quiet") o.quiet = true;
        else if (a == "--reactor") o.reactor = true;
        else if (a == "--frames") o.frames = std::stoull(next(i));
        else if (a == "--frame-png") o.frame_png = next(i);
        else if (a == "-h" || a == "--help") {
            usage();
            std::exit(0);
        } else if (o.wasm.empty()) o.wasm = a;
        else o.args.push_back(static_cast<std::int32_t>(std::stoll(a, nullptr, 0)));
    }
    if (o.wasm.empty()) throw std::runtime_error("no guest .wasm given");
    if (o.checkpoint_at && o.snapshot.empty()) throw std::runtime_error("--checkpoint-at needs --snapshot");
    return o;
}

}  // namespace

int main(int argc, char** argv) {
    wasm_module_t module = nullptr;
    try {
        host.opt = parse(argc, argv);
        auto wasm = read_file(host.opt.wasm);
        host.wasm_sha = hg::sha256(wasm);
        auto code = host.opt.aot.empty() ? wasm : read_file(host.opt.aot);

        std::optional<hg::Snapshot> snap;
        if (!host.opt.restore.empty()) snap = hg::decode(read_file(host.opt.restore));
        auto heap = snap ? std::max(snap->heap_bytes, host.opt.heap) : host.opt.heap;

        auto t_init = Clock::now();
        if (hetgpu_create(heap, &host.rt)) throw std::runtime_error(std::format("hetgpu: {}", hetgpu_last_error()));
        host.device = hetgpu_device_name(host.rt);
        double gpu_init_ms = ms_since(t_init);

        RuntimeInitArgs init{};
        init.mem_alloc_type = Alloc_With_System_Allocator;
        if (!wasm_runtime_full_init(&init)) throw std::runtime_error("WAMR init failed");
        if (!wasm_runtime_register_natives("hetgpu", hetgpu_natives.data(), hetgpu_natives.size()) ||
            !wasm_runtime_register_natives("mvvm", mvvm_natives.data(), mvvm_natives.size()))
            throw std::runtime_error("cannot register natives");
        char error[512]{};
        module = wasm_runtime_load(code.data(), static_cast<std::uint32_t>(code.size()), error, sizeof error);
        if (!module) throw std::runtime_error(std::format("load: {}", error));
        // WASI (no preopened directories) for guests built against a libc.
        char* wasi_argv[] = {argv[0]};
        wasm_runtime_set_wasi_args(module, nullptr, 0, nullptr, 0, nullptr, 0, wasi_argv, 1);
        host.inst = wasm_runtime_instantiate(module, 1 << 20, 0, error, sizeof error);
        if (!host.inst) throw std::runtime_error(std::format("instantiate: {}", error));
        host.env = wasm_runtime_create_exec_env(host.inst, 1 << 20);
        if (!host.env) throw std::runtime_error("cannot create exec env");
        std::uint32_t result = 0;
        bool stopped = false;
        auto t_run = Clock::now();
        if (host.opt.reactor) {
            result = static_cast<std::uint32_t>(run_reactor(module, snap, stopped, t_run));
        } else {
            host.start_unwind = export_fn("asyncify_start_unwind");
            host.stop_unwind = export_fn("asyncify_stop_unwind");
            host.start_rewind = export_fn("asyncify_start_rewind");
            host.stop_rewind = export_fn("asyncify_stop_rewind");
            host.get_state = export_fn("asyncify_get_state");
            host.async_data_fn = export_fn("mvvm_async_data");

            if (snap) {
                auto t = Clock::now();
                restore_snapshot(module, *snap);
                host.restore_ms = ms_since(t);
                host.rewinding = true;
                call_wasm(host.start_rewind, {host.async_data}, "asyncify_start_rewind");
            }
            auto entry = export_fn(host.opt.entry.c_str());
            t_run = Clock::now();
            for (;;) {
                std::vector<std::uint32_t> argv32(host.opt.args.begin(), host.opt.args.end());
                result = call_wasm(entry, argv32, host.opt.entry.c_str());
                if (call_wasm(host.get_state, {}, "asyncify_get_state") != 1) break;
                call_wasm(host.stop_unwind, {}, "asyncify_stop_unwind");
                auto t = Clock::now();
                auto bytes = take_snapshot(module);
                write_file(host.opt.snapshot, bytes);
                host.checkpoint_ms = ms_since(t);
                host.snapshot_bytes = bytes.size();
                host.checkpointed = true;
                if (!host.opt.keep_going) {
                    stopped = true;
                    break;
                }
                host.rewinding = true;
                call_wasm(host.start_rewind, {host.async_data}, "asyncify_start_rewind");
            }
            if (host.rewinding) throw std::runtime_error("guest finished without reaching the restored suspension point");
        }
        double run_ms = ms_since(t_run);
        std::string frame_json;
        if (host.opt.reactor) {
            frame_json = std::format(",\"guest\":\"reactor\",\"init_ms\":{:.3f},\"presents\":{},\"fps\":{:.1f}", host.init_ms, host.presents,
                                     run_ms > 0 ? 1000.0 * static_cast<double>(host.frames) / run_ms : 0.0);
            if (host.presents) {
                auto pixels = read_frame();
                auto d = hg::sha256(pixels);
                frame_json += std::format(",\"frame\":{},\"width\":{},\"height\":{},\"frame_sha256\":\"{}\"",
                                          host.present.frame, host.present.w, host.present.h, hex(d));
                if (!host.opt.frame_png.empty())
                    write_file(host.opt.frame_png, encode_png(pixels, host.present.w, host.present.h));
            }
        }
        std::cout << std::format(
            "{{\"runner\":\"mvvm_hetgpu_runner\",\"device\":\"{}\",\"mode\":\"{}\",\"status\":\"{}\",\"result\":{},"
            "\"result_hex\":\"0x{:08x}\",\"calls\":{},\"launches\":{},\"frames\":{},\"gpu_init_ms\":{:.3f},"
            "\"run_ms\":{:.3f},\"checkpoint_ms\":{:.3f},\"snapshot_bytes\":{},\"restore_ms\":{:.3f}{}{}}}\n",
            json_escape(host.device), host.opt.aot.empty() ? "interp" : "aot",
            stopped ? "checkpointed" : "finished", static_cast<std::int32_t>(result), result, host.calls,
            host.launches, host.frames, gpu_init_ms, run_ms, host.checkpoint_ms, host.snapshot_bytes, host.restore_ms,
            stopped || host.checkpointed ? std::format(",\"pending_import\":\"{}\"", host.pending_import) : "",
            frame_json);
        wasm_runtime_destroy_exec_env(host.env);
        wasm_runtime_deinstantiate(host.inst);
        wasm_runtime_unload(module);
        wasm_runtime_destroy();
        hetgpu_destroy(host.rt);
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "FAIL: " << e.what() << '\n';
        return 1;
    }
}
