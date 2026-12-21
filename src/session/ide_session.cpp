#include "session/session_state.hpp"

#include "figure/figure_service.hpp"
#include "format/value_format.hpp"
#include "workspace/symbol_definition.hpp"
#include "workspace/var_service.hpp"

#include <keel/exception.h>
#include <keel/format.h>
#include <keel/fs.h>
#include <keel/math.h>
#include <keel/process.h>
#include <keel/sysinfo.h>
#include <keel/time.h>
#include <numkit/graphics/library.hpp>

namespace numkit::ide {

IdeSession::Impl::Impl()
    : debugSession_(engine_)
    , lastSceneGen_(0u)
    , availCores_(keel::max<keel::u32>(1u, keel::sys_available_cpu_count()))
{
    GraphicsLibrary::install(engine_);
    lastSceneGen_ = currentSceneGeneration(engine_);
    refreshResolverSnapshot();
}

IdeSession::Impl::~Impl() {
    stopDebugIfActive();
}

void IdeSession::Impl::refreshResolverSnapshot() {
    invalidateMatlabGenpathCache();
    const SymbolResolverSnapshot prev = copyResolverSnapshot();
    SymbolResolverSnapshot next = buildSymbolResolverSnapshot(engine_, &prev);
    keel::LockGuard<keel::Mutex> lock(resolverSnapMutex_);
    resolverSnap_ = keel::move(next);
}

SymbolResolverSnapshot IdeSession::Impl::copyResolverSnapshot() const {
    keel::LockGuard<keel::Mutex> lock(resolverSnapMutex_);
    return resolverSnap_.clone();
}

keel::Array<keel::String> IdeSession::Impl::snapshotEngineSearchPath() const {
    const auto& src = engine_.path();
    keel::Array<keel::String> out;
    out.reserve(src.size());
    for (keel::usize i = 0u; i < src.size(); ++i) {
        out.push_back(src[i].clone());
    }
    return out;
}

void IdeSession::Impl::pushSearchPath(
    keel::u32 req_id,
    bool ok,
    keel::StringRef err_msg,
    keel::ipc::IpcChannel& channel,
    bool broadcast_others
) {
    SearchPathResponse resp;
    resp.ok = ok;
    resp.error_msg = keel::String::from(err_msg);
    resp.paths = snapshotEngineSearchPath();

    if (req_id == 0u) {
        auto f = encode_search_path_resp(0u, resp);
        if (f.is_ok()) {
            if (activeHub_) {
                broadcastFrame(f.value(), nullptr);
            } else {
                keel::discard(channel.send(f.value()));
            }
        }
        return;
    }

    auto f = encode_search_path_resp(req_id, resp);
    if (f.is_ok()) {
        keel::discard(channel.send(f.value()));
    }
    if (broadcast_others && activeHub_) {
        auto bf = encode_search_path_resp(0u, resp);
        if (bf.is_ok()) {
            broadcastFrame(bf.value(), &channel);
        }
    }
}

void IdeSession::Impl::pushSearchPathIfChanged(
    keel::ArrayRef<keel::String> prev_paths,
    keel::ipc::IpcChannel& channel
) {
    const auto& cur = engine_.path();
    bool changed = (prev_paths.size() != cur.size());
    if (!changed) {
        for (keel::usize i = 0u; i < cur.size(); ++i) {
            if (prev_paths[i] != cur[i]) {
                changed = true;
                break;
            }
        }
    }
    if (changed) {
        pushSearchPath(0u, true, {}, channel);
    }
}

void IdeSession::Impl::pushCwd(
    keel::u32 req_id,
    bool ok,
    keel::StringRef err_msg,
    keel::ipc::IpcChannel& channel,
    bool broadcast_others
) {
    CwdResponse resp;
    resp.ok = ok;
    resp.path = engine_.cwd().clone();
    resp.error_msg = keel::String::from(err_msg);

    if (req_id == 0u) {
        auto f = encode_cwd_resp(0u, resp);
        if (f.is_ok()) {
            if (activeHub_) {
                broadcastFrame(f.value(), nullptr);
            } else {
                keel::discard(channel.send(f.value()));
            }
        }
        return;
    }

    auto f = encode_cwd_resp(req_id, resp);
    if (f.is_ok()) {
        keel::discard(channel.send(f.value()));
    }
    if (broadcast_others && ok && activeHub_) {
        auto bf = encode_cwd_resp(0u, resp);
        if (bf.is_ok()) {
            broadcastFrame(bf.value(), &channel);
        }
    }
}

void IdeSession::Impl::pushCwdIfChanged(
    keel::StringRef prev_cwd,
    keel::ipc::IpcChannel& channel
) {
    if (engine_.cwd().as_ref() != prev_cwd) {
        pushCwd(0u, true, {}, channel);
    }
}

IdeSession::IdeSession() : impl_(keel::make_unique<Impl>()) {}
IdeSession::~IdeSession() = default;

StandardEngine& IdeSession::engine() noexcept { return impl_->engine_; }
const StandardEngine& IdeSession::engine() const noexcept { return impl_->engine_; }

bool IdeSession::processFrame(const keel::ipc::Frame& req, keel::ipc::IpcChannel& channel) {
    return impl_->processFrame(req, channel);
}

keel::i32 IdeSession::runBlocking(keel::ipc::IpcChannel& channel) {
    return impl_->runBlocking(channel);
}

void IdeSession::Impl::broadcastFrame(const keel::ipc::Frame& frame, keel::ipc::IpcChannel* exclude) {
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

void IdeSession::Impl::pushWorkspaceSnap(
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

void IdeSession::Impl::pushFigureList(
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

void IdeSession::Impl::pushFigureListIfChanged(keel::ipc::IpcChannel& channel) {
    const keel::u64 cur_gen = currentSceneGeneration(engine_);
    if (cur_gen != lastSceneGen_) {
        pushFigureList(0u, channel);
    }
}

keel::u64 IdeSession::Impl::queryProcessRamBytes() noexcept {
    const keel::ProcessMemoryInfo mem = keel::process_memory_info();
    return (mem.private_bytes > 0u) ? mem.private_bytes : mem.rss_bytes;
}

bool IdeSession::Impl::hasAnyTelemetrySubscriber() const noexcept {
    if (!activeHub_) {
        return singleClientTelemetrySubscribed_;
    }
    if (activeHub_->primary && activeHub_->primary->is_open() &&
        activeHub_->primary_telemetry_subscribed.load(keel::MemoryOrder::Acquire)) {
        return true;
    }
    keel::LockGuard<keel::Mutex> lock(activeHub_->clients_mutex);
    for (keel::usize i = 0u; i < activeHub_->peers.size(); ++i) {
        if (!activeHub_->peers[i]->done.load(keel::MemoryOrder::Acquire) &&
            activeHub_->peers[i]->telemetry_subscribed.load(keel::MemoryOrder::Acquire)) {
            return true;
        }
    }
    return false;
}

void IdeSession::Impl::pushTelemetryToSubscribers(
    const EngineTelemetryEvent& evt,
    keel::ipc::IpcChannel* single_fallback
) {
    auto f = encode_engine_telemetry_evt(evt);
    if (!f.is_ok()) {
        return;
    }
    if (!activeHub_) {
        if (single_fallback && singleClientTelemetrySubscribed_ && single_fallback->is_open()) {
            keel::discard(single_fallback->send(f.value()));
        }
        return;
    }
    if (activeHub_->primary && activeHub_->primary->is_open() &&
        activeHub_->primary_telemetry_subscribed.load(keel::MemoryOrder::Acquire)) {
        keel::discard(activeHub_->primary->send(f.value()));
    }
    keel::Array<keel::Arc<ClientPeer>> targets;
    {
        keel::LockGuard<keel::Mutex> lock(activeHub_->clients_mutex);
        targets.reserve(activeHub_->peers.size());
        for (keel::usize i = 0u; i < activeHub_->peers.size(); ++i) {
            if (!activeHub_->peers[i]->done.load(keel::MemoryOrder::Acquire) &&
                activeHub_->peers[i]->telemetry_subscribed.load(keel::MemoryOrder::Acquire)) {
                targets.push_back(activeHub_->peers[i]);
            }
        }
    }
    for (keel::usize i = 0u; i < targets.size(); ++i) {
        if (targets[i]->channel.is_open()) {
            keel::discard(targets[i]->channel.send(f.value()));
        }
    }
}

void IdeSession::Impl::beginEvalTelemetryWindow() noexcept {
    evalRunning_.store(true, keel::MemoryOrder::Release);
    pendingTelemetryIdleSettle_ = false;
    if (!activeHub_) {
        return;
    }
    const bool any_sub = hasAnyTelemetrySubscriber();
    bool wake = false;
    {
        keel::LockGuard<keel::Mutex> lock(activeHub_->telemetry_mutex);
        activeHub_->telemetry_eval_in_progress = true;
        activeHub_->telemetry_last_cpu_percent = 0.0f;
        activeHub_->telemetry_emitted_nonzero = false;
        if (any_sub && !activeHub_->telemetry_stopping) {
            activeHub_->telemetry_window_wall_ns = keel::monotonic_ns();
            activeHub_->telemetry_window_cpu_ns = keel::process_cpu_time_ns();
            activeHub_->telemetry_active = true;
            wake = true;
        }
    }
    if (wake) {
        activeHub_->telemetry_cv.notify_one();
    }
}

void IdeSession::Impl::cancelEvalTelemetryWindowOnUnwind() noexcept {
    evalRunning_.store(false, keel::MemoryOrder::Release);
    if (!activeHub_) {
        return;
    }
    bool wake = false;
    {
        keel::LockGuard<keel::Mutex> lock(activeHub_->telemetry_mutex);
        activeHub_->telemetry_eval_in_progress = false;
        activeHub_->telemetry_emitted_nonzero = false;
        activeHub_->telemetry_last_cpu_percent = 0.0f;
        if (activeHub_->telemetry_active) {
            activeHub_->telemetry_active = false;
            wake = true;
        }
    }
    if (wake) {
        activeHub_->telemetry_cv.notify_one();
    }
}

void IdeSession::Impl::endEvalTelemetryWindow(keel::ipc::IpcChannel& channel) {
    if (!activeHub_) {
        if (singleClientTelemetrySubscribed_) {
            EngineTelemetryEvent evt;
            evt.cpu_percent = 0.0f;
            evt.ram_bytes = queryProcessRamBytes();
            pushTelemetryToSubscribers(evt, &channel);
        }
        return;
    }

    bool was_active = false;
    bool emitted_nonzero = false;
    keel::f32 last_cpu_pct = 0.0f;
    keel::u64 prev_wall = 0u;
    keel::u64 prev_cpu = 0u;
    {
        keel::LockGuard<keel::Mutex> lock(activeHub_->telemetry_mutex);
        was_active = activeHub_->telemetry_active;
        emitted_nonzero = activeHub_->telemetry_emitted_nonzero;
        last_cpu_pct = activeHub_->telemetry_last_cpu_percent;
        prev_wall = activeHub_->telemetry_window_wall_ns;
        prev_cpu = activeHub_->telemetry_window_cpu_ns;
        activeHub_->telemetry_eval_in_progress = false;
        activeHub_->telemetry_active = false;
        activeHub_->telemetry_emitted_nonzero = false;
        activeHub_->telemetry_last_cpu_percent = 0.0f;
    }
    activeHub_->telemetry_cv.notify_one();

    if (!was_active) {
        return;
    }

    // Protect against Windows GetProcessTimes ~15.625 ms quantum noise on short tails (< 60 ms).
    constexpr keel::u64 kMinCpuSampleWindowNs = 60ULL * 1000000ULL;
    const keel::u64 now_wall = keel::monotonic_ns();
    const keel::u64 now_cpu = keel::process_cpu_time_ns();
    keel::f32 cpu_pct = last_cpu_pct;
    if (now_wall > prev_wall && (now_wall - prev_wall) >= kMinCpuSampleWindowNs && now_cpu >= prev_cpu && availCores_ > 0u) {
        const keel::f64 delta_wall = keel::as<keel::f64>(now_wall - prev_wall);
        const keel::f64 delta_cpu = keel::as<keel::f64>(now_cpu - prev_cpu);
        cpu_pct = keel::clamp(
            keel::as<keel::f32>((delta_cpu / (delta_wall * keel::as<keel::f64>(availCores_))) * 100.0),
            0.0f,
            100.0f
        );
    }

    EngineTelemetryEvent evt;
    evt.cpu_percent = cpu_pct;
    evt.ram_bytes = queryProcessRamBytes();
    pushTelemetryToSubscribers(evt, nullptr);

    if (emitted_nonzero || cpu_pct > 0.0f) {
        pendingTelemetryIdleSettle_ = true;
    }
}

void IdeSession::Impl::handleSetTelemetry(
    const keel::ipc::Frame& req,
    keel::ipc::IpcChannel& channel,
    ClientPeer* peer
) {
    auto dec = decode_set_telemetry_req(req.bytes());
    if (dec.is_err()) {
        sendError(req.request_id, keel::as<keel::i32>(dec.error().code), "Malformed SetTelemetryReq", channel);
        return;
    }
    const bool enabled = dec.value();
    if (activeHub_) {
        if (peer != nullptr) {
            peer->telemetry_subscribed.store(enabled, keel::MemoryOrder::Release);
        } else if (&channel == activeHub_->primary) {
            activeHub_->primary_telemetry_subscribed.store(enabled, keel::MemoryOrder::Release);
        } else {
            keel::LockGuard<keel::Mutex> lock(activeHub_->clients_mutex);
            for (keel::usize i = 0u; i < activeHub_->peers.size(); ++i) {
                if (&activeHub_->peers[i]->channel == &channel) {
                    activeHub_->peers[i]->telemetry_subscribed.store(enabled, keel::MemoryOrder::Release);
                    break;
                }
            }
        }
    } else {
        singleClientTelemetrySubscribed_ = enabled;
    }

    if (enabled) {
        keel::f32 init_cpu = 0.0f;
        bool wake_sampler = false;
        if (activeHub_) {
            {
                keel::LockGuard<keel::Mutex> lock(activeHub_->telemetry_mutex);
                if (activeHub_->telemetry_active) {
                    init_cpu = activeHub_->telemetry_last_cpu_percent;
                } else if (activeHub_->telemetry_eval_in_progress && !activeHub_->telemetry_stopping) {
                    activeHub_->telemetry_window_wall_ns = keel::monotonic_ns();
                    activeHub_->telemetry_window_cpu_ns = keel::process_cpu_time_ns();
                    activeHub_->telemetry_emitted_nonzero = false;
                    activeHub_->telemetry_last_cpu_percent = 0.0f;
                    activeHub_->telemetry_active = true;
                    wake_sampler = true;
                }
            }
            if (wake_sampler) {
                activeHub_->telemetry_cv.notify_one();
            }
        }
        if (channel.is_open()) {
            EngineTelemetryEvent evt;
            evt.cpu_percent = init_cpu;
            evt.ram_bytes = queryProcessRamBytes();
            auto f = encode_engine_telemetry_evt(evt);
            if (f.is_ok()) {
                keel::discard(channel.send(f.value()));
            }
        }
    }
}


bool IdeSession::Impl::processFrame(const keel::ipc::Frame& req, keel::ipc::IpcChannel& channel) {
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
        const auto prev_paths = snapshotEngineSearchPath();
        keel::discard(engine_.evalSafe("clear all"));
        refreshResolverSnapshot();
        pushWorkspaceSnap(req.request_id, channel, true);
        pushFigureListIfChanged(channel);
        pushSearchPathIfChanged(prev_paths.as_ref(), channel);
        if (hasAnyTelemetrySubscriber()) {
            pendingTelemetryIdleSettle_ = false;
            EngineTelemetryEvent evt;
            evt.cpu_percent = 0.0f;
            evt.ram_bytes = queryProcessRamBytes();
            pushTelemetryToSubscribers(evt, &channel);
        }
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
                    worker_detail::ScopedEngineIoHooks io_hooks(engine_, [](keel::StringRef) {}, []() {});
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
            if (hasAnyTelemetrySubscriber()) {
                pendingTelemetryIdleSettle_ = false;
                EngineTelemetryEvent evt;
                evt.cpu_percent = 0.0f;
                evt.ram_bytes = queryProcessRamBytes();
                pushTelemetryToSubscribers(evt, &channel);
            }
        }
        auto f = encode_mutate_var_resp(req.request_id, resp);
        if (f.is_ok()) {
            keel::discard(channel.send(f.value()));
        }
        return true;
    }
    case IdeMsgType::GetCwdReq: {
        pushCwd(req.request_id, true, {}, channel, /*broadcast_others=*/false);
        return true;
    }
    case IdeMsgType::SetCwdReq: {
        auto dec = decode_set_cwd_req(req.bytes());
        if (dec.is_err()) {
            sendError(req.request_id, keel::as<keel::i32>(dec.error().code), "Malformed SetCwdReq", channel);
            return true;
        }
        bool ok = false;
        keel::String err_msg;
        try {
            engine_.setCwd(dec.value().path.as_ref());
            ok = true;
            refreshResolverSnapshot();
        } catch (const keel::Exception& e) {
            ok = false;
            err_msg = keel::String::from(e.what());
        } catch (...) {
            ok = false;
            err_msg = keel::String::from("Failed to set working directory");
        }
        pushCwd(req.request_id, ok, err_msg.as_ref(), channel, /*broadcast_others=*/ok);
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
    case IdeMsgType::ResolveDefinitionReq: {
        refreshResolverSnapshot();
        handleResolveDefinition(copyResolverSnapshot(), req, channel);
        return true;
    }
    case IdeMsgType::GetSearchPathReq: {
        pushSearchPath(req.request_id, true, {}, channel, false);
        return true;
    }
    case IdeMsgType::ModifySearchPathReq: {
        auto dec = decode_modify_search_path_req(req.bytes());
        if (dec.is_err()) {
            sendError(req.request_id, keel::as<keel::i32>(dec.error().code), "Malformed ModifySearchPathReq", channel);
            return true;
        }
        const ModifySearchPathRequest& mreq = dec.value();
        try {
            switch (mreq.op) {
            case SearchPathOp::ReplaceAll: {
                const auto existing = snapshotEngineSearchPath();
                for (keel::usize i = 0u; i < existing.size(); ++i) {
                    engine_.rmPath(existing[i].as_ref());
                }
                for (keel::usize i = 0u; i < mreq.paths.size(); ++i) {
                    const keel::StringRef p = mreq.paths[i].as_ref();
                    if (!p.empty() && keel::fs_is_dir(p)) {
                        engine_.addPath(keel::path_normalize(p).as_ref());
                    }
                }
                break;
            }
            case SearchPathOp::AddDir: {
                for (keel::usize i = 0u; i < mreq.paths.size(); ++i) {
                    const keel::StringRef p = mreq.paths[i].as_ref();
                    if (!p.empty() && keel::fs_is_dir(p)) {
                        engine_.addPath(keel::path_normalize(p).as_ref());
                    }
                }
                break;
            }
            case SearchPathOp::AddWithSubfolders: {
                invalidateMatlabGenpathCache();
                keel::Array<keel::String> expanded;
                for (keel::usize i = 0u; i < mreq.paths.size(); ++i) {
                    collectMatlabGenpathDirs(mreq.paths[i].as_ref(), expanded);
                }
                for (keel::usize i = 0u; i < expanded.size(); ++i) {
                    engine_.addPath(expanded[i].as_ref());
                }
                break;
            }
            case SearchPathOp::RemoveDir: {
                const auto existing = snapshotEngineSearchPath();
                for (keel::usize i = 0u; i < existing.size(); ++i) {
                    for (keel::usize j = 0u; j < mreq.paths.size(); ++j) {
                        if (isSameOrSubpathNormalized(existing[i].as_ref(), mreq.paths[j].as_ref()) &&
                            isSameOrSubpathNormalized(mreq.paths[j].as_ref(), existing[i].as_ref())) {
                            engine_.rmPath(existing[i].as_ref());
                            break;
                        }
                    }
                }
                break;
            }
            case SearchPathOp::RemoveWithSubfolders: {
                const auto existing = snapshotEngineSearchPath();
                for (keel::usize i = 0u; i < existing.size(); ++i) {
                    for (keel::usize j = 0u; j < mreq.paths.size(); ++j) {
                        if (isSameOrSubpathNormalized(mreq.paths[j].as_ref(), existing[i].as_ref())) {
                            engine_.rmPath(existing[i].as_ref());
                            break;
                        }
                    }
                }
                break;
            }
            }
            refreshResolverSnapshot();
            pushSearchPath(req.request_id, true, {}, channel, /*broadcast_others=*/true);
        } catch (const keel::Exception& e) {
            pushSearchPath(req.request_id, false, e.what(), channel, false);
        } catch (...) {
            pushSearchPath(req.request_id, false, "Failed to update search path", channel, false);
        }
        return true;
    }
    case IdeMsgType::SyncBreakpointsReq: {
        handleSyncBreakpoints(req);
        return true;
    }
    case IdeMsgType::DebugStartReq: {
        handleDebugStart(req, channel, false);
        return true;
    }
    case IdeMsgType::DebugStepReq: {
        handleDebugStep(req, channel, false);
        return true;
    }
    case IdeMsgType::DebugSelectFrameReq: {
        handleDebugSelectFrame(req, channel);
        return true;
    }
    case IdeMsgType::SetTelemetryReq: {
        handleSetTelemetry(req, channel, nullptr);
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


} // namespace numkit::ide
