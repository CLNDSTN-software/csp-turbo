#include "hook_x64.hpp"
#include "hot_reload.hpp"

#include <cstdio>
#include <cstring>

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
    if (std::memcmp(cur, expected_bytes, stolen_len) != 0) {
        return false; // Target bytes do not match verified prologue; abort safely!
    }

    // Allocate W^X trampoline page: write while PAGE_READWRITE, then lock to PAGE_EXECUTE_READ
    // (never leaves persistent PAGE_EXECUTE_READWRITE pages in memory).
    uint8_t* tramp = reinterpret_cast<uint8_t*>(
        VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE)
    );
    if (!tramp) return false;

    std::memcpy(orig_bytes_, cur, stolen_len);
    std::memcpy(tramp, cur, stolen_len);
    write_abs_jmp14(tramp + stolen_len, reinterpret_cast<uint8_t*>(target_addr) + stolen_len);
    DWORD tramp_old = 0;
    if (!VirtualProtect(tramp, 64, PAGE_EXECUTE_READ, &tramp_old)) {
        VirtualFree(tramp, 0, MEM_RELEASE);
        return false;
    }
    FlushInstructionCache(GetCurrentProcess(), tramp, 64);

    // Zero-race guarantee: point slot_target at trampoline BEFORE patching target_addr -> stub_addr!
    if (slot_target) {
        slot_target->store(tramp, std::memory_order_release);
    }

    DWORD old_prot = 0;
    if (!VirtualProtect(target_addr, stolen_len, PAGE_EXECUTE_READWRITE, &old_prot)) {
        VirtualFree(tramp, 0, MEM_RELEASE);
        return false;
    }

    uint8_t patch[32];
    std::memset(patch, 0x90, stolen_len);
    write_abs_jmp14(patch, stub_addr);
    std::memcpy(target_addr, patch, stolen_len);

    DWORD dummy = 0;
    VirtualProtect(target_addr, stolen_len, old_prot, &dummy);
    FlushInstructionCache(GetCurrentProcess(), target_addr, stolen_len);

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
    if (std::memcmp(cur, expected_bytes, stolen_len) != 0) {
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

    // Allocate W^X trampoline page: write while PAGE_READWRITE, then lock to PAGE_EXECUTE_READ.
    uint8_t* tramp = reinterpret_cast<uint8_t*>(
        VirtualAlloc(nullptr, 96, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE)
    );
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
    DWORD tramp_old = 0;
    if (!VirtualProtect(tramp, 96, PAGE_EXECUTE_READ, &tramp_old)) {
        VirtualFree(tramp, 0, MEM_RELEASE);
        return false;
    }
    FlushInstructionCache(GetCurrentProcess(), tramp, 96);

    if (slot_target) {
        slot_target->store(tramp, std::memory_order_release);
    }

    DWORD old_prot = 0;
    if (!VirtualProtect(target_addr, stolen_len, PAGE_EXECUTE_READWRITE, &old_prot)) {
        VirtualFree(tramp, 0, MEM_RELEASE);
        return false;
    }

    uint8_t patch[32];
    std::memset(patch, 0x90, stolen_len);
    write_abs_jmp14(patch, stub_addr);
    std::memcpy(target_addr, patch, stolen_len);

    DWORD dummy = 0;
    VirtualProtect(target_addr, stolen_len, old_prot, &dummy);
    FlushInstructionCache(GetCurrentProcess(), target_addr, stolen_len);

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
        std::memcpy(target_, orig_bytes_, stolen_len_);
        DWORD dummy = 0;
        VirtualProtect(target_, stolen_len_, old_prot, &dummy);
        FlushInstructionCache(GetCurrentProcess(), target_, stolen_len_);
    }
    if (trampoline_) {
        VirtualFree(trampoline_, 0, MEM_RELEASE);
        trampoline_ = nullptr;
    }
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
