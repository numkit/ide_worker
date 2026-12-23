#pragma once

#include "figure/figure_internal.hpp"
#include "figure/figure_service.hpp"

#include <keel/array.h>
#include <keel/core.h>
#include <keel/string.h>
#include <numkit/graphics/graphics_scene.hpp>
#include <numkit/value/value.hpp>

namespace numkit::ide::worker_detail {

struct FigureBaselineSnapshot {
    bool valid = false;
    bool has_explicit_bg_color = false;
    Value bg_color_val{};
    bool has_default_axes_color_order = false;
    Value default_axes_color_order{};
    bool has_default_polar_color_order = false;
    Value default_polar_color_order{};
    bool super_title_visible = true;
};

struct FigureRegEntry {
    const gfx::GraphicsScene* scene = nullptr;
    gfx::NodeId fig_id = gfx::kInvalidNodeId;
    keel::u64 last_ui_fig_version = 0u;
    FigureUiMeta ui{};
    FigureBaselineSnapshot baseline{};
};

struct AxesBaselineSnapshot {
    bool valid = false;
    bool visible = true;
    bool box_on = true;
    bool x_grid = false;
    bool y_grid = false;
    bool z_grid = false;
    bool x_minor_grid = false;
    bool y_minor_grid = false;
    bool z_minor_grid = false;
    keel::String grid_line_style{};
    keel::String minor_grid_line_style{};
    keel::f64 grid_alpha = 0.15;
    keel::String x_scale{};
    keel::String y_scale{};
    keel::String y2_scale{};
    keel::String z_scale{};
    keel::String x_dir{};
    keel::String y_dir{};
    keel::String z_dir{};
    keel::String theta_dir{};
    keel::String theta_zero_loc{};
    keel::String r_dir{};
    keel::String dar_mode{};
    Value dar{};
    keel::String pba_mode{};
    Value pba{};
    keel::String x_limit_method{};
    keel::String y_limit_method{};
    keel::String z_limit_method{};
    keel::u8 aspect_preset = 0u;
    keel::String xlim_mode{};
    keel::String ylim_mode{};
    keel::String y2lim_mode{};
    keel::String zlim_mode{};
    keel::String rlim_mode{};
    Value xlim{};
    Value ylim{};
    Value y2lim{};
    Value zlim{};
    Value rlim{};
    keel::String clim_mode{};
    Value clim{};
    Value view{};
    bool has_3d_content = false;
    bool title_vis = true;
    bool xlabel_vis = true;
    bool ylabel_vis = true;
    bool y2label_vis = true;
    bool zlabel_vis = true;
    bool cell_label_vis = true;
    keel::String hm_title{};
    keel::String hm_xlabel{};
    keel::String hm_ylabel{};
    bool had_legend = false;
    bool legend_vis = false;
    bool legend_box = true;
    keel::String legend_loc{};
    bool had_colorbar = false;
    bool colorbar_vis = false;
    keel::String colorbar_loc{};
    bool has_explicit_axes_cmap = false;
    Value axes_cmap{};
    Value fig_cmap{};
    keel::String colormap_name{};
    bool colormap_reversed = false;
    bool has_explicit_color_order = false;
    Value color_order{};
    struct SavedProp {
        keel::String name{};
        Value val{};
    };
    struct SeriesColorBaseline {
        gfx::NodeId node_id = gfx::kInvalidNodeId;
        keel::Array<SavedProp> props{};
    };
    keel::Array<SeriesColorBaseline> series_colors{};
};

struct UiGenEntry {
    const gfx::GraphicsScene* scene = nullptr;
    keel::u64 gen = 0u;
    keel::u64 last_ui_scene_gen = 0u;
    bool has_ui_scene_gen = false;
};

struct AxesRegEntry {
    const gfx::GraphicsScene* scene = nullptr;
    gfx::NodeId fig_id = gfx::kInvalidNodeId;
    gfx::NodeId ax_id = gfx::kInvalidNodeId;
    keel::u64 last_ui_ax_version = 0u;
    keel::Array<gfx::NodeId> last_ui_data_children{};
    Value last_ui_xlim{};
    Value last_ui_ylim{};
    Value last_ui_y2lim{};
    Value last_ui_zlim{};
    Value last_ui_rlim{};
    Value last_ui_clim{};
    AxesUiMeta ui{};
    AxesBaselineSnapshot baseline{};
};

keel::Array<UiGenEntry>& uiGenReg();
UiGenEntry& getOrCreateUiGenEntry(const gfx::GraphicsScene& scene);
keel::Array<FigureRegEntry>& figureReg();
keel::Array<AxesRegEntry>& axesReg();
void pruneStaleEntries(const gfx::GraphicsScene& scene);
FigureRegEntry* findFigureEntry(const gfx::GraphicsScene& scene, gfx::NodeId fig_id) noexcept;
FigureRegEntry& getOrCreateFigureEntry(const gfx::GraphicsScene& scene, gfx::NodeId fig_id);
AxesRegEntry* findAxesEntry(const gfx::GraphicsScene& scene, gfx::NodeId ax_id) noexcept;
AxesRegEntry& getOrCreateAxesEntry(const gfx::GraphicsScene& scene, gfx::NodeId fig_id, gfx::NodeId ax_id);

keel::i32 chanDiff(keel::u8 a, keel::u8 b) noexcept;
const WireRgb* seriesPaletteData(keel::u8 pal, bool dark_surface) noexcept;
bool isDarkFigureColor(const gfx::GraphicsScene& scene, gfx::NodeId fig_id, keel::Allocator* mr);
Value makeRgbRow(keel::f64 r, keel::f64 g, keel::f64 b, keel::Allocator* mr);
Value makePaletteColorOrder(keel::u8 pal, bool dark_surface, keel::Allocator* mr);
keel::Array<WireRgb> extractColorOrderRgb(const Value& co, keel::Allocator* mr);
Value buildColormapValue256(keel::StringRef name, bool reversed, keel::Allocator* mr);
keel::StringRef seriesColorPropForClass(gfx::ClassId cls) noexcept;
bool isPaletteEligibleClass(gfx::ClassId cls) noexcept;
void applyPaletteOverrideToAxes(gfx::GraphicsScene& scene, gfx::NodeId ax_id, const Value& new_order, keel::Allocator* mr);
void recolorAutoSeriesToCurrentOrder(gfx::GraphicsScene& scene, gfx::NodeId ax_id, keel::ArrayRef<WireRgb> prev_order_rgb, keel::ArrayRef<AxesBaselineSnapshot::SeriesColorBaseline> skip_restored, keel::Allocator* mr);
void restoreSeriesColorsBaseline(gfx::GraphicsScene& scene, const AxesBaselineSnapshot& b, keel::Allocator* mr);
void captureSeriesColorBaselineForNode(const gfx::GraphicsScene& scene, gfx::NodeId cid, keel::Allocator* mr, keel::Array<AxesBaselineSnapshot::SeriesColorBaseline>& out_list);
void collectAxesDataChildren(const gfx::GraphicsScene& scene, gfx::NodeId ax_id, keel::Array<gfx::NodeId>& out);
void stampFigureUiState(const gfx::GraphicsScene& scene, FigureRegEntry& fe) noexcept;
bool sameLimitPair(const Value& a, const Value& b, keel::Allocator* mr);
void syncLinkedAutoLimitsAfterReset(
    gfx::GraphicsScene& scene,
    gfx::NodeId fig_id,
    gfx::NodeId ax_id,
    bool reset_x,
    bool reset_y,
    keel::Allocator* mr
);
void stampAxesUiState(const gfx::GraphicsScene& scene, AxesRegEntry& ae, keel::Allocator* mr);
void refreshAxesBaselineLimitsAndDecorations(const gfx::GraphicsScene& scene, AxesRegEntry& ae, keel::Allocator* mr);
void captureFigureBaselineIfNeeded(const gfx::GraphicsScene& scene, gfx::NodeId fig_id, keel::Allocator* mr);
void captureAxesBaselineIfNeeded(const gfx::GraphicsScene& scene, gfx::NodeId fig_id, gfx::NodeId ax_id, keel::Allocator* mr);
void collectFigureTargetAxes(const gfx::GraphicsScene& scene, gfx::NodeId fig_id, gfx::NodeId requested_ax_id, keel::Array<gfx::NodeId>& out);
void setSuperTitleVisible(gfx::GraphicsScene& scene, gfx::NodeId fig_id, bool vis, keel::Allocator* mr);
keel::StringRef lineStyleCode(keel::u8 u8_style) noexcept;
void resetSingleAxesToBaseline(gfx::GraphicsScene& scene, gfx::NodeId fig_id, gfx::NodeId ax_id, keel::u8 cat, bool is_fig_scope, keel::Allocator* mr, keel::u8 axis_mask = 0x3Fu);
void applyFigureStylePatch(gfx::GraphicsScene& scene, const FigureInteractRequest& req, keel::Allocator* mr, FigureInteractResponse& resp);

} // namespace numkit::ide::worker_detail
