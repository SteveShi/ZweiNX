#include "hle/win32_hle.hpp"

#include "packs/packs.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstring>
#include <ctime>
#include <sys/stat.h>
#include <thread>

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

std::string basename_only(const std::string& norm_path) {
    const size_t pos = norm_path.find_last_of('/');
    return (pos == std::string::npos) ? norm_path : norm_path.substr(pos + 1);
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

} // namespace

Win32Hle::Win32Hle(runtime::GuestArena& arena, runtime::Vfs& vfs, D3D9Hle& d3d9)
    : arena_(arena), vfs_(vfs), d3d9_(d3d9) {
    cfg_loaded_ = vfs_.load_zwei2_def(cached_cfg_);
    const char* packs_exports[] = {
        "ExecUnpack", "ExecPack", "BMPUnpack", "BMPPack", "BMPSave", "BMPLoad", "SaveJpeg", "MMV3"
    };
    for (uint32_t i = 0; i < 8; ++i) {
        packs_stubs_[kPacksStubBase + i * 4u] = packs_exports[i];
    }
    const char* k32_dyn[] = {
        "EncodePointer", "DecodePointer", "FlsAlloc", "FlsFree", "FlsGetValue", "FlsSetValue",
        "IsProcessorFeaturePresent", "InitializeCriticalSectionEx"
    };
    for (uint32_t i = 0; i < 8; ++i) {
        kernel32_dyn_stubs_[kKernel32StubBase + i * 4u] = k32_dyn[i];
    }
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
        for (uint32_t i = 0; i < vtable_slots; ++i) {
            const uint32_t stub = next_aux_stub_va_;
            next_aux_stub_va_ += 4u;
            aux_stub_map_[stub] = {kind, i};
            runtime::mem_w32(mem, vt_va + i * 4u, stub);
        }
        aux_vtables_[key] = vt_va;
    }
    const uint32_t obj_va = arena_.guest_heap_alloc(16, 16);
    runtime::mem_w32(mem, obj_va, vt_va);
    AuxComObj obj{};
    obj.kind = kind;
    obj.guest_va = obj_va;
    aux_objects_[obj_va] = obj;
    return obj_va;
}

