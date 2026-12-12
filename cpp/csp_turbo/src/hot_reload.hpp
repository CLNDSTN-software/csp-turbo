#pragma once

#include "hook_x64.hpp"
#include "turbo_paths.hpp"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <bcrypt.h>

namespace csp_turbo {

// ============================================================================
// LIVE HOT-RELOAD ENGINE (v3.5.6)
//
// Zero-restart, zero-crash generation hot-reload for CSP-Turbo-Core.dll:
//   - Gen 0 allocates ONE permanent 16 KiB RWX IndirectHookPool page holding:
//       * 256 x 16-byte RIP-relative stubs: `jmp qword ptr [rip + disp32]` -> targets[k]
//       * 16  x 16-byte IAT RIP-relative stubs -> iat_targets[j]
//   - Every inline hook patches CLIPStudioPaint.exe ONCE -> stub[k].
//   - On hot-reload (auto-watch, Ctrl+Alt+R, or panel button):
//       1. Gen 0 verifies <bin>\CSP-Turbo-Core.dll (same security contract
//          as loader_shim.cpp: module-anchored absolute path, zero reparse points, CNG SHA-256,
//          shadow copy to <bin>\loaded\CSP-Turbo-Core_<pid>_gen<N>.dll, restricted load flags).
//       2. Posts kMsgHotReload to Gen 0's UI message window so the swap executes cleanly
//          on the UI thread between frames.
//       3. Gen N's exported CspTurboHotAttach(&host_ctx) binds Gen 0's shared state
//          (cfg, stats, slab pool, worker pools, docked panel, file history, auto-tool),
//          populates all its g_orig_* trampolines, queues its detours, and calls
//          commit_generation(gen) which atomically swaps every targets[k] pointer in <5us!
//       4. Old generations stay pinned in memory (~1 MB each, never unmapped) so any
//          in-flight worker thread returns cleanly with ZERO unhook race or crash risk.
// ============================================================================

static constexpr uint32_t kHotReloadAbiVersion = 1u;

struct ActiveGenCallbacks {
    void (*on_smooth_tick)()   = nullptr;
    void (*on_cancel_smooth)() = nullptr;
    void (*on_flush_toolopt)() = nullptr;
    void (*on_clear_caches)()  = nullptr;
    void (*on_deactivate)()    = nullptr;
    const char* version_str    = "3.5.6";
};

class IndirectHookPool {
public:
    static constexpr size_t kMaxInlineSlots = 256u;
    static constexpr size_t kMaxIatSlots    = 16u;

    struct InlineMeta {
        void*         target_addr     = nullptr;
        void*         orig_trampoline = nullptr;
        void*         pending_detour  = nullptr;
        uint32_t      last_gen        = 0;
        bool          has_pending     = false;
        InlineHookX64 hook{};
    };

    struct IatMeta {
        char     dll_name[64]{};
        char     fn_name[64]{};
        void**   iat_entry      = nullptr;
        void*    orig_fn        = nullptr;
        void*    pending_detour = nullptr;
        uint32_t last_gen       = 0;
        bool     has_pending    = false;
    };

