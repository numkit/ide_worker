#pragma once

#include "workspace/datafile/datafile_inspector.hpp"

#include <keel/array.h>
#include <keel/matfile.h>
#include <keel/string.h>
#include <keel/sync.h>
#include <numkit/value/value.hpp>

namespace numkit::ide {

class MatInspectDriver final : public IDataFileInspectDriver {
public:
    MatInspectDriver() = default;
    ~MatInspectDriver() override = default;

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
    struct CachedVarValue {
        keel::String name{};
        keel::usize approx_bytes = 0u;
        Value value{};
    };

    struct CachedMatFile {
        DataFileStatKey key{};
        keel::matfile::MatToc toc{};
        keel::usize cached_var_bytes = 0u;
        keel::Array<CachedVarValue> vars{};
    };

    [[nodiscard]] bool ensureToc(
        const FsContext::ResolvedPath& rp,
        const DataFileStatKey& key,
        keel::matfile::MatToc& out_toc,
        keel::String& err_out
    );

    [[nodiscard]] bool loadSingleVariable(
        Engine& engine,
        const FsContext::ResolvedPath& rp,
        const DataFileStatKey& key,
        keel::StringRef var_name,
        keel::usize approx_bytes,
        Value& out_val,
        keel::String& err_out
    );

    mutable keel::Mutex mutex_{};
    keel::Array<CachedMatFile> files_{};
};

} // namespace numkit::ide
