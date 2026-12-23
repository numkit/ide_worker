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

void captureSeriesColorBaselineForNode(
    const gfx::GraphicsScene& scene,
    gfx::NodeId cid,
    keel::Allocator* mr,
    keel::Array<AxesBaselineSnapshot::SeriesColorBaseline>& out_list
) {
    if (!scene.hasNode(cid) || !isPaletteEligibleClass(scene.classOf(cid))) return;
    for (keel::usize e = 0u; e < out_list.size(); ++e) {
        if (out_list[e].node_id == cid) return;
    }
    static constexpr keel::StringRef kColorProps[] = {
        "Color", "FaceColor", "EdgeColor", "MarkerFaceColor", "MarkerEdgeColor",
        "CData", "BoxFaceColor", "BoxEdgeColor", "BoxMedianLineColor", "MarkerColor",
    };
    AxesBaselineSnapshot::SeriesColorBaseline sc;
    sc.node_id = cid;
    for (keel::usize p = 0u; p < sizeof(kColorProps) / sizeof(kColorProps[0]); ++p) {
        const keel::StringRef pname = kColorProps[p];
        if (!scene.hasProperty(cid, pname)) continue;
        const Value* pv = scene.peekExplicitProperty(cid, pname);
        if (pv == nullptr || pv->isEmpty()) continue;
        if (pname == "CData" && pv->numel() != 3u) continue;
        AxesBaselineSnapshot::SavedProp sp;
        sp.name = keel::String::from(pname);
        sp.val = scene.getProperty(cid, pname, mr);
        sc.props.push_back(keel::move(sp));
    }
    if (!sc.props.empty()) {
        out_list.push_back(keel::move(sc));
    }
}

void collectAxesDataChildren(
    const gfx::GraphicsScene& scene,
    gfx::NodeId ax_id,
    keel::Array<gfx::NodeId>& out_kids
) {
    out_kids.clear();
    if (!scene.hasNode(ax_id)) return;
    const keel::ArrayRef<gfx::NodeId> ax_ch = scene.childIds(ax_id);
    for (keel::usize i = 0u; i < ax_ch.size(); ++i) {
        const gfx::NodeId cid = ax_ch[i];
        if (!scene.hasNode(cid)) continue;
        if (gfx::GraphicsScene::isChartClass(scene.classOf(cid))) {
            out_kids.push_back(cid);
        }
    }
}

void stampFigureUiState(const gfx::GraphicsScene& scene, FigureRegEntry& fe) noexcept {
    if (scene.hasNode(fe.fig_id)) {
        fe.last_ui_fig_version = scene.nodeVersion(fe.fig_id);
    }
}

bool sameLimitPair(const Value& a, const Value& b, keel::Allocator* mr) {
    if (!a.isNumeric() || !b.isNumeric() || a.numel() < 2u || b.numel() < 2u) {
        return false;
    }
    keel::ArenaTemp scratch = keel::get_scratch(mr);
    const keel::ArrayRef<keel::f64> av = coerce::viewDouble(a, scratch);
    const keel::ArrayRef<keel::f64> bv = coerce::viewDouble(b, scratch);
    return av.size() >= 2u && bv.size() >= 2u &&
           keel::abs(av[0u] - bv[0u]) <= 1e-12 &&
           keel::abs(av[1u] - bv[1u]) <= 1e-12;
}

void stampAxesUiState(const gfx::GraphicsScene& scene, AxesRegEntry& ae, keel::Allocator* mr) {
    if (!scene.hasNode(ae.ax_id)) return;
    ae.last_ui_ax_version = scene.nodeVersion(ae.ax_id);
    collectAxesDataChildren(scene, ae.ax_id, ae.last_ui_data_children);
    ae.last_ui_xlim = Value();
    ae.last_ui_ylim = Value();
    ae.last_ui_y2lim = Value();
    ae.last_ui_zlim = Value();
    ae.last_ui_rlim = Value();
    ae.last_ui_clim = Value();
    const gfx::ClassId cls = scene.classOf(ae.ax_id);
    if (cls == gfx::ClassId::HeatmapChart) {
        if (scene.hasProperty(ae.ax_id, "ColorLimits")) {
            ae.last_ui_clim = scene.getProperty(ae.ax_id, "ColorLimits", mr);
        }
    } else if (cls == gfx::ClassId::PolarAxes) {
        if (scene.hasProperty(ae.ax_id, "RLim")) ae.last_ui_rlim = scene.getProperty(ae.ax_id, "RLim", mr);
        if (scene.hasProperty(ae.ax_id, "CLim")) ae.last_ui_clim = scene.getProperty(ae.ax_id, "CLim", mr);
    } else if (cls == gfx::ClassId::Axes) {
        if (scene.hasProperty(ae.ax_id, "XLim")) ae.last_ui_xlim = scene.getProperty(ae.ax_id, "XLim", mr);
        if (const gfx::NodeId yl = scene.rulerId(ae.ax_id, 'y'); yl != gfx::kInvalidNodeId) {
            ae.last_ui_ylim = scene.getProperty(yl, "Limits", mr);
        } else if (scene.hasProperty(ae.ax_id, "YLim")) {
            ae.last_ui_ylim = scene.getProperty(ae.ax_id, "YLim", mr);
        }
        if (const gfx::NodeId yr = scene.rulerId(ae.ax_id, 'Y'); yr != gfx::kInvalidNodeId) {
            ae.last_ui_y2lim = scene.getProperty(yr, "Limits", mr);
        }
        if (scene.hasProperty(ae.ax_id, "ZLim")) ae.last_ui_zlim = scene.getProperty(ae.ax_id, "ZLim", mr);
        if (scene.hasProperty(ae.ax_id, "CLim")) ae.last_ui_clim = scene.getProperty(ae.ax_id, "CLim", mr);
    }
}