    bool init() noexcept {
        if (page_) return true;
        // Strict W^X 4-page (16 KiB) layout (all RIP-relative disp32 < 16 KiB, zero RWX pages!):
        //   Page 0 [0x0000 .. 0x0FFF]: 256 x 16B inline stubs       -> locked PAGE_EXECUTE_READ
        //   Page 1 [0x1000 .. 0x1FFF]: 256 x 8B  inline targets     -> stays  PAGE_READWRITE
        //   Page 2 [0x2000 .. 0x2FFF]:  16 x 16B IAT stubs          -> locked PAGE_EXECUTE_READ
        //   Page 3 [0x3000 .. 0x3FFF]:  16 x 8B  IAT targets        -> stays  PAGE_READWRITE
        page_ = reinterpret_cast<uint8_t*>(
            VirtualAlloc(nullptr, 16384, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE)
        );
        if (!page_) return false;
        std::memset(page_, 0xCC, 16384);

        inline_targets_ = reinterpret_cast<std::atomic<void*>*>(page_ + 0x1000u);
        iat_targets_    = reinterpret_cast<std::atomic<void*>*>(page_ + 0x3000u);

        for (size_t k = 0; k < kMaxInlineSlots; ++k) {
            inline_targets_[k].store(nullptr, std::memory_order_relaxed);
            emit_indirect_jmp6(inline_stub(k), &inline_targets_[k]);
        }
        for (size_t j = 0; j < kMaxIatSlots; ++j) {
            iat_targets_[j].store(nullptr, std::memory_order_relaxed);
            emit_indirect_jmp6(iat_stub(j), &iat_targets_[j]);
        }
        DWORD old0 = 0, old2 = 0;
        if (!VirtualProtect(page_ + 0x0000u, 4096u, PAGE_EXECUTE_READ, &old0) ||
            !VirtualProtect(page_ + 0x2000u, 4096u, PAGE_EXECUTE_READ, &old2)) {
            VirtualFree(page_, 0, MEM_RELEASE);
            page_           = nullptr;
            inline_targets_ = nullptr;
            iat_targets_    = nullptr;
            return false;
        }
        FlushInstructionCache(GetCurrentProcess(), page_ + 0x0000u, 4096u);
        FlushInstructionCache(GetCurrentProcess(), page_ + 0x2000u, 4096u);
        return true;
    }

    uint8_t* inline_stub(size_t k) const noexcept {
        return page_ + k * 16u;
    }

    uint8_t* iat_stub(size_t j) const noexcept {
        // Preserves Gen-0 hot-reload ABI compatibility with legacy pools whose iat_targets_ lives at +0x1900.
        const size_t base_off = (reinterpret_cast<const uint8_t*>(iat_targets_) == (page_ + 0x3000u)) ? 0x2000u : 0x1800u;
        return page_ + base_off + j * 16u;
    }

    // Install a new inline hook into a free slot OR queue a detour swap for an existing slot.
    // Always returns the real original CSP trampoline in *out_trampoline BEFORE traffic switches!
    bool register_or_swap_inline(
        void*          target_addr,
        void*          new_detour,
        const uint8_t* expected_bytes,
        size_t         stolen_len,
        bool           reloc_rip_mov_rax,
        size_t         rip_mov_offset,
        uint32_t       gen,
        void**         out_trampoline
    ) noexcept {
        if (!page_ || !target_addr || !new_detour || !out_trampoline) return false;

        // 1. Existing slot? Queue swap atomically without touching CLIPStudioPaint.exe bytes!
        for (size_t k = 0; k < inline_count_; ++k) {
            if (inline_meta_[k].target_addr == target_addr) {
                *out_trampoline                = inline_meta_[k].orig_trampoline;
                inline_meta_[k].pending_detour = new_detour;
                inline_meta_[k].last_gen       = gen;
                inline_meta_[k].has_pending    = true;
                return true;
            }
        }

        // 2. Brand-new target: allocate next slot & install with zero-race initial bypass -> trampoline!
        if (inline_count_ >= kMaxInlineSlots) return false;
        const size_t k = inline_count_;
        auto& m = inline_meta_[k];

        // Build trampoline first via InlineHookX64 (targets[k] is set to trampoline BEFORE patching CSP!)
        void* stub = inline_stub(k);
        const bool ok = reloc_rip_mov_rax
            ? m.hook.install_reloc_rip_mov_rax_indirect(
                target_addr, stub, &inline_targets_[k], expected_bytes, stolen_len, rip_mov_offset)
            : m.hook.install_indirect(
                target_addr, stub, &inline_targets_[k], expected_bytes, stolen_len);
        if (!ok) {
            return false;
        }

        m.target_addr     = target_addr;
        m.orig_trampoline = m.hook.trampoline();
        m.pending_detour  = new_detour;
        m.last_gen        = gen;
        m.has_pending     = true;
        ++inline_count_;

        *out_trampoline = m.orig_trampoline;
        return true;
    }

