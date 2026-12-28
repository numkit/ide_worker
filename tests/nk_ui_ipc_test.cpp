#include "test_engine.hpp"
#include <gtest/gtest.h>

#include <keel/ipc.h>
#include <keel/math.h>
#include <keel/string.h>
#include <keel/thread.h>
#include <keel/time.h>
#include <numkit/ide/ide_protocol.hpp>
#include <numkit/ide/ide_session.hpp>

using namespace numkit::ide;

namespace {

bool waitForNkTree(
    keel::ipc::IpcChannel& ch,
    WireNkUiTree& outTree,
    keel::u64 timeoutMs = 5000ULL
) {
    const keel::u64 deadline = keel::monotonic_ns() + timeoutMs * 1000000ULL;
    for (;;) {
        const keel::u64 now = keel::monotonic_ns();
        if (now >= deadline) {
            return false;
        }
        const keel::u64 rem = keel::max<keel::u64>(1ULL, (deadline - now) / 1000000ULL);
        auto rx = ch.recv_timeout(rem);
        if (!rx.is_ok()) {
            return false;
        }
        const keel::ipc::Frame& fr = rx.value();
        const IdeMsgType mt = static_cast<IdeMsgType>(fr.msg_type);
        if (mt == IdeMsgType::NkUiTreeEvt) {
            auto dec = decode_nk_ui_tree_evt(fr.bytes());
            if (dec.is_ok()) {
                outTree = keel::move(dec.value());
                return true;
            }
        } else if (mt == IdeMsgType::EvalResp) {
            auto er = decode_eval_resp(fr.bytes());
            if (er.is_ok() && !er.value().ok) {
                ADD_FAILURE() << "EvalResp error: " << er.value().error_msg.c_str();
                return false;
            }
        }
    }
}

const WireNkUiCmd* findCmdByLabel(const WireNkUiTree& tree, NkUiCmdKind kind, keel::StringRef text) {
    for (keel::usize i = 0u; i < tree.cmds.size(); ++i) {
        if (tree.cmds[i].kind == kind && tree.cmds[i].s0 == text) {
            return &tree.cmds[i];
        }
    }
    return nullptr;
}

const WireNkUiCmd* findFirstCmd(const WireNkUiTree& tree, NkUiCmdKind kind) {
    for (keel::usize i = 0u; i < tree.cmds.size(); ++i) {
        if (tree.cmds[i].kind == kind) {
            return &tree.cmds[i];
        }
    }
    return nullptr;
}

} // namespace

