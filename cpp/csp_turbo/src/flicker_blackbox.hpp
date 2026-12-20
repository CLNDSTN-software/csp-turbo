#pragma once

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <windows.h>

namespace csp_turbo {

struct BbSample16 {
    uint32_t bgra[16]{};
    double   m6[6]{};
    int32_t  sc[4]{};
    int64_t  scr    = 0LL;
    uint64_t ts_ms  = 0ULL;
    uint64_t cgen   = 0ULL;
    uint64_t tseq   = 0ULL;
    bool     valid  = false;
    bool     has_m6 = false;
    bool     has_scr = false;
};

struct BbDiff {
    uint8_t  bad_pts  = 0u;
    uint8_t  max_ch   = 0u;
    uint16_t mean_abs = 0u;
};

enum class BbVerdict : uint8_t {
    Ok               = 0u,
    GpuCpuMismatch   = 1u,
    M6Drift          = 2u,
    Frame0Mismatch   = 3u,
    PostSettleRefine = 4u,
};

inline const char* bb_verdict_name(BbVerdict v) noexcept {
    switch (v) {
        case BbVerdict::GpuCpuMismatch:   return "GPU_CPU";
        case BbVerdict::M6Drift:          return "M6_DRIFT";
        case BbVerdict::Frame0Mismatch:   return "FRAME0";
        case BbVerdict::PostSettleRefine: return "POST500";
        default:                          return "OK";
    }
}

inline BbDiff compute_sample16_diff(const BbSample16& a, const BbSample16& b, uint8_t ch_thresh = 8u) noexcept {
    BbDiff out{};
    if (!a.valid || !b.valid) return out;
    uint32_t sum = 0u;
    uint8_t max_ch = 0u;
    uint8_t bad = 0u;
    for (int i = 0; i < 16; ++i) {
        const uint32_t pa = a.bgra[i];
        const uint32_t pb = b.bgra[i];
        const int db = std::abs(static_cast<int>(pa & 0xFFu) - static_cast<int>(pb & 0xFFu));
        const int dg = std::abs(static_cast<int>((pa >> 8) & 0xFFu) - static_cast<int>((pb >> 8) & 0xFFu));
        const int dr = std::abs(static_cast<int>((pa >> 16) & 0xFFu) - static_cast<int>((pb >> 16) & 0xFFu));
        int mx = db;
        if (dg > mx) mx = dg;
        if (dr > mx) mx = dr;
        sum += static_cast<uint32_t>(db + dg + dr);
        if (static_cast<uint8_t>(mx) > max_ch) max_ch = static_cast<uint8_t>(mx);
        if (mx >= static_cast<int>(ch_thresh)) ++bad;
    }
    out.bad_pts  = bad;
    out.max_ch   = max_ch;
    out.mean_abs = static_cast<uint16_t>(sum / 48u);
    return out;
}

inline bool bb_m6_equal(const BbSample16& a, const BbSample16& b) noexcept {
    if (!a.has_m6 || !b.has_m6) return false;
    for (int i = 0; i < 6; ++i) {
        if (std::fabs(a.m6[i] - b.m6[i]) > 1e-3) return false;
    }
    return true;
}

inline bool bb_same_view_for_frame0(const BbSample16& s0, const BbSample16& w_pre) noexcept {
    if (!bb_m6_equal(s0, w_pre)) return false;
    if (s0.has_scr && w_pre.has_scr && s0.scr != w_pre.scr) return false;
    if (s0.cgen != w_pre.cgen || s0.tseq != w_pre.tseq) return false;
    if (s0.sc[0] != w_pre.sc[0] || s0.sc[1] != w_pre.sc[1] ||
        s0.sc[2] != w_pre.sc[2] || s0.sc[3] != w_pre.sc[3]) return false;
    return true;
}

// True ONLY when the gesture visibly moved the canvas (`s_last` differs from `w_pre` across >=4/16
// points by >=24 levels) while CSP's settled `window_off` (`w_post`) is STILL unchanged from `w_pre`
// (0 points moved by >=5 levels, max_ch <= 4). Zero false positives on guides/grids/3D/subpixel shifts
// because any genuine redraw of the new view changes `w_post` relative to `w_pre`.
inline bool is_stale_pre_gesture_settle_sample(
    const BbSample16& w_pre,
    const BbSample16& s_last,
    const BbSample16& w_post
) noexcept {
    if (!w_pre.valid || !s_last.valid || !w_post.valid) return false;
    const BbDiff d_gpu_moved = compute_sample16_diff(w_pre, s_last, 24u);
    if (d_gpu_moved.bad_pts < 4u) return false;
    const BbDiff d_cpu_moved = compute_sample16_diff(w_pre, w_post, 5u);
    return (d_cpu_moved.bad_pts == 0u && d_cpu_moved.max_ch <= 4u);
}

inline BbVerdict classify_blackbox_event(
    bool          f0_valid,
    const BbDiff& d_f0,
    bool          m6_eq_f0,
    bool          settle_valid,
    const BbDiff& d_settle,
    bool          m6_eq_settle,
    bool          post_valid,
    const BbDiff& d_post,
    bool          post_unchanged_inputs
) noexcept {
    if (settle_valid && d_settle.bad_pts >= 2u) {
        return m6_eq_settle ? BbVerdict::GpuCpuMismatch : BbVerdict::M6Drift;
    }
    if (f0_valid && m6_eq_f0 && d_f0.bad_pts >= 2u) {
        return BbVerdict::Frame0Mismatch;
    }
    if (post_valid && post_unchanged_inputs && d_post.bad_pts >= 2u) {
        return BbVerdict::PostSettleRefine;
    }
    return BbVerdict::Ok;
}

struct BbRecord {
    uint64_t  ts_ms         = 0ULL;
    uint32_t  seq           = 0u;
    BbVerdict verdict       = BbVerdict::Ok;
    uint8_t   lod           = 0u;
    uint8_t   e71_mode      = 0u;
    uint8_t   non_pri       = 0u;
    uint8_t   m6_eq_f0      = 0u;
    uint8_t   m6_eq_settle  = 0u;
    uint8_t   flags         = 0u; // bit0=f0_valid bit1=settle_valid bit2=post_valid bit3=post_unchanged
    uint16_t  settle_ms     = 0u;
    uint16_t  latch_df      = 0u;
    uint16_t  latch_ms      = 0u;
    uint32_t  reallocs      = 0u;
    uint32_t  shifts        = 0u;
    uint32_t  reuse_cnt     = 0u;
    uint32_t  mev_d         = 0u;
    uint32_t  kdef_d        = 0u;
    uint32_t  e81c_ring_d   = 0u;
    uint32_t  e73_hit_d     = 0u;
    uint32_t  swp_c         = 0u;
    BbDiff    d_f0{};
    BbDiff    d_settle{};
    BbDiff    d_wpre_wpost{};
    BbDiff    d_post{};
    uint32_t  wpost_rend_us = 0u;
    uint32_t  wnext_rend_us = 0u;
    uint32_t  wnext_dt_ms   = 0u;
};

struct BbSnapshot {
    uint64_t settles           = 0ULL;
    uint64_t clean_settles     = 0ULL;
    uint64_t unsampled_settles = 0ULL;
    uint64_t f0_view_changed   = 0ULL;
    uint64_t gpu_cpu           = 0ULL;
    uint64_t frame0            = 0ULL;
    uint64_t post500           = 0ULL;
    uint64_t m6_drift          = 0ULL;
    uint8_t  max_bad       = 0u;
    uint8_t  max_ch        = 0u;
    uint32_t ring_total    = 0u;
    uint32_t anom_total    = 0u;
    uint32_t ring_n        = 0u;
    uint32_t anom_n        = 0u;
    BbRecord ring_tail[8]{};
    BbRecord anoms[8]{};
};

class FlickerBlackBox {
public:
    static constexpr size_t kRingCap = 32u;
    static constexpr size_t kAnomCap = 8u;

