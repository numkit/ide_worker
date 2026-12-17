#pragma once

#include <keel/array.h>
#include <keel/core.h>
#include <keel/ipc.h>
#include <keel/string.h>
#include <numkit/engine/engine.hpp>
#include <numkit/ide/ide_protocol.hpp>

namespace numkit::ide {

/// Immutable snapshot of workspace path and registered built-in symbols for lock-free/reader-thread Go-to-Definition.
struct SymbolResolverSnapshot {
    keel::String cwd{};
    keel::Array<keel::String> search_paths{};
    keel::Array<keel::String> sorted_builtins{};

    [[nodiscard]] SymbolResolverSnapshot clone() const;
};

[[nodiscard]] bool isSameOrSubpathNormalized(keel::StringRef parent_dir, keel::StringRef candidate_dir);

void collectMatlabGenpathDirs(
    keel::StringRef root_dir,
    keel::Array<keel::String>& out_dirs,
    keel::u32 max_depth = 6u,
    keel::usize max_dirs = 256u
);

void invalidateMatlabGenpathCache() noexcept;

void collectMatlabGenpathDirsCached(
    keel::StringRef root_dir,
    keel::Array<keel::String>& out_dirs,
    keel::u32 max_depth = 6u,
    keel::usize max_dirs = 256u
);

[[nodiscard]] SymbolResolverSnapshot buildSymbolResolverSnapshot(
    const Engine& engine,
    const SymbolResolverSnapshot* prev = nullptr
);

[[nodiscard]] ResolveDefinitionResponse resolveSymbolDefinition(
    const SymbolResolverSnapshot& snap,
    const ResolveDefinitionRequest& req
);

void handleResolveDefinition(
    const SymbolResolverSnapshot& snap,
    const keel::ipc::Frame& req,
    keel::ipc::IpcChannel& channel
);

} // namespace numkit::ide
