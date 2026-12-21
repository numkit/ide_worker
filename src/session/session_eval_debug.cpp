#include "session/session_state.hpp"

#include "figure/figure_internal.hpp"
#include "figure/figure_service.hpp"
#include "format/value_format.hpp"
#include "workspace/var_service.hpp"

#include <keel/exception.h>
#include <keel/format.h>
#include <keel/fs.h>
#include <keel/math.h>
#include <numkit/graphics/graphics_scene.hpp>
#include <numkit/graphics/library.hpp>

namespace numkit::ide {

namespace {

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

bool isSimpleScriptIdentifier(keel::StringRef s) noexcept {
    if (s.empty()) {
        return false;
    }
    const char c0 = s[0u];
    const bool valid_start = (c0 >= 'A' && c0 <= 'Z') || (c0 >= 'a' && c0 <= 'z') || c0 == '_';
    if (!valid_start) {
        return false;
    }
    for (keel::usize i = 1u; i < s.size(); ++i) {
        const char c = s[i];
        const bool valid = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')
                           || (c >= '0' && c <= '9') || c == '_';
        if (!valid) {
            return false;
        }
    }
    return s != "true" && s != "false" && s != "end" && s != "return";
}

bool isFunctionOrClassFile(keel::StringRef src) noexcept {
    keel::usize pos = 0u;
    if (src.size() >= 3u
        && keel::as<keel::u8>(src[0u]) == 0xEFu
        && keel::as<keel::u8>(src[1u]) == 0xBBu
        && keel::as<keel::u8>(src[2u]) == 0xBFu) {
        pos = 3u;
    }
    while (pos < src.size()) {
        const keel::usize nl = src.find('\n', pos);
        const keel::usize end = (nl == keel::kInvalidIndex) ? src.size() : nl;
        keel::StringRef line = src.substr(pos, end - pos);
        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1u);
        }
        const keel::StringRef trimmed = line.trim();
        if (!trimmed.empty() && trimmed[0u] != '%') {
            if (trimmed.starts_with("function") && trimmed.size() > 8u) {
                const char n = trimmed[8u];
                if (n == ' ' || n == '\t' || n == '[' || n == '(') {
                    return true;
                }
            }
            if (trimmed.starts_with("classdef") && trimmed.size() > 8u) {
                const char n = trimmed[8u];
                if (n == ' ' || n == '\t' || n == '(') {
                    return true;
                }
            }
            return false;
        }
        if (nl == keel::kInvalidIndex) {
            break;
        }
        pos = nl + 1u;
    }
    return false;
}

