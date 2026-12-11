#pragma once

#include "csp_symbol_table.hpp"

#include "config_and_stats.hpp"
#include "ui_turbo_engines.hpp"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <new>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace csp_turbo {

// ============================================================================
// ENGINE 62 (v3.5.52, Experimental): Large Folder Paste Batch Coalescer
// + Zero-Atomic Iterative Layer-Tree Walkers
//
// Live flight-recorder root-cause (15s large-folder copy/paste freeze):
//   PasteLayerSubtreeRecursive (0x142EC54E0) recursively pastes every single
//   subfolder and child layer, calling InsertLayerIntoDocument (0x1429E54B0)
//   for each node. On EVERY SINGLE child layer, stock CSP synchronously runs
//   4 whole-document O(N) UI/index rebuilds (= O(N^2) total!):
//     1) 0x142A060C0(doc, flag)    : Rebuilds entire Timeline track list & emits TimelineChanged
//     2) 0x1429BD700(doc)          : Rebuilds entire Layer Panel row tree from root
//     3) 0x142A70A80(doc_ctrl)     : Re-scans all layers in document for 3D/special index
//     4) 0x141C1DD80(self, ev)     : Broadcasts 50+ toolbar/menu UpdateCommandState signals
//     5) 0x1429F3580(doc, parent)  : Fires LayerAdded signal for the same parent folder N times
//
//   While tl_paste_depth > 0 (inside PasteLayerSubtreeRecursive), Engine 62
//   coalesces all redundant whole-document rebuilds & duplicate per-parent
//   LayerAdded notifications, then flushes them ONCE synchronously before the
//   outermost PasteLayerSubtreeRecursive returns (100% identical final state!).
//
//   Engine 62b/62c also replace CSP's recursive shared_ptr-by-value tree walks
//   CollectSelectedLayersRecursive (0x1422AE6D0) and CountLayersRecursive
//   (0x1422ADB30) with zero-atomic iterative DFS walkers.
// ============================================================================
class FolderPasteTurbo {
public:
    using PasteSubtreeFn = void*(__fastcall*)(
        uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
        uint64_t a5, uint64_t a6, uint64_t a7, uint64_t a8,
        uint64_t a9, uint64_t a10, uint64_t a11, uint64_t a12,
        uint64_t a13, uint64_t a14
    );
    using OuterPasteVecFn = int32_t(__fastcall*)(
        uint64_t a1, uint64_t a2, uint64_t a3, uint32_t a4,
        uint64_t a5, uint64_t a6, uint64_t a7, uint64_t a8,
        uint64_t a9
    );
    using OuterPasteClipFn = void*(__fastcall*)(
        uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
        uint32_t a5
    );
    using SyncTimelineFn         = void(__fastcall*)(void* doc, int32_t notify_canvas);
    using RebuildLayerPanelsFn   = void(__fastcall*)(void* doc);
    using Rebuild3DIndexFn       = void(__fastcall*)(void* doc_ctrl);
    using CmdUiBroadcastFn       = void(__fastcall*)(void* self, const void* ev);
    using NotifyChildrenFn       = void(__fastcall*)(void* doc, BoostSharedPtr* parent_sp_by_val);
    using CollectSelectedFn      = void(__fastcall*)(BoostSharedPtr* sp_by_val, int32_t include_inherited, int32_t visible_only, StdVecSharedPtr* out_vec);
    using CountLayersFn          = int32_t(__fastcall*)(BoostSharedPtr* sp_by_val, int32_t exclude_flag_100);
    using VecEmplaceReallocFn    = void*(__fastcall*)(StdVecSharedPtr* vec, BoostSharedPtr* pos, const BoostSharedPtr* item);

    struct SyncTimelineEntry {
        void*   doc           = nullptr;
        int32_t notify_canvas = 0;
    };
    struct CmdBroadcastEntry {
        void*    self  = nullptr;
        uint32_t ev_id = 0;
    };
    struct NotifyChildrenEntry {
        void*          doc       = nullptr;
        BoostSharedPtr parent_sp = { nullptr, nullptr };
    };

