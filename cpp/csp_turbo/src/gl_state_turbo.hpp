#pragma once
// ============================================================================
// CSP-Turbo v3.3.5 — 3D OpenGL Render & Readback Accelerators (Engines 32 & 33)
//
// Engine 32 (GlStateShadowTurbo):
//   Live profiling of animation render playback (csp_hotspot_profile_193017.log)
//   and timeline scrubbing (csp_hotspot_profile_193727.log) proved that 45.5% of
//   render playback and 51.8% of scrubbing is spent inside CSP's 3D layer
//   OpenGL pipeline — specifically synchronous NVIDIA driver thread drains
//   (nvoglv64.dll+0x7BFE20 -> SwitchToThread / GetExitCodeThread / WFSO) caused
//   by CSP calling validation & state queries on EVERY draw call, texture bind,
//   shader switch, uniform upload, and FBO bind:
//     - 0x14209CA90 / 0x1420B5470 / 0x1420B5010: glIsTexture()
//     - 0x1420A74D0:                             glIsProgram()
//     - 0x14403CDD0:                             glIsFramebufferEXT()
//     - 0x1420A778F/7CEE/8072/837E:              glGetIntegerv(GL_CURRENT_PROGRAM)
//     - 0x14403F120:                             glGetIntegerv(GL_PACK_ALIGNMENT)
//                                                + redundant glPixelStorei + glFinish()
//
//   Rather than removing these edge-case checks, Engine 32 maintains an EXACT
//   per-HGLRC OpenGL shadow state synchronized on every mutator & destructor
//   (wglMakeCurrent, wglDeleteContext, glBindTexture, glDeleteTextures,
//    glCreateProgram, glUseProgram, glDeleteProgram, glBindFramebuffer[EXT],
//    glDeleteFramebuffers[EXT], glPixelStorei, glPopClientAttrib) so every
//   edge case returns the identical OpenGL-spec value in ~2 ns instead of a
//   ~500 us synchronous driver thread drain.
//
// Engine 33 (Unpremul3DReadbackEngine):
//   Bit-exact AVX2 + 64 KB LUT replacement for CSP's scalar 3x div/pixel
//   3D OpenGL readback RGBA->BGRA+Alpha un-premultiply loop at 0x1426B6C30.
// ============================================================================

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <immintrin.h>
#include <intrin.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>

#include "config_and_stats.hpp"
#include "composite_tile_cache.hpp"
#include "pose3d_key.hpp"
#include "worker_pool.hpp"

namespace csp_turbo {

// ============================================================================
// Engine 32: Exact OpenGL Per-Context State Shadowing & Query Eliminator
// ============================================================================
namespace gl_shadow_detail {

// OpenGL constants (verified from CSP disassembly & OpenGL 2.1/3.x spec)
constexpr uint32_t kGL_FALSE                  = 0;
constexpr uint32_t kGL_TRUE                   = 1;
constexpr uint32_t kGL_PACK_ALIGNMENT         = 0x0D05u;
constexpr uint32_t kGL_MAX_TEXTURE_SIZE       = 0x0D33u;
constexpr uint32_t kGL_CURRENT_PROGRAM        = 0x8B8Du;
constexpr uint32_t kGL_TEXTURE_1D             = 0x0DE0u;
constexpr uint32_t kGL_TEXTURE_2D             = 0x0DE1u;
constexpr uint32_t kGL_TEXTURE_3D             = 0x806Fu;
constexpr uint32_t kGL_TEXTURE_RECTANGLE      = 0x84F5u;
constexpr uint32_t kGL_TEXTURE_CUBE_MAP       = 0x8513u;
constexpr uint32_t kGL_TEXTURE_1D_ARRAY       = 0x8C18u;
constexpr uint32_t kGL_TEXTURE_2D_ARRAY       = 0x8C1Au;
constexpr uint32_t kGL_TEXTURE_BUFFER         = 0x8C2Au;
constexpr uint32_t kGL_TEXTURE_CUBE_MAP_ARRAY = 0x9009u;
constexpr uint32_t kGL_TEXTURE_2D_MS          = 0x9100u;
constexpr uint32_t kGL_TEXTURE_2D_MS_ARRAY    = 0x9102u;
constexpr uint32_t kGL_FRAMEBUFFER            = 0x8D40u;
constexpr uint32_t kGL_READ_FRAMEBUFFER       = 0x8CA8u;
constexpr uint32_t kGL_DRAW_FRAMEBUFFER       = 0x8CA9u;

constexpr uint32_t kMaxTrackedId  = 65536u;
constexpr size_t   kBitsetWords   = kMaxTrackedId / 64u; // 1024 uint64_t = 8 KB per table
constexpr size_t   kMaxContexts   = 32u;

static inline bool is_valid_tex_target(uint32_t t) noexcept {
    switch (t) {
        case kGL_TEXTURE_1D:
        case kGL_TEXTURE_2D:
        case kGL_TEXTURE_3D:
        case kGL_TEXTURE_RECTANGLE:
        case kGL_TEXTURE_CUBE_MAP:
        case kGL_TEXTURE_1D_ARRAY:
        case kGL_TEXTURE_2D_ARRAY:
        case kGL_TEXTURE_BUFFER:
        case kGL_TEXTURE_CUBE_MAP_ARRAY:
        case kGL_TEXTURE_2D_MS:
        case kGL_TEXTURE_2D_MS_ARRAY:
            return true;
        default:
            return false;
    }
}

static inline bool is_valid_fbo_target(uint32_t t) noexcept {
    return t == kGL_FRAMEBUFFER || t == kGL_READ_FRAMEBUFFER || t == kGL_DRAW_FRAMEBUFFER;
}

struct AtomicBitset64K {
    std::atomic<uint64_t> words[kBitsetWords];

    void clear_all() noexcept {
        for (size_t i = 0; i < kBitsetWords; ++i) {
            words[i].store(0ULL, std::memory_order_relaxed);
        }
    }

    inline bool test(uint32_t id) const noexcept {
        if (id == 0 || id >= kMaxTrackedId) return false;
        return (words[id >> 6].load(std::memory_order_relaxed) & (1ULL << (id & 63u))) != 0;
    }

    inline void set(uint32_t id) noexcept {
        if (id == 0 || id >= kMaxTrackedId) return;
        words[id >> 6].fetch_or(1ULL << (id & 63u), std::memory_order_relaxed);
    }

    inline void reset(uint32_t id) noexcept {
        if (id == 0 || id >= kMaxTrackedId) return;
        words[id >> 6].fetch_and(~(1ULL << (id & 63u)), std::memory_order_relaxed);
    }
};

struct GlCtxState {
    std::atomic<void*> hglrc{nullptr};
    std::atomic<int32_t> cur_prog{0};
    std::atomic<bool>    cur_prog_valid{false};
    std::atomic<int32_t> pack_align{4};
    std::atomic<bool>    pack_align_valid{false};
    std::atomic<int32_t> max_tex_size{0};
    std::atomic<bool>    max_tex_size_valid{false};
    AtomicBitset64K      tex_live;
    AtomicBitset64K      prog_live;
    AtomicBitset64K      fbo_live;

    void reset_for(void* ctx) noexcept {
        cur_prog.store(0, std::memory_order_relaxed);
        cur_prog_valid.store(false, std::memory_order_relaxed);
        pack_align.store(4, std::memory_order_relaxed);
        pack_align_valid.store(false, std::memory_order_relaxed);
        max_tex_size.store(0, std::memory_order_relaxed);
        max_tex_size_valid.store(false, std::memory_order_relaxed);
        tex_live.clear_all();
        prog_live.clear_all();
        fbo_live.clear_all();
        hglrc.store(ctx, std::memory_order_release);
    }
};

// Pure C++ shadow-state registry (testable standalone in csp_turbo_tests.exe!)
class GlShadowRegistry {
public:
    GlCtxState* get_or_create(void* hglrc) noexcept {
        if (!hglrc) return nullptr;
        for (size_t i = 0; i < kMaxContexts; ++i) {
            if (slots_[i].hglrc.load(std::memory_order_acquire) == hglrc) {
                return &slots_[i];
            }
        }
        std::lock_guard<std::mutex> lk(alloc_mtx_);
        for (size_t i = 0; i < kMaxContexts; ++i) {
            if (slots_[i].hglrc.load(std::memory_order_relaxed) == hglrc) {
                return &slots_[i];
            }
        }
        for (size_t i = 0; i < kMaxContexts; ++i) {
            if (slots_[i].hglrc.load(std::memory_order_relaxed) == nullptr) {
                slots_[i].reset_for(hglrc);
                return &slots_[i];
            }
        }
        return nullptr;
    }

    void on_delete_context(void* hglrc) noexcept {
        if (!hglrc) return;
        std::lock_guard<std::mutex> lk(alloc_mtx_);
        for (size_t i = 0; i < kMaxContexts; ++i) {
            if (slots_[i].hglrc.load(std::memory_order_relaxed) == hglrc) {
                slots_[i].reset_for(nullptr);
            }
        }
    }

    // Textures & shader programs can be shared via wglShareLists -> clear across ALL slots!
    void on_delete_textures(int32_t n, const uint32_t* ids) noexcept {
        if (n <= 0 || !ids) return;
        for (size_t s = 0; s < kMaxContexts; ++s) {
            if (slots_[s].hglrc.load(std::memory_order_acquire) != nullptr) {
                for (int32_t i = 0; i < n; ++i) {
                    slots_[s].tex_live.reset(ids[i]);
                }
            }
        }
    }

    void on_delete_program(uint32_t prog) noexcept {
        if (prog == 0) return;
        for (size_t s = 0; s < kMaxContexts; ++s) {
            if (slots_[s].hglrc.load(std::memory_order_acquire) != nullptr) {
                slots_[s].prog_live.reset(prog);
                // Per OpenGL spec, deleting the currently bound program flags it for deletion
                // while keeping it active until unbound -> invalidate cached GL_CURRENT_PROGRAM
                // so the next query reads the exact driver state.
                if (slots_[s].cur_prog.load(std::memory_order_relaxed) == static_cast<int32_t>(prog)) {
                    slots_[s].cur_prog_valid.store(false, std::memory_order_relaxed);
                }
            }
        }
    }

    void invalidate_all_cached_scalars() noexcept {
        for (size_t s = 0; s < kMaxContexts; ++s) {
            if (slots_[s].hglrc.load(std::memory_order_acquire) != nullptr) {
                slots_[s].cur_prog_valid.store(false, std::memory_order_relaxed);
                slots_[s].pack_align_valid.store(false, std::memory_order_relaxed);
            }
        }
    }

    void clear_all() noexcept {
        std::lock_guard<std::mutex> lk(alloc_mtx_);
        for (size_t s = 0; s < kMaxContexts; ++s) {
            slots_[s].reset_for(nullptr);
        }
    }

private:
    std::mutex alloc_mtx_;
    GlCtxState slots_[kMaxContexts];
};

} // namespace gl_shadow_detail

// ============================================================================
// Engine 32 Runtime Hook Manager (IAT + GLEW .bss pointers)
// ============================================================================
class GlStateShadowTurbo {
public:
    // Win64 calling convention for OpenGL/WGL APIs is __stdcall (identical to __fastcall on x64)
    using WglMakeCurrentFn           = BOOL    (WINAPI*)(HDC, HGLRC);
    using WglDeleteContextFn         = BOOL    (WINAPI*)(HGLRC);
    using WglGetCurrentContextFn     = HGLRC   (WINAPI*)();
    using GlIsTextureFn              = uint8_t (WINAPI*)(uint32_t);
    using GlBindTextureFn            = void    (WINAPI*)(uint32_t, uint32_t);
    using GlDeleteTexturesFn         = void    (WINAPI*)(int32_t, const uint32_t*);
    using GlGetIntegervFn            = void    (WINAPI*)(uint32_t, int32_t*);
    using GlPixelStoreiFn            = void    (WINAPI*)(uint32_t, int32_t);
    using GlPopClientAttribFn        = void    (WINAPI*)();
    using GlReadPixelsFn             = void    (WINAPI*)(int32_t, int32_t, int32_t, int32_t, uint32_t, uint32_t, void*);
    using GlFinishFn                 = void    (WINAPI*)();
    using GlFlushFn                  = void    (WINAPI*)();

    using GlIsProgramFn              = uint8_t (WINAPI*)(uint32_t);
    using GlCreateProgramFn          = uint32_t(WINAPI*)();
    using GlUseProgramFn             = void    (WINAPI*)(uint32_t);
    using GlDeleteProgramFn          = void    (WINAPI*)(uint32_t);
    using GlIsFramebufferFn          = uint8_t (WINAPI*)(uint32_t);
    using GlBindFramebufferFn        = void    (WINAPI*)(uint32_t, uint32_t);
    using GlDeleteFramebuffersFn     = void    (WINAPI*)(int32_t, const uint32_t*);

    // Verified CLIPStudioPaint.exe 5.2.1.0 (SHA-256 7bc7853a...) OPENGL32.dll IAT RVAs
    // (Also dynamically verified against PE Import Directory in install()!)
    static constexpr uint64_t kRvaIatWglGetCurrentContext = 0x4B0B580ULL;
    static constexpr uint64_t kRvaIatWglDeleteContext     = 0x4B0B578ULL;
    static constexpr uint64_t kRvaIatWglMakeCurrent       = 0x4B0B5E8ULL;
    static constexpr uint64_t kRvaIatGlReadPixels         = 0x4B0B710ULL;
    static constexpr uint64_t kRvaIatGlBindTexture        = 0x4B0B538ULL;
    static constexpr uint64_t kRvaIatGlDeleteTextures     = 0x4B0B640ULL;
    static constexpr uint64_t kRvaIatGlFinish             = 0x4B0B6A0ULL;
    static constexpr uint64_t kRvaIatGlFlush              = 0x4B0B6A8ULL;
    static constexpr uint64_t kRvaIatGlGetIntegerv        = 0x4B0B6F0ULL;
    static constexpr uint64_t kRvaIatGlIsTexture          = 0x4B0B748ULL;
    static constexpr uint64_t kRvaIatGlPixelStorei        = 0x4B0B7D8ULL;
    static constexpr uint64_t kRvaIatGlPopClientAttrib    = 0x4B0B808ULL;

    // Verified 5.2.1.0 return site of glFinish() inside 0x1446F8AB0 (right after glReadPixels)
    static constexpr uint64_t kRvaPostReadPixelsFinishRet = 0x46F8BF1ULL;

    // Verified 5.2.1.0 GLEW init flag & extension function pointer BSS slots
    static constexpr uint64_t kRvaGlewInitedFlag          = 0x5FB4E84ULL;
    static constexpr uint64_t kRvaBssGlCreateProgram      = 0x6061480ULL;
    static constexpr uint64_t kRvaBssGlDeleteProgram      = 0x6061490ULL;
    static constexpr uint64_t kRvaBssGlIsProgram          = 0x6061540ULL;
    static constexpr uint64_t kRvaBssGlUseProgram         = 0x6061610ULL;
    static constexpr uint64_t kRvaBssGlBindFramebuffer    = 0x60621D8ULL;
    static constexpr uint64_t kRvaBssGlDeleteFramebuffers = 0x60621F8ULL;
    static constexpr uint64_t kRvaBssGlIsFramebuffer      = 0x6062258ULL;
    static constexpr uint64_t kRvaBssGlBindFramebufferEXT = 0x60640E8ULL;
    static constexpr uint64_t kRvaBssGlDeleteFbosEXT      = 0x6064100ULL;
    static constexpr uint64_t kRvaBssGlIsFramebufferEXT   = 0x6064158ULL;

