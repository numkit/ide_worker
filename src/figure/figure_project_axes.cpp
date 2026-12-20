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
    const AxesUiMeta hm_meta = queryAxesUiMeta(scene, hm_id);
    if (scene.hasProperty(hm_id, "Title")) ax.title = propStr(scene, hm_id, "Title", mr);
    if (ax.title.empty() && !hm_meta.heatmap_title_saved.empty()) ax.title = hm_meta.heatmap_title_saved.clone();
    ax.title_visible = hm_meta.heatmap_title_vis;
    if (scene.hasProperty(hm_id, "XLabel")) ax.xlabel = propStr(scene, hm_id, "XLabel", mr);
    if (ax.xlabel.empty() && !hm_meta.heatmap_xlabel_saved.empty()) ax.xlabel = hm_meta.heatmap_xlabel_saved.clone();
    ax.xlabel_visible = hm_meta.heatmap_xlabel_vis;
    if (scene.hasProperty(hm_id, "YLabel")) ax.ylabel = propStr(scene, hm_id, "YLabel", mr);
    if (ax.ylabel.empty() && !hm_meta.heatmap_ylabel_saved.empty()) ax.ylabel = hm_meta.heatmap_ylabel_saved.clone();
    ax.ylabel_visible = hm_meta.heatmap_ylabel_vis;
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
    if (hm_meta.has_aspect_preset) {
        ax.aspect_preset = hm_meta.aspect_preset;
    }

    buildColormapLut256(scene, hm_id, fig_id, mr, ax.colormap_lut, ax.colormap_name, ax.colormap_reversed);
    if (hm_meta.has_colormap_meta) {
        if (!hm_meta.colormap_name.empty()) ax.colormap_name = hm_meta.colormap_name.clone();
        ax.colormap_reversed = hm_meta.colormap_reversed;
    }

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
    const Value* explicit_cl = scene.peekExplicitProperty(hm_id, "ColorLimits");
    ax.clim_auto = (explicit_cl == nullptr || explicit_cl->isEmpty());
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
    if (!scene.hasNode(ax_id)) return;

    dst.node_id = ax_id;
    dst.polar = (scene.classOf(ax_id) == gfx::ClassId::PolarAxes);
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

    if (const gfx::NodeId tid = scene.decorationId(ax_id, gfx::DecorationSlot::Title); tid != gfx::kInvalidNodeId) {
        dst.title = propDisplayText(scene, tid, "String", mr);
        dst.title_visible = !eqNoCase(propStr(scene, tid, "Visible", mr).as_ref(), "off");
    }
    if (const gfx::NodeId stid = scene.decorationId(ax_id, gfx::DecorationSlot::Subtitle); stid != gfx::kInvalidNodeId) {
        dst.subtitle = propDisplayText(scene, stid, "String", mr);
    }

    const keel::f64 fs = scene.fontSizeInPoints(ax_id, mr);
    dst.font_size = keel::as<keel::f32>((keel::is_finite(fs) && fs > 0.0) ? fs : 10.0);
    dst.font_bold = eqNoCase(propStr(scene, ax_id, "FontWeight", mr).as_ref(), "bold");
    dst.font_italic = eqNoCase(propStr(scene, ax_id, "FontAngle", mr).as_ref(), "italic");
    dst.line_width = keel::as<keel::f32>(keel::max(0.5, propScalar(scene, ax_id, "LineWidth", mr, 0.75)));

    auto readLim = [&](gfx::NodeId id, keel::StringRef prop, keel::f64& lo_out, keel::f64& hi_out) -> bool {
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
        dst.y_reverse = eqNoCase(propStr(scene, ax_id, "RDir", mr).as_ref(), "reverse");
        if (scene.hasProperty(ax_id, "ThetaZeroLocation")) {
            dst.theta_zero_loc = propStr(scene, ax_id, "ThetaZeroLocation", mr);
            dst.theta_zero_loc.to_ascii_lower_in_place();
        }
        dst.x_grid = !scene.hasProperty(ax_id, "ThetaGrid") || eqNoCase(propStr(scene, ax_id, "ThetaGrid", mr).as_ref(), "on");
        dst.y_grid = !scene.hasProperty(ax_id, "RGrid") || eqNoCase(propStr(scene, ax_id, "RGrid", mr).as_ref(), "on");
        dst.x_minor_grid = eqNoCase(propStr(scene, ax_id, "ThetaMinorGrid", mr).as_ref(), "on");
        dst.y_minor_grid = eqNoCase(propStr(scene, ax_id, "RMinorGrid", mr).as_ref(), "on");
        dst.grid_minor = dst.x_minor_grid || dst.y_minor_grid;
        if (scene.hasProperty(ax_id, "GridLineStyle")) {
            dst.grid_line_style = parseWireLineStyle(propStr(scene, ax_id, "GridLineStyle", mr).as_ref());
        }
        if (scene.hasProperty(ax_id, "MinorGridLineStyle")) {
            dst.minor_grid_line_style = parseWireLineStyle(propStr(scene, ax_id, "MinorGridLineStyle", mr).as_ref());
        }
        if (scene.hasProperty(ax_id, "GridAlpha")) {
            const keel::f64 ga = propScalar(scene, ax_id, "GridAlpha", mr, 0.15);
            if (keel::is_finite(ga)) dst.grid_alpha = keel::as<keel::f32>(keel::clamp(ga, 0.04, 0.65));
        }
    } else {
        if (const gfx::NodeId xlbl = scene.decorationId(ax_id, gfx::DecorationSlot::XLabel); xlbl != gfx::kInvalidNodeId) {
            dst.xlabel = propDisplayText(scene, xlbl, "String", mr);
            dst.xlabel_visible = !eqNoCase(propStr(scene, xlbl, "Visible", mr).as_ref(), "off");
        }
        if (const gfx::NodeId ylbl = scene.decorationId(ax_id, gfx::DecorationSlot::YLabel); ylbl != gfx::kInvalidNodeId) {
            dst.ylabel = propDisplayText(scene, ylbl, "String", mr);
            dst.ylabel_visible = !eqNoCase(propStr(scene, ylbl, "Visible", mr).as_ref(), "off");
        }
        if (const gfx::NodeId yrlbl = scene.decorationId(ax_id, gfx::DecorationSlot::YLabelRight); yrlbl != gfx::kInvalidNodeId) {
            dst.ylabel2 = propDisplayText(scene, yrlbl, "String", mr);
            dst.y2label_visible = !eqNoCase(propStr(scene, yrlbl, "Visible", mr).as_ref(), "off");
            dst.yy_enabled = true;
        }
        if (const gfx::NodeId zlbl = scene.decorationId(ax_id, gfx::DecorationSlot::ZLabel); zlbl != gfx::kInvalidNodeId) {
            dst.zlabel = propDisplayText(scene, zlbl, "String", mr);
            dst.zlabel_visible = !eqNoCase(propStr(scene, zlbl, "Visible", mr).as_ref(), "off");
        }

        const gfx::NodeId y_left_id = scene.rulerId(ax_id, 'y');
        const gfx::NodeId y_right_id = scene.rulerId(ax_id, 'Y');
        if (y_right_id != gfx::kInvalidNodeId) {
            dst.yy_enabled = true;
            keel::discard(readLim(y_right_id, "Limits", dst.y2_lo, dst.y2_hi));
            dst.y2_log = eqNoCase(propStr(scene, y_right_id, "Scale", mr).as_ref(), "log");
            dst.has_y_right_color = extractWireRgb(scene.getProperty(y_right_id, "Color", mr), dst.y_right_color);
            if (y_left_id != gfx::kInvalidNodeId) {
                dst.has_y_left_color = extractWireRgb(scene.getProperty(y_left_id, "Color", mr), dst.y_left_color);
            }
        }

        dst.x_log = eqNoCase(propStr(scene, ax_id, "XScale", mr).as_ref(), "log");
        dst.y_log = (dst.yy_enabled && y_left_id != gfx::kInvalidNodeId)
            ? eqNoCase(propStr(scene, y_left_id, "Scale", mr).as_ref(), "log")
            : eqNoCase(propStr(scene, ax_id, "YScale", mr).as_ref(), "log");
        dst.z_log = eqNoCase(propStr(scene, ax_id, "ZScale", mr).as_ref(), "log");

        dst.x_reverse = eqNoCase(propStr(scene, ax_id, "XDir", mr).as_ref(), "reverse");
        dst.y_reverse = eqNoCase(propStr(scene, ax_id, "YDir", mr).as_ref(), "reverse");
        dst.z_reverse = eqNoCase(propStr(scene, ax_id, "ZDir", mr).as_ref(), "reverse");

        dst.box_on = !eqNoCase(propStr(scene, ax_id, "Box", mr).as_ref(), "off");
        dst.x_grid = eqNoCase(propStr(scene, ax_id, "XGrid", mr).as_ref(), "on");
        dst.y_grid = eqNoCase(propStr(scene, ax_id, "YGrid", mr).as_ref(), "on");
        dst.z_grid = eqNoCase(propStr(scene, ax_id, "ZGrid", mr).as_ref(), "on");
        dst.x_minor_grid = eqNoCase(propStr(scene, ax_id, "XMinorGrid", mr).as_ref(), "on");
        dst.y_minor_grid = eqNoCase(propStr(scene, ax_id, "YMinorGrid", mr).as_ref(), "on");
        dst.z_minor_grid = eqNoCase(propStr(scene, ax_id, "ZMinorGrid", mr).as_ref(), "on");
        dst.grid_minor = dst.x_minor_grid || dst.y_minor_grid || dst.z_minor_grid;
        if (scene.hasProperty(ax_id, "GridLineStyle")) {
            dst.grid_line_style = parseWireLineStyle(propStr(scene, ax_id, "GridLineStyle", mr).as_ref());
        }
        if (scene.hasProperty(ax_id, "MinorGridLineStyle")) {
            dst.minor_grid_line_style = parseWireLineStyle(propStr(scene, ax_id, "MinorGridLineStyle", mr).as_ref());
        }
        if (scene.hasProperty(ax_id, "GridAlpha")) {
            const keel::f64 ga = propScalar(scene, ax_id, "GridAlpha", mr, 0.15);
            if (keel::is_finite(ga)) dst.grid_alpha = keel::as<keel::f32>(keel::clamp(ga, 0.04, 0.65));
        }
        dst.tight_limits = eqNoCase(propStr(scene, ax_id, "XLimitMethod", mr).as_ref(), "tight") &&
                           eqNoCase(propStr(scene, ax_id, "YLimitMethod", mr).as_ref(), "tight");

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
        if (dst.yy_enabled && y_left_id != gfx::kInvalidNodeId) {
            keel::discard(readLim(y_left_id, "Limits", dst.y_lo, dst.y_hi));
        } else {
            keel::discard(readLim(ax_id, "YLim", dst.y_lo, dst.y_hi));
        }
        keel::discard(readLim(ax_id, "ZLim", dst.z_lo, dst.z_hi));
        keel::discard(readLim(ax_id, "CLim", dst.c_lo, dst.c_hi));

        const gfx::AxesBoundsFlags bflags = scene.axesBoundsFlags(ax_id);
        dst.auto_x_lo = bflags.anyX ? bflags.xMin : dst.x_lo;
        dst.auto_x_hi = (bflags.anyX && bflags.xMax > bflags.xMin) ? bflags.xMax : dst.x_hi;
        dst.auto_y_lo = bflags.anyY ? bflags.yMin : dst.y_lo;
        dst.auto_y_hi = (bflags.anyY && bflags.yMax > bflags.yMin) ? bflags.yMax : dst.y_hi;
        dst.auto_y2_lo = dst.y2_lo;
        dst.auto_y2_hi = dst.y2_hi;
        dst.auto_z_lo = bflags.anyZ ? bflags.zMin : dst.z_lo;
        dst.auto_z_hi = (bflags.anyZ && bflags.zMax > bflags.zMin) ? bflags.zMax : dst.z_hi;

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

    const AxesUiMeta ax_meta = queryAxesUiMeta(scene, ax_id);
    if (ax_meta.has_aspect_preset) {
        dst.aspect_preset = ax_meta.aspect_preset;
    } else if (dst.has_data_aspect && dst.tight_limits && keel::abs(dst.dar_x - dst.dar_y) < 1e-6) {
        dst.aspect_preset = 4u; // Image
    } else if (dst.has_data_aspect && keel::abs(dst.dar_x - dst.dar_y) < 1e-6) {
        dst.aspect_preset = 1u; // Equal
    } else if (dst.has_pba && keel::abs(dst.pba_x - dst.pba_y) < 1e-6) {
        dst.aspect_preset = 2u; // Square
    } else if (dst.tight_limits) {
        dst.aspect_preset = 3u; // Tight
    } else {
        dst.aspect_preset = 0u; // Auto
    }

    buildColormapLut256(scene, ax_id, fig_id, mr, dst.colormap_lut, dst.colormap_name, dst.colormap_reversed);
    if (ax_meta.has_colormap_meta) {
        if (!ax_meta.colormap_name.empty()) dst.colormap_name = ax_meta.colormap_name.clone();
        dst.colormap_reversed = ax_meta.colormap_reversed;
    }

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
    if (const gfx::NodeId cb_id = scene.decorationId(ax_id, gfx::DecorationSlot::ColorBar); cb_id != gfx::kInvalidNodeId) {
        dst.colorbar_visible = !eqNoCase(propStr(scene, cb_id, "Visible", mr).as_ref(), "off");
        if (dst.colorbar_visible) {
            dst.colorbar_location = propStr(scene, cb_id, "Location", mr);
            dst.colorbar_location.to_ascii_lower_in_place();
            if (dst.colorbar_location.empty()) dst.colorbar_location = keel::String::from("eastoutside");
            if (const gfx::NodeId cbl_id = scene.decorationId(cb_id, gfx::DecorationSlot::XLabel); cbl_id != gfx::kInvalidNodeId) {
                dst.colorbar_label = propDisplayText(scene, cbl_id, "String", mr);
            }
        }
    }

    const bool manual_clim = eqNoCase(propStr(scene, ax_id, "CLimMode", mr).as_ref(), "manual");
    dst.clim_auto = !manual_clim;
    bool auto_clim_set = (dst.c_hi > dst.c_lo && (manual_clim || scene.axesBoundsFlags(ax_id).anyC));

    // Cache axes ColorOrder rows once for auto-cycled SeriesIndex detection.
    keel::Array<WireRgb> ax_order_rgb;
    if (scene.hasProperty(ax_id, "ColorOrder")) {
        const Value co = scene.getProperty(ax_id, "ColorOrder", mr);
        if (co.isNumeric() && co.dims().cols() == 3u && co.dims().rows() > 0u) {
            const keel::usize nRows = co.dims().rows();
            keel::ArenaTemp scratch = keel::get_scratch(mr);
            const keel::ArrayRef<keel::f64> cov = coerce::viewDouble(co, scratch);
            ax_order_rgb.resize(nRows);
            for (keel::usize r = 0u; r < nRows; ++r) {
                ax_order_rgb[r] = WireRgb(
                    clampByte01(cov[r + 0u * nRows]),
                    clampByte01(cov[r + 1u * nRows]),
                    clampByte01(cov[r + 2u * nRows])
                );
            }
        }
    }

    // Project all chart children with LOD decimation
    const keel::ArrayRef<gfx::NodeId> ax_children = scene.childIds(ax_id);
    for (keel::usize i = 0u; i < ax_children.size(); ++i) {
        const gfx::NodeId cid = ax_children[i];
        if (!scene.hasNode(cid)) continue;
        const gfx::ClassId ch_cls = scene.classOf(cid);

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
        if (scene.rulerAxisOf(cid) == 'Y') {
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

        if (!projectAxesChildSeries(scene, cid, ch_cls, plot_w_px, auto_clim_set, mr, dst, ds)) {
            continue;
        }
        const keel::i32 s_idx_1 = extractSeriesIndex1Based(scene, cid, mr);
        if (s_idx_1 >= 1 && !ax_order_rgb.empty() &&
            checkSeriesColorMatchesOrder(scene, cid, ch_cls, ax_order_rgb.as_ref(), s_idx_1, mr)) {
            ds.series_index = s_idx_1 - 1;
        }
        dst.series.push_back(keel::move(ds));
    }

    dst.has_3d_content = dst.is_3d || ax_meta.has_3d_content || scene.axesBoundsFlags(ax_id).anyZ;
    if (dst.has_3d_content) {
        recordAxesHas3DContent(scene, ax_id, true);
    }

    // Project Legend entries (linking each entry to its `series_node_id` so clicking legend toggles visibility!)
    if (const gfx::NodeId lg_id = scene.decorationId(ax_id, gfx::DecorationSlot::Legend); lg_id != gfx::kInvalidNodeId) {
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

} // namespace worker_detail

keel::u64 currentSceneGeneration(const StandardEngine& engine) noexcept {
    const gfx::GraphicsScene& scene = numkit::gfx::scene(engine);
    return scene.generation() + worker_detail::uiPatchGeneration(scene);
}

FigureListResponse buildFigureListResponse(const StandardEngine& engine) {
    const gfx::GraphicsScene& scene = numkit::gfx::scene(engine);
    const keel::u64 ui_gen = worker_detail::uiPatchGeneration(scene);
    FigureListResponse resp;
    resp.scene_generation = scene.generation() + ui_gen;
    resp.current_figure_id = scene.currentFigureId();

    if (!scene.hasNode(scene.rootId())) return resp;

    keel::Allocator* mr = scene.allocator();
    const keel::ArrayRef<gfx::NodeId> root_children = scene.childIds(scene.rootId());
    // Iterate in creation order (oldest-first)
    for (keel::usize i = 0u; i < root_children.size(); ++i) {
        const gfx::NodeId fid = root_children[i];
        if (!scene.hasNode(fid) || scene.classOf(fid) != gfx::ClassId::Figure) {
            continue;
        }
        const keel::i32 fig_num = scene.figureNumber(fid);
        WireFigureSummary sum;
        sum.node_id = fid;
        sum.number = (fig_num > 0) ? fig_num : keel::as<keel::i32>(resp.figures.size() + 1u);
        sum.generation = scene.nodeVersion(fid) + ui_gen;
        sum.visible = !scene.hasProperty(fid, "Visible") ||
                      !worker_detail::eqNoCase(worker_detail::propStr(scene, fid, "Visible", mr).as_ref(), "off");
        sum.number_title = !scene.hasProperty(fid, "NumberTitle") ||
                           !worker_detail::eqNoCase(worker_detail::propStr(scene, fid, "NumberTitle", mr).as_ref(), "off");
        if (scene.hasProperty(fid, "Name")) {
            sum.name = worker_detail::propStr(scene, fid, "Name", mr);
        }
        sum.display_title = worker_detail::makeFigureDisplayTitle(sum.number, sum.number_title, sum.name.as_ref());
        sum.axes_count = worker_detail::countFigureAxes(scene, fid);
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
    worker_detail::reconcileFigureStylesAfterEngineMutation(scene, mr);

    gfx::NodeId fig_id = req.fig_node_id;
    if (fig_id == gfx::kInvalidNodeId || !scene.hasNode(fig_id)) {
        // Also allow passing positive figureNumber if node_id wasn't resolved yet
        if (req.fig_node_id > 0) {
            fig_id = scene.findFigureByNumber(req.fig_node_id);
        }
        if (fig_id == gfx::kInvalidNodeId) {
            fig_id = scene.currentFigureId();
        }
    }

    if (!scene.hasNode(fig_id) || scene.classOf(fig_id) != gfx::ClassId::Figure) {
        resp.ok = false;
        resp.error_msg = keel::String::from("Figure not found");
        return resp;
    }

    const keel::i32 fig_num = scene.figureNumber(fig_id);
    resp.ok = true;
    resp.fig_node_id = fig_id;
    resp.fig_number = (fig_num > 0) ? fig_num : 1;
    resp.current_axes_id = scene.currentAxesId(fig_id);
    resp.scene_generation = scene.generation() + worker_detail::uiPatchGeneration(scene);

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
        keel::discard(worker_detail::extractWireRgb(scene.getProperty(fig_id, "Color", mr), resp.bg_color));
    }
    const bool num_title = !scene.hasProperty(fig_id, "NumberTitle") ||
                           !worker_detail::eqNoCase(worker_detail::propStr(scene, fig_id, "NumberTitle", mr).as_ref(), "off");
    if (scene.hasProperty(fig_id, "Name")) {
        resp.name = worker_detail::propStr(scene, fig_id, "Name", mr);
    }
    resp.display_title = worker_detail::makeFigureDisplayTitle(resp.fig_number, num_title, resp.name.as_ref());

    const worker_detail::FigureUiMeta fig_meta = worker_detail::queryFigureUiMeta(scene, fig_id);
    resp.canvas_theme = fig_meta.canvas_theme;
    resp.series_palette = fig_meta.series_palette;
    resp.has_custom_series_palette = fig_meta.has_custom_series_palette;

    if (const gfx::NodeId ftitle = scene.decorationId(fig_id, gfx::DecorationSlot::Title); ftitle != gfx::kInvalidNodeId) {
        resp.super_title = worker_detail::propDisplayText(scene, ftitle, "String", mr);
        resp.super_title_visible = !worker_detail::eqNoCase(worker_detail::propStr(scene, ftitle, "Visible", mr).as_ref(), "off");
        const keel::f64 fs = scene.fontSizeInPoints(ftitle, mr);
        if (keel::is_finite(fs) && fs > 0.0) resp.super_title_font_size = keel::as<keel::f32>(fs);
        resp.super_title_bold = worker_detail::eqNoCase(worker_detail::propStr(scene, ftitle, "FontWeight", mr).as_ref(), "bold");
    }

    auto collectAxesNode = [&](gfx::NodeId cid) {
        if (!scene.hasNode(cid)) return;
        const gfx::ClassId ccls = scene.classOf(cid);
        if (ccls == gfx::ClassId::Axes || ccls == gfx::ClassId::PolarAxes) {
            WireAxesData ax;
            worker_detail::projectStandardAxes(scene, cid, fig_id, req, mr, ax);
            resp.axes.push_back(keel::move(ax));
        } else if (ccls == gfx::ClassId::HeatmapChart) {
            WireAxesData ax;
            worker_detail::projectHeatmapAxes(scene, cid, fig_id, mr, ax);
            resp.axes.push_back(keel::move(ax));
        }
    };

    const keel::ArrayRef<gfx::NodeId> fig_children = scene.childIds(fig_id);
    for (keel::usize i = 0u; i < fig_children.size(); ++i) {
        const gfx::NodeId cid = fig_children[i];
        if (!scene.hasNode(cid)) continue;
        const gfx::ClassId ch_cls = scene.classOf(cid);
        if (ch_cls == gfx::ClassId::Axes ||
            ch_cls == gfx::ClassId::PolarAxes ||
            ch_cls == gfx::ClassId::HeatmapChart) {
            collectAxesNode(cid);
        } else if (ch_cls == gfx::ClassId::TiledChartLayout) {
            if (resp.super_title.empty()) {
                if (const gfx::NodeId ttitle = scene.decorationId(cid, gfx::DecorationSlot::Title); ttitle != gfx::kInvalidNodeId) {
                    resp.super_title = worker_detail::propDisplayText(scene, ttitle, "String", mr);
                    resp.super_title_visible = !worker_detail::eqNoCase(worker_detail::propStr(scene, ttitle, "Visible", mr).as_ref(), "off");
                }
            }
            const keel::ArrayRef<gfx::NodeId> t_children = scene.childIds(cid);
            for (keel::usize j = 0u; j < t_children.size(); ++j) {
                collectAxesNode(t_children[j]);
            }
        } else if (ch_cls == gfx::ClassId::TextBox) {
            if (worker_detail::eqNoCase(worker_detail::propStr(scene, cid, "Visible", mr).as_ref(), "off")) continue;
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
                an.text = worker_detail::propDisplayText(scene, cid, "String", mr);
            }
            const keel::f64 afs = scene.fontSizeInPoints(cid, mr);
            if (keel::is_finite(afs) && afs > 0.0) an.font_size = keel::as<keel::f32>(afs);
            if (scene.hasProperty(cid, "EdgeColor")) {
                keel::discard(worker_detail::extractWireRgb(scene.getProperty(cid, "EdgeColor", mr), an.color));
            }
            if (scene.hasProperty(cid, "BackgroundColor")) {
                an.has_face_color = worker_detail::extractWireRgb(scene.getProperty(cid, "BackgroundColor", mr), an.face_color);
            }
            resp.annotations.push_back(keel::move(an));
        }
    }

    return resp;
}

} // namespace numkit::ide