void refreshAxesBaselineLimitsAndDecorations(
    const gfx::GraphicsScene& scene,
    AxesRegEntry& ae,
    keel::Allocator* mr
) {
    const gfx::NodeId ax_id = ae.ax_id;
    AxesBaselineSnapshot& b = ae.baseline;
    auto updateLimit = [&](keel::String& b_mode, Value& b_lim, const Value& prev_ui_lim,
                           keel::String cur_mode, const Value& cur_lim) {
        if (eqNoCase(cur_mode.as_ref(), "auto") || !sameLimitPair(cur_lim, prev_ui_lim, mr)) {
            b_mode = keel::move(cur_mode);
            b_lim = cur_lim;
        }
    };
    const gfx::ClassId cls = scene.classOf(ax_id);
    if (cls == gfx::ClassId::HeatmapChart) {
        const Value cur_clim = scene.hasProperty(ax_id, "ColorLimits") ? scene.getProperty(ax_id, "ColorLimits", mr) : Value();
        const Value* ecl = scene.peekExplicitProperty(ax_id, "ColorLimits");
        keel::String cur_mode = keel::String::from((ecl == nullptr || ecl->isEmpty()) ? "auto" : "manual");
        updateLimit(b.clim_mode, b.clim, ae.last_ui_clim, keel::move(cur_mode), cur_clim);
    } else if (cls == gfx::ClassId::PolarAxes) {
        updateLimit(b.rlim_mode, b.rlim, ae.last_ui_rlim, propStr(scene, ax_id, "RLimMode", mr),
                    scene.hasProperty(ax_id, "RLim") ? scene.getProperty(ax_id, "RLim", mr) : Value());
        updateLimit(b.clim_mode, b.clim, ae.last_ui_clim, propStr(scene, ax_id, "CLimMode", mr),
                    scene.hasProperty(ax_id, "CLim") ? scene.getProperty(ax_id, "CLim", mr) : Value());
    } else if (cls == gfx::ClassId::Axes) {
        updateLimit(b.xlim_mode, b.xlim, ae.last_ui_xlim, propStr(scene, ax_id, "XLimMode", mr),
                    scene.getProperty(ax_id, "XLim", mr));
        if (const gfx::NodeId yl = scene.rulerId(ax_id, 'y'); yl != gfx::kInvalidNodeId) {
            updateLimit(b.ylim_mode, b.ylim, ae.last_ui_ylim, propStr(scene, yl, "LimitsMode", mr),
                        scene.getProperty(yl, "Limits", mr));
        } else {
            updateLimit(b.ylim_mode, b.ylim, ae.last_ui_ylim, propStr(scene, ax_id, "YLimMode", mr),
                        scene.getProperty(ax_id, "YLim", mr));
        }
        if (const gfx::NodeId yr = scene.rulerId(ax_id, 'Y'); yr != gfx::kInvalidNodeId) {
            updateLimit(b.y2lim_mode, b.y2lim, ae.last_ui_y2lim, propStr(scene, yr, "LimitsMode", mr),
                        scene.getProperty(yr, "Limits", mr));
        }
        updateLimit(b.zlim_mode, b.zlim, ae.last_ui_zlim, propStr(scene, ax_id, "ZLimMode", mr),
                    scene.getProperty(ax_id, "ZLim", mr));
        updateLimit(b.clim_mode, b.clim, ae.last_ui_clim, propStr(scene, ax_id, "CLimMode", mr),
                    scene.getProperty(ax_id, "CLim", mr));
    }
    if (const gfx::NodeId tid = scene.decorationId(ax_id, gfx::DecorationSlot::Title); tid != gfx::kInvalidNodeId) {
        b.title_vis = !eqNoCase(propStr(scene, tid, "Visible", mr).as_ref(), "off");
    }
    if (const gfx::NodeId id = scene.decorationId(ax_id, gfx::DecorationSlot::XLabel); id != gfx::kInvalidNodeId) {
        b.xlabel_vis = !eqNoCase(propStr(scene, id, "Visible", mr).as_ref(), "off");
    }
    if (const gfx::NodeId id = scene.decorationId(ax_id, gfx::DecorationSlot::YLabel); id != gfx::kInvalidNodeId) {
        b.ylabel_vis = !eqNoCase(propStr(scene, id, "Visible", mr).as_ref(), "off");
    }
    if (const gfx::NodeId id = scene.decorationId(ax_id, gfx::DecorationSlot::YLabelRight); id != gfx::kInvalidNodeId) {
        b.y2label_vis = !eqNoCase(propStr(scene, id, "Visible", mr).as_ref(), "off");
    }
    if (const gfx::NodeId id = scene.decorationId(ax_id, gfx::DecorationSlot::ZLabel); id != gfx::kInvalidNodeId) {
        b.zlabel_vis = !eqNoCase(propStr(scene, id, "Visible", mr).as_ref(), "off");
    }
    if (const gfx::NodeId lg = scene.decorationId(ax_id, gfx::DecorationSlot::Legend); lg != gfx::kInvalidNodeId) {
        b.had_legend = true;
        b.legend_vis = !eqNoCase(propStr(scene, lg, "Visible", mr).as_ref(), "off");
        b.legend_box = !eqNoCase(propStr(scene, lg, "Box", mr).as_ref(), "off");
        b.legend_loc = propStr(scene, lg, "Location", mr);
    }
    if (const gfx::NodeId cb = scene.decorationId(ax_id, gfx::DecorationSlot::ColorBar); cb != gfx::kInvalidNodeId) {
        b.had_colorbar = true;
        b.colorbar_vis = !eqNoCase(propStr(scene, cb, "Visible", mr).as_ref(), "off");
        b.colorbar_loc = propStr(scene, cb, "Location", mr);
    }
}