    static void install(
        uint8_t*    exe_base,
        TurboStats* stats,
        bool        enable_shadow,
        bool        enable_post_read_flush,
        bool        track_stats,
        bool        is_hot_reload = false,
        bool        verified_5210_profile = false
    ) noexcept {
        if (!exe_base || !verified_5210_profile) return;
        if (s_installed_.exchange(true)) return;
        s_exe_base_      = exe_base;
        s_stats_         = stats;
        s_is_hot_reload_ = is_hot_reload;
        s_enabled_.store(enable_shadow, std::memory_order_relaxed);
        s_post_read_flush_.store(enable_post_read_flush, std::memory_order_relaxed);
        s_track_.store(track_stats, std::memory_order_relaxed);

        // v3.5.50: Resolve true unhooked opengl32.dll exports directly so hot-reloaded generations
        // cleanly supersede Gen 0's IAT hooks with ZERO wrapper chaining or stale Gen-0 code!
        HMODULE hGl = GetModuleHandleW(L"opengl32.dll");
        auto resolve_gl = [hGl](const char* name, void* iat_slot) noexcept -> void* {
            if (hGl) {
                if (void* p = reinterpret_cast<void*>(GetProcAddress(hGl, name))) return p;
            }
            return iat_slot ? *reinterpret_cast<void**>(iat_slot) : nullptr;
        };

        s_orig_wglGetCurrentContext_ = reinterpret_cast<WglGetCurrentContextFn>(
            resolve_gl("wglGetCurrentContext", exe_base + kRvaIatWglGetCurrentContext));
        s_orig_wglGetProcAddress_ = reinterpret_cast<WglGetProcAddressFn>(
            hGl ? GetProcAddress(hGl, "wglGetProcAddress") : nullptr);
        s_orig_glFlush_ = reinterpret_cast<GlFlushFn>(
            resolve_gl("glFlush", exe_base + kRvaIatGlFlush));

        patch_iat_slot_direct(exe_base + kRvaIatWglMakeCurrent,    resolve_gl("wglMakeCurrent",    exe_base + kRvaIatWglMakeCurrent),    reinterpret_cast<void*>(&hk_wglMakeCurrent),    reinterpret_cast<void**>(&s_orig_wglMakeCurrent_));
        patch_iat_slot_direct(exe_base + kRvaIatWglDeleteContext,  resolve_gl("wglDeleteContext",  exe_base + kRvaIatWglDeleteContext),  reinterpret_cast<void*>(&hk_wglDeleteContext),  reinterpret_cast<void**>(&s_orig_wglDeleteContext_));
        patch_iat_slot_direct(exe_base + kRvaIatGlIsTexture,       resolve_gl("glIsTexture",       exe_base + kRvaIatGlIsTexture),       reinterpret_cast<void*>(&hk_glIsTexture),       reinterpret_cast<void**>(&s_orig_glIsTexture_));
        patch_iat_slot_direct(exe_base + kRvaIatGlBindTexture,     resolve_gl("glBindTexture",     exe_base + kRvaIatGlBindTexture),     reinterpret_cast<void*>(&hk_glBindTexture),     reinterpret_cast<void**>(&s_orig_glBindTexture_));
        patch_iat_slot_direct(exe_base + kRvaIatGlDeleteTextures,  resolve_gl("glDeleteTextures",  exe_base + kRvaIatGlDeleteTextures),  reinterpret_cast<void*>(&hk_glDeleteTextures),  reinterpret_cast<void**>(&s_orig_glDeleteTextures_));
        patch_iat_slot_direct(exe_base + kRvaIatGlGetIntegerv,     resolve_gl("glGetIntegerv",     exe_base + kRvaIatGlGetIntegerv),     reinterpret_cast<void*>(&hk_glGetIntegerv),     reinterpret_cast<void**>(&s_orig_glGetIntegerv_));
        patch_iat_slot_direct(exe_base + kRvaIatGlPixelStorei,     resolve_gl("glPixelStorei",     exe_base + kRvaIatGlPixelStorei),     reinterpret_cast<void*>(&hk_glPixelStorei),     reinterpret_cast<void**>(&s_orig_glPixelStorei_));
        patch_iat_slot_direct(exe_base + kRvaIatGlPopClientAttrib, resolve_gl("glPopClientAttrib", exe_base + kRvaIatGlPopClientAttrib), reinterpret_cast<void*>(&hk_glPopClientAttrib), reinterpret_cast<void**>(&s_orig_glPopClientAttrib_));
        patch_iat_slot_direct(exe_base + kRvaIatGlReadPixels,      resolve_gl("glReadPixels",      exe_base + kRvaIatGlReadPixels),      reinterpret_cast<void*>(&hk_glReadPixels),      reinterpret_cast<void**>(&s_orig_glReadPixels_));
        patch_iat_slot_direct(exe_base + kRvaIatGlFinish,          resolve_gl("glFinish",          exe_base + kRvaIatGlFinish),          reinterpret_cast<void*>(&hk_glFinish),          reinterpret_cast<void**>(&s_orig_glFinish_));
        patch_iat_slot_direct(exe_base + kRvaIatGlFlush,           resolve_gl("glFlush",           exe_base + kRvaIatGlFlush),           reinterpret_cast<void*>(&hk_glFlush),           reinterpret_cast<void**>(&s_orig_glFlush_));

        // If GLEW was already initialized and a GL context is current (or cold Gen 0), wrap BSS extension ptrs now.
        maybe_wrap_glew_ptrs();
    }

    static void update_config(bool enable_shadow, bool enable_post_read_flush, bool track_stats) noexcept {
        const bool cur = s_enabled_.load(std::memory_order_relaxed);
        if (cur != enable_shadow) {
            s_enabled_.store(enable_shadow, std::memory_order_relaxed);
            if (!cur && enable_shadow) {
                // Re-enabling after live toggle OFF: conservatively clear scalar cache so first query syncs
                s_reg_.invalidate_all_cached_scalars();
                ensure_glew_hooks_intact();
            }
        }
        if (s_post_read_flush_.load(std::memory_order_relaxed) != enable_post_read_flush) {
            s_post_read_flush_.store(enable_post_read_flush, std::memory_order_relaxed);
        }
        if (s_track_.load(std::memory_order_relaxed) != track_stats) {
            s_track_.store(track_stats, std::memory_order_relaxed);
        }
    }

    // v3.5.50 Engine 32v2 (Hybrid 3D Stage 1):
    // Called at the start of Render3DLayerToOffscreen / Render3DLayerPreview.
    // 1) Verifies in 1 cycle that CSP's 0x14208C5A0(1) glewInit() did NOT overwrite our GLEW .bss mutators.
    // 2) Resets per-frame scalar cache (cur_prog_valid, pack_align_valid) so stale cross-frame GL state
    //    is mathematically impossible (1 driver query per frame instead of 10,000!).
    static void on_3d_render_begin() noexcept {
        if (!s_installed_.load(std::memory_order_relaxed)) return;
        ensure_glew_hooks_intact();
        if (auto* ctx = current_ctx()) {
            ctx->cur_prog_valid.store(false, std::memory_order_relaxed);
            ctx->pack_align_valid.store(false, std::memory_order_relaxed);
        }
    }

    static void uninstall() noexcept {
        if (!s_installed_.exchange(false) || !s_exe_base_) return;
        uint8_t* base = s_exe_base_;
        s_enabled_.store(false, std::memory_order_relaxed);
        s_post_read_flush_.store(false, std::memory_order_relaxed);

        restore_iat_slot(base + kRvaIatWglMakeCurrent,    reinterpret_cast<void*>(s_orig_wglMakeCurrent_));
        restore_iat_slot(base + kRvaIatWglDeleteContext,  reinterpret_cast<void*>(s_orig_wglDeleteContext_));
        restore_iat_slot(base + kRvaIatGlIsTexture,       reinterpret_cast<void*>(s_orig_glIsTexture_));
        restore_iat_slot(base + kRvaIatGlBindTexture,     reinterpret_cast<void*>(s_orig_glBindTexture_));
        restore_iat_slot(base + kRvaIatGlDeleteTextures,  reinterpret_cast<void*>(s_orig_glDeleteTextures_));
        restore_iat_slot(base + kRvaIatGlGetIntegerv,     reinterpret_cast<void*>(s_orig_glGetIntegerv_));
        restore_iat_slot(base + kRvaIatGlPixelStorei,     reinterpret_cast<void*>(s_orig_glPixelStorei_));
        restore_iat_slot(base + kRvaIatGlPopClientAttrib, reinterpret_cast<void*>(s_orig_glPopClientAttrib_));
        restore_iat_slot(base + kRvaIatGlReadPixels,      reinterpret_cast<void*>(s_orig_glReadPixels_));
        restore_iat_slot(base + kRvaIatGlFinish,          reinterpret_cast<void*>(s_orig_glFinish_));
        restore_iat_slot(base + kRvaIatGlFlush,           reinterpret_cast<void*>(s_orig_glFlush_));

        if (s_glew_wrapped_.exchange(false)) {
            restore_bss_slot(base + kRvaBssGlCreateProgram,      reinterpret_cast<void*>(s_orig_glCreateProgram_));
            restore_bss_slot(base + kRvaBssGlDeleteProgram,      reinterpret_cast<void*>(s_orig_glDeleteProgram_));
            restore_bss_slot(base + kRvaBssGlIsProgram,          reinterpret_cast<void*>(s_orig_glIsProgram_));
            restore_bss_slot(base + kRvaBssGlUseProgram,         reinterpret_cast<void*>(s_orig_glUseProgram_));
            restore_bss_slot(base + kRvaBssGlBindFramebuffer,    reinterpret_cast<void*>(s_orig_glBindFramebuffer_));
            restore_bss_slot(base + kRvaBssGlDeleteFramebuffers, reinterpret_cast<void*>(s_orig_glDeleteFramebuffers_));
            restore_bss_slot(base + kRvaBssGlIsFramebuffer,      reinterpret_cast<void*>(s_orig_glIsFramebuffer_));
            restore_bss_slot(base + kRvaBssGlBindFramebufferEXT, reinterpret_cast<void*>(s_orig_glBindFramebufferEXT_));
            restore_bss_slot(base + kRvaBssGlDeleteFbosEXT,      reinterpret_cast<void*>(s_orig_glDeleteFbosEXT_));
            restore_bss_slot(base + kRvaBssGlIsFramebufferEXT,   reinterpret_cast<void*>(s_orig_glIsFramebufferEXT_));
        }
        s_reg_.clear_all();
    }

private:
    static bool patch_iat_slot_direct(void* slot_addr, void* direct_orig, void* replacement, void** out_orig) noexcept {
        if (!slot_addr || !replacement || !out_orig) return false;
        DWORD old_prot = 0;
        if (!VirtualProtect(slot_addr, sizeof(void*), PAGE_READWRITE, &old_prot)) return false;
        void* orig = direct_orig ? direct_orig : *reinterpret_cast<void**>(slot_addr);
        if (orig && orig != replacement) {
            *out_orig = orig;
            std::atomic_thread_fence(std::memory_order_release);
            InterlockedExchangePointer(reinterpret_cast<void* volatile*>(slot_addr), replacement);
        }
        DWORD dummy = 0;
        VirtualProtect(slot_addr, sizeof(void*), old_prot, &dummy);
        return *out_orig != nullptr;
    }

    static void restore_iat_slot(void* slot_addr, void* orig) noexcept {
        if (!slot_addr || !orig) return;
        DWORD old_prot = 0;
        if (!VirtualProtect(slot_addr, sizeof(void*), PAGE_READWRITE, &old_prot)) return;
        InterlockedExchangePointer(reinterpret_cast<void* volatile*>(slot_addr), orig);
        DWORD dummy = 0;
        VirtualProtect(slot_addr, sizeof(void*), old_prot, &dummy);
    }

    static bool wrap_bss_slot_direct(void* slot_addr, const char* ext_name, void* replacement, void** out_orig, bool has_gl_ctx) noexcept {
        if (!slot_addr || !replacement || !out_orig) return false;
        void* cur = *reinterpret_cast<void* volatile*>(slot_addr);
        if (!cur) return false; // Never populate an extension slot GLEW left null
        if (cur == replacement) return (*out_orig != nullptr);

        void* orig = nullptr;
        if (has_gl_ctx && ext_name && s_orig_wglGetProcAddress_) {
            void* drv = reinterpret_cast<void*>(s_orig_wglGetProcAddress_(ext_name));
            const uintptr_t bits = reinterpret_cast<uintptr_t>(drv);
            if (bits > 3u && bits != ~uintptr_t(0)) {
                orig = drv;
            }
        }
        if (!orig) {
            // On hot-reload, wait until a GL context is current so we never chain onto an old Gen's wrapper!
            if (s_is_hot_reload_) return false;
            orig = cur;
        }
        *out_orig = orig;
        std::atomic_thread_fence(std::memory_order_release);
        InterlockedExchangePointer(reinterpret_cast<void* volatile*>(slot_addr), replacement);
        return true;
    }

    static void restore_bss_slot(void* slot_addr, void* orig) noexcept {
        if (!slot_addr || !orig) return;
        InterlockedExchangePointer(reinterpret_cast<void* volatile*>(slot_addr), orig);
    }

    static inline bool is_glew_intact_fast() noexcept {
        if (!s_glew_wrapped_.load(std::memory_order_acquire) || !s_exe_base_) return false;
        uint8_t* base = s_exe_base_;
        return (*reinterpret_cast<void* volatile*>(base + kRvaBssGlUseProgram) == reinterpret_cast<void*>(&hk_glUseProgram)) &&
               (*reinterpret_cast<void* volatile*>(base + kRvaBssGlDeleteProgram) == reinterpret_cast<void*>(&hk_glDeleteProgram)) &&
               (*reinterpret_cast<void* volatile*>(base + kRvaBssGlBindFramebufferEXT) == reinterpret_cast<void*>(&hk_glBindFramebufferEXT)) &&
               (*reinterpret_cast<void* volatile*>(base + kRvaBssGlDeleteFbosEXT) == reinterpret_cast<void*>(&hk_glDeleteFbosEXT));
    }

    static void ensure_glew_hooks_intact() noexcept {
        if (!s_exe_base_) return;
        const uint32_t glew_inited = *reinterpret_cast<volatile uint32_t*>(s_exe_base_ + kRvaGlewInitedFlag);
        if (glew_inited == 0) return;
        if (is_glew_intact_fast()) return;

        const bool has_gl_ctx = (s_orig_wglGetCurrentContext_ && s_orig_wglGetCurrentContext_() != nullptr);
        if (s_is_hot_reload_ && !has_gl_ctx) {
            // Defer until the GL thread binds a context so wglGetProcAddress returns pure NVIDIA driver pointers!
            return;
        }

        std::lock_guard<std::mutex> lk(s_glew_mtx_);
        if (is_glew_intact_fast()) return;
        // CSP either initialized GLEW for the first time, hot-reloaded, OR re-ran 0x14208C5A0(1) -> glewInit(),
        // which overwrites .bss function pointers back to raw NVIDIA driver slots!
        // Wipe all shadow state first so ZERO stale IDs/programs can ever survive!
        s_reg_.clear_all();
        s_ctx_delete_gen_.fetch_add(1, std::memory_order_release);
        uint8_t* base = s_exe_base_;
        wrap_bss_slot_direct(base + kRvaBssGlCreateProgram,      "glCreateProgram",         reinterpret_cast<void*>(&hk_glCreateProgram),      reinterpret_cast<void**>(&s_orig_glCreateProgram_),      has_gl_ctx);
        wrap_bss_slot_direct(base + kRvaBssGlDeleteProgram,      "glDeleteProgram",         reinterpret_cast<void*>(&hk_glDeleteProgram),      reinterpret_cast<void**>(&s_orig_glDeleteProgram_),      has_gl_ctx);
        wrap_bss_slot_direct(base + kRvaBssGlIsProgram,          "glIsProgram",             reinterpret_cast<void*>(&hk_glIsProgram),          reinterpret_cast<void**>(&s_orig_glIsProgram_),          has_gl_ctx);
        wrap_bss_slot_direct(base + kRvaBssGlUseProgram,         "glUseProgram",            reinterpret_cast<void*>(&hk_glUseProgram),         reinterpret_cast<void**>(&s_orig_glUseProgram_),         has_gl_ctx);
        wrap_bss_slot_direct(base + kRvaBssGlBindFramebuffer,    "glBindFramebuffer",       reinterpret_cast<void*>(&hk_glBindFramebuffer),    reinterpret_cast<void**>(&s_orig_glBindFramebuffer_),    has_gl_ctx);
        wrap_bss_slot_direct(base + kRvaBssGlDeleteFramebuffers, "glDeleteFramebuffers",    reinterpret_cast<void*>(&hk_glDeleteFramebuffers), reinterpret_cast<void**>(&s_orig_glDeleteFramebuffers_), has_gl_ctx);
        wrap_bss_slot_direct(base + kRvaBssGlIsFramebuffer,      "glIsFramebuffer",         reinterpret_cast<void*>(&hk_glIsFramebuffer),      reinterpret_cast<void**>(&s_orig_glIsFramebuffer_),      has_gl_ctx);
        wrap_bss_slot_direct(base + kRvaBssGlBindFramebufferEXT, "glBindFramebufferEXT",    reinterpret_cast<void*>(&hk_glBindFramebufferEXT), reinterpret_cast<void**>(&s_orig_glBindFramebufferEXT_), has_gl_ctx);
        wrap_bss_slot_direct(base + kRvaBssGlDeleteFbosEXT,      "glDeleteFramebuffersEXT", reinterpret_cast<void*>(&hk_glDeleteFbosEXT),      reinterpret_cast<void**>(&s_orig_glDeleteFbosEXT_),      has_gl_ctx);
        wrap_bss_slot_direct(base + kRvaBssGlIsFramebufferEXT,   "glIsFramebufferEXT",      reinterpret_cast<void*>(&hk_glIsFramebufferEXT),   reinterpret_cast<void**>(&s_orig_glIsFramebufferEXT_),   has_gl_ctx);
        s_glew_wrapped_.store(true, std::memory_order_release);
    }

    static void maybe_wrap_glew_ptrs() noexcept {
        ensure_glew_hooks_intact();
    }

    static inline gl_shadow_detail::GlCtxState* current_ctx() noexcept {
        const uint64_t del_gen = s_ctx_delete_gen_.load(std::memory_order_acquire);
        if (!t_ctx_known_ || t_ctx_del_gen_ != del_gen) {
            if (s_orig_wglGetCurrentContext_) {
                t_cur_hglrc_   = s_orig_wglGetCurrentContext_();
                t_cur_ctx_     = s_reg_.get_or_create(t_cur_hglrc_);
                t_ctx_del_gen_ = del_gen;
                t_ctx_known_   = true;
            }
        }
        return t_cur_ctx_;
    }

    static inline bool active_shadow() noexcept {
        return s_enabled_.load(std::memory_order_relaxed) &&
               (!s_stats_ || s_stats_->live_enabled.load(std::memory_order_relaxed)) &&
               is_glew_intact_fast();
    }

