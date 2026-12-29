#pragma once

#include <keel/array.h>
#include <keel/core.h>
#include <keel/ipc.h>
#include <keel/ref.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include <numkit/engine/engine.hpp>
#include <numkit/ide/ide_protocol.hpp>
#include <numkit/sys/fs_context.hpp>

namespace numkit::ide {

struct DataFileStatKey {
    keel::String norm_path{};
    keel::u64 file_size = 0u;
    keel::i64 mtime_ns = 0;

    [[nodiscard]] bool matches(const DataFileStatKey& other) const noexcept {
        return norm_path == other.norm_path &&
               file_size == other.file_size &&
               mtime_ns == other.mtime_ns;
    }

    [[nodiscard]] DataFileStatKey clone() const {
        DataFileStatKey out;
        out.norm_path = norm_path.clone();
        out.file_size = file_size;
        out.mtime_ns = mtime_ns;
        return out;
    }
};

/// Sanitizes an arbitrary filename stem, dataset name, or field name into a valid workspace identifier.
[[nodiscard]] keel::String sanitizeImportIdentifier(
    keel::StringRef raw,
    keel::StringRef fallback = "data"
);

/// Extracts lowercase file extension without leading dot (e.g. `"mat"`, `"nde"`, `"wav"`).
[[nodiscard]] keel::String lowercaseExtensionNoDot(keel::StringRef path);

/// Format-agnostic interface implemented by each file inspector driver (`.mat`, `.h5`/`.nde`, `.wav`/audio, ...).
class IDataFileInspectDriver {
public:
    virtual ~IDataFileInspectDriver() = default;

    virtual void appendSupportedFormats(keel::Array<WireDataFormatInfo>& out) const = 0;

    [[nodiscard]] virtual bool matchesFormat(
        keel::StringRef ext_lower,
        keel::ByteRef magic_prefix
    ) const noexcept = 0;

    virtual void invalidateAll() noexcept = 0;

    [[nodiscard]] virtual bool inspectPath(
        Engine& engine,
        const FsContext::ResolvedPath& rp,
        const DataFileStatKey& key,
        const InspectPathRequest& req,
        InspectPathResponse& out_resp,
        keel::String& err_out
    ) = 0;

    [[nodiscard]] virtual bool getVarShape(
        Engine& engine,
        const FsContext::ResolvedPath& rp,
        const DataFileStatKey& key,
        const VarShapeRequest& req,
        VarShapeResponse& out_resp,
        keel::String& err_out
    ) = 0;

    [[nodiscard]] virtual bool getVarTile(
        Engine& engine,
        const FsContext::ResolvedPath& rp,
        const DataFileStatKey& key,
        const VarTileRequest& req,
        VarTileResponse& out_resp,
        keel::String& err_out
    ) = 0;

    [[nodiscard]] virtual bool getVarStats(
        Engine& engine,
        const FsContext::ResolvedPath& rp,
        const DataFileStatKey& key,
        const VarStatsRequest& req,
        VarStatsResponse& out_resp,
        keel::String& err_out
    ) = 0;

    [[nodiscard]] virtual bool getSignalWindow(
        Engine& engine,
        const FsContext::ResolvedPath& rp,
        const DataFileStatKey& key,
        const GetSignalWindowRequest& req,
        GetSignalWindowResponse& out_resp,
        keel::String& err_out
    ) {
        keel::unused(engine, rp, key, req, out_resp);
        err_out = keel::String::from("File format does not provide a signal stream");
        return false;
    }

    [[nodiscard]] virtual bool importNode(
        Engine& engine,
        const FsContext::ResolvedPath& rp,
        const DataFileStatKey& key,
        const ImportInspectedNodeRequest& req,
        ImportInspectedNodeResponse& out_resp
    ) = 0;
};

/// Session-owned registry and dispatcher for external data & signal file inspection.
class DataFileInspector {
public:
    DataFileInspector();
    ~DataFileInspector() = default;

    DataFileInspector(const DataFileInspector&) = delete;
    DataFileInspector& operator=(const DataFileInspector&) = delete;

    void registerDriver(keel::UniquePtr<IDataFileInspectDriver> driver);
    void invalidateAll() noexcept;

    [[nodiscard]] DataFormatsResponse supportedFormats() const;

    void handleInspectPath(
        Engine& engine,
        const InspectPathRequest& req,
        keel::u32 req_id,
        keel::ipc::IpcChannel& channel
    );

    void handleGetVarShape(
        Engine& engine,
        const VarShapeRequest& req,
        keel::u32 req_id,
        keel::ipc::IpcChannel& channel
    );

    void handleGetVarTile(
        Engine& engine,
        const VarTileRequest& req,
        keel::u32 req_id,
        keel::ipc::IpcChannel& channel
    );

    void handleGetVarStats(
        Engine& engine,
        const VarStatsRequest& req,
        keel::u32 req_id,
        keel::ipc::IpcChannel& channel
    );

    void handleGetSignalWindow(
        Engine& engine,
        const GetSignalWindowRequest& req,
        keel::u32 req_id,
        keel::ipc::IpcChannel& channel
    );

    [[nodiscard]] ImportInspectedNodeResponse importNode(
        Engine& engine,
        const ImportInspectedNodeRequest& req
    );

private:
    [[nodiscard]] IDataFileInspectDriver* resolveDriver(
        Engine& engine,
        keel::StringRef raw_target,
        FsContext::ResolvedPath& out_rp,
        DataFileStatKey& out_key,
        keel::String& err_out
    );

    keel::Array<keel::UniquePtr<IDataFileInspectDriver>> drivers_{};
};

} // namespace numkit::ide
