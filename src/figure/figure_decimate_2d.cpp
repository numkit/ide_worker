#include "figure/figure_service.hpp"

#include <keel/algo.h>
#include <keel/arena.h>
#include <keel/array.h>
#include <keel/core.h>
#include <keel/format.h>
#include <keel/fs.h>
#include <keel/math.h>
#include <keel/memory.h>
#include <keel/static_array.h>
#include <keel/string.h>

#include <keel/imagefile.h>
#include <numkit/graphics/figure_render.hpp>
#include <numkit/graphics/figure_render_state.hpp>
#include <numkit/graphics/graphics_scene.hpp>
#include <numkit/value/cell_ops.hpp>
#include <numkit/value/string_ops.hpp>
#include <numkit/value/coercions.hpp>

#include "figure/figure_internal.hpp"

namespace numkit::ide {

namespace worker_detail {

void decimateScatter2D(
    const FastVecReader& xr,
    const FastVecReader& yr,
    const FastVecReader& zr,
    bool is_3d,
    bool clip_to_viewport,
    const Value& size_val,
    const Value& cdata_val,
    keel::f64 x_lo,
    keel::f64 x_hi,
    keel::f64 y_lo,
    keel::f64 y_hi,
    WireSeriesData& dst
) {
    const keel::usize n = is_3d ? keel::min(xr.len, keel::min(yr.len, zr.len)) : keel::min(xr.len, yr.len);
    dst.raw_point_count = n;
    if (n == 0u) return;

    const FastVecReader sr = FastVecReader::fromValue(size_val);
    const bool scalar_size = (sr.len == 1u);
    const bool vec_size = (sr.len == n);
    if (scalar_size) {
        const keel::f64 area = sr.at(0u);
        if (keel::is_finite(area) && area > 0.0) {
            dst.marker_size = keel::as<keel::f32>(keel::sqrt(area));
        }
    }

    const bool single_rgb_cdata = cdata_val.isNumeric() && cdata_val.dims().rows() == 1u && cdata_val.dims().cols() == 3u;
    const bool rgb_cdata = !single_rgb_cdata && cdata_val.isNumeric() && cdata_val.dims().rows() == n && cdata_val.dims().cols() == 3u;
    const bool vec_cdata = !single_rgb_cdata && !rgb_cdata && cdata_val.isNumeric() && cdata_val.numel() == n;
    const FastVecReader cr = vec_cdata ? FastVecReader::fromValue(cdata_val) : FastVecReader{};
    keel::ArenaTemp cdata_scratch = keel::get_scratch();
    const keel::ArrayRef<keel::f64> rgb_cdv = rgb_cdata ? coerce::viewDouble(cdata_val, cdata_scratch) : keel::ArrayRef<keel::f64>{};
    if (single_rgb_cdata) {
        WireRgb singleRgb{};
        if (extractWireRgb(cdata_val, singleRgb)) {
            dst.color = singleRgb;
            if (dst.marker_face_mode != WireColorMode::Fixed) dst.marker_face_color = singleRgb;
            if (dst.marker_edge_mode != WireColorMode::Fixed) dst.marker_edge_color = singleRgb;
        }
    }

    constexpr keel::usize kExactScatterMax = 25000u;
    if (n <= kExactScatterMax) {
        dst.x = copyAllVec(xr);
        dst.y = copyAllVec(yr);
        if (is_3d) dst.z = copyAllVec(zr);
        if (vec_size) dst.sizes = copyAllVec(sr);
        if (rgb_cdata) {
            dst.cdata_cols = 3u;
            dst.cdata.resize(n * 3u);
            for (keel::usize i = 0u; i < n; ++i) {
                dst.cdata[i * 3u + 0u] = rgb_cdv[i + 0u * n];
                dst.cdata[i * 3u + 1u] = rgb_cdv[i + 1u * n];
                dst.cdata[i * 3u + 2u] = rgb_cdv[i + 2u * n];
            }
        } else if (vec_cdata) {
            dst.cdata_cols = 1u;
            dst.cdata = copyAllVec(cr);
        }
        return;
    }

    // Viewport filter + 2D spatial bin occupancy grid (320 x 240 x 2 slots = max ~38k points)
    const keel::f64 x_pad = (x_hi > x_lo) ? (x_hi - x_lo) * 0.05 : 1.0;
    const keel::f64 y_pad = (y_hi > y_lo) ? (y_hi - y_lo) * 0.05 : 1.0;
    const keel::f64 vx0 = x_lo - x_pad;
    const keel::f64 vx1 = x_hi + x_pad;
    const keel::f64 vy0 = y_lo - y_pad;
    const keel::f64 vy1 = y_hi + y_pad;
    const keel::f64 inv_dx = (vx1 > vx0) ? (320.0 / (vx1 - vx0)) : 1.0;
    const keel::f64 inv_dy = (vy1 > vy0) ? (240.0 / (vy1 - vy0)) : 1.0;

    // First check how many points fall inside the current 2D view window
    keel::Array<keel::usize> vis_indices;
    if (clip_to_viewport && vx1 > vx0 && vy1 > vy0) {
        for (keel::usize i = 0u; i < n; ++i) {
            const keel::f64 xv = xr.at(i);
            const keel::f64 yv = yr.at(i);
            if (xv >= vx0 && xv <= vx1 && yv >= vy0 && yv <= vy1) {
                if (vis_indices.size() <= kExactScatterMax) {
                    vis_indices.push_back(i);
                } else {
                    break;
                }
            }
        }
    }

    auto emitPoint = [&](keel::usize i) {
        dst.x.push_back(xr.at(i));
        dst.y.push_back(yr.at(i));
        if (is_3d) dst.z.push_back(zr.at(i));
        if (vec_size) dst.sizes.push_back(sr.at(i));
        if (rgb_cdata) {
            dst.cdata.push_back(rgb_cdv[i + 0u * n]);
            dst.cdata.push_back(rgb_cdv[i + 1u * n]);
            dst.cdata.push_back(rgb_cdv[i + 2u * n]);
        } else if (vec_cdata) {
            dst.cdata.push_back(cr.at(i));
        }
    };

    if (rgb_cdata) dst.cdata_cols = 3u;
    else if (vec_cdata) dst.cdata_cols = 1u;

    if (clip_to_viewport && !vis_indices.empty() && vis_indices.size() <= kExactScatterMax) {
        dst.x.reserve(vis_indices.size());
        dst.y.reserve(vis_indices.size());
        for (keel::usize k = 0u; k < vis_indices.size(); ++k) {
            emitPoint(vis_indices[k]);
        }
        dst.decimated = (vis_indices.size() < n);
        return;
    }

    dst.decimated = true;
    constexpr keel::usize kGridW = 320u;
    constexpr keel::usize kGridH = 240u;
    keel::Array<keel::u8> cell_counts;
    cell_counts.resize(kGridW * kGridH, 0u);

    dst.x.reserve(kExactScatterMax);
    dst.y.reserve(kExactScatterMax);

    const keel::usize stride = !clip_to_viewport ? keel::max<keel::usize>(1u, n / kExactScatterMax) : 1u;
    for (keel::usize i = 0u; i < n; i += stride) {
        const keel::f64 xv = xr.at(i);
        const keel::f64 yv = yr.at(i);
        if (!keel::is_finite(xv) || !keel::is_finite(yv)) continue;
        if (is_3d && !keel::is_finite(zr.at(i))) continue;
        if (clip_to_viewport) {
            if (xv < vx0 || xv > vx1 || yv < vy0 || yv > vy1) continue;
            const keel::usize gx = keel::min<keel::usize>(kGridW - 1u, keel::as<keel::usize>(keel::max(0.0, (xv - vx0) * inv_dx)));
            const keel::usize gy = keel::min<keel::usize>(kGridH - 1u, keel::as<keel::usize>(keel::max(0.0, (yv - vy0) * inv_dy)));
            const keel::usize cell = gy * kGridW + gx;
            if (cell_counts[cell] >= 2u) continue;
            ++cell_counts[cell];
        }
        emitPoint(i);
    }
}

void computeBoxSummaries(
    const Value& x_val,
    const Value& y_val,
    keel::Array<WireBoxSummary>& out_boxes
) {
    out_boxes.clear();
    if (!y_val.isNumeric() || y_val.isEmpty()) return;

    auto summarizeSample = [](keel::Array<keel::f64>& vals, keel::f64 x_pos, keel::f64 width) -> WireBoxSummary {
        WireBoxSummary b;
        b.x_pos = x_pos;
        b.box_width = width;
        if (vals.empty()) return b;
        keel::sort(vals.begin(), vals.end());
        auto quantile = [&](keel::f64 p) -> keel::f64 {
            if (vals.size() == 1u) return vals[0u];
            const keel::f64 idx = p * keel::as<keel::f64>(vals.size() - 1u);
            const keel::usize i0 = keel::as<keel::usize>(keel::floor(idx));
            const keel::usize i1 = keel::min(i0 + 1u, vals.size() - 1u);
            const keel::f64 f = idx - keel::as<keel::f64>(i0);
            return vals[i0] * (1.0 - f) + vals[i1] * f;
        };
        b.q1 = quantile(0.25);
        b.median = quantile(0.50);
        b.q3 = quantile(0.75);
        const keel::f64 iqr = b.q3 - b.q1;
        const keel::f64 fence_lo = b.q1 - 1.5 * iqr;
        const keel::f64 fence_hi = b.q3 + 1.5 * iqr;
        b.whisker_lo = b.q1;
        b.whisker_hi = b.q3;
        bool set_lo = false;
        for (keel::usize i = 0u; i < vals.size(); ++i) {
            const keel::f64 v = vals[i];
            if (v < fence_lo || v > fence_hi) {
                if (b.outliers.size() < 512u) {
                    b.outliers.push_back(v);
                }
            } else {
                if (!set_lo) {
                    b.whisker_lo = v;
                    set_lo = true;
                }
                b.whisker_hi = v;
            }
        }
        return b;
    };

    const keel::usize rows = y_val.dims().rows();
    const keel::usize cols = y_val.dims().cols();
    keel::ArenaTemp scratch = keel::get_scratch();
    const keel::ArrayRef<keel::f64> yv_dbl = coerce::viewDouble(y_val, scratch);
    if (x_val.isNumeric() && !x_val.isEmpty() && x_val.numel() == y_val.numel()) {
        const keel::ArrayRef<keel::f64> xv_dbl = coerce::viewDouble(x_val, scratch);
        // Grouped by distinct X values
        keel::Array<keel::f64> groups;
        for (keel::usize i = 0u; i < xv_dbl.size(); ++i) {
            const keel::f64 gx = xv_dbl[i];
            if (!keel::is_finite(gx)) continue;
            bool exists = false;
            for (keel::usize k = 0u; k < groups.size(); ++k) {
                if (groups[k] == gx) { exists = true; break; }
            }
            if (!exists && groups.size() < 256u) {
                groups.push_back(gx);
            }
        }
        keel::sort(groups.begin(), groups.end());
        keel::f64 min_gap = 1.0;
        for (keel::usize k = 1u; k < groups.size(); ++k) {
            min_gap = keel::min(min_gap, keel::max(0.1, groups[k] - groups[k - 1u]));
        }
        for (keel::usize g = 0u; g < groups.size(); ++g) {
            keel::Array<keel::f64> sample;
            for (keel::usize i = 0u; i < yv_dbl.size(); ++i) {
                if (xv_dbl[i] == groups[g]) {
                    const keel::f64 yv = yv_dbl[i];
                    if (keel::is_finite(yv)) sample.push_back(yv);
                }
            }
            if (!sample.empty()) {
                out_boxes.push_back(summarizeSample(sample, groups[g], min_gap * 0.5));
            }
        }
        return;
    }

    if (rows == 1u || cols == 1u) {
        keel::Array<keel::f64> sample;
        sample.reserve(yv_dbl.size());
        for (keel::usize i = 0u; i < yv_dbl.size(); ++i) {
            const keel::f64 yv = yv_dbl[i];
            if (keel::is_finite(yv)) sample.push_back(yv);
        }
        out_boxes.push_back(summarizeSample(sample, 1.0, 0.5));
    } else {
        for (keel::usize c = 0u; c < cols; ++c) {
            keel::Array<keel::f64> sample;
            sample.reserve(rows);
            for (keel::usize r = 0u; r < rows; ++r) {
                const keel::f64 yv = yv_dbl[r + c * rows];
                if (keel::is_finite(yv)) sample.push_back(yv);
            }
            out_boxes.push_back(summarizeSample(sample, keel::as<keel::f64>(c + 1u), 0.5));
        }
    }
}

namespace {

enum class MonoDir : keel::u8 {
    None = 0u,
    Asc = 1u,
    Desc = 2u,
};

[[nodiscard]] MonoDir detectMonotonic1D(keel::ArrayRef<keel::f64> coords, keel::usize count) noexcept {
    if (coords.size() < count || count < 2u) return MonoDir::None;
    for (keel::usize i = 0u; i < count; ++i) {
        if (!keel::is_finite(coords[i])) return MonoDir::None;
    }
    const bool tryAsc = (coords[count - 1u] >= coords[0u]);
    if (tryAsc) {
        for (keel::usize i = 1u; i < count; ++i) {
            if (coords[i] < coords[i - 1u]) return MonoDir::None;
        }
        return MonoDir::Asc;
    }
    for (keel::usize i = 1u; i < count; ++i) {
        if (coords[i] > coords[i - 1u]) return MonoDir::None;
    }
    return MonoDir::Desc;
}

[[nodiscard]] inline keel::f64 coordAsc(
    keel::ArrayRef<keel::f64> coords,
    keel::usize count,
    MonoDir dir,
    keel::usize ascIdx
) noexcept {
    return (dir == MonoDir::Desc) ? coords[count - 1u - ascIdx] : coords[ascIdx];
}

[[nodiscard]] keel::usize lowerBoundAsc(
    keel::ArrayRef<keel::f64> coords,
    keel::usize count,
    MonoDir dir,
    keel::usize lo,
    keel::usize hi,
    keel::f64 target
) noexcept {
    while (lo < hi) {
        const keel::usize mid = lo + (hi - lo) / 2u;
        if (coordAsc(coords, count, dir, mid) < target) lo = mid + 1u;
        else hi = mid;
    }
    return lo;
}

[[nodiscard]] keel::usize upperBoundAsc(
    keel::ArrayRef<keel::f64> coords,
    keel::usize count,
    MonoDir dir,
    keel::usize lo,
    keel::usize hi,
    keel::f64 target
) noexcept {
    while (lo < hi) {
        const keel::usize mid = lo + (hi - lo) / 2u;
        if (coordAsc(coords, count, dir, mid) <= target) lo = mid + 1u;
        else hi = mid;
    }
    return lo;
}

void computeQuantizedAxisWindow(
    keel::ArrayRef<keel::f64> coords,
    keel::usize count,
    MonoDir dir,
    bool isLog,
    keel::f64 limLo,
    keel::f64 limHi,
    keel::usize& outStart,
    keel::usize& outEnd
) noexcept {
    outStart = 0u;
    outEnd = count;
    if (dir == MonoDir::None || count < 8u || !keel::is_finite(limLo) || !keel::is_finite(limHi) || !(limHi > limLo)) {
        return;
    }
    if (isLog && !(limHi > 0.0)) {
        return;
    }

    keel::usize firstValidIdx = 0u;
    if (isLog) {
        firstValidIdx = upperBoundAsc(coords, count, dir, 0u, count, 0.0);
        if (firstValidIdx >= count) return;
    }
    const keel::f64 firstCoord = coordAsc(coords, count, dir, firstValidIdx);
    const keel::f64 lastCoord = coordAsc(coords, count, dir, count - 1u);
    if (isLog && !(lastCoord > firstCoord)) return;

    const keel::f64 uDataMin = isLog ? keel::log10(firstCoord) : firstCoord;
    const keel::f64 uDataMax = isLog ? keel::log10(lastCoord) : lastCoord;
    const keel::f64 uTotal = uDataMax - uDataMin;
    if (!(uTotal > 1e-12)) return;

    const keel::f64 uLo = isLog ? keel::log10(keel::max(firstCoord, keel::max(1e-300, limLo))) : limLo;
    const keel::f64 uHi = isLog ? keel::log10(keel::max(1e-300, limHi)) : limHi;
    const keel::f64 uSpan = uHi - uLo;
    if (!(uSpan > 0.0) || uSpan >= 0.75 * uTotal) return;

    const keel::f64 step = keel::pow(2.0, keel::floor(keel::log2(uSpan) + 1e-9)) * 0.5;
    if (!(step > 0.0) || !keel::is_finite(step)) return;

    const keel::f64 winULo = keel::floor((uLo - 0.5 * uSpan) / step) * step;
    const keel::f64 winUHi = keel::ceil((uHi + 0.5 * uSpan) / step) * step;
    const keel::f64 valLo = isLog ? keel::pow(10.0, winULo) : winULo;
    const keel::f64 valHi = isLog ? keel::pow(10.0, winUHi) : winUHi;

    keel::usize lo = lowerBoundAsc(coords, count, dir, 0u, count, valLo);
    keel::usize hi = upperBoundAsc(coords, count, dir, lo, count, valHi);
    lo = (lo > 0u) ? (lo - 1u) : 0u;
    hi = keel::min(count, hi + 1u);
    if (isLog && coordAsc(coords, count, dir, 0u) <= 0.0 && lo == 1u && winULo <= uDataMin) {
        lo = 0u;
    }
    const keel::usize minWin = keel::min<keel::usize>(count, 4u);
    if (hi < lo + minWin) {
        if (lo + minWin <= count) {
            hi = lo + minWin;
        } else {
            hi = count;
            lo = count - minWin;
        }
    }
    if (dir == MonoDir::Desc) {
        outStart = count - hi;
        outEnd = count - lo;
    } else {
        outStart = lo;
        outEnd = hi;
    }
}

void buildAxisSampleSchedule(
    keel::ArrayRef<keel::f64> coords,
    keel::usize count,
    bool has1DVec,
    keel::usize rStart,
    keel::usize rEnd,
    keel::usize targetN,
    bool isLog,
    MonoDir dir,
    keel::Array<keel::usize>& outIdx,
    keel::Array<keel::usize>& outMidB0,
    keel::Array<keel::usize>& outMidB1
) {
    const keel::usize visN = rEnd - rStart;
    outIdx.clear();
    outMidB0.clear();
    outMidB1.clear();
    if (visN == 0u || targetN == 0u) return;

    const keel::usize effTarget = keel::min(visN, targetN);
    outIdx.reserve(effTarget);

    if (visN <= effTarget) {
        for (keel::usize i = rStart; i < rEnd; ++i) {
            outIdx.push_back(i);
        }
    } else if (isLog && dir != MonoDir::None && has1DVec && effTarget >= 2u) {
        const keel::usize ascStart = (dir == MonoDir::Desc) ? (count - rEnd) : rStart;
        const keel::usize ascEnd = (dir == MonoDir::Desc) ? (count - rStart) : rEnd;
        const keel::f64 lastAsc = coordAsc(coords, count, dir, ascEnd - 1u);
        if (!(lastAsc > 0.0)) {
            for (keel::usize i = 0u; i < effTarget; ++i) {
                const keel::usize idx = (i + 1u == effTarget)
                    ? (rEnd - 1u)
                    : (rStart + (i * (visN - 1u)) / (effTarget - 1u));
                outIdx.push_back(idx);
            }
        } else {
            keel::ArenaTemp tmp = keel::get_scratch();
            keel::Array<keel::usize> ascIdx(tmp.allocator());
            ascIdx.reserve(effTarget);
            const keel::usize posStart = upperBoundAsc(coords, count, dir, ascStart, ascEnd, 0.0);
            keel::usize remBudget = effTarget;
            if (posStart > ascStart) {
                ascIdx.push_back(posStart - 1u);
                remBudget = effTarget - 1u;
            }
            const keel::usize posCount = ascEnd - posStart;
            if (posCount <= remBudget) {
                for (keel::usize i = posStart; i < ascEnd; ++i) {
                    ascIdx.push_back(i);
                }
            } else if (remBudget == 1u) {
                ascIdx.push_back(ascEnd - 1u);
            } else {
                keel::usize prev = posStart;
                ascIdx.push_back(prev);
                keel::f64 curLog = keel::log10(coordAsc(coords, count, dir, prev));
                const keel::f64 logHi = keel::log10(lastAsc);
                keel::usize remSteps = remBudget - 1u;
                while (remSteps > 1u) {
                    if ((ascEnd - 1u - prev) <= remSteps) {
                        for (keel::usize i = prev + 1u; i < ascEnd; ++i) {
                            ascIdx.push_back(i);
                        }
                        remSteps = 0u;
                        break;
                    }
                    const keel::f64 nextTargetLog = curLog + (logHi - curLog) / keel::as<keel::f64>(remSteps);
                    const keel::f64 nextTarget = keel::pow(10.0, nextTargetLog);
                    const keel::usize maxCand = (ascEnd - 1u) - (remSteps - 1u);
                    keel::usize cand = prev + 1u;
                    if (nextTarget > coordAsc(coords, count, dir, prev + 1u)) {
                        const keel::usize lo = lowerBoundAsc(coords, count, dir, prev + 1u, maxCand + 1u, nextTarget);
                        if (lo > maxCand) {
                            cand = maxCand;
                        } else if (lo > prev + 1u) {
                            const keel::f64 dHi = keel::abs(keel::log10(coordAsc(coords, count, dir, lo)) - nextTargetLog);
                            const keel::f64 dLo = keel::abs(keel::log10(coordAsc(coords, count, dir, lo - 1u)) - nextTargetLog);
                            cand = (dLo <= dHi) ? (lo - 1u) : lo;
                        } else {
                            cand = lo;
                        }
                    }
                    ascIdx.push_back(cand);
                    prev = cand;
                    curLog = keel::log10(coordAsc(coords, count, dir, cand));
                    --remSteps;
                }
                if (remSteps >= 1u) {
                    ascIdx.push_back(ascEnd - 1u);
                }
            }
            if (dir == MonoDir::Desc) {
                for (keel::usize k = ascIdx.size(); k > 0u; --k) {
                    outIdx.push_back((count - 1u) - ascIdx[k - 1u]);
                }
            } else {
                for (keel::usize k = 0u; k < ascIdx.size(); ++k) {
                    outIdx.push_back(ascIdx[k]);
                }
            }
        }
    } else {
        for (keel::usize i = 0u; i < effTarget; ++i) {
            const keel::usize idx = (effTarget <= 1u)
                ? rStart
                : ((i + 1u == effTarget)
                    ? (rEnd - 1u)
                    : (rStart + (i * (visN - 1u)) / (effTarget - 1u)));
            outIdx.push_back(idx);
        }
    }

    const keel::usize outN = outIdx.size();
    outMidB0.resize(outN, rStart);
    outMidB1.resize(outN, rEnd);
    for (keel::usize m = 0u; m < outN; ++m) {
        const keel::usize b0 = (m == 0u) ? rStart : ((outIdx[m - 1u] + outIdx[m] + 1u) / 2u);
        const keel::usize b1 = (m + 1u == outN) ? rEnd : keel::max(b0 + 1u, (outIdx[m] + outIdx[m + 1u] + 1u) / 2u);
        outMidB0[m] = keel::clamp(b0, rStart, rEnd - 1u);
        outMidB1[m] = keel::clamp(b1, outMidB0[m] + 1u, rEnd);
    }
}

struct Grid2DTileSlot {
    bool valid = false;
    keel::u64 last_used_tick = 0u;
    keel::usize max_dim = 0u;
    bool is_3d = false;
    WireColorMode face_mode = WireColorMode::Fixed;
    bool x_log = false;
    bool y_log = false;
    keel::usize r_start = 0u;
    keel::usize r_end = 0u;
    keel::usize c_start = 0u;
    keel::usize c_end = 0u;
    bool decimated = false;
    keel::u32 grid_rows = 0u;
    keel::u32 grid_cols = 0u;
    keel::u8 cdata_cols = 0u;
    keel::Array<keel::f64> x{};
    keel::Array<keel::f64> y{};
    keel::Array<keel::f64> z{};
    keel::Array<keel::f64> cdata{};
};

struct Grid2DCacheEntry {
    const gfx::GraphicsScene* scene = nullptr;
    gfx::NodeId node_id = gfx::kInvalidNodeId;
    keel::u64 node_version = 0u;
    keel::u64 last_scene_gen = 0u;
    keel::u64 last_used_tick = 0u;

