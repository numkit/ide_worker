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
) {
    const keel::usize n = is_3d ? keel::min(xr.len, keel::min(yr.len, zr.len)) : keel::min(xr.len, yr.len);
    dst.raw_point_count = n;
    if (n == 0u) return;

    const FastVecReader sr = FastVecReader::fromValue(size_val);
    const bool scalar_size = (sr.len == 1u);
    const bool vec_size = (sr.len == n);
    if (scalar_size) {
        const keel::f64 area = sr.at(0u);
        if (keel::is_finite(area) && area > 0.0) {
            dst.marker_size = keel::as<keel::f32>(keel::sqrt(area));
        }
    }

    const bool single_rgb_cdata = cdata_val.isNumeric() && cdata_val.dims().rows() == 1u && cdata_val.dims().cols() == 3u;
    const bool rgb_cdata = !single_rgb_cdata && cdata_val.isNumeric() && cdata_val.dims().rows() == n && cdata_val.dims().cols() == 3u;
    const bool vec_cdata = !single_rgb_cdata && !rgb_cdata && cdata_val.isNumeric() && cdata_val.numel() == n;
    const FastVecReader cr = vec_cdata ? FastVecReader::fromValue(cdata_val) : FastVecReader{};
    keel::ArenaTemp cdata_scratch = keel::get_scratch();
    const keel::ArrayRef<keel::f64> rgb_cdv = rgb_cdata ? coerce::viewDouble(cdata_val, cdata_scratch) : keel::ArrayRef<keel::f64>{};
    if (single_rgb_cdata) {
        WireRgb singleRgb{};
        if (extractWireRgb(cdata_val, singleRgb)) {
            dst.color = singleRgb;
            if (dst.marker_face_mode != WireColorMode::Fixed) dst.marker_face_color = singleRgb;
            if (dst.marker_edge_mode != WireColorMode::Fixed) dst.marker_edge_color = singleRgb;
        }
    }

    constexpr keel::usize kExactScatterMax = 25000u;
    if (n <= kExactScatterMax) {
        dst.x = copyAllVec(xr);
        dst.y = copyAllVec(yr);
        if (is_3d) dst.z = copyAllVec(zr);
        if (vec_size) dst.sizes = copyAllVec(sr);
        if (rgb_cdata) {
            dst.cdata_cols = 3u;
            dst.cdata.resize(n * 3u);
            for (keel::usize i = 0u; i < n; ++i) {
                dst.cdata[i * 3u + 0u] = rgb_cdv[i + 0u * n];
                dst.cdata[i * 3u + 1u] = rgb_cdv[i + 1u * n];
                dst.cdata[i * 3u + 2u] = rgb_cdv[i + 2u * n];
            }
        } else if (vec_cdata) {
            dst.cdata_cols = 1u;
            dst.cdata = copyAllVec(cr);
        }
        return;
    }

    // Viewport filter + 2D spatial bin occupancy grid (320 x 240 x 2 slots = max ~38k points)
    const keel::f64 x_pad = (x_hi > x_lo) ? (x_hi - x_lo) * 0.05 : 1.0;
    const keel::f64 y_pad = (y_hi > y_lo) ? (y_hi - y_lo) * 0.05 : 1.0;
    const keel::f64 vx0 = x_lo - x_pad;
    const keel::f64 vx1 = x_hi + x_pad;
    const keel::f64 vy0 = y_lo - y_pad;
    const keel::f64 vy1 = y_hi + y_pad;
    const keel::f64 inv_dx = (vx1 > vx0) ? (320.0 / (vx1 - vx0)) : 1.0;
    const keel::f64 inv_dy = (vy1 > vy0) ? (240.0 / (vy1 - vy0)) : 1.0;

    // First check how many points fall inside the current 2D view window
    keel::Array<keel::usize> vis_indices;
    if (clip_to_viewport && vx1 > vx0 && vy1 > vy0) {
        for (keel::usize i = 0u; i < n; ++i) {
            const keel::f64 xv = xr.at(i);
            const keel::f64 yv = yr.at(i);
            if (xv >= vx0 && xv <= vx1 && yv >= vy0 && yv <= vy1) {
                if (vis_indices.size() <= kExactScatterMax) {
                    vis_indices.push_back(i);
                } else {
                    break;
                }
            }
        }
    }

    auto emitPoint = [&](keel::usize i) {
        dst.x.push_back(xr.at(i));
        dst.y.push_back(yr.at(i));
        if (is_3d) dst.z.push_back(zr.at(i));
        if (vec_size) dst.sizes.push_back(sr.at(i));
        if (rgb_cdata) {
            dst.cdata.push_back(rgb_cdv[i + 0u * n]);
            dst.cdata.push_back(rgb_cdv[i + 1u * n]);
            dst.cdata.push_back(rgb_cdv[i + 2u * n]);
        } else if (vec_cdata) {
            dst.cdata.push_back(cr.at(i));
        }
    };

    if (rgb_cdata) dst.cdata_cols = 3u;
    else if (vec_cdata) dst.cdata_cols = 1u;

    if (clip_to_viewport && !vis_indices.empty() && vis_indices.size() <= kExactScatterMax) {
        dst.x.reserve(vis_indices.size());
        dst.y.reserve(vis_indices.size());
        for (keel::usize k = 0u; k < vis_indices.size(); ++k) {
            emitPoint(vis_indices[k]);
        }
        dst.decimated = (vis_indices.size() < n);
        return;
    }

    dst.decimated = true;
    constexpr keel::usize kGridW = 320u;
    constexpr keel::usize kGridH = 240u;
    keel::Array<keel::u8> cell_counts;
    cell_counts.resize(kGridW * kGridH, 0u);

    dst.x.reserve(kExactScatterMax);
    dst.y.reserve(kExactScatterMax);

    const keel::usize stride = !clip_to_viewport ? keel::max<keel::usize>(1u, n / kExactScatterMax) : 1u;
    for (keel::usize i = 0u; i < n; i += stride) {
        const keel::f64 xv = xr.at(i);
        const keel::f64 yv = yr.at(i);
        if (!keel::is_finite(xv) || !keel::is_finite(yv)) continue;
        if (is_3d && !keel::is_finite(zr.at(i))) continue;
        if (clip_to_viewport) {
            if (xv < vx0 || xv > vx1 || yv < vy0 || yv > vy1) continue;
            const keel::usize gx = keel::min<keel::usize>(kGridW - 1u, keel::as<keel::usize>(keel::max(0.0, (xv - vx0) * inv_dx)));
            const keel::usize gy = keel::min<keel::usize>(kGridH - 1u, keel::as<keel::usize>(keel::max(0.0, (yv - vy0) * inv_dy)));
            const keel::usize cell = gy * kGridW + gx;
            if (cell_counts[cell] >= 2u) continue;
            ++cell_counts[cell];
        }
        emitPoint(i);
    }
}

