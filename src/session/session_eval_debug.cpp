#include "session/session_state.hpp"

#include "figure/figure_internal.hpp"
#include "figure/figure_service.hpp"
#include "format/value_format.hpp"
#include "workspace/var_service.hpp"

#include <keel/exception.h>
#include <keel/format.h>
#include <keel/math.h>
#include <numkit/graphics/graphics_scene.hpp>
#include <numkit/graphics/library.hpp>

namespace numkit::ide {

namespace {

struct ScopedEvalRunning {
    keel::Atomic<bool>& flag;
    explicit ScopedEvalRunning(keel::Atomic<bool>& f) noexcept : flag(f) {}
    ScopedEvalRunning(const ScopedEvalRunning&) = delete;
    ScopedEvalRunning& operator=(const ScopedEvalRunning&) = delete;
    ~ScopedEvalRunning() noexcept {
        flag.store(false, keel::MemoryOrder::Release);
    }
};

} // namespace

void IdeSession::Impl::stopDebugIfActive() {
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


void IdeSession::Impl::finishDebugTransition(
    keel::u32 req_id,
    ExecStatus status,
    bool emit_resp,
    keel::ipc::IpcChannel& channel
) {
    if (debugSession_.takeClearScreen()) {
        worker_detail::sendClearScreenEvent(0u, channel);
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
    endEvalTelemetryWindow(channel);

    if (emit_resp) {
        auto rf = encode_debug_state_resp(req_id, resp);
        if (rf.is_ok()) {
            keel::discard(channel.send(rf.value()));
        }
    }
}

void IdeSession::Impl::handleDebugStart(const keel::ipc::Frame& req, keel::ipc::IpcChannel& channel) {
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

    const keel::String prev_cwd = engine_.cwd().clone();
    const auto prev_paths = snapshotEngineSearchPath();

    engine_.clearCancel();
    ExecStatus st = ExecStatus::Completed;
    {
        beginEvalTelemetryWindow();
        ScopedEvalRunning running_guard(evalRunning_);
        st = debugSession_.start(dreq.code.as_ref());
    }
    engine_.clearCancel();

    if (dreq.step_first_line && debugSession_.isActive()) {
        debugSession_.setStopOnError(dreq.stop_on_error);
        debugSession_.setBreakpoints(dreq.breakpoints.as_ref());
    }

    worker_detail::reconcileFigureStylesAfterEngineMutation(numkit::gfx::scene(engine_), engine_.allocator());
    refreshResolverSnapshot();
    finishDebugTransition(req.request_id, st, true, channel);
    pushCwdIfChanged(prev_cwd.as_ref(), channel);
    pushSearchPathIfChanged(prev_paths.as_ref(), channel);
}

void IdeSession::Impl::handleDebugStep(const keel::ipc::Frame& req, keel::ipc::IpcChannel& channel) {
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
        if (hasAnyTelemetrySubscriber()) {
            pendingTelemetryIdleSettle_ = false;
            EngineTelemetryEvent evt;
            evt.cpu_percent = 0.0f;
            evt.ram_bytes = queryProcessRamBytes();
            pushTelemetryToSubscribers(evt, &channel);
        }
        return;
    }

    const keel::String prev_cwd = engine_.cwd().clone();
    const auto prev_paths = snapshotEngineSearchPath();

    engine_.clearCancel();
    ExecStatus st = ExecStatus::Completed;
    {
        beginEvalTelemetryWindow();
        ScopedEvalRunning running_guard(evalRunning_);
        st = debugSession_.resume(worker_detail::toEngineDebugAction(sreq.action));
    }
    engine_.clearCancel();

    worker_detail::reconcileFigureStylesAfterEngineMutation(numkit::gfx::scene(engine_), engine_.allocator());
    refreshResolverSnapshot();
    finishDebugTransition(req.request_id, st, true, channel);
    pushCwdIfChanged(prev_cwd.as_ref(), channel);
    pushSearchPathIfChanged(prev_paths.as_ref(), channel);
}

void IdeSession::Impl::handleDebugSelectFrame(const keel::ipc::Frame& req, keel::ipc::IpcChannel& channel) {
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

void IdeSession::Impl::handleEval(const keel::ipc::Frame& req, keel::ipc::IpcChannel& channel, bool preCancelled) {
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
        const keel::String prev_cwd = engine_.cwd().clone();
        const auto prev_paths = snapshotEngineSearchPath();
        keel::String dbg_out;
        {
            beginEvalTelemetryWindow();
            ScopedEvalRunning running_guard(evalRunning_);
            dbg_out = debugSession_.eval(ereq.code.as_ref());
        }
        if (debugSession_.takeClearScreen()) {
            worker_detail::sendClearScreenEvent(req.request_id, channel);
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
        try {
            refreshResolverSnapshot();
            pushCwdIfChanged(prev_cwd.as_ref(), channel);
            pushSearchPathIfChanged(prev_paths.as_ref(), channel);
        } catch (...) {
            // Never allow post-eval notification failure to skip EvalResp and wedge the IDE client.
        }
        if (!ereq.emit_workspace_snap) {
            endEvalTelemetryWindow(channel);
        }
        auto rf = encode_eval_resp(req.request_id, resp);
        if (rf.is_ok()) keel::discard(channel.send(rf.value()));
        return;
    }

    const keel::String prev_cwd = engine_.cwd().clone();
    const auto prev_paths = snapshotEngineSearchPath();

    const bool has_origin = !ereq.script_dir.empty() || !ereq.script_file.empty();
    Engine::EvalResult r;
    {
        worker_detail::ScopedEngineIoHooks io_hooks(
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
                worker_detail::sendClearScreenEvent(req.request_id, channel);
            }
        );

        if (has_origin) {
            engine_.pushScriptOrigin("native", ereq.script_dir.as_ref(), ereq.script_file.as_ref());
            io_hooks.pop_origin = true;
        }

        engine_.clearCancel();
        {
            beginEvalTelemetryWindow();
            ScopedEvalRunning running_guard(evalRunning_);
            r = !ereq.script_file.empty()
                ? engine_.evalFileSourceSafe(ereq.code.as_ref(), /*suppressEntryDisplay=*/false)
                : engine_.evalSafe(ereq.code.as_ref());
        }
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
        worker_detail::reconcileFigureStylesAfterEngineMutation(numkit::gfx::scene(engine_), engine_.allocator());
        refreshResolverSnapshot();
        if (ereq.emit_workspace_snap) {
            pushWorkspaceSnap(0u, channel);
        }
        pushFigureListIfChanged(channel);
        pushCwdIfChanged(prev_cwd.as_ref(), channel);
        pushSearchPathIfChanged(prev_paths.as_ref(), channel);
    } catch (...) {
        // Never allow post-eval notification failure to skip EvalResp and wedge the IDE client.
    }

    endEvalTelemetryWindow(channel);

    auto rf = encode_eval_resp(req.request_id, resp);
    if (rf.is_ok()) {
        keel::discard(channel.send(rf.value()));
    }
}


} // namespace numkit::ide