    // Level 1: Source matrix invariants across all zoom/pan tiles for a fixed node_version
    bool stats_valid = false;
    keel::usize src_r = 0u;
    keel::usize src_c = 0u;
    MonoDir x_dir = MonoDir::None;
    MonoDir y_dir = MonoDir::None;
    bool has_c_lo_hi = false;
    keel::f64 c_min = 0.0;
    keel::f64 c_max = 1.0;
    keel::f64 c_mean = 0.0;

    // Level 2: 2-way LRU cache of downsampled tile results (avoids modal vs overview ping-pong)
    keel::StaticArray<Grid2DTileSlot, 2> tiles{};
};

constexpr keel::usize kMaxGridCacheEntries = 8u;

keel::Array<Grid2DCacheEntry>& grid2DCache() {
    static keel::Array<Grid2DCacheEntry> cache;
    return cache;
}

keel::u64& grid2DCacheTick() noexcept {
    static keel::u64 tick = 0u;
    return tick;
}

[[nodiscard]] Grid2DCacheEntry* findOrAllocGrid2DCacheEntry(
    const gfx::GraphicsScene& scene,
    gfx::NodeId node_id
) {
    auto& cache = grid2DCache();
    for (keel::usize i = 0u; i < cache.size(); ++i) {
        if (cache[i].scene == &scene && cache[i].node_id == node_id) {
            cache[i].last_used_tick = ++grid2DCacheTick();
            return &cache[i];
        }
    }
    if (cache.size() < kMaxGridCacheEntries) {
        cache.push_back(Grid2DCacheEntry{});
        Grid2DCacheEntry& e = cache.back();
        e.scene = &scene;
        e.node_id = node_id;
        e.last_used_tick = ++grid2DCacheTick();
        return &e;
    }
    keel::usize lru = 0u;
    for (keel::usize i = 1u; i < cache.size(); ++i) {
        if (cache[i].last_used_tick < cache[lru].last_used_tick) {
            lru = i;
        }
    }
    cache[lru] = Grid2DCacheEntry{};
    cache[lru].scene = &scene;
    cache[lru].node_id = node_id;
    cache[lru].last_used_tick = ++grid2DCacheTick();
    return &cache[lru];
}

void copyF64Array(keel::Array<keel::f64>& dst, const keel::Array<keel::f64>& src) {
    dst.resize(src.size());
    if (!src.empty()) {
        keel::mem_copy(dst.data(), src.data(), src.size() * sizeof(keel::f64));
    }
}

} // namespace

void pruneGrid2DCacheForScene(const gfx::GraphicsScene& scene) noexcept {
    auto& cache = grid2DCache();
    keel::usize i = 0u;
    while (i < cache.size()) {
        if (cache[i].scene == &scene && !scene.hasNode(cache[i].node_id)) {
            cache.swap_remove(i);
        } else {
            ++i;
        }
    }
}

void extractGrid2DDownsampled(
    const Value& x_val,
    const Value& y_val,
    const Value& z_val,
    const Value& c_val,
    keel::usize max_dim,
    WireSeriesData& dst,
    bool x_log,
    bool y_log,
    bool clip_to_viewport,
    keel::f64 x_lo,
    keel::f64 x_hi,
    keel::f64 y_lo,
    keel::f64 y_hi,
    const gfx::GraphicsScene* cache_scene,
    gfx::NodeId cache_node_id
) {
    if (!z_val.isNumeric() || z_val.isEmpty()) return;
    const keel::usize src_r = z_val.dims().rows();
    const keel::usize src_c = z_val.dims().cols();
    if (src_r == 0u || src_c == 0u) return;

    dst.raw_point_count = src_r * src_c;
    const keel::usize max_nodes = max_dim * max_dim;

    const bool x_is_mat = x_val.isNumeric() && x_val.dims().rows() == src_r && x_val.dims().cols() == src_c;
    const bool y_is_mat = y_val.isNumeric() && y_val.dims().rows() == src_r && y_val.dims().cols() == src_c;
    const bool has_c_mat = c_val.isNumeric() && c_val.dims().rows() == src_r && c_val.dims().cols() == src_c;

    keel::ArenaTemp scratch = keel::get_scratch();
    const keel::ArrayRef<keel::f64> xv_dbl = x_val.isNumeric() ? coerce::viewDouble(x_val, scratch) : keel::ArrayRef<keel::f64>{};
    const keel::ArrayRef<keel::f64> yv_dbl = y_val.isNumeric() ? coerce::viewDouble(y_val, scratch) : keel::ArrayRef<keel::f64>{};
    const bool has_vec_x = (!x_is_mat && x_val.isNumeric() && xv_dbl.size() >= src_c);
    const bool has_vec_y = (!y_is_mat && y_val.isNumeric() && yv_dbl.size() >= src_r);

    Grid2DCacheEntry* ce = nullptr;
    if (cache_scene != nullptr && cache_node_id != gfx::kInvalidNodeId && cache_scene->hasNode(cache_node_id)) {
        ce = findOrAllocGrid2DCacheEntry(*cache_scene, cache_node_id);
        const keel::u64 cur_gen = cache_scene->generation();
        const keel::u64 cur_ver = cache_scene->nodeVersion(cache_node_id);
        if (ce->last_scene_gen > cur_gen || ce->node_version != cur_ver ||
            ce->src_r != src_r || ce->src_c != src_c) {
            ce->stats_valid = false;
            for (keel::usize t = 0u; t < ce->tiles.size(); ++t) {
                ce->tiles[t].valid = false;
            }
            ce->node_version = cur_ver;
            ce->src_r = src_r;
            ce->src_c = src_c;
        }
        ce->last_scene_gen = cur_gen;
    }

    MonoDir x_dir = MonoDir::None;
    MonoDir y_dir = MonoDir::None;
    keel::f64 c_mean = 0.0;
    keel::ArrayRef<keel::f64> zv_dbl{};
    keel::ArrayRef<keel::f64> cv_dbl{};

    if (ce != nullptr && ce->stats_valid) {
        x_dir = ce->x_dir;
        y_dir = ce->y_dir;
        c_mean = ce->c_mean;
        if (ce->has_c_lo_hi) {
            dst.c_min = ce->c_min;
            dst.c_max = ce->c_max;
        }
    } else {
        zv_dbl = coerce::viewDouble(z_val, scratch);
        cv_dbl = has_c_mat ? coerce::viewDouble(c_val, scratch) : keel::ArrayRef<keel::f64>{};
        x_dir = has_vec_x ? detectMonotonic1D(xv_dbl, src_c) : MonoDir::None;
        y_dir = has_vec_y ? detectMonotonic1D(yv_dbl, src_r) : MonoDir::None;

        // Compute exact global color range and mean across the full undecimated source matrix first.
        keel::f64 c_lo = keel::Limits<keel::f64>::infinity();
        keel::f64 c_hi = -keel::Limits<keel::f64>::infinity();
        keel::f64 c_sum = 0.0;
        keel::usize c_cnt = 0u;
        const keel::ArrayRef<keel::f64> full_c = has_c_mat ? cv_dbl : zv_dbl;
        for (keel::usize k = 0u; k < full_c.size(); ++k) {
            const keel::f64 v = full_c[k];
            if (keel::is_finite(v)) {
                if (v < c_lo) c_lo = v;
                if (v > c_hi) c_hi = v;
                c_sum += v;
                ++c_cnt;
            }
        }
        c_mean = (c_cnt > 0u) ? (c_sum / keel::as<keel::f64>(c_cnt)) : 0.0;
        const bool has_c = keel::is_finite(c_lo) && keel::is_finite(c_hi);
        if (has_c) {
            dst.c_min = c_lo;
            dst.c_max = (c_hi > c_lo) ? c_hi : (c_lo + 1.0);
        }
        if (ce != nullptr) {
            ce->stats_valid = true;
            ce->x_dir = x_dir;
            ce->y_dir = y_dir;
            ce->has_c_lo_hi = has_c;
            ce->c_min = dst.c_min;
            ce->c_max = dst.c_max;
            ce->c_mean = c_mean;
        }
    }

    keel::usize r_start = 0u, r_end = src_r;
    keel::usize c_start = 0u, c_end = src_c;
    if (clip_to_viewport && !dst.is_3d && src_r * src_c > max_nodes) {
        computeQuantizedAxisWindow(xv_dbl, src_c, x_dir, x_log, x_lo, x_hi, c_start, c_end);
        computeQuantizedAxisWindow(yv_dbl, src_r, y_dir, y_log, y_lo, y_hi, r_start, r_end);
    }

    if (ce != nullptr) {
        for (keel::usize t = 0u; t < ce->tiles.size(); ++t) {
            Grid2DTileSlot& slot = ce->tiles[t];
            if (slot.valid &&
                slot.max_dim == max_dim &&
                slot.is_3d == dst.is_3d &&
                slot.face_mode == dst.face_mode &&
                slot.x_log == x_log &&
                slot.y_log == y_log &&
                slot.r_start == r_start &&
                slot.r_end == r_end &&
                slot.c_start == c_start &&
                slot.c_end == c_end) {
                slot.last_used_tick = ++grid2DCacheTick();
                dst.decimated = slot.decimated;
                dst.grid_rows = slot.grid_rows;
                dst.grid_cols = slot.grid_cols;
                dst.cdata_cols = slot.cdata_cols;
                copyF64Array(dst.x, slot.x);
                copyF64Array(dst.y, slot.y);
                copyF64Array(dst.z, slot.z);
                copyF64Array(dst.cdata, slot.cdata);
                return;
            }
        }
    }

    if (zv_dbl.empty()) {
        zv_dbl = coerce::viewDouble(z_val, scratch);
        cv_dbl = has_c_mat ? coerce::viewDouble(c_val, scratch) : keel::ArrayRef<keel::f64>{};
    }
    const keel::ArrayRef<keel::f64> full_c = has_c_mat ? cv_dbl : zv_dbl;

    const keel::usize vis_r = r_end - r_start;
    const keel::usize vis_c = c_end - c_start;
    keel::usize dst_r = vis_r;
    keel::usize dst_c = vis_c;
    if (vis_r * vis_c > max_nodes) {
        const keel::f64 ratio = keel::sqrt(keel::as<keel::f64>(max_nodes) / keel::as<keel::f64>(vis_r * vis_c));
        dst_r = keel::clamp<keel::usize>(
            keel::as<keel::usize>(keel::round_i64(keel::as<keel::f64>(vis_r) * ratio)),
            keel::min<keel::usize>(vis_r, 2u),
            vis_r
        );
        dst_c = keel::clamp<keel::usize>(
            keel::as<keel::usize>(keel::round_i64(keel::as<keel::f64>(vis_c) * ratio)),
            keel::min<keel::usize>(vis_c, 2u),
            vis_c
        );
    }

    keel::Array<keel::usize> idxR(scratch.allocator());
    keel::Array<keel::usize> midB0R(scratch.allocator());
    keel::Array<keel::usize> midB1R(scratch.allocator());
    keel::Array<keel::usize> idxC(scratch.allocator());
    keel::Array<keel::usize> midB0C(scratch.allocator());
    keel::Array<keel::usize> midB1C(scratch.allocator());
    buildAxisSampleSchedule(yv_dbl, src_r, has_vec_y, r_start, r_end, dst_r, y_log, y_dir, idxR, midB0R, midB1R);
    buildAxisSampleSchedule(xv_dbl, src_c, has_vec_x, c_start, c_end, dst_c, x_log, x_dir, idxC, midB0C, midB1C);

    const keel::usize actual_r = idxR.size();
    const keel::usize actual_c = idxC.size();
    if (actual_r == 0u || actual_c == 0u) return;

    dst.decimated = (actual_r < src_r || actual_c < src_c || r_start > 0u || r_end < src_r || c_start > 0u || c_end < src_c);
    dst.grid_rows = keel::as<keel::u32>(actual_r);
    dst.grid_cols = keel::as<keel::u32>(actual_c);

    // Store X as 1D (length actual_c) or 2D row-major (actual_r * actual_c), Y as 1D (length actual_r) or 2D row-major.
    if (x_is_mat) {
        dst.x.resize(actual_r * actual_c);
        for (keel::usize r = 0u; r < actual_r; ++r) {
            const keel::usize sr = idxR[r];
            for (keel::usize c = 0u; c < actual_c; ++c) {
                const keel::usize sc = idxC[c];
                dst.x[r * actual_c + c] = xv_dbl[sr + sc * src_r];
            }
        }
    } else {
        dst.x.resize(actual_c);
        for (keel::usize c = 0u; c < actual_c; ++c) {
            const keel::usize sc = idxC[c];
            dst.x[c] = (x_val.isNumeric() && sc < xv_dbl.size())
                ? xv_dbl[sc]
                : keel::as<keel::f64>(sc + 1u);
        }
    }

    if (y_is_mat) {
        dst.y.resize(actual_r * actual_c);
        for (keel::usize r = 0u; r < actual_r; ++r) {
            const keel::usize sr = idxR[r];
            for (keel::usize c = 0u; c < actual_c; ++c) {
                const keel::usize sc = idxC[c];
                dst.y[r * actual_c + c] = yv_dbl[sr + sc * src_r];
            }
        }
    } else {
        dst.y.resize(actual_r);
        for (keel::usize r = 0u; r < actual_r; ++r) {
            const keel::usize sr = idxR[r];
            dst.y[r] = (y_val.isNumeric() && sr < yv_dbl.size())
                ? yv_dbl[sr]
                : keel::as<keel::f64>(sr + 1u);
        }
    }

    dst.z.resize(actual_r * actual_c);
    if (has_c_mat) {
        dst.cdata_cols = 1u;
        dst.cdata.resize(actual_r * actual_c);
    }

    const bool do_pool = (actual_r < vis_r || actual_c < vis_c);
    const bool flat_2d = !dst.is_3d && (dst.face_mode != WireColorMode::Interp);
    const bool check_flat_zero_z = (dst.kind == WireChartKind::Surface && !dst.is_3d && has_c_mat);
    bool all_z_zero = check_flat_zero_z;

    for (keel::usize c = 0u; c < actual_c; ++c) {
        const keel::usize sc = idxC[c];
        const bool is_last_c = (c + 1u == actual_c);
        const bool inner_c = (c > 0u && !is_last_c);
        const keel::usize pc0 = flat_2d ? sc : midB0C[c];
        const keel::usize pc1 = flat_2d ? (is_last_c ? (sc + 1u) : keel::max(sc + 1u, idxC[c + 1u])) : midB1C[c];
        const keel::usize sc_col_off = sc * src_r;
        for (keel::usize r = 0u; r < actual_r; ++r) {
            const keel::usize sr = idxR[r];
            const bool is_last_r = (r + 1u == actual_r);
            const bool inner_r = (r > 0u && !is_last_r);
            const keel::usize geom_idx = sr + sc_col_off;
            keel::usize pool_idx = geom_idx;

            if (do_pool && (flat_2d ? (!is_last_r && !is_last_c) : (inner_r && inner_c))) {
                const keel::usize pr0 = flat_2d ? sr : midB0R[r];
                const keel::usize pr1 = flat_2d ? keel::max(sr + 1u, idxR[r + 1u]) : midB1R[r];
                if (pr1 > pr0 + 1u || pc1 > pc0 + 1u) {
                    keel::f64 best_dev = -1.0;
                    for (keel::usize bc = pc0; bc < pc1; ++bc) {
                        const keel::usize col_off = bc * src_r;
                        for (keel::usize br = pr0; br < pr1; ++br) {
                            const keel::usize sidx = col_off + br;
                            const keel::f64 sv = full_c[sidx];
                            if (keel::is_finite(sv)) {
                                const keel::f64 dev = keel::abs(sv - c_mean);
                                if (dev > best_dev) {
                                    best_dev = dev;
                                    pool_idx = sidx;
                                }
                            }
                        }
                    }
                }
            }

            const keel::usize dst_idx = r * actual_c + c;
            if (has_c_mat) {
                const keel::f64 zv_val = zv_dbl[geom_idx];
                dst.z[dst_idx] = zv_val;
                if (all_z_zero && !(zv_val == 0.0)) {
                    all_z_zero = false;
                }
                dst.cdata[dst_idx] = cv_dbl[pool_idx];
            } else {
                dst.z[dst_idx] = zv_dbl[pool_idx];
            }
        }
    }

    if (all_z_zero && dst.cdata.size() == actual_r * actual_c) {
        dst.z.clear();
    }

    if (ce != nullptr) {
        keel::usize victim = 0u;
        if (ce->tiles[0].valid && !ce->tiles[1].valid) {
            victim = 1u;
        } else if (ce->tiles[0].valid && ce->tiles[1].valid &&
                   ce->tiles[1].last_used_tick < ce->tiles[0].last_used_tick) {
            victim = 1u;
        }
        Grid2DTileSlot& slot = ce->tiles[victim];
        slot.valid = true;
        slot.last_used_tick = ++grid2DCacheTick();
        slot.max_dim = max_dim;
        slot.is_3d = dst.is_3d;
        slot.face_mode = dst.face_mode;
        slot.x_log = x_log;
        slot.y_log = y_log;
        slot.r_start = r_start;
        slot.r_end = r_end;
        slot.c_start = c_start;
        slot.c_end = c_end;
        slot.decimated = dst.decimated;
        slot.grid_rows = dst.grid_rows;
        slot.grid_cols = dst.grid_cols;
        slot.cdata_cols = dst.cdata_cols;
        copyF64Array(slot.x, dst.x);
        copyF64Array(slot.y, dst.y);
        copyF64Array(slot.z, dst.z);
        copyF64Array(slot.cdata, dst.cdata);
    }
}

[[nodiscard]] const WireAxesViewOverride* findAxesOverride(
    const FigureViewRequest& req,
    keel::i32 axes_node_id
) noexcept {
    for (keel::usize i = 0u; i < req.overrides.size(); ++i) {
        if (req.overrides[i].axes_node_id == axes_node_id) {
            return &req.overrides[i];
        }
    }
    return nullptr;
}

[[nodiscard]] keel::String makeFigureDisplayTitle(
    keel::i32 fig_number,
    bool number_title,
    keel::StringRef name
) {
    if (number_title && fig_number > 0) {
        if (name.empty()) {
            return keel::format("Figure {}", fig_number);
        }
        return keel::format("Figure {}: {}", fig_number, name);
    }
    if (!name.empty()) {
        return keel::String::from(name);
    }
    return keel::format("Figure {}", keel::max<keel::i32>(1, fig_number));
}

[[nodiscard]] keel::u32 countFigureAxes(const gfx::GraphicsScene& scene, gfx::NodeId fig_id) noexcept {
    keel::u32 count = 0u;
    const keel::ArrayRef<gfx::NodeId> fig_children = scene.childIds(fig_id);
    for (keel::usize i = 0u; i < fig_children.size(); ++i) {
        const gfx::NodeId cid = fig_children[i];
        const gfx::ClassId ccls = scene.classOf(cid);
        if (ccls == gfx::ClassId::Axes ||
            ccls == gfx::ClassId::PolarAxes ||
            ccls == gfx::ClassId::HeatmapChart) {
            ++count;
        } else if (ccls == gfx::ClassId::TiledChartLayout) {
            const keel::ArrayRef<gfx::NodeId> t_children = scene.childIds(cid);
            for (keel::usize j = 0u; j < t_children.size(); ++j) {
                const gfx::ClassId tcls = scene.classOf(t_children[j]);
                if (tcls == gfx::ClassId::Axes ||
                    tcls == gfx::ClassId::PolarAxes ||
                    tcls == gfx::ClassId::HeatmapChart) {
                    ++count;
                }
            }
        }
    }
    return count;
}

} // namespace worker_detail

} // namespace numkit::ide