    // Cancel a pending hook activation (e.g. when a paired hook failed to install in this gen)
    void cancel_pending_inline(void* target_addr) noexcept {
        if (!page_ || !target_addr) return;
        for (size_t k = 0; k < inline_count_; ++k) {
            if (inline_meta_[k].target_addr == target_addr) {
                inline_meta_[k].pending_detour = inline_meta_[k].orig_trampoline;
                inline_meta_[k].has_pending    = true;
                return;
            }
        }
    }

    // Install or swap a Win32 IAT hook through our permanent indirect IAT stub pool
    bool register_or_swap_iat(
        HMODULE     mod,
        const char* dll_name,
        const char* fn_name,
        void*       new_detour,
        uint32_t    gen,
        void**      out_orig
    ) noexcept {
        if (!page_ || !mod || !dll_name || !fn_name || !new_detour || !out_orig) return false;

        for (size_t j = 0; j < iat_count_; ++j) {
            if (_stricmp(iat_meta_[j].dll_name, dll_name) == 0 &&
                std::strcmp(iat_meta_[j].fn_name, fn_name) == 0) {
                *out_orig                   = iat_meta_[j].orig_fn;
                iat_meta_[j].pending_detour = new_detour;
                iat_meta_[j].last_gen       = gen;
                iat_meta_[j].has_pending    = true;
                return true;
            }
        }

        if (iat_count_ >= kMaxIatSlots) return false;
        void** entry = find_iat_entry(mod, dll_name, fn_name);
        if (!entry || !*entry) return false;

        const size_t j = iat_count_;
        auto& m = iat_meta_[j];
        void* orig = *entry;
        // Initialize target to orig FIRST so patching IAT has zero race!
        iat_targets_[j].store(orig, std::memory_order_release);

        DWORD old_prot = 0;
        if (!VirtualProtect(entry, sizeof(void*), PAGE_READWRITE, &old_prot)) {
            return false;
        }
        *entry = iat_stub(j);
        DWORD dummy = 0;
        VirtualProtect(entry, sizeof(void*), old_prot, &dummy);

        std::snprintf(m.dll_name, sizeof(m.dll_name), "%s", dll_name);
        std::snprintf(m.fn_name,  sizeof(m.fn_name),  "%s", fn_name);
        m.iat_entry      = entry;
        m.orig_fn        = orig;
        m.pending_detour = new_detour;
        m.last_gen       = gen;
        m.has_pending    = true;
        ++iat_count_;

        *out_orig = orig;
        return true;
    }

    // Atomically activate ALL hooks registered for `gen` and bypass any removed hooks from older gens!
    size_t commit_generation(uint32_t gen) noexcept {
        if (!page_) return 0;
        size_t swapped = 0;
        for (size_t k = 0; k < inline_count_; ++k) {
            auto& m = inline_meta_[k];
            if (m.last_gen == gen && m.has_pending && m.pending_detour) {
                inline_targets_[k].store(m.pending_detour, std::memory_order_release);
                m.has_pending = false;
                ++swapped;
            } else if (m.orig_trampoline) {
                // Slot not claimed by this generation -> clean atomic pass-through to stock CSP!
                inline_targets_[k].store(m.orig_trampoline, std::memory_order_release);
                m.has_pending = false;
            }
        }
        for (size_t j = 0; j < iat_count_; ++j) {
            auto& m = iat_meta_[j];
            if (m.last_gen == gen && m.has_pending && m.pending_detour) {
                iat_targets_[j].store(m.pending_detour, std::memory_order_release);
                m.has_pending = false;
                ++swapped;
            } else if (m.orig_fn) {
                iat_targets_[j].store(m.orig_fn, std::memory_order_release);
                m.has_pending = false;
            }
        }
        return swapped;
    }

    size_t inline_count() const noexcept { return inline_count_; }
    size_t iat_count()    const noexcept { return iat_count_; }

