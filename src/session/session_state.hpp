#pragma once

#include "workspace/datafile/datafile_inspector.hpp"
#include "workspace/symbol_definition.hpp"
#include <numkit/ide/ide_session.hpp>
#include <numkit/ide/ide_vfs_sync.hpp>

#include <keel/array.h>
#include <keel/atomic.h>
#include <keel/ring.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include <keel/sync.h>
#include <keel/thread.h>
#include <numkit/engine/debug_session.hpp>

namespace numkit::ide {

class NkUiWorkerHost;

namespace worker_detail {

[[nodiscard]] inline DebugAction toEngineDebugAction(WireDebugAction a) noexcept {
    switch (a) {
    case WireDebugAction::Continue: return DebugAction::Continue;
    case WireDebugAction::StepOver: return DebugAction::StepOver;
    case WireDebugAction::StepInto: return DebugAction::StepInto;
    case WireDebugAction::StepOut:  return DebugAction::StepOut;
    case WireDebugAction::Stop:     return DebugAction::Stop;
    }
    return DebugAction::Continue;
}

inline void sendClearScreenEvent(keel::u32 eval_request_id, keel::ipc::IpcChannel& channel) {
    StdoutChunkEvent evt;
    evt.eval_request_id = eval_request_id;
    evt.clear_screen = true;
    auto f = encode_stdout_chunk(evt);
    if (f.is_ok()) {
        keel::discard(channel.send(f.value()));
    }
}

template <typename ErrResp>
void fillDebugSessionError(const DebugSession& dbg, ErrResp& out) {
    out.error_line = dbg.errorLine();
    out.error_col = dbg.errorCol();
    out.error_id = dbg.errorId().clone();
    out.error_msg = dbg.errorMessage().clone();
    out.error_file = dbg.errorFile().clone();
    out.error_context = dbg.errorContext().clone();
    const auto& st = dbg.errorStack();
    out.error_stack.clear();
    out.error_stack.reserve(st.size());
    for (keel::usize i = 0u; i < st.size(); ++i) {
        WireStackFrame wf;
        wf.file = st[i].file.clone();
        wf.function_name = st[i].functionName.clone();
        wf.line = st[i].line;
        wf.col = st[i].col;
        out.error_stack.push_back(keel::move(wf));
    }
}

struct ScopedEvalRunning {
    keel::Atomic<bool>& flag;
    explicit ScopedEvalRunning(keel::Atomic<bool>& f) noexcept : flag(f) {
        flag.store(true, keel::MemoryOrder::Release);
    }
    ScopedEvalRunning(const ScopedEvalRunning&) = delete;
    ScopedEvalRunning& operator=(const ScopedEvalRunning&) = delete;
    ~ScopedEvalRunning() noexcept {
        flag.store(false, keel::MemoryOrder::Release);
    }
};

struct ScopedEngineIoHooks {
    Engine& engine;
    Engine::OutputFunc prev_out;
    Engine::ClearScreenFunc prev_clear;
    bool pop_origin = false;

    ScopedEngineIoHooks(Engine& eng, Engine::OutputFunc out_fn, Engine::ClearScreenFunc clear_fn)
        : engine(eng)
        , prev_out(eng.swapOutputFunc(keel::move(out_fn)))
        , prev_clear(eng.swapClearScreenFunc(keel::move(clear_fn))) {}

    ScopedEngineIoHooks(const ScopedEngineIoHooks&) = delete;
    ScopedEngineIoHooks& operator=(const ScopedEngineIoHooks&) = delete;

    ~ScopedEngineIoHooks() {
        if (pop_origin) {
            engine.popScriptOrigin();
        }
        engine.setClearScreenFunc(keel::move(prev_clear));
        engine.setOutputFunc(keel::move(prev_out));
    }
};

struct ScopedDebugLiveContext {
    keel::ipc::IpcChannel*& active_slot;
    keel::ipc::IpcChannel* prev_slot;
    DebugSession& dbg;
    bool stream_enabled;

    ScopedDebugLiveContext(
        keel::ipc::IpcChannel*& slot,
        DebugSession& debug_session,
        keel::ipc::IpcChannel& ch,
        keel::u32 stream_req_id,
        bool enable_live_stdout
    );
    ScopedDebugLiveContext(const ScopedDebugLiveContext&) = delete;
    ScopedDebugLiveContext& operator=(const ScopedDebugLiveContext&) = delete;
    ~ScopedDebugLiveContext() noexcept;
};

} // namespace worker_detail

struct ClientPeer {
    keel::u64 id = 0u;
    keel::ipc::IpcChannel channel{};
    keel::Thread rx_thread{};
    bool thread_started = false;
    keel::Atomic<bool> done{false};
    keel::Atomic<bool> telemetry_subscribed{false};
    keel::Atomic<keel::u64> figure_acked_seq{0u};
    keel::u64 figure_sent_seq = 0u;
    keel::u64 figure_pushed_list_gen = 0u;
};

struct MultiClientHub {
    struct QueuedRequest {
        keel::ipc::Frame frame{};
        keel::Arc<ClientPeer> peer{}; // nullptr = primary channel
        bool cancelled = false;
    };