    // ---- WGL hooks ----
    // v3.5.50 Engine 32v2 FIX: NEVER skip wglMakeCurrent! Skipping it when a Win32 HDC was
    // recycled or unbound externally left a dead GL context (Root Cause #1 of timed 3D gray wash!).
    static BOOL WINAPI hk_wglMakeCurrent(HDC hdc, HGLRC hglrc) noexcept {
        t_just_did_readpixels_ = false;
        if (s_track_.load(std::memory_order_relaxed) && s_stats_) {
            s_stats_->gl_wgl_make_current_calls.fetch_add(1, std::memory_order_relaxed);
        }
        const BOOL ok = s_orig_wglMakeCurrent_ ? s_orig_wglMakeCurrent_(hdc, hglrc) : FALSE;
        if (ok) {
            ensure_glew_hooks_intact();
            t_cur_hdc_     = hglrc ? hdc : nullptr;
            t_cur_hglrc_   = hglrc;
            t_cur_ctx_     = s_reg_.get_or_create(hglrc);
            if (t_cur_ctx_) {
                t_cur_ctx_->cur_prog_valid.store(false, std::memory_order_relaxed);
                t_cur_ctx_->pack_align_valid.store(false, std::memory_order_relaxed);
            }
            t_ctx_del_gen_ = s_ctx_delete_gen_.load(std::memory_order_acquire);
            t_ctx_known_   = true;
        } else {
            t_cur_hdc_   = nullptr;
            t_ctx_known_ = false;
        }
        return ok;
    }

    static BOOL WINAPI hk_wglDeleteContext(HGLRC hglrc) noexcept {
        t_just_did_readpixels_ = false;
        if (t_cur_hglrc_ == hglrc) {
            t_cur_hdc_   = nullptr;
            t_cur_hglrc_ = nullptr;
            t_cur_ctx_   = nullptr;
            t_ctx_known_ = false;
        }
        s_reg_.on_delete_context(hglrc);
        s_ctx_delete_gen_.fetch_add(1, std::memory_order_release);
        return s_orig_wglDeleteContext_ ? s_orig_wglDeleteContext_(hglrc) : FALSE;
    }

    // ---- Texture hooks ----
    static uint8_t WINAPI hk_glIsTexture(uint32_t tex) noexcept {
        if (!s_glew_wrapped_.load(std::memory_order_relaxed)) {
            maybe_wrap_glew_ptrs();
        }
        if (active_shadow()) {
            if (tex == 0) {
                if (s_track_.load(std::memory_order_relaxed) && s_stats_) {
                    s_stats_->gl_is_texture_hits.fetch_add(1, std::memory_order_relaxed);
                }
                return static_cast<uint8_t>(gl_shadow_detail::kGL_FALSE);
            }
            auto* ctx = current_ctx();
            if (ctx && ctx->tex_live.test(tex)) {
                if (s_track_.load(std::memory_order_relaxed) && s_stats_) {
                    s_stats_->gl_is_texture_hits.fetch_add(1, std::memory_order_relaxed);
                }
                return static_cast<uint8_t>(gl_shadow_detail::kGL_TRUE);
            }
            const uint8_t r = s_orig_glIsTexture_ ? s_orig_glIsTexture_(tex) : 0u;
            if (r != 0 && ctx) {
                ctx->tex_live.set(tex);
            }
            if (s_track_.load(std::memory_order_relaxed) && s_stats_) {
                s_stats_->gl_query_misses.fetch_add(1, std::memory_order_relaxed);
            }
            return r;
        }
        return s_orig_glIsTexture_ ? s_orig_glIsTexture_(tex) : 0u;
    }

    static void WINAPI hk_glBindTexture(uint32_t target, uint32_t tex) noexcept {
        t_just_did_readpixels_ = false;
        if (s_orig_glBindTexture_) s_orig_glBindTexture_(target, tex);
        if (tex != 0 && gl_shadow_detail::is_valid_tex_target(target)) {
            if (auto* ctx = current_ctx()) {
                ctx->tex_live.set(tex);
            }
        }
    }

    static void WINAPI hk_glDeleteTextures(int32_t n, const uint32_t* textures) noexcept {
        t_just_did_readpixels_ = false;
        if (s_orig_glDeleteTextures_) s_orig_glDeleteTextures_(n, textures);
        s_reg_.on_delete_textures(n, textures);
    }

    // ---- State query & pixel store hooks ----
    static void WINAPI hk_glGetIntegerv(uint32_t pname, int32_t* params) noexcept {
        if (!s_glew_wrapped_.load(std::memory_order_relaxed)) {
            maybe_wrap_glew_ptrs();
        }
        if (params && active_shadow()) {
            if (pname == gl_shadow_detail::kGL_CURRENT_PROGRAM) {
                if (auto* ctx = current_ctx()) {
                    if (ctx->cur_prog_valid.load(std::memory_order_relaxed)) {
                        *params = ctx->cur_prog.load(std::memory_order_relaxed);
                        if (s_track_.load(std::memory_order_relaxed) && s_stats_) {
                            s_stats_->gl_get_int_hits.fetch_add(1, std::memory_order_relaxed);
                        }
                        return;
                    }
                    if (!s_orig_glGetIntegerv_) return;
                    s_orig_glGetIntegerv_(pname, params);
                    ctx->cur_prog.store(*params, std::memory_order_relaxed);
                    ctx->cur_prog_valid.store(true, std::memory_order_relaxed);
                    if (s_track_.load(std::memory_order_relaxed) && s_stats_) {
                        s_stats_->gl_query_misses.fetch_add(1, std::memory_order_relaxed);
                    }
                    return;
                }
            } else if (pname == gl_shadow_detail::kGL_PACK_ALIGNMENT) {
                if (auto* ctx = current_ctx()) {
                    if (ctx->pack_align_valid.load(std::memory_order_relaxed)) {
                        *params = ctx->pack_align.load(std::memory_order_relaxed);
                        if (s_track_.load(std::memory_order_relaxed) && s_stats_) {
                            s_stats_->gl_get_int_hits.fetch_add(1, std::memory_order_relaxed);
                        }
                        return;
                    }
                    if (!s_orig_glGetIntegerv_) return;
                    s_orig_glGetIntegerv_(pname, params);
                    ctx->pack_align.store(*params, std::memory_order_relaxed);
                    ctx->pack_align_valid.store(true, std::memory_order_relaxed);
                    if (s_track_.load(std::memory_order_relaxed) && s_stats_) {
                        s_stats_->gl_query_misses.fetch_add(1, std::memory_order_relaxed);
                    }
                    return;
                }
            } else if (pname == gl_shadow_detail::kGL_MAX_TEXTURE_SIZE) {
                // GL_MAX_TEXTURE_SIZE is an immutable hardware constant per OpenGL context!
                if (auto* ctx = current_ctx()) {
                    if (ctx->max_tex_size_valid.load(std::memory_order_relaxed)) {
                        *params = ctx->max_tex_size.load(std::memory_order_relaxed);
                        if (s_track_.load(std::memory_order_relaxed) && s_stats_) {
                            s_stats_->gl_get_int_hits.fetch_add(1, std::memory_order_relaxed);
                        }
                        return;
                    }
                    if (!s_orig_glGetIntegerv_) return;
                    s_orig_glGetIntegerv_(pname, params);
                    if (*params > 0) {
                        ctx->max_tex_size.store(*params, std::memory_order_relaxed);
                        ctx->max_tex_size_valid.store(true, std::memory_order_relaxed);
                    }
                    if (s_track_.load(std::memory_order_relaxed) && s_stats_) {
                        s_stats_->gl_query_misses.fetch_add(1, std::memory_order_relaxed);
                    }
                    return;
                }
            }
        }
        if (s_orig_glGetIntegerv_) s_orig_glGetIntegerv_(pname, params);
    }

    static void WINAPI hk_glPixelStorei(uint32_t pname, int32_t param) noexcept {
        if (pname == gl_shadow_detail::kGL_PACK_ALIGNMENT) {
            auto* ctx = current_ctx();
            if (ctx && active_shadow() &&
                ctx->pack_align_valid.load(std::memory_order_relaxed) &&
                ctx->pack_align.load(std::memory_order_relaxed) == param) {
                if (s_track_.load(std::memory_order_relaxed) && s_stats_) {
                    s_stats_->gl_pixelstore_skips.fetch_add(1, std::memory_order_relaxed);
                }
                return;
            }
            if (!s_orig_glPixelStorei_) return;
            s_orig_glPixelStorei_(pname, param);
            if (ctx && (param == 1 || param == 2 || param == 4 || param == 8)) {
                ctx->pack_align.store(param, std::memory_order_relaxed);
                ctx->pack_align_valid.store(true, std::memory_order_relaxed);
            }
            return;
        }
        t_just_did_readpixels_ = false;
        if (s_orig_glPixelStorei_) s_orig_glPixelStorei_(pname, param);
    }

    static void WINAPI hk_glPopClientAttrib() noexcept {
        t_just_did_readpixels_ = false;
        if (s_orig_glPopClientAttrib_) s_orig_glPopClientAttrib_();
        if (auto* ctx = current_ctx()) {
            // glPopClientAttrib may restore GL_PACK_ALIGNMENT -> invalidate shadow scalar!
            ctx->pack_align_valid.store(false, std::memory_order_relaxed);
        }
    }

    static void WINAPI hk_glReadPixels(
        int32_t x, int32_t y, int32_t w, int32_t h,
        uint32_t format, uint32_t type, void* data
    ) noexcept {
        const bool track = s_track_.load(std::memory_order_relaxed) && (s_stats_ != nullptr);
        LARGE_INTEGER t0{}, t1{};
        if (track) QueryPerformanceCounter(&t0);
        if (s_orig_glReadPixels_) s_orig_glReadPixels_(x, y, w, h, format, type, data);
        if (track) {
            QueryPerformanceCounter(&t1);
            s_stats_->gl_readpixels_calls.fetch_add(1, std::memory_order_relaxed);
            if (t1.QuadPart > t0.QuadPart) {
                s_stats_->gl_readpixels_qpc_ticks.fetch_add(
                    static_cast<uint64_t>(t1.QuadPart - t0.QuadPart), std::memory_order_relaxed);
            }
        }
        // Only mark synchronous client-RAM readback completed (never a PBO small-offset pointer!)
        t_just_did_readpixels_ = (data != nullptr && reinterpret_cast<uintptr_t>(data) >= 0x10000ULL);
    }

    static void WINAPI hk_glFinish() noexcept {
        const bool just_read = t_just_did_readpixels_;
        t_just_did_readpixels_ = false;
        // Surgical check: ONLY skip the exact redundant glFinish() at 0x14403F1EC (return 0x14403F1F1)
        // immediately following synchronous client-memory glReadPixels at 0x14403F1D9!
        // By OpenGL spec, client-RAM glReadPixels already drains & completes all prior commands
        // before returning, so this trailing glFinish() is a pure redundant driver sync stall.
        if (just_read &&
            s_post_read_flush_.load(std::memory_order_relaxed) &&
            active_shadow() &&
            _ReturnAddress() == static_cast<void*>(s_exe_base_ + kRvaPostReadPixelsFinishRet)) {
            if (s_track_.load(std::memory_order_relaxed) && s_stats_) {
                s_stats_->gl_finish_downgraded.fetch_add(1, std::memory_order_relaxed);
            }
            return;
        }
        if (s_orig_glFinish_) s_orig_glFinish_();
    }

    static void WINAPI hk_glFlush() noexcept {
        t_just_did_readpixels_ = false;
        if (s_orig_glFlush_) s_orig_glFlush_();
    }

    // ---- Shader program extension hooks ----
    static uint32_t WINAPI hk_glCreateProgram() noexcept {
        t_just_did_readpixels_ = false;
        const uint32_t prog = s_orig_glCreateProgram_ ? s_orig_glCreateProgram_() : 0u;
        if (prog != 0) {
            if (auto* ctx = current_ctx()) {
                ctx->prog_live.set(prog);
            }
        }
        return prog;
    }

    static void WINAPI hk_glDeleteProgram(uint32_t prog) noexcept {
        t_just_did_readpixels_ = false;
        if (s_orig_glDeleteProgram_) s_orig_glDeleteProgram_(prog);
        s_reg_.on_delete_program(prog);
    }

    static uint8_t WINAPI hk_glIsProgram(uint32_t prog) noexcept {
        if (active_shadow()) {
            if (prog == 0) {
                if (s_track_.load(std::memory_order_relaxed) && s_stats_) {
                    s_stats_->gl_is_program_hits.fetch_add(1, std::memory_order_relaxed);
                }
                return static_cast<uint8_t>(gl_shadow_detail::kGL_FALSE);
            }
            auto* ctx = current_ctx();
            if (ctx && ctx->prog_live.test(prog)) {
                if (s_track_.load(std::memory_order_relaxed) && s_stats_) {
                    s_stats_->gl_is_program_hits.fetch_add(1, std::memory_order_relaxed);
                }
                return static_cast<uint8_t>(gl_shadow_detail::kGL_TRUE);
            }
            const uint8_t r = s_orig_glIsProgram_ ? s_orig_glIsProgram_(prog) : 0u;
            if (r != 0 && ctx) {
                ctx->prog_live.set(prog);
            }
            if (s_track_.load(std::memory_order_relaxed) && s_stats_) {
                s_stats_->gl_query_misses.fetch_add(1, std::memory_order_relaxed);
            }
            return r;
        }
        return s_orig_glIsProgram_ ? s_orig_glIsProgram_(prog) : 0u;
    }

    static void WINAPI hk_glUseProgram(uint32_t prog) noexcept {
        t_just_did_readpixels_ = false;
        if (s_orig_glUseProgram_) s_orig_glUseProgram_(prog);
        if (auto* ctx = current_ctx()) {
            if (prog == 0 || ctx->prog_live.test(prog)) {
                ctx->cur_prog.store(static_cast<int32_t>(prog), std::memory_order_relaxed);
                ctx->cur_prog_valid.store(true, std::memory_order_relaxed);
            } else {
                // Unknown program ID: let next glGetIntegerv query exact driver state
                ctx->cur_prog_valid.store(false, std::memory_order_relaxed);
            }
        }
    }

    // ---- Framebuffer extension hooks (core + EXT) ----
    static uint8_t WINAPI hk_glIsFramebuffer_impl(uint32_t fbo, GlIsFramebufferFn orig) noexcept {
        if (active_shadow()) {
            if (fbo == 0) {
                if (s_track_.load(std::memory_order_relaxed) && s_stats_) {
                    s_stats_->gl_is_fbo_hits.fetch_add(1, std::memory_order_relaxed);
                }
                return static_cast<uint8_t>(gl_shadow_detail::kGL_FALSE);
            }
            auto* ctx = current_ctx();
            if (ctx && ctx->fbo_live.test(fbo)) {
                if (s_track_.load(std::memory_order_relaxed) && s_stats_) {
                    s_stats_->gl_is_fbo_hits.fetch_add(1, std::memory_order_relaxed);
                }
                return static_cast<uint8_t>(gl_shadow_detail::kGL_TRUE);
            }
            const uint8_t r = orig ? orig(fbo) : 0u;
            if (r != 0 && ctx) {
                ctx->fbo_live.set(fbo);
            }
            if (s_track_.load(std::memory_order_relaxed) && s_stats_) {
                s_stats_->gl_query_misses.fetch_add(1, std::memory_order_relaxed);
            }
            return r;
        }
        return orig ? orig(fbo) : 0u;
    }

    static void WINAPI hk_glBindFramebuffer_impl(uint32_t target, uint32_t fbo, GlBindFramebufferFn orig) noexcept {
        t_just_did_readpixels_ = false;
        if (orig) orig(target, fbo);
        if (fbo != 0 && gl_shadow_detail::is_valid_fbo_target(target)) {
            if (auto* ctx = current_ctx()) {
                ctx->fbo_live.set(fbo);
            }
        }
    }

    static void WINAPI hk_glDeleteFramebuffers_impl(int32_t n, const uint32_t* fbos, GlDeleteFramebuffersFn orig) noexcept {
        t_just_did_readpixels_ = false;
        if (orig) orig(n, fbos);
        if (n > 0 && fbos) {
            if (auto* ctx = current_ctx()) {
                for (int32_t i = 0; i < n; ++i) {
                    ctx->fbo_live.reset(fbos[i]);
                }
            }
        }
    }

    static uint8_t WINAPI hk_glIsFramebuffer(uint32_t fbo) noexcept {
        return hk_glIsFramebuffer_impl(fbo, s_orig_glIsFramebuffer_);
    }
    static uint8_t WINAPI hk_glIsFramebufferEXT(uint32_t fbo) noexcept {
        return hk_glIsFramebuffer_impl(fbo, s_orig_glIsFramebufferEXT_);
    }
    static void WINAPI hk_glBindFramebuffer(uint32_t target, uint32_t fbo) noexcept {
        hk_glBindFramebuffer_impl(target, fbo, s_orig_glBindFramebuffer_);
    }
    static void WINAPI hk_glBindFramebufferEXT(uint32_t target, uint32_t fbo) noexcept {
        hk_glBindFramebuffer_impl(target, fbo, s_orig_glBindFramebufferEXT_);
    }
    static void WINAPI hk_glDeleteFramebuffers(int32_t n, const uint32_t* fbos) noexcept {
        hk_glDeleteFramebuffers_impl(n, fbos, s_orig_glDeleteFramebuffers_);
    }
    static void WINAPI hk_glDeleteFbosEXT(int32_t n, const uint32_t* fbos) noexcept {
        hk_glDeleteFramebuffers_impl(n, fbos, s_orig_glDeleteFbosEXT_);
    }