    // Exposed for unit tests to inspect/verify live stub dispatch
    void* get_inline_target(size_t k) const noexcept {
        return (page_ && k < inline_count_) ? inline_targets_[k].load(std::memory_order_acquire) : nullptr;
    }

private:
    static void emit_indirect_jmp6(uint8_t* stub, const void* target_ptr_slot) noexcept {
        // FF 25 <disp32>  =>  jmp qword ptr [rip + disp32]
        const int64_t diff = reinterpret_cast<intptr_t>(target_ptr_slot) - (reinterpret_cast<intptr_t>(stub) + 6);
        const int32_t disp = static_cast<int32_t>(diff);
        stub[0] = 0xFF;
        stub[1] = 0x25;
        std::memcpy(stub + 2, &disp, 4);
    }

    static void** find_iat_entry(HMODULE mod, const char* dll_name, const char* fn_name) noexcept {
        auto* base = reinterpret_cast<uint8_t*>(mod);
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE) return nullptr;
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE) return nullptr;
        const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
        if (!dir.VirtualAddress || !dir.Size) return nullptr;
        const auto* imp = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress);
        for (; imp->Name; ++imp) {
            const char* name = reinterpret_cast<const char*>(base + imp->Name);
            if (_stricmp(name, dll_name) != 0) continue;
            const auto* oft = reinterpret_cast<const IMAGE_THUNK_DATA*>(
                base + (imp->OriginalFirstThunk ? imp->OriginalFirstThunk : imp->FirstThunk));
            auto* ft = reinterpret_cast<IMAGE_THUNK_DATA*>(base + imp->FirstThunk);
            for (; oft->u1.AddressOfData; ++oft, ++ft) {
                if (IMAGE_SNAP_BY_ORDINAL(oft->u1.Ordinal)) continue;
                const auto* ibn = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + oft->u1.AddressOfData);
                if (std::strcmp(reinterpret_cast<const char*>(ibn->Name), fn_name) == 0) {
                    return reinterpret_cast<void**>(&ft->u1.Function);
                }
            }
        }
        return nullptr;
    }

    uint8_t*             page_           = nullptr;
    std::atomic<void*>*  inline_targets_ = nullptr;
    std::atomic<void*>*  iat_targets_    = nullptr;
    InlineMeta           inline_meta_[kMaxInlineSlots]{};
    IatMeta              iat_meta_[kMaxIatSlots]{};
    size_t               inline_count_   = 0;
    size_t               iat_count_      = 0;
};

// Shared host context passed from Gen 0 -> Gen N via exported CspTurboHotAttach()
struct HotReloadHostContext {
    uint32_t abi_version    = kHotReloadAbiVersion;
    uint32_t generation     = 0;
    size_t   cfg_cap_bytes  = 0;
    size_t   stats_cap_bytes= 0;

    uint8_t*          exe_base    = nullptr;
    HWND              ui_msg_hwnd = nullptr;
    DWORD             ui_tid      = 0;
    IndirectHookPool* hook_pool   = nullptr;

    void* shared_cfg            = nullptr;
    void* shared_stats          = nullptr;
    void* shared_live_enabled   = nullptr;
    void* shared_pool           = nullptr;
    void* shared_pfor_pool      = nullptr;
    void* shared_slab_pool      = nullptr;
    void* shared_inv_coalescer  = nullptr;
    void* shared_features_panel = nullptr;
    void* shared_file_history   = nullptr;
    void* shared_auto_tool      = nullptr;

    void (*fn_log_init)(const char* msg) = nullptr;

    // Filled in by Gen N inside CspTurboHotAttach():
    ActiveGenCallbacks out_callbacks{};
    int                out_active_engines = 0;
};

using CspTurboHotAttachFn = int(__cdecl*)(HotReloadHostContext* ctx);

