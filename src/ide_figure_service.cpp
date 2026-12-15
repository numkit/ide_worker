#include "ide_figure_service.hpp"

#include <keel/algo.h>
#include <keel/arena.h>
#include <keel/array.h>
#include <keel/core.h>
#include <keel/format.h>
#include <keel/fs.h>
#include <keel/math.h>
#include <keel/memory.h>
#include <keel/string.h>

#include <keel/imagefile.h>
#include <numkit/graphics/figure_render.hpp>
#include <numkit/graphics/figure_render_state.hpp>
#include <numkit/graphics/graphics_scene.hpp>
#include <numkit/value/cell_ops.hpp>
#include <numkit/value/string_ops.hpp>
#include <numkit/value/coercions.hpp>

namespace numkit::ide {

namespace {

[[nodiscard]] bool eqNoCase(keel::StringRef a, keel::StringRef b) noexcept {
    return a.equals_ignore_ascii_case(b);
}

[[nodiscard]] keel::u8 clampByte01(keel::f64 d) noexcept {
    if (!keel::is_finite(d) || d <= 0.0) return 0u;
    if (d >= 1.0) return 255u;
    return keel::as<keel::u8>(keel::round_i64(d * 255.0));
}

[[nodiscard]] bool extractWireRgb(const Value& v, WireRgb& out) noexcept {
    if (!v.isNumeric() || v.numel() < 3u) {
        return false;
    }
    keel::ArenaTemp scratch = keel::get_scratch();
    const keel::ArrayRef<keel::f64> dv = coerce::viewDouble(v, scratch);
    out = WireRgb(
        clampByte01(dv[0u]),
        clampByte01(dv[1u]),
        clampByte01(dv[2u])
    );
    return true;
}

/// Zero-overhead fast reader for 1D numeric `Value`s (direct `double*` pointer when DOUBLE, converted buffer otherwise, or implicit `1..N`).
struct FastVecReader {
    const keel::f64* dbl = nullptr;
    keel::Array<keel::f64> owned;
    keel::usize len = 0u;
    bool implicit_1_to_n = false;

    static FastVecReader fromValue(const Value& v, keel::usize fallback_len = 0u) {
        FastVecReader r;
        if (v.isNumeric() && !v.isEmpty()) {
            r.len = v.numel();
            if (v.type() == ValueType::DOUBLE) {
                r.dbl = v.data<keel::f64>();
            } else {
                r.owned.resize(r.len);
                coerce::copyAsDouble(v, r.owned.data());
            }
        } else if (fallback_len > 0u) {
            r.len = fallback_len;
            r.implicit_1_to_n = true;
        }
        return r;
    }

    static FastVecReader fromArray(keel::ArrayRef<keel::f64> arr) noexcept {
        FastVecReader r;
        r.dbl = arr.data();
        r.len = arr.size();
        return r;
    }

