#include "figure/figure_style_internal.hpp"

#include <keel/algo.h>
#include <keel/arena.h>
#include <keel/array.h>
#include <keel/core.h>
#include <keel/format.h>
#include <keel/fs.h>
#include <keel/imagefile.h>
#include <keel/math.h>
#include <keel/memory.h>
#include <keel/string.h>

#include <numkit/graphics/figure_render.hpp>
#include <numkit/graphics/figure_render_state.hpp>
#include <numkit/value/cell_ops.hpp>
#include <numkit/value/coercions.hpp>
#include <numkit/value/string_ops.hpp>
#include <numkit/value/subscripts.hpp>

namespace numkit::ide::worker_detail {

void applyFigureStylePatch(
    gfx::GraphicsScene& scene,
    const FigureInteractRequest& req,
    keel::Allocator* mr,
    FigureInteractResponse& resp
) {
    auto makePair = [&](keel::f64 a, keel::f64 b) -> Value {
        Value v = Value::matrix(1u, 2u, ValueType::DOUBLE, mr);
        v.dataMut<keel::f64>()[0u] = a;
        v.dataMut<keel::f64>()[1u] = b;
        return v;
    };
gfx::NodeId fig_id = req.fig_node_id;
if (fig_id == gfx::kInvalidNodeId || !scene.hasNode(fig_id)) {
    if (req.axes_node_id >= 0 && scene.hasNode(req.axes_node_id)) {
        fig_id = scene.containingFigure(req.axes_node_id);
    } else {
        fig_id = scene.currentFigureId();
    }
}
if (!scene.hasNode(fig_id)) {
    resp.ok = false;
    resp.error_msg = keel::String::from("Figure not found");
    return;
}

captureFigureBaselineIfNeeded(scene, fig_id, mr);
keel::Array<gfx::NodeId> targets;
collectFigureTargetAxes(scene, fig_id, req.axes_node_id, targets);
for (keel::usize ti = 0u; ti < targets.size(); ++ti) {
    captureAxesBaselineIfNeeded(scene, fig_id, targets[ti], mr);
}

const keel::u8 op = req.patch_op;
const keel::u8 mask = req.patch_axis_mask;
auto makeTriple = [&](keel::f64 a, keel::f64 b, keel::f64 c) -> Value {
    Value v = Value::matrix(1u, 3u, ValueType::DOUBLE, mr);
    v.dataMut<keel::f64>()[0u] = a;
    v.dataMut<keel::f64>()[1u] = b;
    v.dataMut<keel::f64>()[2u] = c;
    return v;
};


switch (op) {
case 0u: { // ResetCategory
    const keel::u8 cat = req.patch_u8;
    FigureRegEntry& fe = getOrCreateFigureEntry(scene, fig_id);
    if (cat == 0u || cat == 6u) { // All / Theme
        const bool was_custom_palette = fe.ui.has_custom_series_palette;
        keel::Array<WireRgb> prev_palette_rgb;
        if (was_custom_palette) {
            const bool prev_dark = isDarkFigureColor(scene, fig_id, mr);
            const WireRgb* prow = seriesPaletteData(fe.ui.series_palette, prev_dark);
            prev_palette_rgb.reserve(7u);
            for (keel::usize r = 0u; r < 7u; ++r) {
                prev_palette_rgb.push_back(prow[r]);
            }
        }
        if (!fe.baseline.bg_color_val.isEmpty() && scene.hasProperty(fig_id, "Color")) {
            scene.setProperty(fig_id, "Color", fe.baseline.bg_color_val, mr);
        }
        if (fe.baseline.has_default_axes_color_order && !fe.baseline.default_axes_color_order.isEmpty()) {
            scene.setProperty(fig_id, "DefaultAxesColorOrder", fe.baseline.default_axes_color_order, mr);
        } else {
            scene.setProperty(fig_id, "DefaultAxesColorOrder", Value::fromString("remove", mr), mr);
        }
        if (fe.baseline.has_default_polar_color_order && !fe.baseline.default_polar_color_order.isEmpty()) {
            scene.setProperty(fig_id, "DefaultPolarAxesColorOrder", fe.baseline.default_polar_color_order, mr);
        } else {
            scene.setProperty(fig_id, "DefaultPolarAxesColorOrder", Value::fromString("remove", mr), mr);
        }
        fe.ui.canvas_theme = 0u;
        fe.ui.series_palette = 0u;
        fe.ui.has_custom_series_palette = false;
        stampFigureUiState(scene, fe);
        const Value def_ax_co = scene.getProperty(fig_id, "DefaultAxesColorOrder", mr);
        const Value def_pax_co = scene.getProperty(fig_id, "DefaultPolarAxesColorOrder", mr);
        keel::Array<gfx::NodeId> all_ax;
        collectFigureTargetAxes(scene, fig_id, -1, all_ax);
        for (keel::usize i = 0u; i < all_ax.size(); ++i) {
            captureAxesBaselineIfNeeded(scene, fig_id, all_ax[i], mr);
            const auto& ab = getOrCreateAxesEntry(scene, fig_id, all_ax[i]).baseline;
            if (scene.hasProperty(all_ax[i], "ColorOrder")) {
                if (ab.has_explicit_color_order && !ab.color_order.isEmpty()) {
                    scene.setProperty(all_ax[i], "ColorOrder", ab.color_order, mr);
                } else {
                    const Value& fallback_co = (scene.classOf(all_ax[i]) == gfx::ClassId::PolarAxes) ? def_pax_co : def_ax_co;
                    if (!fallback_co.isEmpty()) {
                        scene.setProperty(all_ax[i], "ColorOrder", fallback_co, mr);
                    }
                }
            }
            restoreSeriesColorsBaseline(scene, ab, mr);
            if (was_custom_palette) {
                recolorAutoSeriesToCurrentOrder(scene, all_ax[i], prev_palette_rgb.as_ref(), ab.series_colors.as_ref(), mr);
            }
        }
    }
    if (cat == 0u || cat == 5u) { // All / Decoration
        setSuperTitleVisible(scene, fig_id, fe.baseline.super_title_visible, mr);
    }
    for (keel::usize i = 0u; i < targets.size(); ++i) {
        resetSingleAxesToBaseline(scene, fig_id, targets[i], cat, req.axes_node_id < 0, mr, mask);
    }
    break;
}
case 1u: { // FitAxes
    for (keel::usize i = 0u; i < targets.size(); ++i) {
        const gfx::NodeId ax_id = targets[i];
        const gfx::ClassId cls = scene.classOf(ax_id);
        if (cls == gfx::ClassId::PolarAxes) {
            if ((mask & (1u << 4)) != 0u) {
                scene.setProperty(ax_id, "RLimMode", Value::fromString("auto", mr), mr);
                scene.recomputeAxesAutoLimits(ax_id, mr);
            }
        } else if (cls == gfx::ClassId::Axes) {
            if ((mask & (1u << 0)) != 0u) {
                scene.setProperty(ax_id, "XLimitMethod", Value::fromString("tight", mr), mr);
                scene.setProperty(ax_id, "XLimMode", Value::fromString("auto", mr), mr);
            }
            if ((mask & (1u << 1)) != 0u) {
                scene.setProperty(ax_id, "YLimitMethod", Value::fromString("tight", mr), mr);
                if (const gfx::NodeId yl = scene.rulerId(ax_id, 'y'); yl != gfx::kInvalidNodeId) {
                    scene.setProperty(yl, "LimitsMode", Value::fromString("auto", mr), mr);
                } else {
                    scene.setProperty(ax_id, "YLimMode", Value::fromString("auto", mr), mr);
                }
            }
            if ((mask & (1u << 2)) != 0u) {
                if (const gfx::NodeId yr = scene.rulerId(ax_id, 'Y'); yr != gfx::kInvalidNodeId) {
                    scene.setProperty(yr, "LimitsMode", Value::fromString("auto", mr), mr);
                }
            }
            if ((mask & (1u << 3)) != 0u) {
                scene.setProperty(ax_id, "ZLimitMethod", Value::fromString("tight", mr), mr);
                scene.setProperty(ax_id, "ZLimMode", Value::fromString("auto", mr), mr);
            }
            scene.recomputeAxesAutoLimits(ax_id, mr);
            worker_detail::syncLinkedAutoLimitsAfterReset(scene, fig_id, ax_id, (mask & (1u << 0)) != 0u, (mask & (1u << 1)) != 0u, mr);
        }
    }
    break;
}
case 2u: { // SetView3D
    const keel::f64 el = keel::clamp(req.patch_f64_b, -90.0, 90.0);
    for (keel::usize i = 0u; i < targets.size(); ++i) {
        const gfx::NodeId ax_id = targets[i];
        if (scene.classOf(ax_id) == gfx::ClassId::Axes && scene.hasProperty(ax_id, "View")) {
            scene.setProperty(ax_id, "View", makePair(req.patch_f64_a, el), mr);
        }
    }
    break;
}
case 3u: { // SetAxesVisible
    const Value vv = Value::fromString(req.flag_a ? "on" : "off", mr);
    for (keel::usize i = 0u; i < targets.size(); ++i) {
        if (scene.hasProperty(targets[i], "Visible")) {
            scene.setProperty(targets[i], "Visible", vv, mr);
        }
    }
    break;
}
case 4u: { // SetBoxOn
    const Value vv = Value::fromString(req.flag_a ? "on" : "off", mr);
    for (keel::usize i = 0u; i < targets.size(); ++i) {
        if (scene.classOf(targets[i]) == gfx::ClassId::Axes) {
            scene.setProperty(targets[i], "Box", vv, mr);
        }
    }
    break;
}
case 5u: { // SetAxisReverse
    const Value vv = Value::fromString(req.flag_a ? "reverse" : "normal", mr);
    for (keel::usize i = 0u; i < targets.size(); ++i) {
        const gfx::NodeId ax_id = targets[i];
        const gfx::ClassId cls = scene.classOf(ax_id);
        if (cls == gfx::ClassId::PolarAxes) {
            if ((mask & ((1u << 1) | (1u << 4))) != 0u) {
                scene.setProperty(ax_id, "RDir", vv, mr);
            }
        } else if (cls == gfx::ClassId::Axes) {
            if ((mask & (1u << 0)) != 0u) scene.setProperty(ax_id, "XDir", vv, mr);
            if ((mask & (1u << 1)) != 0u) scene.setProperty(ax_id, "YDir", vv, mr);
            if ((mask & (1u << 3)) != 0u) scene.setProperty(ax_id, "ZDir", vv, mr);
        }
    }
    break;
}
case 6u: { // SetAxisLog
    const Value sv = Value::fromString(req.flag_a ? "log" : "linear", mr);
    const Value av = Value::fromString("auto", mr);
    for (keel::usize i = 0u; i < targets.size(); ++i) {
        const gfx::NodeId ax_id = targets[i];
        if (scene.classOf(ax_id) != gfx::ClassId::Axes) continue;
        if ((mask & (1u << 0)) != 0u) {
            scene.setProperty(ax_id, "XScale", sv, mr);
            scene.setProperty(ax_id, "XLimMode", av, mr);
        }
        if ((mask & (1u << 1)) != 0u) {
            if (const gfx::NodeId yl = scene.rulerId(ax_id, 'y'); yl != gfx::kInvalidNodeId) {
                scene.setProperty(yl, "Scale", sv, mr);
                scene.setProperty(yl, "LimitsMode", av, mr);
            } else {
                scene.setProperty(ax_id, "YScale", sv, mr);
                scene.setProperty(ax_id, "YLimMode", av, mr);
            }
        }
        if ((mask & (1u << 2)) != 0u) {
            if (const gfx::NodeId yr = scene.rulerId(ax_id, 'Y'); yr != gfx::kInvalidNodeId) {
                scene.setProperty(yr, "Scale", sv, mr);
                scene.setProperty(yr, "LimitsMode", av, mr);
            }
        }
        if ((mask & (1u << 3)) != 0u) {
            scene.setProperty(ax_id, "ZScale", sv, mr);
            scene.setProperty(ax_id, "ZLimMode", av, mr);
        }
        scene.recomputeAxesAutoLimits(ax_id, mr);
    }
    break;
}
case 7u: { // SetAspectPreset
    const keel::u8 p = req.patch_u8;
    const bool is_tight = (p == 3u || p == 4u);
    const Value lm = Value::fromString(is_tight ? "tight" : "tickaligned", mr);
    for (keel::usize i = 0u; i < targets.size(); ++i) {
        const gfx::NodeId ax_id = targets[i];
        AxesRegEntry& ae = getOrCreateAxesEntry(scene, fig_id, ax_id);
        ae.ui.has_aspect_preset = true;
        ae.ui.aspect_preset = p;
        if (scene.classOf(ax_id) != gfx::ClassId::Axes) continue;
        scene.setProperty(ax_id, "DataAspectRatioMode", Value::fromString("auto", mr), mr);
        scene.setProperty(ax_id, "PlotBoxAspectRatioMode", Value::fromString("auto", mr), mr);
        if (p == 1u || p == 4u) {
            scene.setProperty(ax_id, "DataAspectRatio", makeTriple(1.0, 1.0, 1.0), mr);
            scene.setProperty(ax_id, "DataAspectRatioMode", Value::fromString("manual", mr), mr);
        } else if (p == 2u) {
            scene.setProperty(ax_id, "PlotBoxAspectRatio", makeTriple(1.0, 1.0, 1.0), mr);
            scene.setProperty(ax_id, "PlotBoxAspectRatioMode", Value::fromString("manual", mr), mr);
        }
        scene.setProperty(ax_id, "XLimitMethod", lm, mr);
        scene.setProperty(ax_id, "YLimitMethod", lm, mr);
        scene.setProperty(ax_id, "ZLimitMethod", lm, mr);
        scene.setProperty(ax_id, "XLimMode", Value::fromString("auto", mr), mr);
        scene.setProperty(ax_id, "YLimMode", Value::fromString("auto", mr), mr);
        scene.recomputeAxesAutoLimits(ax_id, mr);
    }
    break;
}
case 8u: { // SetPolarClockwise
    const Value vv = Value::fromString(req.flag_a ? "clockwise" : "counterclockwise", mr);
    for (keel::usize i = 0u; i < targets.size(); ++i) {
        if (scene.classOf(targets[i]) == gfx::ClassId::PolarAxes) {
            scene.setProperty(targets[i], "ThetaDir", vv, mr);
        }
    }
    break;
}
case 9u: { // SetPolarZeroLoc
    if (!req.str_param.empty()) {
        const Value vv = Value::fromString(req.str_param, mr);
        for (keel::usize i = 0u; i < targets.size(); ++i) {
            if (scene.classOf(targets[i]) == gfx::ClassId::PolarAxes) {
                scene.setProperty(targets[i], "ThetaZeroLocation", vv, mr);
            }
        }
    }
    break;
}
case 10u: { // SetGridMajor
    const Value vv = Value::fromString(req.flag_a ? "on" : "off", mr);
    for (keel::usize i = 0u; i < targets.size(); ++i) {
        const gfx::NodeId ax_id = targets[i];
        const gfx::ClassId cls = scene.classOf(ax_id);
        if (cls == gfx::ClassId::HeatmapChart) {
            scene.setProperty(ax_id, "GridVisible", vv, mr);
        } else if (cls == gfx::ClassId::PolarAxes) {
            if ((mask & ((1u << 0) | (1u << 5))) != 0u) scene.setProperty(ax_id, "ThetaGrid", vv, mr);
            if ((mask & ((1u << 1) | (1u << 4))) != 0u) scene.setProperty(ax_id, "RGrid", vv, mr);
        } else if (cls == gfx::ClassId::Axes) {
            if ((mask & (1u << 0)) != 0u) scene.setProperty(ax_id, "XGrid", vv, mr);
            if ((mask & (1u << 1)) != 0u) scene.setProperty(ax_id, "YGrid", vv, mr);
            if ((mask & (1u << 3)) != 0u) scene.setProperty(ax_id, "ZGrid", vv, mr);
        }
    }
    break;
}
case 11u: { // SetGridMinor
    const Value vv = Value::fromString(req.flag_a ? "on" : "off", mr);
    for (keel::usize i = 0u; i < targets.size(); ++i) {
        const gfx::NodeId ax_id = targets[i];
        const gfx::ClassId cls = scene.classOf(ax_id);
        if (cls == gfx::ClassId::PolarAxes) {
            if ((mask & ((1u << 0) | (1u << 5))) != 0u) scene.setProperty(ax_id, "ThetaMinorGrid", vv, mr);
            if ((mask & ((1u << 1) | (1u << 4))) != 0u) scene.setProperty(ax_id, "RMinorGrid", vv, mr);
        } else if (cls == gfx::ClassId::Axes) {
            if ((mask & (1u << 0)) != 0u) scene.setProperty(ax_id, "XMinorGrid", vv, mr);
            if ((mask & (1u << 1)) != 0u) scene.setProperty(ax_id, "YMinorGrid", vv, mr);
            if ((mask & (1u << 3)) != 0u) scene.setProperty(ax_id, "ZMinorGrid", vv, mr);
        }
    }
    break;
}
case 12u: { // SetGridStyle
    const Value sv = Value::fromString(lineStyleCode(req.patch_u8), mr);
    for (keel::usize i = 0u; i < targets.size(); ++i) {
        if (scene.hasProperty(targets[i], "GridLineStyle")) {
            scene.setProperty(targets[i], "GridLineStyle", sv, mr);
        }
    }
    break;
}
case 13u: { // SetGridAlpha
    const keel::f64 a = keel::clamp(req.patch_f64_a, 0.04, 0.65);
    const Value av = Value::scalar(a, mr);
    for (keel::usize i = 0u; i < targets.size(); ++i) {
        if (scene.hasProperty(targets[i], "GridAlpha")) {
            scene.setProperty(targets[i], "GridAlpha", av, mr);
        }
    }
    break;
}
case 14u: { // SetLabelVisible
    const keel::u8 slot = req.patch_u8;
    const Value vv = Value::fromString(req.flag_a ? "on" : "off", mr);
    if (slot == 0u) { // SuperTitle
        setSuperTitleVisible(scene, fig_id, req.flag_a, mr);
        break;
    }
    for (keel::usize i = 0u; i < targets.size(); ++i) {
        const gfx::NodeId ax_id = targets[i];
        if (scene.classOf(ax_id) == gfx::ClassId::HeatmapChart) {
            AxesRegEntry& ae = getOrCreateAxesEntry(scene, fig_id, ax_id);
            auto toggleHmProp = [&](keel::StringRef prop, bool& vis_flag, keel::String& saved) {
                if (!scene.hasProperty(ax_id, prop)) return;
                if (!req.flag_a) {
                    if (vis_flag) {
                        saved = propStr(scene, ax_id, prop, mr);
                    }
                    vis_flag = false;
                    scene.setProperty(ax_id, prop, Value::fromString("", mr), mr);
                } else {
                    vis_flag = true;
                    scene.setProperty(ax_id, prop, Value::fromString(saved, mr), mr);
                }
            };
            if (slot == 1u) toggleHmProp("Title", ae.ui.heatmap_title_vis, ae.ui.heatmap_title_saved);
            else if (slot == 2u) toggleHmProp("XLabel", ae.ui.heatmap_xlabel_vis, ae.ui.heatmap_xlabel_saved);
            else if (slot == 3u) toggleHmProp("YLabel", ae.ui.heatmap_ylabel_vis, ae.ui.heatmap_ylabel_saved);
            continue;
        }
        gfx::DecorationSlot ds = gfx::DecorationSlot::Title;
        if (slot == 1u) ds = gfx::DecorationSlot::Title;
        else if (slot == 2u) ds = gfx::DecorationSlot::XLabel;
        else if (slot == 3u) ds = gfx::DecorationSlot::YLabel;
        else if (slot == 4u) ds = gfx::DecorationSlot::YLabelRight;
        else if (slot == 5u) ds = gfx::DecorationSlot::ZLabel;
        else continue;
        if (const gfx::NodeId did = scene.decorationId(ax_id, ds); did != gfx::kInvalidNodeId) {
            scene.setProperty(did, "Visible", vv, mr);
        }
    }
    break;
}
case 15u: { // SetLegendVisible
    const Value vv = Value::fromString(req.flag_a ? "on" : "off", mr);
    for (keel::usize i = 0u; i < targets.size(); ++i) {
        const gfx::NodeId ax_id = targets[i];
        if (scene.classOf(ax_id) == gfx::ClassId::HeatmapChart) continue;
        if (const gfx::NodeId lg = scene.decorationId(ax_id, gfx::DecorationSlot::Legend); lg != gfx::kInvalidNodeId) {
            scene.setProperty(lg, "Visible", vv, mr);
        } else if (req.flag_a) {
            keel::discard(scene.createOrUpdateLegend(ax_id, {}));
        }
    }
    break;
}
case 16u: { // SetLegendBox
    const Value vv = Value::fromString(req.flag_a ? "on" : "off", mr);
    for (keel::usize i = 0u; i < targets.size(); ++i) {
        if (const gfx::NodeId lg = scene.decorationId(targets[i], gfx::DecorationSlot::Legend); lg != gfx::kInvalidNodeId) {
            scene.setProperty(lg, "Box", vv, mr);
        }
    }
    break;
}
case 17u: { // SetLegendLocation
    if (!req.str_param.empty()) {
        const Value lv = Value::fromString(req.str_param, mr);
        for (keel::usize i = 0u; i < targets.size(); ++i) {
            const gfx::NodeId ax_id = targets[i];
            if (scene.classOf(ax_id) == gfx::ClassId::HeatmapChart) continue;
            gfx::NodeId lg = scene.decorationId(ax_id, gfx::DecorationSlot::Legend);
            if (lg == gfx::kInvalidNodeId) {
                lg = scene.createOrUpdateLegend(ax_id, {});
            }
            if (lg != gfx::kInvalidNodeId) {
                scene.setProperty(lg, "Location", lv, mr);
            }
        }
    }
    break;
}
case 18u: { // SetColorbarVisible
    const Value vv = Value::fromString(req.flag_a ? "on" : "off", mr);
    for (keel::usize i = 0u; i < targets.size(); ++i) {
        const gfx::NodeId ax_id = targets[i];
        if (scene.classOf(ax_id) == gfx::ClassId::HeatmapChart) {
            scene.setProperty(ax_id, "ColorbarVisible", vv, mr);
        } else if (const gfx::NodeId cb = scene.decorationId(ax_id, gfx::DecorationSlot::ColorBar); cb != gfx::kInvalidNodeId) {
            scene.setProperty(cb, "Visible", vv, mr);
        } else if (req.flag_a) {
            keel::discard(scene.createOrUpdateColorBar(ax_id));
        }
    }
    break;
}
case 19u: { // SetColorbarLocation
    if (!req.str_param.empty()) {
        const Value lv = Value::fromString(req.str_param, mr);
        for (keel::usize i = 0u; i < targets.size(); ++i) {
            const gfx::NodeId ax_id = targets[i];
            if (scene.classOf(ax_id) == gfx::ClassId::HeatmapChart) continue;
            gfx::NodeId cb = scene.decorationId(ax_id, gfx::DecorationSlot::ColorBar);
            if (cb == gfx::kInvalidNodeId) {
                cb = scene.createOrUpdateColorBar(ax_id);
            }
            if (cb != gfx::kInvalidNodeId) {
                scene.setProperty(cb, "Location", lv, mr);
            }
        }
    }
    break;
}
case 20u: { // SetCellLabelsVisible
    const Value vv = Value::fromString(req.flag_a ? "on" : "off", mr);
    for (keel::usize i = 0u; i < targets.size(); ++i) {
        if (scene.classOf(targets[i]) == gfx::ClassId::HeatmapChart) {
            scene.setProperty(targets[i], "CellLabelVisible", vv, mr);
        }
    }
    break;
}
case 21u: { // SetCanvasTheme
    FigureRegEntry& fe = getOrCreateFigureEntry(scene, fig_id);
    const keel::u8 theme = req.patch_u8;
    fe.ui.canvas_theme = theme;
    fe.ui.ide_is_dark = req.flag_b;
    if (scene.hasProperty(fig_id, "Color")) {
        if (theme == 0u) {
            if (!fe.baseline.bg_color_val.isEmpty()) {
                scene.setProperty(fig_id, "Color", fe.baseline.bg_color_val, mr);
            }
        } else if (theme == 1u) {
            scene.setProperty(fig_id, "Color", makeTriple(1.0, 1.0, 1.0), mr);
        } else if (theme == 2u) {
            scene.setProperty(fig_id, "Color", makeTriple(20.0 / 255.0, 24.0 / 255.0, 32.0 / 255.0), mr);
        } else if (theme == 3u) {
            if (req.flag_b) {
                scene.setProperty(fig_id, "Color", makeTriple(20.0 / 255.0, 24.0 / 255.0, 32.0 / 255.0), mr);
            } else {
                scene.setProperty(fig_id, "Color", makeTriple(1.0, 1.0, 1.0), mr);
            }
        }
    }
    if (fe.ui.has_custom_series_palette && fe.ui.series_palette >= 3u) {
        const bool dark_bg = isDarkFigureColor(scene, fig_id, mr);
        const Value new_co = makePaletteColorOrder(fe.ui.series_palette, dark_bg, mr);
        scene.setProperty(fig_id, "DefaultAxesColorOrder", new_co, mr);
        scene.setProperty(fig_id, "DefaultPolarAxesColorOrder", new_co, mr);
        keel::Array<gfx::NodeId> all_ax;
        collectFigureTargetAxes(scene, fig_id, -1, all_ax);
        for (keel::usize i = 0u; i < all_ax.size(); ++i) {
            captureAxesBaselineIfNeeded(scene, fig_id, all_ax[i], mr);
            applyPaletteOverrideToAxes(scene, all_ax[i], new_co, mr);
        }
    }
    stampFigureUiState(scene, fe);
    break;
}
case 22u: { // SetSeriesPalette
    FigureRegEntry& fe = getOrCreateFigureEntry(scene, fig_id);
    fe.ui.series_palette = req.patch_u8;
    fe.ui.has_custom_series_palette = true;
    const bool dark_bg = isDarkFigureColor(scene, fig_id, mr);
    const Value new_co = makePaletteColorOrder(req.patch_u8, dark_bg, mr);
    scene.setProperty(fig_id, "DefaultAxesColorOrder", new_co, mr);
    scene.setProperty(fig_id, "DefaultPolarAxesColorOrder", new_co, mr);
    keel::Array<gfx::NodeId> pal_targets;
    collectFigureTargetAxes(scene, fig_id, -1, pal_targets);
    for (keel::usize i = 0u; i < pal_targets.size(); ++i) {
        captureAxesBaselineIfNeeded(scene, fig_id, pal_targets[i], mr);
        applyPaletteOverrideToAxes(scene, pal_targets[i], new_co, mr);
    }
    stampFigureUiState(scene, fe);
    break;
}
case 23u: { // SetColormap
    if (!req.str_param.empty()) {
        for (keel::usize i = 0u; i < targets.size(); ++i) {
            const gfx::NodeId ax_id = targets[i];
            AxesRegEntry& ae = getOrCreateAxesEntry(scene, fig_id, ax_id);
            ae.ui.has_colormap_meta = true;
            ae.ui.colormap_name = req.str_param.clone();
            const Value cm = buildColormapValue256(req.str_param.as_ref(), ae.ui.colormap_reversed, mr);
            if (!cm.isEmpty() && scene.hasProperty(ax_id, "Colormap")) {
                scene.setProperty(ax_id, "Colormap", cm, mr);
            }
        }
        if (req.axes_node_id < 0 && scene.hasProperty(fig_id, "Colormap")) {
            bool rev = false;
            if (!targets.empty()) {
                rev = getOrCreateAxesEntry(scene, fig_id, targets[0u]).ui.colormap_reversed;
            }
            const Value cm = buildColormapValue256(req.str_param.as_ref(), rev, mr);
            if (!cm.isEmpty()) scene.setProperty(fig_id, "Colormap", cm, mr);
        }
    }
    break;
}
case 24u: { // SetColormapReversed
    for (keel::usize i = 0u; i < targets.size(); ++i) {
        const gfx::NodeId ax_id = targets[i];
        AxesRegEntry& ae = getOrCreateAxesEntry(scene, fig_id, ax_id);
        keel::String base_name = ae.ui.colormap_name.clone();
        if (base_name.empty()) {
            keel::Array<WireRgb> lut;
            bool cur_rev = false;
            buildColormapLut256(scene, ax_id, fig_id, mr, lut, base_name, cur_rev);
        }
        ae.ui.has_colormap_meta = true;
        ae.ui.colormap_name = base_name.clone();
        ae.ui.colormap_reversed = req.flag_a;
        const Value cm = buildColormapValue256(base_name.as_ref(), req.flag_a, mr);
        if (!cm.isEmpty() && scene.hasProperty(ax_id, "Colormap")) {
            scene.setProperty(ax_id, "Colormap", cm, mr);
        }
    }
    break;
}
case 25u: { // SetCLimAuto
    for (keel::usize i = 0u; i < targets.size(); ++i) {
        const gfx::NodeId ax_id = targets[i];
        if (scene.classOf(ax_id) == gfx::ClassId::HeatmapChart) {
            const Value cd = scene.hasProperty(ax_id, "ColorData") ? scene.getProperty(ax_id, "ColorData", mr) : Value();
            if (cd.isNumeric() && !cd.isEmpty()) {
                keel::ArenaTemp scratch = keel::get_scratch(mr);
                const auto cdv = coerce::viewDouble(cd, scratch);
                keel::f64 lo = keel::Limits<keel::f64>::infinity();
                keel::f64 hi = -keel::Limits<keel::f64>::infinity();
                for (keel::usize k = 0u; k < cdv.size(); ++k) {
                    if (keel::is_finite(cdv[k])) {
                        lo = keel::min(lo, cdv[k]);
                        hi = keel::max(hi, cdv[k]);
                    }
                }
                if (keel::is_finite(lo) && keel::is_finite(hi)) {
                    if (!(hi > lo)) hi = lo + 1.0;
                    scene.setProperty(ax_id, "ColorLimits", makePair(lo, hi), mr);
                }
            }
        } else if (scene.hasProperty(ax_id, "CLimMode")) {
            scene.setProperty(ax_id, "CLimMode", Value::fromString("auto", mr), mr);
            scene.recomputeAxesAutoLimits(ax_id, mr);
        }
    }
    break;
}
case 26u: { // FitCLim
    auto accValues = [&](const Value& val, keel::f64& lo, keel::f64& hi, bool& found) {
        if (!val.isNumeric() || val.isEmpty()) return;
        keel::ArenaTemp scratch = keel::get_scratch(mr);
        const auto dv = coerce::viewDouble(val, scratch);
        for (keel::usize k = 0u; k < dv.size(); ++k) {
            if (keel::is_finite(dv[k])) {
                lo = keel::min(lo, dv[k]);
                hi = keel::max(hi, dv[k]);
                found = true;
            }
        }
    };
    for (keel::usize i = 0u; i < targets.size(); ++i) {
        const gfx::NodeId ax_id = targets[i];
        keel::f64 lo = keel::Limits<keel::f64>::infinity();
        keel::f64 hi = -keel::Limits<keel::f64>::infinity();
        bool found = false;
        if (scene.classOf(ax_id) == gfx::ClassId::HeatmapChart) {
            const Value cd = scene.hasProperty(ax_id, "ColorData") ? scene.getProperty(ax_id, "ColorData", mr) : Value();
            accValues(cd, lo, hi, found);
            if (found) {
                if (!(hi > lo)) hi = lo + 1.0;
                scene.setProperty(ax_id, "ColorLimits", makePair(lo, hi), mr);
            }
        } else {
            const keel::ArrayRef<gfx::NodeId> ch = scene.childIds(ax_id);
            for (keel::usize c = 0u; c < ch.size(); ++c) {
                const gfx::NodeId cid = ch[c];
                if (!scene.hasNode(cid)) continue;
                if (scene.hasProperty(cid, "Visible") &&
                    eqNoCase(propStr(scene, cid, "Visible", mr).as_ref(), "off")) {
                    continue;
                }
                const gfx::ClassId ch_cls = scene.classOf(cid);
                if (ch_cls == gfx::ClassId::Image) {
                    if (!scene.hasProperty(cid, "CData")) continue;
                    const Value cd = scene.getProperty(cid, "CData", mr);
                    if (cd.dims().ndim() >= 3u && cd.dims().dim(2u) == 3u) continue;
                    accValues(cd, lo, hi, found);
                } else if (ch_cls == gfx::ClassId::Surface ||
                           ch_cls == gfx::ClassId::Contour) {
                    const Value* ecd = scene.peekExplicitProperty(cid, "CData");
                    if (ecd != nullptr && !ecd->isEmpty() && !(ecd->dims().ndim() >= 3u && ecd->dims().dim(2u) == 3u)) {
                        accValues(*ecd, lo, hi, found);
                    } else if (scene.hasProperty(cid, "ZData")) {
                        accValues(scene.getProperty(cid, "ZData", mr), lo, hi, found);
                    }
                } else if (ch_cls == gfx::ClassId::Scatter || ch_cls == gfx::ClassId::Patch) {
                    const Value* ecd = scene.peekExplicitProperty(cid, "CData");
                    if (ecd != nullptr && ecd->isNumeric() && !ecd->isEmpty() && ecd->numel() != 3u &&
                        !(ecd->dims().ndim() >= 2u && ecd->dims().cols() == 3u)) {
                        accValues(*ecd, lo, hi, found);
                    }
                }
            }
            if (found && scene.hasProperty(ax_id, "CLim")) {
                if (!(hi > lo)) hi = lo + 1.0;
                scene.setProperty(ax_id, "CLim", makePair(lo, hi), mr);
            } else if (scene.hasProperty(ax_id, "CLimMode")) {
                scene.setProperty(ax_id, "CLimMode", Value::fromString("auto", mr), mr);
                scene.recomputeAxesAutoLimits(ax_id, mr);
            }
        }
    }
    break;
}
default:
    break;
}

}

} // namespace numkit::ide::worker_detail