bool tryResolveTopLevelScriptCommand(
    Engine& engine,
    keel::ArrayRef<keel::String> search_paths,
    keel::StringRef raw_code,
    keel::String& out_code,
    keel::String& out_dir,
    keel::String& out_file
) {
    keel::StringRef cmd = raw_code.trim();
    while (!cmd.empty() && (cmd.back() == ';' || cmd.back() == ' ' || cmd.back() == '\t'
                            || cmd.back() == '\r' || cmd.back() == '\n')) {
        cmd.remove_suffix(1u);
    }
    if (!isSimpleScriptIdentifier(cmd)) {
        return false;
    }
    if (engine.getVariable(cmd) != nullptr) {
        return false;
    }

    const keel::String fname = keel::format("{}.m", cmd);
    keel::String candidate;
    if (!engine.cwd().empty()) {
        keel::String p = keel::path_join(engine.cwd(), fname.as_ref());
        if (keel::fs_is_file(p.as_ref())) {
            candidate = keel::move(p);
        }
    }
    if (candidate.empty()) {
        for (keel::usize i = 0u; i < search_paths.size(); ++i) {
            if (search_paths[i].empty()) {
                continue;
            }
            keel::String p = keel::path_join(search_paths[i].as_ref(), fname.as_ref());
            if (keel::fs_is_file(p.as_ref())) {
                candidate = keel::move(p);
                break;
            }
        }
    }
    if (candidate.empty()) {
        return false;
    }

    auto rp = keel::fs_realpath(candidate.as_ref());
    const keel::String resolved_path = rp.is_ok()
        ? keel::move(rp.value())
        : keel::path_normalize(candidate.as_ref());
    auto txt = keel::fs_read_text(resolved_path.as_ref());
    if (!txt.is_ok()) {
        return false;
    }
    if (isFunctionOrClassFile(txt.value().as_ref())) {
        return false;
    }

    out_code = keel::move(txt.value());
    out_file = resolved_path.clone();
    out_dir = keel::String::from(keel::path_dirname(out_file.as_ref()));
    return true;
}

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
        fillDebugSessionError(debugSession_, resp);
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

    const bool stop_err = dreq.stop_on_error || syncedStopOnError_.load(keel::MemoryOrder::Acquire);
    debugSession_.setStopOnError(dreq.step_first_line ? false : stop_err);
    applyWireBreakpoints(dreq.file_breakpoints.as_ref(), dreq.breakpoints.as_ref(),
                         !dreq.file_breakpoints.empty());

    const keel::String prev_cwd = engine_.cwd().clone();
    const auto prev_paths = snapshotEngineSearchPath();

    engine_.clearCancel();
    ExecStatus st = ExecStatus::Completed;
    {
        beginEvalTelemetryWindow();
        ScopedEvalRunning running_guard(evalRunning_);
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
        beginEvalTelemetryWindow();
        ScopedEvalRunning running_guard(evalRunning_);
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
    const bool synced_stop_err = syncedStopOnError_.load(keel::MemoryOrder::Acquire);
    const bool run_in_debugger = !debugSession_.isActive() && !ereq.silent
                                 && ereq.emit_workspace_snap
                                 && (debugSession_.hasFileBreakpoints() || synced_stop_err);

    if (run_in_debugger) {
        stopDebugIfActive();
        keel::String resolved_code;
        keel::String eff_dir = ereq.script_dir.clone();
        keel::String eff_file = ereq.script_file.clone();
        keel::StringRef eval_code = ereq.code.as_ref();
        if (!has_origin
            && tryResolveTopLevelScriptCommand(
                engine_, prev_paths.as_ref(), ereq.code.as_ref(),
                resolved_code, eff_dir, eff_file)) {
            eval_code = resolved_code.as_ref();
        }
        debugScriptDir_ = eff_dir.clone();
        debugScriptFile_ = eff_file.clone();
        if (!debugScriptDir_.empty() || !debugScriptFile_.empty()) {
            engine_.pushScriptOrigin("native", debugScriptDir_.as_ref(), debugScriptFile_.as_ref());
            debugOriginPushed_ = true;
        }
        debugSession_.setStopOnError(synced_stop_err);

        engine_.clearCancel();
        ExecStatus st = ExecStatus::Completed;
        {
            beginEvalTelemetryWindow();
            ScopedEvalRunning running_guard(evalRunning_);
            if (ereq.first_line > 1u || !ereq.context_code.empty()) {
                st = debugSession_.startSection(
                    eval_code,
                    keel::max<keel::u32>(1u, ereq.first_line),
                    ereq.context_code.as_ref()
                );
            } else {
                st = debugSession_.start(eval_code);
            }
        }
        const bool was_cancelled = engine_.isCancelRequested() || debugSession_.wasCancelled();
        engine_.clearCancel();

        worker_detail::reconcileFigureStylesAfterEngineMutation(numkit::gfx::scene(engine_), engine_.allocator());
        refreshResolverSnapshot();

        if (was_cancelled) {
            stopDebugIfActive();
            resp.ok = false;
            resp.cancelled = true;
            resp.error_msg = keel::String::from("Execution cancelled");
            endEvalTelemetryWindow(channel);
        } else if (st == ExecStatus::Paused && debugSession_.isActive()) {
            finishDebugTransition(0u, st, true, channel, false);
            resp.ok = true;
        } else {
            if (debugSession_.takeClearScreen()) {
                worker_detail::sendClearScreenEvent(req.request_id, channel);
            }
            const keel::String dbg_out = debugSession_.takeOutput();
            if (!dbg_out.empty()) {
                StdoutChunkEvent evt;
                evt.eval_request_id = req.request_id;
                evt.text = dbg_out.clone();
                auto sf = encode_stdout_chunk(evt);
                if (sf.is_ok()) keel::discard(channel.send(sf.value()));
            }
            fillDebugSessionError(debugSession_, resp);
            resp.ok = resp.error_msg.empty();
            stopDebugIfActive();
            pushWorkspaceSnap(0u, channel);
            pushFigureListIfChanged(channel);
            endEvalTelemetryWindow(channel);
        }
        pushCwdIfChanged(prev_cwd.as_ref(), channel);
        pushSearchPathIfChanged(prev_paths.as_ref(), channel);

        auto rf = encode_eval_resp(req.request_id, resp);
        if (rf.is_ok()) {
            keel::discard(channel.send(rf.value()));
        }
        return;
    }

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
            if (ereq.first_line > 1u || !ereq.context_code.empty()) {
                r = engine_.evalSectionSafe(
                    ereq.code.as_ref(),
                    keel::max<keel::u32>(1u, ereq.first_line),
                    ereq.context_code.as_ref()
                );
            } else {
                r = !ereq.script_file.empty()
                    ? engine_.evalFileSourceSafe(ereq.code.as_ref(), /*suppressEntryDisplay=*/false)
                    : engine_.evalSafe(ereq.code.as_ref());
            }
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
