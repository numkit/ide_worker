#include "ide_var_service.hpp"

#include "ide_value_format.hpp"

#include <keel/algo.h>
#include <keel/format.h>
#include <keel/math.h>
#include <keel/memory.h>
#include <keel/array.h>
#include <numkit/engine/lexer.hpp>
#include <numkit/engine/parser.hpp>
#include <numkit/value/error.hpp>
#include <numkit/value/sparse_ops.hpp>
#include <numkit/value/table_payload.hpp>
#include <numkit/value/subscripts.hpp>
#include <numkit/value/cell_ops.hpp>
#include <numkit/value/string_ops.hpp>

#include <exception>

namespace numkit::ide {

namespace {

[[nodiscard]] Value cloneStructWithRenamedField(
    const Value& src,
    keel::StringRef old_name,
    keel::StringRef new_name
) {
    const Dims& d = src.dims();
    const bool is_arr = structs::isArray(src);
    Value dst = is_arr
        ? structs::createArray(d.rows(), d.cols())
        : structs::create();

    const keel::Array<keel::String> order = structs::fieldNamesInOrder(src);
    const keel::usize n = src.numel();
    for (keel::usize e = 0u; e < n; ++e) {
        const auto& fmap = is_arr ? structs::arrayElem(src, e) : structs::fields(src);
        for (keel::usize f = 0u; f < order.size(); ++f) {
            const keel::StringRef src_field = order[f].as_ref();
            const keel::StringRef dst_field = (src_field == old_name) ? new_name : src_field;
            if (const Value* fv = fmap.get(src_field)) {
                structs::setField(dst, e, dst_field, *fv);
            }
        }
    }
    return dst;
}

bool mutateStructNode(Value& target, const MutateVarRequest& req, keel::String& err_out) {
    if (!target.isStruct()) {
        err_out = keel::String::from("Target is not a struct");
        return false;
    }

    switch (req.kind) {
    case MutateKind::StructAddField: {
        if (!isValidIdentifier(req.new_name.as_ref())) {
            err_out = keel::String::from("Invalid field identifier");
            return false;
        }
        if (structs::hasField(target, req.new_name.as_ref())) {
            err_out = keel::format("Field '{}' already exists", req.new_name);
            return false;
        }
        structs::setFieldAll(target, req.new_name.as_ref(), Value::Empty);
        return true;
    }
    case MutateKind::StructDeleteField: {
        if (!structs::hasField(target, req.target_name.as_ref())) {
            err_out = keel::format("Field '{}' not found", req.target_name);
            return false;
        }
        structs::removeField(target, req.target_name.as_ref());
        return true;
    }
    case MutateKind::StructDuplicateField: {
        if (!structs::hasField(target, req.target_name.as_ref())) {
            err_out = keel::format("Field '{}' not found", req.target_name);
            return false;
        }
        if (!isValidIdentifier(req.new_name.as_ref())) {
            err_out = keel::String::from("Invalid target field identifier");
            return false;
        }
        if (structs::hasField(target, req.new_name.as_ref())) {
            err_out = keel::format("Field '{}' already exists", req.new_name);
            return false;
        }
        const bool is_arr = structs::isArray(target);
        const keel::usize n = target.numel();
        for (keel::usize e = 0u; e < n; ++e) {
            const Value* src_val = is_arr
                ? structs::arrayElem(target, e).get(req.target_name.as_ref())
                : structs::fields(target).get(req.target_name.as_ref());
            structs::setField(target, e, req.new_name.as_ref(), src_val ? *src_val : Value::Empty);
        }
        return true;
    }
    case MutateKind::StructRenameField: {
        if (!structs::hasField(target, req.target_name.as_ref())) {
            err_out = keel::format("Field '{}' not found", req.target_name);
            return false;
        }
        if (!isValidIdentifier(req.new_name.as_ref())) {
            err_out = keel::String::from("Invalid field identifier");
            return false;
        }
        if (req.target_name == req.new_name) {
            return true;
        }
        if (structs::hasField(target, req.new_name.as_ref())) {
            err_out = keel::format("Field '{}' already exists", req.new_name);
            return false;
        }
        target = cloneStructWithRenamedField(target, req.target_name.as_ref(), req.new_name.as_ref());
        return true;
    }
    default:
        err_out = keel::String::from("Unsupported struct mutation");
        return false;
    }
}

} // namespace

keel::Array<keel::String> collectWorkspaceNames(Engine& engine) {
    keel::Array<keel::String> names = engine.workspaceVarNames(true);
    keel::sort(names.begin(), names.end());
    return names;
}

const Value* findRootVariable(
    Engine& engine,
    const DebugSession::Snapshot* debug_snap,
    keel::StringRef root_name
) {
    if (debug_snap) {
        for (keel::usize i = 0u; i < debug_snap->variables.size(); ++i) {
            if (debug_snap->variables[i].name == root_name) {
                const Value* v = debug_snap->variables[i].value;
                if (v && !v->isDeleted() && !v->isUnset()) {
                    return v;
                }
            }
        }
    }
    const Value* cur = engine.getVariable(root_name);
    if (!cur || cur->isDeleted() || cur->isUnset()) {
        return nullptr;
    }
    return cur;
}

const Value* resolveValuePath(
    Engine& engine,
    const DebugSession::Snapshot* debug_snap,
    keel::StringRef root_name,
    keel::ArrayRef<InspectStep> path,
    keel::Array<Value>& temp_owners,
    keel::String& err_out
) {
    const Value* cur = findRootVariable(engine, debug_snap, root_name);
    if (!cur) {
        err_out = keel::format("Variable '{}' not found", root_name);
        return nullptr;
    }

    temp_owners.reserve(path.size());
    for (keel::usize i = 0u; i < path.size(); ++i) {
        const InspectStep& st = path[i];
        if (st.kind == StepKind::Field) {
            if (const TablePayload* tp = tablePayloadConst(*cur)) {
                if (st.field_name == "Properties") {
                    temp_owners.push_back(tp->buildProperties(nullptr));
                    cur = &temp_owners.back();
                    continue;
                }
                if (tp->isTimetable && !tp->rowTimes.isEmpty() &&
                    (st.field_name == tp->rowTimesName || st.field_name == "Time")) {
                    cur = &tp->rowTimes;
                    continue;
                }
                const keel::i32 col_idx = tp->findVar(st.field_name.as_ref());
                if (col_idx >= 0) {
                    cur = &tp->cols[keel::as<keel::usize>(col_idx)];
                    continue;
                }
                err_out = keel::format("Table variable '{}' not found", st.field_name);
                return nullptr;
            }
            if (!cur->isStruct()) {
                err_out = keel::String::from("Path step '.field' requires a struct");
                return nullptr;
            }
            if (!structs::isArray(*cur)) {
                if (!structs::hasField(*cur, st.field_name.as_ref())) {
                    err_out = keel::format("Field '{}' not found", st.field_name);
                    return nullptr;
                }
                cur = &structs::field(*cur, st.field_name.as_ref());
            } else if (cur->numel() == 1u) {
                const auto& fmap = structs::arrayElem(*cur, 0u);
                const Value* fv = fmap.get(st.field_name.as_ref());
                if (!fv) {
                    err_out = keel::format("Field '{}' not found", st.field_name);
                    return nullptr;
                }
                cur = fv;
            } else {
                err_out = keel::String::from("Cannot access '.field' on non-scalar struct array without index");
                return nullptr;
            }
        } else if (st.kind == StepKind::StructElem) {
            if (!cur->isStruct() || st.index >= cur->numel()) {
                err_out = keel::String::from("Struct element index out of range");
                return nullptr;
            }
            temp_owners.push_back(elemAt(*cur, keel::as<keel::usize>(st.index)));
            cur = &temp_owners.back();
        } else if (st.kind == StepKind::CellElem) {
            if (!cur->isCell() || st.index >= cur->numel()) {
                err_out = keel::String::from("Cell element index out of range");
                return nullptr;
            }
            cur = &cells::at(*cur, keel::as<keel::usize>(st.index));
        } else {
            err_out = keel::String::from("Invalid path step kind");
            return nullptr;
        }
    }
    return cur;
}

bool isValidIdentifier(keel::StringRef s) noexcept {
    if (s.empty()) return false;
    const char c0 = s[0u];
    const bool ok0 = (c0 >= 'a' && c0 <= 'z') || (c0 >= 'A' && c0 <= 'Z');
    if (!ok0) return false;
    for (keel::usize i = 1u; i < s.size(); ++i) {
        const char c = s[i];
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '_';
        if (!ok) return false;
    }
    return true;
}

bool mutateStructAtPath(
    Value& cur,
    keel::ArrayRef<InspectStep> path,
    keel::usize depth,
    const MutateVarRequest& req,
    keel::String& err_out
) {
    if (depth == path.size()) {
        return mutateStructNode(cur, req, err_out);
    }
    const InspectStep& st = path[depth];
    if (st.kind == StepKind::Field) {
        if (!cur.isStruct()) {
            err_out = keel::String::from("Path step '.field' requires a struct");
            return false;
        }
        if (!structs::isArray(cur)) {
            if (!structs::hasField(cur, st.field_name.as_ref())) {
                err_out = keel::format("Field '{}' not found", st.field_name);
                return false;
            }
            return mutateStructAtPath(structs::fieldMut(cur, st.field_name.as_ref()), path, depth + 1u, req, err_out);
        }
        if (cur.numel() == 1u) {
            auto& fmap = structs::arrayElemMut(cur, 0u);
            Value* fv = fmap.get(st.field_name.as_ref());
            if (!fv) {
                err_out = keel::format("Field '{}' not found", st.field_name);
                return false;
            }
            return mutateStructAtPath(*fv, path, depth + 1u, req, err_out);
        }
        err_out = keel::String::from("Cannot mutate '.field' on non-scalar struct array without index");
        return false;
    }
    if (st.kind == StepKind::StructElem) {
        if (!cur.isStruct() || st.index >= cur.numel()) {
            err_out = keel::String::from("Struct element index out of range");
            return false;
        }
        Value elem = elemAt(cur, keel::as<keel::usize>(st.index));
        if (!mutateStructAtPath(elem, path, depth + 1u, req, err_out)) {
            return false;
        }
        const keel::Array<keel::String> order = structs::fieldNamesInOrder(elem);
        for (keel::usize f = 0u; f < order.size(); ++f) {
            structs::setField(cur, keel::as<keel::usize>(st.index), order[f].as_ref(), structs::field(elem, order[f].as_ref()));
        }
        return true;
    }
    if (st.kind == StepKind::CellElem) {
        if (!cur.isCell() || st.index >= cur.numel()) {
            err_out = keel::String::from("Cell element index out of range");
            return false;
        }
        return mutateStructAtPath(cells::atMut(cur, keel::as<keel::usize>(st.index)), path, depth + 1u, req, err_out);
    }
    err_out = keel::String::from("Invalid path step kind");
    return false;
}

keel::String buildAssignStatement(
    const MutateVarRequest& req,
    const Value& leaf,
    keel::String& err_out
) {
    if (!isValidIdentifier(req.root_name.as_ref())) {
        err_out = keel::String::from("Invalid root variable name");
        return {};
    }
    keel::String lhs = req.root_name.clone();
    for (keel::usize i = 0u; i < req.path.size(); ++i) {
        const InspectStep& st = req.path[i];
        if (st.kind == StepKind::Field) {
            if (!isValidIdentifier(st.field_name.as_ref())) {
                err_out = keel::String::from("Invalid field name in path");
                return {};
            }
            keel::format_into(lhs, ".{}", st.field_name);
        } else if (st.kind == StepKind::StructElem) {
            keel::format_into(lhs, "({})", st.index + 1u);
        } else if (st.kind == StepKind::CellElem) {
            keel::format_into(lhs, "{{{}}}", st.index + 1u);
        }
    }

    if (const TablePayload* tp = tablePayloadConst(leaf)) {
        const keel::usize time_off = (tp->isTimetable && !tp->rowTimes.isEmpty()) ? 1u : 0u;
        const keel::usize total_cols = time_off + tp->width();
        if (req.row >= tp->nrows || req.col >= total_cols) {
            err_out = keel::String::from("Table cell index out of range");
            return {};
        }
        if (time_off > 0u && req.col == 0u) {
            err_out = keel::String::from("Timetable row times column is read-only");
            return {};
        }
        const keel::usize col_idx = keel::as<keel::usize>(req.col) - time_off;
        const keel::StringRef var_name = tp->varNames[col_idx].as_ref();
        const Value& col = tp->cols[col_idx];
        if (isValidIdentifier(var_name)) {
            if (col.isCell()) {
                return keel::format("{}.{}{{{}}} = ({});", lhs, var_name, req.row + 1u, req.new_name);
            }
            return keel::format("{}.{}({}) = ({});", lhs, var_name, req.row + 1u, req.new_name);
        }
        if (col.isCell()) {
            return keel::format("{}{{{},{}}} = {{{}}};", lhs, req.row + 1u, col_idx + 1u, req.new_name);
        }
        return keel::format("{}{{{},{}}} = ({});", lhs, req.row + 1u, col_idx + 1u, req.new_name);
    }

    const Dims& d = leaf.dims();
    const bool is_scalar_root = leaf.isScalar() && req.page == 0u && req.row == 0u && req.col == 0u && req.slice.isDefault();
    if (leaf.isCell() || !is_scalar_root) {
        const char open_ch = leaf.isCell() ? '{' : '(';
        const char close_ch = leaf.isCell() ? '}' : ')';
        if (d.ndim() >= 2 && (d.ndim() > 2 || req.page > 0u || !req.slice.isDefault())) {
            keel::SmallArray<keel::u64, 4> dims_u64;
            for (keel::i32 i = 0; i < d.ndim(); ++i) {
                dims_u64.push_back(keel::as<keel::u64>(d.dim(i)));
            }
            SliceSpec norm = normalize_slice_spec(req.slice, dims_u64.as_ref(), req.page);
            if (norm.indices.size() >= 2u) {
                norm.indices[norm.row_dim] = req.row;
                norm.indices[norm.col_dim] = req.col;
                lhs.push_back(open_ch);
                for (keel::usize i = 0u; i < norm.indices.size(); ++i) {
                    if (i > 0u) lhs.push_back(',');
                    keel::format_into(lhs, "{}", norm.indices[i] + 1u);
                }
                lhs.push_back(close_ch);
            } else {
                keel::format_into(lhs, "{}{},{}{}", open_ch, req.row + 1u, req.col + 1u, close_ch);
            }
        } else {
            keel::format_into(lhs, "{}{},{}{}", open_ch, req.row + 1u, req.col + 1u, close_ch);
        }
    }

    return keel::format("{} = ({});", lhs, req.new_name);
}

void sendError(keel::u32 req_id, keel::i32 code, keel::StringRef msg, keel::ipc::IpcChannel& channel) {
    auto f = encode_error_resp(req_id, code, msg);
    if (f.is_ok()) {
        keel::discard(channel.send(f.value()));
    }
}

void handleGetVarShape(
    Engine& engine,
    const DebugSession::Snapshot* debug_snap,
    const keel::ipc::Frame& req,
    keel::ipc::IpcChannel& channel
) {
    auto dec = decode_var_shape_req(req.bytes());
    if (dec.is_err()) {
        sendError(req.request_id, keel::as<keel::i32>(dec.error().code), "Malformed GetVarShapeReq", channel);
        return;
    }
    keel::Array<Value> owners;
    keel::String err;
    const Value* val = resolveValuePath(engine, debug_snap, dec.value().root_name.as_ref(), dec.value().path.as_ref(), owners, err);
    if (!val) {
        sendError(req.request_id, keel::as<keel::i32>(keel::ErrorCode::NotFound), err.as_ref(), channel);
        return;
    }
    VarShapeResponse resp;
    const keel::StringRef leaf_name = dec.value().path.empty()
        ? dec.value().root_name.as_ref()
        : dec.value().path.back().field_name.as_ref();
    resp.meta = buildVarEntry(leaf_name, *val, VarStatsScope::None);
    auto f = encode_var_shape_resp(req.request_id, resp);
    if (f.is_ok()) {
        keel::discard(channel.send(f.value()));
    }
}

void handleGetVarStats(
    Engine& engine,
    const DebugSession::Snapshot* debug_snap,
    const keel::ipc::Frame& req,
    keel::ipc::IpcChannel& channel
) {
    auto dec = decode_var_stats_req(req.bytes());
    if (dec.is_err()) {
        sendError(req.request_id, keel::as<keel::i32>(dec.error().code), "Malformed GetVarStatsReq", channel);
        return;
    }
    keel::Array<Value> owners;
    keel::String err;
    const Value* val = resolveValuePath(engine, debug_snap, dec.value().root_name.as_ref(), dec.value().path.as_ref(), owners, err);
    if (!val) {
        sendError(req.request_id, keel::as<keel::i32>(keel::ErrorCode::NotFound), err.as_ref(), channel);
        return;
    }
    const Dims& d = val->dims();
    VarStatsResponse resp;
    const bool want_slice = !dec.value().slice.isDefault() || dec.value().page >= 0;
    if (dec.value().scope == VarStatsScope::None) {
        resp.stats = VarStatsData{};
    } else if (want_slice) {
        const keel::u64 fallback_page = (dec.value().page >= 0) ? keel::as<keel::u64>(dec.value().page) : 0u;
        const SliceLayout lay = computeSliceLayout(d, dec.value().slice, fallback_page);
        resp.stats = computeVarStatsStrided(
            *val,
            lay.base_off,
            lay.total_rows,
            lay.row_stride,
            lay.total_cols,
            lay.col_stride,
            false,
            dec.value().scope
        );
    } else {
        resp.stats = computeVarStatsRange(*val, 0u, val->numel(), false, dec.value().scope);
    }
    auto f = encode_var_stats_resp(req.request_id, resp);
    if (f.is_ok()) {
        keel::discard(channel.send(f.value()));
    }
}

void handleGetVarTile(
    Engine& engine,
    const DebugSession::Snapshot* debug_snap,
    const keel::ipc::Frame& req,
    keel::ipc::IpcChannel& channel
) {
    auto dec = decode_var_tile_req(req.bytes());
    if (dec.is_err()) {
        sendError(req.request_id, keel::as<keel::i32>(dec.error().code), "Malformed GetVarTileReq", channel);
        return;
    }
    const VarTileRequest& treq = dec.value();
    keel::Array<Value> owners;
    keel::String err;
    const Value* val = resolveValuePath(engine, debug_snap, treq.root_name.as_ref(), treq.path.as_ref(), owners, err);
    if (!val) {
        sendError(req.request_id, keel::as<keel::i32>(keel::ErrorCode::NotFound), err.as_ref(), channel);
        return;
    }

    if (const TablePayload* tp = tablePayloadConst(*val)) {
        const keel::usize time_off = (tp->isTimetable && !tp->rowTimes.isEmpty()) ? 1u : 0u;
        const keel::usize total_rows = tp->nrows;
        const keel::usize total_cols = time_off + tp->width();

        VarTileResponse resp;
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
            auto f = encode_var_tile_resp(req.request_id, resp);
            if (f.is_ok()) keel::discard(channel.send(f.value()));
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

        auto f = encode_var_tile_resp(req.request_id, resp);
        if (f.is_ok()) {
            keel::discard(channel.send(f.value()));
        }
        return;
    }

    const Dims& d = val->dims();
    const SliceLayout lay = computeSliceLayout(d, treq.slice, treq.page);
    const keel::usize total_rows = lay.total_rows;
    const keel::usize total_cols = lay.total_cols;

    VarTileResponse resp;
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
        auto f = encode_var_tile_resp(req.request_id, resp);
        if (f.is_ok()) keel::discard(channel.send(f.value()));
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

    auto f = encode_var_tile_resp(req.request_id, resp);
    if (f.is_ok()) {
        keel::discard(channel.send(f.value()));
    }
}

void handleInspectPath(
    Engine& engine,
    const DebugSession::Snapshot* debug_snap,
    const keel::ipc::Frame& req,
    keel::ipc::IpcChannel& channel
) {
    auto dec = decode_inspect_path_req(req.bytes());
    if (dec.is_err()) {
        sendError(req.request_id, keel::as<keel::i32>(dec.error().code), "Malformed InspectPathReq", channel);
        return;
    }
    const InspectPathRequest& ireq = dec.value();
    keel::Array<Value> owners;
    keel::String err;
    const Value* val = resolveValuePath(engine, debug_snap, ireq.root_name.as_ref(), ireq.path.as_ref(), owners, err);
    if (!val) {
        sendError(req.request_id, keel::as<keel::i32>(keel::ErrorCode::NotFound), err.as_ref(), channel);
        return;
    }

    InspectPathResponse resp;
    const keel::StringRef self_name = ireq.path.empty()
        ? ireq.root_name.as_ref()
        : ireq.path.back().field_name.as_ref();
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
            resp.children.push_back(buildVarEntry(
                lbl.as_ref(),
                elem,
                want_stats ? ireq.stats_scope : VarStatsScope::None
            ));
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

void handleCheckSyntax(const keel::ipc::Frame& req, keel::ipc::IpcChannel& channel) {
    auto dec = decode_check_syntax_req(req.bytes());
    if (dec.is_err()) {
        sendError(req.request_id, keel::as<keel::i32>(dec.error().code), "Malformed CheckSyntaxReq", channel);
        return;
    }

    CheckSyntaxResponse resp;
    try {
        Lexer lx(dec.value().code.as_ref());
        auto tokens = lx.tokenize();
        Parser ps(keel::move(tokens));
        keel::discard(ps.parse());
    } catch (const Error& e) {
        WireDiagnostic d;
        d.line = (e.line() > 0) ? keel::as<keel::u32>(e.line()) : 1u;
        d.col = (e.col() > 0) ? keel::as<keel::u32>(e.col() - 1) : 0u;
        d.end_col = d.col + 1u;
        d.severity = WireDiagSeverity::Error;
        d.code = keel::String::from(e.identifier().as_ref());
        d.message = keel::String::from(e.message());
        resp.diagnostics.push_back(keel::move(d));
    } catch (const std::exception& e) {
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