void computeBoxSummaries(
    const Value& x_val,
    const Value& y_val,
    keel::Array<WireBoxSummary>& out_boxes
) {
    out_boxes.clear();
    if (!y_val.isNumeric() || y_val.isEmpty()) return;

    auto summarizeSample = [](keel::Array<keel::f64>& vals, keel::f64 x_pos, keel::f64 width) -> WireBoxSummary {
        WireBoxSummary b;
        b.x_pos = x_pos;
        b.box_width = width;
        if (vals.empty()) return b;
        keel::sort(vals.begin(), vals.end());
        auto quantile = [&](keel::f64 p) -> keel::f64 {
            if (vals.size() == 1u) return vals[0u];
            const keel::f64 idx = p * keel::as<keel::f64>(vals.size() - 1u);
            const keel::usize i0 = keel::as<keel::usize>(keel::floor(idx));
            const keel::usize i1 = keel::min(i0 + 1u, vals.size() - 1u);
            const keel::f64 f = idx - keel::as<keel::f64>(i0);
            return vals[i0] * (1.0 - f) + vals[i1] * f;
        };
        b.q1 = quantile(0.25);
        b.median = quantile(0.50);
        b.q3 = quantile(0.75);
        const keel::f64 iqr = b.q3 - b.q1;
        const keel::f64 fence_lo = b.q1 - 1.5 * iqr;
        const keel::f64 fence_hi = b.q3 + 1.5 * iqr;
        b.whisker_lo = b.q1;
        b.whisker_hi = b.q3;
        bool set_lo = false;
        for (keel::usize i = 0u; i < vals.size(); ++i) {
            const keel::f64 v = vals[i];
            if (v < fence_lo || v > fence_hi) {
                if (b.outliers.size() < 512u) {
                    b.outliers.push_back(v);
                }
            } else {
                if (!set_lo) {
                    b.whisker_lo = v;
                    set_lo = true;
                }
                b.whisker_hi = v;
            }
        }
        return b;
    };

    const keel::usize rows = y_val.dims().rows();
    const keel::usize cols = y_val.dims().cols();
    keel::ArenaTemp scratch = keel::get_scratch();
    const keel::ArrayRef<keel::f64> yv_dbl = coerce::viewDouble(y_val, scratch);
    if (x_val.isNumeric() && !x_val.isEmpty() && x_val.numel() == y_val.numel()) {
        const keel::ArrayRef<keel::f64> xv_dbl = coerce::viewDouble(x_val, scratch);
        // Grouped by distinct X values
        keel::Array<keel::f64> groups;
        for (keel::usize i = 0u; i < xv_dbl.size(); ++i) {
            const keel::f64 gx = xv_dbl[i];
            if (!keel::is_finite(gx)) continue;
            bool exists = false;
            for (keel::usize k = 0u; k < groups.size(); ++k) {
                if (groups[k] == gx) { exists = true; break; }
            }
            if (!exists && groups.size() < 256u) {
                groups.push_back(gx);
            }
        }
        keel::sort(groups.begin(), groups.end());
        keel::f64 min_gap = 1.0;
        for (keel::usize k = 1u; k < groups.size(); ++k) {
            min_gap = keel::min(min_gap, keel::max(0.1, groups[k] - groups[k - 1u]));
        }
        for (keel::usize g = 0u; g < groups.size(); ++g) {
            keel::Array<keel::f64> sample;
            for (keel::usize i = 0u; i < yv_dbl.size(); ++i) {
                if (xv_dbl[i] == groups[g]) {
                    const keel::f64 yv = yv_dbl[i];
                    if (keel::is_finite(yv)) sample.push_back(yv);
                }
            }
            if (!sample.empty()) {
                out_boxes.push_back(summarizeSample(sample, groups[g], min_gap * 0.5));
            }
        }
        return;
    }

    if (rows == 1u || cols == 1u) {
        keel::Array<keel::f64> sample;
        sample.reserve(yv_dbl.size());
        for (keel::usize i = 0u; i < yv_dbl.size(); ++i) {
            const keel::f64 yv = yv_dbl[i];
            if (keel::is_finite(yv)) sample.push_back(yv);
        }
        out_boxes.push_back(summarizeSample(sample, 1.0, 0.5));
    } else {
        for (keel::usize c = 0u; c < cols; ++c) {
            keel::Array<keel::f64> sample;
            sample.reserve(rows);
            for (keel::usize r = 0u; r < rows; ++r) {
                const keel::f64 yv = yv_dbl[r + c * rows];
                if (keel::is_finite(yv)) sample.push_back(yv);
            }
            out_boxes.push_back(summarizeSample(sample, keel::as<keel::f64>(c + 1u), 0.5));
        }
    }
}