    keel::ipc::IpcChannel* primary = nullptr;
    keel::Mutex queue_mutex{};
    keel::CondVar queue_cv{};
    keel::Ring<QueuedRequest> queue{};
    bool stopping = false;

    keel::Mutex clients_mutex{};
    keel::Array<keel::Arc<ClientPeer>> peers{};
    keel::u64 next_peer_id = 1u;

    keel::ipc::IpcListener listener{};
    keel::String endpoint{};
    keel::Thread accept_thread{};
    bool accept_started = false;

    keel::Atomic<bool> primary_telemetry_subscribed{false};
    keel::Atomic<keel::u64> primary_figure_acked_seq{0u};
    keel::u64 primary_figure_sent_seq = 0u;
    keel::u64 primary_pushed_list_gen = 0u;
    keel::Mutex telemetry_mutex{};
    keel::CondVar telemetry_cv{};
    bool telemetry_active = false;
    bool telemetry_eval_in_progress = false;
    bool telemetry_stopping = false;
    bool telemetry_emitted_nonzero = false;
    keel::f32 telemetry_last_cpu_percent = 0.0f;
    keel::u64 telemetry_window_wall_ns = 0u;
    keel::u64 telemetry_window_cpu_ns = 0u;
    keel::Thread telemetry_thread{};
    bool telemetry_thread_started = false;

    void reapDonePeers() {
        keel::Array<keel::Arc<ClientPeer>> dead;
        {
            keel::LockGuard<keel::Mutex> lock(clients_mutex);
            keel::usize i = 0u;
            while (i < peers.size()) {
                if (peers[i]->done.load(keel::MemoryOrder::Acquire)) {
                    dead.push_back(keel::move(peers[i]));
                    peers.swap_remove(i);
                } else {
                    ++i;
                }
            }
        }
        for (keel::usize i = 0u; i < dead.size(); ++i) {
            dead[i]->channel.close();
            if (dead[i]->thread_started) {
                dead[i]->rx_thread.join();
                dead[i]->thread_started = false;
            }
        }
    }
};

struct LiveFigureWatch {
    keel::u64 client_id = 0u; // 0 = primary channel, >0 = ClientPeer::id
    keel::i32 fig_node_id = -1;
    keel::u32 viewport_w_px = 960u;
    keel::u32 viewport_h_px = 640u;
    keel::Array<WireAxesViewOverride> overrides{};
    keel::u64 last_pushed_scene_gen = 0u;
};

struct IdeSession::Impl {
    Engine engine_;
    DebugSession debugSession_;
    DebugSession::Snapshot pausedSnap_{};
    keel::String debugScriptDir_{};
    keel::String debugScriptFile_{};
    bool debugOriginPushed_ = false;
    keel::Atomic<bool> hasSyncedIdeBreakpoints_{false};
    keel::Atomic<bool> syncedStopOnError_{false};
    keel::u64 lastSceneGen_ = 0u;
    keel::u64 lastFullPushNs_ = 0u;
    keel::u64 lastLimitRatePushNs_ = 0u;
    keel::usize lastPushedFigCount_ = 0u;
    keel::i32 lastPushedCurFigId_ = -1;
    keel::u64 lastPushedRaiseSerial_ = 0u;
    keel::Array<LiveFigureWatch> figureWatches_{};
    keel::ipc::IpcChannel* activeEvalChannel_ = nullptr;
    keel::ipc::IpcChannel* activeUiChannel_ = nullptr;
    keel::u64 nextFileDlgToken_ = 1u;
    keel::u64 activeFileDlgToken_ = 0u;
    bool hasFileDlgResp_ = false;
    HostFileDialogResponse activeFileDlgResp_{};
    bool inLiveQueueDrain_ = false;
    VarStatsScope workspaceStatsScope_ = VarStatsScope::Full;
    keel::Atomic<bool> evalRunning_{false};
    keel::u32 availCores_ = 1u;
    bool singleClientTelemetrySubscribed_ = false;
    bool pendingTelemetryIdleSettle_ = false;
    bool pendingUiIdleSidePush_ = false;
    keel::u64 lastUiHtmlEventNs_ = 0u;
    MultiClientHub* activeHub_ = nullptr;
    mutable keel::Mutex resolverSnapMutex_{};
    SymbolResolverSnapshot resolverSnap_{};
    bool vfsSyncEnabled_ = false;
    bool initialAutoloadRestored_ = false;
    keel::u64 lastSyncedPkgGen_ = 0ULL;
    VfsSyncTracker vfsTracker_{};
    DataFileInspector dataFileInspector_{};
    keel::UniquePtr<NkUiWorkerHost> nkUiHost_{};