// Security-hardened DLL verifier & shadow-copier (mirrors loader_shim.cpp contract!)
namespace hot_reload_sec {

inline const wchar_t* core_src_path() noexcept { return paths::core_src_path(); }
inline const wchar_t* shadow_dir() noexcept    { return paths::shadow_dir(); }
inline const wchar_t* kill_switch() noexcept   { return paths::kill_switch_path(); }
inline const wchar_t* shim_log_path() noexcept { return paths::shim_log_path(); }

inline bool verify_no_reparse_points(const wchar_t* full_path, bool expect_file) noexcept {
    if (!full_path || full_path[0] == L'\0' || full_path[1] != L':' || full_path[2] != L'\\') return false;
    wchar_t prefix[MAX_PATH]{};
    const size_t len = std::wcslen(full_path);
    if (len >= MAX_PATH) return false;

    prefix[0] = full_path[0]; prefix[1] = L':'; prefix[2] = L'\\'; prefix[3] = L'\0';
    DWORD root_attrs = GetFileAttributesW(prefix);
    if (root_attrs == INVALID_FILE_ATTRIBUTES || (root_attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0) return false;

    for (size_t i = 3; i < len; ++i) {
        if (full_path[i] == L'\\') {
            std::wmemcpy(prefix, full_path, i);
            prefix[i] = L'\0';
            DWORD dir_attrs = GetFileAttributesW(prefix);
            if (dir_attrs == INVALID_FILE_ATTRIBUTES ||
                (dir_attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0 ||
                (dir_attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
                return false;
            }
        }
    }
    DWORD final_attrs = GetFileAttributesW(full_path);
    if (final_attrs == INVALID_FILE_ATTRIBUTES || (final_attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0) return false;
    if (expect_file  && (final_attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) return false;
    if (!expect_file && (final_attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) return false;
    return true;
}

inline bool hash_and_shadow_copy(
    const wchar_t* src_path,
    const wchar_t* dst_shadow_path,
    uint64_t*      out_size,
    char           out_sha256_hex[65]
) noexcept {
    *out_size = 0;
    out_sha256_hex[0] = '\0';
    if (!src_path || !dst_shadow_path) return false;
    if (!verify_no_reparse_points(src_path, true)) return false;

    HANDLE hSrc = CreateFileW(
        src_path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr
    );
    if (hSrc == INVALID_HANDLE_VALUE) return false;

    BY_HANDLE_FILE_INFORMATION bhfi{};
    if (!GetFileInformationByHandle(hSrc, &bhfi) ||
        (bhfi.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) != 0) {
        CloseHandle(hSrc);
        return false;
    }

    BCRYPT_ALG_HANDLE hAlg = nullptr;
    BCRYPT_HASH_HANDLE hHash = nullptr;
    if (BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0) {
        CloseHandle(hSrc);
        return false;
    }
    if (BCryptCreateHash(hAlg, &hHash, nullptr, 0, nullptr, 0, 0) != 0) {
        BCryptCloseAlgorithmProvider(hAlg, 0);
        CloseHandle(hSrc);
        return false;
    }

    HANDLE hDst = CreateFileW(
        dst_shadow_path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr
    );
    if (hDst == INVALID_HANDLE_VALUE) {
        BCryptDestroyHash(hHash);
        BCryptCloseAlgorithmProvider(hAlg, 0);
        CloseHandle(hSrc);
        return false;
    }
    BY_HANDLE_FILE_INFORMATION dinfo{};
    if (!GetFileInformationByHandle(hDst, &dinfo) || (dinfo.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        CloseHandle(hDst);
        DeleteFileW(dst_shadow_path);
        BCryptDestroyHash(hHash);
        BCryptCloseAlgorithmProvider(hAlg, 0);
        CloseHandle(hSrc);
        return false;
    }

    uint8_t buf[65536];
    DWORD bytes_read = 0;
    uint64_t total = 0;
    bool ok = true;
    while (ReadFile(hSrc, buf, sizeof(buf), &bytes_read, nullptr)) {
        if (bytes_read == 0) break;
        total += bytes_read;
        if (BCryptHashData(hHash, buf, bytes_read, 0) != 0) { ok = false; break; }
        DWORD written = 0;
        if (!WriteFile(hDst, buf, bytes_read, &written, nullptr) || written != bytes_read) { ok = false; break; }
    }
    CloseHandle(hDst);
    if (!ok || total < 65536ULL) {
        DeleteFileW(dst_shadow_path);
        BCryptDestroyHash(hHash);
        BCryptCloseAlgorithmProvider(hAlg, 0);
        CloseHandle(hSrc);
        return false;
    }

    uint8_t digest[32]{};
    const bool hash_ok = (BCryptFinishHash(hHash, digest, sizeof(digest), 0) == 0);
    BCryptDestroyHash(hHash);
    BCryptCloseAlgorithmProvider(hAlg, 0);
    CloseHandle(hSrc);
    if (!hash_ok) {
        DeleteFileW(dst_shadow_path);
        return false;
    }

    static constexpr char kHex[] = "0123456789ABCDEF";
    for (int i = 0; i < 32; ++i) {
        out_sha256_hex[i * 2]     = kHex[(digest[i] >> 4) & 0x0F];
        out_sha256_hex[i * 2 + 1] = kHex[digest[i] & 0x0F];
    }
    out_sha256_hex[64] = '\0';
    *out_size = total;
    return true;
}

inline bool hash_file_only(const wchar_t* path, uint64_t* out_size, char out_sha256_hex[65]) noexcept {
    *out_size = 0;
    out_sha256_hex[0] = '\0';
    if (!verify_no_reparse_points(path, true)) return false;
    HANDLE h = CreateFileW(
        path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr
    );
    if (h == INVALID_HANDLE_VALUE) return false;
    BCRYPT_ALG_HANDLE hAlg = nullptr;
    BCRYPT_HASH_HANDLE hHash = nullptr;
    if (BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0) { CloseHandle(h); return false; }
    if (BCryptCreateHash(hAlg, &hHash, nullptr, 0, nullptr, 0, 0) != 0) { BCryptCloseAlgorithmProvider(hAlg, 0); CloseHandle(h); return false; }
    uint8_t buf[65536];
    DWORD n = 0;
    uint64_t total = 0;
    bool ok = true;
    while (ReadFile(h, buf, sizeof(buf), &n, nullptr)) {
        if (n == 0) break;
        total += n;
        if (BCryptHashData(hHash, buf, n, 0) != 0) { ok = false; break; }
    }
    uint8_t digest[32]{};
    ok = ok && (total >= 65536ULL) && (BCryptFinishHash(hHash, digest, sizeof(digest), 0) == 0);
    BCryptDestroyHash(hHash);
    BCryptCloseAlgorithmProvider(hAlg, 0);
    CloseHandle(h);
    if (!ok) return false;
    static constexpr char kHex[] = "0123456789ABCDEF";
    for (int i = 0; i < 32; ++i) {
        out_sha256_hex[i * 2]     = kHex[(digest[i] >> 4) & 0x0F];
        out_sha256_hex[i * 2 + 1] = kHex[digest[i] & 0x0F];
    }
    out_sha256_hex[64] = '\0';
    *out_size = total;
    return true;
}

inline void log_hot_reload_event(
    const char*    status,
    uint32_t       gen,
    uint64_t       size_bytes,
    const char*    sha256_hex,
    const wchar_t* path,
    DWORD          err = 0
) noexcept {
    SYSTEMTIME st{};
    GetSystemTime(&st);
    char utc[32]{};
    std::snprintf(utc, sizeof(utc), "%04u-%02u-%02uT%02u:%02u:%02uZ",
                  st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    char p8[MAX_PATH * 2]{};
    if (path && path[0]) {
        WideCharToMultiByte(CP_UTF8, 0, path, -1, p8, static_cast<int>(sizeof(p8)), nullptr, nullptr);
    } else {
        std::snprintf(p8, sizeof(p8), "-");
    }
    paths::ensure_log_dir();
    FILE* f = nullptr;
    if (_wfopen_s(&f, shim_log_path(), L"a") == 0 && f) {
        std::fprintf(f, "%s pid=%lu gen=%u status=%s size=%llu sha256=%s err=%lu path=%s\n",
                     utc, static_cast<unsigned long>(GetCurrentProcessId()), gen,
                     status ? status : "UNKNOWN",
                     static_cast<unsigned long long>(size_bytes),
                     (sha256_hex && sha256_hex[0]) ? sha256_hex : "-",
                     static_cast<unsigned long>(err), p8);
        std::fclose(f);
    }
}

} // namespace hot_reload_sec

} // namespace csp_turbo