    struct BatchState {
        static constexpr uint32_t kMaxDocs      = 16;
        static constexpr uint32_t kMaxCmds      = 256;
        static constexpr uint32_t kMaxParents   = 1024;

        uint32_t paste_depth          = 0;
        bool     flushing_layer_added = false;
        uint32_t paste_nodes_in_batch = 0;
        uint32_t swap_tiles_in_batch  = 0;

        SyncTimelineEntry   sync_tl[kMaxDocs]{};
        uint32_t            sync_tl_n = 0;
        uint32_t            sync_tl_coalesced = 0;

        void*               layer_panels[kMaxDocs]{};
        uint32_t            layer_panels_n = 0;
        uint32_t            layer_panels_coalesced = 0;

        void*               idx_3d[kMaxDocs]{};
        uint32_t            idx_3d_n = 0;
        uint32_t            idx_3d_coalesced = 0;

        CmdBroadcastEntry   cmds[kMaxCmds]{};
        uint32_t            cmds_n = 0;
        uint32_t            cmds_coalesced = 0;

        NotifyChildrenEntry parents[kMaxParents]{};
        uint32_t            parents_n = 0;
        uint32_t            parents_coalesced = 0;

        void reset_counts() noexcept {
            sync_tl_n = 0;          sync_tl_coalesced = 0;
            layer_panels_n = 0;     layer_panels_coalesced = 0;
            idx_3d_n = 0;           idx_3d_coalesced = 0;
            cmds_n = 0;             cmds_coalesced = 0;
            parents_n = 0;          parents_coalesced = 0;
            paste_nodes_in_batch = 0;
            swap_tiles_in_batch = 0;
        }
    };

    struct Telemetry {
        std::atomic<uint64_t> paste_batches{0};
        std::atomic<uint64_t> paste_nodes{0};
        std::atomic<uint64_t> sync_tl_coalesced{0};
        std::atomic<uint64_t> layer_panels_coalesced{0};
        std::atomic<uint64_t> idx_3d_coalesced{0};
        std::atomic<uint64_t> cmds_coalesced{0};
        std::atomic<uint64_t> parents_coalesced{0};
        std::atomic<uint64_t> fast_count_calls{0};
        std::atomic<uint64_t> fast_collect_calls{0};
        std::atomic<uint64_t> swap_fast_zlib_calls{0};
        std::atomic<uint64_t> swap_fast_zlib_bytes_in{0};
        std::atomic<uint64_t> swap_fast_zlib_bytes_out{0};
    };

    void init(uint8_t* /*exe_base*/) noexcept {
        fn_vec_emplace_realloc_ = g_sym_table.helper_fn<VecEmplaceReallocFn>("VecSharedLayer::EmplaceRealloc");
    }

    void bind_originals(
        SyncTimelineFn       orig_sync_tl,
        RebuildLayerPanelsFn orig_layer_panels,
        Rebuild3DIndexFn     orig_idx_3d,
        CmdUiBroadcastFn     orig_cmd_ui,
        NotifyChildrenFn     orig_notify_children
    ) noexcept {
        orig_sync_tl_         = orig_sync_tl;
        orig_layer_panels_    = orig_layer_panels;
        orig_idx_3d_          = orig_idx_3d;
        orig_cmd_ui_          = orig_cmd_ui;
        orig_notify_children_ = orig_notify_children;
    }

    static inline std::unique_ptr<BatchState>& tls_slot() noexcept {
        static thread_local std::unique_ptr<BatchState> s_tls_ptr;
        return s_tls_ptr;
    }

    static inline BatchState& tls() noexcept {
        auto& p = tls_slot();
        if (!p) p.reset(new BatchState());
        return *p;
    }

    static inline bool is_deferring_whole_doc() noexcept {
        const auto& p = tls_slot();
        if (!p) return false;
        return p->paste_depth > 0 || p->flushing_layer_added;
    }

    static inline bool is_in_paste_batch() noexcept {
        const auto& p = tls_slot();
        return p && p->paste_depth > 0;
    }

