#include "session/session_state.hpp"

#include "figure/figure_internal.hpp"
#include "figure/figure_service.hpp"
#include "format/value_format.hpp"
#include "workspace/var_service.hpp"

#include <keel/format.h>
#include <keel/math.h>
#include <keel/process.h>
#include <keel/sysinfo.h>
#include <keel/time.h>
#include <numkit/graphics/graphics_scene.hpp>

namespace numkit::ide {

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
    worker_detail::reconcileFigureStylesAfterEngineMutation(numkit::gfx::scene(engine_), engine_.allocator());
    const FigureListResponse list = buildFigureListResponse(engine_);
    lastSceneGen_ = list.scene_generation;
    lastPushedFigCount_ = list.figures.size();
    lastPushedCurFigId_ = list.current_figure_id;
    lastPushedRaiseSerial_ = list.figure_raise_serial;

    auto markPushedGen = [&](keel::ipc::IpcChannel* target_ch, bool all_peers) {
        if (!activeHub_) return;
        if (all_peers || target_ch == activeHub_->primary) {
            activeHub_->primary_pushed_list_gen = list.scene_generation;
        }
        keel::LockGuard<keel::Mutex> lock(activeHub_->clients_mutex);
        for (keel::usize i = 0u; i < activeHub_->peers.size(); ++i) {
            if (all_peers || &activeHub_->peers[i]->channel == target_ch) {
                activeHub_->peers[i]->figure_pushed_list_gen = list.scene_generation;
            }
        }
    };

    if (req_id == 0u) {
        auto f = encode_figure_list_resp(0u, list);
        if (f.is_ok()) {
            if (activeHub_) {
                broadcastFrame(f.value(), nullptr);
                markPushedGen(nullptr, true);
            } else {
                keel::discard(channel.send(f.value()));
            }
        }
        return;
    }

    auto f = encode_figure_list_resp(req_id, list);
    if (f.is_ok()) {
        keel::discard(channel.send(f.value()));
        markPushedGen(&channel, false);
    }
    if (broadcast_others && activeHub_) {
        auto bf = encode_figure_list_resp(0u, list);
        if (bf.is_ok()) {
            broadcastFrame(bf.value(), &channel);
            markPushedGen(nullptr, true);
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


} // namespace numkit::ide
