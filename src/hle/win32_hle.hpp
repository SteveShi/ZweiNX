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

struct InputSnapshot {
    float stick_x = 0.0f;
    float stick_y = 0.0f;
    uint32_t buttons = 0; // bit0=A/Confirm, bit1=B/Cancel, bit2=X, bit3=Y, bit4=Start, bit5=Select
    bool key_down[256]{};
    bool quit_requested = false;
};

class Win32Hle final : public runtime::HleDispatcher {
public:
    static constexpr uint32_t kPacksStubBase = 0x1FF80000u;
    static constexpr uint32_t kKernel32StubBase = 0x1FF88000u;
    static constexpr uint32_t kIatStubBase = 0x1FF90000u;
    static constexpr uint32_t kIatStubEnd = 0x1FFA0000u;
    static constexpr uint32_t kAuxComStubBase = 0x1FFA0000u;
    static constexpr uint32_t kAuxComStubEnd = 0x1FFE0000u;

    Win32Hle(runtime::GuestArena& arena, runtime::Vfs& vfs, D3D9Hle& d3d9);
    ~Win32Hle() override;

    void bind_imports_from_arena();
    void set_force_chinese_lang(bool enable) { force_chinese_lang_ = enable; }
    void set_save_dir(const std::string& dir) { save_dir_ = dir; }
    void set_max_present_frames(uint32_t max_frames) { max_present_frames_ = max_frames; }
    void set_virtual_frame_clock(bool enable) { virtual_frame_clock_ = enable; }
    void set_max_iat_calls(uint64_t max_iat) { max_iat_calls_ = max_iat; }
    void set_input_poll_callback(std::function<void(InputSnapshot&)> cb) { input_poll_cb_ = std::move(cb); }
    void set_trace_imports(bool enable) { trace_imports_ = enable; }

    void dispatch_import(runtime::GuestCtx& ctx, uint32_t iat_va) override;
    void dispatch_indirect(runtime::GuestCtx& ctx, uint32_t target_va) override;

    size_t bound_import_count() const { return import_handlers_.size(); }
    uint64_t import_call_count() const { return import_call_count_; }
    uint32_t wndproc_va() const { return wndproc_va_; }
    const std::set<uint32_t>& missed_indirect_targets() const { return missed_indirect_; }
    const std::set<std::string>& unhandled_imports() const { return unhandled_imports_; }

private:
    struct OpenFileHandle {
        std::FILE* fp = nullptr;
        size_t size = 0;
        bool writable = false;
    };

    enum class AuxComKind : uint8_t {
        IDirectInput8 = 1,
        IDirectInputDevice8 = 2,
        IDirectSound = 3,
        IDirectSoundBuffer = 4,
        IMalloc = 5,
        IGalaxy = 6,
    };

    struct AuxComObj {
        AuxComKind kind;
        uint32_t guest_va = 0;
        uint32_t buf_va = 0;
        uint32_t buf_size = 0;
        bool is_keyboard = false;
        bool is_mouse = false;
        bool is_playing = false;
    };

    uint32_t read_arg(const runtime::GuestCtx& ctx, uint32_t idx) const;
    std::string read_guest_str(uint32_t va) const;
    std::u16string read_guest_wstr(uint32_t va) const;
    uint32_t alloc_guest_cstr(const std::string& s);
    void invoke_wndproc(runtime::GuestCtx& ctx, uint32_t hwnd, uint32_t msg, uint32_t wparam, uint32_t lparam);
    void ret_stdcall(runtime::GuestCtx& ctx, uint32_t arg_count, uint32_t retval);

    uint32_t alloc_aux_com(AuxComKind kind, uint32_t vtable_slots);
    bool dispatch_packs_stub(runtime::GuestCtx& ctx, uint32_t stub_va);
    bool dispatch_kernel32_dyn_stub(runtime::GuestCtx& ctx, uint32_t stub_va);
    bool dispatch_aux_com_stub(runtime::GuestCtx& ctx, uint32_t stub_va);

    runtime::GuestArena& arena_;
    runtime::Vfs& vfs_;
    D3D9Hle& d3d9_;

    bool force_chinese_lang_ = true;
    bool trace_imports_ = false;
    bool virtual_frame_clock_ = false;
    uint32_t virtual_clock_ms_ = 1000;
    uint32_t max_present_frames_ = 0;
    uint64_t max_iat_calls_ = 0;
    std::string save_dir_ = "save";
    runtime::Zwei2Config cached_cfg_{};
    bool cfg_loaded_ = false;

    uint32_t last_error_ = 0;
    uint32_t wndproc_va_ = 0;
    uint32_t cmdline_va_ = 0;
    uint32_t env_a_va_ = 0;
    uint32_t env_w_va_ = 0;
    uint32_t next_file_handle_ = 0x1000;
    std::unordered_map<uint32_t, OpenFileHandle> open_files_;
    std::unordered_map<uint32_t, uint32_t> heap_sizes_;
    std::unordered_map<int32_t, uint32_t> window_longs_;
    uint32_t next_tls_slot_ = 1;
    std::unordered_map<uint32_t, uint32_t> tls_values_;
    uint64_t import_call_count_ = 0;

    InputSnapshot input_{};
    std::function<void(InputSnapshot&)> input_poll_cb_;

    uint32_t next_aux_stub_va_ = kAuxComStubBase;
    uint32_t galaxy_obj_va_ = 0;
    std::unordered_map<uint8_t, uint32_t> aux_vtables_;
    std::unordered_map<uint32_t, AuxComObj> aux_objects_;
    std::unordered_map<uint32_t, std::pair<AuxComKind, uint32_t>> aux_stub_map_;

    std::unordered_map<uint32_t, std::function<void(runtime::GuestCtx&)>> import_handlers_;
    std::unordered_map<uint32_t, std::string> import_names_;
    std::unordered_map<uint32_t, uint32_t> iat_stub_to_iat_;
    std::unordered_map<uint32_t, std::string> kernel32_dyn_stubs_;
    std::unordered_map<uint32_t, std::string> packs_stubs_;
    std::set<uint32_t> missed_indirect_;
    std::set<std::string> unhandled_imports_;
};

} // namespace zweinx::hle
