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

#include <numkit/graphics/graphics_handle.hpp>
#include <numkit/graphics/graphics_scene.hpp>
#include <numkit/m_ui.hpp>
#include <numkit/value/cell_ops.hpp>
#include <numkit/value/coercions.hpp>
#include <numkit/value/string_ops.hpp>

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
    extractGrid2DDownsampled(Value(), Value(), cd, Value(), 512u, ds, false, false, false, 1.0, 0.0, 1.0, 0.0, &scene, hm_id);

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


} // namespace worker_detail

keel::u64 currentSceneGeneration(const Engine& engine) noexcept {
    const gfx::GraphicsScene& scene = numkit::gfx::scene(engine);
    return scene.generation() + worker_detail::uiPatchGeneration(scene) + m_ui::uiStateGeneration(engine);
}

FigureListResponse buildFigureListResponse(const Engine& engine) {
    const gfx::GraphicsScene& scene = numkit::gfx::scene(engine);
    worker_detail::pruneGrid2DCacheForScene(scene);
    const keel::u64 ui_gen = worker_detail::uiPatchGeneration(scene) + m_ui::uiStateGeneration(engine);
    FigureListResponse resp;
    resp.scene_generation = scene.generation() + ui_gen;
    resp.current_figure_id = scene.currentFigureId();
    resp.figure_raise_serial = scene.figureRaiseSerial();
    resp.raised_figure_id = scene.lastRaisedFigureId();
    resp.raised_force_show = scene.lastRaisedForceShow();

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
    Engine& engine,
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
    resp.scene_generation = scene.generation() + worker_detail::uiPatchGeneration(scene) + m_ui::uiStateGeneration(engine);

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
    if (resp.canvas_theme == 0u && scene.peekExplicitProperty(fig_id, "Color") == nullptr && scene.hasProperty(fig_id, "Theme")) {
        const gfx::NodeId tid = graphicsHandleIdOf(scene.getProperty(fig_id, "Theme", mr));
        if (tid > 0 && scene.hasNode(tid) &&
            worker_detail::eqNoCase(worker_detail::propStr(scene, tid, "BaseColorStyle", mr).as_ref(), "dark")) {
            resp.canvas_theme = 2u;
            resp.bg_color = WireRgb(32u, 32u, 32u);
        }
    }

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
            if (scene.hasProperty(cid, "Tag")) {
                keel::String tag = worker_detail::propStr(scene, cid, "Tag", mr);
                tag.to_ascii_lower_in_place();
                if (tag == "textbox" || tag == "rectangle" || tag == "ellipse" ||
                    tag == "line" || tag == "arrow" || tag == "textarrow") {
                    an.shape_type = keel::move(tag);
                }
            }
            an.x1 = pv[0u];
            an.y1 = pv[1u];
            an.x2 = an.x1 + pv[2u];
            an.y2 = an.y1 + pv[3u];
            if (scene.hasProperty(cid, "String")) {
                an.text = worker_detail::propDisplayText(scene, cid, "String", mr);
            }
            const keel::f64 afs = scene.fontSizeInPoints(cid, mr);
            if (keel::is_finite(afs) && afs > 0.0) an.font_size = keel::as<keel::f32>(afs);
            if (scene.hasProperty(cid, "FontWeight")) {
                an.font_bold = worker_detail::eqNoCase(worker_detail::propStr(scene, cid, "FontWeight", mr).as_ref(), "bold");
            }
            if (scene.hasProperty(cid, "FontAngle")) {
                an.font_italic = worker_detail::eqNoCase(worker_detail::propStr(scene, cid, "FontAngle", mr).as_ref(), "italic");
            }
            if (scene.hasProperty(cid, "EdgeColor")) {
                const Value ec = scene.getProperty(cid, "EdgeColor", mr);
                if (ec.isText() && worker_detail::eqNoCase(worker_detail::safeValueToString(ec).as_ref(), "none")) {
                    an.has_edge = false;
                } else {
                    an.has_edge = worker_detail::extractWireRgb(ec, an.color);
                }
            }
            if (scene.hasProperty(cid, "BackgroundColor")) {
                an.has_face_color = worker_detail::extractWireRgb(scene.getProperty(cid, "BackgroundColor", mr), an.face_color);
            }
            if (scene.hasProperty(cid, "HorizontalAlignment")) {
                const keel::String ha = worker_detail::propStr(scene, cid, "HorizontalAlignment", mr);
                if (worker_detail::eqNoCase(ha.as_ref(), "center")) an.halign = 1u;
                else if (worker_detail::eqNoCase(ha.as_ref(), "right")) an.halign = 2u;
                else an.halign = 0u;
            }
            if (scene.hasProperty(cid, "VerticalAlignment")) {
                const keel::String va = worker_detail::propStr(scene, cid, "VerticalAlignment", mr);
                if (worker_detail::eqNoCase(va.as_ref(), "top")) an.valign = 0u;
                else if (worker_detail::eqNoCase(va.as_ref(), "bottom")) an.valign = 2u;
                else an.valign = 1u;
            }
            resp.annotations.push_back(keel::move(an));
        }
    }

    worker_detail::projectUiFigureSubtree(engine, scene, fig_id, req, mr, resp);

    for (keel::usize i = 0u; i < resp.axes.size(); ++i) {
        if (resp.axes[i].polar || resp.axes[i].link_group_id < 0) continue;
        if (resp.axes[i].link_x) {
            bool valid = false;
            keel::f64 u_lo = 0.0;
            keel::f64 u_hi = 0.0;
            for (keel::usize j = 0u; j < resp.axes.size(); ++j) {
                if (resp.axes[j].polar || resp.axes[j].link_group_id != resp.axes[i].link_group_id || !resp.axes[j].link_x) continue;
                const keel::f64 a_lo = resp.axes[j].auto_x_lo;
                const keel::f64 a_hi = resp.axes[j].auto_x_hi;
                if (!keel::is_finite(a_lo) || !keel::is_finite(a_hi) || !(a_hi > a_lo)) continue;
                if (resp.axes[i].x_log && !(a_lo > 0.0)) continue;
                if (!valid) { u_lo = a_lo; u_hi = a_hi; valid = true; }
                else { u_lo = keel::min(u_lo, a_lo); u_hi = keel::max(u_hi, a_hi); }
            }
            if (valid && u_hi > u_lo) {
                resp.axes[i].auto_x_lo = u_lo;
                resp.axes[i].auto_x_hi = u_hi;
            }
        }
        if (resp.axes[i].link_y) {
            bool valid = false;
            keel::f64 u_lo = 0.0;
            keel::f64 u_hi = 0.0;
            for (keel::usize j = 0u; j < resp.axes.size(); ++j) {
                if (resp.axes[j].polar || resp.axes[j].link_group_id != resp.axes[i].link_group_id || !resp.axes[j].link_y) continue;
                const keel::f64 a_lo = resp.axes[j].auto_y_lo;
                const keel::f64 a_hi = resp.axes[j].auto_y_hi;
                if (!keel::is_finite(a_lo) || !keel::is_finite(a_hi) || !(a_hi > a_lo)) continue;
                if (resp.axes[i].y_log && !(a_lo > 0.0)) continue;
                if (!valid) { u_lo = a_lo; u_hi = a_hi; valid = true; }
                else { u_lo = keel::min(u_lo, a_lo); u_hi = keel::max(u_hi, a_hi); }
            }
            if (valid && u_hi > u_lo) {
                resp.axes[i].auto_y_lo = u_lo;
                resp.axes[i].auto_y_hi = u_hi;
            }
        }
    }

    return resp;
}

} // namespace numkit::ide