    void note_swap_zlib_tile(uint32_t raw_bytes, uint32_t comp_bytes) noexcept {
        telemetry_.swap_fast_zlib_calls.fetch_add(1, std::memory_order_relaxed);
        telemetry_.swap_fast_zlib_bytes_in.fetch_add(raw_bytes, std::memory_order_relaxed);
        telemetry_.swap_fast_zlib_bytes_out.fetch_add(comp_bytes, std::memory_order_relaxed);
        const auto& p = tls_slot();
        if (p && p->paste_depth > 0) {
            ++p->swap_tiles_in_batch;
        }
    }

    // Generic RAII paste-batch scope shared by OuterPasteVec (0x1408103D0),
    // OuterPasteClip (0x1408EFFA0), and PasteLayerSubtreeRecursive (0x142EC54E0).
    template <typename CallFn, typename LogFn>
    auto run_in_paste_scope(
        bool      enable_coalesce,
        bool      count_as_node,
        CallFn&&  call_fn,
        LogFn&&   log_fn
    ) {
        BatchState& st = tls();
        if (!enable_coalesce && st.paste_depth == 0) {
            return call_fn();
        }

        const bool outermost = (st.paste_depth == 0);
        LARGE_INTEGER t0{}, t1{}, freq{};
        if (outermost) {
            st.reset_counts();
            QueryPerformanceCounter(&t0);
        }
        ++st.paste_depth;
        if (count_as_node) {
            ++st.paste_nodes_in_batch;
        }

        struct ScopeGuard {
            BatchState* st;
            bool        outermost;
            bool        committed = false;
            ~ScopeGuard() {
                // CRITICAL: Only decrement on abnormal/exception unwind!
                // Normal exit decrements paste_depth once right before flush_deferred().
                if (!committed) {
                    if (st->paste_depth > 0) --st->paste_depth;
                    if (outermost) {
                        st->flushing_layer_added = false;
                        for (uint32_t i = 0; i < st->parents_n; ++i) {
                            if (st->parents[i].parent_sp.ctrl) {
                                RTDynamicCastVtableCache::sp_release(st->parents[i].parent_sp.ctrl);
                                st->parents[i].parent_sp = { nullptr, nullptr };
                            }
                        }
                        st->reset_counts();
                    }
                }
            }
        } guard{ &st, outermost, false };

        auto ret = call_fn();

        guard.committed = true;
        if (st.paste_depth > 0) --st.paste_depth;

        if (outermost) {
            const uint32_t nodes      = st.paste_nodes_in_batch;
            const uint32_t swap_tiles = st.swap_tiles_in_batch;
            flush_deferred(st);
            QueryPerformanceCounter(&t1);
            QueryPerformanceFrequency(&freq);
            const double ms = (freq.QuadPart > 0)
                ? (static_cast<double>(t1.QuadPart - t0.QuadPart) * 1000.0 / static_cast<double>(freq.QuadPart))
                : 0.0;
            if (nodes >= 2u || swap_tiles > 0u || ms >= 25.0) {
                char buf[320];
                std::snprintf(
                    buf, sizeof(buf),
                    "[Paste-E62] nodes=%u ms=%.2f swap_zlib=%u coalesced(parents=%u timeline=%u panel=%u 3d_idx=%u cmd_ui=%u)",
                    nodes, ms, swap_tiles,
                    st.parents_coalesced, st.sync_tl_coalesced,
                    st.layer_panels_coalesced, st.idx_3d_coalesced, st.cmds_coalesced
                );
                log_fn(buf);
            }
            st.reset_counts();
        }
        return ret;
    }

    // Scope wrapper around PasteLayerSubtreeRecursive (0x142EC54E0)
    template <typename LogFn>
    void* run_paste_subtree(
        PasteSubtreeFn orig,
        bool           enable_coalesce,
        uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
        uint64_t a5, uint64_t a6, uint64_t a7, uint64_t a8,
        uint64_t a9, uint64_t a10, uint64_t a11, uint64_t a12,
        uint64_t a13, uint64_t a14,
        LogFn&& log_fn
    ) {
        return run_in_paste_scope(
            enable_coalesce, true,
            [&]() { return orig(a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, a12, a13, a14); },
            log_fn
        );
    }

