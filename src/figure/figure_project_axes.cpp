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
    keel::discard(scene.tryGetAxisLinkInfo(ax_id, dst.link_group_id, dst.link_x, dst.link_y));

    keel::f64 base_pos[4] = {0.0, 0.0, 0.0, 0.0};
    if (scene.tryGetBasePosition(ax_id, base_pos) && base_pos[2] > 0.0 && base_pos[3] > 0.0) {
        dst.pos_left = base_pos[0];
        dst.pos_bottom = base_pos[1];
        dst.pos_width = base_pos[2];
        dst.pos_height = base_pos[3];
        dst.pos_is_outer_slot = true;
    } else if (scene.hasProperty(ax_id, "Position")) {
        const Value pos = scene.getProperty(ax_id, "Position", mr);
        if (pos.isNumeric() && pos.numel() >= 4u) {
            keel::ArenaTemp scratch = keel::get_scratch(mr);
            const keel::ArrayRef<keel::f64> pv = coerce::viewDouble(pos, scratch);
            dst.pos_left = pv[0u];
            dst.pos_bottom = pv[1u];
            dst.pos_width = pv[2u];
            dst.pos_height = pv[3u];
        }
        const gfx::SubplotSlot sp = scene.subplotSlotOf(ax_id);
        dst.pos_is_outer_slot = (sp.rows > 0 && sp.cols > 0 && sp.index > 0);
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
        keel::discard(readLim(ax_id, "CLim", dst.c_lo, dst.c_hi));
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

        if (scene.hasProperty(ax_id, "Clipping")) {
            dst.clip_3d = !eqNoCase(propStr(scene, ax_id, "Clipping", mr).as_ref(), "off");
        }
        if (scene.hasProperty(ax_id, "Projection")) {
            dst.perspective = eqNoCase(propStr(scene, ax_id, "Projection", mr).as_ref(), "perspective");
        }
        if (scene.hasProperty(ax_id, "CameraViewAngle")) {
            const keel::f64 va = propScalar(scene, ax_id, "CameraViewAngle", mr, 6.6086);
            if (keel::is_finite(va) && va > 0.0 && va < 180.0) dst.cam_va = va;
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
        const bool manual_cpos = scene.hasProperty(ax_id, "CameraPositionMode") &&
                                 eqNoCase(propStr(scene, ax_id, "CameraPositionMode", mr).as_ref(), "manual");
        const bool manual_ctgt = scene.hasProperty(ax_id, "CameraTargetMode") &&
                                 eqNoCase(propStr(scene, ax_id, "CameraTargetMode", mr).as_ref(), "manual");
        const bool manual_cup = scene.hasProperty(ax_id, "CameraUpVectorMode") &&
                                eqNoCase(propStr(scene, ax_id, "CameraUpVectorMode", mr).as_ref(), "manual");
        if (manual_cpos || manual_ctgt || manual_cup) {
            dst.has_explicit_camera = true;
            auto readCamVec3 = [&](keel::StringRef prop, keel::f64 out_v[3]) {
                if (!scene.hasProperty(ax_id, prop)) return;
                const Value v = scene.getProperty(ax_id, prop, mr);
                if (v.isNumeric() && v.numel() >= 3u) {
                    keel::ArenaTemp scratch = keel::get_scratch(mr);
                    const auto dv = coerce::viewDouble(v, scratch);
                    out_v[0] = dv[0u]; out_v[1] = dv[1u]; out_v[2] = dv[2u];
                }
            };
            readCamVec3("CameraPosition", dst.cam_pos);
            readCamVec3("CameraTarget", dst.cam_target);
            readCamVec3("CameraUpVector", dst.cam_up);
        }
        dst.is_3d = dst.has_explicit_camera || !(keel::abs(dst.view_az) < 1e-6 && keel::abs(dst.view_el - 90.0) < 1e-6);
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
            dst.is_3d = dst.has_explicit_camera || !(keel::abs(dst.view_az) < 1e-6 && keel::abs(dst.view_el - 90.0) < 1e-6);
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
        if (tryProjectWire3dOrGroupChild(scene, cid, plot_w_px, auto_clim_set, mr, dst)) {
            continue;
        }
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
            if (!le.is_patch) {
                if (s.kind == WireChartKind::Scatter) {
                    le.line_style = WireLineStyle::None;
                }
                if (!s.marker.empty()) {
                    auto sampleScatterRgb = [&]() -> WireRgb {
                        if (s.kind == WireChartKind::Scatter && s.cdata_cols == 3u && s.cdata.size() >= 3u) {
                            return WireRgb(clampByte01(s.cdata[0u]), clampByte01(s.cdata[1u]), clampByte01(s.cdata[2u]));
                        }
                        if (s.kind == WireChartKind::Scatter && s.cdata_cols == 1u && !s.cdata.empty() && !dst.colormap_lut.empty()) {
                            const keel::f64 span = (dst.c_hi > dst.c_lo) ? (dst.c_hi - dst.c_lo) : 1.0;
                            const keel::f64 t = keel::clamp((s.cdata[0u] - dst.c_lo) / span, 0.0, 1.0);
                            const keel::usize idx = keel::min<keel::usize>(
                                dst.colormap_lut.size() - 1u,
                                keel::as<keel::usize>(keel::round_i64(t * keel::as<keel::f64>(dst.colormap_lut.size() - 1u)))
                            );
                            return dst.colormap_lut[idx];
                        }
                        return s.color;
                    };
                    if (s.marker_face_mode == WireColorMode::None) {
                        le.face_mode = WireColorMode::None;
                    } else {
                        le.face_mode = WireColorMode::Fixed;
                        le.face_color = (s.marker_face_mode == WireColorMode::Fixed) ? s.marker_face_color : sampleScatterRgb();
                    }
                    if (s.kind == WireChartKind::Scatter) {
                        if (s.marker_edge_mode == WireColorMode::Fixed) {
                            le.color = s.marker_edge_color;
                        } else if (s.marker_edge_mode == WireColorMode::None) {
                            le.color = le.face_color;
                            le.line_width = 0.0f;
                        } else {
                            le.color = sampleScatterRgb();
                        }
                    }
                }
            }
            dst.legend_entries.push_back(keel::move(le));
        }
    }
}

} // namespace worker_detail

} // namespace numkit::ide

