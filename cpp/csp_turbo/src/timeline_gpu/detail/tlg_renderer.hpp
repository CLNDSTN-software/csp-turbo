#pragma once
// Engine 83 (GPU Timeline) — D3D11 two-surface pipeline (audit P0-1 / P0-2 / P1-1 / P1-13 / P1-16).
//
//   1. Clear Under RT (opaque) and Compose RT to exactly (0,0,0,0).
//   2. Ruler pass   -> Under   (harvested [bar+0x318], A = 255), scissored to each claim.
//   3. Playhead     -> Under   (band + line, UNDER the Body), d re-read from the ruler source (no framebuffer fetch).
//   4. Composite    -> Compose (Load() Under + straight-alpha Body, CSP integer dA == 255 formula, A = 255).
//   5. Temp Loop    -> Compose (opaque solid prims from temp_loop_prims()), scissored to each claim.
//   6. CopyResource Compose -> swapchain backbuffer, Present1(0, 0).
//
// Every presented pixel is A == 255 or (0,0,0,0): passes 2..5 are scissored to the claim set, the Compose clear is
// exact zero, and pass 5 is opaque. Resources are keyed to the shared device's device_gen; no raw device / context
// pointer is ever cached across frames (every call receives them), and the full pipeline state is bound per frame
// (ClearState before and after) because the immediate context is shared with Engines 72 / 82.
// INTERNAL: include only from cpp/csp_turbo/src/timeline_gpu/.

#include "tlg_scene.hpp"
#include "tlg_shaders_dxbc.hpp"

#include <d3d11.h>
#include <dxgi1_2.h>
#include <dxgi1_3.h>

#include <cstdint>
#include <cstring>
#include <vector>

namespace csp_turbo::tlg {

template <typename T> inline void safe_release(T*& p) noexcept { if (p) { p->Release(); p = nullptr; } }

struct alignas(16) TlgCBData {
    int32_t  dst[4];
    int32_t  src[4];
    int32_t  band[4];
    int32_t  ph[4];
    uint32_t cols[4];
    uint32_t solid[4];
    int32_t  src_vp[4];   // PR 3: src_off_x, src_off_y, vp_w, vp_h (overscan sample window)
};
static_assert(sizeof(TlgCBData) == 112, "TlgCB layout must match tlg_shaders.hlsl");

inline uint32_t colorref_to_rgb(COLORREF c) noexcept {
    return (static_cast<uint32_t>(GetRValue(c)) << 16) | (static_cast<uint32_t>(GetGValue(c)) << 8) | GetBValue(c);
}

class Renderer {
public:
    enum class Src : uint8_t { Ruler = 0, Body = 1 };

    Renderer() = default;
    Renderer(const Renderer&) = delete;
    Renderer& operator=(const Renderer&) = delete;
    ~Renderer() {
        if (!process_detaching_) release_all();
    }

    // I-TEARDOWN: called on DLL_PROCESS_DETACH(process_terminating=true) so static destruction never
    // calls COM Release() / CloseHandle() under the Windows loader lock after d3d11/dxgi detach.
    void mark_process_detaching() noexcept {
        process_detaching_ = true;
    }

    uint64_t device_gen() const noexcept { return gen_; }
    bool     has_frame() const noexcept { return compose_ != nullptr; }
    int32_t  width() const noexcept { return w_; }
    int32_t  height() const noexcept { return h_; }
    IDXGISwapChain1* swap_chain() const noexcept { return swap_; }
    ID3D11Texture2D* compose_texture() const noexcept { return compose_; }
    bool     has_source(Src s) const noexcept { return src_tex(s) != nullptr; }
    void     source_dims(Src s, int32_t& w, int32_t& h) const noexcept {
        w = (s == Src::Ruler) ? ruler_w_ : body_w_;
        h = (s == Src::Ruler) ? ruler_h_ : body_h_;
    }
    uint64_t uploads(Src s) const noexcept { return s == Src::Ruler ? ruler_uploads_ : body_uploads_; }

