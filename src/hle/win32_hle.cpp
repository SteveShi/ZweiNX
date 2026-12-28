#include "hle/win32_hle.hpp"

#include "packs/packs.hpp"
#include "runtime/codepage.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <sys/stat.h>
#include <thread>
#include <unordered_set>
#ifdef __SWITCH__
#include <switch.h>
#endif

namespace zweinx::hle {
namespace {

void ensure_posix_dir(const std::string& path) {
    if (path.empty()) return;
    std::string cur;
    size_t start = 0;
    const size_t colon = path.find(":/");
    if (colon != std::string::npos) {
        cur = path.substr(0, colon + 2);
        start = colon + 2;
    } else if (path[0] == '/') {
        cur = "/";
        start = 1;
    }
    while (start < path.size()) {
        const size_t slash = path.find('/', start);
        const std::string part = (slash == std::string::npos) ? path.substr(start) : path.substr(start, slash - start);
        if (!part.empty()) {
            if (!cur.empty() && cur.back() != '/') cur.push_back('/');
            cur += part;
            ::mkdir(cur.c_str(), 0755);
        }
        if (slash == std::string::npos) break;
        start = slash + 1;
    }
}

std::string parent_dir(const std::string& path) {
    const size_t pos = path.find_last_of('/');
    if (pos == std::string::npos) return {};
    if (pos > 0 && path[pos - 1] == ':') return path.substr(0, pos + 1);
    return path.substr(0, pos);
}

std::string normalize_slashes(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    bool prev_slash = false;
    for (char ch : in) {
        if (ch == '\\' || ch == '/') {
            if (!prev_slash) out.push_back('/');
            prev_slash = true;
        } else {
            out.push_back(ch);
            prev_slash = false;
        }
    }
    while (out.size() > 1 && out.back() == '/' && !(out.size() >= 2 && out[out.size() - 2] == ':')) {
        out.pop_back();
    }
    return out;
}

std::string resolve_save_path(const std::string& save_dir, const std::string& guest_path) {
    const std::string base = normalize_slashes(save_dir);
    std::string p = normalize_slashes(guest_path);
    if (p.empty()) return base;

    if (p == base || (p.size() > base.size() && p.compare(0, base.size(), base) == 0 &&
                      (base.back() == '/' || p[base.size()] == '/'))) {
        return p;
    }

    // Strip optional drive/device prefix (e.g., "C:/" or "sdmc:/") and leading "./" or "/".
    const size_t colon = p.find(":/");
    if (colon != std::string::npos) {
        p = p.substr(colon + 2);
    }
    while (p.rfind("./", 0) == 0) p.erase(0, 2);
    while (!p.empty() && p.front() == '/') p.erase(0, 1);

    // Avoid duplicating a leading "save/" segment when save_dir already ends in "/save" or equals "save".
    if ((base == "save" || (base.size() > 5 && base.compare(base.size() - 5, 5, "/save") == 0)) &&
        p.size() >= 5 && std::tolower(static_cast<unsigned char>(p[0])) == 's' &&
        std::tolower(static_cast<unsigned char>(p[1])) == 'a' &&
        std::tolower(static_cast<unsigned char>(p[2])) == 'v' &&
        std::tolower(static_cast<unsigned char>(p[3])) == 'e' && p[4] == '/') {
        p.erase(0, 5);
    }

    // Sanitize path segments to prevent ".." traversal outside save_dir.
    std::string rel;
    size_t i = 0;
    while (i < p.size()) {
        const size_t slash = p.find('/', i);
        const std::string seg = (slash == std::string::npos) ? p.substr(i) : p.substr(i, slash - i);
        if (!seg.empty() && seg != "." && seg != "..") {
            if (!rel.empty()) rel.push_back('/');
            rel += seg;
        }
        if (slash == std::string::npos) break;
        i = slash + 1;
    }
    if (rel.empty()) return base;
    if (!base.empty() && base.back() == '/') return base + rel;
    return base + "/" + rel;
}

constexpr uint32_t kPacksModuleHandle = 0x10000000u;
constexpr uint32_t kKernel32ModuleHandle = 0x7C800000u;
constexpr uint32_t kMainHwnd = 0x00020001u;
constexpr uint32_t kDesktopHwnd = 0x00020000u;

uint32_t monotonic_ms() {
    using namespace std::chrono;
    return static_cast<uint32_t>(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

void write_system_time(uint8_t* mem, uint32_t va, bool local) {
    const std::time_t now = std::time(nullptr);
    std::tm tm_val{};
    if (local) {
        localtime_r(&now, &tm_val);
    } else {
        gmtime_r(&now, &tm_val);
    }
    runtime::mem_w16(mem, va + 0, static_cast<uint16_t>(tm_val.tm_year + 1900));
    runtime::mem_w16(mem, va + 2, static_cast<uint16_t>(tm_val.tm_mon + 1));
    runtime::mem_w16(mem, va + 4, static_cast<uint16_t>(tm_val.tm_wday));
    runtime::mem_w16(mem, va + 6, static_cast<uint16_t>(tm_val.tm_mday));
    runtime::mem_w16(mem, va + 8, static_cast<uint16_t>(tm_val.tm_hour));
    runtime::mem_w16(mem, va + 10, static_cast<uint16_t>(tm_val.tm_min));
    runtime::mem_w16(mem, va + 12, static_cast<uint16_t>(tm_val.tm_sec));
    runtime::mem_w16(mem, va + 14, 0);
}

uint16_t ascii_ctype1(unsigned char c) {
    uint16_t f = 0;
    if (std::isupper(c)) f |= 0x0001u;
    if (std::islower(c)) f |= 0x0002u;
    if (std::isdigit(c)) f |= 0x0004u;
    if (std::isspace(c)) f |= 0x0008u;
    if (std::ispunct(c)) f |= 0x0010u;
    if (std::iscntrl(c)) f |= 0x0020u;
    if (c == ' ' || c == '\t') f |= 0x0040u;
    if (std::isxdigit(c)) f |= 0x0080u;
    if (std::isalpha(c)) f |= 0x0100u;
    return f;
}

constexpr const char* kPacksExports[8] = {
    "ExecUnpack", "ExecPack", "BMPUnpack", "BMPPack", "BMPSave", "BMPLoad", "SaveJpeg", "MMV3"
};
constexpr const char* kKernel32DynExports[8] = {
    "EncodePointer", "DecodePointer", "FlsAlloc", "FlsFree", "FlsGetValue", "FlsSetValue",
    "IsProcessorFeaturePresent", "InitializeCriticalSectionEx"
};

} // namespace

Win32Hle::Win32Hle(runtime::GuestArena& arena, runtime::Vfs& vfs, D3D9Hle& d3d9)
    : arena_(arena), vfs_(vfs), d3d9_(d3d9) {
    cfg_loaded_ = vfs_.load_zwei2_def(cached_cfg_);
    cmdline_va_ = alloc_guest_cstr("ZWEI2PDX9.exe");
    env_a_va_ = arena_.guest_heap_alloc(16, 16);
    env_w_va_ = arena_.guest_heap_alloc(32, 16);
}

Win32Hle::~Win32Hle() {
    for (auto& [_, fh] : open_files_) {
        if (fh.fp) {
            std::fclose(fh.fp);
        }
    }
}

uint32_t Win32Hle::read_arg(const runtime::GuestCtx& ctx, uint32_t idx) const {
    const uint8_t* mem = arena_.ptr(runtime::GuestArena::kArenaBase);
    return runtime::mem_r32(const_cast<uint8_t*>(mem), ctx.esp + 4u + idx * 4u);
}

std::string Win32Hle::read_guest_str(uint32_t va) const {
    std::string s;
    for (uint32_t i = 0; i < 512; ++i) {
        if (!arena_.in_bounds(va + i, 1)) break;
        const char ch = static_cast<char>(*arena_.ptr(va + i));
        if (ch == '\0') break;
        s.push_back(ch);
    }
    return s;
}

std::u16string Win32Hle::read_guest_wstr(uint32_t va) const {
    std::u16string s;
    uint8_t* mem = arena_.ptr(runtime::GuestArena::kArenaBase);
    for (uint32_t i = 0; i < 256; ++i) {
        if (!arena_.in_bounds(va + i * 2u, 2)) break;
        const char16_t ch = static_cast<char16_t>(runtime::mem_r16(mem, va + i * 2u));
        if (ch == 0) break;
        s.push_back(ch);
    }
    return s;
}

uint32_t Win32Hle::alloc_guest_cstr(const std::string& s) {
    const uint32_t va = arena_.guest_heap_alloc(static_cast<uint32_t>(s.size() + 1u), 16);
    if (va) {
        std::memcpy(arena_.ptr(va), s.c_str(), s.size() + 1u);
    }
    return va;
}

void Win32Hle::invoke_wndproc(runtime::GuestCtx& ctx, uint32_t hwnd, uint32_t msg, uint32_t wparam, uint32_t lparam) {
    if (!wndproc_va_) return;
    auto fn = lookup_function(wndproc_va_);
    if (!fn) return;
    runtime::GuestCtx saved = ctx;
    uint8_t* mem = arena_.ptr(runtime::GuestArena::kArenaBase);
    // stdcall WndProc(hwnd, msg, wparam, lparam)
    runtime::push32(&ctx, mem, lparam);
    runtime::push32(&ctx, mem, wparam);
    runtime::push32(&ctx, mem, msg);
    runtime::push32(&ctx, mem, hwnd);
    runtime::push32(&ctx, mem, 0xdeadbeefu);
    fn(&ctx, mem, this);
    const bool halted = ctx.halted;
    const uint32_t ec = ctx.exit_code;
    ctx = saved;
    ctx.halted = halted;
    ctx.exit_code = ec;
}

void Win32Hle::ret_stdcall(runtime::GuestCtx& ctx, uint32_t arg_count, uint32_t retval) {
    uint8_t* mem = arena_.ptr(runtime::GuestArena::kArenaBase);
    (void)runtime::pop32(&ctx, mem);
    ctx.esp += arg_count * 4u;
    ctx.eax = retval;
}

uint32_t Win32Hle::alloc_aux_com(AuxComKind kind, uint32_t vtable_slots) {
    const uint8_t key = static_cast<uint8_t>(kind);
    uint8_t* mem = arena_.ptr(runtime::GuestArena::kArenaBase);
    auto it = aux_vtables_.find(key);
    uint32_t vt_va = 0;
    if (it != aux_vtables_.end()) {
        vt_va = it->second;
    } else {
        vt_va = arena_.guest_heap_alloc(vtable_slots * 4u, 16);
        if (vt_va == 0) return 0;
        for (uint32_t i = 0; i < vtable_slots; ++i) {
            const uint32_t stub = next_aux_stub_va_;
            next_aux_stub_va_ += 4u;
            aux_stub_table_.emplace_back(kind, i);
            runtime::mem_w32(mem, vt_va + i * 4u, stub);
        }
        aux_vtables_[key] = vt_va;
    }
    const uint32_t obj_va = arena_.guest_heap_alloc(16, 16);
    if (obj_va == 0) return 0;
    runtime::mem_w32(mem, obj_va, vt_va);
    AuxComObj obj{};
    obj.kind = kind;
    obj.guest_va = obj_va;
    aux_objects_[obj_va] = obj;
    return obj_va;
}

Win32Hle::ImportSlot* Win32Hle::lookup_import_slot(uint32_t iat_va) {
    for (auto& seg : iat_segs_) {
        if (iat_va >= seg.base_va && iat_va < seg.end_va && ((iat_va - seg.base_va) & 3u) == 0u) {
            return &seg.slots[(iat_va - seg.base_va) >> 2];
        }
    }
    return nullptr;
}

void Win32Hle::bind_imports_from_arena() {
    iat_segs_.clear();
    import_names_.clear();
    iat_stub_to_iat_.clear();
    bound_import_count_ = 0;

    // Partition IAT addresses into contiguous flat segments (gap <= 1024 B) for O(1) zero-hash dispatch.
    std::vector<uint32_t> sorted_vas;
    sorted_vas.reserve(arena_.imports().size());
    for (const auto& imp : arena_.imports()) {
        if ((imp.iat_va & 3u) == 0u) sorted_vas.push_back(imp.iat_va);
    }
    std::sort(sorted_vas.begin(), sorted_vas.end());
    sorted_vas.erase(std::unique(sorted_vas.begin(), sorted_vas.end()), sorted_vas.end());
    for (uint32_t va : sorted_vas) {
        if (iat_segs_.empty() || va > iat_segs_.back().end_va + 1024u) {
            iat_segs_.push_back(IatSegment{va, va + 4u, {}});
        } else {
            iat_segs_.back().end_va = va + 4u;
        }
    }
    for (auto& seg : iat_segs_) {
        seg.slots.resize((seg.end_va - seg.base_va) >> 2);
    }

    uint8_t* mem = arena_.ptr(runtime::GuestArena::kArenaBase);
    iat_stub_to_iat_.reserve(arena_.imports().size());
    for (const auto& imp : arena_.imports()) {
        const std::string fname = imp.by_ordinal ? ("#" + std::to_string(imp.ordinal)) : imp.func_name;
        const std::string key = imp.dll_name + "!" + fname;
        import_names_[imp.iat_va] = key;

        // Patch IAT slot in GuestArena with synthetic stub VA so `mov reg, [iat]; call reg` resolves cleanly.
        const uint32_t stub_va = kIatStubBase + static_cast<uint32_t>(iat_stub_to_iat_.size()) * 4u;
        iat_stub_to_iat_.push_back(imp.iat_va);
        if (arena_.in_bounds(imp.iat_va, 4)) {
            runtime::mem_w32(mem, imp.iat_va, stub_va);
        }

        ImportSlot* slot = lookup_import_slot(imp.iat_va);
        auto bind = [&](auto fn) {
            if (slot) {
                if (!slot->invoker) ++bound_import_count_;
                slot->set(fn);
            }
        };
        auto bind_const = [&](uint32_t argc, uint32_t ret) {
            bind([this, argc, ret](runtime::GuestCtx& ctx) { ret_stdcall(ctx, argc, ret); });
        };

        // --- D3D9 & D3DX9 ---
        if (fname == "Direct3DCreate9") {
            bind([this](runtime::GuestCtx& ctx) { ret_stdcall(ctx, 1, d3d9_.create_d3d9(read_arg(ctx, 0))); });
        } else if (fname == "D3DXAssembleShader") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t src_va = read_arg(ctx, 0);
                const uint32_t src_len = read_arg(ctx, 1);
                const uint32_t out_va = read_arg(ctx, 5);
                const char* src = arena_.in_bounds(src_va, src_len) ? reinterpret_cast<const char*>(arena_.ptr(src_va)) : nullptr;
                ret_stdcall(ctx, 7, d3d9_.assemble_shader(src, src_len, out_va));
            });
        }
        // --- Steam / Galaxy DRM-free stubs (cdecl) ---
        else if (imp.dll_name == "steam_api.dll") {
            bind_const(0, 0);
        } else if (imp.dll_name == "Galaxy.dll") {
            if (fname.find("CreateInstance") != std::string::npos || fname.find("GetInstance") != std::string::npos) {
                bind([this](runtime::GuestCtx& ctx) {
                    if (!galaxy_obj_va_) galaxy_obj_va_ = alloc_aux_com(AuxComKind::IGalaxy, 32);
                    ret_stdcall(ctx, 0, galaxy_obj_va_);
                });
            } else {
                bind_const(0, 0);
            }
        }
        // --- DINPUT8 / DSOUND / OLE32 ---
        else if (fname == "DirectInput8Create") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t out_va = read_arg(ctx, 3);
                const uint32_t di_va = alloc_aux_com(AuxComKind::IDirectInput8, 12);
                if (arena_.in_bounds(out_va, 4)) {
                    runtime::mem_w32(arena_.ptr(runtime::GuestArena::kArenaBase), out_va, di_va);
                }
                ret_stdcall(ctx, 5, 0);
            });
        } else if (imp.dll_name == "DSOUND.dll" && fname == "#1") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t out_va = read_arg(ctx, 1);
                const uint32_t ds_va = alloc_aux_com(AuxComKind::IDirectSound, 16);
                if (arena_.in_bounds(out_va, 4)) {
                    runtime::mem_w32(arena_.ptr(runtime::GuestArena::kArenaBase), out_va, ds_va);
                }
                ret_stdcall(ctx, 3, 0);
            });
        } else if (imp.dll_name == "DSOUND.dll" && fname == "#2") {
            bind_const(2, 0);
        } else if (fname == "CoInitialize") {
            bind_const(1, 0);
        } else if (fname == "CoTaskMemFree") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t pv = read_arg(ctx, 0);
                if (pv) arena_.guest_heap_free(pv);
                ret_stdcall(ctx, 1, 0);
            });
        } else if (fname == "CoCreateInstance") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t rclsid = read_arg(ctx, 0);
                const uint32_t ppv = read_arg(ctx, 4);
                uint8_t* mem = arena_.ptr(runtime::GuestArena::kArenaBase);
                uint32_t clsid_d1 = 0;
                if (arena_.in_bounds(rclsid, 16)) {
                    clsid_d1 = runtime::mem_r32(mem, rclsid);
                }
                if (clsid_d1 == 0x49c47ce5u) { // CLSID_AMMultiMediaStream
                    const uint32_t va = alloc_aux_com(AuxComKind::IAMMultiMediaStream, 24);
                    aux_objects_[va].dshow = std::make_shared<DShowSession>(&arena_);
                    if (arena_.in_bounds(ppv, 4)) runtime::mem_w32(mem, ppv, va);
                    ret_stdcall(ctx, 5, 0);
                    return;
                }
                if (clsid_d1 == 0xe436ebb3u) { // CLSID_FilterGraph
                    const uint32_t va = alloc_aux_com(AuxComKind::IGraphBuilder, 24);
                    aux_objects_[va].dshow = std::make_shared<DShowSession>(&arena_);
                    if (arena_.in_bounds(ppv, 4)) runtime::mem_w32(mem, ppv, va);
                    ret_stdcall(ctx, 5, 0);
                    return;
                }
                ret_stdcall(ctx, 5, 0x80040154u); // REGDB_E_CLASSNOTREG
            });
        }
        // --- Timing ---
        else if (fname == "GetTickCount" || fname == "timeGetTime") {
            bind([this](runtime::GuestCtx& ctx) {
                uint32_t t = 0;
                if (virtual_frame_clock_) {
                    virtual_clock_ms_ += 4u;
                    t = virtual_clock_ms_;
                } else {
                    t = monotonic_ms();
                }
                ret_stdcall(ctx, 0, t);
            });
        } else if (fname == "timeBeginPeriod" || fname == "timeEndPeriod") {
            bind_const(1, 0);
        } else if (fname == "timeKillEvent") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t tid = read_arg(ctx, 0);
                mm_timers_.erase(std::remove_if(mm_timers_.begin(), mm_timers_.end(),
                                                [tid](const MmTimer& t) { return t.id == tid; }),
                                 mm_timers_.end());
                ret_stdcall(ctx, 1, 0);
            });
        } else if (fname == "timeSetEvent") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t delay = std::max(read_arg(ctx, 0), 16u);
                const uint32_t fn_va = read_arg(ctx, 2);
                const uint32_t user = read_arg(ctx, 3);
                const uint32_t flags = read_arg(ctx, 4);
                const uint32_t id = next_mm_timer_id_++;
                if (fn_va != 0) {
                    const uint32_t now = virtual_frame_clock_ ? virtual_clock_ms_ : monotonic_ms();
                    mm_timers_.push_back(MmTimer{id, delay, fn_va, user, (flags & 1u) != 0, now});
                }
                ret_stdcall(ctx, 5, id);
            });
        } else if (fname == "QueryPerformanceFrequency") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t dst = read_arg(ctx, 0);
                if (arena_.in_bounds(dst, 8)) runtime::mem_w64(arena_.ptr(runtime::GuestArena::kArenaBase), dst, 1000000ull);
                ret_stdcall(ctx, 1, 1);
            });
        } else if (fname == "QueryPerformanceCounter") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t dst = read_arg(ctx, 0);
                if (arena_.in_bounds(dst, 8)) {
                    uint64_t us = 0;
                    if (virtual_frame_clock_) {
                        virtual_clock_ms_ += 4u;
                        us = static_cast<uint64_t>(virtual_clock_ms_) * 1000ull;
                    } else {
                        using namespace std::chrono;
                        us = static_cast<uint64_t>(duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count());
                    }
                    runtime::mem_w64(arena_.ptr(runtime::GuestArena::kArenaBase), dst, us);
                }
                ret_stdcall(ctx, 1, 1);
            });
        } else if (fname == "GetSystemTime" || fname == "GetLocalTime") {
            const bool is_local = (fname == "GetLocalTime");
            bind([this, is_local](runtime::GuestCtx& ctx) {
                const uint32_t dst = read_arg(ctx, 0);
                if (arena_.in_bounds(dst, 16)) write_system_time(arena_.ptr(runtime::GuestArena::kArenaBase), dst, is_local);
                ret_stdcall(ctx, 1, 0);
            });
        } else if (fname == "GetSystemTimeAsFileTime") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t dst = read_arg(ctx, 0);
                if (arena_.in_bounds(dst, 8)) {
                    const uint64_t ft = (static_cast<uint64_t>(std::time(nullptr)) + 11644473600ull) * 10000000ull;
                    runtime::mem_w64(arena_.ptr(runtime::GuestArena::kArenaBase), dst, ft);
                }
                ret_stdcall(ctx, 1, 0);
            });
        } else if (fname == "Sleep") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t ms = read_arg(ctx, 0);
                if (virtual_frame_clock_) {
                    virtual_clock_ms_ += std::max(ms, 4u);
                } else {
#ifdef __SWITCH__
                    if (ms > 0u) svcSleepThread(static_cast<int64_t>(std::min(ms, 2u)) * 500000LL);
#else
                    const uint32_t clamped = std::min(ms, 4u);
                    if (clamped > 0) std::this_thread::sleep_for(std::chrono::milliseconds(clamped));
#endif
                }
                ret_stdcall(ctx, 1, 0);
            });
        }
        // --- Memory / Heap ---
        else if (fname == "GetProcessHeap") {
            bind_const(0, 0x00010000u);
        } else if (fname == "HeapCreate") {
            bind_const(3, 0x00010000u);
        } else if (fname == "HeapAlloc") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t flags = read_arg(ctx, 1);
                const uint32_t bytes = std::max(read_arg(ctx, 2), 1u);
                const uint32_t va = arena_.guest_heap_alloc(bytes, 16);
                if (va && (flags & 0x08u)) std::memset(arena_.ptr(va), 0, bytes);
                ret_stdcall(ctx, 3, va);
            });
        } else if (fname == "HeapReAlloc") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t flags = read_arg(ctx, 1);
                const uint32_t old_va = read_arg(ctx, 2);
                const uint32_t bytes = std::max(read_arg(ctx, 3), 1u);
                const uint32_t new_va = arena_.guest_heap_alloc(bytes, 16);
                if (new_va) {
                    if (flags & 0x08u) std::memset(arena_.ptr(new_va), 0, bytes);
                    const uint32_t old_sz = old_va ? arena_.guest_heap_size(old_va) : UINT32_MAX;
                    if (old_sz != UINT32_MAX && arena_.in_bounds(old_va, old_sz)) {
                        std::memcpy(arena_.ptr(new_va), arena_.ptr(old_va), std::min(old_sz, bytes));
                    }
                    if (old_va) arena_.guest_heap_free(old_va);
                }
                ret_stdcall(ctx, 4, new_va);
            });
        } else if (fname == "HeapSize") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t va = read_arg(ctx, 2);
                ret_stdcall(ctx, 3, va ? arena_.guest_heap_size(va) : 0xffffffffu);
            });
        } else if (fname == "HeapFree") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t va = read_arg(ctx, 2);
                if (va) arena_.guest_heap_free(va);
                ret_stdcall(ctx, 3, 1);
            });
        } else if (fname == "LocalAlloc") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t flags = read_arg(ctx, 0);
                const uint32_t bytes = std::max(read_arg(ctx, 1), 1u);
                const uint32_t va = arena_.guest_heap_alloc(bytes, 16);
                if (va && (flags & 0x40u)) std::memset(arena_.ptr(va), 0, bytes);
                ret_stdcall(ctx, 2, va);
            });
        } else if (fname == "LocalFree") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t va = read_arg(ctx, 0);
                if (va) arena_.guest_heap_free(va);
                ret_stdcall(ctx, 1, 0);
            });
        } else if (fname == "VirtualAlloc") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t addr = read_arg(ctx, 0);
                const uint32_t bytes = std::max(read_arg(ctx, 1), 4096u);
                const uint32_t alloc_type = read_arg(ctx, 2);
                // Commit inside a previously reserved region without leaking a duplicate arena block.
                if (addr != 0u && (alloc_type & 0x1000u) != 0u && (alloc_type & 0x2000u) == 0u) {
                    const uint32_t va = arena_.in_bounds(addr, bytes) ? addr : 0u;
                    if (va) std::memset(arena_.ptr(va), 0, bytes);
                    ret_stdcall(ctx, 4, va);
                    return;
                }
                const uint32_t va = arena_.guest_heap_alloc(bytes, 4096);
                if (va) std::memset(arena_.ptr(va), 0, bytes);
                ret_stdcall(ctx, 4, va);
            });
        } else if (fname == "VirtualFree") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t va = read_arg(ctx, 0);
                const uint32_t free_type = read_arg(ctx, 2);
                if (va && (free_type & 0x8000u)) arena_.guest_heap_free(va);
                ret_stdcall(ctx, 3, 1);
            });
        }
        // --- Process / CRT Startup / Sync ---
        else if (fname == "ExitProcess") {
            bind([this](runtime::GuestCtx& ctx) {
                ctx.exit_code = read_arg(ctx, 0);
                ctx.halted = true;
                ret_stdcall(ctx, 1, 0);
            });
        } else if (fname == "TerminateProcess") {
            bind([this](runtime::GuestCtx& ctx) {
                ctx.exit_code = read_arg(ctx, 1);
                ctx.halted = true;
                ret_stdcall(ctx, 2, 1);
            });
        } else if (fname == "GetCurrentProcess") {
            bind_const(0, 0xffffffffu);
        } else if (fname == "GetCurrentProcessId") {
            bind_const(0, 1234u);
        } else if (fname == "GetCurrentThreadId") {
            bind_const(0, 1u);
        } else if (fname == "IsDebuggerPresent") {
            bind_const(0, 0);
        } else if (fname == "GetCommandLineA") {
            bind([this](runtime::GuestCtx& ctx) { ret_stdcall(ctx, 0, cmdline_va_); });
        } else if (fname == "GetStartupInfoA") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t dst = read_arg(ctx, 0);
                if (arena_.in_bounds(dst, 68)) {
                    std::memset(arena_.ptr(dst), 0, 68);
                    runtime::mem_w32(arena_.ptr(runtime::GuestArena::kArenaBase), dst, 68);
                }
                ret_stdcall(ctx, 1, 0);
            });
        } else if (fname == "GetEnvironmentStrings") {
            bind([this](runtime::GuestCtx& ctx) { ret_stdcall(ctx, 0, env_a_va_); });
        } else if (fname == "GetEnvironmentStringsW") {
            bind([this](runtime::GuestCtx& ctx) { ret_stdcall(ctx, 0, env_w_va_); });
        } else if (fname == "FreeEnvironmentStringsA" || fname == "FreeEnvironmentStringsW") {
            bind_const(1, 1);
        } else if (fname == "GetModuleHandleA") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t p = read_arg(ctx, 0);
                if (p == 0) { ret_stdcall(ctx, 1, runtime::GuestArena::kArenaBase); return; }
                const std::string n = runtime::Vfs::normalize_key(read_guest_str(p));
                if (n.find("kernel32") != std::string::npos) ret_stdcall(ctx, 1, kKernel32ModuleHandle);
                else if (n.find("packs") != std::string::npos) ret_stdcall(ctx, 1, kPacksModuleHandle);
                else ret_stdcall(ctx, 1, 0);
            });
        } else if (fname == "GetModuleHandleW") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t p = read_arg(ctx, 0);
                if (p == 0) { ret_stdcall(ctx, 1, runtime::GuestArena::kArenaBase); return; }
                const std::u16string ws = read_guest_wstr(p);
                std::string n;
                for (char16_t c : ws) n.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c & 0xffu))));
                if (n.find("kernel32") != std::string::npos) ret_stdcall(ctx, 1, kKernel32ModuleHandle);
                else if (n.find("packs") != std::string::npos) ret_stdcall(ctx, 1, kPacksModuleHandle);
                else ret_stdcall(ctx, 1, 0);
            });
        } else if (fname == "GetModuleFileNameA") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t buf = read_arg(ctx, 1);
                const uint32_t cap = read_arg(ctx, 2);
                const std::string p = "ZWEI2PDX9.exe";
                uint32_t n = 0;
                if (cap > 0 && arena_.in_bounds(buf, cap)) {
                    n = static_cast<uint32_t>(std::min<size_t>(p.size(), cap - 1));
                    std::memcpy(arena_.ptr(buf), p.data(), n);
                    *arena_.ptr(buf + n) = 0;
                }
                ret_stdcall(ctx, 3, n);
            });
        } else if (fname == "GetVersionExA") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t dst = read_arg(ctx, 0);
                if (arena_.in_bounds(dst, 20)) {
                    uint8_t* mem = arena_.ptr(runtime::GuestArena::kArenaBase);
                    runtime::mem_w32(mem, dst + 4, 6);    // dwMajorVersion (Win7)
                    runtime::mem_w32(mem, dst + 8, 1);    // dwMinorVersion
                    runtime::mem_w32(mem, dst + 12, 7601);
                    runtime::mem_w32(mem, dst + 16, 2);   // VER_PLATFORM_WIN32_NT
                }
                ret_stdcall(ctx, 1, 1);
            });
        } else if (fname == "VerifyVersionInfoW") {
            // Returning 0 makes Zwei2 take its native offline path without GOG Galaxy SDK.
            bind_const(4, 0);
        } else if (fname == "VerSetConditionMask") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t lo = read_arg(ctx, 0);
                const uint32_t hi = read_arg(ctx, 1);
                ctx.edx = hi;
                ret_stdcall(ctx, 4, lo);
            });
        } else if (fname == "SetUnhandledExceptionFilter" || fname == "UnhandledExceptionFilter" || fname == "OutputDebugStringA") {
            bind_const(1, 0);
        } else if (fname == "RaiseException") {
            bind([this](runtime::GuestCtx& ctx) {
                ctx.halted = true;
                ctx.exit_code = read_arg(ctx, 0);
                ret_stdcall(ctx, 4, 0);
            });
        } else if (fname == "RtlUnwind") {
            bind_const(4, 0);
        } else if (fname == "InitializeCriticalSectionAndSpinCount") {
            bind_const(2, 1);
        } else if (fname == "EnterCriticalSection" || fname == "LeaveCriticalSection" || fname == "DeleteCriticalSection") {
            bind_const(1, 0);
        } else if (fname == "CreateMutexA") {
            bind([this](runtime::GuestCtx& ctx) { last_error_ = 0; ret_stdcall(ctx, 3, 0x2000u); });
        } else if (fname == "WaitForSingleObject") {
            bind_const(2, 0);
        } else if (fname == "ReleaseMutex") {
            bind_const(1, 1);
        } else if (fname == "InterlockedIncrement") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t va = read_arg(ctx, 0);
                uint32_t v = 1;
                if (arena_.in_bounds(va, 4)) {
                    uint8_t* mem = arena_.ptr(runtime::GuestArena::kArenaBase);
                    v = runtime::mem_r32(mem, va) + 1u;
                    runtime::mem_w32(mem, va, v);
                }
                ret_stdcall(ctx, 1, v);
            });
        } else if (fname == "InterlockedDecrement") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t va = read_arg(ctx, 0);
                uint32_t v = 0;
                if (arena_.in_bounds(va, 4)) {
                    uint8_t* mem = arena_.ptr(runtime::GuestArena::kArenaBase);
                    v = runtime::mem_r32(mem, va) - 1u;
                    runtime::mem_w32(mem, va, v);
                }
                ret_stdcall(ctx, 1, v);
            });
        } else if (fname == "InterlockedExchange") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t va = read_arg(ctx, 0);
                const uint32_t nv = read_arg(ctx, 1);
                uint32_t old = 0;
                if (arena_.in_bounds(va, 4)) {
                    uint8_t* mem = arena_.ptr(runtime::GuestArena::kArenaBase);
                    old = runtime::mem_r32(mem, va);
                    runtime::mem_w32(mem, va, nv);
                }
                ret_stdcall(ctx, 2, old);
            });
        } else if (fname == "GetLastError") {
            bind([this](runtime::GuestCtx& ctx) { ret_stdcall(ctx, 0, last_error_); });
        } else if (fname == "SetLastError") {
            bind([this](runtime::GuestCtx& ctx) { last_error_ = read_arg(ctx, 0); ret_stdcall(ctx, 1, 0); });
        } else if (fname == "TlsAlloc") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t slot = next_tls_slot_++;
                if (slot < tls_values_.size()) tls_values_[slot] = 0;
                ret_stdcall(ctx, 0, slot);
            });
        } else if (fname == "TlsGetValue") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t slot = read_arg(ctx, 0);
                ret_stdcall(ctx, 1, slot < tls_values_.size() ? tls_values_[slot] : 0u);
            });
        } else if (fname == "TlsSetValue") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t slot = read_arg(ctx, 0);
                if (slot < tls_values_.size()) tls_values_[slot] = read_arg(ctx, 1);
                ret_stdcall(ctx, 2, 1);
            });
        } else if (fname == "TlsFree") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t slot = read_arg(ctx, 0);
                if (slot < tls_values_.size()) tls_values_[slot] = 0;
                ret_stdcall(ctx, 1, 1);
            });
        }
        // --- DLL Loading ---
        else if (fname == "LoadLibraryA") {
            bind([this](runtime::GuestCtx& ctx) {
                const std::string name = runtime::Vfs::normalize_key(read_guest_str(read_arg(ctx, 0)));
                ret_stdcall(ctx, 1, name.find("packs.dll") != std::string::npos ? kPacksModuleHandle : 0u);
            });
        } else if (fname == "FreeLibrary") {
            bind_const(1, 1);
        } else if (fname == "GetProcAddress") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t mod = read_arg(ctx, 0);
                const std::string proc = read_guest_str(read_arg(ctx, 1));
                uint32_t addr = 0;
                if (mod == kPacksModuleHandle) {
                    for (uint32_t i = 0; i < 8u; ++i) {
                        if (proc == kPacksExports[i]) { addr = kPacksStubBase + i * 4u; break; }
                    }
                } else if (mod == kKernel32ModuleHandle) {
                    for (uint32_t i = 0; i < 8u; ++i) {
                        if (proc == kKernel32DynExports[i]) { addr = kKernel32StubBase + i * 4u; break; }
                    }
                }
                ret_stdcall(ctx, 2, addr);
            });
        }
        // --- Console / StdHandles / Files / INI ---
        else if (fname == "GetStdHandle") {
            bind([this](runtime::GuestCtx& ctx) { ret_stdcall(ctx, 1, 0x3000u + (0u - read_arg(ctx, 0))); });
        } else if (fname == "SetStdHandle") {
            bind_const(2, 1);
        } else if (fname == "GetFileType") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t h = read_arg(ctx, 0);
                ret_stdcall(ctx, 1, (h >= 0x3000u && h < 0x3020u) ? 2u : 1u);
            });
        } else if (fname == "SetHandleCount") {
            bind([this](runtime::GuestCtx& ctx) { ret_stdcall(ctx, 1, read_arg(ctx, 0)); });
        } else if (fname == "GetConsoleCP" || fname == "GetConsoleOutputCP" || fname == "GetACP" || fname == "GetOEMCP") {
            bind([this](runtime::GuestCtx& ctx) { ret_stdcall(ctx, 0, force_chinese_lang_ ? 936u : 932u); });
        } else if (fname == "GetConsoleMode") {
            bind_const(2, 0);
        } else if (fname == "WriteConsoleA" || fname == "WriteConsoleW") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t cnt = read_arg(ctx, 2);
                const uint32_t out_va = read_arg(ctx, 3);
                if (arena_.in_bounds(out_va, 4)) runtime::mem_w32(arena_.ptr(runtime::GuestArena::kArenaBase), out_va, cnt);
                ret_stdcall(ctx, 5, 1);
            });
        } else if (fname == "FlushFileBuffers") {
            bind([this](runtime::GuestCtx& ctx) {
                auto it = open_files_.find(read_arg(ctx, 0));
                if (it != open_files_.end() && it->second.fp) {
                    std::fflush(it->second.fp);
                    if (it->second.writable && save_commit_cb_) save_commit_cb_();
                }
                ret_stdcall(ctx, 1, 1);
            });
        } else if (fname == "SetEndOfFile") {
            bind([this](runtime::GuestCtx& ctx) {
                auto it = open_files_.find(read_arg(ctx, 0));
                if (it == open_files_.end() || !it->second.fp || !it->second.writable) {
                    ret_stdcall(ctx, 1, 0);
                    return;
                }
                std::fflush(it->second.fp);
                const long pos = std::ftell(it->second.fp);
                std::error_code ec;
                if (pos >= 0 && !it->second.host_path.empty()) {
                    std::filesystem::resize_file(it->second.host_path, static_cast<uintmax_t>(pos), ec);
                    if (!ec) {
                        it->second.size = static_cast<size_t>(pos);
                        if (save_commit_cb_) save_commit_cb_();
                        ret_stdcall(ctx, 1, 1);
                        return;
                    }
                }
                ret_stdcall(ctx, 1, 0);
            });
        } else if (fname == "GetPrivateProfileIntA") {
            bind([this](runtime::GuestCtx& ctx) {
                const std::string key = read_guest_str(read_arg(ctx, 1));
                uint32_t res = read_arg(ctx, 2);
                if (force_chinese_lang_ && key == "GAMELANG") res = 1;
                else if (key == "WINMODE") res = 1;
                else if (key == "SCREENW" || key == "RESOLUTION_W") res = display_w_;
                else if (key == "SCREENH" || key == "RESOLUTION_H") res = display_h_;
                else if (key == "GAMEFPS") res = 60;
                else if (key == "HDFONTS") res = 1;
                else if (key == "HDASSETS") res = 1;
                else if (key == "DOF" || key == "BLUR") res = 0;
#ifdef __SWITCH__
                else if (key == "SHADOW") res = 1;
#endif
                else if (cfg_loaded_) {
                    auto it = cached_cfg_.raw_values.find(key);
                    if (it != cached_cfg_.raw_values.end()) res = static_cast<uint32_t>(it->second);
                }
                ret_stdcall(ctx, 4, res);
            });
        } else if (fname == "WritePrivateProfileStringA") {
            bind_const(4, 1);
        } else if (fname == "GetFileAttributesA") {
            bind([this](runtime::GuestCtx& ctx) {
                const std::string p = read_guest_str(read_arg(ctx, 0));
                struct stat st{};
                const std::string sp = resolve_save_path(save_dir_, p);
                if (!sp.empty() && ::stat(sp.c_str(), &st) == 0) {
                    ret_stdcall(ctx, 1, S_ISDIR(st.st_mode) ? 0x10u : 0x20u);
                    return;
                }
                if (const auto resolved = vfs_.resolve(p)) {
                    if (::stat(resolved->c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
                        ret_stdcall(ctx, 1, 0x10u);
                    } else {
                        ret_stdcall(ctx, 1, 0x80u);
                    }
                    return;
                }
                last_error_ = 2; // ERROR_FILE_NOT_FOUND
                ret_stdcall(ctx, 1, 0xffffffffu);
            });
        } else if (fname == "CreateDirectoryA") {
            bind([this](runtime::GuestCtx& ctx) {
                const std::string p = read_guest_str(read_arg(ctx, 0));
                const std::string target = resolve_save_path(save_dir_, p);
                ensure_posix_dir(target);
                struct stat st{};
                if (::stat(target.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
                    if (save_commit_cb_) save_commit_cb_();
                    ret_stdcall(ctx, 2, 1);
                } else {
                    last_error_ = 3; // ERROR_PATH_NOT_FOUND
                    ret_stdcall(ctx, 2, 0);
                }
            });
        } else if (fname == "CreateFileA") {
            bind([this](runtime::GuestCtx& ctx) {
                const std::string guest_path = read_guest_str(read_arg(ctx, 0));
                const uint32_t access = read_arg(ctx, 1);
                const uint32_t disposition = read_arg(ctx, 4);
                const bool want_write = (access & 0x50000000u) != 0; // GENERIC_WRITE | GENERIC_ALL
                const std::string save_full = resolve_save_path(save_dir_, guest_path);
                struct stat st{};
                const bool save_exists = !save_full.empty() && ::stat(save_full.c_str(), &st) == 0 && S_ISREG(st.st_mode);

                std::FILE* fp = nullptr;
                std::string opened_path;
                if (want_write) {
                    opened_path = save_full;
                    const std::string pdir = parent_dir(save_full);
                    if (!pdir.empty()) ensure_posix_dir(pdir);
                    if (disposition == 1u) { // CREATE_NEW
                        if (save_exists) {
                            last_error_ = 80; // ERROR_FILE_EXISTS
                            ret_stdcall(ctx, 7, 0xffffffffu);
                            return;
                        }
                        fp = std::fopen(save_full.c_str(), "wb+");
                    } else if (disposition == 2u) { // CREATE_ALWAYS
                        last_error_ = save_exists ? 183u : 0u;
                        fp = std::fopen(save_full.c_str(), "wb+");
                    } else if (disposition == 3u) { // OPEN_EXISTING
                        if (!save_exists) {
                            last_error_ = 2;
                            ret_stdcall(ctx, 7, 0xffffffffu);
                            return;
                        }
                        fp = std::fopen(save_full.c_str(), "rb+");
                    } else if (disposition == 4u) { // OPEN_ALWAYS
                        last_error_ = save_exists ? 183u : 0u;
                        fp = std::fopen(save_full.c_str(), save_exists ? "rb+" : "wb+");
                    } else if (disposition == 5u) { // TRUNCATE_EXISTING
                        if (!save_exists) {
                            last_error_ = 2;
                            ret_stdcall(ctx, 7, 0xffffffffu);
                            return;
                        }
                        fp = std::fopen(save_full.c_str(), "wb+");
                    } else {
                        fp = std::fopen(save_full.c_str(), save_exists ? "rb+" : "wb+");
                    }
                } else {
                    if (save_exists) {
                        opened_path = save_full;
                        fp = std::fopen(save_full.c_str(), "rb");
                    } else if (const auto resolved = vfs_.resolve(guest_path)) {
                        opened_path = *resolved;
                        fp = std::fopen(resolved->c_str(), "rb");
                    }
                }
                if (!fp) {
                    last_error_ = 2;
                    ret_stdcall(ctx, 7, 0xffffffffu);
                    return;
                }
                std::fseek(fp, 0, SEEK_END);
                const auto sz = static_cast<size_t>(std::max<long>(std::ftell(fp), 0L));
                std::fseek(fp, 0, SEEK_SET);
                const uint32_t handle = next_file_handle_++;
                open_files_[handle] = OpenFileHandle{fp, sz, want_write, std::move(opened_path)};
                ret_stdcall(ctx, 7, handle);
            });
        } else if (fname == "GetFileSize") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t h = read_arg(ctx, 0);
                const uint32_t hi_va = read_arg(ctx, 1);
                auto it = open_files_.find(h);
                if (it == open_files_.end()) {
                    ret_stdcall(ctx, 2, 0xffffffffu);
                    return;
                }
                if (hi_va != 0 && arena_.in_bounds(hi_va, 4)) {
                    runtime::mem_w32(arena_.ptr(runtime::GuestArena::kArenaBase), hi_va, 0u);
                }
                ret_stdcall(ctx, 2, static_cast<uint32_t>(it->second.size));
            });
        } else if (fname == "ReadFile") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t h = read_arg(ctx, 0);
                const uint32_t buf_va = read_arg(ctx, 1);
                const uint32_t to_read = read_arg(ctx, 2);
                const uint32_t out_va = read_arg(ctx, 3);
                auto it = open_files_.find(h);
                if (it == open_files_.end() || !arena_.in_bounds(buf_va, to_read)) {
                    ret_stdcall(ctx, 5, 0);
                    return;
                }
                const size_t n = std::fread(arena_.ptr(buf_va), 1, to_read, it->second.fp);
                if (arena_.in_bounds(out_va, 4)) runtime::mem_w32(arena_.ptr(runtime::GuestArena::kArenaBase), out_va, static_cast<uint32_t>(n));
                ret_stdcall(ctx, 5, 1);
            });
        } else if (fname == "WriteFile") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t h = read_arg(ctx, 0);
                const uint32_t buf_va = read_arg(ctx, 1);
                const uint32_t to_write = read_arg(ctx, 2);
                const uint32_t out_va = read_arg(ctx, 3);
                uint32_t written = 0;
                if (h >= 0x3000u && h < 0x3020u) {
                    written = to_write;
                } else {
                    auto it = open_files_.find(h);
                    if (it != open_files_.end() && it->second.writable && arena_.in_bounds(buf_va, to_write)) {
                        written = static_cast<uint32_t>(std::fwrite(arena_.ptr(buf_va), 1, to_write, it->second.fp));
                        const long pos = std::ftell(it->second.fp);
                        if (pos >= 0 && static_cast<size_t>(pos) > it->second.size) {
                            it->second.size = static_cast<size_t>(pos);
                        }
                    }
                }
                if (arena_.in_bounds(out_va, 4)) runtime::mem_w32(arena_.ptr(runtime::GuestArena::kArenaBase), out_va, written);
                ret_stdcall(ctx, 5, 1);
            });
        } else if (fname == "SetFilePointer") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t h = read_arg(ctx, 0);
                const int32_t dist = static_cast<int32_t>(read_arg(ctx, 1));
                const uint32_t method = read_arg(ctx, 3);
                auto it = open_files_.find(h);
                if (it == open_files_.end()) {
                    ret_stdcall(ctx, 4, 0xffffffffu);
                    return;
                }
                const int origin = (method == 1) ? SEEK_CUR : ((method == 2) ? SEEK_END : SEEK_SET);
                std::fseek(it->second.fp, dist, origin);
                ret_stdcall(ctx, 4, static_cast<uint32_t>(std::ftell(it->second.fp)));
            });
        } else if (fname == "CloseHandle") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t h = read_arg(ctx, 0);
                auto it = open_files_.find(h);
                if (it != open_files_.end()) {
                    const bool was_writable = it->second.writable;
                    if (it->second.fp) std::fclose(it->second.fp);
                    open_files_.erase(it);
                    if (was_writable && save_commit_cb_) save_commit_cb_();
                }
                ret_stdcall(ctx, 1, 1);
            });
        }
        // --- Locale / Charset ---
        else if (fname == "IsValidCodePage") {
            bind_const(1, 1);
        } else if (fname == "IsValidLocale" || fname == "EnumSystemLocalesA") {
            bind_const(2, 1);
        } else if (fname == "GetUserDefaultLCID" || fname == "GetThreadLocale") {
            bind([this](runtime::GuestCtx& ctx) { ret_stdcall(ctx, 0, force_chinese_lang_ ? 0x0804u : 0x0411u); });
        } else if (fname == "GetCPInfo") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t dst = read_arg(ctx, 1);
                if (arena_.in_bounds(dst, 20)) {
                    std::memset(arena_.ptr(dst), 0, 20);
                    uint8_t* mem = arena_.ptr(runtime::GuestArena::kArenaBase);
                    runtime::mem_w32(mem, dst + 0, 2); // MaxCharSize
                    runtime::mem_w8(mem, dst + 4, '?');
                    runtime::mem_w8(mem, dst + 6, 0x81u);
                    runtime::mem_w8(mem, dst + 7, 0xfeu);
                }
                ret_stdcall(ctx, 2, 1);
            });
        } else if (fname == "MultiByteToWideChar") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t cp = read_arg(ctx, 0);
                const uint32_t src_va = read_arg(ctx, 2);
                int32_t src_len = static_cast<int32_t>(read_arg(ctx, 3));
                const uint32_t dst_va = read_arg(ctx, 4);
                const int32_t dst_cap = static_cast<int32_t>(read_arg(ctx, 5));
                const uint32_t def_cp = force_chinese_lang_ ? 936u : 932u;
                std::vector<uint16_t> wout;
                if (src_len < 0) {
                    const std::string s = read_guest_str(src_va);
                    wout = runtime::mb_to_utf16(cp, reinterpret_cast<const uint8_t*>(s.data()), s.size(), def_cp);
                    wout.push_back(0u);
                } else if (src_len > 0 && arena_.in_bounds(src_va, static_cast<size_t>(src_len))) {
                    wout = runtime::mb_to_utf16(cp, arena_.ptr(src_va), static_cast<size_t>(src_len), def_cp);
                }
                const uint32_t needed = static_cast<uint32_t>(wout.size());
                if (dst_cap == 0) {
                    ret_stdcall(ctx, 6, needed);
                } else if (dst_cap > 0 && arena_.in_bounds(dst_va, static_cast<size_t>(dst_cap) * 2u)) {
                    const uint32_t n = std::min(needed, static_cast<uint32_t>(dst_cap));
                    if (n > 0) std::memcpy(arena_.ptr(dst_va), wout.data(), static_cast<size_t>(n) * 2u);
                    ret_stdcall(ctx, 6, n);
                } else {
                    ret_stdcall(ctx, 6, 0);
                }
            });
        } else if (fname == "WideCharToMultiByte") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t cp = read_arg(ctx, 0);
                const uint32_t src_va = read_arg(ctx, 2);
                int32_t src_len = static_cast<int32_t>(read_arg(ctx, 3));
                const uint32_t dst_va = read_arg(ctx, 4);
                const int32_t dst_cap = static_cast<int32_t>(read_arg(ctx, 5));
                const uint32_t def_ch_va = read_arg(ctx, 6);
                const uint32_t used_def_va = read_arg(ctx, 7);
                const uint32_t def_cp = force_chinese_lang_ ? 936u : 932u;
                char def_ch = '?';
                if (def_ch_va && arena_.in_bounds(def_ch_va, 1)) {
                    const char c = static_cast<char>(*arena_.ptr(def_ch_va));
                    if (c != '\0') def_ch = c;
                }
                bool used_default = false;
                std::string mout;
                if (src_len < 0) {
                    const std::u16string ws = read_guest_wstr(src_va);
                    mout = runtime::utf16_to_mb(cp, reinterpret_cast<const uint16_t*>(ws.data()), ws.size(), def_cp, def_ch, &used_default);
                    mout.push_back('\0');
                } else if (src_len > 0 && arena_.in_bounds(src_va, static_cast<size_t>(src_len) * 2u)) {
                    mout = runtime::utf16_to_mb(cp, reinterpret_cast<const uint16_t*>(arena_.ptr(src_va)),
                                                static_cast<size_t>(src_len), def_cp, def_ch, &used_default);
                }
                if (used_def_va && arena_.in_bounds(used_def_va, 4)) {
                    runtime::mem_w32(arena_.ptr(runtime::GuestArena::kArenaBase), used_def_va, used_default ? 1u : 0u);
                }
                const uint32_t needed = static_cast<uint32_t>(mout.size());
                if (dst_cap == 0) {
                    ret_stdcall(ctx, 8, needed);
                } else if (dst_cap > 0 && arena_.in_bounds(dst_va, static_cast<size_t>(dst_cap))) {
                    const uint32_t n = std::min(needed, static_cast<uint32_t>(dst_cap));
                    if (n > 0) std::memcpy(arena_.ptr(dst_va), mout.data(), n);
                    ret_stdcall(ctx, 8, n);
                } else {
                    ret_stdcall(ctx, 8, 0);
                }
            });
        } else if (fname == "GetStringTypeA") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t src_va = read_arg(ctx, 2);
                int32_t len = static_cast<int32_t>(read_arg(ctx, 3));
                const uint32_t dst_va = read_arg(ctx, 4);
                if (len < 0) len = static_cast<int32_t>(read_guest_str(src_va).size()) + 1;
                uint8_t* mem = arena_.ptr(runtime::GuestArena::kArenaBase);
                for (int32_t i = 0; i < len; ++i) {
                    runtime::mem_w16(mem, dst_va + static_cast<uint32_t>(i) * 2u, ascii_ctype1(runtime::mem_r8(mem, src_va + static_cast<uint32_t>(i))));
                }
                ret_stdcall(ctx, 5, 1);
            });
        } else if (fname == "GetStringTypeW") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t src_va = read_arg(ctx, 1);
                int32_t len = static_cast<int32_t>(read_arg(ctx, 2));
                const uint32_t dst_va = read_arg(ctx, 3);
                if (len < 0) len = static_cast<int32_t>(read_guest_wstr(src_va).size()) + 1;
                uint8_t* mem = arena_.ptr(runtime::GuestArena::kArenaBase);
                for (int32_t i = 0; i < len; ++i) {
                    const uint16_t wc = runtime::mem_r16(mem, src_va + static_cast<uint32_t>(i) * 2u);
                    runtime::mem_w16(mem, dst_va + static_cast<uint32_t>(i) * 2u, wc < 128 ? ascii_ctype1(static_cast<unsigned char>(wc)) : 0x0100u);
                }
                ret_stdcall(ctx, 4, 1);
            });
        } else if (fname == "LCMapStringA") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t flags = read_arg(ctx, 1);
                const uint32_t src_va = read_arg(ctx, 2);
                int32_t src_len = static_cast<int32_t>(read_arg(ctx, 3));
                const uint32_t dst_va = read_arg(ctx, 4);
                const int32_t dst_cap = static_cast<int32_t>(read_arg(ctx, 5));
                if (src_len < 0) src_len = static_cast<int32_t>(read_guest_str(src_va).size()) + 1;
                if (dst_cap > 0 && arena_.in_bounds(dst_va, static_cast<size_t>(dst_cap))) {
                    uint8_t* mem = arena_.ptr(runtime::GuestArena::kArenaBase);
                    const int32_t n = std::min(src_len, dst_cap);
                    for (int32_t i = 0; i < n; ++i) {
                        unsigned char ch = runtime::mem_r8(mem, src_va + static_cast<uint32_t>(i));
                        if (flags & 0x100u) ch = static_cast<unsigned char>(std::tolower(ch));
                        if (flags & 0x200u) ch = static_cast<unsigned char>(std::toupper(ch));
                        runtime::mem_w8(mem, dst_va + static_cast<uint32_t>(i), ch);
                    }
                    ret_stdcall(ctx, 6, static_cast<uint32_t>(n));
                } else {
                    ret_stdcall(ctx, 6, static_cast<uint32_t>(src_len));
                }
            });
        } else if (fname == "LCMapStringW") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t src_va = read_arg(ctx, 2);
                int32_t src_len = static_cast<int32_t>(read_arg(ctx, 3));
                const uint32_t dst_va = read_arg(ctx, 4);
                const int32_t dst_cap = static_cast<int32_t>(read_arg(ctx, 5));
                if (src_len < 0) src_len = static_cast<int32_t>(read_guest_wstr(src_va).size()) + 1;
                if (dst_cap > 0 && arena_.in_bounds(dst_va, static_cast<size_t>(dst_cap) * 2u)) {
                    uint8_t* mem = arena_.ptr(runtime::GuestArena::kArenaBase);
                    const int32_t n = std::min(src_len, dst_cap);
                    for (int32_t i = 0; i < n; ++i) {
                        runtime::mem_w16(mem, dst_va + static_cast<uint32_t>(i) * 2u, runtime::mem_r16(mem, src_va + static_cast<uint32_t>(i) * 2u));
                    }
                    ret_stdcall(ctx, 6, static_cast<uint32_t>(n));
                } else {
                    ret_stdcall(ctx, 6, static_cast<uint32_t>(src_len));
                }
            });
        } else if (fname == "GetLocaleInfoA" || fname == "GetLocaleInfoW") {
            const bool wide = (fname == "GetLocaleInfoW");
            bind([this, wide](runtime::GuestCtx& ctx) {
                const uint32_t dst_va = read_arg(ctx, 2);
                const uint32_t cap = read_arg(ctx, 3);
                const std::string val = force_chinese_lang_ ? "936" : "932";
                const uint32_t needed = static_cast<uint32_t>(val.size() + 1u);
                if (cap > 0 && arena_.in_bounds(dst_va, cap * (wide ? 2u : 1u))) {
                    uint8_t* mem = arena_.ptr(runtime::GuestArena::kArenaBase);
                    for (uint32_t i = 0; i < std::min(needed, cap); ++i) {
                        const uint8_t ch = i < val.size() ? static_cast<uint8_t>(val[i]) : 0u;
                        if (wide) runtime::mem_w16(mem, dst_va + i * 2u, ch);
                        else runtime::mem_w8(mem, dst_va + i, ch);
                    }
                }
                ret_stdcall(ctx, 4, needed);
            });
        } else if (fname == "FormatMessageA" || fname == "MiniDumpWriteDump") {
            bind_const(7, 0);
        }
        // --- USER32 ---
        else if (fname == "RegisterClassExW") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t wc_va = read_arg(ctx, 0);
                if (arena_.in_bounds(wc_va, 16)) {
                    wndproc_va_ = runtime::mem_r32(arena_.ptr(runtime::GuestArena::kArenaBase), wc_va + 8u);
                }
                ret_stdcall(ctx, 1, 1);
            });
        } else if (fname == "UnregisterClassW" || fname == "SetWindowTextW" ||
                   fname == "ClientToScreen" || fname == "ReleaseDC" || fname == "ValidateRect") {
            bind_const(2, 1);
        } else if (fname == "SetCursorPos") {
            bind([this](runtime::GuestCtx& ctx) {
                cursor_x_ = static_cast<int32_t>(read_arg(ctx, 0));
                cursor_y_ = static_cast<int32_t>(read_arg(ctx, 1));
                ret_stdcall(ctx, 2, 1);
            });
        } else if (fname == "ShowWindow") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t hwnd = read_arg(ctx, 0);
                ret_stdcall(ctx, 2, 1);
                invoke_wndproc(ctx, hwnd, 0x0006u, 1u, 0u); // WM_ACTIVATE(WA_ACTIVE)
                invoke_wndproc(ctx, hwnd, 0x001Cu, 1u, 0u); // WM_ACTIVATEAPP(TRUE)
                invoke_wndproc(ctx, hwnd, 0x0007u, 0u, 0u); // WM_SETFOCUS
            });
        } else if (fname == "CreateWindowExW") {
            bind([this](runtime::GuestCtx& ctx) {
                ret_stdcall(ctx, 12, kMainHwnd);
                invoke_wndproc(ctx, kMainHwnd, 0x0001u, 0u, 0u); // WM_CREATE
            });
        } else if (fname == "DestroyWindow" || fname == "TranslateMessage") {
            bind_const(1, 1);
        } else if (fname == "SetWindowPos") {
            bind_const(7, 1);
        } else if (fname == "SetWindowLongA") {
            bind([this](runtime::GuestCtx& ctx) {
                const int32_t idx = static_cast<int32_t>(read_arg(ctx, 1));
                const uint32_t nv = read_arg(ctx, 2);
                const uint32_t old = window_longs_[idx];
                window_longs_[idx] = nv;
                ret_stdcall(ctx, 3, old);
            });
        } else if (fname == "GetWindowLongA") {
            bind([this](runtime::GuestCtx& ctx) {
                const int32_t idx = static_cast<int32_t>(read_arg(ctx, 1));
                ret_stdcall(ctx, 2, window_longs_[idx]);
            });
        } else if (fname == "FindWindowW") {
            bind_const(2, 0);
        } else if (fname == "GetDesktopWindow") {
            bind_const(0, kDesktopHwnd);
        } else if (fname == "GetClientRect" || fname == "GetWindowRect") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t r_va = read_arg(ctx, 1);
                if (arena_.in_bounds(r_va, 16)) {
                    uint8_t* mem = arena_.ptr(runtime::GuestArena::kArenaBase);
                    runtime::mem_w32(mem, r_va + 0, 0);
                    runtime::mem_w32(mem, r_va + 4, 0);
                    runtime::mem_w32(mem, r_va + 8, display_w_);
                    runtime::mem_w32(mem, r_va + 12, display_h_);
                }
                ret_stdcall(ctx, 2, 1);
            });
        } else if (fname == "IsIconic") {
            bind_const(1, 0);
        } else if (fname == "GetDC") {
            bind_const(1, 0x00030001u);
        } else if (fname == "LoadIconA" || fname == "LoadCursorA") {
            bind_const(2, 0x100u);
        } else if (fname == "SetCursor") {
            bind_const(1, 0x100u);
        } else if (fname == "SetCapture") {
            bind_const(1, kMainHwnd);
        } else if (fname == "ReleaseCapture") {
            bind_const(0, 1);
        } else if (fname == "GetCursorPos") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t pt_va = read_arg(ctx, 0);
                if (arena_.in_bounds(pt_va, 8)) {
                    uint8_t* mem = arena_.ptr(runtime::GuestArena::kArenaBase);
                    runtime::mem_w32(mem, pt_va + 0, static_cast<uint32_t>(cursor_x_));
                    runtime::mem_w32(mem, pt_va + 4, static_cast<uint32_t>(cursor_y_));
                }
                ret_stdcall(ctx, 1, 1);
            });
        } else if (fname == "GetKeyState" || fname == "GetAsyncKeyState") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t vk = read_arg(ctx, 0) & 0xffu;
                ret_stdcall(ctx, 1, input_.vk_down[vk] ? 0x8000u : 0u);
            });
        } else if (fname == "PeekMessageA") {
            bind([this](runtime::GuestCtx& ctx) {
                if (input_poll_cb_) input_poll_cb_(input_);
                pump_mm_timers();
                const uint32_t filter_min = read_arg(ctx, 2);
                const uint32_t filter_max = read_arg(ctx, 3);
                const bool allows_quit = (filter_min == 0 && filter_max == 0) ||
                                         (0x0012u >= filter_min && 0x0012u <= filter_max);
                const bool stop = input_.quit_requested ||
                                  (max_present_frames_ > 0 && d3d9_.present_count() >= max_present_frames_);
                if (stop && allows_quit) {
                    const uint32_t msg_va = read_arg(ctx, 0);
                    if (arena_.in_bounds(msg_va, 28)) {
                        uint8_t* mem = arena_.ptr(runtime::GuestArena::kArenaBase);
                        std::memset(arena_.ptr(msg_va), 0, 28);
                        runtime::mem_w32(mem, msg_va + 0, kMainHwnd);
                        runtime::mem_w32(mem, msg_va + 4, 0x0012u); // WM_QUIT
                    }
                    ret_stdcall(ctx, 5, 1);
                } else {
                    ret_stdcall(ctx, 5, 0);
                }
            });
        } else if (fname == "DispatchMessageA") {
            bind_const(1, 0);
        } else if (fname == "DefWindowProcW" || fname == "SendMessageA") {
            bind_const(4, 0);
        } else if (fname == "PostMessageA") {
            bind_const(4, 1);
        } else if (fname == "PostQuitMessage") {
            bind([this](runtime::GuestCtx& ctx) { input_.quit_requested = true; ret_stdcall(ctx, 1, 0); });
        } else if (fname == "MessageBoxA") {
            bind([this](runtime::GuestCtx& ctx) {
                const std::string text = read_guest_str(read_arg(ctx, 1));
                const std::string title = read_guest_str(read_arg(ctx, 2));
                std::printf("[Win32 MessageBoxA] %s: %s\n", title.c_str(), text.c_str());
                ret_stdcall(ctx, 4, 1);
            });
        }
        // --- ADVAPI32 / SHELL32 / IMM32 / GDI32 / WINMM Joystick ---
        else if (fname == "GetUserNameA") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t buf = read_arg(ctx, 0);
                const uint32_t len_va = read_arg(ctx, 1);
                const char* u = "ZweiNX";
                if (arena_.in_bounds(buf, 7)) std::memcpy(arena_.ptr(buf), u, 7);
                if (arena_.in_bounds(len_va, 4)) runtime::mem_w32(arena_.ptr(runtime::GuestArena::kArenaBase), len_va, 7);
                ret_stdcall(ctx, 2, 1);
            });
        } else if (fname == "SHGetSpecialFolderLocation") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t out_va = read_arg(ctx, 2);
                const uint32_t pidl = arena_.guest_heap_alloc(16, 16);
                if (arena_.in_bounds(out_va, 4)) runtime::mem_w32(arena_.ptr(runtime::GuestArena::kArenaBase), out_va, pidl);
                ret_stdcall(ctx, 3, pidl ? 0u : 0x8007000Eu);
            });
        } else if (fname == "SHGetPathFromIDListA") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t dst = read_arg(ctx, 1);
                if (arena_.in_bounds(dst, save_dir_.size() + 1u)) {
                    std::memcpy(arena_.ptr(dst), save_dir_.c_str(), save_dir_.size() + 1u);
                }
                ret_stdcall(ctx, 2, 1);
            });
        } else if (fname == "SHGetMalloc") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t out_va = read_arg(ctx, 0);
                const uint32_t m_va = alloc_aux_com(AuxComKind::IMalloc, 10);
                if (arena_.in_bounds(out_va, 4)) runtime::mem_w32(arena_.ptr(runtime::GuestArena::kArenaBase), out_va, m_va);
                ret_stdcall(ctx, 1, 0);
            });
        } else if (fname == "ImmAssociateContext") {
            bind_const(2, 0);
        } else if (fname == "ImmGetDefaultIMEWnd") {
            bind_const(1, 0);
        } else if (fname == "ImmDisableIME") {
            bind_const(1, 1);
        } else if (fname == "CreateCompatibleDC") {
            bind_const(1, 0x4001u);
        } else if (fname == "CreateFontIndirectA") {
            bind_const(1, 0x4002u);
        } else if (fname == "CreateCompatibleBitmap") {
            bind_const(3, 0x4003u);
        } else if (fname == "SelectObject") {
            bind_const(2, 0x4000u);
        } else if (fname == "DeleteObject") {
            bind_const(1, 1);
        } else if (fname == "GetTextExtentPoint32A") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t cnt = read_arg(ctx, 2);
                const uint32_t sz_va = read_arg(ctx, 3);
                if (arena_.in_bounds(sz_va, 8)) {
                    uint8_t* mem = arena_.ptr(runtime::GuestArena::kArenaBase);
                    runtime::mem_w32(mem, sz_va + 0, cnt * 12u);
                    runtime::mem_w32(mem, sz_va + 4, 20u);
                }
                ret_stdcall(ctx, 4, 1);
            });
        } else if (fname == "TextOutA") {
            bind_const(5, 1);
        } else if (fname == "GetBitmapBits") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t cb = read_arg(ctx, 1);
                const uint32_t dst = read_arg(ctx, 2);
                if (arena_.in_bounds(dst, cb)) std::memset(arena_.ptr(dst), 0, cb);
                ret_stdcall(ctx, 3, cb);
            });
        } else if (fname == "joyGetPos") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t joy_id = read_arg(ctx, 0);
                const uint32_t pji = read_arg(ctx, 1);
                if (joy_id != 0) {
                    ret_stdcall(ctx, 2, 165u); // JOYERR_UNPLUGGED
                    return;
                }
                if (arena_.in_bounds(pji, 16)) {
                    uint8_t* mem = arena_.ptr(runtime::GuestArena::kArenaBase);
                    const uint32_t x = static_cast<uint32_t>(std::clamp(static_cast<int>(32767.0f + input_.stick_x * 32767.0f), 0, 65535));
                    const uint32_t y = static_cast<uint32_t>(std::clamp(static_cast<int>(32767.0f + input_.stick_y * 32767.0f), 0, 65535));
                    runtime::mem_w32(mem, pji + 0, x);
                    runtime::mem_w32(mem, pji + 4, y);
                    runtime::mem_w32(mem, pji + 8, 32767u);
                    runtime::mem_w32(mem, pji + 12, input_.buttons);
                }
                ret_stdcall(ctx, 2, 0u);
            });
        } else if (fname == "joyGetPosEx") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t joy_id = read_arg(ctx, 0);
                const uint32_t pji = read_arg(ctx, 1);
                if (joy_id != 0) {
                    ret_stdcall(ctx, 2, 165u); // JOYERR_UNPLUGGED
                    return;
                }
                if (arena_.in_bounds(pji, 52)) {
                    uint8_t* mem = arena_.ptr(runtime::GuestArena::kArenaBase);
                    // Bind Zwei II's two unconfigured camera-rotation pad slots (cfgPad[0], cfgPad[4])
                    // to btn8/btn9 so right-stick rotation does not alias keyboard 'X'/'Z'.
                    if (runtime::mem_r32(mem, 0x02d7ab40u) == 0u) runtime::mem_w32(mem, 0x02d7ab40u, 17u);
                    if (runtime::mem_r32(mem, 0x02d7ab50u) == 0u) runtime::mem_w32(mem, 0x02d7ab50u, 18u);
                    const uint32_t x = static_cast<uint32_t>(std::clamp(static_cast<int>(32767.0f + input_.stick_x * 32767.0f), 0, 65535));
                    const uint32_t y = static_cast<uint32_t>(std::clamp(static_cast<int>(32767.0f + input_.stick_y * 32767.0f), 0, 65535));
                    runtime::mem_w32(mem, pji + 8, x);
                    runtime::mem_w32(mem, pji + 12, y);
                    runtime::mem_w32(mem, pji + 16, 32767u);
                    runtime::mem_w32(mem, pji + 20, 32767u);
                    runtime::mem_w32(mem, pji + 24, 32767u);
                    runtime::mem_w32(mem, pji + 28, 32767u);
                    runtime::mem_w32(mem, pji + 32, input_.buttons);
                    uint32_t cnt = 0;
                    for (uint32_t b = 0; b < 32; ++b) if (input_.buttons & (1u << b)) ++cnt;
                    runtime::mem_w32(mem, pji + 36, cnt);
                    runtime::mem_w32(mem, pji + 40, input_.pov);
                }
                ret_stdcall(ctx, 2, 0u);
            });
        }
    }
}

