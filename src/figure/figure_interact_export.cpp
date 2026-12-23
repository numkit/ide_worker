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

namespace numkit::ide {

namespace worker_detail {

void syncLinkedAutoLimitsAfterReset(
    gfx::GraphicsScene& scene,
    gfx::NodeId fig_id,
    gfx::NodeId ax_id,
    bool reset_x,
    bool reset_y,
    keel::Allocator* mr
) {
    if (!reset_x && !reset_y) return;
    if (!scene.hasNode(ax_id) || scene.classOf(ax_id) != gfx::ClassId::Axes) return;

    keel::i32 grp_id = -1;
    bool lx = false;
    bool ly = false;
    if (!scene.tryGetAxisLinkInfo(ax_id, grp_id, lx, ly) || grp_id < 0) return;

    const gfx::NodeId eff_fig = (fig_id != gfx::kInvalidNodeId && scene.hasNode(fig_id))
        ? fig_id
        : scene.containingFigure(ax_id);
    if (eff_fig == gfx::kInvalidNodeId || !scene.hasNode(eff_fig)) return;

    keel::Array<gfx::NodeId> members;
    auto collectAxes = [&](gfx::NodeId cid) {
        if (!scene.hasNode(cid) || scene.classOf(cid) != gfx::ClassId::Axes) return;
        keel::i32 o_grp = -1;
        bool o_lx = false;
        bool o_ly = false;
        if (scene.tryGetAxisLinkInfo(cid, o_grp, o_lx, o_ly) && o_grp == grp_id) {
            members.push_back(cid);
        }
    };
    const keel::ArrayRef<gfx::NodeId> f_ch = scene.childIds(eff_fig);
    for (keel::usize i = 0u; i < f_ch.size(); ++i) {
        const gfx::NodeId cid = f_ch[i];
        if (!scene.hasNode(cid)) continue;
        if (scene.classOf(cid) == gfx::ClassId::Axes) {
            collectAxes(cid);
        } else if (scene.classOf(cid) == gfx::ClassId::TiledChartLayout) {
            const keel::ArrayRef<gfx::NodeId> t_ch = scene.childIds(cid);
            for (keel::usize j = 0u; j < t_ch.size(); ++j) {
                collectAxes(t_ch[j]);
            }
        }
    }
    if (members.size() < 2u) return;

    auto unifyAxis = [&](bool is_x) {
        const keel::StringRef mode_prop = is_x ? "XLimMode" : "YLimMode";
        const keel::StringRef lim_prop = is_x ? "XLim" : "YLim";
        const Value auto_v = Value::fromString("auto", mr);
        for (keel::usize i = 0u; i < members.size(); ++i) {
            const gfx::NodeId mid = members[i];
            if (!is_x && scene.rulerId(mid, 'Y') != gfx::kInvalidNodeId) {
                if (const gfx::NodeId yl = scene.rulerId(mid, 'y'); yl != gfx::kInvalidNodeId) {
                    scene.setProperty(yl, "LimitsMode", auto_v, mr);
                }
            } else {
                scene.setProperty(mid, mode_prop, auto_v, mr);
            }
            scene.recomputeAxesAutoLimits(mid, mr);
        }
        bool valid = false;
        keel::f64 u_lo = 0.0;
        keel::f64 u_hi = 0.0;
        keel::ArenaTemp scratch = keel::get_scratch(mr);
        for (keel::usize i = 0u; i < members.size(); ++i) {
            const Value lv = scene.getProperty(members[i], lim_prop, mr);
            if (!lv.isNumeric() || lv.numel() < 2u) continue;
            const keel::ArrayRef<keel::f64> lvv = coerce::viewDouble(lv, scratch);
            if (lvv.size() < 2u || !keel::is_finite(lvv[0u]) || !keel::is_finite(lvv[1u]) || !(lvv[1u] > lvv[0u])) continue;
            if (!valid) { u_lo = lvv[0u]; u_hi = lvv[1u]; valid = true; }
            else { u_lo = keel::min(u_lo, lvv[0u]); u_hi = keel::max(u_hi, lvv[1u]); }
        }
        if (valid && u_hi > u_lo) {
            Value pair = Value::matrix(1u, 2u, ValueType::DOUBLE, mr);
            pair.dataMut<keel::f64>()[0u] = u_lo;
            pair.dataMut<keel::f64>()[1u] = u_hi;
            scene.setProperty(ax_id, lim_prop, pair, mr);
        }
    };

    if (reset_x && lx) unifyAxis(true);
    if (reset_y && ly) unifyAxis(false);
}

} // namespace worker_detail

FigureInteractResponse handleFigureInteract(
    StandardEngine& engine,
    const FigureInteractRequest& req
) {
    FigureInteractResponse resp;
    gfx::GraphicsScene& scene = numkit::gfx::scene(engine);
    keel::Allocator* mr = engine.allocator();
    worker_detail::reconcileFigureStylesAfterEngineMutation(scene, mr);

    auto makePair = [&](keel::f64 a, keel::f64 b) -> Value {
        Value v = Value::matrix(1u, 2u, ValueType::DOUBLE, mr);
        v.dataMut<keel::f64>()[0u] = a;
        v.dataMut<keel::f64>()[1u] = b;
        return v;
    };

    auto captureLegacyAxesBaseline = [&](gfx::NodeId ax_id) {
        if (ax_id != gfx::kInvalidNodeId && scene.hasNode(ax_id)) {
            const gfx::NodeId fig_id = (req.fig_node_id != gfx::kInvalidNodeId && scene.hasNode(req.fig_node_id))
                ? req.fig_node_id
                : scene.containingFigure(ax_id);
            if (fig_id != gfx::kInvalidNodeId && scene.hasNode(fig_id)) {
                worker_detail::captureFigureBaselineIfNeeded(scene, fig_id, mr);
                worker_detail::captureAxesBaselineIfNeeded(scene, fig_id, ax_id, mr);
            }
        }
    };

    try {
        switch (req.kind) {
        case FigureInteractKind::SetLimits: {
            if (!scene.hasNode(req.axes_node_id)) {
                resp.ok = false;
                resp.error_msg = keel::String::from("Axes not found");
                break;
            }
            captureLegacyAxesBaseline(req.axes_node_id);
            const gfx::ClassId ax_cls = scene.classOf(req.axes_node_id);
            if (ax_cls == gfx::ClassId::PolarAxes) {
                if (req.has_rlim && req.r_hi > req.r_lo) {
                    scene.setProperty(req.axes_node_id, "RLim", makePair(req.r_lo, req.r_hi), mr);
                }
            } else if (ax_cls != gfx::ClassId::HeatmapChart) {
                const gfx::NodeId y_left_id = scene.rulerId(req.axes_node_id, 'y');
                const gfx::NodeId y_right_id = scene.rulerId(req.axes_node_id, 'Y');
                if (req.has_xlim && req.x_hi > req.x_lo) {
                    scene.setProperty(req.axes_node_id, "XLim", makePair(req.x_lo, req.x_hi), mr);
                }
                if (req.has_ylim && req.y_hi > req.y_lo) {
                    if (y_right_id != gfx::kInvalidNodeId && y_left_id != gfx::kInvalidNodeId) {
                        scene.setProperty(y_left_id, "Limits", makePair(req.y_lo, req.y_hi), mr);
                    } else {
                        scene.setProperty(req.axes_node_id, "YLim", makePair(req.y_lo, req.y_hi), mr);
                    }
                }
                if (req.has_y2lim && req.y2_hi > req.y2_lo && y_right_id != gfx::kInvalidNodeId) {
                    scene.setProperty(y_right_id, "Limits", makePair(req.y2_lo, req.y2_hi), mr);
                }
                if (req.has_zlim && req.z_hi > req.z_lo) {
                    scene.setProperty(req.axes_node_id, "ZLim", makePair(req.z_lo, req.z_hi), mr);
                }
            }
            break;
        }
        case FigureInteractKind::ResetView: {
            if (!scene.hasNode(req.axes_node_id)) break;
            const gfx::ClassId ax_cls = scene.classOf(req.axes_node_id);
            if (ax_cls == gfx::ClassId::PolarAxes) {
                scene.setProperty(req.axes_node_id, "RLimMode", Value::fromString("auto", mr), mr);
                scene.recomputeAxesAutoLimits(req.axes_node_id, mr);
            } else if (ax_cls == gfx::ClassId::Axes) {
                scene.setProperty(req.axes_node_id, "XLimMode", Value::fromString("auto", mr), mr);
                scene.setProperty(req.axes_node_id, "YLimMode", Value::fromString("auto", mr), mr);
                scene.setProperty(req.axes_node_id, "ZLimMode", Value::fromString("auto", mr), mr);
                if (const gfx::NodeId y_left_id = scene.rulerId(req.axes_node_id, 'y'); y_left_id != gfx::kInvalidNodeId) {
                    scene.setProperty(y_left_id, "LimitsMode", Value::fromString("auto", mr), mr);
                }
                if (const gfx::NodeId y_right_id = scene.rulerId(req.axes_node_id, 'Y'); y_right_id != gfx::kInvalidNodeId) {
                    scene.setProperty(y_right_id, "LimitsMode", Value::fromString("auto", mr), mr);
                }
                scene.recomputeAxesAutoLimits(req.axes_node_id, mr);
                worker_detail::syncLinkedAutoLimitsAfterReset(scene, req.fig_node_id, req.axes_node_id, true, true, mr);
                if (scene.axesBoundsFlags(req.axes_node_id).anyZ) {
                    scene.setProperty(req.axes_node_id, "View", makePair(-37.5, 30.0), mr);
                } else {
                    scene.setProperty(req.axes_node_id, "View", makePair(0.0, 90.0), mr);
                }
            }
            break;
        }
        case FigureInteractKind::SetView3D: {
            if (scene.hasNode(req.axes_node_id) && scene.hasProperty(req.axes_node_id, "View")) {
                captureLegacyAxesBaseline(req.axes_node_id);
                scene.setProperty(req.axes_node_id, "View", makePair(req.view_az, keel::clamp(req.view_el, -90.0, 90.0)), mr);
            }
            break;
        }
        case FigureInteractKind::SetGrid: {
            if (!scene.hasNode(req.axes_node_id)) break;
            captureLegacyAxesBaseline(req.axes_node_id);
            const gfx::ClassId ax_cls = scene.classOf(req.axes_node_id);
            const Value on_v = Value::fromString(req.flag_a ? "on" : "off", mr);
            const Value min_v = Value::fromString(req.flag_b ? "on" : "off", mr);
            if (ax_cls == gfx::ClassId::PolarAxes) {
                if (scene.hasProperty(req.axes_node_id, "ThetaGrid")) scene.setProperty(req.axes_node_id, "ThetaGrid", on_v, mr);
                if (scene.hasProperty(req.axes_node_id, "RGrid")) scene.setProperty(req.axes_node_id, "RGrid", on_v, mr);
            } else if (ax_cls == gfx::ClassId::HeatmapChart) {
                if (scene.hasProperty(req.axes_node_id, "GridVisible")) scene.setProperty(req.axes_node_id, "GridVisible", on_v, mr);
            } else if (ax_cls == gfx::ClassId::Axes) {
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
            if (!scene.hasNode(req.axes_node_id)) break;
            captureLegacyAxesBaseline(req.axes_node_id);
            if (const gfx::NodeId lg_id = scene.decorationId(req.axes_node_id, gfx::DecorationSlot::Legend); lg_id != gfx::kInvalidNodeId) {
                const bool cur = !worker_detail::eqNoCase(worker_detail::propStr(scene, lg_id, "Visible", mr).as_ref(), "off");
                scene.setProperty(lg_id, "Visible", Value::fromString(cur ? "off" : "on", mr), mr);
            } else {
                keel::discard(scene.createOrUpdateLegend(req.axes_node_id, {}));
            }
            break;
        }
        case FigureInteractKind::ToggleColorbar: {
            if (!scene.hasNode(req.axes_node_id)) break;
            captureLegacyAxesBaseline(req.axes_node_id);
            if (scene.classOf(req.axes_node_id) == gfx::ClassId::HeatmapChart) {
                const bool cur = !worker_detail::eqNoCase(worker_detail::propStr(scene, req.axes_node_id, "ColorbarVisible", mr).as_ref(), "off");
                scene.setProperty(req.axes_node_id, "ColorbarVisible", Value::fromString(cur ? "off" : "on", mr), mr);
            } else if (const gfx::NodeId cb_id = scene.decorationId(req.axes_node_id, gfx::DecorationSlot::ColorBar); cb_id != gfx::kInvalidNodeId) {
                const bool cur = !worker_detail::eqNoCase(worker_detail::propStr(scene, cb_id, "Visible", mr).as_ref(), "off");
                scene.setProperty(cb_id, "Visible", Value::fromString(cur ? "off" : "on", mr), mr);
            } else {
                keel::discard(scene.createOrUpdateColorBar(req.axes_node_id));
            }
            break;
        }
        case FigureInteractKind::ToggleSeriesVisible: {
            if (scene.hasNode(req.target_node_id) && scene.hasProperty(req.target_node_id, "Visible")) {
                const bool cur = !worker_detail::eqNoCase(worker_detail::propStr(scene, req.target_node_id, "Visible", mr).as_ref(), "off");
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
                const gfx::NodeId target = (req.axes_node_id != gfx::kInvalidNodeId && scene.hasNode(req.axes_node_id) && scene.hasProperty(req.axes_node_id, "Colormap"))
                    ? req.axes_node_id
                    : req.fig_node_id;
                if (target != gfx::kInvalidNodeId && scene.hasNode(target) && scene.hasProperty(target, "Colormap")) {
                    if (target == req.axes_node_id) {
                        captureLegacyAxesBaseline(req.axes_node_id);
                    }
                    scene.setProperty(target, "Colormap", cm, mr);
                }
            }
            break;
        }
        case FigureInteractKind::ApplyStylePatch: {
            worker_detail::applyFigureStylePatch(scene, req, mr, resp);
            break;
        }
        case FigureInteractKind::ClearFigure: {
            if (scene.hasNode(req.fig_node_id)) {
                worker_detail::resetFigureUiMeta(scene, req.fig_node_id);
                scene.clearFigure(req.fig_node_id, false);
            }
            break;
        }
        case FigureInteractKind::CloseFigure: {
            if (scene.hasNode(req.fig_node_id)) {
                worker_detail::resetFigureUiMeta(scene, req.fig_node_id);
                scene.closeFigure(req.fig_node_id, true);
            }
            break;
        }
        case FigureInteractKind::ActivateFigure: {
            if (scene.hasNode(req.fig_node_id) && scene.classOf(req.fig_node_id) == gfx::ClassId::Figure) {
                scene.setCurrentFigure(req.fig_node_id);
            } else {
                resp.ok = false;
                resp.error_msg = keel::String::from("Figure not found");
            }
            break;
        }
        }
    } catch (...) {
        resp.ok = false;
        resp.error_msg = keel::String::from("Failed to apply figure interaction");
    }

    {
        worker_detail::pruneStaleEntries(scene);
        auto& fr = worker_detail::figureReg();
        for (keel::usize i = 0u; i < fr.size(); ++i) {
            if (fr[i].scene == &scene) worker_detail::stampFigureUiState(scene, fr[i]);
        }
        auto& ar = worker_detail::axesReg();
        for (keel::usize i = 0u; i < ar.size(); ++i) {
            if (ar[i].scene == &scene) worker_detail::stampAxesUiState(scene, ar[i], mr);
        }
        worker_detail::UiGenEntry& ug = worker_detail::getOrCreateUiGenEntry(scene);
        ug.last_ui_scene_gen = scene.generation();
        ug.has_ui_scene_gen = true;
    }
    worker_detail::bumpUiPatchGeneration(scene);
    resp.scene_generation = scene.generation() + worker_detail::uiPatchGeneration(scene);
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
    if (fig_id == gfx::kInvalidNodeId || !scene.hasNode(fig_id)) {
        fig_id = scene.currentFigureId();
    }

    FigureState fig;
    if (!gfx::projectSceneFigureToRenderState(scene, fig_id, fig, mr)) {
        resp.ok = false;
        resp.error_msg = keel::String::from("Figure not found for export");
        return resp;
    }
    if (req.force_paper_white) {
        fig.bgColor = RenderRgb(255u, 255u, 255u);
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