void captureFigureBaselineIfNeeded(
    const gfx::GraphicsScene& scene,
    gfx::NodeId fig_id,
    keel::Allocator* mr
) {
    FigureRegEntry& fe = getOrCreateFigureEntry(scene, fig_id);
    if (fe.baseline.valid) return;
    fe.baseline.valid = true;
    if (scene.hasProperty(fig_id, "Color")) {
        fe.baseline.has_explicit_bg_color = (scene.peekExplicitProperty(fig_id, "Color") != nullptr);
        fe.baseline.bg_color_val = scene.getProperty(fig_id, "Color", mr);
    }
    if (const Value* dco = scene.peekDefaultProperty(fig_id, "DefaultAxesColorOrder"); dco != nullptr && !dco->isEmpty()) {
        fe.baseline.has_default_axes_color_order = true;
        fe.baseline.default_axes_color_order = *dco;
    } else {
        fe.baseline.has_default_axes_color_order = false;
        fe.baseline.default_axes_color_order = Value();
    }
    if (const Value* dpco = scene.peekDefaultProperty(fig_id, "DefaultPolarAxesColorOrder"); dpco != nullptr && !dpco->isEmpty()) {
        fe.baseline.has_default_polar_color_order = true;
        fe.baseline.default_polar_color_order = *dpco;
    } else {
        fe.baseline.has_default_polar_color_order = false;
        fe.baseline.default_polar_color_order = Value();
    }
    fe.baseline.super_title_visible = true;
    if (const gfx::NodeId ftitle = scene.decorationId(fig_id, gfx::DecorationSlot::Title); ftitle != gfx::kInvalidNodeId) {
        fe.baseline.super_title_visible = !eqNoCase(propStr(scene, ftitle, "Visible", mr).as_ref(), "off");
    } else {
        const keel::ArrayRef<gfx::NodeId> ch = scene.childIds(fig_id);
        for (keel::usize i = 0u; i < ch.size(); ++i) {
            if (scene.hasNode(ch[i]) && scene.classOf(ch[i]) == gfx::ClassId::TiledChartLayout) {
                if (const gfx::NodeId tt = scene.decorationId(ch[i], gfx::DecorationSlot::Title); tt != gfx::kInvalidNodeId) {
                    fe.baseline.super_title_visible = !eqNoCase(propStr(scene, tt, "Visible", mr).as_ref(), "off");
                    break;
                }
            }
        }
    }
    stampFigureUiState(scene, fe);
}