    // Live bytes actually allocated (reported into Engine 82's ledger and the VRAM budget).
    uint64_t vram_bytes() const noexcept {
        auto sz = [](int32_t a, int32_t b) noexcept { return (a > 0 && b > 0) ? static_cast<uint64_t>(a) * b * 4ULL : 0ULL; };
        uint64_t t = 0ULL;
        if (swap_)     t += sz(w_, h_) * kSwapBuffers;
        if (under_)    t += sz(w_, h_);
        if (compose_)  t += sz(w_, h_);
        if (ruler_tex_) t += sz(ruler_w_, ruler_h_);
        if (body_tex_)  t += sz(body_w_, body_h_);
        if (stage_)    t += sz(stage_w_, static_cast<int32_t>(kParityRows));
        return t;
    }

    // The device behind any resource we still hold (AddRef'd; caller releases), or nullptr. Used for Trim() so a
    // teardown never asks the presenter to (re)create a device it already released.
    ID3D11Device* held_device() const noexcept {
        ID3D11DeviceChild* r = compose_ ? static_cast<ID3D11DeviceChild*>(compose_)
                             : under_ ? static_cast<ID3D11DeviceChild*>(under_)
                             : ruler_tex_ ? static_cast<ID3D11DeviceChild*>(ruler_tex_)
                             : body_tex_ ? static_cast<ID3D11DeviceChild*>(body_tex_)
                             : vs_ ? static_cast<ID3D11DeviceChild*>(vs_) : nullptr;
        if (!r) return nullptr;
        ID3D11Device* d = nullptr;
        r->GetDevice(&d);
        return d;
    }

    // Releases everything when the shared device generation moved (device loss / presenter shutdown).
    bool check_gen(uint64_t gen) noexcept {
        if (gen_ != 0ULL && gen_ != gen) { release_all(); ++gen_changes_; }
        return true;
    }
    uint64_t gen_changes() const noexcept { return gen_changes_; }

    bool ensure_pipeline(ID3D11Device* dev, uint64_t gen) noexcept {
        if (!dev) return false;
        check_gen(gen);
        if (vs_ && ps_ruler_ && ps_playhead_ && ps_composite_ && ps_solid_ && ps_dim_ && cb_ && rs_) { gen_ = gen; return true; }
        release_pipeline();
        bool ok = SUCCEEDED(dev->CreateVertexShader(dxbc::kTlgVS, sizeof(dxbc::kTlgVS), nullptr, &vs_)) &&
                  SUCCEEDED(dev->CreatePixelShader(dxbc::kTlgRulerPS, sizeof(dxbc::kTlgRulerPS), nullptr, &ps_ruler_)) &&
                  SUCCEEDED(dev->CreatePixelShader(dxbc::kTlgPlayheadPS, sizeof(dxbc::kTlgPlayheadPS), nullptr, &ps_playhead_)) &&
                  SUCCEEDED(dev->CreatePixelShader(dxbc::kTlgCompositePS, sizeof(dxbc::kTlgCompositePS), nullptr, &ps_composite_)) &&
                  SUCCEEDED(dev->CreatePixelShader(dxbc::kTlgSolidPS, sizeof(dxbc::kTlgSolidPS), nullptr, &ps_solid_)) &&
                  SUCCEEDED(dev->CreatePixelShader(dxbc::kTlgDimPS, sizeof(dxbc::kTlgDimPS), nullptr, &ps_dim_));
        if (ok) {
            D3D11_BUFFER_DESC bd{};
            bd.ByteWidth = sizeof(TlgCBData);
            bd.Usage = D3D11_USAGE_DYNAMIC;
            bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            ok = SUCCEEDED(dev->CreateBuffer(&bd, nullptr, &cb_));
        }
        if (ok) {
            D3D11_RASTERIZER_DESC rd{};
            rd.FillMode = D3D11_FILL_SOLID;
            rd.CullMode = D3D11_CULL_NONE;
            rd.DepthClipEnable = TRUE;
            rd.ScissorEnable = TRUE;
            ok = SUCCEEDED(dev->CreateRasterizerState(&rd, &rs_));
        }
        if (!ok) { release_pipeline(); return false; }
        gen_ = gen;
        return true;
    }

