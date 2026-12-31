#include "workspace/var_service.hpp"
#include "workspace/datafile/datafile_inspector.hpp"

#include "format/value_format.hpp"

#include <keel/algo.h>
#include <keel/format.h>
#include <keel/fs.h>
#include <keel/math.h>
#include <keel/memory.h>
#include <keel/array.h>
#include <numkit/m_lang/lexer.hpp>
#include <numkit/m_lang/parser.hpp>
#ifndef NUMKIT_IDE_WORKER_WITH_NK_LANG
#define NUMKIT_IDE_WORKER_WITH_NK_LANG 1
#endif
#if NUMKIT_IDE_WORKER_WITH_NK_LANG
#include <numkit/nk_lang/native_module.hpp>
#include <numkit/nk_lang/resolver.hpp>
#include <numkit/nk_lang/runtime.hpp>
#endif
#include <numkit/value/error.hpp>
#include <numkit/value/sparse_ops.hpp>
#include <numkit/value/table_payload.hpp>
#include <numkit/value/subscripts.hpp>
#include <numkit/value/cell_ops.hpp>
#include <numkit/value/string_ops.hpp>

#include <keel/exception.h>

namespace numkit::ide {


void populateVarTileFromValue(
    const Value& val_ref,
    const VarTileRequest& treq,
    VarTileResponse& resp
) {
    const Value* val = &val_ref;
    resp = VarTileResponse{};

    if (const TablePayload* tp = tablePayloadConst(*val)) {
        const keel::usize time_off = (tp->isTimetable && !tp->rowTimes.isEmpty()) ? 1u : 0u;
        const keel::usize total_rows = tp->nrows;
        const keel::usize total_cols = time_off + tp->width();

        resp.class_name = formatValueClassName(*val);
        resp.dtype = WireDType::Object;
        resp.dims.push_back(keel::as<keel::u64>(tp->nrows));
        resp.dims.push_back(keel::as<keel::u64>(tp->width()));
        resp.total_rows = keel::as<keel::u64>(total_rows);
        resp.total_cols = keel::as<keel::u64>(total_cols);
        resp.total_pages = 1u;
        resp.page = 0u;
        resp.row0 = treq.row0;
        resp.col0 = treq.col0;

        if (total_rows == 0u || total_cols == 0u ||
            treq.row0 >= resp.total_rows || treq.col0 >= resp.total_cols ||
            treq.rows == 0u || treq.cols == 0u) {
            return;
        }

        const keel::usize r0 = keel::as<keel::usize>(treq.row0);
        const keel::usize c0 = keel::as<keel::usize>(treq.col0);
        const keel::usize r1 = keel::min(total_rows, r0 + keel::as<keel::usize>(treq.rows));
        const keel::usize c1 = keel::min(total_cols, c0 + keel::as<keel::usize>(treq.cols));
        const keel::usize tr = r1 - r0;
        const keel::usize tc = c1 - c0;
        resp.tile_rows = keel::as<keel::u32>(tr);
        resp.tile_cols = keel::as<keel::u32>(tc);

        if (!tp->rowNames.empty()) {
            resp.row_labels.reserve(tr);
            for (keel::usize r = 0u; r < tr; ++r) {
                const keel::usize gr = r0 + r;
                if (gr < tp->rowNames.size()) {
                    resp.row_labels.push_back(tp->rowNames[gr].clone());
                } else {
                    resp.row_labels.push_back(keel::format("{}", gr + 1u));
                }
            }
        }

        resp.string_cells.reserve(tr * tc);
        resp.cell_flags.reserve(tr * tc);
        for (keel::usize c = 0u; c < tc; ++c) {
            const keel::usize gc = c0 + c;
            const bool is_time = (time_off > 0u && gc == 0u);
            const Value& col = is_time ? tp->rowTimes : tp->cols[gc - time_off];
            for (keel::usize r = 0u; r < tr; ++r) {
                keel::String cell_text;
                keel::u8 cell_flag = 0u;
                formatTableTileCell(col, r0 + r, is_time, cell_text, cell_flag);
                resp.string_cells.push_back(keel::move(cell_text));
                resp.cell_flags.push_back(cell_flag);
            }
        }

        return;
    }

    const Dims& d = val->dims();
    const SliceLayout lay = computeSliceLayout(d, treq.slice, treq.page);
    const keel::usize total_rows = lay.total_rows;
    const keel::usize total_cols = lay.total_cols;

    resp.class_name = formatValueClassName(*val);
    resp.dtype = toWireDType(val->type());
    for (keel::i32 i = 0; i < d.ndim(); ++i) {
        resp.dims.push_back(keel::as<keel::u64>(d.dim(i)));
    }
    resp.total_rows = keel::as<keel::u64>(total_rows);
    resp.total_cols = keel::as<keel::u64>(total_cols);
    resp.total_pages = keel::max<keel::u64>(1u, lay.total_slices);
    resp.page = lay.linear_page;
    resp.row0 = treq.row0;
    resp.col0 = treq.col0;

    if (total_rows == 0u || total_cols == 0u ||
        treq.row0 >= resp.total_rows || treq.col0 >= resp.total_cols ||
        treq.rows == 0u || treq.cols == 0u) {
        return;
    }

    const keel::usize r0 = keel::as<keel::usize>(treq.row0);
    const keel::usize c0 = keel::as<keel::usize>(treq.col0);
    const keel::usize r1 = keel::min(total_rows, r0 + keel::as<keel::usize>(treq.rows));
    const keel::usize c1 = keel::min(total_cols, c0 + keel::as<keel::usize>(treq.cols));
    const keel::usize tr = r1 - r0;
    const keel::usize tc = c1 - c0;
    resp.tile_rows = keel::as<keel::u32>(tr);
    resp.tile_cols = keel::as<keel::u32>(tc);

    const keel::usize base_off = lay.base_off;
    const keel::usize row_stride = lay.row_stride;
    const keel::usize col_stride = lay.col_stride;
    const keel::usize elem_bytes = wire_dtype_elem_bytes(resp.dtype);

    if (elem_bytes > 0u) {
        const keel::usize total_bytes = tr * tc * elem_bytes;
        resp.raw_bytes.resize(total_bytes);
        if (val->isSparse()) {
            keel::mem_zero(resp.raw_bytes.data(), total_bytes);
            if (const SparseData* sp = SparseValueAccess::constData(*val)) {
                const bool transposed = (lay.norm.row_dim == 1u && lay.norm.col_dim == 0u);
                auto scatterCsc = [&](const auto& mat, auto&& writeElem) {
                    const keel::usize col_begin = transposed ? r0 : c0;
                    const keel::usize col_count = transposed ? tr : tc;
                    const keel::usize row_begin = transposed ? c0 : r0;
                    const keel::usize row_end = row_begin + (transposed ? tc : tr);
                    const keel::usize col_limit = keel::min(mat.cols, col_begin + col_count);
                    if (mat.col_ptr.size() < mat.cols + 1u) return;
                    for (keel::usize mc = col_begin; mc < col_limit; ++mc) {
                        const keel::usize p0 = keel::as<keel::usize>(mat.col_ptr[mc]);
                        const keel::usize p1 = keel::min(keel::as<keel::usize>(mat.col_ptr[mc + 1u]), mat.row_idx.size());
                        keel::usize lo = p0;
                        keel::usize hi = p1;
                        while (lo < hi) {
                            const keel::usize mid = lo + (hi - lo) / 2u;
                            if (keel::as<keel::usize>(mat.row_idx[mid]) < row_begin) {
                                lo = mid + 1u;
                            } else {
                                hi = mid;
                            }
                        }
                        for (keel::usize p = lo; p < p1 && p < mat.values.size(); ++p) {
                            const keel::usize mr = keel::as<keel::usize>(mat.row_idx[p]);
                            if (mr >= row_end) break;
                            const keel::usize local_r = transposed ? (mc - r0) : (mr - r0);
                            const keel::usize local_c = transposed ? (mr - c0) : (mc - c0);
                            writeElem(local_c * tr + local_r, mat.values[p]);
                        }
                    }
                };
                if (sp->isLogical() && resp.dtype == WireDType::Logical) {
                    keel::u8* dst = resp.raw_bytes.data();
                    scatterCsc(sp->logicalMat(), [&](keel::usize out_idx, keel::u8 v) { dst[out_idx] = v ? 1u : 0u; });
                } else if (sp->isComplex() && resp.dtype == WireDType::Complex64) {
                    keel::c64* dst = reinterpret_cast<keel::c64*>(resp.raw_bytes.data());
                    scatterCsc(sp->complexMat(), [&](keel::usize out_idx, keel::c64 v) { dst[out_idx] = v; });
                } else if (sp->isSingle && resp.dtype == WireDType::Float32) {
                    keel::f32* dst = reinterpret_cast<keel::f32*>(resp.raw_bytes.data());
                    scatterCsc(sp->doubleMat(), [&](keel::usize out_idx, keel::f64 v) { dst[out_idx] = keel::as<keel::f32>(v); });
                } else if (resp.dtype == WireDType::Float64) {
                    keel::f64* dst = reinterpret_cast<keel::f64*>(resp.raw_bytes.data());
                    scatterCsc(sp->doubleMat(), [&](keel::usize out_idx, keel::f64 v) { dst[out_idx] = v; });
                }
            }
        } else if (val->type() == ValueType::COMPLEX_SINGLE) {
            const keel::c32* src = val->data<keel::c32>();
            keel::c64* dst = reinterpret_cast<keel::c64*>(resp.raw_bytes.data());
            if (src) {
                for (keel::usize c = 0u; c < tc; ++c) {
                    const keel::usize col_off = base_off + (c0 + c) * col_stride + r0 * row_stride;
                    for (keel::usize r = 0u; r < tr; ++r) {
                        const keel::c32 z = src[col_off + r * row_stride];
                        dst[c * tr + r] = keel::c64(keel::as<keel::f64>(z.real()),
                                                    keel::as<keel::f64>(z.imag()));
                    }
                }
            } else {
                keel::mem_zero(resp.raw_bytes.data(), total_bytes);
            }
        } else if (const void* raw = val->rawData()) {
            const keel::u8* src_bytes = static_cast<const keel::u8*>(raw);
            keel::u8* dst_bytes = resp.raw_bytes.data();
            if (row_stride == 1u) {
                for (keel::usize c = 0u; c < tc; ++c) {
                    const keel::usize src_elem_off = base_off + (c0 + c) * col_stride + r0;
                    keel::mem_copy(
                        dst_bytes + (c * tr) * elem_bytes,
                        src_bytes + src_elem_off * elem_bytes,
                        tr * elem_bytes
                    );
                }
            } else {
                for (keel::usize c = 0u; c < tc; ++c) {
                    const keel::usize col_off = base_off + (c0 + c) * col_stride + r0 * row_stride;
                    for (keel::usize r = 0u; r < tr; ++r) {
                        const keel::usize src_elem_off = col_off + r * row_stride;
                        keel::mem_copy(
                            dst_bytes + (c * tr + r) * elem_bytes,
                            src_bytes + src_elem_off * elem_bytes,
                            elem_bytes
                        );
                    }
                }
            }
        } else {
            keel::mem_zero(resp.raw_bytes.data(), total_bytes);
        }
    } else {
        const keel::Array<keel::String> struct_fields = val->isStruct()
            ? structs::fieldNamesInOrder(*val)
            : keel::Array<keel::String>{};
        resp.string_cells.reserve(tr * tc);
        for (keel::usize c = 0u; c < tc; ++c) {
            const keel::usize col_off = base_off + (c0 + c) * col_stride + r0 * row_stride;
            for (keel::usize r = 0u; r < tr; ++r) {
                const keel::usize idx = col_off + r * row_stride;
                if (val->isString()) {
                    resp.string_cells.push_back(
                        strings::isMissing(*val, idx) ? keel::String::from("<missing>") : strings::elem(*val, idx)
                    );
                } else if (val->isCell()) {
                    resp.string_cells.push_back(buildValuePreview(cells::at(*val, idx)));
                } else if (val->isStruct()) {
                    resp.string_cells.push_back(formatStructElemSummary(*val, idx, struct_fields.as_ref()));
                } else if (val->isObject()) {
                    keel::String disp = formatObjectElemDisplay(*val, idx);
                    resp.string_cells.push_back(disp.empty() ? buildValuePreview(*val) : keel::move(disp));
                } else {
                    resp.string_cells.push_back(buildValuePreview(*val));
                }
            }
        }
    }

}

void handleGetVarTile(
    Engine& engine,
    const DebugSession::Snapshot* debug_snap,
    DataFileInspector& datafile_inspector,
    const keel::ipc::Frame& req,
    keel::ipc::IpcChannel& channel
) {
    auto dec = decode_var_tile_req(req.bytes());
    if (dec.is_err()) {
        sendError(req.request_id, keel::as<keel::i32>(dec.error().code), "Malformed GetVarTileReq", channel);
        return;
    }
    const VarTileRequest& treq = dec.value();
    if (treq.root.isDataFile()) {
        datafile_inspector.handleGetVarTile(engine, treq, req.request_id, channel);
        return;
    }
    keel::Array<Value> owners;
    keel::String err;
    const Value* val = resolveValuePath(engine, debug_snap, treq.root.target.as_ref(), treq.path.as_ref(), owners, err);
    if (!val) {
        sendError(req.request_id, keel::as<keel::i32>(keel::ErrorCode::NotFound), err.as_ref(), channel);
        return;
    }
    VarTileResponse resp;
    populateVarTileFromValue(*val, treq, resp);
    auto f = encode_var_tile_resp(req.request_id, resp);
    if (f.is_ok()) {
        keel::discard(channel.send(f.value()));
    }
}

void populateInspectPathFromValue(
    const Value& val_ref,
    keel::StringRef self_name,
    const InspectPathRequest& ireq,
    InspectPathResponse& resp
) {
    const Value* val = &val_ref;
    resp = InspectPathResponse{};
    resp.self_meta = buildVarEntry(self_name, *val, VarStatsScope::None);

    const Dims& d = val->dims();
    if (val->isStruct()) {
        const keel::Array<keel::String> order = structs::fieldNamesInOrder(*val);
        resp.fields.reserve(order.size());
        for (keel::usize f = 0u; f < order.size(); ++f) {
            resp.fields.push_back(order[f].clone());
        }
        const bool is_arr = structs::isArray(*val);
        const keel::usize n_elems = val->numel();
        if (!is_arr && n_elems == 1u) {
            resp.node_kind = InspectNodeKind::StructScalar;
            const auto& fmap = structs::fields(*val);
            resp.children.reserve(order.size());
            const bool allow_struct_stats =
                (ireq.stats_target == InspectStatsTarget::StructOnly ||
                 ireq.stats_target == InspectStatsTarget::StructAndCell) &&
                (ireq.stats_scope != VarStatsScope::None);
            keel::usize stats_budget = kInspectChildrenStatsBudget;
            for (keel::usize f = 0u; f < order.size(); ++f) {
                if (const Value* fv = fmap.get(order[f].as_ref())) {
                    const keel::usize n = fv->numel();
                    const bool want_stats =
                        allow_struct_stats && (n > 0u && n <= kInlineStatsMaxNumel && n <= stats_budget);
                    if (want_stats) {
                        stats_budget -= n;
                    }
                    resp.children.push_back(buildVarEntry(
                        order[f].as_ref(),
                        *fv,
                        want_stats ? ireq.stats_scope : VarStatsScope::None
                    ));
                } else {
                    WorkspaceVarEntry empty_entry;
                    empty_entry.name = order[f].clone();
                    empty_entry.can_drill = false;
                    resp.children.push_back(keel::move(empty_entry));
                }
            }
        } else {
            resp.node_kind = InspectNodeKind::StructArray;
            const keel::usize n_fields = order.size();
            const keel::usize max_elems = (n_fields > 0u) ? (kMaxInspectStructArrayCells / n_fields) : n_elems;
            const keel::usize emit_elems = keel::min(n_elems, max_elems);
            resp.truncated = emit_elems < n_elems;
            resp.children.reserve(emit_elems * n_fields);
            for (keel::usize e = 0u; e < emit_elems; ++e) {
                const auto& fmap = is_arr ? structs::arrayElem(*val, e) : structs::fields(*val);
                for (keel::usize f = 0u; f < n_fields; ++f) {
                    if (const Value* fv = fmap.get(order[f].as_ref())) {
                        resp.children.push_back(buildVarEntry(order[f].as_ref(), *fv, VarStatsScope::None));
                    } else {
                        WorkspaceVarEntry empty_entry;
                        empty_entry.name = order[f].clone();
                        empty_entry.can_drill = false;
                        resp.children.push_back(keel::move(empty_entry));
                    }
                }
            }
        }
    } else if (val->isCell()) {
        resp.node_kind = InspectNodeKind::CellArray;
        const keel::usize rows = d.rows();
        const keel::usize cols = d.cols();
        const keel::usize rc = rows * cols;
        const keel::usize total_pages = (rc > 0u) ? keel::max<keel::usize>(1u, val->numel() / rc) : 1u;
        const keel::u64 page = (ireq.page < keel::as<keel::u64>(total_pages))
            ? ireq.page
            : keel::as<keel::u64>(total_pages - 1u);
        resp.page = page;
        resp.total_pages = keel::as<keel::u64>(total_pages);

        const keel::usize page_off = keel::as<keel::usize>(page) * rc;
        const keel::usize avail = (page_off < val->numel()) ? keel::min(rc, val->numel() - page_off) : 0u;
        const keel::usize emit = keel::min(avail, kMaxInspectCellArrayCells);
        resp.truncated = emit < avail;
        resp.children.reserve(emit);
        const bool allow_cell_stats =
            (ireq.stats_target == InspectStatsTarget::StructAndCell) &&
            (ireq.stats_scope != VarStatsScope::None);
        keel::usize stats_budget = kInspectChildrenStatsBudget;
        for (keel::usize i = 0u; i < emit; ++i) {
            const keel::usize r = (rows > 0u) ? (i % rows) : 0u;
            const keel::usize c = (rows > 0u) ? (i / rows) : 0u;
            const keel::String lbl = keel::format("{{{},{}}}", r + 1u, c + 1u);
            const Value& elem = cells::at(*val, page_off + i);
            const keel::usize n = elem.numel();
            const bool want_stats =
                allow_cell_stats && (n > 0u && n <= kInlineStatsMaxNumel && n <= stats_budget);
            if (want_stats) {
                stats_budget -= n;
            }
            WorkspaceVarEntry built = buildVarEntry(
                lbl.as_ref(),
                elem,
                want_stats ? ireq.stats_scope : VarStatsScope::None
            );
            built.step_kind = StepKind::CellElem;
            resp.children.push_back(keel::move(built));
        }
    } else if (const TablePayload* tp = tablePayloadConst(*val)) {
        resp.node_kind = InspectNodeKind::Table;
        resp.is_timetable = tp->isTimetable;
        resp.has_row_names = !tp->rowNames.empty();

        const bool has_time_col = tp->isTimetable && !tp->rowTimes.isEmpty();
        const keel::usize col_count = (has_time_col ? 1u : 0u) + tp->width();
        resp.fields.reserve(col_count);
        resp.table_columns.reserve(col_count);
        resp.children.reserve(col_count);

        const bool allow_col_stats =
            (ireq.stats_target == InspectStatsTarget::TableOnly) &&
            (ireq.stats_scope != VarStatsScope::None);
        keel::usize stats_budget = kInspectChildrenStatsBudget;

        auto pushTableCol = [&](keel::StringRef col_name,
                                const Value& col_val,
                                keel::StringRef units,
                                keel::StringRef desc,
                                bool is_time) {
            resp.fields.push_back(keel::String::from(col_name));

            TableColumnMeta tc;
            tc.name = keel::String::from(col_name);
            const ValueType cvt = col_val.type();
            tc.class_name = formatValueClassName(col_val);
            tc.units = keel::String::from(units);
            tc.description = keel::String::from(desc);
            tc.dtype = toWireDType(cvt);
            const keel::u64 nc = keel::as<keel::u64>(col_val.dims().cols());
            tc.sub_cols = (nc > 0u) ? nc : 1u;
            tc.is_time_col = is_time;
            tc.is_numeric = col_val.isNumeric() && (tc.sub_cols == 1u);
            tc.is_cell = col_val.isCell();
            tc.is_editable = !is_time &&
                             (tc.sub_cols == 1u) &&
                             !col_val.isSparse() &&
                             (col_val.isNumeric() || col_val.isLogical() || col_val.isString() ||
                              col_val.isCell() || (col_val.isChar() && col_val.dims().cols() == 1u));
            resp.table_columns.push_back(keel::move(tc));

            const keel::usize n = col_val.numel();
            const bool want_stats =
                allow_col_stats && (n > 0u && n <= kInlineStatsMaxNumel && n <= stats_budget);
            if (want_stats) {
                stats_budget -= n;
            }
            resp.children.push_back(buildVarEntry(
                col_name,
                col_val,
                want_stats ? ireq.stats_scope : VarStatsScope::None
            ));
        };

        if (has_time_col) {
            const keel::StringRef tname = tp->rowTimesName.empty()
                ? keel::StringRef("Time")
                : tp->rowTimesName.as_ref();
            pushTableCol(tname, tp->rowTimes, {}, {}, true);
        }
        for (keel::usize j = 0u; j < tp->width(); ++j) {
            const keel::StringRef units = (j < tp->varUnits.size()) ? tp->varUnits[j].as_ref() : keel::StringRef{};
            const keel::StringRef desc = (j < tp->varDescriptions.size()) ? tp->varDescriptions[j].as_ref() : keel::StringRef{};
            pushTableCol(tp->varNames[j].as_ref(), tp->cols[j], units, desc, false);
        }
    } else {
        resp.node_kind = InspectNodeKind::MatrixOrScalar;
    }
}

void handleInspectPath(
    Engine& engine,
    const DebugSession::Snapshot* debug_snap,
    DataFileInspector& datafile_inspector,
    const keel::ipc::Frame& req,
    keel::ipc::IpcChannel& channel
) {
    auto dec = decode_inspect_path_req(req.bytes());
    if (dec.is_err()) {
        sendError(req.request_id, keel::as<keel::i32>(dec.error().code), "Malformed InspectPathReq", channel);
        return;
    }
    const InspectPathRequest& ireq = dec.value();
    if (ireq.root.isDataFile()) {
        datafile_inspector.handleInspectPath(engine, ireq, req.request_id, channel);
        return;
    }
    keel::Array<Value> owners;
    keel::String err;
    const Value* val = resolveValuePath(engine, debug_snap, ireq.root.target.as_ref(), ireq.path.as_ref(), owners, err);
    if (!val) {
        sendError(req.request_id, keel::as<keel::i32>(keel::ErrorCode::NotFound), err.as_ref(), channel);
        return;
    }

    InspectPathResponse resp;
    const keel::StringRef self_name = ireq.path.empty()
        ? ireq.root.target.as_ref()
        : ireq.path.back().field_name.as_ref();
    populateInspectPathFromValue(*val, self_name, ireq, resp);
    auto f = encode_inspect_path_resp(req.request_id, resp);
    if (f.is_ok()) {
        keel::discard(channel.send(f.value()));
    }
}

void handleComplete(
    Engine& engine,
    const DebugSession::Snapshot* debug_snap,
    const keel::ipc::Frame& req,
    keel::ipc::IpcChannel& channel
) {
    auto dec = decode_complete_req(req.bytes());
    if (dec.is_err()) {
        sendError(req.request_id, keel::as<keel::i32>(dec.error().code), "Malformed CompleteReq", channel);
        return;
    }
    const keel::StringRef prefix = dec.value().prefix.as_ref();
    keel::Array<keel::String> candidates;

    auto pushUnique = [&](keel::StringRef s) {
        if (!prefix.empty() && !s.starts_with(prefix)) return;
        for (keel::usize i = 0u; i < candidates.size(); ++i) {
            if (candidates[i] == s) return;
        }
        candidates.push_back(keel::String::from(s));
    };

    if (debug_snap) {
        for (keel::usize i = 0u; i < debug_snap->variables.size(); ++i) {
            pushUnique(debug_snap->variables[i].name.as_ref());
        }
    }

    const keel::Array<keel::String> vars = collectWorkspaceNames(engine);
    for (keel::usize i = 0u; i < vars.size(); ++i) {
        pushUnique(vars[i].as_ref());
    }
    for (const auto& entry : engine.shortNameIndex()) {
        pushUnique(entry.key.as_ref());
    }

    keel::sort(candidates.begin(), candidates.end());
    if (candidates.size() > 64u) {
        candidates.resize(64u);
    }

    CompleteResponse resp;
    resp.matches = keel::move(candidates);
    auto f = encode_complete_resp(req.request_id, resp);
    if (f.is_ok()) {
        keel::discard(channel.send(f.value()));
    }
}

void handleCheckSyntax(Engine& engine, const keel::ipc::Frame& req, keel::ipc::IpcChannel& channel) {
#if !NUMKIT_IDE_WORKER_WITH_NK_LANG
    keel::discard(engine);
#endif
    auto dec = decode_check_syntax_req(req.bytes());
    if (dec.is_err()) {
        sendError(req.request_id, keel::as<keel::i32>(dec.error().code), "Malformed CheckSyntaxReq", channel);
        return;
    }

    const CheckSyntaxRequest& creq = dec.value();
    CheckSyntaxResponse resp;
    try {
#if NUMKIT_IDE_WORKER_WITH_NK_LANG
        if (nk_lang::isFilePath(creq.script_file.as_ref())) {
            nk_lang::ResolveOptions ro;
            ro.isEntryScript = true;
            ro.fs = &engine.fsContext();
            ro.nativeModules = nk_lang::registeredNativeModules(engine);
            const keel::StringRef sf = creq.script_file.as_ref();
            if (keel::path_is_absolute(sf)
                || sf.find('/') != keel::kInvalidIndex
                || sf.find('\\') != keel::kInvalidIndex
                || engine.cwd().empty()) {
                ro.entryVirtualPath = keel::String::from(sf);
            } else {
                ro.entryVirtualPath = keel::path_join(engine.cwd().as_ref(), sf);
            }
            nk_lang::ResolvedProgram resolved = nk_lang::resolveSource(creq.code.as_ref(), ro, engine.allocator());
            for (keel::usize i = 0u; i < resolved.diagnostics.size(); ++i) {
                const nk_lang::Diagnostic& nd = resolved.diagnostics[i];
                WireDiagnostic d;
                d.line = (nd.line > 0u) ? nd.line : 1u;
                d.col = (nd.col > 0u) ? (nd.col - 1u) : 0u;
                d.end_col = d.col + ((nd.length > 0u) ? nd.length : 1u);
                d.severity = (nd.severity == nk_lang::DiagSeverity::Warning)
                    ? WireDiagSeverity::Warning
                    : WireDiagSeverity::Error;
                d.code = nd.code.clone();
                d.message = nd.message.clone();
                resp.diagnostics.push_back(keel::move(d));
            }
        } else
#endif
        {
            m_lang::Lexer lx(creq.code.as_ref());
            auto tokens = lx.tokenize();
            m_lang::Parser ps(keel::move(tokens));
            keel::discard(ps.parse());
        }
    } catch (const Error& e) {
        WireDiagnostic d;
        d.line = (e.line() > 0) ? keel::as<keel::u32>(e.line()) : 1u;
        d.col = (e.col() > 0) ? keel::as<keel::u32>(e.col() - 1) : 0u;
        d.end_col = d.col + 1u;
        d.severity = WireDiagSeverity::Error;
        d.code = keel::String::from(e.identifier().as_ref());
        d.message = keel::String::from(e.message());
        resp.diagnostics.push_back(keel::move(d));
    } catch (const keel::Exception& e) {
        WireDiagnostic d;
        d.line = 1u;
        d.severity = WireDiagSeverity::Error;
        d.message = keel::String::from(e.what());
        resp.diagnostics.push_back(keel::move(d));
    } catch (...) {
        WireDiagnostic d;
        d.line = 1u;
        d.severity = WireDiagSeverity::Error;
        d.message = keel::String::from("Syntax error");
        resp.diagnostics.push_back(keel::move(d));
    }

    auto f = encode_check_syntax_resp(req.request_id, resp);
    if (f.is_ok()) {
        keel::discard(channel.send(f.value()));
    }
}

} // namespace numkit::ide
