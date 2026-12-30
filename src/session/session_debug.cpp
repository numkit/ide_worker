#include "session/session_state.hpp"
#include "session/nk_ui_worker_host.hpp"

#include "figure/figure_internal.hpp"
#include "figure/figure_service.hpp"
#include "format/value_format.hpp"
#include "workspace/var_service.hpp"

#include <keel/exception.h>
#include <keel/format.h>
#include <keel/fs.h>
#include <numkit/graphics/graphics_scene.hpp>

namespace numkit::ide {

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


void IdeSession::Impl::applyWireBreakpoints(
    keel::ArrayRef<WireBreakpoint> file_bps,
    keel::ArrayRef<keel::u16> legacy_bps,
    bool force_replace_file_bps
) {
    if (!file_bps.empty() || force_replace_file_bps) {
        keel::Array<DebugSession::FileBreakpoint> conv;
        conv.reserve(file_bps.size());
        for (keel::usize i = 0u; i < file_bps.size(); ++i) {
            if (file_bps[i].line == 0u) {
                continue;
            }
            conv.push_back(DebugSession::FileBreakpoint{
                file_bps[i].file.clone(),
                file_bps[i].line,
                file_bps[i].condition.clone(),
            });
        }
        debugSession_.setFileBreakpoints(conv.as_ref());
        hasSyncedIdeBreakpoints_.store(true, keel::MemoryOrder::Release);
    } else if (!legacy_bps.empty()) {
        debugSession_.setBreakpoints(legacy_bps);
        hasSyncedIdeBreakpoints_.store(false, keel::MemoryOrder::Release);
    } else if (!hasSyncedIdeBreakpoints_.load(keel::MemoryOrder::Acquire)) {
        debugSession_.setBreakpoints(keel::ArrayRef<keel::u16>{});
    }
}

void IdeSession::Impl::handleSyncBreakpoints(const keel::ipc::Frame& req) {
    auto dec = decode_sync_breakpoints_req(req.bytes());
    if (dec.is_err()) {
        return;
    }
    const SyncBreakpointsRequest& sreq = dec.value();
    applyWireBreakpoints(sreq.breakpoints.as_ref(), keel::ArrayRef<keel::u16>{}, true);
    syncedStopOnError_.store(sreq.stop_on_error, keel::MemoryOrder::Release);
}

void IdeSession::Impl::finishDebugTransition(
    keel::u32 req_id,
    ExecStatus status,
    bool emit_resp,
    keel::ipc::IpcChannel& channel,
    bool was_cancelled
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
    if (was_cancelled) {
        stopDebugIfActive();
        resp.paused = false;
        resp.cancelled = true;
        resp.error_line = 0;
        resp.error_msg.clear();
    } else if (status == ExecStatus::Paused && debugSession_.isActive()) {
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
        worker_detail::fillDebugSessionError(debugSession_, resp);
        if (debugOriginPushed_) {
            engine_.popScriptOrigin();
            debugOriginPushed_ = false;
        }
    }

    pushWorkspaceSnap(0u, channel);
    if (hasUnpushedFigureChanges()) {
        pushWatchedFigureViews(channel, /*enforce_backpressure=*/false);
    } else {
        pushFigureListIfChanged(channel);
    }
    endEvalTelemetryWindow(channel);
    pushVfsDeltaIfEnabled(channel);

    if (emit_resp) {
        auto rf = encode_debug_state_resp(req_id, resp);
        if (rf.is_ok()) {
            keel::discard(channel.send(rf.value()));
        }
    }
}

void IdeSession::Impl::handleDebugStart(const keel::ipc::Frame& req, keel::ipc::IpcChannel& channel, bool preCancelled) {
    auto dec = decode_debug_start_req(req.bytes());
    if (dec.is_err()) {
        sendError(req.request_id, keel::as<keel::i32>(dec.error().code), "Malformed DebugStartReq", channel);
        return;
    }
    const DebugStartRequest& dreq = dec.value();

    if (preCancelled) {
        stopDebugIfActive();
        finishDebugTransition(req.request_id, ExecStatus::Completed, true, channel, /*was_cancelled=*/true);
        return;
    }

    stopDebugIfActive();
    debugScriptDir_ = dreq.script_dir.empty() ? keel::String{} : keel::path_normalize(dreq.script_dir.as_ref());
    debugScriptFile_ = dreq.script_file.empty() ? keel::String{} : keel::path_normalize(dreq.script_file.as_ref());
    if (!debugScriptDir_.empty() || !debugScriptFile_.empty()) {
        engine_.pushScriptOrigin("native", debugScriptDir_.as_ref(), debugScriptFile_.as_ref());
        debugOriginPushed_ = true;
    }

    debugSession_.clearWatches();
    for (keel::usize i = 0u; i < dreq.watches.size(); ++i) {
        debugSession_.addWatch(dreq.watches[i].as_ref());
    }

    const bool stop_err = dreq.stop_on_error || syncedStopOnError_.load(keel::MemoryOrder::Acquire);
    debugSession_.setStopOnError(dreq.step_first_line ? false : stop_err);
    applyWireBreakpoints(dreq.file_breakpoints.as_ref(), dreq.breakpoints.as_ref(),
                         !dreq.file_breakpoints.empty());

    const keel::String prev_cwd = engine_.cwd().clone();
    const auto prev_paths = snapshotEngineSearchPath();

    engine_.clearCancel();
    ExecStatus st = ExecStatus::Completed;
    {
        worker_detail::ScopedNkUiChannel ui_ch_guard(
            nkUiHost_.get(), activeEvalChannel_, channel, activeHub_ != nullptr
        );
        worker_detail::ScopedDebugLiveContext dbg_live(
            activeEvalChannel_, debugSession_, channel, 0u, /*enable_live_stdout=*/true
        );
        beginEvalTelemetryWindow();
        worker_detail::ScopedEvalRunning running_guard(evalRunning_);
        if (dreq.first_line > 1u || !dreq.context_code.empty()) {
            st = debugSession_.startSection(
                dreq.code.as_ref(),
                keel::max<keel::u32>(1u, dreq.first_line),
                dreq.context_code.as_ref(),
                dreq.step_first_line
            );
        } else {
            st = debugSession_.start(dreq.code.as_ref(), dreq.step_first_line);
        }
    }
    const bool was_cancelled = engine_.isCancelRequested() || debugSession_.wasCancelled();
    engine_.clearCancel();

    if (!was_cancelled && dreq.step_first_line && debugSession_.isActive()) {
        debugSession_.setStopOnError(stop_err);
    }

    worker_detail::reconcileFigureStylesAfterEngineMutation(numkit::gfx::scene(engine_), engine_.allocator());
    refreshResolverSnapshot();
    finishDebugTransition(req.request_id, st, true, channel, was_cancelled);
    pushCwdIfChanged(prev_cwd.as_ref(), channel);
    pushSearchPathIfChanged(prev_paths.as_ref(), channel);
}

void IdeSession::Impl::handleDebugStep(const keel::ipc::Frame& req, keel::ipc::IpcChannel& channel, bool preCancelled) {
    auto dec = decode_debug_step_req(req.bytes());
    if (dec.is_err()) {
        sendError(req.request_id, keel::as<keel::i32>(dec.error().code), "Malformed DebugStepReq", channel);
        return;
    }
    const DebugStepRequest& sreq = dec.value();

    if (preCancelled) {
        stopDebugIfActive();
        finishDebugTransition(req.request_id, ExecStatus::Completed, true, channel, /*was_cancelled=*/true);
        return;
    }

    if (!debugSession_.isActive()) {
        finishDebugTransition(req.request_id, ExecStatus::Completed, true, channel);
        return;
    }

    const bool stop_err = sreq.stop_on_error || syncedStopOnError_.load(keel::MemoryOrder::Acquire);
    debugSession_.setStopOnError(stop_err);
    if (!sreq.file_breakpoints.empty() || !sreq.breakpoints.empty()
        || !hasSyncedIdeBreakpoints_.load(keel::MemoryOrder::Acquire)) {
        applyWireBreakpoints(sreq.file_breakpoints.as_ref(), sreq.breakpoints.as_ref(),
                             !sreq.file_breakpoints.empty());
    }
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
        worker_detail::ScopedNkUiChannel ui_ch_guard(
            nkUiHost_.get(), activeEvalChannel_, channel, activeHub_ != nullptr
        );
        worker_detail::ScopedDebugLiveContext dbg_live(
            activeEvalChannel_, debugSession_, channel, 0u, /*enable_live_stdout=*/true
        );
        beginEvalTelemetryWindow();
        worker_detail::ScopedEvalRunning running_guard(evalRunning_);
        st = debugSession_.resume(worker_detail::toEngineDebugAction(sreq.action));
    }
    const bool was_cancelled = engine_.isCancelRequested() || debugSession_.wasCancelled();
    engine_.clearCancel();

    worker_detail::reconcileFigureStylesAfterEngineMutation(numkit::gfx::scene(engine_), engine_.allocator());
    refreshResolverSnapshot();
    finishDebugTransition(req.request_id, st, true, channel, was_cancelled);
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

} // namespace numkit::ide