void extractGrid2DDownsampled(
    const Value& x_val,
    const Value& y_val,
    const Value& z_val,
    const Value& c_val,
    keel::usize max_dim,
    WireSeriesData& dst
) {
    if (!z_val.isNumeric() || z_val.isEmpty()) return;
    const keel::usize src_r = z_val.dims().rows();
    const keel::usize src_c = z_val.dims().cols();
    if (src_r == 0u || src_c == 0u) return;

    dst.raw_point_count = src_r * src_c;
    const keel::usize max_nodes = max_dim * max_dim;
    keel::usize dst_r = src_r;
    keel::usize dst_c = src_c;
    if (src_r * src_c > max_nodes) {
        const keel::f64 ratio = keel::sqrt(keel::as<keel::f64>(max_nodes) / keel::as<keel::f64>(src_r * src_c));
        dst_r = keel::clamp<keel::usize>(
            keel::as<keel::usize>(keel::round_i64(keel::as<keel::f64>(src_r) * ratio)),
            keel::min<keel::usize>(src_r, 2u),
            src_r
        );
        dst_c = keel::clamp<keel::usize>(
            keel::as<keel::usize>(keel::round_i64(keel::as<keel::f64>(src_c) * ratio)),
            keel::min<keel::usize>(src_c, 2u),
            src_c
        );
    }
    dst.decimated = (dst_r < src_r || dst_c < src_c);
    dst.grid_rows = keel::as<keel::u32>(dst_r);
    dst.grid_cols = keel::as<keel::u32>(dst_c);

    const bool x_is_mat = x_val.isNumeric() && x_val.dims().rows() == src_r && x_val.dims().cols() == src_c;
    const bool y_is_mat = y_val.isNumeric() && y_val.dims().rows() == src_r && y_val.dims().cols() == src_c;
    const bool has_c_mat = c_val.isNumeric() && c_val.dims().rows() == src_r && c_val.dims().cols() == src_c;

    keel::ArenaTemp scratch = keel::get_scratch();
    const keel::ArrayRef<keel::f64> zv_dbl = coerce::viewDouble(z_val, scratch);
    const keel::ArrayRef<keel::f64> xv_dbl = x_val.isNumeric() ? coerce::viewDouble(x_val, scratch) : keel::ArrayRef<keel::f64>{};
    const keel::ArrayRef<keel::f64> yv_dbl = y_val.isNumeric() ? coerce::viewDouble(y_val, scratch) : keel::ArrayRef<keel::f64>{};
    const keel::ArrayRef<keel::f64> cv_dbl = has_c_mat ? coerce::viewDouble(c_val, scratch) : keel::ArrayRef<keel::f64>{};

    // Compute exact color range across the full undecimated source matrix first.
    keel::f64 c_lo = keel::Limits<keel::f64>::infinity();
    keel::f64 c_hi = -keel::Limits<keel::f64>::infinity();
    const keel::ArrayRef<keel::f64> full_c = has_c_mat ? cv_dbl : zv_dbl;
    for (keel::usize k = 0u; k < full_c.size(); ++k) {
        const keel::f64 v = full_c[k];
        if (keel::is_finite(v)) {
            c_lo = keel::min(c_lo, v);
            c_hi = keel::max(c_hi, v);
        }
    }
    const keel::f64 c_mid = (keel::is_finite(c_lo) && keel::is_finite(c_hi)) ? (0.5 * (c_lo + c_hi)) : 0.0;

    auto mapIdx = [](keel::usize i, keel::usize dst_n, keel::usize src_n) -> keel::usize {
        if (dst_n <= 1u || src_n <= 1u) return 0u;
        if (i + 1u == dst_n) return src_n - 1u;
        return keel::min(src_n - 1u, (i * (src_n - 1u)) / (dst_n - 1u));
    };

    // Store X as 1D (length dst_c) or 2D row-major (dst_r * dst_c), Y as 1D (length dst_r) or 2D row-major
    if (x_is_mat) {
        dst.x.resize(dst_r * dst_c);
        for (keel::usize r = 0u; r < dst_r; ++r) {
            const keel::usize sr = mapIdx(r, dst_r, src_r);
            for (keel::usize c = 0u; c < dst_c; ++c) {
                const keel::usize sc = mapIdx(c, dst_c, src_c);
                dst.x[r * dst_c + c] = xv_dbl[sr + sc * src_r];
            }
        }
    } else {
        dst.x.resize(dst_c);
        for (keel::usize c = 0u; c < dst_c; ++c) {
            const keel::usize sc = mapIdx(c, dst_c, src_c);
            dst.x[c] = (x_val.isNumeric() && sc < xv_dbl.size())
                ? xv_dbl[sc]
                : keel::as<keel::f64>(sc + 1u);
        }
    }

    if (y_is_mat) {
        dst.y.resize(dst_r * dst_c);
        for (keel::usize r = 0u; r < dst_r; ++r) {
            const keel::usize sr = mapIdx(r, dst_r, src_r);
            for (keel::usize c = 0u; c < dst_c; ++c) {
                const keel::usize sc = mapIdx(c, dst_c, src_c);
                dst.y[r * dst_c + c] = yv_dbl[sr + sc * src_r];
            }
        }
    } else {
        dst.y.resize(dst_r);
        for (keel::usize r = 0u; r < dst_r; ++r) {
            const keel::usize sr = mapIdx(r, dst_r, src_r);
            dst.y[r] = (y_val.isNumeric() && sr < yv_dbl.size())
                ? yv_dbl[sr]
                : keel::as<keel::f64>(sr + 1u);
        }
    }

    dst.z.resize(dst_r * dst_c);
    if (has_c_mat) {
        dst.cdata_cols = 1u;
        dst.cdata.resize(dst_r * dst_c);
    }

    const bool peak_preserve = dst.decimated && x_is_mat && y_is_mat && has_c_mat;
    for (keel::usize r = 0u; r < dst_r; ++r) {
        const keel::usize sr = mapIdx(r, dst_r, src_r);
        const keel::usize r0 = (r == 0u) ? 0u : ((r * src_r) / dst_r);
        const keel::usize r1 = (r + 1u == dst_r) ? src_r : keel::max(r0 + 1u, ((r + 1u) * src_r) / dst_r);
        for (keel::usize c = 0u; c < dst_c; ++c) {
            const keel::usize sc = mapIdx(c, dst_c, src_c);
            const keel::f64 zv = zv_dbl[sr + sc * src_r];
            dst.z[r * dst_c + c] = zv;
            if (has_c_mat) {
                keel::f64 cv = cv_dbl[sr + sc * src_r];
                if (peak_preserve && r > 0u && r + 1u < dst_r && c > 0u && c + 1u < dst_c && keel::is_finite(cv)) {
                    const keel::usize c0 = (c * src_c) / dst_c;
                    const keel::usize c1 = keel::max(c0 + 1u, ((c + 1u) * src_c) / dst_c);
                    keel::f64 best_dev = keel::abs(cv - c_mid);
                    for (keel::usize br = r0; br < r1; ++br) {
                        for (keel::usize bc = c0; bc < c1; ++bc) {
                            const keel::f64 sv = cv_dbl[br + bc * src_r];
                            if (keel::is_finite(sv)) {
                                const keel::f64 dev = keel::abs(sv - c_mid);
                                if (dev > best_dev) {
                                    best_dev = dev;
                                    cv = sv;
                                }
                            }
                        }
                    }
                }
                dst.cdata[r * dst_c + c] = cv;
            }
        }
    }
    if (keel::is_finite(c_lo) && keel::is_finite(c_hi)) {
        dst.c_min = c_lo;
        dst.c_max = (c_hi > c_lo) ? c_hi : (c_lo + 1.0);
    }
}

