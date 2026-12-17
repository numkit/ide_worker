#include "session/session_state.hpp"

#include "figure/figure_service.hpp"
#include "format/value_format.hpp"
#include "workspace/symbol_definition.hpp"
#include "workspace/var_service.hpp"

#include <keel/exception.h>
#include <keel/format.h>
#include <keel/math.h>
#include <numkit/graphics/library.hpp>

namespace numkit::ide {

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
            if (mt == IdeMsgType::ResolveDefinitionReq) {
                handleResolveDefinition(this->copyResolverSnapshot(), frame, channel);
                continue;
            }

            keel::LockGuard<keel::Mutex> lock(hub.queue_mutex);
            hub.queue.push_back(MultiClientHub::QueuedRequest{keel::move(frame), {}, false});
            hub.queue_cv.notify_one();
        }
    }, "numkit-ide-rx");

    // RAII guard declared AFTER `reader_res` so destruction ALWAYS closes IPC channels before
    // `reader_res` (`keel::Thread::~Thread()`) attempts `join()`, making unwind deadlocks impossible.
    struct SessionShutdownGuard {
        IdeSession::Impl* self;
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
        } catch (const keel::Exception& e) {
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