void Win32Hle::dispatch_import(runtime::GuestCtx& ctx, uint32_t iat_va) {
    ++import_call_count_;
    if (max_iat_calls_ > 0 && import_call_count_ >= max_iat_calls_) {
        ctx.halted = true;
        return;
    }
    if (trace_imports_) {
        auto nit = import_names_.find(iat_va);
        const std::string& name = (nit != import_names_.end()) ? nit->second : std::string("unknown");
        if (name != "KERNEL32.dll!TlsGetValue" && name != "KERNEL32.dll!GetLastError" &&
            name != "KERNEL32.dll!SetLastError" && name != "KERNEL32.dll!EnterCriticalSection" &&
            name != "KERNEL32.dll!LeaveCriticalSection") {
            const uint32_t ret_va = runtime::mem_r32(arena_.ptr(runtime::GuestArena::kArenaBase), ctx.esp);
            std::printf("[IAT #%llu] @0x%08X %s (a0=0x%X a1=0x%X a2=0x%X a3=0x%X)\n",
                        static_cast<unsigned long long>(import_call_count_), ret_va, name.c_str(),
                        read_arg(ctx, 0), read_arg(ctx, 1), read_arg(ctx, 2), read_arg(ctx, 3));
        }
    }
    if (ImportSlot* slot = lookup_import_slot(iat_va); slot && slot->invoker) {
        slot->invoker(slot->storage, ctx);
        return;
    }
    auto nit = import_names_.find(iat_va);
    unhandled_imports_.insert(nit != import_names_.end() ? nit->second : ("iat_" + std::to_string(iat_va)));
    ret_stdcall(ctx, 0, 0);
}

