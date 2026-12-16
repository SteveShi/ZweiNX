#pragma once

#include "hle/d3d9_hle.hpp"
#include "runtime/guest_arena.hpp"
#include "runtime/guest_cpu.hpp"
#include "runtime/vfs.hpp"

#include <cstdint>
#include <cstdio>
#include <functional>
#include <set>
#include <string>
#include <unordered_map>

namespace zweinx::hle {

class Win32Hle final : public runtime::HleDispatcher {
public:
    static constexpr uint32_t kPacksStubBase = 0x07F80000u;

    Win32Hle(runtime::GuestArena& arena, runtime::Vfs& vfs, D3D9Hle& d3d9);
    ~Win32Hle() override;

    void bind_imports_from_arena();
    void set_force_chinese_lang(bool enable) { force_chinese_lang_ = enable; }

    void dispatch_import(runtime::GuestCtx& ctx, uint32_t iat_va) override;
    void dispatch_indirect(runtime::GuestCtx& ctx, uint32_t target_va) override;

    size_t bound_import_count() const { return import_handlers_.size(); }
    const std::set<uint32_t>& missed_indirect_targets() const { return missed_indirect_; }
    const std::set<std::string>& unhandled_imports() const { return unhandled_imports_; }

private:
    struct OpenFileHandle {
        std::FILE* fp = nullptr;
        size_t size = 0;
    };

    uint32_t read_arg(const runtime::GuestCtx& ctx, uint32_t idx) const;
    std::string read_guest_str(uint32_t va) const;
    void ret_stdcall(runtime::GuestCtx& ctx, uint32_t arg_count, uint32_t retval);

    bool dispatch_packs_stub(runtime::GuestCtx& ctx, uint32_t stub_va);

    runtime::GuestArena& arena_;
    runtime::Vfs& vfs_;
    D3D9Hle& d3d9_;

    bool force_chinese_lang_ = true;
    runtime::Zwei2Config cached_cfg_{};
    bool cfg_loaded_ = false;

    uint32_t next_file_handle_ = 0x1000;
    std::unordered_map<uint32_t, OpenFileHandle> open_files_;
    uint32_t next_tls_slot_ = 1;
    std::unordered_map<uint32_t, uint32_t> tls_values_;

    std::unordered_map<uint32_t, std::function<void(runtime::GuestCtx&)>> import_handlers_;
    std::unordered_map<uint32_t, std::string> import_names_;
    std::unordered_map<uint32_t, std::string> packs_stubs_;
    std::set<uint32_t> missed_indirect_;
    std::set<std::string> unhandled_imports_;
};

} // namespace zweinx::hle