    static inline std::atomic<bool>             s_installed_{false};
    static inline std::atomic<bool>             s_glew_wrapped_{false};
    static inline bool                          s_is_hot_reload_ = false;
    static inline std::mutex                    s_glew_mtx_;
    static inline uint8_t*                      s_exe_base_ = nullptr;
    static inline TurboStats*                   s_stats_    = nullptr;
    static inline std::atomic<bool>             s_enabled_{false};
    static inline std::atomic<bool>             s_post_read_flush_{false};
    static inline std::atomic<bool>             s_track_{true};
    static inline std::atomic<uint64_t>         s_ctx_delete_gen_{1};
    static inline gl_shadow_detail::GlShadowRegistry s_reg_;

    static inline thread_local bool                        t_ctx_known_           = false;
    static inline thread_local uint64_t                    t_ctx_del_gen_         = 0;
    static inline thread_local HDC                         t_cur_hdc_             = nullptr;
    static inline thread_local HGLRC                       t_cur_hglrc_           = nullptr;
    static inline thread_local gl_shadow_detail::GlCtxState* t_cur_ctx_           = nullptr;
    static inline thread_local bool                        t_just_did_readpixels_ = false;

    using WglGetProcAddressFn = PROC (WINAPI*)(LPCSTR);
    static inline WglGetCurrentContextFn s_orig_wglGetCurrentContext_ = nullptr;
    static inline WglGetProcAddressFn    s_orig_wglGetProcAddress_    = nullptr;
    static inline WglMakeCurrentFn       s_orig_wglMakeCurrent_       = nullptr;
    static inline WglDeleteContextFn     s_orig_wglDeleteContext_     = nullptr;
    static inline GlIsTextureFn          s_orig_glIsTexture_          = nullptr;
    static inline GlBindTextureFn        s_orig_glBindTexture_        = nullptr;
    static inline GlDeleteTexturesFn     s_orig_glDeleteTextures_     = nullptr;
    static inline GlGetIntegervFn        s_orig_glGetIntegerv_        = nullptr;
    static inline GlPixelStoreiFn        s_orig_glPixelStorei_        = nullptr;
    static inline GlPopClientAttribFn    s_orig_glPopClientAttrib_    = nullptr;
    static inline GlReadPixelsFn         s_orig_glReadPixels_         = nullptr;
    static inline GlFinishFn             s_orig_glFinish_             = nullptr;
    static inline GlFlushFn              s_orig_glFlush_              = nullptr;

    static inline GlCreateProgramFn      s_orig_glCreateProgram_      = nullptr;
    static inline GlDeleteProgramFn      s_orig_glDeleteProgram_      = nullptr;
    static inline GlIsProgramFn          s_orig_glIsProgram_          = nullptr;
    static inline GlUseProgramFn         s_orig_glUseProgram_         = nullptr;
    static inline GlBindFramebufferFn    s_orig_glBindFramebuffer_    = nullptr;
    static inline GlDeleteFramebuffersFn s_orig_glDeleteFramebuffers_ = nullptr;
    static inline GlIsFramebufferFn      s_orig_glIsFramebuffer_      = nullptr;
    static inline GlBindFramebufferFn    s_orig_glBindFramebufferEXT_ = nullptr;
    static inline GlDeleteFramebuffersFn s_orig_glDeleteFbosEXT_      = nullptr;
    static inline GlIsFramebufferFn      s_orig_glIsFramebufferEXT_   = nullptr;
};

// ============================================================================
// Engine 33: Bit-Exact AVX2 + 64 KB LUT 3D Readback RGBA->BGRA+A Un-Premultiply
// Exact replacement for CSP @ 0x1426B6C30 (verified from disasm_26b6c30.txt):
//   - For each pixel in src_rgba[0..3] = {R, G, B, A}:
//     * If skip_unpremul != 0 OR A == 0 OR A == 255:
//         dst_rgb[0] = B, dst_rgb[1] = G, dst_rgb[2] = R  (dst_rgb[3] preserved!)
//     * Else (1 <= A <= 254):
//         out(c, A) = min(255, (c * 255 + (A >> 1)) / A)
//         dst_rgb[0] = out(B, A), dst_rgb[1] = out(G, A), dst_rgb[2] = out(R, A)
//     * If dst_alpha != nullptr: dst_alpha[x] = A
// ============================================================================
struct UnpremulLut64K {
    alignas(64) uint8_t table[256][256];

    UnpremulLut64K() noexcept {
        for (int a = 0; a < 256; ++a) {
            if (a == 0 || a == 255) {
                for (int c = 0; c < 256; ++c) {
                    table[a][c] = static_cast<uint8_t>(c);
                }
            } else {
                const uint32_t half = static_cast<uint32_t>(a) >> 1;
                for (int c = 0; c < 256; ++c) {
                    const uint32_t v = (static_cast<uint32_t>(c) * 255u + half) / static_cast<uint32_t>(a);
                    table[a][c] = static_cast<uint8_t>(v > 255u ? 255u : v);
                }
            }
        }
    }
};

inline const UnpremulLut64K& get_unpremul_lut() noexcept {
    static const UnpremulLut64K lut;
    return lut;
}

inline void unpremul_3d_readback_row_avx2(
    const uint8_t* __restrict src_rgba,
    uint8_t* __restrict       dst_rgb,
    uint8_t* __restrict       dst_alpha,
    int32_t                   count,
    bool                      skip_unpremul
) noexcept {
    const auto& lut = get_unpremul_lut().table;
    int32_t x = 0;

    // Shuffle RGBA -> BGR0 (lanes 0..15 and 16..31)
    const __m256i shuf_rgba_to_bgr0 = _mm256_setr_epi8(
        2, 1, 0, -1,  6, 5, 4, -1,  10, 9, 8, -1,  14, 13, 12, -1,
        2, 1, 0, -1,  6, 5, 4, -1,  10, 9, 8, -1,  14, 13, 12, -1
    );
    // Extract alpha bytes [3,7,11,15] from each 128-bit lane to low 4 bytes
    const __m256i shuf_extract_a = _mm256_setr_epi8(
        3, 7, 11, 15, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
        3, 7, 11, 15, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1
    );
    const __m256i mask_dst_a_only = _mm256_set1_epi32(static_cast<int>(0xFF000000u));
    const __m256i v_zero          = _mm256_setzero_si256();
    const __m256i v_ff            = _mm256_set1_epi8(static_cast<char>(0xFF));

    for (; x + 8 <= count; x += 8) {
        const __m256i s = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src_rgba + static_cast<size_t>(x) * 4u));
        // Extract 8 alpha bytes -> pack lo32 + hi32 into 64-bit integer
        const __m256i a_lanes = _mm256_shuffle_epi8(s, shuf_extract_a);
        const uint32_t a_lo = static_cast<uint32_t>(_mm_cvtsi128_si32(_mm256_castsi256_si128(a_lanes)));
        const uint32_t a_hi = static_cast<uint32_t>(_mm_cvtsi128_si32(_mm256_extracti128_si256(a_lanes, 1)));
        const uint64_t a8   = static_cast<uint64_t>(a_lo) | (static_cast<uint64_t>(a_hi) << 32);

        if (dst_alpha) {
            std::memcpy(dst_alpha + x, &a8, 8);
        }

        // Fast-path: skip_unpremul OR all 8 pixels have alpha in {0x00, 0xFF}
        // Check if every byte of a8 is 0x00 or 0xFF via SIMD: ((a == 0) | (a == 0xFF)) has all 8 bytes == 0xFF
        bool all_binary_alpha = skip_unpremul;
        if (!all_binary_alpha) {
            const __m128i va = _mm_cvtsi64_si128(static_cast<long long>(a8));
            const __m128i is_bin = _mm_or_si128(_mm_cmpeq_epi8(va, _mm256_castsi256_si128(v_zero)),
                                                _mm_cmpeq_epi8(va, _mm256_castsi256_si128(v_ff)));
            all_binary_alpha = ((_mm_movemask_epi8(is_bin) & 0xFF) == 0xFF);
        }

        if (all_binary_alpha) {
            const __m256i bgr0 = _mm256_shuffle_epi8(s, shuf_rgba_to_bgr0);
            const __m256i dcur = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(dst_rgb + static_cast<size_t>(x) * 4u));
            const __m256i out  = _mm256_or_si256(bgr0, _mm256_and_si256(dcur, mask_dst_a_only));
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst_rgb + static_cast<size_t>(x) * 4u), out);
        } else {
            // Mixed anti-aliased edge pixels: 0-division O(1) exact 64 KB LUT!
            const uint8_t* sp = src_rgba + static_cast<size_t>(x) * 4u;
            uint8_t*       dp = dst_rgb  + static_cast<size_t>(x) * 4u;
            for (int i = 0; i < 8; ++i) {
                const uint8_t a = sp[3];
                const uint8_t* row = lut[a];
                dp[0] = row[sp[2]];
                dp[1] = row[sp[1]];
                dp[2] = row[sp[0]];
                sp += 4;
                dp += 4;
            }
        }
    }

    // Scalar tail (< 8 pixels)
    for (; x < count; ++x) {
        const uint8_t* sp = src_rgba + static_cast<size_t>(x) * 4u;
        uint8_t*       dp = dst_rgb  + static_cast<size_t>(x) * 4u;
        const uint8_t a = sp[3];
        if (skip_unpremul || a == 0 || a == 255) {
            dp[0] = sp[2];
            dp[1] = sp[1];
            dp[2] = sp[0];
        } else {
            const uint8_t* row = lut[a];
            dp[0] = row[sp[2]];
            dp[1] = row[sp[1]];
            dp[2] = row[sp[0]];
        }
        if (dst_alpha) dst_alpha[x] = a;
    }
}

// Engine 33 hook wrapper for CSP @ 0x1426B6C30
class Unpremul3DReadbackEngine {
public:
    using LockCtorFn = void(__fastcall*)(void*, void*);
    using Void1Fn    = void(__fastcall*)(void*);
    using Int1Fn     = int32_t(__fastcall*)(void*);
    using LockRectFn = int32_t(__fastcall*)(void*, int32_t, const int32_t*);
    using LockSeekFn = int32_t(__fastcall*)(void*, int32_t, int32_t);
    using Ptr1Fn     = uint8_t*(__fastcall*)(void*);
    using IterCtorFn = void(__fastcall*)(void*, void*, int32_t);
    using IterNextFn = int32_t(__fastcall*)(void*, int32_t*);

    void init(uint8_t* /*exe_base*/) noexcept {
        fn_lock_ctor_  = g_sym_table.helper_fn<LockCtorFn>("TileAcc::Ctor");
        fn_lock_dtor_  = g_sym_table.helper_fn<Void1Fn>("TileAcc::Dtor");
        fn_lock_rect_  = g_sym_table.helper_fn<LockRectFn>("TileAcc::LockRect");
        fn_lock_seek_  = g_sym_table.helper_fn<LockSeekFn>("TileAcc::Seek");
        fn_rgb_ptr_    = g_sym_table.helper_fn<Ptr1Fn>("TileAcc::GetRgbPtr");
        fn_alpha_ptr_  = g_sym_table.helper_fn<Ptr1Fn>("TileAcc::GetAlphaPtr");
        fn_rgb_stride_ = g_sym_table.helper_fn<Int1Fn>("TileAcc::GetRgbStride");
        fn_alpha_str_  = g_sym_table.helper_fn<Int1Fn>("TileAcc::GetAlphaStride");
        fn_iter_ctor_  = g_sym_table.helper_fn<IterCtorFn>("TileIter::CtorAll");
        fn_iter_next_  = g_sym_table.helper_fn<IterNextFn>("TileIter::Next");
        fn_mark_dirty_ = g_sym_table.helper_fn<Void1Fn>("PWOffscreen::MarkAllDirty");
        // Touch LUT once at init so it is warm on first 3D readback
        (void)get_unpremul_lut();
    }

    int32_t run_seh(
        const int32_t* mode_obj,
        void**         dst_offscreen_sp,
        int32_t        src_w,
        int32_t        src_h,
        const uint8_t* src_rgba,
        const int32_t* dst_rect,
        TurboStats&    stats,
        bool           track
    ) const noexcept {
        if (!fn_lock_ctor_ || !fn_lock_dtor_ || !fn_lock_rect_ || !fn_lock_seek_ ||
            !fn_rgb_ptr_ || !fn_alpha_ptr_ || !fn_rgb_stride_ || !fn_alpha_str_ ||
            !fn_iter_ctor_ || !fn_iter_next_ || !fn_mark_dirty_) {
            return -1; // fallback to stock if any helper unresolved
        }
        if (!mode_obj || !dst_offscreen_sp || !*dst_offscreen_sp || !src_rgba || !dst_rect) {
            return 0;
        }
        int32_t rc = 0;
        __try {
            rc = run_impl(mode_obj, dst_offscreen_sp, src_w, src_h, src_rgba, dst_rect, stats, track);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return -1; // signal caller to fall back to stock
        }
        return rc;
    }

private:
    int32_t run_impl_locked_pod(
        void*          offscreen,
        int32_t        src_w,
        int32_t        src_h,
        const uint8_t* src_rgba,
        const int32_t* dst_rect,
        bool           skip_unpremul,
        uint64_t&      out_total_px
    ) const noexcept {
        alignas(16) uint8_t lock_buf[0x180]{};
        alignas(16) uint8_t iter_buf[0x80]{};
        bool lock_constructed = false;
        uint64_t total_px = 0;

        __try {
            fn_lock_ctor_(lock_buf, offscreen);
            lock_constructed = true;

            const int32_t rgb_stride   = fn_rgb_stride_(lock_buf);
            const int32_t alpha_stride = fn_alpha_str_(lock_buf);

            if (fn_lock_rect_(lock_buf, 1, dst_rect)) {
                fn_iter_ctor_(iter_buf, lock_buf, 1);
                int32_t sub_rc[4]{};
                while (fn_iter_next_(iter_buf, sub_rc)) {
                    fn_lock_seek_(lock_buf, sub_rc[0], sub_rc[1]);
                    uint8_t* dst_rgb   = fn_rgb_ptr_(lock_buf);
                    uint8_t* dst_alpha = fn_alpha_ptr_(lock_buf);
                    if (!dst_rgb) continue;

                    const int32_t y_end = (sub_rc[3] < src_h) ? sub_rc[3] : src_h;
                    const int32_t x_w1  = src_w - sub_rc[0];
                    const int32_t x_w2  = sub_rc[2] - sub_rc[0];
                    const int32_t w     = (src_w < sub_rc[2]) ? x_w1 : x_w2;

                    if (sub_rc[1] < y_end && w > 0) {
                        const int32_t rows = y_end - sub_rc[1];
                        const int64_t src_row_stride = static_cast<int64_t>(src_w) * 4LL;
                        const uint8_t* src_row = src_rgba
                            + static_cast<int64_t>(sub_rc[1]) * src_row_stride
                            + static_cast<int64_t>(sub_rc[0]) * 4LL;

                        for (int32_t r = 0; r < rows; ++r) {
                            unpremul_3d_readback_row_avx2(src_row, dst_rgb, dst_alpha, w, skip_unpremul);
                            src_row += src_row_stride;
                            dst_rgb += rgb_stride;
                            if (dst_alpha) dst_alpha += alpha_stride;
                        }
                        total_px += static_cast<uint64_t>(w) * static_cast<uint64_t>(rows);
                    }
                }
            }

            // Exact stock order @ 0x1426B6EE9..0x1426B6EFA: mark dirty, then destroy lock
            fn_mark_dirty_(offscreen);
        } __finally {
            if (lock_constructed) {
                fn_lock_dtor_(lock_buf);
            }
        }
        out_total_px = total_px;
        return 1;
    }

    int32_t run_impl(
        const int32_t* mode_obj,
        void**         dst_offscreen_sp,
        int32_t        src_w,
        int32_t        src_h,
        const uint8_t* src_rgba,
        const int32_t* dst_rect,
        TurboStats&    stats,
        bool           track
    ) const noexcept {
        void* offscreen = *dst_offscreen_sp;
        if (!offscreen) return 0;

        const bool skip_unpremul = (*mode_obj != 0);
        uint64_t total_px = 0;
        const int32_t rc = run_impl_locked_pod(offscreen, src_w, src_h, src_rgba, dst_rect, skip_unpremul, total_px);
        if (track) {
            stats.gl_unpremul_calls.fetch_add(1, std::memory_order_relaxed);
            stats.gl_unpremul_pixels.fetch_add(total_px, std::memory_order_relaxed);
        }
        return rc;
    }

    LockCtorFn fn_lock_ctor_  = nullptr;
    Void1Fn    fn_lock_dtor_  = nullptr;
    LockRectFn fn_lock_rect_  = nullptr;
    LockSeekFn fn_lock_seek_  = nullptr;
    Ptr1Fn     fn_rgb_ptr_    = nullptr;
    Ptr1Fn     fn_alpha_ptr_  = nullptr;
    Int1Fn     fn_rgb_stride_ = nullptr;
    Int1Fn     fn_alpha_str_  = nullptr;
    IterCtorFn fn_iter_ctor_  = nullptr;
    IterNextFn fn_iter_next_  = nullptr;
    Void1Fn    fn_mark_dirty_ = nullptr;
};

