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

namespace worker_detail {

namespace {

struct FigureBaselineSnapshot {
    bool valid = false;
    Value bg_color_val{};
    bool super_title_visible = true;
};

struct FigureRegEntry {
    const gfx::GraphicsScene* scene = nullptr;
    gfx::NodeId fig_id = gfx::kInvalidNodeId;
    keel::u64 last_ui_fig_version = 0u;
    FigureUiMeta ui{};
    FigureBaselineSnapshot baseline{};
};

struct AxesBaselineSnapshot {
    bool valid = false;
    bool visible = true;
    bool box_on = true;
    bool x_grid = false;
    bool y_grid = false;
    bool z_grid = false;
    bool x_minor_grid = false;
    bool y_minor_grid = false;
    bool z_minor_grid = false;
    keel::String grid_line_style{};
    keel::String minor_grid_line_style{};
    keel::f64 grid_alpha = 0.15;
    keel::String x_scale{};
    keel::String y_scale{};
    keel::String y2_scale{};
    keel::String z_scale{};
    keel::String x_dir{};
    keel::String y_dir{};
    keel::String z_dir{};
    keel::String theta_dir{};
    keel::String theta_zero_loc{};
    keel::String r_dir{};
    keel::String dar_mode{};
    Value dar{};
    keel::String pba_mode{};
    Value pba{};
    keel::String x_limit_method{};
    keel::String y_limit_method{};
    keel::String z_limit_method{};
    keel::u8 aspect_preset = 0u;
    keel::String xlim_mode{};
    keel::String ylim_mode{};
    keel::String y2lim_mode{};
    keel::String zlim_mode{};
    keel::String rlim_mode{};
    Value xlim{};
    Value ylim{};
    Value y2lim{};
    Value zlim{};
    Value rlim{};
    keel::String clim_mode{};
    Value clim{};
    Value view{};
    bool has_3d_content = false;
    bool title_vis = true;
    bool xlabel_vis = true;
    bool ylabel_vis = true;
    bool y2label_vis = true;
    bool zlabel_vis = true;
    bool cell_label_vis = true;
    keel::String hm_title{};
    keel::String hm_xlabel{};
    keel::String hm_ylabel{};
    bool had_legend = false;
    bool legend_vis = false;
    bool legend_box = true;
    keel::String legend_loc{};
    bool had_colorbar = false;
    bool colorbar_vis = false;
    keel::String colorbar_loc{};
    bool has_explicit_axes_cmap = false;
    Value axes_cmap{};
    Value fig_cmap{};
    keel::String colormap_name{};
    bool colormap_reversed = false;
    Value color_order{};
    struct SavedProp {
        keel::String name{};
        Value val{};
    };
    struct SeriesColorBaseline {
        gfx::NodeId node_id = gfx::kInvalidNodeId;
        keel::Array<SavedProp> props{};
    };
    keel::Array<SeriesColorBaseline> series_colors{};
};

struct UiGenEntry {
    const gfx::GraphicsScene* scene = nullptr;
    keel::u64 gen = 0u;
    keel::u64 last_ui_scene_gen = 0u;
    bool has_ui_scene_gen = false;
};

keel::Array<UiGenEntry>& uiGenReg() {
    static keel::Array<UiGenEntry> reg;
    return reg;
}

UiGenEntry& getOrCreateUiGenEntry(const gfx::GraphicsScene& scene) {
    auto& reg = uiGenReg();
    for (keel::usize i = 0u; i < reg.size(); ++i) {
        if (reg[i].scene == &scene) return reg[i];
    }
    UiGenEntry ne;
    ne.scene = &scene;
    reg.push_back(ne);
    return reg.back();
}

struct AxesRegEntry {
    const gfx::GraphicsScene* scene = nullptr;
    gfx::NodeId fig_id = gfx::kInvalidNodeId;
    gfx::NodeId ax_id = gfx::kInvalidNodeId;
    keel::u64 last_ui_ax_version = 0u;
    keel::Array<gfx::NodeId> last_ui_data_children{};
    Value last_ui_xlim{};
    Value last_ui_ylim{};
    Value last_ui_y2lim{};
    Value last_ui_zlim{};
    Value last_ui_rlim{};
    Value last_ui_clim{};
    AxesUiMeta ui{};
    AxesBaselineSnapshot baseline{};
};

keel::Array<FigureRegEntry>& figureReg() {
    static keel::Array<FigureRegEntry> reg;
    return reg;
}

keel::Array<AxesRegEntry>& axesReg() {
    static keel::Array<AxesRegEntry> reg;
    return reg;
}

void pruneStaleEntries(const gfx::GraphicsScene& scene) {
    auto& fr = figureReg();
    keel::usize i = 0u;
    while (i < fr.size()) {
        if (fr[i].scene == &scene && !scene.hasNode(fr[i].fig_id)) {
            fr.swap_remove(i);
        } else {
            ++i;
        }
    }
    auto& ar = axesReg();
    i = 0u;
    while (i < ar.size()) {
        if (ar[i].scene == &scene && !scene.hasNode(ar[i].ax_id)) {
            ar.swap_remove(i);
        } else {
            ++i;
        }
    }
}

FigureRegEntry* findFigureEntry(const gfx::GraphicsScene& scene, gfx::NodeId fig_id) noexcept {
    auto& fr = figureReg();
    for (keel::usize i = 0u; i < fr.size(); ++i) {
        if (fr[i].scene == &scene && fr[i].fig_id == fig_id) {
            return &fr[i];
        }
    }
    return nullptr;
}

FigureRegEntry& getOrCreateFigureEntry(const gfx::GraphicsScene& scene, gfx::NodeId fig_id) {
    pruneStaleEntries(scene);
    if (FigureRegEntry* e = findFigureEntry(scene, fig_id)) {
        return *e;
    }
    FigureRegEntry ne;
    ne.scene = &scene;
    ne.fig_id = fig_id;
    figureReg().push_back(keel::move(ne));
    return figureReg().back();
}

AxesRegEntry* findAxesEntry(const gfx::GraphicsScene& scene, gfx::NodeId ax_id) noexcept {
    auto& ar = axesReg();
    for (keel::usize i = 0u; i < ar.size(); ++i) {
        if (ar[i].scene == &scene && ar[i].ax_id == ax_id) {
            return &ar[i];
        }
    }
    return nullptr;
}

AxesRegEntry& getOrCreateAxesEntry(const gfx::GraphicsScene& scene, gfx::NodeId fig_id, gfx::NodeId ax_id) {
    pruneStaleEntries(scene);
    if (AxesRegEntry* e = findAxesEntry(scene, ax_id)) {
        e->fig_id = fig_id;
        return *e;
    }
    AxesRegEntry ne;
    ne.scene = &scene;
    ne.fig_id = fig_id;
    ne.ax_id = ax_id;
    axesReg().push_back(keel::move(ne));
    return axesReg().back();
}

keel::i32 chanDiff(keel::u8 a, keel::u8 b) noexcept {
    const keel::i32 d = keel::as<keel::i32>(a) - keel::as<keel::i32>(b);
    return (d < 0) ? -d : d;
}

const WireRgb* seriesPaletteData(keel::u8 pal, bool dark_surface) noexcept {
    static constexpr WireRgb kClassic[7] = {
        {0u, 114u, 189u}, {217u, 83u, 25u}, {237u, 177u, 32u},
        {126u, 47u, 142u}, {119u, 172u, 48u}, {77u, 190u, 238u}, {162u, 20u, 47u},
    };
    static constexpr WireRgb kModern[7] = {
        {17u, 113u, 190u}, {221u, 84u, 0u}, {237u, 177u, 32u},
        {133u, 22u, 209u}, {59u, 170u, 50u}, {47u, 190u, 239u}, {209u, 4u, 139u},
    };
    static constexpr WireRgb kOkabeIto[7] = {
        {0u, 114u, 178u}, {230u, 159u, 0u}, {0u, 158u, 115u},
        {213u, 94u, 0u}, {86u, 180u, 233u}, {204u, 121u, 167u}, {240u, 228u, 66u},
    };
    static constexpr WireRgb kHighContrastLight[7] = {
        {0u, 68u, 136u}, {187u, 85u, 102u}, {221u, 170u, 51u},
        {17u, 119u, 51u}, {136u, 34u, 85u}, {51u, 187u, 238u}, {0u, 0u, 0u},
    };
    static constexpr WireRgb kHighContrastDark[7] = {
        {102u, 178u, 255u}, {255u, 107u, 129u}, {255u, 214u, 70u},
        {82u, 224u, 130u}, {209u, 130u, 255u}, {77u, 230u, 255u}, {241u, 245u, 249u},
    };
    static constexpr WireRgb kMonochromeLight[7] = {
        {20u, 20u, 20u}, {68u, 68u, 68u}, {112u, 112u, 112u},
        {152u, 152u, 152u}, {44u, 44u, 44u}, {92u, 92u, 92u}, {136u, 136u, 136u},
    };
    static constexpr WireRgb kMonochromeDark[7] = {
        {240u, 242u, 245u}, {196u, 200u, 208u}, {156u, 163u, 175u},
        {118u, 126u, 138u}, {218u, 222u, 228u}, {176u, 182u, 192u}, {136u, 144u, 156u},
    };
    switch (pal) {
        case 0u: return kClassic;
        case 1u: return kModern;
        case 2u: return kOkabeIto;
        case 3u: return dark_surface ? kHighContrastDark : kHighContrastLight;
        case 4u: return dark_surface ? kMonochromeDark : kMonochromeLight;
        default: return kClassic;
    }
}

bool isDarkFigureColor(const gfx::GraphicsScene& scene, gfx::NodeId fig_id, keel::Allocator* mr) {
    if (!scene.hasNode(fig_id) || !scene.hasProperty(fig_id, "Color")) return false;
    WireRgb bg{255u, 255u, 255u};
    if (!extractWireRgb(scene.getProperty(fig_id, "Color", mr), bg)) return false;
    const keel::f64 lum = 0.2126 * keel::as<keel::f64>(bg.r) +
                          0.7152 * keel::as<keel::f64>(bg.g) +
                          0.0722 * keel::as<keel::f64>(bg.b);
    return lum < 128.0;
}

Value makeRgbRow(keel::f64 r, keel::f64 g, keel::f64 b, keel::Allocator* mr) {
    Value v = Value::matrix(1u, 3u, ValueType::DOUBLE, mr);
    v.dataMut<keel::f64>()[0u] = r;
    v.dataMut<keel::f64>()[1u] = g;
    v.dataMut<keel::f64>()[2u] = b;
    return v;
}

Value makePaletteColorOrder(keel::u8 pal, bool dark_surface, keel::Allocator* mr) {
    const WireRgb* rows = seriesPaletteData(pal, dark_surface);
    Value m = Value::matrix(7u, 3u, ValueType::DOUBLE, mr);
    keel::f64* d = m.dataMut<keel::f64>();
    for (keel::usize r = 0u; r < 7u; ++r) {
        d[r + 0u * 7u] = keel::as<keel::f64>(rows[r].r) / 255.0;
        d[r + 1u * 7u] = keel::as<keel::f64>(rows[r].g) / 255.0;
        d[r + 2u * 7u] = keel::as<keel::f64>(rows[r].b) / 255.0;
    }
    return m;
}

keel::Array<WireRgb> extractColorOrderRgb(const Value& co, keel::Allocator* mr) {
    keel::Array<WireRgb> out;
    if (!co.isNumeric() || co.dims().cols() != 3u || co.dims().rows() == 0u) return out;
    const keel::usize nRows = co.dims().rows();
    keel::ArenaTemp scratch = keel::get_scratch(mr);
    const keel::ArrayRef<keel::f64> cov = coerce::viewDouble(co, scratch);
    out.resize(nRows);
    for (keel::usize r = 0u; r < nRows; ++r) {
        out[r] = WireRgb(
            clampByte01(cov[r + 0u * nRows]),
            clampByte01(cov[r + 1u * nRows]),
            clampByte01(cov[r + 2u * nRows])
        );
    }
    return out;
}

Value buildColormapValue256(keel::StringRef name, bool reversed, keel::Allocator* mr) {
    keel::i32 pal_n = 0;
    const keel::u8* pal = figrender::namedPalette(name.empty() ? keel::StringRef("parula") : name, pal_n);
    if (pal == nullptr || pal_n <= 0) return Value();
    const keel::usize n = keel::as<keel::usize>(pal_n);
    Value cm = Value::matrix(n, 3u, ValueType::DOUBLE, mr);
    keel::f64* d = cm.dataMut<keel::f64>();
    for (keel::usize r = 0u; r < n; ++r) {
        const keel::usize src_r = reversed ? (n - 1u - r) : r;
        d[r + 0u * n] = keel::as<keel::f64>(pal[src_r * 3u + 0u]) / 255.0;
        d[r + 1u * n] = keel::as<keel::f64>(pal[src_r * 3u + 1u]) / 255.0;
        d[r + 2u * n] = keel::as<keel::f64>(pal[src_r * 3u + 2u]) / 255.0;
    }
    return cm;
}

keel::StringRef seriesColorPropForClass(gfx::ClassId cls) noexcept {
    if (cls == gfx::ClassId::Bar || cls == gfx::ClassId::Area || cls == gfx::ClassId::Histogram) {
        return "FaceColor";
    }
    if (cls == gfx::ClassId::Scatter) {
        return "CData";
    }
    if (cls == gfx::ClassId::BoxChart) {
        return "BoxFaceColor";
    }
    return "Color";
}

bool isPaletteEligibleClass(gfx::ClassId cls) noexcept {
    switch (cls) {
        case gfx::ClassId::Line:
        case gfx::ClassId::FunctionLine:
        case gfx::ClassId::ParameterizedFunctionLine:
        case gfx::ClassId::AnimatedLine:
        case gfx::ClassId::Stair:
        case gfx::ClassId::Stem:
        case gfx::ClassId::ErrorBar:
        case gfx::ClassId::Quiver:
        case gfx::ClassId::ConstantLine:
        case gfx::ClassId::Bar:
        case gfx::ClassId::Area:
        case gfx::ClassId::Histogram:
        case gfx::ClassId::Scatter:
        case gfx::ClassId::BoxChart:
            return true;
        default:
            return false;
    }
}

void applyPaletteOverrideToAxes(
    gfx::GraphicsScene& scene,
    gfx::NodeId ax_id,
    const Value& new_order,
    keel::Allocator* mr
) {
    if (!scene.hasNode(ax_id) || !scene.hasProperty(ax_id, "ColorOrder")) return;
    if (!new_order.isNumeric() || new_order.dims().cols() != 3u || new_order.dims().rows() == 0u) return;

    const keel::Array<WireRgb> new_rgb = extractColorOrderRgb(new_order, mr);
    if (new_rgb.empty()) return;

    scene.setProperty(ax_id, "ColorOrder", new_order, mr);

    const keel::ArrayRef<gfx::NodeId> children = scene.childIds(ax_id);
    keel::usize pal_ord = 0u;
    for (keel::usize i = 0u; i < children.size(); ++i) {
        const gfx::NodeId cid = children[i];
        if (!scene.hasNode(cid)) continue;
        const gfx::ClassId ch_cls = scene.classOf(cid);
        if (!isPaletteEligibleClass(ch_cls)) continue;

        if (ch_cls == gfx::ClassId::Scatter) {
            if (scene.hasProperty(cid, "CData")) {
                const Value cd = scene.getProperty(cid, "CData", mr);
                if (!cd.isEmpty() && cd.numel() != 3u) {
                    continue; // Preserve per-point colormapped scatter
                }
            }
        }

        const WireRgb nc = new_rgb[pal_ord++ % new_rgb.size()];
        const Value col_v = makeRgbRow(
            keel::as<keel::f64>(nc.r) / 255.0,
            keel::as<keel::f64>(nc.g) / 255.0,
            keel::as<keel::f64>(nc.b) / 255.0,
            mr
        );

        auto isNumericRgb = [&](keel::StringRef prop) -> bool {
            if (!scene.hasProperty(cid, prop)) return false;
            const Value* pv = scene.peekExplicitProperty(cid, prop);
            if (pv == nullptr) return false;
            return pv->isNumeric() && pv->numel() == 3u;
        };

        if (ch_cls == gfx::ClassId::Bar || ch_cls == gfx::ClassId::Area || ch_cls == gfx::ClassId::Histogram) {
            if (scene.hasProperty(cid, "FaceColor")) {
                const Value fv = scene.getProperty(cid, "FaceColor", mr);
                if (!(fv.isText() && eqNoCase(safeValueToString(fv).as_ref(), "none"))) {
                    scene.setProperty(cid, "FaceColor", col_v, mr);
                }
            }
        } else if (ch_cls == gfx::ClassId::Scatter) {
            if (scene.hasProperty(cid, "CData")) {
                scene.setProperty(cid, "CData", col_v, mr);
            }
            if (isNumericRgb("MarkerEdgeColor")) scene.setProperty(cid, "MarkerEdgeColor", col_v, mr);
            if (isNumericRgb("MarkerFaceColor")) scene.setProperty(cid, "MarkerFaceColor", col_v, mr);
        } else if (ch_cls == gfx::ClassId::BoxChart) {
            if (scene.hasProperty(cid, "BoxFaceColor")) scene.setProperty(cid, "BoxFaceColor", col_v, mr);
            if (scene.hasProperty(cid, "BoxEdgeColor")) scene.setProperty(cid, "BoxEdgeColor", col_v, mr);
            if (scene.hasProperty(cid, "BoxMedianLineColor")) scene.setProperty(cid, "BoxMedianLineColor", col_v, mr);
            if (scene.hasProperty(cid, "MarkerColor")) scene.setProperty(cid, "MarkerColor", col_v, mr);
        } else {
            if (scene.hasProperty(cid, "Color")) {
                scene.setProperty(cid, "Color", col_v, mr);
            }
            if (isNumericRgb("MarkerEdgeColor")) scene.setProperty(cid, "MarkerEdgeColor", col_v, mr);
            if (isNumericRgb("MarkerFaceColor")) scene.setProperty(cid, "MarkerFaceColor", col_v, mr);
        }
    }
}

void restoreSeriesColorsBaseline(
    gfx::GraphicsScene& scene,
    const AxesBaselineSnapshot& b,
    keel::Allocator* mr
) {
    for (keel::usize i = 0u; i < b.series_colors.size(); ++i) {
        const auto& sc = b.series_colors[i];
        if (!scene.hasNode(sc.node_id)) continue;
        for (keel::usize p = 0u; p < sc.props.size(); ++p) {
            if (scene.hasProperty(sc.node_id, sc.props[p].name.as_ref())) {
                scene.setProperty(sc.node_id, sc.props[p].name.as_ref(), sc.props[p].val, mr);
            }
        }
    }
}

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
        fe.baseline.bg_color_val = scene.getProperty(fig_id, "Color", mr);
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
        b.color_order = scene.hasProperty(ax_id, "ColorOrder") ? scene.getProperty(ax_id, "ColorOrder", mr) : Value();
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
        b.color_order = scene.hasProperty(ax_id, "ColorOrder") ? scene.getProperty(ax_id, "ColorOrder", mr) : Value();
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

} // namespace

FigureUiMeta queryFigureUiMeta(const gfx::GraphicsScene& scene, gfx::NodeId fig_id) {
    if (const FigureRegEntry* e = findFigureEntry(scene, fig_id)) {
        return e->ui;
    }
    return {};
}

AxesUiMeta queryAxesUiMeta(const gfx::GraphicsScene& scene, gfx::NodeId ax_id) {
    if (const AxesRegEntry* e = findAxesEntry(scene, ax_id)) {
        return e->ui.clone();
    }
    return {};
}

void recordAxesHas3DContent(const gfx::GraphicsScene& scene, gfx::NodeId ax_id, bool has_3d) {
    if (!has_3d || !scene.hasNode(ax_id)) return;
    if (AxesRegEntry* e = findAxesEntry(scene, ax_id)) {
        e->ui.has_3d_content = true;
    } else {
        AxesRegEntry ne;
        ne.scene = &scene;
        ne.fig_id = scene.containingFigure(ax_id);
        ne.ax_id = ax_id;
        ne.ui.has_3d_content = true;
        axesReg().push_back(keel::move(ne));
    }
}

void resetFigureUiMeta(const gfx::GraphicsScene& scene, gfx::NodeId fig_id) {
    auto& fr = figureReg();
    keel::usize i = 0u;
    while (i < fr.size()) {
        if (fr[i].scene == &scene && (fr[i].fig_id == fig_id || !scene.hasNode(fr[i].fig_id))) {
            fr.swap_remove(i);
        } else {
            ++i;
        }
    }
    auto& ar = axesReg();
    i = 0u;
    while (i < ar.size()) {
        if (ar[i].scene == &scene && (ar[i].fig_id == fig_id || !scene.hasNode(ar[i].ax_id))) {
            ar.swap_remove(i);
        } else {
            ++i;
        }
    }
}

keel::u64 uiPatchGeneration(const gfx::GraphicsScene& scene) noexcept {
    auto& reg = uiGenReg();
    for (keel::usize i = 0u; i < reg.size(); ++i) {
        if (reg[i].scene == &scene) return reg[i].gen;
    }
    return 0u;
}

void bumpUiPatchGeneration(const gfx::GraphicsScene& scene) noexcept {
    UiGenEntry& e = getOrCreateUiGenEntry(scene);
    ++e.gen;
}

void reconcileFigureStylesAfterEngineMutation(const gfx::GraphicsScene& scene, keel::Allocator* mr) {
    UiGenEntry& ug = getOrCreateUiGenEntry(scene);
    const keel::u64 cur_gen = scene.generation();
    if (!ug.has_ui_scene_gen) {
        ug.last_ui_scene_gen = cur_gen;
        ug.has_ui_scene_gen = true;
        return;
    }
    if (cur_gen == ug.last_ui_scene_gen) {
        return;
    }

    bool changed = false;
    {
        auto& pre_ar = axesReg();
        for (keel::usize i = 0u; i < pre_ar.size(); ++i) {
            if (pre_ar[i].scene == &scene && !scene.hasNode(pre_ar[i].ax_id)) {
                if (FigureRegEntry* fe = findFigureEntry(scene, pre_ar[i].fig_id)) {
                    fe->ui.has_custom_series_palette = false;
                    fe->ui.series_palette = 0u;
                }
                changed = true;
            }
        }
    }

    pruneStaleEntries(scene);

    auto& ar = axesReg();
    for (keel::usize i = 0u; i < ar.size(); ++i) {
        AxesRegEntry& ae = ar[i];
        if (ae.scene != &scene || !scene.hasNode(ae.ax_id)) continue;

        keel::Array<gfx::NodeId> cur_kids;
        collectAxesDataChildren(scene, ae.ax_id, cur_kids);

        keel::usize surviving = 0u;
        for (keel::usize old_i = 0u; old_i < ae.last_ui_data_children.size(); ++old_i) {
            const gfx::NodeId oid = ae.last_ui_data_children[old_i];
            for (keel::usize cur_i = 0u; cur_i < cur_kids.size(); ++cur_i) {
                if (cur_kids[cur_i] == oid) {
                    ++surviving;
                    break;
                }
            }
        }

        const bool replaced_or_cleared =
            (!ae.last_ui_data_children.empty() && surviving == 0u) ||
            (cur_kids.empty() && !ae.last_ui_data_children.empty());

        if (replaced_or_cleared) {
            ae.baseline = AxesBaselineSnapshot{};
            ae.ui = AxesUiMeta{};
            if (FigureRegEntry* fe = findFigureEntry(scene, ae.fig_id)) {
                fe->ui.has_custom_series_palette = false;
                fe->ui.series_palette = 0u;
            }
            stampAxesUiState(scene, ae, mr);
            changed = true;
        } else if (ae.last_ui_ax_version != scene.nodeVersion(ae.ax_id) ||
                   cur_kids.size() != ae.last_ui_data_children.size()) {
            if (ae.baseline.valid) {
                for (keel::usize k = 0u; k < cur_kids.size(); ++k) {
                    captureSeriesColorBaselineForNode(scene, cur_kids[k], mr, ae.baseline.series_colors);
                }
                refreshAxesBaselineLimitsAndDecorations(scene, ae, mr);
            }
            stampAxesUiState(scene, ae, mr);
            changed = true;
        }
    }

    auto& fr = figureReg();
    for (keel::usize i = 0u; i < fr.size(); ++i) {
        FigureRegEntry& fe = fr[i];
        if (fe.scene != &scene || !scene.hasNode(fe.fig_id)) continue;
        if (fe.last_ui_fig_version != 0u && scene.nodeVersion(fe.fig_id) != fe.last_ui_fig_version) {
            if (fe.ui.canvas_theme != 0u && scene.hasProperty(fe.fig_id, "Color")) {
                WireRgb bg{255u, 255u, 255u};
                if (extractWireRgb(scene.getProperty(fe.fig_id, "Color", mr), bg)) {
                    const bool expect_dark = (fe.ui.canvas_theme == 2u) || (fe.ui.canvas_theme == 3u && fe.ui.ide_is_dark);
                    const WireRgb exp = expect_dark ? WireRgb(20u, 24u, 32u) : WireRgb(255u, 255u, 255u);
                    if (bg.r != exp.r || bg.g != exp.g || bg.b != exp.b) {
                        fe.ui.canvas_theme = 0u;
                        fe.baseline.bg_color_val = scene.getProperty(fe.fig_id, "Color", mr);
                    }
                }
            }
            if (const gfx::NodeId ft = scene.decorationId(fe.fig_id, gfx::DecorationSlot::Title); ft != gfx::kInvalidNodeId) {
                fe.baseline.super_title_visible = !eqNoCase(propStr(scene, ft, "Visible", mr).as_ref(), "off");
            }
            stampFigureUiState(scene, fe);
            changed = true;
        }
    }

    ug.last_ui_scene_gen = cur_gen;
    if (changed) {
        ++ug.gen;
    }
}

keel::i32 extractSeriesIndex1Based(
    const gfx::GraphicsScene& scene,
    gfx::NodeId cid,
    keel::Allocator* mr
) noexcept {
    if (!scene.hasNode(cid) || !scene.hasProperty(cid, "SeriesIndex")) return -1;
    const Value v = scene.getProperty(cid, "SeriesIndex", mr);
    if (!v.isNumeric() || v.isEmpty() || !v.isScalar() || v.isComplex()) return -1;
    const keel::f64 sd = v.toScalar();
    if (!keel::is_finite(sd) || sd < 1.0) return -1;
    return keel::as<keel::i32>(keel::round_i64(sd));
}

bool checkSeriesColorMatchesOrder(
    const gfx::GraphicsScene& scene,
    gfx::NodeId cid,
    gfx::ClassId ch_cls,
    const keel::ArrayRef<WireRgb> order_rgb,
    keel::i32 series_idx_1based,
    keel::Allocator* mr
) {
    if (order_rgb.empty() || series_idx_1based < 1) return false;
    const keel::StringRef prop = seriesColorPropForClass(ch_cls);
    if (!scene.hasProperty(cid, prop)) return false;
    const Value cv = scene.getProperty(cid, prop, mr);
    if (!cv.isNumeric() || cv.numel() != 3u) return false;
    WireRgb actual{};
    if (!extractWireRgb(cv, actual)) return false;
    const WireRgb expected = order_rgb[keel::as<keel::usize>(series_idx_1based - 1) % order_rgb.size()];
    return chanDiff(actual.r, expected.r) <= 2 &&
           chanDiff(actual.g, expected.g) <= 2 &&
           chanDiff(actual.b, expected.b) <= 2;
}

bool isAutoCycledSeries(
    const gfx::GraphicsScene& scene,
    gfx::NodeId ax_id,
    gfx::NodeId cid,
    keel::i32 series_idx_1based,
    keel::Allocator* mr
) {
    if (!scene.hasNode(ax_id) || !scene.hasProperty(ax_id, "ColorOrder")) return false;
    const keel::Array<WireRgb> ord = extractColorOrderRgb(scene.getProperty(ax_id, "ColorOrder", mr), mr);
    return checkSeriesColorMatchesOrder(scene, cid, scene.classOf(cid), ord.as_ref(), series_idx_1based, mr);
}

} // namespace worker_detail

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
                        img_fallback.exact_c = elemAsDouble(cd, r + c * rows);
                        img_fallback.has_c = true;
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

                bool hit_found = false;
                for (keel::usize r = 0u; r + 1u < rows && !hit_found; ++r) {
                    for (keel::usize c = 0u; c + 1u < cols; ++c) {
                        const keel::f64 x00 = surfX(r, c), y00 = surfY(r, c), z00 = surfZ(r, c);
                        const keel::f64 x01 = surfX(r, c + 1u), y01 = surfY(r, c + 1u), z01 = surfZ(r, c + 1u);
                        const keel::f64 x11 = surfX(r + 1u, c + 1u), y11 = surfY(r + 1u, c + 1u), z11 = surfZ(r + 1u, c + 1u);
                        const keel::f64 x10 = surfX(r + 1u, c), y10 = surfY(r + 1u, c), z10 = surfZ(r + 1u, c);
                        if (!keel::is_finite(x00) || !keel::is_finite(y00) || !keel::is_finite(z00) ||
                            !keel::is_finite(x01) || !keel::is_finite(y01) || !keel::is_finite(z01) ||
                            !keel::is_finite(x11) || !keel::is_finite(y11) || !keel::is_finite(z11) ||
                            !keel::is_finite(x10) || !keel::is_finite(y10) || !keel::is_finite(z10)) {
                            continue;
                        }
                        const keel::f64 minX = keel::min(keel::min(x00, x01), keel::min(x11, x10));
                        const keel::f64 maxX = keel::max(keel::max(x00, x01), keel::max(x11, x10));
                        if (req.query_x < minX || req.query_x > maxX) continue;
                        const keel::f64 minY = keel::min(keel::min(y00, y01), keel::min(y11, y10));
                        const keel::f64 maxY = keel::max(keel::max(y00, y01), keel::max(y11, y10));
                        if (req.query_y < minY || req.query_y > maxY) continue;

                        const keel::f64 c00 = surfC(r, c);
                        const keel::f64 c01 = surfC(r, c + 1u);
                        const keel::f64 c11 = surfC(r + 1u, c + 1u);
                        const keel::f64 c10 = surfC(r + 1u, c);
                        if (is_interp) {
                            if (!keel::is_finite(c00) || !keel::is_finite(c01) ||
                                !keel::is_finite(c11) || !keel::is_finite(c10)) {
                                continue;
                            }
                        } else if (!is_fixed && !keel::is_finite(c00)) {
                            continue;
                        }

                        keel::f64 w0 = 0.0, w1 = 0.0, w2 = 0.0;
                        keel::f64 hitC = c00;
                        bool inCell = false;
                        if (pointInTri(req.query_x, req.query_y, x00, y00, x01, y01, x11, y11, w0, w1, w2)) {
                            inCell = true;
                            if (is_interp) hitC = w0 * c00 + w1 * c01 + w2 * c11;
                        } else if (pointInTri(req.query_x, req.query_y, x00, y00, x11, y11, x10, y10, w0, w1, w2)) {
                            inCell = true;
                            if (is_interp) hitC = w0 * c00 + w1 * c11 + w2 * c10;
                        }
                        if (!inCell) continue;

                        const keel::usize cornerR[4] = {r, r, r + 1u, r + 1u};
                        const keel::usize cornerC[4] = {c, c + 1u, c + 1u, c};
                        const keel::f64 cornerX[4] = {x00, x01, x11, x10};
                        const keel::f64 cornerY[4] = {y00, y01, y11, y10};
                        keel::usize nearI = 0u;
                        keel::f64 nearD2 = (req.query_x - cornerX[0]) * (req.query_x - cornerX[0]) +
                                           (req.query_y - cornerY[0]) * (req.query_y - cornerY[0]);
                        for (keel::usize k = 1u; k < 4u; ++k) {
                            const keel::f64 d2 = (req.query_x - cornerX[k]) * (req.query_x - cornerX[k]) +
                                                 (req.query_y - cornerY[k]) * (req.query_y - cornerY[k]);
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
                        img_fallback.series_color = is_fixed ? fcol : scol;
                        img_fallback.series_label = slbl.empty() ? keel::String::from("Surface") : slbl.clone();
                        hit_found = true;
                        break;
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
            gfx::NodeId fig_id = req.fig_node_id;
            if (fig_id == gfx::kInvalidNodeId || !scene.hasNode(fig_id)) {
                if (req.axes_node_id >= 0 && scene.hasNode(req.axes_node_id)) {
                    fig_id = scene.containingFigure(req.axes_node_id);
                } else {
                    fig_id = scene.currentFigureId();
                }
            }
            if (!scene.hasNode(fig_id)) {
                resp.ok = false;
                resp.error_msg = keel::String::from("Figure not found");
                break;
            }

            worker_detail::captureFigureBaselineIfNeeded(scene, fig_id, mr);
            keel::Array<gfx::NodeId> targets;
            worker_detail::collectFigureTargetAxes(scene, fig_id, req.axes_node_id, targets);
            for (keel::usize ti = 0u; ti < targets.size(); ++ti) {
                worker_detail::captureAxesBaselineIfNeeded(scene, fig_id, targets[ti], mr);
            }

            const keel::u8 op = req.patch_op;
            const keel::u8 mask = req.patch_axis_mask;
            auto makeTriple = [&](keel::f64 a, keel::f64 b, keel::f64 c) -> Value {
                Value v = Value::matrix(1u, 3u, ValueType::DOUBLE, mr);
                v.dataMut<keel::f64>()[0u] = a;
                v.dataMut<keel::f64>()[1u] = b;
                v.dataMut<keel::f64>()[2u] = c;
                return v;
            };

            auto resetSingleAxes = [&](gfx::NodeId ax_id, keel::u8 cat) {
                worker_detail::AxesRegEntry& ae = worker_detail::getOrCreateAxesEntry(scene, fig_id, ax_id);
                const auto& b = ae.baseline;
                const gfx::ClassId cls = scene.classOf(ax_id);

                if (cat == 0u || cat == 1u) { // All / Fit
                    if (cls == gfx::ClassId::PolarAxes) {
                        if (worker_detail::eqNoCase(b.rlim_mode.as_ref(), "auto") || b.rlim.isEmpty()) {
                            scene.setProperty(ax_id, "RLimMode", Value::fromString("auto", mr), mr);
                            scene.recomputeAxesAutoLimits(ax_id, mr);
                        } else {
                            scene.setProperty(ax_id, "RLim", b.rlim, mr);
                        }
                    } else if (cls == gfx::ClassId::Axes) {
                        if (!b.x_limit_method.empty()) scene.setProperty(ax_id, "XLimitMethod", Value::fromString(b.x_limit_method, mr), mr);
                        if (!b.y_limit_method.empty()) scene.setProperty(ax_id, "YLimitMethod", Value::fromString(b.y_limit_method, mr), mr);
                        if (!b.z_limit_method.empty()) scene.setProperty(ax_id, "ZLimitMethod", Value::fromString(b.z_limit_method, mr), mr);
                        if (worker_detail::eqNoCase(b.xlim_mode.as_ref(), "auto") || b.xlim.isEmpty()) {
                            scene.setProperty(ax_id, "XLimMode", Value::fromString("auto", mr), mr);
                        } else {
                            scene.setProperty(ax_id, "XLim", b.xlim, mr);
                        }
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
                        if (const gfx::NodeId yr = scene.rulerId(ax_id, 'Y'); yr != gfx::kInvalidNodeId) {
                            if (worker_detail::eqNoCase(b.y2lim_mode.as_ref(), "auto") || b.y2lim.isEmpty()) {
                                scene.setProperty(yr, "LimitsMode", Value::fromString("auto", mr), mr);
                            } else {
                                scene.setProperty(yr, "Limits", b.y2lim, mr);
                            }
                        }
                        if (worker_detail::eqNoCase(b.zlim_mode.as_ref(), "auto") || b.zlim.isEmpty()) {
                            scene.setProperty(ax_id, "ZLimMode", Value::fromString("auto", mr), mr);
                        } else {
                            scene.setProperty(ax_id, "ZLim", b.zlim, mr);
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
                    } else if (!b.fig_cmap.isEmpty() && scene.hasProperty(fig_id, "Colormap") && req.axes_node_id < 0) {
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
            };

            switch (op) {
            case 0u: { // ResetCategory
                const keel::u8 cat = req.patch_u8;
                worker_detail::FigureRegEntry& fe = worker_detail::getOrCreateFigureEntry(scene, fig_id);
                if (cat == 0u || cat == 6u) { // All / Theme
                    if (!fe.baseline.bg_color_val.isEmpty() && scene.hasProperty(fig_id, "Color")) {
                        scene.setProperty(fig_id, "Color", fe.baseline.bg_color_val, mr);
                    }
                    fe.ui.canvas_theme = 0u;
                    fe.ui.series_palette = 0u;
                    fe.ui.has_custom_series_palette = false;
                    keel::Array<gfx::NodeId> all_ax;
                    worker_detail::collectFigureTargetAxes(scene, fig_id, -1, all_ax);
                    for (keel::usize i = 0u; i < all_ax.size(); ++i) {
                        worker_detail::captureAxesBaselineIfNeeded(scene, fig_id, all_ax[i], mr);
                        const auto& ab = worker_detail::getOrCreateAxesEntry(scene, fig_id, all_ax[i]).baseline;
                        if (!ab.color_order.isEmpty() && scene.hasProperty(all_ax[i], "ColorOrder")) {
                            scene.setProperty(all_ax[i], "ColorOrder", ab.color_order, mr);
                        }
                        worker_detail::restoreSeriesColorsBaseline(scene, ab, mr);
                    }
                }
                if (cat == 0u || cat == 5u) { // All / Decoration
                    worker_detail::setSuperTitleVisible(scene, fig_id, fe.baseline.super_title_visible, mr);
                }
                for (keel::usize i = 0u; i < targets.size(); ++i) {
                    resetSingleAxes(targets[i], cat);
                }
                break;
            }
            case 1u: { // FitAxes
                for (keel::usize i = 0u; i < targets.size(); ++i) {
                    const gfx::NodeId ax_id = targets[i];
                    const gfx::ClassId cls = scene.classOf(ax_id);
                    if (cls == gfx::ClassId::PolarAxes) {
                        if ((mask & (1u << 4)) != 0u) {
                            scene.setProperty(ax_id, "RLimMode", Value::fromString("auto", mr), mr);
                            scene.recomputeAxesAutoLimits(ax_id, mr);
                        }
                    } else if (cls == gfx::ClassId::Axes) {
                        if ((mask & (1u << 0)) != 0u) {
                            scene.setProperty(ax_id, "XLimitMethod", Value::fromString("tight", mr), mr);
                            scene.setProperty(ax_id, "XLimMode", Value::fromString("auto", mr), mr);
                        }
                        if ((mask & (1u << 1)) != 0u) {
                            scene.setProperty(ax_id, "YLimitMethod", Value::fromString("tight", mr), mr);
                            if (const gfx::NodeId yl = scene.rulerId(ax_id, 'y'); yl != gfx::kInvalidNodeId) {
                                scene.setProperty(yl, "LimitsMode", Value::fromString("auto", mr), mr);
                            } else {
                                scene.setProperty(ax_id, "YLimMode", Value::fromString("auto", mr), mr);
                            }
                        }
                        if ((mask & (1u << 2)) != 0u) {
                            if (const gfx::NodeId yr = scene.rulerId(ax_id, 'Y'); yr != gfx::kInvalidNodeId) {
                                scene.setProperty(yr, "LimitsMode", Value::fromString("auto", mr), mr);
                            }
                        }
                        if ((mask & (1u << 3)) != 0u) {
                            scene.setProperty(ax_id, "ZLimitMethod", Value::fromString("tight", mr), mr);
                            scene.setProperty(ax_id, "ZLimMode", Value::fromString("auto", mr), mr);
                        }
                        scene.recomputeAxesAutoLimits(ax_id, mr);
                    }
                }
                break;
            }
            case 2u: { // SetView3D
                const keel::f64 el = keel::clamp(req.patch_f64_b, -90.0, 90.0);
                for (keel::usize i = 0u; i < targets.size(); ++i) {
                    const gfx::NodeId ax_id = targets[i];
                    if (scene.classOf(ax_id) == gfx::ClassId::Axes && scene.hasProperty(ax_id, "View")) {
                        scene.setProperty(ax_id, "View", makePair(req.patch_f64_a, el), mr);
                    }
                }
                break;
            }
            case 3u: { // SetAxesVisible
                const Value vv = Value::fromString(req.flag_a ? "on" : "off", mr);
                for (keel::usize i = 0u; i < targets.size(); ++i) {
                    if (scene.hasProperty(targets[i], "Visible")) {
                        scene.setProperty(targets[i], "Visible", vv, mr);
                    }
                }
                break;
            }
            case 4u: { // SetBoxOn
                const Value vv = Value::fromString(req.flag_a ? "on" : "off", mr);
                for (keel::usize i = 0u; i < targets.size(); ++i) {
                    if (scene.classOf(targets[i]) == gfx::ClassId::Axes) {
                        scene.setProperty(targets[i], "Box", vv, mr);
                    }
                }
                break;
            }
            case 5u: { // SetAxisReverse
                const Value vv = Value::fromString(req.flag_a ? "reverse" : "normal", mr);
                for (keel::usize i = 0u; i < targets.size(); ++i) {
                    const gfx::NodeId ax_id = targets[i];
                    const gfx::ClassId cls = scene.classOf(ax_id);
                    if (cls == gfx::ClassId::PolarAxes) {
                        if ((mask & ((1u << 1) | (1u << 4))) != 0u) {
                            scene.setProperty(ax_id, "RDir", vv, mr);
                        }
                    } else if (cls == gfx::ClassId::Axes) {
                        if ((mask & (1u << 0)) != 0u) scene.setProperty(ax_id, "XDir", vv, mr);
                        if ((mask & (1u << 1)) != 0u) scene.setProperty(ax_id, "YDir", vv, mr);
                        if ((mask & (1u << 3)) != 0u) scene.setProperty(ax_id, "ZDir", vv, mr);
                    }
                }
                break;
            }
            case 6u: { // SetAxisLog
                const Value sv = Value::fromString(req.flag_a ? "log" : "linear", mr);
                const Value av = Value::fromString("auto", mr);
                for (keel::usize i = 0u; i < targets.size(); ++i) {
                    const gfx::NodeId ax_id = targets[i];
                    if (scene.classOf(ax_id) != gfx::ClassId::Axes) continue;
                    if ((mask & (1u << 0)) != 0u) {
                        scene.setProperty(ax_id, "XScale", sv, mr);
                        scene.setProperty(ax_id, "XLimMode", av, mr);
                    }
                    if ((mask & (1u << 1)) != 0u) {
                        if (const gfx::NodeId yl = scene.rulerId(ax_id, 'y'); yl != gfx::kInvalidNodeId) {
                            scene.setProperty(yl, "Scale", sv, mr);
                            scene.setProperty(yl, "LimitsMode", av, mr);
                        } else {
                            scene.setProperty(ax_id, "YScale", sv, mr);
                            scene.setProperty(ax_id, "YLimMode", av, mr);
                        }
                    }
                    if ((mask & (1u << 2)) != 0u) {
                        if (const gfx::NodeId yr = scene.rulerId(ax_id, 'Y'); yr != gfx::kInvalidNodeId) {
                            scene.setProperty(yr, "Scale", sv, mr);
                            scene.setProperty(yr, "LimitsMode", av, mr);
                        }
                    }
                    if ((mask & (1u << 3)) != 0u) {
                        scene.setProperty(ax_id, "ZScale", sv, mr);
                        scene.setProperty(ax_id, "ZLimMode", av, mr);
                    }
                    scene.recomputeAxesAutoLimits(ax_id, mr);
                }
                break;
            }
            case 7u: { // SetAspectPreset
                const keel::u8 p = req.patch_u8;
                const bool is_tight = (p == 3u || p == 4u);
                const Value lm = Value::fromString(is_tight ? "tight" : "tickaligned", mr);
                for (keel::usize i = 0u; i < targets.size(); ++i) {
                    const gfx::NodeId ax_id = targets[i];
                    worker_detail::AxesRegEntry& ae = worker_detail::getOrCreateAxesEntry(scene, fig_id, ax_id);
                    ae.ui.has_aspect_preset = true;
                    ae.ui.aspect_preset = p;
                    if (scene.classOf(ax_id) != gfx::ClassId::Axes) continue;
                    scene.setProperty(ax_id, "DataAspectRatioMode", Value::fromString("auto", mr), mr);
                    scene.setProperty(ax_id, "PlotBoxAspectRatioMode", Value::fromString("auto", mr), mr);
                    if (p == 1u || p == 4u) {
                        scene.setProperty(ax_id, "DataAspectRatio", makeTriple(1.0, 1.0, 1.0), mr);
                        scene.setProperty(ax_id, "DataAspectRatioMode", Value::fromString("manual", mr), mr);
                    } else if (p == 2u) {
                        scene.setProperty(ax_id, "PlotBoxAspectRatio", makeTriple(1.0, 1.0, 1.0), mr);
                        scene.setProperty(ax_id, "PlotBoxAspectRatioMode", Value::fromString("manual", mr), mr);
                    }
                    scene.setProperty(ax_id, "XLimitMethod", lm, mr);
                    scene.setProperty(ax_id, "YLimitMethod", lm, mr);
                    scene.setProperty(ax_id, "ZLimitMethod", lm, mr);
                    scene.setProperty(ax_id, "XLimMode", Value::fromString("auto", mr), mr);
                    scene.setProperty(ax_id, "YLimMode", Value::fromString("auto", mr), mr);
                    scene.recomputeAxesAutoLimits(ax_id, mr);
                }
                break;
            }
            case 8u: { // SetPolarClockwise
                const Value vv = Value::fromString(req.flag_a ? "clockwise" : "counterclockwise", mr);
                for (keel::usize i = 0u; i < targets.size(); ++i) {
                    if (scene.classOf(targets[i]) == gfx::ClassId::PolarAxes) {
                        scene.setProperty(targets[i], "ThetaDir", vv, mr);
                    }
                }
                break;
            }
            case 9u: { // SetPolarZeroLoc
                if (!req.str_param.empty()) {
                    const Value vv = Value::fromString(req.str_param, mr);
                    for (keel::usize i = 0u; i < targets.size(); ++i) {
                        if (scene.classOf(targets[i]) == gfx::ClassId::PolarAxes) {
                            scene.setProperty(targets[i], "ThetaZeroLocation", vv, mr);
                        }
                    }
                }
                break;
            }
            case 10u: { // SetGridMajor
                const Value vv = Value::fromString(req.flag_a ? "on" : "off", mr);
                for (keel::usize i = 0u; i < targets.size(); ++i) {
                    const gfx::NodeId ax_id = targets[i];
                    const gfx::ClassId cls = scene.classOf(ax_id);
                    if (cls == gfx::ClassId::HeatmapChart) {
                        scene.setProperty(ax_id, "GridVisible", vv, mr);
                    } else if (cls == gfx::ClassId::PolarAxes) {
                        if ((mask & ((1u << 0) | (1u << 5))) != 0u) scene.setProperty(ax_id, "ThetaGrid", vv, mr);
                        if ((mask & ((1u << 1) | (1u << 4))) != 0u) scene.setProperty(ax_id, "RGrid", vv, mr);
                    } else if (cls == gfx::ClassId::Axes) {
                        if ((mask & (1u << 0)) != 0u) scene.setProperty(ax_id, "XGrid", vv, mr);
                        if ((mask & (1u << 1)) != 0u) scene.setProperty(ax_id, "YGrid", vv, mr);
                        if ((mask & (1u << 3)) != 0u) scene.setProperty(ax_id, "ZGrid", vv, mr);
                    }
                }
                break;
            }
            case 11u: { // SetGridMinor
                const Value vv = Value::fromString(req.flag_a ? "on" : "off", mr);
                for (keel::usize i = 0u; i < targets.size(); ++i) {
                    const gfx::NodeId ax_id = targets[i];
                    const gfx::ClassId cls = scene.classOf(ax_id);
                    if (cls == gfx::ClassId::PolarAxes) {
                        if ((mask & ((1u << 0) | (1u << 5))) != 0u) scene.setProperty(ax_id, "ThetaMinorGrid", vv, mr);
                        if ((mask & ((1u << 1) | (1u << 4))) != 0u) scene.setProperty(ax_id, "RMinorGrid", vv, mr);
                    } else if (cls == gfx::ClassId::Axes) {
                        if ((mask & (1u << 0)) != 0u) scene.setProperty(ax_id, "XMinorGrid", vv, mr);
                        if ((mask & (1u << 1)) != 0u) scene.setProperty(ax_id, "YMinorGrid", vv, mr);
                        if ((mask & (1u << 3)) != 0u) scene.setProperty(ax_id, "ZMinorGrid", vv, mr);
                    }
                }
                break;
            }
            case 12u: { // SetGridStyle
                const Value sv = Value::fromString(worker_detail::lineStyleCode(req.patch_u8), mr);
                for (keel::usize i = 0u; i < targets.size(); ++i) {
                    if (scene.hasProperty(targets[i], "GridLineStyle")) {
                        scene.setProperty(targets[i], "GridLineStyle", sv, mr);
                    }
                }
                break;
            }
            case 13u: { // SetGridAlpha
                const keel::f64 a = keel::clamp(req.patch_f64_a, 0.04, 0.65);
                const Value av = Value::scalar(a, mr);
                for (keel::usize i = 0u; i < targets.size(); ++i) {
                    if (scene.hasProperty(targets[i], "GridAlpha")) {
                        scene.setProperty(targets[i], "GridAlpha", av, mr);
                    }
                }
                break;
            }
            case 14u: { // SetLabelVisible
                const keel::u8 slot = req.patch_u8;
                const Value vv = Value::fromString(req.flag_a ? "on" : "off", mr);
                if (slot == 0u) { // SuperTitle
                    worker_detail::setSuperTitleVisible(scene, fig_id, req.flag_a, mr);
                    break;
                }
                for (keel::usize i = 0u; i < targets.size(); ++i) {
                    const gfx::NodeId ax_id = targets[i];
                    if (scene.classOf(ax_id) == gfx::ClassId::HeatmapChart) {
                        worker_detail::AxesRegEntry& ae = worker_detail::getOrCreateAxesEntry(scene, fig_id, ax_id);
                        auto toggleHmProp = [&](keel::StringRef prop, bool& vis_flag, keel::String& saved) {
                            if (!scene.hasProperty(ax_id, prop)) return;
                            if (!req.flag_a) {
                                if (vis_flag) {
                                    saved = worker_detail::propStr(scene, ax_id, prop, mr);
                                }
                                vis_flag = false;
                                scene.setProperty(ax_id, prop, Value::fromString("", mr), mr);
                            } else {
                                vis_flag = true;
                                scene.setProperty(ax_id, prop, Value::fromString(saved, mr), mr);
                            }
                        };
                        if (slot == 1u) toggleHmProp("Title", ae.ui.heatmap_title_vis, ae.ui.heatmap_title_saved);
                        else if (slot == 2u) toggleHmProp("XLabel", ae.ui.heatmap_xlabel_vis, ae.ui.heatmap_xlabel_saved);
                        else if (slot == 3u) toggleHmProp("YLabel", ae.ui.heatmap_ylabel_vis, ae.ui.heatmap_ylabel_saved);
                        continue;
                    }
                    gfx::DecorationSlot ds = gfx::DecorationSlot::Title;
                    if (slot == 1u) ds = gfx::DecorationSlot::Title;
                    else if (slot == 2u) ds = gfx::DecorationSlot::XLabel;
                    else if (slot == 3u) ds = gfx::DecorationSlot::YLabel;
                    else if (slot == 4u) ds = gfx::DecorationSlot::YLabelRight;
                    else if (slot == 5u) ds = gfx::DecorationSlot::ZLabel;
                    else continue;
                    if (const gfx::NodeId did = scene.decorationId(ax_id, ds); did != gfx::kInvalidNodeId) {
                        scene.setProperty(did, "Visible", vv, mr);
                    }
                }
                break;
            }
            case 15u: { // SetLegendVisible
                const Value vv = Value::fromString(req.flag_a ? "on" : "off", mr);
                for (keel::usize i = 0u; i < targets.size(); ++i) {
                    const gfx::NodeId ax_id = targets[i];
                    if (scene.classOf(ax_id) == gfx::ClassId::HeatmapChart) continue;
                    if (const gfx::NodeId lg = scene.decorationId(ax_id, gfx::DecorationSlot::Legend); lg != gfx::kInvalidNodeId) {
                        scene.setProperty(lg, "Visible", vv, mr);
                    } else if (req.flag_a) {
                        keel::discard(scene.createOrUpdateLegend(ax_id, {}));
                    }
                }
                break;
            }
            case 16u: { // SetLegendBox
                const Value vv = Value::fromString(req.flag_a ? "on" : "off", mr);
                for (keel::usize i = 0u; i < targets.size(); ++i) {
                    if (const gfx::NodeId lg = scene.decorationId(targets[i], gfx::DecorationSlot::Legend); lg != gfx::kInvalidNodeId) {
                        scene.setProperty(lg, "Box", vv, mr);
                    }
                }
                break;
            }
            case 17u: { // SetLegendLocation
                if (!req.str_param.empty()) {
                    const Value lv = Value::fromString(req.str_param, mr);
                    for (keel::usize i = 0u; i < targets.size(); ++i) {
                        const gfx::NodeId ax_id = targets[i];
                        if (scene.classOf(ax_id) == gfx::ClassId::HeatmapChart) continue;
                        gfx::NodeId lg = scene.decorationId(ax_id, gfx::DecorationSlot::Legend);
                        if (lg == gfx::kInvalidNodeId) {
                            lg = scene.createOrUpdateLegend(ax_id, {});
                        }
                        if (lg != gfx::kInvalidNodeId) {
                            scene.setProperty(lg, "Location", lv, mr);
                        }
                    }
                }
                break;
            }
            case 18u: { // SetColorbarVisible
                const Value vv = Value::fromString(req.flag_a ? "on" : "off", mr);
                for (keel::usize i = 0u; i < targets.size(); ++i) {
                    const gfx::NodeId ax_id = targets[i];
                    if (scene.classOf(ax_id) == gfx::ClassId::HeatmapChart) {
                        scene.setProperty(ax_id, "ColorbarVisible", vv, mr);
                    } else if (const gfx::NodeId cb = scene.decorationId(ax_id, gfx::DecorationSlot::ColorBar); cb != gfx::kInvalidNodeId) {
                        scene.setProperty(cb, "Visible", vv, mr);
                    } else if (req.flag_a) {
                        keel::discard(scene.createOrUpdateColorBar(ax_id));
                    }
                }
                break;
            }
            case 19u: { // SetColorbarLocation
                if (!req.str_param.empty()) {
                    const Value lv = Value::fromString(req.str_param, mr);
                    for (keel::usize i = 0u; i < targets.size(); ++i) {
                        const gfx::NodeId ax_id = targets[i];
                        if (scene.classOf(ax_id) == gfx::ClassId::HeatmapChart) continue;
                        gfx::NodeId cb = scene.decorationId(ax_id, gfx::DecorationSlot::ColorBar);
                        if (cb == gfx::kInvalidNodeId) {
                            cb = scene.createOrUpdateColorBar(ax_id);
                        }
                        if (cb != gfx::kInvalidNodeId) {
                            scene.setProperty(cb, "Location", lv, mr);
                        }
                    }
                }
                break;
            }
            case 20u: { // SetCellLabelsVisible
                const Value vv = Value::fromString(req.flag_a ? "on" : "off", mr);
                for (keel::usize i = 0u; i < targets.size(); ++i) {
                    if (scene.classOf(targets[i]) == gfx::ClassId::HeatmapChart) {
                        scene.setProperty(targets[i], "CellLabelVisible", vv, mr);
                    }
                }
                break;
            }
            case 21u: { // SetCanvasTheme
                worker_detail::FigureRegEntry& fe = worker_detail::getOrCreateFigureEntry(scene, fig_id);
                const keel::u8 theme = req.patch_u8;
                fe.ui.canvas_theme = theme;
                fe.ui.ide_is_dark = req.flag_b;
                if (scene.hasProperty(fig_id, "Color")) {
                    if (theme == 0u) {
                        if (!fe.baseline.bg_color_val.isEmpty()) {
                            scene.setProperty(fig_id, "Color", fe.baseline.bg_color_val, mr);
                        }
                    } else if (theme == 1u) {
                        scene.setProperty(fig_id, "Color", makeTriple(1.0, 1.0, 1.0), mr);
                    } else if (theme == 2u) {
                        scene.setProperty(fig_id, "Color", makeTriple(20.0 / 255.0, 24.0 / 255.0, 32.0 / 255.0), mr);
                    } else if (theme == 3u) {
                        if (req.flag_b) {
                            scene.setProperty(fig_id, "Color", makeTriple(20.0 / 255.0, 24.0 / 255.0, 32.0 / 255.0), mr);
                        } else {
                            scene.setProperty(fig_id, "Color", makeTriple(1.0, 1.0, 1.0), mr);
                        }
                    }
                }
                if (fe.ui.has_custom_series_palette && fe.ui.series_palette >= 3u) {
                    const bool dark_bg = worker_detail::isDarkFigureColor(scene, fig_id, mr);
                    const Value new_co = worker_detail::makePaletteColorOrder(fe.ui.series_palette, dark_bg, mr);
                    keel::Array<gfx::NodeId> all_ax;
                    worker_detail::collectFigureTargetAxes(scene, fig_id, -1, all_ax);
                    for (keel::usize i = 0u; i < all_ax.size(); ++i) {
                        worker_detail::captureAxesBaselineIfNeeded(scene, fig_id, all_ax[i], mr);
                        worker_detail::applyPaletteOverrideToAxes(scene, all_ax[i], new_co, mr);
                    }
                }
                break;
            }
            case 22u: { // SetSeriesPalette
                worker_detail::FigureRegEntry& fe = worker_detail::getOrCreateFigureEntry(scene, fig_id);
                fe.ui.series_palette = req.patch_u8;
                fe.ui.has_custom_series_palette = true;
                const bool dark_bg = worker_detail::isDarkFigureColor(scene, fig_id, mr);
                const Value new_co = worker_detail::makePaletteColorOrder(req.patch_u8, dark_bg, mr);
                keel::Array<gfx::NodeId> pal_targets;
                worker_detail::collectFigureTargetAxes(scene, fig_id, -1, pal_targets);
                for (keel::usize i = 0u; i < pal_targets.size(); ++i) {
                    worker_detail::captureAxesBaselineIfNeeded(scene, fig_id, pal_targets[i], mr);
                    worker_detail::applyPaletteOverrideToAxes(scene, pal_targets[i], new_co, mr);
                }
                break;
            }
            case 23u: { // SetColormap
                if (!req.str_param.empty()) {
                    for (keel::usize i = 0u; i < targets.size(); ++i) {
                        const gfx::NodeId ax_id = targets[i];
                        worker_detail::AxesRegEntry& ae = worker_detail::getOrCreateAxesEntry(scene, fig_id, ax_id);
                        ae.ui.has_colormap_meta = true;
                        ae.ui.colormap_name = req.str_param.clone();
                        const Value cm = worker_detail::buildColormapValue256(req.str_param.as_ref(), ae.ui.colormap_reversed, mr);
                        if (!cm.isEmpty() && scene.hasProperty(ax_id, "Colormap")) {
                            scene.setProperty(ax_id, "Colormap", cm, mr);
                        }
                    }
                    if (req.axes_node_id < 0 && scene.hasProperty(fig_id, "Colormap")) {
                        bool rev = false;
                        if (!targets.empty()) {
                            rev = worker_detail::getOrCreateAxesEntry(scene, fig_id, targets[0u]).ui.colormap_reversed;
                        }
                        const Value cm = worker_detail::buildColormapValue256(req.str_param.as_ref(), rev, mr);
                        if (!cm.isEmpty()) scene.setProperty(fig_id, "Colormap", cm, mr);
                    }
                }
                break;
            }
            case 24u: { // SetColormapReversed
                for (keel::usize i = 0u; i < targets.size(); ++i) {
                    const gfx::NodeId ax_id = targets[i];
                    worker_detail::AxesRegEntry& ae = worker_detail::getOrCreateAxesEntry(scene, fig_id, ax_id);
                    keel::String base_name = ae.ui.colormap_name.clone();
                    if (base_name.empty()) {
                        keel::Array<WireRgb> lut;
                        bool cur_rev = false;
                        worker_detail::buildColormapLut256(scene, ax_id, fig_id, mr, lut, base_name, cur_rev);
                    }
                    ae.ui.has_colormap_meta = true;
                    ae.ui.colormap_name = base_name.clone();
                    ae.ui.colormap_reversed = req.flag_a;
                    const Value cm = worker_detail::buildColormapValue256(base_name.as_ref(), req.flag_a, mr);
                    if (!cm.isEmpty() && scene.hasProperty(ax_id, "Colormap")) {
                        scene.setProperty(ax_id, "Colormap", cm, mr);
                    }
                }
                break;
            }
            case 25u: { // SetCLimAuto
                for (keel::usize i = 0u; i < targets.size(); ++i) {
                    const gfx::NodeId ax_id = targets[i];
                    if (scene.classOf(ax_id) == gfx::ClassId::HeatmapChart) {
                        const Value cd = scene.hasProperty(ax_id, "ColorData") ? scene.getProperty(ax_id, "ColorData", mr) : Value();
                        if (cd.isNumeric() && !cd.isEmpty()) {
                            keel::ArenaTemp scratch = keel::get_scratch(mr);
                            const auto cdv = coerce::viewDouble(cd, scratch);
                            keel::f64 lo = keel::Limits<keel::f64>::infinity();
                            keel::f64 hi = -keel::Limits<keel::f64>::infinity();
                            for (keel::usize k = 0u; k < cdv.size(); ++k) {
                                if (keel::is_finite(cdv[k])) {
                                    lo = keel::min(lo, cdv[k]);
                                    hi = keel::max(hi, cdv[k]);
                                }
                            }
                            if (keel::is_finite(lo) && keel::is_finite(hi)) {
                                if (!(hi > lo)) hi = lo + 1.0;
                                scene.setProperty(ax_id, "ColorLimits", makePair(lo, hi), mr);
                            }
                        }
                    } else if (scene.hasProperty(ax_id, "CLimMode")) {
                        scene.setProperty(ax_id, "CLimMode", Value::fromString("auto", mr), mr);
                        scene.recomputeAxesAutoLimits(ax_id, mr);
                    }
                }
                break;
            }
            case 26u: { // FitCLim
                auto accValues = [&](const Value& val, keel::f64& lo, keel::f64& hi, bool& found) {
                    if (!val.isNumeric() || val.isEmpty()) return;
                    keel::ArenaTemp scratch = keel::get_scratch(mr);
                    const auto dv = coerce::viewDouble(val, scratch);
                    for (keel::usize k = 0u; k < dv.size(); ++k) {
                        if (keel::is_finite(dv[k])) {
                            lo = keel::min(lo, dv[k]);
                            hi = keel::max(hi, dv[k]);
                            found = true;
                        }
                    }
                };
                for (keel::usize i = 0u; i < targets.size(); ++i) {
                    const gfx::NodeId ax_id = targets[i];
                    keel::f64 lo = keel::Limits<keel::f64>::infinity();
                    keel::f64 hi = -keel::Limits<keel::f64>::infinity();
                    bool found = false;
                    if (scene.classOf(ax_id) == gfx::ClassId::HeatmapChart) {
                        const Value cd = scene.hasProperty(ax_id, "ColorData") ? scene.getProperty(ax_id, "ColorData", mr) : Value();
                        accValues(cd, lo, hi, found);
                        if (found) {
                            if (!(hi > lo)) hi = lo + 1.0;
                            scene.setProperty(ax_id, "ColorLimits", makePair(lo, hi), mr);
                        }
                    } else {
                        const keel::ArrayRef<gfx::NodeId> ch = scene.childIds(ax_id);
                        for (keel::usize c = 0u; c < ch.size(); ++c) {
                            const gfx::NodeId cid = ch[c];
                            if (!scene.hasNode(cid)) continue;
                            if (scene.hasProperty(cid, "Visible") &&
                                worker_detail::eqNoCase(worker_detail::propStr(scene, cid, "Visible", mr).as_ref(), "off")) {
                                continue;
                            }
                            const gfx::ClassId ch_cls = scene.classOf(cid);
                            if (ch_cls == gfx::ClassId::Image) {
                                if (!scene.hasProperty(cid, "CData")) continue;
                                const Value cd = scene.getProperty(cid, "CData", mr);
                                if (cd.dims().ndim() >= 3u && cd.dims().dim(2u) == 3u) continue;
                                accValues(cd, lo, hi, found);
                            } else if (ch_cls == gfx::ClassId::Surface ||
                                       ch_cls == gfx::ClassId::Contour) {
                                const Value* ecd = scene.peekExplicitProperty(cid, "CData");
                                if (ecd != nullptr && !ecd->isEmpty() && !(ecd->dims().ndim() >= 3u && ecd->dims().dim(2u) == 3u)) {
                                    accValues(*ecd, lo, hi, found);
                                } else if (scene.hasProperty(cid, "ZData")) {
                                    accValues(scene.getProperty(cid, "ZData", mr), lo, hi, found);
                                }
                            } else if (ch_cls == gfx::ClassId::Scatter || ch_cls == gfx::ClassId::Patch) {
                                const Value* ecd = scene.peekExplicitProperty(cid, "CData");
                                if (ecd != nullptr && ecd->isNumeric() && !ecd->isEmpty() && ecd->numel() != 3u &&
                                    !(ecd->dims().ndim() >= 2u && ecd->dims().cols() == 3u)) {
                                    accValues(*ecd, lo, hi, found);
                                }
                            }
                        }
                        if (found && scene.hasProperty(ax_id, "CLim")) {
                            if (!(hi > lo)) hi = lo + 1.0;
                            scene.setProperty(ax_id, "CLim", makePair(lo, hi), mr);
                        } else if (scene.hasProperty(ax_id, "CLimMode")) {
                            scene.setProperty(ax_id, "CLimMode", Value::fromString("auto", mr), mr);
                            scene.recomputeAxesAutoLimits(ax_id, mr);
                        }
                    }
                }
                break;
            }
            default:
                break;
            }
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

