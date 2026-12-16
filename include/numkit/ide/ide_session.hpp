#pragma once

#include <keel/atomic.h>
#include <keel/ipc.h>
#include <keel/memory.h>
#include <keel/string.h>
#include <numkit/bundle/standard_engine.hpp>
#include <numkit/engine/debug_session.hpp>
#include <numkit/ide/ide_protocol.hpp>

namespace numkit::ide {

class IdeSession {
public:
    IdeSession();
    ~IdeSession();

    IdeSession(const IdeSession&) = delete;
    IdeSession& operator=(const IdeSession&) = delete;

    [[nodiscard]] StandardEngine& engine() noexcept { return engine_; }
    [[nodiscard]] const StandardEngine& engine() const noexcept { return engine_; }

    /// Process a single incoming protocol frame synchronously.
    /// Returns false when `ShutdownReq` was handled and the session should stop.
    bool processFrame(const keel::ipc::Frame& req, keel::ipc::IpcChannel& channel);

    /// Run a full two-thread blocking session over `channel`:
    /// - IPC reader thread handles `PingReq` / `CancelReq` / `ShutdownReq` immediately
    ///   (so `CancelReq` interrupts long-running `EvalReq`s via `engine().requestCancel()`).
    /// - Worker thread processes `EvalReq` and workspace inspection/mutation frames in order.
    keel::i32 runBlocking(keel::ipc::IpcChannel& channel);

private:
    struct ClientPeer;
    struct MultiClientHub;

    void handleEval(const keel::ipc::Frame& req, keel::ipc::IpcChannel& channel, bool preCancelled);
    void handleDebugStart(const keel::ipc::Frame& req, keel::ipc::IpcChannel& channel);
    void handleDebugStep(const keel::ipc::Frame& req, keel::ipc::IpcChannel& channel);
    void handleDebugSelectFrame(const keel::ipc::Frame& req, keel::ipc::IpcChannel& channel);
    void handleOpenClientEndpoint(const keel::ipc::Frame& req, keel::ipc::IpcChannel& channel);
    void finishDebugTransition(
        keel::u32 req_id,
        ExecStatus status,
        bool emit_resp,
        keel::ipc::IpcChannel& channel
    );
    void stopDebugIfActive();
    void broadcastFrame(const keel::ipc::Frame& frame, keel::ipc::IpcChannel* exclude = nullptr);
    void pushWorkspaceSnap(
        keel::u32 req_id,
        keel::ipc::IpcChannel& channel,
        bool broadcast_others = false,
        keel::Optional<VarStatsScope> scope_override = keel::kNullOpt
    );
    void pushFigureList(
        keel::u32 req_id,
        keel::ipc::IpcChannel& channel,
        bool broadcast_others = false
    );
    void pushFigureListIfChanged(keel::ipc::IpcChannel& channel);

    StandardEngine engine_;
    DebugSession debugSession_;
    DebugSession::Snapshot pausedSnap_{};
    keel::String debugScriptDir_{};
    keel::String debugScriptFile_{};
    bool debugOriginPushed_ = false;
    keel::u64 lastSceneGen_ = 0u;
    VarStatsScope workspaceStatsScope_ = VarStatsScope::Full;
    keel::Atomic<bool> evalRunning_{false};
    MultiClientHub* activeHub_ = nullptr;
};

} // namespace numkit::ide
