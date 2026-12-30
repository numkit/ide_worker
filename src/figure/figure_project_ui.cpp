#include "figure/figure_service.hpp"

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

#include <numkit/graphics/graphics_handle.hpp>
#include <numkit/graphics/graphics_scene.hpp>
#include <numkit/graphics/ui_dom.hpp>
#include <numkit/m_ui.hpp>
#include <numkit/value/cell_ops.hpp>
#include <numkit/value/coercions.hpp>
#include <numkit/value/object.hpp>
#include <numkit/value/string_ops.hpp>
#include <numkit/value/table_payload.hpp>

#include "figure/figure_internal.hpp"

namespace numkit::ide::worker_detail {

namespace {

[[nodiscard]] bool mapClassToUiKind(gfx::ClassId cls, keel::u8& out_kind) noexcept {
    switch (cls) {
    case gfx::ClassId::UiGridLayout:       out_kind = 0u;  return true;
    case gfx::ClassId::UiPanel:            out_kind = 1u;  return true;
    case gfx::ClassId::UiTabGroup:         out_kind = 2u;  return true;
    case gfx::ClassId::UiTab:              out_kind = 3u;  return true;
    case gfx::ClassId::UiButtonGroup:      out_kind = 4u;  return true;
    case gfx::ClassId::Axes:
    case gfx::ClassId::PolarAxes:
    case gfx::ClassId::HeatmapChart:       out_kind = 5u;  return true;
    case gfx::ClassId::UiButton:           out_kind = 6u;  return true;
    case gfx::ClassId::UiStateButton:      out_kind = 7u;  return true;
    case gfx::ClassId::UiLabel:            out_kind = 8u;  return true;
    case gfx::ClassId::UiCheckBox:         out_kind = 9u;  return true;
    case gfx::ClassId::UiRadioButton:      out_kind = 10u; return true;
    case gfx::ClassId::UiToggleButton:     out_kind = 11u; return true;
    case gfx::ClassId::UiEditField:        out_kind = 12u; return true;
    case gfx::ClassId::UiNumericEditField: out_kind = 13u; return true;
    case gfx::ClassId::UiTextArea:         out_kind = 14u; return true;
    case gfx::ClassId::UiDropDown:         out_kind = 15u; return true;
    case gfx::ClassId::UiListBox:          out_kind = 16u; return true;
    case gfx::ClassId::UiSlider:           out_kind = 17u; return true;
    case gfx::ClassId::UiRangeSlider:      out_kind = 18u; return true;
    case gfx::ClassId::UiSpinner:          out_kind = 19u; return true;
    case gfx::ClassId::UiSwitch:           out_kind = 20u; return true;
    case gfx::ClassId::UiToggleSwitch:     out_kind = 21u; return true;
    case gfx::ClassId::UiRockerSwitch:     out_kind = 22u; return true;
    case gfx::ClassId::UiLamp:             out_kind = 23u; return true;
    case gfx::ClassId::UiHyperlink:        out_kind = 24u; return true;
    case gfx::ClassId::UiHtml:             out_kind = 25u; return true;
    case gfx::ClassId::UiTable:            out_kind = 26u; return true;
    case gfx::ClassId::UiTree:             out_kind = 27u; return true;
    case gfx::ClassId::UiCheckBoxTree:     out_kind = 28u; return true;
    case gfx::ClassId::UiTreeNode:         out_kind = 29u; return true;
    case gfx::ClassId::UiImage:            out_kind = 30u; return true;
    case gfx::ClassId::UiMenu:             out_kind = 31u; return true;
    case gfx::ClassId::UiContextMenu:      out_kind = 32u; return true;
    case gfx::ClassId::UiToolbar:          out_kind = 33u; return true;
    case gfx::ClassId::UiPushTool:         out_kind = 34u; return true;
    case gfx::ClassId::UiToggleTool:       out_kind = 35u; return true;
    default:                               return false;
    }
}

[[nodiscard]] bool canRecurseUiChildren(gfx::ClassId cls) noexcept {
    switch (cls) {
    case gfx::ClassId::UiGridLayout:
    case gfx::ClassId::UiPanel:
    case gfx::ClassId::UiTabGroup:
    case gfx::ClassId::UiTab:
    case gfx::ClassId::UiButtonGroup:
    case gfx::ClassId::UiTree:
    case gfx::ClassId::UiCheckBoxTree:
    case gfx::ClassId::UiTreeNode:
    case gfx::ClassId::UiMenu:
    case gfx::ClassId::UiContextMenu:
    case gfx::ClassId::UiToolbar:
        return true;
    default:
        return false;
    }
}

[[nodiscard]] keel::String formatSingleCellValue(const Value& v) {
    if (v.isEmpty()) return {};
    if (v.isLogical() && v.numel() == 1u) {
        return keel::String::from(v.logicalSpan().data()[0u] != 0u ? "true" : "false");
    }
    if (v.isNumeric() && !v.isComplex() && v.numel() == 1u) {
        const keel::f64 d = v.toScalar();
        if (keel::is_nan(d)) return keel::String::from("NaN");
        if (!keel::is_finite(d)) return keel::String::from(d > 0.0 ? "Inf" : "-Inf");
        if (keel::abs(d - keel::round(d)) < 1e-12 && keel::abs(d) < 1e15) {
            return keel::format("{}", keel::round_i64(d));
        }
        return keel::format("{:.4g}", d);
    }
    if (v.isText()) {
        return safeValueToString(v);
    }
    return safeValueToString(v);
}

void projectTableProperties(
    const gfx::GraphicsScene& scene,
    gfx::NodeId cid,
    keel::Allocator* mr,
    WireUiNodeData& u
) {
    u.table_striped = !scene.hasProperty(cid, "RowStriping") ||
                      !eqNoCase(propStr(scene, cid, "RowStriping", mr).as_ref(), "off");

    const Value cs_val = scene.hasProperty(cid, "ColumnSortable") ? scene.getProperty(cid, "ColumnSortable", mr) : Value();
    if (cs_val.isLogical() && !cs_val.isEmpty()) {
        for (keel::usize i = 0u; i < cs_val.numel(); ++i) {
            if (cs_val.logicalSpan().data()[i] != 0u) {
                u.table_column_sortable = true;
                break;
            }
        }
    }

    const Value data = scene.hasProperty(cid, "Data") ? scene.getProperty(cid, "Data", mr) : Value();
    const TablePayload* tp = tablePayloadConst(data);

    keel::usize n_rows = 0u;
    keel::usize n_cols = 0u;
    if (tp != nullptr) {
        const keel::usize time_off = (tp->isTimetable && !tp->rowTimes.isEmpty()) ? 1u : 0u;
        n_rows = tp->nrows;
        n_cols = time_off + tp->width();
        u.table_rows = keel::as<keel::u32>(n_rows);
        u.table_cols = keel::as<keel::u32>(n_cols);
        u.table_cells.reserve(n_rows * n_cols);
        for (keel::usize r = 0u; r < n_rows; ++r) {
            for (keel::usize c = 0u; c < n_cols; ++c) {
                const Value& col = (time_off > 0u && c == 0u) ? tp->rowTimes : tp->cols[c - time_off];
                if (col.isNumeric() && !col.isComplex() && r < col.numel()) {
                    keel::ArenaTemp sc = keel::get_scratch(mr);
                    u.table_cells.push_back(formatSingleCellValue(Value::scalar(coerce::viewDouble(col, sc)[r], mr)));
                } else if (col.isLogical() && r < col.numel()) {
                    u.table_cells.push_back(keel::String::from(col.logicalSpan().data()[r] != 0u ? "true" : "false"));
                } else if (col.isCell() && r < col.numel()) {
                    u.table_cells.push_back(formatSingleCellValue(cells::at(col, r)));
                } else if (col.isString() && r < col.numel()) {
                    u.table_cells.push_back(strings::isMissing(col, r)
                        ? keel::String::from("<missing>")
                        : keel::String::from(strings::elemRef(col, r)));
                } else {
                    u.table_cells.push_back(formatSingleCellValue(col));
                }
            }
        }
    } else if (!data.isEmpty()) {
        n_rows = data.dims().rows();
        n_cols = data.dims().cols();
        u.table_rows = keel::as<keel::u32>(n_rows);
        u.table_cols = keel::as<keel::u32>(n_cols);
        u.table_cells.reserve(n_rows * n_cols);
        if (data.isNumeric() && !data.isComplex()) {
            keel::ArenaTemp sc = keel::get_scratch(mr);
            const keel::ArrayRef<keel::f64> dv = coerce::viewDouble(data, sc);
            for (keel::usize r = 0u; r < n_rows; ++r) {
                for (keel::usize c = 0u; c < n_cols; ++c) {
                    u.table_cells.push_back(formatSingleCellValue(Value::scalar(dv[r + c * n_rows], mr)));
                }
            }
        } else if (data.isLogical()) {
            const keel::u8* lv = data.logicalSpan().data();
            for (keel::usize r = 0u; r < n_rows; ++r) {
                for (keel::usize c = 0u; c < n_cols; ++c) {
                    u.table_cells.push_back(keel::String::from(lv[r + c * n_rows] != 0u ? "true" : "false"));
                }
            }
        } else if (data.isCell()) {
            for (keel::usize r = 0u; r < n_rows; ++r) {
                for (keel::usize c = 0u; c < n_cols; ++c) {
                    u.table_cells.push_back(formatSingleCellValue(cells::at(data, r + c * n_rows)));
                }
            }
        } else if (data.isString()) {
            for (keel::usize r = 0u; r < n_rows; ++r) {
                for (keel::usize c = 0u; c < n_cols; ++c) {
                    const keel::usize idx = r + c * n_rows;
                    u.table_cells.push_back(strings::isMissing(data, idx)
                        ? keel::String::from("<missing>")
                        : keel::String::from(strings::elemRef(data, idx)));
                }
            }
        }
    }

    // ColumnName
    const Value cn_val = scene.hasProperty(cid, "ColumnName") ? scene.getProperty(cid, "ColumnName", mr) : Value();
    if (cn_val.isText() && eqNoCase(cn_val.toString().as_ref(), "numbered")) {
        if (tp != nullptr) {
            if (tp->isTimetable && !tp->rowTimes.isEmpty()) {
                u.table_col_names.push_back(tp->rowTimesName.empty() ? keel::String::from("Time") : tp->rowTimesName.clone());
            }
            for (keel::usize i = 0u; i < tp->varNames.size(); ++i) {
                u.table_col_names.push_back(tp->varNames[i].clone());
            }
        } else {
            for (keel::usize c = 0u; c < n_cols; ++c) {
                u.table_col_names.push_back(keel::format("{}", c + 1u));
            }
        }
    } else if (!cn_val.isEmpty()) {
        u.table_col_names = extractStringList(cn_val);
    }

    // RowName
    const Value rn_val = scene.hasProperty(cid, "RowName") ? scene.getProperty(cid, "RowName", mr) : Value();
    if (rn_val.isEmpty() || (rn_val.isCell() && rn_val.numel() == 0u) ||
        (rn_val.isText() && rn_val.toString().empty())) {
        u.table_row_numbered = false;
    } else if (rn_val.isText() && eqNoCase(rn_val.toString().as_ref(), "numbered")) {
        if (tp != nullptr && !tp->rowNames.empty()) {
            u.table_row_numbered = false;
            for (keel::usize i = 0u; i < tp->rowNames.size(); ++i) {
                u.table_row_names.push_back(tp->rowNames[i].clone());
            }
        } else {
            u.table_row_numbered = true;
        }
    } else {
        u.table_row_numbered = false;
        u.table_row_names = extractStringList(rn_val);
    }

    // ColumnWidth
    const Value cw_val = scene.hasProperty(cid, "ColumnWidth") ? scene.getProperty(cid, "ColumnWidth", mr) : Value();
    if (cw_val.isCell()) {
        for (keel::usize c = 0u; c < cw_val.numel(); ++c) {
            const Value& el = cells::at(cw_val, c);
            if (el.isNumeric() && !el.isComplex() && el.numel() >= 1u) {
                u.table_col_widths.push_back(keel::as<keel::f32>(keel::max(0.0, el.toScalar())));
            } else {
                u.table_col_widths.push_back(0.0f);
            }
        }
    } else if (cw_val.isNumeric() && !cw_val.isComplex() && !cw_val.isEmpty()) {
        keel::ArenaTemp sc = keel::get_scratch(mr);
        const keel::ArrayRef<keel::f64> dv = coerce::viewDouble(cw_val, sc);
        for (keel::usize c = 0u; c < dv.size(); ++c) {
            u.table_col_widths.push_back(keel::as<keel::f32>(keel::max(0.0, dv[c])));
        }
    }

    // ColumnEditable
    const Value ce_val = scene.hasProperty(cid, "ColumnEditable") ? scene.getProperty(cid, "ColumnEditable", mr) : Value();
    if (n_cols > 0u) {
        u.table_col_editable.resize(n_cols, 0u);
        if (ce_val.isLogical() && !ce_val.isEmpty()) {
            const keel::u8* lv = ce_val.logicalSpan().data();
            if (ce_val.numel() == 1u) {
                const keel::u8 flag = (lv[0u] != 0u) ? 1u : 0u;
                for (keel::usize c = 0u; c < n_cols; ++c) u.table_col_editable[c] = flag;
            } else {
                for (keel::usize c = 0u; c < keel::min(n_cols, ce_val.numel()); ++c) {
                    u.table_col_editable[c] = (lv[c] != 0u) ? 1u : 0u;
                }
            }
        }
    }
}

void projectImageProperties(
    const Engine& engine,
    const gfx::GraphicsScene& scene,
    gfx::NodeId cid,
    keel::Allocator* mr,
    WireUiNodeData& u
) {
    if (scene.hasProperty(cid, "ScaleMethod")) {
        const keel::String sm = propStr(scene, cid, "ScaleMethod", mr);
        if (eqNoCase(sm.as_ref(), "fill"))         u.image_scale_method = 1u;
        else if (eqNoCase(sm.as_ref(), "stretch")) u.image_scale_method = 2u;
        else if (eqNoCase(sm.as_ref(), "none"))    u.image_scale_method = 3u;
        else                                       u.image_scale_method = 0u;
    }

    if (!scene.hasProperty(cid, "ImageSource")) return;
    const Value src = scene.getProperty(cid, "ImageSource", mr);
    if (src.isEmpty()) return;

    if (src.isText()) {
        const keel::String raw_path = src.toString();
        if (raw_path.empty()) return;
        const auto resolved = engine.resolvePath(raw_path.as_ref());
        auto bytes_res = keel::fs_read_file(resolved.path.as_ref(), mr);
        if (bytes_res.is_err()) return;
        auto img_res = keel::imagefile::decode_image_rgba8(bytes_res.value().as_ref(), {}, mr);
        if (img_res.is_err() || img_res.value().empty()) return;
        const keel::imagefile::Image& img = img_res.value();
        const keel::usize npx = keel::as<keel::usize>(img.width) * keel::as<keel::usize>(img.height);
        if (img.pixels.size() < npx * 4u) return;
        u.image_width = img.width;
        u.image_height = img.height;
        u.image_abgr_pixels.resize(npx);
        const keel::u8* p = img.pixels.data();
        for (keel::usize i = 0u; i < npx; ++i) {
            const keel::u32 r = p[i * 4u + 0u];
            const keel::u32 g = p[i * 4u + 1u];
            const keel::u32 b = p[i * 4u + 2u];
            const keel::u32 a = p[i * 4u + 3u];
            u.image_abgr_pixels[i] = (a << 24u) | (b << 16u) | (g << 8u) | r;
        }
        return;
    }

    if (src.isNumeric() && !src.isComplex() && src.dims().ndim() == 3 && src.dims().pages() >= 3u) {
        const keel::usize h = src.dims().rows();
        const keel::usize w = src.dims().cols();
        if (h == 0u || w == 0u || h > 4096u || w > 4096u) return;
        keel::ArenaTemp sc = keel::get_scratch(mr);
        const keel::ArrayRef<keel::f64> dv = coerce::viewDouble(src, sc);
        const keel::usize plane = h * w;
        const bool is_byte_scale = (src.type() == ValueType::UINT8);
        u.image_width = keel::as<keel::u32>(w);
        u.image_height = keel::as<keel::u32>(h);
        u.image_abgr_pixels.resize(plane);
        for (keel::usize r = 0u; r < h; ++r) {
            for (keel::usize c = 0u; c < w; ++c) {
                const keel::usize col_idx = r + c * h;
                const keel::f64 rf = dv[col_idx];
                const keel::f64 gf = dv[col_idx + plane];
                const keel::f64 bf = dv[col_idx + plane * 2u];
                const keel::u32 rb = is_byte_scale ? keel::as<keel::u32>(keel::clamp(rf, 0.0, 255.0)) : clampByte01(rf);
                const keel::u32 gb = is_byte_scale ? keel::as<keel::u32>(keel::clamp(gf, 0.0, 255.0)) : clampByte01(gf);
                const keel::u32 bb = is_byte_scale ? keel::as<keel::u32>(keel::clamp(bf, 0.0, 255.0)) : clampByte01(bf);
                u.image_abgr_pixels[r * w + c] = (255u << 24u) | (bb << 16u) | (gb << 8u) | rb;
            }
        }
    }
}

} // namespace

keel::u32 countUiContainerAxes(const gfx::GraphicsScene& scene, gfx::NodeId container_id) noexcept {
    keel::u32 count = 0u;
    const keel::ArrayRef<gfx::NodeId> ch = scene.childIds(container_id);
    for (keel::usize i = 0u; i < ch.size(); ++i) {
        const gfx::NodeId cid = ch[i];
        if (!scene.hasNode(cid)) continue;
        const gfx::ClassId cls = scene.classOf(cid);
        if (cls == gfx::ClassId::Axes || cls == gfx::ClassId::PolarAxes || cls == gfx::ClassId::HeatmapChart) {
            ++count;
        } else if (cls == gfx::ClassId::TiledChartLayout || canRecurseUiChildren(cls)) {
            count += countUiContainerAxes(scene, cid);
        }
    }
    return count;
}

void projectUiFigureSubtree(
    const Engine& engine,
    const gfx::GraphicsScene& scene,
    gfx::NodeId fig_id,
    const FigureViewRequest& req,
    keel::Allocator* mr,
    FigureViewResponse& resp
) {
    bool has_ui_content = gfx::isUiFigure(scene, fig_id);
    if (!has_ui_content) {
        const keel::ArrayRef<gfx::NodeId> fch = scene.childIds(fig_id);
        for (keel::usize i = 0u; i < fch.size(); ++i) {
            if (scene.hasNode(fch[i]) && gfx::isUiComponentClass(scene.classOf(fch[i]))) {
                has_ui_content = true;
                break;
            }
        }
    }

    const auto dialogs = m_ui::activeDialogsForFigure(engine, fig_id);
    if (!has_ui_content && dialogs.empty()) {
        resp.is_ui_figure = false;
        return;
    }
    resp.is_ui_figure = true;
    auto hasNonEmptyCb = [&](keel::StringRef prop) -> bool {
        if (!scene.hasProperty(fig_id, prop)) return false;
        const Value* pv = scene.peekExplicitProperty(fig_id, prop);
        if (pv != nullptr) return !pv->isEmpty();
        return !scene.getProperty(fig_id, prop, mr).isEmpty();
    };
    resp.has_window_mouse_callbacks =
        hasNonEmptyCb("WindowButtonDownFcn") ||
        hasNonEmptyCb("WindowButtonMotionFcn") ||
        hasNonEmptyCb("WindowButtonUpFcn");

    keel::Array<gfx::NodeId> checked_tree_nodes;

    auto walkContainer = [&](auto& self, gfx::NodeId parent_id) -> void {
        const keel::ArrayRef<gfx::NodeId> children = scene.childIds(parent_id);
        for (keel::usize i = 0u; i < children.size(); ++i) {
            const gfx::NodeId cid = children[i];
            if (!scene.hasNode(cid)) continue;
            const gfx::ClassId cls = scene.classOf(cid);
            keel::u8 ui_kind = 0u;
            if (!mapClassToUiKind(cls, ui_kind)) continue;

            // Project nested Axes inside UI containers into resp.axes (direct Figure children were already collected).
            if ((cls == gfx::ClassId::Axes || cls == gfx::ClassId::PolarAxes || cls == gfx::ClassId::HeatmapChart) &&
                parent_id != fig_id) {
                WireAxesData ax;
                if (cls == gfx::ClassId::HeatmapChart) {
                    projectHeatmapAxes(scene, cid, fig_id, mr, ax);
                } else {
                    projectStandardAxes(scene, cid, fig_id, req, mr, ax);
                }
                resp.axes.push_back(keel::move(ax));
            }

            WireUiNodeData u;
            u.node_id = cid;
            u.parent_id = parent_id;
            u.kind = ui_kind;
            const bool is_axes_slot =
                (cls == gfx::ClassId::Axes || cls == gfx::ClassId::PolarAxes || cls == gfx::ClassId::HeatmapChart);
            u.visible = is_axes_slot ||
                        !scene.hasProperty(cid, "Visible") ||
                        !eqNoCase(propStr(scene, cid, "Visible", mr).as_ref(), "off");
            u.enabled = !scene.hasProperty(cid, "Enable") ||
                        !eqNoCase(propStr(scene, cid, "Enable", mr).as_ref(), "off");
            u.editable = !scene.hasProperty(cid, "Editable") ||
                         !eqNoCase(propStr(scene, cid, "Editable", mr).as_ref(), "off");
            u.scrollable = scene.hasProperty(cid, "Scrollable") &&
                           eqNoCase(propStr(scene, cid, "Scrollable", mr).as_ref(), "on");
            u.multiselect = scene.hasProperty(cid, "Multiselect") &&
                            eqNoCase(propStr(scene, cid, "Multiselect", mr).as_ref(), "on");
            u.word_wrap = scene.hasProperty(cid, "WordWrap") &&
                          eqNoCase(propStr(scene, cid, "WordWrap", mr).as_ref(), "on");
            u.separator_before = scene.hasProperty(cid, "Separator") &&
                                 eqNoCase(propStr(scene, cid, "Separator", mr).as_ref(), "on");

            if (scene.hasProperty(cid, "FontSize")) {
                const keel::f64 fs = propScalar(scene, cid, "FontSize", mr, 12.0);
                if (keel::is_finite(fs) && fs > 0.0) u.font_size = keel::as<keel::f32>(fs);
            }
            if (scene.hasProperty(cid, "FontWeight")) {
                u.font_bold = eqNoCase(propStr(scene, cid, "FontWeight", mr).as_ref(), "bold");
            }
            if (scene.hasProperty(cid, "FontAngle")) {
                u.font_italic = eqNoCase(propStr(scene, cid, "FontAngle", mr).as_ref(), "italic");
            }
            if (scene.hasProperty(cid, "FontName")) {
                const keel::String fn = propStr(scene, cid, "FontName", mr);
                const keel::StringRef fnr = fn.as_ref();
                u.font_monospace =
                    fnr.contains_ignore_ascii_case("mono") ||
                    fnr.contains_ignore_ascii_case("consolas") ||
                    fnr.contains_ignore_ascii_case("courier") ||
                    fnr.contains_ignore_ascii_case("menlo") ||
                    fnr.contains_ignore_ascii_case("fira");
            }

            if (cls == gfx::ClassId::UiLamp && scene.hasProperty(cid, "Color")) {
                u.has_bg_color = extractWireRgb(scene.getProperty(cid, "Color", mr), u.bg_color);
            } else if (cls != gfx::ClassId::UiTable && scene.hasProperty(cid, "BackgroundColor")) {
                const Value* explicit_bg = scene.peekExplicitProperty(cid, "BackgroundColor");
                if (explicit_bg != nullptr) {
                    u.has_bg_color = extractWireRgb(*explicit_bg, u.bg_color);
                }
            }

            if (scene.hasProperty(cid, "FontColor")) {
                const Value* explicit_fg = scene.peekExplicitProperty(cid, "FontColor");
                if (explicit_fg != nullptr || cls == gfx::ClassId::UiHyperlink) {
                    u.has_fg_color = extractWireRgb(scene.getProperty(cid, "FontColor", mr), u.fg_color);
                }
            } else if (scene.hasProperty(cid, "ForegroundColor")) {
                const Value* explicit_fg = scene.peekExplicitProperty(cid, "ForegroundColor");
                if (explicit_fg != nullptr) {
                    u.has_fg_color = extractWireRgb(*explicit_fg, u.fg_color);
                }
            }

            if (scene.hasProperty(cid, "HorizontalAlignment")) {
                const keel::String ha = propStr(scene, cid, "HorizontalAlignment", mr);
                if (eqNoCase(ha.as_ref(), "center"))     u.halign = 1u;
                else if (eqNoCase(ha.as_ref(), "right")) u.halign = 2u;
                else                                     u.halign = 0u;
            }
            if (scene.hasProperty(cid, "VerticalAlignment")) {
                const keel::String va = propStr(scene, cid, "VerticalAlignment", mr);
                if (eqNoCase(va.as_ref(), "top"))         u.valign = 0u;
                else if (eqNoCase(va.as_ref(), "bottom")) u.valign = 2u;
                else                                      u.valign = 1u;
            }
            if (scene.hasProperty(cid, "Orientation")) {
                u.orientation = eqNoCase(propStr(scene, cid, "Orientation", mr).as_ref(), "vertical") ? 1u : 0u;
            }
            if (scene.hasProperty(cid, "Tooltip")) {
                u.tooltip = propStr(scene, cid, "Tooltip", mr);
            }
            if (scene.hasProperty(cid, "ContextMenu")) {
                const keel::i32 cm_id = graphicsHandleIdOf(scene.getProperty(cid, "ContextMenu", mr));
                if (cm_id > 0 && scene.hasNode(cm_id)) u.context_menu_id = cm_id;
            }

            // Position & GridLayoutOptions span
            u.normalized_units = scene.hasProperty(cid, "Units") &&
                                 eqNoCase(propStr(scene, cid, "Units", mr).as_ref(), "normalized");
            if (scene.hasProperty(cid, "Position")) {
                const Value pv = scene.getProperty(cid, "Position", mr);
                if (pv.isNumeric() && pv.numel() >= 4u) {
                    keel::ArenaTemp sc = keel::get_scratch(mr);
                    const keel::ArrayRef<keel::f64> dv = coerce::viewDouble(pv, sc);
                    if (u.normalized_units) {
                        u.pos_left = keel::as<keel::f32>(dv[0u]);
                        u.pos_bottom = keel::as<keel::f32>(dv[1u]);
                        u.pos_width = keel::as<keel::f32>(dv[2u]);
                        u.pos_height = keel::as<keel::f32>(dv[3u]);
                    } else {
                        u.pos_left = keel::as<keel::f32>(dv[0u] - 1.0);
                        u.pos_bottom = keel::as<keel::f32>(dv[1u] - 1.0);
                        u.pos_width = keel::as<keel::f32>(dv[2u]);
                        u.pos_height = keel::as<keel::f32>(dv[3u]);
                    }
                }
            }
            gfx::getUiGridChildSpan(scene, cid, u.grid_row_start, u.grid_row_end, u.grid_col_start, u.grid_col_end);

            // Container-specific properties
            if (cls == gfx::ClassId::UiGridLayout) {
                keel::Array<gfx::UiTrackSpec> rspecs;
                keel::Array<gfx::UiTrackSpec> cspecs;
                gfx::parseUiTrackSpecs(scene.getProperty(cid, "RowHeight", mr), 2u, rspecs);
                gfx::parseUiTrackSpecs(scene.getProperty(cid, "ColumnWidth", mr), 2u, cspecs);
                u.row_tracks.reserve(rspecs.size());
                for (keel::usize k = 0u; k < rspecs.size(); ++k) {
                    u.row_tracks.push_back(WireUiTrackSpec{keel::to_underlying(rspecs[k].kind), keel::as<keel::f32>(rspecs[k].value)});
                }
                u.col_tracks.reserve(cspecs.size());
                for (keel::usize k = 0u; k < cspecs.size(); ++k) {
                    u.col_tracks.push_back(WireUiTrackSpec{keel::to_underlying(cspecs[k].kind), keel::as<keel::f32>(cspecs[k].value)});
                }
                u.row_spacing = keel::as<keel::f32>(propScalar(scene, cid, "RowSpacing", mr, 10.0));
                u.col_spacing = keel::as<keel::f32>(propScalar(scene, cid, "ColumnSpacing", mr, 10.0));
                const Value pad = scene.getProperty(cid, "Padding", mr);
                if (pad.isNumeric() && pad.numel() >= 4u) {
                    keel::ArenaTemp sc = keel::get_scratch(mr);
                    const keel::ArrayRef<keel::f64> pv = coerce::viewDouble(pad, sc);
                    u.pad_left = keel::as<keel::f32>(pv[0u]);
                    u.pad_bottom = keel::as<keel::f32>(pv[1u]);
                    u.pad_right = keel::as<keel::f32>(pv[2u]);
                    u.pad_top = keel::as<keel::f32>(pv[3u]);
                }
            } else if (cls == gfx::ClassId::UiPanel || cls == gfx::ClassId::UiButtonGroup) {
                u.title = propStr(scene, cid, "Title", mr);
                u.border_on = !scene.hasProperty(cid, "BorderType") ||
                              !eqNoCase(propStr(scene, cid, "BorderType", mr).as_ref(), "none");
                if (scene.hasProperty(cid, "TitlePosition")) {
                    const keel::String tp = propStr(scene, cid, "TitlePosition", mr);
                    if (tp.as_ref().starts_with_ignore_ascii_case("center"))     u.title_position = 1u;
                    else if (tp.as_ref().starts_with_ignore_ascii_case("right")) u.title_position = 2u;
                    else                                                         u.title_position = 0u;
                }
                if (cls == gfx::ClassId::UiButtonGroup && scene.hasProperty(cid, "SelectedObject")) {
                    u.selected_node_id = graphicsHandleIdOf(scene.getProperty(cid, "SelectedObject", mr));
                }
            } else if (cls == gfx::ClassId::UiTabGroup) {
                if (scene.hasProperty(cid, "SelectedTab")) {
                    u.selected_node_id = graphicsHandleIdOf(scene.getProperty(cid, "SelectedTab", mr));
                }
            } else if (cls == gfx::ClassId::UiTab) {
                u.title = propStr(scene, cid, "Title", mr);
            }

            // Control-specific properties
            if (scene.hasProperty(cid, "Text")) {
                u.text = propStr(scene, cid, "Text", mr);
            }
            if (scene.hasProperty(cid, "Placeholder")) {
                u.placeholder = propStr(scene, cid, "Placeholder", mr);
            }
            if (scene.hasProperty(cid, "URL")) {
                u.url = propStr(scene, cid, "URL", mr);
            }
            if (scene.hasProperty(cid, "Accelerator")) {
                u.accelerator = propStr(scene, cid, "Accelerator", mr);
            }
            if (scene.hasProperty(cid, "ValueDisplayFormat")) {
                u.value_format = propStr(scene, cid, "ValueDisplayFormat", mr);
            }
            if (cls == gfx::ClassId::UiHtml && scene.hasProperty(cid, "HTMLSource")) {
                const keel::String raw_html = propStr(scene, cid, "HTMLSource", mr);
                u.text = raw_html.clone();
                u.html_source = m_ui::resolveUiHtmlSource(engine, raw_html.as_ref());
                if (scene.hasProperty(cid, "Data")) {
                    const Value hdata = scene.getProperty(cid, "Data", mr);
                    if (!hdata.isEmpty()) {
                        u.html_data_json = m_ui::encodeUiHtmlJson(hdata, mr);
                    }
                }
                const auto pending = m_ui::pendingHtmlEventsForNode(engine, cid, 0u);
                u.html_events.reserve(pending.size());
                for (keel::usize k = 0u; k < pending.size(); ++k) {
                    WireUiHtmlEvent he;
                    he.seq = pending[k].seq;
                    he.name = pending[k].name.clone();
                    he.data_json = pending[k].dataJson.clone();
                    u.html_events.push_back(keel::move(he));
                }
            }

            if (scene.hasProperty(cid, "Limits")) {
                const Value lim = scene.getProperty(cid, "Limits", mr);
                if (lim.isNumeric() && lim.numel() >= 2u) {
                    keel::ArenaTemp sc = keel::get_scratch(mr);
                    const keel::ArrayRef<keel::f64> lv = coerce::viewDouble(lim, sc);
                    u.min_val = lv[0u];
                    u.max_val = lv[1u];
                }
            }
            if (scene.hasProperty(cid, "Step")) {
                u.step_val = propScalar(scene, cid, "Step", mr, 1.0);
            }

            if (cls == gfx::ClassId::UiStateButton || cls == gfx::ClassId::UiToggleButton ||
                cls == gfx::ClassId::UiCheckBox || cls == gfx::ClassId::UiRadioButton) {
                const Value v = scene.getProperty(cid, "Value", mr);
                if (v.isLogical() && !v.isEmpty()) u.bool_val = (v.logicalSpan().data()[0u] != 0u);
                else if (v.isNumeric() && !v.isEmpty()) u.bool_val = (v.toScalar() != 0.0);
            } else if (cls == gfx::ClassId::UiToggleTool) {
                u.bool_val = eqNoCase(propStr(scene, cid, "State", mr).as_ref(), "on");
            } else if (cls == gfx::ClassId::UiSlider || cls == gfx::ClassId::UiSpinner ||
                       cls == gfx::ClassId::UiNumericEditField) {
                u.scalar_val = propScalar(scene, cid, "Value", mr, 0.0);
            } else if (cls == gfx::ClassId::UiRangeSlider) {
                const Value rv = scene.getProperty(cid, "Value", mr);
                if (rv.isNumeric() && rv.numel() >= 2u) {
                    keel::ArenaTemp sc = keel::get_scratch(mr);
                    const keel::ArrayRef<keel::f64> dv = coerce::viewDouble(rv, sc);
                    u.scalar_val = dv[0u];
                    u.scalar_val2 = dv[1u];
                }
            } else if (cls == gfx::ClassId::UiEditField || cls == gfx::ClassId::UiTextArea) {
                u.text = propStr(scene, cid, "Value", mr);
            } else if (cls == gfx::ClassId::UiDropDown || cls == gfx::ClassId::UiListBox ||
                       cls == gfx::ClassId::UiSwitch || cls == gfx::ClassId::UiToggleSwitch ||
                       cls == gfx::ClassId::UiRockerSwitch) {
                u.items = extractStringList(scene.getProperty(cid, "Items", mr));
                u.selected_index1 = 1;
                if (scene.hasProperty(cid, "ValueIndex")) {
                    const Value vi = scene.getProperty(cid, "ValueIndex", mr);
                    if (vi.isNumeric() && !vi.isEmpty()) {
                        keel::ArenaTemp sc = keel::get_scratch(mr);
                        const keel::ArrayRef<keel::f64> viv = coerce::viewDouble(vi, sc);
                        u.selected_index1 = keel::as<keel::i32>(keel::round_i64(viv[0u]));
                        for (keel::usize k = 0u; k < viv.size(); ++k) {
                            u.selected_indices1.push_back(keel::as<keel::i32>(keel::round_i64(viv[k])));
                        }
                    } else {
                        u.selected_index1 = 0;
                    }
                } else {
                    const keel::String cur_val = propStr(scene, cid, "Value", mr);
                    const Value items_data = scene.getProperty(cid, "ItemsData", mr);
                    for (keel::usize k = 0u; k < u.items.size(); ++k) {
                        keel::String cand = u.items[k].clone();
                        if (!items_data.isEmpty() && k < items_data.numel()) {
                            if (items_data.isCell()) cand = safeValueToString(cells::at(items_data, k));
                            else if (items_data.isNumeric()) {
                                keel::ArenaTemp sc = keel::get_scratch(mr);
                                cand = keel::format("{}", coerce::viewDouble(items_data, sc)[k]);
                            }
                        }
                        if (cand == cur_val) {
                            u.selected_index1 = keel::as<keel::i32>(k) + 1;
                            break;
                        }
                    }
                }
            } else if (cls == gfx::ClassId::UiTable) {
                projectTableProperties(scene, cid, mr, u);
            } else if (cls == gfx::ClassId::UiTree || cls == gfx::ClassId::UiCheckBoxTree) {
                const Value sel = scene.getProperty(cid, "SelectedNodes", mr);
                if (sel.isObject() && objects::count(sel) >= 1u) {
                    keel::i32 hid = -1;
                    bool in_sc = false;
                    if (graphicsHandleAt(sel, 0u, hid, in_sc) && in_sc) {
                        u.selected_node_id = hid;
                    }
                }
                if (cls == gfx::ClassId::UiCheckBoxTree) {
                    const Value chk = scene.getProperty(cid, "CheckedNodes", mr);
                    if (chk.isObject()) {
                        for (keel::usize k = 0u; k < objects::count(chk); ++k) {
                            keel::i32 hid = -1;
                            bool in_sc = false;
                            if (graphicsHandleAt(chk, k, hid, in_sc) && in_sc && hid > 0) {
                                checked_tree_nodes.push_back(hid);
                            }
                        }
                    }
                }
            } else if (cls == gfx::ClassId::UiTreeNode) {
                u.expanded = gfx::isUiTreeNodeExpanded(scene, cid);
                for (keel::usize k = 0u; k < checked_tree_nodes.size(); ++k) {
                    if (checked_tree_nodes[k] == cid) {
                        u.checked = true;
                        break;
                    }
                }
            } else if (cls == gfx::ClassId::UiImage) {
                projectImageProperties(engine, scene, cid, mr, u);
            } else if (cls == gfx::ClassId::UiMenu) {
                u.checked = scene.hasProperty(cid, "Checked") &&
                            eqNoCase(propStr(scene, cid, "Checked", mr).as_ref(), "on");
            }

            resp.ui_nodes.push_back(keel::move(u));

            if (canRecurseUiChildren(cls)) {
                self(self, cid);
            }
        }
    };

    walkContainer(walkContainer, fig_id);

    // Project active modal dialogs (uialert, uiconfirm, uiprogressdlg)
    for (keel::usize i = 0u; i < dialogs.size(); ++i) {
        const m_ui::UiModalDialogState& sd = dialogs[i];
        if (sd.kind == m_ui::UiModalKind::Progress &&
            (sd.progressNodeId <= 0 || !scene.hasNode(sd.progressNodeId))) {
            continue;
        }
        WireUiDialogData wd;
        wd.dialog_id = sd.dialogId;
        wd.kind = keel::to_underlying(sd.kind);
        wd.title = sd.title.clone();
        wd.message = sd.message.clone();
        wd.icon = sd.icon.clone();
        wd.default_option = sd.defaultOption;
        wd.cancel_option = sd.cancelOption;
        wd.options.reserve(sd.options.size());
        for (keel::usize k = 0u; k < sd.options.size(); ++k) {
            wd.options.push_back(sd.options[k].clone());
        }
        if (sd.kind == m_ui::UiModalKind::Progress && scene.hasNode(sd.progressNodeId)) {
            wd.title = propStr(scene, sd.progressNodeId, "Title", mr);
            wd.message = propStr(scene, sd.progressNodeId, "Message", mr);
            wd.progress_value = propScalar(scene, sd.progressNodeId, "Value", mr, 0.0);
            wd.indeterminate = eqNoCase(propStr(scene, sd.progressNodeId, "Indeterminate", mr).as_ref(), "on");
            wd.cancelable = eqNoCase(propStr(scene, sd.progressNodeId, "Cancelable", mr).as_ref(), "on");
            wd.cancel_text = propStr(scene, sd.progressNodeId, "CancelText", mr);
        }
        resp.ui_dialogs.push_back(keel::move(wd));
    }
}

} // namespace numkit::ide::worker_detail
