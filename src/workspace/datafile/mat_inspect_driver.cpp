#include "workspace/datafile/mat_inspect_driver.hpp"

#include "format/value_format.hpp"
#include "workspace/datafile/hdf5_inspect_driver.hpp"
#include "workspace/var_service.hpp"

#include <keel/arena.h>
#include <keel/format.h>
#include <keel/fs.h>
#include <keel/math.h>
#include <numkit/hdf5.hpp>
#include <numkit/io.hpp>
#include <numkit/value/error.hpp>
#include <numkit/value/struct_ops.hpp>

namespace numkit::ide {

namespace {

inline constexpr keel::usize kMaxCachedMatFiles = 4u;
inline constexpr keel::usize kMaxCachedMatVarsPerFile = 16u;
inline constexpr keel::usize kMaxCachedMatVarBytesPerFile = 32u * 1024u * 1024u;
inline constexpr keel::usize kMatTocPreviewInlineMaxBytes = 2048u;
inline constexpr keel::usize kMat73OutOfCoreThresholdBytes = 512u * 1024u;

[[nodiscard]] bool hasMat5UserblockMagic(keel::ByteRef prefix) noexcept {
    if (prefix.size() < 128u) return false;
    const bool le = (prefix[126u] == keel::as<keel::u8>('I') && prefix[127u] == keel::as<keel::u8>('M'));
    const bool be = (prefix[126u] == keel::as<keel::u8>('M') && prefix[127u] == keel::as<keel::u8>('I'));
    if (!le && !be) return false;
    const keel::u16 ver = le
        ? keel::as<keel::u16>(keel::as<keel::u16>(prefix[124u]) | (keel::as<keel::u16>(prefix[125u]) << 8u))
        : keel::as<keel::u16>((keel::as<keel::u16>(prefix[124u]) << 8u) | keel::as<keel::u16>(prefix[125u]));
    return ver == 0x0100u || ver == 0x0200u;
}

[[nodiscard]] WireDType matClassToWireDType(keel::matfile::MatClass kind, bool is_complex) noexcept {
    using keel::matfile::MatClass;
    if (is_complex && (kind == MatClass::Double || kind == MatClass::Single || kind == MatClass::Sparse)) {
        return WireDType::Complex64;
    }
    switch (kind) {
    case MatClass::Double:
    case MatClass::Sparse:  return WireDType::Float64;
    case MatClass::Single:  return WireDType::Float32;
    case MatClass::Int8:    return WireDType::Int8;
    case MatClass::Uint8:   return WireDType::UInt8;
    case MatClass::Int16:   return WireDType::Int16;
    case MatClass::Uint16:  return WireDType::UInt16;
    case MatClass::Int32:   return WireDType::Int32;
    case MatClass::Uint32:  return WireDType::UInt32;
    case MatClass::Int64:   return WireDType::Int64;
    case MatClass::Uint64:  return WireDType::UInt64;
    case MatClass::Logical: return WireDType::Logical;
    case MatClass::Char:    return WireDType::Char;
    case MatClass::Cell:    return WireDType::Cell;
    case MatClass::Struct:  return WireDType::Struct;
    case MatClass::Object:  return WireDType::Object;
    }
    return WireDType::Float64;
}

[[nodiscard]] VarKind matEntryToVarKind(const keel::matfile::MatVarTocEntry& e) noexcept {
    using keel::matfile::MatClass;
    if (e.kind == MatClass::Struct) return VarKind::Struct;
    if (e.kind == MatClass::Cell) return VarKind::Cell;
    if (e.kind == MatClass::Object) {
        return (e.class_name == "numkit_string") ? VarKind::String : VarKind::Object;
    }
    if (e.dims.size() > 2u) return VarKind::NDArray;
    const keel::usize r = e.rows();
    const keel::usize c = e.cols();
    if (r <= 1u && c <= 1u) return VarKind::Scalar;
    if (r <= 1u || c <= 1u) return VarKind::Vector;
    return VarKind::Matrix;
}

[[nodiscard]] keel::String formatMatTocClassName(const keel::matfile::MatVarTocEntry& e) {
    using keel::matfile::MatClass;
    if (e.kind == MatClass::Object) {
        if (e.class_name == "numkit_string") return keel::String::from("string");
        return e.class_name.empty() ? keel::String::from("object") : e.class_name.clone();
    }
    if (e.kind == MatClass::Sparse) {
        return e.is_complex ? keel::String::from("sparse complex double") : keel::String::from("sparse double");
    }
    keel::StringRef base = "double";
    switch (e.kind) {
    case MatClass::Double:  base = "double"; break;
    case MatClass::Single:  base = "single"; break;
    case MatClass::Int8:    base = "int8"; break;
    case MatClass::Uint8:   base = "uint8"; break;
    case MatClass::Int16:   base = "int16"; break;
    case MatClass::Uint16:  base = "uint16"; break;
    case MatClass::Int32:   base = "int32"; break;
    case MatClass::Uint32:  base = "uint32"; break;
    case MatClass::Int64:   base = "int64"; break;
    case MatClass::Uint64:  base = "uint64"; break;
    case MatClass::Logical: base = "logical"; break;
    case MatClass::Char:    base = "char"; break;
    case MatClass::Cell:    base = "cell"; break;
    case MatClass::Struct:  base = "struct"; break;
    default: break;
    }
    if (e.is_complex) {
        return keel::format("complex {}", base);
    }
    return keel::String::from(base);
}

[[nodiscard]] keel::String formatTocFallbackPreview(const keel::matfile::MatVarTocEntry& e, keel::StringRef cls) {
    if (e.dims.empty() || e.numel() == 0u) {
        return (e.kind == keel::matfile::MatClass::Cell)
            ? keel::String::from("{}")
            : keel::String::from("[]");
    }
    keel::String dims_s;
    for (keel::usize i = 0u; i < e.dims.size(); ++i) {
        if (i > 0u) dims_s.push_back('x');
        keel::format_into(dims_s, "{}", e.dims[i]);
    }
    return keel::format("<{} {}>", dims_s, cls);
}

[[nodiscard]] WorkspaceVarEntry buildEntryFromToc(const keel::matfile::MatVarTocEntry& e) {
    WorkspaceVarEntry out;
    out.name = e.name.clone();
    out.class_name = formatMatTocClassName(e);
    out.dtype = matClassToWireDType(e.kind, e.is_complex);
    out.kind = matEntryToVarKind(e);
    out.step_kind = StepKind::Field;
    out.can_drill = true;
    out.numel = keel::as<keel::u64>(e.numel());
    out.bytes = keel::as<keel::u64>(e.approx_uncompressed_bytes);
    for (keel::usize i = 0u; i < e.dims.size(); ++i) {
        out.dims.push_back(keel::as<keel::u64>(e.dims[i]));
    }
    if (out.dims.empty()) {
        out.dims.push_back(0u);
        out.dims.push_back(0u);
    }
    out.preview = formatTocFallbackPreview(e, out.class_name.as_ref());
    return out;
}

[[nodiscard]] keel::matfile::MatToc cloneMatToc(const keel::matfile::MatToc& src) {
    keel::matfile::MatToc dst;
    dst.header_text = src.header_text.clone();
    dst.version = src.version;
    dst.big_endian = src.big_endian;
    dst.vars.reserve(src.vars.size());
    for (keel::usize i = 0u; i < src.vars.size(); ++i) {
        const auto& s = src.vars[i];
        keel::matfile::MatVarTocEntry d;
        d.name = s.name.clone();
        d.kind = s.kind;
        d.is_complex = s.is_complex;
        d.class_name = s.class_name.clone();
        d.dims = s.dims.clone();
        d.approx_uncompressed_bytes = s.approx_uncompressed_bytes;
        d.file_offset = s.file_offset;
        d.byte_len = s.byte_len;
        dst.vars.push_back(keel::move(d));
    }
    return dst;
}

[[nodiscard]] bool canStreamMat73NumericHyperslab(
    const keel::matfile::MatToc& toc,
    const keel::matfile::MatVarTocEntry& entry,
    keel::ArrayRef<InspectStep> path
) noexcept {
    return toc.version == keel::matfile::MatVersion::V73 &&
           path.size() == 1u &&
           keel::matfile::class_is_numeric(entry.kind) &&
           !entry.is_complex &&
           entry.numel() > 0u &&
           entry.approx_uncompressed_bytes >= kMat73OutOfCoreThresholdBytes;
}

[[nodiscard]] keel::StringRef matVersionLabel(keel::matfile::MatVersion v) noexcept {
    switch (v) {
    case keel::matfile::MatVersion::V4:  return "matfile (v4)";
    case keel::matfile::MatVersion::V6:  return "matfile (v6)";
    case keel::matfile::MatVersion::V7:  return "matfile (v7)";
    case keel::matfile::MatVersion::V73: return "matfile (v7.3)";
    }
    return "matfile";
}

} // namespace

void MatInspectDriver::appendSupportedFormats(keel::Array<WireDataFormatInfo>& out) const {
    WireDataFormatInfo info;
    info.extension = keel::String::from("mat");
    info.badge = keel::String::from("MAT");
    info.type_label = keel::String::from("MAT Data File");
    info.category = WireDataFormatCategory::Container;
    out.push_back(keel::move(info));
}

bool MatInspectDriver::matchesFormat(
    keel::StringRef ext_lower,
    keel::ByteRef magic_prefix
) const noexcept {
    if (ext_lower == "mat") {
        return true;
    }
    if (ext_lower == "h5" || ext_lower == "hdf5" || ext_lower == "nde") {
        return false;
    }
    return hasMat5UserblockMagic(magic_prefix);
}

void MatInspectDriver::invalidateAll() noexcept {
    keel::LockGuard<keel::Mutex> lk(mutex_);
    files_.clear();
}

bool MatInspectDriver::ensureToc(
    const FsContext::ResolvedPath& rp,
    const DataFileStatKey& key,
    keel::matfile::MatToc& out_toc,
    keel::String& err_out
) {
    {
        keel::LockGuard<keel::Mutex> lk(mutex_);
        for (keel::usize i = 0u; i < files_.size(); ++i) {
            if (files_[i].key.matches(key)) {
                out_toc = cloneMatToc(files_[i].toc);
                return true;
            }
        }
    }

    keel::UniquePtr<keel::ByteReader> reader;
    try {
        reader = rp.fs->openRead(rp.path.as_ref());
    } catch (...) {
        err_out = keel::format("Failed to open MAT file '{}'", rp.path);
        return false;
    }
    if (!reader || reader->size() < 8u) {
        err_out = keel::String::from("MAT file is empty or truncated");
        return false;
    }

    keel::matfile::MatReadOptions ropts;
    ropts.max_rank = keel::as<keel::usize>(Dims::kMaxRank);
    auto toc_res = keel::matfile::read_toc(*reader, ropts);
    if (!toc_res.is_ok()) {
        err_out = keel::format("Invalid or unsupported MAT file '{}'", keel::path_basename(rp.path.as_ref()));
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
        if (files_.size() >= kMaxCachedMatFiles) {
            files_.erase(0u);
        }
        CachedMatFile entry;
        entry.key = key.clone();
        entry.toc = cloneMatToc(toc_res.value());
        files_.push_back(keel::move(entry));
    }

    out_toc = keel::move(toc_res.value());
    return true;
}

bool MatInspectDriver::loadSingleVariable(
    Engine& engine,
    const FsContext::ResolvedPath& rp,
    const DataFileStatKey& key,
    keel::StringRef var_name,
    keel::usize approx_bytes,
    Value& out_val,
    keel::String& err_out
) {
    {
        keel::LockGuard<keel::Mutex> lk(mutex_);
        for (keel::usize i = 0u; i < files_.size(); ++i) {
            if (!files_[i].key.matches(key)) continue;
            auto& vars = files_[i].vars;
            for (keel::usize j = 0u; j < vars.size(); ++j) {
                if (vars[j].name == var_name) {
                    out_val = vars[j].value;
                    return true;
                }
            }
        }
    }

    try {
        const keel::StringRef names[1] = {var_name};
        Value loaded = io::loadMat(
            rp.path.as_ref(),
            keel::ArrayRef<keel::StringRef>(names, 1u),
            engine.fsContextMutPtr(),
            engine.allocator()
        );
        if (!loaded.isStruct() || !structs::hasField(loaded, var_name)) {
            err_out = keel::format("Variable '{}' not found in MAT file", var_name);
            return false;
        }
        out_val = structs::field(loaded, var_name);
    } catch (const Error& e) {
        err_out = keel::String::from(e.message());
        return false;
    } catch (...) {
        err_out = keel::format("Failed to decode variable '{}'", var_name);
        return false;
    }

    if (approx_bytes <= kMaxCachedMatVarBytesPerFile) {
        keel::LockGuard<keel::Mutex> lk(mutex_);
        for (keel::usize i = 0u; i < files_.size(); ++i) {
            if (!files_[i].key.matches(key)) continue;
            auto& cf = files_[i];
            while (!cf.vars.empty() &&
                   (cf.vars.size() >= kMaxCachedMatVarsPerFile ||
                    cf.cached_var_bytes + approx_bytes > kMaxCachedMatVarBytesPerFile)) {
                cf.cached_var_bytes = (cf.cached_var_bytes >= cf.vars[0u].approx_bytes)
                    ? (cf.cached_var_bytes - cf.vars[0u].approx_bytes)
                    : 0u;
                cf.vars.erase(0u);
            }
            CachedVarValue item;
            item.name = keel::String::from(var_name);
            item.approx_bytes = approx_bytes;
            item.value = out_val;
            cf.cached_var_bytes += approx_bytes;
            cf.vars.push_back(keel::move(item));
            break;
        }
    }
    return true;
}

bool MatInspectDriver::inspectPath(
    Engine& engine,
    const FsContext::ResolvedPath& rp,
    const DataFileStatKey& key,
    const InspectPathRequest& req,
    InspectPathResponse& out_resp,
    keel::String& err_out
) {
    keel::matfile::MatToc toc;
    if (!ensureToc(rp, key, toc, err_out)) {
        return false;
    }

    if (req.path.empty()) {
        out_resp = InspectPathResponse{};
        out_resp.node_kind = InspectNodeKind::StructScalar;
        out_resp.read_only = true;
        out_resp.can_import_to_workspace = !toc.vars.empty();
        out_resp.children_can_import = true;
        out_resp.primary_column = InspectPrimaryColumn::Variables;

        out_resp.self_meta.name = keel::String::from(keel::path_basename(rp.path.as_ref()));
        out_resp.self_meta.class_name = keel::String::from(matVersionLabel(toc.version));
        out_resp.self_meta.dtype = WireDType::Struct;
        out_resp.self_meta.kind = VarKind::Struct;
        out_resp.self_meta.dims.push_back(1u);
        out_resp.self_meta.dims.push_back(1u);
        out_resp.self_meta.numel = 1u;
        out_resp.self_meta.bytes = key.file_size;
        out_resp.self_meta.can_drill = true;
        out_resp.self_meta.preview = keel::format("{} variable(s)", toc.vars.size());

        const bool inline_small = (toc.vars.size() <= 64u);
        const bool want_stats =
            (req.stats_target == InspectStatsTarget::StructOnly ||
             req.stats_target == InspectStatsTarget::StructAndCell) &&
            (req.stats_scope != VarStatsScope::None);
        keel::usize stats_budget = kInspectChildrenStatsBudget;

        out_resp.fields.reserve(toc.vars.size());
        out_resp.children.reserve(toc.vars.size());
        for (keel::usize i = 0u; i < toc.vars.size(); ++i) {
            const auto& v = toc.vars[i];
            out_resp.fields.push_back(v.name.clone());
            if (inline_small && v.approx_uncompressed_bytes <= kMatTocPreviewInlineMaxBytes) {
                Value small_v;
                keel::String dummy_err;
                if (loadSingleVariable(engine, rp, key, v.name.as_ref(), v.approx_uncompressed_bytes, small_v, dummy_err)) {
                    const keel::usize n = small_v.numel();
                    const bool do_st = want_stats && n > 0u && n <= kInlineStatsMaxNumel && n <= stats_budget;
                    if (do_st) stats_budget -= n;
                    WorkspaceVarEntry built = buildVarEntry(
                        v.name.as_ref(),
                        small_v,
                        do_st ? req.stats_scope : VarStatsScope::None
                    );
                    built.step_kind = StepKind::Field;
                    out_resp.children.push_back(keel::move(built));
                    continue;
                }
            }
            out_resp.children.push_back(buildEntryFromToc(v));
        }
        return true;
    }

    const InspectStep& first = req.path[0u];
    if (first.kind != StepKind::Field && first.kind != StepKind::ChildNode) {
        err_out = keel::String::from("MAT file root step must select a variable name");
        return false;
    }

    const auto toc_entry = toc.find(first.field_name.as_ref());
    if (!toc_entry.has_value()) {
        err_out = keel::format("Variable '{}' not found in MAT file", first.field_name);
        return false;
    }

    // Out-of-core MAT v7.3 hyperslab fast-path for large dense numeric matrices
    if (canStreamMat73NumericHyperslab(toc, *toc_entry, req.path.as_ref())) {
        out_resp = InspectPathResponse{};
        out_resp.node_kind = InspectNodeKind::MatrixOrScalar;
        out_resp.read_only = true;
        out_resp.can_import_to_workspace = true;
        out_resp.self_meta = buildEntryFromToc(*toc_entry);
        return true;
    }

    Value root_val;
    if (!loadSingleVariable(
            engine, rp, key, toc_entry->name.as_ref(),
            toc_entry->approx_uncompressed_bytes, root_val, err_out)) {
        return false;
    }

    keel::Array<Value> owners;
    const keel::ArrayRef<InspectStep> rem(req.path.data() + 1u, req.path.size() - 1u);
    const Value* target = resolveSubValueSteps(&root_val, rem, owners, err_out);
    if (!target) {
        return false;
    }

    const keel::StringRef self_name = rem.empty()
        ? toc_entry->name.as_ref()
        : rem.back().field_name.as_ref();
    populateInspectPathFromValue(*target, self_name, req, out_resp);
    out_resp.read_only = true;
    out_resp.can_import_to_workspace = true;
    out_resp.children_can_import = (out_resp.node_kind == InspectNodeKind::StructScalar);
    return true;
}

bool MatInspectDriver::getVarShape(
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

bool MatInspectDriver::getVarTile(
    Engine& engine,
    const FsContext::ResolvedPath& rp,
    const DataFileStatKey& key,
    const VarTileRequest& req,
    VarTileResponse& out_resp,
    keel::String& err_out
) {
    if (req.path.empty()) {
        err_out = keel::String::from("MAT root table of contents is not a tileable matrix");
        return false;
    }

    keel::matfile::MatToc toc;
    if (!ensureToc(rp, key, toc, err_out)) {
        return false;
    }
    const auto toc_entry = toc.find(req.path[0u].field_name.as_ref());
    if (!toc_entry.has_value()) {
        err_out = keel::format("Variable '{}' not found in MAT file", req.path[0u].field_name);
        return false;
    }

    // Out-of-core 64x64 HDF5 hyperslab tiling for large MAT v7.3 dense numeric datasets
    if (canStreamMat73NumericHyperslab(toc, *toc_entry, req.path.as_ref())) {
        const keel::String h5_ds_path = keel::format("/{}", toc_entry->name);
        keel::SmallArray<keel::u64, 8> raw_dims;
        for (keel::usize i = 0u; i < toc_entry->dims.size(); ++i) {
            raw_dims.push_back(keel::as<keel::u64>(toc_entry->dims[i]));
        }
        return readHdf5DatasetHyperslabTile(
            engine,
            rp.path.as_ref(),
            h5_ds_path.as_ref(),
            raw_dims.as_ref(),
            req,
            out_resp,
            err_out
        );
    }

    Value root_val;
    if (!loadSingleVariable(
            engine, rp, key, toc_entry->name.as_ref(),
            toc_entry->approx_uncompressed_bytes, root_val, err_out)) {
        return false;
    }
    keel::Array<Value> owners;
    const keel::ArrayRef<InspectStep> rem(req.path.data() + 1u, req.path.size() - 1u);
    const Value* target = resolveSubValueSteps(&root_val, rem, owners, err_out);
    if (!target) {
        return false;
    }
    populateVarTileFromValue(*target, req, out_resp);
    return true;
}

bool MatInspectDriver::getVarStats(
    Engine& engine,
    const FsContext::ResolvedPath& rp,
    const DataFileStatKey& key,
    const VarStatsRequest& req,
    VarStatsResponse& out_resp,
    keel::String& err_out
) {
    out_resp = VarStatsResponse{};
    if (req.scope == VarStatsScope::None || req.path.empty()) {
        return true;
    }

    keel::matfile::MatToc toc;
    if (!ensureToc(rp, key, toc, err_out)) {
        return false;
    }
    const auto toc_entry = toc.find(req.path[0u].field_name.as_ref());
    if (!toc_entry.has_value()) {
        err_out = keel::format("Variable '{}' not found in MAT file", req.path[0u].field_name);
        return false;
    }

    if (canStreamMat73NumericHyperslab(toc, *toc_entry, req.path.as_ref())) {
        const keel::String h5_ds_path = keel::format("/{}", toc_entry->name);
        keel::SmallArray<keel::u64, 8> raw_dims;
        for (keel::usize i = 0u; i < toc_entry->dims.size(); ++i) {
            raw_dims.push_back(keel::as<keel::u64>(toc_entry->dims[i]));
        }
        return readHdf5DatasetHyperslabStats(
            engine,
            rp.path.as_ref(),
            h5_ds_path.as_ref(),
            raw_dims.as_ref(),
            req,
            out_resp,
            err_out
        );
    }

    Value root_val;
    if (!loadSingleVariable(
            engine, rp, key, toc_entry->name.as_ref(),
            toc_entry->approx_uncompressed_bytes, root_val, err_out)) {
        return false;
    }
    keel::Array<Value> owners;
    const keel::ArrayRef<InspectStep> rem(req.path.data() + 1u, req.path.size() - 1u);
    const Value* target = resolveSubValueSteps(&root_val, rem, owners, err_out);
    if (!target) {
        return false;
    }

    const bool want_slice = !req.slice.isDefault() || req.page >= 0;
    if (want_slice) {
        const keel::u64 fallback_page = (req.page >= 0) ? keel::as<keel::u64>(req.page) : 0u;
        const SliceLayout lay = computeSliceLayout(target->dims(), req.slice, fallback_page);
        out_resp.stats = computeVarStatsStrided(
            *target,
            lay.base_off,
            lay.total_rows,
            lay.row_stride,
            lay.total_cols,
            lay.col_stride,
            false,
            req.scope
        );
    } else {
        out_resp.stats = computeVarStatsRange(*target, 0u, target->numel(), false, req.scope);
    }
    return true;
}

bool MatInspectDriver::importNode(
    Engine& engine,
    const FsContext::ResolvedPath& rp,
    const DataFileStatKey& key,
    const ImportInspectedNodeRequest& req,
    ImportInspectedNodeResponse& out_resp
) {
    out_resp = ImportInspectedNodeResponse{};

    if (req.path.empty()) {
        try {
            Value all = io::loadMat(rp.path.as_ref(), {}, engine.fsContextMutPtr(), engine.allocator());
            if (!all.isStruct()) {
                out_resp.ok = false;
                out_resp.error_msg = keel::String::from("MAT file produced no struct payload");
                return false;
            }
            const keel::Array<keel::String> names = structs::fieldNamesInOrder(all);
            for (keel::usize i = 0u; i < names.size(); ++i) {
                Value v = structs::field(all, names[i].as_ref());
                engine.setVariable(names[i].as_ref(), keel::move(v));
                out_resp.imported_vars.push_back(names[i].clone());
            }
            out_resp.ok = true;
            out_resp.status_msg = keel::format(
                "Loaded {} variable(s) from '{}'",
                out_resp.imported_vars.size(),
                keel::path_basename(rp.path.as_ref())
            );
            return true;
        } catch (const Error& e) {
            out_resp.ok = false;
            out_resp.error_msg = keel::String::from(e.message());
            return false;
        } catch (...) {
            out_resp.ok = false;
            out_resp.error_msg = keel::format("Failed to load MAT file '{}'", rp.path);
            return false;
        }
    }

    keel::matfile::MatToc toc;
    keel::String err;
    if (!ensureToc(rp, key, toc, err)) {
        out_resp.ok = false;
        out_resp.error_msg = keel::move(err);
        return false;
    }
    const auto toc_entry = toc.find(req.path[0u].field_name.as_ref());
    if (!toc_entry.has_value()) {
        out_resp.ok = false;
        out_resp.error_msg = keel::format("Variable '{}' not found in MAT file", req.path[0u].field_name);
        return false;
    }

    Value root_val;
    if (!loadSingleVariable(
            engine, rp, key, toc_entry->name.as_ref(),
            toc_entry->approx_uncompressed_bytes, root_val, err)) {
        out_resp.ok = false;
        out_resp.error_msg = keel::move(err);
        return false;
    }

    keel::Array<Value> owners;
    const keel::ArrayRef<InspectStep> rem(req.path.data() + 1u, req.path.size() - 1u);
    const Value* target = resolveSubValueSteps(&root_val, rem, owners, err);
    if (!target) {
        out_resp.ok = false;
        out_resp.error_msg = keel::move(err);
        return false;
    }

    keel::String dst_name;
    if (!req.target_var_name.empty()) {
        dst_name = sanitizeImportIdentifier(req.target_var_name.as_ref(), toc_entry->name.as_ref());
    } else if (rem.empty()) {
        dst_name = sanitizeImportIdentifier(toc_entry->name.as_ref(), "mat_var");
    } else {
        keel::StringRef leaf_raw = toc_entry->name.as_ref();
        for (keel::usize i = rem.size(); i > 0u; --i) {
            if (!rem[i - 1u].field_name.empty()) {
                leaf_raw = rem[i - 1u].field_name.as_ref();
                break;
            }
        }
        dst_name = sanitizeImportIdentifier(leaf_raw, toc_entry->name.as_ref());
    }

    Value copy = *target;
    engine.setVariable(dst_name.as_ref(), keel::move(copy));
    out_resp.ok = true;
    out_resp.imported_vars.push_back(dst_name.clone());
    out_resp.status_msg = keel::format(
        "Imported '{}' from '{}'",
        dst_name,
        keel::path_basename(rp.path.as_ref())
    );
    return true;
}

} // namespace numkit::ide