    explicit Impl(EngineInitFn initFn = nullptr);
    ~Impl();

    void pushVfsDeltaIfEnabled(keel::ipc::IpcChannel& channel);

    void refreshResolverSnapshot();
    [[nodiscard]] SymbolResolverSnapshot copyResolverSnapshot() const;
    [[nodiscard]] keel::Array<keel::String> snapshotEngineSearchPath() const;
    void pushSearchPath(keel::u32 req_id, bool ok, keel::StringRef err_msg,
                        keel::ipc::IpcChannel& channel, bool broadcast_others = false);
    void pushSearchPathIfChanged(keel::ArrayRef<keel::String> prev_paths, keel::ipc::IpcChannel& channel);
    void pushCwd(keel::u32 req_id, bool ok, keel::StringRef err_msg,
                 keel::ipc::IpcChannel& channel, bool broadcast_others = false);
    void pushCwdIfChanged(keel::StringRef prev_cwd, keel::ipc::IpcChannel& channel);

    bool processFrame(const keel::ipc::Frame& req, keel::ipc::IpcChannel& channel);
    keel::i32 runBlocking(keel::ipc::IpcChannel& channel);

    void applyWireBreakpoints(keel::ArrayRef<WireBreakpoint> file_bps,
                              keel::ArrayRef<keel::u16> legacy_bps, bool force_replace_file_bps = false);
    void handleSyncBreakpoints(const keel::ipc::Frame& req);
    void handleEval(const keel::ipc::Frame& req, keel::ipc::IpcChannel& channel, bool preCancelled);
    void handleDebugStart(const keel::ipc::Frame& req, keel::ipc::IpcChannel& channel, bool preCancelled = false);
    void handleDebugStep(const keel::ipc::Frame& req, keel::ipc::IpcChannel& channel, bool preCancelled = false);
    void handleDebugSelectFrame(const keel::ipc::Frame& req, keel::ipc::IpcChannel& channel);
    void handleOpenClientEndpoint(const keel::ipc::Frame& req, keel::ipc::IpcChannel& channel);
    void onVfsSyncedPackages(keel::ipc::IpcChannel& channel);
    void handleGetPackagesCatalog(const keel::ipc::Frame& req, keel::ipc::IpcChannel& channel);
    void handlePackageOp(const keel::ipc::Frame& req, keel::ipc::IpcChannel& channel);
    void finishDebugTransition(keel::u32 req_id, ExecStatus status, bool emit_resp,
                               keel::ipc::IpcChannel& channel, bool was_cancelled = false);
    void stopDebugIfActive();
    void broadcastFrame(const keel::ipc::Frame& frame, keel::ipc::IpcChannel* exclude = nullptr);
    void pushWorkspaceSnap(keel::u32 req_id, keel::ipc::IpcChannel& channel, bool broadcast_others = false,
                           keel::Optional<VarStatsScope> scope_override = keel::kNullOpt);
    void pushFigureList(keel::u32 req_id, keel::ipc::IpcChannel& channel, bool broadcast_others = false);
    void pushFigureListIfChanged(keel::ipc::IpcChannel& channel);
    [[nodiscard]] keel::u64 resolveClientId(const keel::ipc::IpcChannel& channel) const noexcept;
    void recordFigureWatch(keel::u64 client_id, const FigureViewRequest& req, keel::u64 scene_gen);
    void clearFigureWatchOverrides(keel::i32 fig_node_id, keel::i32 axes_node_id = -1) noexcept;
    void pruneStaleFigureWatches(keel::ArrayRef<WireFigureSummary> figs);
    [[nodiscard]] bool hasUnpushedFigureChanges() const noexcept;
    void drainLiveQueueDuringEval(keel::ipc::IpcChannel& fallback_channel);
    void flushLiveFiguresOnDrawnow(sys::DrawnowMode mode, bool allow_callbacks);
    void pushWatchedFigureViews(
        keel::ipc::IpcChannel& primary_or_single,
        bool enforce_backpressure,
        const FigureListResponse* prebuilt_list = nullptr,
        bool structural_change = false
    );
    void onIdleSliceDuringEval();

    [[nodiscard]] static keel::u64 queryProcessRamBytes() noexcept;
    [[nodiscard]] bool hasAnyTelemetrySubscriber() const noexcept;
    void pushTelemetryToSubscribers(
        const EngineTelemetryEvent& evt,
        keel::ipc::IpcChannel* single_fallback = nullptr
    );
    void beginEvalTelemetryWindow() noexcept;
    void endEvalTelemetryWindow(keel::ipc::IpcChannel& channel);
    void cancelEvalTelemetryWindowOnUnwind() noexcept;
    void handleSetTelemetry(
        const keel::ipc::Frame& req,
        keel::ipc::IpcChannel& channel,
        ClientPeer* peer = nullptr
    );
};

} // namespace numkit::ide