    // Outer paste scope #1: PasteLayersFromVector (0x1408103D0)
    template <typename LogFn>
    int32_t run_outer_paste_vec(
        OuterPasteVecFn orig,
        bool            enable_coalesce,
        uint64_t a1, uint64_t a2, uint64_t a3, uint32_t a4,
        uint64_t a5, uint64_t a6, uint64_t a7, uint64_t a8,
        uint64_t a9,
        LogFn&& log_fn
    ) {
        return run_in_paste_scope(
            enable_coalesce, false,
            [&]() { return orig(a1, a2, a3, a4, a5, a6, a7, a8, a9); },
            log_fn
        );
    }

    // Outer paste scope #2: PasteClipboardDocument (0x1408EFFA0)
    template <typename LogFn>
    void* run_outer_paste_clip(
        OuterPasteClipFn orig,
        bool             enable_coalesce,
        uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
        uint32_t a5,
        LogFn&& log_fn
    ) {
        return run_in_paste_scope(
            enable_coalesce, false,
            [&]() { return orig(a1, a2, a3, a4, a5); },
            log_fn
        );
    }

    // Hook 62a: SyncTimelineTracksAndNotify (0x142A060C0)
    void on_sync_timeline(SyncTimelineFn orig, void* doc, int32_t notify_canvas) {
        BatchState& st = tls();
        if (!is_deferring_whole_doc() || !doc) {
            orig(doc, notify_canvas);
            return;
        }
        for (uint32_t i = 0; i < st.sync_tl_n; ++i) {
            if (st.sync_tl[i].doc == doc) {
                if (notify_canvas) st.sync_tl[i].notify_canvas = notify_canvas;
                ++st.sync_tl_coalesced;
                telemetry_.sync_tl_coalesced.fetch_add(1, std::memory_order_relaxed);
                return;
            }
        }
        if (st.sync_tl_n < BatchState::kMaxDocs) {
            st.sync_tl[st.sync_tl_n++] = { doc, notify_canvas };
            return;
        }
        orig(doc, notify_canvas);
    }

    // Hook 62b: RebuildAllLayerPanelViews (0x1429BD700)
    void on_rebuild_layer_panels(RebuildLayerPanelsFn orig, void* doc) {
        BatchState& st = tls();
        if (!is_deferring_whole_doc() || !doc) {
            orig(doc);
            return;
        }
        for (uint32_t i = 0; i < st.layer_panels_n; ++i) {
            if (st.layer_panels[i] == doc) {
                ++st.layer_panels_coalesced;
                telemetry_.layer_panels_coalesced.fetch_add(1, std::memory_order_relaxed);
                return;
            }
        }
        if (st.layer_panels_n < BatchState::kMaxDocs) {
            st.layer_panels[st.layer_panels_n++] = doc;
            return;
        }
        orig(doc);
    }

    // Hook 62c: Rebuild3DSpecialLayerIndex (0x142A70A80)
    void on_rebuild_3d_index(Rebuild3DIndexFn orig, void* doc_ctrl) {
        BatchState& st = tls();
        if (!is_deferring_whole_doc() || !doc_ctrl) {
            orig(doc_ctrl);
            return;
        }
        for (uint32_t i = 0; i < st.idx_3d_n; ++i) {
            if (st.idx_3d[i] == doc_ctrl) {
                ++st.idx_3d_coalesced;
                telemetry_.idx_3d_coalesced.fetch_add(1, std::memory_order_relaxed);
                return;
            }
        }
        if (st.idx_3d_n < BatchState::kMaxDocs) {
            st.idx_3d[st.idx_3d_n++] = doc_ctrl;
            return;
        }
        orig(doc_ctrl);
    }

