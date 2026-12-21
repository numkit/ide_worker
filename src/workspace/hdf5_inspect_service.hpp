#pragma once

#include <keel/array.h>
#include <keel/core.h>
#include <keel/ipc.h>
#include <keel/small_array.h>
#include <keel/string.h>
#include <numkit/engine/engine.hpp>
#include <numkit/ide/ide_protocol.hpp>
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
    bool is_byte_packed = false; // H5T_OPAQUE or H5T_BITFIELD (h5read prepends byte width dim)
};

struct ResolvedHdf5Node {
    Hdf5NodeKind kind = Hdf5NodeKind::Group;
    keel::String file_path{};
    keel::String h5_path{};          // e.g. "/" or "/Public/Groups/0/Datasets/0-AScanAmplitude"
    keel::String display_name{};     // e.g. "Weld.nde" or "0-AScanAmplitude" or "@json:Setup"
    const Value* info_node = nullptr; // Points into cached root_info struct
    Value sub_root{};                // Owned Value for JsonDataset or Attribute
    keel::usize sub_step_offset = 0u;
    Hdf5DatasetShape shape{};
    bool has_compound_member = false;
    keel::String compound_member{};
};

[[nodiscard]] bool readHdf5DatasetShape(const Value& ds_info, Hdf5DatasetShape& out);

[[nodiscard]] Value makeH5IndexRow(keel::ArrayRef<keel::u64> vals);

[[nodiscard]] bool ensureCachedRootInfo(
    Engine& engine,
    keel::StringRef file_path,
    Value& out_root_copy,
    keel::String& err_out
);

[[nodiscard]] bool tryReadSmallOrJson(
    Engine& engine,
    keel::StringRef file_path,
    keel::StringRef ds_path,
    const Hdf5DatasetShape& shape,
    Value& out_data,
    bool& out_has_json,
    Value& out_json
);

[[nodiscard]] bool readProbeHyperslab(
    Engine& engine,
    keel::StringRef file_path,
    keel::StringRef ds_path,
    const Hdf5DatasetShape& shape,
    Value& out_probe
);

[[nodiscard]] keel::String valueFieldAsString(const Value& st, keel::usize elem_idx, keel::StringRef field_name);
[[nodiscard]] const Value* valueFieldPtr(const Value& st, keel::usize elem_idx, keel::StringRef field_name);

[[nodiscard]] bool getCachedHdf5SmallValue(
    Engine& engine,
    keel::StringRef file_path,
    keel::StringRef h5_path,
    Value& out_val
);

void putCachedHdf5SmallValue(
    Engine& engine,
    keel::StringRef file_path,
    keel::StringRef h5_path,
    Value val
);

[[nodiscard]] bool resolveHdf5Target(
    Engine& engine,
    keel::StringRef root_name,
    keel::ArrayRef<InspectStep> path,
    ResolvedHdf5Node& out_node,
    keel::String& err_out
);

[[nodiscard]] WorkspaceVarEntry buildHdf5DatasetMeta(
    Engine& engine,
    keel::StringRef file_path,
    keel::StringRef h5_path,
    keel::StringRef entry_name,
    const Value& ds_info,
    const Hdf5DatasetShape& shape,
    keel::StringRef compound_member,
    VarStatsScope stats_scope
);

void handleHdf5InspectPath(
    Engine& engine,
    const InspectPathRequest& ireq,
    keel::u32 req_id,
    keel::ipc::IpcChannel& channel
);

void handleHdf5GetVarShape(
    Engine& engine,
    const VarShapeRequest& sreq,
    keel::u32 req_id,
    keel::ipc::IpcChannel& channel
);

void handleHdf5GetVarTile(
    Engine& engine,
    const VarTileRequest& treq,
    keel::u32 req_id,
    keel::ipc::IpcChannel& channel
);

void handleHdf5GetVarStats(
    Engine& engine,
    const VarStatsRequest& sreq,
    keel::u32 req_id,
    keel::ipc::IpcChannel& channel
);

} // namespace numkit::ide