[[nodiscard]] const WireAxesViewOverride* findAxesOverride(
    const FigureViewRequest& req,
    keel::i32 axes_node_id
) noexcept {
    for (keel::usize i = 0u; i < req.overrides.size(); ++i) {
        if (req.overrides[i].axes_node_id == axes_node_id) {
            return &req.overrides[i];
        }
    }
    return nullptr;
}

[[nodiscard]] keel::String makeFigureDisplayTitle(
    keel::i32 fig_number,
    bool number_title,
    keel::StringRef name
) {
    if (number_title && fig_number > 0) {
        if (name.empty()) {
            return keel::format("Figure {}", fig_number);
        }
        return keel::format("Figure {}: {}", fig_number, name);
    }
    if (!name.empty()) {
        return keel::String::from(name);
    }
    return keel::format("Figure {}", keel::max<keel::i32>(1, fig_number));
}

[[nodiscard]] keel::u32 countFigureAxes(const gfx::GraphicsScene& scene, gfx::NodeId fig_id) noexcept {
    keel::u32 count = 0u;
    const keel::ArrayRef<gfx::NodeId> fig_children = scene.childIds(fig_id);
    for (keel::usize i = 0u; i < fig_children.size(); ++i) {
        const gfx::NodeId cid = fig_children[i];
        const gfx::ClassId ccls = scene.classOf(cid);
        if (ccls == gfx::ClassId::Axes ||
            ccls == gfx::ClassId::PolarAxes ||
            ccls == gfx::ClassId::HeatmapChart) {
            ++count;
        } else if (ccls == gfx::ClassId::TiledChartLayout) {
            const keel::ArrayRef<gfx::NodeId> t_children = scene.childIds(cid);
            for (keel::usize j = 0u; j < t_children.size(); ++j) {
                const gfx::ClassId tcls = scene.classOf(t_children[j]);
                if (tcls == gfx::ClassId::Axes ||
                    tcls == gfx::ClassId::PolarAxes ||
                    tcls == gfx::ClassId::HeatmapChart) {
                    ++count;
                }
            }
        }
    }
    return count;
}

} // namespace worker_detail

} // namespace numkit::ide