    // Hook 62d: CommandUIUpdateBroadcaster (0x141C1DD80)
    // Verified: ONLY reads ev_id = *(uint32_t*)((uint8_t*)ev + 8) via 0x1406D3090!
    void on_cmd_ui_broadcast(CmdUiBroadcastFn orig, void* self, const void* ev) {
        BatchState& st = tls();
        if (!is_deferring_whole_doc() || !self || !ev) {
            orig(self, ev);
            return;
        }
        const uint32_t ev_id = *reinterpret_cast<const uint32_t*>(
            reinterpret_cast<const uint8_t*>(ev) + 8
        );
        for (uint32_t i = 0; i < st.cmds_n; ++i) {
            if (st.cmds[i].self == self && st.cmds[i].ev_id == ev_id) {
                ++st.cmds_coalesced;
                telemetry_.cmds_coalesced.fetch_add(1, std::memory_order_relaxed);
                return;
            }
        }
        if (st.cmds_n < BatchState::kMaxCmds) {
            st.cmds[st.cmds_n++] = { self, ev_id };
            return;
        }
        orig(self, ev);
    }

    // Hook 62e: NotifyChildrenChanged (0x1429F3580)
    // ABI: parent_sp is passed by value; callee releases parent_sp->ctrl!
    void on_notify_children_changed(NotifyChildrenFn orig, void* doc, BoostSharedPtr* parent_sp) {
        BatchState& st = tls();
        if (st.paste_depth == 0 || !doc || !parent_sp) {
            orig(doc, parent_sp);
            return;
        }
        for (uint32_t i = 0; i < st.parents_n; ++i) {
            if (st.parents[i].doc == doc && st.parents[i].parent_sp.ptr == parent_sp->ptr) {
                // Exact by-value ABI: release duplicate parent_sp->ctrl!
                if (parent_sp->ctrl) {
                    RTDynamicCastVtableCache::sp_release(parent_sp->ctrl);
                }
                ++st.parents_coalesced;
                telemetry_.parents_coalesced.fetch_add(1, std::memory_order_relaxed);
                return;
            }
        }
        if (st.parents_n < BatchState::kMaxParents) {
            // Transfer ownership of parent_sp's refcount into deferred list (released on replay!).
            st.parents[st.parents_n++] = { doc, *parent_sp };
            return;
        }
        orig(doc, parent_sp);
    }

    // Hook 62f: Zero-Atomic Iterative CountLayersRecursive (0x1422ADB30)
    // ABI: sp_by_val is passed by value; callee releases sp_by_val->ctrl before returning!
    int32_t fast_count_layers(BoostSharedPtr* sp_by_val, int32_t exclude_flag_100) noexcept {
        if (!sp_by_val || !sp_by_val->ptr) {
            if (sp_by_val && sp_by_val->ctrl) {
                RTDynamicCastVtableCache::sp_release(sp_by_val->ctrl);
            }
            return 0;
        }
        telemetry_.fast_count_calls.fetch_add(1, std::memory_order_relaxed);

        const uint8_t* local_stack[256];
        std::vector<const uint8_t*> heap_stack;
        uint32_t sp_top = 0;
        local_stack[sp_top++] = reinterpret_cast<const uint8_t*>(sp_by_val->ptr);

        int32_t total = 0;
        while (sp_top > 0 || !heap_stack.empty()) {
            const uint8_t* cur = nullptr;
            if (!heap_stack.empty()) {
                cur = heap_stack.back();
                heap_stack.pop_back();
            } else {
                cur = local_stack[--sp_top];
            }
            if (!cur) continue;

            const uint32_t f160 = *reinterpret_cast<const uint32_t*>(cur + 0x160);
            if (!exclude_flag_100 || (f160 & 0x100u) == 0u) {
                ++total;
            }

            // Dynamic PWLayer children vector from CspSymbolTable
            const auto* c_beg = *reinterpret_cast<const BoostSharedPtr* const*>(cur + g_csp_structs.pwlayer_children_beg);
            const auto* c_end = *reinterpret_cast<const BoostSharedPtr* const*>(cur + g_csp_structs.pwlayer_children_end);
            if (c_beg && c_end > c_beg) {
                for (const BoostSharedPtr* it = c_beg; it < c_end; ++it) {
                    if (!it->ptr) continue;
                    const auto* child = reinterpret_cast<const uint8_t*>(it->ptr);
                    if (sp_top < 256u) {
                        local_stack[sp_top++] = child;
                    } else {
                        heap_stack.push_back(child);
                    }
                }
            }
        }

        if (sp_by_val->ctrl) {
            RTDynamicCastVtableCache::sp_release(sp_by_val->ctrl);
        }
        return total;
    }

