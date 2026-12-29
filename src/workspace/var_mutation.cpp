#include "workspace/var_service.hpp"
#include "workspace/datafile/datafile_inspector.hpp"

#include "format/value_format.hpp"

#include <keel/algo.h>
#include <keel/format.h>
#include <keel/math.h>
#include <keel/memory.h>
#include <keel/array.h>
#include <numkit/m_lang/lexer.hpp>
#include <numkit/m_lang/parser.hpp>
#include <numkit/value/error.hpp>
#include <numkit/value/sparse_ops.hpp>
#include <numkit/value/table_payload.hpp>
#include <numkit/value/subscripts.hpp>
#include <numkit/value/cell_ops.hpp>
#include <numkit/value/string_ops.hpp>

#include <keel/exception.h>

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

const Value* resolveSubValueSteps(
    const Value* start,
    keel::ArrayRef<InspectStep> path,
    keel::Array<Value>& temp_owners,
    keel::String& err_out
) {
    const Value* cur = start;
    if (!cur) {
        err_out = keel::String::from("Target value is null");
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
    return resolveSubValueSteps(cur, path, temp_owners, err_out);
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
    if (!req.root.isWorkspaceVar() || !isValidIdentifier(req.root.target.as_ref())) {
        err_out = keel::String::from("Invalid root variable name");
        return {};
    }
    keel::String lhs = req.root.target.clone();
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
    DataFileInspector& datafile_inspector,
    const keel::ipc::Frame& req,
    keel::ipc::IpcChannel& channel
) {
    auto dec = decode_var_shape_req(req.bytes());
    if (dec.is_err()) {
        sendError(req.request_id, keel::as<keel::i32>(dec.error().code), "Malformed GetVarShapeReq", channel);
        return;
    }
    if (dec.value().root.isDataFile()) {
        datafile_inspector.handleGetVarShape(engine, dec.value(), req.request_id, channel);
        return;
    }
    keel::Array<Value> owners;
    keel::String err;
    const Value* val = resolveValuePath(engine, debug_snap, dec.value().root.target.as_ref(), dec.value().path.as_ref(), owners, err);
    if (!val) {
        sendError(req.request_id, keel::as<keel::i32>(keel::ErrorCode::NotFound), err.as_ref(), channel);
        return;
    }
    VarShapeResponse resp;
    const keel::StringRef leaf_name = dec.value().path.empty()
        ? dec.value().root.target.as_ref()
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
    DataFileInspector& datafile_inspector,
    const keel::ipc::Frame& req,
    keel::ipc::IpcChannel& channel
) {
    auto dec = decode_var_stats_req(req.bytes());
    if (dec.is_err()) {
        sendError(req.request_id, keel::as<keel::i32>(dec.error().code), "Malformed GetVarStatsReq", channel);
        return;
    }
    if (dec.value().root.isDataFile()) {
        datafile_inspector.handleGetVarStats(engine, dec.value(), req.request_id, channel);
        return;
    }
    keel::Array<Value> owners;
    keel::String err;
    const Value* val = resolveValuePath(engine, debug_snap, dec.value().root.target.as_ref(), dec.value().path.as_ref(), owners, err);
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


} // namespace numkit::ide