    [[nodiscard]] keel::f64 at(keel::usize idx) const noexcept {
        if (implicit_1_to_n) {
            return keel::as<keel::f64>(idx + 1u);
        }
        if (idx < len) {
            if (dbl != nullptr) {
                return dbl[idx];
            }
            if (idx < owned.size()) {
                return owned[idx];
            }
        }
        return keel::Limits<keel::f64>::quiet_nan();
    }
};

[[nodiscard]] keel::Array<keel::f64> copyAllVec(const FastVecReader& r) {
    keel::Array<keel::f64> out;
    if (r.len == 0u) return out;
    out.resize(r.len);
    if (r.dbl != nullptr) {
        for (keel::usize i = 0u; i < r.len; ++i) {
            out[i] = r.dbl[i];
        }
    } else if (!r.owned.empty()) {
        for (keel::usize i = 0u; i < r.len; ++i) {
            out[i] = r.owned[i];
        }
    } else {
        for (keel::usize i = 0u; i < r.len; ++i) {
            out[i] = r.at(i);
        }
    }
    return out;
}

[[nodiscard]] keel::Array<keel::f64> extractVec1D(const Value& v) {
    keel::Array<keel::f64> out;
    if (!v.isNumeric() || v.isEmpty()) return out;
    out.resize(v.numel());
    coerce::copyAsDouble(v, out.data());
    return out;
}

[[nodiscard]] keel::String safeValueToString(const Value& v) {
    if (v.isEmpty()) return {};
    if (v.isText()) {
        return v.toString();
    }
    if (v.type() == ValueType::LOGICAL && v.logicalSpan().data() != nullptr) {
        return keel::String::from(v.logicalSpan().data()[0u] ? "on" : "off");
    }
    if (v.isNumeric() && v.isScalar()) {
        if (!v.isComplex()) {
            return keel::format("{}", v.toScalar());
        }
        keel::ArenaTemp scratch = keel::get_scratch();
        return keel::format("{}", coerce::viewDouble(v, scratch)[0u]);
    }
    return {};
}

[[nodiscard]] keel::String propStr(
    const gfx::GraphicsScene& scene,
    gfx::NodeId id,
    const char* prop,
    keel::Allocator* mr
) {
    if (!scene.hasProperty(id, prop)) return {};
    return safeValueToString(scene.getProperty(id, prop, mr));
}

[[nodiscard]] keel::f64 propScalar(
    const gfx::GraphicsScene& scene,
    gfx::NodeId id,
    const char* prop,
    keel::Allocator* mr,
    keel::f64 fallback = keel::Limits<keel::f64>::quiet_nan()
) {
    if (!scene.hasProperty(id, prop)) return fallback;
    const Value v = scene.getProperty(id, prop, mr);
    if (!v.isNumeric() || v.isEmpty()) return fallback;
    if (v.isScalar() && !v.isComplex()) {
        return v.toScalar();
    }
    keel::ArenaTemp scratch = keel::get_scratch(mr);
    return coerce::viewDouble(v, scratch)[0u];
}

[[nodiscard]] keel::Array<keel::String> extractStringList(const Value& v) {
    keel::Array<keel::String> out;
    if (v.isEmpty()) return out;
    if (v.isCell()) {
        out.reserve(v.numel());
        for (keel::usize i = 0u; i < v.numel(); ++i) {
            out.push_back(safeValueToString(cells::at(v, i)));
        }
    } else if (v.isText()) {
        if (v.isString() && v.numel() > 1u) {
            out.reserve(v.numel());
            for (keel::usize i = 0u; i < v.numel(); ++i) {
                out.push_back(keel::String::from(strings::elemRef(v, i)));
            }
        } else {
            out.push_back(safeValueToString(v));
        }
    }
    return out;
}

[[nodiscard]] WireLineStyle parseWireLineStyle(keel::StringRef ls) noexcept {
    if (ls == "--") return WireLineStyle::Dashed;
    if (ls == ":")  return WireLineStyle::Dotted;
    if (ls == "-.") return WireLineStyle::DashDot;
    if (eqNoCase(ls, "none")) return WireLineStyle::None;
    return WireLineStyle::Solid;
}

void parseColorProp(
    const gfx::GraphicsScene& scene,
    gfx::NodeId id,
    const char* prop,
    keel::Allocator* mr,
    WireRgb& out_rgb,
    WireColorMode& out_mode
) {
    if (!scene.hasProperty(id, prop)) return;
    const Value v = scene.getProperty(id, prop, mr);
    WireRgb c;
    if (extractWireRgb(v, c)) {
        out_rgb = c;
        out_mode = WireColorMode::Fixed;
        return;
    }
    if (v.isText()) {
        const keel::String s = v.toString();
        if (eqNoCase(s.as_ref(), "none"))   out_mode = WireColorMode::None;
        else if (eqNoCase(s.as_ref(), "flat"))   out_mode = WireColorMode::Flat;
        else if (eqNoCase(s.as_ref(), "interp")) out_mode = WireColorMode::Interp;
        else if (eqNoCase(s.as_ref(), "auto"))   out_mode = WireColorMode::Auto;
    }
}

void buildColormapLut256(
    const gfx::GraphicsScene& scene,
    gfx::NodeId ax_id,
    gfx::NodeId fig_id,
    keel::Allocator* mr,
    keel::Array<WireRgb>& out_lut,
    keel::String& out_name
) {
    out_lut.clear();
    out_lut.resize(256u);

    auto resampleTable = [&](const WireRgb* src, keel::usize n) {
        if (n == 0u) return;
        if (n == 1u) {
            for (keel::usize i = 0u; i < 256u; ++i) out_lut[i] = src[0u];
            return;
        }
        for (keel::usize i = 0u; i < 256u; ++i) {
            const keel::f64 pos = (keel::as<keel::f64>(i) / 255.0) * keel::as<keel::f64>(n - 1u);
            const keel::usize i0 = keel::min(keel::as<keel::usize>(keel::floor(pos)), n - 1u);
            const keel::usize i1 = keel::min(i0 + 1u, n - 1u);
            const keel::f64 frac = pos - keel::as<keel::f64>(i0);
            const keel::u8 r = keel::as<keel::u8>(keel::round_i64(
                keel::as<keel::f64>(src[i0].r) * (1.0 - frac) + keel::as<keel::f64>(src[i1].r) * frac));
            const keel::u8 g = keel::as<keel::u8>(keel::round_i64(
                keel::as<keel::f64>(src[i0].g) * (1.0 - frac) + keel::as<keel::f64>(src[i1].g) * frac));
            const keel::u8 b = keel::as<keel::u8>(keel::round_i64(
                keel::as<keel::f64>(src[i0].b) * (1.0 - frac) + keel::as<keel::f64>(src[i1].b) * frac));
            out_lut[i] = WireRgb(r, g, b);
        }
    };

    const gfx::NodeId owners[2] = {ax_id, fig_id};
    for (keel::usize oi = 0u; oi < 2u; ++oi) {
        const gfx::NodeId oid = owners[oi];
        if (oid == gfx::kInvalidNodeId || !scene.findNode(oid) || !scene.hasProperty(oid, "Colormap")) {
            continue;
        }
        const Value cm = scene.getProperty(oid, "Colormap", mr);
        if (cm.isNumeric() && cm.dims().cols() == 3u && cm.dims().rows() >= 2u) {
            const keel::usize rows = cm.dims().rows();
            keel::ArenaTemp scratch = keel::get_scratch(mr);
            const keel::ArrayRef<keel::f64> cmv = coerce::viewDouble(cm, scratch);
            keel::Array<WireRgb> src;
            src.resize(rows);
            for (keel::usize r = 0u; r < rows; ++r) {
                src[r] = WireRgb(
                    clampByte01(cmv[r + 0u * rows]),
                    clampByte01(cmv[r + 1u * rows]),
                    clampByte01(cmv[r + 2u * rows])
                );
            }
            resampleTable(src.data(), rows);
            if (out_name.empty()) {
                out_name = keel::String::from("parula");
            }
            return;
        }
    }

    keel::i32 pal_n = 0;
    const keel::u8* pal = figrender::namedPalette("parula", pal_n);
    if (pal != nullptr && pal_n > 0) {
        const keel::usize n = keel::as<keel::usize>(pal_n);
        keel::Array<WireRgb> src;
        src.resize(n);
        for (keel::usize i = 0u; i < n; ++i) {
            src[i] = WireRgb(pal[i * 3u], pal[i * 3u + 1u], pal[i * 3u + 2u]);
        }
        resampleTable(src.data(), n);
    }
    out_name = keel::String::from("parula");
}

// ============================================================================
// High-Performance M4 Viewport Decimation for 10M-100M+ 1D/2D Series
// ============================================================================

[[nodiscard]] bool checkNonDecreasingX(const FastVecReader& xr, keel::usize n) noexcept {
    if (xr.implicit_1_to_n || n <= 2u) {
        return true;
    }
    // Sample 64 checkpoints first for O(1) rejection on phase/parametric curves, then verify linearly if small or stride-check
    const keel::usize step = keel::max<keel::usize>(1u, n / 256u);
    keel::f64 prev = -keel::Limits<keel::f64>::infinity();
    for (keel::usize i = 0u; i < n; i += step) {
        const keel::f64 v = xr.at(i);
        if (!keel::is_finite(v)) return false;
        if (v < prev) return false;
        prev = v;
    }
    if (n <= 65536u) {
        prev = xr.at(0u);
        if (!keel::is_finite(prev)) return false;
        for (keel::usize i = 1u; i < n; ++i) {
            const keel::f64 v = xr.at(i);
            if (!keel::is_finite(v) || v < prev) return false;
            prev = v;
        }
    }
    return true;
}

[[nodiscard]] keel::usize lowerBoundX(const FastVecReader& xr, keel::usize n, keel::f64 target) noexcept {
    if (xr.implicit_1_to_n) {
        if (target <= 1.0) return 0u;
        const keel::f64 idx_f = keel::floor(target - 1.0);
        if (idx_f >= keel::as<keel::f64>(n)) return n;
        return keel::as<keel::usize>(idx_f);
    }
    keel::usize lo = 0u;
    keel::usize hi = n;
    while (lo < hi) {
        const keel::usize mid = lo + (hi - lo) / 2u;
        if (xr.at(mid) < target) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    return lo;
}

[[nodiscard]] keel::usize upperBoundX(const FastVecReader& xr, keel::usize n, keel::f64 target) noexcept {
    if (xr.implicit_1_to_n) {
        if (target < 1.0) return 0u;
        const keel::f64 idx_f = keel::floor(target);
        if (idx_f >= keel::as<keel::f64>(n)) return n;
        return keel::as<keel::usize>(idx_f);
    }
    keel::usize lo = 0u;
    keel::usize hi = n;
    while (lo < hi) {
        const keel::usize mid = lo + (hi - lo) / 2u;
        if (xr.at(mid) <= target) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    return lo;
}

void decimateSeries1DM4(
    const FastVecReader& xr,
    const FastVecReader& yr,
    keel::u32 plot_width_px,
    bool clip_to_xlim,
    keel::f64 x_lo,
    keel::f64 x_hi,
    keel::Array<keel::f64>& out_x,
    keel::Array<keel::f64>& out_y,
    bool& out_decimated
) {
    out_x.clear();
    out_y.clear();
    out_decimated = false;

    const keel::usize n = keel::min(xr.len, yr.len);
    if (n == 0u) return;

    const keel::usize target_buckets = keel::as<keel::usize>(keel::clamp<keel::u32>(plot_width_px * 2u, 600u, 4096u));
    const keel::usize exact_threshold = target_buckets * 4u;

    const bool monotonic_x = clip_to_xlim && (x_hi > x_lo) && checkNonDecreasingX(xr, n);
    keel::usize i_start = 0u;
    keel::usize i_end = n;
    if (monotonic_x) {
        const keel::usize lb = lowerBoundX(xr, n, x_lo);
        const keel::usize ub = upperBoundX(xr, n, x_hi);
        i_start = (lb > 0u) ? (lb - 1u) : 0u;
        i_end = keel::min(n, ub + 1u);
        if (i_start >= i_end) {
            return;
        }
    }

    const keel::usize span_len = i_end - i_start;
    if (span_len <= exact_threshold) {
        out_x.resize(span_len);
        out_y.resize(span_len);
        for (keel::usize k = 0u; k < span_len; ++k) {
            const keel::usize idx = i_start + k;
            out_x[k] = xr.at(idx);
            out_y[k] = yr.at(idx);
        }
        return;
    }

    // M4 index-bucket decimation: preserves (first, min_y, max_y, last) in exact sample order per bucket
    // plus NaN discontinuity markers so broken polylines never bridge across NaN gaps.
    out_decimated = true;
    const keel::usize num_buckets = target_buckets;
    out_x.reserve(num_buckets * 4u + 16u);
    out_y.reserve(num_buckets * 4u + 16u);

    auto pushSample = [&](keel::usize idx) {
        out_x.push_back(xr.at(idx));
        out_y.push_back(yr.at(idx));
    };

    bool last_was_nan = false;
    for (keel::usize b = 0u; b < num_buckets; ++b) {
        const keel::usize b0 = i_start + (b * span_len) / num_buckets;
        const keel::usize b1 = i_start + ((b + 1u) * span_len) / num_buckets;
        if (b0 >= b1) continue;

        bool has_finite = false;
        bool saw_nan = false;
        keel::usize first_idx = b0;
        keel::usize last_idx = b0;
        keel::usize min_idx = b0;
        keel::usize max_idx = b0;
        keel::f64 min_y = keel::Limits<keel::f64>::infinity();
        keel::f64 max_y = -keel::Limits<keel::f64>::infinity();

        for (keel::usize i = b0; i < b1; ++i) {
            const keel::f64 xv = xr.at(i);
            const keel::f64 yv = yr.at(i);
            if (!keel::is_finite(xv) || !keel::is_finite(yv)) {
                saw_nan = true;
                continue;
            }
            if (!has_finite) {
                has_finite = true;
                first_idx = i;
                last_idx = i;
                min_idx = i;
                max_idx = i;
                min_y = yv;
                max_y = yv;
            } else {
                last_idx = i;
                if (yv < min_y) {
                    min_y = yv;
                    min_idx = i;
                }
                if (yv > max_y) {
                    max_y = yv;
                    max_idx = i;
                }
            }
        }

        if (!has_finite) {
            if (!last_was_nan && !out_x.empty()) {
                out_x.push_back(keel::Limits<keel::f64>::quiet_nan());
                out_y.push_back(keel::Limits<keel::f64>::quiet_nan());
                last_was_nan = true;
            }
            continue;
        }

        if (saw_nan && first_idx > b0 && !last_was_nan && !out_x.empty()) {
            out_x.push_back(keel::Limits<keel::f64>::quiet_nan());
            out_y.push_back(keel::Limits<keel::f64>::quiet_nan());
        }

        // Emit unique indices among {first_idx, min_idx, max_idx, last_idx} sorted in ascending time order
        keel::usize picks[4] = {first_idx, min_idx, max_idx, last_idx};
        for (keel::usize a = 0u; a < 4u; ++a) {
            for (keel::usize c = a + 1u; c < 4u; ++c) {
                if (picks[c] < picks[a]) {
                    const keel::usize tmp = picks[a];
                    picks[a] = picks[c];
                    picks[c] = tmp;
                }
            }
        }
        for (keel::usize p = 0u; p < 4u; ++p) {
            if (p == 0u || picks[p] != picks[p - 1u]) {
                pushSample(picks[p]);
            }
        }

        if (saw_nan && last_idx + 1u < b1) {
            out_x.push_back(keel::Limits<keel::f64>::quiet_nan());
            out_y.push_back(keel::Limits<keel::f64>::quiet_nan());
            last_was_nan = true;
        } else {
            last_was_nan = false;
        }
    }
}

void decimateScatter2D(
    const FastVecReader& xr,
    const FastVecReader& yr,
    const FastVecReader& zr,
    bool is_3d,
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

    const bool rgb_cdata = cdata_val.isNumeric() && cdata_val.dims().rows() == n && cdata_val.dims().cols() == 3u && n > 1u;
    const bool vec_cdata = !rgb_cdata && cdata_val.isNumeric() && cdata_val.numel() == n && !(cdata_val.dims().rows() == 1u && cdata_val.dims().cols() == 3u && n == 3u);
    const FastVecReader cr = vec_cdata ? FastVecReader::fromValue(cdata_val) : FastVecReader{};
    keel::ArenaTemp cdata_scratch = keel::get_scratch();
    const keel::ArrayRef<keel::f64> rgb_cdv = rgb_cdata ? coerce::viewDouble(cdata_val, cdata_scratch) : keel::ArrayRef<keel::f64>{};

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
    if (!is_3d && vx1 > vx0 && vy1 > vy0) {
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

    if (!is_3d && !vis_indices.empty() && vis_indices.size() <= kExactScatterMax) {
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

    const keel::usize stride = is_3d ? keel::max<keel::usize>(1u, n / kExactScatterMax) : 1u;
    for (keel::usize i = 0u; i < n; i += stride) {
        const keel::f64 xv = xr.at(i);
        const keel::f64 yv = yr.at(i);
        if (!keel::is_finite(xv) || !keel::is_finite(yv)) continue;
        if (!is_3d) {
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

void extractGrid2DDownsampled(
    const Value& x_val,
    const Value& y_val,
    const Value& z_val,
    const Value& c_val,
    keel::usize max_dim,
    WireSeriesData& dst
) {
    if (!z_val.isNumeric() || z_val.isEmpty()) return;
    const keel::usize src_r = z_val.dims().rows();
    const keel::usize src_c = z_val.dims().cols();
    if (src_r == 0u || src_c == 0u) return;

    dst.raw_point_count = src_r * src_c;
    const keel::usize dst_r = keel::min(src_r, max_dim);
    const keel::usize dst_c = keel::min(src_c, max_dim);
    dst.decimated = (dst_r < src_r || dst_c < src_c);
    dst.grid_rows = keel::as<keel::u32>(dst_r);
    dst.grid_cols = keel::as<keel::u32>(dst_c);

    const bool x_is_mat = x_val.isNumeric() && x_val.dims().rows() == src_r && x_val.dims().cols() == src_c;
    const bool y_is_mat = y_val.isNumeric() && y_val.dims().rows() == src_r && y_val.dims().cols() == src_c;
    const bool has_c_mat = c_val.isNumeric() && c_val.dims().rows() == src_r && c_val.dims().cols() == src_c;

    keel::ArenaTemp scratch = keel::get_scratch();
    const keel::ArrayRef<keel::f64> zv_dbl = coerce::viewDouble(z_val, scratch);
    const keel::ArrayRef<keel::f64> xv_dbl = x_val.isNumeric() ? coerce::viewDouble(x_val, scratch) : keel::ArrayRef<keel::f64>{};
    const keel::ArrayRef<keel::f64> yv_dbl = y_val.isNumeric() ? coerce::viewDouble(y_val, scratch) : keel::ArrayRef<keel::f64>{};
    const keel::ArrayRef<keel::f64> cv_dbl = has_c_mat ? coerce::viewDouble(c_val, scratch) : keel::ArrayRef<keel::f64>{};

    auto mapIdx = [](keel::usize i, keel::usize dst_n, keel::usize src_n) -> keel::usize {
        if (dst_n <= 1u || src_n <= 1u) return 0u;
        return keel::min(src_n - 1u, (i * (src_n - 1u)) / (dst_n - 1u));
    };

    // Store X as 1D (length dst_c) or 2D row-major (dst_r * dst_c), Y as 1D (length dst_r) or 2D row-major
    if (x_is_mat) {
        dst.x.resize(dst_r * dst_c);
        for (keel::usize r = 0u; r < dst_r; ++r) {
            const keel::usize sr = mapIdx(r, dst_r, src_r);
            for (keel::usize c = 0u; c < dst_c; ++c) {
                const keel::usize sc = mapIdx(c, dst_c, src_c);
                dst.x[r * dst_c + c] = xv_dbl[sr + sc * src_r];
            }
        }
    } else {
        dst.x.resize(dst_c);
        for (keel::usize c = 0u; c < dst_c; ++c) {
            const keel::usize sc = mapIdx(c, dst_c, src_c);
            dst.x[c] = (x_val.isNumeric() && sc < xv_dbl.size())
                ? xv_dbl[sc]
                : keel::as<keel::f64>(sc + 1u);
        }
    }

    if (y_is_mat) {
        dst.y.resize(dst_r * dst_c);
        for (keel::usize r = 0u; r < dst_r; ++r) {
            const keel::usize sr = mapIdx(r, dst_r, src_r);
            for (keel::usize c = 0u; c < dst_c; ++c) {
                const keel::usize sc = mapIdx(c, dst_c, src_c);
                dst.y[r * dst_c + c] = yv_dbl[sr + sc * src_r];
            }
        }
    } else {
        dst.y.resize(dst_r);
        for (keel::usize r = 0u; r < dst_r; ++r) {
            const keel::usize sr = mapIdx(r, dst_r, src_r);
            dst.y[r] = (y_val.isNumeric() && sr < yv_dbl.size())
                ? yv_dbl[sr]
                : keel::as<keel::f64>(sr + 1u);
        }
    }

    dst.z.resize(dst_r * dst_c);
    if (has_c_mat) {
        dst.cdata_cols = 1u;
        dst.cdata.resize(dst_r * dst_c);
    }

    keel::f64 c_lo = keel::Limits<keel::f64>::infinity();
    keel::f64 c_hi = -keel::Limits<keel::f64>::infinity();
    for (keel::usize r = 0u; r < dst_r; ++r) {
        const keel::usize sr = mapIdx(r, dst_r, src_r);
        for (keel::usize c = 0u; c < dst_c; ++c) {
            const keel::usize sc = mapIdx(c, dst_c, src_c);
            const keel::f64 zv = zv_dbl[sr + sc * src_r];
            dst.z[r * dst_c + c] = zv;
            const keel::f64 cv = has_c_mat ? cv_dbl[sr + sc * src_r] : zv;
            if (has_c_mat) {
                dst.cdata[r * dst_c + c] = cv;
            }
            if (keel::is_finite(cv)) {
                c_lo = keel::min(c_lo, cv);
                c_hi = keel::max(c_hi, cv);
            }
        }
    }
    if (keel::is_finite(c_lo) && keel::is_finite(c_hi)) {
        dst.c_min = c_lo;
        dst.c_max = (c_hi > c_lo) ? c_hi : (c_lo + 1.0);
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

[[nodiscard]] keel::u32 countFigureAxes(const gfx::GraphicsScene& scene, const gfx::GraphicsNode& fn) noexcept {
    keel::u32 count = 0u;
    for (keel::usize i = 0u; i < fn.children.size(); ++i) {
        const gfx::GraphicsNode* ch = scene.findNode(fn.children[i]);
        if (!ch) continue;
        if (ch->classId == gfx::ClassId::Axes ||
            ch->classId == gfx::ClassId::PolarAxes ||
            ch->classId == gfx::ClassId::HeatmapChart) {
            ++count;
        } else if (ch->classId == gfx::ClassId::TiledChartLayout) {
            for (keel::usize j = 0u; j < ch->children.size(); ++j) {
                const gfx::GraphicsNode* tc = scene.findNode(ch->children[j]);
                if (tc && (tc->classId == gfx::ClassId::Axes ||
                           tc->classId == gfx::ClassId::PolarAxes ||
                           tc->classId == gfx::ClassId::HeatmapChart)) {
                    ++count;
                }
            }
        }
    }
    return count;
}

void projectHeatmapAxes(
    const gfx::GraphicsScene& scene,
    gfx::NodeId hm_id,
    gfx::NodeId fig_id,
    keel::Allocator* mr,
    WireAxesData& ax
) {
    ax.node_id = hm_id;
    ax.is_heatmap = true;
    ax.box_on = true;
    ax.y_reverse = true;
    ax.colorbar_visible = true;
    ax.colorbar_location = keel::String::from("eastoutside");

    if (scene.hasProperty(hm_id, "Position")) {
        const Value pos = scene.getProperty(hm_id, "Position", mr);
        if (pos.isNumeric() && pos.numel() >= 4u) {
            keel::ArenaTemp scratch = keel::get_scratch(mr);
            const keel::ArrayRef<keel::f64> pv = coerce::viewDouble(pos, scratch);
            ax.pos_left = pv[0u];
            ax.pos_bottom = pv[1u];
            ax.pos_width = pv[2u];
            ax.pos_height = pv[3u];
        }
    }
    if (scene.hasProperty(hm_id, "Title")) ax.title = propStr(scene, hm_id, "Title", mr);
    if (scene.hasProperty(hm_id, "XLabel")) ax.xlabel = propStr(scene, hm_id, "XLabel", mr);
    if (scene.hasProperty(hm_id, "YLabel")) ax.ylabel = propStr(scene, hm_id, "YLabel", mr);
    if (scene.hasProperty(hm_id, "ColorbarVisible")) {
        ax.colorbar_visible = !eqNoCase(propStr(scene, hm_id, "ColorbarVisible", mr).as_ref(), "off");
    }
    if (scene.hasProperty(hm_id, "CellLabelVisible")) {
        ax.cell_label_visible = !eqNoCase(propStr(scene, hm_id, "CellLabelVisible", mr).as_ref(), "off");
    }
    if (scene.hasProperty(hm_id, "GridVisible")) {
        const bool gv = !eqNoCase(propStr(scene, hm_id, "GridVisible", mr).as_ref(), "off");
        ax.x_grid = gv;
        ax.y_grid = gv;
    }

    buildColormapLut256(scene, hm_id, fig_id, mr, ax.colormap_lut, ax.colormap_name);

    const Value cd = scene.hasProperty(hm_id, "ColorData") ? scene.getProperty(hm_id, "ColorData", mr) : Value();
    const keel::usize rows = cd.dims().rows();
    const keel::usize cols = cd.dims().cols();
    ax.x_lo = 0.5;
    ax.x_hi = keel::max(1.5, keel::as<keel::f64>(cols) + 0.5);
    ax.y_lo = 0.5;
    ax.y_hi = keel::max(1.5, keel::as<keel::f64>(rows) + 0.5);
    ax.auto_x_lo = ax.x_lo;
    ax.auto_x_hi = ax.x_hi;
    ax.auto_y_lo = ax.y_lo;
    ax.auto_y_hi = ax.y_hi;

    if (cols <= 64u) {
        for (keel::usize c = 0u; c < cols; ++c) ax.x_ticks.push_back(keel::as<keel::f64>(c + 1u));
        if (scene.hasProperty(hm_id, "XDisplayLabels")) {
            ax.x_tick_labels = extractStringList(scene.getProperty(hm_id, "XDisplayLabels", mr));
        }
    }
    if (rows <= 64u) {
        for (keel::usize r = 0u; r < rows; ++r) ax.y_ticks.push_back(keel::as<keel::f64>(r + 1u));
        if (scene.hasProperty(hm_id, "YDisplayLabels")) {
            ax.y_tick_labels = extractStringList(scene.getProperty(hm_id, "YDisplayLabels", mr));
        }
    }

    WireSeriesData ds;
    ds.node_id = hm_id;
    ds.kind = WireChartKind::Heatmap;
    ds.visible = true;
    extractGrid2DDownsampled(Value(), Value(), cd, Value(), 512u, ds);

    keel::f64 clo = ds.c_min;
    keel::f64 chi = ds.c_max;
    if (scene.hasProperty(hm_id, "ColorLimits")) {
        const Value cl = scene.getProperty(hm_id, "ColorLimits", mr);
        if (cl.isNumeric() && cl.numel() >= 2u) {
            keel::ArenaTemp scratch = keel::get_scratch(mr);
            const keel::ArrayRef<keel::f64> clv = coerce::viewDouble(cl, scratch);
            if (keel::is_finite(clv[0u]) && keel::is_finite(clv[1u])) {
                clo = clv[0u];
                chi = clv[1u];
            }
        }
    }
    ax.c_lo = clo;
    ax.c_hi = (chi > clo) ? chi : (clo + 1.0);
    ds.c_min = ax.c_lo;
    ds.c_max = ax.c_hi;

    // Also populate indexed pixels (row-major dst_r x dst_c) for fast LUT blit
    const keel::usize n_px = keel::as<keel::usize>(ds.grid_rows) * keel::as<keel::usize>(ds.grid_cols);
    ds.image_rows = ds.grid_rows;
    ds.image_cols = ds.grid_cols;
    ds.image_pixels.resize(n_px, 255u);
    const keel::f64 span = ax.c_hi - ax.c_lo;
    for (keel::usize k = 0u; k < n_px; ++k) {
        const keel::f64 v = ds.z[k];
        if (keel::is_finite(v)) {
            const keel::f64 t = keel::clamp((v - ax.c_lo) / span, 0.0, 1.0);
            ds.image_pixels[k] = keel::as<keel::u8>(keel::round_i64(t * 254.0));
        }
    }
    if (n_px > 2500u) {
        // Omit cell text float grid when cells are too dense to label
        ds.z.clear();
    }
    ax.series.push_back(keel::move(ds));
}

void projectStandardAxes(
    const gfx::GraphicsScene& scene,
    gfx::NodeId ax_id,
    gfx::NodeId fig_id,
    const FigureViewRequest& req,
    keel::Allocator* mr,
    WireAxesData& dst
) {
    const gfx::GraphicsNode* ax = scene.findNode(ax_id);
    if (!ax) return;

    dst.node_id = ax_id;
    dst.polar = (ax->classId == gfx::ClassId::PolarAxes);
    dst.visible = !eqNoCase(propStr(scene, ax_id, "Visible", mr).as_ref(), "off");

    if (scene.hasProperty(ax_id, "Position")) {
        const Value pos = scene.getProperty(ax_id, "Position", mr);
        if (pos.isNumeric() && pos.numel() >= 4u) {
            keel::ArenaTemp scratch = keel::get_scratch(mr);
            const keel::ArrayRef<keel::f64> pv = coerce::viewDouble(pos, scratch);
            dst.pos_left = pv[0u];
            dst.pos_bottom = pv[1u];
            dst.pos_width = pv[2u];
            dst.pos_height = pv[3u];
        }
    }

    if (ax->titleId != gfx::kInvalidNodeId && scene.findNode(ax->titleId)) {
        dst.title = propStr(scene, ax->titleId, "String", mr);
    }
    if (ax->subtitleId != gfx::kInvalidNodeId && scene.findNode(ax->subtitleId)) {
        dst.subtitle = propStr(scene, ax->subtitleId, "String", mr);
    }

    const keel::f64 fs = scene.fontSizeInPoints(ax_id, mr);
    dst.font_size = keel::as<keel::f32>((keel::is_finite(fs) && fs > 0.0) ? fs : 10.0);
    dst.font_bold = eqNoCase(propStr(scene, ax_id, "FontWeight", mr).as_ref(), "bold");
    dst.font_italic = eqNoCase(propStr(scene, ax_id, "FontAngle", mr).as_ref(), "italic");
    dst.line_width = keel::as<keel::f32>(keel::max(0.5, propScalar(scene, ax_id, "LineWidth", mr, 0.75)));

    auto readLim = [&](gfx::NodeId id, const char* prop, keel::f64& lo_out, keel::f64& hi_out) -> bool {
        if (!scene.hasProperty(id, prop)) return false;
        const Value lv = scene.getProperty(id, prop, mr);
        if (!lv.isNumeric() || lv.numel() < 2u) return false;
        keel::ArenaTemp scratch = keel::get_scratch(mr);
        const keel::ArrayRef<keel::f64> lvv = coerce::viewDouble(lv, scratch);
        const keel::f64 lo = lvv[0u];
        const keel::f64 hi = lvv[1u];
        if (keel::is_finite(lo) && keel::is_finite(hi) && hi > lo) {
            lo_out = lo;
            hi_out = hi;
            return true;
        }
        return false;
    };

    if (dst.polar) {
        keel::discard(readLim(ax_id, "RLim", dst.r_lo, dst.r_hi));
        dst.auto_r_lo = dst.r_lo;
        dst.auto_r_hi = dst.r_hi;
        if (eqNoCase(propStr(scene, ax_id, "RTickMode", mr).as_ref(), "manual")) {
            dst.r_ticks = extractVec1D(scene.getProperty(ax_id, "RTick", mr));
        }
        if (eqNoCase(propStr(scene, ax_id, "ThetaTickMode", mr).as_ref(), "manual")) {
            dst.theta_ticks = extractVec1D(scene.getProperty(ax_id, "ThetaTick", mr));
        }
        if (eqNoCase(propStr(scene, ax_id, "ThetaTickLabelMode", mr).as_ref(), "manual")) {
            dst.theta_tick_labels = extractStringList(scene.getProperty(ax_id, "ThetaTickLabel", mr));
        }
        dst.theta_clockwise = eqNoCase(propStr(scene, ax_id, "ThetaDir", mr).as_ref(), "clockwise");
        if (scene.hasProperty(ax_id, "ThetaZeroLocation")) {
            dst.theta_zero_loc = propStr(scene, ax_id, "ThetaZeroLocation", mr);
            dst.theta_zero_loc.to_ascii_lower_in_place();
        }
        dst.x_grid = !scene.hasProperty(ax_id, "ThetaGrid") || eqNoCase(propStr(scene, ax_id, "ThetaGrid", mr).as_ref(), "on");
        dst.y_grid = !scene.hasProperty(ax_id, "RGrid") || eqNoCase(propStr(scene, ax_id, "RGrid", mr).as_ref(), "on");
    } else {
        if (ax->xLabelId != gfx::kInvalidNodeId && scene.findNode(ax->xLabelId)) {
            dst.xlabel = propStr(scene, ax->xLabelId, "String", mr);
        }
        if (ax->yLabelId != gfx::kInvalidNodeId && scene.findNode(ax->yLabelId)) {
            dst.ylabel = propStr(scene, ax->yLabelId, "String", mr);
        }
        if (ax->yLabelRightId != gfx::kInvalidNodeId && scene.findNode(ax->yLabelRightId)) {
            dst.ylabel2 = propStr(scene, ax->yLabelRightId, "String", mr);
            dst.yy_enabled = true;
        }
        if (ax->zLabelId != gfx::kInvalidNodeId && scene.findNode(ax->zLabelId)) {
            dst.zlabel = propStr(scene, ax->zLabelId, "String", mr);
        }

        if (ax->yAxisRightId != gfx::kInvalidNodeId && scene.findNode(ax->yAxisRightId)) {
            dst.yy_enabled = true;
            keel::discard(readLim(ax->yAxisRightId, "Limits", dst.y2_lo, dst.y2_hi));
            dst.y2_log = eqNoCase(propStr(scene, ax->yAxisRightId, "Scale", mr).as_ref(), "log");
            dst.has_y_right_color = extractWireRgb(scene.getProperty(ax->yAxisRightId, "Color", mr), dst.y_right_color);
            if (ax->yAxisId != gfx::kInvalidNodeId && scene.findNode(ax->yAxisId)) {
                dst.has_y_left_color = extractWireRgb(scene.getProperty(ax->yAxisId, "Color", mr), dst.y_left_color);
            }
        }

        dst.x_log = eqNoCase(propStr(scene, ax_id, "XScale", mr).as_ref(), "log");
        dst.y_log = (dst.yy_enabled && ax->yAxisId != gfx::kInvalidNodeId && scene.findNode(ax->yAxisId))
            ? eqNoCase(propStr(scene, ax->yAxisId, "Scale", mr).as_ref(), "log")
            : eqNoCase(propStr(scene, ax_id, "YScale", mr).as_ref(), "log");
        dst.z_log = eqNoCase(propStr(scene, ax_id, "ZScale", mr).as_ref(), "log");

        dst.x_reverse = eqNoCase(propStr(scene, ax_id, "XDir", mr).as_ref(), "reverse");
        dst.y_reverse = eqNoCase(propStr(scene, ax_id, "YDir", mr).as_ref(), "reverse");
        dst.z_reverse = eqNoCase(propStr(scene, ax_id, "ZDir", mr).as_ref(), "reverse");

        dst.box_on = !eqNoCase(propStr(scene, ax_id, "Box", mr).as_ref(), "off");
        dst.x_grid = eqNoCase(propStr(scene, ax_id, "XGrid", mr).as_ref(), "on");
        dst.y_grid = eqNoCase(propStr(scene, ax_id, "YGrid", mr).as_ref(), "on");
        dst.z_grid = eqNoCase(propStr(scene, ax_id, "ZGrid", mr).as_ref(), "on");
        dst.grid_minor = eqNoCase(propStr(scene, ax_id, "XMinorGrid", mr).as_ref(), "on") ||
                         eqNoCase(propStr(scene, ax_id, "YMinorGrid", mr).as_ref(), "on");

        if (eqNoCase(propStr(scene, ax_id, "DataAspectRatioMode", mr).as_ref(), "manual")) {
            const Value dar = scene.getProperty(ax_id, "DataAspectRatio", mr);
            if (dar.isNumeric() && dar.numel() >= 2u) {
                keel::ArenaTemp scratch = keel::get_scratch(mr);
                const keel::ArrayRef<keel::f64> dv = coerce::viewDouble(dar, scratch);
                if (dv[0u] > 0.0 && dv[1u] > 0.0) {
                    dst.has_data_aspect = true;
                    dst.dar_x = dv[0u];
                    dst.dar_y = dv[1u];
                    if (dv.size() >= 3u && dv[2u] > 0.0) dst.dar_z = dv[2u];
                }
            }
        }
        if (eqNoCase(propStr(scene, ax_id, "PlotBoxAspectRatioMode", mr).as_ref(), "manual")) {
            const Value pba = scene.getProperty(ax_id, "PlotBoxAspectRatio", mr);
            if (pba.isNumeric() && pba.numel() >= 2u) {
                keel::ArenaTemp scratch = keel::get_scratch(mr);
                const keel::ArrayRef<keel::f64> pv = coerce::viewDouble(pba, scratch);
                if (pv[0u] > 0.0 && pv[1u] > 0.0) {
                    dst.has_pba = true;
                    dst.pba_x = pv[0u];
                    dst.pba_y = pv[1u];
                    if (pv.size() >= 3u && pv[2u] > 0.0) dst.pba_z = pv[2u];
                }
            }
        }

        keel::discard(readLim(ax_id, "XLim", dst.x_lo, dst.x_hi));
        if (dst.yy_enabled && ax->yAxisId != gfx::kInvalidNodeId && scene.findNode(ax->yAxisId)) {
            keel::discard(readLim(ax->yAxisId, "Limits", dst.y_lo, dst.y_hi));
        } else {
            keel::discard(readLim(ax_id, "YLim", dst.y_lo, dst.y_hi));
        }
        keel::discard(readLim(ax_id, "ZLim", dst.z_lo, dst.z_hi));
        keel::discard(readLim(ax_id, "CLim", dst.c_lo, dst.c_hi));

        dst.auto_x_lo = ax->boundsAnyX ? ax->boundsXMin : dst.x_lo;
        dst.auto_x_hi = (ax->boundsAnyX && ax->boundsXMax > ax->boundsXMin) ? ax->boundsXMax : dst.x_hi;
        dst.auto_y_lo = ax->boundsAnyY ? ax->boundsYMin : dst.y_lo;
        dst.auto_y_hi = (ax->boundsAnyY && ax->boundsYMax > ax->boundsYMin) ? ax->boundsYMax : dst.y_hi;
        dst.auto_y2_lo = dst.y2_lo;
        dst.auto_y2_hi = dst.y2_hi;
        dst.auto_z_lo = ax->boundsAnyZ ? ax->boundsZMin : dst.z_lo;
        dst.auto_z_hi = (ax->boundsAnyZ && ax->boundsZMax > ax->boundsZMin) ? ax->boundsZMax : dst.z_hi;

        if (eqNoCase(propStr(scene, ax_id, "XTickMode", mr).as_ref(), "manual")) {
            dst.x_ticks = extractVec1D(scene.getProperty(ax_id, "XTick", mr));
        }
        if (eqNoCase(propStr(scene, ax_id, "YTickMode", mr).as_ref(), "manual")) {
            dst.y_ticks = extractVec1D(scene.getProperty(ax_id, "YTick", mr));
        }
        if (eqNoCase(propStr(scene, ax_id, "ZTickMode", mr).as_ref(), "manual")) {
            dst.z_ticks = extractVec1D(scene.getProperty(ax_id, "ZTick", mr));
        }
        if (eqNoCase(propStr(scene, ax_id, "XTickLabelMode", mr).as_ref(), "manual")) {
            dst.x_tick_labels = extractStringList(scene.getProperty(ax_id, "XTickLabel", mr));
        }
        if (eqNoCase(propStr(scene, ax_id, "YTickLabelMode", mr).as_ref(), "manual")) {
            dst.y_tick_labels = extractStringList(scene.getProperty(ax_id, "YTickLabel", mr));
        }
        if (eqNoCase(propStr(scene, ax_id, "ZTickLabelMode", mr).as_ref(), "manual")) {
            dst.z_tick_labels = extractStringList(scene.getProperty(ax_id, "ZTickLabel", mr));
        }

        if (scene.hasProperty(ax_id, "XTickLabelRotation")) {
            const keel::f64 rot = propScalar(scene, ax_id, "XTickLabelRotation", mr);
            if (keel::is_finite(rot)) dst.x_tick_rot = keel::as<keel::f32>(rot);
        }
        if (scene.hasProperty(ax_id, "YTickLabelRotation")) {
            const keel::f64 rot = propScalar(scene, ax_id, "YTickLabelRotation", mr);
            if (keel::is_finite(rot)) dst.y_tick_rot = keel::as<keel::f32>(rot);
        }

        if (scene.hasProperty(ax_id, "View")) {
            const Value vv = scene.getProperty(ax_id, "View", mr);
            if (vv.isNumeric() && vv.numel() >= 2u) {
                keel::ArenaTemp scratch = keel::get_scratch(mr);
                const keel::ArrayRef<keel::f64> vvv = coerce::viewDouble(vv, scratch);
                dst.view_az = vvv[0u];
                dst.view_el = vvv[1u];
            }
        }
        dst.is_3d = !(keel::abs(dst.view_az) < 1e-6 && keel::abs(dst.view_el - 90.0) < 1e-6);
    }

    buildColormapLut256(scene, ax_id, fig_id, mr, dst.colormap_lut, dst.colormap_name);

    // Apply live interactive viewport overrides (if client is mid-pan/zoom)
    const WireAxesViewOverride* ov = findAxesOverride(req, ax_id);
    keel::u32 plot_w_px = keel::max<keel::u32>(320u, keel::as<keel::u32>(keel::as<keel::f64>(req.viewport_w_px) * dst.pos_width));
    keel::u32 plot_h_px = keel::max<keel::u32>(240u, keel::as<keel::u32>(keel::as<keel::f64>(req.viewport_h_px) * dst.pos_height));
    if (ov != nullptr) {
        if (ov->plot_width_px > 32u)  plot_w_px = ov->plot_width_px;
        if (ov->plot_height_px > 32u) plot_h_px = ov->plot_height_px;
        if (ov->has_xlim && ov->x_hi > ov->x_lo) { dst.x_lo = ov->x_lo; dst.x_hi = ov->x_hi; }
        if (ov->has_ylim && ov->y_hi > ov->y_lo) { dst.y_lo = ov->y_lo; dst.y_hi = ov->y_hi; }
        if (ov->has_y2lim && ov->y2_hi > ov->y2_lo) { dst.y2_lo = ov->y2_lo; dst.y2_hi = ov->y2_hi; }
        if (ov->has_zlim && ov->z_hi > ov->z_lo) { dst.z_lo = ov->z_lo; dst.z_hi = ov->z_hi; }
        if (ov->has_rlim && ov->r_hi > ov->r_lo) { dst.r_lo = ov->r_lo; dst.r_hi = ov->r_hi; }
        if (ov->has_view) {
            dst.view_az = ov->view_az;
            dst.view_el = ov->view_el;
            dst.is_3d = !(keel::abs(dst.view_az) < 1e-6 && keel::abs(dst.view_el - 90.0) < 1e-6);
        }
    }
    keel::unused(plot_h_px);

    // ColorBar metadata
    if (ax->colorBarId != gfx::kInvalidNodeId && scene.findNode(ax->colorBarId)) {
        dst.colorbar_visible = !eqNoCase(propStr(scene, ax->colorBarId, "Visible", mr).as_ref(), "off");
        if (dst.colorbar_visible) {
            dst.colorbar_location = propStr(scene, ax->colorBarId, "Location", mr);
            dst.colorbar_location.to_ascii_lower_in_place();
            if (dst.colorbar_location.empty()) dst.colorbar_location = keel::String::from("eastoutside");
            const gfx::GraphicsNode* cbn = scene.findNode(ax->colorBarId);
            if (cbn && cbn->xLabelId != gfx::kInvalidNodeId && scene.findNode(cbn->xLabelId)) {
                dst.colorbar_label = propStr(scene, cbn->xLabelId, "String", mr);
            }
        }
    }

    bool auto_clim_set = (dst.c_hi > dst.c_lo && ax->boundsAnyC);

    // Project all chart children with LOD decimation
    for (keel::usize i = 0u; i < ax->children.size(); ++i) {
        const gfx::NodeId cid = ax->children[i];
        const gfx::GraphicsNode* ch = scene.findNode(cid);
        if (!ch) continue;

        WireSeriesData ds;
        ds.node_id = cid;
        ds.visible = !eqNoCase(propStr(scene, cid, "Visible", mr).as_ref(), "off");
        if (scene.hasProperty(cid, "HandleVisibility")) {
            ds.handle_visible = !eqNoCase(propStr(scene, cid, "HandleVisibility", mr).as_ref(), "off");
        }
        if (scene.hasProperty(cid, "DisplayName")) {
            ds.label = propStr(scene, cid, "DisplayName", mr);
        }
        if (scene.hasProperty(cid, "LineWidth")) {
            const keel::f64 lw = propScalar(scene, cid, "LineWidth", mr);
            if (keel::is_finite(lw) && lw > 0.0) ds.line_width = keel::as<keel::f32>(lw);
        }
        if (scene.hasProperty(cid, "MarkerSize")) {
            const keel::f64 ms = propScalar(scene, cid, "MarkerSize", mr);
            if (keel::is_finite(ms) && ms > 0.0) ds.marker_size = keel::as<keel::f32>(ms);
        }
        if (scene.hasProperty(cid, "LineStyle")) {
            const keel::String ls = propStr(scene, cid, "LineStyle", mr);
            if (!ls.empty()) ds.line_style = parseWireLineStyle(ls.as_ref());
        }
        if (scene.hasProperty(cid, "Marker")) {
            const keel::String mk = propStr(scene, cid, "Marker", mr);
            if (!mk.empty() && !eqNoCase(mk.as_ref(), "none")) ds.marker = mk.clone();
        }
        if (scene.hasProperty(cid, "FaceAlpha")) {
            const keel::f64 fa = propScalar(scene, cid, "FaceAlpha", mr);
            if (keel::is_finite(fa)) {
                ds.face_alpha = keel::as<keel::f32>(keel::clamp(fa, 0.0, 1.0));
            }
        }
        if (ch->rulerAxis == 'Y') {
            ds.right_y_axis = true;
        }

        WireColorMode col_mode = WireColorMode::Fixed;
        parseColorProp(scene, cid, "Color", mr, ds.color, col_mode);
        ds.face_color = ds.color;
        ds.edge_color = ds.color;
        ds.marker_edge_color = ds.color;
        parseColorProp(scene, cid, "FaceColor", mr, ds.face_color, ds.face_mode);
        parseColorProp(scene, cid, "EdgeColor", mr, ds.edge_color, ds.edge_mode);
        parseColorProp(scene, cid, "MarkerFaceColor", mr, ds.marker_face_color, ds.marker_face_mode);
        parseColorProp(scene, cid, "MarkerEdgeColor", mr, ds.marker_edge_color, ds.marker_edge_mode);
        if (!scene.hasProperty(cid, "Color") && ds.face_mode == WireColorMode::Fixed) {
            ds.color = ds.face_color;
        }

        switch (ch->classId) {
        case gfx::ClassId::Line:
        case gfx::ClassId::FunctionLine:
        case gfx::ClassId::ParameterizedFunctionLine: {
            ds.kind = WireChartKind::Line;
            const Value xv = scene.getProperty(cid, "XData", mr);
            const Value yv = scene.getProperty(cid, "YData", mr);
            const Value zv = scene.hasProperty(cid, "ZData") ? scene.getProperty(cid, "ZData", mr) : Value();
            const FastVecReader yr = FastVecReader::fromValue(yv);
            const FastVecReader xr = FastVecReader::fromValue(xv, yr.len);
            ds.raw_point_count = keel::min(xr.len, yr.len);
            if (!zv.isEmpty() && zv.numel() > 0u) {
                ds.is_3d = true;
                dst.is_3d = true;
                const FastVecReader zr = FastVecReader::fromValue(zv);
                const keel::usize n3 = keel::min(ds.raw_point_count, zr.len);
                const keel::usize stride = keel::max<keel::usize>(1u, n3 / 16000u);
                ds.decimated = (stride > 1u);
                for (keel::usize k = 0u; k < n3; k += stride) {
                    ds.x.push_back(xr.at(k));
                    ds.y.push_back(yr.at(k));
                    ds.z.push_back(zr.at(k));
                }
            } else {
                decimateSeries1DM4(xr, yr, plot_w_px, !dst.polar, dst.x_lo, dst.x_hi, ds.x, ds.y, ds.decimated);
            }
            break;
        }
        case gfx::ClassId::AnimatedLine: {
            ds.kind = WireChartKind::Line;
            const FastVecReader xr = FastVecReader::fromArray(ch->animX.as_ref());
            const FastVecReader yr = FastVecReader::fromArray(ch->animY.as_ref());
            ds.raw_point_count = keel::min(xr.len, yr.len);
            if (ch->animHasZ && !ch->animZ.empty()) {
                ds.is_3d = true;
                dst.is_3d = true;
                const FastVecReader zr = FastVecReader::fromArray(ch->animZ.as_ref());
                const keel::usize n3 = keel::min(ds.raw_point_count, zr.len);
                const keel::usize stride = keel::max<keel::usize>(1u, n3 / 16000u);
                ds.decimated = (stride > 1u);
                for (keel::usize k = 0u; k < n3; k += stride) {
                    ds.x.push_back(xr.at(k));
                    ds.y.push_back(yr.at(k));
                    ds.z.push_back(zr.at(k));
                }
            } else {
                decimateSeries1DM4(xr, yr, plot_w_px, !dst.polar, dst.x_lo, dst.x_hi, ds.x, ds.y, ds.decimated);
            }
            break;
        }
        case gfx::ClassId::ConstantLine: {
            ds.kind = WireChartKind::ConstantLine;
            ds.raw_point_count = 2u;
            const keel::f64 val = propScalar(scene, cid, "Value", mr, 0.0);
            const keel::String ia = scene.hasProperty(cid, "InterceptAxis")
                ? propStr(scene, cid, "InterceptAxis", mr)
                : keel::String::from("x");
            ds.x.push_back(val);
            ds.aux1.push_back(eqNoCase(ia.as_ref(), "y") ? 1.0 : 0.0);
            if (scene.hasProperty(cid, "Label")) {
                const keel::String cl_lbl = propStr(scene, cid, "Label", mr);
                if (!cl_lbl.empty() && ds.label.empty()) ds.label = cl_lbl.clone();
            }
            break;
        }
        case gfx::ClassId::Stair: {
            ds.kind = WireChartKind::Stairs;
            const Value xv = scene.getProperty(cid, "XData", mr);
            const Value yv = scene.getProperty(cid, "YData", mr);
            const FastVecReader yr = FastVecReader::fromValue(yv);
            const FastVecReader xr = FastVecReader::fromValue(xv, yr.len);
            ds.raw_point_count = keel::min(xr.len, yr.len);
            decimateSeries1DM4(xr, yr, plot_w_px, !dst.polar, dst.x_lo, dst.x_hi, ds.x, ds.y, ds.decimated);
            break;
        }
        case gfx::ClassId::Stem: {
            ds.kind = WireChartKind::Stem;
            const Value xv = scene.getProperty(cid, "XData", mr);
            const Value yv = scene.getProperty(cid, "YData", mr);
            const Value zv = scene.hasProperty(cid, "ZData") ? scene.getProperty(cid, "ZData", mr) : Value();
            const FastVecReader yr = FastVecReader::fromValue(yv);
            const FastVecReader xr = FastVecReader::fromValue(xv, yr.len);
            if (scene.hasProperty(cid, "BaseValue")) {
                const keel::f64 bv = propScalar(scene, cid, "BaseValue", mr);
                if (keel::is_finite(bv)) ds.base_value = bv;
            }
            if (ds.marker.empty()) ds.marker = keel::String::from("o");
            if (!zv.isEmpty() && zv.numel() > 0u) {
                ds.is_3d = true;
                dst.is_3d = true;
                const FastVecReader zr = FastVecReader::fromValue(zv);
                const keel::usize n3 = keel::min(keel::min(xr.len, yr.len), zr.len);
                ds.raw_point_count = n3;
                const keel::usize stride = keel::max<keel::usize>(1u, n3 / 4096u);
                ds.decimated = (stride > 1u);
                for (keel::usize k = 0u; k < n3; k += stride) {
                    ds.x.push_back(xr.at(k));
                    ds.y.push_back(yr.at(k));
                    ds.z.push_back(zr.at(k));
                }
            } else {
                ds.raw_point_count = keel::min(xr.len, yr.len);
                decimateSeries1DM4(xr, yr, plot_w_px, !dst.polar, dst.x_lo, dst.x_hi, ds.x, ds.y, ds.decimated);
            }
            break;
        }
        case gfx::ClassId::Area: {
            ds.kind = WireChartKind::Area;
            const Value xv = scene.getProperty(cid, "XData", mr);
            const Value yv = scene.getProperty(cid, "YData", mr);
            const FastVecReader yr = FastVecReader::fromValue(yv);
            const FastVecReader xr = FastVecReader::fromValue(xv, yr.len);
            ds.raw_point_count = keel::min(xr.len, yr.len);
            if (scene.hasProperty(cid, "BaseValue")) {
                const keel::f64 bv = propScalar(scene, cid, "BaseValue", mr);
                if (keel::is_finite(bv)) ds.base_value = bv;
            }
            decimateSeries1DM4(xr, yr, plot_w_px, !dst.polar, dst.x_lo, dst.x_hi, ds.x, ds.y, ds.decimated);
            break;
        }
        case gfx::ClassId::ErrorBar: {
            ds.kind = WireChartKind::ErrorBar;
            const Value xv = scene.getProperty(cid, "XData", mr);
            const Value yv = scene.getProperty(cid, "YData", mr);
            const Value en = scene.getProperty(cid, "YNegativeDelta", mr);
            const Value ep = scene.getProperty(cid, "YPositiveDelta", mr);
            const FastVecReader yr = FastVecReader::fromValue(yv);
            const FastVecReader xr = FastVecReader::fromValue(xv, yr.len);
            const FastVecReader enr = FastVecReader::fromValue(en);
            const FastVecReader epr = FastVecReader::fromValue(ep);
            const keel::usize n = keel::min(xr.len, yr.len);
            ds.raw_point_count = n;
            const keel::usize stride = keel::max<keel::usize>(1u, n / 4096u);
            ds.decimated = (stride > 1u);
            for (keel::usize k = 0u; k < n; k += stride) {
                ds.x.push_back(xr.at(k));
                ds.y.push_back(yr.at(k));
                ds.aux1.push_back(k < enr.len ? enr.at(k) : 0.0);
                ds.aux2.push_back(k < epr.len ? epr.at(k) : 0.0);
            }
            break;
        }
        case gfx::ClassId::Scatter: {
            ds.kind = WireChartKind::Scatter;
            if (ds.marker.empty()) ds.marker = keel::String::from("o");
            const Value xv = scene.getProperty(cid, "XData", mr);
            const Value yv = scene.getProperty(cid, "YData", mr);
            const Value zv = scene.hasProperty(cid, "ZData") ? scene.getProperty(cid, "ZData", mr) : Value();
            const Value sv = scene.hasProperty(cid, "SizeData") ? scene.getProperty(cid, "SizeData", mr) : Value();
            const Value cv = scene.hasProperty(cid, "CData") ? scene.getProperty(cid, "CData", mr) : Value();
            const bool is3 = !zv.isEmpty() && zv.numel() > 0u;
            ds.is_3d = is3;
            if (is3) dst.is_3d = true;
            const FastVecReader yr = FastVecReader::fromValue(yv);
            const FastVecReader xr = FastVecReader::fromValue(xv, yr.len);
            const FastVecReader zr = is3 ? FastVecReader::fromValue(zv) : FastVecReader{};
            decimateScatter2D(
                xr, yr, zr, is3, sv, cv,
                dst.x_lo, dst.x_hi,
                ds.right_y_axis ? dst.y2_lo : dst.y_lo,
                ds.right_y_axis ? dst.y2_hi : dst.y_hi,
                ds
            );
            break;
        }
        case gfx::ClassId::Bar: {
            ds.kind = WireChartKind::Bar;
            const Value xv = scene.getProperty(cid, "XData", mr);
            const Value yv = scene.getProperty(cid, "YData", mr);
            ds.y = extractVec1D(yv);
            ds.x = xv.isEmpty() ? copyAllVec(FastVecReader::fromValue(Value(), ds.y.size())) : extractVec1D(xv);
            ds.raw_point_count = keel::min(ds.x.size(), ds.y.size());
            if (scene.hasProperty(cid, "BarWidth")) {
                const keel::f64 bw = propScalar(scene, cid, "BarWidth", mr);
                if (keel::is_finite(bw) && bw > 0.0) ds.bar_width = bw;
            }
            if (scene.hasProperty(cid, "BarLayout")) {
                ds.bar_stacked = eqNoCase(propStr(scene, cid, "BarLayout", mr).as_ref(), "stacked");
            }
            if (scene.hasProperty(cid, "Horizontal")) {
                ds.bar_horizontal = eqNoCase(propStr(scene, cid, "Horizontal", mr).as_ref(), "on");
            }
            if (scene.hasProperty(cid, "BaseValue")) {
                const keel::f64 bv = propScalar(scene, cid, "BaseValue", mr);
                if (keel::is_finite(bv)) ds.base_value = bv;
            }
            // Check YOffset if multiple stacked Bar peers exist
            if (scene.hasProperty(cid, "YOffset")) {
                ds.aux1 = extractVec1D(scene.getProperty(cid, "YOffset", mr));
            }
            if (scene.hasProperty(cid, "XOffset")) {
                ds.aux2 = extractVec1D(scene.getProperty(cid, "XOffset", mr));
            }
            break;
        }
        case gfx::ClassId::Histogram: {
            ds.kind = WireChartKind::Histogram;
            ds.aux1 = extractVec1D(scene.getProperty(cid, "BinEdges", mr));
            ds.y = extractVec1D(scene.getProperty(cid, "Values", mr));
            ds.raw_point_count = ds.y.size();
            break;
        }
        case gfx::ClassId::Histogram2: {
            ds.kind = WireChartKind::Histogram2;
            ds.aux1 = extractVec1D(scene.getProperty(cid, "XBinEdges", mr));
            ds.aux2 = extractVec1D(scene.getProperty(cid, "YBinEdges", mr));
            const Value vals = scene.getProperty(cid, "Values", mr);
            const keel::usize nbx = vals.dims().rows();
            const keel::usize nby = vals.dims().cols();
            ds.grid_rows = keel::as<keel::u32>(nbx);
            ds.grid_cols = keel::as<keel::u32>(nby);
            ds.raw_point_count = nbx * nby;
            ds.z.resize(nbx * nby);
            keel::f64 vmax = 0.0;
            auto scratch = keel::get_scratch(mr);
            const auto vv = coerce::viewDouble(vals, scratch);
            for (keel::usize r = 0u; r < nbx; ++r) {
                for (keel::usize c = 0u; c < nby; ++c) {
                    const keel::f64 v = vv[r + c * nbx];
                    ds.z[r * nby + c] = v;
                    if (keel::is_finite(v)) vmax = keel::max(vmax, v);
                }
            }
            ds.c_min = 0.0;
            ds.c_max = (vmax > 0.0) ? vmax : 1.0;
            if (!auto_clim_set) {
                dst.c_lo = ds.c_min;
                dst.c_hi = ds.c_max;
                auto_clim_set = true;
            }
            const keel::String dstyle = scene.hasProperty(cid, "DisplayStyle")
                ? propStr(scene, cid, "DisplayStyle", mr)
                : keel::String::from("bar3");
            ds.is_3d = !eqNoCase(dstyle.as_ref(), "tile");
            if (ds.is_3d) dst.is_3d = true;
            break;
        }
        case gfx::ClassId::BoxChart: {
            ds.kind = WireChartKind::BoxChart;
            const Value xv = scene.hasProperty(cid, "XData") ? scene.getProperty(cid, "XData", mr) : Value();
            const Value yv = scene.hasProperty(cid, "YData") ? scene.getProperty(cid, "YData", mr) : Value();
            ds.raw_point_count = yv.numel();
            computeBoxSummaries(xv, yv, ds.boxes);
            break;
        }
        case gfx::ClassId::Rectangle: {
            ds.kind = WireChartKind::Rectangle;
            ds.raw_point_count = 4u;
            const Value pos = scene.getProperty(cid, "Position", mr);
            if (pos.isNumeric() && pos.numel() >= 4u) {
                keel::ArenaTemp scratch = keel::get_scratch(mr);
                const keel::ArrayRef<keel::f64> pv = coerce::viewDouble(pos, scratch);
                for (keel::usize k = 0u; k < 4u; ++k) ds.x.push_back(pv[k]);
            }
            if (scene.hasProperty(cid, "Curvature")) {
                const Value cv = scene.getProperty(cid, "Curvature", mr);
                if (cv.isNumeric() && cv.numel() >= 1u) {
                    keel::ArenaTemp scratch = keel::get_scratch(mr);
                    const keel::ArrayRef<keel::f64> cvv = coerce::viewDouble(cv, scratch);
                    ds.aux1.push_back(cvv[0u]);
                    ds.aux1.push_back(cvv.size() >= 2u ? cvv[1u] : cvv[0u]);
                }
            }
            break;
        }
        case gfx::ClassId::Patch: {
            ds.kind = WireChartKind::Patch;
            const Value faces = scene.hasProperty(cid, "Faces") ? scene.getProperty(cid, "Faces", mr) : Value();
            const Value verts = scene.hasProperty(cid, "Vertices") ? scene.getProperty(cid, "Vertices", mr) : Value();
            const Value xv = scene.hasProperty(cid, "XData") ? scene.getProperty(cid, "XData", mr) : Value();
            const Value yv = scene.hasProperty(cid, "YData") ? scene.getProperty(cid, "YData", mr) : Value();
            const Value zv = scene.hasProperty(cid, "ZData") ? scene.getProperty(cid, "ZData", mr) : Value();
            const Value cv = scene.hasProperty(cid, "CData") ? scene.getProperty(cid, "CData", mr) : Value();

            if (faces.isNumeric() && !faces.isEmpty() && verts.isNumeric() && verts.dims().rows() > 0u && verts.dims().cols() >= 2u) {
                const keel::usize nf = faces.dims().rows();
                const keel::usize vpf = faces.dims().cols();
                const keel::usize nv = verts.dims().rows();
                const bool has_z = (verts.dims().cols() >= 3u);
                ds.is_3d = has_z && dst.is_3d;
                ds.raw_point_count = nf * vpf;
                const keel::usize face_stride = keel::max<keel::usize>(1u, nf / 8192u);
                const keel::usize out_nf = (nf + face_stride - 1u) / face_stride;
                ds.decimated = (face_stride > 1u);
                ds.grid_rows = keel::as<keel::u32>(vpf);
                ds.grid_cols = keel::as<keel::u32>(out_nf);
                ds.x.reserve(out_nf * vpf);
                ds.y.reserve(out_nf * vpf);
                if (has_z) ds.z.reserve(out_nf * vpf);

                auto scratch = keel::get_scratch(mr);
                const auto fv = coerce::viewDouble(faces, scratch);
                const auto vtv = coerce::viewDouble(verts, scratch);
                for (keel::usize f = 0u; f < nf; f += face_stride) {
                    for (keel::usize k = 0u; k < vpf; ++k) {
                        const keel::f64 raw_idx = fv[f + k * nf];
                        if (!keel::is_finite(raw_idx) || raw_idx < 1.0) {
                            ds.x.push_back(keel::Limits<keel::f64>::quiet_nan());
                            ds.y.push_back(keel::Limits<keel::f64>::quiet_nan());
                            if (has_z) ds.z.push_back(keel::Limits<keel::f64>::quiet_nan());
                        } else {
                            const keel::usize vi = keel::min(nv - 1u, keel::as<keel::usize>(raw_idx - 1.0));
                            ds.x.push_back(vtv[vi + 0u * nv]);
                            ds.y.push_back(vtv[vi + 1u * nv]);
                            if (has_z) ds.z.push_back(vtv[vi + 2u * nv]);
                        }
                    }
                }
            } else if (xv.isNumeric() && yv.isNumeric() && !xv.isEmpty() && !yv.isEmpty()) {
                const keel::usize vpf = (xv.dims().rows() == 1u && xv.dims().cols() > 1u) ? xv.dims().cols() : xv.dims().rows();
                const keel::usize nf = (xv.dims().rows() == 1u && xv.dims().cols() > 1u) ? 1u : xv.dims().cols();
                ds.grid_rows = keel::as<keel::u32>(vpf);
                ds.grid_cols = keel::as<keel::u32>(nf);
                ds.raw_point_count = xv.numel();
                ds.x = extractVec1D(xv);
                ds.y = extractVec1D(yv);
                if (!zv.isEmpty()) {
                    ds.z = extractVec1D(zv);
                    ds.is_3d = dst.is_3d;
                }
            }
            if (cv.isNumeric() && !cv.isEmpty()) {
                ds.cdata_cols = 1u;
                ds.cdata = extractVec1D(cv);
            }
            break;
        }
        case gfx::ClassId::Quiver: {
            ds.kind = WireChartKind::Quiver;
            const Value xv = scene.getProperty(cid, "XData", mr);
            const Value yv = scene.getProperty(cid, "YData", mr);
            const Value zv = scene.hasProperty(cid, "ZData") ? scene.getProperty(cid, "ZData", mr) : Value();
            const Value uv = scene.getProperty(cid, "UData", mr);
            const Value vv = scene.getProperty(cid, "VData", mr);
            const Value wv = scene.hasProperty(cid, "WData") ? scene.getProperty(cid, "WData", mr) : Value();
            const bool is3 = !zv.isEmpty() && !wv.isEmpty();
            ds.is_3d = is3;
            if (is3) dst.is_3d = true;

            const FastVecReader ur = FastVecReader::fromValue(uv);
            const FastVecReader vr = FastVecReader::fromValue(vv);
            const FastVecReader xr = FastVecReader::fromValue(xv, ur.len);
            const FastVecReader yr = FastVecReader::fromValue(yv, vr.len);
            const FastVecReader zr = is3 ? FastVecReader::fromValue(zv) : FastVecReader{};
            const FastVecReader wr = is3 ? FastVecReader::fromValue(wv) : FastVecReader{};
            const keel::usize n = keel::min(keel::min(xr.len, yr.len), keel::min(ur.len, vr.len));
            ds.raw_point_count = n;
            const keel::usize stride = keel::max<keel::usize>(1u, n / 4096u);
            ds.decimated = (stride > 1u);
            for (keel::usize k = 0u; k < n; k += stride) {
                ds.x.push_back(xr.at(k));
                ds.y.push_back(yr.at(k));
                ds.aux1.push_back(ur.at(k));
                ds.aux2.push_back(vr.at(k));
                if (is3 && k < zr.len && k < wr.len) {
                    ds.z.push_back(zr.at(k));
                    ds.sizes.push_back(wr.at(k));
                }
            }
            if (scene.hasProperty(cid, "AutoScale")) {
                ds.quiver_autoscale = !eqNoCase(propStr(scene, cid, "AutoScale", mr).as_ref(), "off");
            }
            if (scene.hasProperty(cid, "AutoScaleFactor")) {
                const keel::f64 af = propScalar(scene, cid, "AutoScaleFactor", mr);
                if (keel::is_finite(af) && af > 0.0) ds.quiver_scale = af;
            }
            break;
        }
        case gfx::ClassId::Surface: {
            ds.kind = WireChartKind::Surface;
            ds.is_3d = dst.is_3d;
            const Value xv = scene.getProperty(cid, "XData", mr);
            const Value yv = scene.getProperty(cid, "YData", mr);
            const Value zv = scene.getProperty(cid, "ZData", mr);
            const Value cv = scene.hasProperty(cid, "CData") ? scene.getProperty(cid, "CData", mr) : Value();
            extractGrid2DDownsampled(xv, yv, zv, cv, dst.is_3d ? 180u : 360u, ds);
            if (!auto_clim_set && ds.c_max > ds.c_min) {
                dst.c_lo = ds.c_min;
                dst.c_hi = ds.c_max;
                auto_clim_set = true;
            }
            break;
        }
        case gfx::ClassId::Contour: {
            ds.kind = WireChartKind::Contour;
            const Value xv = scene.getProperty(cid, "XData", mr);
            const Value yv = scene.getProperty(cid, "YData", mr);
            const Value zv = scene.getProperty(cid, "ZData", mr);
            extractGrid2DDownsampled(xv, yv, zv, Value(), 256u, ds);
            if (scene.hasProperty(cid, "LevelList")) {
                ds.aux1 = extractVec1D(scene.getProperty(cid, "LevelList", mr));
            }
            if (scene.hasProperty(cid, "Fill")) {
                ds.contour_filled = eqNoCase(propStr(scene, cid, "Fill", mr).as_ref(), "on");
            } else if (ds.face_mode != WireColorMode::None && scene.hasProperty(cid, "FaceColor")) {
                const Value fc = scene.getProperty(cid, "FaceColor", mr);
                if (fc.isNumeric() || (fc.isText() && !eqNoCase(safeValueToString(fc).as_ref(), "none"))) {
                    ds.contour_filled = true;
                }
            }
            if (scene.hasProperty(cid, "ZLocation")) {
                const keel::String zloc = propStr(scene, cid, "ZLocation", mr);
                if (eqNoCase(zloc.as_ref(), "zmin")) {
                    ds.contour_at_zmin = true;
                    ds.is_3d = dst.is_3d;
                }
            }
            if (!auto_clim_set && ds.c_max > ds.c_min) {
                dst.c_lo = ds.c_min;
                dst.c_hi = ds.c_max;
                auto_clim_set = true;
            }
            break;
        }
        case gfx::ClassId::Image: {
            const Value cd = scene.getProperty(cid, "CData", mr);
            const keel::usize src_r = cd.dims().rows();
            const keel::usize src_c = cd.dims().cols();
            if (src_r == 0u || src_c == 0u) break;
            ds.raw_point_count = src_r * src_c;
            ds.x = extractVec1D(scene.getProperty(cid, "XData", mr));
            ds.y = extractVec1D(scene.getProperty(cid, "YData", mr));

            const keel::usize max_img_dim = keel::max<keel::usize>(512u, keel::min<keel::usize>(2048u, plot_w_px * 2u));
            const keel::usize dst_r = keel::min(src_r, max_img_dim);
            const keel::usize dst_c = keel::min(src_c, max_img_dim);
            ds.decimated = (dst_r < src_r || dst_c < src_c);
            ds.image_rows = keel::as<keel::u32>(dst_r);
            ds.image_cols = keel::as<keel::u32>(dst_c);

            auto mapImg = [](keel::usize i, keel::usize dn, keel::usize sn) -> keel::usize {
                if (dn <= 1u || sn <= 1u) return 0u;
                return keel::min(sn - 1u, (i * sn) / dn);
            };

            auto scratch = keel::get_scratch(mr);
            const auto cdv = coerce::viewDouble(cd, scratch);
            if (cd.dims().ndim() >= 3 && cd.dims().dim(2) == 3u) {
                ds.kind = WireChartKind::ImageRgb;
                const keel::usize plane = src_r * src_c;
                const bool is_u8 = (cd.type() == ValueType::UINT8);
                ds.image_pixels.resize(dst_r * dst_c * 4u, 255u);
                for (keel::usize r = 0u; r < dst_r; ++r) {
                    const keel::usize sr = mapImg(r, dst_r, src_r);
                    for (keel::usize c = 0u; c < dst_c; ++c) {
                        const keel::usize sc = mapImg(c, dst_c, src_c);
                        const keel::usize sb = sr + sc * src_r;
                        const keel::usize db = (r * dst_c + c) * 4u;
                        for (keel::usize ch_i = 0u; ch_i < 3u; ++ch_i) {
                            keel::f64 v = cdv[sb + ch_i * plane];
                            if (!is_u8) v *= 255.0;
                            ds.image_pixels[db + ch_i] = keel::as<keel::u8>(keel::clamp(keel::round_i64(v), keel::i64(0), keel::i64(255)));
                        }
                        ds.image_pixels[db + 3u] = 255u;
                    }
                }
            } else {
                ds.kind = WireChartKind::ImageIndexed;
                const bool scaled = !scene.hasProperty(cid, "CDataMapping") ||
                                    eqNoCase(propStr(scene, cid, "CDataMapping", mr).as_ref(), "scaled");
                keel::f64 lo = dst.c_lo;
                keel::f64 hi = dst.c_hi;
                if (!(hi > lo) || !auto_clim_set) {
                    lo = keel::Limits<keel::f64>::infinity();
                    hi = -keel::Limits<keel::f64>::infinity();
                    for (keel::usize r = 0u; r < dst_r; ++r) {
                        const keel::usize sr = mapImg(r, dst_r, src_r);
                        for (keel::usize c = 0u; c < dst_c; ++c) {
                            const keel::usize sc = mapImg(c, dst_c, src_c);
                            const keel::f64 v = cdv[sr + sc * src_r];
                            if (keel::is_finite(v)) {
                                lo = keel::min(lo, v);
                                hi = keel::max(hi, v);
                            }
                        }
                    }
                    if (!keel::is_finite(lo) || !keel::is_finite(hi)) { lo = 0.0; hi = 1.0; }
                    if (!(hi > lo)) hi = lo + 1.0;
                    if (!auto_clim_set) {
                        dst.c_lo = lo;
                        dst.c_hi = hi;
                        auto_clim_set = true;
                    }
                }
                ds.c_min = lo;
                ds.c_max = hi;
                const keel::f64 span = (hi > lo) ? (hi - lo) : 1.0;
                ds.image_pixels.resize(dst_r * dst_c, 255u);
                for (keel::usize r = 0u; r < dst_r; ++r) {
                    const keel::usize sr = mapImg(r, dst_r, src_r);
                    for (keel::usize c = 0u; c < dst_c; ++c) {
                        const keel::usize sc = mapImg(c, dst_c, src_c);
                        const keel::f64 v = cdv[sr + sc * src_r];
                        if (!keel::is_finite(v)) {
                            ds.image_pixels[r * dst_c + c] = 255u;
                        } else if (scaled) {
                            const keel::f64 t = keel::clamp((v - lo) / span, 0.0, 1.0);
                            ds.image_pixels[r * dst_c + c] = keel::as<keel::u8>(keel::round_i64(t * 254.0));
                        } else {
                            ds.image_pixels[r * dst_c + c] = keel::as<keel::u8>(keel::clamp(keel::round_i64(v - 1.0), keel::i64(0), keel::i64(254)));
                        }
                    }
                }
            }
            break;
        }
        case gfx::ClassId::Text: {
            ds.kind = WireChartKind::Text;
            const Value pos = scene.getProperty(cid, "Position", mr);
            if (pos.isNumeric() && pos.numel() >= 2u) {
                keel::ArenaTemp scratch = keel::get_scratch(mr);
                const keel::ArrayRef<keel::f64> pv = coerce::viewDouble(pos, scratch);
                ds.x.push_back(pv[0u]);
                ds.y.push_back(pv[1u]);
                if (pv.size() >= 3u) ds.z.push_back(pv[2u]);
            }
            ds.label = propStr(scene, cid, "String", mr);
            const keel::f64 tfs = scene.fontSizeInPoints(cid, mr);
            if (keel::is_finite(tfs) && tfs > 0.0) ds.font_size = keel::as<keel::f32>(tfs);
            if (scene.hasProperty(cid, "FontWeight")) {
                ds.font_bold = eqNoCase(propStr(scene, cid, "FontWeight", mr).as_ref(), "bold");
            }
            if (scene.hasProperty(cid, "FontAngle")) {
                ds.font_italic = eqNoCase(propStr(scene, cid, "FontAngle", mr).as_ref(), "italic");
            }
            if (scene.hasProperty(cid, "HorizontalAlignment")) {
                const keel::String ha = propStr(scene, cid, "HorizontalAlignment", mr);
                if (eqNoCase(ha.as_ref(), "center")) ds.halign = 1u;
                else if (eqNoCase(ha.as_ref(), "right")) ds.halign = 2u;
                else ds.halign = 0u;
            }
            break;
        }
        default:
            continue;
        }

        dst.series.push_back(keel::move(ds));
    }

    // Project Legend entries (linking each entry to its `series_node_id` so clicking legend toggles visibility!)
    if (ax->legendId != gfx::kInvalidNodeId && scene.findNode(ax->legendId)) {
        const gfx::NodeId lg_id = ax->legendId;
        dst.legend_visible = !eqNoCase(propStr(scene, lg_id, "Visible", mr).as_ref(), "off");
        dst.legend_box_on = !eqNoCase(propStr(scene, lg_id, "Box", mr).as_ref(), "off");
        dst.legend_location = propStr(scene, lg_id, "Location", mr);
        dst.legend_location.to_ascii_lower_in_place();
        if (dst.legend_location.empty()) dst.legend_location = keel::String::from("northeast");

        const keel::Array<keel::String> explicit_labels = extractStringList(scene.getProperty(lg_id, "String", mr));
        keel::usize lbl_idx = 0u;
        for (keel::usize i = 0u; i < dst.series.size(); ++i) {
            const WireSeriesData& s = dst.series[i];
            if (!s.handle_visible || s.kind == WireChartKind::Text ||
                s.kind == WireChartKind::ImageIndexed || s.kind == WireChartKind::ImageRgb) {
                continue;
            }
            keel::String entry_lbl;
            if (lbl_idx < explicit_labels.size() && !explicit_labels[lbl_idx].empty()) {
                entry_lbl = explicit_labels[lbl_idx].clone();
            } else if (!s.label.empty()) {
                entry_lbl = s.label.clone();
            } else {
                entry_lbl = keel::format("data{}", lbl_idx + 1u);
            }
            ++lbl_idx;

            WireLegendEntry le;
            le.series_node_id = s.node_id;
            le.series_visible = s.visible;
            le.is_patch = (s.kind == WireChartKind::Bar || s.kind == WireChartKind::Histogram ||
                           s.kind == WireChartKind::Histogram2 || s.kind == WireChartKind::Area ||
                           s.kind == WireChartKind::Patch || s.kind == WireChartKind::BoxChart ||
                           s.kind == WireChartKind::Surface);
            le.color = s.color;
            le.face_color = s.face_color;
            le.face_mode = s.face_mode;
            le.line_style = s.line_style;
            le.line_width = s.line_width;
            le.marker = s.marker.clone();
            le.label = keel::move(entry_lbl);
            dst.legend_entries.push_back(keel::move(le));
        }
    }
}

} // namespace

keel::u64 currentSceneGeneration(const StandardEngine& engine) noexcept {
    return numkit::gfx::scene(engine).generation();
}

FigureListResponse buildFigureListResponse(const StandardEngine& engine) {
    const gfx::GraphicsScene& scene = numkit::gfx::scene(engine);
    FigureListResponse resp;
    resp.scene_generation = scene.generation();
    resp.current_figure_id = scene.currentFigureId();

    const gfx::GraphicsNode* root = scene.findNode(scene.rootId());
    if (!root) return resp;

    keel::Allocator* mr = scene.allocator();
    // Iterate in creation order (oldest-first)
    for (keel::usize i = 0u; i < root->children.size(); ++i) {
        const gfx::NodeId fid = root->children[i];
        const gfx::GraphicsNode* fn = scene.findNode(fid);
        if (!fn || fn->classId != gfx::ClassId::Figure || fn->deleted) {
            continue;
        }
        WireFigureSummary sum;
        sum.node_id = fid;
        sum.number = (fn->figureNumber > 0) ? fn->figureNumber : keel::as<keel::i32>(resp.figures.size() + 1u);
        sum.generation = fn->version;
        sum.visible = !scene.hasProperty(fid, "Visible") ||
                      !eqNoCase(propStr(scene, fid, "Visible", mr).as_ref(), "off");
        sum.number_title = !scene.hasProperty(fid, "NumberTitle") ||
                           !eqNoCase(propStr(scene, fid, "NumberTitle", mr).as_ref(), "off");
        if (scene.hasProperty(fid, "Name")) {
            sum.name = propStr(scene, fid, "Name", mr);
        }
        sum.display_title = makeFigureDisplayTitle(sum.number, sum.number_title, sum.name.as_ref());
        sum.axes_count = countFigureAxes(scene, *fn);
        resp.figures.push_back(keel::move(sum));
    }

    // Sort by figure number ascending for clean tab ordering
    for (keel::usize i = 0u; i < resp.figures.size(); ++i) {
        for (keel::usize j = i + 1u; j < resp.figures.size(); ++j) {
            if (resp.figures[j].number < resp.figures[i].number) {
                WireFigureSummary tmp = keel::move(resp.figures[i]);
                resp.figures[i] = keel::move(resp.figures[j]);
                resp.figures[j] = keel::move(tmp);
            }
        }
    }
    return resp;
}

FigureViewResponse buildFigureViewResponse(
    StandardEngine& engine,
    const FigureViewRequest& req
) {
    FigureViewResponse resp;
    const gfx::GraphicsScene& scene = numkit::gfx::scene(engine);
    keel::Allocator* mr = engine.allocator();

    gfx::NodeId fig_id = req.fig_node_id;
    if (fig_id == gfx::kInvalidNodeId || !scene.findNode(fig_id)) {
        // Also allow passing positive figureNumber if node_id wasn't resolved yet
        if (req.fig_node_id > 0) {
            fig_id = scene.findFigureByNumber(req.fig_node_id);
        }
        if (fig_id == gfx::kInvalidNodeId) {
            fig_id = scene.currentFigureId();
        }
    }

    const gfx::GraphicsNode* fn = scene.findNode(fig_id);
    if (!fn || fn->classId != gfx::ClassId::Figure || fn->deleted) {
        resp.ok = false;
        resp.error_msg = keel::String::from("Figure not found");
        return resp;
    }

    resp.ok = true;
    resp.fig_node_id = fig_id;
    resp.fig_number = (fn->figureNumber > 0) ? fn->figureNumber : 1;
    resp.current_axes_id = fn->currentAxesId;
    resp.scene_generation = scene.generation();

    if (scene.hasProperty(fig_id, "Position")) {
        const Value fpos = scene.getProperty(fig_id, "Position", mr);
        if (fpos.isNumeric() && fpos.numel() >= 4u) {
            keel::ArenaTemp scratch = keel::get_scratch(mr);
            const keel::ArrayRef<keel::f64> pv = coerce::viewDouble(fpos, scratch);
            const keel::f64 fw = pv[2u];
            const keel::f64 fh = pv[3u];
            if (fw > 0.0 && fh > 0.0) {
                resp.fig_width = fw;
                resp.fig_height = fh;
            }
        }
    }
    if (scene.hasProperty(fig_id, "Color")) {
        keel::discard(extractWireRgb(scene.getProperty(fig_id, "Color", mr), resp.bg_color));
    }
    const bool num_title = !scene.hasProperty(fig_id, "NumberTitle") ||
                           !eqNoCase(propStr(scene, fig_id, "NumberTitle", mr).as_ref(), "off");
    if (scene.hasProperty(fig_id, "Name")) {
        resp.name = propStr(scene, fig_id, "Name", mr);
    }
    resp.display_title = makeFigureDisplayTitle(resp.fig_number, num_title, resp.name.as_ref());

    if (fn->titleId != gfx::kInvalidNodeId && scene.findNode(fn->titleId)) {
        resp.super_title = propStr(scene, fn->titleId, "String", mr);
        const keel::f64 fs = scene.fontSizeInPoints(fn->titleId, mr);
        if (keel::is_finite(fs) && fs > 0.0) resp.super_title_font_size = keel::as<keel::f32>(fs);
        resp.super_title_bold = eqNoCase(propStr(scene, fn->titleId, "FontWeight", mr).as_ref(), "bold");
    }

    auto collectAxesNode = [&](gfx::NodeId cid) {
        const gfx::GraphicsNode* ch = scene.findNode(cid);
        if (!ch) return;
        if (ch->classId == gfx::ClassId::Axes || ch->classId == gfx::ClassId::PolarAxes) {
            WireAxesData ax;
            projectStandardAxes(scene, cid, fig_id, req, mr, ax);
            resp.axes.push_back(keel::move(ax));
        } else if (ch->classId == gfx::ClassId::HeatmapChart) {
            WireAxesData ax;
            projectHeatmapAxes(scene, cid, fig_id, mr, ax);
            resp.axes.push_back(keel::move(ax));
        }
    };

    for (keel::usize i = 0u; i < fn->children.size(); ++i) {
        const gfx::NodeId cid = fn->children[i];
        const gfx::GraphicsNode* ch = scene.findNode(cid);
        if (!ch) continue;
        if (ch->classId == gfx::ClassId::Axes ||
            ch->classId == gfx::ClassId::PolarAxes ||
            ch->classId == gfx::ClassId::HeatmapChart) {
            collectAxesNode(cid);
        } else if (ch->classId == gfx::ClassId::TiledChartLayout) {
            if (resp.super_title.empty() && ch->titleId != gfx::kInvalidNodeId && scene.findNode(ch->titleId)) {
                resp.super_title = propStr(scene, ch->titleId, "String", mr);
            }
            for (keel::usize j = 0u; j < ch->children.size(); ++j) {
                collectAxesNode(ch->children[j]);
            }
        } else if (ch->classId == gfx::ClassId::TextBox) {
            if (eqNoCase(propStr(scene, cid, "Visible", mr).as_ref(), "off")) continue;
            const Value pos = scene.getProperty(cid, "Position", mr);
            if (!pos.isNumeric() || pos.numel() < 4u) continue;
            keel::ArenaTemp scratch = keel::get_scratch(mr);
            const keel::ArrayRef<keel::f64> pv = coerce::viewDouble(pos, scratch);
            WireAnnotationData an;
            an.node_id = cid;
            an.shape_type = keel::String::from("textbox");
            an.x1 = pv[0u];
            an.y1 = pv[1u];
            an.x2 = an.x1 + pv[2u];
            an.y2 = an.y1 + pv[3u];
            if (scene.hasProperty(cid, "String")) {
                an.text = propStr(scene, cid, "String", mr);
            }
            const keel::f64 afs = scene.fontSizeInPoints(cid, mr);
            if (keel::is_finite(afs) && afs > 0.0) an.font_size = keel::as<keel::f32>(afs);
            if (scene.hasProperty(cid, "EdgeColor")) {
                keel::discard(extractWireRgb(scene.getProperty(cid, "EdgeColor", mr), an.color));
            }
            if (scene.hasProperty(cid, "BackgroundColor")) {
                an.has_face_color = extractWireRgb(scene.getProperty(cid, "BackgroundColor", mr), an.face_color);
            }
            resp.annotations.push_back(keel::move(an));
        }
    }

    return resp;
}

FigureHitTestResponse handleFigureHitTest(
    StandardEngine& engine,
    const FigureHitTestRequest& req
) {
    FigureHitTestResponse resp;
    const gfx::GraphicsScene& scene = numkit::gfx::scene(engine);
    keel::Allocator* mr = engine.allocator();

    const gfx::GraphicsNode* ax = scene.findNode(req.axes_node_id);
    if (!ax) return resp;

    auto normCoord = [](keel::f64 val, keel::f64 lo, keel::f64 hi, bool is_log) noexcept -> keel::f64 {
        if (is_log) {
            if (val <= 0.0 || lo <= 0.0 || hi <= lo) return keel::Limits<keel::f64>::quiet_nan();
            return (keel::log10(val) - keel::log10(lo)) / (keel::log10(hi) - keel::log10(lo));
        }
        const keel::f64 span = (hi > lo) ? (hi - lo) : 1.0;
        return (val - lo) / span;
    };

    const keel::f64 qnx = normCoord(req.query_x, req.x_lo, req.x_hi, req.x_log);
    if (!keel::is_finite(qnx)) return resp;

    // Special case: HeatmapChart cell hit-test
    if (ax->classId == gfx::ClassId::HeatmapChart) {
        const Value cd = scene.hasProperty(req.axes_node_id, "ColorData")
            ? scene.getProperty(req.axes_node_id, "ColorData", mr)
            : Value();
        const keel::usize rows = cd.dims().rows();
        const keel::usize cols = cd.dims().cols();
        if (rows > 0u && cols > 0u) {
            const keel::i64 ci = keel::clamp<keel::i64>(keel::round_i64(req.query_x) - 1, 0, keel::as<keel::i64>(cols) - 1);
            const keel::i64 ri = keel::clamp<keel::i64>(keel::round_i64(req.query_y) - 1, 0, keel::as<keel::i64>(rows) - 1);
            const keel::usize r = keel::as<keel::usize>(ri);
            const keel::usize c = keel::as<keel::usize>(ci);
            keel::ArenaTemp scratch = keel::get_scratch(mr);
            const keel::ArrayRef<keel::f64> cdv = coerce::viewDouble(cd, scratch);
            resp.found = true;
            resp.series_node_id = req.axes_node_id;
            resp.point_index = r + c * rows;
            resp.exact_x = keel::as<keel::f64>(c + 1u);
            resp.exact_y = keel::as<keel::f64>(r + 1u);
            resp.exact_c = cdv[r + c * rows];
            resp.has_c = true;
            resp.series_label = keel::String::from("Heatmap");
        }
        return resp;
    }

    keel::f64 best_dist2 = 0.08 * 0.08; // Max normalized snap radius (~8% of plot box)

    for (keel::usize s_idx = 0u; s_idx < ax->children.size(); ++s_idx) {
        const gfx::NodeId cid = ax->children[s_idx];
        const gfx::GraphicsNode* ch = scene.findNode(cid);
        if (!ch) continue;
        if (eqNoCase(propStr(scene, cid, "Visible", mr).as_ref(), "off")) continue;

        const bool right_y = (ch->rulerAxis == 'Y');
        const keel::f64 y_lo = right_y ? req.y2_lo : req.y_lo;
        const keel::f64 y_hi = right_y ? req.y2_hi : req.y_hi;
        const bool y_log = right_y ? req.y2_log : req.y_log;
        const keel::f64 qny = normCoord(req.query_y, y_lo, y_hi, y_log);
        if (!keel::is_finite(qny)) continue;

        WireRgb scol{0u, 114u, 189u};
        WireColorMode cm = WireColorMode::Fixed;
        parseColorProp(scene, cid, "Color", mr, scol, cm);
        if (!scene.hasProperty(cid, "Color")) {
            parseColorProp(scene, cid, "FaceColor", mr, scol, cm);
        }
        const keel::String slbl = propStr(scene, cid, "DisplayName", mr);

        if (ch->classId == gfx::ClassId::Image) {
            const Value cd = scene.getProperty(cid, "CData", mr);
            const keel::usize rows = cd.dims().rows();
            const keel::usize cols = cd.dims().cols();
            if (rows > 0u && cols > 0u) {
                const Value xv = scene.getProperty(cid, "XData", mr);
                const Value yv = scene.getProperty(cid, "YData", mr);
                keel::ArenaTemp scratch = keel::get_scratch(mr);
                const keel::ArrayRef<keel::f64> xvv = coerce::viewDouble(xv, scratch);
                const keel::ArrayRef<keel::f64> yvv = coerce::viewDouble(yv, scratch);
                const keel::f64 x0 = (xvv.size() >= 1u) ? xvv[0u] : 1.0;
                const keel::f64 x1 = (xvv.size() >= 2u) ? xvv[xvv.size() - 1u] : keel::as<keel::f64>(cols);
                const keel::f64 y0 = (yvv.size() >= 1u) ? yvv[0u] : 1.0;
                const keel::f64 y1 = (yvv.size() >= 2u) ? yvv[yvv.size() - 1u] : keel::as<keel::f64>(rows);
                const keel::f64 tx = (cols > 1u && x1 != x0) ? ((req.query_x - x0) / (x1 - x0)) * keel::as<keel::f64>(cols - 1u) : 0.0;
                const keel::f64 ty = (rows > 1u && y1 != y0) ? ((req.query_y - y0) / (y1 - y0)) * keel::as<keel::f64>(rows - 1u) : 0.0;
                const keel::i64 ci = keel::round_i64(tx);
                const keel::i64 ri = keel::round_i64(ty);
                if (ci >= 0 && ci < keel::as<keel::i64>(cols) && ri >= 0 && ri < keel::as<keel::i64>(rows)) {
                    const keel::usize r = keel::as<keel::usize>(ri);
                    const keel::usize c = keel::as<keel::usize>(ci);
                    const keel::ArrayRef<keel::f64> cdv = coerce::viewDouble(cd, scratch);
                    resp.found = true;
                    resp.series_node_id = cid;
                    resp.point_index = r + c * rows;
                    resp.exact_x = (cols > 1u) ? (x0 + (x1 - x0) * keel::as<keel::f64>(c) / keel::as<keel::f64>(cols - 1u)) : x0;
                    resp.exact_y = (rows > 1u) ? (y0 + (y1 - y0) * keel::as<keel::f64>(r) / keel::as<keel::f64>(rows - 1u)) : y0;
                    resp.exact_c = cdv[r + c * rows];
                    resp.has_c = true;
                    resp.series_label = slbl.empty() ? keel::String::from("Image") : slbl.clone();
                    resp.series_color = scol;
                }
            }
            continue;
        }

        FastVecReader xr{};
        FastVecReader yr{};
        FastVecReader zr{};
        bool has_z = false;

        if (ch->classId == gfx::ClassId::AnimatedLine) {
            xr = FastVecReader::fromArray(ch->animX.as_ref());
            yr = FastVecReader::fromArray(ch->animY.as_ref());
            if (ch->animHasZ && !ch->animZ.empty()) {
                zr = FastVecReader::fromArray(ch->animZ.as_ref());
                has_z = true;
            }
        } else if (scene.hasProperty(cid, "XData") && scene.hasProperty(cid, "YData")) {
            const Value xv = scene.getProperty(cid, "XData", mr);
            const Value yv = scene.getProperty(cid, "YData", mr);
            const Value zv = scene.hasProperty(cid, "ZData") ? scene.getProperty(cid, "ZData", mr) : Value();
            // Need owned copies if getProperty synthesized a temporary Value, OR read directly from props if stored
            const keel::Array<keel::f64> x_arr = extractVec1D(xv);
            const keel::Array<keel::f64> y_arr = extractVec1D(yv);
            const keel::Array<keel::f64> z_arr = extractVec1D(zv);
            // Wait: for 10M+ points stored directly in ch->props, avoid copying the whole vector!
            const Value* raw_x = ch->props.get("XData");
            const Value* raw_y = ch->props.get("YData");
            const Value* raw_z = ch->props.get("ZData");
            if (raw_y != nullptr && raw_y->isNumeric()) {
                yr = FastVecReader::fromValue(*raw_y);
                xr = (raw_x != nullptr) ? FastVecReader::fromValue(*raw_x, yr.len) : FastVecReader::fromValue(Value(), yr.len);
                if (raw_z != nullptr && !raw_z->isEmpty()) {
                    zr = FastVecReader::fromValue(*raw_z);
                    has_z = true;
                }
                const keel::usize n = keel::min(xr.len, yr.len);
                if (n == 0u) continue;
                keel::usize i0 = 0u;
                keel::usize i1 = n;
                if (!req.x_log && req.x_hi > req.x_lo && checkNonDecreasingX(xr, n)) {
                    const keel::f64 rad_x = (req.x_hi - req.x_lo) * 0.08;
                    i0 = lowerBoundX(xr, n, req.query_x - rad_x);
                    i1 = upperBoundX(xr, n, req.query_x + rad_x);
                    if (i0 > 0u) --i0;
                    i1 = keel::min(n, i1 + 1u);
                }
                for (keel::usize i = i0; i < i1; ++i) {
                    const keel::f64 px = xr.at(i);
                    const keel::f64 py = yr.at(i);
                    if (!keel::is_finite(px) || !keel::is_finite(py)) continue;
                    const keel::f64 dx = normCoord(px, req.x_lo, req.x_hi, req.x_log) - qnx;
                    const keel::f64 dy = normCoord(py, y_lo, y_hi, y_log) - qny;
                    const keel::f64 d2 = dx * dx + dy * dy;
                    if (d2 < best_dist2) {
                        best_dist2 = d2;
                        resp.found = true;
                        resp.series_node_id = cid;
                        resp.point_index = i;
                        resp.exact_x = px;
                        resp.exact_y = py;
                        resp.has_z = has_z && (i < zr.len);
                        resp.exact_z = resp.has_z ? zr.at(i) : 0.0;
                        resp.has_c = false;
                        resp.right_y_axis = right_y;
                        resp.series_color = scol;
                        resp.series_label = slbl.clone();
                    }
                }
                continue;
            }
            for (keel::usize i = 0u; i < keel::min(x_arr.size(), y_arr.size()); ++i) {
                const keel::f64 px = x_arr[i];
                const keel::f64 py = y_arr[i];
                if (!keel::is_finite(px) || !keel::is_finite(py)) continue;
                const keel::f64 dx = normCoord(px, req.x_lo, req.x_hi, req.x_log) - qnx;
                const keel::f64 dy = normCoord(py, y_lo, y_hi, y_log) - qny;
                const keel::f64 d2 = dx * dx + dy * dy;
                if (d2 < best_dist2) {
                    best_dist2 = d2;
                    resp.found = true;
                    resp.series_node_id = cid;
                    resp.point_index = i;
                    resp.exact_x = px;
                    resp.exact_y = py;
                    resp.has_z = (i < z_arr.size());
                    resp.exact_z = resp.has_z ? z_arr[i] : 0.0;
                    resp.has_c = false;
                    resp.right_y_axis = right_y;
                    resp.series_color = scol;
                    resp.series_label = slbl.clone();
                }
            }
            continue;
        }

        const keel::usize n = keel::min(xr.len, yr.len);
        for (keel::usize i = 0u; i < n; ++i) {
            const keel::f64 px = xr.at(i);
            const keel::f64 py = yr.at(i);
            if (!keel::is_finite(px) || !keel::is_finite(py)) continue;
            const keel::f64 dx = normCoord(px, req.x_lo, req.x_hi, req.x_log) - qnx;
            const keel::f64 dy = normCoord(py, y_lo, y_hi, y_log) - qny;
            const keel::f64 d2 = dx * dx + dy * dy;
            if (d2 < best_dist2) {
                best_dist2 = d2;
                resp.found = true;
                resp.series_node_id = cid;
                resp.point_index = i;
                resp.exact_x = px;
                resp.exact_y = py;
                resp.has_z = has_z && (i < zr.len);
                resp.exact_z = resp.has_z ? zr.at(i) : 0.0;
                resp.has_c = false;
                resp.right_y_axis = right_y;
                resp.series_color = scol;
                resp.series_label = slbl.clone();
            }
        }
    }

    return resp;
}

FigureInteractResponse handleFigureInteract(
    StandardEngine& engine,
    const FigureInteractRequest& req
) {
    FigureInteractResponse resp;
    gfx::GraphicsScene& scene = numkit::gfx::scene(engine);
    keel::Allocator* mr = engine.allocator();

    auto makePair = [&](keel::f64 a, keel::f64 b) -> Value {
        Value v = Value::matrix(1u, 2u, ValueType::DOUBLE, mr);
        v.dataMut<keel::f64>()[0u] = a;
        v.dataMut<keel::f64>()[1u] = b;
        return v;
    };

    try {
        switch (req.kind) {
        case FigureInteractKind::SetLimits: {
            const gfx::GraphicsNode* ax = scene.findNode(req.axes_node_id);
            if (!ax) {
                resp.ok = false;
                resp.error_msg = keel::String::from("Axes not found");
                break;
            }
            if (ax->classId == gfx::ClassId::PolarAxes) {
                if (req.has_rlim && req.r_hi > req.r_lo) {
                    scene.setProperty(req.axes_node_id, "RLim", makePair(req.r_lo, req.r_hi), mr);
                }
            } else if (ax->classId != gfx::ClassId::HeatmapChart) {
                if (req.has_xlim && req.x_hi > req.x_lo) {
                    scene.setProperty(req.axes_node_id, "XLim", makePair(req.x_lo, req.x_hi), mr);
                }
                if (req.has_ylim && req.y_hi > req.y_lo) {
                    if (ax->yAxisRightId != gfx::kInvalidNodeId && ax->yAxisId != gfx::kInvalidNodeId && scene.findNode(ax->yAxisId)) {
                        scene.setProperty(ax->yAxisId, "Limits", makePair(req.y_lo, req.y_hi), mr);
                    } else {
                        scene.setProperty(req.axes_node_id, "YLim", makePair(req.y_lo, req.y_hi), mr);
                    }
                }
                if (req.has_y2lim && req.y2_hi > req.y2_lo && ax->yAxisRightId != gfx::kInvalidNodeId && scene.findNode(ax->yAxisRightId)) {
                    scene.setProperty(ax->yAxisRightId, "Limits", makePair(req.y2_lo, req.y2_hi), mr);
                }
                if (req.has_zlim && req.z_hi > req.z_lo) {
                    scene.setProperty(req.axes_node_id, "ZLim", makePair(req.z_lo, req.z_hi), mr);
                }
            }
            break;
        }
        case FigureInteractKind::ResetView: {
            const gfx::GraphicsNode* ax = scene.findNode(req.axes_node_id);
            if (!ax) break;
            if (ax->classId == gfx::ClassId::PolarAxes) {
                scene.setProperty(req.axes_node_id, "RLimMode", Value::fromString("auto", mr), mr);
                scene.recomputeAxesAutoLimits(req.axes_node_id, mr);
            } else if (ax->classId == gfx::ClassId::Axes) {
                scene.setProperty(req.axes_node_id, "XLimMode", Value::fromString("auto", mr), mr);
                scene.setProperty(req.axes_node_id, "YLimMode", Value::fromString("auto", mr), mr);
                scene.setProperty(req.axes_node_id, "ZLimMode", Value::fromString("auto", mr), mr);
                if (ax->yAxisId != gfx::kInvalidNodeId && scene.findNode(ax->yAxisId)) {
                    scene.setProperty(ax->yAxisId, "LimitsMode", Value::fromString("auto", mr), mr);
                }
                if (ax->yAxisRightId != gfx::kInvalidNodeId && scene.findNode(ax->yAxisRightId)) {
                    scene.setProperty(ax->yAxisRightId, "LimitsMode", Value::fromString("auto", mr), mr);
                }
                scene.recomputeAxesAutoLimits(req.axes_node_id, mr);
                if (ax->boundsAnyZ) {
                    scene.setProperty(req.axes_node_id, "View", makePair(-37.5, 30.0), mr);
                } else {
                    scene.setProperty(req.axes_node_id, "View", makePair(0.0, 90.0), mr);
                }
            }
            break;
        }
        case FigureInteractKind::SetView3D: {
            if (scene.findNode(req.axes_node_id) && scene.hasProperty(req.axes_node_id, "View")) {
                scene.setProperty(req.axes_node_id, "View", makePair(req.view_az, keel::clamp(req.view_el, -90.0, 90.0)), mr);
            }
            break;
        }
        case FigureInteractKind::SetGrid: {
            const gfx::GraphicsNode* ax = scene.findNode(req.axes_node_id);
            if (!ax) break;
            const Value on_v = Value::fromString(req.flag_a ? "on" : "off", mr);
            const Value min_v = Value::fromString(req.flag_b ? "on" : "off", mr);
            if (ax->classId == gfx::ClassId::PolarAxes) {
                if (scene.hasProperty(req.axes_node_id, "ThetaGrid")) scene.setProperty(req.axes_node_id, "ThetaGrid", on_v, mr);
                if (scene.hasProperty(req.axes_node_id, "RGrid")) scene.setProperty(req.axes_node_id, "RGrid", on_v, mr);
            } else if (ax->classId == gfx::ClassId::HeatmapChart) {
                if (scene.hasProperty(req.axes_node_id, "GridVisible")) scene.setProperty(req.axes_node_id, "GridVisible", on_v, mr);
            } else if (ax->classId == gfx::ClassId::Axes) {
                scene.setProperty(req.axes_node_id, "XGrid", on_v, mr);
                scene.setProperty(req.axes_node_id, "YGrid", on_v, mr);
                scene.setProperty(req.axes_node_id, "ZGrid", on_v, mr);
                scene.setProperty(req.axes_node_id, "XMinorGrid", min_v, mr);
                scene.setProperty(req.axes_node_id, "YMinorGrid", min_v, mr);
                scene.setProperty(req.axes_node_id, "ZMinorGrid", min_v, mr);
            }
            break;
        }
        case FigureInteractKind::ToggleLegend: {
            const gfx::GraphicsNode* ax = scene.findNode(req.axes_node_id);
            if (!ax) break;
            if (ax->legendId != gfx::kInvalidNodeId && scene.findNode(ax->legendId)) {
                const bool cur = !eqNoCase(propStr(scene, ax->legendId, "Visible", mr).as_ref(), "off");
                scene.setProperty(ax->legendId, "Visible", Value::fromString(cur ? "off" : "on", mr), mr);
            } else {
                keel::discard(scene.createOrUpdateLegend(req.axes_node_id, {}));
            }
            break;
        }
        case FigureInteractKind::ToggleColorbar: {
            const gfx::GraphicsNode* ax = scene.findNode(req.axes_node_id);
            if (!ax) break;
            if (ax->classId == gfx::ClassId::HeatmapChart) {
                const bool cur = !eqNoCase(propStr(scene, req.axes_node_id, "ColorbarVisible", mr).as_ref(), "off");
                scene.setProperty(req.axes_node_id, "ColorbarVisible", Value::fromString(cur ? "off" : "on", mr), mr);
            } else if (ax->colorBarId != gfx::kInvalidNodeId && scene.findNode(ax->colorBarId)) {
                const bool cur = !eqNoCase(propStr(scene, ax->colorBarId, "Visible", mr).as_ref(), "off");
                scene.setProperty(ax->colorBarId, "Visible", Value::fromString(cur ? "off" : "on", mr), mr);
            } else {
                keel::discard(scene.createOrUpdateColorBar(req.axes_node_id));
            }
            break;
        }
        case FigureInteractKind::ToggleSeriesVisible: {
            if (scene.findNode(req.target_node_id) && scene.hasProperty(req.target_node_id, "Visible")) {
                const bool cur = !eqNoCase(propStr(scene, req.target_node_id, "Visible", mr).as_ref(), "off");
                scene.setProperty(req.target_node_id, "Visible", Value::fromString(cur ? "off" : "on", mr), mr);
            }
            break;
        }
        case FigureInteractKind::SetColormap: {
            keel::i32 pal_n = 0;
            const keel::u8* pal = figrender::namedPalette(req.str_param.as_ref(), pal_n);
            if (pal != nullptr && pal_n > 0) {
                const keel::usize n = keel::as<keel::usize>(pal_n);
                Value cm = Value::matrix(n, 3u, ValueType::DOUBLE, mr);
                keel::f64* d = cm.dataMut<keel::f64>();
                for (keel::usize r = 0u; r < n; ++r) {
                    d[r + 0u * n] = keel::as<keel::f64>(pal[r * 3u + 0u]) / 255.0;
                    d[r + 1u * n] = keel::as<keel::f64>(pal[r * 3u + 1u]) / 255.0;
                    d[r + 2u * n] = keel::as<keel::f64>(pal[r * 3u + 2u]) / 255.0;
                }
                const gfx::NodeId target = (req.axes_node_id != gfx::kInvalidNodeId && scene.findNode(req.axes_node_id) && scene.hasProperty(req.axes_node_id, "Colormap"))
                    ? req.axes_node_id
                    : req.fig_node_id;
                if (target != gfx::kInvalidNodeId && scene.findNode(target) && scene.hasProperty(target, "Colormap")) {
                    scene.setProperty(target, "Colormap", cm, mr);
                }
            }
            break;
        }
        case FigureInteractKind::ClearFigure: {
            if (scene.findNode(req.fig_node_id)) {
                scene.clearFigure(req.fig_node_id, false);
            }
            break;
        }
        case FigureInteractKind::CloseFigure: {
            if (scene.findNode(req.fig_node_id)) {
                scene.closeFigure(req.fig_node_id, true);
            }
            break;
        }
        }
    } catch (...) {
        resp.ok = false;
        resp.error_msg = keel::String::from("Failed to apply figure interaction");
    }

    resp.scene_generation = scene.generation();
    return resp;
}

FigureExportResponse handleFigureExport(
    StandardEngine& engine,
    const FigureExportRequest& req
) {
    FigureExportResponse resp;
    const gfx::GraphicsScene& scene = numkit::gfx::scene(engine);
    keel::Allocator* mr = engine.allocator();

    gfx::NodeId fig_id = req.fig_node_id;
    if (fig_id == gfx::kInvalidNodeId || !scene.findNode(fig_id)) {
        fig_id = scene.currentFigureId();
    }

    FigureState fig;
    if (!gfx::projectSceneFigureToRenderState(scene, fig_id, fig, mr)) {
        resp.ok = false;
        resp.error_msg = keel::String::from("Figure not found for export");
        return resp;
    }

    const keel::i32 W = keel::as<keel::i32>(keel::clamp<keel::u32>(req.width_px, 64u, 8192u));
    const keel::i32 H = keel::as<keel::i32>(keel::clamp<keel::u32>(req.height_px, 64u, 8192u));
    resp.width_px = keel::as<keel::u32>(W);
    resp.height_px = keel::as<keel::u32>(H);
    resp.file_path = req.file_path.clone();

    keel::Array<keel::u8> payload;
    try {
        switch (req.format) {
        case FigureExportFormat::Svg: {
            const keel::String svg = figrender::renderFigureSvg(fig, W, H);
            payload.append(keel::ByteRef(reinterpret_cast<const keel::u8*>(svg.data()), svg.size()));
            break;
        }
        case FigureExportFormat::Pdf: {
            const keel::String pdf = figrender::renderFigurePdf(fig, W, H);
            payload.append(keel::ByteRef(reinterpret_cast<const keel::u8*>(pdf.data()), pdf.size()));
            break;
        }
        case FigureExportFormat::Eps: {
            const keel::String eps = figrender::renderFigureEps(fig, W, H);
            payload.append(keel::ByteRef(reinterpret_cast<const keel::u8*>(eps.data()), eps.size()));
            break;
        }
        case FigureExportFormat::RgbaRaw: {
            const keel::Array<keel::u8> rgb = figrender::renderFigureRgb(fig, W, H);
            const keel::usize n_px = keel::as<keel::usize>(W) * keel::as<keel::usize>(H);
            payload.resize(n_px * 4u, 255u);
            for (keel::usize i = 0u; i < n_px; ++i) {
                payload[i * 4u + 0u] = rgb[i * 3u + 0u];
                payload[i * 4u + 1u] = rgb[i * 3u + 1u];
                payload[i * 4u + 2u] = rgb[i * 3u + 2u];
                payload[i * 4u + 3u] = 255u;
            }
            break;
        }
        case FigureExportFormat::Png: {
            const keel::Array<keel::u8> rgb = figrender::renderFigureRgb(fig, W, H);
            keel::imagefile::ImageView view{
                .width = keel::as<keel::u32>(W),
                .height = keel::as<keel::u32>(H),
                .channels = 3u,
                .sample_type = keel::imagefile::SampleType::U8,
                .pixels = rgb.as_ref(),
            };
            auto enc = keel::imagefile::encode_png(view, {}, mr);
            if (enc.is_err()) {
                resp.ok = false;
                resp.error_msg = keel::String::from("PNG encoding failed");
                return resp;
            }
            payload = keel::move(enc.value());
            break;
        }
        }

        if (!req.file_path.empty()) {
            auto wr = keel::fs_write_file(req.file_path.as_ref(), payload.as_ref());
            if (wr.is_err()) {
                resp.ok = false;
                resp.error_msg = keel::format("Failed to write '{}'", req.file_path);
                return resp;
            }
        }
        if (req.return_bytes || req.file_path.empty()) {
            resp.bytes = keel::move(payload);
        }
    } catch (...) {
        resp.ok = false;
        resp.error_msg = keel::String::from("Figure export failed");
    }

    return resp;
}

} // namespace numkit::ide
