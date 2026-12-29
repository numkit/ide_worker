#include "workspace/datafile/hdf5_inspect_driver.hpp"

#include "format/value_format.hpp"
#include "workspace/var_service.hpp"

#include <keel/arena.h>
#include <keel/format.h>
#include <keel/fs.h>
#include <keel/math.h>
#include <numkit/hdf5.hpp>
#include <numkit/io.hpp>
#include <numkit/value/coercions.hpp>
#include <numkit/value/error.hpp>
#include <numkit/value/string_ops.hpp>
#include <numkit/value/struct_ops.hpp>

namespace numkit::ide {

namespace {

inline constexpr keel::usize kMaxCachedH5Files = 4u;
inline constexpr keel::usize kMaxCachedH5EntriesPerFile = 24u;
inline constexpr keel::u64 kSmallDatasetMaxNumel = 256u;
inline constexpr keel::u64 kSmallDatasetMaxBytes = 512u * 1024u;
inline constexpr keel::usize kMaxJsonAutoDecodeBytes = 4u * 1024u * 1024u;

inline constexpr keel::u8 kHdf5Signature[8] = {
    0x89u, keel::as<keel::u8>('H'), keel::as<keel::u8>('D'), keel::as<keel::u8>('F'),
    0x0Du, 0x0Au, 0x1Au, 0x0Au
};

[[nodiscard]] bool hasHdf5SigAt0(keel::ByteRef bytes) noexcept {
    if (bytes.size() < 8u) return false;
    for (keel::usize i = 0u; i < 8u; ++i) {
        if (bytes[i] != kHdf5Signature[i]) return false;
    }
    return true;
}

[[nodiscard]] keel::StringRef trimWs(keel::StringRef s) noexcept {
    keel::usize a = 0u;
    keel::usize b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n' || s[a] == '\0')) {
        ++a;
    }
    while (b > a && (s[b - 1u] == ' ' || s[b - 1u] == '\t' || s[b - 1u] == '\r' || s[b - 1u] == '\n' || s[b - 1u] == '\0')) {
        --b;
    }
    return s.substr(a, b - a);
}

[[nodiscard]] bool extractScalarJsonText(const Value& v, keel::String& out_text) {
    out_text.clear();
    if (v.isString() && v.numel() == 1u) {
        out_text = strings::elem(v, 0u);
    } else if (v.isChar() && !v.isEmpty() && v.dims().rows() == 1u) {
        out_text = v.toString();
    } else {
        return false;
    }
    if (out_text.size() > kMaxJsonAutoDecodeBytes) {
        return false;
    }
    const keel::StringRef t = trimWs(out_text.as_ref());
    if (t.size() < 2u) {
        return false;
    }
    const char f = t[0u];
    const char b = t[t.size() - 1u];
    return (f == '{' && b == '}') || (f == '[' && b == ']');
}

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
    const Value* grps = hdf5FieldPtr(group_info, 0u, "Groups");
    if (!grps || !grps->isStruct() || grps->isEmpty()) {
        return false;
    }
    for (keel::usize i = 0u; i < grps->numel(); ++i) {
        if (hdf5FieldAsString(*grps, i, "Name") == target_full_path) {
            out_group = cloneStructArrayElem(*grps, i);
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool findDatasetChildByName(const Value& group_info, keel::StringRef ds_name, Value& out_ds) {
    const Value* dsets = hdf5FieldPtr(group_info, 0u, "Datasets");
    if (!dsets || !dsets->isStruct() || dsets->isEmpty()) {
        return false;
    }
    for (keel::usize i = 0u; i < dsets->numel(); ++i) {
        if (hdf5FieldAsString(*dsets, i, "Name") == ds_name) {
            out_ds = cloneStructArrayElem(*dsets, i);
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool findAttributeValueByName(const Value& owner_info, keel::StringRef attr_name, Value& out_val) {
    const Value* atts = hdf5FieldPtr(owner_info, 0u, "Attributes");
    if (!atts || !atts->isStruct() || atts->isEmpty()) {
        return false;
    }
    for (keel::usize i = 0u; i < atts->numel(); ++i) {
        if (hdf5FieldAsString(*atts, i, "Name") == attr_name) {
            const Value* vv = hdf5FieldPtr(*atts, i, "Value");
            out_val = vv ? *vv : Value::Empty;
            return true;
        }
    }
    return false;
}

[[nodiscard]] VarKind classifyDimsKind(keel::ArrayRef<keel::u64> dims) noexcept {
    if (dims.empty()) return VarKind::Scalar;
    if (dims.size() > 2u) return VarKind::NDArray;
    const keel::u64 r = dims[0u];
    const keel::u64 c = (dims.size() > 1u) ? dims[1u] : 1u;
    if (r <= 1u && c <= 1u) return VarKind::Scalar;
    if (r <= 1u || c <= 1u) return VarKind::Vector;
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

[[nodiscard]] keel::StringRef stripLeadingChar(keel::StringRef s, char ch) noexcept {
    return (!s.empty() && s[0u] == ch) ? s.substr(1u) : s;
}

} // namespace

keel::String hdf5FieldAsString(const Value& st, keel::usize elem_idx, keel::StringRef field_name) {
    if (!st.isStruct() || elem_idx >= st.numel()) {
        return {};
    }
    const auto& fmap = structs::isArray(st) ? structs::arrayElem(st, elem_idx) : structs::fields(st);
    const Value* fv = fmap.get(field_name);
    if (!fv) {
        return {};
    }
    if (fv->isChar()) {
        return fv->toString();
    }
    if (fv->isString() && fv->numel() == 1u) {
        return strings::elem(*fv, 0u);
    }
    return {};
}

const Value* hdf5FieldPtr(const Value& st, keel::usize elem_idx, keel::StringRef field_name) {
    if (!st.isStruct() || elem_idx >= st.numel()) {
        return nullptr;
    }
    const auto& fmap = structs::isArray(st) ? structs::arrayElem(st, elem_idx) : structs::fields(st);
    return fmap.get(field_name);
}

Value makeH5IndexRow(keel::ArrayRef<keel::u64> vals) {
    Value row = Value::matrixUninit(1u, vals.size(), ValueType::DOUBLE);
    keel::f64* dst = row.dataMut<keel::f64>();
    for (keel::usize i = 0u; i < vals.size(); ++i) {
        dst[i] = keel::as<keel::f64>(vals[i]);
    }
    return row;
}

bool readHdf5DatasetShape(const Value& ds_info, Hdf5DatasetShape& out) {
    out = Hdf5DatasetShape{};
    const Value* dt = hdf5FieldPtr(ds_info, 0u, "Datatype");
    const Value* dsp = hdf5FieldPtr(ds_info, 0u, "Dataspace");
    if (!dt || !dsp) {
        return false;
    }
    keel::ArenaTemp scratch = keel::get_scratch();
    out.dt_class = hdf5FieldAsString(*dt, 0u, "Class");
    if (const Value* sz = hdf5FieldPtr(*dt, 0u, "Size"); sz && sz->isNumeric() && !sz->isEmpty()) {
        const auto sz_d = coerce::viewDouble(*sz, scratch);
        if (!sz_d.empty()) {
            out.dt_byte_size = keel::as<keel::u64>(keel::max(0.0, sz_d[0u]));
        }
    }
    out.is_compound = (out.dt_class == "H5T_COMPOUND");
    out.is_byte_packed = (out.dt_class == "H5T_OPAQUE" || out.dt_class == "H5T_BITFIELD");
    out.space_type = hdf5FieldAsString(*dsp, 0u, "Type");

    if (out.space_type == "null") {
        out.dataspace_numel = 0u;
    } else if (out.space_type == "scalar") {
        out.dataspace_numel = 1u;
        out.display_dims.push_back(1u);
        out.display_dims.push_back(1u);
    } else {
        const Value* sv = hdf5FieldPtr(*dsp, 0u, "Size");
        if (sv && sv->isNumeric() && !sv->isEmpty()) {
            const auto sv_d = coerce::viewDouble(*sv, scratch);
            out.dataspace_numel = 1u;
            for (keel::usize i = 0u; i < sv_d.size(); ++i) {
                const keel::u64 dv = keel::as<keel::u64>(keel::max(0.0, sv_d[i]));
                out.raw_dims.push_back(dv);
                out.dataspace_numel *= dv;
            }
        }
        if (out.is_byte_packed && out.dt_byte_size > 0u) {
            out.display_dims.push_back(out.dt_byte_size);
        }
        for (keel::usize i = 0u; i < out.raw_dims.size(); ++i) {
            out.display_dims.push_back(out.raw_dims[i]);
        }
        if (out.display_dims.size() == 1u) {
            out.display_dims.push_back(1u);
        } else if (out.display_dims.empty()) {
            out.display_dims.push_back(0u);
            out.display_dims.push_back(0u);
        }
    }
    return true;
}

void Hdf5InspectDriver::appendSupportedFormats(keel::Array<WireDataFormatInfo>& out) const {
    auto add = [&](keel::StringRef ext, keel::StringRef badge, keel::StringRef label) {
        WireDataFormatInfo f;
        f.extension = keel::String::from(ext);
        f.badge = keel::String::from(badge);
        f.type_label = keel::String::from(label);
        f.category = WireDataFormatCategory::Container;
        out.push_back(keel::move(f));
    };
    add("h5", "H5", "HDF5 Data File");
    add("hdf5", "H5", "HDF5 Data File");
    add("nde", "NDE", "NDE Inspection File");
}

bool Hdf5InspectDriver::matchesFormat(
    keel::StringRef ext_lower,
    keel::ByteRef magic_prefix
) const noexcept {
    if (ext_lower == "h5" || ext_lower == "hdf5" || ext_lower == "nde") {
        return true;
    }
    return hasHdf5SigAt0(magic_prefix);
}

void Hdf5InspectDriver::invalidateAll() noexcept {
    keel::LockGuard<keel::Mutex> lk(mutex_);
    files_.clear();
}

bool Hdf5InspectDriver::ensureRootInfo(
    Engine& engine,
    const FsContext::ResolvedPath& rp,
    const DataFileStatKey& key,
    Value& out_root_info,
    keel::String& err_out
) {
    {
        keel::LockGuard<keel::Mutex> lk(mutex_);
        for (keel::usize i = 0u; i < files_.size(); ++i) {
            if (files_[i].key.matches(key) && !files_[i].root_info.isEmpty()) {
                out_root_info = files_[i].root_info;
                return true;
            }
        }
    }

    Value info;
    try {
        info = hdf5::h5info(Value::fromString(rp.path.as_ref()), Value(), {}, engine.fsContextMutPtr());
    } catch (const Error& e) {
        err_out = keel::String::from(e.message());
        return false;
    } catch (...) {
        err_out = keel::format("Failed to open HDF5 file '{}'", rp.path);
        return false;
    }

    {
        keel::LockGuard<keel::Mutex> lk(mutex_);
        for (keel::usize i = 0u; i < files_.size(); ++i) {
            if (files_[i].key.norm_path == key.norm_path) {
                files_.erase(i);
                break;
            }
        }
        if (files_.size() >= kMaxCachedH5Files) {
            files_.erase(0u);
        }
        FileCacheEntry entry;
        entry.key = key.clone();
        entry.root_info = info;
        files_.push_back(keel::move(entry));
    }

    out_root_info = keel::move(info);
    return true;
}

bool Hdf5InspectDriver::getCachedValue(
    const DataFileStatKey& key,
    keel::StringRef sub_key,
    Value& out_val
) const {
    keel::LockGuard<keel::Mutex> lk(mutex_);
    for (keel::usize i = 0u; i < files_.size(); ++i) {
        if (!files_[i].key.matches(key)) continue;
        const auto& vc = files_[i].values;
        for (keel::usize j = 0u; j < vc.size(); ++j) {
            if (vc[j].cache_key == sub_key) {
                out_val = vc[j].value;
                return true;
            }
        }
    }
    return false;
}

void Hdf5InspectDriver::putCachedValue(
    const DataFileStatKey& key,
    keel::StringRef sub_key,
    Value val
) {
    keel::LockGuard<keel::Mutex> lk(mutex_);
    for (keel::usize i = 0u; i < files_.size(); ++i) {
        if (!files_[i].key.matches(key)) continue;
        auto& vc = files_[i].values;
        for (keel::usize j = 0u; j < vc.size(); ++j) {
            if (vc[j].cache_key == sub_key) {
                vc[j].value = keel::move(val);
                return;
            }
        }
        if (vc.size() >= kMaxCachedH5EntriesPerFile) {
            vc.erase(0u);
        }
        vc.push_back(ValueCacheItem{keel::String::from(sub_key), keel::move(val)});
        return;
    }
}

bool Hdf5InspectDriver::tryReadSmallOrJson(
    Engine& engine,
    const FsContext::ResolvedPath& rp,
    const DataFileStatKey& key,
    keel::StringRef ds_path,
    const Hdf5DatasetShape& shape,
    Value& out_data,
    bool& out_has_json,
    Value& out_json
) {
    out_has_json = false;
    const bool is_str = (shape.dt_class == "H5T_STRING");
    const bool can_read_full =
        (shape.dataspace_numel <= kSmallDatasetMaxNumel &&
         shape.dataspace_numel * keel::max<keel::u64>(1u, shape.dt_byte_size) <= kSmallDatasetMaxBytes) ||
        (is_str && shape.dataspace_numel == 1u && shape.dt_byte_size <= kMaxJsonAutoDecodeBytes);
    if (!can_read_full) {
        return false;
    }

    if (!getCachedValue(key, ds_path, out_data)) {
        try {
            out_data = hdf5::h5read(
                Value::fromString(rp.path.as_ref()),
                Value::fromString(ds_path),
                {},
                engine.fsContextMutPtr()
            );
            putCachedValue(key, ds_path, out_data);
        } catch (...) {
            return false;
        }
    }

    keel::String json_text;
    if (extractScalarJsonText(out_data, json_text)) {
        const keel::String jkey = keel::format("$json:{}", ds_path);
        if (getCachedValue(key, jkey.as_ref(), out_json)) {
            out_has_json = true;
        } else {
            try {
                const keel::StringRef trimmed = trimWs(json_text.as_ref());
                Value decoded = io::jsondecode(Value::fromString(trimmed));
                if (decoded.isStruct() || decoded.isCell()) {
                    putCachedValue(key, jkey.as_ref(), decoded);
                    out_json = keel::move(decoded);
                    out_has_json = true;
                }
            } catch (...) {
            }
        }
    }
    return true;
}

bool Hdf5InspectDriver::readProbeHyperslab(
    Engine& engine,
    const FsContext::ResolvedPath& rp,
    const DataFileStatKey& key,
    keel::StringRef ds_path,
    const Hdf5DatasetShape& shape,
    Value& out_probe
) {
    const keel::String pkey = keel::format("$probe:{}", ds_path);
    if (getCachedValue(key, pkey.as_ref(), out_probe)) {
        return true;
    }
    try {
        if (shape.raw_dims.empty() || shape.dataspace_numel <= 6u) {
            out_probe = hdf5::h5read(
                Value::fromString(rp.path.as_ref()),
                Value::fromString(ds_path),
                {},
                engine.fsContextMutPtr()
            );
        } else {
            keel::SmallArray<keel::u64, 8> start;
            keel::SmallArray<keel::u64, 8> count;
            start.resize(shape.raw_dims.size(), 1u);
            count.resize(shape.raw_dims.size(), 1u);
            count[0u] = keel::min<keel::u64>(6u, keel::max<keel::u64>(1u, shape.raw_dims[0u]));
            Value opts[2] = {makeH5IndexRow(start.as_ref()), makeH5IndexRow(count.as_ref())};
            out_probe = hdf5::h5read(
                Value::fromString(rp.path.as_ref()),
                Value::fromString(ds_path),
                keel::ArrayRef<Value>(opts, 2u),
                engine.fsContextMutPtr()
            );
        }
        putCachedValue(key, pkey.as_ref(), out_probe);
        return true;
    } catch (...) {
        return false;
    }
}

WorkspaceVarEntry Hdf5InspectDriver::buildDatasetMeta(
    Engine& engine,
    const FsContext::ResolvedPath& rp,
    const DataFileStatKey& key,
    keel::StringRef h5_path,
    keel::StringRef entry_name,
    StepKind step_kind,
    const Hdf5DatasetShape& shape,
    keel::StringRef compound_member
) {
    Value probe;
    const bool got_probe = readProbeHyperslab(engine, rp, key, h5_path, shape, probe);

    WorkspaceVarEntry entry;
    entry.name = keel::String::from(entry_name);
    entry.step_kind = step_kind;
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
        entry.class_name = keel::String::from("compound");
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

bool Hdf5InspectDriver::resolveTarget(
    Engine& engine,
    const FsContext::ResolvedPath& rp,
    const DataFileStatKey& key,
    keel::ArrayRef<InspectStep> path,
    ResolvedHdf5Node& out_node,
    keel::String& err_out
) {
    out_node = ResolvedHdf5Node{};
    out_node.file_path = rp.path.clone();

    Value root_info;
    if (!ensureRootInfo(engine, rp, key, root_info, err_out)) {
        return false;
    }

    Value cur_owner = keel::move(root_info);
    keel::String cur_path = keel::String::from("/");
    keel::usize idx = 0u;
    bool is_dataset = false;

    while (idx < path.size()) {
        const InspectStep& st = path[idx];
        if (st.kind != StepKind::ChildNode) {
            break;
        }
        const keel::StringRef seg = stripLeadingChar(st.field_name.as_ref(), '/');
        if (seg.empty()) {
            ++idx;
            continue;
        }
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
        ? keel::String::from(keel::path_basename(rp.path.as_ref()))
        : keel::String::from(keel::path_basename(cur_path.as_ref()));
    out_node.sub_root = cur_owner;

    if (idx < path.size()) {
        const InspectStep& st = path[idx];
        if (st.kind == StepKind::DecodedView) {
            if (is_dataset) {
                Hdf5DatasetShape ds_shape;
                keel::discard(readHdf5DatasetShape(cur_owner, ds_shape));
                Value raw_v;
                Value json_v;
                bool has_json = false;
                if (!tryReadSmallOrJson(engine, rp, key, cur_path.as_ref(), ds_shape, raw_v, has_json, json_v) || !has_json) {
                    err_out = keel::format("Dataset '{}' is not valid JSON text", cur_path);
                    return false;
                }
                out_node.kind = Hdf5NodeKind::JsonDataset;
                out_node.sub_root = keel::move(json_v);
                out_node.sub_step_offset = idx + 1u;
                return true;
            }
            const keel::StringRef ds_name = stripLeadingChar(st.field_name.as_ref(), '$');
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
            if (!tryReadSmallOrJson(engine, rp, key, ds_full, ds_shape, raw_v, has_json, json_v) || !has_json) {
                err_out = keel::format("Dataset '{}' is not valid JSON text", ds_full);
                return false;
            }
            out_node.kind = Hdf5NodeKind::JsonDataset;
            out_node.h5_path = keel::String::from(ds_full);
            out_node.display_name = keel::String::from(ds_name);
            out_node.sub_root = keel::move(json_v);
            out_node.sub_step_offset = idx + 1u;
            return true;
        }

        if (st.kind == StepKind::Attribute) {
            const keel::StringRef att_name = stripLeadingChar(st.field_name.as_ref(), '@');
            Value att_val;
            if (!findAttributeValueByName(cur_owner, att_name, att_val)) {
                err_out = keel::format("HDF5 attribute '{}' not found", att_name);
                return false;
            }
            out_node.kind = Hdf5NodeKind::Attribute;
            out_node.display_name = keel::String::from(att_name);
            out_node.sub_root = keel::move(att_val);
            out_node.sub_step_offset = idx + 1u;
            return true;
        }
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
            err_out = keel::format("Invalid sub-path inside HDF5 dataset '{}'", out_node.h5_path);
            return false;
        }
        return true;
    }

    if (idx < path.size()) {
        err_out = keel::format("Unsupported step '{}' inside HDF5 group '{}'", path[idx].field_name, cur_path);
        return false;
    }
    out_node.kind = Hdf5NodeKind::Group;
    return true;
}

bool Hdf5InspectDriver::inspectPath(
    Engine& engine,
    const FsContext::ResolvedPath& rp,
    const DataFileStatKey& key,
    const InspectPathRequest& req,
    InspectPathResponse& out_resp,
    keel::String& err_out
) {
    ResolvedHdf5Node node;
    if (!resolveTarget(engine, rp, key, req.path.as_ref(), node, err_out)) {
        return false;
    }

    out_resp = InspectPathResponse{};
    out_resp.read_only = true;
    out_resp.can_import_to_workspace = true;

    if (node.kind == Hdf5NodeKind::JsonDataset || node.kind == Hdf5NodeKind::Attribute) {
        keel::Array<Value> owners;
        const keel::ArrayRef<InspectStep> rem(
            req.path.data() + node.sub_step_offset,
            req.path.size() - node.sub_step_offset
        );
        const Value* target = resolveSubValueSteps(&node.sub_root, rem, owners, err_out);
        if (!target) {
            return false;
        }
        const keel::StringRef self_name = rem.empty() ? node.display_name.as_ref() : rem.back().field_name.as_ref();
        populateInspectPathFromValue(*target, self_name, req, out_resp);
        out_resp.read_only = true;
        out_resp.can_import_to_workspace = true;
        out_resp.children_can_import = (out_resp.node_kind == InspectNodeKind::StructScalar);
        return true;
    }

    if (node.kind == Hdf5NodeKind::Group) {
        out_resp.node_kind = InspectNodeKind::StructScalar;
        out_resp.children_can_import = true;
        out_resp.primary_column = InspectPrimaryColumn::Children;
        out_resp.self_meta.name = node.display_name.clone();
        out_resp.self_meta.class_name = keel::String::from("group");
        out_resp.self_meta.dtype = WireDType::Struct;
        out_resp.self_meta.kind = VarKind::Struct;
        out_resp.self_meta.step_kind = StepKind::ChildNode;
        out_resp.self_meta.dims.push_back(1u);
        out_resp.self_meta.dims.push_back(1u);
        out_resp.self_meta.numel = 1u;
        out_resp.self_meta.bytes = (node.h5_path == "/") ? key.file_size : 0u;
        out_resp.self_meta.can_drill = true;

        if (const Value* grps = hdf5FieldPtr(node.sub_root, 0u, "Groups"); grps && grps->isStruct()) {
            for (keel::usize i = 0u; i < grps->numel(); ++i) {
                const keel::String full_nm = hdf5FieldAsString(*grps, i, "Name");
                const keel::String child_nm = keel::String::from(keel::path_basename(full_nm.as_ref()));
                const Value* sg = hdf5FieldPtr(*grps, i, "Groups");
                const Value* sd = hdf5FieldPtr(*grps, i, "Datasets");
                const keel::usize n_g = (sg && sg->isStruct()) ? sg->numel() : 0u;
                const keel::usize n_d = (sd && sd->isStruct()) ? sd->numel() : 0u;

                WorkspaceVarEntry e;
                e.name = child_nm.clone();
                e.class_name = keel::String::from("group");
                e.dtype = WireDType::Struct;
                e.kind = VarKind::Struct;
                e.step_kind = StepKind::ChildNode;
                e.dims.push_back(1u);
                e.dims.push_back(1u);
                e.numel = 1u;
                e.can_drill = true;
                e.preview = keel::format("{} group(s), {} dataset(s)", n_g, n_d);
                out_resp.fields.push_back(child_nm.clone());
                out_resp.children.push_back(keel::move(e));
            }
        }

        if (const Value* dsets = hdf5FieldPtr(node.sub_root, 0u, "Datasets"); dsets && dsets->isStruct()) {
            for (keel::usize i = 0u; i < dsets->numel(); ++i) {
                Value ds_elem = cloneStructArrayElem(*dsets, i);
                const keel::String ds_name = hdf5FieldAsString(ds_elem, 0u, "Name");
                keel::String full_buf;
                const keel::StringRef ds_full = joinH5Path(node.h5_path.as_ref(), ds_name.as_ref(), full_buf);

                Hdf5DatasetShape ds_shape;
                keel::discard(readHdf5DatasetShape(ds_elem, ds_shape));
                Value small_val;
                Value json_val;
                bool has_json = false;
                if (tryReadSmallOrJson(engine, rp, key, ds_full, ds_shape, small_val, has_json, json_val)) {
                    WorkspaceVarEntry raw_e = buildVarEntry(ds_name.as_ref(), small_val, VarStatsScope::None);
                    raw_e.step_kind = StepKind::ChildNode;
                    out_resp.fields.push_back(ds_name.clone());
                    out_resp.children.push_back(keel::move(raw_e));
                    if (has_json) {
                        WorkspaceVarEntry json_e = buildVarEntry(ds_name.as_ref(), json_val, VarStatsScope::None);
                        json_e.step_kind = StepKind::DecodedView;
                        out_resp.fields.push_back(ds_name.clone());
                        out_resp.children.push_back(keel::move(json_e));
                    }
                } else {
                    out_resp.fields.push_back(ds_name.clone());
                    out_resp.children.push_back(buildDatasetMeta(
                        engine, rp, key, ds_full, ds_name.as_ref(),
                        StepKind::ChildNode, ds_shape, {}
                    ));
                }
            }
        }

        if (const Value* atts = hdf5FieldPtr(node.sub_root, 0u, "Attributes"); atts && atts->isStruct()) {
            for (keel::usize i = 0u; i < atts->numel(); ++i) {
                const keel::String att_name = hdf5FieldAsString(*atts, i, "Name");
                const Value* vv = hdf5FieldPtr(*atts, i, "Value");
                WorkspaceVarEntry att_e = buildVarEntry(att_name.as_ref(), vv ? *vv : Value::Empty, VarStatsScope::None);
                att_e.step_kind = StepKind::Attribute;
                out_resp.fields.push_back(att_name.clone());
                out_resp.children.push_back(keel::move(att_e));
            }
        }
        return true;
    }

    if (node.shape.is_compound && !node.has_compound_member) {
        out_resp.node_kind = InspectNodeKind::StructScalar;
        out_resp.children_can_import = true;
        out_resp.primary_column = InspectPrimaryColumn::Fields;
        out_resp.self_meta = buildDatasetMeta(
            engine, rp, key, node.h5_path.as_ref(),
            node.display_name.as_ref(), StepKind::ChildNode, node.shape, {}
        );
        Value probe;
        if (readProbeHyperslab(engine, rp, key, node.h5_path.as_ref(), node.shape, probe) &&
            probe.isStruct()) {
            const keel::Array<keel::String> members = structs::fieldNamesInOrder(probe);
            for (keel::usize m = 0u; m < members.size(); ++m) {
                out_resp.fields.push_back(members[m].clone());
                out_resp.children.push_back(buildDatasetMeta(
                    engine, rp, key, node.h5_path.as_ref(),
                    members[m].as_ref(), StepKind::Field, node.shape, members[m].as_ref()
                ));
            }
        }
        if (const Value* atts = hdf5FieldPtr(node.sub_root, 0u, "Attributes"); atts && atts->isStruct()) {
            for (keel::usize i = 0u; i < atts->numel(); ++i) {
                const keel::String att_name = hdf5FieldAsString(*atts, i, "Name");
                const Value* vv = hdf5FieldPtr(*atts, i, "Value");
                WorkspaceVarEntry att_e = buildVarEntry(att_name.as_ref(), vv ? *vv : Value::Empty, VarStatsScope::None);
                att_e.step_kind = StepKind::Attribute;
                out_resp.fields.push_back(att_name.clone());
                out_resp.children.push_back(keel::move(att_e));
            }
        }
        return true;
    }

    out_resp.node_kind = InspectNodeKind::MatrixOrScalar;
    out_resp.self_meta = buildDatasetMeta(
        engine, rp, key, node.h5_path.as_ref(),
        node.display_name.as_ref(),
        node.has_compound_member ? StepKind::Field : StepKind::ChildNode,
        node.shape,
        node.has_compound_member ? node.compound_member.as_ref() : keel::StringRef{}
    );
    return true;
}

bool Hdf5InspectDriver::getVarShape(
    Engine& engine,
    const FsContext::ResolvedPath& rp,
    const DataFileStatKey& key,
    const VarShapeRequest& req,
    VarShapeResponse& out_resp,
    keel::String& err_out
) {
    InspectPathRequest ireq;
    ireq.root = req.root.clone();
    ireq.path = req.path.clone();
    InspectPathResponse iresp;
    if (!inspectPath(engine, rp, key, ireq, iresp, err_out)) {
        return false;
    }
    out_resp.meta = keel::move(iresp.self_meta);
    return true;
}

} // namespace numkit::ide
