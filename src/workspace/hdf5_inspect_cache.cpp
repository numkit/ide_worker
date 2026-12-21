#include "workspace/hdf5_inspect_service.hpp"

#include <keel/arena.h>
#include <keel/format.h>
#include <keel/fs.h>
#include <keel/math.h>
#include <keel/sync.h>
#include <numkit/hdf5.hpp>
#include <numkit/io.hpp>
#include <numkit/value/coercions.hpp>
#include <numkit/value/string_ops.hpp>
#include <numkit/value/struct_ops.hpp>

namespace numkit::ide {

namespace {

inline constexpr keel::usize kMaxCachedFiles = 4u;
inline constexpr keel::usize kMaxCachedEntriesPerFile = 24u;
inline constexpr keel::u64 kSmallDatasetMaxNumel = 256u;
inline constexpr keel::u64 kSmallDatasetMaxBytes = 512u * 1024u;
inline constexpr keel::usize kMaxJsonAutoDecodeBytes = 4u * 1024u * 1024u;

struct Hdf5ValueCacheItem {
    keel::String key{};
    Value value{};
};

struct Hdf5FileCacheEntry {
    keel::String norm_path{};
    keel::u64 file_size = 0u;
    keel::i64 mtime_ns = 0;
    Value root_info{};
    keel::Array<Hdf5ValueCacheItem> value_cache{};
};

struct Hdf5CacheStore {
    keel::Mutex mutex{};
    keel::Array<Hdf5FileCacheEntry> entries{};
};

Hdf5CacheStore& hdf5Cache() {
    static Hdf5CacheStore s_store;
    return s_store;
}

[[nodiscard]] keel::StringRef trimWhitespace(keel::StringRef s) noexcept {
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
    const keel::StringRef t = trimWhitespace(out_text.as_ref());
    if (t.size() < 2u) {
        return false;
    }
    const char f = t[0u];
    const char b = t[t.size() - 1u];
    return (f == '{' && b == '}') || (f == '[' && b == ']');
}

} // namespace

keel::String valueFieldAsString(const Value& st, keel::usize elem_idx, keel::StringRef field_name) {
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

const Value* valueFieldPtr(const Value& st, keel::usize elem_idx, keel::StringRef field_name) {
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
    const Value* dt = valueFieldPtr(ds_info, 0u, "Datatype");
    const Value* dsp = valueFieldPtr(ds_info, 0u, "Dataspace");
    if (!dt || !dsp) {
        return false;
    }
    keel::ArenaTemp scratch = keel::get_scratch();
    out.dt_class = valueFieldAsString(*dt, 0u, "Class");
    if (const Value* sz = valueFieldPtr(*dt, 0u, "Size"); sz && sz->isNumeric() && !sz->isEmpty()) {
        const auto sz_d = coerce::viewDouble(*sz, scratch);
        if (!sz_d.empty()) {
            out.dt_byte_size = keel::as<keel::u64>(keel::max(0.0, sz_d[0u]));
        }
    }
    out.is_compound = (out.dt_class == "H5T_COMPOUND");
    out.is_byte_packed = (out.dt_class == "H5T_OPAQUE" || out.dt_class == "H5T_BITFIELD");
    out.space_type = valueFieldAsString(*dsp, 0u, "Type");

    if (out.space_type == "null") {
        out.dataspace_numel = 0u;
    } else if (out.space_type == "scalar") {
        out.dataspace_numel = 1u;
        out.display_dims.push_back(1u);
        out.display_dims.push_back(1u);
    } else {
        const Value* sv = valueFieldPtr(*dsp, 0u, "Size");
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

bool ensureCachedRootInfo(
    Engine& engine,
    keel::StringRef file_path,
    Value& out_root_copy,
    keel::String& err_out
) {
    const keel::String norm = keel::path_normalize(file_path);
    keel::u64 cur_size = 0u;
    keel::i64 cur_mtime = 0;
    const auto st_res = keel::fs_stat(norm.as_ref());
    if (st_res.is_ok()) {
        cur_size = st_res.value().size;
        cur_mtime = st_res.value().mtime_ns;
    }

    Hdf5CacheStore& store = hdf5Cache();
    {
        keel::LockGuard<keel::Mutex> lk(store.mutex);
        for (keel::usize i = 0u; i < store.entries.size(); ++i) {
            Hdf5FileCacheEntry& e = store.entries[i];
            if (e.norm_path == norm && e.file_size == cur_size && e.mtime_ns == cur_mtime && !e.root_info.isEmpty()) {
                out_root_copy = e.root_info;
                return true;
            }
        }
    }

    Value info;
    try {
        info = hdf5::h5info(Value::fromString(norm.as_ref()), Value(), {}, engine.fsContextMutPtr());
    } catch (const Error& e) {
        err_out = keel::String::from(e.message());
        return false;
    } catch (...) {
        err_out = keel::format("Failed to open HDF5 file '{}'", norm);
        return false;
    }

    {
        keel::LockGuard<keel::Mutex> lk(store.mutex);
        for (keel::usize i = 0u; i < store.entries.size(); ++i) {
            if (store.entries[i].norm_path == norm) {
                store.entries.erase(i);
                break;
            }
        }
        if (store.entries.size() >= kMaxCachedFiles) {
            store.entries.erase(0u);
        }
        Hdf5FileCacheEntry entry;
        entry.norm_path = norm.clone();
        entry.file_size = cur_size;
        entry.mtime_ns = cur_mtime;
        entry.root_info = info;
        store.entries.push_back(keel::move(entry));
    }

    out_root_copy = keel::move(info);
    return true;
}

bool getCachedHdf5SmallValue(Engine& engine, keel::StringRef file_path, keel::StringRef h5_path, Value& out_val) {
    keel::unused(engine);
    const keel::String norm = keel::path_normalize(file_path);
    Hdf5CacheStore& store = hdf5Cache();
    keel::LockGuard<keel::Mutex> lk(store.mutex);
    for (keel::usize i = 0u; i < store.entries.size(); ++i) {
        if (store.entries[i].norm_path != norm) continue;
        const auto& vc = store.entries[i].value_cache;
        for (keel::usize j = 0u; j < vc.size(); ++j) {
            if (vc[j].key == h5_path) {
                out_val = vc[j].value;
                return true;
            }
        }
    }
    return false;
}

void putCachedHdf5SmallValue(Engine& engine, keel::StringRef file_path, keel::StringRef h5_path, Value val) {
    keel::unused(engine);
    const keel::String norm = keel::path_normalize(file_path);
    Hdf5CacheStore& store = hdf5Cache();
    keel::LockGuard<keel::Mutex> lk(store.mutex);
    for (keel::usize i = 0u; i < store.entries.size(); ++i) {
        if (store.entries[i].norm_path != norm) continue;
        auto& vc = store.entries[i].value_cache;
        for (keel::usize j = 0u; j < vc.size(); ++j) {
            if (vc[j].key == h5_path) {
                vc[j].value = keel::move(val);
                return;
            }
        }
        if (vc.size() >= kMaxCachedEntriesPerFile) {
            vc.erase(0u);
        }
        vc.push_back(Hdf5ValueCacheItem{keel::String::from(h5_path), keel::move(val)});
        return;
    }
}

bool tryReadSmallOrJson(
    Engine& engine,
    keel::StringRef file_path,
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

    if (!getCachedHdf5SmallValue(engine, file_path, ds_path, out_data)) {
        try {
            out_data = hdf5::h5read(Value::fromString(file_path), Value::fromString(ds_path), {}, engine.fsContextMutPtr());
            putCachedHdf5SmallValue(engine, file_path, ds_path, out_data);
        } catch (...) {
            return false;
        }
    }

    keel::String json_text;
    if (extractScalarJsonText(out_data, json_text)) {
        const keel::String jkey = keel::format("@json:{}", ds_path);
        if (getCachedHdf5SmallValue(engine, file_path, jkey.as_ref(), out_json)) {
            out_has_json = true;
        } else {
            try {
                const keel::StringRef trimmed = trimWhitespace(json_text.as_ref());
                Value decoded = io::jsondecode(Value::fromString(trimmed));
                if (decoded.isStruct() || decoded.isCell()) {
                    putCachedHdf5SmallValue(engine, file_path, jkey.as_ref(), decoded);
                    out_json = keel::move(decoded);
                    out_has_json = true;
                }
            } catch (...) {
            }
        }
    }
    return true;
}

bool readProbeHyperslab(
    Engine& engine,
    keel::StringRef file_path,
    keel::StringRef ds_path,
    const Hdf5DatasetShape& shape,
    Value& out_probe
) {
    const keel::String pkey = keel::format("@probe:{}", ds_path);
    if (getCachedHdf5SmallValue(engine, file_path, pkey.as_ref(), out_probe)) {
        return true;
    }
    try {
        if (shape.raw_dims.empty() || shape.dataspace_numel <= 6u) {
            out_probe = hdf5::h5read(Value::fromString(file_path), Value::fromString(ds_path), {}, engine.fsContextMutPtr());
        } else {
            keel::SmallArray<keel::u64, 8> start;
            keel::SmallArray<keel::u64, 8> count;
            start.resize(shape.raw_dims.size(), 1u);
            count.resize(shape.raw_dims.size(), 1u);
            count[0u] = keel::min<keel::u64>(6u, keel::max<keel::u64>(1u, shape.raw_dims[0u]));
            Value opts[2] = {makeH5IndexRow(start.as_ref()), makeH5IndexRow(count.as_ref())};
            out_probe = hdf5::h5read(
                Value::fromString(file_path),
                Value::fromString(ds_path),
                keel::ArrayRef<Value>(opts, 2u),
                engine.fsContextMutPtr()
            );
        }
        putCachedHdf5SmallValue(engine, file_path, pkey.as_ref(), out_probe);
        return true;
    } catch (...) {
        return false;
    }
}

} // namespace numkit::ide
