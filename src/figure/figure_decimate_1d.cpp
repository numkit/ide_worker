#include "figure/figure_service.hpp"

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

#include "figure/figure_internal.hpp"

namespace numkit::ide {

namespace worker_detail {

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
    if (v.isCell()) {
        keel::String out;
        for (keel::usize i = 0u; i < v.numel(); ++i) {
            if (i > 0u) out.push_back('\n');
            out.append(safeValueToString(cells::at(v, i)));
        }
        return out;
    }
    if (v.isString() && v.numel() > 1u) {
        keel::String out;
        for (keel::usize i = 0u; i < v.numel(); ++i) {
            if (i > 0u) out.push_back('\n');
            out.append(strings::elemRef(v, i));
        }
        return out;
    }
    if (v.isChar() && v.dims().rows() > 1u) {
        const keel::usize nr = v.dims().rows();
        const keel::usize nc = v.dims().cols();
        const keel::StringRef data(v.data<char>(), v.numel());
        keel::String out;
        for (keel::usize r = 0u; r < nr; ++r) {
            if (r > 0u) out.push_back('\n');
            keel::String row;
            row.reserve(nc);
            for (keel::usize c = 0u; c < nc; ++c) row.push_back(data[r + c * nr]);
            while (!row.empty() && row.back() == ' ') row.pop_back();
            out.append(row);
        }
        return out;
    }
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
    keel::StringRef prop,
    keel::Allocator* mr
) {
    if (!scene.hasProperty(id, prop)) return {};
    return safeValueToString(scene.getProperty(id, prop, mr));
}

[[nodiscard]] keel::String propDisplayText(
    const gfx::GraphicsScene& scene,
    gfx::NodeId id,
    keel::StringRef prop,
    keel::Allocator* mr
) {
    keel::String s = propStr(scene, id, prop, mr);
    if (s.empty()) return s;
    if (scene.hasProperty(id, "Interpreter") &&
        eqNoCase(propStr(scene, id, "Interpreter", mr).as_ref(), "none")) {
        return s;
    }
    return figrender::decodeTexString(s.as_ref());
}

[[nodiscard]] keel::f64 propScalar(
    const gfx::GraphicsScene& scene,
    gfx::NodeId id,
    keel::StringRef prop,
    keel::Allocator* mr,
    keel::f64 fallback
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
    keel::StringRef prop,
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

[[nodiscard]] bool detectBuiltinColormap(
    keel::ArrayRef<WireRgb> lut256,
    keel::String& out_name,
    bool& out_reversed
) {
    out_name.clear();
    out_reversed = false;
    if (lut256.size() != 256u) {
        return false;
    }
    static constexpr keel::StringRef kNames[] = {
        "parula", "turbo", "viridis", "plasma", "inferno", "magma", "cividis",
        "gray", "bone", "hot", "copper", "pink",
        "coolwarm", "jet", "hsv", "cool", "winter", "autumn", "spring", "summer",
    };
    static constexpr keel::usize kSamples[] = {0u, 32u, 64u, 96u, 128u, 160u, 192u, 224u, 255u};
    constexpr keel::usize kNumNames = sizeof(kNames) / sizeof(kNames[0]);
    constexpr keel::usize kNumSamples = sizeof(kSamples) / sizeof(kSamples[0]);

    auto chanDiff = [](keel::u8 a, keel::u8 b) noexcept -> keel::i32 {
        const keel::i32 d = keel::as<keel::i32>(a) - keel::as<keel::i32>(b);
        return (d < 0) ? -d : d;
    };

    for (keel::usize ni = 0u; ni < kNumNames; ++ni) {
        keel::i32 pal_n = 0;
        const keel::u8* pal = figrender::namedPalette(kNames[ni], pal_n);
        if (pal == nullptr || pal_n < 256) {
            continue;
        }
        bool match_fwd = true;
        bool match_rev = true;
        for (keel::usize si = 0u; si < kNumSamples; ++si) {
            const keel::usize idx = kSamples[si];
            const WireRgb c = lut256[idx];
            if (match_fwd) {
                const keel::usize o = idx * 3u;
                if (chanDiff(c.r, pal[o + 0u]) > 3 ||
                    chanDiff(c.g, pal[o + 1u]) > 3 ||
                    chanDiff(c.b, pal[o + 2u]) > 3) {
                    match_fwd = false;
                }
            }
            if (match_rev) {
                const keel::usize o = (255u - idx) * 3u;
                if (chanDiff(c.r, pal[o + 0u]) > 3 ||
                    chanDiff(c.g, pal[o + 1u]) > 3 ||
                    chanDiff(c.b, pal[o + 2u]) > 3) {
                    match_rev = false;
                }
            }
            if (!match_fwd && !match_rev) {
                break;
            }
        }
        if (match_fwd) {
            out_name = keel::String::from(kNames[ni]);
            out_reversed = false;
            return true;
        }
        if (match_rev) {
            out_name = keel::String::from(kNames[ni]);
            out_reversed = true;
            return true;
        }
    }
    return false;
}

void buildColormapLut256(
    const gfx::GraphicsScene& scene,
    gfx::NodeId ax_id,
    gfx::NodeId fig_id,
    keel::Allocator* mr,
    keel::Array<WireRgb>& out_lut,
    keel::String& out_name,
    bool& out_reversed
) {
    out_lut.clear();
    out_lut.resize(256u);
    out_name.clear();
    out_reversed = false;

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
        if (oid == gfx::kInvalidNodeId || !scene.hasNode(oid) || !scene.hasProperty(oid, "Colormap")) {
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
            if (!detectBuiltinColormap(out_lut.as_ref(), out_name, out_reversed)) {
                out_name = keel::String::from("parula");
                out_reversed = false;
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
    out_reversed = false;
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
    bool& out_decimated,
    bool x_log
) {
    out_x.clear();
    out_y.clear();
    out_decimated = false;

    const keel::usize n = keel::min(xr.len, yr.len);
    if (n == 0u) return;

    const keel::usize vis_buckets = keel::as<keel::usize>(keel::clamp<keel::u32>(plot_width_px, 600u, 2400u));
    keel::usize target_buckets = vis_buckets;

    const bool monotonic_x = clip_to_xlim && (x_hi > x_lo) && checkNonDecreasingX(xr, n);
    keel::f64 eff_x_lo = x_lo;
    keel::f64 eff_x_hi = x_hi;
    keel::usize i_start = 0u;
    keel::usize i_end = n;
    if (monotonic_x) {
        if (n >= 2u) {
            const keel::f64 d_lo = xr.at(0u);
            const keel::f64 d_hi = xr.at(n - 1u);
            if (keel::is_finite(d_lo) && keel::is_finite(d_hi) && (d_hi > d_lo) &&
                keel::is_finite(x_lo) && keel::is_finite(x_hi) && (x_hi > x_lo) &&
                (!x_log || (d_hi > 0.0 && x_hi > 0.0))) {
                const keel::f64 s_d_lo = x_log ? keel::max(1e-300, d_lo) : d_lo;
                const keel::f64 s_d_hi = x_log ? keel::max(s_d_lo, d_hi) : d_hi;
                const keel::f64 s_v_lo = x_log ? keel::max(s_d_lo, x_lo) : x_lo;
                const keel::f64 s_v_hi = x_log ? keel::max(s_v_lo, x_hi) : x_hi;
                const keel::f64 u_d_lo = x_log ? keel::log10(s_d_lo) : s_d_lo;
                const keel::f64 u_d_hi = x_log ? keel::log10(s_d_hi) : s_d_hi;
                const keel::f64 u_total = u_d_hi - u_d_lo;
                const keel::f64 u_lo = x_log ? keel::log10(s_v_lo) : s_v_lo;
                const keel::f64 u_hi = x_log ? keel::log10(s_v_hi) : s_v_hi;
                const keel::f64 u_span = u_hi - u_lo;
                if (u_total > 1e-12 && u_span > 0.0 && keel::is_finite(u_total) && keel::is_finite(u_span)) {
                    if (u_span >= 0.75 * u_total) {
                        eff_x_lo = d_lo;
                        eff_x_hi = d_hi;
                        const keel::f64 ratio = keel::clamp(u_total / u_span, 1.0, 1.5);
                        target_buckets = keel::clamp<keel::usize>(
                            keel::as<keel::usize>(keel::round_i64(keel::as<keel::f64>(vis_buckets) * ratio)),
                            vis_buckets,
                            6000u
                        );
                    } else {
                        const keel::f64 step = keel::pow(2.0, keel::floor(keel::log2(u_span) + 1e-9)) * 0.5;
                        if (step > 0.0 && keel::is_finite(step)) {
                            const keel::f64 q_u_lo = keel::clamp(keel::floor((u_lo - 0.5 * u_span) / step) * step, u_d_lo, u_d_hi);
                            const keel::f64 q_u_hi = keel::clamp(keel::ceil((u_hi + 0.5 * u_span) / step) * step, q_u_lo, u_d_hi);
                            if (q_u_hi > q_u_lo) {
                                eff_x_lo = x_log ? keel::pow(10.0, q_u_lo) : q_u_lo;
                                eff_x_hi = x_log ? keel::pow(10.0, q_u_hi) : q_u_hi;
                                const keel::f64 ratio = keel::clamp((q_u_hi - q_u_lo) / u_span, 1.0, 3.0);
                                target_buckets = keel::clamp<keel::usize>(
                                    keel::as<keel::usize>(keel::round_i64(keel::as<keel::f64>(vis_buckets) * ratio)),
                                    vis_buckets,
                                    6000u
                                );
                            }
                        }
                    }
                }
            }
        }
        const keel::usize lb = lowerBoundX(xr, n, eff_x_lo);
        const keel::usize ub = upperBoundX(xr, n, eff_x_hi);
        i_start = (lb > 0u) ? (lb - 1u) : 0u;
        i_end = keel::min(n, ub + 1u);
        if (x_log && i_start < i_end && xr.at(i_start) <= 0.0) {
            i_start = keel::max(i_start, upperBoundX(xr, n, 0.0));
        }
        if (i_start >= i_end) {
            return;
        }
    }

    const keel::usize exact_threshold = target_buckets * 2u;
    const keel::usize span_len = i_end - i_start;
    if (span_len <= exact_threshold) {
        out_decimated = (span_len < n);
        out_x.resize(span_len);
        out_y.resize(span_len);
        for (keel::usize k = 0u; k < span_len; ++k) {
            const keel::usize idx = i_start + k;
            out_x[k] = xr.at(idx);
            out_y[k] = yr.at(idx);
        }
        return;
    }

    // M4 bucket decimation: preserves (first, min_y, max_y, last) in exact sample order per bucket
    // plus NaN discontinuity markers so broken polylines never bridge across NaN gaps.
    // On logarithmic X axes with monotonic X, buckets are spaced evenly in log10(X) so sparse
    // low-frequency decades retain full resolution and single-bin peaks.
    out_decimated = true;
    const keel::usize num_buckets = target_buckets;
    out_x.reserve(num_buckets * 4u + 16u);
    out_y.reserve(num_buckets * 4u + 16u);

    auto pushSample = [&](keel::usize idx) {
        out_x.push_back(xr.at(idx));
        out_y.push_back(yr.at(idx));
    };

    const bool use_log_buckets = x_log && monotonic_x && (i_end > i_start) && (xr.at(i_end - 1u) > 0.0);
    keel::f64 log_lo = 0.0;
    keel::f64 dlog = 0.0;
    keel::usize cur = i_start;
    if (use_log_buckets) {
        const keel::f64 b0_x_raw = xr.at(i_start);
        const keel::f64 b1_x_raw = xr.at(i_end - 1u);
        const keel::f64 x0 = keel::max(1e-300, (eff_x_lo > 0.0) ? keel::max(eff_x_lo, b0_x_raw) : b0_x_raw);
        const keel::f64 x1 = keel::max(x0 * (1.0 + 1e-12), (eff_x_hi > x0) ? keel::min(eff_x_hi, b1_x_raw) : b1_x_raw);
        log_lo = keel::log10(x0);
        dlog = (keel::log10(x1) - log_lo) / keel::as<keel::f64>(num_buckets);
    }

    bool last_was_nan = false;
    auto processBucket = [&](keel::usize b0, keel::usize b1) {
        if (use_log_buckets && (b1 - b0 <= 4u)) {
            for (keel::usize i = b0; i < b1; ++i) {
                const keel::f64 xv = xr.at(i);
                const keel::f64 yv = yr.at(i);
                if (!keel::is_finite(xv) || !keel::is_finite(yv)) {
                    if (!last_was_nan && !out_x.empty()) {
                        out_x.push_back(keel::Limits<keel::f64>::quiet_nan());
                        out_y.push_back(keel::Limits<keel::f64>::quiet_nan());
                        last_was_nan = true;
                    }
                } else {
                    out_x.push_back(xv);
                    out_y.push_back(yv);
                    last_was_nan = false;
                }
            }
            return;
        }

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
            return;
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
    };

    for (keel::usize b = 0u; b < num_buckets; ++b) {
        keel::usize b0 = 0u;
        keel::usize b1 = 0u;
        if (use_log_buckets) {
            b0 = cur;
            if (b + 1u == num_buckets) {
                b1 = i_end;
            } else {
                const keel::f64 edge_x = keel::pow(10.0, log_lo + keel::as<keel::f64>(b + 1u) * dlog);
                keel::usize lo = b0;
                keel::usize hi = i_end;
                while (lo < hi) {
                    const keel::usize mid = lo + (hi - lo) / 2u;
                    if (xr.at(mid) < edge_x) {
                        lo = mid + 1u;
                    } else {
                        hi = mid;
                    }
                }
                b1 = lo;
                cur = b1;
            }
        } else {
            b0 = i_start + (b * span_len) / num_buckets;
            b1 = i_start + ((b + 1u) * span_len) / num_buckets;
        }
        if (b0 >= b1) continue;
        processBucket(b0, b1);
    }
}

} // namespace worker_detail

} // namespace numkit::ide