bool Win32Hle::dispatch_packs_stub(runtime::GuestCtx& ctx, uint32_t stub_va) {
    if (stub_va < kPacksStubBase || stub_va >= kPacksStubBase + 8u * 4u || ((stub_va - kPacksStubBase) & 3u) != 0u) {
        return false;
    }
    const uint32_t idx = (stub_va - kPacksStubBase) >> 2;
    uint8_t* mem = arena_.ptr(runtime::GuestArena::kArenaBase);

    if (idx == 0u) { // ExecUnpack
        // cdecl: uint32_t ExecUnpack(void* src, void* dst, uint32_t src_size)
        const uint32_t src_va = read_arg(ctx, 0);
        const uint32_t dst_va = read_arg(ctx, 1);
        const uint32_t src_sz = read_arg(ctx, 2);
        uint32_t res = 0;
        if (src_sz >= 10u && arena_.in_bounds(src_va, src_sz)) {
            const uint8_t* src_ptr = arena_.ptr(src_va);
            const uint32_t expected = runtime::mem_r32(mem, src_va);
            if (expected > 0u && expected <= 0x3ee100u && arena_.in_bounds(dst_va, expected)) {
                res = packs::exec_unpack_into(src_ptr, src_sz, arena_.ptr(dst_va), expected);
            }
        }
        (void)runtime::pop32(&ctx, mem);
        ctx.eax = res;
        return true;
    }
    if (idx == 5u) { // BMPLoad
        // cdecl: int BMPLoad(const char* path, void* dst_rgb, void* dst_alpha, int mode)
        const std::string gpath = read_guest_str(read_arg(ctx, 0));
        const uint32_t rgb_va = read_arg(ctx, 1);
        const uint32_t alpha_va = read_arg(ctx, 2);
        uint32_t ok = 0;
        if (const auto resolved = vfs_.resolve(gpath)) {
            packs::ZastTexture zast;
            const bool tex4_downsample = (runtime::mem_r32(mem, 0x02d03564u) != 0u);
            if (!tex4_downsample && d3d9_.rhi_supports_astc() && rgb_va != 0u && packs::bmp_load_iti_zast(*resolved, zast)) {
                d3d9_.register_pending_astc(rgb_va, alpha_va, std::move(zast));
                ok = 1;
            } else {
                packs::ItiImage img;
                if (packs::bmp_load_iti(*resolved, img, false) || packs::bmp_load_iti(*resolved, img, true)) {
                    if (rgb_va && arena_.in_bounds(rgb_va, img.rgb.size())) {
                        // Packs.dll BMPLoad reads libjpeg JCS_RGB / raw tail directly without swapping R and B.
                        std::memcpy(arena_.ptr(rgb_va), img.rgb.data(), img.rgb.size());
                    }
                    if (alpha_va && img.has_alpha && arena_.in_bounds(alpha_va, img.alpha_rgb.size())) {
                        std::memcpy(arena_.ptr(alpha_va), img.alpha_rgb.data(), img.alpha_rgb.size());
                    }
                    ok = 1;
                }
            }
        }
        (void)runtime::pop32(&ctx, mem);
        ctx.eax = ok;
        return true;
    }
    static uint8_t warned_packs_mask = 0;
    const char* name = kPacksExports[idx];
    if (trace_imports_ || ((warned_packs_mask & (1u << idx)) == 0u)) {
        warned_packs_mask |= static_cast<uint8_t>(1u << idx);
        std::printf("[Packs WARN] Unhandled %s(a0=0x%X a1=0x%X a2=0x%X a3=0x%X)\n",
                    name, read_arg(ctx, 0), read_arg(ctx, 1), read_arg(ctx, 2), read_arg(ctx, 3));
    }
    (void)runtime::pop32(&ctx, mem);
    ctx.eax = 0;
    return true;
}