    FlickerBlackBox() noexcept { InitializeSRWLock(&lock_); }

    void on_pan_start(
        const BbSample16& w_pre_arm,
        uint64_t          mev_now,
        uint64_t          kdef_now,
        uint64_t          e81c_ring_now,
        uint64_t          e73_hit_now
    ) noexcept {
        AcquireSRWLockExclusive(&lock_);
        w_pre_arm_    = w_pre_arm;
        s0_           = BbSample16{};
        s_last_       = BbSample16{};
        w_post_       = BbSample16{};
        base_mev_     = mev_now;
        base_kdef_    = kdef_now;
        base_e81c_    = e81c_ring_now;
        base_e73_     = e73_hit_now;
        await_post500_ = false;
        ReleaseSRWLockExclusive(&lock_);
    }

    void on_frame0_presented(const BbSample16& s0) noexcept {
        AcquireSRWLockExclusive(&lock_);
        if (!s0_.valid) {
            s0_ = s0;
        }
        ReleaseSRWLockExclusive(&lock_);
    }

    bool is_stale_pre_gesture_blit(const BbSample16& s_last, const BbSample16& w_post) const noexcept {
        AcquireSRWLockShared(const_cast<SRWLOCK*>(&lock_));
        const bool stale = is_stale_pre_gesture_settle_sample(w_pre_arm_, s_last, w_post);
        ReleaseSRWLockShared(const_cast<SRWLOCK*>(&lock_));
        return stale;
    }

