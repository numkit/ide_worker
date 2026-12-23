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

namespace numkit::ide::worker_detail {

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
    pruneGrid2DCacheForScene(scene);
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

void recolorAutoSeriesToCurrentOrder(
    gfx::GraphicsScene& scene,
    gfx::NodeId ax_id,
    keel::ArrayRef<WireRgb> prev_order_rgb,
    keel::ArrayRef<AxesBaselineSnapshot::SeriesColorBaseline> skip_restored,
    keel::Allocator* mr
) {
    if (!scene.hasNode(ax_id) || prev_order_rgb.empty() || !scene.hasProperty(ax_id, "ColorOrder")) return;
    const keel::Array<WireRgb> cur_rgb = extractColorOrderRgb(scene.getProperty(ax_id, "ColorOrder", mr), mr);
    if (cur_rgb.empty()) return;

    const keel::ArrayRef<gfx::NodeId> children = scene.childIds(ax_id);
    for (keel::usize i = 0u; i < children.size(); ++i) {
        const gfx::NodeId cid = children[i];
        if (!scene.hasNode(cid)) continue;
        const gfx::ClassId ch_cls = scene.classOf(cid);
        if (!isPaletteEligibleClass(ch_cls)) continue;
        bool was_restored = false;
        for (keel::usize s = 0u; s < skip_restored.size(); ++s) {
            if (skip_restored[s].node_id == cid) {
                was_restored = true;
                break;
            }
        }
        if (was_restored) continue;
        const keel::i32 sidx = extractSeriesIndex1Based(scene, cid, mr);
        if (sidx < 1 || !checkSeriesColorMatchesOrder(scene, cid, ch_cls, prev_order_rgb, sidx, mr)) continue;

        const WireRgb nc = cur_rgb[keel::as<keel::usize>(sidx - 1) % cur_rgb.size()];
        const Value col_v = makeRgbRow(
            keel::as<keel::f64>(nc.r) / 255.0,
            keel::as<keel::f64>(nc.g) / 255.0,
            keel::as<keel::f64>(nc.b) / 255.0,
            mr
        );
        const keel::StringRef prop = seriesColorPropForClass(ch_cls);
        if (scene.hasProperty(cid, prop)) {
            scene.setProperty(cid, prop, col_v, mr);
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
            if (fe.ui.canvas_theme != 0u) {
                const Value* exp_color = scene.peekExplicitProperty(fe.fig_id, "Color");
                if (exp_color == nullptr) {
                    fe.ui.canvas_theme = 0u;
                    fe.baseline.has_explicit_bg_color = false;
                    if (scene.hasProperty(fe.fig_id, "Color")) {
                        fe.baseline.bg_color_val = scene.getProperty(fe.fig_id, "Color", mr);
                    }
                } else {
                    WireRgb bg{255u, 255u, 255u};
                    if (extractWireRgb(*exp_color, bg)) {
                        const bool expect_dark = (fe.ui.canvas_theme == 2u) || (fe.ui.canvas_theme == 3u && fe.ui.ide_is_dark);
                        const WireRgb exp = expect_dark ? WireRgb(20u, 24u, 32u) : WireRgb(255u, 255u, 255u);
                        if (bg.r != exp.r || bg.g != exp.g || bg.b != exp.b) {
                            fe.ui.canvas_theme = 0u;
                            fe.baseline.has_explicit_bg_color = true;
                            fe.baseline.bg_color_val = *exp_color;
                        }
                    }
                }
            }
            if (fe.ui.has_custom_series_palette) {
                const Value* cur_def_co = scene.peekDefaultProperty(fe.fig_id, "DefaultAxesColorOrder");
                bool matches_palette = false;
                if (cur_def_co != nullptr && !cur_def_co->isEmpty()) {
                    const keel::Array<WireRgb> cur_rgb = extractColorOrderRgb(*cur_def_co, mr);
                    const WireRgb* exp_rows = seriesPaletteData(fe.ui.series_palette, isDarkFigureColor(scene, fe.fig_id, mr));
                    if (cur_rgb.size() == 7u) {
                        matches_palette = true;
                        for (keel::usize r = 0u; r < 7u; ++r) {
                            if (chanDiff(cur_rgb[r].r, exp_rows[r].r) > 2 ||
                                chanDiff(cur_rgb[r].g, exp_rows[r].g) > 2 ||
                                chanDiff(cur_rgb[r].b, exp_rows[r].b) > 2) {
                                matches_palette = false;
                                break;
                            }
                        }
                    }
                }
                if (!matches_palette) {
                    fe.ui.has_custom_series_palette = false;
                    fe.ui.series_palette = 0u;
                    fe.baseline.has_default_axes_color_order = (cur_def_co != nullptr && !cur_def_co->isEmpty());
                    fe.baseline.default_axes_color_order = fe.baseline.has_default_axes_color_order ? *cur_def_co : Value();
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

} // namespace numkit::ide::worker_detail