namespace {
uint32_t aux_com_arg_count(uint8_t kind, uint32_t slot) {
    static constexpr uint8_t kDI8[11] = {3,1,1, 4,5,2,3,3,4,6,5};
    static constexpr uint8_t kDIDev8[32] = {
        3,1,1, 2,4,3,3,1,1,3,5, 2,2,3,4,2,3,4,5,4,3, 2,2,4,2,1,5,5,5,4,4,2
    };
    static constexpr uint8_t kDS[12] = {3,1,1, 4,2,3,3,1,2,2,2,2};
    static constexpr uint8_t kDSB[21] = {3,1,1, 2,3,4,2,2,2,2,2, 8,4,2,2,3,2,2,1,5,1};
    static constexpr uint8_t kMalloc[9] = {3,1,1, 2,3,2,2,2,1};
    static constexpr uint8_t kAMMMS[18] = {3,1,1, 2,3,3,2,2,2,2,1, 1,4,2,4,5,3,3};
    static constexpr uint8_t kGraph[19] = {3,1,1, 3,2,2,3,4,2,2,3, 3,2,3,4,2,2,2,2};
    static constexpr uint8_t kMS[9] = {3,1,1, 2,3,4,3,4,2};
    static constexpr uint8_t kDDMS[15] = {3,1,1, 2,3,4,3,4,2, 5,5,2,2,5,2};
    static constexpr uint8_t kDD[23] = {3,1,1, 1,5,3,4,3,5,5,4, 2,2,2,3,2,2,1,1,2,3,4,1};
    static constexpr uint8_t kDDSurf[36] = {
        3,1,1, 2,2,6,2,6,3,2, 3,2,2,2,2,2,2,2,2,2, 2,2,2,2,1,5,2,1,2,2, 2,2,2,2,4,3
    };
    static constexpr uint8_t kSample[9] = {3,1,1, 2,4,2,5,3,4};
    switch (kind) {
        case 1: return slot < 11u ? kDI8[slot] : 1u;
        case 2: return slot < 32u ? kDIDev8[slot] : 1u;
        case 3: return slot < 12u ? kDS[slot] : 1u;
        case 4: return slot < 21u ? kDSB[slot] : 1u;
        case 5: return slot < 9u ? kMalloc[slot] : 1u;
        case 7: return slot < 18u ? kAMMMS[slot] : 1u;
        case 8: return slot < 19u ? kGraph[slot] : 1u;
        case 9: return slot < 9u ? kMS[slot] : 1u;
        case 10: return slot < 15u ? kDDMS[slot] : 1u;
        case 11: return slot < 23u ? kDD[slot] : 1u;
        case 12: return slot < 36u ? kDDSurf[slot] : 1u;
        case 13: return slot < 9u ? kSample[slot] : 1u;
        default: return 1u;
    }
}
} // namespace

