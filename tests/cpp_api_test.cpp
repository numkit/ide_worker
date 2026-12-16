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

} // namespace
