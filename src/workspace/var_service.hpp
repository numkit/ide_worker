#pragma once

#include <keel/array.h>
#include <keel/core.h>
#include <keel/ipc.h>
#include <keel/string.h>
#include <numkit/engine/debug_session.hpp>
#include <numkit/engine/engine.hpp>
#include <numkit/ide/ide_protocol.hpp>

namespace numkit::ide {

class DataFileInspector;

[[nodiscard]] keel::Array<keel::String> collectWorkspaceNames(Engine& engine);

[[nodiscard]] const Value* findRootVariable(
    Engine& engine,
    const DebugSession::Snapshot* debug_snap,
    keel::StringRef root_name
);

[[nodiscard]] const Value* resolveSubValueSteps(
    const Value* start,
    keel::ArrayRef<InspectStep> path,
    keel::Array<Value>& temp_owners,
    keel::String& err_out
);

[[nodiscard]] const Value* resolveValuePath(
    Engine& engine,
    const DebugSession::Snapshot* debug_snap,
    keel::StringRef root_name,
    keel::ArrayRef<InspectStep> path,
    keel::Array<Value>& temp_owners,
    keel::String& err_out
);

void populateVarTileFromValue(
    const Value& val,
    const VarTileRequest& treq,
    VarTileResponse& resp
);

void populateInspectPathFromValue(
    const Value& val,
    keel::StringRef self_name,
    const InspectPathRequest& ireq,
    InspectPathResponse& resp
);

[[nodiscard]] bool isValidIdentifier(keel::StringRef s) noexcept;

bool mutateStructAtPath(
    Value& cur,
    keel::ArrayRef<InspectStep> path,
    keel::usize depth,
    const MutateVarRequest& req,
    keel::String& err_out
);

[[nodiscard]] keel::String buildAssignStatement(
    const MutateVarRequest& req,
    const Value& leaf,
    keel::String& err_out
);

void sendError(keel::u32 req_id, keel::i32 code, keel::StringRef msg, keel::ipc::IpcChannel& channel);

void handleGetVarShape(
    Engine& engine,
    const DebugSession::Snapshot* debug_snap,
    DataFileInspector& datafile_inspector,
    const keel::ipc::Frame& req,
    keel::ipc::IpcChannel& channel
);

void handleGetVarStats(
    Engine& engine,
    const DebugSession::Snapshot* debug_snap,
    DataFileInspector& datafile_inspector,
    const keel::ipc::Frame& req,
    keel::ipc::IpcChannel& channel
);

void handleGetVarTile(
    Engine& engine,
    const DebugSession::Snapshot* debug_snap,
    DataFileInspector& datafile_inspector,
    const keel::ipc::Frame& req,
    keel::ipc::IpcChannel& channel
);

void handleInspectPath(
    Engine& engine,
    const DebugSession::Snapshot* debug_snap,
    DataFileInspector& datafile_inspector,
    const keel::ipc::Frame& req,
    keel::ipc::IpcChannel& channel
);

void handleComplete(
    Engine& engine,
    const DebugSession::Snapshot* debug_snap,
    const keel::ipc::Frame& req,
    keel::ipc::IpcChannel& channel
);

void handleCheckSyntax(Engine& engine, const keel::ipc::Frame& req, keel::ipc::IpcChannel& channel);

} // namespace numkit::ide
