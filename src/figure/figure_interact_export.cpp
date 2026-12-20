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
#include <numkit/value/subscripts.hpp>

#include "figure/figure_internal.hpp"

namespace numkit::ide {

FigureHitTestResponse handleFigureHitTest(
    StandardEngine& engine,
    const FigureHitTestRequest& req
) {
    FigureHitTestResponse resp;
    const gfx::GraphicsScene& scene = numkit::gfx::scene(engine);
    keel::Allocator* mr = engine.allocator();

    if (!scene.hasNode(req.axes_node_id)) return resp;

    auto normCoord = [](keel::f64 val, keel::f64 lo, keel::f64 hi, bool is_log) noexcept -> keel::f64 {
        if (is_log) {
            if (val <= 0.0 || lo <= 0.0 || hi <= lo) return keel::Limits<keel::f64>::quiet_nan();
            return (keel::log10(val) - keel::log10(lo)) / (keel::log10(hi) - keel::log10(lo));
        }
        const keel::f64 span = (hi > lo) ? (hi - lo) : 1.0;
        return (val - lo) / span;
    };

    const keel::f64 qnx = normCoord(req.query_x, req.x_lo, req.x_hi, req.x_log);
    if (!keel::is_finite(qnx)) return resp;

    // Special case: HeatmapChart cell hit-test
    if (scene.classOf(req.axes_node_id) == gfx::ClassId::HeatmapChart) {
        const Value cd = scene.hasProperty(req.axes_node_id, "ColorData")
            ? scene.getProperty(req.axes_node_id, "ColorData", mr)
            : Value();
        const keel::usize rows = cd.dims().rows();
        const keel::usize cols = cd.dims().cols();
        if (rows > 0u && cols > 0u) {
            const keel::i64 ci = keel::clamp<keel::i64>(keel::round_i64(req.query_x) - 1, 0, keel::as<keel::i64>(cols) - 1);
            const keel::i64 ri = keel::clamp<keel::i64>(keel::round_i64(req.query_y) - 1, 0, keel::as<keel::i64>(rows) - 1);
            const keel::usize r = keel::as<keel::usize>(ri);
            const keel::usize c = keel::as<keel::usize>(ci);
            keel::ArenaTemp scratch = keel::get_scratch(mr);
            const keel::ArrayRef<keel::f64> cdv = coerce::viewDouble(cd, scratch);
            resp.found = true;
            resp.series_node_id = req.axes_node_id;
            resp.point_index = r + c * rows;
            resp.exact_x = keel::as<keel::f64>(c + 1u);
            resp.exact_y = keel::as<keel::f64>(r + 1u);
            resp.exact_c = cdv[r + c * rows];
            resp.has_c = true;
            resp.series_label = keel::String::from("Heatmap");
        }
        return resp;
    }

    keel::f64 best_dist2 = 0.08 * 0.08; // Max normalized snap radius (~8% of plot box)
    FigureHitTestResponse img_fallback;

    const keel::ArrayRef<gfx::NodeId> ax_children = scene.childIds(req.axes_node_id);
    for (keel::usize s_idx = 0u; s_idx < ax_children.size(); ++s_idx) {
        const gfx::NodeId cid = ax_children[s_idx];
        if (!scene.hasNode(cid)) continue;
        if (worker_detail::eqNoCase(worker_detail::propStr(scene, cid, "Visible", mr).as_ref(), "off")) continue;
        const gfx::ClassId ch_cls = scene.classOf(cid);

        const bool right_y = (scene.rulerAxisOf(cid) == 'Y');
        const keel::f64 y_lo = right_y ? req.y2_lo : req.y_lo;
        const keel::f64 y_hi = right_y ? req.y2_hi : req.y_hi;
        const bool y_log = right_y ? req.y2_log : req.y_log;
        const keel::f64 qny = normCoord(req.query_y, y_lo, y_hi, y_log);
        if (!keel::is_finite(qny)) continue;

        WireRgb scol{0u, 114u, 189u};
        WireColorMode cm = WireColorMode::Fixed;
        worker_detail::parseColorProp(scene, cid, "Color", mr, scol, cm);
        if (!scene.hasProperty(cid, "Color")) {
            worker_detail::parseColorProp(scene, cid, "FaceColor", mr, scol, cm);
        }
        const keel::String slbl = worker_detail::propStr(scene, cid, "DisplayName", mr);

        if (ch_cls == gfx::ClassId::Image) {
            const Value cd = scene.getProperty(cid, "CData", mr);
            const keel::usize rows = cd.dims().rows();
            const keel::usize cols = cd.dims().cols();
            if (rows > 0u && cols > 0u) {
                const Value xv = scene.getProperty(cid, "XData", mr);
                const Value yv = scene.getProperty(cid, "YData", mr);
                keel::ArenaTemp scratch = keel::get_scratch(mr);
                const keel::ArrayRef<keel::f64> xvv = xv.isEmpty() ? keel::ArrayRef<keel::f64>{} : coerce::viewDouble(xv, scratch);
                const keel::ArrayRef<keel::f64> yvv = yv.isEmpty() ? keel::ArrayRef<keel::f64>{} : coerce::viewDouble(yv, scratch);
                const keel::f64 x0 = (xvv.size() >= 1u) ? xvv[0u] : 1.0;
                const keel::f64 x1 = (xvv.size() >= 2u) ? xvv[xvv.size() - 1u] : keel::as<keel::f64>(cols);
                const keel::f64 y0 = (yvv.size() >= 1u) ? yvv[0u] : 1.0;
                const keel::f64 y1 = (yvv.size() >= 2u) ? yvv[yvv.size() - 1u] : keel::as<keel::f64>(rows);
                const keel::f64 hx = (cols > 1u) ? (0.5 * keel::abs(x1 - x0) / keel::as<keel::f64>(cols - 1u)) : 0.5;
                const keel::f64 hy = (rows > 1u) ? (0.5 * keel::abs(y1 - y0) / keel::as<keel::f64>(rows - 1u)) : 0.5;
                const keel::f64 xmin_edge = keel::min(x0, x1) - hx;
                const keel::f64 xmax_edge = keel::max(x0, x1) + hx;
                const keel::f64 ymin_edge = keel::min(y0, y1) - hy;
                const keel::f64 ymax_edge = keel::max(y0, y1) + hy;
                if (req.query_x >= xmin_edge && req.query_x <= xmax_edge &&
                    req.query_y >= ymin_edge && req.query_y <= ymax_edge) {
                    const keel::f64 tx = (cols > 1u && x1 != x0) ? ((req.query_x - x0) / (x1 - x0)) * keel::as<keel::f64>(cols - 1u) : 0.0;
                    const keel::f64 ty = (rows > 1u && y1 != y0) ? ((req.query_y - y0) / (y1 - y0)) * keel::as<keel::f64>(rows - 1u) : 0.0;
                    const keel::usize c = keel::as<keel::usize>(
                        keel::clamp<keel::i64>(keel::round_i64(tx), keel::i64(0), keel::as<keel::i64>(cols) - 1)
                    );
                    const keel::usize r = keel::as<keel::usize>(
                        keel::clamp<keel::i64>(keel::round_i64(ty), keel::i64(0), keel::as<keel::i64>(rows) - 1)
                    );
                    img_fallback.found = true;
                    img_fallback.series_node_id = cid;
                    img_fallback.point_index = r + c * rows;
                    img_fallback.exact_x = (cols > 1u) ? (x0 + (x1 - x0) * keel::as<keel::f64>(c) / keel::as<keel::f64>(cols - 1u)) : x0;
                    img_fallback.exact_y = (rows > 1u) ? (y0 + (y1 - y0) * keel::as<keel::f64>(r) / keel::as<keel::f64>(rows - 1u)) : y0;
                    img_fallback.right_y_axis = right_y;
                    img_fallback.series_color = scol;
                    if (cd.dims().ndim() >= 3 && cd.dims().dim(2) == 3u) {
                        const keel::usize plane = rows * cols;
                        const keel::f64 cr = elemAsDouble(cd, r + c * rows);
                        const keel::f64 cg = elemAsDouble(cd, r + c * rows + plane);
                        const keel::f64 cb = elemAsDouble(cd, r + c * rows + 2u * plane);
                        img_fallback.has_c = false;
                        if (slbl.empty()) {
                            if (cd.type() == ValueType::UINT8 || cd.type() == ValueType::UINT16) {
                                img_fallback.series_label = keel::format(
                                    "RGB({}, {}, {})",
                                    keel::round_i64(cr),
                                    keel::round_i64(cg),
                                    keel::round_i64(cb)
                                );
                            } else {
                                img_fallback.series_label = keel::format("RGB({:.3g}, {:.3g}, {:.3g})", cr, cg, cb);
                            }
                        } else {
                            img_fallback.series_label = slbl.clone();
                        }
                    } else {
                        img_fallback.exact_c = elemAsDouble(cd, r + c * rows);
                        img_fallback.has_c = true;
                        img_fallback.series_label = slbl.empty() ? keel::String::from("Image") : slbl.clone();
                    }
                }
            }
            continue;
        }

        worker_detail::FastVecReader xr{};
        worker_detail::FastVecReader yr{};
        worker_detail::FastVecReader zr{};
        bool has_z = false;

        if (ch_cls == gfx::ClassId::AnimatedLine) {
            const gfx::AnimatedLineView alv = scene.animatedLinePointsView(cid);
            xr = worker_detail::FastVecReader::fromArray(alv.x);
            yr = worker_detail::FastVecReader::fromArray(alv.y);
            if (alv.hasZ && !alv.z.empty()) {
                zr = worker_detail::FastVecReader::fromArray(alv.z);
                has_z = true;
            }
        } else if (scene.hasProperty(cid, "XData") && scene.hasProperty(cid, "YData")) {
            // For 10M+ points stored explicitly on the node, read directly without copying.
            const Value* raw_x = scene.peekExplicitProperty(cid, "XData");
            const Value* raw_y = scene.peekExplicitProperty(cid, "YData");
            const Value* raw_z = scene.peekExplicitProperty(cid, "ZData");
            if (raw_y != nullptr && raw_y->isNumeric()) {
                yr = worker_detail::FastVecReader::fromValue(*raw_y);
                xr = (raw_x != nullptr) ? worker_detail::FastVecReader::fromValue(*raw_x, yr.len) : worker_detail::FastVecReader::fromValue(Value(), yr.len);
                if (raw_z != nullptr && !raw_z->isEmpty()) {
                    zr = worker_detail::FastVecReader::fromValue(*raw_z);
                    has_z = true;
                }
                const keel::usize n = keel::min(xr.len, yr.len);
                if (n == 0u) continue;
                keel::usize i0 = 0u;
                keel::usize i1 = n;
                if (!req.x_log && req.x_hi > req.x_lo && worker_detail::checkNonDecreasingX(xr, n)) {
                    const keel::f64 rad_x = (req.x_hi - req.x_lo) * 0.08;
                    i0 = worker_detail::lowerBoundX(xr, n, req.query_x - rad_x);
                    i1 = worker_detail::upperBoundX(xr, n, req.query_x + rad_x);
                    if (i0 > 0u) --i0;
                    i1 = keel::min(n, i1 + 1u);
                }
                for (keel::usize i = i0; i < i1; ++i) {
                    const keel::f64 px = xr.at(i);
                    const keel::f64 py = yr.at(i);
                    if (!keel::is_finite(px) || !keel::is_finite(py)) continue;
                    const keel::f64 dx = normCoord(px, req.x_lo, req.x_hi, req.x_log) - qnx;
                    const keel::f64 dy = normCoord(py, y_lo, y_hi, y_log) - qny;
                    const keel::f64 d2 = dx * dx + dy * dy;
                    if (d2 < best_dist2) {
                        best_dist2 = d2;
                        resp.found = true;
                        resp.series_node_id = cid;
                        resp.point_index = i;
                        resp.exact_x = px;
                        resp.exact_y = py;
                        resp.has_z = has_z && (i < zr.len);
                        resp.exact_z = resp.has_z ? zr.at(i) : 0.0;
                        resp.has_c = false;
                        resp.right_y_axis = right_y;
                        resp.series_color = scol;
                        resp.series_label = slbl.clone();
                    }
                }
                continue;
            }
            const Value xv = scene.getProperty(cid, "XData", mr);
            const Value yv = scene.getProperty(cid, "YData", mr);
            const Value zv = scene.hasProperty(cid, "ZData") ? scene.getProperty(cid, "ZData", mr) : Value();
            const keel::Array<keel::f64> x_arr = worker_detail::extractVec1D(xv);
            const keel::Array<keel::f64> y_arr = worker_detail::extractVec1D(yv);
            const keel::Array<keel::f64> z_arr = worker_detail::extractVec1D(zv);
            for (keel::usize i = 0u; i < keel::min(x_arr.size(), y_arr.size()); ++i) {
                const keel::f64 px = x_arr[i];
                const keel::f64 py = y_arr[i];
                if (!keel::is_finite(px) || !keel::is_finite(py)) continue;
                const keel::f64 dx = normCoord(px, req.x_lo, req.x_hi, req.x_log) - qnx;
                const keel::f64 dy = normCoord(py, y_lo, y_hi, y_log) - qny;
                const keel::f64 d2 = dx * dx + dy * dy;
                if (d2 < best_dist2) {
                    best_dist2 = d2;
                    resp.found = true;
                    resp.series_node_id = cid;
                    resp.point_index = i;
                    resp.exact_x = px;
                    resp.exact_y = py;
                    resp.has_z = (i < z_arr.size());
                    resp.exact_z = resp.has_z ? z_arr[i] : 0.0;
                    resp.has_c = false;
                    resp.right_y_axis = right_y;
                    resp.series_color = scol;
                    resp.series_label = slbl.clone();
                }
            }
            continue;
        }

        const keel::usize n = keel::min(xr.len, yr.len);
        for (keel::usize i = 0u; i < n; ++i) {
            const keel::f64 px = xr.at(i);
            const keel::f64 py = yr.at(i);
            if (!keel::is_finite(px) || !keel::is_finite(py)) continue;
            const keel::f64 dx = normCoord(px, req.x_lo, req.x_hi, req.x_log) - qnx;
            const keel::f64 dy = normCoord(py, y_lo, y_hi, y_log) - qny;
            const keel::f64 d2 = dx * dx + dy * dy;
            if (d2 < best_dist2) {
                best_dist2 = d2;
                resp.found = true;
                resp.series_node_id = cid;
                resp.point_index = i;
                resp.exact_x = px;
                resp.exact_y = py;
                resp.has_z = has_z && (i < zr.len);
                resp.exact_z = resp.has_z ? zr.at(i) : 0.0;
                resp.has_c = false;
                resp.right_y_axis = right_y;
                resp.series_color = scol;
                resp.series_label = slbl.clone();
            }
        }
    }

    if (resp.found) {
        return resp;
    }
    return img_fallback;
}

FigureInteractResponse handleFigureInteract(
    StandardEngine& engine,
    const FigureInteractRequest& req
) {
    FigureInteractResponse resp;
    gfx::GraphicsScene& scene = numkit::gfx::scene(engine);
    keel::Allocator* mr = engine.allocator();

    auto makePair = [&](keel::f64 a, keel::f64 b) -> Value {
        Value v = Value::matrix(1u, 2u, ValueType::DOUBLE, mr);
        v.dataMut<keel::f64>()[0u] = a;
        v.dataMut<keel::f64>()[1u] = b;
        return v;
    };

    try {
        switch (req.kind) {
        case FigureInteractKind::SetLimits: {
            if (!scene.hasNode(req.axes_node_id)) {
                resp.ok = false;
                resp.error_msg = keel::String::from("Axes not found");
                break;
            }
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
                scene.setProperty(req.axes_node_id, "View", makePair(req.view_az, keel::clamp(req.view_el, -90.0, 90.0)), mr);
            }
            break;
        }
        case FigureInteractKind::SetGrid: {
            if (!scene.hasNode(req.axes_node_id)) break;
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
                    scene.setProperty(target, "Colormap", cm, mr);
                }
            }
            break;
        }
        case FigureInteractKind::ClearFigure: {
            if (scene.hasNode(req.fig_node_id)) {
                scene.clearFigure(req.fig_node_id, false);
            }
            break;
        }
        case FigureInteractKind::CloseFigure: {
            if (scene.hasNode(req.fig_node_id)) {
                scene.closeFigure(req.fig_node_id, true);
            }
            break;
        }
        }
    } catch (...) {
        resp.ok = false;
        resp.error_msg = keel::String::from("Failed to apply figure interaction");
    }

    resp.scene_generation = scene.generation();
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

