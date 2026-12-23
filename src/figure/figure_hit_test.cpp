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

    keel::Array<WireRgb> ax_lut;
    keel::String ax_cmap_name;
    bool ax_cmap_rev = false;
    keel::f64 ax_clo = 0.0;
    keel::f64 ax_chi = 1.0;
    bool has_ax_lut = false;
    auto ensureAxLut = [&](bool is_heatmap) {
        if (has_ax_lut) return;
        has_ax_lut = true;
        worker_detail::buildColormapLut256(scene, req.axes_node_id, scene.containingFigure(req.axes_node_id), mr, ax_lut, ax_cmap_name, ax_cmap_rev);
        const keel::StringRef cprop = is_heatmap ? "ColorLimits" : "CLim";
        if (scene.hasProperty(req.axes_node_id, cprop)) {
            const Value cl = scene.getProperty(req.axes_node_id, cprop, mr);
            if (cl.isNumeric() && cl.numel() >= 2u) {
                keel::ArenaTemp sc = keel::get_scratch(mr);
                const keel::ArrayRef<keel::f64> clv = coerce::viewDouble(cl, sc);
                if (clv.size() >= 2u && keel::is_finite(clv[0u]) && keel::is_finite(clv[1u]) && clv[1u] > clv[0u]) {
                    ax_clo = clv[0u];
                    ax_chi = clv[1u];
                }
            }
        }
    };
    auto sampleWireLut = [&](keel::f64 val, WireRgb fallback) noexcept -> WireRgb {
        if (ax_lut.empty() || !keel::is_finite(val) || !(ax_chi > ax_clo)) return fallback;
        const keel::f64 t = keel::clamp((val - ax_clo) / (ax_chi - ax_clo), 0.0, 1.0);
        const keel::usize idx = keel::min<keel::usize>(
            ax_lut.size() - 1u,
            keel::as<keel::usize>(keel::round_i64(t * keel::as<keel::f64>(ax_lut.size() - 1u)))
        );
        return ax_lut[idx];
    };

    // Special case: HeatmapChart cell hit-test
    if (scene.classOf(req.axes_node_id) == gfx::ClassId::HeatmapChart) {
        const Value cd = scene.hasProperty(req.axes_node_id, "ColorData")
            ? scene.getProperty(req.axes_node_id, "ColorData", mr)
            : Value();
        const keel::usize rows = cd.dims().rows();
        const keel::usize cols = cd.dims().cols();
        if (rows > 0u && cols > 0u) {
            ensureAxLut(true);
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
            resp.series_color = sampleWireLut(resp.exact_c, WireRgb{0u, 114u, 189u});
            resp.series_label = keel::String::from("Heatmap");
        }
        return resp;
    }

    keel::f64 best_dist2 = 0.08 * 0.08; // Max normalized snap radius (~8% of plot box)
    FigureHitTestResponse img_fallback;

    bool axes_is_2d = true;
    if (scene.hasProperty(req.axes_node_id, "View")) {
        const Value vv = scene.getProperty(req.axes_node_id, "View", mr);
        const keel::Array<keel::f64> va = worker_detail::extractVec1D(vv);
        if (va.size() >= 2u && (keel::abs(va[0u]) > 1e-6 || keel::abs(keel::abs(va[1u]) - 90.0) > 1e-6)) {
            axes_is_2d = false;
        }
    }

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
                        ensureAxLut(false);
                        img_fallback.exact_c = elemAsDouble(cd, r + c * rows);
                        img_fallback.has_c = true;
                        img_fallback.series_color = sampleWireLut(img_fallback.exact_c, scol);
                        img_fallback.series_label = slbl.empty() ? keel::String::from("Image") : slbl.clone();
                    }
                }
            }
            continue;
        }

        if (ch_cls == gfx::ClassId::Surface && axes_is_2d) {
            WireRgb fcol{0u, 114u, 189u};
            WireColorMode fcm = WireColorMode::Flat;
            worker_detail::parseColorProp(scene, cid, "FaceColor", mr, fcol, fcm);
            if (fcm == WireColorMode::None) {
                continue;
            }
            const bool is_interp = (fcm == WireColorMode::Interp);
            const bool is_fixed = (fcm == WireColorMode::Fixed);
            if (!is_fixed) ensureAxLut(false);

            const Value zv = scene.getProperty(cid, "ZData", mr);
            const Value xv = scene.getProperty(cid, "XData", mr);
            const Value yv = scene.getProperty(cid, "YData", mr);
            const Value cv = scene.hasProperty(cid, "CData") ? scene.getProperty(cid, "CData", mr) : Value();
            const keel::usize rows = zv.dims().rows();
            const keel::usize cols = zv.dims().cols();
            if (rows >= 2u && cols >= 2u && zv.isNumeric()) {
                const bool x_is_mat = xv.isNumeric() && xv.dims().rows() == rows && xv.dims().cols() == cols;
                const bool y_is_mat = yv.isNumeric() && yv.dims().rows() == rows && yv.dims().cols() == cols;
                const bool has_c_mat = cv.isNumeric() && cv.dims().rows() == rows && cv.dims().cols() == cols;

                keel::ArenaTemp scratch = keel::get_scratch(mr);
                const keel::ArrayRef<keel::f64> zv_dbl = coerce::viewDouble(zv, scratch);
                const keel::ArrayRef<keel::f64> xv_dbl = xv.isNumeric() ? coerce::viewDouble(xv, scratch) : keel::ArrayRef<keel::f64>{};
                const keel::ArrayRef<keel::f64> yv_dbl = yv.isNumeric() ? coerce::viewDouble(yv, scratch) : keel::ArrayRef<keel::f64>{};
                const keel::ArrayRef<keel::f64> cv_dbl = has_c_mat ? coerce::viewDouble(cv, scratch) : keel::ArrayRef<keel::f64>{};

                auto surfX = [&](keel::usize r, keel::usize c) noexcept -> keel::f64 {
                    if (x_is_mat) return xv_dbl[r + c * rows];
                    if (xv.isNumeric() && c < xv_dbl.size()) return xv_dbl[c];
                    return keel::as<keel::f64>(c + 1u);
                };
                auto surfY = [&](keel::usize r, keel::usize c) noexcept -> keel::f64 {
                    if (y_is_mat) return yv_dbl[r + c * rows];
                    if (yv.isNumeric() && r < yv_dbl.size()) return yv_dbl[r];
                    return keel::as<keel::f64>(r + 1u);
                };
                auto surfZ = [&](keel::usize r, keel::usize c) noexcept -> keel::f64 {
                    return zv_dbl[r + c * rows];
                };
                auto surfC = [&](keel::usize r, keel::usize c) noexcept -> keel::f64 {
                    const keel::usize idx = r + c * rows;
                    return has_c_mat ? cv_dbl[idx] : zv_dbl[idx];
                };
                auto pointInTri = [](
                    keel::f64 px, keel::f64 py,
                    keel::f64 x0, keel::f64 y0,
                    keel::f64 x1, keel::f64 y1,
                    keel::f64 x2, keel::f64 y2,
                    keel::f64& w0, keel::f64& w1, keel::f64& w2
                ) noexcept -> bool {
                    const keel::f64 denom = (y1 - y2) * (x0 - x2) + (x2 - x1) * (y0 - y2);
                    if (keel::abs(denom) <= 1e-18) return false;
                    w0 = ((y1 - y2) * (px - x2) + (x2 - x1) * (py - y2)) / denom;
                    w1 = ((y2 - y0) * (px - x2) + (x0 - x2) * (py - y2)) / denom;
                    w2 = 1.0 - w0 - w1;
                    constexpr keel::f64 kEps = -1e-9;
                    return w0 >= kEps && w1 >= kEps && w2 >= kEps;
                };

                auto testCell = [&](keel::usize r, keel::usize c) noexcept -> bool {
                    const keel::f64 x00 = surfX(r, c), y00 = surfY(r, c), z00 = surfZ(r, c);
                    const keel::f64 x01 = surfX(r, c + 1u), y01 = surfY(r, c + 1u), z01 = surfZ(r, c + 1u);
                    const keel::f64 x11 = surfX(r + 1u, c + 1u), y11 = surfY(r + 1u, c + 1u), z11 = surfZ(r + 1u, c + 1u);
                    const keel::f64 x10 = surfX(r + 1u, c), y10 = surfY(r + 1u, c), z10 = surfZ(r + 1u, c);
                    if (!keel::is_finite(x00) || !keel::is_finite(y00) || !keel::is_finite(z00) ||
                        !keel::is_finite(x01) || !keel::is_finite(y01) || !keel::is_finite(z01) ||
                        !keel::is_finite(x11) || !keel::is_finite(y11) || !keel::is_finite(z11) ||
                        !keel::is_finite(x10) || !keel::is_finite(y10) || !keel::is_finite(z10)) {
                        return false;
                    }
                    const keel::f64 nx00 = normCoord(x00, req.x_lo, req.x_hi, req.x_log);
                    const keel::f64 ny00 = normCoord(y00, y_lo, y_hi, y_log);
                    const keel::f64 nx01 = normCoord(x01, req.x_lo, req.x_hi, req.x_log);
                    const keel::f64 ny01 = normCoord(y01, y_lo, y_hi, y_log);
                    const keel::f64 nx11 = normCoord(x11, req.x_lo, req.x_hi, req.x_log);
                    const keel::f64 ny11 = normCoord(y11, y_lo, y_hi, y_log);
                    const keel::f64 nx10 = normCoord(x10, req.x_lo, req.x_hi, req.x_log);
                    const keel::f64 ny10 = normCoord(y10, y_lo, y_hi, y_log);
                    if (!keel::is_finite(nx00) || !keel::is_finite(ny00) ||
                        !keel::is_finite(nx01) || !keel::is_finite(ny01) ||
                        !keel::is_finite(nx11) || !keel::is_finite(ny11) ||
                        !keel::is_finite(nx10) || !keel::is_finite(ny10)) {
                        return false;
                    }
                    const keel::f64 minNX = keel::min(keel::min(nx00, nx01), keel::min(nx11, nx10));
                    const keel::f64 maxNX = keel::max(keel::max(nx00, nx01), keel::max(nx11, nx10));
                    if (qnx < minNX || qnx > maxNX) return false;
                    const keel::f64 minNY = keel::min(keel::min(ny00, ny01), keel::min(ny11, ny10));
                    const keel::f64 maxNY = keel::max(keel::max(ny00, ny01), keel::max(ny11, ny10));
                    if (qny < minNY || qny > maxNY) return false;

                    const keel::f64 c00 = surfC(r, c);
                    const keel::f64 c01 = surfC(r, c + 1u);
                    const keel::f64 c11 = surfC(r + 1u, c + 1u);
                    const keel::f64 c10 = surfC(r + 1u, c);
                    if (is_interp) {
                        if (!keel::is_finite(c00) || !keel::is_finite(c01) ||
                            !keel::is_finite(c11) || !keel::is_finite(c10)) {
                            return false;
                        }
                    } else if (!is_fixed && !keel::is_finite(c00)) {
                        return false;
                    }

                    keel::f64 w0 = 0.0, w1 = 0.0, w2 = 0.0;
                    keel::f64 hitC = c00;
                    bool inCell = false;
                    if (pointInTri(qnx, qny, nx00, ny00, nx01, ny01, nx11, ny11, w0, w1, w2)) {
                        inCell = true;
                        if (is_interp) hitC = w0 * c00 + w1 * c01 + w2 * c11;
                    } else if (pointInTri(qnx, qny, nx00, ny00, nx11, ny11, nx10, ny10, w0, w1, w2)) {
                        inCell = true;
                        if (is_interp) hitC = w0 * c00 + w1 * c11 + w2 * c10;
                    }
                    if (!inCell) return false;

                    const keel::usize cornerR[4] = {r, r, r + 1u, r + 1u};
                    const keel::usize cornerC[4] = {c, c + 1u, c + 1u, c};
                    const keel::f64 cornerNX[4] = {nx00, nx01, nx11, nx10};
                    const keel::f64 cornerNY[4] = {ny00, ny01, ny11, ny10};
                    keel::usize nearI = 0u;
                    keel::f64 nearD2 = (qnx - cornerNX[0]) * (qnx - cornerNX[0]) +
                                       (qny - cornerNY[0]) * (qny - cornerNY[0]);
                    for (keel::usize k = 1u; k < 4u; ++k) {
                        const keel::f64 d2 = (qnx - cornerNX[k]) * (qnx - cornerNX[k]) +
                                             (qny - cornerNY[k]) * (qny - cornerNY[k]);
                        if (d2 < nearD2) {
                            nearD2 = d2;
                            nearI = k;
                        }
                    }

                    img_fallback.found = true;
                    img_fallback.series_node_id = cid;
                    img_fallback.point_index = cornerR[nearI] + cornerC[nearI] * rows;
                    img_fallback.exact_x = req.query_x;
                    img_fallback.exact_y = req.query_y;
                    img_fallback.has_z = false;
                    img_fallback.exact_z = 0.0;
                    img_fallback.has_c = !is_fixed && keel::is_finite(hitC);
                    img_fallback.exact_c = img_fallback.has_c ? hitC : 0.0;
                    img_fallback.right_y_axis = right_y;
                    if (is_fixed) {
                        img_fallback.series_color = fcol;
                    } else if (img_fallback.has_c) {
                        img_fallback.series_color = sampleWireLut(hitC, scol);
                    } else {
                        img_fallback.series_color = scol;
                    }
                    img_fallback.series_label = slbl.empty() ? keel::String::from("Surface") : slbl.clone();
                    return true;
                };

                bool hit_found = false;
                bool skip_full_scan = false;
                if (rows >= 8u && cols >= 8u) {
                    const keel::f64 x0 = surfX(0u, 0u);
                    const keel::f64 xN = surfX(0u, cols - 1u);
                    const keel::f64 y0 = surfY(0u, 0u);
                    const keel::f64 yN = surfY(rows - 1u, 0u);
                    if (keel::is_finite(x0) && keel::is_finite(xN) && keel::is_finite(y0) && keel::is_finite(yN)) {
                        const bool x_asc = (xN >= x0);
                        const bool y_asc = (yN >= y0);
                        auto binSearchAxis = [](keel::usize count, keel::f64 target, bool asc, auto&& sample) noexcept -> keel::usize {
                            keel::usize lo = 0u;
                            keel::usize hi = count - 1u;
                            while (lo < hi) {
                                const keel::usize mid = lo + (hi - lo) / 2u;
                                const keel::f64 v = sample(mid);
                                if (asc ? (v < target) : (v > target)) lo = mid + 1u;
                                else hi = mid;
                            }
                            return lo;
                        };
                        const keel::usize c_cand = binSearchAxis(cols, req.query_x, x_asc, [&](keel::usize c) noexcept { return surfX(0u, c); });
                        const keel::usize r_cand = binSearchAxis(rows, req.query_y, y_asc, [&](keel::usize r) noexcept { return surfY(r, 0u); });
                        const keel::usize r_lo = (r_cand > 0u) ? (r_cand - 1u) : 0u;
                        const keel::usize r_hi = keel::min(rows - 2u, r_cand + 1u);
                        const keel::usize c_lo = (c_cand > 0u) ? (c_cand - 1u) : 0u;
                        const keel::usize c_hi = keel::min(cols - 2u, c_cand + 1u);
                        for (keel::usize r = r_lo; r <= r_hi && !hit_found; ++r) {
                            for (keel::usize c = c_lo; c <= c_hi; ++c) {
                                if (testCell(r, c)) {
                                    hit_found = true;
                                    break;
                                }
                            }
                        }
                        if (!hit_found && !x_is_mat && !y_is_mat) {
                            bool mono_x = true;
                            for (keel::usize c = 1u; c < cols; ++c) {
                                const keel::f64 a = surfX(0u, c - 1u);
                                const keel::f64 b = surfX(0u, c);
                                if (!keel::is_finite(a) || !keel::is_finite(b) || (x_asc ? (b < a) : (b > a))) {
                                    mono_x = false;
                                    break;
                                }
                            }
                            bool mono_y = true;
                            if (mono_x) {
                                for (keel::usize r = 1u; r < rows; ++r) {
                                    const keel::f64 a = surfY(r - 1u, 0u);
                                    const keel::f64 b = surfY(r, 0u);
                                    if (!keel::is_finite(a) || !keel::is_finite(b) || (y_asc ? (b < a) : (b > a))) {
                                        mono_y = false;
                                        break;
                                    }
                                }
                            }
                            skip_full_scan = mono_x && mono_y;
                        }
                    }
                }
                if (!hit_found && !skip_full_scan) {
                    for (keel::usize r = 0u; r + 1u < rows && !hit_found; ++r) {
                        for (keel::usize c = 0u; c + 1u < cols; ++c) {
                            if (testCell(r, c)) {
                                hit_found = true;
                                break;
                            }
                        }
                    }
                }
            }
            continue;
        }

        worker_detail::FastVecReader xr{};
        worker_detail::FastVecReader yr{};
        worker_detail::FastVecReader zr{};
        bool has_z = false;

        auto applyScatterColor = [&](const Value* raw_c, keel::usize n, keel::usize best_i) {
            if (raw_c == nullptr || !raw_c->isNumeric() || raw_c->isEmpty()) return;
            if (raw_c->dims().rows() == 1u && raw_c->dims().cols() == 3u) {
                WireRgb fixed_rgb{};
                if (worker_detail::extractWireRgb(*raw_c, fixed_rgb)) {
                    resp.series_color = fixed_rgb;
                }
                return;
            }
            if (raw_c->dims().rows() == n && raw_c->dims().cols() == 3u) {
                keel::ArenaTemp scratch = keel::get_scratch(mr);
                const keel::ArrayRef<keel::f64> cdv = coerce::viewDouble(*raw_c, scratch);
                resp.series_color = WireRgb(
                    worker_detail::clampByte01(cdv[best_i + 0u * n]),
                    worker_detail::clampByte01(cdv[best_i + 1u * n]),
                    worker_detail::clampByte01(cdv[best_i + 2u * n])
                );
                return;
            }
            if (raw_c->numel() == n) {
                const worker_detail::FastVecReader cr = worker_detail::FastVecReader::fromValue(*raw_c);
                const keel::f64 cv_pt = cr.at(best_i);
                if (!keel::is_finite(cv_pt)) return;
                resp.has_c = true;
                resp.exact_c = cv_pt;

                keel::f64 clo = 0.0;
                keel::f64 chi = 1.0;
                bool clim_ok = false;
                if (scene.hasProperty(req.axes_node_id, "CLim")) {
                    const Value clv = scene.getProperty(req.axes_node_id, "CLim", mr);
                    if (clv.isNumeric() && clv.numel() >= 2u) {
                        keel::ArenaTemp scratch = keel::get_scratch(mr);
                        const keel::ArrayRef<keel::f64> dv = coerce::viewDouble(clv, scratch);
                        if (keel::is_finite(dv[0u]) && keel::is_finite(dv[1u]) && dv[1u] > dv[0u]) {
                            clo = dv[0u];
                            chi = dv[1u];
                            clim_ok = true;
                        }
                    }
                }
                if (!clim_ok) {
                    keel::f64 lo = keel::Limits<keel::f64>::infinity();
                    keel::f64 hi = -keel::Limits<keel::f64>::infinity();
                    for (keel::usize k = 0u; k < n; ++k) {
                        const keel::f64 v = cr.at(k);
                        if (keel::is_finite(v)) {
                            lo = keel::min(lo, v);
                            hi = keel::max(hi, v);
                        }
                    }
                    if (keel::is_finite(lo) && keel::is_finite(hi) && hi > lo) {
                        clo = lo;
                        chi = hi;
                        clim_ok = true;
                    }
                }
                if (clim_ok) {
                    keel::Array<WireRgb> lut;
                    keel::String cmap_name;
                    bool cmap_rev = false;
                    worker_detail::buildColormapLut256(
                        scene, req.axes_node_id, scene.parentOf(req.axes_node_id), mr,
                        lut, cmap_name, cmap_rev
                    );
                    if (!lut.empty()) {
                        const keel::f64 t = keel::clamp((cv_pt - clo) / (chi - clo), 0.0, 1.0);
                        const keel::usize max_idx = lut.size() - 1u;
                        const keel::usize raw_idx = keel::as<keel::usize>(keel::round_i64(t * keel::as<keel::f64>(max_idx)));
                        const keel::usize lut_idx = cmap_rev ? (max_idx - keel::min(raw_idx, max_idx)) : keel::min(raw_idx, max_idx);
                        resp.series_color = lut[lut_idx];
                    }
                }
            }
        };

        const bool x_log_ok = req.x_log && req.x_lo > 0.0 && req.x_hi > req.x_lo;
        const keel::f64 x_base = x_log_ok ? keel::log10(req.x_lo) : req.x_lo;
        const keel::f64 x_inv = x_log_ok
            ? (1.0 / (keel::log10(req.x_hi) - x_base))
            : (1.0 / ((req.x_hi > req.x_lo) ? (req.x_hi - req.x_lo) : 1.0));
        const bool y_log_ok = y_log && y_lo > 0.0 && y_hi > y_lo;
        const keel::f64 y_base = y_log_ok ? keel::log10(y_lo) : y_lo;
        const keel::f64 y_inv = y_log_ok
            ? (1.0 / (keel::log10(y_hi) - y_base))
            : (1.0 / ((y_hi > y_lo) ? (y_hi - y_lo) : 1.0));
        auto fastNormX = [&](keel::f64 val) noexcept -> keel::f64 {
            if (req.x_log) {
                if (!x_log_ok || val <= 0.0) return keel::Limits<keel::f64>::quiet_nan();
                return (keel::log10(val) - x_base) * x_inv;
            }
            return (val - x_base) * x_inv;
        };
        auto fastNormY = [&](keel::f64 val) noexcept -> keel::f64 {
            if (y_log) {
                if (!y_log_ok || val <= 0.0) return keel::Limits<keel::f64>::quiet_nan();
                return (keel::log10(val) - y_base) * y_inv;
            }
            return (val - y_base) * y_inv;
        };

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
            const Value* raw_c = (ch_cls == gfx::ClassId::Scatter) ? scene.peekExplicitProperty(cid, "CData") : nullptr;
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
                if (req.x_hi > req.x_lo && worker_detail::checkNonDecreasingX(xr, n)) {
                    if (!req.x_log) {
                        const keel::f64 rad_x = (req.x_hi - req.x_lo) * 0.085;
                        i0 = worker_detail::lowerBoundX(xr, n, req.query_x - rad_x);
                        i1 = worker_detail::upperBoundX(xr, n, req.query_x + rad_x);
                        if (i0 > 0u) --i0;
                        i1 = keel::min(n, i1 + 1u);
                    } else if (req.x_lo > 0.0 && req.query_x > 0.0) {
                        const keel::f64 factor = keel::pow(req.x_hi / req.x_lo, 0.085);
                        i0 = worker_detail::lowerBoundX(xr, n, req.query_x / factor);
                        i1 = worker_detail::upperBoundX(xr, n, req.query_x * factor);
                        if (i0 > 0u) --i0;
                        i1 = keel::min(n, i1 + 1u);
                    }
                }
                bool hit_this = false;
                keel::usize best_i = 0u;
                for (keel::usize i = i0; i < i1; ++i) {
                    const keel::f64 px = xr.at(i);
                    const keel::f64 py = yr.at(i);
                    if (!keel::is_finite(px) || !keel::is_finite(py)) continue;
                    const keel::f64 dx = fastNormX(px) - qnx;
                    const keel::f64 dy = fastNormY(py) - qny;
                    const keel::f64 d2 = dx * dx + dy * dy;
                    if (d2 < best_dist2) {
                        best_dist2 = d2;
                        hit_this = true;
                        best_i = i;
                    }
                }
                if (hit_this) {
                    resp.found = true;
                    resp.series_node_id = cid;
                    resp.point_index = best_i;
                    resp.exact_x = xr.at(best_i);
                    resp.exact_y = yr.at(best_i);
                    resp.has_z = has_z && (best_i < zr.len);
                    resp.exact_z = resp.has_z ? zr.at(best_i) : 0.0;
                    resp.has_c = false;
                    resp.exact_c = 0.0;
                    resp.right_y_axis = right_y;
                    resp.series_color = scol;
                    resp.series_label = slbl.clone();
                    if (ch_cls == gfx::ClassId::Scatter) {
                        applyScatterColor(raw_c, n, best_i);
                    }
                }
                continue;
            }
            const Value xv = scene.getProperty(cid, "XData", mr);
            const Value yv = scene.getProperty(cid, "YData", mr);
            const Value zv = scene.hasProperty(cid, "ZData") ? scene.getProperty(cid, "ZData", mr) : Value();
            const Value cv = (ch_cls == gfx::ClassId::Scatter && scene.hasProperty(cid, "CData"))
                ? scene.getProperty(cid, "CData", mr)
                : Value();
            const keel::Array<keel::f64> x_arr = worker_detail::extractVec1D(xv);
            const keel::Array<keel::f64> y_arr = worker_detail::extractVec1D(yv);
            const keel::Array<keel::f64> z_arr = worker_detail::extractVec1D(zv);
            const keel::usize n_fb = keel::min(x_arr.size(), y_arr.size());
            bool hit_this = false;
            keel::usize best_i = 0u;
            for (keel::usize i = 0u; i < n_fb; ++i) {
                const keel::f64 px = x_arr[i];
                const keel::f64 py = y_arr[i];
                if (!keel::is_finite(px) || !keel::is_finite(py)) continue;
                const keel::f64 dx = fastNormX(px) - qnx;
                const keel::f64 dy = fastNormY(py) - qny;
                const keel::f64 d2 = dx * dx + dy * dy;
                if (d2 < best_dist2) {
                    best_dist2 = d2;
                    hit_this = true;
                    best_i = i;
                }
            }
            if (hit_this) {
                resp.found = true;
                resp.series_node_id = cid;
                resp.point_index = best_i;
                resp.exact_x = x_arr[best_i];
                resp.exact_y = y_arr[best_i];
                resp.has_z = (best_i < z_arr.size());
                resp.exact_z = resp.has_z ? z_arr[best_i] : 0.0;
                resp.has_c = false;
                resp.exact_c = 0.0;
                resp.right_y_axis = right_y;
                resp.series_color = scol;
                resp.series_label = slbl.clone();
                if (ch_cls == gfx::ClassId::Scatter && !cv.isEmpty()) {
                    applyScatterColor(&cv, n_fb, best_i);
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


} // namespace numkit::ide