void captureAxesBaselineIfNeeded(
    const gfx::GraphicsScene& scene,
    gfx::NodeId fig_id,
    gfx::NodeId ax_id,
    keel::Allocator* mr
) {
    AxesRegEntry& ae = getOrCreateAxesEntry(scene, fig_id, ax_id);
    if (ae.baseline.valid) return;
    auto& b = ae.baseline;
    b.valid = true;
    const gfx::ClassId cls = scene.classOf(ax_id);

    if (cls == gfx::ClassId::HeatmapChart) {
        b.x_grid = !scene.hasProperty(ax_id, "GridVisible") || !eqNoCase(propStr(scene, ax_id, "GridVisible", mr).as_ref(), "off");
        b.y_grid = b.x_grid;
        b.colorbar_vis = !scene.hasProperty(ax_id, "ColorbarVisible") || !eqNoCase(propStr(scene, ax_id, "ColorbarVisible", mr).as_ref(), "off");
        b.cell_label_vis = !scene.hasProperty(ax_id, "CellLabelVisible") || !eqNoCase(propStr(scene, ax_id, "CellLabelVisible", mr).as_ref(), "off");
        if (scene.hasProperty(ax_id, "Title")) b.hm_title = propStr(scene, ax_id, "Title", mr);
        if (scene.hasProperty(ax_id, "XLabel")) b.hm_xlabel = propStr(scene, ax_id, "XLabel", mr);
        if (scene.hasProperty(ax_id, "YLabel")) b.hm_ylabel = propStr(scene, ax_id, "YLabel", mr);
        b.clim = scene.hasProperty(ax_id, "ColorLimits") ? scene.getProperty(ax_id, "ColorLimits", mr) : Value();
        const Value* ecl = scene.peekExplicitProperty(ax_id, "ColorLimits");
        b.clim_mode = keel::String::from((ecl == nullptr || ecl->isEmpty()) ? "auto" : "manual");
    } else if (cls == gfx::ClassId::PolarAxes) {
        b.visible = !eqNoCase(propStr(scene, ax_id, "Visible", mr).as_ref(), "off");
        b.x_grid = !scene.hasProperty(ax_id, "ThetaGrid") || eqNoCase(propStr(scene, ax_id, "ThetaGrid", mr).as_ref(), "on");
        b.y_grid = !scene.hasProperty(ax_id, "RGrid") || eqNoCase(propStr(scene, ax_id, "RGrid", mr).as_ref(), "on");
        b.x_minor_grid = eqNoCase(propStr(scene, ax_id, "ThetaMinorGrid", mr).as_ref(), "on");
        b.y_minor_grid = eqNoCase(propStr(scene, ax_id, "RMinorGrid", mr).as_ref(), "on");
        b.grid_line_style = propStr(scene, ax_id, "GridLineStyle", mr);
        b.minor_grid_line_style = propStr(scene, ax_id, "MinorGridLineStyle", mr);
        b.grid_alpha = propScalar(scene, ax_id, "GridAlpha", mr, 0.15);
        b.theta_dir = propStr(scene, ax_id, "ThetaDir", mr);
        b.theta_zero_loc = propStr(scene, ax_id, "ThetaZeroLocation", mr);
        b.r_dir = propStr(scene, ax_id, "RDir", mr);
        b.rlim_mode = propStr(scene, ax_id, "RLimMode", mr);
        b.rlim = scene.hasProperty(ax_id, "RLim") ? scene.getProperty(ax_id, "RLim", mr) : Value();
        b.clim_mode = propStr(scene, ax_id, "CLimMode", mr);
        b.clim = scene.hasProperty(ax_id, "CLim") ? scene.getProperty(ax_id, "CLim", mr) : Value();
        const Value* eco = scene.peekExplicitProperty(ax_id, "ColorOrder");
        b.has_explicit_color_order = (eco != nullptr && !eco->isEmpty());
        b.color_order = b.has_explicit_color_order ? *eco : Value();
    } else if (cls == gfx::ClassId::Axes) {
        b.visible = !eqNoCase(propStr(scene, ax_id, "Visible", mr).as_ref(), "off");
        b.box_on = !eqNoCase(propStr(scene, ax_id, "Box", mr).as_ref(), "off");
        b.x_grid = eqNoCase(propStr(scene, ax_id, "XGrid", mr).as_ref(), "on");
        b.y_grid = eqNoCase(propStr(scene, ax_id, "YGrid", mr).as_ref(), "on");
        b.z_grid = eqNoCase(propStr(scene, ax_id, "ZGrid", mr).as_ref(), "on");
        b.x_minor_grid = eqNoCase(propStr(scene, ax_id, "XMinorGrid", mr).as_ref(), "on");
        b.y_minor_grid = eqNoCase(propStr(scene, ax_id, "YMinorGrid", mr).as_ref(), "on");
        b.z_minor_grid = eqNoCase(propStr(scene, ax_id, "ZMinorGrid", mr).as_ref(), "on");
        b.grid_line_style = propStr(scene, ax_id, "GridLineStyle", mr);
        b.minor_grid_line_style = propStr(scene, ax_id, "MinorGridLineStyle", mr);
        b.grid_alpha = propScalar(scene, ax_id, "GridAlpha", mr, 0.15);
        b.x_scale = propStr(scene, ax_id, "XScale", mr);
        b.y_scale = propStr(scene, ax_id, "YScale", mr);
        b.z_scale = propStr(scene, ax_id, "ZScale", mr);
        if (const gfx::NodeId yl = scene.rulerId(ax_id, 'y'); yl != gfx::kInvalidNodeId) {
            b.y_scale = propStr(scene, yl, "Scale", mr);
            b.ylim_mode = propStr(scene, yl, "LimitsMode", mr);
            b.ylim = scene.getProperty(yl, "Limits", mr);
        } else {
            b.ylim_mode = propStr(scene, ax_id, "YLimMode", mr);
            b.ylim = scene.getProperty(ax_id, "YLim", mr);
        }
        if (const gfx::NodeId yr = scene.rulerId(ax_id, 'Y'); yr != gfx::kInvalidNodeId) {
            b.y2_scale = propStr(scene, yr, "Scale", mr);
            b.y2lim_mode = propStr(scene, yr, "LimitsMode", mr);
            b.y2lim = scene.getProperty(yr, "Limits", mr);
        }
        b.x_dir = propStr(scene, ax_id, "XDir", mr);
        b.y_dir = propStr(scene, ax_id, "YDir", mr);
        b.z_dir = propStr(scene, ax_id, "ZDir", mr);
        b.dar_mode = propStr(scene, ax_id, "DataAspectRatioMode", mr);
        b.dar = scene.getProperty(ax_id, "DataAspectRatio", mr);
        b.pba_mode = propStr(scene, ax_id, "PlotBoxAspectRatioMode", mr);
        b.pba = scene.getProperty(ax_id, "PlotBoxAspectRatio", mr);
        b.x_limit_method = propStr(scene, ax_id, "XLimitMethod", mr);
        b.y_limit_method = propStr(scene, ax_id, "YLimitMethod", mr);
        b.z_limit_method = propStr(scene, ax_id, "ZLimitMethod", mr);
        const bool tight = eqNoCase(b.x_limit_method.as_ref(), "tight") && eqNoCase(b.y_limit_method.as_ref(), "tight");
        const bool dar_man = eqNoCase(b.dar_mode.as_ref(), "manual");
        const bool pba_man = eqNoCase(b.pba_mode.as_ref(), "manual");
        if (dar_man && tight) b.aspect_preset = 4u;
        else if (dar_man) b.aspect_preset = 1u;
        else if (pba_man) b.aspect_preset = 2u;
        else if (tight) b.aspect_preset = 3u;
        else b.aspect_preset = 0u;
        b.xlim_mode = propStr(scene, ax_id, "XLimMode", mr);
        b.xlim = scene.getProperty(ax_id, "XLim", mr);
        b.zlim_mode = propStr(scene, ax_id, "ZLimMode", mr);
        b.zlim = scene.getProperty(ax_id, "ZLim", mr);
        b.clim_mode = propStr(scene, ax_id, "CLimMode", mr);
        b.clim = scene.getProperty(ax_id, "CLim", mr);
        b.view = scene.getProperty(ax_id, "View", mr);
        b.has_3d_content = ae.ui.has_3d_content || scene.axesBoundsFlags(ax_id).anyZ;
        if (b.view.isNumeric() && b.view.numel() >= 2u) {
            keel::ArenaTemp scratch = keel::get_scratch(mr);
            const auto vv = coerce::viewDouble(b.view, scratch);
            if (!(keel::abs(vv[0u]) < 1e-6 && keel::abs(vv[1u] - 90.0) < 1e-6)) {
                b.has_3d_content = true;
            }
        }
        ae.ui.has_3d_content = b.has_3d_content;
        const Value* eco = scene.peekExplicitProperty(ax_id, "ColorOrder");
        b.has_explicit_color_order = (eco != nullptr && !eco->isEmpty());
        b.color_order = b.has_explicit_color_order ? *eco : Value();
    }

    if (const gfx::NodeId tid = scene.decorationId(ax_id, gfx::DecorationSlot::Title); tid != gfx::kInvalidNodeId) {
        b.title_vis = !eqNoCase(propStr(scene, tid, "Visible", mr).as_ref(), "off");
    }
    if (const gfx::NodeId id = scene.decorationId(ax_id, gfx::DecorationSlot::XLabel); id != gfx::kInvalidNodeId) {
        b.xlabel_vis = !eqNoCase(propStr(scene, id, "Visible", mr).as_ref(), "off");
    }
    if (const gfx::NodeId id = scene.decorationId(ax_id, gfx::DecorationSlot::YLabel); id != gfx::kInvalidNodeId) {
        b.ylabel_vis = !eqNoCase(propStr(scene, id, "Visible", mr).as_ref(), "off");
    }
    if (const gfx::NodeId id = scene.decorationId(ax_id, gfx::DecorationSlot::YLabelRight); id != gfx::kInvalidNodeId) {
        b.y2label_vis = !eqNoCase(propStr(scene, id, "Visible", mr).as_ref(), "off");
    }
    if (const gfx::NodeId id = scene.decorationId(ax_id, gfx::DecorationSlot::ZLabel); id != gfx::kInvalidNodeId) {
        b.zlabel_vis = !eqNoCase(propStr(scene, id, "Visible", mr).as_ref(), "off");
    }
    if (const gfx::NodeId lg = scene.decorationId(ax_id, gfx::DecorationSlot::Legend); lg != gfx::kInvalidNodeId) {
        b.had_legend = true;
        b.legend_vis = !eqNoCase(propStr(scene, lg, "Visible", mr).as_ref(), "off");
        b.legend_box = !eqNoCase(propStr(scene, lg, "Box", mr).as_ref(), "off");
        b.legend_loc = propStr(scene, lg, "Location", mr);
    }
    if (const gfx::NodeId cb = scene.decorationId(ax_id, gfx::DecorationSlot::ColorBar); cb != gfx::kInvalidNodeId) {
        b.had_colorbar = true;
        b.colorbar_vis = !eqNoCase(propStr(scene, cb, "Visible", mr).as_ref(), "off");
        b.colorbar_loc = propStr(scene, cb, "Location", mr);
    }

    const Value* ecm = scene.peekExplicitProperty(ax_id, "Colormap");
    b.has_explicit_axes_cmap = (ecm != nullptr && !ecm->isEmpty());
    if (b.has_explicit_axes_cmap) {
        b.axes_cmap = *ecm;
    }
    if (scene.hasNode(fig_id) && scene.hasProperty(fig_id, "Colormap")) {
        b.fig_cmap = scene.getProperty(fig_id, "Colormap", mr);
    }
    keel::Array<WireRgb> lut;
    buildColormapLut256(scene, ax_id, fig_id, mr, lut, b.colormap_name, b.colormap_reversed);

    // Snapshot original explicit series colors so Default/Reset restores `'b-o'`, `'r-s'`, etc. losslessly.
    const keel::ArrayRef<gfx::NodeId> ax_ch = scene.childIds(ax_id);
    for (keel::usize i = 0u; i < ax_ch.size(); ++i) {
        captureSeriesColorBaselineForNode(scene, ax_ch[i], mr, b.series_colors);
    }
    stampAxesUiState(scene, ae, mr);
}

