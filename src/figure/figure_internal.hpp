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
    keel::String& out_name,
    bool& out_reversed
);
[[nodiscard]] bool detectBuiltinColormap(
    keel::ArrayRef<WireRgb> lut256,
    keel::String& out_name,
    bool& out_reversed
);

struct FigureUiMeta {
    keel::u8 canvas_theme = 0u;
    bool ide_is_dark = false;
    keel::u8 series_palette = 0u;
    bool has_custom_series_palette = false;
};

struct AxesUiMeta {
    bool has_3d_content = false;
    bool has_aspect_preset = false;
    keel::u8 aspect_preset = 0u;
    bool has_colormap_meta = false;
    keel::String colormap_name{};
    bool colormap_reversed = false;
    bool heatmap_title_vis = true;
    bool heatmap_xlabel_vis = true;
    bool heatmap_ylabel_vis = true;
    keel::String heatmap_title_saved{};
    keel::String heatmap_xlabel_saved{};
    keel::String heatmap_ylabel_saved{};

    [[nodiscard]] AxesUiMeta clone() const {
        AxesUiMeta out;
        out.has_3d_content = has_3d_content;
        out.has_aspect_preset = has_aspect_preset;
        out.aspect_preset = aspect_preset;
        out.has_colormap_meta = has_colormap_meta;
        out.colormap_name = colormap_name.clone();
        out.colormap_reversed = colormap_reversed;
        out.heatmap_title_vis = heatmap_title_vis;
        out.heatmap_xlabel_vis = heatmap_xlabel_vis;
        out.heatmap_ylabel_vis = heatmap_ylabel_vis;
        out.heatmap_title_saved = heatmap_title_saved.clone();
        out.heatmap_xlabel_saved = heatmap_xlabel_saved.clone();
        out.heatmap_ylabel_saved = heatmap_ylabel_saved.clone();
        return out;
    }
};

[[nodiscard]] FigureUiMeta queryFigureUiMeta(const gfx::GraphicsScene& scene, gfx::NodeId fig_id);
[[nodiscard]] AxesUiMeta queryAxesUiMeta(const gfx::GraphicsScene& scene, gfx::NodeId ax_id);
void recordAxesHas3DContent(const gfx::GraphicsScene& scene, gfx::NodeId ax_id, bool has_3d);
void resetFigureUiMeta(const gfx::GraphicsScene& scene, gfx::NodeId fig_id);
[[nodiscard]] keel::u64 uiPatchGeneration(const gfx::GraphicsScene& scene) noexcept;
void bumpUiPatchGeneration(const gfx::GraphicsScene& scene) noexcept;
void reconcileFigureStylesAfterEngineMutation(const gfx::GraphicsScene& scene, keel::Allocator* mr);

[[nodiscard]] keel::i32 extractSeriesIndex1Based(
    const gfx::GraphicsScene& scene,
    gfx::NodeId cid,
    keel::Allocator* mr
) noexcept;
[[nodiscard]] bool isAutoCycledSeries(
    const gfx::GraphicsScene& scene,
    gfx::NodeId ax_id,
    gfx::NodeId cid,
    keel::i32 series_idx_1based,
    keel::Allocator* mr
);
[[nodiscard]] bool checkSeriesColorMatchesOrder(
    const gfx::GraphicsScene& scene,
    gfx::NodeId cid,
    gfx::ClassId ch_cls,
    const keel::ArrayRef<WireRgb> order_rgb,
    keel::i32 series_idx_1based,
    keel::Allocator* mr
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
    bool& out_decimated,
    bool x_log = false
);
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
    WireSeriesData& dst,
    bool x_log = false,
    bool y_log = false,
    bool clip_to_viewport = false,
    keel::f64 x_lo = 1.0,
    keel::f64 x_hi = 0.0,
    keel::f64 y_lo = 1.0,
    keel::f64 y_hi = 0.0,
    const gfx::GraphicsScene* cache_scene = nullptr,
    gfx::NodeId cache_node_id = gfx::kInvalidNodeId
);
void pruneGrid2DCacheForScene(const gfx::GraphicsScene& scene) noexcept;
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
bool tryProjectWire3dOrGroupChild(
    const gfx::GraphicsScene& scene,
    gfx::NodeId cid,
    keel::u32 plot_w_px,
    bool& auto_clim_set,
    keel::Allocator* mr,
    WireAxesData& dst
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
[[nodiscard]] keel::u32 countUiContainerAxes(const gfx::GraphicsScene& scene, gfx::NodeId container_id) noexcept;
void projectUiFigureSubtree(const Engine& engine, const gfx::GraphicsScene& scene, gfx::NodeId fig_id, const FigureViewRequest& req, keel::Allocator* mr, FigureViewResponse& resp);

} // namespace numkit::ide::worker_detail