TEST(NkUiIpcTest, AnalyzerAppRemoteTreeEventsAndStop)
{
    keel::ipc::ChannelOptions opts{};
    opts.magic = kIdeMagic;
    auto pair = keel::ipc::IpcChannel::create_pair(opts);
    ASSERT_TRUE(pair.is_ok());

    keel::ipc::IpcChannel client = keel::move(pair.value().first);
    keel::ipc::IpcChannel server = keel::move(pair.value().second);

    IdeSession session(&numkit::test_support::installIdeTestModules);
    auto thr = keel::Thread::spawn([&]() {
        keel::discard(session.runBlocking(server));
    }, "nk-ui-ipc-worker");
    ASSERT_TRUE(thr.is_ok());

    struct WorkerCleanup {
        keel::ipc::IpcChannel& ch;
        keel::Thread& t;
        bool joined = false;
        ~WorkerCleanup() noexcept {
            if (!joined) {
                keel::discard(ch.send(keel::to_underlying(IdeMsgType::ShutdownReq), 99u));
                t.join();
            }
        }
    } cleanup{client, thr.value(), false};

    EvalRequest ereq;
    ereq.script_file = keel::String::from("analyzer_app.nk");
    ereq.code = keel::String::from(R"(
        ui = use("ui");
        AnalyzerApp = struct {
            thresholdDb: f64 = -40.0;
            paused: bool = false;
            spectrumDb: mat<f64, 1, 8>;

            view = fn(self: ref) {
                ui.Card(.gap = 12.0, .padding = 16.0) {
                    ui.Heading("Spectrum Monitor");
                    ui.Slider(&self.thresholdDb, -100.0, 0.0, .format = "{:.1f} dB");
                    ui.CanvasWidget(.height = 180.0, .draw = fn(canvas, rect) {
                        canvas.strokePolyline(rect, self.spectrumDb, .gridDivs = 4, .minY = -120.0, .maxY = 0.0, .color = 0x38BDF8FF);
                    });
                    ui.Row(.gap = 8.0) {
                        if ui.Button(if self.paused { "Resume" } else { "Pause" }) {
                            self.paused = !self.paused;
                        }
                        if ui.Button("Boost +3 dB") {
                            self.thresholdDb += 3.0;
                        }
                    }
                }
            }
        }
        app = AnalyzerApp(.spectrumDb = zeros(1, 8));
        ui.run(&app, .title = "Spectrum Monitor", .width = 960, .height = 640);
    )");
    ASSERT_TRUE(client.send(encode_eval_req(1u, ereq).value()).is_ok());

    WireNkUiTree tree;
    ASSERT_TRUE(waitForNkTree(client, tree));
    EXPECT_TRUE(tree.active);
    EXPECT_EQ(tree.title, "Spectrum Monitor");
    EXPECT_NE(findCmdByLabel(tree, NkUiCmdKind::Heading, "Spectrum Monitor"), nullptr);
    const WireNkUiCmd* pauseBtn = findCmdByLabel(tree, NkUiCmdKind::Button, "Pause");
    const WireNkUiCmd* boostBtn = findCmdByLabel(tree, NkUiCmdKind::Button, "Boost +3 dB");
    const WireNkUiCmd* poly = findFirstCmd(tree, NkUiCmdKind::CanvasStrokePolyline);
    ASSERT_NE(pauseBtn, nullptr);
    ASSERT_NE(boostBtn, nullptr);
    ASSERT_NE(poly, nullptr);
    EXPECT_EQ(poly->samples.size(), 8u);

    // Click Pause -> expect immediate Resume in returned tree
    WireNkUiEvent clickPause;
    clickPause.kind = NkUiEventKind::Click;
    clickPause.site_id = pauseBtn->site_id;
    ASSERT_TRUE(client.send(encode_nk_ui_event_req(2u, clickPause).value()).is_ok());

    ASSERT_TRUE(waitForNkTree(client, tree));
    EXPECT_TRUE(tree.active);
    EXPECT_NE(findCmdByLabel(tree, NkUiCmdKind::Button, "Resume"), nullptr);

    // Click Boost +3 dB -> expect slider thresholdDb == -37.0
    const WireNkUiCmd* boostBtn2 = findCmdByLabel(tree, NkUiCmdKind::Button, "Boost +3 dB");
    ASSERT_NE(boostBtn2, nullptr);
    WireNkUiEvent clickBoost;
    clickBoost.kind = NkUiEventKind::Click;
    clickBoost.site_id = boostBtn2->site_id;
    ASSERT_TRUE(client.send(encode_nk_ui_event_req(3u, clickBoost).value()).is_ok());

    ASSERT_TRUE(waitForNkTree(client, tree));
    const WireNkUiCmd* sl = findFirstCmd(tree, NkUiCmdKind::Slider);
    ASSERT_NE(sl, nullptr);
    EXPECT_DOUBLE_EQ(sl->f0, -37.0);

    // StopApp -> expect active == false and EvalResp ok == true
    WireNkUiEvent stopEv;
    stopEv.kind = NkUiEventKind::StopApp;
    ASSERT_TRUE(client.send(encode_nk_ui_event_req(4u, stopEv).value()).is_ok());

    bool gotInactive = false;
    bool gotEvalOk = false;
    const keel::u64 deadline = keel::monotonic_ns() + 5000ULL * 1000000ULL;
    while (!gotInactive || !gotEvalOk) {
        ASSERT_LT(keel::monotonic_ns(), deadline);
        auto rx = client.recv_timeout(1500ULL);
        ASSERT_TRUE(rx.is_ok());
        const IdeMsgType mt = static_cast<IdeMsgType>(rx.value().msg_type);
        if (mt == IdeMsgType::NkUiTreeEvt) {
            auto dec = decode_nk_ui_tree_evt(rx.value().bytes());
            ASSERT_TRUE(dec.is_ok());
            if (!dec.value().active) {
                gotInactive = true;
            }
        } else if (mt == IdeMsgType::EvalResp && rx.value().request_id == 1u) {
            auto er = decode_eval_resp(rx.value().bytes());
            ASSERT_TRUE(er.is_ok());
            EXPECT_TRUE(er.value().ok) << er.value().error_msg.c_str();
            gotEvalOk = true;
        }
    }

    ASSERT_TRUE(client.send(keel::to_underlying(IdeMsgType::ShutdownReq), 5u).is_ok());
    thr.value().join();
    cleanup.joined = true;
}

