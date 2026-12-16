#include "hook_x64.hpp"
#include "hot_reload.hpp"
#include "crash_shield.hpp"

#include <cstdio>
#include <cstring>
#include <intrin.h>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <bcrypt.h>

#pragma comment(lib, "bcrypt.lib")

namespace csp_turbo {

static IndirectHookPool*                  g_hook_router_pool = nullptr;
static uint32_t                           g_hook_router_gen  = 0;
static InlineHookX64::PreInstallFilterFn  g_hook_pre_filter  = nullptr;
static InlineHookX64::InstallTraceFn      g_hook_post_trace  = nullptr;

void InlineHookX64::set_hot_reload_pool(IndirectHookPool* pool, uint32_t generation) noexcept {
    g_hook_router_pool = pool;
    g_hook_router_gen  = generation;
}

void InlineHookX64::set_trace_callbacks(PreInstallFilterFn pre_filter, InstallTraceFn post_trace) noexcept {
    g_hook_pre_filter = pre_filter;
    g_hook_post_trace = post_trace;
}

static bool prologue_matches_seh(const uint8_t* cur, const uint8_t* expected, size_t len) noexcept {
    if (!cur || !expected || len == 0u || len > 32u) return false;
    __try {
        return std::memcmp(cur, expected, len) == 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static bool write_prologue_atomic_impl(void* target_addr, const uint8_t* bytes, size_t len) noexcept {
    if (!target_addr || !bytes || len == 0u || len > 32u) return false;
    const uintptr_t addr = reinterpret_cast<uintptr_t>(target_addr);
    const size_t align_off = addr & 15u;
    if (align_off + len <= 16u) {
        auto* aligned_ptr = reinterpret_cast<volatile int64_t*>(addr & ~uintptr_t(15u));
        for (int attempt = 0; attempt < 8; ++attempt) {
            alignas(16) int64_t cur16[2]{};
            alignas(16) int64_t nxt16[2]{};
            std::memcpy(cur16, const_cast<const int64_t*>(aligned_ptr), 16u);
            std::memcpy(nxt16, cur16, 16u);
            std::memcpy(reinterpret_cast<uint8_t*>(nxt16) + align_off, bytes, len);
            if (_InterlockedCompareExchange128(aligned_ptr, nxt16[1], nxt16[0], cur16) != 0) {
                return true;
            }
        }
        return false;
    }
    if (align_off == 0u && len > 16u) {
        std::memcpy(static_cast<uint8_t*>(target_addr) + 16u, bytes + 16u, len - 16u);
        MemoryBarrier();
        auto* aligned_ptr = reinterpret_cast<volatile int64_t*>(target_addr);
        for (int attempt = 0; attempt < 8; ++attempt) {
            alignas(16) int64_t cur16[2]{};
            alignas(16) int64_t nxt16[2]{};
            std::memcpy(cur16, const_cast<const int64_t*>(aligned_ptr), 16u);
            std::memcpy(nxt16, bytes, 16u);
            if (_InterlockedCompareExchange128(aligned_ptr, nxt16[1], nxt16[0], cur16) != 0) {
                return true;
            }
        }
        return false;
    }
    if ((addr & 7u) == 0u && len > 8u) {
        std::memcpy(static_cast<uint8_t*>(target_addr) + 8u, bytes + 8u, len - 8u);
        MemoryBarrier();
        int64_t head8 = 0;
        std::memcpy(&head8, bytes, 8u);
        InterlockedExchange64(reinterpret_cast<volatile int64_t*>(target_addr), head8);
        return true;
    }
    std::memcpy(target_addr, bytes, len);
    return true;
}

static void write_abs_jmp14(uint8_t* dst, void* target) {
    // FF 25 00 00 00 00 <8-byte abs addr>  (jmp qword ptr [rip+0])
    dst[0] = 0xFF;
    dst[1] = 0x25;
    dst[2] = 0x00;
    dst[3] = 0x00;
    dst[4] = 0x00;
    dst[5] = 0x00;
    uint64_t addr = reinterpret_cast<uint64_t>(target);
    std::memcpy(dst + 6, &addr, 8);
}

// ============================================================================
// Strict W^X Packed Trampoline Slab Allocator
// Packs ~170 hook trampolines into ~4 contiguous 4 KiB PAGE_EXECUTE_READ pages
// inside a single 64 KiB VA reservation instead of ~170 separate 64 KiB VirtualAllocs
// (~10.9 MB fragmented VA -> 64 KiB VA, ~680 KiB committed -> ~16 KiB committed).
// Zero NX race window: inside a batch, pages stay PAGE_READWRITE while trampolines are
// written and target functions remain UNPATCHED until end_trampoline_batch() locks all
// dirty pages PAGE_EXECUTE_READ first, then patches all targets! Outside a batch, each
// new trampoline starts on a fresh uncommitted 4 KiB page so already-running RX pages
// are never downgraded back to RW.
// ============================================================================
namespace {

struct PendingTargetPatch {
    void*               target_addr = nullptr;
    void*               stub_addr   = nullptr;
    std::atomic<void*>* slot_target = nullptr;
    uint8_t*            tramp       = nullptr;
    size_t              stolen_len  = 0;
};

class TrampolineSlabAllocator {
public:
    static constexpr size_t kSlabBytes = 65536u; // 16 x 4 KiB pages per OS VA granularity block
    static constexpr size_t kPageBytes = 4096u;

    struct Slab {
        uint8_t* base            = nullptr;
        size_t   pages_committed = 0u;
        size_t   cursor          = 0u; // byte offset inside slab
    };

    void begin_batch() noexcept {
        AcquireSRWLockExclusive(&lock_);
        ++batch_depth_;
        ReleaseSRWLockExclusive(&lock_);
    }

    uint8_t* alloc_writable_slot(size_t bytes, bool& out_in_batch) noexcept {
        const size_t aligned = (bytes + 15u) & ~size_t(15u);
        AcquireSRWLockExclusive(&lock_);
        out_in_batch = (batch_depth_ > 0u);
        uint8_t* slot = alloc_locked(aligned, out_in_batch);
        ReleaseSRWLockExclusive(&lock_);
        return slot;
    }

    void lock_single_slot_rx(uint8_t* slot) noexcept {
        if (!slot) return;
        uint8_t* page_base = reinterpret_cast<uint8_t*>(reinterpret_cast<uintptr_t>(slot) & ~uintptr_t(kPageBytes - 1u));
        DWORD old_p = 0;
        VirtualProtect(page_base, kPageBytes, PAGE_EXECUTE_READ, &old_p);
        FlushInstructionCache(GetCurrentProcess(), page_base, kPageBytes);
    }

    void queue_batch_patch(const PendingTargetPatch& p) noexcept {
        AcquireSRWLockExclusive(&lock_);
        try {
            pending_patches_.push_back(p);
        } catch (...) {
        }
        ReleaseSRWLockExclusive(&lock_);
    }

    void end_batch() noexcept {
        std::vector<uint8_t*> dirty_pages;
        std::vector<PendingTargetPatch> patches;
        AcquireSRWLockExclusive(&lock_);
        if (batch_depth_ > 0u) --batch_depth_;
        if (batch_depth_ == 0u) {
            dirty_pages.swap(dirty_batch_pages_);
            patches.swap(pending_patches_);
            // Seal the current page so any future non-batched install starts on a fresh page
            // and never downgrades this PAGE_EXECUTE_READ page back to PAGE_READWRITE!
            if (!slabs_.empty()) {
                Slab& cur = slabs_.back();
                cur.cursor = (cur.cursor + (kPageBytes - 1u)) & ~size_t(kPageBytes - 1u);
            }
        }
        ReleaseSRWLockExclusive(&lock_);

        // Phase 1: Lock every newly written trampoline page PAGE_EXECUTE_READ BEFORE patching any target!
        for (uint8_t* pg : dirty_pages) {
            DWORD old_p = 0;
            VirtualProtect(pg, kPageBytes, PAGE_EXECUTE_READ, &old_p);
            FlushInstructionCache(GetCurrentProcess(), pg, kPageBytes);
        }

        // Phase 2: Point each indirect slot at its now-RX trampoline, then patch target -> stub atomically!
        for (const auto& p : patches) {
            if (!p.target_addr || !p.stub_addr || !p.tramp || p.stolen_len < 14 || p.stolen_len > 32) continue;
            if (p.slot_target) {
                p.slot_target->store(p.tramp, std::memory_order_release);
            }
            DWORD old_prot = 0;
            if (VirtualProtect(p.target_addr, p.stolen_len, PAGE_EXECUTE_READWRITE, &old_prot)) {
                uint8_t patch[32];
                std::memset(patch, 0x90, p.stolen_len);
                write_abs_jmp14(patch, p.stub_addr);
                write_prologue_atomic_impl(p.target_addr, patch, p.stolen_len);
                DWORD dummy = 0;
                VirtualProtect(p.target_addr, p.stolen_len, old_prot, &dummy);
                FlushInstructionCache(GetCurrentProcess(), p.target_addr, p.stolen_len);
            } else {
                CrashShieldRegistry::get().record_fault(
                    ShieldEngine::UiInput, GetLastError(),
                    reinterpret_cast<uintptr_t>(p.target_addr), "hook_end_batch_vp");
            }
        }
    }

    bool owns(const void* p) const noexcept {
        if (!p) return false;
        const auto addr = reinterpret_cast<uintptr_t>(p);
        AcquireSRWLockShared(&lock_);
        bool found = false;
        for (const auto& s : slabs_) {
            const auto b = reinterpret_cast<uintptr_t>(s.base);
            if (addr >= b && addr < b + kSlabBytes) {
                found = true;
                break;
            }
        }
        ReleaseSRWLockShared(&lock_);
        return found;
    }

    InlineHookX64::TrampolineSlabStats stats() const noexcept {
        InlineHookX64::TrampolineSlabStats st{};
        AcquireSRWLockShared(&lock_);
        st.slabs_reserved  = static_cast<uint32_t>(slabs_.size());
        st.pages_committed = total_pages_committed_;
        st.slots_allocated = total_slots_allocated_;
        st.bytes_used      = total_bytes_used_;
        ReleaseSRWLockShared(&lock_);
        return st;
    }

private:
    uint8_t* alloc_locked(size_t aligned, bool in_batch) noexcept {
        if (aligned == 0u || aligned > kPageBytes) return nullptr;
        auto ensure_slab = [&]() -> Slab* {
            if (!slabs_.empty()) {
                Slab& cur = slabs_.back();
                size_t pos = in_batch ? cur.cursor : ((cur.cursor + (kPageBytes - 1u)) & ~size_t(kPageBytes - 1u));
                // Keep every trampoline strictly inside a single 4 KiB page!
                if ((pos / kPageBytes) != ((pos + aligned - 1u) / kPageBytes)) {
                    pos = (pos + (kPageBytes - 1u)) & ~size_t(kPageBytes - 1u);
                }
                if (pos + aligned <= kSlabBytes) {
                    cur.cursor = pos;
                    return &cur;
                }
            }
            uint8_t* base = reinterpret_cast<uint8_t*>(VirtualAlloc(nullptr, kSlabBytes, MEM_RESERVE, PAGE_NOACCESS));
            if (!base) return nullptr;
            try {
                slabs_.push_back(Slab{ base, 0u, 0u });
            } catch (...) {
                VirtualFree(base, 0, MEM_RELEASE);
                return nullptr;
            }
            return &slabs_.back();
        };

        Slab* s = ensure_slab();
        if (!s) return nullptr;
        const size_t page_idx = s->cursor / kPageBytes;
        uint8_t* page_ptr = s->base + page_idx * kPageBytes;
        if (page_idx >= s->pages_committed) {
            if (!VirtualAlloc(page_ptr, kPageBytes, MEM_COMMIT, PAGE_READWRITE)) {
                return nullptr;
            }
            s->pages_committed = page_idx + 1u;
            ++total_pages_committed_;
            if (in_batch) {
                try {
                    dirty_batch_pages_.push_back(page_ptr);
                } catch (...) {
                }
            }
        }
        uint8_t* out = s->base + s->cursor;
        s->cursor += aligned;
        if (!in_batch) {
            // Advance past this page immediately so future calls never write to an RX page!
            s->cursor = (page_idx + 1u) * kPageBytes;
        }
        ++total_slots_allocated_;
        total_bytes_used_ += static_cast<uint32_t>(aligned);
        return out;
    }

    mutable SRWLOCK                  lock_ = SRWLOCK_INIT;
    std::vector<Slab>                slabs_;
    std::vector<uint8_t*>            dirty_batch_pages_;
    std::vector<PendingTargetPatch>  pending_patches_;
    uint32_t                         batch_depth_           = 0u;
    uint32_t                         total_pages_committed_ = 0u;
    uint32_t                         total_slots_allocated_ = 0u;
    uint32_t                         total_bytes_used_      = 0u;
};

static TrampolineSlabAllocator g_tramp_slab;

} // namespace

void InlineHookX64::begin_trampoline_batch() noexcept {
    g_tramp_slab.begin_batch();
}

void InlineHookX64::end_trampoline_batch() noexcept {
    g_tramp_slab.end_batch();
}

InlineHookX64::TrampolineSlabStats InlineHookX64::trampoline_slab_stats() noexcept {
    return g_tramp_slab.stats();
}

bool InlineHookX64::write_prologue_atomic(void* target_addr, const uint8_t* bytes, size_t len) noexcept {
    return write_prologue_atomic_impl(target_addr, bytes, len);
}

bool InlineHookX64::install_indirect(
    void* target_addr,
    void* stub_addr,
    std::atomic<void*>* slot_target,
    const uint8_t* expected_bytes,
    size_t stolen_len
) {
    if (active_ || !target_addr || !stub_addr || !expected_bytes) return false;
    if (stolen_len < 14 || stolen_len > sizeof(orig_bytes_)) return false;

    const auto* cur = reinterpret_cast<const uint8_t*>(target_addr);
    if (!prologue_matches_seh(cur, expected_bytes, stolen_len)) {
        return false; // Target bytes do not match verified prologue; abort safely!
    }

    // Allocate W^X trampoline slot from packed 64 KiB slab (write while PAGE_READWRITE, lock PAGE_EXECUTE_READ).
    bool in_batch = false;
    uint8_t* tramp = g_tramp_slab.alloc_writable_slot(64u, in_batch);
    if (!tramp) return false;

    std::memcpy(orig_bytes_, cur, stolen_len);
    std::memcpy(tramp, cur, stolen_len);
    write_abs_jmp14(tramp + stolen_len, reinterpret_cast<uint8_t*>(target_addr) + stolen_len);

    if (in_batch) {
        // Defer RX lock + target patch to end_trampoline_batch() so all 166+ trampolines pack into ~4 W^X pages!
        g_tramp_slab.queue_batch_patch(PendingTargetPatch{ target_addr, stub_addr, slot_target, tramp, stolen_len });
    } else {
        g_tramp_slab.lock_single_slot_rx(tramp);
        if (slot_target) {
            slot_target->store(tramp, std::memory_order_release);
        }
        DWORD old_prot = 0;
        if (!VirtualProtect(target_addr, stolen_len, PAGE_EXECUTE_READWRITE, &old_prot)) {
            return false;
        }
        uint8_t patch[32];
        std::memset(patch, 0x90, stolen_len);
        write_abs_jmp14(patch, stub_addr);
        write_prologue_atomic_impl(target_addr, patch, stolen_len);
        DWORD dummy = 0;
        VirtualProtect(target_addr, stolen_len, old_prot, &dummy);
        FlushInstructionCache(GetCurrentProcess(), target_addr, stolen_len);
    }

    target_     = target_addr;
    trampoline_ = tramp;
    stolen_len_ = stolen_len;
    active_     = true;
    via_pool_   = false;
    return true;
}

bool InlineHookX64::install(
    void* target_addr,
    void* detour_addr,
    const uint8_t* expected_bytes,
    size_t stolen_len
) {
    if (g_hook_pre_filter && !g_hook_pre_filter(target_addr, nullptr)) {
        return false;
    }
    if (g_hook_router_pool) {
        void* tramp = nullptr;
        if (!g_hook_router_pool->register_or_swap_inline(
                target_addr, detour_addr, expected_bytes, stolen_len,
                false, 0, g_hook_router_gen, &tramp)) {
            if (g_hook_post_trace) {
                g_hook_post_trace(target_addr, detour_addr, nullptr, expected_bytes, stolen_len, false, "pool_prologue_mismatch");
            }
            return false;
        }
        target_     = target_addr;
        trampoline_ = tramp;
        stolen_len_ = stolen_len;
        active_     = true;
        via_pool_   = true;
        if (g_hook_post_trace) {
            g_hook_post_trace(target_addr, detour_addr, tramp, expected_bytes, stolen_len, true, "ok_pool");
        }
        return true;
    }
    const bool ok = install_indirect(target_addr, detour_addr, nullptr, expected_bytes, stolen_len);
    if (g_hook_post_trace) {
        g_hook_post_trace(target_addr, detour_addr, ok ? trampoline_ : nullptr, expected_bytes, stolen_len, ok,
                          ok ? "ok_direct" : "direct_prologue_mismatch");
    }
    return ok;
}

bool InlineHookX64::install_reloc_rip_mov_rax_indirect(
    void* target_addr,
    void* stub_addr,
    std::atomic<void*>* slot_target,
    const uint8_t* expected_bytes,
    size_t stolen_len,
    size_t rip_mov_offset
) {
    if (active_ || !target_addr || !stub_addr || !expected_bytes) return false;
    if (stolen_len < 14 || stolen_len > sizeof(orig_bytes_)) return false;
    if (rip_mov_offset + 7 > stolen_len) return false;

    const auto* cur = reinterpret_cast<const uint8_t*>(target_addr);
    if (!prologue_matches_seh(cur, expected_bytes, stolen_len)) {
        return false;
    }
    // Verify opcode is strictly 48 8B 05 <disp32> (mov rax, [rip + disp32])
    // OR 48 8D 05 <disp32> (lea rax, [rip + disp32])!
    const bool is_mov_rip = (cur[rip_mov_offset] == 0x48 && cur[rip_mov_offset + 1] == 0x8B && cur[rip_mov_offset + 2] == 0x05);
    const bool is_lea_rip = (cur[rip_mov_offset] == 0x48 && cur[rip_mov_offset + 1] == 0x8D && cur[rip_mov_offset + 2] == 0x05);
    if (!is_mov_rip && !is_lea_rip) {
        return false;
    }

    int32_t disp32 = 0;
    std::memcpy(&disp32, cur + rip_mov_offset + 3, 4);
    const uint64_t abs_mem = reinterpret_cast<uintptr_t>(target_addr) + rip_mov_offset + 7 + static_cast<int64_t>(disp32);

    // Allocate W^X trampoline slot from packed 64 KiB slab.
    bool in_batch = false;
    uint8_t* tramp = g_tramp_slab.alloc_writable_slot(96u, in_batch);
    if (!tramp) return false;

    std::memcpy(orig_bytes_, cur, stolen_len);

    size_t out = 0;
    if (rip_mov_offset > 0) {
        std::memcpy(tramp + out, cur, rip_mov_offset);
        out += rip_mov_offset;
    }
    // Emit: mov rax, imm64 (48 B8 <8B>); for mov [rip], also emit mov rax, [rax] (48 8B 00) -> exact flags & regs match!
    tramp[out++] = 0x48;
    tramp[out++] = 0xB8;
    std::memcpy(tramp + out, &abs_mem, 8);
    out += 8;
    if (is_mov_rip) {
        tramp[out++] = 0x48;
        tramp[out++] = 0x8B;
        tramp[out++] = 0x00;
    }

    const size_t tail_off = rip_mov_offset + 7;
    if (tail_off < stolen_len) {
        std::memcpy(tramp + out, cur + tail_off, stolen_len - tail_off);
        out += (stolen_len - tail_off);
    }
    write_abs_jmp14(tramp + out, reinterpret_cast<uint8_t*>(target_addr) + stolen_len);

    if (in_batch) {
        g_tramp_slab.queue_batch_patch(PendingTargetPatch{ target_addr, stub_addr, slot_target, tramp, stolen_len });
    } else {
        g_tramp_slab.lock_single_slot_rx(tramp);
        if (slot_target) {
            slot_target->store(tramp, std::memory_order_release);
        }
        DWORD old_prot = 0;
        if (!VirtualProtect(target_addr, stolen_len, PAGE_EXECUTE_READWRITE, &old_prot)) {
            return false;
        }
        uint8_t patch[32];
        std::memset(patch, 0x90, stolen_len);
        write_abs_jmp14(patch, stub_addr);
        write_prologue_atomic_impl(target_addr, patch, stolen_len);
        DWORD dummy = 0;
        VirtualProtect(target_addr, stolen_len, old_prot, &dummy);
        FlushInstructionCache(GetCurrentProcess(), target_addr, stolen_len);
    }

    target_     = target_addr;
    trampoline_ = tramp;
    stolen_len_ = stolen_len;
    active_     = true;
    via_pool_   = false;
    return true;
}

bool InlineHookX64::install_reloc_rip_mov_rax(
    void* target_addr,
    void* detour_addr,
    const uint8_t* expected_bytes,
    size_t stolen_len,
    size_t rip_mov_offset
) {
    if (g_hook_pre_filter && !g_hook_pre_filter(target_addr, nullptr)) {
        return false;
    }
    if (g_hook_router_pool) {
        void* tramp = nullptr;
        if (!g_hook_router_pool->register_or_swap_inline(
                target_addr, detour_addr, expected_bytes, stolen_len,
                true, rip_mov_offset, g_hook_router_gen, &tramp)) {
            if (g_hook_post_trace) {
                g_hook_post_trace(target_addr, detour_addr, nullptr, expected_bytes, stolen_len, false, "pool_rip_reloc_mismatch");
            }
            return false;
        }
        target_     = target_addr;
        trampoline_ = tramp;
        stolen_len_ = stolen_len;
        active_     = true;
        via_pool_   = true;
        if (g_hook_post_trace) {
            g_hook_post_trace(target_addr, detour_addr, tramp, expected_bytes, stolen_len, true, "ok_pool_rip");
        }
        return true;
    }
    const bool ok = install_reloc_rip_mov_rax_indirect(target_addr, detour_addr, nullptr, expected_bytes, stolen_len, rip_mov_offset);
    if (g_hook_post_trace) {
        g_hook_post_trace(target_addr, detour_addr, ok ? trampoline_ : nullptr, expected_bytes, stolen_len, ok,
                          ok ? "ok_direct_rip" : "direct_rip_reloc_mismatch");
    }
    return ok;
}

void InlineHookX64::uninstall() {
    if (!active_ || !target_) return;
    if (via_pool_) {
        if (g_hook_router_pool) {
            g_hook_router_pool->cancel_pending_inline(target_);
        }
        active_ = false;
        return;
    }
    DWORD old_prot = 0;
    if (VirtualProtect(target_, stolen_len_, PAGE_EXECUTE_READWRITE, &old_prot)) {
        write_prologue_atomic_impl(target_, orig_bytes_, stolen_len_);
        DWORD dummy = 0;
        VirtualProtect(target_, stolen_len_, old_prot, &dummy);
        FlushInstructionCache(GetCurrentProcess(), target_, stolen_len_);
    }
    trampoline_ = nullptr;
    active_ = false;
}

bool verify_current_exe_sha256(const char* expected_hex_lower) {
    wchar_t exe_path[MAX_PATH]{};
    DWORD n = GetModuleFileNameW(nullptr, exe_path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return false;

    HANDLE hFile = CreateFileW(exe_path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return false;

    BCRYPT_ALG_HANDLE hAlg = nullptr;
    BCRYPT_HASH_HANDLE hHash = nullptr;
    bool ok = false;

    if (BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0) {
        DWORD obj_len = 0, cb = 0;
        if (BCryptGetProperty(hAlg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&obj_len), sizeof(obj_len), &cb, 0) == 0) {
            auto* hash_obj = new uint8_t[obj_len];
            if (BCryptCreateHash(hAlg, &hHash, hash_obj, obj_len, nullptr, 0, 0) == 0) {
                uint8_t buf[65536];
                DWORD read_bytes = 0;
                bool read_ok = true;
                while (ReadFile(hFile, buf, sizeof(buf), &read_bytes, nullptr) && read_bytes > 0) {
                    if (BCryptHashData(hHash, buf, read_bytes, 0) != 0) {
                        read_ok = false;
                        break;
                    }
                }
                uint8_t digest[32]{};
                if (read_ok && BCryptFinishHash(hHash, digest, sizeof(digest), 0) == 0) {
                    char hex[65]{};
                    for (int i = 0; i < 32; ++i) {
                        std::snprintf(hex + i * 2, 3, "%02x", digest[i]);
                    }
                    ok = (std::strcmp(hex, expected_hex_lower) == 0);
                }
                BCryptDestroyHash(hHash);
            }
            delete[] hash_obj;
        }
        BCryptCloseAlgorithmProvider(hAlg, 0);
    }

    CloseHandle(hFile);
    return ok;
}

} // namespace csp_turbo