bool Win32Hle::dispatch_aux_com_stub(runtime::GuestCtx& ctx, uint32_t stub_va) {
    if (stub_va < kAuxComStubBase || ((stub_va - kAuxComStubBase) & 3u) != 0u) return false;
    const uint32_t sidx = (stub_va - kAuxComStubBase) >> 2;
    if (sidx >= aux_stub_table_.size()) return false;
    const auto [kind, slot] = aux_stub_table_[sidx];
    if (kind == AuxComKind::IGalaxy) {
        // IGalaxy methods use MSVC __thiscall (ECX=this, stack holds explicit args only).
        switch (slot) {
            case 2: ret_stdcall(ctx, 3, 0); return true;  // Init(clientID, clientSecret, throwExceptions)
            case 16: ret_stdcall(ctx, 0, 0); return true; // ListenerRegistrar() -> NULL
            default: ret_stdcall(ctx, 0, 0); return true;
        }
    }
    const uint32_t def_argc = aux_com_arg_count(static_cast<uint8_t>(kind), slot);
    const uint32_t this_va = read_arg(ctx, 0);
    auto oit = aux_objects_.find(this_va);
    if (oit == aux_objects_.end()) {
        ret_stdcall(ctx, def_argc, 0x80004005u);
        return true;
    }
    uint8_t* mem = arena_.ptr(runtime::GuestArena::kArenaBase);

    if (kind == AuxComKind::IDirectInput8) {
        switch (slot) {
            case 0: ret_stdcall(ctx, 3, 0x80004002u); return true; // QueryInterface (E_NOINTERFACE)
            case 1: ret_stdcall(ctx, 1, ++oit->second.ref_count); return true;
            case 2: {
                if (oit->second.ref_count > 1u) { ret_stdcall(ctx, 1, --oit->second.ref_count); return true; }
                aux_objects_.erase(this_va);
                arena_.guest_heap_free(this_va);
                ret_stdcall(ctx, 1, 0);
                return true;
            }
            case 3: { // CreateDevice(this, rguid, lplpDev, pUnkOuter)
                const uint32_t out_va = read_arg(ctx, 2);
                const uint32_t dev_va = alloc_aux_com(AuxComKind::IDirectInputDevice8, 32);
                if (arena_.in_bounds(out_va, 4)) runtime::mem_w32(mem, out_va, dev_va);
                ret_stdcall(ctx, 4, 0);
                return true;
            }
            case 4: ret_stdcall(ctx, 5, 0); return true; // EnumDevices
            case 5: ret_stdcall(ctx, 2, 0); return true; // GetDeviceStatus
            case 6: case 7: ret_stdcall(ctx, 3, 0); return true; // RunControlPanel / Initialize
            case 8: ret_stdcall(ctx, 4, 0); return true; // FindDevice
            case 9: ret_stdcall(ctx, 6, 0); return true; // EnumDevicesBySemantics
            case 10: ret_stdcall(ctx, 5, 0); return true; // ConfigureDevices
            default:
                std::printf("[Win32Hle WARN] Unhandled IDirectInput8 slot %u\n", slot);
                ret_stdcall(ctx, def_argc, 0);
                return true;
        }
    } else if (kind == AuxComKind::IDirectInputDevice8) {
        switch (slot) {
            case 0: ret_stdcall(ctx, 3, 0x80004002u); return true; // QueryInterface
            case 1: ret_stdcall(ctx, 1, ++oit->second.ref_count); return true;
            case 2: {
                if (oit->second.ref_count > 1u) { ret_stdcall(ctx, 1, --oit->second.ref_count); return true; }
                aux_objects_.erase(this_va);
                arena_.guest_heap_free(this_va);
                ret_stdcall(ctx, 1, 0);
                return true;
            }
            case 7: case 8: case 25: ret_stdcall(ctx, 1, 0); return true; // Acquire/Unacquire/Poll
            case 3: case 11: case 12: case 15: case 21: case 22: case 24: case 31:
                ret_stdcall(ctx, 2, 0); return true; // GetCapabilities/SetDataFormat/SetEventNotification/GetDeviceInfo/FF/Escape/GetImageInfo
            case 5: case 6: case 13: case 16: case 20:
                ret_stdcall(ctx, 3, 0); return true; // GetProperty/SetProperty/SetCooperativeLevel/RunControlPanel/GetEffectInfo
            case 4: case 14: case 17: case 19: case 23: case 29: case 30:
                ret_stdcall(ctx, 4, 0); return true; // EnumObjects/GetObjectInfo/Initialize/EnumEffects/EnumCreated/ActionMap
            case 9: { // GetDeviceState(this, cbData, lpvData)
                const uint32_t cb = read_arg(ctx, 1);
                const uint32_t dst = read_arg(ctx, 2);
                if (arena_.in_bounds(dst, cb)) {
                    std::memset(arena_.ptr(dst), 0, cb);
                    if (cb == 256) {
                        for (uint32_t i = 0; i < 256; ++i) {
                            if (input_.key_down[i]) *arena_.ptr(dst + i) = 0x80u;
                        }
                    } else if (cb >= 80) { // DIJOYSTATE
                        runtime::mem_w32(mem, dst + 0, static_cast<uint32_t>(static_cast<int32_t>(input_.stick_x * 1000.0f)));
                        runtime::mem_w32(mem, dst + 4, static_cast<uint32_t>(static_cast<int32_t>(input_.stick_y * 1000.0f)));
                        for (uint32_t b = 0; b < 16; ++b) {
                            if (input_.buttons & (1u << b)) *arena_.ptr(dst + 48u + b) = 0x80u;
                        }
                    }
                }
                ret_stdcall(ctx, 3, 0);
                return true;
            }
            case 10: { // GetDeviceData(this, cbObjectData, rgdod, pdwInOut, dwFlags)
                const uint32_t pdw = read_arg(ctx, 3);
                if (arena_.in_bounds(pdw, 4)) runtime::mem_w32(mem, pdw, 0);
                ret_stdcall(ctx, 5, 0);
                return true;
            }
            case 18: case 26: case 27: case 28:
                ret_stdcall(ctx, 5, 0); return true; // CreateEffect/SendDeviceData/EnumEffectsInFile/WriteEffectToFile
            default:
                std::printf("[Win32Hle WARN] Unhandled IDirectInputDevice8 slot %u\n", slot);
                ret_stdcall(ctx, def_argc, 0);
                return true;
        }
    } else if (kind == AuxComKind::IDirectSound) {
        switch (slot) {
            case 0: ret_stdcall(ctx, 3, 0x80004002u); return true; // QueryInterface
            case 1: ret_stdcall(ctx, 1, ++oit->second.ref_count); return true;
            case 2: {
                if (oit->second.ref_count > 1u) { ret_stdcall(ctx, 1, --oit->second.ref_count); return true; }
                aux_objects_.erase(this_va);
                arena_.guest_heap_free(this_va);
                ret_stdcall(ctx, 1, 0);
                return true;
            }
            case 3: { // CreateSoundBuffer(this, pcDSBufferDesc, ppDSBuffer, pUnkOuter)
                const uint32_t desc_va = read_arg(ctx, 1);
                const uint32_t out_va = read_arg(ctx, 2);
                uint32_t bsz = 65536;
                uint32_t flags = 0, rate = 44100;
                uint16_t ch = 2, bits = 16;
                bool is_float = false;
                if (arena_.in_bounds(desc_va, 20)) {
                    flags = runtime::mem_r32(mem, desc_va + 4u);
                    const uint32_t d = runtime::mem_r32(mem, desc_va + 8u);
                    if (d > 0 && d < 8u * 1024u * 1024u) bsz = d;
                    const uint32_t wfx_va = runtime::mem_r32(mem, desc_va + 16u);
                    if (wfx_va && arena_.in_bounds(wfx_va, 16)) {
                        const uint16_t wtag = runtime::mem_r16(mem, wfx_va + 0u);
                        const uint16_t wc = runtime::mem_r16(mem, wfx_va + 2u);
                        const uint32_t wr = runtime::mem_r32(mem, wfx_va + 4u);
                        const uint16_t wb = runtime::mem_r16(mem, wfx_va + 14u);
                        if (wc > 0) ch = wc;
                        if (wr > 0) rate = wr;
                        if (wb == 8u || wb == 16u || wb == 32u) bits = wb;
                        if (wb == 32u) {
                            if (wtag == 3u) {
                                is_float = true;
                            } else if (wtag == 0xfffeu && arena_.in_bounds(wfx_va, 40) &&
                                       runtime::mem_r16(mem, wfx_va + 16u) >= 22u) {
                                is_float = (runtime::mem_r32(mem, wfx_va + 24u) == 3u);
                            }
                        }
                    }
                }
                const uint32_t buf_va = arena_.guest_heap_alloc(bsz, 16);
                const uint32_t sb_va = buf_va ? alloc_aux_com(AuxComKind::IDirectSoundBuffer, 24) : 0u;
                if (!buf_va || !sb_va) {
                    if (buf_va) arena_.guest_heap_free(buf_va);
                    if (arena_.in_bounds(out_va, 4)) runtime::mem_w32(mem, out_va, 0u);
                    ret_stdcall(ctx, 4, 0x8007000Eu);
                    return true;
                }
                auto& sb = aux_objects_[sb_va];
                sb.buf_size = bsz;
                sb.buf_va = buf_va;
                dsound_buf_refs_[sb.buf_va] = 1u;
                sb.sample_rate = rate;
                sb.channels = ch;
                sb.bits = bits;
                sb.is_float = is_float;
                sb.is_primary = (flags & 1u) != 0;
                if (!sb.is_primary && sb.buf_va && arena_.in_bounds(sb.buf_va, bsz)) {
                    sb.mixer_slot = audio_mixer_.register_buffer(sb_va, arena_.ptr(sb.buf_va), bsz, rate, ch, bits, is_float);
                }
                if (arena_.in_bounds(out_va, 4)) runtime::mem_w32(mem, out_va, sb_va);
                ret_stdcall(ctx, 4, 0);
                return true;
            }
            case 4: case 8: case 9: case 10: case 11:
                ret_stdcall(ctx, 2, 0); return true; // GetCaps/GetSpeakerConfig/SetSpeakerConfig/Initialize/VerifyCertification
            case 5: { // DuplicateSoundBuffer(this, pOriginal, ppDuplicate)
                const uint32_t orig_va = read_arg(ctx, 1);
                const uint32_t out_va = read_arg(ctx, 2);
                bool has_orig = false;
                AuxComObj src_copy{};
                if (auto orig_it = aux_objects_.find(orig_va); orig_it != aux_objects_.end()) {
                    src_copy = orig_it->second;
                    has_orig = true;
                }
                const uint32_t dup_va = alloc_aux_com(AuxComKind::IDirectSoundBuffer, 24);
                if (dup_va == 0) {
                    if (arena_.in_bounds(out_va, 4)) runtime::mem_w32(mem, out_va, 0u);
                    ret_stdcall(ctx, 3, 0x8007000Eu);
                    return true;
                }
                if (has_orig) {
                    auto& dst = aux_objects_[dup_va];
                    dst.buf_va = src_copy.buf_va;
                    dst.buf_size = src_copy.buf_size;
                    dst.sample_rate = src_copy.sample_rate;
                    dst.channels = src_copy.channels;
                    dst.bits = src_copy.bits;
                    dst.is_float = src_copy.is_float;
                    dst.is_primary = src_copy.is_primary;
                    if (dst.buf_va) ++dsound_buf_refs_[dst.buf_va];
                    if (!dst.is_primary && dst.buf_va && arena_.in_bounds(dst.buf_va, dst.buf_size)) {
                        dst.mixer_slot = audio_mixer_.register_buffer(dup_va, arena_.ptr(dst.buf_va), dst.buf_size,
                                                     dst.sample_rate, dst.channels, dst.bits, dst.is_float);
                    }
                }
                if (arena_.in_bounds(out_va, 4)) runtime::mem_w32(mem, out_va, dup_va);
                ret_stdcall(ctx, 3, 0);
                return true;
            }
            case 6: ret_stdcall(ctx, 3, 0); return true; // SetCooperativeLevel
            case 7: ret_stdcall(ctx, 1, 0); return true; // Compact
            default:
                std::printf("[Win32Hle WARN] Unhandled IDirectSound slot %u\n", slot);
                ret_stdcall(ctx, def_argc, 0);
                return true;
        }
    } else if (kind == AuxComKind::IDirectSoundBuffer) {
        auto& obj = oit->second;
        switch (slot) {
            case 0: ret_stdcall(ctx, 3, 0x80004002u); return true; // QueryInterface
            case 1: ret_stdcall(ctx, 1, ++obj.ref_count); return true; // AddRef
            case 2: {                                               // Release
                if (obj.ref_count > 1u) {
                    ret_stdcall(ctx, 1, --obj.ref_count);
                    return true;
                }
                audio_mixer_.unregister_buffer(this_va);
                obj.is_playing = false;
                const uint32_t shared_buf = obj.buf_va;
                aux_objects_.erase(this_va);
                if (shared_buf) {
                    auto rit = dsound_buf_refs_.find(shared_buf);
                    if (rit != dsound_buf_refs_.end()) {
                        if (rit->second > 1u) {
                            --rit->second;
                        } else {
                            dsound_buf_refs_.erase(rit);
                            arena_.guest_heap_free(shared_buf);
                        }
                    } else {
                        arena_.guest_heap_free(shared_buf);
                    }
                }
                arena_.guest_heap_free(this_va);
                ret_stdcall(ctx, 1, 0);
                return true;
            }
            case 3: { // GetCaps(this, pDSBufferCaps)
                const uint32_t p = read_arg(ctx, 1);
                if (arena_.in_bounds(p, 20)) {
                    runtime::mem_w32(mem, p + 8u, obj.buf_size);
                }
                ret_stdcall(ctx, 2, 0);
                return true;
            }
            case 4: { // GetCurrentPosition(this, pPlay, pWrite)
                uint32_t play_b = 0, write_b = 0;
                if (!obj.is_primary) audio_mixer_.get_positions(this_va, play_b, write_b);
                const uint32_t p1 = read_arg(ctx, 1), p2 = read_arg(ctx, 2);
                if (arena_.in_bounds(p1, 4)) runtime::mem_w32(mem, p1, play_b);
                if (arena_.in_bounds(p2, 4)) runtime::mem_w32(mem, p2, write_b);
                ret_stdcall(ctx, 3, 0);
                return true;
            }
            case 5: ret_stdcall(ctx, 4, 0); return true; // GetFormat(this, pwfx, dwSizeAlloc, pdwSizeWritten)
            case 6: { // GetVolume(this, plVolume)
                const uint32_t p = read_arg(ctx, 1);
                if (arena_.in_bounds(p, 4)) {
                    runtime::mem_w32(mem, p, static_cast<uint32_t>(audio_mixer_.get_volume(this_va)));
                }
                ret_stdcall(ctx, 2, 0);
                return true;
            }
            case 7: { // GetPan(this, plPan)
                const uint32_t p = read_arg(ctx, 1);
                if (arena_.in_bounds(p, 4)) {
                    runtime::mem_w32(mem, p, static_cast<uint32_t>(audio_mixer_.get_pan(this_va)));
                }
                ret_stdcall(ctx, 2, 0);
                return true;
            }
            case 8: { // GetFrequency(this, pdwFrequency)
                const uint32_t p = read_arg(ctx, 1);
                if (arena_.in_bounds(p, 4)) {
                    runtime::mem_w32(mem, p, audio_mixer_.get_frequency(this_va));
                }
                ret_stdcall(ctx, 2, 0);
                return true;
            }
            case 9: { // GetStatus(this, pdwStatus)
                const uint32_t p = read_arg(ctx, 1);
                const bool playing = obj.is_primary
                    ? obj.is_playing
                    : (obj.mixer_slot != UINT32_MAX ? audio_mixer_.is_playing_slot(obj.mixer_slot)
                                                    : audio_mixer_.is_playing(this_va));
                if (arena_.in_bounds(p, 4)) runtime::mem_w32(mem, p, playing ? 1u : 0u);
                ret_stdcall(ctx, 2, 0);
                return true;
            }
            case 10: ret_stdcall(ctx, 3, 0); return true; // Initialize(this, pDS, pcDesc)
            case 11: { // Lock(this, offset, bytes, pp1, pcb1, pp2, pcb2, flags)
                const uint32_t off = read_arg(ctx, 1);
                const uint32_t req_len = read_arg(ctx, 2);
                const uint32_t pp1 = read_arg(ctx, 3), pcb1 = read_arg(ctx, 4);
                const uint32_t pp2 = read_arg(ctx, 5), pcb2 = read_arg(ctx, 6);
                const uint32_t flags = read_arg(ctx, 7);
                const uint32_t bsz = std::max(obj.buf_size, 1u);
                const uint32_t start = (flags & 2u) ? 0u : (off % bsz); // DSBLOCK_ENTIREBUFFER=2
                const uint32_t total = (flags & 2u) ? bsz : std::min(req_len, bsz);
                const uint32_t part1 = std::min(total, bsz - start);
                const uint32_t part2 = total - part1;
                if (arena_.in_bounds(pp1, 4)) runtime::mem_w32(mem, pp1, obj.buf_va + start);
                if (arena_.in_bounds(pcb1, 4)) runtime::mem_w32(mem, pcb1, part1);
                if (arena_.in_bounds(pp2, 4)) runtime::mem_w32(mem, pp2, part2 ? obj.buf_va : 0u);
                if (arena_.in_bounds(pcb2, 4)) runtime::mem_w32(mem, pcb2, part2);
                ret_stdcall(ctx, 8, 0);
                return true;
            }
            case 12: { // Play(this, reserved, priority, flags)
                obj.is_playing = true;
                if (!obj.is_primary) {
                    const uint32_t flags = read_arg(ctx, 3);
                    audio_mixer_.play(this_va, (flags & 1u) != 0);
                }
                ret_stdcall(ctx, 4, 0);
                return true;
            }
            case 13: { // SetCurrentPosition(this, dwNewPosition)
                if (!obj.is_primary) audio_mixer_.set_position(this_va, read_arg(ctx, 1));
                ret_stdcall(ctx, 2, 0);
                return true;
            }
            case 14: { // SetFormat(this, pcfxFormat)
                const uint32_t wfx_va = read_arg(ctx, 1);
                if (wfx_va && arena_.in_bounds(wfx_va, 16)) {
                    const uint16_t wtag = runtime::mem_r16(mem, wfx_va + 0u);
                    const uint16_t wc = runtime::mem_r16(mem, wfx_va + 2u);
                    const uint32_t wr = runtime::mem_r32(mem, wfx_va + 4u);
                    const uint16_t wb = runtime::mem_r16(mem, wfx_va + 14u);
                    if (wc > 0) obj.channels = wc;
                    if (wr > 0) obj.sample_rate = wr;
                    if (wb == 8u || wb == 16u || wb == 32u) {
                        obj.bits = wb;
                        obj.is_float = false;
                        if (wb == 32u) {
                            if (wtag == 3u) {
                                obj.is_float = true;
                            } else if (wtag == 0xfffeu && arena_.in_bounds(wfx_va, 40) &&
                                       runtime::mem_r16(mem, wfx_va + 16u) >= 22u) {
                                obj.is_float = (runtime::mem_r32(mem, wfx_va + 24u) == 3u);
                            }
                        }
                    }
                    if (!obj.is_primary) {
                        audio_mixer_.set_format(this_va, obj.sample_rate, obj.channels, obj.bits, obj.is_float);
                    }
                }
                ret_stdcall(ctx, 2, 0);
                return true;
            }
            case 15: { // SetVolume(this, lVolume)
                if (!obj.is_primary) audio_mixer_.set_volume(this_va, static_cast<int32_t>(read_arg(ctx, 1)));
                ret_stdcall(ctx, 2, 0);
                return true;
            }
            case 16: { // SetPan(this, lPan)
                if (!obj.is_primary) audio_mixer_.set_pan(this_va, static_cast<int32_t>(read_arg(ctx, 1)));
                ret_stdcall(ctx, 2, 0);
                return true;
            }
            case 17: { // SetFrequency(this, dwFrequency)
                if (!obj.is_primary) audio_mixer_.set_frequency(this_va, read_arg(ctx, 1));
                ret_stdcall(ctx, 2, 0);
                return true;
            }
            case 18: { // Stop
                obj.is_playing = false;
                if (!obj.is_primary) audio_mixer_.stop(this_va);
                ret_stdcall(ctx, 1, 0);
                return true;
            }
            case 19: ret_stdcall(ctx, 5, 0); return true; // Unlock
            case 20: ret_stdcall(ctx, 1, 0); return true; // Restore
            default:
                std::printf("[Win32Hle WARN] Unhandled IDirectSoundBuffer slot %u\n", slot);
                ret_stdcall(ctx, 1, 0);
                return true;
        }
    } else if (kind == AuxComKind::IMalloc) {
        switch (slot) {
            case 0: ret_stdcall(ctx, 3, 0x80004002u); return true; // QueryInterface
            case 1: ret_stdcall(ctx, 1, ++oit->second.ref_count); return true;
            case 2: {
                if (oit->second.ref_count > 1u) { ret_stdcall(ctx, 1, --oit->second.ref_count); return true; }
                aux_objects_.erase(this_va);
                arena_.guest_heap_free(this_va);
                ret_stdcall(ctx, 1, 0);
                return true;
            }
            case 3: { // Alloc(this, cb)
                const uint32_t cb = std::max(read_arg(ctx, 1), 1u);
                ret_stdcall(ctx, 2, arena_.guest_heap_alloc(cb, 16));
                return true;
            }
            case 4: { // Realloc(this, pv, cb)
                const uint32_t pv = read_arg(ctx, 1);
                const uint32_t cb = read_arg(ctx, 2);
                if (cb == 0) {
                    if (pv) arena_.guest_heap_free(pv);
                    ret_stdcall(ctx, 3, 0);
                    return true;
                }
                const uint32_t nv = arena_.guest_heap_alloc(cb, 16);
                if (nv && pv) {
                    const uint32_t old_sz = arena_.guest_heap_size(pv);
                    if (old_sz != UINT32_MAX && arena_.in_bounds(pv, old_sz)) {
                        std::memcpy(arena_.ptr(nv), arena_.ptr(pv), std::min(old_sz, cb));
                    }
                    arena_.guest_heap_free(pv);
                }
                ret_stdcall(ctx, 3, nv);
                return true;
            }
            case 5: { // Free(this, pv)
                const uint32_t pv = read_arg(ctx, 1);
                if (pv) arena_.guest_heap_free(pv);
                ret_stdcall(ctx, 2, 0);
                return true;
            }
            case 6: { // GetSize(this, pv)
                const uint32_t pv = read_arg(ctx, 1);
                ret_stdcall(ctx, 2, pv ? arena_.guest_heap_size(pv) : 0xffffffffu);
                return true;
            }
            case 7: { // DidAlloc(this, pv)
                const uint32_t pv = read_arg(ctx, 1);
                ret_stdcall(ctx, 2, (pv && arena_.guest_heap_size(pv) != UINT32_MAX) ? 1u : 0u);
                return true;
            }
            case 8: ret_stdcall(ctx, 1, 0); return true; // HeapMinimize
            default:
                std::printf("[Win32Hle WARN] Unhandled IMalloc slot %u\n", slot);
                ret_stdcall(ctx, def_argc, 0);
                return true;
        }
    } else if (kind == AuxComKind::IAMMultiMediaStream) {
        auto session = oit->second.dshow;
        switch (slot) {
            case 0: { // QueryInterface
                const uint32_t ppv = read_arg(ctx, 2);
                ++oit->second.ref_count;
                if (arena_.in_bounds(ppv, 4)) runtime::mem_w32(mem, ppv, this_va);
                ret_stdcall(ctx, 3, 0);
                return true;
            }
            case 1: ret_stdcall(ctx, 1, ++oit->second.ref_count); return true;
            case 2: { // Release
                if (oit->second.ref_count > 1u) {
                    ret_stdcall(ctx, 1, --oit->second.ref_count);
                    return true;
                }
                if (session) session->player.stop();
                aux_objects_.erase(this_va);
                arena_.guest_heap_free(this_va);
                ret_stdcall(ctx, 1, 0);
                return true;
            }
            case 4: { // GetMediaStream(this, idPurpose, ppMediaStream)
                const uint32_t out_va = read_arg(ctx, 2);
                const uint32_t ms_va = alloc_aux_com(AuxComKind::IMediaStream, 16);
                aux_objects_[ms_va].dshow = session;
                if (arena_.in_bounds(out_va, 4)) runtime::mem_w32(mem, out_va, ms_va);
                ret_stdcall(ctx, 3, 0);
                return true;
            }
            case 6: { // GetState(this, pCurrentState)
                const uint32_t dst = read_arg(ctx, 1);
                const uint32_t st = (session && session->player.is_playing()) ? 1u : 0u;
                if (arena_.in_bounds(dst, 4)) runtime::mem_w32(mem, dst, st);
                ret_stdcall(ctx, 2, 0);
                return true;
            }
            case 7: { // SetState(this, NewState)
                const uint32_t st = read_arg(ctx, 1);
                if (session) {
                    if (st == 1u) session->player.start(virtual_frame_clock_);
                    else session->player.stop();
                }
                ret_stdcall(ctx, 2, 0);
                return true;
            }
            case 12: ret_stdcall(ctx, 4, 0); return true; // Initialize(this, StreamType, dwFlags, pFilterGraph)
            case 13: { // GetFilterGraph(this, ppGraphBuilder)
                const uint32_t out_va = read_arg(ctx, 1);
                const uint32_t gb_va = alloc_aux_com(AuxComKind::IGraphBuilder, 24);
                aux_objects_[gb_va].dshow = session;
                if (arena_.in_bounds(out_va, 4)) runtime::mem_w32(mem, out_va, gb_va);
                ret_stdcall(ctx, 2, 0);
                return true;
            }
            case 15: { // AddMediaStream(this, pStreamObject, pPurposeId, dwFlags, ppNewStream)
                const uint32_t pid_va = read_arg(ctx, 2);
                const uint32_t out_va = read_arg(ctx, 4);
                if (session && arena_.in_bounds(pid_va, 4)) {
                    const uint32_t d1 = runtime::mem_r32(mem, pid_va);
                    if (d1 == 0xa35ff56bu) session->audio_requested = true; // MSPID_PrimaryAudio
                }
                if (out_va && arena_.in_bounds(out_va, 4)) {
                    const uint32_t ms_va = alloc_aux_com(AuxComKind::IMediaStream, 16);
                    aux_objects_[ms_va].dshow = session;
                    runtime::mem_w32(mem, out_va, ms_va);
                }
                ret_stdcall(ctx, 5, 0);
                return true;
            }
            case 16: { // OpenFile(this, pszFileNameW, dwFlags)
                const uint32_t wpath_va = read_arg(ctx, 1);
                const std::u16string ws = read_guest_wstr(wpath_va);
                const std::string path = runtime::utf16_to_utf8(ws);
                const auto resolved = vfs_.resolve(path);
                if (!session || !resolved || !session->player.open(*resolved, session->audio_requested, &audio_mixer_)) {
                    std::printf("[VideoPlayer WARN] OpenFile failed: '%s' resolved=%d\n",
                                path.c_str(), resolved.has_value() ? 1 : 0);
                    std::fflush(stdout);
                    ret_stdcall(ctx, 3, 0x80004005u);
                    return true;
                }
                if (session->surface_va) {
                    arena_.guest_heap_free(session->surface_va);
                    session->surface_va = 0;
                }
                const uint32_t w = session->player.width();
                const uint32_t h = session->player.height();
                session->surface_pitch = w * 2u;
                session->surface_va = arena_.guest_heap_alloc(session->surface_pitch * h, 16);
                if (session->surface_va && arena_.in_bounds(session->surface_va, session->surface_pitch * h)) {
                    session->player.advance(arena_.ptr(session->surface_va), session->surface_pitch, virtual_frame_clock_);
                }
                ret_stdcall(ctx, 3, 0);
                return true;
            }
            default: ret_stdcall(ctx, def_argc, 0); return true;
        }
    } else if (kind == AuxComKind::IGraphBuilder) {
        switch (slot) {
            case 0: ret_stdcall(ctx, 3, 0x80004002u); return true;
            case 1: ret_stdcall(ctx, 1, ++oit->second.ref_count); return true;
            case 2: {
                if (oit->second.ref_count > 1u) { ret_stdcall(ctx, 1, --oit->second.ref_count); return true; }
                aux_objects_.erase(this_va);
                arena_.guest_heap_free(this_va);
                ret_stdcall(ctx, 1, 0);
                return true;
            }
            case 3: ret_stdcall(ctx, 3, 0); return true; // AddFilter
            case 14: { // AddSourceFilter(this, lpcwstrFileName, lpcwstrFilterName, ppFilter)
                const uint32_t out_va = read_arg(ctx, 3);
                if (arena_.in_bounds(out_va, 4)) runtime::mem_w32(mem, out_va, 0);
                ret_stdcall(ctx, 4, 0);
                return true;
            }
            default: ret_stdcall(ctx, def_argc, 0); return true;
        }
    } else if (kind == AuxComKind::IMediaStream) {
        auto session = oit->second.dshow;
        switch (slot) {
            case 0: { // QueryInterface(this, riid, ppv)
                const uint32_t riid = read_arg(ctx, 1);
                const uint32_t ppv = read_arg(ctx, 2);
                const uint32_t d1 = arena_.in_bounds(riid, 4) ? runtime::mem_r32(mem, riid) : 0u;
                if (d1 == 0xf4104fceu) { // IID_IDirectDrawMediaStream
                    const uint32_t ddms_va = alloc_aux_com(AuxComKind::IDirectDrawMediaStream, 20);
                    aux_objects_[ddms_va].dshow = session;
                    if (arena_.in_bounds(ppv, 4)) runtime::mem_w32(mem, ppv, ddms_va);
                    ret_stdcall(ctx, 3, 0);
                    return true;
                }
                ret_stdcall(ctx, 3, 0x80004002u);
                return true;
            }
            case 1: ret_stdcall(ctx, 1, ++oit->second.ref_count); return true;
            case 2: {
                if (oit->second.ref_count > 1u) { ret_stdcall(ctx, 1, --oit->second.ref_count); return true; }
                aux_objects_.erase(this_va);
                arena_.guest_heap_free(this_va);
                ret_stdcall(ctx, 1, 0);
                return true;
            }
            case 8: { // EndOfStream(this, flags)
                if (session) session->player.stop();
                ret_stdcall(ctx, 2, 0);
                return true;
            }
            default: ret_stdcall(ctx, def_argc, 0); return true;
        }
    } else if (kind == AuxComKind::IDirectDrawMediaStream) {
        auto session = oit->second.dshow;
        switch (slot) {
            case 0: ret_stdcall(ctx, 3, 0x80004002u); return true;
            case 1: ret_stdcall(ctx, 1, ++oit->second.ref_count); return true;
            case 2: {
                if (oit->second.ref_count > 1u) { ret_stdcall(ctx, 1, --oit->second.ref_count); return true; }
                aux_objects_.erase(this_va);
                arena_.guest_heap_free(this_va);
                ret_stdcall(ctx, 1, 0);
                return true;
            }
            case 9: { // GetFormat(this, pDDSDCurrent, ppPalette, pDDSDDesired, pdwFlags)
                const uint32_t ddsd1 = read_arg(ctx, 1);
                const uint32_t ddsd2 = read_arg(ctx, 3);
                const uint32_t w = session ? session->player.width() : 640u;
                const uint32_t h = session ? session->player.height() : 320u;
                const uint32_t pitch = w * 2u;
                auto fill_ddsd = [&](uint32_t va) {
                    if (!va || !arena_.in_bounds(va, 0x6c)) return;
                    runtime::mem_w32(mem, va + 0x00, 0x6cu);
                    runtime::mem_w32(mem, va + 0x04, 0x00001007u);
                    runtime::mem_w32(mem, va + 0x08, h);
                    runtime::mem_w32(mem, va + 0x0c, w);
                    runtime::mem_w32(mem, va + 0x10, pitch);
                };
                fill_ddsd(ddsd1);
                fill_ddsd(ddsd2);
                ret_stdcall(ctx, 5, 0);
                return true;
            }
            case 11: { // GetDirectDraw(this, ppDirectDraw)
                const uint32_t out_va = read_arg(ctx, 1);
                const uint32_t dd_va = alloc_aux_com(AuxComKind::IDirectDraw, 16);
                aux_objects_[dd_va].dshow = session;
                if (arena_.in_bounds(out_va, 4)) runtime::mem_w32(mem, out_va, dd_va);
                ret_stdcall(ctx, 2, 0);
                return true;
            }
            case 13: { // CreateSample(this, pSurface, pRect, dwFlags, ppSample)
                const uint32_t out_va = read_arg(ctx, 4);
                const uint32_t smp_va = alloc_aux_com(AuxComKind::IDirectDrawStreamSample, 12);
                aux_objects_[smp_va].dshow = session;
                if (arena_.in_bounds(out_va, 4)) runtime::mem_w32(mem, out_va, smp_va);
                ret_stdcall(ctx, 5, 0);
                return true;
            }
            case 14: { // GetTimePerFrame(this, pFrameTime)
                const uint32_t out_va = read_arg(ctx, 1);
                const double fps = (session && session->player.fps() > 1.0) ? session->player.fps() : 60.0;
                const uint64_t tpf = static_cast<uint64_t>(10000000.0 / fps);
                if (arena_.in_bounds(out_va, 8)) runtime::mem_w64(mem, out_va, tpf);
                ret_stdcall(ctx, 2, 0);
                return true;
            }
            default: ret_stdcall(ctx, def_argc, 0); return true;
        }
    } else if (kind == AuxComKind::IDirectDraw) {
        auto session = oit->second.dshow;
        switch (slot) {
            case 0: ret_stdcall(ctx, 3, 0x80004002u); return true;
            case 1: ret_stdcall(ctx, 1, ++oit->second.ref_count); return true;
            case 2: {
                if (oit->second.ref_count > 1u) { ret_stdcall(ctx, 1, --oit->second.ref_count); return true; }
                aux_objects_.erase(this_va);
                arena_.guest_heap_free(this_va);
                ret_stdcall(ctx, 1, 0);
                return true;
            }
            case 6: { // CreateSurface(this, lpDDSD, lplpDDSurface, pUnkOuter)
                const uint32_t out_va = read_arg(ctx, 2);
                const uint32_t surf_va = alloc_aux_com(AuxComKind::IDirectDrawSurface, 36);
                aux_objects_[surf_va].dshow = session;
                if (arena_.in_bounds(out_va, 4)) runtime::mem_w32(mem, out_va, surf_va);
                ret_stdcall(ctx, 4, 0);
                return true;
            }
            default: ret_stdcall(ctx, def_argc, 0); return true;
        }
    } else if (kind == AuxComKind::IDirectDrawStreamSample) {
        auto session = oit->second.dshow;
        switch (slot) {
            case 0: ret_stdcall(ctx, 3, 0x80004002u); return true;
            case 1: ret_stdcall(ctx, 1, ++oit->second.ref_count); return true;
            case 2: {
                if (oit->second.ref_count > 1u) { ret_stdcall(ctx, 1, --oit->second.ref_count); return true; }
                aux_objects_.erase(this_va);
                arena_.guest_heap_free(this_va);
                ret_stdcall(ctx, 1, 0);
                return true;
            }
            case 6: { // Update(this, dwFlags, hEvent, pfnAPC, dwAPCData)
                uint32_t hr = 0x00040003u; // MS_S_ENDOFSTREAM
                if (session && session->surface_va &&
                    arena_.in_bounds(session->surface_va, session->surface_pitch * session->player.height())) {
                    const uint32_t cur_p = d3d9_.present_count();
                    const bool do_step = !virtual_frame_clock_ || (session->last_virtual_present != cur_p);
                    if (do_step) {
                        session->last_virtual_present = cur_p;
                        if (session->player.advance(arena_.ptr(session->surface_va), session->surface_pitch, virtual_frame_clock_)) {
                            hr = 0;
                        }
                    } else if (!session->player.is_eof()) {
                        hr = 0;
                    }
                }
                ret_stdcall(ctx, 5, hr);
                return true;
            }
            default: ret_stdcall(ctx, def_argc, 0); return true;
        }
    } else if (kind == AuxComKind::IDirectDrawSurface) {
        auto session = oit->second.dshow;
        switch (slot) {
            case 0: ret_stdcall(ctx, 3, 0x80004002u); return true;
            case 1: ret_stdcall(ctx, 1, ++oit->second.ref_count); return true;
            case 2: {
                if (oit->second.ref_count > 1u) { ret_stdcall(ctx, 1, --oit->second.ref_count); return true; }
                aux_objects_.erase(this_va);
                arena_.guest_heap_free(this_va);
                ret_stdcall(ctx, 1, 0);
                return true;
            }
            case 25: { // Lock(this, lpDestRect, lpDDSurfaceDesc, dwFlags, hEvent)
                const uint32_t ddsd_va = read_arg(ctx, 2);
                if (!session || !session->surface_va) {
                    ret_stdcall(ctx, 5, 0x80004005u);
                    return true;
                }
                const uint32_t w = session->player.width();
                const uint32_t h = session->player.height();
                if (arena_.in_bounds(ddsd_va, 0x6c)) {
                    runtime::mem_w32(mem, ddsd_va + 0x00, 0x6cu);
                    runtime::mem_w32(mem, ddsd_va + 0x08, h);
                    runtime::mem_w32(mem, ddsd_va + 0x0c, w);
                    runtime::mem_w32(mem, ddsd_va + 0x10, session->surface_pitch);
                    runtime::mem_w32(mem, ddsd_va + 0x24, session->surface_va);
                }
                ret_stdcall(ctx, 5, 0);
                return true;
            }
            case 32: ret_stdcall(ctx, 2, 0); return true; // Unlock(this, lpRect)
            default: ret_stdcall(ctx, def_argc, 0); return true;
        }
    }
    ret_stdcall(ctx, def_argc, 0);
    return true;
}

