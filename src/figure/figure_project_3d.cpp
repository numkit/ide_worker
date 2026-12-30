#include "figure/figure_service.hpp"

#include <keel/algo.h>
#include <keel/arena.h>
#include <keel/array.h>
#include <keel/core.h>
#include <keel/math.h>
#include <keel/memory.h>
#include <keel/string.h>

#include <numkit/graphics/graphics_scene.hpp>
#include <numkit/value/coercions.hpp>

#include "figure/figure_internal.hpp"

namespace numkit::ide::worker_detail {

namespace {

void mulMat4ColMajor(const keel::f64 A[16], const keel::f64 B[16], keel::f64 C[16]) noexcept {
    for (keel::usize col = 0u; col < 4u; ++col) {
        for (keel::usize row = 0u; row < 4u; ++row) {
            C[row + col * 4u] = A[row + 0u] * B[0u + col * 4u]
                              + A[row + 4u] * B[1u + col * 4u]
                              + A[row + 8u] * B[2u + col * 4u]
                              + A[row + 12u] * B[3u + col * 4u];
        }
    }
}

inline void transformPt4(
    const keel::f64 M[16],
    bool is_ident,
    keel::f64 x,
    keel::f64 y,
    keel::f64 z,
    keel::f64& ox,
    keel::f64& oy,
    keel::f64& oz
) noexcept {
    if (is_ident) {
        ox = x; oy = y; oz = z;
        return;
    }
    ox = M[0] * x + M[4] * y + M[8] * z + M[12];
    oy = M[1] * x + M[5] * y + M[9] * z + M[13];
    oz = M[2] * x + M[6] * y + M[10] * z + M[14];
}

void initWireSeriesCommon(
    const gfx::GraphicsScene& scene,
    gfx::NodeId cid,
    keel::Allocator* mr,
    WireSeriesData& ds
) {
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
        if (keel::is_finite(fa)) ds.face_alpha = keel::as<keel::f32>(keel::clamp(fa, 0.0, 1.0));
    }
    if (scene.hasProperty(cid, "FaceLighting")) {
        const keel::String fl = propStr(scene, cid, "FaceLighting", mr);
        ds.face_lighting_none = eqNoCase(fl.as_ref(), "none");
        ds.face_lighting_gouraud = eqNoCase(fl.as_ref(), "gouraud") || eqNoCase(fl.as_ref(), "phong");
    }
    if (scene.hasProperty(cid, "AmbientStrength")) {
        const keel::f64 v = propScalar(scene, cid, "AmbientStrength", mr);
        if (keel::is_finite(v)) ds.ambient_strength = keel::as<keel::f32>(keel::clamp(v, 0.0, 1.0));
    }
    if (scene.hasProperty(cid, "DiffuseStrength")) {
        const keel::f64 v = propScalar(scene, cid, "DiffuseStrength", mr);
        if (keel::is_finite(v)) ds.diffuse_strength = keel::as<keel::f32>(keel::clamp(v, 0.0, 1.0));
    }
    if (scene.hasProperty(cid, "SpecularStrength")) {
        const keel::f64 v = propScalar(scene, cid, "SpecularStrength", mr);
        if (keel::is_finite(v)) ds.specular_strength = keel::as<keel::f32>(keel::clamp(v, 0.0, 1.0));
    }
    if (scene.hasProperty(cid, "SpecularExponent")) {
        const keel::f64 v = propScalar(scene, cid, "SpecularExponent", mr);
        if (keel::is_finite(v) && v > 0.0) ds.specular_exponent = keel::as<keel::f32>(v);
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
}

void projectLightWire(
    const gfx::GraphicsScene& scene,
    gfx::NodeId cid,
    const keel::f64 curM[16],
    bool is_ident,
    keel::Allocator* mr,
    WireAxesData& dst
) {
    if (eqNoCase(propStr(scene, cid, "Visible", mr).as_ref(), "off")) return;
    WireLight3D lt;
    if (scene.hasProperty(cid, "Style")) {
        lt.infinite = !eqNoCase(propStr(scene, cid, "Style", mr).as_ref(), "local");
    }
    if (scene.hasProperty(cid, "Position")) {
        const Value pv = scene.getProperty(cid, "Position", mr);
        if (pv.isNumeric() && pv.numel() >= 3u) {
            keel::ArenaTemp scratch = keel::get_scratch(mr);
            const auto pd = coerce::viewDouble(pv, scratch);
            keel::f64 dx = pd[0u], dy = pd[1u], dz = pd[2u];
            if (!is_ident) {
                if (lt.infinite) {
                    dx = curM[0] * pd[0u] + curM[4] * pd[1u] + curM[8] * pd[2u];
                    dy = curM[1] * pd[0u] + curM[5] * pd[1u] + curM[9] * pd[2u];
                    dz = curM[2] * pd[0u] + curM[6] * pd[1u] + curM[10] * pd[2u];
                } else {
                    transformPt4(curM, false, pd[0u], pd[1u], pd[2u], dx, dy, dz);
                }
            }
            lt.dir_x = dx; lt.dir_y = dy; lt.dir_z = dz;
        }
    }
    if (scene.hasProperty(cid, "Color")) {
        WireRgb c;
        if (extractWireRgb(scene.getProperty(cid, "Color", mr), c)) {
            lt.r = keel::as<keel::f64>(c.r) / 255.0;
            lt.g = keel::as<keel::f64>(c.g) / 255.0;
            lt.b = keel::as<keel::f64>(c.b) / 255.0;
        }
    }
    dst.lights.push_back(lt);
}

void projectSurfaceWire3D(
    const gfx::GraphicsScene& scene,
    gfx::NodeId cid,
    const keel::f64 curM[16],
    bool is_ident,
    bool& auto_clim_set,
    keel::Allocator* mr,
    WireAxesData& dst
) {
    WireSeriesData ds;
    initWireSeriesCommon(scene, cid, mr, ds);
    ds.kind = WireChartKind::Surface;
    ds.is_3d = dst.is_3d || !is_ident;
    if (ds.is_3d) dst.is_3d = true;

    const Value xv = scene.getProperty(cid, "XData", mr);
    const Value yv = scene.getProperty(cid, "YData", mr);
    const Value zv = scene.getProperty(cid, "ZData", mr);
    const Value cv = scene.hasProperty(cid, "CData") ? scene.getProperty(cid, "CData", mr) : Value();
    const bool has_rgb_c = cv.isNumeric() && cv.dims().ndim() >= 3u && cv.dims().dim(2) == 3u &&
                           cv.dims().rows() == zv.dims().rows() && cv.dims().cols() == zv.dims().cols();

    if (is_ident && !has_rgb_c) {
        const bool y_log_eff = ds.right_y_axis ? dst.y2_log : dst.y_log;
        const keel::f64 y_lo_eff = ds.right_y_axis ? dst.y2_lo : dst.y_lo;
        const keel::f64 y_hi_eff = ds.right_y_axis ? dst.y2_hi : dst.y_hi;
        const keel::u32 grid_cap = (zv.dims().rows() * zv.dims().cols() <= 160000u) ? 400u : (dst.is_3d ? 180u : 362u);
        extractGrid2DDownsampled(
            xv, yv, zv, cv,
            grid_cap,
            ds, dst.x_log, y_log_eff, !dst.is_3d,
            dst.x_lo, dst.x_hi, y_lo_eff, y_hi_eff,
            &scene, cid
        );
        if (!auto_clim_set && ds.c_max > ds.c_min) {
            dst.c_lo = ds.c_min;
            dst.c_hi = ds.c_max;
            auto_clim_set = true;
        }
        dst.series.push_back(keel::move(ds));
        return;
    }

    const keel::usize src_r = zv.dims().rows();
    const keel::usize src_c = zv.dims().cols();
    if (src_r == 0u || src_c == 0u) return;
    ds.raw_point_count = src_r * src_c;
    const keel::usize max_dim = (src_r * src_c <= 160000u) ? 400u : 180u;
    const keel::usize stride_r = keel::max<keel::usize>(1u, src_r / max_dim);
    const keel::usize stride_c = keel::max<keel::usize>(1u, src_c / max_dim);
    keel::Array<keel::usize> r_idx, c_idx;
    for (keel::usize r = 0u; r < src_r; r += stride_r) r_idx.push_back(r);
    if (r_idx.back() != src_r - 1u) r_idx.push_back(src_r - 1u);
    for (keel::usize c = 0u; c < src_c; c += stride_c) c_idx.push_back(c);
    if (c_idx.back() != src_c - 1u) c_idx.push_back(src_c - 1u);

    const keel::usize ar = r_idx.size();
    const keel::usize ac = c_idx.size();
    ds.decimated = (ar < src_r || ac < src_c);
    ds.grid_rows = keel::as<keel::u32>(ar);
    ds.grid_cols = keel::as<keel::u32>(ac);
    ds.x.resize(ar * ac);
    ds.y.resize(ar * ac);
    ds.z.resize(ar * ac);

    keel::ArenaTemp scratch = keel::get_scratch(mr);
    const auto zdv = coerce::viewDouble(zv, scratch);
    const auto xdv = (xv.isNumeric() && !xv.isEmpty()) ? coerce::viewDouble(xv, scratch) : keel::ArrayRef<keel::f64>{};
    const auto ydv = (yv.isNumeric() && !yv.isEmpty()) ? coerce::viewDouble(yv, scratch) : keel::ArrayRef<keel::f64>{};
    const bool x_is_2d = (xv.dims().rows() == src_r && xv.dims().cols() == src_c);
    const bool y_is_2d = (yv.dims().rows() == src_r && yv.dims().cols() == src_c);

    for (keel::usize ir = 0u; ir < ar; ++ir) {
        const keel::usize sr = r_idx[ir];
        for (keel::usize ic = 0u; ic < ac; ++ic) {
            const keel::usize sc = c_idx[ic];
            const keel::usize s_off = sr + sc * src_r;
            const keel::usize d_off = ir * ac + ic;
            const keel::f64 rx = xdv.empty() ? keel::as<keel::f64>(sc + 1u)
                : (x_is_2d ? xdv[s_off] : xdv[keel::min(sc, xdv.size() - 1u)]);
            const keel::f64 ry = ydv.empty() ? keel::as<keel::f64>(sr + 1u)
                : (y_is_2d ? ydv[s_off] : ydv[keel::min(sr, ydv.size() - 1u)]);
            const keel::f64 rz = zdv[s_off];
            keel::f64 tx = rx, ty = ry, tz = rz;
            transformPt4(curM, is_ident, rx, ry, rz, tx, ty, tz);
            ds.x[d_off] = tx;
            ds.y[d_off] = ty;
            ds.z[d_off] = tz;
        }
    }

    if (has_rgb_c) {
        ds.cdata_cols = 3u;
        ds.cdata.resize(ar * ac * 3u);
        const keel::usize plane = src_r * src_c;
        const keel::f64 scale = (cv.type() == ValueType::UINT8) ? (1.0 / 255.0) : 1.0;
        const auto cdv = coerce::viewDouble(cv, scratch);
        for (keel::usize ir = 0u; ir < ar; ++ir) {
            const keel::usize sr = r_idx[ir];
            for (keel::usize ic = 0u; ic < ac; ++ic) {
                const keel::usize sc = c_idx[ic];
                const keel::usize s_off = sr + sc * src_r;
                const keel::usize d_base = (ir * ac + ic) * 3u;
                ds.cdata[d_base + 0u] = cdv[s_off + 0u * plane] * scale;
                ds.cdata[d_base + 1u] = cdv[s_off + 1u * plane] * scale;
                ds.cdata[d_base + 2u] = cdv[s_off + 2u * plane] * scale;
            }
        }
    } else if (cv.isNumeric() && cv.dims().ndim() == 2u &&
               cv.dims().rows() == src_r && cv.dims().cols() == src_c) {
        ds.cdata_cols = 1u;
        ds.cdata.resize(ar * ac);
        const auto cdv = coerce::viewDouble(cv, scratch);
        keel::f64 clo = keel::Limits<keel::f64>::infinity(), chi = -keel::Limits<keel::f64>::infinity();
        for (keel::usize ir = 0u; ir < ar; ++ir) {
            for (keel::usize ic = 0u; ic < ac; ++ic) {
                const keel::f64 val = cdv[r_idx[ir] + c_idx[ic] * src_r];
                ds.cdata[ir * ac + ic] = val;
                if (keel::is_finite(val)) { clo = keel::min(clo, val); chi = keel::max(chi, val); }
            }
        }
        if (keel::is_finite(clo) && keel::is_finite(chi) && chi > clo) {
            ds.c_min = clo; ds.c_max = chi;
            if (!auto_clim_set) { dst.c_lo = clo; dst.c_hi = chi; auto_clim_set = true; }
        }
    }
    dst.series.push_back(keel::move(ds));
}

void projectPatchWire3D(
    const gfx::GraphicsScene& scene,
    gfx::NodeId cid,
    const keel::f64 curM[16],
    bool is_ident,
    bool& auto_clim_set,
    keel::Allocator* mr,
    WireAxesData& dst
) {
    WireSeriesData ds;
    initWireSeriesCommon(scene, cid, mr, ds);
    ds.kind = WireChartKind::Patch;

    const Value faces = scene.hasProperty(cid, "Faces") ? scene.getProperty(cid, "Faces", mr) : Value();
    const Value verts = scene.hasProperty(cid, "Vertices") ? scene.getProperty(cid, "Vertices", mr) : Value();
    const Value xv = scene.hasProperty(cid, "XData") ? scene.getProperty(cid, "XData", mr) : Value();
    const Value yv = scene.hasProperty(cid, "YData") ? scene.getProperty(cid, "YData", mr) : Value();
    const Value zv = scene.hasProperty(cid, "ZData") ? scene.getProperty(cid, "ZData", mr) : Value();
    const Value cv = scene.hasProperty(cid, "CData") ? scene.getProperty(cid, "CData", mr) : Value();
    const Value fvcd = scene.hasProperty(cid, "FaceVertexCData") ? scene.getProperty(cid, "FaceVertexCData", mr) : Value();

    if (faces.isNumeric() && !faces.isEmpty() && verts.isNumeric() &&
        verts.dims().rows() > 0u && verts.dims().cols() >= 2u) {
        const keel::usize nf = faces.dims().rows();
        const keel::usize vpf = faces.dims().cols();
        const keel::usize nv = verts.dims().rows();
        const bool has_z = (verts.dims().cols() >= 3u);
        const bool vert_c1 = fvcd.isNumeric() && fvcd.dims().rows() == nv && fvcd.dims().cols() == 1u;
        const bool vert_c3 = fvcd.isNumeric() && fvcd.dims().rows() == nv && fvcd.dims().cols() == 3u;
        const bool face_c1 = !vert_c1 && fvcd.isNumeric() && fvcd.dims().rows() == nf && fvcd.dims().cols() == 1u;
        const bool face_c3 = !vert_c3 && fvcd.isNumeric() && fvcd.dims().rows() == nf && fvcd.dims().cols() == 3u;
        const keel::f64 c_scale = (fvcd.type() == ValueType::UINT8) ? (1.0 / 255.0) : 1.0;

        keel::ArenaTemp scratch = keel::get_scratch(mr);
        const auto fv = coerce::viewDouble(faces, scratch);
        const auto vtv = coerce::viewDouble(verts, scratch);
        const auto fvv = (vert_c1 || vert_c3 || face_c1 || face_c3) ? coerce::viewDouble(fvcd, scratch) : keel::ArrayRef<keel::f64>{};

        // Marker-only / 1-vertex-per-face Patch -> Scatter 3D
        if (!ds.marker.empty() && ((ds.face_mode == WireColorMode::None && ds.edge_mode == WireColorMode::None) || vpf < 3u)) {
            ds.kind = WireChartKind::Scatter;
            ds.line_style = WireLineStyle::None;
            const keel::usize total = nf * vpf;
            ds.raw_point_count = total;
            ds.x.reserve(total);
            ds.y.reserve(total);
            if (has_z || !is_ident) ds.z.reserve(total);
            if (vert_c3 || face_c3) { ds.cdata_cols = 3u; ds.cdata.reserve(total * 3u); }
            else if (vert_c1 || face_c1) { ds.cdata_cols = 1u; ds.cdata.reserve(total); }

            bool any_z = false;
            for (keel::usize f = 0u; f < nf; ++f) {
                for (keel::usize k = 0u; k < vpf; ++k) {
                    const keel::f64 raw_idx = fv[f + k * nf];
                    if (!keel::is_finite(raw_idx) || raw_idx < 1.0) continue;
                    const keel::usize vi = keel::min(nv - 1u, keel::as<keel::usize>(raw_idx - 1.0));
                    keel::f64 tx = 0.0, ty = 0.0, tz = 0.0;
                    transformPt4(curM, is_ident, vtv[vi], vtv[vi + nv], has_z ? vtv[vi + 2u * nv] : 0.0, tx, ty, tz);
                    ds.x.push_back(tx);
                    ds.y.push_back(ty);
                    if (has_z || !is_ident) {
                        ds.z.push_back(tz);
                        if (keel::is_finite(tz)) any_z = true;
                    }
                    if (vert_c3) {
                        ds.cdata.push_back(fvv[vi] * c_scale);
                        ds.cdata.push_back(fvv[vi + nv] * c_scale);
                        ds.cdata.push_back(fvv[vi + 2u * nv] * c_scale);
                    } else if (face_c3) {
                        ds.cdata.push_back(fvv[f] * c_scale);
                        ds.cdata.push_back(fvv[f + nf] * c_scale);
                        ds.cdata.push_back(fvv[f + 2u * nf] * c_scale);
                    } else if (vert_c1) {
                        ds.cdata.push_back(fvv[vi]);
                    } else if (face_c1) {
                        ds.cdata.push_back(fvv[f]);
                    }
                }
            }
            if (any_z) { ds.is_3d = true; dst.is_3d = true; }
            dst.series.push_back(keel::move(ds));
            return;
        }

        ds.raw_point_count = nf * vpf;
        const keel::usize face_stride = keel::max<keel::usize>(1u, nf / 8192u);
        const keel::usize out_nf = (nf + face_stride - 1u) / face_stride;
        ds.decimated = (face_stride > 1u);
        ds.grid_rows = keel::as<keel::u32>(vpf);
        ds.grid_cols = keel::as<keel::u32>(out_nf);
        ds.x.reserve(out_nf * vpf);
        ds.y.reserve(out_nf * vpf);
        if (has_z || !is_ident) ds.z.reserve(out_nf * vpf);
        if (vert_c3 || face_c3) { ds.cdata_cols = 3u; ds.cdata.reserve(out_nf * vpf * 3u); }
        else if (vert_c1 || face_c1) { ds.cdata_cols = 1u; ds.cdata.reserve(out_nf * vpf); }

        bool any_z = false;
        const keel::f64 qnan = keel::Limits<keel::f64>::quiet_nan();
        for (keel::usize f = 0u; f < nf; f += face_stride) {
            for (keel::usize k = 0u; k < vpf; ++k) {
                const keel::f64 raw_idx = fv[f + k * nf];
                if (!keel::is_finite(raw_idx) || raw_idx < 1.0) {
                    ds.x.push_back(qnan);
                    ds.y.push_back(qnan);
                    if (has_z || !is_ident) ds.z.push_back(qnan);
                    if (ds.cdata_cols == 3u) { ds.cdata.push_back(qnan); ds.cdata.push_back(qnan); ds.cdata.push_back(qnan); }
                    else if (ds.cdata_cols == 1u) { ds.cdata.push_back(qnan); }
                } else {
                    const keel::usize vi = keel::min(nv - 1u, keel::as<keel::usize>(raw_idx - 1.0));
                    keel::f64 tx = 0.0, ty = 0.0, tz = 0.0;
                    transformPt4(curM, is_ident, vtv[vi], vtv[vi + nv], has_z ? vtv[vi + 2u * nv] : 0.0, tx, ty, tz);
                    ds.x.push_back(tx);
                    ds.y.push_back(ty);
                    if (has_z || !is_ident) {
                        ds.z.push_back(tz);
                        if (keel::is_finite(tz)) any_z = true;
                    }
                    if (vert_c3) {
                        ds.cdata.push_back(fvv[vi] * c_scale);
                        ds.cdata.push_back(fvv[vi + nv] * c_scale);
                        ds.cdata.push_back(fvv[vi + 2u * nv] * c_scale);
                    } else if (face_c3) {
                        ds.cdata.push_back(fvv[f] * c_scale);
                        ds.cdata.push_back(fvv[f + nf] * c_scale);
                        ds.cdata.push_back(fvv[f + 2u * nf] * c_scale);
                    } else if (vert_c1) {
                        ds.cdata.push_back(fvv[vi]);
                    } else if (face_c1) {
                        ds.cdata.push_back(fvv[f]);
                    }
                }
            }
        }
        if (any_z) { ds.is_3d = true; dst.is_3d = true; }
    } else if (xv.isNumeric() && yv.isNumeric() && !xv.isEmpty() && !yv.isEmpty()) {
        const keel::usize vpf = (xv.dims().rows() == 1u && xv.dims().cols() > 1u) ? xv.dims().cols() : xv.dims().rows();
        const keel::usize nf = (xv.dims().rows() == 1u && xv.dims().cols() > 1u) ? 1u : xv.dims().cols();
        ds.grid_rows = keel::as<keel::u32>(vpf);
        ds.grid_cols = keel::as<keel::u32>(nf);
        ds.raw_point_count = xv.numel();
        ds.x = extractVec1D(xv);
        ds.y = extractVec1D(yv);
        if (!zv.isEmpty()) ds.z = extractVec1D(zv);
        if (!is_ident) {
            const keel::usize n = keel::min(ds.x.size(), ds.y.size());
            if (ds.z.empty()) ds.z.resize(n, 0.0);
            for (keel::usize k = 0u; k < n; ++k) {
                keel::f64 tx = 0.0, ty = 0.0, tz = 0.0;
                transformPt4(curM, false, ds.x[k], ds.y[k], k < ds.z.size() ? ds.z[k] : 0.0, tx, ty, tz);
                ds.x[k] = tx; ds.y[k] = ty; ds.z[k] = tz;
            }
        }
        for (keel::f64 zval : ds.z) {
            if (keel::is_finite(zval)) { ds.is_3d = true; dst.is_3d = true; break; }
        }
    }

    if (ds.cdata.empty() && cv.isNumeric() && !cv.isEmpty() && cv.dims().ndim() == 2u) {
        ds.cdata_cols = 1u;
        ds.cdata = extractVec1D(cv);
    }
    if (!auto_clim_set && ds.cdata_cols == 1u && !ds.cdata.empty()) {
        keel::f64 clo = keel::Limits<keel::f64>::infinity(), chi = -keel::Limits<keel::f64>::infinity();
        for (keel::f64 cval : ds.cdata) {
            if (keel::is_finite(cval)) { clo = keel::min(clo, cval); chi = keel::max(chi, cval); }
        }
        if (keel::is_finite(clo) && keel::is_finite(chi) && chi > clo) {
            dst.c_lo = clo; dst.c_hi = chi; auto_clim_set = true;
        }
    }
    dst.series.push_back(keel::move(ds));
}

void projectGroupWireSubtree(
    const gfx::GraphicsScene& scene,
    gfx::NodeId gid,
    keel::u32 plot_w_px,
    const keel::f64 parentM[16],
    bool parent_ident,
    bool& auto_clim_set,
    keel::Allocator* mr,
    WireAxesData& dst
) {
    if (!scene.hasNode(gid) || eqNoCase(propStr(scene, gid, "Visible", mr).as_ref(), "off")) return;

    keel::f64 curM[16];
    for (keel::usize k = 0u; k < 16u; ++k) curM[k] = parentM[k];
    bool cur_ident = parent_ident;
    if (scene.classOf(gid) == gfx::ClassId::HgTransform && scene.hasProperty(gid, "Matrix")) {
        const Value mv = scene.getProperty(gid, "Matrix", mr);
        if (mv.isNumeric() && mv.numel() == 16u) {
            keel::ArenaTemp scratch = keel::get_scratch(mr);
            const auto md = coerce::viewDouble(mv, scratch);
            mulMat4ColMajor(parentM, md.data(), curM);
            cur_ident = false;
        }
    }

    const keel::ArrayRef<gfx::NodeId> kids = scene.childIds(gid);
    for (keel::usize i = 0u; i < kids.size(); ++i) {
        const gfx::NodeId cid = kids[i];
        if (!scene.hasNode(cid)) continue;
        const gfx::ClassId cls = scene.classOf(cid);
        if (cls == gfx::ClassId::Group || cls == gfx::ClassId::HgTransform) {
            projectGroupWireSubtree(scene, cid, plot_w_px, curM, cur_ident, auto_clim_set, mr, dst);
        } else if (cls == gfx::ClassId::Light) {
            projectLightWire(scene, cid, curM, cur_ident, mr, dst);
        } else if (cls == gfx::ClassId::Surface) {
            projectSurfaceWire3D(scene, cid, curM, cur_ident, auto_clim_set, mr, dst);
        } else if (cls == gfx::ClassId::Patch) {
            projectPatchWire3D(scene, cid, curM, cur_ident, auto_clim_set, mr, dst);
        } else {
            WireSeriesData ds;
            initWireSeriesCommon(scene, cid, mr, ds);
            if (!projectAxesChildSeries(scene, cid, cls, plot_w_px, auto_clim_set, mr, dst, ds)) continue;
            if (!cur_ident && !ds.x.empty() && !ds.y.empty()) {
                const keel::usize n = keel::min(ds.x.size(), ds.y.size());
                if (ds.z.size() < n) ds.z.resize(n, 0.0);
                for (keel::usize k = 0u; k < n; ++k) {
                    keel::f64 tx = 0.0, ty = 0.0, tz = 0.0;
                    transformPt4(curM, false, ds.x[k], ds.y[k], ds.z[k], tx, ty, tz);
                    ds.x[k] = tx; ds.y[k] = ty; ds.z[k] = tz;
                }
                ds.is_3d = true;
                dst.is_3d = true;
            }
            dst.series.push_back(keel::move(ds));
        }
    }
}

} // namespace

bool tryProjectWire3dOrGroupChild(
    const gfx::GraphicsScene& scene,
    gfx::NodeId cid,
    keel::u32 plot_w_px,
    bool& auto_clim_set,
    keel::Allocator* mr,
    WireAxesData& dst
) {
    static constexpr keel::f64 kEye[16] = {
        1.0, 0.0, 0.0, 0.0,
        0.0, 1.0, 0.0, 0.0,
        0.0, 0.0, 1.0, 0.0,
        0.0, 0.0, 0.0, 1.0
    };
    const gfx::ClassId cls = scene.classOf(cid);
    if (cls == gfx::ClassId::Light) {
        projectLightWire(scene, cid, kEye, true, mr, dst);
        return true;
    }
    if (cls == gfx::ClassId::Group || cls == gfx::ClassId::HgTransform) {
        projectGroupWireSubtree(scene, cid, plot_w_px, kEye, true, auto_clim_set, mr, dst);
        return true;
    }
    if (cls == gfx::ClassId::Surface) {
        projectSurfaceWire3D(scene, cid, kEye, true, auto_clim_set, mr, dst);
        return true;
    }
    if (cls == gfx::ClassId::Patch) {
        projectPatchWire3D(scene, cid, kEye, true, auto_clim_set, mr, dst);
        return true;
    }
    return false;
}

} // namespace numkit::ide::worker_detail