TEST(NkUiIpcTest, AnalyzerAppRunsUnderDebugStartReq)
{
    keel::ipc::ChannelOptions opts{};
    opts.magic = kIdeMagic;
    auto pair = keel::ipc::IpcChannel::create_pair(opts);
    ASSERT_TRUE(pair.is_ok());

    keel::ipc::IpcChannel client = keel::move(pair.value().first);
    keel::ipc::IpcChannel server = keel::move(pair.value().second);

    IdeSession session(&numkit::test_support::installIdeTestModules);
    auto thr = keel::Thread::spawn([&]() {
        keel::discard(session.runBlocking(server));
    }, "nk-ui-dbg-worker");
    ASSERT_TRUE(thr.is_ok());

    struct WorkerCleanup {
        keel::ipc::IpcChannel& ch;
        keel::Thread& t;
        bool joined = false;
        ~WorkerCleanup() noexcept {
            if (!joined) {
                keel::discard(ch.send(keel::to_underlying(IdeMsgType::ShutdownReq), 99u));
                t.join();
            }
        }
    } cleanup{client, thr.value(), false};

    DebugStartRequest dreq;
    dreq.script_file = keel::String::from("dbg_app.nk");
    dreq.code = keel::String::from(R"(
        ui = use("ui");
        DbgApp = struct {
            clicks: i64 = 0;
            view = fn(self: ref) {
                ui.Card(.gap = 8.0) {
                    ui.Heading("Debug Monitor");
                    if ui.Button("Ping") {
                        self.clicks += 1;
                    }
                }
            }
        }
        app = DbgApp();
        ui.run(&app, .title = "Debug Monitor", .width = 640, .height = 480);
    )");
    ASSERT_TRUE(client.send(encode_debug_start_req(10u, dreq).value()).is_ok());

    bool gotInitialPause = false;
    const keel::u64 pauseDeadline = keel::monotonic_ns() + 5000ULL * 1000000ULL;
    while (!gotInitialPause) {
        ASSERT_LT(keel::monotonic_ns(), pauseDeadline);
        auto rx = client.recv_timeout(1500ULL);
        ASSERT_TRUE(rx.is_ok());
        const IdeMsgType mt = static_cast<IdeMsgType>(rx.value().msg_type);
        if (mt == IdeMsgType::DebugStateResp && rx.value().request_id == 10u) {
            auto dr = decode_debug_state_resp(rx.value().bytes());
            ASSERT_TRUE(dr.is_ok());
            EXPECT_TRUE(dr.value().paused);
            gotInitialPause = true;
        }
    }

    DebugStepRequest sreq{};
    sreq.action = WireDebugAction::Continue;
    ASSERT_TRUE(client.send(encode_debug_step_req(11u, sreq).value()).is_ok());

    WireNkUiTree tree;
    ASSERT_TRUE(waitForNkTree(client, tree));
    EXPECT_TRUE(tree.active);
    const WireNkUiCmd* pingBtn = findCmdByLabel(tree, NkUiCmdKind::Button, "Ping");
    ASSERT_NE(pingBtn, nullptr);

    WireNkUiEvent clickPing;
    clickPing.kind = NkUiEventKind::Click;
    clickPing.site_id = pingBtn->site_id;
    ASSERT_TRUE(client.send(encode_nk_ui_event_req(12u, clickPing).value()).is_ok());

    ASSERT_TRUE(waitForNkTree(client, tree));
    EXPECT_TRUE(tree.active);

    WireNkUiEvent stopEv;
    stopEv.kind = NkUiEventKind::StopApp;
    ASSERT_TRUE(client.send(encode_nk_ui_event_req(13u, stopEv).value()).is_ok());

    bool gotInactive = false;
    bool gotDebugDone = false;
    const keel::u64 deadline = keel::monotonic_ns() + 5000ULL * 1000000ULL;
    while (!gotInactive || !gotDebugDone) {
        ASSERT_LT(keel::monotonic_ns(), deadline);
        auto rx = client.recv_timeout(1500ULL);
        ASSERT_TRUE(rx.is_ok());
        const IdeMsgType mt = static_cast<IdeMsgType>(rx.value().msg_type);
        if (mt == IdeMsgType::NkUiTreeEvt) {
            auto dec = decode_nk_ui_tree_evt(rx.value().bytes());
            ASSERT_TRUE(dec.is_ok());
            if (!dec.value().active) {
                gotInactive = true;
            }
        } else if (mt == IdeMsgType::DebugStateResp && rx.value().request_id == 11u) {
            auto dr = decode_debug_state_resp(rx.value().bytes());
            ASSERT_TRUE(dr.is_ok());
            EXPECT_FALSE(dr.value().paused);
            gotDebugDone = true;
        }
    }

    ASSERT_TRUE(client.send(keel::to_underlying(IdeMsgType::ShutdownReq), 14u).is_ok());
    thr.value().join();
    cleanup.joined = true;
}
