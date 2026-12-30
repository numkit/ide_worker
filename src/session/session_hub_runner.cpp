#include "session/session_state.hpp"
#include "session/nk_ui_worker_host.hpp"

#include "figure/figure_service.hpp"
#include "format/value_format.hpp"
#include "workspace/symbol_definition.hpp"
#include "workspace/var_service.hpp"

#include <keel/exception.h>
#include <keel/format.h>
#include <keel/math.h>
#include <keel/process.h>
#include <keel/time.h>
#include <numkit/graphics/library.hpp>
#include <numkit/m_lang/lang.hpp>
#include <numkit/m_ui.hpp>

namespace numkit::ide {

namespace {

bool tryCoalesceTailUiMotion(
    keel::Ring<MultiClientHub::QueuedRequest>& queue,
    const keel::ipc::Frame& incoming,
    const ClientPeer* incoming_peer
) {
    if (queue.empty() || static_cast<IdeMsgType>(incoming.msg_type) != IdeMsgType::UiWidgetEventReq) {
        return false;
    }
    MultiClientHub::QueuedRequest& back = queue.back();
    if (back.peer.get() != incoming_peer ||
        static_cast<IdeMsgType>(back.frame.msg_type) != IdeMsgType::UiWidgetEventReq) {
        return false;
    }
    const auto inc_ev = decode_ui_widget_event_req(incoming.bytes());
    if (inc_ev.is_err()) {
        return false;
    }
    const auto kind = keel::from_underlying<m_ui::UiInteractionKind>(inc_ev.value().kind);
    if (kind != m_ui::UiInteractionKind::FigureMouseMove &&
        kind != m_ui::UiInteractionKind::ChangingScalar &&
        kind != m_ui::UiInteractionKind::ChangingText) {
        return false;
    }
    const auto prev_ev = decode_ui_widget_event_req(back.frame.bytes());
    if (prev_ev.is_err()) {
        return false;
    }
    if (prev_ev.value().kind == inc_ev.value().kind &&
        prev_ev.value().fig_node_id == inc_ev.value().fig_node_id &&
        prev_ev.value().node_id == inc_ev.value().node_id) {
        return true;
    }
    return false;
}

} // namespace

void IdeSession::Impl::handleOpenClientEndpoint(const keel::ipc::Frame& req, keel::ipc::IpcChannel& channel) {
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

        auto accept_res = keel::Thread::spawn([this, hub]() {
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
                auto rx_res = keel::Thread::spawn([this, hub, peer_ref]() {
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
                        if (mt == IdeMsgType::ResolveDefinitionReq) {
                            handleResolveDefinition(this->copyResolverSnapshot(), frame, peer_ref->channel);
                            continue;
                        }
                        if (mt == IdeMsgType::SetTelemetryReq) {
                            handleSetTelemetry(frame, peer_ref->channel, peer_ref.get());
                            continue;
                        }
                        if (mt == IdeMsgType::SyncBreakpointsReq) {
                            handleSyncBreakpoints(frame);
                            continue;
                        }
                        if (mt == IdeMsgType::FigureFrameAckReq) {
                            const auto ack = decode_figure_frame_ack_req(frame.bytes());
                            if (ack.is_ok()) {
                                peer_ref->figure_acked_seq.store(ack.value(), keel::MemoryOrder::Release);
                            }
                            continue;
                        }
                        if (mt == IdeMsgType::NkUiEventReq) {
                            auto ev = decode_nk_ui_event_req(frame.bytes());
                            if (ev.is_ok() && nkUiHost_) {
                                nkUiHost_->enqueueEvent(keel::move(ev.value()));
                            }
                            continue;
                        }
                        keel::LockGuard<keel::Mutex> lock(hub->queue_mutex);
                        if (hub->stopping) {
                            break;
                        }
                        if (tryCoalesceTailUiMotion(hub->queue, frame, peer_ref.get())) {
                            hub->queue.back().frame = keel::move(frame);
                        } else {
                            hub->queue.push_back(MultiClientHub::QueuedRequest{keel::move(frame), peer_ref, false});
                        }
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


keel::i32 IdeSession::Impl::runBlocking(keel::ipc::IpcChannel& channel) {
    refreshResolverSnapshot();
    MultiClientHub hub;
    hub.primary = &channel;
    activeHub_ = &hub;

    auto reader_res = keel::Thread::spawn([&]() {
        for (;;) {
            auto rx = channel.recv();
            if (rx.is_err()) {
                engine_.requestCancel();
                if (nkUiHost_) {
                    nkUiHost_->requestCancel();
                }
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
                    if (nkUiHost_) {
                        nkUiHost_->requestCancel();
                    }
                }
                for (keel::usize i = 0u; i < hub.queue.size(); ++i) {
                    if (hub.queue[i].peer != nullptr) {
                        continue;
                    }
                    const IdeMsgType qmt = static_cast<IdeMsgType>(hub.queue[i].frame.msg_type);
                    if (qmt == IdeMsgType::EvalReq
                        || qmt == IdeMsgType::DebugStartReq
                        || qmt == IdeMsgType::DebugStepReq) {
                        hub.queue[i].cancelled = true;
                    }
                }
                keel::discard(channel.send(keel::to_underlying(IdeMsgType::PongResp), frame.request_id));
                continue;
            }
            if (mt == IdeMsgType::ShutdownReq) {
                engine_.requestCancel();
                if (nkUiHost_) {
                    nkUiHost_->requestCancel();
                }
                keel::discard(channel.send(keel::to_underlying(IdeMsgType::PongResp), frame.request_id));
                keel::LockGuard<keel::Mutex> lock(hub.queue_mutex);
                hub.stopping = true;
                hub.queue_cv.notify_all();
                break;
            }
            if (mt == IdeMsgType::ResolveDefinitionReq) {
                handleResolveDefinition(this->copyResolverSnapshot(), frame, channel);
                continue;
            }
            if (mt == IdeMsgType::SetTelemetryReq) {
                handleSetTelemetry(frame, channel, nullptr);
                continue;
            }
            if (mt == IdeMsgType::SyncBreakpointsReq) {
                handleSyncBreakpoints(frame);
                continue;
            }
            if (mt == IdeMsgType::FigureFrameAckReq) {
                const auto ack = decode_figure_frame_ack_req(frame.bytes());
                if (ack.is_ok()) {
                    hub.primary_figure_acked_seq.store(ack.value(), keel::MemoryOrder::Release);
                }
                continue;
            }
            if (mt == IdeMsgType::NkUiEventReq) {
                auto ev = decode_nk_ui_event_req(frame.bytes());
                if (ev.is_ok() && nkUiHost_) {
                    nkUiHost_->enqueueEvent(keel::move(ev.value()));
                }
                continue;
            }

            keel::LockGuard<keel::Mutex> lock(hub.queue_mutex);
            if (tryCoalesceTailUiMotion(hub.queue, frame, nullptr)) {
                hub.queue.back().frame = keel::move(frame);
            } else {
                hub.queue.push_back(MultiClientHub::QueuedRequest{keel::move(frame), {}, false});
            }
            hub.queue_cv.notify_one();
        }
    }, "numkit-ide-rx");

    auto telemetry_res = keel::Thread::spawn([this, &hub]() {
        for (;;) {
            keel::u64 prev_wall = 0u;
            keel::u64 prev_cpu = 0u;
            {
                keel::UniqueLock<keel::Mutex> lock(hub.telemetry_mutex);
                hub.telemetry_cv.wait(lock, [&]() {
                    return hub.telemetry_stopping || hub.telemetry_active;
                });
                if (hub.telemetry_stopping) {
                    break;
                }
                const bool still_active = hub.telemetry_cv.wait_for_ms(lock, 250ULL, [&]() {
                    return hub.telemetry_stopping || !hub.telemetry_active;
                });
                if (hub.telemetry_stopping) {
                    break;
                }
                if (still_active || !hub.telemetry_active) {
                    continue;
                }
                prev_wall = hub.telemetry_window_wall_ns;
                prev_cpu = hub.telemetry_window_cpu_ns;
            }

            const keel::u64 now_wall = keel::monotonic_ns();
            const keel::u64 now_cpu = keel::process_cpu_time_ns();
            keel::f32 cpu_pct = 0.0f;
            if (now_wall > prev_wall && now_cpu >= prev_cpu && availCores_ > 0u) {
                const keel::f64 delta_wall = keel::as<keel::f64>(now_wall - prev_wall);
                const keel::f64 delta_cpu = keel::as<keel::f64>(now_cpu - prev_cpu);
                cpu_pct = keel::clamp(
                    keel::as<keel::f32>((delta_cpu / (delta_wall * keel::as<keel::f64>(availCores_))) * 100.0),
                    0.0f,
                    100.0f
                );
            }

            bool emit = false;
            {
                keel::LockGuard<keel::Mutex> lock(hub.telemetry_mutex);
                if (!hub.telemetry_stopping && hub.telemetry_active) {
                    hub.telemetry_window_wall_ns = now_wall;
                    hub.telemetry_window_cpu_ns = now_cpu;
                    hub.telemetry_last_cpu_percent = cpu_pct;
                    if (cpu_pct > 0.0f) {
                        hub.telemetry_emitted_nonzero = true;
                    }
                    emit = true;
                }
            }
            if (emit) {
                EngineTelemetryEvent evt;
                evt.cpu_percent = cpu_pct;
                evt.ram_bytes = queryProcessRamBytes();
                pushTelemetryToSubscribers(evt, nullptr);
            }
        }
    }, "numkit-ide-telemetry");
    if (telemetry_res.is_ok()) {
        hub.telemetry_thread = keel::move(telemetry_res.value());
        hub.telemetry_thread_started = true;
    }

    // RAII guard declared AFTER `reader_res` and `telemetry_thread` so destruction ALWAYS stops
    // telemetry and closes IPC channels before thread joins, making unwind deadlocks impossible.
    struct SessionShutdownGuard {
        IdeSession::Impl* self;
        MultiClientHub* hub;
        keel::ipc::IpcChannel* channel;
        keel::Result<keel::Thread>* reader_res;

        ~SessionShutdownGuard() noexcept {
            {
                keel::LockGuard<keel::Mutex> lock(hub->telemetry_mutex);
                hub->telemetry_active = false;
                hub->telemetry_stopping = true;
                hub->telemetry_cv.notify_all();
            }
            if (hub->telemetry_thread_started) {
                hub->telemetry_thread.join();
                hub->telemetry_thread_started = false;
            }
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
            if (hub.queue.empty() && !hub.stopping && pendingTelemetryIdleSettle_) {
                const bool woke = hub.queue_cv.wait_for_ms(lock, 300ULL, [&]() {
                    return hub.stopping || !hub.queue.empty();
                });
                if (!woke && !hub.stopping && hub.queue.empty()) {
                    pendingTelemetryIdleSettle_ = false;
                    lock.unlock();
                    if (hasAnyTelemetrySubscriber()) {
                        EngineTelemetryEvent settle;
                        settle.cpu_percent = 0.0f;
                        settle.ram_bytes = queryProcessRamBytes();
                        pushTelemetryToSubscribers(settle, nullptr);
                    }
                    continue;
                }
            }
            if (hub.queue.empty() && !hub.stopping && m_lang::hasRunningTimers(engine_)) {
                const bool woke = hub.queue_cv.wait_for_ms(lock, 4ULL, [&]() {
                    return hub.stopping || !hub.queue.empty();
                });
                if (!woke && !hub.stopping && hub.queue.empty()) {
                    const bool flush_side = pendingUiIdleSidePush_ &&
                                            (keel::monotonic_ns() - lastUiHtmlEventNs_) >= 180000000ULL;
                    if (flush_side) {
                        pendingUiIdleSidePush_ = false;
                    }
                    lock.unlock();
                    try {
                        if (m_lang::pumpDueTimers(engine_)) {
                            flushLiveFiguresOnDrawnow(sys::DrawnowMode::LimitRate, false);
                        }
                        if (flush_side) {
                            pushWorkspaceSnap(0u, channel, true);
                            pushVfsDeltaIfEnabled(channel);
                        }
                    } catch (...) {
                        engine_.clearCancel();
                    }
                    continue;
                }
            }
            if (hub.queue.empty() && !hub.stopping && pendingUiIdleSidePush_) {
                const bool woke = hub.queue_cv.wait_for_ms(lock, 180ULL, [&]() {
                    return hub.stopping || !hub.queue.empty();
                });
                if (!woke && !hub.stopping && hub.queue.empty()) {
                    pendingUiIdleSidePush_ = false;
                    lock.unlock();
                    try {
                        pushWorkspaceSnap(0u, channel, true);
                        pushVfsDeltaIfEnabled(channel);
                    } catch (...) {
                        engine_.clearCancel();
                    }
                    continue;
                }
            }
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
            } else if (msg_type == IdeMsgType::DebugStartReq) {
                handleDebugStart(item.frame, target_ch, item.cancelled);
            } else if (msg_type == IdeMsgType::DebugStepReq) {
                handleDebugStep(item.frame, target_ch, item.cancelled);
            } else {
                const bool keep_running = processFrame(item.frame, target_ch);
                if (!keep_running && item.peer == nullptr) {
                    break;
                }
            }
        } catch (const keel::Exception& e) {
            cancelEvalTelemetryWindowOnUnwind();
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
            cancelEvalTelemetryWindowOnUnwind();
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
