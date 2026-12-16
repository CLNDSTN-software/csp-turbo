#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace csp_turbo {

class IndirectHookPool;

// Minimal, auditable, exact-prologue-checked x64 detour hook.
// Verifies expected machine bytes before patching so version drift fails safely.
// Supports transparent routing through a permanent IndirectHookPool for live hot-reload.
class InlineHookX64 {
public:
    using PreInstallFilterFn = bool(*)(void* target_addr, const char* label_hint) noexcept;
    using InstallTraceFn     = void(*)(void* target_addr, void* detour_addr, void* tramp_addr,
                                       const uint8_t* expected_bytes, size_t stolen_len,
                                       bool ok, const char* reason) noexcept;

    static void set_hot_reload_pool(IndirectHookPool* pool, uint32_t generation) noexcept;
    static void set_trace_callbacks(PreInstallFilterFn pre_filter, InstallTraceFn post_trace) noexcept;

    struct TrampolineSlabStats {
        uint32_t slabs_reserved   = 0u;
        uint32_t pages_committed  = 0u;
        uint32_t slots_allocated  = 0u;
        uint32_t bytes_used       = 0u;
    };
    // Batch-pack trampolines into contiguous 4 KiB W^X pages inside a single 64 KiB VA slab
    // (locks pages PAGE_EXECUTE_READ BEFORE patching any target function -> 0 NX race, ~97% less trampoline VA/RAM!)
    static void begin_trampoline_batch() noexcept;
    static void end_trampoline_batch() noexcept;
    static TrampolineSlabStats trampoline_slab_stats() noexcept;
    static bool write_prologue_atomic(void* target_addr, const uint8_t* bytes, size_t len) noexcept;

    bool install(
        void* target_addr,
        void* detour_addr,
        const uint8_t* expected_bytes,
        size_t stolen_len
    );
    // Variant for prologues containing a single 7-byte `48 8B 05 <disp32>` (`mov rax, [rip+disp32]`,
    // e.g. MSVC __security_cookie load) at `rip_mov_offset`. Relocates it to `mov rax, imm64; mov rax, [rax]`.
    bool install_reloc_rip_mov_rax(
        void* target_addr,
        void* detour_addr,
        const uint8_t* expected_bytes,
        size_t stolen_len,
        size_t rip_mov_offset
    );
    // Zero-race indirect install used by IndirectHookPool: sets *slot_target = trampoline BEFORE patching!
    bool install_indirect(
        void* target_addr,
        void* stub_addr,
        std::atomic<void*>* slot_target,
        const uint8_t* expected_bytes,
        size_t stolen_len
    );
    bool install_reloc_rip_mov_rax_indirect(
        void* target_addr,
        void* stub_addr,
        std::atomic<void*>* slot_target,
        const uint8_t* expected_bytes,
        size_t stolen_len,
        size_t rip_mov_offset
    );
    void uninstall();
    void* trampoline() const { return trampoline_; }
    bool active() const { return active_; }

private:
    void*    target_      = nullptr;
    void*    trampoline_  = nullptr;
    uint8_t  orig_bytes_[32]{};
    size_t   stolen_len_  = 0;
    bool     active_      = false;
    bool     via_pool_    = false;
};

// Verify SHA-256 of the running host executable (CLIPStudioPaint.exe) via Windows CNG (bcrypt.dll).
bool verify_current_exe_sha256(const char* expected_hex_lower);

} // namespace csp_turbo
