#include "workspace/hdf5_inspect_service.hpp"

#include "format/value_format.hpp"
#include "workspace/var_service.hpp"

#include <keel/format.h>
#include <keel/fs.h>
#include <keel/math.h>
#include <numkit/value/struct_ops.hpp>

namespace numkit::ide {

namespace {

[[nodiscard]] keel::StringRef joinH5Path(keel::StringRef parent, keel::StringRef child, keel::String& buf) {
    buf = keel::String::from(parent);
    if (buf != "/") {
        buf.push_back('/');
    }
    buf.append(child);
    return buf.as_ref();
}

[[nodiscard]] Value cloneStructArrayElem(const Value& sa, keel::usize elem_idx) {
    if (!sa.isStruct() || elem_idx >= sa.numel()) {
        return Value::Empty;
    }
    Value out = structs::create();
    const auto& fmap = structs::isArray(sa) ? structs::arrayElem(sa, elem_idx) : structs::fields(sa);
    const keel::Array<keel::String> order = structs::fieldNamesInOrder(sa);
    for (keel::usize f = 0u; f < order.size(); ++f) {
        if (const Value* fv = fmap.get(order[f].as_ref())) {
            structs::setField(out, 0u, order[f].as_ref(), *fv);
        }
    }
    return out;
}

[[nodiscard]] bool findGroupChildByName(const Value& group_info, keel::StringRef target_full_path, Value& out_group) {
    const Value* grps = valueFieldPtr(group_info, 0u, "Groups");
    if (!grps || !grps->isStruct() || grps->isEmpty()) {
        return false;
    }
    for (keel::usize i = 0u; i < grps->numel(); ++i) {
        if (valueFieldAsString(*grps, i, "Name") == target_full_path) {
            out_group = cloneStructArrayElem(*grps, i);
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool findDatasetChildByName(const Value& group_info, keel::StringRef ds_name, Value& out_ds) {
    const Value* dsets = valueFieldPtr(group_info, 0u, "Datasets");
    if (!dsets || !dsets->isStruct() || dsets->isEmpty()) {
        return false;
    }
    for (keel::usize i = 0u; i < dsets->numel(); ++i) {
        if (valueFieldAsString(*dsets, i, "Name") == ds_name) {
            out_ds = cloneStructArrayElem(*dsets, i);
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool findAttributeValueByName(const Value& owner_info, keel::StringRef attr_name, Value& out_val) {
    const Value* atts = valueFieldPtr(owner_info, 0u, "Attributes");
    if (!atts || !atts->isStruct() || atts->isEmpty()) {
        return false;
    }
    for (keel::usize i = 0u; i < atts->numel(); ++i) {
        if (valueFieldAsString(*atts, i, "Name") == attr_name) {
            const Value* vv = valueFieldPtr(*atts, i, "Value");
            out_val = vv ? *vv : Value::Empty;
            return true;
        }
    }
    return false;
}

[[nodiscard]] VarKind classifyDimsKind(keel::ArrayRef<keel::u64> dims) noexcept {
    if (dims.empty()) {
        return VarKind::Scalar;
    }
    if (dims.size() > 2u) {
        return VarKind::NDArray;
    }
    const keel::u64 r = dims[0u];
    const keel::u64 c = (dims.size() > 1u) ? dims[1u] : 1u;
    if (r <= 1u && c <= 1u) {
        return VarKind::Scalar;
    }
    if (r <= 1u || c <= 1u) {
        return VarKind::Vector;
    }
    return VarKind::Matrix;
}

[[nodiscard]] keel::String buildProbePreview(const Value& probe, keel::u64 total_numel) {
    if (probe.isEmpty()) {
        return keel::String::from("[]");
    }
    if (probe.isStruct()) {
        const keel::Array<keel::String> fnames = structs::fieldNamesInOrder(probe);
        keel::String out = keel::String::from("{");
        for (keel::usize i = 0u; i < fnames.size() && i < 6u; ++i) {
            if (i > 0u) out.append(", ");
            out.append(fnames[i].as_ref());
        }
        if (fnames.size() > 6u) out.append(", ...");
        out.push_back('}');
        return out;
    }
    const keel::usize n = keel::min<keel::usize>(probe.numel(), 6u);
    if (n == 0u) {
        return keel::String::from("[]");
    }
    const ValueType vt = probe.type();
    if (vt != ValueType::DOUBLE && vt != ValueType::SINGLE && vt != ValueType::LOGICAL && !isIntegerType(vt)) {
        return buildValuePreview(probe);
    }
    keel::String out = keel::String::from("[");
    for (keel::usize i = 0u; i < n; ++i) {
        if (i > 0u) out.append(", ");
        if (vt == ValueType::DOUBLE) {
            out.append(formatCompactDouble(probe.data<keel::f64>()[i]).as_ref());
        } else if (vt == ValueType::SINGLE) {
            out.append(formatCompactDouble(keel::as<keel::f64>(probe.data<keel::f32>()[i])).as_ref());
        } else if (vt == ValueType::LOGICAL) {
            out.append(probe.data<keel::u8>()[i] != 0u ? "true" : "false");
        } else {
            out.append(formatIntegerAt(probe, i).as_ref());
        }
    }
    if (total_numel > n) {
        out.append(", ...");
    }
    out.push_back(']');
    return out;
}

} // namespace

bool resolveHdf5Target(
    Engine& engine,
    keel::StringRef root_name,
    keel::ArrayRef<InspectStep> path,
    ResolvedHdf5Node& out_node,
    keel::String& err_out
) {
    out_node = ResolvedHdf5Node{};
    out_node.file_path = keel::path_normalize(extractHdf5FilePath(root_name));

    Value root_info;
    if (!ensureCachedRootInfo(engine, out_node.file_path.as_ref(), root_info, err_out)) {
        return false;
    }

    Value cur_owner = keel::move(root_info);
    keel::String cur_path = keel::String::from("/");
    keel::usize idx = 0u;
    bool is_dataset = false;

    while (idx < path.size()) {
        const InspectStep& st = path[idx];
        if (st.kind != StepKind::Field || st.field_name.empty() || st.field_name[0u] != '/') {
            break;
        }
        const keel::StringRef seg = st.field_name.substr(1u);
        keel::String child_path_buf;
        const keel::StringRef child_path = joinH5Path(cur_path.as_ref(), seg, child_path_buf);

        Value next_grp;
        if (findGroupChildByName(cur_owner, child_path, next_grp)) {
            cur_owner = keel::move(next_grp);
            cur_path = keel::String::from(child_path);
            ++idx;
            continue;
        }
        Value ds_info;
        if (findDatasetChildByName(cur_owner, seg, ds_info)) {
            cur_owner = keel::move(ds_info);
            cur_path = keel::String::from(child_path);
            is_dataset = true;
            ++idx;
            break;
        }
        err_out = keel::format("HDF5 object '{}' not found", child_path);
        return false;
    }

    out_node.h5_path = cur_path.clone();
    out_node.display_name = (cur_path == "/")
        ? keel::String::from(keel::path_basename(out_node.file_path.as_ref()))
        : keel::String::from(keel::path_basename(cur_path.as_ref()));
    out_node.sub_root = cur_owner;

    if (idx < path.size() && path[idx].kind == StepKind::Field &&
        !path[idx].field_name.empty() && path[idx].field_name[0u] == '@') {
        const keel::StringRef tag = path[idx].field_name.as_ref();
        if (!is_dataset && tag.starts_with("@json:")) {
            const keel::StringRef ds_name = tag.substr(6u);
            Value ds_info;
            if (!findDatasetChildByName(cur_owner, ds_name, ds_info)) {
                err_out = keel::format("JSON dataset '{}' not found", ds_name);
                return false;
            }
            Hdf5DatasetShape ds_shape;
            keel::discard(readHdf5DatasetShape(ds_info, ds_shape));
            keel::String ds_path_buf;
            const keel::StringRef ds_full = joinH5Path(cur_path.as_ref(), ds_name, ds_path_buf);
            Value raw_v;
            Value json_v;
            bool has_json = false;
            if (!tryReadSmallOrJson(engine, out_node.file_path.as_ref(), ds_full, ds_shape, raw_v, has_json, json_v) || !has_json) {
                err_out = keel::format("Dataset '{}' is not valid JSON text", ds_full);
                return false;
            }
            out_node.kind = Hdf5NodeKind::JsonDataset;
            out_node.h5_path = keel::String::from(ds_full);
            out_node.display_name = keel::String::from(tag);
            out_node.sub_root = keel::move(json_v);
            out_node.sub_step_offset = idx + 1u;
            return true;
        }
        const keel::StringRef att_name = tag.substr(1u);
        Value att_val;
        if (!findAttributeValueByName(cur_owner, att_name, att_val)) {
            err_out = keel::format("HDF5 attribute '{}' not found", att_name);
            return false;
        }
        out_node.kind = Hdf5NodeKind::Attribute;
        out_node.display_name = keel::String::from(tag);
        out_node.sub_root = keel::move(att_val);
        out_node.sub_step_offset = idx + 1u;
        return true;
    }

    if (is_dataset) {
        out_node.kind = Hdf5NodeKind::Dataset;
        keel::discard(readHdf5DatasetShape(cur_owner, out_node.shape));
        if (idx < path.size()) {
            if (out_node.shape.is_compound && path[idx].kind == StepKind::Field && idx + 1u == path.size()) {
                out_node.has_compound_member = true;
                out_node.compound_member = path[idx].field_name.clone();
                out_node.display_name = path[idx].field_name.clone();
                return true;
            }
            out_node.sub_step_offset = idx;
        }
        return true;
    }

    out_node.kind = Hdf5NodeKind::Group;
    return true;
}

WorkspaceVarEntry buildHdf5DatasetMeta(
    Engine& engine,
    keel::StringRef file_path,
    keel::StringRef h5_path,
    keel::StringRef entry_name,
    const Value& ds_info,
    const Hdf5DatasetShape& shape,
    keel::StringRef compound_member,
    VarStatsScope stats_scope
) {
    keel::unused(ds_info);
    keel::unused(stats_scope);
    Value probe;
    const bool got_probe = readProbeHyperslab(engine, file_path, h5_path, shape, probe);

    WorkspaceVarEntry entry;
    entry.name = keel::String::from(entry_name);
    for (keel::usize i = 0u; i < shape.display_dims.size(); ++i) {
        entry.dims.push_back(shape.display_dims[i]);
    }
    entry.numel = shape.dataspace_numel;
    entry.bytes = shape.dataspace_numel * shape.dt_byte_size;
    entry.can_drill = true;

    if (!compound_member.empty() && got_probe && probe.isStruct() && structs::hasField(probe, compound_member)) {
        const Value& mv = structs::field(probe, compound_member);
        entry.dtype = toWireDType(mv.type());
        entry.class_name = formatValueClassName(mv);
        entry.kind = classifyDimsKind(shape.display_dims.as_ref());
        entry.bytes = shape.dataspace_numel * keel::max<keel::u64>(1u, wire_dtype_elem_bytes(entry.dtype));
        entry.preview = buildProbePreview(mv, shape.dataspace_numel);
        return entry;
    }

    if (shape.is_compound) {
        entry.class_name = keel::String::from("h5compound");
        entry.dtype = WireDType::Struct;
        entry.kind = VarKind::Struct;
        entry.preview = got_probe ? buildProbePreview(probe, shape.dataspace_numel) : keel::String::from("{...}");
        return entry;
    }

    if (got_probe) {
        entry.dtype = toWireDType(probe.type());
        entry.class_name = formatValueClassName(probe);
        entry.kind = classifyDimsKind(shape.display_dims.as_ref());
        if (shape.is_byte_packed && probe.dims().ndim() >= 1) {
            entry.numel = 1u;
            for (keel::usize i = 0u; i < shape.display_dims.size(); ++i) {
                entry.numel *= shape.display_dims[i];
            }
        }
        entry.preview = buildProbePreview(probe, entry.numel);
    } else {
        entry.class_name = shape.dt_class.clone();
        entry.dtype = WireDType::Object;
        entry.kind = classifyDimsKind(shape.display_dims.as_ref());
        entry.preview = shape.dt_class.clone();
    }
    return entry;
}

void handleHdf5InspectPath(
    Engine& engine,
    const InspectPathRequest& ireq,
    keel::u32 req_id,
    keel::ipc::IpcChannel& channel
) {
    ResolvedHdf5Node node;
    keel::String err;
    if (!resolveHdf5Target(engine, ireq.root_name.as_ref(), ireq.path.as_ref(), node, err)) {
        sendError(req_id, keel::as<keel::i32>(keel::ErrorCode::NotFound), err.as_ref(), channel);
        return;
    }

    InspectPathResponse resp;
    if (node.kind == Hdf5NodeKind::JsonDataset || node.kind == Hdf5NodeKind::Attribute) {
        keel::Array<Value> owners;
        const keel::ArrayRef<InspectStep> rem(
            ireq.path.data() + node.sub_step_offset,
            ireq.path.size() - node.sub_step_offset
        );
        const Value* target = resolveSubValueSteps(&node.sub_root, rem, owners, err);
        if (!target) {
            sendError(req_id, keel::as<keel::i32>(keel::ErrorCode::NotFound), err.as_ref(), channel);
            return;
        }
        const keel::StringRef self_name = rem.empty() ? node.display_name.as_ref() : rem.back().field_name.as_ref();
        populateInspectPathFromValue(*target, self_name, ireq, resp);
    } else if (node.kind == Hdf5NodeKind::Group) {
        resp.node_kind = InspectNodeKind::StructScalar;
        resp.self_meta.name = node.display_name.clone();
        resp.self_meta.class_name = keel::String::from("h5group");
        resp.self_meta.dtype = WireDType::Struct;
        resp.self_meta.kind = VarKind::Struct;
        resp.self_meta.dims.push_back(1u);
        resp.self_meta.dims.push_back(1u);
        resp.self_meta.numel = 1u;
        resp.self_meta.can_drill = true;

        if (const Value* grps = valueFieldPtr(node.sub_root, 0u, "Groups"); grps && grps->isStruct()) {
            for (keel::usize i = 0u; i < grps->numel(); ++i) {
                const keel::String full_nm = valueFieldAsString(*grps, i, "Name");
                const keel::String label = keel::format("/{}", keel::path_basename(full_nm.as_ref()));
                const Value* sg = valueFieldPtr(*grps, i, "Groups");
                const Value* sd = valueFieldPtr(*grps, i, "Datasets");
                const keel::usize n_g = (sg && sg->isStruct()) ? sg->numel() : 0u;
                const keel::usize n_d = (sd && sd->isStruct()) ? sd->numel() : 0u;

                WorkspaceVarEntry e;
                e.name = label.clone();
                e.class_name = keel::String::from("h5group");
                e.dtype = WireDType::Struct;
                e.kind = VarKind::Struct;
                e.dims.push_back(1u);
                e.dims.push_back(1u);
                e.numel = 1u;
                e.can_drill = true;
                e.preview = keel::format("{} group(s), {} dataset(s)", n_g, n_d);
                resp.fields.push_back(label.clone());
                resp.children.push_back(keel::move(e));
            }
        }

        if (const Value* dsets = valueFieldPtr(node.sub_root, 0u, "Datasets"); dsets && dsets->isStruct()) {
            for (keel::usize i = 0u; i < dsets->numel(); ++i) {
                Value ds_elem = cloneStructArrayElem(*dsets, i);
                const keel::String ds_name = valueFieldAsString(ds_elem, 0u, "Name");
                const keel::String label = keel::format("/{}", ds_name);
                keel::String full_buf;
                const keel::StringRef ds_full = joinH5Path(node.h5_path.as_ref(), ds_name.as_ref(), full_buf);

                Hdf5DatasetShape ds_shape;
                keel::discard(readHdf5DatasetShape(ds_elem, ds_shape));
                Value small_val;
                Value json_val;
                bool has_json = false;
                if (tryReadSmallOrJson(engine, node.file_path.as_ref(), ds_full, ds_shape, small_val, has_json, json_val)) {
                    resp.fields.push_back(label.clone());
                    resp.children.push_back(buildVarEntry(label.as_ref(), small_val, VarStatsScope::None));
                    if (has_json) {
                        const keel::String jlabel = keel::format("@json:{}", ds_name);
                        resp.fields.push_back(jlabel.clone());
                        resp.children.push_back(buildVarEntry(jlabel.as_ref(), json_val, VarStatsScope::None));
                    }
                } else {
                    resp.fields.push_back(label.clone());
                    resp.children.push_back(buildHdf5DatasetMeta(
                        engine, node.file_path.as_ref(), ds_full, label.as_ref(),
                        ds_elem, ds_shape, {}, VarStatsScope::None
                    ));
                }
            }
        }

        if (const Value* atts = valueFieldPtr(node.sub_root, 0u, "Attributes"); atts && atts->isStruct()) {
            for (keel::usize i = 0u; i < atts->numel(); ++i) {
                const keel::String label = keel::format("@{}", valueFieldAsString(*atts, i, "Name"));
                const Value* vv = valueFieldPtr(*atts, i, "Value");
                resp.fields.push_back(label.clone());
                resp.children.push_back(buildVarEntry(label.as_ref(), vv ? *vv : Value::Empty, VarStatsScope::None));
            }
        }
    } else if (node.shape.is_compound && !node.has_compound_member) {
        resp.node_kind = InspectNodeKind::StructScalar;
        resp.self_meta = buildHdf5DatasetMeta(
            engine, node.file_path.as_ref(), node.h5_path.as_ref(),
            node.display_name.as_ref(), node.sub_root, node.shape, {}, VarStatsScope::None
        );
        Value probe;
        if (readProbeHyperslab(engine, node.file_path.as_ref(), node.h5_path.as_ref(), node.shape, probe) &&
            probe.isStruct()) {
            const keel::Array<keel::String> members = structs::fieldNamesInOrder(probe);
            for (keel::usize m = 0u; m < members.size(); ++m) {
                resp.fields.push_back(members[m].clone());
                resp.children.push_back(buildHdf5DatasetMeta(
                    engine, node.file_path.as_ref(), node.h5_path.as_ref(),
                    members[m].as_ref(), node.sub_root, node.shape, members[m].as_ref(), VarStatsScope::None
                ));
            }
        }
        if (const Value* atts = valueFieldPtr(node.sub_root, 0u, "Attributes"); atts && atts->isStruct()) {
            for (keel::usize i = 0u; i < atts->numel(); ++i) {
                const keel::String label = keel::format("@{}", valueFieldAsString(*atts, i, "Name"));
                const Value* vv = valueFieldPtr(*atts, i, "Value");
                resp.fields.push_back(label.clone());
                resp.children.push_back(buildVarEntry(label.as_ref(), vv ? *vv : Value::Empty, VarStatsScope::None));
            }
        }
    } else {
        resp.node_kind = InspectNodeKind::MatrixOrScalar;
        resp.self_meta = buildHdf5DatasetMeta(
            engine, node.file_path.as_ref(), node.h5_path.as_ref(),
            node.display_name.as_ref(), node.sub_root, node.shape,
            node.has_compound_member ? node.compound_member.as_ref() : keel::StringRef{},
            VarStatsScope::None
        );
    }

    auto f = encode_inspect_path_resp(req_id, resp);
    if (f.is_ok()) {
        keel::discard(channel.send(f.value()));
    }
}

void handleHdf5GetVarShape(
    Engine& engine,
    const VarShapeRequest& sreq,
    keel::u32 req_id,
    keel::ipc::IpcChannel& channel
) {
    ResolvedHdf5Node node;
    keel::String err;
    if (!resolveHdf5Target(engine, sreq.root_name.as_ref(), sreq.path.as_ref(), node, err)) {
        sendError(req_id, keel::as<keel::i32>(keel::ErrorCode::NotFound), err.as_ref(), channel);
        return;
    }

    VarShapeResponse resp;
    if (node.kind == Hdf5NodeKind::JsonDataset || node.kind == Hdf5NodeKind::Attribute) {
        keel::Array<Value> owners;
        const keel::ArrayRef<InspectStep> rem(
            sreq.path.data() + node.sub_step_offset,
            sreq.path.size() - node.sub_step_offset
        );
        const Value* target = resolveSubValueSteps(&node.sub_root, rem, owners, err);
        if (!target) {
            sendError(req_id, keel::as<keel::i32>(keel::ErrorCode::NotFound), err.as_ref(), channel);
            return;
        }
        resp.meta = buildVarEntry(rem.empty() ? node.display_name.as_ref() : rem.back().field_name.as_ref(), *target, VarStatsScope::None);
    } else if (node.kind == Hdf5NodeKind::Group) {
        resp.meta.name = node.display_name.clone();
        resp.meta.class_name = keel::String::from("h5group");
        resp.meta.dtype = WireDType::Struct;
        resp.meta.kind = VarKind::Struct;
        resp.meta.dims.push_back(1u);
        resp.meta.dims.push_back(1u);
        resp.meta.numel = 1u;
        resp.meta.can_drill = true;
    } else {
        resp.meta = buildHdf5DatasetMeta(
            engine, node.file_path.as_ref(), node.h5_path.as_ref(),
            node.display_name.as_ref(), node.sub_root, node.shape,
            node.has_compound_member ? node.compound_member.as_ref() : keel::StringRef{},
            VarStatsScope::None
        );
    }

    auto f = encode_var_shape_resp(req_id, resp);
    if (f.is_ok()) {
        keel::discard(channel.send(f.value()));
    }
}

} // namespace numkit::ide
