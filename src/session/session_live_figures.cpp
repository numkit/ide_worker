#include "session/session_state.hpp"

#include "figure/figure_internal.hpp"
#include "figure/figure_service.hpp"

#include <keel/time.h>
#include <numkit/graphics/graphics_scene.hpp>
#include <numkit/m_lang/lang.hpp>

namespace numkit::ide {

namespace worker_detail {

ScopedDebugLiveContext::ScopedDebugLiveContext(
    keel::ipc::IpcChannel*& slot,
    DebugSession& debug_session,
    keel::ipc::IpcChannel& ch,
    keel::u32 stream_req_id,
    bool enable_live_stdout
)
    : active_slot(slot)
    , prev_slot(slot)
    , dbg(debug_session)
    , stream_enabled(enable_live_stdout)
{
    active_slot = &ch;
    if (stream_enabled) {
        dbg.setLiveStreamHooks(
            [&ch, stream_req_id](keel::StringRef text) {
                StdoutChunkEvent evt;
                evt.eval_request_id = stream_req_id;
                evt.text = keel::String::from(text);
                auto sf = encode_stdout_chunk(evt);
                if (sf.is_ok()) {
                    keel::discard(ch.send(sf.value()));
                }
            },
            [&ch, stream_req_id]() {
                sendClearScreenEvent(stream_req_id, ch);
            }
        );
    }
}

ScopedDebugLiveContext::~ScopedDebugLiveContext() noexcept {
    if (stream_enabled) {
        dbg.clearLiveStreamHooks();
    }
    active_slot = prev_slot;
}

} // namespace worker_detail

namespace {

[[nodiscard]] bool isLiveSafeMessage(IdeMsgType mt) noexcept {
    switch (mt) {
    case IdeMsgType::GetFigureListReq:
    case IdeMsgType::QueryFigureViewReq:
    case IdeMsgType::FigureHitTestReq:
    case IdeMsgType::FigureInteractReq:
    case IdeMsgType::FigureExportReq:
    case IdeMsgType::OpenClientEndpointReq:
    case IdeMsgType::NkUiEventReq:
    case IdeMsgType::UiWidgetEventReq:
    case IdeMsgType::HostFileDialogRespReq:
    case IdeMsgType::GetDataFormatsReq:
    case IdeMsgType::GetSignalWindowReq:
        return true;
    default:
        return false;
    }
}

inline constexpr keel::u64 kFullDrawnowMinIntervalNs = 16000000ULL;      // ~62.5 Hz
inline constexpr keel::u64 kLimitRateDrawnowMinIntervalNs = 16000000ULL; // ~62.5 Hz (flow-controlled via kMaxUnackedPushFrames)
inline constexpr keel::u64 kMaxUnackedPushFrames = 2u;

} // namespace

keel::u64 IdeSession::Impl::resolveClientId(const keel::ipc::IpcChannel& channel) const noexcept {
    if (!activeHub_ || activeHub_->primary == &channel) {
        return 0u;
    }
    keel::LockGuard<keel::Mutex> lock(activeHub_->clients_mutex);
    for (keel::usize i = 0u; i < activeHub_->peers.size(); ++i) {
        if (&activeHub_->peers[i]->channel == &channel) {
            return activeHub_->peers[i]->id;
        }
    }
    return 0u;
}

void IdeSession::Impl::recordFigureWatch(
    keel::u64 client_id,
    const FigureViewRequest& req,
    keel::u64 scene_gen
) {
    if (req.fig_node_id <= 0) {
        return;
    }
    const keel::u32 eff_w = (req.viewport_w_px > 0u) ? req.viewport_w_px : 960u;
    const keel::u32 eff_h = (req.viewport_h_px > 0u) ? req.viewport_h_px : 640u;
    for (keel::usize i = 0u; i < figureWatches_.size(); ++i) {
        LiveFigureWatch& w = figureWatches_[i];
        if (w.client_id == client_id && w.fig_node_id == req.fig_node_id) {
            if (!req.overrides.empty()) {
                w.viewport_w_px = eff_w;
                w.viewport_h_px = eff_h;
                w.overrides.clear();
                w.overrides.reserve(req.overrides.size());
                for (keel::usize k = 0u; k < req.overrides.size(); ++k) {
                    w.overrides.push_back(req.overrides[k]);
                }
                w.last_pushed_scene_gen = scene_gen;
            } else {
                w.viewport_w_px = keel::max(w.viewport_w_px, eff_w);
                w.viewport_h_px = keel::max(w.viewport_h_px, eff_h);
                if (w.overrides.empty()) {
                    w.last_pushed_scene_gen = scene_gen;
                }
            }
            return;
        }
    }
    LiveFigureWatch nw;
    nw.client_id = client_id;
    nw.fig_node_id = req.fig_node_id;
    nw.viewport_w_px = eff_w;
    nw.viewport_h_px = eff_h;
    nw.overrides.reserve(req.overrides.size());
    for (keel::usize k = 0u; k < req.overrides.size(); ++k) {
        nw.overrides.push_back(req.overrides[k]);
    }
    nw.last_pushed_scene_gen = scene_gen;
    figureWatches_.push_back(keel::move(nw));
}

void IdeSession::Impl::clearFigureWatchOverrides(keel::i32 fig_node_id, keel::i32 axes_node_id) noexcept {
    for (keel::usize i = 0u; i < figureWatches_.size(); ++i) {
        LiveFigureWatch& w = figureWatches_[i];
        if (fig_node_id > 0 && w.fig_node_id != fig_node_id) {
            continue;
        }
        if (axes_node_id <= 0) {
            w.overrides.clear();
            continue;
        }
        keel::usize k = 0u;
        while (k < w.overrides.size()) {
            if (w.overrides[k].axes_node_id == axes_node_id) {
                w.overrides.swap_remove(k);
            } else {
                ++k;
            }
        }
    }
}

bool IdeSession::Impl::hasUnpushedFigureChanges() const noexcept {
    const keel::u64 cur_gen = currentSceneGeneration(engine_);
    if (cur_gen != lastSceneGen_) {
        return true;
    }
    for (keel::usize i = 0u; i < figureWatches_.size(); ++i) {
        if (figureWatches_[i].last_pushed_scene_gen != cur_gen) {
            return true;
        }
    }
    return false;
}

void IdeSession::Impl::pruneStaleFigureWatches(keel::ArrayRef<WireFigureSummary> figs) {
    keel::usize i = 0u;
    while (i < figureWatches_.size()) {
        bool alive = false;
        for (keel::usize j = 0u; j < figs.size(); ++j) {
            if (figs[j].node_id == figureWatches_[i].fig_node_id) {
                alive = true;
                break;
            }
        }
        if (alive && figureWatches_[i].client_id != 0u && activeHub_) {
            bool client_alive = false;
            keel::LockGuard<keel::Mutex> lock(activeHub_->clients_mutex);
            for (keel::usize p = 0u; p < activeHub_->peers.size(); ++p) {
                if (activeHub_->peers[p]->id == figureWatches_[i].client_id &&
                    !activeHub_->peers[p]->done.load(keel::MemoryOrder::Acquire)) {
                    client_alive = true;
                    break;
                }
            }
            alive = client_alive;
        }
        if (!alive) {
            figureWatches_.swap_remove(i);
        } else {
            const gfx::GraphicsScene& scene = numkit::gfx::scene(engine_);
            keel::usize k = 0u;
            while (k < figureWatches_[i].overrides.size()) {
                if (!scene.hasNode(figureWatches_[i].overrides[k].axes_node_id)) {
                    figureWatches_[i].overrides.swap_remove(k);
                } else {
                    ++k;
                }
            }
            ++i;
        }
    }
}

void IdeSession::Impl::drainLiveQueueDuringEval(keel::ipc::IpcChannel& fallback_channel) {
    if (!activeHub_ || inLiveQueueDrain_) {
        return;
    }
    keel::Array<MultiClientHub::QueuedRequest> extracted;
    {
        keel::LockGuard<keel::Mutex> lock(activeHub_->queue_mutex);
        if (activeHub_->queue.empty()) {
            return;
        }
        keel::Ring<MultiClientHub::QueuedRequest> kept;
        while (!activeHub_->queue.empty()) {
            MultiClientHub::QueuedRequest item = keel::move(activeHub_->queue.front());
            activeHub_->queue.pop_front();
            const IdeMsgType mt = static_cast<IdeMsgType>(item.frame.msg_type);
            if (isLiveSafeMessage(mt)) {
                extracted.push_back(keel::move(item));
            } else {
                kept.push_back(keel::move(item));
            }
        }
        activeHub_->queue = keel::move(kept);
    }
    if (extracted.empty()) {
        return;
    }

    struct DrainGuard {
        bool& flag;
        explicit DrainGuard(bool& f) noexcept : flag(f) { flag = true; }
        ~DrainGuard() noexcept { flag = false; }
    } drain_guard(inLiveQueueDrain_);

    activeHub_->reapDonePeers();
    for (keel::usize i = 0u; i < extracted.size(); ++i) {
        MultiClientHub::QueuedRequest& item = extracted[i];
        keel::ipc::IpcChannel& target_ch = (item.peer != nullptr) ? item.peer->channel : fallback_channel;
        if (!target_ch.is_open()) {
            continue;
        }
        try {
            keel::discard(processFrame(item.frame, target_ch));
        } catch (...) {
            // Live side-channel request errors must never abort the running script evaluation.
        }
    }
}

void IdeSession::Impl::pushWatchedFigureViews(
    keel::ipc::IpcChannel& primary_or_single,
    bool enforce_backpressure,
    const FigureListResponse* prebuilt_list,
    bool structural_change
) {
    FigureListResponse local_list{};
    if (prebuilt_list == nullptr) {
        worker_detail::reconcileFigureStylesAfterEngineMutation(numkit::gfx::scene(engine_), engine_.allocator());
        local_list = buildFigureListResponse(engine_);
    }
    const FigureListResponse& list = (prebuilt_list != nullptr) ? *prebuilt_list : local_list;
    const keel::u64 cur_gen = list.scene_generation;
    pruneStaleFigureWatches(list.figures.as_ref());

    if (list.current_figure_id > 0) {
        bool has_primary_watch = false;
        for (keel::usize i = 0u; i < figureWatches_.size(); ++i) {
            if (figureWatches_[i].client_id == 0u &&
                figureWatches_[i].fig_node_id == list.current_figure_id) {
                has_primary_watch = true;
                break;
            }
        }
        if (!has_primary_watch) {
            LiveFigureWatch nw;
            nw.client_id = 0u;
            nw.fig_node_id = list.current_figure_id;
            nw.viewport_w_px = 960u;
            nw.viewport_h_px = 640u;
            nw.last_pushed_scene_gen = 0u;
            figureWatches_.push_back(keel::move(nw));
        }
    }

    auto encoded_list = encode_figure_list_resp(0u, list);

    auto pushForClient = [&](keel::u64 client_id,
                             keel::ipc::IpcChannel& ch,
                             keel::u64* sent_seq,
                             keel::Atomic<keel::u64>* acked_seq,
                             keel::u64* pushed_list_gen) -> bool {
        if (!ch.is_open()) {
            return true;
        }
        if (enforce_backpressure && !structural_change && sent_seq != nullptr && acked_seq != nullptr) {
            const keel::u64 acked = acked_seq->load(keel::MemoryOrder::Acquire);
            if (*sent_seq >= acked && (*sent_seq - acked) >= kMaxUnackedPushFrames) {
                return false;
            }
        }
        if (encoded_list.is_ok() && (pushed_list_gen == nullptr || *pushed_list_gen != cur_gen)) {
            keel::discard(ch.send(encoded_list.value()));
            if (pushed_list_gen != nullptr) {
                *pushed_list_gen = cur_gen;
            }
        }
        bool sent_any = false;
        for (keel::usize i = 0u; i < figureWatches_.size(); ++i) {
            LiveFigureWatch& w = figureWatches_[i];
            if (w.client_id != client_id || w.last_pushed_scene_gen == cur_gen) {
                continue;
            }
            FigureViewRequest vreq;
            vreq.fig_node_id = w.fig_node_id;
            vreq.viewport_w_px = w.viewport_w_px;
            vreq.viewport_h_px = w.viewport_h_px;
            vreq.overrides.reserve(w.overrides.size());
            for (keel::usize k = 0u; k < w.overrides.size(); ++k) {
                vreq.overrides.push_back(w.overrides[k]);
            }
            const FigureViewResponse vresp = buildFigureViewResponse(engine_, vreq);
            if (!vresp.ok) {
                continue;
            }
            auto f = encode_figure_view_resp(0u, vresp);
            if (f.is_ok()) {
                keel::discard(ch.send(f.value()));
                w.last_pushed_scene_gen = vresp.scene_generation;
                sent_any = true;
            }
        }
        if (sent_any && sent_seq != nullptr) {
            ++(*sent_seq);
        }
        return true;
    };

    bool all_updated = true;
    if (activeHub_) {
        keel::ipc::IpcChannel& primary_ch = activeHub_->primary ? *activeHub_->primary : primary_or_single;
        if (!pushForClient(0u, primary_ch, &activeHub_->primary_figure_sent_seq,
                           &activeHub_->primary_figure_acked_seq, &activeHub_->primary_pushed_list_gen)) {
            all_updated = false;
        }

        keel::Array<keel::Arc<ClientPeer>> peers;
        {
            keel::LockGuard<keel::Mutex> lock(activeHub_->clients_mutex);
            peers.reserve(activeHub_->peers.size());
            for (keel::usize i = 0u; i < activeHub_->peers.size(); ++i) {
                if (!activeHub_->peers[i]->done.load(keel::MemoryOrder::Acquire)) {
                    peers.push_back(activeHub_->peers[i]);
                }
            }
        }
        for (keel::usize i = 0u; i < peers.size(); ++i) {
            if (!pushForClient(peers[i]->id, peers[i]->channel, &peers[i]->figure_sent_seq,
                               &peers[i]->figure_acked_seq, &peers[i]->figure_pushed_list_gen)) {
                all_updated = false;
            }
        }
    } else {
        keel::discard(pushForClient(0u, primary_or_single, nullptr, nullptr, nullptr));
    }

    if (all_updated || !enforce_backpressure) {
        lastSceneGen_ = currentSceneGeneration(engine_);
        lastPushedFigCount_ = list.figures.size();
        lastPushedCurFigId_ = list.current_figure_id;
        lastPushedRaiseSerial_ = list.figure_raise_serial;
    }
}

void IdeSession::Impl::flushLiveFiguresOnDrawnow(sys::DrawnowMode mode, bool allow_callbacks) {
    keel::ipc::IpcChannel* ch = activeHub_ ? activeHub_->primary : activeEvalChannel_;
    if (ch == nullptr || !ch->is_open()) {
        return;
    }
    if (allow_callbacks) {
        drainLiveQueueDuringEval(*ch);
    }

    worker_detail::reconcileFigureStylesAfterEngineMutation(numkit::gfx::scene(engine_), engine_.allocator());
    if (!hasUnpushedFigureChanges()) {
        return;
    }

    const FigureListResponse list = buildFigureListResponse(engine_);
    const bool structural_change =
        (list.figures.size() != lastPushedFigCount_) ||
        (list.current_figure_id != lastPushedCurFigId_) ||
        (list.figure_raise_serial != lastPushedRaiseSerial_);

    const keel::u64 now_ns = keel::monotonic_ns();
    if (!structural_change) {
        if (mode == sys::DrawnowMode::LimitRate) {
            if (lastLimitRatePushNs_ != 0u && (now_ns - lastLimitRatePushNs_) < kLimitRateDrawnowMinIntervalNs) {
                return;
            }
        } else {
            if (lastFullPushNs_ != 0u && (now_ns - lastFullPushNs_) < kFullDrawnowMinIntervalNs) {
                return;
            }
        }
    }

    lastFullPushNs_ = now_ns;
    if (mode == sys::DrawnowMode::LimitRate) {
        lastLimitRatePushNs_ = now_ns;
    }

    pushWatchedFigureViews(
        *ch,
        /*enforce_backpressure=*/(activeHub_ != nullptr),
        &list,
        structural_change
    );
}

void IdeSession::Impl::onIdleSliceDuringEval() {
    keel::ipc::IpcChannel* ch = activeHub_ ? activeHub_->primary : activeEvalChannel_;
    if (ch == nullptr || !ch->is_open()) {
        return;
    }
    drainLiveQueueDuringEval(*ch);
    if (m_lang::pumpDueTimers(engine_)) {
        flushLiveFiguresOnDrawnow(sys::DrawnowMode::LimitRate, false);
    }
}

} // namespace numkit::ide
