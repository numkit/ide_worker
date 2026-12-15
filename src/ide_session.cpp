#include <numkit/ide/ide_session.hpp>

#include "ide_figure_service.hpp"
#include "ide_value_format.hpp"
#include "ide_var_service.hpp"

#include <keel/format.h>
#include <keel/math.h>
#include <keel/ring.h>
#include <keel/smart_ptr.h>
#include <keel/sync.h>
#include <keel/thread.h>
#include <keel/array.h>
#include <numkit/graphics/library.hpp>

#include <exception>

namespace numkit::ide {

namespace {

[[nodiscard]] DebugAction toEngineDebugAction(WireDebugAction a) noexcept {
    switch (a) {
    case WireDebugAction::Continue: return DebugAction::Continue;
    case WireDebugAction::StepOver: return DebugAction::StepOver;
    case WireDebugAction::StepInto: return DebugAction::StepInto;
    case WireDebugAction::StepOut:  return DebugAction::StepOut;
    case WireDebugAction::Stop:     return DebugAction::Stop;
    }
    return DebugAction::Continue;
}

void sendClearScreenEvent(keel::u32 eval_request_id, keel::ipc::IpcChannel& channel) {
    StdoutChunkEvent evt;
    evt.eval_request_id = eval_request_id;
    evt.clear_screen = true;
    auto f = encode_stdout_chunk(evt);
    if (f.is_ok()) {
        keel::discard(channel.send(f.value()));
    }
}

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

} // namespace

struct IdeSession::ClientPeer {
    keel::u64 id = 0u;
    keel::ipc::IpcChannel channel{};
    keel::Thread rx_thread{};
    bool thread_started = false;
    keel::Atomic<bool> done{false};
};

struct IdeSession::MultiClientHub {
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

IdeSession::IdeSession()
    : debugSession_(engine_)
    , lastSceneGen_(0u)
{
    GraphicsLibrary::install(engine_);
    lastSceneGen_ = currentSceneGeneration(engine_);
}

IdeSession::~IdeSession() {
    stopDebugIfActive();
}

void IdeSession::stopDebugIfActive() {
    if (debugSession_.isActive()) {
        debugSession_.stop();
    }
    pausedSnap_ = {};
    if (debugOriginPushed_) {
        engine_.popScriptOrigin();
        debugOriginPushed_ = false;
    }
    debugScriptDir_.clear();
    debugScriptFile_.clear();
}

void IdeSession::broadcastFrame(const keel::ipc::Frame& frame, keel::ipc::IpcChannel* exclude) {
    if (!activeHub_) {
        return;
    }
    if (activeHub_->primary && activeHub_->primary != exclude && activeHub_->primary->is_open()) {
        keel::discard(activeHub_->primary->send(frame));
    }
    keel::Array<keel::Arc<ClientPeer>> targets;
    {
        keel::LockGuard<keel::Mutex> lock(activeHub_->clients_mutex);
        targets.reserve(activeHub_->peers.size());
        for (keel::usize i = 0u; i < activeHub_->peers.size(); ++i) {
            if (!activeHub_->peers[i]->done.load(keel::MemoryOrder::Acquire)) {
                targets.push_back(activeHub_->peers[i]);
            }
        }
    }
    for (keel::usize i = 0u; i < targets.size(); ++i) {
        keel::ipc::IpcChannel* ch = &targets[i]->channel;
        if (ch != exclude && ch->is_open()) {
            keel::discard(ch->send(frame));
        }
    }
}

void IdeSession::pushWorkspaceSnap(
    keel::u32 req_id,
    keel::ipc::IpcChannel& channel,
    bool broadcast_others,
    keel::Optional<VarStatsScope> scope_override
) {
    const VarStatsScope stats_scope = scope_override.value_or(workspaceStatsScope_);
    WorkspaceSnapResponse snap;
    auto safeBuildVarEntry = [](keel::StringRef name, const Value& val, VarStatsScope scope) -> WorkspaceVarEntry {
        try {
            return buildVarEntry(name, val, scope);
        } catch (...) {
            WorkspaceVarEntry fallback;
            fallback.name = keel::String::from(name);
            fallback.class_name = keel::String::from("unknown");
            fallback.preview = keel::String::from("<unavailable>");
            fallback.can_drill = false;
            return fallback;
        }
    };

    if (debugSession_.isActive()) {
        pausedSnap_ = debugSession_.snapshot();
        snap.variables.reserve(pausedSnap_.variables.size());
        for (keel::usize i = 0u; i < pausedSnap_.variables.size(); ++i) {
            const DebugSession::Variable& dv = pausedSnap_.variables[i];
            if (dv.value && !dv.value->isDeleted() && !dv.value->isUnset()) {
                snap.variables.push_back(safeBuildVarEntry(dv.name.as_ref(), *dv.value, stats_scope));
            }
        }
    } else {
        pausedSnap_ = {};
        const keel::Array<keel::String> names = collectWorkspaceNames(engine_);
        snap.variables.reserve(names.size());
        for (keel::usize i = 0u; i < names.size(); ++i) {
            if (const Value* v = engine_.getVariable(names[i].as_ref())) {
                if (!v->isDeleted() && !v->isUnset()) {
                    snap.variables.push_back(safeBuildVarEntry(names[i].as_ref(), *v, stats_scope));
                }
            }
        }
    }

    if (req_id == 0u) {
        auto f = encode_workspace_snap(0u, snap);
        if (f.is_ok()) {
            if (activeHub_) {
                broadcastFrame(f.value(), nullptr);
            } else {
                keel::discard(channel.send(f.value()));
            }
        }
        return;
    }

    auto f = encode_workspace_snap(req_id, snap);
    if (f.is_ok()) {
        keel::discard(channel.send(f.value()));
    }
    if (broadcast_others && activeHub_) {
        auto bf = encode_workspace_snap(0u, snap);
        if (bf.is_ok()) {
            broadcastFrame(bf.value(), &channel);
        }
    }
}

void IdeSession::pushFigureList(
    keel::u32 req_id,
    keel::ipc::IpcChannel& channel,
    bool broadcast_others
) {
    const FigureListResponse list = buildFigureListResponse(engine_);
    lastSceneGen_ = list.scene_generation;

    if (req_id == 0u) {
        auto f = encode_figure_list_resp(0u, list);
        if (f.is_ok()) {
            if (activeHub_) {
                broadcastFrame(f.value(), nullptr);
            } else {
                keel::discard(channel.send(f.value()));
            }
        }
        return;
    }

    auto f = encode_figure_list_resp(req_id, list);
    if (f.is_ok()) {
        keel::discard(channel.send(f.value()));
    }
    if (broadcast_others && activeHub_) {
        auto bf = encode_figure_list_resp(0u, list);
        if (bf.is_ok()) {
            broadcastFrame(bf.value(), &channel);
        }
    }
}

void IdeSession::pushFigureListIfChanged(keel::ipc::IpcChannel& channel) {
    const keel::u64 cur_gen = currentSceneGeneration(engine_);
    if (cur_gen != lastSceneGen_) {
        pushFigureList(0u, channel);
    }
}

void IdeSession::handleOpenClientEndpoint(const keel::ipc::Frame& req, keel::ipc::IpcChannel& channel) {
    ClientEndpointResponse resp;
    if (!activeHub_) {
        resp.ok = false;
        resp.error_msg = keel::String::from("Multi-client IPC hub is only available during runBlocking");
        auto f = encode_client_endpoint_resp(req.request_id, resp);
        if (f.is_ok()) keel::discard(channel.send(f.value()));
        return;
    }

    MultiClientHub* hub = activeHub_;
    if (hub->endpoint.empty()) {
        const keel::String ep = keel::ipc::make_unique_endpoint("nk-ide-ext");
        keel::ipc::ChannelOptions opts{};
        opts.magic = kIdeMagic;
        auto ln_res = keel::ipc::IpcListener::bind(ep.as_ref(), opts);
        if (ln_res.is_err()) {
            resp.ok = false;
            resp.error_msg = keel::String::from(keel::error_message(ln_res.error()));
            auto f = encode_client_endpoint_resp(req.request_id, resp);
            if (f.is_ok()) keel::discard(channel.send(f.value()));
            return;
        }
        hub->listener = keel::move(ln_res.value());
        hub->endpoint = ep.clone();

        auto accept_res = keel::Thread::spawn([hub]() {
            for (;;) {
                auto conn = hub->listener.accept();
                if (conn.is_err()) {
                    break;
                }
                keel::Arc<ClientPeer> peer = keel::make_arc<ClientPeer>();
                {
                    keel::LockGuard<keel::Mutex> lock(hub->clients_mutex);
                    peer->id = hub->next_peer_id++;
                }
                peer->channel = keel::move(conn.value());

                keel::Arc<ClientPeer> peer_ref = peer;
                auto rx_res = keel::Thread::spawn([hub, peer_ref]() {
                    for (;;) {
                        auto rx = peer_ref->channel.recv();
                        if (rx.is_err()) {
                            break;
                        }
                        keel::ipc::Frame frame = keel::move(rx.value());
                        const IdeMsgType mt = static_cast<IdeMsgType>(frame.msg_type);
                        if (mt == IdeMsgType::PingReq) {
                            keel::discard(peer_ref->channel.send(keel::to_underlying(IdeMsgType::PongResp), frame.request_id));
                            continue;
                        }
                        if (mt == IdeMsgType::ShutdownReq) {
                            // Secondary client disconnect never terminates the engine session.
                            keel::discard(peer_ref->channel.send(keel::to_underlying(IdeMsgType::PongResp), frame.request_id));
                            break;
                        }
                        if (mt == IdeMsgType::CancelReq) {
                            keel::discard(peer_ref->channel.send(keel::to_underlying(IdeMsgType::PongResp), frame.request_id));
                            continue;
                        }
                        keel::LockGuard<keel::Mutex> lock(hub->queue_mutex);
                        if (hub->stopping) {
                            break;
                        }
                        hub->queue.push_back(MultiClientHub::QueuedRequest{keel::move(frame), peer_ref, false});
                        hub->queue_cv.notify_one();
                    }
                    peer_ref->done.store(true, keel::MemoryOrder::Release);
                }, "numkit-ide-peer-rx");

                if (rx_res.is_ok()) {
                    peer->rx_thread = keel::move(rx_res.value());
                    peer->thread_started = true;
                    keel::LockGuard<keel::Mutex> lock(hub->clients_mutex);
                    hub->peers.push_back(keel::move(peer));
                } else {
                    peer->channel.close();
                }
            }
        }, "numkit-ide-accept");

        if (accept_res.is_ok()) {
            hub->accept_thread = keel::move(accept_res.value());
            hub->accept_started = true;
        } else {
            hub->listener.close();
            hub->endpoint.clear();
            resp.ok = false;
            resp.error_msg = keel::String::from("Failed to spawn multi-client accept thread");
            auto f = encode_client_endpoint_resp(req.request_id, resp);
            if (f.is_ok()) keel::discard(channel.send(f.value()));
            return;
        }
    }

    resp.ok = true;
    resp.endpoint = hub->endpoint.clone();
    auto f = encode_client_endpoint_resp(req.request_id, resp);
    if (f.is_ok()) {
        keel::discard(channel.send(f.value()));
    }
}

void IdeSession::finishDebugTransition(
    keel::u32 req_id,
    ExecStatus status,
    bool emit_resp,
    keel::ipc::IpcChannel& channel
) {
    if (debugSession_.takeClearScreen()) {
        sendClearScreenEvent(0u, channel);
    }
    const keel::String dbg_out = debugSession_.takeOutput();
    if (!dbg_out.empty()) {
        StdoutChunkEvent evt;
        evt.eval_request_id = 0u;
        evt.text = dbg_out.clone();
        auto sf = encode_stdout_chunk(evt);
        if (sf.is_ok()) {
            keel::discard(channel.send(sf.value()));
        }
    }

    DebugStateResponse resp;
    if (status == ExecStatus::Paused && debugSession_.isActive()) {
        pausedSnap_ = debugSession_.snapshot();
        resp.paused = true;
        resp.at_error_pause = debugSession_.atErrorPause();
        resp.line = pausedSnap_.line;
        resp.col = pausedSnap_.col;
        resp.selected_depth = keel::as<keel::u32>(debugSession_.selectedFrame());
        resp.function_name = pausedSnap_.functionName.empty()
            ? keel::String::from("<script>")
            : pausedSnap_.functionName.clone();
        resp.script_file = debugScriptFile_.clone();

        const keel::usize n_frames = pausedSnap_.callStack.size();
        resp.frames.reserve(n_frames);
        for (keel::usize i = 0u; i < n_frames; ++i) {
            const StackFrame& sf = pausedSnap_.callStack[n_frames - 1u - i];
            WireStackFrame wf;
            wf.file = sf.file.clone();
            wf.function_name = sf.functionName.empty()
                ? keel::String::from("<script>")
                : sf.functionName.clone();
            wf.line = sf.line;
            wf.col = sf.col;
            resp.frames.push_back(keel::move(wf));
        }

        const keel::Array<DebugSession::WatchResult> watch_vals = debugSession_.evalWatches();
        resp.watches.reserve(watch_vals.size());
        for (keel::usize i = 0u; i < watch_vals.size(); ++i) {
            WireWatchEntry we;
            we.expr = watch_vals[i].expr.clone();
            we.value = watch_vals[i].result.clone();
            resp.watches.push_back(keel::move(we));
        }

        if (resp.at_error_pause) {
            resp.error_msg = debugSession_.errorPauseMessage();
            resp.error_line = keel::as<keel::i32>(resp.line);
        }
    } else {
        pausedSnap_ = {};
        resp.paused = false;
        resp.script_file = debugScriptFile_.clone();
        resp.error_line = debugSession_.errorLine();
        resp.error_msg = debugSession_.errorMessage().clone();
        if (debugOriginPushed_) {
            engine_.popScriptOrigin();
            debugOriginPushed_ = false;
        }
    }

    pushWorkspaceSnap(0u, channel);
    pushFigureListIfChanged(channel);

    if (emit_resp) {
        auto rf = encode_debug_state_resp(req_id, resp);
        if (rf.is_ok()) {
            keel::discard(channel.send(rf.value()));
        }
    }
}

void IdeSession::handleDebugStart(const keel::ipc::Frame& req, keel::ipc::IpcChannel& channel) {
    auto dec = decode_debug_start_req(req.bytes());
    if (dec.is_err()) {
        sendError(req.request_id, keel::as<keel::i32>(dec.error().code), "Malformed DebugStartReq", channel);
        return;
    }
    const DebugStartRequest& dreq = dec.value();

    stopDebugIfActive();
    debugScriptDir_ = dreq.script_dir.clone();
    debugScriptFile_ = dreq.script_file.clone();
    if (!debugScriptDir_.empty() || !debugScriptFile_.empty()) {
        engine_.pushScriptOrigin("native", debugScriptDir_.as_ref(), debugScriptFile_.as_ref());
        debugOriginPushed_ = true;
    }

    debugSession_.clearWatches();
    for (keel::usize i = 0u; i < dreq.watches.size(); ++i) {
        debugSession_.addWatch(dreq.watches[i].as_ref());
    }

    if (dreq.step_first_line) {
        debugSession_.setStopOnError(false);
        debugSession_.setBreakpoints(keel::ArrayRef<keel::u16>{});
    } else {
        debugSession_.setStopOnError(dreq.stop_on_error);
        debugSession_.setBreakpoints(dreq.breakpoints.as_ref());
    }

    engine_.clearCancel();
    evalRunning_.store(true, keel::MemoryOrder::Release);
    const ExecStatus st = debugSession_.start(dreq.code.as_ref());
    evalRunning_.store(false, keel::MemoryOrder::Release);
    engine_.clearCancel();

    if (dreq.step_first_line && debugSession_.isActive()) {
        debugSession_.setStopOnError(dreq.stop_on_error);
        debugSession_.setBreakpoints(dreq.breakpoints.as_ref());
    }

    finishDebugTransition(req.request_id, st, true, channel);
}

void IdeSession::handleDebugStep(const keel::ipc::Frame& req, keel::ipc::IpcChannel& channel) {
    auto dec = decode_debug_step_req(req.bytes());
    if (dec.is_err()) {
        sendError(req.request_id, keel::as<keel::i32>(dec.error().code), "Malformed DebugStepReq", channel);
        return;
    }
    const DebugStepRequest& sreq = dec.value();

    if (!debugSession_.isActive()) {
        finishDebugTransition(req.request_id, ExecStatus::Completed, true, channel);
        return;
    }

    debugSession_.setStopOnError(sreq.stop_on_error);
    debugSession_.setBreakpoints(sreq.breakpoints.as_ref());
    debugSession_.clearWatches();
    for (keel::usize i = 0u; i < sreq.watches.size(); ++i) {
        debugSession_.addWatch(sreq.watches[i].as_ref());
    }

    if (sreq.action == WireDebugAction::Stop) {
        debugSession_.stop();
        finishDebugTransition(req.request_id, ExecStatus::Completed, true, channel);
        return;
    }

    engine_.clearCancel();
    evalRunning_.store(true, keel::MemoryOrder::Release);
    const ExecStatus st = debugSession_.resume(toEngineDebugAction(sreq.action));
    evalRunning_.store(false, keel::MemoryOrder::Release);
    engine_.clearCancel();

    finishDebugTransition(req.request_id, st, true, channel);
}

void IdeSession::handleDebugSelectFrame(const keel::ipc::Frame& req, keel::ipc::IpcChannel& channel) {
    auto dec = decode_debug_select_frame_req(req.bytes());
    if (dec.is_err()) {
        sendError(req.request_id, keel::as<keel::i32>(dec.error().code), "Malformed DebugSelectFrameReq", channel);
        return;
    }
    if (!debugSession_.isActive()) {
        finishDebugTransition(req.request_id, ExecStatus::Completed, true, channel);
        return;
    }

    const keel::usize target = keel::as<keel::usize>(dec.value().depth);
    while (debugSession_.selectedFrame() < target) {
        if (!debugSession_.frameUp()) break;
    }
    while (debugSession_.selectedFrame() > target) {
        if (!debugSession_.frameDown()) break;
    }

    finishDebugTransition(req.request_id, ExecStatus::Paused, true, channel);
}

void IdeSession::handleEval(const keel::ipc::Frame& req, keel::ipc::IpcChannel& channel, bool preCancelled) {
    auto dec = decode_eval_req(req.bytes());
    if (dec.is_err()) {
        sendError(req.request_id, keel::as<keel::i32>(dec.error().code), "Malformed EvalReq", channel);
        return;
    }
    const EvalRequest& ereq = dec.value();

    EvalResponse resp;
    if (preCancelled) {
        resp.ok = false;
        resp.cancelled = true;
        resp.error_msg = keel::String::from("Execution cancelled");
        auto f = encode_eval_resp(req.request_id, resp);
        if (f.is_ok()) keel::discard(channel.send(f.value()));
        return;
    }

    if (debugSession_.isActive() && !ereq.silent) {
        const keel::String dbg_out = debugSession_.eval(ereq.code.as_ref());
        if (debugSession_.takeClearScreen()) {
            sendClearScreenEvent(req.request_id, channel);
        }
        if (!dbg_out.empty()) {
            StdoutChunkEvent evt;
            evt.eval_request_id = req.request_id;
            evt.text = dbg_out.clone();
            if (evt.text.back() != '\n') {
                evt.text.append("\n");
            }
            auto sf = encode_stdout_chunk(evt);
            if (sf.is_ok()) keel::discard(channel.send(sf.value()));
        }
        resp.ok = !dbg_out.as_ref().starts_with("Error:");
        if (!resp.ok) {
            resp.error_msg = dbg_out.clone();
        }
        if (ereq.emit_workspace_snap) {
            finishDebugTransition(0u, ExecStatus::Paused, true, channel);
        }
        auto rf = encode_eval_resp(req.request_id, resp);
        if (rf.is_ok()) keel::discard(channel.send(rf.value()));
        return;
    }

    const keel::String prev_cwd = engine_.cwd().clone();

    const bool has_origin = !ereq.script_dir.empty() || !ereq.script_file.empty();
    Engine::EvalResult r;
    {
        ScopedEngineIoHooks io_hooks(
            engine_,
            [&](keel::StringRef text) {
                if (ereq.silent) return;
                StdoutChunkEvent evt;
                evt.eval_request_id = req.request_id;
                evt.text = keel::String::from(text);
                auto f = encode_stdout_chunk(evt);
                if (f.is_ok()) {
                    keel::discard(channel.send(f.value()));
                }
            },
            [&]() {
                if (ereq.silent) return;
                sendClearScreenEvent(req.request_id, channel);
            }
        );

        if (has_origin) {
            engine_.pushScriptOrigin("native", ereq.script_dir.as_ref(), ereq.script_file.as_ref());
            io_hooks.pop_origin = true;
        }

        engine_.clearCancel();
        evalRunning_.store(true, keel::MemoryOrder::Release);
        r = !ereq.script_file.empty()
            ? engine_.evalFileSourceSafe(ereq.code.as_ref(), /*suppressEntryDisplay=*/false)
            : engine_.evalSafe(ereq.code.as_ref());
        evalRunning_.store(false, keel::MemoryOrder::Release);
    }

    const bool was_cancelled = engine_.isCancelRequested();
    engine_.clearCancel();

    resp.ok = r.ok;
    resp.cancelled = (!r.ok && was_cancelled);
    resp.error_line = r.errorLine;
    resp.error_col = r.errorCol;
    resp.error_id = r.errorId.clone();
    resp.error_msg = r.errorMessage.clone();
    resp.error_file = r.errorFile.clone();
    resp.error_context = r.errorContext.clone();
    resp.error_stack.reserve(r.errorStack.size());
    for (keel::usize i = 0u; i < r.errorStack.size(); ++i) {
        WireStackFrame wf;
        wf.file = r.errorStack[i].file.clone();
        wf.function_name = r.errorStack[i].name.clone();
        wf.line = (r.errorStack[i].line > 0) ? keel::as<keel::u32>(r.errorStack[i].line) : 0u;
        const keel::i32 raw_col = (r.errorStack[i].col > 0)
            ? r.errorStack[i].col
            : ((i == 0u) ? r.errorCol : 0);
        wf.col = (raw_col > 0) ? keel::as<keel::u32>(raw_col) : 0u;
        resp.error_stack.push_back(keel::move(wf));
    }

    try {
        if (ereq.emit_workspace_snap) {
            pushWorkspaceSnap(0u, channel);
        }
        pushFigureListIfChanged(channel);
        if (engine_.cwd() != prev_cwd) {
            CwdResponse cwdr;
            cwdr.ok = true;
            cwdr.path = engine_.cwd().clone();
            auto cf = encode_cwd_resp(0u, cwdr);
            if (cf.is_ok()) keel::discard(channel.send(cf.value()));
        }
    } catch (...) {
        // Never allow post-eval notification failure to skip EvalResp and wedge the IDE client.
    }

    auto rf = encode_eval_resp(req.request_id, resp);
    if (rf.is_ok()) {
        keel::discard(channel.send(rf.value()));
    }
}

bool IdeSession::processFrame(const keel::ipc::Frame& req, keel::ipc::IpcChannel& channel) {
    const IdeMsgType mt = static_cast<IdeMsgType>(req.msg_type);
    switch (mt) {
    case IdeMsgType::PingReq: {
        keel::discard(channel.send(keel::to_underlying(IdeMsgType::PongResp), req.request_id));
        return true;
    }
    case IdeMsgType::CancelReq: {
        engine_.requestCancel();
        keel::discard(channel.send(keel::to_underlying(IdeMsgType::PongResp), req.request_id));
        return true;
    }
    case IdeMsgType::ShutdownReq: {
        engine_.requestCancel();
        keel::discard(channel.send(keel::to_underlying(IdeMsgType::PongResp), req.request_id));
        return false;
    }
    case IdeMsgType::EvalReq: {
        handleEval(req, channel, false);
        return true;
    }
    case IdeMsgType::ResetWorkspaceReq: {
        stopDebugIfActive();
        keel::discard(engine_.evalSafe("clear all"));
        pushWorkspaceSnap(req.request_id, channel, true);
        pushFigureListIfChanged(channel);
        return true;
    }
    case IdeMsgType::GetWorkspaceReq: {
        VarStatsScope req_scope = workspaceStatsScope_;
        if (decode_get_workspace_req(req.bytes(), req_scope)) {
            bool is_secondary_peer = false;
            if (activeHub_) {
                keel::LockGuard<keel::Mutex> lock(activeHub_->clients_mutex);
                for (keel::usize i = 0u; i < activeHub_->peers.size(); ++i) {
                    if (&activeHub_->peers[i]->channel == &channel) {
                        is_secondary_peer = true;
                        break;
                    }
                }
            }
            if (!is_secondary_peer) {
                workspaceStatsScope_ = req_scope;
            }
            pushWorkspaceSnap(req.request_id, channel, false, req_scope);
        } else {
            pushWorkspaceSnap(req.request_id, channel);
        }
        return true;
    }
    case IdeMsgType::GetVarShapeReq: {
        handleGetVarShape(engine_, debugSession_.isActive() ? &pausedSnap_ : nullptr, req, channel);
        return true;
    }
    case IdeMsgType::GetVarStatsReq: {
        handleGetVarStats(engine_, debugSession_.isActive() ? &pausedSnap_ : nullptr, req, channel);
        return true;
    }
    case IdeMsgType::GetVarTileReq: {
        handleGetVarTile(engine_, debugSession_.isActive() ? &pausedSnap_ : nullptr, req, channel);
        return true;
    }
    case IdeMsgType::InspectPathReq: {
        handleInspectPath(engine_, debugSession_.isActive() ? &pausedSnap_ : nullptr, req, channel);
        return true;
    }
    case IdeMsgType::MutateVarReq: {
        auto dec = decode_mutate_var_req(req.bytes());
        if (dec.is_err()) {
            sendError(req.request_id, keel::as<keel::i32>(dec.error().code), "Malformed MutateVarReq", channel);
            return true;
        }
        const MutateVarRequest& mreq = dec.value();
        MutateVarResponse resp;

        if (mreq.kind == MutateKind::DeleteVar) {
            if (!engine_.removeVariable(mreq.root_name.as_ref())) {
                resp.ok = false;
                resp.error_msg = keel::format("Variable '{}' not found", mreq.root_name);
            }
        } else if (mreq.kind == MutateKind::RenameVar || mreq.kind == MutateKind::DuplicateVar) {
            const Value* src = engine_.getVariable(mreq.root_name.as_ref());
            if (!src || src->isDeleted() || src->isUnset()) {
                resp.ok = false;
                resp.error_msg = keel::format("Variable '{}' not found", mreq.root_name);
            } else if (!isValidIdentifier(mreq.new_name.as_ref())) {
                resp.ok = false;
                resp.error_msg = keel::String::from("Invalid variable identifier");
            } else if (mreq.root_name != mreq.new_name) {
                Value copy = *src;
                engine_.setVariable(mreq.new_name.as_ref(), keel::move(copy));
                if (mreq.kind == MutateKind::RenameVar) {
                    keel::discard(engine_.removeVariable(mreq.root_name.as_ref()));
                }
            }
        } else if (mreq.kind == MutateKind::SetCellExpr) {
            keel::Array<Value> owners;
            keel::String err;
            const DebugSession::Snapshot* snap_ptr = debugSession_.isActive() ? &pausedSnap_ : nullptr;
            const Value* leaf = resolveValuePath(engine_, snap_ptr, mreq.root_name.as_ref(), mreq.path.as_ref(), owners, err);
            if (!leaf) {
                resp.ok = false;
                resp.error_msg = keel::move(err);
            } else {
                const keel::String stmt = buildAssignStatement(mreq, *leaf, err);
                if (stmt.empty()) {
                    resp.ok = false;
                    resp.error_msg = keel::move(err);
                } else if (debugSession_.isActive()) {
                    const keel::String dbg_out = debugSession_.eval(stmt.as_ref());
                    keel::discard(debugSession_.takeClearScreen());
                    if (dbg_out.as_ref().starts_with("Error:")) {
                        resp.ok = false;
                        resp.error_msg = dbg_out.clone();
                    }
                } else {
                    ScopedEngineIoHooks io_hooks(engine_, [](keel::StringRef) {}, []() {});
                    const Engine::EvalResult er = engine_.evalSafe(stmt.as_ref());
                    if (!er.ok) {
                        resp.ok = false;
                        resp.error_msg = er.errorMessage.clone();
                    }
                }
            }
        } else {
            const Value* root = engine_.getVariable(mreq.root_name.as_ref());
            if (!root || root->isDeleted() || root->isUnset()) {
                resp.ok = false;
                resp.error_msg = keel::format("Variable '{}' not found", mreq.root_name);
            } else {
                Value root_copy = *root;
                keel::String err;
                if (!mutateStructAtPath(root_copy, mreq.path.as_ref(), 0u, mreq, err)) {
                    resp.ok = false;
                    resp.error_msg = keel::move(err);
                } else {
                    engine_.setVariable(mreq.root_name.as_ref(), keel::move(root_copy));
                }
            }
        }

        if (resp.ok) {
            pushWorkspaceSnap(0u, channel);
        }
        auto f = encode_mutate_var_resp(req.request_id, resp);
        if (f.is_ok()) {
            keel::discard(channel.send(f.value()));
        }
        return true;
    }
    case IdeMsgType::GetCwdReq: {
        CwdResponse resp;
        resp.ok = true;
        resp.path = engine_.cwd().clone();
        auto f = encode_cwd_resp(req.request_id, resp);
        if (f.is_ok()) keel::discard(channel.send(f.value()));
        return true;
    }
    case IdeMsgType::SetCwdReq: {
        auto dec = decode_set_cwd_req(req.bytes());
        if (dec.is_err()) {
            sendError(req.request_id, keel::as<keel::i32>(dec.error().code), "Malformed SetCwdReq", channel);
            return true;
        }
        CwdResponse resp;
        try {
            engine_.setCwd(dec.value().path.as_ref());
            resp.ok = true;
            resp.path = engine_.cwd().clone();
        } catch (const std::exception& e) {
            resp.ok = false;
            resp.error_msg = keel::String::from(e.what());
        } catch (...) {
            resp.ok = false;
            resp.error_msg = keel::String::from("Failed to set working directory");
        }
        auto f = encode_cwd_resp(req.request_id, resp);
        if (f.is_ok()) keel::discard(channel.send(f.value()));
        return true;
    }
    case IdeMsgType::CompleteReq: {
        handleComplete(engine_, debugSession_.isActive() ? &pausedSnap_ : nullptr, req, channel);
        return true;
    }
    case IdeMsgType::CheckSyntaxReq: {
        handleCheckSyntax(req, channel);
        return true;
    }
    case IdeMsgType::DebugStartReq: {
        handleDebugStart(req, channel);
        return true;
    }
    case IdeMsgType::DebugStepReq: {
        handleDebugStep(req, channel);
        return true;
    }
    case IdeMsgType::DebugSelectFrameReq: {
        handleDebugSelectFrame(req, channel);
        return true;
    }
    case IdeMsgType::OpenClientEndpointReq: {
        handleOpenClientEndpoint(req, channel);
        return true;
    }
    case IdeMsgType::GetFigureListReq: {
        pushFigureList(req.request_id, channel);
        return true;
    }
    case IdeMsgType::QueryFigureViewReq: {
        auto dec = decode_figure_view_req(req.bytes());
        if (dec.is_err()) {
            sendError(req.request_id, keel::as<keel::i32>(dec.error().code), "Malformed QueryFigureViewReq", channel);
            return true;
        }
        const FigureViewResponse resp = buildFigureViewResponse(engine_, dec.value());
        auto f = encode_figure_view_resp(req.request_id, resp);
        if (f.is_ok()) {
            keel::discard(channel.send(f.value()));
        }
        return true;
    }
    case IdeMsgType::FigureHitTestReq: {
        auto dec = decode_figure_hit_test_req(req.bytes());
        if (dec.is_err()) {
            sendError(req.request_id, keel::as<keel::i32>(dec.error().code), "Malformed FigureHitTestReq", channel);
            return true;
        }
        const FigureHitTestResponse resp = handleFigureHitTest(engine_, dec.value());
        auto f = encode_figure_hit_test_resp(req.request_id, resp);
        if (f.is_ok()) {
            keel::discard(channel.send(f.value()));
        }
        return true;
    }
    case IdeMsgType::FigureInteractReq: {
        auto dec = decode_figure_interact_req(req.bytes());
        if (dec.is_err()) {
            sendError(req.request_id, keel::as<keel::i32>(dec.error().code), "Malformed FigureInteractReq", channel);
            return true;
        }
        const FigureInteractResponse resp = handleFigureInteract(engine_, dec.value());
        pushFigureListIfChanged(channel);
        auto f = encode_figure_interact_resp(req.request_id, resp);
        if (f.is_ok()) {
            keel::discard(channel.send(f.value()));
        }
        return true;
    }
    case IdeMsgType::FigureExportReq: {
        auto dec = decode_figure_export_req(req.bytes());
        if (dec.is_err()) {
            sendError(req.request_id, keel::as<keel::i32>(dec.error().code), "Malformed FigureExportReq", channel);
            return true;
        }
        const FigureExportResponse resp = handleFigureExport(engine_, dec.value());
        auto f = encode_figure_export_resp(req.request_id, resp);
        if (f.is_ok()) {
            keel::discard(channel.send(f.value()));
        }
        return true;
    }
    default:
        sendError(req.request_id, keel::as<keel::i32>(keel::ErrorCode::InvalidData), "Unknown IDE message type", channel);
        return true;
    }
}

keel::i32 IdeSession::runBlocking(keel::ipc::IpcChannel& channel) {
    MultiClientHub hub;
    hub.primary = &channel;
    activeHub_ = &hub;

    auto reader_res = keel::Thread::spawn([&]() {
        for (;;) {
            auto rx = channel.recv();
            if (rx.is_err()) {
                engine_.requestCancel();
                keel::LockGuard<keel::Mutex> lock(hub.queue_mutex);
                hub.stopping = true;
                hub.queue_cv.notify_all();
                break;
            }
            keel::ipc::Frame frame = keel::move(rx.value());
            const IdeMsgType mt = static_cast<IdeMsgType>(frame.msg_type);
            if (mt == IdeMsgType::PingReq) {
                keel::discard(channel.send(keel::to_underlying(IdeMsgType::PongResp), frame.request_id));
                continue;
            }
            if (mt == IdeMsgType::CancelReq) {
                keel::LockGuard<keel::Mutex> lock(hub.queue_mutex);
                if (evalRunning_.load(keel::MemoryOrder::Acquire)) {
                    engine_.requestCancel();
                }
                for (keel::usize i = 0u; i < hub.queue.size(); ++i) {
                    if (hub.queue[i].peer == nullptr &&
                        static_cast<IdeMsgType>(hub.queue[i].frame.msg_type) == IdeMsgType::EvalReq) {
                        hub.queue[i].cancelled = true;
                    }
                }
                keel::discard(channel.send(keel::to_underlying(IdeMsgType::PongResp), frame.request_id));
                continue;
            }
            if (mt == IdeMsgType::ShutdownReq) {
                engine_.requestCancel();
                keel::discard(channel.send(keel::to_underlying(IdeMsgType::PongResp), frame.request_id));
                keel::LockGuard<keel::Mutex> lock(hub.queue_mutex);
                hub.stopping = true;
                hub.queue_cv.notify_all();
                break;
            }

            keel::LockGuard<keel::Mutex> lock(hub.queue_mutex);
            hub.queue.push_back(MultiClientHub::QueuedRequest{keel::move(frame), {}, false});
            hub.queue_cv.notify_one();
        }
    }, "numkit-ide-rx");

    // RAII guard declared AFTER `reader_res` so destruction ALWAYS closes IPC channels before
    // `reader_res` (`keel::Thread::~Thread()`) attempts `join()`, making unwind deadlocks impossible.
    struct SessionShutdownGuard {
        IdeSession* self;
        MultiClientHub* hub;
        keel::ipc::IpcChannel* channel;
        keel::Result<keel::Thread>* reader_res;

        ~SessionShutdownGuard() noexcept {
            {
                keel::LockGuard<keel::Mutex> lock(hub->queue_mutex);
                hub->stopping = true;
                hub->queue_cv.notify_all();
            }
            if (hub->listener.is_open()) {
                hub->listener.close();
            }
            if (hub->accept_started) {
                hub->accept_thread.join();
                hub->accept_started = false;
            }
            keel::Array<keel::Arc<ClientPeer>> remaining_peers;
            {
                keel::LockGuard<keel::Mutex> lock(hub->clients_mutex);
                remaining_peers = keel::move(hub->peers);
            }
            for (keel::usize i = 0u; i < remaining_peers.size(); ++i) {
                remaining_peers[i]->channel.close();
                if (remaining_peers[i]->thread_started) {
                    remaining_peers[i]->rx_thread.join();
                    remaining_peers[i]->thread_started = false;
                }
            }
            remaining_peers.clear();
            if (reader_res->is_ok()) {
                channel->close();
                reader_res->value().join();
            }
            self->activeHub_ = nullptr;
        }
    } shutdown_guard{this, &hub, &channel, &reader_res};

    for (;;) {
        hub.reapDonePeers();
        MultiClientHub::QueuedRequest item;
        {
            keel::UniqueLock<keel::Mutex> lock(hub.queue_mutex);
            hub.queue_cv.wait(lock, [&]() { return hub.stopping || !hub.queue.empty(); });
            if (hub.queue.empty() && hub.stopping) {
                break;
            }
            item = keel::move(hub.queue.front());
            hub.queue.pop_front();
        }

        keel::ipc::IpcChannel& target_ch = (item.peer != nullptr) ? item.peer->channel : channel;
        if (!target_ch.is_open()) {
            continue;
        }

        const IdeMsgType msg_type = static_cast<IdeMsgType>(item.frame.msg_type);
        try {
            if (msg_type == IdeMsgType::EvalReq) {
                handleEval(item.frame, target_ch, item.cancelled);
            } else {
                const bool keep_running = processFrame(item.frame, target_ch);
                if (!keep_running && item.peer == nullptr) {
                    break;
                }
            }
        } catch (const std::exception& e) {
            if (msg_type == IdeMsgType::EvalReq) {
                EvalResponse err_resp;
                err_resp.ok = false;
                err_resp.error_msg = keel::format("Internal worker error: {}", e.what());
                auto ef = encode_eval_resp(item.frame.request_id, err_resp);
                if (ef.is_ok()) keel::discard(target_ch.send(ef.value()));
            } else {
                sendError(
                    item.frame.request_id,
                    keel::as<keel::i32>(keel::ErrorCode::Unknown),
                    keel::format("Internal worker error: {}", e.what()).as_ref(),
                    target_ch
                );
            }
        } catch (...) {
            if (msg_type == IdeMsgType::EvalReq) {
                EvalResponse err_resp;
                err_resp.ok = false;
                err_resp.error_msg = keel::String::from("Unknown internal worker error");
                auto ef = encode_eval_resp(item.frame.request_id, err_resp);
                if (ef.is_ok()) keel::discard(target_ch.send(ef.value()));
            } else {
                sendError(
                    item.frame.request_id,
                    keel::as<keel::i32>(keel::ErrorCode::Unknown),
                    "Unknown internal worker error",
                    target_ch
                );
            }
        }
    }

    return 0;
}

} // namespace numkit::ide
