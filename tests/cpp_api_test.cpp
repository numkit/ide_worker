#include "test_engine.hpp"
#include <numkit/ide/ide_session.hpp>

#include <gtest/gtest.h>
#include <type_traits>

static_assert(sizeof(numkit::ide::IdeSession) <= 48,
              "IdeSession must remain Pimpl-sealed");
static_assert(!std::is_copy_constructible_v<numkit::ide::IdeSession>,
              "IdeSession must be non-copyable");
static_assert(!std::is_copy_assignable_v<numkit::ide::IdeSession>,
              "IdeSession must be non-copy-assignable");

namespace {

TEST(IdeWorkerCppApiTest, PimplSealedSessionAndPingShutdownContract)
{
    keel::ipc::ChannelOptions opts{};
    opts.magic = numkit::ide::kIdeMagic;
    auto pair = keel::ipc::IpcChannel::create_pair(opts);
    ASSERT_TRUE(pair.is_ok());

    keel::ipc::IpcChannel client = keel::move(pair.value().first);
    keel::ipc::IpcChannel server = keel::move(pair.value().second);

    numkit::ide::IdeSession session;
    const auto rSet = session.engine().evalSafe("x = 21 * 2;");
    ASSERT_TRUE(rSet.ok);
    const auto rGet = session.engine().evalSafe("x");
    ASSERT_TRUE(rGet.ok);
    EXPECT_DOUBLE_EQ(rGet.value.toScalar(), 42.0);

    keel::ipc::Frame ping{};
    ping.msg_type = keel::to_underlying(numkit::ide::IdeMsgType::PingReq);
    ping.request_id = 7u;
    EXPECT_TRUE(session.processFrame(ping, server));

    auto pong = client.recv_timeout(2000ULL);
    ASSERT_TRUE(pong.is_ok());
    EXPECT_EQ(pong.value().msg_type, keel::to_underlying(numkit::ide::IdeMsgType::PongResp));
    EXPECT_EQ(pong.value().request_id, 7u);

    keel::ipc::Frame shutdown{};
    shutdown.msg_type = keel::to_underlying(numkit::ide::IdeMsgType::ShutdownReq);
    shutdown.request_id = 8u;
    EXPECT_FALSE(session.processFrame(shutdown, server));

    auto shutdownAck = client.recv_timeout(2000ULL);
    ASSERT_TRUE(shutdownAck.is_ok());
    EXPECT_EQ(shutdownAck.value().msg_type, keel::to_underlying(numkit::ide::IdeMsgType::PongResp));
    EXPECT_EQ(shutdownAck.value().request_id, 8u);
}

TEST(IdeWorkerCppApiTest, FigureTextMultilineCellAndTexInterpreter)
{
    keel::ipc::ChannelOptions opts{};
    opts.magic = numkit::ide::kIdeMagic;
    auto pair = keel::ipc::IpcChannel::create_pair(opts);
    ASSERT_TRUE(pair.is_ok());

    keel::ipc::IpcChannel client = keel::move(pair.value().first);
    keel::ipc::IpcChannel server = keel::move(pair.value().second);

    numkit::ide::IdeSession session(&numkit::test_support::installIdeTestModules);
    const auto rEval = session.engine().evalSafe(
        "f = figure('Visible', 'off');"
        "plot([0 1], [0 1]);"
        "t1 = text(0.2, 0.2, 'x');"
        "t1.String = {'\\alpha = 1', 'K = 0.35'};"
        "t2 = text(0.5, 0.5, '\\alpha_1', 'Interpreter', 'none');"
        "fid = double(f.Number);"
    );
    ASSERT_TRUE(rEval.ok) << rEval.errorMessage.c_str();

    keel::ipc::Frame listReq{};
    listReq.msg_type = keel::to_underlying(numkit::ide::IdeMsgType::GetFigureListReq);
    listReq.request_id = 1u;
    ASSERT_TRUE(session.processFrame(listReq, server));
    auto listFrame = client.recv_timeout(2000ULL);
    ASSERT_TRUE(listFrame.is_ok());
    auto listResp = numkit::ide::decode_figure_list_resp(listFrame.value().bytes());
    ASSERT_TRUE(listResp.is_ok());
    ASSERT_EQ(listResp.value().figures.size(), 1u);

    numkit::ide::FigureViewRequest vreq;
    vreq.fig_node_id = listResp.value().figures[0u].node_id;
    auto encReq = numkit::ide::encode_figure_view_req(2u, vreq);
    ASSERT_TRUE(encReq.is_ok());
    ASSERT_TRUE(session.processFrame(encReq.value(), server));

    auto viewFrame = client.recv_timeout(2000ULL);
    ASSERT_TRUE(viewFrame.is_ok());
    auto viewResp = numkit::ide::decode_figure_view_resp(viewFrame.value().bytes());
    ASSERT_TRUE(viewResp.is_ok());
    ASSERT_EQ(viewResp.value().axes.size(), 1u);

    bool foundTex = false;
    bool foundRaw = false;
    for (const auto& s : viewResp.value().axes[0u].series) {
        if (s.kind != numkit::ide::WireChartKind::Text) continue;
        if (s.label == "\xCE\xB1 = 1\nK = 0.35") foundTex = true;
        if (s.label == "\\alpha_1") foundRaw = true;
    }
    EXPECT_TRUE(foundTex);
    EXPECT_TRUE(foundRaw);
}

} // namespace
