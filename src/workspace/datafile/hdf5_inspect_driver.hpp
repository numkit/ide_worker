#pragma once

#include "workspace/datafile/datafile_inspector.hpp"

#include <keel/array.h>
#include <keel/core.h>
#include <keel/small_array.h>
#include <keel/string.h>
#include <keel/sync.h>
#include <numkit/value/value.hpp>

namespace numkit::ide {

enum class Hdf5NodeKind : keel::u8 {
    Group = 0u,
    Dataset = 1u,
    JsonDataset = 2u,
    Attribute = 3u,
};

struct Hdf5DatasetShape {
    keel::SmallArray<keel::u64, 8> raw_dims{};     // HDF5 Dataspace.Size (column-major from h5info)
    keel::SmallArray<keel::u64, 8> display_dims{}; // Dimensions shown in Inspector (e.g. [N, 1] for 1D)
    keel::String dt_class{};
    keel::u64 dt_byte_size = 0u;
    keel::u64 dataspace_numel = 0u;
    keel::String space_type{};
    bool is_compound = false;
    bool is_byte_packed = false; // H5T_OPAQUE or H5T_BITFIELD
};

struct ResolvedHdf5Node {
    Hdf5NodeKind kind = Hdf5NodeKind::Group;
    keel::String file_path{};
    keel::String h5_path{};
    keel::String display_name{};
    Value sub_root{};
    keel::usize sub_step_offset = 0u;
    Hdf5DatasetShape shape{};
    bool has_compound_member = false;
    keel::String compound_member{};
};

[[nodiscard]] Value makeH5IndexRow(keel::ArrayRef<keel::u64> vals);
[[nodiscard]] bool readHdf5DatasetShape(const Value& ds_info, Hdf5DatasetShape& out);
[[nodiscard]] keel::String hdf5FieldAsString(const Value& st, keel::usize elem_idx, keel::StringRef field_name);
[[nodiscard]] const Value* hdf5FieldPtr(const Value& st, keel::usize elem_idx, keel::StringRef field_name);

/// Shared out-of-core HDF5 64x64 hyperslab tile reader (reused by both `Hdf5InspectDriver` and `MatInspectDriver` v7.3).
[[nodiscard]] bool readHdf5DatasetHyperslabTile(
    Engine& engine,
    keel::StringRef file_path,
    keel::StringRef h5_ds_path,
    keel::ArrayRef<keel::u64> raw_dims,
    const VarTileRequest& treq,
    VarTileResponse& out_resp,
    keel::String& err_out,
    bool is_byte_packed = false,
    keel::u64 dt_byte_size = 0u,
    keel::StringRef compound_member = {}
);

/// Shared out-of-core HDF5 hyperslab statistics reader (decimated automatically when > 2M elements).
[[nodiscard]] bool readHdf5DatasetHyperslabStats(
    Engine& engine,
    keel::StringRef file_path,
    keel::StringRef h5_ds_path,
    keel::ArrayRef<keel::u64> raw_dims,
    const VarStatsRequest& sreq,
    VarStatsResponse& out_resp,
    keel::String& err_out,
    bool is_byte_packed = false,
    keel::u64 dt_byte_size = 0u,
    keel::StringRef compound_member = {}
);

class Hdf5InspectDriver final : public IDataFileInspectDriver {
public:
    Hdf5InspectDriver() = default;
    ~Hdf5InspectDriver() override = default;

    void appendSupportedFormats(keel::Array<WireDataFormatInfo>& out) const override;

    [[nodiscard]] bool matchesFormat(
        keel::StringRef ext_lower,
        keel::ByteRef magic_prefix
    ) const noexcept override;

    void invalidateAll() noexcept override;

    [[nodiscard]] bool inspectPath(
        Engine& engine,
        const FsContext::ResolvedPath& rp,
        const DataFileStatKey& key,
        const InspectPathRequest& req,
        InspectPathResponse& out_resp,
        keel::String& err_out
    ) override;

    [[nodiscard]] bool getVarShape(
        Engine& engine,
        const FsContext::ResolvedPath& rp,
        const DataFileStatKey& key,
        const VarShapeRequest& req,
        VarShapeResponse& out_resp,
        keel::String& err_out
    ) override;

    [[nodiscard]] bool getVarTile(
        Engine& engine,
        const FsContext::ResolvedPath& rp,
        const DataFileStatKey& key,
        const VarTileRequest& req,
        VarTileResponse& out_resp,
        keel::String& err_out
    ) override;

    [[nodiscard]] bool getVarStats(
        Engine& engine,
        const FsContext::ResolvedPath& rp,
        const DataFileStatKey& key,
        const VarStatsRequest& req,
        VarStatsResponse& out_resp,
        keel::String& err_out
    ) override;

    [[nodiscard]] bool importNode(
        Engine& engine,
        const FsContext::ResolvedPath& rp,
        const DataFileStatKey& key,
        const ImportInspectedNodeRequest& req,
        ImportInspectedNodeResponse& out_resp
    ) override;

private:
    struct ValueCacheItem {
        keel::String cache_key{};
        Value value{};
    };

    struct FileCacheEntry {
        DataFileStatKey key{};
        Value root_info{};
        keel::Array<ValueCacheItem> values{};
    };

    [[nodiscard]] bool ensureRootInfo(
        Engine& engine,
        const FsContext::ResolvedPath& rp,
        const DataFileStatKey& key,
        Value& out_root_info,
        keel::String& err_out
    );

    [[nodiscard]] bool getCachedValue(
        const DataFileStatKey& key,
        keel::StringRef sub_key,
        Value& out_val
    ) const;

    void putCachedValue(
        const DataFileStatKey& key,
        keel::StringRef sub_key,
        Value val
    );

    [[nodiscard]] bool tryReadSmallOrJson(
        Engine& engine,
        const FsContext::ResolvedPath& rp,
        const DataFileStatKey& key,
        keel::StringRef ds_path,
        const Hdf5DatasetShape& shape,
        Value& out_data,
        bool& out_has_json,
        Value& out_json
    );

    [[nodiscard]] bool readProbeHyperslab(
        Engine& engine,
        const FsContext::ResolvedPath& rp,
        const DataFileStatKey& key,
        keel::StringRef ds_path,
        const Hdf5DatasetShape& shape,
        Value& out_probe
    );

    [[nodiscard]] WorkspaceVarEntry buildDatasetMeta(
        Engine& engine,
        const FsContext::ResolvedPath& rp,
        const DataFileStatKey& key,
        keel::StringRef h5_path,
        keel::StringRef entry_name,
        StepKind step_kind,
        const Hdf5DatasetShape& shape,
        keel::StringRef compound_member
    );

    [[nodiscard]] bool resolveTarget(
        Engine& engine,
        const FsContext::ResolvedPath& rp,
        const DataFileStatKey& key,
        keel::ArrayRef<InspectStep> path,
        ResolvedHdf5Node& out_node,
        keel::String& err_out
    );

    mutable keel::Mutex mutex_{};
    keel::Array<FileCacheEntry> files_{};
};

} // namespace numkit::ide
