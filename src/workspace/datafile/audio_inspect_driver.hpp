#pragma once

#include "workspace/datafile/datafile_inspector.hpp"

#include <keel/array.h>
#include <keel/audiofile.h>
#include <keel/core.h>
#include <keel/string.h>
#include <keel/sync.h>
#include <numkit/value/value.hpp>

namespace numkit::ide {

class AudioInspectDriver final : public IDataFileInspectDriver {
public:
    AudioInspectDriver() = default;
    ~AudioInspectDriver() override = default;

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

    [[nodiscard]] bool getSignalWindow(
        Engine& engine,
        const FsContext::ResolvedPath& rp,
        const DataFileStatKey& key,
        const GetSignalWindowRequest& req,
        GetSignalWindowResponse& out_resp,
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
    struct CachedAudioEntry {
        DataFileStatKey key{};
        keel::audiofile::AudioHeader header{};
        WireSignalMeta signal_meta{};
        Value metadata_struct{};
        bool has_full_planar = false;
        // Planar f32 [ch * total_frames + frame] when `total_frames * channels <= kMaxCachedPlanarSamples`
        keel::Array<keel::f32> full_planar_f32{};
        // Sliding decoded chunk [ch * chunk_frame_count + local_frame] for large / compressed `/Samples` tile scrolling
        keel::u64 chunk_start_frame = 0u;
        keel::u64 chunk_frame_count = 0u;
        keel::Array<keel::f32> chunk_planar_f32{};
    };

    [[nodiscard]] bool ensureAudioCached(
        const FsContext::ResolvedPath& rp,
        const DataFileStatKey& key,
        CachedAudioEntry& out_copy,
        keel::String& err_out
    );

    [[nodiscard]] bool readLargeAudioFramesPlanarF32(
        const FsContext::ResolvedPath& rp,
        const DataFileStatKey& key,
        keel::u64 total_frames,
        keel::u32 channels,
        keel::u64 frame0,
        keel::u64 frame1,
        keel::Array<keel::f32>& out_planar,
        keel::usize& out_frames,
        keel::String& err_out
    );

    mutable keel::Mutex mutex_{};
    keel::Array<CachedAudioEntry> files_{};
};

} // namespace numkit::ide