void Win32Hle::bind_imports_from_arena() {
    import_handlers_.clear();
    import_names_.clear();
    iat_stub_to_iat_.clear();

    uint8_t* mem = arena_.ptr(runtime::GuestArena::kArenaBase);
    uint32_t stub_idx = 0;
    for (const auto& imp : arena_.imports()) {
        const std::string fname = imp.by_ordinal ? ("#" + std::to_string(imp.ordinal)) : imp.func_name;
        const std::string key = imp.dll_name + "!" + fname;
        import_names_[imp.iat_va] = key;

        // Patch IAT slot in GuestArena with synthetic stub VA so `mov reg, [iat]; call reg` resolves cleanly.
        const uint32_t stub_va = kIatStubBase + (stub_idx++) * 4u;
        iat_stub_to_iat_[stub_va] = imp.iat_va;
        if (arena_.in_bounds(imp.iat_va, 4)) {
            runtime::mem_w32(mem, imp.iat_va, stub_va);
        }

        auto bind = [&](std::function<void(runtime::GuestCtx&)> fn) {
            import_handlers_[imp.iat_va] = std::move(fn);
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
            bind_const(1, 0);
        } else if (fname == "CoCreateInstance") {
            // Return REGDB_E_CLASSNOTREG so DirectShow opening video skips cleanly to title screen.
            bind_const(5, 0x80040154u);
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
        } else if (fname == "timeBeginPeriod" || fname == "timeEndPeriod" || fname == "timeKillEvent") {
            bind_const(1, 0);
        } else if (fname == "timeSetEvent") {
            bind_const(5, 1);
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
                    const uint32_t clamped = std::min(ms, 4u);
                    if (clamped > 0) std::this_thread::sleep_for(std::chrono::milliseconds(clamped));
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
                if (va) {
                    heap_sizes_[va] = bytes;
                    if (flags & 0x08u) std::memset(arena_.ptr(va), 0, bytes);
                }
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
                    auto it = heap_sizes_.find(old_va);
                    if (it != heap_sizes_.end() && arena_.in_bounds(old_va, it->second)) {
                        std::memcpy(arena_.ptr(new_va), arena_.ptr(old_va), std::min(it->second, bytes));
                    }
                    heap_sizes_[new_va] = bytes;
                }
                ret_stdcall(ctx, 4, new_va);
            });
        } else if (fname == "HeapSize") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t va = read_arg(ctx, 2);
                auto it = heap_sizes_.find(va);
                ret_stdcall(ctx, 3, it != heap_sizes_.end() ? it->second : 0xffffffffu);
            });
        } else if (fname == "HeapFree") {
            bind_const(3, 1);
        } else if (fname == "LocalAlloc") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t flags = read_arg(ctx, 0);
                const uint32_t bytes = std::max(read_arg(ctx, 1), 1u);
                const uint32_t va = arena_.guest_heap_alloc(bytes, 16);
                if (va && (flags & 0x40u)) std::memset(arena_.ptr(va), 0, bytes);
                ret_stdcall(ctx, 2, va);
            });
        } else if (fname == "VirtualAlloc") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t bytes = std::max(read_arg(ctx, 1), 4096u);
                const uint32_t va = arena_.guest_heap_alloc(bytes, 4096);
                if (va) std::memset(arena_.ptr(va), 0, bytes);
                ret_stdcall(ctx, 4, va);
            });
        } else if (fname == "VirtualFree") {
            bind_const(3, 1);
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
            bind([this](runtime::GuestCtx& ctx) { ret_stdcall(ctx, 0, next_tls_slot_++); });
        } else if (fname == "TlsGetValue") {
            bind([this](runtime::GuestCtx& ctx) { ret_stdcall(ctx, 1, tls_values_[read_arg(ctx, 0)]); });
        } else if (fname == "TlsSetValue") {
            bind([this](runtime::GuestCtx& ctx) { tls_values_[read_arg(ctx, 0)] = read_arg(ctx, 1); ret_stdcall(ctx, 2, 1); });
        } else if (fname == "TlsFree") {
            bind([this](runtime::GuestCtx& ctx) { tls_values_.erase(read_arg(ctx, 0)); ret_stdcall(ctx, 1, 1); });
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
                    for (const auto& [va, name] : packs_stubs_) {
                        if (name == proc) { addr = va; break; }
                    }
                } else if (mod == kKernel32ModuleHandle) {
                    for (const auto& [va, name] : kernel32_dyn_stubs_) {
                        if (name == proc) { addr = va; break; }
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
        } else if (fname == "FlushFileBuffers" || fname == "SetEndOfFile") {
            bind_const(1, 1);
        } else if (fname == "GetPrivateProfileIntA") {
            bind([this](runtime::GuestCtx& ctx) {
                const std::string key = read_guest_str(read_arg(ctx, 1));
                uint32_t res = read_arg(ctx, 2);
                if (force_chinese_lang_ && key == "GAMELANG") res = 1;
                else if (key == "WINMODE") res = 1;
                else if (key == "SCREENW" || key == "RESOLUTION_W") res = 1280;
                else if (key == "SCREENH" || key == "RESOLUTION_H") res = 720;
                else if (key == "GAMEFPS") res = 60;
                else if (key == "HDFONTS") res = 1;
                else if (key == "HDASSETS") res = 1;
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
                if (vfs_.resolve(p).has_value()) {
                    ret_stdcall(ctx, 1, 0x80u);
                } else {
                    last_error_ = 2; // ERROR_FILE_NOT_FOUND
                    ret_stdcall(ctx, 1, 0xffffffffu);
                }
            });
        } else if (fname == "CreateDirectoryA") {
            bind([this](runtime::GuestCtx& ctx) {
                ensure_posix_dir(save_dir_);
                ret_stdcall(ctx, 2, 1);
            });
        } else if (fname == "CreateFileA") {
            bind([this](runtime::GuestCtx& ctx) {
                const std::string guest_path = read_guest_str(read_arg(ctx, 0));
                const uint32_t access = read_arg(ctx, 1);
                const bool want_write = (access & 0x40000000u) != 0;
                std::FILE* fp = nullptr;
                if (want_write) {
                    ensure_posix_dir(save_dir_);
                    const std::string fname_only = basename_only(runtime::Vfs::normalize_key(guest_path));
                    const std::string full = (!save_dir_.empty() && save_dir_.back() == '/')
                                                 ? (save_dir_ + fname_only)
                                                 : (save_dir_ + "/" + fname_only);
                    fp = std::fopen(full.c_str(), "wb+");
                } else if (const auto resolved = vfs_.resolve(guest_path)) {
                    fp = std::fopen(resolved->c_str(), "rb");
                }
                if (!fp) {
                    last_error_ = 2;
                    ret_stdcall(ctx, 7, 0xffffffffu);
                    return;
                }
                std::fseek(fp, 0, SEEK_END);
                const auto sz = static_cast<size_t>(std::ftell(fp));
                std::fseek(fp, 0, SEEK_SET);
                const uint32_t handle = next_file_handle_++;
                open_files_[handle] = OpenFileHandle{fp, sz, want_write};
                ret_stdcall(ctx, 7, handle);
            });
        } else if (fname == "GetFileSize") {
            bind([this](runtime::GuestCtx& ctx) {
                auto it = open_files_.find(read_arg(ctx, 0));
                ret_stdcall(ctx, 2, it != open_files_.end() ? static_cast<uint32_t>(it->second.size) : 0xffffffffu);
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
                    if (it->second.fp) std::fclose(it->second.fp);
                    open_files_.erase(it);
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
                const uint32_t src_va = read_arg(ctx, 2);
                int32_t src_len = static_cast<int32_t>(read_arg(ctx, 3));
                const uint32_t dst_va = read_arg(ctx, 4);
                const int32_t dst_cap = static_cast<int32_t>(read_arg(ctx, 5));
                if (src_len < 0) src_len = static_cast<int32_t>(read_guest_str(src_va).size()) + 1;
                if (dst_cap > 0 && arena_.in_bounds(dst_va, static_cast<size_t>(dst_cap) * 2u)) {
                    uint8_t* mem = arena_.ptr(runtime::GuestArena::kArenaBase);
                    const int32_t n = std::min(src_len, dst_cap);
                    for (int32_t i = 0; i < n; ++i) {
                        runtime::mem_w16(mem, dst_va + static_cast<uint32_t>(i) * 2u, runtime::mem_r8(mem, src_va + static_cast<uint32_t>(i)));
                    }
                    ret_stdcall(ctx, 6, static_cast<uint32_t>(n));
                } else {
                    ret_stdcall(ctx, 6, static_cast<uint32_t>(src_len));
                }
            });
        } else if (fname == "WideCharToMultiByte") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t src_va = read_arg(ctx, 2);
                int32_t src_len = static_cast<int32_t>(read_arg(ctx, 3));
                const uint32_t dst_va = read_arg(ctx, 4);
                const int32_t dst_cap = static_cast<int32_t>(read_arg(ctx, 5));
                if (src_len < 0) src_len = static_cast<int32_t>(read_guest_wstr(src_va).size()) + 1;
                if (dst_cap > 0 && arena_.in_bounds(dst_va, static_cast<size_t>(dst_cap))) {
                    uint8_t* mem = arena_.ptr(runtime::GuestArena::kArenaBase);
                    const int32_t n = std::min(src_len, dst_cap);
                    for (int32_t i = 0; i < n; ++i) {
                        const uint16_t wc = runtime::mem_r16(mem, src_va + static_cast<uint32_t>(i) * 2u);
                        runtime::mem_w8(mem, dst_va + static_cast<uint32_t>(i), static_cast<uint8_t>(wc & 0xffu));
                    }
                    ret_stdcall(ctx, 8, static_cast<uint32_t>(n));
                } else {
                    ret_stdcall(ctx, 8, static_cast<uint32_t>(src_len));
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
                   fname == "ClientToScreen" || fname == "ReleaseDC" || fname == "ValidateRect" || fname == "SetCursorPos") {
            bind_const(2, 1);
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
                    runtime::mem_w32(mem, r_va + 8, 1280);
                    runtime::mem_w32(mem, r_va + 12, 720);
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
                    runtime::mem_w32(mem, pt_va + 0, 640);
                    runtime::mem_w32(mem, pt_va + 4, 360);
                }
                ret_stdcall(ctx, 1, 1);
            });
        } else if (fname == "GetKeyState" || fname == "GetAsyncKeyState") {
            bind([this](runtime::GuestCtx& ctx) {
                const uint32_t vk = read_arg(ctx, 0) & 0xffu;
                ret_stdcall(ctx, 1, input_.key_down[vk] ? 0x8000u : 0u);
            });
        } else if (fname == "PeekMessageA") {
            bind([this](runtime::GuestCtx& ctx) {
                if (input_poll_cb_) input_poll_cb_(input_);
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
                ret_stdcall(ctx, 3, 0);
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
        } else if (fname == "joyGetPos" || fname == "joyGetPosEx") {
            bind_const(2, 165u); // JOYERR_UNPLUGGED (prefer DirectInput8 path)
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
    auto it = import_handlers_.find(iat_va);
    if (it != import_handlers_.end()) {
        it->second(ctx);
        return;
    }
    auto nit = import_names_.find(iat_va);
    unhandled_imports_.insert(nit != import_names_.end() ? nit->second : ("iat_" + std::to_string(iat_va)));
    ret_stdcall(ctx, 0, 0);
}

bool Win32Hle::dispatch_packs_stub(runtime::GuestCtx& ctx, uint32_t stub_va) {
    auto it = packs_stubs_.find(stub_va);
    if (it == packs_stubs_.end()) return false;
    const std::string& name = it->second;
    uint8_t* mem = arena_.ptr(runtime::GuestArena::kArenaBase);

    if (name == "ExecUnpack") {
        // cdecl: uint32_t ExecUnpack(void* src, void* dst, uint32_t src_size)
        const uint32_t src_va = read_arg(ctx, 0);
        const uint32_t dst_va = read_arg(ctx, 1);
        const uint32_t src_sz = read_arg(ctx, 2);
        std::vector<uint8_t> out;
        uint32_t res = 0;
        if (arena_.in_bounds(src_va, src_sz)) {
            res = packs::exec_unpack(arena_.ptr(src_va), src_sz, out);
            if (res > 0 && arena_.in_bounds(dst_va, res)) {
                std::memcpy(arena_.ptr(dst_va), out.data(), res);
            }
        }
        (void)runtime::pop32(&ctx, mem);
        ctx.eax = res;
        return true;
    }
    if (name == "BMPLoad") {
        // cdecl: int BMPLoad(const char* path, void* dst_rgb, void* dst_alpha, int mode)
        const std::string gpath = read_guest_str(read_arg(ctx, 0));
        const uint32_t rgb_va = read_arg(ctx, 1);
        const uint32_t alpha_va = read_arg(ctx, 2);
        uint32_t ok = 0;
        if (const auto resolved = vfs_.resolve(gpath)) {
            packs::ItiImage img;
            if (packs::bmp_load_iti(*resolved, img, false) || packs::bmp_load_iti(*resolved, img, true)) {
                if (rgb_va && arena_.in_bounds(rgb_va, img.rgb.size())) {
                    // Packs.dll outputs 24-bit BGR rows (Windows DIB convention).
                    uint8_t* dst = arena_.ptr(rgb_va);
                    for (size_t i = 0; i + 2 < img.rgb.size(); i += 3) {
                        dst[i + 0] = img.rgb[i + 2];
                        dst[i + 1] = img.rgb[i + 1];
                        dst[i + 2] = img.rgb[i + 0];
                    }
                }
                if (alpha_va && img.has_alpha && arena_.in_bounds(alpha_va, img.alpha_rgb.size())) {
                    std::memcpy(arena_.ptr(alpha_va), img.alpha_rgb.data(), img.alpha_rgb.size());
                }
                ok = 1;
            }
        }
        (void)runtime::pop32(&ctx, mem);
        ctx.eax = ok;
        return true;
    }
    if (trace_imports_) {
        std::printf("[Packs] %s(a0=0x%X a1=0x%X a2=0x%X a3=0x%X)\n",
                    name.c_str(), read_arg(ctx, 0), read_arg(ctx, 1), read_arg(ctx, 2), read_arg(ctx, 3));
    }
    (void)runtime::pop32(&ctx, mem);
    ctx.eax = 0;
    return true;
}

bool Win32Hle::dispatch_aux_com_stub(runtime::GuestCtx& ctx, uint32_t stub_va) {
    auto sit = aux_stub_map_.find(stub_va);
    if (sit == aux_stub_map_.end()) return false;
    const auto [kind, slot] = sit->second;
    if (kind == AuxComKind::IGalaxy) {
        // IGalaxy methods use MSVC __thiscall (ECX=this, stack holds explicit args only).
        switch (slot) {
            case 2: ret_stdcall(ctx, 3, 0); return true;  // Init(clientID, clientSecret, throwExceptions)
            case 16: ret_stdcall(ctx, 0, 0); return true; // ListenerRegistrar() -> NULL
            default: ret_stdcall(ctx, 0, 0); return true;
        }
    }
    const uint32_t this_va = read_arg(ctx, 0);
    auto oit = aux_objects_.find(this_va);
    if (oit == aux_objects_.end()) {
        ret_stdcall(ctx, 1, 0);
        return true;
    }
    uint8_t* mem = arena_.ptr(runtime::GuestArena::kArenaBase);

    if (kind == AuxComKind::IDirectInput8) {
        switch (slot) {
            case 1: case 2: ret_stdcall(ctx, 1, 1); return true;
            case 3: { // CreateDevice(this, rguid, lplpDev, pUnkOuter)
                const uint32_t out_va = read_arg(ctx, 2);
                const uint32_t dev_va = alloc_aux_com(AuxComKind::IDirectInputDevice8, 32);
                if (arena_.in_bounds(out_va, 4)) runtime::mem_w32(mem, out_va, dev_va);
                ret_stdcall(ctx, 4, 0);
                return true;
            }
            case 4: ret_stdcall(ctx, 5, 0); return true; // EnumDevices
            default: ret_stdcall(ctx, 1, 0); return true;
        }
    } else if (kind == AuxComKind::IDirectInputDevice8) {
        switch (slot) {
            case 1: case 2: case 7: case 8: case 25: ret_stdcall(ctx, 1, 0); return true; // AddRef/Release/Acquire/Unacquire/Poll
            case 6: ret_stdcall(ctx, 3, 0); return true; // SetProperty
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
            case 10: ret_stdcall(ctx, 5, 0); return true; // GetDeviceData
            case 11: ret_stdcall(ctx, 2, 0); return true; // SetDataFormat
            case 13: ret_stdcall(ctx, 3, 0); return true; // SetCooperativeLevel
            default: ret_stdcall(ctx, 1, 0); return true;
        }
    } else if (kind == AuxComKind::IDirectSound) {
        switch (slot) {
            case 1: case 2: ret_stdcall(ctx, 1, 1); return true;
            case 3: { // CreateSoundBuffer(this, pcDSBufferDesc, ppDSBuffer, pUnkOuter)
                const uint32_t desc_va = read_arg(ctx, 1);
                const uint32_t out_va = read_arg(ctx, 2);
                uint32_t bsz = 65536;
                if (arena_.in_bounds(desc_va, 12)) {
                    const uint32_t d = runtime::mem_r32(mem, desc_va + 8u);
                    if (d > 0 && d < 8u * 1024u * 1024u) bsz = d;
                }
                const uint32_t sb_va = alloc_aux_com(AuxComKind::IDirectSoundBuffer, 24);
                aux_objects_[sb_va].buf_size = bsz;
                aux_objects_[sb_va].buf_va = arena_.guest_heap_alloc(bsz, 16);
                if (arena_.in_bounds(out_va, 4)) runtime::mem_w32(mem, out_va, sb_va);
                ret_stdcall(ctx, 4, 0);
                return true;
            }
            case 6: ret_stdcall(ctx, 3, 0); return true; // SetCooperativeLevel
            default: ret_stdcall(ctx, 1, 0); return true;
        }
    } else if (kind == AuxComKind::IDirectSoundBuffer) {
        auto& obj = oit->second;
        switch (slot) {
            case 1: case 2: ret_stdcall(ctx, 1, 1); return true;
            case 4: { // GetCurrentPosition(this, pPlay, pWrite)
                const uint32_t p1 = read_arg(ctx, 1), p2 = read_arg(ctx, 2);
                if (arena_.in_bounds(p1, 4)) runtime::mem_w32(mem, p1, 0);
                if (arena_.in_bounds(p2, 4)) runtime::mem_w32(mem, p2, 0);
                ret_stdcall(ctx, 3, 0);
                return true;
            }
            case 9: { // GetStatus(this, pdwStatus)
                const uint32_t p = read_arg(ctx, 1);
                if (arena_.in_bounds(p, 4)) runtime::mem_w32(mem, p, obj.is_playing ? 1u : 0u);
                ret_stdcall(ctx, 2, 0);
                return true;
            }
            case 11: { // Lock(this, offset, bytes, pp1, pcb1, pp2, pcb2, flags)
                const uint32_t off = read_arg(ctx, 1);
                const uint32_t len = read_arg(ctx, 2);
                const uint32_t pp1 = read_arg(ctx, 3), pcb1 = read_arg(ctx, 4);
                const uint32_t pp2 = read_arg(ctx, 5), pcb2 = read_arg(ctx, 6);
                if (arena_.in_bounds(pp1, 4)) runtime::mem_w32(mem, pp1, obj.buf_va + (off % std::max(obj.buf_size, 1u)));
                if (arena_.in_bounds(pcb1, 4)) runtime::mem_w32(mem, pcb1, std::min(len, obj.buf_size));
                if (arena_.in_bounds(pp2, 4)) runtime::mem_w32(mem, pp2, 0);
                if (arena_.in_bounds(pcb2, 4)) runtime::mem_w32(mem, pcb2, 0);
                ret_stdcall(ctx, 8, 0);
                return true;
            }
            case 12: obj.is_playing = true; ret_stdcall(ctx, 4, 0); return true; // Play
            case 13: case 14: case 15: case 16: case 17: ret_stdcall(ctx, 2, 0); return true;
            case 18: obj.is_playing = false; ret_stdcall(ctx, 1, 0); return true; // Stop
            case 19: ret_stdcall(ctx, 5, 0); return true; // Unlock
            default: ret_stdcall(ctx, 1, 0); return true;
        }
    } else if (kind == AuxComKind::IMalloc) {
        switch (slot) {
            case 1: case 2: ret_stdcall(ctx, 1, 1); return true;
            case 5: ret_stdcall(ctx, 2, 0); return true; // Free
            default: ret_stdcall(ctx, 1, 0); return true;
        }
    } else if (kind == AuxComKind::IGalaxy) {
        // IGalaxy methods use MSVC __thiscall (ECX=this, stack has explicit args only).
        switch (slot) {
            case 2: ret_stdcall(ctx, 3, 0); return true;  // Init(clientID, clientSecret, throwExceptions)
            case 16: ret_stdcall(ctx, 0, 0); return true; // ListenerRegistrar() -> NULL
            default: ret_stdcall(ctx, 0, 0); return true;
        }
    }
    ret_stdcall(ctx, 1, 0);
    return true;
}

bool Win32Hle::dispatch_kernel32_dyn_stub(runtime::GuestCtx& ctx, uint32_t stub_va) {
    auto it = kernel32_dyn_stubs_.find(stub_va);
    if (it == kernel32_dyn_stubs_.end()) return false;
    const std::string& name = it->second;
    if (name == "EncodePointer" || name == "DecodePointer") {
        ret_stdcall(ctx, 1, read_arg(ctx, 0));
    } else if (name == "FlsAlloc") {
        ret_stdcall(ctx, 1, next_tls_slot_++);
    } else if (name == "FlsFree") {
        tls_values_.erase(read_arg(ctx, 0));
        ret_stdcall(ctx, 1, 1);
    } else if (name == "FlsGetValue") {
        ret_stdcall(ctx, 1, tls_values_[read_arg(ctx, 0)]);
    } else if (name == "FlsSetValue") {
        tls_values_[read_arg(ctx, 0)] = read_arg(ctx, 1);
        ret_stdcall(ctx, 2, 1);
    } else if (name == "IsProcessorFeaturePresent") {
        const uint32_t feat = read_arg(ctx, 0);
        ret_stdcall(ctx, 1, (feat == 6u || feat == 10u) ? 1u : 0u); // SSE / SSE2
    } else if (name == "InitializeCriticalSectionEx") {
        ret_stdcall(ctx, 3, 1);
    } else {
        ret_stdcall(ctx, 0, 0);
    }
    return true;
}

void Win32Hle::dispatch_indirect(runtime::GuestCtx& ctx, uint32_t target_va) {
    if (target_va >= kIatStubBase && target_va < kIatStubEnd) {
        auto it = iat_stub_to_iat_.find(target_va);
        if (it != iat_stub_to_iat_.end()) {
            dispatch_import(ctx, it->second);
            return;
        }
    }
    if (d3d9_.is_com_stub(target_va)) {
        d3d9_.dispatch_com_stub(ctx, target_va);
        return;
    }
    if (dispatch_packs_stub(ctx, target_va)) {
        return;
    }
    if (dispatch_kernel32_dyn_stub(ctx, target_va)) {
        return;
    }
    if (target_va >= kAuxComStubBase && target_va < kAuxComStubEnd && dispatch_aux_com_stub(ctx, target_va)) {
        return;
    }
    if (auto fn = lookup_function(target_va)) {
        fn(&ctx, arena_.ptr(runtime::GuestArena::kArenaBase), this);
        return;
    }
    missed_indirect_.insert(target_va);
    uint8_t* mem = arena_.ptr(runtime::GuestArena::kArenaBase);
    (void)runtime::pop32(&ctx, mem);
    ctx.eax = 0;
}

} // namespace zweinx::hle