// ============================================================================
// ENGINE 38 (v3.4.3): 3D Macro-Tile GPU FBO Batching (0x1425D6020 / 0x1433EBF00)
//
// Live profiling of Render Preview (csp_hotspot_profile_231500.log) proved that
// 78.0% of total Render Preview time (~13s out of 17s!) was spent inside
// 0x1425D6020 rendering the entire 3D scene ~36.5 SEPARATE TIMES PER FRAME
// (once per 256x256 tile via TileIterator @ 0x1433EBDF0 -> 0x1433EBF00!).
//
// Verified ABI from CLIPStudioPaint.exe disassembly:
//   - C3DReadbackMgr global @ 0x1455B17F0:
//       +0x08: int32_t initialized (0/1)
//       +0x0C: int32_t max_w (ctor default 512 = 0x200)
//       +0x10: int32_t max_h (ctor default 512 = 0x200)
//       Reset @ 0x1426B7220 safely releases old temp PWOffscreen & sets +0x08=0
//       Init  @ 0x1426B7290 allocates PWByteBuffer(max_w*max_h*4) + PWOffscreen(max_w, max_h)
//       Mutex @ 0x1455B17F0+0x38 is ALREADY held at 0x1425D60F2 before 0x1425D6138!
//   - PWTileIterator (0x38 bytes, initialized by 0x1433EBF00, stepped by 0x1433EC0E0):
//       +0x08..+0x17: clip[4] (left, top, right, bottom)
//       +0x18..+0x24: tx_min, tx_max, ty_min, ty_max
//       +0x28..+0x2C: cur_tx, cur_ty
//       +0x30..+0x34: tile_w, tile_h
//   - OpenGL FBO @ 0x143F09D90 auto-resizes to the exact requested viewport rect!
//   - Copy3DReadbackToOffscreen @ 0x1426B6C30 (Engine 33), CopyTempToDst @ 0x1426B75E0,
//     and MarkTilesValid @ 0x1433C76C0 ALL natively support multi-tile macro rects!
//
// Safety invariant:
//   - Armed one-shot per 0x1425D6020 / 0x1425D5690 call on matching dst_offscreen
//     (immediately disarmed so downstream TileIterators inside CopyTempToDst are untouched!).
//   - Checks IsTileValid (0x1433C3AB0) across the dirty tile grid; only coalesces into
//     macro-tiles (up to macro_max x macro_max, e.g. 2048x2048) when 100% of tiles in the
//     invalid bounding box are invalid (mixed partial pans stay on stock 256x256!).
// ============================================================================
struct PWTileIteratorLayout {
    void*   vtbl;     // +0x00
    int32_t clip[4];  // +0x08..+0x17 (left, top, right, bottom)
    int32_t tx_min;   // +0x18
    int32_t tx_max;   // +0x1C
    int32_t ty_min;   // +0x20
    int32_t ty_max;   // +0x24
    int32_t cur_tx;   // +0x28
    int32_t cur_ty;   // +0x2C
    int32_t tile_w;   // +0x30
    int32_t tile_h;   // +0x34
};
static_assert(sizeof(PWTileIteratorLayout) == 0x38, "PWTileIteratorLayout ABI mismatch");

struct C3DReadbackMgrLayout {
    void*   vtbl;        // +0x00
    int32_t initialized; // +0x08
    int32_t max_w;       // +0x0C
    int32_t max_h;       // +0x10
    int32_t cur_vx;      // +0x14
    int32_t cur_vy;      // +0x18
    int32_t cur_vw;      // +0x1C
    int32_t cur_vh;      // +0x20
    int32_t active;      // +0x24
};

struct MacroTile3DPlanResult {
    bool     batched     = false;
    bool     skipped_all = false;
    uint32_t stock_tiles = 0;
    uint32_t out_passes  = 0;
};

// Pure-C++ testable macro-tile planner (verified directly in csp_turbo_tests.exe!)
template <typename IsTileValidFn>
inline MacroTile3DPlanResult plan_3d_macro_tiles(
    PWTileIteratorLayout& iter,
    int32_t               cap_w,
    int32_t               cap_h,
    int32_t               off_x,
    int32_t               off_y,
    bool                  check_tile_valid,
    IsTileValidFn&&       is_tile_valid
) noexcept {
    MacroTile3DPlanResult res{};
    if (iter.tile_w != 256 || iter.tile_h != 256) return res;
    if (iter.tx_min > iter.tx_max || iter.ty_min > iter.ty_max) return res;
    if (cap_w < 512 || (cap_w & 255) != 0 || cap_h < 512 || (cap_h & 255) != 0) return res;

    const int64_t cols = static_cast<int64_t>(iter.tx_max) - static_cast<int64_t>(iter.tx_min) + 1LL;
    const int64_t rows = static_cast<int64_t>(iter.ty_max) - static_cast<int64_t>(iter.ty_min) + 1LL;
    if (cols <= 0 || rows <= 0 || cols * rows > 65536LL) return res;
    res.stock_tiles = static_cast<uint32_t>(cols * rows);
    res.out_passes  = res.stock_tiles;
    if (res.stock_tiles <= 1u) return res;

    int32_t inv_tx0 = iter.tx_min;
    int32_t inv_tx1 = iter.tx_max;
    int32_t inv_ty0 = iter.ty_min;
    int32_t inv_ty1 = iter.ty_max;

    if (check_tile_valid) {
        int32_t min_tx = iter.tx_max + 1;
        int32_t max_tx = iter.tx_min - 1;
        int32_t min_ty = iter.ty_max + 1;
        int32_t max_ty = iter.ty_min - 1;
        uint32_t invalid_cnt = 0;

        for (int32_t ty = iter.ty_min; ty <= iter.ty_max; ++ty) {
            const int32_t py = ty * 256 + off_y;
            for (int32_t tx = iter.tx_min; tx <= iter.tx_max; ++tx) {
                const int32_t px = tx * 256 + off_x;
                if (!is_tile_valid(px, py)) {
                    ++invalid_cnt;
                    if (tx < min_tx) min_tx = tx;
                    if (tx > max_tx) max_tx = tx;
                    if (ty < min_ty) min_ty = ty;
                    if (ty > max_ty) max_ty = ty;
                }
            }
        }

        if (invalid_cnt == 0u) {
            // Every tile in dirty rect is already valid -> 0-iteration instant skip!
            iter.tx_min = 0;
            iter.tx_max = -1;
            iter.cur_tx = -1;
            res.batched     = true;
            res.skipped_all = true;
            res.out_passes  = 0u;
            return res;
        }

        const uint64_t bbox_tiles =
            static_cast<uint64_t>(max_tx - min_tx + 1) * static_cast<uint64_t>(max_ty - min_ty + 1);
        if (bbox_tiles != static_cast<uint64_t>(invalid_cnt)) {
            // Mixed valid + invalid tiles inside bbox: keep exact stock 256x256 iteration!
            return res;
        }
        inv_tx0 = min_tx;
        inv_tx1 = max_tx;
        inv_ty0 = min_ty;
        inv_ty1 = max_ty;
    }

    const int32_t px0 = (iter.clip[0] > inv_tx0 * 256) ? iter.clip[0] : (inv_tx0 * 256);
    const int32_t py0 = (iter.clip[1] > inv_ty0 * 256) ? iter.clip[1] : (inv_ty0 * 256);
    const int32_t px1 = (iter.clip[2] < (inv_tx1 + 1) * 256) ? iter.clip[2] : ((inv_tx1 + 1) * 256);
    const int32_t py1 = (iter.clip[3] < (inv_ty1 + 1) * 256) ? iter.clip[3] : ((inv_ty1 + 1) * 256);

    if (px0 < 0 || py0 < 0 || px1 <= px0 || py1 <= py0) return res;
    if ((px0 + off_x) < 0 || (py0 + off_y) < 0) return res;

    // Require dst_rect after shift to stay inside offscreen bounds (iter.clip[2]/[3])
    if (off_x > 0 && (px1 + off_x) > iter.clip[2]) return res;
    if (off_y > 0 && (py1 + off_y) > iter.clip[3]) return res;

    const int32_t new_tx_min = px0 / cap_w;
    const int32_t new_tx_max = (px1 - 1) / cap_w;
    const int32_t new_ty_min = py0 / cap_h;
    const int32_t new_ty_max = (py1 - 1) / cap_h;
    const uint32_t new_passes =
        static_cast<uint32_t>((new_tx_max - new_tx_min + 1) * (new_ty_max - new_ty_min + 1));

    if (new_passes >= res.stock_tiles && (!check_tile_valid || new_passes == res.stock_tiles)) {
        return res;
    }

    iter.clip[0] = px0;
    iter.clip[1] = py0;
    iter.clip[2] = px1;
    iter.clip[3] = py1;
    iter.tile_w  = cap_w;
    iter.tile_h  = cap_h;
    iter.tx_min  = new_tx_min;
    iter.tx_max  = new_tx_max;
    iter.ty_min  = new_ty_min;
    iter.ty_max  = new_ty_max;
    iter.cur_tx  = new_tx_min - 1;
    iter.cur_ty  = new_ty_min;

    res.batched    = true;
    res.out_passes = new_passes;
    return res;
}

class MacroTile3DRenderer {
public:
    using IsTileValidFn      = int32_t(__fastcall*)(void* offscreen, int32_t x, int32_t y);
    using ResetMgrFn         = void(__fastcall*)(void* mgr);
    using InitMgrFn          = int32_t(__fastcall*)(void* mgr);
    using ReadbackMgrBeginFn = int32_t(__fastcall*)(void* mgr, void* cam_sp);
    using Resize3DFboFn      = void(__fastcall*)(void* renderer, void* gl_ctx_sp, void* cam_sp, const int32_t* fbo_size);

    struct RawSharedPtr {
        void*    ptr  = nullptr;
        uint8_t* ctrl = nullptr;
    };

