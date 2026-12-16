#include "hle/win32_hle.hpp"

#include "packs/packs.hpp"

#include <chrono>
#include <cstring>

namespace zweinx::hle {
namespace {

constexpr uint32_t kPacksModuleHandle = 0x10000000u;

uint32_t monotonic_ms() {
    using namespace std::chrono;
    return static_cast<uint32_t>(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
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
        if (!arena_.in_bounds(va + i, 1)) {
            break;
        }
        const char ch = static_cast<char>(*arena_.ptr(va + i));
        if (ch == '\0') {
            break;
        }
        s.push_back(ch);
    }
    return s;
}

void Win32Hle::ret_stdcall(runtime::GuestCtx& ctx, uint32_t arg_count, uint32_t retval) {
    uint8_t* mem = arena_.ptr(runtime::GuestArena::kArenaBase);
    (void)runtime::pop32(&ctx, mem);
    ctx.esp += arg_count * 4u;
    ctx.eax = retval;
}

void Win32Hle::bind_imports_from_arena() {
    import_handlers_.clear();
    import_names_.clear();

    for (const auto& imp : arena_.imports()) {
        const std::string key = imp.dll_name + "!" + (imp.by_ordinal ? ("#" + std::to_string(imp.ordinal)) : imp.func_name);
        import_names_[imp.iat_va] = key;

        if (imp.func_name == "Direct3DCreate9") {
            import_handlers_[imp.iat_va] = [this](runtime::GuestCtx& ctx) {
                const uint32_t sdk = read_arg(ctx, 0);
                ret_stdcall(ctx, 1, d3d9_.create_d3d9(sdk));
            };
        } else if (imp.func_name == "D3DXAssembleShader") {
            import_handlers_[imp.iat_va] = [this](runtime::GuestCtx& ctx) {
                const uint32_t src_va = read_arg(ctx, 0);
                const uint32_t src_len = read_arg(ctx, 1);
                const uint32_t out_shader_va = read_arg(ctx, 5);
                const char* src = arena_.in_bounds(src_va, src_len) ? reinterpret_cast<const char*>(arena_.ptr(src_va)) : nullptr;
                const uint32_t hr = d3d9_.assemble_shader(src, src_len, out_shader_va);
                ret_stdcall(ctx, 7, hr);
            };
        } else if (imp.func_name == "GetTickCount" || imp.func_name == "timeGetTime") {
            import_handlers_[imp.iat_va] = [this](runtime::GuestCtx& ctx) {
                ret_stdcall(ctx, 0, monotonic_ms());
            };
        } else if (imp.func_name == "timeBeginPeriod" || imp.func_name == "timeEndPeriod") {
            import_handlers_[imp.iat_va] = [this](runtime::GuestCtx& ctx) {
                ret_stdcall(ctx, 1, 0);
            };
        } else if (imp.func_name == "QueryPerformanceFrequency") {
            import_handlers_[imp.iat_va] = [this](runtime::GuestCtx& ctx) {
                const uint32_t dst = read_arg(ctx, 0);
                if (arena_.in_bounds(dst, 8)) {
                    runtime::mem_w64(arena_.ptr(runtime::GuestArena::kArenaBase), dst, 1000000ull);
                }
                ret_stdcall(ctx, 1, 1);
            };
        } else if (imp.func_name == "QueryPerformanceCounter") {
            import_handlers_[imp.iat_va] = [this](runtime::GuestCtx& ctx) {
                const uint32_t dst = read_arg(ctx, 0);
                if (arena_.in_bounds(dst, 8)) {
                    using namespace std::chrono;
                    const uint64_t us = static_cast<uint64_t>(duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count());
                    runtime::mem_w64(arena_.ptr(runtime::GuestArena::kArenaBase), dst, us);
                }
                ret_stdcall(ctx, 1, 1);
            };
        } else if (imp.func_name == "GetProcessHeap") {
            import_handlers_[imp.iat_va] = [this](runtime::GuestCtx& ctx) {
                ret_stdcall(ctx, 0, 0x00010000u);
            };
        } else if (imp.func_name == "HeapAlloc") {
            import_handlers_[imp.iat_va] = [this](runtime::GuestCtx& ctx) {
                const uint32_t flags = read_arg(ctx, 1);
                const uint32_t bytes = read_arg(ctx, 2);
                const uint32_t va = arena_.guest_heap_alloc(bytes, 16);
                if (va && (flags & 0x08u)) {
                    std::memset(arena_.ptr(va), 0, bytes);
                }
                ret_stdcall(ctx, 3, va);
            };
        } else if (imp.func_name == "HeapFree") {
            import_handlers_[imp.iat_va] = [this](runtime::GuestCtx& ctx) {
                ret_stdcall(ctx, 3, 1);
            };
        } else if (imp.func_name == "VirtualAlloc") {
            import_handlers_[imp.iat_va] = [this](runtime::GuestCtx& ctx) {
                const uint32_t bytes = read_arg(ctx, 1);
                const uint32_t va = arena_.guest_heap_alloc(bytes, 4096);
                ret_stdcall(ctx, 4, va);
            };
        } else if (imp.func_name == "VirtualFree") {
            import_handlers_[imp.iat_va] = [this](runtime::GuestCtx& ctx) {
                ret_stdcall(ctx, 3, 1);
            };
        } else if (imp.func_name == "LoadLibraryA") {
            import_handlers_[imp.iat_va] = [this](runtime::GuestCtx& ctx) {
                const std::string name = runtime::Vfs::normalize_key(read_guest_str(read_arg(ctx, 0)));
                if (name.find("packs.dll") != std::string::npos) {
                    ret_stdcall(ctx, 1, kPacksModuleHandle);
                } else {
                    // instinct.dll returns NULL cleanly (no-op on Switch).
                    ret_stdcall(ctx, 1, 0);
                }
            };
        } else if (imp.func_name == "GetProcAddress") {
            import_handlers_[imp.iat_va] = [this](runtime::GuestCtx& ctx) {
                const uint32_t mod = read_arg(ctx, 0);
                const std::string proc = read_guest_str(read_arg(ctx, 1));
                uint32_t addr = 0;
                if (mod == kPacksModuleHandle) {
                    for (const auto& [va, name] : packs_stubs_) {
                        if (name == proc) {
                            addr = va;
                            break;
                        }
                    }
                }
                ret_stdcall(ctx, 2, addr);
            };
        } else if (imp.func_name == "GetPrivateProfileIntA") {
            import_handlers_[imp.iat_va] = [this](runtime::GuestCtx& ctx) {
                const std::string key = read_guest_str(read_arg(ctx, 1));
                const uint32_t def_val = read_arg(ctx, 2);
                uint32_t res = def_val;
                if (force_chinese_lang_ && key == "GAMELANG") {
                    res = 1;
                } else if (cfg_loaded_) {
                    auto it = cached_cfg_.raw_values.find(key);
                    if (it != cached_cfg_.raw_values.end()) {
                        res = static_cast<uint32_t>(it->second);
                    }
                }
                ret_stdcall(ctx, 4, res);
            };
        } else if (imp.func_name == "CreateFileA") {
            import_handlers_[imp.iat_va] = [this](runtime::GuestCtx& ctx) {
                const std::string guest_path = read_guest_str(read_arg(ctx, 0));
                const auto resolved = vfs_.resolve(guest_path);
                if (!resolved) {
                    ret_stdcall(ctx, 7, 0xffffffffu);
                    return;
                }
                std::FILE* fp = std::fopen(resolved->c_str(), "rb");
                if (!fp) {
                    ret_stdcall(ctx, 7, 0xffffffffu);
                    return;
                }
                std::fseek(fp, 0, SEEK_END);
                const auto sz = static_cast<size_t>(std::ftell(fp));
                std::fseek(fp, 0, SEEK_SET);
                const uint32_t handle = next_file_handle_++;
                open_files_[handle] = OpenFileHandle{fp, sz};
                ret_stdcall(ctx, 7, handle);
            };
        } else if (imp.func_name == "GetFileSize") {
            import_handlers_[imp.iat_va] = [this](runtime::GuestCtx& ctx) {
                const uint32_t h = read_arg(ctx, 0);
                auto it = open_files_.find(h);
                ret_stdcall(ctx, 2, it != open_files_.end() ? static_cast<uint32_t>(it->second.size) : 0xffffffffu);
            };
        } else if (imp.func_name == "ReadFile") {
            import_handlers_[imp.iat_va] = [this](runtime::GuestCtx& ctx) {
                const uint32_t h = read_arg(ctx, 0);
                const uint32_t buf_va = read_arg(ctx, 1);
                const uint32_t to_read = read_arg(ctx, 2);
                const uint32_t out_read_va = read_arg(ctx, 3);
                auto it = open_files_.find(h);
                if (it == open_files_.end() || !arena_.in_bounds(buf_va, to_read)) {
                    ret_stdcall(ctx, 5, 0);
                    return;
                }
                const size_t n = std::fread(arena_.ptr(buf_va), 1, to_read, it->second.fp);
                if (arena_.in_bounds(out_read_va, 4)) {
                    runtime::mem_w32(arena_.ptr(runtime::GuestArena::kArenaBase), out_read_va, static_cast<uint32_t>(n));
                }
                ret_stdcall(ctx, 5, 1);
            };
        } else if (imp.func_name == "SetFilePointer") {
            import_handlers_[imp.iat_va] = [this](runtime::GuestCtx& ctx) {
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
            };
        } else if (imp.func_name == "CloseHandle") {
            import_handlers_[imp.iat_va] = [this](runtime::GuestCtx& ctx) {
                const uint32_t h = read_arg(ctx, 0);
                auto it = open_files_.find(h);
                if (it != open_files_.end()) {
                    if (it->second.fp) std::fclose(it->second.fp);
                    open_files_.erase(it);
                }
                ret_stdcall(ctx, 1, 1);
            };
        } else if (imp.func_name == "TlsAlloc") {
            import_handlers_[imp.iat_va] = [this](runtime::GuestCtx& ctx) {
                ret_stdcall(ctx, 0, next_tls_slot_++);
            };
        } else if (imp.func_name == "TlsGetValue") {
            import_handlers_[imp.iat_va] = [this](runtime::GuestCtx& ctx) {
                const uint32_t slot = read_arg(ctx, 0);
                ret_stdcall(ctx, 1, tls_values_[slot]);
            };
        } else if (imp.func_name == "TlsSetValue") {
            import_handlers_[imp.iat_va] = [this](runtime::GuestCtx& ctx) {
                const uint32_t slot = read_arg(ctx, 0);
                const uint32_t val = read_arg(ctx, 1);
                tls_values_[slot] = val;
                ret_stdcall(ctx, 2, 1);
            };
        } else if (imp.func_name == "GetACP") {
            import_handlers_[imp.iat_va] = [this](runtime::GuestCtx& ctx) {
                ret_stdcall(ctx, 0, force_chinese_lang_ ? 936u : 932u);
            };
        } else if (imp.dll_name == "steam_api.dll" || imp.dll_name == "Galaxy.dll") {
            import_handlers_[imp.iat_va] = [this](runtime::GuestCtx& ctx) {
                ret_stdcall(ctx, 0, 0);
            };
        }
    }
}

void Win32Hle::dispatch_import(runtime::GuestCtx& ctx, uint32_t iat_va) {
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
    if (it == packs_stubs_.end()) {
        return false;
    }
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

    (void)runtime::pop32(&ctx, mem);
    ctx.eax = 0;
    return true;
}

void Win32Hle::dispatch_indirect(runtime::GuestCtx& ctx, uint32_t target_va) {
    if (d3d9_.is_com_stub(target_va)) {
        d3d9_.dispatch_com_stub(ctx, target_va);
        return;
    }
    if (dispatch_packs_stub(ctx, target_va)) {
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