    void on_settle_captured(
        const BbSample16& s_last,
        const BbSample16& w_post,
        uint8_t           lod,
        uint32_t          reallocs,
        uint32_t          shifts,
        uint32_t          reuse_cnt,
        uint64_t          mev_now,
        uint64_t          kdef_now,
        uint64_t          e81c_ring_now,
        uint64_t          e73_hit_now,
        uint8_t           e71_mode,
        uint32_t          swp_c,
        uint32_t          wpost_rend_us,
        uint16_t          settle_ms,
        uint16_t          latch_df,
        uint16_t          latch_ms,
        uint8_t           non_pri
    ) noexcept {
        AcquireSRWLockExclusive(&lock_);
        s_last_ = s_last;
        w_post_ = w_post;

        BbRecord rec{};
        rec.ts_ms         = w_post.valid ? w_post.ts_ms : s_last.ts_ms;
        rec.seq           = ++seq_clock_;
        rec.lod           = lod;
        rec.e71_mode      = e71_mode;
        rec.non_pri       = non_pri;
        rec.settle_ms     = settle_ms;
        rec.latch_df      = latch_df;
        rec.latch_ms      = latch_ms;
        rec.reallocs      = reallocs;
        rec.shifts        = shifts;
        rec.reuse_cnt     = reuse_cnt;
        rec.mev_d         = static_cast<uint32_t>((mev_now >= base_mev_) ? (mev_now - base_mev_) : 0ULL);
        rec.kdef_d        = static_cast<uint32_t>((kdef_now >= base_kdef_) ? (kdef_now - base_kdef_) : 0ULL);
        rec.e81c_ring_d   = static_cast<uint32_t>((e81c_ring_now >= base_e81c_) ? (e81c_ring_now - base_e81c_) : 0ULL);
        rec.e73_hit_d     = static_cast<uint32_t>((e73_hit_now >= base_e73_) ? (e73_hit_now - base_e73_) : 0ULL);
        rec.swp_c         = swp_c;
        rec.wpost_rend_us = wpost_rend_us;

        const bool f0_ok     = s0_.valid && w_pre_arm_.valid;
        const bool settle_ok = s_last.valid && w_post.valid;
        const bool f0_same   = f0_ok && bb_same_view_for_frame0(s0_, w_pre_arm_);
        if (f0_ok && !f0_same) ++f0_view_changed_;
        rec.m6_eq_f0     = f0_same ? 1u : 0u;
        rec.m6_eq_settle = (settle_ok && bb_m6_equal(s_last, w_post)) ? 1u : 0u;
        rec.d_f0         = f0_ok ? compute_sample16_diff(s0_, w_pre_arm_) : BbDiff{};
        rec.d_settle     = settle_ok ? compute_sample16_diff(s_last, w_post) : BbDiff{};
        rec.d_wpre_wpost = (w_pre_arm_.valid && w_post.valid) ? compute_sample16_diff(w_pre_arm_, w_post) : BbDiff{};
        rec.flags        = (f0_ok ? 1u : 0u) | (settle_ok ? 2u : 0u);
        rec.verdict      = classify_blackbox_event(
            f0_ok, rec.d_f0, rec.m6_eq_f0 != 0u,
            settle_ok, rec.d_settle, rec.m6_eq_settle != 0u,
            false, BbDiff{}, false);

        const size_t idx = (ring_count_++) % kRingCap;
        ring_[idx] = rec;
        last_ring_idx_ = idx;
        await_post500_ = w_post.valid;
        post500_deadline_ms_ = (w_post.ts_ms > 0ULL) ? (w_post.ts_ms + 500ULL) : 0ULL;
        post_base_e81c_ = e81c_ring_now;
        post_base_e73_  = e73_hit_now;

        ++settles_;
        bump_max(rec.d_settle);
        if (f0_same) bump_max(rec.d_f0);
        if (rec.verdict == BbVerdict::Ok) {
            if (settle_ok) ++clean_settles_;
            else           ++unsampled_settles_;
        } else {
            count_verdict(rec.verdict);
            push_anom(rec);
        }
        ReleaseSRWLockExclusive(&lock_);
    }