void collectFigureTargetAxes(
    const gfx::GraphicsScene& scene,
    gfx::NodeId fig_id,
    gfx::NodeId requested_ax_id,
    keel::Array<gfx::NodeId>& out_axes
) {
    out_axes.clear();
    if (requested_ax_id >= 0 && scene.hasNode(requested_ax_id)) {
        const gfx::ClassId cls = scene.classOf(requested_ax_id);
        if (cls == gfx::ClassId::Axes || cls == gfx::ClassId::PolarAxes || cls == gfx::ClassId::HeatmapChart) {
            out_axes.push_back(requested_ax_id);
        }
        return;
    }
    if (!scene.hasNode(fig_id)) return;
    const keel::ArrayRef<gfx::NodeId> ch = scene.childIds(fig_id);
    for (keel::usize i = 0u; i < ch.size(); ++i) {
        const gfx::NodeId cid = ch[i];
        if (!scene.hasNode(cid)) continue;
        const gfx::ClassId cls = scene.classOf(cid);
        if (cls == gfx::ClassId::Axes || cls == gfx::ClassId::PolarAxes || cls == gfx::ClassId::HeatmapChart) {
            out_axes.push_back(cid);
        } else if (cls == gfx::ClassId::TiledChartLayout) {
            const keel::ArrayRef<gfx::NodeId> tch = scene.childIds(cid);
            for (keel::usize j = 0u; j < tch.size(); ++j) {
                if (!scene.hasNode(tch[j])) continue;
                const gfx::ClassId tcls = scene.classOf(tch[j]);
                if (tcls == gfx::ClassId::Axes || tcls == gfx::ClassId::PolarAxes || tcls == gfx::ClassId::HeatmapChart) {
                    out_axes.push_back(tch[j]);
                }
            }
        }
    }
}

