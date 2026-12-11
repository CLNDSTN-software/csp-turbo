#include "smart_strength.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <tuple>
#include <utility>
#include <vector>

namespace sf::fill::smart {
namespace {

std::size_t idx2d(std::int32_t x, std::int32_t y, std::int32_t width) noexcept {
  return (static_cast<std::size_t>(y) * static_cast<std::size_t>(width)) +
         static_cast<std::size_t>(x);
}

double secondDiffRaw(std::span<const Section> secs, std::int32_t i) noexcept {
  const Section& t = secs[static_cast<std::size_t>(i)];
  return secs[static_cast<std::size_t>(t.prev)].rawCentre - (2.0 * t.rawCentre) +
         secs[static_cast<std::size_t>(t.next)].rawCentre;
}

double shapeTerm(std::span<const Section> secs, std::int32_t i) noexcept {
  const Section& t = secs[static_cast<std::size_t>(i)];
  const double mt = 0.5 * (secs[static_cast<std::size_t>(t.next)].rawCentre -
                           secs[static_cast<std::size_t>(t.prev)].rawCentre);
  const double sPi = sin2PiLut(0.5 * mt);
  return -4.0 * sPi * sPi * sincLut(mt) * sin2PiLut(t.rawCentre - static_cast<double>(t.lo));
}

std::optional<DealiasRow> buildDealiasRow(std::span<const Section> secs,
                                          std::int32_t idx) noexcept {
  const Section& s = secs[static_cast<std::size_t>(idx)];
  if (s.prev < 0 || s.next < 0) {
    return std::nullopt;
  }
  const Section& p = secs[static_cast<std::size_t>(s.prev)];
  const Section& n = secs[static_cast<std::size_t>(s.next)];
  if (p.prev < 0 || n.next < 0) {
    return std::nullopt;
  }
  if (std::abs(0.5 * (n.rawCentre - p.rawCentre)) > 1.0) {
    return std::nullopt;
  }
  const double yv = secondDiffRaw(secs, idx) -
                    (0.5 * (secondDiffRaw(secs, s.prev) + secondDiffRaw(secs, s.next)));
  const double gv =
      shapeTerm(secs, idx) - (0.5 * (shapeTerm(secs, s.prev) + shapeTerm(secs, s.next)));
  return DealiasRow{.yv = yv, .gv = gv, .massU = static_cast<double>(s.mass) / 255.0};
}

bool unitsAligned(std::span<const Vec3d> units, Vec3d ut) noexcept {
  for (const Vec3d& u : units) {
    if (((u.x * ut.x) + (u.y * ut.y) + (u.z * ut.z)) < 0.999) {
      return false;
    }
  }
  return true;
}

std::optional<StrengthSample> buildStrengthSample(const Section& s, const PixelOnlyInfo& info,
                                                  std::int32_t dyInfo, std::int32_t dxInfo) {
  const double absSlope = std::abs(s.slope);
  if (s.bent || s.mirrored || absSlope < kStrengthSlopeLo || absSlope > kStrengthSlopeHi) {
    return std::nullopt;
  }
  const std::int32_t nk = s.hi - s.lo + 1;
  std::vector<double> rList(static_cast<std::size_t>(nk), 0.0);
  std::vector<Vec3d> units(static_cast<std::size_t>(nk));
  double farMax = 0.0;
  double topR = -1.0;
  std::size_t topIdx = 0;

  for (std::int32_t ki = 0; ki < nk; ++ki) {
    const std::int32_t pos = s.lo + ki;
    const std::size_t ii =
        idx2d((s.row ? pos : s.line) + dxInfo, (s.row ? s.line : pos) + dyInfo, info.width);
    if (info.one[ii] == 0) {
      return std::nullopt;
    }
    const double fv = fsqrt(info.bestD[ii]);
    const double rv = info.aF[ii] * fv;
    const auto uki = static_cast<std::size_t>(ki);
    rList[uki] = rv;
    farMax = std::max(farMax, fv);
    if (rv > topR) {
      topR = rv;
      topIdx = uki;
    }
    if (fv > 1e-12) {
      const double invF = 1.0 / fv;
      const Vec3d& ib = info.inkBest[ii];
      units[uki] = Vec3d{.x = ib.x * invF, .y = ib.y * invF, .z = ib.z * invF};
    }
  }
  const Vec3d ut = units[topIdx];
  if (!unitsAligned(units, ut)) {
    return std::nullopt;
  }
  return StrengthSample{.keyX = static_cast<std::int32_t>(roundEven(ut.x * 32.0)),
                        .keyY = static_cast<std::int32_t>(roundEven(ut.y * 32.0)),
                        .keyZ = static_cast<std::int32_t>(roundEven(ut.z * 32.0)),
                        .span = s.hi - s.lo,
                        .rawRel = s.rawCentre - static_cast<double>(s.lo),
                        .locRel = s.centre - static_cast<double>(s.lo),
                        .slope = s.slope,
                        .massU = static_cast<double>(s.mass) / 255.0,
                        .rList = std::move(rList),
                        .seenV = std::max(topR, farMax)};
}

struct GlobalDealiasFit {
  bool valid = false;
  double sol0 = 0.0;
  double sol1 = 0.0;
  double u0 = 0.0;
  double loU = 0.0;
  double hiU = 0.0;
};

bool solveDealiasStep(std::span<const DealiasRow> rows, std::span<const std::uint8_t> keep,
                      bool linearDeg, GlobalDealiasFit& fit) noexcept {
  if (!linearDeg) {
    double gg = 0.0;
    double gy = 0.0;
    for (std::size_t k = 0; k < rows.size(); ++k) {
      if (keep[k] != 0) {
        gg += rows[k].gv * rows[k].gv;
        gy += rows[k].gv * rows[k].yv;
      }
    }
    if (gg <= 1e-12) {
      return false;
    }
    fit.sol0 = gy / gg;
    fit.sol1 = 0.0;
    return true;
  }
  double a11 = 0.0;
  double a12 = 0.0;
  double a22 = 0.0;
  double b1 = 0.0;
  double b2 = 0.0;
  for (std::size_t k = 0; k < rows.size(); ++k) {
    if (keep[k] == 0) {
      continue;
    }
    const double x1 = rows[k].gv;
    const double x2 = x1 * (rows[k].massU - fit.u0);
    a11 += x1 * x1;
    a12 += x1 * x2;
    a22 += x2 * x2;
    b1 += x1 * rows[k].yv;
    b2 += x2 * rows[k].yv;
  }
  const auto sol = solve2x2(a11, a12, a22, b1, b2);
  if (!sol.has_value()) {
    return false;
  }
  fit.sol0 = sol->first;
  fit.sol1 = sol->second;
  return true;
}

std::size_t pruneDealiasOutliers(std::span<const DealiasRow> rows, const GlobalDealiasFit& fit,
                                 std::vector<std::uint8_t>& keep, std::vector<double>& offs,
                                 std::vector<double>& keptOffs) {
  keptOffs.clear();
  for (std::size_t k = 0; k < rows.size(); ++k) {
    offs[k] = std::abs((fit.sol0 * rows[k].gv) +
                       (fit.sol1 * rows[k].gv * (rows[k].massU - fit.u0)) - rows[k].yv);
    if (keep[k] != 0) {
      keptOffs.push_back(offs[k]);
    }
  }
  const double med = std::max(medianInPlace(keptOffs), 1e-9);
  std::size_t keptCnt = 0;
  for (std::size_t k = 0; k < rows.size(); ++k) {
    keep[k] = offs[k] <= (3.0 * med) ? 1 : 0;
    keptCnt += keep[k];
  }
  return keptCnt;
}

GlobalDealiasFit fitGlobalDealias(std::span<const DealiasRow> rows) {
  GlobalDealiasFit fit;
  if (rows.size() < 12) {
    return fit;
  }
  double sumU = 0.0;
  fit.loU = rows[0].massU;
  fit.hiU = rows[0].massU;
  for (const DealiasRow& r : rows) {
    sumU += r.massU;
    fit.loU = std::min(fit.loU, r.massU);
    fit.hiU = std::max(fit.hiU, r.massU);
  }
  fit.u0 = sumU / static_cast<double>(rows.size());
  double varU = 0.0;
  for (const DealiasRow& r : rows) {
    const double du = r.massU - fit.u0;
    varU += du * du;
  }
  const bool linearDeg =
      (fsqrt(varU / static_cast<double>(rows.size())) / std::max(fit.u0, 1e-9)) >= 1e-3;
  std::vector<std::uint8_t> keep(rows.size(), 1);
  std::vector<double> offs(rows.size(), 0.0);
  std::vector<double> keptOffs;
  for (int iter = 0; iter < 3; ++iter) {
    if (!solveDealiasStep(rows, keep, linearDeg, fit)) {
      return fit;
    }
    if (pruneDealiasOutliers(rows, fit, keep, offs, keptOffs) < 12) {
      return fit;
    }
  }
  fit.valid = true;
  return fit;
}

struct StrengthGroup {
  std::vector<double> sides;
  std::vector<double> vals;
  std::vector<double> boxes;
  double seen = 0.0;
};

std::optional<std::pair<double, double>> fitStrengthGroup(std::span<const double> f1,
                                                          std::span<const double> f2,
                                                          std::span<const double> vals,
                                                          std::span<const std::size_t> maskIdx) {
  double a11 = 0.0;
  double a12 = 0.0;
  double a22 = 0.0;
  double b1 = 0.0;
  double b2 = 0.0;
  for (const std::size_t k : maskIdx) {
    const double x1 = f1[k];
    const double x2 = f2[k];
    const double yv = vals[k];
    a11 += x1 * x1;
    a12 += x1 * x2;
    a22 += x2 * x2;
    b1 += x1 * yv;
    b2 += x2 * yv;
  }
  return solve2x2(a11, a12, a22, b1, b2);
}

double clampP0ToCube(double p0, double dx, double dy, double dz, Vec3d seedRgb) noexcept {
  const std::array<std::pair<double, double>, 3> axes = {
      {{dx, seedRgb.x}, {dy, seedRgb.y}, {dz, seedRgb.z}}};
  for (const auto& [dc, sc] : axes) {
    if (std::abs(dc) > 1e-9) {
      p0 = std::min(p0, (sc - (dc > 0.0 ? 0.0 : 255.0)) / dc);
    }
  }
  return p0;
}

std::optional<FoundStrength> solveOneGroup(
    const std::tuple<std::int32_t, std::int32_t, std::int32_t>& key, const StrengthGroup& grp,
    Vec3d seedRgb) {
  if (grp.sides.size() < kStrengthSamples) {
    return std::nullopt;
  }
  const std::size_t nPts = grp.sides.size();
  std::vector<double> f2(nPts);
  std::vector<std::size_t> allIdx(nPts);
  for (std::size_t k = 0; k < nPts; ++k) {
    const double s = grp.sides[k];
    const double b = grp.boxes[k];
    f2[k] = (s * s * s) + (0.25 * s * b * b);
    allIdx[k] = k;
  }
  auto sol = fitStrengthGroup(grp.sides, f2, grp.vals, allIdx);
  if (!sol.has_value()) {
    return std::nullopt;
  }
  std::vector<double> offs(nPts);
  for (std::size_t k = 0; k < nPts; ++k) {
    offs[k] = std::abs((sol->first * grp.sides[k]) + (sol->second * f2[k]) - grp.vals[k]);
  }
  std::vector<double> offsCopy = offs;
  const double medOff = std::max(medianInPlace(offsCopy), 1e-9);
  std::vector<std::size_t> keep;
  for (std::size_t k = 0; k < nPts; ++k) {
    if (offs[k] <= 3.0 * medOff) {
      keep.push_back(k);
    }
  }
  if (keep.size() >= kStrengthSamples) {
    if (const auto sol2 = fitStrengthGroup(grp.sides, f2, grp.vals, keep)) {
      sol = sol2;
    }
  }
  const auto [kx, ky, kz] = key;
  const double dn = fsqrt(static_cast<double>((kx * kx) + (ky * ky) + (kz * kz)));
  if (dn < 1e-9) {
    return std::nullopt;
  }
  const double dx = static_cast<double>(kx) / dn;
  const double dy = static_cast<double>(ky) / dn;
  const double dz = static_cast<double>(kz) / dn;
  const double p0 = clampP0ToCube(sol->first, dx, dy, dz, seedRgb);
  if (p0 <= grp.seen * (1.0 + kStrengthSlack)) {
    return std::nullopt;
  }
  return FoundStrength{.unitDir = Vec3d{.x = dx, .y = dy, .z = dz}, .p0 = p0};
}

double cleanRelativeCenter(const StrengthSample& sr, const GlobalDealiasFit& dFit) noexcept {
  if (!dFit.valid || std::abs(sr.slope) > 1.0) {
    return sr.locRel;
  }
  const double invPi = 1.0 / kPi;
  const double u = clampDouble(sr.massU, dFit.loU, dFit.hiU) - dFit.u0;
  const double psi = clampDouble(dFit.sol0 + (dFit.sol1 * u), -invPi, invPi);
  const double b = sincLut(sr.slope) * psi;
  double e = sr.rawRel;
  for (int it = 0; it < 3; ++it) {
    e = sr.rawRel - (b * sin2PiLut(e));
  }
  return e;
}

void accumulateStrengthSample(const StrengthSample& sr, const GlobalDealiasFit& dFit,
                              StrengthGroup& grp) {
  const double cleanRel = cleanRelativeCenter(sr, dFit);
  const double cosT = 1.0 / fsqrt(1.0 + (sr.slope * sr.slope));
  const double box = std::abs(sr.slope) * cosT;
  double total = 0.0;
  for (const double rv : sr.rList) {
    total += rv;
  }
  grp.seen = std::max(grp.seen, sr.seenV);
  double cum = 0.0;
  for (std::int32_t k = 0; k <= sr.span + 1; ++k) {
    if (k > 0) {
      cum += sr.rList[static_cast<std::size_t>(k - 1)];
    }
    const double side = (static_cast<double>(k) - 0.5 - cleanRel) * cosT;
    if (std::abs(side) <= kStrengthWindow) {
      grp.sides.push_back(side);
      grp.vals.push_back((cum - (0.5 * total)) * cosT);
      grp.boxes.push_back(box);
    }
  }
}

void applySingleFoundStrength(const FoundStrength& fs, const PixelOnlyInfo& info,
                              std::int32_t tileW, std::int32_t tileH, std::int32_t y0,
                              std::int32_t x0, std::vector<double>& outA,
                              std::vector<double>& outAInk) noexcept {
  const double p0 = fs.p0;
  const double p0Sq = p0 * p0;
  const double invP0 = 1.0 / p0;
  for (std::int32_t ly = 0; ly < tileH; ++ly) {
    for (std::int32_t lx = 0; lx < tileW; ++lx) {
      const std::size_t ii = idx2d(x0 + lx, y0 + ly, info.width);
      if (info.one[ii] == 0 || info.bestD[ii] >= p0Sq) {
        continue;
      }
      const Vec3d& ib = info.inkBest[ii];
      const double dotD = (ib.x * fs.unitDir.x) + (ib.y * fs.unitDir.y) + (ib.z * fs.unitDir.z);
      if (dotD <= 0.0 || (dotD * dotD) <= (0.999 * 0.999 * info.bestD[ii])) {
        continue;
      }
      const double fv = fsqrt(info.bestD[ii]);
      if (fv < p0 && dotD > 0.999 * fv) {
        const double scV = clampDouble(info.aF[ii] * fv * invP0, 0.0, 1.0);
        const std::size_t ti = idx2d(lx, ly, tileW);
        outA[ti] = scV;
        outAInk[ti] = scV;
      }
    }
  }
}

double scaleMixShare(Vec3d inkV, double share, std::span<const FoundStrength> found) noexcept {
  const double farK = fsqrt((inkV.x * inkV.x) + (inkV.y * inkV.y) + (inkV.z * inkV.z));
  for (const FoundStrength& fs : found) {
    const double dot = (inkV.x * fs.unitDir.x) + (inkV.y * fs.unitDir.y) + (inkV.z * fs.unitDir.z);
    if (dot > 0.999 * farK && farK < fs.p0) {
      share = (share * farK) / fs.p0;
    }
  }
  return share;
}

bool sectionOwnedByTileCore(const Section& s, const TileCoreBox& box, std::int32_t& gLine,
                            std::int32_t& gLo) noexcept {
  gLine = s.line + (s.row ? box.py0 : box.px0);
  gLo = s.lo + (s.row ? box.px0 : box.py0);
  const std::int32_t ownY = s.row ? gLine : gLo;
  const std::int32_t ownX = s.row ? gLo : gLine;
  return ownY >= box.coreY0 && ownY < box.coreY1 && ownX >= box.coreX0 && ownX < box.coreX1;
}

}  // namespace

std::vector<StrengthRecord> extractStrengthRecordsTile(std::span<const Section> secs,
                                                       const PixelOnlyInfo& info,
                                                       const TileCoreBox& box) {
  const std::int32_t dyInfo = box.py0 - box.infoY0;
  const std::int32_t dxInfo = box.px0 - box.infoX0;
  std::vector<StrengthRecord> records;
  for (std::size_t i = 0; i < secs.size(); ++i) {
    const Section& s = secs[i];
    std::int32_t gLine = 0;
    std::int32_t gLo = 0;
    if (!sectionOwnedByTileCore(s, box, gLine, gLo)) {
      continue;
    }
    const auto dealias = buildDealiasRow(secs, static_cast<std::int32_t>(i));
    auto sample = buildStrengthSample(s, info, dyInfo, dxInfo);
    if (dealias.has_value() || sample.has_value()) {
      records.push_back(StrengthRecord{.isRow = s.row ? 1 : 0,
                                       .gLine = gLine,
                                       .gLo = gLo,
                                       .dealias = dealias,
                                       .sample = std::move(sample)});
    }
  }
  return records;
}

std::vector<FoundStrength> solveStrengthFromRecords(std::vector<StrengthRecord> records,
                                                    Vec3d seedRgb) {
  if (records.empty()) {
    return {};
  }
  std::sort(records.begin(), records.end(), [](const StrengthRecord& a, const StrengthRecord& b) {
    return std::tie(a.isRow, a.gLine, a.gLo) < std::tie(b.isRow, b.gLine, b.gLo);
  });
  std::vector<DealiasRow> dRows;
  for (const StrengthRecord& rec : records) {
    if (rec.dealias.has_value()) {
      dRows.push_back(*rec.dealias);
    }
  }
  const GlobalDealiasFit dFit = fitGlobalDealias(dRows);
  std::map<std::tuple<std::int32_t, std::int32_t, std::int32_t>, StrengthGroup> groups;
  for (const StrengthRecord& rec : records) {
    if (rec.sample.has_value()) {
      const StrengthSample& sr = *rec.sample;
      accumulateStrengthSample(sr, dFit, groups[{sr.keyX, sr.keyY, sr.keyZ}]);
    }
  }
  std::vector<FoundStrength> found;
  for (const auto& [key, grp] : groups) {
    if (const auto solved = solveOneGroup(key, grp, seedRgb)) {
      found.push_back(*solved);
    }
  }
  return found;
}

StrengthTileOut applyStrengthTile(std::span<const double> wF, std::span<const double> aInkF,
                                  const PixelOnlyInfo& info, std::span<const FoundStrength> found,
                                  std::int32_t tileW, std::int32_t tileH, std::int32_t y0,
                                  std::int32_t x0) {
  const std::size_t n = static_cast<std::size_t>(tileW) * static_cast<std::size_t>(tileH);
  std::vector<double> outA(n);
  std::vector<double> outAInk(aInkF.begin(), aInkF.end());
  for (std::size_t i = 0; i < n; ++i) {
    outA[i] = 1.0 - wF[i];
  }
  for (const FoundStrength& fs : found) {
    applySingleFoundStrength(fs, info, tileW, tileH, y0, x0, outA, outAInk);
  }
  for (const MixPairEntry& mp : info.pairs) {
    if (mp.y < y0 || mp.y >= y0 + tileH || mp.x < x0 || mp.x >= x0 + tileW) {
      continue;
    }
    const double total =
        scaleMixShare(mp.ink1, mp.share1, found) + scaleMixShare(mp.ink2, mp.share2, found);
    const double clamped = clampDouble(total, 0.0, 1.0);
    const std::size_t ti = idx2d(mp.x - x0, mp.y - y0, tileW);
    outA[ti] = clamped;
    outAInk[ti] = clamped;
  }
  StrengthTileOut out;
  out.wF.resize(n);
  out.aInkF = std::move(outAInk);
  out.h8.resize(n);
  for (std::size_t i = 0; i < n; ++i) {
    out.wF[i] = 1.0 - outA[i];
    out.h8[i] = clampByte(roundEven(outA[i] * 255.0));
  }
  return out;
}

}  // namespace sf::fill::smart