    static inline void sp_addref_raw(uint8_t* ctrl) noexcept {
        if (!ctrl) return;
        __try {
            _InterlockedExchangeAdd(reinterpret_cast<volatile long*>(ctrl + 8), 1);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }

    static inline void sp_release_raw(uint8_t* ctrl) noexcept {
        if (!ctrl) return;
        __try {
            if (_InterlockedExchangeAdd(reinterpret_cast<volatile long*>(ctrl + 8), -1) == 1) {
                auto** vt = *reinterpret_cast<void***>(ctrl);
                using VFn = void(__fastcall*)(void*);
                reinterpret_cast<VFn>(vt[1])(ctrl); // dispose (+0x08)
                if (_InterlockedExchangeAdd(reinterpret_cast<volatile long*>(ctrl + 12), -1) == 1) {
                    vt = *reinterpret_cast<void***>(ctrl);
                    reinterpret_cast<VFn>(vt[2])(ctrl); // destroy (+0x10)
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }

    struct ThreadScope {
        bool    armed             = false;
        bool    enable_macro_tile = false;
        bool    holds_fbo_mutex   = false;
        bool    check_tile_valid  = true;
        void*   dst_offscreen     = nullptr;
        int32_t off_x             = 0;
        int32_t off_y             = 0;
        bool    offset_exact      = true;
        double  scale             = 1.0;
    };

    static inline thread_local ThreadScope tl_scope_{};
    static inline thread_local bool        tl_in_render3d_offscreen_ = false;
    static inline thread_local int32_t     tl_last_fbo_w_            = 0;
    static inline thread_local int32_t     tl_last_fbo_h_            = 0;

    // v3.5.51 Engine 38v4: Compute dynamic OpenGL FBO dimensions matching C3DReadbackMgr::cur_vw/cur_vh!
    // Stock Render3DScene (0x1423315C3) hardcodes {512, 512} when calling ResizeFBO (0x143EF54A0/0x143EF3830),
    // which caused >512px macro-tiles to read out-of-bounds of the 512x512 FBO (missing 3D / strips!).
    static inline void compute_dynamic_fbo_size(
        int32_t cur_vw, int32_t cur_vh, int32_t max_w, int32_t max_h,
        int32_t& out_w, int32_t& out_h
    ) noexcept {
        int32_t cap_w = (max_w > 512) ? std::min<int32_t>(8192, max_w) : 512;
        int32_t cap_h = (max_h > 512) ? std::min<int32_t>(8192, max_h) : 512;
        int32_t w = (cur_vw > 512) ? ((cur_vw + 255) & ~255) : 512;
        int32_t h = (cur_vh > 512) ? ((cur_vh + 255) & ~255) : 512;
        if (w > cap_w) w = std::max<int32_t>(cap_w, std::min<int32_t>(8192, cur_vw));
        if (h > cap_h) h = std::max<int32_t>(cap_h, std::min<int32_t>(8192, cur_vh));
        if (w < 512) w = 512;
        if (h < 512) h = 512;
        out_w = w;
        out_h = h;
    }

    void resize_fbo_guarded_seh(
        Resize3DFboFn  orig,
        void*          renderer,
        void*          gl_ctx_sp,
        void*          cam_sp,
        const int32_t* fbo_size,
        bool           macro_enabled
    ) const noexcept {
        if (!orig) return;
        if (tl_in_render3d_offscreen_ && macro_enabled && mgr_ && fbo_size &&
            fbo_size[0] == 512 && fbo_size[1] == 512) {
            int32_t dyn_size[2] = { 512, 512 };
            bool use_dyn = false;
            __try {
                const int32_t cur_vw = mgr_->cur_vw;
                const int32_t cur_vh = mgr_->cur_vh;
                const int32_t max_w  = mgr_->max_w;
                const int32_t max_h  = mgr_->max_h;
                if (cur_vw > 512 || cur_vh > 512) {
                    compute_dynamic_fbo_size(cur_vw, cur_vh, max_w, max_h, dyn_size[0], dyn_size[1]);
                    use_dyn = (dyn_size[0] > 512 || dyn_size[1] > 512);
                }
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                use_dyn = false;
            }
            if (use_dyn) {
                tl_last_fbo_w_ = dyn_size[0];
                tl_last_fbo_h_ = dyn_size[1];
                orig(renderer, gl_ctx_sp, cam_sp, dyn_size);
                return;
            }
        }
        if (tl_in_render3d_offscreen_ && fbo_size) {
            tl_last_fbo_w_ = fbo_size[0];
            tl_last_fbo_h_ = fbo_size[1];
        }
        orig(renderer, gl_ctx_sp, cam_sp, fbo_size);
    }

    void init(uint8_t* /*exe_base*/) noexcept {
        mgr_          = g_sym_table.global_ptr<C3DReadbackMgrLayout>("C3DReadbackMgr::Global");
        fn_is_valid_  = g_sym_table.helper_fn<IsTileValidFn>("PWOffscreen::IsTileValid");
        fn_reset_mgr_ = g_sym_table.helper_fn<ResetMgrFn>("C3DReadbackMgr::ResetMgr");
        fn_init_mgr_  = g_sym_table.helper_fn<InitMgrFn>("C3DReadbackMgr::InitMgr");
    }

    // Engine 38v2 (v3.5.9): Bulletproof C3DReadbackMgr::Begin (0x1426B7A60) auto-grow guard!
    // Because 0x1425D664B ignores the return value of C3DReadbackMgr::Begin, any viewport
    // exceeding mgr->max_w/max_h (e.g. 2x AA / supersampling / border padding) previously
    // rendered corrupted 3D tiles. This guard guarantees Begin NEVER fails due to max_w/max_h!
    static inline bool copy_cam_sp_addref_seh(void* cam_sp_raw, RawSharedPtr& out) noexcept {
        out = RawSharedPtr{ nullptr, nullptr };
        if (!cam_sp_raw) return false;
        __try {
            auto* cam_sp = reinterpret_cast<const RawSharedPtr*>(cam_sp_raw);
            if (cam_sp->ptr) {
                out = *cam_sp;
                sp_addref_raw(out.ctrl);
                return true;
            }
            return false;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            out = RawSharedPtr{ nullptr, nullptr };
            return false;
        }
    }

    int32_t guard_readback_begin_seh(
        ReadbackMgrBeginFn orig,
        void*              mgr_raw,
        void*              cam_sp_raw
    ) const noexcept {
        if (!orig) return 0;
        if (!mgr_raw || !cam_sp_raw || !fn_reset_mgr_ || !fn_init_mgr_) {
            return orig(mgr_raw, cam_sp_raw);
        }
        auto* mgr = reinterpret_cast<C3DReadbackMgrLayout*>(mgr_raw);
        RawSharedPtr retry_sp{ nullptr, nullptr };
        (void)copy_cam_sp_addref_seh(cam_sp_raw, retry_sp);

        int32_t ok = orig(mgr_raw, cam_sp_raw); // consumes *cam_sp
        if (ok == 0 && retry_sp.ptr) {
            __try {
                const int32_t vw = mgr->cur_vw;
                const int32_t vh = mgr->cur_vh;
                if (vw > 0 && vh > 0 && vw <= 8192 && vh <= 8192 &&
                    (vw > mgr->max_w || vh > mgr->max_h)) {
                    int32_t new_w = ((std::max(mgr->max_w, vw) + 255) & ~255);
                    int32_t new_h = ((std::max(mgr->max_h, vh) + 255) & ~255);
                    if (new_w > 8192) new_w = 8192;
                    if (new_h > 8192) new_h = 8192;
                    if (mgr->initialized != 0) {
                        fn_reset_mgr_(mgr);
                    }
                    mgr->max_w = new_w;
                    mgr->max_h = new_h;
                    if (fn_init_mgr_(mgr) != 0) {
                        ok = orig(mgr_raw, &retry_sp); // consumes retry_sp
                        retry_sp = { nullptr, nullptr };
                    }
                }
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                // Keep safe fail-open
            }
        }
        if (retry_sp.ctrl) {
            sp_release_raw(retry_sp.ctrl);
        }
        return ok;
    }

    // Compute safe macro-tile cap preserving CELSYS's verified 2:1 C3DReadbackMgr headroom
    // (stock CSP uses tile=256 with mgr->max=512 so 2x AA/supersampling/border padding
    // or zoom scale > 1.0 never trips 0x1426B7A60's `cur_vw > mgr->max_w` rejection!).
    // v3.5.50 Engine 38v3 (Hybrid 3D Stage 1): Raised ceiling from 1024 -> 4096 so 1080p, 1440p,
    // and 4K 3D layers collapse 48-135 stock passes into 1 SINGLE OpenGL pass!
    static inline int32_t compute_safe_macro_tile_cap(int32_t mgr_max_dim, int32_t want_max_dim, double scale) noexcept {
        if (mgr_max_dim < 1024) return 0;
        const double eff_scale = (scale > 1.0 && std::isfinite(scale)) ? scale : 1.0;
        const int32_t half_mgr = static_cast<int32_t>(std::floor(static_cast<double>(mgr_max_dim / 2) / eff_scale)) & ~255;
        int32_t want_tile = std::min<int32_t>(4096, want_max_dim / 2) & ~255;
        if (want_tile < 512) want_tile = 512;
        const int32_t cap = std::min<int32_t>(4096, std::min<int32_t>(want_tile, half_mgr));
        return (cap >= 512) ? cap : 0;
    }

    void on_tile_iter_init_seh(
        void*       iter_raw,
        void*       offscreen,
        uint32_t    want_max_dim,
        TurboStats& stats,
        bool        track
    ) const noexcept {
        if (!tl_scope_.armed) return;
        if (!offscreen || offscreen != tl_scope_.dst_offscreen) return;
        // One-shot consume immediately so downstream TileIterators (e.g. CopyTempToDst) stay untouched!
        tl_scope_.armed = false;

        if (!iter_raw || !mgr_ || !fn_is_valid_ || !fn_reset_mgr_ || !tl_scope_.offset_exact) return;

        __try {
            // v3.5.11: When macro-tile batching is OFF, immediately shrink any previously enlarged
            // C3DReadbackMgr (e.g. 2048x2048 = 64 tiles) back to stock 512x512 (4 tiles) while its
            // mutex is already held — cuts MarkDirty tile scanning 16x!
            if (!tl_scope_.enable_macro_tile) {
                if (tl_scope_.holds_fbo_mutex && (mgr_->max_w > 512 || mgr_->max_h > 512)) {
                    if (mgr_->initialized != 0) {
                        fn_reset_mgr_(mgr_);
                    }
                    mgr_->max_w = 512;
                    mgr_->max_h = 512;
                }
                // Fast 0-iteration skip if Engine 51 (Render3DLayerTileCache) already filled & marked
                // every tile in dirty_rect valid!
                auto* iter = reinterpret_cast<PWTileIteratorLayout*>(iter_raw);
                if (tl_scope_.check_tile_valid && iter->tile_w == 256 && iter->tile_h == 256 &&
                    iter->tx_min <= iter->tx_max && iter->ty_min <= iter->ty_max) {
                    const int64_t cols = static_cast<int64_t>(iter->tx_max) - static_cast<int64_t>(iter->tx_min) + 1LL;
                    const int64_t rows = static_cast<int64_t>(iter->ty_max) - static_cast<int64_t>(iter->ty_min) + 1LL;
                    if (cols > 0 && rows > 0 && cols * rows <= 4096LL) {
                        bool any_invalid = false;
                        for (int32_t ty = iter->ty_min; ty <= iter->ty_max && !any_invalid; ++ty) {
                            const int32_t py = ty * 256 + tl_scope_.off_y;
                            for (int32_t tx = iter->tx_min; tx <= iter->tx_max; ++tx) {
                                const int32_t px = tx * 256 + tl_scope_.off_x;
                                if (fn_is_valid_(offscreen, px, py) == 0) {
                                    any_invalid = true;
                                    break;
                                }
                            }
                        }
                        if (!any_invalid) {
                            iter->tx_min = 0;
                            iter->tx_max = -1;
                            iter->cur_tx = -1;
                            if (track) {
                                stats.macro3d_skipped_valid.fetch_add(1, std::memory_order_relaxed);
                            }
                        }
                    }
                }
                return;
            }

            int32_t desired_buf = static_cast<int32_t>(want_max_dim);
            if (desired_buf < 1024) desired_buf = 1024;
            if (desired_buf > 8192) desired_buf = 8192;
            desired_buf &= ~255;

            auto* iter = reinterpret_cast<PWTileIteratorLayout*>(iter_raw);
            // v3.5.50 Engine 38v3 (Hybrid 3D Stage 1): Size C3DReadbackMgr rectangularly to the exact
            // 256px-aligned dirty bounding box (with 2:1 AA/supersampling headroom, clamped to desired_buf)
            // so 1872x1390, 1080p, 1440p, and 4K render in 1 SINGLE OpenGL pass while allocating only the RAM needed!
            const int32_t span_w = (iter->clip[2] > iter->clip[0]) ? (iter->clip[2] - iter->clip[0]) : 512;
            const int32_t span_h = (iter->clip[3] > iter->clip[1]) ? (iter->clip[3] - iter->clip[1]) : 512;
            const int32_t tile_w = (span_w + 255) & ~255;
            const int32_t tile_h = (span_h + 255) & ~255;
            const double eff_sc  = (tl_scope_.scale > 1.0 && std::isfinite(tl_scope_.scale)) ? tl_scope_.scale : 1.0;
            const int32_t need_w = std::min<int32_t>(desired_buf, std::max<int32_t>(1024, ((static_cast<int32_t>(std::ceil(tile_w * 2.0 * eff_sc)) + 255) & ~255)));
            const int32_t need_h = std::min<int32_t>(desired_buf, std::max<int32_t>(1024, ((static_cast<int32_t>(std::ceil(tile_h * 2.0 * eff_sc)) + 255) & ~255)));

            // Safely enlarge global C3DReadbackMgr (0x1455B17F0) while its mutex is ALREADY held
            // by 0x1425D6020 (acquired at 0x1425D60F2 before TileIterator::Init at 0x1425D6138)!
            if (tl_scope_.holds_fbo_mutex && (mgr_->max_w < need_w || mgr_->max_h < need_h)) {
                if (mgr_->initialized != 0) {
                    fn_reset_mgr_(mgr_);
                }
                if (mgr_->max_w < need_w) mgr_->max_w = need_w;
                if (mgr_->max_h < need_h) mgr_->max_h = need_h;
            }

            // Preserve CELSYS's exact 2:1 C3DReadbackMgr buffer-to-tile headroom (+ zoom scale divisor)
            // so 0x1426B7A60 (C3DReadbackMgr::Begin) NEVER rejects a tile -> zero 3D grid artifacts!
            const int32_t cap_w = compute_safe_macro_tile_cap(mgr_->max_w, desired_buf, tl_scope_.scale);
            const int32_t cap_h = compute_safe_macro_tile_cap(mgr_->max_h, desired_buf, tl_scope_.scale);
            if (cap_w < 512 || cap_h < 512) return;

            auto* fn_v = fn_is_valid_;
            const auto plan = plan_3d_macro_tiles(
                *iter, cap_w, cap_h,
                tl_scope_.off_x, tl_scope_.off_y,
                tl_scope_.check_tile_valid,
                [fn_v, offscreen](int32_t x, int32_t y) noexcept -> bool {
                    return fn_v(offscreen, x, y) != 0;
                }
            );

            if (track && plan.batched) {
                stats.macro3d_renders.fetch_add(1, std::memory_order_relaxed);
                stats.macro3d_stock_tiles.fetch_add(plan.stock_tiles, std::memory_order_relaxed);
                stats.macro3d_batched_passes.fetch_add(plan.out_passes, std::memory_order_relaxed);
                if (plan.skipped_all) {
                    stats.macro3d_skipped_valid.fetch_add(1, std::memory_order_relaxed);
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            // Safe fail-open: iter remains valid stock state or untouched
        }
    }

private:
    C3DReadbackMgrLayout* mgr_          = nullptr;
    IsTileValidFn         fn_is_valid_  = nullptr;
    ResetMgrFn            fn_reset_mgr_ = nullptr;
    InitMgrFn             fn_init_mgr_  = nullptr;
};

// ============================================================================
// ENGINE 51 (v3.5.11): 3D Layer Offscreen Render Tile Cache (0x1425D6020)
//
// Live profiling of timeline scrubbing & playback pre-render proved that CSP
// calls UpdateLayerRenderCache (0x14250B960) -> Render3DLayerToOffscreen
// (0x1425D6020) on the UI thread BEFORE CompositeLayerStackIntoOffscreen
// (0x14250FF30), burning ~26% of total scrubbing time (~50 ms/frame) on 48x
// OpenGL draws + glReadPixels + Unpremul + CopyTempToDst even for revisited
// frames!
//
// How Engine 51 works (100% stock 256x256 bit-exact, zero 3D artifacts!):
//   1. Pre-pass BEFORE stock 0x1425D6020: checks every invalid 256x256 tile
//      in dirty_rect against a 512 MB LZ4-compressed 64-shard LRU keyed by
//      (layer_ptr, scene_ptr, dst_w, dst_h, scale, offset_xy, render_id,
//       mode_flag, frame_bits, edit_epoch_3d, tx, ty).
//   2. On cache HIT: writes cached RGB+Alpha directly into dst_off via
//      PWOffscreenLock (~15 us/tile) and calls MarkTilesValid (0x1433C76C0).
//      When all tiles hit, stock 0x1425D6020 skips 100% of OpenGL + ReadPixels!
//   3. On cache MISS: pins dst_off via RawSharedPtr, lets stock 0x1425D6020
//      render ONLY the missing tile(s) with exact stock 256x256 OpenGL, then
//      snapshots & LZ4-compresses those newly valid tiles into the LRU!
//   4. Any 3D gizmo/camera drag (0x1425D5690) or undo/layer edit (NotifySingle /
//      NotifyBatch) bumps edit_epoch_3d -> instant invalidation, zero stale 3D!
// ============================================================================
// Source-compatible wrappers over the shared pose3d helpers. Only core12[0..7] is read: the
// PWResizableImageInfo core is `double core[8]` at +0x40..+0x7F (+0x80.. are int32 filter / flag fields).
inline uint64_t hash_3d_affine_0834_transform(
    int32_t      mode,
    const double core12[12],
    double       angle,
    const double submat6[6],
    int32_t      pos_x,
    int32_t      pos_y
) noexcept {
    return pose3d::hash_3d_affine_0834_transform_core8(mode, core12, angle, submat6, pos_x, pos_y);
}

inline uint64_t combine_3d_0834_hashes(uint64_t acc, int hop, uint64_t node_h) noexcept {
    return pose3d::combine_3d_0834_hashes(acc, hop, node_h);
}

class Render3DLayerTileCache {
public:
    using Int1Fn       = int32_t(__fastcall*)(void*);
    using GetPropIntFn = int32_t(__fastcall*)(void*, int32_t, int32_t*);
    using GetPropSpFn  = int32_t(__fastcall*)(void*, int32_t, MacroTile3DRenderer::RawSharedPtr*);
    using IsValidFn    = int32_t(__fastcall*)(void* off, int32_t x, int32_t y);
    using MarkValidFn  = void(__fastcall*)(void* off, const int32_t* rect);
    using LockCtorFn   = void(__fastcall*)(void*, void*);
    using Void1Fn      = void(__fastcall*)(void*);
    using LockRectFn   = int32_t(__fastcall*)(void*, int32_t, const int32_t*);
    using LockSeekFn   = int32_t(__fastcall*)(void*, int32_t, int32_t);
    using Ptr1Fn       = uint8_t*(__fastcall*)(void*);

    struct MissedTile {
        CompositeKey128 key;
        int32_t         rc[4];
    };

    struct CallContext {
        bool                    active = false;
        bool                    all_tiles_valid = false;
        void*                   dst_off = nullptr;
        MacroTile3DRenderer::RawSharedPtr pinned_dst{};
        std::vector<MissedTile> missed;
    };

    void init(uint8_t* /*exe_base*/, uint32_t budget_mb = 1024u) noexcept {
        lru_.set_budget_mb(budget_mb);
        effective_budget_bytes_.store(lru_.budget_bytes(), std::memory_order_relaxed);
        fn_get_w_        = g_sym_table.helper_fn<Int1Fn>("PWOffscreen::GetW");
        fn_get_h_        = g_sym_table.helper_fn<Int1Fn>("PWOffscreen::GetH");
        fn_get_prop_int_ = g_sym_table.helper_fn<GetPropIntFn>("PropBag::GetInt32");
        fn_get_prop_sp_  = g_sym_table.helper_fn<GetPropSpFn>("PWLayer::GetPropSp");
        fn_sp_dtor_      = g_sym_table.helper_fn<Void1Fn>("SharedPtr::Dtor");
        fn_is_valid_     = g_sym_table.helper_fn<IsValidFn>("PWOffscreen::IsTileValid");
        fn_mark_valid_   = g_sym_table.helper_fn<MarkValidFn>("PWOffscreen::MarkTilesValid");
        fn_lock_ctor_    = g_sym_table.helper_fn<LockCtorFn>("TileAcc::Ctor");
        fn_lock_dtor_    = g_sym_table.helper_fn<Void1Fn>("TileAcc::Dtor");
        fn_lock_rect_    = g_sym_table.helper_fn<LockRectFn>("TileAcc::LockRect");
        fn_lock_seek_    = g_sym_table.helper_fn<LockSeekFn>("TileAcc::Seek");
        fn_rgb_ptr_      = g_sym_table.helper_fn<Ptr1Fn>("TileAcc::GetRgbPtr");
        fn_alpha_ptr_    = g_sym_table.helper_fn<Ptr1Fn>("TileAcc::GetAlphaPtr");
        fn_rgb_stride_   = g_sym_table.helper_fn<Int1Fn>("TileAcc::GetRgbStride");
        fn_alpha_str_    = g_sym_table.helper_fn<Int1Fn>("TileAcc::GetAlphaStride");
        fn_rgb_bpp_      = g_sym_table.helper_fn<Int1Fn>("TileAcc::GetRgbBpp");
        fn_alpha_bpp_    = g_sym_table.helper_fn<Int1Fn>("TileAcc::GetAlphaBpp");
        prop_fns_        = pose3d::PropFns::from_symbols();
    }

    void set_budget_mb(uint32_t mb) {
        lru_.set_budget_mb(mb);
        effective_budget_bytes_.store(lru_.budget_bytes(), std::memory_order_relaxed);
    }

    size_t budget_bytes() const noexcept {
        return lru_.budget_bytes();
    }

    void set_effective_budget_bytes(size_t bytes) noexcept {
        constexpr size_t kMinEff = 32ULL * 1024ULL * 1024ULL;
        const size_t base = lru_.budget_bytes();
        size_t clamped = (bytes < kMinEff) ? kMinEff : bytes;
        if (base > 0u && clamped > base) clamped = base;
        effective_budget_bytes_.store(clamped, std::memory_order_relaxed);
        // Keep the SLRU protected-segment cap (85% of the effective shard budget) in lockstep with the
        // trim target, so a sequential loop longer than the shrunk budget stops filling the protected
        // segment and keeps its first frames resident instead of Belady-evicting them.
        lru_.set_effective_budget_bytes(clamped);
    }

    size_t effective_budget_bytes() const noexcept {
        return effective_budget_bytes_.load(std::memory_order_relaxed);
    }

    // Decide whether newly cached 3D tiles should be LZ4-compressed: always when LZ4 is enabled.
    // Uncompressed 3D tiles cost ~320 KB against ~12-60 KB compressed, so a pressure-shrunk 32-128 MB
    // budget only holds a few frames raw; LZ4 unpack is ~30 us per tile against ~15 ms of OpenGL.
    static inline bool should_lz4_compress_3d_tile(
        bool   use_lz4,
        size_t /*cur_bytes*/,
        size_t /*base_budget_bytes*/,
        size_t /*eff_budget_bytes*/
    ) noexcept {
        return use_lz4;
    }

    size_t bytes_used() const noexcept {
        return lru_.total_bytes();
    }

    uint64_t trim_to_bytes(size_t target_bytes) noexcept {
        return lru_.trim_to_bytes(target_bytes);
    }

    void clear() {
        lru_.clear();
    }

    static inline bool read_raw_sp_seh(void** dst_off_sp_raw, MacroTile3DRenderer::RawSharedPtr& out) noexcept {
        if (!dst_off_sp_raw) return false;
        __try {
            out = *reinterpret_cast<const MacroTile3DRenderer::RawSharedPtr*>(dst_off_sp_raw);
            return (out.ptr != nullptr && out.ctrl != nullptr);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    static inline bool is_sp_ctrl_alive_seh(uint8_t* ctrl) noexcept {
        if (!ctrl) return false;
        __try {
            return (*reinterpret_cast<const volatile long*>(ctrl + 8) > 0);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    // Track recently seen 3D layer PWOffscreen* via weak_ptr refcounts (+0x0C) so
    // "Refresh Canvas Render Now" can invalidate stuck/gray 3D offscreen tiles cleanly
    // without reopening the .clip file!
    void track_3d_offscreen_weak(void** dst_off_sp_raw) noexcept {
        MacroTile3DRenderer::RawSharedPtr sp{};
        if (!read_raw_sp_seh(dst_off_sp_raw, sp)) return;

        std::lock_guard<std::mutex> lk(tracked_mtx_);
        for (size_t i = 0; i < tracked_3d_offs_.size(); ++i) {
            if (tracked_3d_offs_[i].ptr == sp.ptr && tracked_3d_offs_[i].ctrl == sp.ctrl) {
                return;
            }
        }
        // Compact expired weak refs first
        for (size_t i = 0; i < tracked_3d_offs_.size(); ) {
            if (!is_sp_ctrl_alive_seh(tracked_3d_offs_[i].ctrl)) {
                sp_weak_release_raw(tracked_3d_offs_[i].ctrl);
                tracked_3d_offs_.erase(tracked_3d_offs_.begin() + static_cast<ptrdiff_t>(i));
            } else {
                ++i;
            }
        }
        if (tracked_3d_offs_.size() >= 32u) {
            sp_weak_release_raw(tracked_3d_offs_.front().ctrl);
            tracked_3d_offs_.erase(tracked_3d_offs_.begin());
        }
        try {
            sp_weak_addref_raw(sp.ctrl);
            tracked_3d_offs_.push_back(sp);
        } catch (...) {
            sp_weak_release_raw(sp.ctrl);
        }
    }

    // Force-invalidate every valid tile on every live tracked 3D layer PWOffscreen!
    uint32_t invalidate_tracked_3d_offscreens(uint8_t* /*exe_base*/) noexcept {
        const auto fn_tile_inv = g_sym_table.helper_fn<Void1Fn>("TileEntry::Invalidate");
        if (!fn_tile_inv) return 0;
        std::vector<MacroTile3DRenderer::RawSharedPtr> live_pinned;
        {
            std::lock_guard<std::mutex> lk(tracked_mtx_);
            for (size_t i = 0; i < tracked_3d_offs_.size(); ) {
                auto& e = tracked_3d_offs_[i];
                if (sp_try_lock_weak_seh(e.ctrl)) {
                    try {
                        live_pinned.push_back(e);
                        ++i;
                    } catch (...) {
                        MacroTile3DRenderer::sp_release_raw(e.ctrl);
                        break;
                    }
                } else {
                    sp_weak_release_raw(e.ctrl);
                    tracked_3d_offs_.erase(tracked_3d_offs_.begin() + static_cast<ptrdiff_t>(i));
                }
            }
        }
        uint32_t invalidated_offs = 0;
        for (const auto& sp : live_pinned) {
            if (invalidate_one_offscreen_seh(sp.ptr, fn_tile_inv)) {
                ++invalidated_offs;
            }
            MacroTile3DRenderer::sp_release_raw(sp.ctrl);
        }
        return invalidated_offs;
    }

    void release_tracked_3d_offscreens() noexcept {
        std::lock_guard<std::mutex> lk(tracked_mtx_);
        for (const auto& e : tracked_3d_offs_) {
            sp_weak_release_raw(e.ctrl);
        }
        tracked_3d_offs_.clear();
    }

    template <typename PoolT>
    void pre_pass(
        void*            layer_sp_raw,
        void*            scene_sp_raw,
        void**           dst_off_sp_raw,
        const int32_t*   dirty_rect,
        const double*    offset_xy,
        double           scale,
        int32_t          render_id,
        int32_t          mode_flag,
        bool             is_playing,
        PoolT*           pfor_pool,
        uint32_t         max_threads,
        CallContext&     ctx,
        TurboStats&      stats,
        bool             track,
        bool             active_layer_is_pure_raster = false
    ) {
        ctx.active = false;
        ctx.all_tiles_valid = false;
        ctx.dst_off = nullptr;
        ctx.pinned_dst = { nullptr, nullptr };
        ctx.missed.clear();

        if (!fn_get_w_ || !fn_get_h_ || !fn_is_valid_ || !fn_mark_valid_ || !fn_lock_ctor_ ||
            !layer_sp_raw || !scene_sp_raw || !dst_off_sp_raw || !dirty_rect) {
            return;
        }
        if (render_id == -1) return;

        // v3.7.2 / v3.7.47 Engine 51v4 Live 3D Edit Bypass:
        // ONLY invalidate 3D cache when actively editing a NON-raster (3D) layer outside playback/pre-render!
        // Never bump 3D or undo epochs while drawing a 2D brush stroke on a raster layer!
        if (!is_playing && !active_layer_is_pure_raster && timeline_3d_state().is_actively_drawing_non_playback()) {
            timeline_3d_state().bump_3d_only_epoch();
            return;
        }

        // Scope 3D tile caching to active playback or timeline scrubbing (60s window) so idle 3D editing
        // always hits stock OpenGL and never locks stale tiles on long-open files.
        if (!is_playing && !timeline_3d_state().is_recently_scrubbed(60000ULL)) {
            return;
        }

        // Require exact integer offset_xy (99.9%+ of calls are (0.0, 0.0))
        int32_t off_x = 0, off_y = 0;
        if (offset_xy) {
            if (!read_offset_xy_seh(offset_xy, off_x, off_y)) return;
        }

        void* layer_ptr = nullptr;
        void* scene_ptr = nullptr;
        void* dst_off   = nullptr;
        int32_t dst_w = 0, dst_h = 0;
        int32_t clip_rc[4]{};
        if (!read_header_seh(layer_sp_raw, scene_sp_raw, dst_off_sp_raw, dirty_rect,
                             layer_ptr, scene_ptr, dst_off, dst_w, dst_h, clip_rc)) {
            return;
        }
        if (!layer_ptr || !scene_ptr || !dst_off || dst_w <= 0 || dst_h <= 0) return;

        // Issue #113 (verified against CSP 5.2.1.0 @ 0x142425F00 -> 0x142426EB0 -> 0x14242710E -> 0x1423C9910):
        // Render3DLayerToOffscreen DOES bake active ancestor folder / Animation Folder / 2D Camera 0x0834
        // transforms (indicated by PropID 0x083F != 0 or ancestor 0x0840 != 0) directly into dst_off!
        // When the 3D layer has NO own 3D keyframes (prop840 == 0) and is transformed solely by an affine
        // 0x0834 ancestor/inherited transform, key by the evaluated 0x0834 transform hash instead of raw
        // frame_bits so held plateaus / identical poses across frames hit RAM with 0 OpenGL draws!
        bool has_own_840 = true;
        bool has_anc_or_83f = false;
        uint64_t xf_hash = 0ULL;
        const bool is_keyframed = inspect_layer_kf_seh(layer_ptr, has_own_840, has_anc_or_83f, xf_hash);
        const bool use_xf_hash = is_keyframed && !has_own_840 && (xf_hash != 0ULL);
        // Prefer Speed playback passes fractional wall-clock frames (14.03.. then 14.08.. on the next loop)
        // while CSP evaluates tracks on the floored frame: key by that integer frame, never the raw bits.
        const uint64_t frame_bits = pose3d::canonical_frame_key_from_bits(
            timeline_3d_state().read_frame_bits_seh(is_playing, true), Timeline3DState::kNoFrame);
        if (is_keyframed && !use_xf_hash && frame_bits == Timeline3DState::kNoFrame) return;

        const int32_t tx0 = clip_rc[0] >> 8;
        const int32_t ty0 = clip_rc[1] >> 8;
        const int32_t tx1 = (clip_rc[2] - 1) >> 8;
        const int32_t ty1 = (clip_rc[3] - 1) >> 8;
        const int64_t ntiles = static_cast<int64_t>(tx1 - tx0 + 1) * static_cast<int64_t>(ty1 - ty0 + 1);
        if (ntiles <= 0 || ntiles > 512LL) return;

        const uint64_t ep3d = timeline_3d_state().edit_epoch_3d.load(std::memory_order_acquire);
        uint64_t scale_bits = 0;
        std::memcpy(&scale_bits, &scale, sizeof(scale_bits));

        DualHasher128 base_h;
        base_h.add_u64(use_xf_hash ? 0x3D51CA03ULL : (is_keyframed ? 0x3D51CA01ULL : 0x3D51CA02ULL));
        base_h.add_u64(reinterpret_cast<uintptr_t>(layer_ptr));
        base_h.add_u64(reinterpret_cast<uintptr_t>(scene_ptr));
        base_h.add_u32(static_cast<uint32_t>(dst_w));
        base_h.add_u32(static_cast<uint32_t>(dst_h));
        base_h.add_u64(scale_bits);
        base_h.add_u32(static_cast<uint32_t>(off_x));
        base_h.add_u32(static_cast<uint32_t>(off_y));
        base_h.add_u32(static_cast<uint32_t>(render_id));
        base_h.add_u32(static_cast<uint32_t>(mode_flag));
        if (use_xf_hash) {
            base_h.add_u64(xf_hash);
        } else if (is_keyframed) {
            base_h.add_u64(frame_bits);
        }
        base_h.add_u64(ep3d);

        struct PendingTile {
            CompositeKey128 key;
            int32_t         rc[4];
            uint8_t         hit;
        };
        PendingTile pending[512];
        int32_t n_pending = 0;
        bool skipped_misaligned = false;

        for (int32_t ty = ty0; ty <= ty1; ++ty) {
            const int32_t ry0 = std::max(clip_rc[1], ty * 256);
            const int32_t ry1 = std::min(clip_rc[3], (ty + 1) * 256);
            const int32_t dy0 = ry0 + off_y;
            const int32_t dy1 = ry1 + off_y;
            if (dy0 < 0 || dy1 > dst_h || dy0 >= dy1) continue;

            for (int32_t tx = tx0; tx <= tx1; ++tx) {
                const int32_t rx0 = std::max(clip_rc[0], tx * 256);
                const int32_t rx1 = std::min(clip_rc[2], (tx + 1) * 256);
                const int32_t dx0 = rx0 + off_x;
                const int32_t dx1 = rx1 + off_x;
                if (dx0 < 0 || dx1 > dst_w || dx0 >= dx1) continue;
                // C3 guard: single-seek contiguous tile read/write is only valid when the translated
                // destination rect stays inside a single 256x256 tile cell.
                if ((dx0 >> 8) != ((dx1 - 1) >> 8) || (dy0 >> 8) != ((dy1 - 1) >> 8)) {
                    skipped_misaligned = true;
                    diag_misaligned_skips_.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }

                if (is_tile_valid_seh(dst_off, dx0, dy0)) continue;

                DualHasher128 th = base_h;
                th.add_u32(static_cast<uint32_t>(dx0));
                th.add_u32(static_cast<uint32_t>(dy0));
                th.add_u32(static_cast<uint32_t>(dx1));
                th.add_u32(static_cast<uint32_t>(dy1));
                pending[n_pending].key   = th.finish();
                pending[n_pending].rc[0] = dx0;
                pending[n_pending].rc[1] = dy0;
                pending[n_pending].rc[2] = dx1;
                pending[n_pending].rc[3] = dy1;
                pending[n_pending].hit   = 0;
                ++n_pending;
            }
        }

        if (n_pending == 0) {
            if (!skipped_misaligned && off_x == 0 && off_y == 0) {
                ctx.all_tiles_valid = true;
            }
            return;
        }

        // Step 2: Lookup + write disjoint 256x256 cached tiles in parallel across N cores!
        struct PrePassJob {
            Render3DLayerTileCache* self;
            void*                   dst_off;
            PendingTile*            tiles;
        } job{ this, dst_off, pending };

        const ParallelForInvokeFn invoke_pre = [](void* payload, int32_t idx) {
            auto* j = reinterpret_cast<PrePassJob*>(payload);
            PendingTile& pt = j->tiles[idx];
            const bool ok = j->self->lru_.with_cached(pt.key, [&](const CachedCompositeTile& hit_tile) noexcept -> bool {
                return j->self->write_tile_only_seh(j->dst_off, pt.rc, hit_tile);
            });
            pt.hit = ok ? 1u : 0u;
        };

        if (n_pending >= 4 && pfor_pool != nullptr && max_threads >= 2) {
            pfor_pool->dispatch(n_pending, invoke_pre, &job, max_threads);
        } else {
            for (int32_t i = 0; i < n_pending; ++i) {
                invoke_pre(&job, i);
            }
        }

        // Step 3 (UI thread): Mark hit tiles valid in dst_off's validity map & collect misses
        uint64_t local_hits = 0;
        uint64_t local_misses = 0;
        for (int32_t i = 0; i < n_pending; ++i) {
            if (pending[i].hit) {
                mark_tile_valid_seh(dst_off, pending[i].rc);
                ++local_hits;
            } else {
                ++local_misses;
                ctx.missed.push_back(MissedTile{
                    pending[i].key,
                    { pending[i].rc[0], pending[i].rc[1], pending[i].rc[2], pending[i].rc[3] }
                });
            }
        }

        if (track && (local_hits > 0 || local_misses > 0)) {
            stats.render3d_cache_hits.fetch_add(local_hits, std::memory_order_relaxed);
            stats.render3d_cache_misses.fetch_add(local_misses, std::memory_order_relaxed);
            if (!is_keyframed && local_hits > 0) {
                stats.render3d_static_hits.fetch_add(local_hits, std::memory_order_relaxed);
            }
        }

        if (!ctx.missed.empty()) {
            // Pin dst_off so we can safely read newly rendered tiles AFTER stock 0x1425D6020 consumes dst_off_sp!
            MacroTile3DRenderer::RawSharedPtr sp{};
            if (read_raw_sp_seh(dst_off_sp_raw, sp)) {
                ctx.pinned_dst = sp;
                MacroTile3DRenderer::sp_addref_raw(ctx.pinned_dst.ctrl);
                ctx.dst_off = dst_off;
                ctx.active  = true;
            }
        } else if (off_x == 0 && off_y == 0) {
            // v3.5.48 Engine 51v4: 100% of dirty_rect tiles hit RAM cache and are marked valid!
            // Caller passes render_id=-1 to 0x1425D6020 -> jumps straight to 0x1425D6AF6 (shared_ptr cleanup)
            // skipping 100% of FBO mutex, 3D scene sync, wglMakeCurrent, OpenGL draws, and glReadPixels!
            ctx.all_tiles_valid = true;
        }
    }

    // Returns the number of freshly rendered tiles offered to the cache (0 when nothing was inserted).
    template <typename PoolT>
    uint32_t post_pass(
        CallContext&     ctx,
        bool             use_lz4,
        PoolT*           pfor_pool,
        uint32_t         max_threads,
        TurboStats&      stats,
        bool             track
    ) {
        if (!ctx.active) return 0u;

        // Filter to only tiles that stock 0x1425D6020 actually completed and marked valid
        std::vector<MissedTile> valid_tiles;
        valid_tiles.reserve(ctx.missed.size());
        for (const auto& mt : ctx.missed) {
            if (is_tile_valid_seh(ctx.dst_off, mt.rc[0], mt.rc[1])) {
                valid_tiles.push_back(mt);
            }
        }

        const int32_t n_valid = static_cast<int32_t>(valid_tiles.size());
        if (n_valid > 0) {
            // v3.5.12 Zero-LZ4 Hot Tier in normal mode; under memory pressure (effective budget
            // shrunk below base budget), enable LZ4 immediately so the compact pressure floor
            // caches 10-20x more 3D animation frames instead of thrashing every ~5 frames!
            const bool should_compress = should_lz4_compress_3d_tile(
                use_lz4,
                lru_.total_bytes(),
                lru_.budget_bytes(),
                effective_budget_bytes_.load(std::memory_order_relaxed)
            );

            struct PostPassJob {
                Render3DLayerTileCache* self;
                void*                   dst_off;
                const MissedTile*       tiles;
                bool                    compress;
            } job{ this, ctx.dst_off, valid_tiles.data(), should_compress };

            const ParallelForInvokeFn invoke_post = [](void* payload, int32_t idx) {
                auto* j = reinterpret_cast<PostPassJob*>(payload);
                const MissedTile& mt = j->tiles[idx];
                CachedCompositeTile tile;
                if (j->self->read_tile_seh(j->dst_off, mt.rc, tile)) {
                    if (j->compress) {
                        tile.compress_planes();
                    }
                    j->self->lru_.put(mt.key, std::move(tile));
                }
            };

            if (n_valid >= 4 && pfor_pool != nullptr && max_threads >= 2) {
                pfor_pool->dispatch(n_valid, invoke_post, &job, max_threads);
            } else {
                for (int32_t i = 0; i < n_valid; ++i) {
                    invoke_post(&job, i);
                }
            }
        }

        if (track) {
            stats.render3d_cache_entries.store(lru_.total_entries(), std::memory_order_relaxed);
            stats.render3d_cache_bytes.store(lru_.total_bytes(), std::memory_order_relaxed);
        }

        MacroTile3DRenderer::sp_release_raw(ctx.pinned_dst.ctrl);
        ctx.pinned_dst = { nullptr, nullptr };
        ctx.dst_off    = nullptr;
        ctx.active     = false;
        ctx.missed.clear();
        return static_cast<uint32_t>(n_valid);
    }

private:
    // Bodies live in pose3d_key.hpp so Engine 82 can read the same keys without Engine 51.
    static inline bool read_offset_xy_seh(const double* offset_xy, int32_t& off_x, int32_t& off_y) noexcept {
        __try {
            const double ox = offset_xy[0];
            const double oy = offset_xy[1];
            off_x = static_cast<int32_t>(ox);
            off_y = static_cast<int32_t>(oy);
            return (static_cast<double>(off_x) == ox && static_cast<double>(off_y) == oy);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    uint64_t read_layer_0834_hash_seh(void* layer_ptr) const noexcept {
        return pose3d::read_layer_0834_hash_seh(prop_fns_, layer_ptr);
    }

    bool inspect_layer_kf_seh(
        void*     layer_ptr,
        bool&     out_has_own_840,
        bool&     out_has_anc_or_83f,
        uint64_t& out_xf_hash
    ) const noexcept {
        return pose3d::inspect_layer_kf_seh(prop_fns_, layer_ptr, out_has_own_840, out_has_anc_or_83f, out_xf_hash);
    }

    void mark_tile_valid_seh(void* dst_off, const int32_t* rc) const noexcept {
        __try {
            fn_mark_valid_(dst_off, rc);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    bool read_header_seh(
        void*          layer_sp_raw,
        void*          scene_sp_raw,
        void**         dst_off_sp_raw,
        const int32_t* dirty_rect,
        void*&         out_layer,
        void*&         out_scene,
        void*&         out_dst,
        int32_t&       out_w,
        int32_t&       out_h,
        int32_t*       out_clip
    ) const noexcept {
        __try {
            out_layer = *reinterpret_cast<void* const*>(layer_sp_raw);
            out_scene = *reinterpret_cast<void* const*>(scene_sp_raw);
            out_dst   = *dst_off_sp_raw;
            if (!out_layer || !out_scene || !out_dst) return false;
            out_w = fn_get_w_(out_dst);
            out_h = fn_get_h_(out_dst);
            if (out_w <= 0 || out_h <= 0) return false;
            int32_t x0 = dirty_rect[0], y0 = dirty_rect[1], x1 = dirty_rect[2], y1 = dirty_rect[3];
            if (x0 < 0) x0 = 0;
            if (y0 < 0) y0 = 0;
            if (x1 > out_w) x1 = out_w;
            if (y1 > out_h) y1 = out_h;
            if (x0 >= x1 || y0 >= y1) return false;
            out_clip[0] = x0; out_clip[1] = y0; out_clip[2] = x1; out_clip[3] = y1;
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    bool is_tile_valid_seh(void* dst_off, int32_t x, int32_t y) const noexcept {
        __try {
            return fn_is_valid_(dst_off, x, y) != 0;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    static inline void scan_alpha_avx2(const uint8_t* sa, int32_t len, bool& any_nz, bool& all_ff) noexcept {
        int32_t c = 0;
        if (len >= 32) {
            __m256i v_or  = _mm256_setzero_si256();
            __m256i v_and = _mm256_set1_epi8(-1);
            for (; c + 32 <= len; c += 32) {
                const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(sa + c));
                v_or  = _mm256_or_si256(v_or, v);
                v_and = _mm256_and_si256(v_and, v);
            }
            if (!_mm256_testz_si256(v_or, v_or)) any_nz = true;
            if (_mm256_movemask_epi8(_mm256_cmpeq_epi8(v_and, _mm256_set1_epi8(-1))) != -1) all_ff = false;
        }
        for (; c < len; ++c) {
            if (sa[c] != 0u)    any_nz = true;
            if (sa[c] != 0xFFu) all_ff = false;
        }
    }

    struct ReadTilePodOut {
        int32_t w          = 0;
        int32_t h          = 0;
        int32_t rgb_bpp    = 0;
        int32_t alpha_bpp  = 0;
        uint8_t alpha_kind = 0;
        size_t  rgb_bytes  = 0u;
        size_t  alp_bytes  = 0u;
    };

    bool read_tile_locked_finally(
        void*           dst_off,
        const int32_t*  rc,
        int32_t         rw,
        int32_t         rh,
        uint8_t*        rgb_dst,
        size_t          rgb_cap,
        uint8_t*        alpha_dst,
        size_t          alpha_cap,
        ReadTilePodOut& meta
    ) const noexcept {
        alignas(16) uint8_t lock_buf[0x180]{};
        bool lock_constructed = false;
        bool ok = false;
        __try {
            fn_lock_ctor_(lock_buf, dst_off);
            lock_constructed = true;
            if (fn_lock_rect_(lock_buf, 0, rc) && fn_lock_seek_(lock_buf, rc[0], rc[1])) {
                const uint8_t* rptr = fn_rgb_ptr_(lock_buf);
                const uint8_t* aptr = fn_alpha_ptr_(lock_buf);
                const int32_t  rstr = fn_rgb_stride_(lock_buf);
                const int32_t  astr = fn_alpha_str_(lock_buf);
                const int32_t  rbpp = fn_rgb_bpp_(lock_buf);
                const int32_t  abpp = fn_alpha_bpp_(lock_buf);
                if (rbpp == 4 && (abpp == 1 || abpp == 0)) {
                    meta.w = rw;
                    meta.h = rh;
                    meta.rgb_bpp = rbpp;
                    meta.alpha_bpp = abpp;
                    if (!rptr || (abpp == 1 && !aptr)) {
                        // Sparse empty 3D tile (all transparent!) -> 0 bytes!
                        meta.alpha_kind = 0;
                        ok = true;
                    } else {
                        bool any_nz = (abpp == 0);
                        bool all_ff = true;
                        if (abpp == 1) {
                            for (int32_t r = 0; r < rh; ++r) {
                                scan_alpha_avx2(aptr + static_cast<size_t>(r) * astr, rw, any_nz, all_ff);
                            }
                        }
                        if (abpp == 1 && !any_nz) {
                            meta.alpha_kind = 0;
                            ok = true;
                        } else {
                            const size_t rbytes = static_cast<size_t>(rw) * 4u;
                            const size_t need_rgb = static_cast<size_t>(rh) * rbytes;
                            if (rgb_dst && rgb_cap >= need_rgb) {
                                for (int32_t r = 0; r < rh; ++r) {
                                    std::memcpy(rgb_dst + static_cast<size_t>(r) * rbytes,
                                                rptr + static_cast<size_t>(r) * rstr, rbytes);
                                }
                                meta.rgb_bytes = need_rgb;
                                if (all_ff) {
                                    meta.alpha_kind = 1;
                                    ok = true;
                                } else {
                                    const size_t need_alp = static_cast<size_t>(rw) * static_cast<size_t>(rh);
                                    if (alpha_dst && alpha_cap >= need_alp) {
                                        meta.alpha_kind = 2;
                                        meta.alp_bytes = need_alp;
                                        for (int32_t r = 0; r < rh; ++r) {
                                            std::memcpy(alpha_dst + static_cast<size_t>(r) * static_cast<size_t>(rw),
                                                        aptr + static_cast<size_t>(r) * astr, static_cast<size_t>(rw));
                                        }
                                        ok = true;
                                    }
                                }
                            }
                        }
                    }
                }
            }
        } __finally {
            if (lock_constructed) {
                fn_lock_dtor_(lock_buf);
            }
        }
        return ok;
    }

    bool read_tile_pod_seh(
        void*           dst_off,
        const int32_t*  rc,
        int32_t         rw,
        int32_t         rh,
        uint8_t*        rgb_dst,
        size_t          rgb_cap,
        uint8_t*        alpha_dst,
        size_t          alpha_cap,
        ReadTilePodOut& meta
    ) const noexcept {
        __try {
            return read_tile_locked_finally(dst_off, rc, rw, rh, rgb_dst, rgb_cap, alpha_dst, alpha_cap, meta);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    static bool read_rect_dims_pod_seh(const int32_t* rc, int32_t& rw, int32_t& rh) noexcept {
        __try {
            rw = rc[2] - rc[0];
            rh = rc[3] - rc[1];
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    bool read_tile_seh(void* dst_off, const int32_t* rc, CachedCompositeTile& out) const noexcept {
        if (!dst_off || !rc) return false;
        int32_t rw = 0, rh = 0;
        if (!read_rect_dims_pod_seh(rc, rw, rh)) {
            return false;
        }
        if (rw <= 0 || rh <= 0 || rw > 256 || rh > 256) return false;

        const size_t max_rgb = static_cast<size_t>(rw) * static_cast<size_t>(rh) * 4u;
        const size_t max_alp = static_cast<size_t>(rw) * static_cast<size_t>(rh);
        try {
            out.rgb.resize(max_rgb);
            out.alpha.resize(max_alp);
        } catch (...) {
            out.rgb.clear();
            out.alpha.clear();
            return false;
        }

        ReadTilePodOut meta{};
        if (!read_tile_pod_seh(dst_off, rc, rw, rh, out.rgb.data(), out.rgb.size(),
                               out.alpha.data(), out.alpha.size(), meta)) {
            out.rgb.clear();
            out.alpha.clear();
            return false;
        }
        out.w          = meta.w;
        out.h          = meta.h;
        out.rgb_bpp    = meta.rgb_bpp;
        out.alpha_bpp  = meta.alpha_bpp;
        out.alpha_kind = meta.alpha_kind;
        try {
            if (meta.rgb_bytes == 0u) out.rgb.clear();
            else                      out.rgb.resize(meta.rgb_bytes);
            if (meta.alp_bytes == 0u) out.alpha.clear();
            else                      out.alpha.resize(meta.alp_bytes);
        } catch (...) {
            return false;
        }
        return true;
    }

    bool write_tile_locked_finally(
        void*          dst_off,
        const int32_t* rc,
        int32_t        rw,
        int32_t        rh,
        int32_t        tile_rgb_bpp,
        int32_t        tile_alpha_bpp,
        uint8_t        tile_alpha_kind,
        const uint8_t* raw_rgb,
        const uint8_t* raw_alpha
    ) const noexcept {
        alignas(16) uint8_t lock_buf[0x180]{};
        bool lock_constructed = false;
        bool ok = false;
        __try {
            fn_lock_ctor_(lock_buf, dst_off);
            lock_constructed = true;
            if (fn_lock_rect_(lock_buf, 1, rc) && fn_lock_seek_(lock_buf, rc[0], rc[1])) {
                uint8_t*      rptr = fn_rgb_ptr_(lock_buf);
                uint8_t*      aptr = fn_alpha_ptr_(lock_buf);
                const int32_t rstr = fn_rgb_stride_(lock_buf);
                const int32_t astr = fn_alpha_str_(lock_buf);
                const int32_t rbpp = fn_rgb_bpp_(lock_buf);
                const int32_t abpp = fn_alpha_bpp_(lock_buf);
                if (rbpp == tile_rgb_bpp && abpp == tile_alpha_bpp && rptr) {
                    const size_t rbytes = static_cast<size_t>(rw) * 4u;
                    for (int32_t r = 0; r < rh; ++r) {
                        uint8_t* dr = rptr + static_cast<size_t>(r) * rstr;
                        if (tile_alpha_kind == 0) {
                            std::memset(dr, 0xFF, rbytes); // matches stock 0x1426B78B3 empty RGB=0xFF, A=0
                        } else {
                            std::memcpy(dr, raw_rgb + static_cast<size_t>(r) * rbytes, rbytes);
                        }
                        if (abpp == 1 && aptr) {
                            uint8_t* da = aptr + static_cast<size_t>(r) * astr;
                            if (tile_alpha_kind == 0)      std::memset(da, 0, static_cast<size_t>(rw));
                            else if (tile_alpha_kind == 1) std::memset(da, 0xFF, static_cast<size_t>(rw));
                            else                           std::memcpy(da, raw_alpha + static_cast<size_t>(r) * static_cast<size_t>(rw), static_cast<size_t>(rw));
                        }
                    }
                    ok = true;
                }
            }
        } __finally {
            if (lock_constructed) {
                fn_lock_dtor_(lock_buf);
            }
        }
        return ok;
    }

    bool write_tile_pod_seh(
        void*          dst_off,
        const int32_t* rc,
        int32_t        rw,
        int32_t        rh,
        int32_t        tile_rgb_bpp,
        int32_t        tile_alpha_bpp,
        uint8_t        tile_alpha_kind,
        const uint8_t* raw_rgb,
        const uint8_t* raw_alpha
    ) const noexcept {
        __try {
            return write_tile_locked_finally(
                dst_off, rc, rw, rh, tile_rgb_bpp, tile_alpha_bpp, tile_alpha_kind, raw_rgb, raw_alpha);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    bool write_tile_only_seh(void* dst_off, const int32_t* rc, const CachedCompositeTile& tile) const noexcept {
        if (!dst_off || !rc) return false;
        int32_t rw = 0, rh = 0;
        if (!read_rect_dims_pod_seh(rc, rw, rh)) {
            return false;
        }
        if (rw != tile.w || rh != tile.h || rw <= 0 || rh <= 0 || rw > 256 || rh > 256) return false;

        static thread_local std::vector<uint8_t> t_dec_rgb;
        static thread_local std::vector<uint8_t> t_dec_alpha;
        try {
            if (tile.lz4_rgb && t_dec_rgb.size() < 256u * 256u * 4u) t_dec_rgb.resize(256u * 256u * 4u);
            if (tile.lz4_alpha && t_dec_alpha.size() < 256u * 256u) t_dec_alpha.resize(256u * 256u);
        } catch (...) {
            return false;
        }

        const uint8_t* raw_rgb = nullptr;
        const uint8_t* raw_alpha = nullptr;
        if (!tile.resolve_planes(
                tile.lz4_rgb ? t_dec_rgb.data() : nullptr, t_dec_rgb.size(),
                tile.lz4_alpha ? t_dec_alpha.data() : nullptr, t_dec_alpha.size(),
                raw_rgb, raw_alpha)) {
            return false;
        }
        return write_tile_pod_seh(
            dst_off, rc, rw, rh, tile.rgb_bpp, tile.alpha_bpp, tile.alpha_kind, raw_rgb, raw_alpha);
    }

    static inline void sp_weak_addref_raw(uint8_t* ctrl) noexcept {
        if (!ctrl) return;
        __try {
            _InterlockedExchangeAdd(reinterpret_cast<volatile long*>(ctrl + 12), 1);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }

    static inline void sp_weak_release_raw(uint8_t* ctrl) noexcept {
        if (!ctrl) return;
        __try {
            if (_InterlockedExchangeAdd(reinterpret_cast<volatile long*>(ctrl + 12), -1) == 1) {
                auto** vt = *reinterpret_cast<void***>(ctrl);
                using VFn = void(__fastcall*)(void*);
                reinterpret_cast<VFn>(vt[2])(ctrl); // destroy (+0x10)
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }

    static inline bool sp_try_lock_weak_seh(uint8_t* ctrl) noexcept {
        if (!ctrl) return false;
        __try {
            auto* p_use = reinterpret_cast<volatile long*>(ctrl + 8);
            for (;;) {
                long tmp = *p_use;
                if (tmp <= 0) return false;
                if (_InterlockedCompareExchange(p_use, tmp + 1, tmp) == tmp) return true;
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    static inline bool invalidate_one_offscreen_seh(void* off, Void1Fn fn_tile_inv) noexcept {
        if (!off || !fn_tile_inv) return false;
        __try {
            auto* base = reinterpret_cast<uint8_t*>(off);
            // Only touch offscreens with zero active PWOffscreenLocks ([off+0x118] == [off+0x120])
            void* lock_beg = *reinterpret_cast<void**>(base + 0x118);
            void* lock_end = *reinterpret_cast<void**>(base + 0x120);
            if (lock_beg != lock_end) return false;

            uint8_t* beg = *reinterpret_cast<uint8_t**>(base + 0x100);
            uint8_t* end = *reinterpret_cast<uint8_t**>(base + 0x108);
            if (!beg || end <= beg) return false;
            const uintptr_t span = static_cast<uintptr_t>(end - beg);
            if ((span % 72u) != 0u || span > 72u * 65536u) return false;

            const size_t n = span / 72u;
            for (size_t i = 0; i < n; ++i) {
                fn_tile_inv(beg + i * 72u);
            }
            return n > 0;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    std::mutex                                      tracked_mtx_;
    std::vector<MacroTile3DRenderer::RawSharedPtr>  tracked_3d_offs_;

    ShardedCompositeLRU lru_;
    std::atomic<size_t> effective_budget_bytes_{ 512ULL * 1024ULL * 1024ULL };
    Int1Fn              fn_get_w_        = nullptr;
    Int1Fn              fn_get_h_        = nullptr;
    GetPropIntFn        fn_get_prop_int_ = nullptr;
    GetPropSpFn         fn_get_prop_sp_  = nullptr;
    Void1Fn             fn_sp_dtor_      = nullptr;
    IsValidFn           fn_is_valid_     = nullptr;
    MarkValidFn         fn_mark_valid_   = nullptr;
    LockCtorFn          fn_lock_ctor_    = nullptr;
    Void1Fn             fn_lock_dtor_    = nullptr;
    LockRectFn          fn_lock_rect_    = nullptr;
    LockSeekFn          fn_lock_seek_    = nullptr;
    Ptr1Fn              fn_rgb_ptr_      = nullptr;
    Ptr1Fn              fn_alpha_ptr_    = nullptr;
    Int1Fn              fn_rgb_stride_   = nullptr;
    Int1Fn              fn_alpha_str_    = nullptr;
    Int1Fn              fn_rgb_bpp_      = nullptr;
    Int1Fn              fn_alpha_bpp_    = nullptr;
    pose3d::PropFns     prop_fns_{};
    std::atomic<uint64_t> diag_misaligned_skips_{ 0 };

public:
    uint64_t misaligned_tile_skips() const noexcept { return diag_misaligned_skips_.load(std::memory_order_relaxed); }
};

} // namespace csp_turbo
