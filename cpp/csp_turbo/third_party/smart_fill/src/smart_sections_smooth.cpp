#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "smart_math.hpp"
#include "smart_sections.hpp"

namespace sf::fill::smart {
namespace {

std::size_t idx2d(std::int32_t x, std::int32_t y, std::int32_t width) noexcept {
  return (static_cast<std::size_t>(y) * static_cast<std::size_t>(width)) +
         static_cast<std::size_t>(x);
}

std::int32_t findBestNextSection(const Section& s, std::span<const std::int32_t> nextLine,
                                 std::span<const Section> pool, bool onlyOk) noexcept {
  std::int32_t bestT = -1;
  double bestDist = kJoined + 1.0;
  for (const std::int32_t ti : nextLine) {
    const Section& t = pool[static_cast<std::size_t>(ti)];
    if ((onlyOk && !t.ok) || t.side != s.side) {
      continue;
    }
    const double d = std::abs(t.centre - s.centre);
    if (d <= kJoined && (bestT < 0 || d < bestDist)) {
      bestDist = d;
      bestT = ti;
    }
  }
  return bestT;
}

void connectSectionPair(std::vector<Section>& pool, std::int32_t si, std::int32_t bestT,
                        bool onlyOk) noexcept {
  Section& s = pool[static_cast<std::size_t>(si)];
  Section& t = pool[static_cast<std::size_t>(bestT)];
  if (onlyOk) {
    if (t.prev < 0) {
      s.next = bestT;
      t.prev = si;
    }
  } else if (t.rawPrev < 0) {
    s.rawNext = bestT;
    t.rawPrev = si;
  }
}

std::int32_t findBestNextSectionRange(const Section& s, std::int32_t lo, std::int32_t hi,
                                      std::span<const Section> pool, bool onlyOk) noexcept {
  std::int32_t bestT = -1;
  double bestDist = kJoined + 1.0;
  for (std::int32_t ti = lo; ti < hi; ++ti) {
    const Section& t = pool[static_cast<std::size_t>(ti)];
    if ((onlyOk && !t.ok) || t.side != s.side) {
      continue;
    }
    const double d = std::abs(t.centre - s.centre);
    if (d <= kJoined && (bestT < 0 || d < bestDist)) {
      bestDist = d;
      bestT = ti;
    }
  }
  return bestT;
}

void linkGroupCsr(std::span<const std::int32_t> lineOff, std::vector<Section>& pool,
                  bool onlyOk) noexcept {
  if (lineOff.size() < 3) {
    return;
  }
  const std::size_t numLines = lineOff.size() - 1;
  for (std::size_t j = 0; j + 1 < numLines; ++j) {
    const std::int32_t a0 = lineOff[j];
    const std::int32_t a1 = lineOff[j + 1];
    const std::int32_t b0 = lineOff[j + 1];
    const std::int32_t b1 = lineOff[j + 2];
    if (a0 == a1 || b0 == b1) {
      continue;
    }
    for (std::int32_t si = a0; si < a1; ++si) {
      if (onlyOk && !pool[static_cast<std::size_t>(si)].ok) {
        continue;
      }
      const std::int32_t bestT =
          findBestNextSectionRange(pool[static_cast<std::size_t>(si)], b0, b1, pool, onlyOk);
      if (bestT >= 0) {
        connectSectionPair(pool, si, bestT, onlyOk);
      }
    }
  }
}

void linkGroup(const std::vector<std::vector<std::int32_t>>& byLine, std::vector<Section>& pool,
               bool onlyOk) {
  if (byLine.size() < 2) {
    return;
  }
  for (std::size_t j = 0; j + 1 < byLine.size(); ++j) {
    for (const std::int32_t si : byLine[j]) {
      if (onlyOk && !pool[static_cast<std::size_t>(si)].ok) {
        continue;
      }
      const std::int32_t bestT =
          findBestNextSection(pool[static_cast<std::size_t>(si)], byLine[j + 1], pool, onlyOk);
      if (bestT >= 0) {
        connectSectionPair(pool, si, bestT, onlyOk);
      }
    }
  }
}

void assignSectionSlopes(std::vector<Section>& pool) noexcept {
  for (Section& s : pool) {
    if (!s.ok) {
      continue;
    }
    if (s.prev >= 0 && s.next >= 0) {
      s.slope = 0.5 * (pool[static_cast<std::size_t>(s.next)].centre -
                       pool[static_cast<std::size_t>(s.prev)].centre);
    } else if (s.prev >= 0) {
      s.slope = s.centre - pool[static_cast<std::size_t>(s.prev)].centre;
    } else if (s.next >= 0) {
      s.slope = pool[static_cast<std::size_t>(s.next)].centre - s.centre;
    }
  }
}

void addDealiasSample(const Section& s, double& num, double& den) noexcept {
  const double rel = s.centre - static_cast<double>(s.lo);
  const double f = std::abs(rel - static_cast<double>(roundEven(rel)));
  num += std::max(s.var - (f * (1.0 - f)), 0.0);
  den += (1.0 - (2.0 * f)) * (1.0 - (2.0 * f));
}

std::optional<double> computeDealiasedCentre(std::span<const Section> pool,
                                             const Section& s) noexcept {
  if (s.mirrored || s.supp > 3) {
    return std::nullopt;
  }
  double num = 0.0;
  double den = 0.0;
  addDealiasSample(s, num, den);
  const std::array<std::int32_t, 2> nbrs = {s.rawPrev, s.rawNext};
  for (const std::int32_t ni : nbrs) {
    if (ni < 0) {
      continue;
    }
    const Section& nb = pool[static_cast<std::size_t>(ni)];
    if (!nb.mirrored && nb.supp <= 3) {
      addDealiasSample(nb, num, den);
    }
  }
  if (den <= 0.05) {
    return std::nullopt;
  }
  const double v0Hat = num / den;
  if (v0Hat >= 0.085) {
    return std::nullopt;
  }
  const double rel = s.centre - static_cast<double>(s.lo);
  const double t = 1.0 - (v0Hat / 0.085);
  const double cAmp = 0.0987 * t * (0.375 + (0.625 * t));
  const double e1 = rel + (cAmp * sin2PiLut(rel));
  const double e2 = rel + (cAmp * sin2PiLut(e1));
  return static_cast<double>(s.lo) + e2;
}

void dealiasLocal(std::vector<Section>& pool) {
  std::vector<std::pair<std::size_t, double>> updates;
  for (std::size_t i = 0; i < pool.size(); ++i) {
    if (const auto newC = computeDealiasedCentre(pool, pool[i])) {
      updates.emplace_back(i, *newC);
    }
  }
  for (const auto& [i, newC] : updates) {
    pool[i].centre = newC;
  }
}

void collectParabolaSide(std::span<const Section> pool, std::int32_t si, double c0, bool forward,
                         std::array<double, 12>& ts, std::array<double, 12>& cs,
                         std::size_t& nPts) noexcept {
  const double step = forward ? 1.0 : -1.0;
  const Section& origin = pool[static_cast<std::size_t>(si)];
  std::int32_t t = forward ? origin.next : origin.prev;
  double k = step;
  std::int32_t lastIdx = si;
  for (int count = 0; t >= 0 && count < 4; ++count) {
    ts[nPts] = k;
    cs[nPts] = pool[static_cast<std::size_t>(t)].centre - c0;
    ++nPts;
    lastIdx = t;
    t = forward ? pool[static_cast<std::size_t>(t)].next : pool[static_cast<std::size_t>(t)].prev;
    k += step;
  }
  const Section& lastS = pool[static_cast<std::size_t>(lastIdx)];
  const std::int32_t rawNbr = forward ? lastS.rawNext : lastS.rawPrev;
  if (k == step && rawNbr >= 0 &&
      std::abs(pool[static_cast<std::size_t>(rawNbr)].centre - lastS.centre) <= 1.15) {
    ts[nPts] = step;
    cs[nPts] = pool[static_cast<std::size_t>(rawNbr)].centre - c0;
    ++nPts;
  }
}

std::optional<Vec3d> localParabola(std::span<const Section> pool, std::int32_t si) noexcept {
  const double c0 = pool[static_cast<std::size_t>(si)].centre;
  std::array<double, 12> ts{};
  std::array<double, 12> cs{};
  ts[0] = 0.0;
  cs[0] = 0.0;
  std::size_t nPts = 1;
  collectParabolaSide(pool, si, c0, false, ts, cs, nPts);
  collectParabolaSide(pool, si, c0, true, ts, cs, nPts);
  if (nPts < 4) {
    return std::nullopt;
  }
  const auto sol = fitPoly2(std::span<const double>(ts.data(), nPts),
                            std::span<const double>(cs.data(), nPts));
  if (!sol.has_value()) {
    return std::nullopt;
  }
  return Vec3d{.x = sol->x + c0, .y = sol->y, .z = 2.0 * sol->z};
}

struct CurvedGeom {
  double sgn = 1.0;
  double absRho = 0.0;
  double cx2 = 0.0;
  double rhoN = 0.0;
};

std::optional<CurvedGeom> computeCurvedGeom(Vec3d fit) noexcept {
  const double m = fit.y;
  const double bend = fit.z;
  const double m2 = m * m;
  const double norm = fsqrt(1.0 + m2);
  const double kappa = bend / ((1.0 + m2) * norm);
  if (std::abs(kappa) < 1e-3) {
    return std::nullopt;
  }
  const double rho = 1.0 / kappa;
  if (std::abs(rho) < 3.0) {
    return std::nullopt;
  }
  const double invNorm = 1.0 / norm;
  const double cx = -m * invNorm * rho;
  return CurvedGeom{
      .sgn = rho > 0.0 ? 1.0 : -1.0,
      .absRho = std::abs(rho),
      .cx2 = cx * cx,
      .rhoN = rho * invNorm,
  };
}

std::optional<double> curvedNewtonStep(const Section& s, const CurvedGeom& g,
                                       std::span<const std::uint8_t> h8, std::int32_t w,
                                       double centreRel) noexcept {
  const std::int32_t count = s.hi - s.lo + 1;
  double num = 0.0;
  double den = 0.0;
  auto accum = [&](double kf, double v) noexcept {
    if (v <= 0.0) {
      return;
    }
    const double du = kf - centreRel;
    const double dy = du - g.rhoN;
    const double d = fsqrt(g.cx2 + (dy * dy));
    if (d < 1e-9) {
      return;
    }
    const double u = g.sgn * ((2.0 * g.rhoN * du) - (du * du)) / (g.absRho + d);
    const double jac = (-g.sgn * dy) / d;
    num += v * u * jac;
    den += v * jac * jac;
  };
  for (std::int32_t k = 0; k < count; ++k) {
    const std::int32_t px = s.row ? (s.lo + k) : s.line;
    const std::int32_t py = s.row ? s.line : (s.lo + k);
    accum(static_cast<double>(k), static_cast<double>(h8[idx2d(px, py, w)]));
  }
  if (s.tailWeight > 0.0) {
    accum(static_cast<double>(s.tailK), s.tailWeight);
  }
  if (den <= 1e-12) {
    return std::nullopt;
  }
  const double step = num / den;
  return std::abs(step) <= 0.5 ? std::optional<double>{step} : std::nullopt;
}

std::optional<double> refineCurvedCentre(std::span<const Section> pool, std::size_t i,
                                         std::span<const std::uint8_t> h8, std::int32_t w) {
  const Section& s = pool[i];
  if (!s.ok || s.mirrored || s.supp <= 2) {
    return std::nullopt;
  }
  const auto fit = localParabola(pool, static_cast<std::int32_t>(i));
  if (!fit.has_value()) {
    return std::nullopt;
  }
  const auto geom = computeCurvedGeom(*fit);
  if (!geom.has_value()) {
    return std::nullopt;
  }
  const double rawRel = s.rawCentre - static_cast<double>(s.lo);
  double centreRel = rawRel;
  for (int iter = 0; iter < 2; ++iter) {
    const auto step = curvedNewtonStep(s, *geom, h8, w, centreRel);
    if (!step.has_value()) {
      break;
    }
    centreRel += *step;
  }
  const double delta = centreRel - rawRel;
  return std::abs(delta) < 0.5 ? std::optional<double>{s.centre + delta} : std::nullopt;
}

void uncurveSections(std::vector<Section>& pool, std::span<const std::uint8_t> h8, std::int32_t w) {
  std::vector<std::pair<std::size_t, double>> moves;
  for (std::size_t i = 0; i < pool.size(); ++i) {
    if (const auto newC = refineCurvedCentre(pool, i, h8, w)) {
      moves.emplace_back(i, *newC);
    }
  }
  for (const auto& [i, newC] : moves) {
    pool[i].centre = newC;
  }
}

void collectNeighborH4Side(std::span<const Section> secs, std::span<const std::uint8_t> hasH4,
                           std::span<const double> h4Abs, std::int32_t start, bool forward,
                           std::array<double, 16>& nbH4, std::size_t& nbCnt) noexcept {
  std::int32_t t = start;
  for (std::int32_t step = 1; t >= 0 && step <= kMadRadius; ++step) {
    if (step >= 2 && hasH4[static_cast<std::size_t>(t)] != 0) {
      nbH4[nbCnt++] = h4Abs[static_cast<std::size_t>(t)];
    }
    t = forward ? secs[static_cast<std::size_t>(t)].next : secs[static_cast<std::size_t>(t)].prev;
  }
}

bool computeSectionBentFlag(std::span<const Section> secs, std::size_t i,
                            std::span<const std::uint8_t> hasD2, std::span<const double> d2Signed,
                            double gate, bool& sawtoothCancelled) noexcept {
  sawtoothCancelled = false;
  const Section& s = secs[i];
  double d2Val = 0.0;
  bool overGate = false;
  if (hasD2[i] != 0) {
    d2Val = d2Signed[i];
    overGate = std::abs(d2Val) > gate;
  } else if (s.prev >= 0 && secs[static_cast<std::size_t>(s.prev)].prev >= 0) {
    const Section& p1 = secs[static_cast<std::size_t>(s.prev)];
    const Section& p2 = secs[static_cast<std::size_t>(p1.prev)];
    d2Val = s.centre - (2.0 * p1.centre) + p2.centre;
    overGate = std::abs(d2Val) > gate;
  } else if (s.next >= 0 && secs[static_cast<std::size_t>(s.next)].next >= 0) {
    const Section& n1 = secs[static_cast<std::size_t>(s.next)];
    const Section& n2 = secs[static_cast<std::size_t>(n1.next)];
    d2Val = s.centre - (2.0 * n1.centre) + n2.centre;
    overGate = std::abs(d2Val) > gate;
  }
  if (!overGate) {
    return false;
  }
  // Fix 2a: Cancel alternating sawtooth (-1)^k d2 amplification on rotated narrow valleys.
  auto cancelsWith = [&](std::int32_t nb) noexcept -> bool {
    if (nb < 0) return false;
    const std::size_t j = static_cast<std::size_t>(nb);
    return hasD2[j] != 0 && (d2Val * d2Signed[j] < 0.0) &&
           std::abs(d2Val + d2Signed[j]) <= (0.5 * gate);
  };
  if (cancelsWith(s.prev) || cancelsWith(s.next)) {
    sawtoothCancelled = true;
    return false;
  }
  return true;
}

std::optional<double> computeSavitzkyGolayMove(std::span<const Section> secs,
                                               std::size_t i) noexcept {
  const Section& s = secs[i];
  if (s.bent || s.mirrored || s.prev < 0 || s.next < 0) {
    return std::nullopt;
  }
  const Section& p1 = secs[static_cast<std::size_t>(s.prev)];
  const Section& n1 = secs[static_cast<std::size_t>(s.next)];
  if (p1.bent || n1.bent || p1.prev < 0 || n1.next < 0) {
    return std::nullopt;
  }
  const Section& p2 = secs[static_cast<std::size_t>(p1.prev)];
  const Section& n2 = secs[static_cast<std::size_t>(n1.next)];
  if (p2.bent || n2.bent) {
    return std::nullopt;
  }
  if (s.localMad > 0.02 && p2.prev >= 0 && n2.next >= 0) {
    const Section& p3 = secs[static_cast<std::size_t>(p2.prev)];
    const Section& n3 = secs[static_cast<std::size_t>(n2.next)];
    if (!p3.bent && !n3.bent) {
      return ((-2.0 * p3.centre) + (3.0 * p2.centre) + (6.0 * p1.centre) + (7.0 * s.centre) +
              (6.0 * n1.centre) + (3.0 * n2.centre) - (2.0 * n3.centre)) /
             21.0;
    }
  }
  return ((-3.0 * p2.centre) + (12.0 * p1.centre) + (17.0 * s.centre) + (12.0 * n1.centre) -
          (3.0 * n2.centre)) /
         35.0;
}

void markBentAndSmooth(std::vector<Section>& secs) {
  const std::size_t n = secs.size();
  std::vector<std::uint8_t> hasD2(n, 0);
  std::vector<double> d2Signed(n, 0.0);
  for (std::size_t i = 0; i < n; ++i) {
    const Section& s = secs[i];
    if (s.prev >= 0 && s.next >= 0) {
      hasD2[i] = 1;
      d2Signed[i] = secs[static_cast<std::size_t>(s.prev)].centre - (2.0 * s.centre) +
                    secs[static_cast<std::size_t>(s.next)].centre;
    }
  }
  std::vector<std::uint8_t> hasH4(n, 0);
  std::vector<double> h4Abs(n, 0.0);
  for (std::size_t i = 0; i < n; ++i) {
    const Section& s = secs[i];
    if (hasD2[i] != 0 && hasD2[static_cast<std::size_t>(s.prev)] != 0 &&
        hasD2[static_cast<std::size_t>(s.next)] != 0) {
      hasH4[i] = 1;
      h4Abs[i] = std::abs(d2Signed[i] - (0.5 * (d2Signed[static_cast<std::size_t>(s.prev)] +
                                                d2Signed[static_cast<std::size_t>(s.next)])));
    }
  }

  std::array<double, 16> nbH4{};
  for (std::size_t i = 0; i < n; ++i) {
    std::size_t nbCnt = 0;
    collectNeighborH4Side(secs, hasH4, h4Abs, secs[i].prev, false, nbH4, nbCnt);
    collectNeighborH4Side(secs, hasH4, h4Abs, secs[i].next, true, nbH4, nbCnt);
    const double sigmaEst =
        nbCnt >= 3 ? ((1.4826 * medianInPlace(std::span<double>(nbH4.data(), nbCnt))) / 4.1833)
                   : 0.0;
    secs[i].localMad = sigmaEst;
    const double gate = std::max(kBendGate, 3.5 * 2.4495 * sigmaEst);
    bool sawtoothCancelled = false;
    secs[i].bent = computeSectionBentFlag(secs, i, hasD2, d2Signed, gate, sawtoothCancelled);
    if (sawtoothCancelled) {
      secs[i].localMad = std::max(secs[i].localMad, 0.05);
    }
  }

  std::vector<std::pair<std::size_t, double>> moves;
  for (std::size_t i = 0; i < n; ++i) {
    if (const auto cSm = computeSavitzkyGolayMove(secs, i)) {
      moves.emplace_back(i, *cSm);
    }
  }
  for (const auto& [i, cSm] : moves) {
    secs[i].centre = cSm;
  }

  // Fix 2b: Filter 2-3 section steep wrong-axis tip-cap stubs (after SG -> 0 px added halo).
  for (std::size_t i = 0; i < n; ++i) {
    if (secs[i].prev >= 0 || secs[i].next < 0) {
      continue;
    }
    std::int32_t chain[4]{static_cast<std::int32_t>(i), -1, -1, -1};
    std::int32_t len = 1;
    std::int32_t cur = secs[i].next;
    while (cur >= 0 && len <= 3) {
      chain[len++] = cur;
      cur = secs[static_cast<std::size_t>(cur)].next;
    }
    if (len >= 2 && len <= 3) {
      const double avgSlope = std::abs(secs[static_cast<std::size_t>(chain[len - 1])].centre -
                                       secs[static_cast<std::size_t>(chain[0])].centre) /
                              static_cast<double>(len - 1);
      if (avgSlope > 1.10) {
        for (std::int32_t k = 0; k < len; ++k) {
          Section& st = secs[static_cast<std::size_t>(chain[k])];
          st.ok = false;
          st.bent = true;
        }
      }
    }
  }
}

void compactOkSectionsInto(std::span<const Section> pool, std::vector<Section>& okSecs) {
  okSecs.clear();
  okSecs.reserve(pool.size());
  std::vector<std::int32_t> remap(pool.size(), -1);
  for (std::size_t i = 0; i < pool.size(); ++i) {
    if (pool[i].ok) {
      remap[i] = static_cast<std::int32_t>(okSecs.size());
      okSecs.push_back(pool[i]);
    }
  }
  for (Section& s : okSecs) {
    s.prev = s.prev >= 0 ? remap[static_cast<std::size_t>(s.prev)] : -1;
    s.next = s.next >= 0 ? remap[static_cast<std::size_t>(s.next)] : -1;
    s.rawPrev = -1;
    s.rawNext = -1;
  }
}

}  // namespace

void linkAndSmoothSectionsCsr(std::vector<Section>& pool, std::span<const std::int32_t> colsOff,
                              std::span<const std::int32_t> rowsOff,
                              std::span<const std::uint8_t> h8, std::int32_t width,
                              std::vector<Section>& okSecsOut) {
  linkGroupCsr(colsOff, pool, false);
  linkGroupCsr(rowsOff, pool, false);
  linkGroupCsr(colsOff, pool, true);
  linkGroupCsr(rowsOff, pool, true);
  assignSectionSlopes(pool);
  dealiasLocal(pool);
  uncurveSections(pool, h8, width);
  compactOkSectionsInto(pool, okSecsOut);
  markBentAndSmooth(okSecsOut);
}

std::vector<Section> linkAndSmoothSections(std::vector<Section>& pool,
                                           const std::vector<std::vector<std::int32_t>>& colsByLine,
                                           const std::vector<std::vector<std::int32_t>>& rowsByLine,
                                           std::span<const std::uint8_t> h8, std::int32_t width) {
  linkGroup(colsByLine, pool, false);
  linkGroup(rowsByLine, pool, false);
  linkGroup(colsByLine, pool, true);
  linkGroup(rowsByLine, pool, true);
  assignSectionSlopes(pool);
  dealiasLocal(pool);
  uncurveSections(pool, h8, width);
  std::vector<Section> okSecs;
  compactOkSectionsInto(pool, okSecs);
  markBentAndSmooth(okSecs);
  return okSecs;
}

}  // namespace sf::fill::smart