bool Win32Hle::dispatch_kernel32_dyn_stub(runtime::GuestCtx& ctx, uint32_t stub_va) {
    if (stub_va < kKernel32StubBase || stub_va >= kKernel32StubBase + 8u * 4u || ((stub_va - kKernel32StubBase) & 3u) != 0u) {
        return false;
    }
    switch ((stub_va - kKernel32StubBase) >> 2) {
        case 0: // EncodePointer
        case 1: // DecodePointer
            ret_stdcall(ctx, 1, read_arg(ctx, 0));
            return true;
        case 2: { // FlsAlloc
            const uint32_t slot = next_tls_slot_++;
            if (slot < tls_values_.size()) tls_values_[slot] = 0;
            ret_stdcall(ctx, 1, slot);
            return true;
        }
        case 3: { // FlsFree
            const uint32_t slot = read_arg(ctx, 0);
            if (slot < tls_values_.size()) tls_values_[slot] = 0;
            ret_stdcall(ctx, 1, 1);
            return true;
        }
        case 4: { // FlsGetValue
            const uint32_t slot = read_arg(ctx, 0);
            ret_stdcall(ctx, 1, slot < tls_values_.size() ? tls_values_[slot] : 0u);
            return true;
        }
        case 5: { // FlsSetValue
            const uint32_t slot = read_arg(ctx, 0);
            if (slot < tls_values_.size()) tls_values_[slot] = read_arg(ctx, 1);
            ret_stdcall(ctx, 2, 1);
            return true;
        }
        case 6: { // IsProcessorFeaturePresent
            const uint32_t feat = read_arg(ctx, 0);
            ret_stdcall(ctx, 1, (feat == 6u || feat == 10u) ? 1u : 0u); // SSE / SSE2
            return true;
        }
        case 7: // InitializeCriticalSectionEx
            ret_stdcall(ctx, 3, 1);
            return true;
        default:
            ret_stdcall(ctx, 0, 0);
            return true;
    }
}