    bool wants_post500(uint64_t now_ms) const noexcept {
        AcquireSRWLockShared(const_cast<SRWLOCK*>(&lock_));
        const bool w = await_post500_ && (post500_deadline_ms_ == 0ULL || now_ms <= post500_deadline_ms_);
        ReleaseSRWLockShared(const_cast<SRWLOCK*>(&lock_));
        return w;
    }

    void on_post500_blit(
        const BbSample16& w_next,
        uint64_t          e81c_ring_now,
        uint64_t          e73_hit_now,
        uint8_t           e71_mode,
        uint32_t          wnext_rend_us
    ) noexcept {
        AcquireSRWLockExclusive(&lock_);
        if (!await_post500_) {
            ReleaseSRWLockExclusive(&lock_);
            return;
        }
        await_post500_ = false;
        if (!w_post_.valid || !w_next.valid ||
            (post500_deadline_ms_ != 0ULL && w_next.ts_ms > post500_deadline_ms_)) {
            ReleaseSRWLockExclusive(&lock_);
            return;
        }
        BbRecord& rec = ring_[last_ring_idx_];
        const bool unchanged = (w_next.cgen == w_post_.cgen) && (w_next.tseq == w_post_.tseq);
        rec.d_post        = compute_sample16_diff(w_post_, w_next);
        rec.flags        |= 4u | (unchanged ? 8u : 0u);
        rec.wnext_rend_us = wnext_rend_us;
        rec.wnext_dt_ms   = static_cast<uint32_t>((w_next.ts_ms >= w_post_.ts_ms) ? (w_next.ts_ms - w_post_.ts_ms) : 0ULL);
        rec.e81c_ring_d  += static_cast<uint32_t>((e81c_ring_now >= post_base_e81c_) ? (e81c_ring_now - post_base_e81c_) : 0ULL);
        rec.e73_hit_d    += static_cast<uint32_t>((e73_hit_now >= post_base_e73_) ? (e73_hit_now - post_base_e73_) : 0ULL);
        if (e71_mode != 0u) rec.e71_mode = e71_mode;
        bump_max(rec.d_post);

        if (rec.verdict == BbVerdict::Ok && unchanged && rec.d_post.bad_pts >= 2u) {
            rec.verdict = BbVerdict::PostSettleRefine;
            if ((rec.flags & 2u) != 0u) {
                if (clean_settles_ > 0ULL) --clean_settles_;
            } else {
                if (unsampled_settles_ > 0ULL) --unsampled_settles_;
            }
            count_verdict(rec.verdict);
            push_anom(rec);
        }
        ReleaseSRWLockExclusive(&lock_);
    }