void setSuperTitleVisible(
    gfx::GraphicsScene& scene,
    gfx::NodeId fig_id,
    bool vis,
    keel::Allocator* mr
) {
    const Value vv = Value::fromString(vis ? "on" : "off", mr);
    if (const gfx::NodeId ft = scene.decorationId(fig_id, gfx::DecorationSlot::Title); ft != gfx::kInvalidNodeId) {
        scene.setProperty(ft, "Visible", vv, mr);
    }
    const keel::ArrayRef<gfx::NodeId> ch = scene.childIds(fig_id);
    for (keel::usize i = 0u; i < ch.size(); ++i) {
        if (scene.hasNode(ch[i]) && scene.classOf(ch[i]) == gfx::ClassId::TiledChartLayout) {
            if (const gfx::NodeId tt = scene.decorationId(ch[i], gfx::DecorationSlot::Title); tt != gfx::kInvalidNodeId) {
                scene.setProperty(tt, "Visible", vv, mr);
            }
        }
    }
}

keel::StringRef lineStyleCode(keel::u8 u8_style) noexcept {
    switch (u8_style) {
        case 0u: return "-";
        case 1u: return "--";
        case 2u: return ":";
        case 3u: return "-.";
        case 4u: return "none";
        default: return "-";
    }
}


void resetSingleAxesToBaseline(gfx::GraphicsScene& scene, gfx::NodeId fig_id, gfx::NodeId ax_id, keel::u8 cat, bool is_fig_scope, keel::Allocator* mr, keel::u8 axis_mask) {
    worker_detail::AxesRegEntry& ae = worker_detail::getOrCreateAxesEntry(scene, fig_id, ax_id);
    const auto& b = ae.baseline;
    const gfx::ClassId cls = scene.classOf(ax_id);

    if (cat == 0u || cat == 1u) { // All / Fit
        const keel::u8 m = (cat == 0u) ? 0x3Fu : axis_mask;
        if (cls == gfx::ClassId::PolarAxes) {
            if ((m & (1u << 4)) != 0u) {
                if (worker_detail::eqNoCase(b.rlim_mode.as_ref(), "auto") || b.rlim.isEmpty()) {
                    scene.setProperty(ax_id, "RLimMode", Value::fromString("auto", mr), mr);
                    scene.recomputeAxesAutoLimits(ax_id, mr);
                } else {
                    scene.setProperty(ax_id, "RLim", b.rlim, mr);
                }
            }
        } else if (cls == gfx::ClassId::Axes) {
            if ((m & (1u << 0)) != 0u) {
                if (!b.x_limit_method.empty()) scene.setProperty(ax_id, "XLimitMethod", Value::fromString(b.x_limit_method, mr), mr);
                if (worker_detail::eqNoCase(b.xlim_mode.as_ref(), "auto") || b.xlim.isEmpty()) {
                    scene.setProperty(ax_id, "XLimMode", Value::fromString("auto", mr), mr);
                } else {
                    scene.setProperty(ax_id, "XLim", b.xlim, mr);
                }
            }
            if ((m & (1u << 1)) != 0u) {
                if (!b.y_limit_method.empty()) scene.setProperty(ax_id, "YLimitMethod", Value::fromString(b.y_limit_method, mr), mr);
                const gfx::NodeId yl = scene.rulerId(ax_id, 'y');
                if (yl != gfx::kInvalidNodeId) {
                    if (worker_detail::eqNoCase(b.ylim_mode.as_ref(), "auto") || b.ylim.isEmpty()) {
                        scene.setProperty(yl, "LimitsMode", Value::fromString("auto", mr), mr);
                    } else {
                        scene.setProperty(yl, "Limits", b.ylim, mr);
                    }
                } else {
                    if (worker_detail::eqNoCase(b.ylim_mode.as_ref(), "auto") || b.ylim.isEmpty()) {
                        scene.setProperty(ax_id, "YLimMode", Value::fromString("auto", mr), mr);
                    } else {
                        scene.setProperty(ax_id, "YLim", b.ylim, mr);
                    }
                }
            }
            if ((m & (1u << 2)) != 0u) {
                if (const gfx::NodeId yr = scene.rulerId(ax_id, 'Y'); yr != gfx::kInvalidNodeId) {
                    if (worker_detail::eqNoCase(b.y2lim_mode.as_ref(), "auto") || b.y2lim.isEmpty()) {
                        scene.setProperty(yr, "LimitsMode", Value::fromString("auto", mr), mr);
                    } else {
                        scene.setProperty(yr, "Limits", b.y2lim, mr);
                    }
                }
            }
            if ((m & (1u << 3)) != 0u) {
                if (!b.z_limit_method.empty()) scene.setProperty(ax_id, "ZLimitMethod", Value::fromString(b.z_limit_method, mr), mr);
                if (worker_detail::eqNoCase(b.zlim_mode.as_ref(), "auto") || b.zlim.isEmpty()) {
                    scene.setProperty(ax_id, "ZLimMode", Value::fromString("auto", mr), mr);
                } else {
                    scene.setProperty(ax_id, "ZLim", b.zlim, mr);
                }
            }
            scene.recomputeAxesAutoLimits(ax_id, mr);
        }
    }
    if (cat == 0u || cat == 2u) { // All / View
        if (cls == gfx::ClassId::Axes && !b.view.isEmpty()) {
            scene.setProperty(ax_id, "View", b.view, mr);
        }
    }
    if (cat == 0u || cat == 3u) { // All / Axes
        if (cls == gfx::ClassId::PolarAxes) {
            scene.setProperty(ax_id, "Visible", Value::fromString(b.visible ? "on" : "off", mr), mr);
            if (!b.theta_dir.empty()) scene.setProperty(ax_id, "ThetaDir", Value::fromString(b.theta_dir, mr), mr);
            if (!b.theta_zero_loc.empty()) scene.setProperty(ax_id, "ThetaZeroLocation", Value::fromString(b.theta_zero_loc, mr), mr);
            if (!b.r_dir.empty()) scene.setProperty(ax_id, "RDir", Value::fromString(b.r_dir, mr), mr);
        } else if (cls == gfx::ClassId::Axes) {
            scene.setProperty(ax_id, "Visible", Value::fromString(b.visible ? "on" : "off", mr), mr);
            scene.setProperty(ax_id, "Box", Value::fromString(b.box_on ? "on" : "off", mr), mr);
            if (!b.x_scale.empty()) scene.setProperty(ax_id, "XScale", Value::fromString(b.x_scale, mr), mr);
            if (const gfx::NodeId yl = scene.rulerId(ax_id, 'y'); yl != gfx::kInvalidNodeId && !b.y_scale.empty()) {
                scene.setProperty(yl, "Scale", Value::fromString(b.y_scale, mr), mr);
            } else if (!b.y_scale.empty()) {
                scene.setProperty(ax_id, "YScale", Value::fromString(b.y_scale, mr), mr);
            }
            if (const gfx::NodeId yr = scene.rulerId(ax_id, 'Y'); yr != gfx::kInvalidNodeId && !b.y2_scale.empty()) {
                scene.setProperty(yr, "Scale", Value::fromString(b.y2_scale, mr), mr);
            }
            if (!b.z_scale.empty()) scene.setProperty(ax_id, "ZScale", Value::fromString(b.z_scale, mr), mr);
            if (!b.x_dir.empty()) scene.setProperty(ax_id, "XDir", Value::fromString(b.x_dir, mr), mr);
            if (!b.y_dir.empty()) scene.setProperty(ax_id, "YDir", Value::fromString(b.y_dir, mr), mr);
            if (!b.z_dir.empty()) scene.setProperty(ax_id, "ZDir", Value::fromString(b.z_dir, mr), mr);
            if (!b.dar_mode.empty()) {
                if (worker_detail::eqNoCase(b.dar_mode.as_ref(), "manual") && !b.dar.isEmpty()) {
                    scene.setProperty(ax_id, "DataAspectRatio", b.dar, mr);
                }
                scene.setProperty(ax_id, "DataAspectRatioMode", Value::fromString(b.dar_mode, mr), mr);
            }
            if (!b.pba_mode.empty()) {
                if (worker_detail::eqNoCase(b.pba_mode.as_ref(), "manual") && !b.pba.isEmpty()) {
                    scene.setProperty(ax_id, "PlotBoxAspectRatio", b.pba, mr);
                }
                scene.setProperty(ax_id, "PlotBoxAspectRatioMode", Value::fromString(b.pba_mode, mr), mr);
            }
            if (!b.x_limit_method.empty()) scene.setProperty(ax_id, "XLimitMethod", Value::fromString(b.x_limit_method, mr), mr);
            if (!b.y_limit_method.empty()) scene.setProperty(ax_id, "YLimitMethod", Value::fromString(b.y_limit_method, mr), mr);
            if (!b.z_limit_method.empty()) scene.setProperty(ax_id, "ZLimitMethod", Value::fromString(b.z_limit_method, mr), mr);
            ae.ui.has_aspect_preset = false;
            ae.ui.aspect_preset = b.aspect_preset;
            scene.recomputeAxesAutoLimits(ax_id, mr);
        }
    }
    if (cat == 0u || cat == 4u) { // All / Grid
        if (cls == gfx::ClassId::HeatmapChart) {
            scene.setProperty(ax_id, "GridVisible", Value::fromString(b.x_grid ? "on" : "off", mr), mr);
        } else if (cls == gfx::ClassId::PolarAxes) {
            scene.setProperty(ax_id, "ThetaGrid", Value::fromString(b.x_grid ? "on" : "off", mr), mr);
            scene.setProperty(ax_id, "RGrid", Value::fromString(b.y_grid ? "on" : "off", mr), mr);
            scene.setProperty(ax_id, "ThetaMinorGrid", Value::fromString(b.x_minor_grid ? "on" : "off", mr), mr);
            scene.setProperty(ax_id, "RMinorGrid", Value::fromString(b.y_minor_grid ? "on" : "off", mr), mr);
            if (!b.grid_line_style.empty()) scene.setProperty(ax_id, "GridLineStyle", Value::fromString(b.grid_line_style, mr), mr);
            if (!b.minor_grid_line_style.empty()) scene.setProperty(ax_id, "MinorGridLineStyle", Value::fromString(b.minor_grid_line_style, mr), mr);
            scene.setProperty(ax_id, "GridAlpha", Value::scalar(b.grid_alpha, mr), mr);
        } else if (cls == gfx::ClassId::Axes) {
            scene.setProperty(ax_id, "XGrid", Value::fromString(b.x_grid ? "on" : "off", mr), mr);
            scene.setProperty(ax_id, "YGrid", Value::fromString(b.y_grid ? "on" : "off", mr), mr);
            scene.setProperty(ax_id, "ZGrid", Value::fromString(b.z_grid ? "on" : "off", mr), mr);
            scene.setProperty(ax_id, "XMinorGrid", Value::fromString(b.x_minor_grid ? "on" : "off", mr), mr);
            scene.setProperty(ax_id, "YMinorGrid", Value::fromString(b.y_minor_grid ? "on" : "off", mr), mr);
            scene.setProperty(ax_id, "ZMinorGrid", Value::fromString(b.z_minor_grid ? "on" : "off", mr), mr);
            if (!b.grid_line_style.empty()) scene.setProperty(ax_id, "GridLineStyle", Value::fromString(b.grid_line_style, mr), mr);
            if (!b.minor_grid_line_style.empty()) scene.setProperty(ax_id, "MinorGridLineStyle", Value::fromString(b.minor_grid_line_style, mr), mr);
            scene.setProperty(ax_id, "GridAlpha", Value::scalar(b.grid_alpha, mr), mr);
        }
    }
    if (cat == 0u || cat == 5u) { // All / Decoration
        if (cls == gfx::ClassId::HeatmapChart) {
            ae.ui.heatmap_title_vis = true;
            ae.ui.heatmap_xlabel_vis = true;
            ae.ui.heatmap_ylabel_vis = true;
            if (scene.hasProperty(ax_id, "Title")) scene.setProperty(ax_id, "Title", Value::fromString(b.hm_title, mr), mr);
            if (scene.hasProperty(ax_id, "XLabel")) scene.setProperty(ax_id, "XLabel", Value::fromString(b.hm_xlabel, mr), mr);
            if (scene.hasProperty(ax_id, "YLabel")) scene.setProperty(ax_id, "YLabel", Value::fromString(b.hm_ylabel, mr), mr);
            scene.setProperty(ax_id, "ColorbarVisible", Value::fromString(b.colorbar_vis ? "on" : "off", mr), mr);
            scene.setProperty(ax_id, "CellLabelVisible", Value::fromString(b.cell_label_vis ? "on" : "off", mr), mr);
        } else {
            if (const gfx::NodeId id = scene.decorationId(ax_id, gfx::DecorationSlot::Title); id != gfx::kInvalidNodeId) {
                scene.setProperty(id, "Visible", Value::fromString(b.title_vis ? "on" : "off", mr), mr);
            }
            if (const gfx::NodeId id = scene.decorationId(ax_id, gfx::DecorationSlot::XLabel); id != gfx::kInvalidNodeId) {
                scene.setProperty(id, "Visible", Value::fromString(b.xlabel_vis ? "on" : "off", mr), mr);
            }
            if (const gfx::NodeId id = scene.decorationId(ax_id, gfx::DecorationSlot::YLabel); id != gfx::kInvalidNodeId) {
                scene.setProperty(id, "Visible", Value::fromString(b.ylabel_vis ? "on" : "off", mr), mr);
            }
            if (const gfx::NodeId id = scene.decorationId(ax_id, gfx::DecorationSlot::YLabelRight); id != gfx::kInvalidNodeId) {
                scene.setProperty(id, "Visible", Value::fromString(b.y2label_vis ? "on" : "off", mr), mr);
            }
            if (const gfx::NodeId id = scene.decorationId(ax_id, gfx::DecorationSlot::ZLabel); id != gfx::kInvalidNodeId) {
                scene.setProperty(id, "Visible", Value::fromString(b.zlabel_vis ? "on" : "off", mr), mr);
            }
            if (const gfx::NodeId lg = scene.decorationId(ax_id, gfx::DecorationSlot::Legend); lg != gfx::kInvalidNodeId) {
                scene.setProperty(lg, "Visible", Value::fromString(b.had_legend && b.legend_vis ? "on" : "off", mr), mr);
                scene.setProperty(lg, "Box", Value::fromString(b.legend_box ? "on" : "off", mr), mr);
                if (!b.legend_loc.empty()) scene.setProperty(lg, "Location", Value::fromString(b.legend_loc, mr), mr);
            }
            if (const gfx::NodeId cb = scene.decorationId(ax_id, gfx::DecorationSlot::ColorBar); cb != gfx::kInvalidNodeId) {
                scene.setProperty(cb, "Visible", Value::fromString(b.had_colorbar && b.colorbar_vis ? "on" : "off", mr), mr);
                if (!b.colorbar_loc.empty()) scene.setProperty(cb, "Location", Value::fromString(b.colorbar_loc, mr), mr);
            }
        }
    }
    if (cat == 0u || cat == 6u) { // All / Theme
        if (!b.color_order.isEmpty() && scene.hasProperty(ax_id, "ColorOrder")) {
            scene.setProperty(ax_id, "ColorOrder", b.color_order, mr);
        }
        worker_detail::restoreSeriesColorsBaseline(scene, b, mr);
    }
    if (cat == 0u || cat == 7u) { // All / Colormap
        if (b.has_explicit_axes_cmap && !b.axes_cmap.isEmpty() && scene.hasProperty(ax_id, "Colormap")) {
            scene.setProperty(ax_id, "Colormap", b.axes_cmap, mr);
        } else if (!b.fig_cmap.isEmpty() && scene.hasProperty(fig_id, "Colormap") && is_fig_scope) {
            scene.setProperty(fig_id, "Colormap", b.fig_cmap, mr);
        } else if (!b.colormap_name.empty() && scene.hasProperty(ax_id, "Colormap")) {
            const Value cm = worker_detail::buildColormapValue256(b.colormap_name.as_ref(), b.colormap_reversed, mr);
            if (!cm.isEmpty()) scene.setProperty(ax_id, "Colormap", cm, mr);
        }
        ae.ui.has_colormap_meta = false;
        ae.ui.colormap_name = b.colormap_name.clone();
        ae.ui.colormap_reversed = b.colormap_reversed;
        if (cls == gfx::ClassId::HeatmapChart) {
            if (!b.clim.isEmpty()) scene.setProperty(ax_id, "ColorLimits", b.clim, mr);
        } else if (scene.hasProperty(ax_id, "CLimMode")) {
            if (worker_detail::eqNoCase(b.clim_mode.as_ref(), "manual") && !b.clim.isEmpty()) {
                scene.setProperty(ax_id, "CLim", b.clim, mr);
            } else {
                scene.setProperty(ax_id, "CLimMode", Value::fromString("auto", mr), mr);
                scene.recomputeAxesAutoLimits(ax_id, mr);
            }
        }
    }
}

} // namespace numkit::ide::worker_detail