    // Swapchain (optional: headless tests may skip it) + Under + Compose at the visual size.
    bool ensure_frame(ID3D11Device* dev, int32_t w, int32_t h, bool want_swapchain) noexcept {
        if (!dev || w <= 0 || h <= 0 || w > 16384 || h > 16384) return false;
        if (compose_ && under_ && w == w_ && h == h_ && (swap_ != nullptr) == want_swapchain) return true;
        release_frame();
        D3D11_TEXTURE2D_DESC td{};
        td.Width = static_cast<UINT>(w);
        td.Height = static_cast<UINT>(h);
        td.MipLevels = 1u;
        td.ArraySize = 1u;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1u;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        bool ok = SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &under_)) &&
                  SUCCEEDED(dev->CreateRenderTargetView(under_, nullptr, &under_rtv_)) &&
                  SUCCEEDED(dev->CreateShaderResourceView(under_, nullptr, &under_srv_));
        if (ok) {
            td.BindFlags = D3D11_BIND_RENDER_TARGET;
            ok = SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &compose_)) &&
                 SUCCEEDED(dev->CreateRenderTargetView(compose_, nullptr, &compose_rtv_));
        }
        if (ok && want_swapchain) ok = create_swapchain(dev, w, h);
        if (!ok) { release_frame(); return false; }
        w_ = w; h_ = h;
        return true;
    }

    // Harvested cache upload (straight BGRA8). Re-creates the texture only when the dimensions change.
    bool upload_source(ID3D11Device* dev, ID3D11DeviceContext* ctx, Src which, const uint8_t* bgra,
                       int32_t w, int32_t h, uint32_t pitch) noexcept {
        if (!dev || !ctx || !bgra || w <= 0 || h <= 0) return false;
        ID3D11Texture2D*& tex = (which == Src::Ruler) ? ruler_tex_ : body_tex_;
        ID3D11ShaderResourceView*& srv = (which == Src::Ruler) ? ruler_srv_ : body_srv_;
        int32_t& tw = (which == Src::Ruler) ? ruler_w_ : body_w_;
        int32_t& th = (which == Src::Ruler) ? ruler_h_ : body_h_;
        if (!tex || tw != w || th != h) {
            safe_release(srv); safe_release(tex);
            D3D11_TEXTURE2D_DESC td{};
            td.Width = static_cast<UINT>(w);
            td.Height = static_cast<UINT>(h);
            td.MipLevels = 1u;
            td.ArraySize = 1u;
            td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            td.SampleDesc.Count = 1u;
            td.Usage = D3D11_USAGE_DEFAULT;
            td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            if (FAILED(dev->CreateTexture2D(&td, nullptr, &tex)) ||
                FAILED(dev->CreateShaderResourceView(tex, nullptr, &srv))) {
                safe_release(srv); safe_release(tex); tw = th = 0;
                return false;
            }
            tw = w; th = h;
        }
        ctx->UpdateSubresource(tex, 0u, nullptr, bgra, pitch, 0u);
        if (which == Src::Ruler) ++ruler_uploads_; else ++body_uploads_;
        return true;
    }
    void drop_source(Src which) noexcept {
        if (which == Src::Ruler) { safe_release(ruler_srv_); safe_release(ruler_tex_); ruler_w_ = ruler_h_ = 0; }
        else                     { safe_release(body_srv_);  safe_release(body_tex_);  body_w_ = body_h_ = 0; }
    }

    // Passes 1..5 into the Compose RT. Requires both sources and a frame of f.w x f.h.
    bool render(ID3D11DeviceContext* ctx, const FrameDesc& f) noexcept {
        if (!ctx || !compose_ || !under_ || !ruler_srv_ || !body_srv_ || f.w != w_ || f.h != h_) return false;
        ctx->ClearState();
        bind_common(ctx);
        const float under_clear[4] = { ((f.clear_rgb >> 16) & 255u) / 255.0f, ((f.clear_rgb >> 8) & 255u) / 255.0f,
                                       (f.clear_rgb & 255u) / 255.0f, 1.0f };
        const float zero[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        ctx->ClearRenderTargetView(under_rtv_, under_clear);
        ctx->ClearRenderTargetView(compose_rtv_, zero);
        pass_ruler(ctx, f);
        pass_playhead(ctx, f);
        pass_composite(ctx, f);
        pass_solids(ctx, f);
        ctx->ClearState();
        return true;
    }

    // Pass 4 alone (golden test seam for T2-2; production render() calls the same function).
    bool run_composite_only(ID3D11DeviceContext* ctx, const FrameDesc& f) noexcept {
        if (!ctx || !compose_ || !under_srv_ || !body_srv_) return false;
        ctx->ClearState();
        bind_common(ctx);
        const float zero[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        ctx->ClearRenderTargetView(compose_rtv_, zero);
        pass_composite(ctx, f);
        ctx->ClearState();
        return true;
    }
    // Test seam: write the Under RT directly (T2-2 drives every (d) value through it).
    bool debug_upload_under(ID3D11DeviceContext* ctx, const uint8_t* bgra, uint32_t pitch) noexcept {
        if (!ctx || !under_ || !bgra) return false;
        ctx->UpdateSubresource(under_, 0u, nullptr, bgra, pitch, 0u);
        return true;
    }
    // PR 3 dimming kernel over (dst = Under RT, src = Body source) into Compose (T2-2 dimming golden).
    bool run_dim_only(ID3D11DeviceContext* ctx) noexcept {
        if (!ctx || !compose_ || !under_srv_ || !body_srv_) return false;
        ctx->ClearState();
        bind_common(ctx);
        TlgCBData cb{};
        set_scissor(ctx, RECT{ 0, 0, w_, h_ });
        write_cb(ctx, cb);
        ctx->OMSetRenderTargets(1u, &compose_rtv_, nullptr);
        ID3D11ShaderResourceView* srvs[2] = { body_srv_, under_srv_ };
        ctx->PSSetShaderResources(0u, 2u, srvs);
        ctx->PSSetShader(ps_dim_, nullptr, 0u);
        ctx->Draw(3u, 0u);
        ctx->ClearState();
        return true;
    }

    // Step 6: Compose -> backbuffer (exact copy), then Present1(0, 0). Returns the Present1 HRESULT.
    HRESULT copy_to_backbuffer(ID3D11DeviceContext* ctx) noexcept {
        if (!ctx || !swap_ || !compose_) return E_UNEXPECTED;
        ID3D11Texture2D* bb = nullptr;
        const HRESULT hr = swap_->GetBuffer(0u, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&bb));
        if (FAILED(hr) || !bb) return FAILED(hr) ? hr : E_FAIL;
        ctx->CopyResource(bb, compose_);
        bb->Release();
        return S_OK;
    }
    HRESULT present(bool allow_skip = false) noexcept {
        if (!swap_) return E_UNEXPECTED;
        if (wait_h_) {
            const DWORD w = WaitForSingleObject(wait_h_, allow_skip ? 0u : 100u);
            if (w != WAIT_OBJECT_0) {
                return (w == WAIT_TIMEOUT) ? DXGI_ERROR_WAS_STILL_DRAWING : E_FAIL;
            }
            DXGI_PRESENT_PARAMETERS pp{};
            return swap_->Present1(0u, 0u, &pp);
        }
        DXGI_PRESENT_PARAMETERS pp{};
        return swap_->Present1(0u, allow_skip ? DXGI_PRESENT_DO_NOT_WAIT : 0u, &pp);
    }
    ID3D11Texture2D* backbuffer_for_test() const noexcept {
        if (!swap_) return nullptr;
        ID3D11Texture2D* bb = nullptr;
        swap_->GetBuffer(0u, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&bb));
        return bb;   // caller releases
    }

    // ---- ParityProbe GPU side: copy up to 16 rows of Compose into a staging texture, Map(DO_NOT_WAIT) later ----
    bool begin_readback(ID3D11Device* dev, ID3D11DeviceContext* ctx, const int32_t* rows, uint32_t n) noexcept {
        if (!dev || !ctx || !compose_ || !rows || n == 0u || n > kParityRows) return false;
        if (!stage_ || stage_w_ != w_) {
            safe_release(stage_);
            D3D11_TEXTURE2D_DESC td{};
            td.Width = static_cast<UINT>(w_);
            td.Height = kParityRows;
            td.MipLevels = 1u;
            td.ArraySize = 1u;
            td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            td.SampleDesc.Count = 1u;
            td.Usage = D3D11_USAGE_STAGING;
            td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            if (FAILED(dev->CreateTexture2D(&td, nullptr, &stage_))) { stage_w_ = 0; return false; }
            stage_w_ = w_;
        }
        for (uint32_t i = 0; i < n; ++i) {
            if (rows[i] < 0 || rows[i] >= h_) continue;
            D3D11_BOX box{ 0u, static_cast<UINT>(rows[i]), 0u, static_cast<UINT>(w_), static_cast<UINT>(rows[i] + 1), 1u };
            ctx->CopySubresourceRegion(stage_, 0u, 0u, i, 0u, compose_, 0u, &box);
        }
        stage_rows_ = n;
        return true;
    }
    // Never blocks: DXGI_ERROR_WAS_STILL_DRAWING is returned as-is so the caller retries on a later paint.
    HRESULT try_map_readback(ID3D11DeviceContext* ctx, std::vector<uint8_t>& out) noexcept {
        if (!ctx || !stage_ || stage_rows_ == 0u) return E_UNEXPECTED;
        D3D11_MAPPED_SUBRESOURCE m{};
        const HRESULT hr = ctx->Map(stage_, 0u, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
        if (FAILED(hr)) return hr;
        out.resize(static_cast<size_t>(stage_w_) * stage_rows_ * 4u);
        for (uint32_t r = 0; r < stage_rows_; ++r) {
            std::memcpy(out.data() + static_cast<size_t>(r) * stage_w_ * 4u,
                        static_cast<const uint8_t*>(m.pData) + static_cast<size_t>(r) * m.RowPitch,
                        static_cast<size_t>(stage_w_) * 4u);
        }
        ctx->Unmap(stage_, 0u);
        return S_OK;
    }

    void release_sources() noexcept { drop_source(Src::Ruler); drop_source(Src::Body); }
    void release_frame() noexcept {
        safe_release(compose_rtv_); safe_release(compose_);
        safe_release(under_srv_); safe_release(under_rtv_); safe_release(under_);
        if (wait_h_) { CloseHandle(wait_h_); wait_h_ = nullptr; }
        safe_release(swap_);
        safe_release(stage_); stage_w_ = 0; stage_rows_ = 0u;
        w_ = h_ = 0;
    }
    void release_pipeline() noexcept {
        safe_release(vs_); safe_release(ps_ruler_); safe_release(ps_playhead_); safe_release(ps_composite_);
        safe_release(ps_solid_); safe_release(ps_dim_); safe_release(cb_); safe_release(rs_);
    }
    void release_all() noexcept {
        release_sources();
        release_frame();
        release_pipeline();
        gen_ = 0ULL;
    }

private:
    ID3D11ShaderResourceView* src_srv(Src s) const noexcept { return s == Src::Ruler ? ruler_srv_ : body_srv_; }
    ID3D11Texture2D*          src_tex(Src s) const noexcept { return s == Src::Ruler ? ruler_tex_ : body_tex_; }

    bool create_swapchain(ID3D11Device* dev, int32_t w, int32_t h) noexcept {
        IDXGIDevice* dxgi_dev = nullptr;
        IDXGIAdapter* adapter = nullptr;
        IDXGIFactory2* factory = nullptr;
        HRESULT hr = dev->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgi_dev));
        if (SUCCEEDED(hr)) hr = dxgi_dev->GetAdapter(&adapter);
        if (SUCCEEDED(hr)) hr = adapter->GetParent(__uuidof(IDXGIFactory2), reinterpret_cast<void**>(&factory));
        if (SUCCEEDED(hr)) {
            DXGI_SWAP_CHAIN_DESC1 scd{};
            scd.Width = static_cast<UINT>(w);
            scd.Height = static_cast<UINT>(h);
            scd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            scd.SampleDesc.Count = 1u;
            scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            scd.BufferCount = kSwapBuffers;
            scd.Scaling = DXGI_SCALING_STRETCH;
            scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;  // triple-buffered discard: ~0.1ms Present1, zero VSync stall
            scd.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;   // holes are exact (0,0,0,0); opaque pixels A = 255
            scd.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
            hr = factory->CreateSwapChainForComposition(dev, &scd, nullptr, &swap_);
            if (FAILED(hr)) {
                scd.Flags = 0u;
                hr = factory->CreateSwapChainForComposition(dev, &scd, nullptr, &swap_);
            }
            if (FAILED(hr)) {
                scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
                hr = factory->CreateSwapChainForComposition(dev, &scd, nullptr, &swap_);
            }
            if (SUCCEEDED(hr) && swap_ && (scd.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT)) {
                IDXGISwapChain2* sc2 = nullptr;
                if (SUCCEEDED(swap_->QueryInterface(__uuidof(IDXGISwapChain2), reinterpret_cast<void**>(&sc2))) && sc2) {
                    sc2->SetMaximumFrameLatency(2u);
                    wait_h_ = sc2->GetFrameLatencyWaitableObject();
                    sc2->Release();
                }
            }
        }
        safe_release(factory); safe_release(adapter); safe_release(dxgi_dev);
        return SUCCEEDED(hr) && swap_ != nullptr;
    }

    void bind_common(ID3D11DeviceContext* ctx) noexcept {
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->IASetInputLayout(nullptr);
        ctx->VSSetShader(vs_, nullptr, 0u);
        ctx->GSSetShader(nullptr, nullptr, 0u);
        ctx->HSSetShader(nullptr, nullptr, 0u);
        ctx->DSSetShader(nullptr, nullptr, 0u);
        ctx->RSSetState(rs_);
        ctx->PSSetConstantBuffers(0u, 1u, &cb_);
        ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);   // no fixed-function blending: shaders do exact math
        ctx->OMSetDepthStencilState(nullptr, 0u);
        D3D11_VIEWPORT vp{ 0.0f, 0.0f, static_cast<float>(w_), static_cast<float>(h_), 0.0f, 1.0f };
        ctx->RSSetViewports(1u, &vp);
    }
    static void set_scissor(ID3D11DeviceContext* ctx, const RECT& r) noexcept {
        D3D11_RECT sr{ r.left, r.top, r.right, r.bottom };
        ctx->RSSetScissorRects(1u, &sr);
    }
    void write_cb(ID3D11DeviceContext* ctx, const TlgCBData& d) noexcept {
        D3D11_MAPPED_SUBRESOURCE m{};
        if (SUCCEEDED(ctx->Map(cb_, 0u, D3D11_MAP_WRITE_DISCARD, 0u, &m)) && m.pData) {
            std::memcpy(m.pData, &d, sizeof(d));
            ctx->Unmap(cb_, 0u);
        }
    }
    // vp <= 0 (a hand-built FrameDesc / viewport-only source) samples the whole texture from (0, 0).
    static TlgCBData cb_for_src(const RECT& dst, int32_t cw, int32_t ch, const SrcWindow& win) noexcept {
        TlgCBData cb{};
        cb.dst[0] = dst.left; cb.dst[1] = dst.top; cb.dst[2] = dst.right; cb.dst[3] = dst.bottom;
        cb.src[0] = cw; cb.src[1] = ch;
        const bool has_vp = win.vp_w > 0 && win.vp_h > 0;
        cb.src_vp[0] = has_vp ? win.off_x : 0;
        cb.src_vp[1] = has_vp ? win.off_y : 0;
        cb.src_vp[2] = has_vp ? win.vp_w : cw;
        cb.src_vp[3] = has_vp ? win.vp_h : ch;
        return cb;
    }
    template <typename Fn>
    void for_each_clip(const FrameDesc& f, const RECT& limit, Fn&& fn) noexcept {
        for (uint8_t i = 0; i < f.claims.n; ++i) {
            const RECT r = rc_intersect(f.claims.r[i], limit);
            if (!rc_empty(r)) fn(r);
        }
    }

    void pass_ruler(ID3D11DeviceContext* ctx, const FrameDesc& f) noexcept {
        write_cb(ctx, cb_for_src(f.ruler_dst, ruler_w_, ruler_h_, f.ruler_win));
        ctx->OMSetRenderTargets(1u, &under_rtv_, nullptr);
        ctx->PSSetShaderResources(0u, 1u, &ruler_srv_);
        ctx->PSSetShader(ps_ruler_, nullptr, 0u);
        for_each_clip(f, f.ruler_dst, [&](const RECT& r) noexcept { set_scissor(ctx, r); ctx->Draw(3u, 0u); });
    }
    void pass_playhead(ID3D11DeviceContext* ctx, const FrameDesc& f) noexcept {
        TlgCBData cb = cb_for_src(f.ruler_dst, ruler_w_, ruler_h_, f.ruler_win);
        cb.band[0] = f.ph.band_x0; cb.band[1] = f.ph.band_x1; cb.band[2] = f.ph.line_x0; cb.band[3] = f.ph.line_x1;
        cb.ph[0] = f.ph.y0; cb.ph[1] = f.ph.y1; cb.ph[2] = f.ph.band ? 1 : 0;
        cb.cols[0] = f.ph.band_rgb; cb.cols[1] = f.ph.band_a; cb.cols[2] = f.ph.line_rgb; cb.cols[3] = f.ph.line_a;
        write_cb(ctx, cb);
        const int32_t x0 = f.ph.band ? (std::min)(f.ph.band_x0, f.ph.line_x0) : f.ph.line_x0;
        const int32_t x1 = f.ph.band ? (std::max)(f.ph.band_x1, f.ph.line_x1) : f.ph.line_x1;
        const RECT cols = rc_intersect(RECT{ x0, f.ph.y0, x1, f.ph.y1 }, f.ruler_dst);
        if (rc_empty(cols)) return;
        ctx->OMSetRenderTargets(1u, &under_rtv_, nullptr);
        ctx->PSSetShaderResources(0u, 1u, &ruler_srv_);
        ctx->PSSetShader(ps_playhead_, nullptr, 0u);
        for_each_clip(f, cols, [&](const RECT& r) noexcept { set_scissor(ctx, r); ctx->Draw(3u, 0u); });
    }
    void pass_composite(ID3D11DeviceContext* ctx, const FrameDesc& f) noexcept {
        write_cb(ctx, cb_for_src(f.body_dst, body_w_, body_h_, f.body_win));
        ctx->OMSetRenderTargets(1u, &compose_rtv_, nullptr);
        ID3D11ShaderResourceView* srvs[2] = { body_srv_, under_srv_ };
        ctx->PSSetShaderResources(0u, 2u, srvs);
        ctx->PSSetShader(ps_composite_, nullptr, 0u);
        for_each_clip(f, RECT{ 0, 0, w_, h_ }, [&](const RECT& r) noexcept { set_scissor(ctx, r); ctx->Draw(3u, 0u); });
        ID3D11ShaderResourceView* nulls[2] = { nullptr, nullptr };
        ctx->PSSetShaderResources(0u, 2u, nulls);
    }
    void pass_solids(ID3D11DeviceContext* ctx, const FrameDesc& f) noexcept {
        if (f.loop.n == 0u) return;
        ctx->OMSetRenderTargets(1u, &compose_rtv_, nullptr);
        ctx->PSSetShader(ps_solid_, nullptr, 0u);
        const RECT lim = rc_intersect(f.loop.clip, RECT{ 0, 0, w_, h_ });
        for (uint8_t i = 0; i < f.loop.n; ++i) {
            const RECT r = rc_intersect(f.loop.p[i].rc, lim);
            if (rc_empty(r)) continue;
            TlgCBData cb{};
            cb.solid[0] = colorref_to_rgb(f.loop.p[i].col);
            write_cb(ctx, cb);
            for_each_clip(f, r, [&](const RECT& c) noexcept { set_scissor(ctx, c); ctx->Draw(3u, 0u); });
        }
    }

    uint64_t gen_ = 0ULL, gen_changes_ = 0ULL;
    bool     process_detaching_ = false;
    int32_t  w_ = 0, h_ = 0;
    IDXGISwapChain1*          swap_ = nullptr;
    HANDLE                    wait_h_ = nullptr;
    ID3D11Texture2D*          under_ = nullptr;
    ID3D11RenderTargetView*   under_rtv_ = nullptr;
    ID3D11ShaderResourceView* under_srv_ = nullptr;
    ID3D11Texture2D*          compose_ = nullptr;
    ID3D11RenderTargetView*   compose_rtv_ = nullptr;
    ID3D11Texture2D*          ruler_tex_ = nullptr;
    ID3D11ShaderResourceView* ruler_srv_ = nullptr;
    int32_t                   ruler_w_ = 0, ruler_h_ = 0;
    ID3D11Texture2D*          body_tex_ = nullptr;
    ID3D11ShaderResourceView* body_srv_ = nullptr;
    int32_t                   body_w_ = 0, body_h_ = 0;
    ID3D11Texture2D*          stage_ = nullptr;
    int32_t                   stage_w_ = 0;
    uint32_t                  stage_rows_ = 0u;
    uint64_t                  ruler_uploads_ = 0ULL, body_uploads_ = 0ULL;
    ID3D11VertexShader*       vs_ = nullptr;
    ID3D11PixelShader*        ps_ruler_ = nullptr;
    ID3D11PixelShader*        ps_playhead_ = nullptr;
    ID3D11PixelShader*        ps_composite_ = nullptr;
    ID3D11PixelShader*        ps_solid_ = nullptr;
    ID3D11PixelShader*        ps_dim_ = nullptr;
    ID3D11Buffer*             cb_ = nullptr;
    ID3D11RasterizerState*    rs_ = nullptr;
};

} // namespace csp_turbo::tlg