    // Hook 62g: Zero-Atomic Iterative CollectSelectedLayersRecursive (0x1422AE6D0)
    // ABI: sp_by_val is passed by value; callee releases sp_by_val->ctrl before returning!
    // Exact pre-order traversal matching stock 0x1422AE6D0 child order (0..N-1).
    void fast_collect_selected(
        BoostSharedPtr*  sp_by_val,
        int32_t          include_inherited,
        int32_t          visible_only,
        StdVecSharedPtr* out_vec
    ) noexcept {
        if (!sp_by_val || !sp_by_val->ptr || !out_vec) {
            if (sp_by_val && sp_by_val->ctrl) {
                RTDynamicCastVtableCache::sp_release(sp_by_val->ctrl);
            }
            return;
        }
        telemetry_.fast_collect_calls.fetch_add(1, std::memory_order_relaxed);

        // Compute ancestor flag-0x16C ONCE for the root node; propagate O(1) down DFS!
        bool root_anc_16c = false;
        if (include_inherited) {
            const auto* anc = reinterpret_cast<const uint8_t*>(sp_by_val->ptr);
            int guard = 0;
            while (++guard <= 128) {
                if ((anc[0x16C] & 1u) != 0u) { root_anc_16c = true; break; }
                // Dynamic PWLayer parent weak_ptr from CspSymbolTable
                const auto* ctrl = *reinterpret_cast<const uint8_t* const*>(anc + g_csp_structs.pwlayer_parent_ctrl);
                if (!ctrl || *reinterpret_cast<const int32_t*>(ctrl + 8) <= 0) break;
                anc = *reinterpret_cast<const uint8_t* const*>(anc + g_csp_structs.pwlayer_parent_px);
                if (!anc) break;
            }
        }

        struct Frame {
            BoostSharedPtr sp;
            bool           anc_16c;
        };
        Frame local_stack[256];
        std::vector<Frame> heap_stack;
        uint32_t sp_top = 0;
        local_stack[sp_top++] = { *sp_by_val, root_anc_16c };

        while (sp_top > 0 || !heap_stack.empty()) {
            Frame fr;
            if (!heap_stack.empty()) {
                fr = heap_stack.back();
                heap_stack.pop_back();
            } else {
                fr = local_stack[--sp_top];
            }
            const auto* cur = reinterpret_cast<const uint8_t*>(fr.sp.ptr);
            if (!cur) continue;

            if (visible_only) {
                // Match stock: 0x1422A2A40(cur) != 0 && 0x1422A1F00(cur) == 0
                if ((*reinterpret_cast<const uint32_t*>(cur + 0x170) & 1u) == 0u) continue;
                const uint32_t f174 = *reinterpret_cast<const uint32_t*>(cur + 0x174);
                const uint32_t f168 = *reinterpret_cast<const uint32_t*>(cur + 0x168);
                if ((((f174 & 1u) | f168) & 3u) != 0u) continue;
            }

            const bool self_16c = (*reinterpret_cast<const uint32_t*>(cur + 0x16C) & 1u) != 0u;
            const bool has_16c  = self_16c || fr.anc_16c;
            if (self_16c || (include_inherited && has_16c)) {
                if (out_vec->end != out_vec->cap) {
                    out_vec->end->ptr  = fr.sp.ptr;
                    out_vec->end->ctrl = fr.sp.ctrl;
                    if (fr.sp.ctrl) {
                        RTDynamicCastVtableCache::sp_addref(fr.sp.ctrl);
                    }
                    ++out_vec->end;
                } else if (fn_vec_emplace_realloc_) {
                    fn_vec_emplace_realloc_(out_vec, out_vec->end, &fr.sp);
                }
            }

            // Dynamic PWLayer children vector from CspSymbolTable
            const auto* c_beg = *reinterpret_cast<const BoostSharedPtr* const*>(cur + g_csp_structs.pwlayer_children_beg);
            const auto* c_end = *reinterpret_cast<const BoostSharedPtr* const*>(cur + g_csp_structs.pwlayer_children_end);
            if (c_beg && c_end > c_beg) {
                // Push in reverse so LIFO pops in exact stock 0..N-1 pre-order!
                for (const BoostSharedPtr* it = c_end; it > c_beg; ) {
                    --it;
                    if (!it->ptr) continue;
                    if (sp_top < 256u) {
                        local_stack[sp_top++] = { *it, has_16c };
                    } else {
                        heap_stack.push_back({ *it, has_16c });
                    }
                }
            }
        }

        if (sp_by_val->ctrl) {
            RTDynamicCastVtableCache::sp_release(sp_by_val->ctrl);
        }
    }

