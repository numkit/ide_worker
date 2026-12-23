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

bool projectAxesChildSeries(
    const gfx::GraphicsScene& scene,
    gfx::NodeId cid,
    gfx::ClassId ch_cls,
    keel::u32 plot_w_px,
    bool& auto_clim_set,
    keel::Allocator* mr,
    WireAxesData& dst,
    WireSeriesData& ds
) {
        switch (ch_cls) {
        case gfx::ClassId::Line:
        case gfx::ClassId::FunctionLine:
        case gfx::ClassId::ParameterizedFunctionLine: {
            ds.kind = WireChartKind::Line;
            const Value xv = scene.getProperty(cid, "XData", mr);
            const Value yv = scene.getProperty(cid, "YData", mr);
            const Value zv = scene.hasProperty(cid, "ZData") ? scene.getProperty(cid, "ZData", mr) : Value();
            const FastVecReader yr = FastVecReader::fromValue(yv);
            const FastVecReader xr = FastVecReader::fromValue(xv, yr.len);
            ds.raw_point_count = keel::min(xr.len, yr.len);
            if (!zv.isEmpty() && zv.numel() > 0u) {
                ds.is_3d = true;
                dst.is_3d = true;
                const FastVecReader zr = FastVecReader::fromValue(zv);
                const keel::usize n3 = keel::min<keel::usize>(keel::as<keel::usize>(ds.raw_point_count), zr.len);
                const keel::usize stride = keel::max<keel::usize>(1u, n3 / 16000u);
                ds.decimated = (stride > 1u);
                for (keel::usize k = 0u; k < n3; k += stride) {
                    ds.x.push_back(xr.at(k));
                    ds.y.push_back(yr.at(k));
                    ds.z.push_back(zr.at(k));
                }
            } else {
                decimateSeries1DM4(xr, yr, plot_w_px, !dst.polar, dst.x_lo, dst.x_hi, ds.x, ds.y, ds.decimated, dst.x_log);
            }
            break;
        }
        case gfx::ClassId::AnimatedLine: {
            ds.kind = WireChartKind::Line;
            const gfx::AnimatedLineView alv = scene.animatedLinePointsView(cid);
            const FastVecReader xr = FastVecReader::fromArray(alv.x);
            const FastVecReader yr = FastVecReader::fromArray(alv.y);
            ds.raw_point_count = keel::min(xr.len, yr.len);
            if (alv.hasZ && !alv.z.empty()) {
                ds.is_3d = true;
                dst.is_3d = true;
                const FastVecReader zr = FastVecReader::fromArray(alv.z);
                const keel::usize n3 = keel::min<keel::usize>(keel::as<keel::usize>(ds.raw_point_count), zr.len);
                const keel::usize stride = keel::max<keel::usize>(1u, n3 / 16000u);
                ds.decimated = (stride > 1u);
                for (keel::usize k = 0u; k < n3; k += stride) {
                    ds.x.push_back(xr.at(k));
                    ds.y.push_back(yr.at(k));
                    ds.z.push_back(zr.at(k));
                }
            } else {
                decimateSeries1DM4(xr, yr, plot_w_px, !dst.polar, dst.x_lo, dst.x_hi, ds.x, ds.y, ds.decimated, dst.x_log);
            }
            break;
        }
        case gfx::ClassId::ConstantLine: {
            ds.kind = WireChartKind::ConstantLine;
            ds.raw_point_count = 2u;
            const keel::f64 val = propScalar(scene, cid, "Value", mr, 0.0);
            const keel::String ia = scene.hasProperty(cid, "InterceptAxis")
                ? propStr(scene, cid, "InterceptAxis", mr)
                : keel::String::from("x");
            ds.x.push_back(val);
            ds.aux1.push_back(eqNoCase(ia.as_ref(), "y") ? 1.0 : 0.0);
            if (scene.hasProperty(cid, "Label")) {
                const keel::String cl_lbl = propStr(scene, cid, "Label", mr);
                if (!cl_lbl.empty() && ds.label.empty()) ds.label = cl_lbl.clone();
            }
            ds.halign = 2u;
            if (scene.hasProperty(cid, "LabelHorizontalAlignment")) {
                const keel::String ha = propStr(scene, cid, "LabelHorizontalAlignment", mr);
                if (eqNoCase(ha.as_ref(), "left")) ds.halign = 0u;
                else if (eqNoCase(ha.as_ref(), "center")) ds.halign = 1u;
                else ds.halign = 2u;
            }
            ds.valign = 0u;
            if (scene.hasProperty(cid, "LabelVerticalAlignment")) {
                const keel::String va = propStr(scene, cid, "LabelVerticalAlignment", mr);
                if (eqNoCase(va.as_ref(), "middle")) ds.valign = 1u;
                else if (eqNoCase(va.as_ref(), "bottom")) ds.valign = 2u;
                else ds.valign = 0u;
            }
            const keel::f64 cl_fs = scene.fontSizeInPoints(cid, mr);
            if (keel::is_finite(cl_fs) && cl_fs > 0.0) ds.font_size = keel::as<keel::f32>(cl_fs);
            if (scene.hasProperty(cid, "FontWeight")) {
                ds.font_bold = eqNoCase(propStr(scene, cid, "FontWeight", mr).as_ref(), "bold");
            }
            if (scene.hasProperty(cid, "FontAngle")) {
                ds.font_italic = eqNoCase(propStr(scene, cid, "FontAngle", mr).as_ref(), "italic");
            }
            ds.face_mode = WireColorMode::Auto;
            if (scene.hasProperty(cid, "LabelColorMode") &&
                eqNoCase(propStr(scene, cid, "LabelColorMode", mr).as_ref(), "manual")) {
                parseColorProp(scene, cid, "LabelColor", mr, ds.face_color, ds.face_mode);
            }
            break;
        }
        case gfx::ClassId::Stair: {
            ds.kind = WireChartKind::Stairs;
            const Value xv = scene.getProperty(cid, "XData", mr);
            const Value yv = scene.getProperty(cid, "YData", mr);
            const FastVecReader yr = FastVecReader::fromValue(yv);
            const FastVecReader xr = FastVecReader::fromValue(xv, yr.len);
            ds.raw_point_count = keel::min(xr.len, yr.len);
            decimateSeries1DM4(xr, yr, plot_w_px, !dst.polar, dst.x_lo, dst.x_hi, ds.x, ds.y, ds.decimated, dst.x_log);
            break;
        }
        case gfx::ClassId::Stem: {
            ds.kind = WireChartKind::Stem;
            const Value xv = scene.getProperty(cid, "XData", mr);
            const Value yv = scene.getProperty(cid, "YData", mr);
            const Value zv = scene.hasProperty(cid, "ZData") ? scene.getProperty(cid, "ZData", mr) : Value();
            const FastVecReader yr = FastVecReader::fromValue(yv);
            const FastVecReader xr = FastVecReader::fromValue(xv, yr.len);
            if (scene.hasProperty(cid, "BaseValue")) {
                const keel::f64 bv = propScalar(scene, cid, "BaseValue", mr);
                if (keel::is_finite(bv)) ds.base_value = bv;
            }
            if (ds.marker.empty()) ds.marker = keel::String::from("o");
            if (!zv.isEmpty() && zv.numel() > 0u) {
                ds.is_3d = true;
                dst.is_3d = true;
                const FastVecReader zr = FastVecReader::fromValue(zv);
                const keel::usize n3 = keel::min(keel::min(xr.len, yr.len), zr.len);
                ds.raw_point_count = n3;
                const keel::usize stride = keel::max<keel::usize>(1u, n3 / 4096u);
                ds.decimated = (stride > 1u);
                for (keel::usize k = 0u; k < n3; k += stride) {
                    ds.x.push_back(xr.at(k));
                    ds.y.push_back(yr.at(k));
                    ds.z.push_back(zr.at(k));
                }
            } else {
                ds.raw_point_count = keel::min(xr.len, yr.len);
                decimateSeries1DM4(xr, yr, plot_w_px, !dst.polar, dst.x_lo, dst.x_hi, ds.x, ds.y, ds.decimated, dst.x_log);
            }
            break;
        }
        case gfx::ClassId::Area: {
            ds.kind = WireChartKind::Area;
            const Value xv = scene.getProperty(cid, "XData", mr);
            const Value yv = scene.getProperty(cid, "YData", mr);
            const FastVecReader yr = FastVecReader::fromValue(yv);
            const FastVecReader xr = FastVecReader::fromValue(xv, yr.len);
            ds.raw_point_count = keel::min(xr.len, yr.len);
            if (scene.hasProperty(cid, "BaseValue")) {
                const keel::f64 bv = propScalar(scene, cid, "BaseValue", mr);
                if (keel::is_finite(bv)) ds.base_value = bv;
            }
            decimateSeries1DM4(xr, yr, plot_w_px, !dst.polar, dst.x_lo, dst.x_hi, ds.x, ds.y, ds.decimated, dst.x_log);
            break;
        }
        case gfx::ClassId::ErrorBar: {
            ds.kind = WireChartKind::ErrorBar;
            const Value xv = scene.getProperty(cid, "XData", mr);
            const Value yv = scene.getProperty(cid, "YData", mr);
            const Value en = scene.getProperty(cid, "YNegativeDelta", mr);
            const Value ep = scene.getProperty(cid, "YPositiveDelta", mr);
            const FastVecReader yr = FastVecReader::fromValue(yv);
            const FastVecReader xr = FastVecReader::fromValue(xv, yr.len);
            const FastVecReader enr = FastVecReader::fromValue(en);
            const FastVecReader epr = FastVecReader::fromValue(ep);
            const keel::usize n = keel::min(xr.len, yr.len);
            ds.raw_point_count = n;
            const keel::usize stride = keel::max<keel::usize>(1u, n / 4096u);
            ds.decimated = (stride > 1u);
            for (keel::usize k = 0u; k < n; k += stride) {
                ds.x.push_back(xr.at(k));
                ds.y.push_back(yr.at(k));
                ds.aux1.push_back(k < enr.len ? enr.at(k) : 0.0);
                ds.aux2.push_back(k < epr.len ? epr.at(k) : 0.0);
            }
            break;
        }
        case gfx::ClassId::Scatter: {
            ds.kind = WireChartKind::Scatter;
            ds.line_style = WireLineStyle::None;
            if (ds.marker.empty()) ds.marker = keel::String::from("o");
            const Value xv = scene.getProperty(cid, "XData", mr);
            const Value yv = scene.getProperty(cid, "YData", mr);
            const Value zv = scene.hasProperty(cid, "ZData") ? scene.getProperty(cid, "ZData", mr) : Value();
            const Value sv = scene.hasProperty(cid, "SizeData") ? scene.getProperty(cid, "SizeData", mr) : Value();
            const Value cv = scene.hasProperty(cid, "CData") ? scene.getProperty(cid, "CData", mr) : Value();
            const bool is3 = !zv.isEmpty() && zv.numel() > 0u;
            ds.is_3d = is3;
            if (is3) dst.is_3d = true;
            const FastVecReader yr = FastVecReader::fromValue(yv);
            const FastVecReader xr = FastVecReader::fromValue(xv, yr.len);
            const FastVecReader zr = is3 ? FastVecReader::fromValue(zv) : FastVecReader{};
            decimateScatter2D(
                xr, yr, zr, is3, !is3 && !dst.polar, sv, cv,
                dst.x_lo, dst.x_hi,
                ds.right_y_axis ? dst.y2_lo : dst.y_lo,
                ds.right_y_axis ? dst.y2_hi : dst.y_hi,
                ds
            );
            ds.is_3d = is3;
            if (!auto_clim_set && ds.cdata_cols == 1u && !ds.cdata.empty() &&
                (!scene.hasProperty(scene.parentOf(cid), "CLimMode") ||
                 eqNoCase(propStr(scene, scene.parentOf(cid), "CLimMode", mr).as_ref(), "auto"))) {
                keel::f64 clo = keel::Limits<keel::f64>::infinity();
                keel::f64 chi = -keel::Limits<keel::f64>::infinity();
                for (keel::f64 v : ds.cdata) {
                    if (keel::is_finite(v)) {
                        clo = keel::min(clo, v);
                        chi = keel::max(chi, v);
                    }
                }
                if (keel::is_finite(clo) && keel::is_finite(chi) && chi > clo) {
                    dst.c_lo = clo;
                    dst.c_hi = chi;
                    auto_clim_set = true;
                }
            }
            break;
        }
        case gfx::ClassId::Bar: {
            ds.kind = WireChartKind::Bar;
            const Value xv = scene.getProperty(cid, "XData", mr);
            const Value yv = scene.getProperty(cid, "YData", mr);
            ds.y = extractVec1D(yv);
            ds.x = xv.isEmpty() ? copyAllVec(FastVecReader::fromValue(Value(), ds.y.size())) : extractVec1D(xv);
            ds.raw_point_count = keel::min(ds.x.size(), ds.y.size());
            if (scene.hasProperty(cid, "BarWidth")) {
                const keel::f64 bw = propScalar(scene, cid, "BarWidth", mr);
                if (keel::is_finite(bw) && bw > 0.0) ds.bar_width = bw;
            }
            if (scene.hasProperty(cid, "BarLayout")) {
                ds.bar_stacked = eqNoCase(propStr(scene, cid, "BarLayout", mr).as_ref(), "stacked");
            }
            if (scene.hasProperty(cid, "Horizontal")) {
                ds.bar_horizontal = eqNoCase(propStr(scene, cid, "Horizontal", mr).as_ref(), "on");
            }
            if (scene.hasProperty(cid, "BaseValue")) {
                const keel::f64 bv = propScalar(scene, cid, "BaseValue", mr);
                if (keel::is_finite(bv)) ds.base_value = bv;
            }
            // Check YOffset if multiple stacked Bar peers exist
            if (scene.hasProperty(cid, "YOffset")) {
                ds.aux1 = extractVec1D(scene.getProperty(cid, "YOffset", mr));
            }
            if (scene.hasProperty(cid, "XOffset")) {
                ds.aux2 = extractVec1D(scene.getProperty(cid, "XOffset", mr));
            }
            break;
        }
        case gfx::ClassId::Histogram: {
            ds.kind = WireChartKind::Histogram;
            ds.aux1 = extractVec1D(scene.getProperty(cid, "BinEdges", mr));
            ds.y = extractVec1D(scene.getProperty(cid, "Values", mr));
            ds.raw_point_count = ds.y.size();
            break;
        }
        case gfx::ClassId::Histogram2: {
            ds.kind = WireChartKind::Histogram2;
            ds.aux1 = extractVec1D(scene.getProperty(cid, "XBinEdges", mr));
            ds.aux2 = extractVec1D(scene.getProperty(cid, "YBinEdges", mr));
            const Value vals = scene.getProperty(cid, "Values", mr);
            const keel::usize nbx = vals.dims().rows();
            const keel::usize nby = vals.dims().cols();
            ds.grid_rows = keel::as<keel::u32>(nbx);
            ds.grid_cols = keel::as<keel::u32>(nby);
            ds.raw_point_count = nbx * nby;
            ds.z.resize(nbx * nby);
            keel::f64 vmax = 0.0;
            auto scratch = keel::get_scratch(mr);
            const auto vv = coerce::viewDouble(vals, scratch);
            for (keel::usize r = 0u; r < nbx; ++r) {
                for (keel::usize c = 0u; c < nby; ++c) {
                    const keel::f64 v = vv[r + c * nbx];
                    ds.z[r * nby + c] = v;
                    if (keel::is_finite(v)) vmax = keel::max(vmax, v);
                }
            }
            ds.c_min = 0.0;
            ds.c_max = (vmax > 0.0) ? vmax : 1.0;
            if (!auto_clim_set) {
                dst.c_lo = ds.c_min;
                dst.c_hi = ds.c_max;
                auto_clim_set = true;
            }
            const keel::String dstyle = scene.hasProperty(cid, "DisplayStyle")
                ? propStr(scene, cid, "DisplayStyle", mr)
                : keel::String::from("bar3");
            ds.is_3d = !eqNoCase(dstyle.as_ref(), "tile");
            if (ds.is_3d) dst.is_3d = true;
            break;
        }
        case gfx::ClassId::BoxChart: {
            ds.kind = WireChartKind::BoxChart;
            const Value xv = scene.hasProperty(cid, "XData") ? scene.getProperty(cid, "XData", mr) : Value();
            const Value yv = scene.hasProperty(cid, "YData") ? scene.getProperty(cid, "YData", mr) : Value();
            ds.raw_point_count = yv.numel();
            computeBoxSummaries(xv, yv, ds.boxes);
            break;
        }
        case gfx::ClassId::Rectangle: {
            ds.kind = WireChartKind::Rectangle;
            ds.raw_point_count = 4u;
            const Value pos = scene.getProperty(cid, "Position", mr);
            if (pos.isNumeric() && pos.numel() >= 4u) {
                keel::ArenaTemp scratch = keel::get_scratch(mr);
                const keel::ArrayRef<keel::f64> pv = coerce::viewDouble(pos, scratch);
                for (keel::usize k = 0u; k < 4u; ++k) ds.x.push_back(pv[k]);
            }
            if (scene.hasProperty(cid, "Curvature")) {
                const Value cv = scene.getProperty(cid, "Curvature", mr);
                if (cv.isNumeric() && cv.numel() >= 1u) {
                    keel::ArenaTemp scratch = keel::get_scratch(mr);
                    const keel::ArrayRef<keel::f64> cvv = coerce::viewDouble(cv, scratch);
                    ds.aux1.push_back(cvv[0u]);
                    ds.aux1.push_back(cvv.size() >= 2u ? cvv[1u] : cvv[0u]);
                }
            }
            break;
        }
        case gfx::ClassId::Patch: {
            ds.kind = WireChartKind::Patch;
            const Value faces = scene.hasProperty(cid, "Faces") ? scene.getProperty(cid, "Faces", mr) : Value();
            const Value verts = scene.hasProperty(cid, "Vertices") ? scene.getProperty(cid, "Vertices", mr) : Value();
            const Value xv = scene.hasProperty(cid, "XData") ? scene.getProperty(cid, "XData", mr) : Value();
            const Value yv = scene.hasProperty(cid, "YData") ? scene.getProperty(cid, "YData", mr) : Value();
            const Value zv = scene.hasProperty(cid, "ZData") ? scene.getProperty(cid, "ZData", mr) : Value();
            const Value cv = scene.hasProperty(cid, "CData") ? scene.getProperty(cid, "CData", mr) : Value();
            const Value fvcd = scene.hasProperty(cid, "FaceVertexCData") ? scene.getProperty(cid, "FaceVertexCData", mr) : Value();
            bool has_finite_z = false;

            if (faces.isNumeric() && !faces.isEmpty() && verts.isNumeric() && verts.dims().rows() > 0u && verts.dims().cols() >= 2u) {
                const keel::usize nf = faces.dims().rows();
                const keel::usize vpf = faces.dims().cols();
                const keel::usize nv = verts.dims().rows();
                const bool has_z = (verts.dims().cols() >= 3u);
                const bool per_vert_fvcd = (fvcd.isNumeric() && fvcd.dims().rows() == nv && fvcd.dims().cols() == 1u);
                ds.raw_point_count = nf * vpf;
                const keel::usize face_stride = keel::max<keel::usize>(1u, nf / 8192u);
                const keel::usize out_nf = (nf + face_stride - 1u) / face_stride;
                ds.decimated = (face_stride > 1u);
                ds.grid_rows = keel::as<keel::u32>(vpf);
                ds.grid_cols = keel::as<keel::u32>(out_nf);
                ds.x.reserve(out_nf * vpf);
                ds.y.reserve(out_nf * vpf);
                if (has_z) ds.z.reserve(out_nf * vpf);
                if (per_vert_fvcd) {
                    ds.cdata_cols = 1u;
                    ds.cdata.reserve(out_nf * vpf);
                }

                auto scratch = keel::get_scratch(mr);
                const auto fv = coerce::viewDouble(faces, scratch);
                const auto vtv = coerce::viewDouble(verts, scratch);
                const auto fvv = per_vert_fvcd ? coerce::viewDouble(fvcd, scratch) : keel::ArrayRef<keel::f64>{};
                for (keel::usize f = 0u; f < nf; f += face_stride) {
                    for (keel::usize k = 0u; k < vpf; ++k) {
                        const keel::f64 raw_idx = fv[f + k * nf];
                        if (!keel::is_finite(raw_idx) || raw_idx < 1.0) {
                            ds.x.push_back(keel::Limits<keel::f64>::quiet_nan());
                            ds.y.push_back(keel::Limits<keel::f64>::quiet_nan());
                            if (has_z) ds.z.push_back(keel::Limits<keel::f64>::quiet_nan());
                            if (per_vert_fvcd) ds.cdata.push_back(keel::Limits<keel::f64>::quiet_nan());
                        } else {
                            const keel::usize vi = keel::min(nv - 1u, keel::as<keel::usize>(raw_idx - 1.0));
                            ds.x.push_back(vtv[vi + 0u * nv]);
                            ds.y.push_back(vtv[vi + 1u * nv]);
                            if (has_z) {
                                const keel::f64 zv_pt = vtv[vi + 2u * nv];
                                ds.z.push_back(zv_pt);
                                if (keel::is_finite(zv_pt)) has_finite_z = true;
                            }
                            if (per_vert_fvcd) ds.cdata.push_back(fvv[vi]);
                        }
                    }
                }
                if (has_finite_z) {
                    ds.is_3d = true;
                    dst.is_3d = true;
                }
            } else if (xv.isNumeric() && yv.isNumeric() && !xv.isEmpty() && !yv.isEmpty()) {
                const keel::usize vpf = (xv.dims().rows() == 1u && xv.dims().cols() > 1u) ? xv.dims().cols() : xv.dims().rows();
                const keel::usize nf = (xv.dims().rows() == 1u && xv.dims().cols() > 1u) ? 1u : xv.dims().cols();
                ds.grid_rows = keel::as<keel::u32>(vpf);
                ds.grid_cols = keel::as<keel::u32>(nf);
                ds.raw_point_count = xv.numel();
                ds.x = extractVec1D(xv);
                ds.y = extractVec1D(yv);
                if (!zv.isEmpty()) {
                    ds.z = extractVec1D(zv);
                    for (keel::f64 zval : ds.z) {
                        if (keel::is_finite(zval)) { has_finite_z = true; break; }
                    }
                    if (has_finite_z) {
                        ds.is_3d = true;
                        dst.is_3d = true;
                    }
                }
            }
            if (ds.cdata.empty() && cv.isNumeric() && !cv.isEmpty()) {
                ds.cdata_cols = 1u;
                ds.cdata = extractVec1D(cv);
            }
            if (!auto_clim_set && !ds.cdata.empty()) {
                keel::f64 clo = keel::Limits<keel::f64>::infinity();
                keel::f64 chi = -keel::Limits<keel::f64>::infinity();
                for (keel::f64 cval : ds.cdata) {
                    if (keel::is_finite(cval)) {
                        clo = keel::min(clo, cval);
                        chi = keel::max(chi, cval);
                    }
                }
                if (keel::is_finite(clo) && keel::is_finite(chi) && chi > clo) {
                    dst.c_lo = clo;
                    dst.c_hi = chi;
                    auto_clim_set = true;
                }
            }
            break;
        }
        case gfx::ClassId::Quiver: {
            ds.kind = WireChartKind::Quiver;
            const Value xv = scene.getProperty(cid, "XData", mr);
            const Value yv = scene.getProperty(cid, "YData", mr);
            const Value zv = scene.hasProperty(cid, "ZData") ? scene.getProperty(cid, "ZData", mr) : Value();
            const Value uv = scene.getProperty(cid, "UData", mr);
            const Value vv = scene.getProperty(cid, "VData", mr);
            const Value wv = scene.hasProperty(cid, "WData") ? scene.getProperty(cid, "WData", mr) : Value();
            const bool is3 = !zv.isEmpty() && !wv.isEmpty();
            ds.is_3d = is3;
            if (is3) dst.is_3d = true;

            const FastVecReader ur = FastVecReader::fromValue(uv);
            const FastVecReader vr = FastVecReader::fromValue(vv);
            const FastVecReader xr = FastVecReader::fromValue(xv, ur.len);
            const FastVecReader yr = FastVecReader::fromValue(yv, vr.len);
            const FastVecReader zr = is3 ? FastVecReader::fromValue(zv) : FastVecReader{};
            const FastVecReader wr = is3 ? FastVecReader::fromValue(wv) : FastVecReader{};
            const keel::usize n = keel::min(keel::min(xr.len, yr.len), keel::min(ur.len, vr.len));
            ds.raw_point_count = n;
            const keel::usize stride = keel::max<keel::usize>(1u, n / 4096u);
            ds.decimated = (stride > 1u);
            for (keel::usize k = 0u; k < n; k += stride) {
                ds.x.push_back(xr.at(k));
                ds.y.push_back(yr.at(k));
                ds.aux1.push_back(ur.at(k));
                ds.aux2.push_back(vr.at(k));
                if (is3 && k < zr.len && k < wr.len) {
                    ds.z.push_back(zr.at(k));
                    ds.sizes.push_back(wr.at(k));
                }
            }
            keel::f64 scale_factor = 0.9;
            if (scene.hasProperty(cid, "AutoScale")) {
                ds.quiver_autoscale = !eqNoCase(propStr(scene, cid, "AutoScale", mr).as_ref(), "off");
            }
            if (scene.hasProperty(cid, "AutoScaleFactor")) {
                const keel::f64 af = propScalar(scene, cid, "AutoScaleFactor", mr);
                if (keel::is_finite(af) && af > 0.0) scale_factor = af;
            }
            if (ds.quiver_autoscale && !ds.x.empty()) {
                const keel::usize qn = ds.x.size();
                auto minStep1D = [](keel::ArrayRef<keel::f64> src) -> keel::f64 {
                    if (src.size() < 2u) return 0.0;
                    keel::Array<keel::f64> sorted;
                    sorted.reserve(src.size());
                    for (keel::f64 val : src) {
                        if (keel::is_finite(val)) sorted.push_back(val);
                    }
                    if (sorted.size() < 2u) return 0.0;
                    keel::sort(sorted.begin(), sorted.end());
                    const keel::f64 span = sorted.back() - sorted.front();
                    if (!(span > 1e-12)) return 0.0;
                    keel::f64 best = span;
                    for (keel::usize i = 1u; i < sorted.size(); ++i) {
                        const keel::f64 d = sorted[i] - sorted[i - 1u];
                        if (d > span * 1e-6 && d < best) best = d;
                    }
                    return best;
                };
                const keel::f64 dx = minStep1D(ds.x.as_ref());
                const keel::f64 dy = minStep1D(ds.y.as_ref());
                const keel::f64 dz = is3 ? minStep1D(ds.z.as_ref()) : 0.0;
                const keel::f64 del = keel::sqrt(dx * dx + dy * dy + dz * dz);
                keel::f64 max_len = 0.0;
                for (keel::usize k = 0u; k < qn; ++k) {
                    const keel::f64 u = ds.aux1[k];
                    const keel::f64 v = ds.aux2[k];
                    const keel::f64 w = (is3 && k < ds.sizes.size()) ? ds.sizes[k] : 0.0;
                    if (!keel::is_finite(u) || !keel::is_finite(v) || !keel::is_finite(w)) continue;
                    const keel::f64 len = keel::sqrt(u * u + v * v + w * w);
                    if (len > max_len) max_len = len;
                }
                ds.quiver_scale = (del > 1e-12 && max_len > 1e-12)
                    ? (scale_factor * 0.9 * del / max_len)
                    : scale_factor;
            } else {
                ds.quiver_scale = 1.0;
            }
            break;
        }
        case gfx::ClassId::Surface: {
            ds.kind = WireChartKind::Surface;
            ds.is_3d = dst.is_3d;
            const Value xv = scene.getProperty(cid, "XData", mr);
            const Value yv = scene.getProperty(cid, "YData", mr);
            const Value zv = scene.getProperty(cid, "ZData", mr);
            const Value cv = scene.hasProperty(cid, "CData") ? scene.getProperty(cid, "CData", mr) : Value();
            const bool y_log_eff = ds.right_y_axis ? dst.y2_log : dst.y_log;
            const keel::f64 y_lo_eff = ds.right_y_axis ? dst.y2_lo : dst.y_lo;
            const keel::f64 y_hi_eff = ds.right_y_axis ? dst.y2_hi : dst.y_hi;
            extractGrid2DDownsampled(
                xv, yv, zv, cv,
                dst.is_3d ? 180u : 362u,
                ds,
                dst.x_log, y_log_eff,
                !dst.is_3d,
                dst.x_lo, dst.x_hi,
                y_lo_eff, y_hi_eff,
                &scene, cid
            );
            if (!auto_clim_set && ds.c_max > ds.c_min) {
                dst.c_lo = ds.c_min;
                dst.c_hi = ds.c_max;
                auto_clim_set = true;
            }
            break;
        }
        case gfx::ClassId::Contour: {
            ds.kind = WireChartKind::Contour;
            const Value xv = scene.getProperty(cid, "XData", mr);
            const Value yv = scene.getProperty(cid, "YData", mr);
            const Value zv = scene.getProperty(cid, "ZData", mr);
            extractGrid2DDownsampled(xv, yv, zv, Value(), 256u, ds, false, false, false, 1.0, 0.0, 1.0, 0.0, &scene, cid);
            if (scene.hasProperty(cid, "LevelList")) {
                ds.aux1 = extractVec1D(scene.getProperty(cid, "LevelList", mr));
            }
            if (scene.hasProperty(cid, "Fill")) {
                ds.contour_filled = eqNoCase(propStr(scene, cid, "Fill", mr).as_ref(), "on");
            } else if (ds.face_mode != WireColorMode::None && scene.hasProperty(cid, "FaceColor")) {
                const Value fc = scene.getProperty(cid, "FaceColor", mr);
                if (fc.isNumeric() || (fc.isText() && !eqNoCase(safeValueToString(fc).as_ref(), "none"))) {
                    ds.contour_filled = true;
                }
            }
            if (scene.hasProperty(cid, "ZLocation")) {
                const keel::String zloc = propStr(scene, cid, "ZLocation", mr);
                if (eqNoCase(zloc.as_ref(), "zmin")) {
                    ds.contour_at_zmin = true;
                    ds.is_3d = dst.is_3d;
                }
            } else if (dst.is_3d) {
                ds.is_3d = true;
            }
            if (!auto_clim_set && ds.c_max > ds.c_min) {
                dst.c_lo = ds.c_min;
                dst.c_hi = ds.c_max;
                auto_clim_set = true;
            }
            break;
        }
        case gfx::ClassId::Image: {
            const Value cd = scene.getProperty(cid, "CData", mr);
            const keel::usize src_r = cd.dims().rows();
            const keel::usize src_c = cd.dims().cols();
            if (src_r == 0u || src_c == 0u) break;
            ds.raw_point_count = src_r * src_c;
            ds.grid_rows = keel::as<keel::u32>(src_r);
            ds.grid_cols = keel::as<keel::u32>(src_c);
            ds.x = extractVec1D(scene.getProperty(cid, "XData", mr));
            ds.y = extractVec1D(scene.getProperty(cid, "YData", mr));

            const keel::usize max_img_dim = keel::max<keel::usize>(512u, keel::min<keel::usize>(2048u, plot_w_px * 2u));
            const keel::usize max_src_dim = keel::max(src_r, src_c);
            keel::usize dst_r = src_r;
            keel::usize dst_c = src_c;
            if (max_src_dim > max_img_dim) {
                dst_r = keel::max<keel::usize>(1u, (src_r * max_img_dim + max_src_dim / 2u) / max_src_dim);
                dst_c = keel::max<keel::usize>(1u, (src_c * max_img_dim + max_src_dim / 2u) / max_src_dim);
            }
            ds.decimated = (dst_r < src_r || dst_c < src_c);
            ds.image_rows = keel::as<keel::u32>(dst_r);
            ds.image_cols = keel::as<keel::u32>(dst_c);

            auto mapImg = [](keel::usize i, keel::usize dn, keel::usize sn) -> keel::usize {
                if (dn <= 1u || sn <= 1u) return 0u;
                return keel::min(sn - 1u, (i * sn) / dn);
            };

            auto scratch = keel::get_scratch(mr);
            const auto cdv = coerce::viewDouble(cd, scratch);
            if (cd.dims().ndim() >= 3 && cd.dims().dim(2) == 3u) {
                ds.kind = WireChartKind::ImageRgb;
                const keel::usize plane = src_r * src_c;
                const bool is_u8 = (cd.type() == ValueType::UINT8);
                ds.image_pixels.resize(dst_r * dst_c * 4u, 255u);
                for (keel::usize r = 0u; r < dst_r; ++r) {
                    const keel::usize sr = mapImg(r, dst_r, src_r);
                    for (keel::usize c = 0u; c < dst_c; ++c) {
                        const keel::usize sc = mapImg(c, dst_c, src_c);
                        const keel::usize sb = sr + sc * src_r;
                        const keel::usize db = (r * dst_c + c) * 4u;
                        for (keel::usize ch_i = 0u; ch_i < 3u; ++ch_i) {
                            keel::f64 v = cdv[sb + ch_i * plane];
                            if (!is_u8) v *= 255.0;
                            ds.image_pixels[db + ch_i] = keel::as<keel::u8>(keel::clamp(keel::round_i64(v), keel::i64(0), keel::i64(255)));
                        }
                        ds.image_pixels[db + 3u] = 255u;
                    }
                }
            } else {
                ds.kind = WireChartKind::ImageIndexed;
                const bool scaled = !scene.hasProperty(cid, "CDataMapping") ||
                                    eqNoCase(propStr(scene, cid, "CDataMapping", mr).as_ref(), "scaled");
                keel::f64 lo = dst.c_lo;
                keel::f64 hi = dst.c_hi;
                if (!(hi > lo) || !auto_clim_set) {
                    lo = keel::Limits<keel::f64>::infinity();
                    hi = -keel::Limits<keel::f64>::infinity();
                    for (keel::usize r = 0u; r < dst_r; ++r) {
                        const keel::usize sr = mapImg(r, dst_r, src_r);
                        for (keel::usize c = 0u; c < dst_c; ++c) {
                            const keel::usize sc = mapImg(c, dst_c, src_c);
                            const keel::f64 v = cdv[sr + sc * src_r];
                            if (keel::is_finite(v)) {
                                lo = keel::min(lo, v);
                                hi = keel::max(hi, v);
                            }
                        }
                    }
                    if (!keel::is_finite(lo) || !keel::is_finite(hi)) { lo = 0.0; hi = 1.0; }
                    if (!(hi > lo)) hi = lo + 1.0;
                    if (!auto_clim_set) {
                        dst.c_lo = lo;
                        dst.c_hi = hi;
                        auto_clim_set = true;
                    }
                }
                ds.c_min = lo;
                ds.c_max = hi;
                const keel::f64 span = (hi > lo) ? (hi - lo) : 1.0;
                ds.image_pixels.resize(dst_r * dst_c, 255u);
                for (keel::usize r = 0u; r < dst_r; ++r) {
                    const keel::usize sr = mapImg(r, dst_r, src_r);
                    for (keel::usize c = 0u; c < dst_c; ++c) {
                        const keel::usize sc = mapImg(c, dst_c, src_c);
                        const keel::f64 v = cdv[sr + sc * src_r];
                        if (!keel::is_finite(v)) {
                            ds.image_pixels[r * dst_c + c] = 255u;
                        } else if (scaled) {
                            const keel::f64 t = keel::clamp((v - lo) / span, 0.0, 1.0);
                            ds.image_pixels[r * dst_c + c] = keel::as<keel::u8>(keel::round_i64(t * 254.0));
                        } else {
                            ds.image_pixels[r * dst_c + c] = keel::as<keel::u8>(keel::clamp(keel::round_i64(v - 1.0), keel::i64(0), keel::i64(254)));
                        }
                    }
                }
            }
            break;
        }
        case gfx::ClassId::Text: {
            ds.kind = WireChartKind::Text;
            const Value pos = scene.getProperty(cid, "Position", mr);
            if (pos.isNumeric() && pos.numel() >= 2u) {
                keel::ArenaTemp scratch = keel::get_scratch(mr);
                const keel::ArrayRef<keel::f64> pv = coerce::viewDouble(pos, scratch);
                ds.x.push_back(pv[0u]);
                ds.y.push_back(pv[1u]);
                if (pv.size() >= 3u) ds.z.push_back(pv[2u]);
            }
            ds.label = propDisplayText(scene, cid, "String", mr);
            const keel::f64 tfs = scene.fontSizeInPoints(cid, mr);
            if (keel::is_finite(tfs) && tfs > 0.0) ds.font_size = keel::as<keel::f32>(tfs);
            if (scene.hasProperty(cid, "FontWeight")) {
                ds.font_bold = eqNoCase(propStr(scene, cid, "FontWeight", mr).as_ref(), "bold");
            }
            if (scene.hasProperty(cid, "FontAngle")) {
                ds.font_italic = eqNoCase(propStr(scene, cid, "FontAngle", mr).as_ref(), "italic");
            }
            if (scene.hasProperty(cid, "HorizontalAlignment")) {
                const keel::String ha = propStr(scene, cid, "HorizontalAlignment", mr);
                if (eqNoCase(ha.as_ref(), "center")) ds.halign = 1u;
                else if (eqNoCase(ha.as_ref(), "right")) ds.halign = 2u;
                else ds.halign = 0u;
            }
            if (scene.hasProperty(cid, "VerticalAlignment")) {
                const keel::String va = propStr(scene, cid, "VerticalAlignment", mr);
                if (eqNoCase(va.as_ref(), "top")) ds.valign = 0u;
                else if (eqNoCase(va.as_ref(), "cap")) ds.valign = 1u;
                else if (eqNoCase(va.as_ref(), "baseline")) ds.valign = 3u;
                else if (eqNoCase(va.as_ref(), "bottom")) ds.valign = 4u;
                else ds.valign = 2u;
            }
            if (scene.hasProperty(cid, "Rotation")) {
                const keel::f64 rot = propScalar(scene, cid, "Rotation", mr);
                if (keel::is_finite(rot)) ds.text_rotation = keel::as<keel::f32>(rot);
            }
            if (scene.hasProperty(cid, "Clipping")) {
                ds.text_clip = eqNoCase(propStr(scene, cid, "Clipping", mr).as_ref(), "on");
            }
            if (scene.hasProperty(cid, "Margin")) {
                const keel::f64 mg = propScalar(scene, cid, "Margin", mr);
                if (keel::is_finite(mg) && mg >= 0.0) ds.text_margin = keel::as<keel::f32>(mg);
            }
            ds.face_mode = WireColorMode::None;
            parseColorProp(scene, cid, "BackgroundColor", mr, ds.face_color, ds.face_mode);
            ds.text_box = (ds.face_mode != WireColorMode::None) || (ds.edge_mode != WireColorMode::None);
            break;
        }
        default:
            return false;
        }
    return true;
}

} // namespace worker_detail

} // namespace numkit::ide