void Win32Hle::pump_mm_timers() {
    if (in_mm_timer_ || mm_timers_.empty()) return;
    const uint32_t now = virtual_frame_clock_ ? virtual_clock_ms_ : monotonic_ms();
    std::vector<MmTimer> due;
    for (auto it = mm_timers_.begin(); it != mm_timers_.end();) {
        if (now - it->last_fire_ms >= it->delay_ms) {
            it->last_fire_ms = now;
            due.push_back(*it);
            if (!it->periodic) {
                it = mm_timers_.erase(it);
                continue;
            }
        }
        ++it;
    }
    if (due.empty()) return;
    in_mm_timer_ = true;
    uint8_t* mem = arena_.ptr(runtime::GuestArena::kArenaBase);
    for (const auto& t : due) {
        runtime::GuestCtx cb_ctx{};
        // Dedicated 256 KiB timer callback stack below main stack (kStackTop - 1 MiB) prevents touching main frame.
        cb_ctx.esp = runtime::GuestArena::kStackTop - 0x00100000u;
        cb_ctx.ebp = cb_ctx.esp;
        cb_ctx.fs_base = runtime::GuestArena::kTebBase;
        runtime::push32(&cb_ctx, mem, 0u);
        runtime::push32(&cb_ctx, mem, 0u);
        runtime::push32(&cb_ctx, mem, t.user_data);
        runtime::push32(&cb_ctx, mem, 0u);
        runtime::push32(&cb_ctx, mem, t.id);
        runtime::push32(&cb_ctx, mem, 0xdeadbeefu);
        dispatch_indirect(cb_ctx, t.fn_va);
    }
    in_mm_timer_ = false;
}