    void update_last_settle_timing(uint16_t settle_ms, uint16_t latch_df, uint16_t latch_ms, uint8_t non_pri) noexcept {
        AcquireSRWLockExclusive(&lock_);
        if (ring_count_ > 0u) {
            BbRecord& rec = ring_[last_ring_idx_];
            rec.settle_ms = settle_ms;
            rec.latch_df  = latch_df;
            rec.latch_ms  = latch_ms;
            rec.non_pri   = non_pri;
        }
        ReleaseSRWLockExclusive(&lock_);
    }

    BbSnapshot snapshot() const noexcept {
        BbSnapshot s{};
        AcquireSRWLockShared(const_cast<SRWLOCK*>(&lock_));
        s.settles           = settles_;
        s.clean_settles     = clean_settles_;
        s.unsampled_settles = unsampled_settles_;
        s.f0_view_changed   = f0_view_changed_;
        s.gpu_cpu           = gpu_cpu_;
        s.frame0        = frame0_;
        s.post500       = post500_;
        s.m6_drift      = m6_drift_;
        s.max_bad       = max_bad_;
        s.max_ch        = max_ch_;
        s.ring_total    = ring_count_;
        s.anom_total    = anom_count_;
        const uint32_t rn = (ring_count_ < 8u) ? ring_count_ : 8u;
        s.ring_n = rn;
        for (uint32_t i = 0u; i < rn; ++i) {
            const size_t idx = (ring_count_ - rn + i) % kRingCap;
            s.ring_tail[i] = ring_[idx];
        }
        const uint32_t an = (anom_count_ < static_cast<uint32_t>(kAnomCap)) ? anom_count_ : static_cast<uint32_t>(kAnomCap);
        s.anom_n = an;
        for (uint32_t i = 0u; i < an; ++i) {
            const size_t idx = (anom_count_ - an + i) % kAnomCap;
            s.anoms[i] = anomalies_[idx];
        }
        ReleaseSRWLockShared(const_cast<SRWLOCK*>(&lock_));
        return s;
    }

private:
    void bump_max(const BbDiff& d) noexcept {
        if (d.bad_pts > max_bad_) max_bad_ = d.bad_pts;
        if (d.max_ch > max_ch_)   max_ch_  = d.max_ch;
    }
    void count_verdict(BbVerdict v) noexcept {
        switch (v) {
            case BbVerdict::GpuCpuMismatch:   ++gpu_cpu_;  break;
            case BbVerdict::Frame0Mismatch:   ++frame0_;   break;
            case BbVerdict::PostSettleRefine: ++post500_;  break;
            case BbVerdict::M6Drift:          ++m6_drift_; break;
            default: break;
        }
    }
    void push_anom(const BbRecord& r) noexcept {
        anomalies_[(anom_count_++) % kAnomCap] = r;
    }

    SRWLOCK    lock_{};
    BbSample16 w_pre_arm_{};
    BbSample16 s0_{};
    BbSample16 s_last_{};
    BbSample16 w_post_{};
    uint64_t   base_mev_            = 0ULL;
    uint64_t   base_kdef_           = 0ULL;
    uint64_t   base_e81c_           = 0ULL;
    uint64_t   base_e73_            = 0ULL;
    uint64_t   post_base_e81c_      = 0ULL;
    uint64_t   post_base_e73_       = 0ULL;
    bool       await_post500_       = false;
    uint64_t   post500_deadline_ms_ = 0ULL;
    size_t     last_ring_idx_       = 0u;
    uint32_t   seq_clock_           = 0u;
    uint32_t   ring_count_          = 0u;
    uint32_t   anom_count_          = 0u;
    uint64_t   settles_             = 0ULL;
    uint64_t   clean_settles_       = 0ULL;
    uint64_t   unsampled_settles_   = 0ULL;
    uint64_t   f0_view_changed_     = 0ULL;
    uint64_t   gpu_cpu_             = 0ULL;
    uint64_t   frame0_              = 0ULL;
    uint64_t   post500_             = 0ULL;
    uint64_t   m6_drift_            = 0ULL;
    uint8_t    max_bad_             = 0u;
    uint8_t    max_ch_              = 0u;
    BbRecord   ring_[kRingCap]{};
    BbRecord   anomalies_[kAnomCap]{};
};

} // namespace csp_turbo