    const Telemetry& telemetry() const noexcept { return telemetry_; }

private:
    void flush_deferred(BatchState& st) {
        telemetry_.paste_batches.fetch_add(1, std::memory_order_relaxed);
        telemetry_.paste_nodes.fetch_add(st.paste_nodes_in_batch, std::memory_order_relaxed);

        // Phase 1: Replay unique per-parent NotifyChildrenChanged calls while keeping
        // whole-document UI rebuilds coalesced until Phase 2!
        if (st.parents_n > 0 && orig_notify_children_) {
            st.flushing_layer_added = true;
            for (uint32_t i = 0; i < st.parents_n; ++i) {
                NotifyChildrenEntry e = st.parents[i];
                st.parents[i].parent_sp = { nullptr, nullptr };
                if (e.doc) {
                    orig_notify_children_(e.doc, &e.parent_sp);
                } else if (e.parent_sp.ctrl) {
                    RTDynamicCastVtableCache::sp_release(e.parent_sp.ctrl);
                }
            }
            st.flushing_layer_added = false;
        }

        // Phase 2: Replay each unique whole-document rebuild ONCE in dependency order!
        if (orig_sync_tl_) {
            for (uint32_t i = 0; i < st.sync_tl_n; ++i) {
                if (st.sync_tl[i].doc) {
                    orig_sync_tl_(st.sync_tl[i].doc, st.sync_tl[i].notify_canvas);
                }
            }
        }
        if (orig_idx_3d_) {
            for (uint32_t i = 0; i < st.idx_3d_n; ++i) {
                if (st.idx_3d[i]) {
                    orig_idx_3d_(st.idx_3d[i]);
                }
            }
        }
        if (orig_layer_panels_) {
            for (uint32_t i = 0; i < st.layer_panels_n; ++i) {
                if (st.layer_panels[i]) {
                    orig_layer_panels_(st.layer_panels[i]);
                }
            }
        }
        if (orig_cmd_ui_) {
            struct FakeEventIdOnly {
                uint64_t pad0;
                uint32_t id;
                uint32_t pad1;
            };
            for (uint32_t i = 0; i < st.cmds_n; ++i) {
                if (st.cmds[i].self) {
                    FakeEventIdOnly ev{ 0, st.cmds[i].ev_id, 0 };
                    orig_cmd_ui_(st.cmds[i].self, &ev);
                }
            }
        }
    }

    VecEmplaceReallocFn  fn_vec_emplace_realloc_ = nullptr;
    SyncTimelineFn       orig_sync_tl_           = nullptr;
    RebuildLayerPanelsFn orig_layer_panels_      = nullptr;
    Rebuild3DIndexFn     orig_idx_3d_            = nullptr;
    CmdUiBroadcastFn     orig_cmd_ui_            = nullptr;
    NotifyChildrenFn     orig_notify_children_   = nullptr;
    Telemetry            telemetry_{};
};

} // namespace csp_turbo