void Win32Hle::dispatch_indirect(runtime::GuestCtx& ctx, uint32_t target_va) {
    if (target_va >= D3D9Hle::kComStubBase && d3d9_.is_com_stub(target_va)) {
        d3d9_.dispatch_com_stub(ctx, target_va);
        return;
    }
    struct DepthGuard {
        uint32_t& d;
        DepthGuard(uint32_t& ref) : d(ref) { ++d; }
        ~DepthGuard() { --d; }
    };
    DepthGuard dg(dispatch_depth_);
    if (dispatch_depth_ > 256) {
        std::printf("[ZweiNX FATAL] dispatch_indirect depth > 256! target=0x%08X esp=0x%08X ebp=0x%08X\n",
                    target_va, ctx.esp, ctx.ebp);
        std::fflush(stdout);
        ctx.halted = true;
        return;
    }
    uint32_t cur = target_va;
    while (!ctx.halted) {
        if (cur < D3D9Hle::kComStubBase) {
            if (auto fn = lookup_function(cur)) {
                if (!arena_.in_bounds(ctx.esp, 4)) {
                    std::printf("[ZweiNX FATAL] Guest ESP out of bounds! cur=0x%08X esp=0x%08X ebp=0x%08X\n",
                                cur, ctx.esp, ctx.ebp);
                    std::fflush(stdout);
                    ctx.halted = true;
                    return;
                }
                fn(&ctx, arena_.ptr(runtime::GuestArena::kArenaBase), this);
            } else {
                missed_indirect_.insert(cur);
                (void)runtime::pop32(&ctx, arena_.ptr(runtime::GuestArena::kArenaBase));
                ctx.eax = 0;
            }
        } else if (d3d9_.is_com_stub(cur)) {
            d3d9_.dispatch_com_stub(ctx, cur);
        } else if (cur >= kIatStubBase && cur < kIatStubEnd) {
            const uint32_t idx = (cur - kIatStubBase) >> 2;
            if (((cur - kIatStubBase) & 3u) == 0u && idx < iat_stub_to_iat_.size()) {
                dispatch_import(ctx, iat_stub_to_iat_[idx]);
            } else {
                missed_indirect_.insert(cur);
                (void)runtime::pop32(&ctx, arena_.ptr(runtime::GuestArena::kArenaBase));
                ctx.eax = 0;
            }
        } else if (cur >= kPacksStubBase && cur < kKernel32StubBase && dispatch_packs_stub(ctx, cur)) {
        } else if (cur >= kKernel32StubBase && cur < kIatStubBase && dispatch_kernel32_dyn_stub(ctx, cur)) {
        } else if (cur >= kAuxComStubBase && cur < kAuxComStubEnd && dispatch_aux_com_stub(ctx, cur)) {
        } else {
            missed_indirect_.insert(cur);
            (void)runtime::pop32(&ctx, arena_.ptr(runtime::GuestArena::kArenaBase));
            ctx.eax = 0;
        }
        if (!ctx.halted && ctx.tail_target != 0u) {
            cur = ctx.tail_target;
            ctx.tail_target = 0u;
            continue;
        }
        return;
    }
}

} // namespace zweinx::hle

namespace zweinx::runtime {

void fast_d3d9_set_rs(HleDispatcher* hle, uint32_t state, uint32_t val) {
    static_cast<hle::Win32Hle*>(hle)->d3d9().set_render_state_fast(state, val);
}
uint32_t fast_d3d9_get_rs(HleDispatcher* hle, uint32_t state) {
    return static_cast<hle::Win32Hle*>(hle)->d3d9().get_render_state_fast(state);
}
void fast_d3d9_set_tss(HleDispatcher* hle, uint32_t stage, uint32_t type, uint32_t val) {
    static_cast<hle::Win32Hle*>(hle)->d3d9().set_tss_fast(stage, type, val);
}
void fast_d3d9_set_sampler(HleDispatcher* hle, uint32_t samp, uint32_t type, uint32_t val) {
    static_cast<hle::Win32Hle*>(hle)->d3d9().set_sampler_fast(samp, type, val);
}
void fast_d3d9_set_texture(HleDispatcher* hle, uint32_t stage, uint32_t tex_va) {
    static_cast<hle::Win32Hle*>(hle)->d3d9().set_texture_fast(stage, tex_va);
}
void fast_d3d9_set_vs_const_f(HleDispatcher* hle, uint32_t start, const float* data, uint32_t count) {
    static_cast<hle::Win32Hle*>(hle)->d3d9().set_vs_const_f_fast(start, data, count);
}
void fast_d3d9_set_vs_const_f_va(HleDispatcher* hle, uint32_t start, uint32_t data_va, uint32_t count) {
    static_cast<hle::Win32Hle*>(hle)->d3d9().set_vs_const_f_va_fast(start, data_va, count);
}
void fast_d3d9_set_indices(HleDispatcher* hle, uint32_t ib_va) {
    static_cast<hle::Win32Hle*>(hle)->d3d9().set_indices_fast(ib_va);
}
void fast_d3d9_set_vs(HleDispatcher* hle, uint32_t vs_va) {
    static_cast<hle::Win32Hle*>(hle)->d3d9().set_vs_fast(vs_va);
}
void fast_d3d9_set_stream_source(HleDispatcher* hle, uint32_t stream, uint32_t vb_va, uint32_t offset, uint32_t stride) {
    static_cast<hle::Win32Hle*>(hle)->d3d9().set_stream_source_fast(stream, vb_va, offset, stride);
}
void fast_d3d9_draw_indexed(HleDispatcher* hle, uint32_t ptype, int32_t base_vertex, uint32_t start_index, uint32_t prim_count) {
    static_cast<hle::Win32Hle*>(hle)->d3d9().draw_indexed_fast(ptype, base_vertex, start_index, prim_count);
}
bool fast_d3d9_try_astc_00483050(GuestCtx* __restrict ctx, uint8_t* __restrict mem, HleDispatcher* __restrict hle) {
    const uint32_t tex_obj_va = ctx->ecx;
    const uint32_t w = mem_r32(mem, ctx->esp + 4u);
    const uint32_t h = mem_r32(mem, ctx->esp + 8u);
    const uint32_t rgb_va = mem_r32(mem, ctx->esp + 12u);
    const uint32_t alpha_va = mem_r32(mem, ctx->esp + 16u);
    const uint32_t mip_flag = mem_r32(mem, ctx->esp + 20u);
    if (!static_cast<hle::Win32Hle*>(hle)->d3d9().try_create_astc_texture_00483050(
            mem, tex_obj_va, w, h, rgb_va, alpha_va, mip_flag)) {
        return false;
    }
    ctx->eax = 1u;
    (void)pop32(ctx, mem);
    ctx->esp += 20u;
    return true;
}

} // namespace zweinx::runtime
