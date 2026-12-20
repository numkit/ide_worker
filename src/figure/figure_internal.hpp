#pragma once

#include <keel/arena.h>
#include <keel/array.h>
#include <keel/core.h>
#include <keel/math.h>
#include <keel/memory.h>
#include <keel/string.h>
#include <numkit/graphics/graphics_scene.hpp>
#include <numkit/ide/ide_protocol.hpp>
#include <numkit/value/coercions.hpp>
#include <numkit/value/value.hpp>

namespace numkit::ide::worker_detail {

[[nodiscard]] inline bool eqNoCase(keel::StringRef a, keel::StringRef b) noexcept {
    return a.equals_ignore_ascii_case(b);
}

[[nodiscard]] inline keel::u8 clampByte01(keel::f64 d) noexcept {
    if (!keel::is_finite(d) || d <= 0.0) return 0u;
    if (d >= 1.0) return 255u;
    return keel::as<keel::u8>(keel::round_i64(d * 255.0));
}

[[nodiscard]] inline bool extractWireRgb(const Value& v, WireRgb& out) noexcept {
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

[[nodiscard]] keel::Array<keel::f64> copyAllVec(const FastVecReader& r);
[[nodiscard]] keel::Array<keel::f64> extractVec1D(const Value& v);
[[nodiscard]] keel::String safeValueToString(const Value& v);
[[nodiscard]] keel::String propStr(
    const gfx::GraphicsScene& scene,
    gfx::NodeId id,
    keel::StringRef prop,
    keel::Allocator* mr
);
[[nodiscard]] keel::String propDisplayText(
    const gfx::GraphicsScene& scene,
    gfx::NodeId id,
    keel::StringRef prop,
    keel::Allocator* mr
);
[[nodiscard]] keel::f64 propScalar(
    const gfx::GraphicsScene& scene,
    gfx::NodeId id,
    keel::StringRef prop,
    keel::Allocator* mr,
    keel::f64 fallback = keel::Limits<keel::f64>::quiet_nan()
);
[[nodiscard]] keel::Array<keel::String> extractStringList(const Value& v);
[[nodiscard]] WireLineStyle parseWireLineStyle(keel::StringRef ls) noexcept;
void parseColorProp(
    const gfx::GraphicsScene& scene,
    gfx::NodeId id,
    keel::StringRef prop,
    keel::Allocator* mr,
    WireRgb& out_rgb,
    WireColorMode& out_mode
);
void buildColormapLut256(
    const gfx::GraphicsScene& scene,
    gfx::NodeId ax_id,
    gfx::NodeId fig_id,
    keel::Allocator* mr,
    keel::Array<WireRgb>& out_lut,
    keel::String& out_name
);
[[nodiscard]] bool checkNonDecreasingX(const FastVecReader& xr, keel::usize n) noexcept;
[[nodiscard]] keel::usize lowerBoundX(const FastVecReader& xr, keel::usize n, keel::f64 target) noexcept;
[[nodiscard]] keel::usize upperBoundX(const FastVecReader& xr, keel::usize n, keel::f64 target) noexcept;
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
);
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
);
void computeBoxSummaries(
    const Value& x_val,
    const Value& y_val,
    keel::Array<WireBoxSummary>& out_boxes
);
void extractGrid2DDownsampled(
    const Value& x_val,
    const Value& y_val,
    const Value& z_val,
    const Value& c_val,
    keel::usize max_dim,
    WireSeriesData& dst
);
[[nodiscard]] const WireAxesViewOverride* findAxesOverride(
    const FigureViewRequest& req,
    keel::i32 axes_node_id
) noexcept;
[[nodiscard]] keel::String makeFigureDisplayTitle(
    keel::i32 fig_number,
    bool number_title,
    keel::StringRef name
);
[[nodiscard]] keel::u32 countFigureAxes(const gfx::GraphicsScene& scene, gfx::NodeId fig_id) noexcept;
void projectHeatmapAxes(
    const gfx::GraphicsScene& scene,
    gfx::NodeId hm_id,
    gfx::NodeId fig_id,
    keel::Allocator* mr,
    WireAxesData& ax
);
bool projectAxesChildSeries(
    const gfx::GraphicsScene& scene,
    gfx::NodeId cid,
    gfx::ClassId ch_cls,
    keel::u32 plot_w_px,
    bool& auto_clim_set,
    keel::Allocator* mr,
    WireAxesData& dst,
    WireSeriesData& ds
);
void projectStandardAxes(
    const gfx::GraphicsScene& scene,
    gfx::NodeId ax_id,
    gfx::NodeId fig_id,
    const FigureViewRequest& req,
    keel::Allocator* mr,
    WireAxesData& dst
);

} // namespace numkit::ide::worker_detail
