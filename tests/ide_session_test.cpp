#include "test_engine.hpp"
#include <gtest/gtest.h>

#include <keel/format.h>
#include <keel/fs.h>
#include <keel/ipc.h>
#include <keel/math.h>
#include <keel/process.h>
#include <keel/thread.h>
#include <keel/time.h>
#include <keel/array.h>

#include <numkit/ide/ide_protocol.hpp>
#include <numkit/ide/ide_session.hpp>

using namespace numkit::ide;

static_assert(sizeof(IdeSession) <= 48, "IdeSession must stay Pimpl-sealed");

namespace {

struct CollectedMessages {
    keel::ipc::Frame reply;
    keel::Array<StdoutChunkEvent> stdouts;
    keel::Optional<WorkspaceSnapResponse> workspace;
    keel::Optional<FigureListResponse> figure_list;
    keel::Optional<SearchPathResponse> search_path;
    keel::Optional<CwdResponse> cwd;
    keel::Array<EngineTelemetryEvent> telemetries;
    keel::Array<OpenEditorFileEvent> opened_files;
};

CollectedMessages waitForResponse(
    keel::ipc::IpcChannel& ch,
    keel::u32 expected_req_id,
    IdeMsgType expected_type,
    keel::u64 timeout_ms = 5000ULL
) {
    CollectedMessages out;
    const keel::u64 deadline_ns = keel::monotonic_ns() + timeout_ms * 1000000ULL;
    for (;;) {
        const keel::u64 now = keel::monotonic_ns();
        if (now >= deadline_ns) {
            ADD_FAILURE() << "Timed out waiting for response frame";
            return out;
        }
        const keel::u64 rem_ms = keel::max<keel::u64>(1ULL, (deadline_ns - now) / 1000000ULL);
        auto rx = ch.recv_timeout(rem_ms);
        if (!rx.is_ok()) {
            ADD_FAILURE() << "recv_timeout failed";
            return out;
        }
        keel::ipc::Frame frame = keel::move(rx.value());
        const IdeMsgType mt = static_cast<IdeMsgType>(frame.msg_type);
        if (mt == IdeMsgType::StdoutChunkEvt) {
            auto evt = decode_stdout_chunk(frame.bytes());
            EXPECT_TRUE(evt.is_ok());
            if (!evt.is_ok()) return out;
            out.stdouts.push_back(keel::move(evt.value()));
            continue;
        }
        if (mt == IdeMsgType::WorkspaceSnapResp && frame.request_id == 0u) {
            auto ws = decode_workspace_snap(frame.bytes());
            EXPECT_TRUE(ws.is_ok());
            if (!ws.is_ok()) return out;
            out.workspace = keel::move(ws.value());
            continue;
        }
        if (mt == IdeMsgType::DebugStateResp && frame.request_id == 0u) {
            continue;
        }
        if (mt == IdeMsgType::FigureListResp && frame.request_id == 0u) {
            auto fl = decode_figure_list_resp(frame.bytes());
            EXPECT_TRUE(fl.is_ok());
            if (!fl.is_ok()) return out;
            out.figure_list = keel::move(fl.value());
            continue;
        }
        if (mt == IdeMsgType::SearchPathResp && frame.request_id == 0u) {
            auto sp = decode_search_path_resp(frame.bytes());
            EXPECT_TRUE(sp.is_ok());
            if (!sp.is_ok()) return out;
            out.search_path = keel::move(sp.value());
            continue;
        }
        if (mt == IdeMsgType::CwdResp && frame.request_id == 0u) {
            auto cr = decode_cwd_resp(frame.bytes());
            EXPECT_TRUE(cr.is_ok());
            if (!cr.is_ok()) return out;
            out.cwd = keel::move(cr.value());
            continue;
        }
        if (mt == IdeMsgType::EngineTelemetryEvt && frame.request_id == 0u) {
            auto tel = decode_engine_telemetry_evt(frame.bytes());
            EXPECT_TRUE(tel.is_ok());
            if (!tel.is_ok()) return out;
            out.telemetries.push_back(tel.value());
            continue;
        }
        if (mt == IdeMsgType::OpenEditorFileEvt && frame.request_id == 0u) {
            auto oe = decode_open_editor_file_evt(frame.bytes());
            EXPECT_TRUE(oe.is_ok());
            if (!oe.is_ok()) return out;
            out.opened_files.push_back(keel::move(oe.value()));
            continue;
        }
        if (mt == IdeMsgType::FigureViewResp && frame.request_id == 0u) {
            continue;
        }
        if (frame.request_id == expected_req_id) {
            EXPECT_EQ(mt, expected_type);
            out.reply = keel::move(frame);
            return out;
        }
    }
}

const WorkspaceVarEntry* findVar(const WorkspaceSnapResponse& ws, keel::StringRef name) {
    for (keel::usize i = 0u; i < ws.variables.size(); ++i) {
        if (ws.variables[i].name == name) return &ws.variables[i];
    }
    return nullptr;
}

template <typename T>
T readTileElem(const VarTileResponse& tile, keel::u32 r, keel::u32 c) {
    T val{};
    const keel::usize idx = keel::as<keel::usize>(c) * tile.tile_rows + r;
    const keel::usize off = idx * sizeof(T);
    EXPECT_LE(off + sizeof(T), tile.raw_bytes.size());
    if (off + sizeof(T) <= tile.raw_bytes.size()) {
        keel::mem_copy(&val, tile.raw_bytes.data() + off, sizeof(T));
    }
    return val;
}

} // namespace

TEST(IdeSessionTest, WorkspaceAndBinaryTilesAllTypes)
{
    keel::ipc::ChannelOptions opts{};
    opts.magic = kIdeMagic;
    auto pair = keel::ipc::IpcChannel::create_pair(opts);
    ASSERT_TRUE(pair.is_ok());

    keel::ipc::IpcChannel client = keel::move(pair.value().first);
    keel::ipc::IpcChannel server = keel::move(pair.value().second);

    IdeSession session(&numkit::test_support::installIdeTestModules);
    auto thr = keel::Thread::spawn([&]() {
        (void)session.runBlocking(server);
    }, "ide-test-worker");
    ASSERT_TRUE(thr.is_ok());

    keel::u32 req_id = 1u;

    // 1. Evaluate rich workspace types
    {
        EvalRequest ereq;
        ereq.code = keel::String::from(
            "d_scalar = 42.5;\n"
            "M = reshape(1:5000, 100, 50);\n"
            "i64 = int64([9007199254740992, -123]) + int64([1, 0]);\n"
            "L = [true, false; false, true];\n"
            "Z = [1+2i, 3-4i];\n"
            "V3 = reshape(1:60, 4, 5, 3);\n"
            "ch = 'hello';\n"
            "str_arr = [\"alpha\", \"beta\"];\n"
            "s.meta = 'ok';\n"
            "s.arr(1).mat = magic(10);\n"
            "s.arr(2).mat = magic(10) * 2;\n"
            "c = {10, 'abc'; [1 2], true};\n"
            "disp('workspace_ready');\n"
        );
        auto f = encode_eval_req(req_id, ereq);
        ASSERT_TRUE(f.is_ok());
        ASSERT_TRUE(client.send(f.value()).is_ok());

        CollectedMessages msg = waitForResponse(client, req_id++, IdeMsgType::EvalResp);
        auto er = decode_eval_resp(msg.reply.bytes());
        ASSERT_TRUE(er.is_ok());
        EXPECT_TRUE(er.value().ok) << er.value().error_msg.c_str();
        EXPECT_FALSE(er.value().cancelled);

        bool saw_stdout = false;
        for (keel::usize i = 0u; i < msg.stdouts.size(); ++i) {
            if (msg.stdouts[i].text.as_ref().find("workspace_ready") != keel::kInvalidIndex) {
                saw_stdout = true;
            }
        }
        EXPECT_TRUE(saw_stdout);

        ASSERT_TRUE(msg.workspace.has_value());
        const WorkspaceSnapResponse& ws = *msg.workspace;

        const auto* vd = findVar(ws, "d_scalar");
        ASSERT_NE(vd, nullptr);
        EXPECT_EQ(vd->dtype, WireDType::Float64);
        EXPECT_EQ(vd->kind, VarKind::Scalar);

        const auto* vm = findVar(ws, "M");
        ASSERT_NE(vm, nullptr);
        EXPECT_EQ(vm->dtype, WireDType::Float64);
        EXPECT_EQ(vm->kind, VarKind::Matrix);
        ASSERT_GE(vm->dims.size(), 2u);
        EXPECT_EQ(vm->dims[0u], 100u);
        EXPECT_EQ(vm->dims[1u], 50u);
        EXPECT_TRUE(vm->stats.has_basic);
        EXPECT_DOUBLE_EQ(vm->stats.min_val, 1.0);
        EXPECT_DOUBLE_EQ(vm->stats.max_val, 5000.0);

        const auto* vi64 = findVar(ws, "i64");
        ASSERT_NE(vi64, nullptr);
        EXPECT_EQ(vi64->dtype, WireDType::Int64);

        const auto* vv3 = findVar(ws, "V3");
        ASSERT_NE(vv3, nullptr);
        EXPECT_EQ(vv3->kind, VarKind::NDArray);
        ASSERT_EQ(vv3->dims.size(), 3u);
        EXPECT_EQ(vv3->dims[2u], 3u);

        const auto* vs = findVar(ws, "s");
        ASSERT_NE(vs, nullptr);
        EXPECT_EQ(vs->kind, VarKind::Struct);

        const auto* vc = findVar(ws, "c");
        ASSERT_NE(vc, nullptr);
        EXPECT_EQ(vc->kind, VarKind::Cell);
    }

    // 2. Per-page stats on 3D array
    {
        VarStatsRequest sreq;
        sreq.root = InspectRoot::workspaceVar("V3");
        sreq.page = 2;
        auto f = encode_var_stats_req(req_id, sreq);
        ASSERT_TRUE(f.is_ok());
        ASSERT_TRUE(client.send(f.value()).is_ok());
        auto msg = waitForResponse(client, req_id++, IdeMsgType::VarStatsResp);
        auto sr = decode_var_stats_resp(msg.reply.bytes());
        ASSERT_TRUE(sr.is_ok());
        EXPECT_TRUE(sr.value().stats.has_basic);
        EXPECT_DOUBLE_EQ(sr.value().stats.min_val, 41.0);
        EXPECT_DOUBLE_EQ(sr.value().stats.max_val, 60.0);
    }

    // 3. Binary tile reads: f64 sub-tile, exact i64 (>2^53), c64, logical u8, 3D page 2, string array
    {
        VarTileRequest treq;
        treq.root = InspectRoot::workspaceVar("M");
        treq.row0 = 10u;
        treq.col0 = 5u;
        treq.rows = 8u;
        treq.cols = 4u;
        ASSERT_TRUE(client.send(encode_var_tile_req(req_id, treq).value()).is_ok());
        auto msg = waitForResponse(client, req_id++, IdeMsgType::VarTileResp);
        auto tr = decode_var_tile_resp(msg.reply.bytes());
        ASSERT_TRUE(tr.is_ok());
        EXPECT_EQ(tr.value().dtype, WireDType::Float64);
        EXPECT_EQ(tr.value().tile_rows, 8u);
        EXPECT_EQ(tr.value().tile_cols, 4u);
        // Column-major reshape(1:5000, 100, 50): element (r=10+2, c=5+3) = c*100 + r + 1 = 813
        EXPECT_DOUBLE_EQ(readTileElem<keel::f64>(tr.value(), 2u, 3u), 813.0);
    }

    {
        VarTileRequest treq;
        treq.root = InspectRoot::workspaceVar("i64");
        ASSERT_TRUE(client.send(encode_var_tile_req(req_id, treq).value()).is_ok());
        auto msg = waitForResponse(client, req_id++, IdeMsgType::VarTileResp);
        auto tr = decode_var_tile_resp(msg.reply.bytes());
        ASSERT_TRUE(tr.is_ok());
        EXPECT_EQ(tr.value().dtype, WireDType::Int64);
        EXPECT_EQ(readTileElem<keel::i64>(tr.value(), 0u, 0u), 9007199254740993LL);
        EXPECT_EQ(readTileElem<keel::i64>(tr.value(), 0u, 1u), -123LL);
    }

    {
        VarTileRequest treq;
        treq.root = InspectRoot::workspaceVar("Z");
        ASSERT_TRUE(client.send(encode_var_tile_req(req_id, treq).value()).is_ok());
        auto msg = waitForResponse(client, req_id++, IdeMsgType::VarTileResp);
        auto tr = decode_var_tile_resp(msg.reply.bytes());
        ASSERT_TRUE(tr.is_ok());
        EXPECT_EQ(tr.value().dtype, WireDType::Complex64);
        const keel::c64 z0 = readTileElem<keel::c64>(tr.value(), 0u, 0u);
        const keel::c64 z1 = readTileElem<keel::c64>(tr.value(), 0u, 1u);
        EXPECT_DOUBLE_EQ(z0.re, 1.0);
        EXPECT_DOUBLE_EQ(z0.im, 2.0);
        EXPECT_DOUBLE_EQ(z1.re, 3.0);
        EXPECT_DOUBLE_EQ(z1.im, -4.0);
    }

    {
        VarTileRequest treq;
        treq.root = InspectRoot::workspaceVar("L");
        ASSERT_TRUE(client.send(encode_var_tile_req(req_id, treq).value()).is_ok());
        auto msg = waitForResponse(client, req_id++, IdeMsgType::VarTileResp);
        auto tr = decode_var_tile_resp(msg.reply.bytes());
        ASSERT_TRUE(tr.is_ok());
        EXPECT_EQ(tr.value().dtype, WireDType::Logical);
        EXPECT_EQ(readTileElem<keel::u8>(tr.value(), 0u, 0u), 1u);
        EXPECT_EQ(readTileElem<keel::u8>(tr.value(), 1u, 0u), 0u);
        EXPECT_EQ(readTileElem<keel::u8>(tr.value(), 0u, 1u), 0u);
        EXPECT_EQ(readTileElem<keel::u8>(tr.value(), 1u, 1u), 1u);
    }

    {
        VarTileRequest treq;
        treq.root = InspectRoot::workspaceVar("V3");
        treq.page = 2u;
        ASSERT_TRUE(client.send(encode_var_tile_req(req_id, treq).value()).is_ok());
        auto msg = waitForResponse(client, req_id++, IdeMsgType::VarTileResp);
        auto tr = decode_var_tile_resp(msg.reply.bytes());
        ASSERT_TRUE(tr.is_ok());
        EXPECT_EQ(tr.value().total_pages, 3u);
        EXPECT_DOUBLE_EQ(readTileElem<keel::f64>(tr.value(), 0u, 0u), 41.0);
        EXPECT_DOUBLE_EQ(readTileElem<keel::f64>(tr.value(), 3u, 4u), 60.0);
    }

    {
        VarTileRequest treq;
        treq.root = InspectRoot::workspaceVar("str_arr");
        ASSERT_TRUE(client.send(encode_var_tile_req(req_id, treq).value()).is_ok());
        auto msg = waitForResponse(client, req_id++, IdeMsgType::VarTileResp);
        auto tr = decode_var_tile_resp(msg.reply.bytes());
        ASSERT_TRUE(tr.is_ok());
        EXPECT_EQ(tr.value().dtype, WireDType::String);
        ASSERT_EQ(tr.value().string_cells.size(), 2u);
        EXPECT_EQ(tr.value().string_cells[0u], "alpha");
        EXPECT_EQ(tr.value().string_cells[1u], "beta");
    }

    // 4. Drill-in InspectPath + nested binary tile: s -> .arr -> (2) -> .mat
    {
        InspectPathRequest ireq;
        ireq.root = InspectRoot::workspaceVar("s");
        ASSERT_TRUE(client.send(encode_inspect_path_req(req_id, ireq).value()).is_ok());
        auto msg = waitForResponse(client, req_id++, IdeMsgType::InspectPathResp);
        auto ir = decode_inspect_path_resp(msg.reply.bytes());
        ASSERT_TRUE(ir.is_ok());
        EXPECT_EQ(ir.value().node_kind, InspectNodeKind::StructScalar);
        EXPECT_EQ(ir.value().fields.size(), 2u);

        ireq.path.push_back(InspectStep{StepKind::Field, 0u, keel::String::from("arr")});
        ASSERT_TRUE(client.send(encode_inspect_path_req(req_id, ireq).value()).is_ok());
        auto msg2 = waitForResponse(client, req_id++, IdeMsgType::InspectPathResp);
        auto ir2 = decode_inspect_path_resp(msg2.reply.bytes());
        ASSERT_TRUE(ir2.is_ok());
        EXPECT_EQ(ir2.value().node_kind, InspectNodeKind::StructArray);
        EXPECT_EQ(ir2.value().children.size(), 2u);

        VarTileRequest treq;
        treq.root = InspectRoot::workspaceVar("s");
        treq.path.push_back(InspectStep{StepKind::Field, 0u, keel::String::from("arr")});
        treq.path.push_back(InspectStep{StepKind::StructElem, 1u, keel::String{}});
        treq.path.push_back(InspectStep{StepKind::Field, 0u, keel::String::from("mat")});
        ASSERT_TRUE(client.send(encode_var_tile_req(req_id, treq).value()).is_ok());
        auto tmsg = waitForResponse(client, req_id++, IdeMsgType::VarTileResp);
        auto tr = decode_var_tile_resp(tmsg.reply.bytes());
        ASSERT_TRUE(tr.is_ok());
        EXPECT_EQ(tr.value().tile_rows, 10u);
        EXPECT_EQ(tr.value().tile_cols, 10u);
        // magic(10) top-left is 92, * 2 => 184
        EXPECT_DOUBLE_EQ(readTileElem<keel::f64>(tr.value(), 0u, 0u), 184.0);
    }

    // Cell drill-in: c -> {1,2} -> 'abc'
    {
        InspectPathRequest ireq;
        ireq.root = InspectRoot::workspaceVar("c");
        ASSERT_TRUE(client.send(encode_inspect_path_req(req_id, ireq).value()).is_ok());
        auto msg = waitForResponse(client, req_id++, IdeMsgType::InspectPathResp);
        auto ir = decode_inspect_path_resp(msg.reply.bytes());
        ASSERT_TRUE(ir.is_ok());
        EXPECT_EQ(ir.value().node_kind, InspectNodeKind::CellArray);
        ASSERT_EQ(ir.value().children.size(), 4u);
        // Column-major: (0,0)=0 -> 10, (1,0)=1 -> [1 2], (0,1)=2 -> 'abc'
        EXPECT_EQ(ir.value().children[2u].preview, "'abc'");
    }

    // 5. Mutations: SetCellExpr, StructAddField, StructRenameField, StructDeleteField, DeleteVar
    {
        MutateVarRequest mreq;
        mreq.kind = MutateKind::SetCellExpr;
        mreq.root = InspectRoot::workspaceVar("M");
        mreq.row = 0u;
        mreq.col = 0u;
        mreq.new_name = keel::String::from("pi");
        ASSERT_TRUE(client.send(encode_mutate_var_req(req_id, mreq).value()).is_ok());
        auto msg = waitForResponse(client, req_id++, IdeMsgType::MutateVarResp);
        auto mr = decode_mutate_var_resp(msg.reply.bytes());
        ASSERT_TRUE(mr.is_ok());
        EXPECT_TRUE(mr.value().ok) << mr.value().error_msg.c_str();

        VarTileRequest treq;
        treq.root = InspectRoot::workspaceVar("M");
        treq.rows = 1u;
        treq.cols = 1u;
        ASSERT_TRUE(client.send(encode_var_tile_req(req_id, treq).value()).is_ok());
        auto tmsg = waitForResponse(client, req_id++, IdeMsgType::VarTileResp);
        auto tr = decode_var_tile_resp(tmsg.reply.bytes());
        ASSERT_TRUE(tr.is_ok());
        EXPECT_NEAR(readTileElem<keel::f64>(tr.value(), 0u, 0u), keel::kPi, 1e-12);
    }

    {
        MutateVarRequest add_f;
        add_f.kind = MutateKind::StructAddField;
        add_f.root = InspectRoot::workspaceVar("s");
        add_f.new_name = keel::String::from("added");
        ASSERT_TRUE(client.send(encode_mutate_var_req(req_id, add_f).value()).is_ok());
        auto m1 = waitForResponse(client, req_id++, IdeMsgType::MutateVarResp);
        EXPECT_TRUE(decode_mutate_var_resp(m1.reply.bytes()).value().ok);

        MutateVarRequest ren_f;
        ren_f.kind = MutateKind::StructRenameField;
        ren_f.root = InspectRoot::workspaceVar("s");
        ren_f.target_name = keel::String::from("added");
        ren_f.new_name = keel::String::from("renamed");
        ASSERT_TRUE(client.send(encode_mutate_var_req(req_id, ren_f).value()).is_ok());
        auto m2 = waitForResponse(client, req_id++, IdeMsgType::MutateVarResp);
        EXPECT_TRUE(decode_mutate_var_resp(m2.reply.bytes()).value().ok);

        InspectPathRequest ireq;
        ireq.root = InspectRoot::workspaceVar("s");
        ASSERT_TRUE(client.send(encode_inspect_path_req(req_id, ireq).value()).is_ok());
        auto imsg = waitForResponse(client, req_id++, IdeMsgType::InspectPathResp);
        auto ir = decode_inspect_path_resp(imsg.reply.bytes());
        ASSERT_TRUE(ir.is_ok());
        ASSERT_EQ(ir.value().fields.size(), 3u);
        EXPECT_EQ(ir.value().fields[2u], "renamed");

        MutateVarRequest del_f;
        del_f.kind = MutateKind::StructDeleteField;
        del_f.root = InspectRoot::workspaceVar("s");
        del_f.target_name = keel::String::from("renamed");
        ASSERT_TRUE(client.send(encode_mutate_var_req(req_id, del_f).value()).is_ok());
        auto m3 = waitForResponse(client, req_id++, IdeMsgType::MutateVarResp);
        EXPECT_TRUE(decode_mutate_var_resp(m3.reply.bytes()).value().ok);

        MutateVarRequest del_v;
        del_v.kind = MutateKind::DeleteVar;
        del_v.root = InspectRoot::workspaceVar("d_scalar");
        ASSERT_TRUE(client.send(encode_mutate_var_req(req_id, del_v).value()).is_ok());
        auto m4 = waitForResponse(client, req_id++, IdeMsgType::MutateVarResp);
        EXPECT_TRUE(decode_mutate_var_resp(m4.reply.bytes()).value().ok);
        ASSERT_TRUE(m4.workspace.has_value());
        EXPECT_EQ(findVar(*m4.workspace, "d_scalar"), nullptr);
    }

    ASSERT_TRUE(client.send(keel::to_underlying(IdeMsgType::ShutdownReq), req_id).is_ok());
    (void)waitForResponse(client, req_id++, IdeMsgType::PongResp);
    thr.value().join();
}

TEST(IdeSessionTest, CancelInfiniteLoopAndRecover)
{
    keel::ipc::ChannelOptions opts{};
    opts.magic = kIdeMagic;
    auto pair = keel::ipc::IpcChannel::create_pair(opts);
    ASSERT_TRUE(pair.is_ok());

    keel::ipc::IpcChannel client = keel::move(pair.value().first);
    keel::ipc::IpcChannel server = keel::move(pair.value().second);

    IdeSession session(&numkit::test_support::installIdeTestModules);
    auto thr = keel::Thread::spawn([&]() {
        (void)session.runBlocking(server);
    }, "ide-cancel-worker");
    ASSERT_TRUE(thr.is_ok());

    EvalRequest loop_req;
    loop_req.code = keel::String::from("k = 0; while true; k = k + 1; end");
    ASSERT_TRUE(client.send(encode_eval_req(1u, loop_req).value()).is_ok());

    keel::sleep_ms(40u);
    ASSERT_TRUE(client.send(keel::to_underlying(IdeMsgType::CancelReq), 2u).is_ok());

    bool got_pong = false;
    bool got_eval = false;
    const keel::u64 deadline_ns = keel::monotonic_ns() + 2000ULL * 1000000ULL;
    while (!got_pong || !got_eval) {
        const keel::u64 now = keel::monotonic_ns();
        ASSERT_LT(now, deadline_ns) << "Infinite loop did not cancel promptly";
        auto rx = client.recv_timeout(1500ULL);
        ASSERT_TRUE(rx.is_ok());
        const IdeMsgType mt = static_cast<IdeMsgType>(rx.value().msg_type);
        if (mt == IdeMsgType::PongResp && rx.value().request_id == 2u) {
            got_pong = true;
        } else if (mt == IdeMsgType::EvalResp && rx.value().request_id == 1u) {
            auto er = decode_eval_resp(rx.value().bytes());
            ASSERT_TRUE(er.is_ok());
            EXPECT_FALSE(er.value().ok);
            EXPECT_TRUE(er.value().cancelled);
            got_eval = true;
        }
    }

    // Session must remain healthy after cancel
    EvalRequest next_req;
    next_req.code = keel::String::from("after_cancel = 123;");
    ASSERT_TRUE(client.send(encode_eval_req(3u, next_req).value()).is_ok());
    auto msg = waitForResponse(client, 3u, IdeMsgType::EvalResp);
    auto er2 = decode_eval_resp(msg.reply.bytes());
    ASSERT_TRUE(er2.is_ok());
    EXPECT_TRUE(er2.value().ok);
    EXPECT_FALSE(er2.value().cancelled);
    ASSERT_TRUE(msg.workspace.has_value());
    const auto* v = findVar(*msg.workspace, "after_cancel");
    ASSERT_NE(v, nullptr);
    EXPECT_EQ(v->preview, "123");

    ASSERT_TRUE(client.send(keel::to_underlying(IdeMsgType::ShutdownReq), 4u).is_ok());
    (void)waitForResponse(client, 4u, IdeMsgType::PongResp);
    thr.value().join();
}

TEST(IdeSessionTest, ChildProcessNamedPipeEndToEnd)
{
    auto exe_dir = keel::fs_exe_dir();
    ASSERT_TRUE(exe_dir.is_ok());
    const keel::String cli_name = keel::format("numkit{}", keel::process_exe_extension());
    const keel::String cli_path = keel::path_join(*exe_dir, cli_name);
    ASSERT_TRUE(keel::fs_exists(cli_path)) << "numkit CLI not found at " << cli_path.c_str();

    const keel::String ep = keel::ipc::make_unique_endpoint("nk-ide-e2e");
    keel::ipc::ChannelOptions opts{};
    opts.magic = kIdeMagic;
    auto listener_res = keel::ipc::IpcListener::bind(ep.as_ref(), opts);
    ASSERT_TRUE(listener_res.is_ok());
    keel::ipc::IpcListener listener = keel::move(listener_res.value());

    const keel::StringRef argv[] = {
        cli_path.as_ref(),
        "--ide-connect",
        ep.as_ref(),
    };
    auto child_res = keel::ChildProcess::spawn(keel::ArrayRef<keel::StringRef>(argv, 3u));
    ASSERT_TRUE(child_res.is_ok());
    keel::ChildProcess child = keel::move(child_res.value());

    auto ch_res = listener.accept_timeout(5000ULL);
    ASSERT_TRUE(ch_res.is_ok());
    keel::ipc::IpcChannel ch = keel::move(ch_res.value());

    EvalRequest ereq;
    ereq.code = keel::String::from("M = reshape(1:100, 10, 10);");
    ASSERT_TRUE(ch.send(encode_eval_req(1u, ereq).value()).is_ok());
    auto emsg = waitForResponse(ch, 1u, IdeMsgType::EvalResp);
    EXPECT_TRUE(decode_eval_resp(emsg.reply.bytes()).value().ok);

    VarTileRequest treq;
    treq.root = InspectRoot::workspaceVar("M");
    treq.row0 = 1u;
    treq.col0 = 2u;
    treq.rows = 1u;
    treq.cols = 1u;
    ASSERT_TRUE(ch.send(encode_var_tile_req(2u, treq).value()).is_ok());
    auto tmsg = waitForResponse(ch, 2u, IdeMsgType::VarTileResp);
    auto tr = decode_var_tile_resp(tmsg.reply.bytes());
    ASSERT_TRUE(tr.is_ok());
    EXPECT_DOUBLE_EQ(readTileElem<keel::f64>(tr.value(), 0u, 0u), 22.0);

    ASSERT_TRUE(ch.send(keel::to_underlying(IdeMsgType::ShutdownReq), 3u).is_ok());
    (void)waitForResponse(ch, 3u, IdeMsgType::PongResp);

    auto exit_res = child.wait_for_ms(5000ULL);
    ASSERT_TRUE(exit_res.is_ok());
    EXPECT_EQ(exit_res.value(), 0);
}

TEST(IdeSessionTest, DebugBreakpointsStepCallStackAndSyntaxCheck)
{
    auto pair_res = keel::ipc::IpcChannel::create_pair({.magic = kIdeMagic});
    ASSERT_TRUE(pair_res.is_ok());
    keel::ipc::IpcChannel client = keel::move(pair_res.value().first);
    keel::ipc::IpcChannel server = keel::move(pair_res.value().second);

    IdeSession session(&numkit::test_support::installIdeTestModules);
    auto thr = keel::Thread::spawn([&]() {
        (void)session.runBlocking(server);
    }, "ide-dbg-srv");
    ASSERT_TRUE(thr.is_ok());

    keel::u32 req_id = 1u;

    // 1. Live syntax diagnostics check (broken vs valid)
    {
        ASSERT_TRUE(client.send(encode_check_syntax_req(req_id, "x = [1 2;\n").value()).is_ok());
        auto msg = waitForResponse(client, req_id++, IdeMsgType::CheckSyntaxResp);
        auto sr = decode_check_syntax_resp(msg.reply.bytes());
        ASSERT_TRUE(sr.is_ok());
        EXPECT_FALSE(sr.value().diagnostics.empty());

        ASSERT_TRUE(client.send(encode_check_syntax_req(req_id, "x = [1, 2; 3, 4];\n").value()).is_ok());
        auto msg2 = waitForResponse(client, req_id++, IdeMsgType::CheckSyntaxResp);
        auto sr2 = decode_check_syntax_resp(msg2.reply.bytes());
        ASSERT_TRUE(sr2.is_ok());
        EXPECT_TRUE(sr2.value().diagnostics.empty());
    }

    // 2. Start debugging with breakpoint, StepInto local function, watch & frame switch, Continue
    const char* script =
        "a = 10;\n"
        "b = helper(a);\n"
        "c = b + 5;\n"
        "function r = helper(v)\n"
        "  k = v * 2;\n"
        "  r = k + 1;\n"
        "end\n";
    {
        DebugStartRequest dreq;
        dreq.code = keel::String::from(script);
        dreq.breakpoints.push_back(2u);
        dreq.watches.push_back(keel::String::from("a * 10"));
        ASSERT_TRUE(client.send(encode_debug_start_req(req_id, dreq).value()).is_ok());
        auto msg = waitForResponse(client, req_id++, IdeMsgType::DebugStateResp);
        auto dr = decode_debug_state_resp(msg.reply.bytes());
        ASSERT_TRUE(dr.is_ok());
        EXPECT_TRUE(dr.value().paused);
        EXPECT_EQ(dr.value().line, 2u);
        ASSERT_TRUE(msg.workspace.has_value());
        EXPECT_NE(findVar(*msg.workspace, "a"), nullptr);
        ASSERT_EQ(dr.value().watches.size(), 1u);
        EXPECT_NE(dr.value().watches[0u].value.as_ref().find("100"), keel::kInvalidIndex);
    }

    // StepInto line 2 -> enters helper at line 5
    {
        DebugStepRequest sreq;
        sreq.action = WireDebugAction::StepInto;
        sreq.breakpoints.push_back(2u);
        sreq.watches.push_back(keel::String::from("v"));
        ASSERT_TRUE(client.send(encode_debug_step_req(req_id, sreq).value()).is_ok());
        auto msg = waitForResponse(client, req_id++, IdeMsgType::DebugStateResp);
        auto dr = decode_debug_state_resp(msg.reply.bytes());
        ASSERT_TRUE(dr.is_ok());
        EXPECT_TRUE(dr.value().paused);
        EXPECT_EQ(dr.value().line, 5u);
        EXPECT_EQ(dr.value().function_name, "helper");
        EXPECT_GE(dr.value().frames.size(), 2u);

        // Select caller frame (depth 1) -> sees 'a'
        ASSERT_TRUE(client.send(encode_debug_select_frame_req(req_id, 1u).value()).is_ok());
        auto fmsg = waitForResponse(client, req_id++, IdeMsgType::DebugStateResp);
        auto fdr = decode_debug_state_resp(fmsg.reply.bytes());
        ASSERT_TRUE(fdr.is_ok());
        EXPECT_EQ(fdr.value().selected_depth, 1u);
        ASSERT_TRUE(fmsg.workspace.has_value());
        EXPECT_NE(findVar(*fmsg.workspace, "a"), nullptr);
    }

    // StepOver line 5 -> line 6 (k = 20 is in debug workspace), then inspect k tile
    {
        DebugStepRequest sreq;
        sreq.action = WireDebugAction::StepOver;
        ASSERT_TRUE(client.send(encode_debug_step_req(req_id, sreq).value()).is_ok());
        auto msg = waitForResponse(client, req_id++, IdeMsgType::DebugStateResp);
        auto dr = decode_debug_state_resp(msg.reply.bytes());
        ASSERT_TRUE(dr.is_ok());
        EXPECT_TRUE(dr.value().paused);
        EXPECT_EQ(dr.value().line, 6u);

        VarTileRequest treq;
        treq.root = InspectRoot::workspaceVar("k");
        ASSERT_TRUE(client.send(encode_var_tile_req(req_id, treq).value()).is_ok());
        auto tmsg = waitForResponse(client, req_id++, IdeMsgType::VarTileResp);
        auto tr = decode_var_tile_resp(tmsg.reply.bytes());
        ASSERT_TRUE(tr.is_ok());
        EXPECT_DOUBLE_EQ(readTileElem<keel::f64>(tr.value(), 0u, 0u), 20.0);
    }

    // Continue -> completes script, c == 26 in base workspace
    {
        DebugStepRequest sreq;
        sreq.action = WireDebugAction::Continue;
        ASSERT_TRUE(client.send(encode_debug_step_req(req_id, sreq).value()).is_ok());
        auto msg = waitForResponse(client, req_id++, IdeMsgType::DebugStateResp);
        auto dr = decode_debug_state_resp(msg.reply.bytes());
        ASSERT_TRUE(dr.is_ok());
        EXPECT_FALSE(dr.value().paused);
        ASSERT_TRUE(msg.workspace.has_value());
        const auto* vc = findVar(*msg.workspace, "c");
        ASSERT_NE(vc, nullptr);
        EXPECT_EQ(vc->preview, "26");
    }

    ASSERT_TRUE(client.send(keel::to_underlying(IdeMsgType::ShutdownReq), req_id).is_ok());
    (void)waitForResponse(client, req_id++, IdeMsgType::PongResp);
    thr.value().join();
}

TEST(IdeSessionTest, MultiClientEndpointAndBroadcast)
{
    auto pair_res = keel::ipc::IpcChannel::create_pair({.magic = kIdeMagic});
    ASSERT_TRUE(pair_res.is_ok());
    keel::ipc::IpcChannel primary = keel::move(pair_res.value().first);
    keel::ipc::IpcChannel server = keel::move(pair_res.value().second);

    IdeSession session(&numkit::test_support::installIdeTestModules);
    auto thr = keel::Thread::spawn([&]() {
        (void)session.runBlocking(server);
    }, "ide-multi-srv");
    ASSERT_TRUE(thr.is_ok());

    keel::u32 p_req = 1u;

    // 1. Primary requests multi-client secondary IPC endpoint (idempotent)
    ASSERT_TRUE(primary.send(keel::to_underlying(IdeMsgType::OpenClientEndpointReq), p_req).is_ok());
    auto ep_msg = waitForResponse(primary, p_req++, IdeMsgType::ClientEndpointResp);
    auto ep_resp = decode_client_endpoint_resp(ep_msg.reply.bytes());
    ASSERT_TRUE(ep_resp.is_ok());
    ASSERT_TRUE(ep_resp.value().ok) << ep_resp.value().error_msg.c_str();
    ASSERT_FALSE(ep_resp.value().endpoint.empty());
    const keel::String endpoint = ep_resp.value().endpoint.clone();

    ASSERT_TRUE(primary.send(keel::to_underlying(IdeMsgType::OpenClientEndpointReq), p_req).is_ok());
    auto ep_msg2 = waitForResponse(primary, p_req++, IdeMsgType::ClientEndpointResp);
    auto ep_resp2 = decode_client_endpoint_resp(ep_msg2.reply.bytes());
    ASSERT_TRUE(ep_resp2.is_ok());
    EXPECT_EQ(ep_resp2.value().endpoint, endpoint);

    // 2. Connect two external inspector clients directly to numkit engine
    keel::ipc::ChannelOptions copts{};
    copts.magic = kIdeMagic;
    copts.connect_timeout_ms = 5000u;
    auto c1_res = keel::ipc::IpcChannel::connect(endpoint.as_ref(), copts);
    ASSERT_TRUE(c1_res.is_ok());
    keel::ipc::IpcChannel insp1 = keel::move(c1_res.value());

    auto c2_res = keel::ipc::IpcChannel::connect(endpoint.as_ref(), copts);
    ASSERT_TRUE(c2_res.is_ok());
    keel::ipc::IpcChannel insp2 = keel::move(c2_res.value());

    // Ensure both clients are registered by completing a Ping handshake
    ASSERT_TRUE(insp1.send(keel::to_underlying(IdeMsgType::PingReq), 1u).is_ok());
    (void)waitForResponse(insp1, 1u, IdeMsgType::PongResp);
    ASSERT_TRUE(insp2.send(keel::to_underlying(IdeMsgType::PingReq), 1u).is_ok());
    (void)waitForResponse(insp2, 1u, IdeMsgType::PongResp);

    // 3. Primary evaluates matrix -> both external clients automatically receive WorkspaceSnapResp broadcast
    {
        EvalRequest ereq;
        ereq.code = keel::String::from("A = [10, 20; 30, 40];");
        ASSERT_TRUE(primary.send(encode_eval_req(p_req, ereq).value()).is_ok());
        auto emsg = waitForResponse(primary, p_req++, IdeMsgType::EvalResp);
        ASSERT_TRUE(decode_eval_resp(emsg.reply.bytes()).value().ok);

        auto rx1 = insp1.recv_timeout(5000ULL);
        ASSERT_TRUE(rx1.is_ok());
        EXPECT_EQ(static_cast<IdeMsgType>(rx1.value().msg_type), IdeMsgType::WorkspaceSnapResp);
        auto ws1 = decode_workspace_snap(rx1.value().bytes());
        ASSERT_TRUE(ws1.is_ok());
        EXPECT_NE(findVar(ws1.value(), "A"), nullptr);

        auto rx2 = insp2.recv_timeout(5000ULL);
        ASSERT_TRUE(rx2.is_ok());
        EXPECT_EQ(static_cast<IdeMsgType>(rx2.value().msg_type), IdeMsgType::WorkspaceSnapResp);
        auto ws2 = decode_workspace_snap(rx2.value().bytes());
        ASSERT_TRUE(ws2.is_ok());
        EXPECT_NE(findVar(ws2.value(), "A"), nullptr);
    }

    // 4. Inspector #1 reads tile and mutates A(1,1) = 999 -> Primary & Inspector #2 receive broadcast
    {
        VarTileRequest treq;
        treq.root = InspectRoot::workspaceVar("A");
        ASSERT_TRUE(insp1.send(encode_var_tile_req(2u, treq).value()).is_ok());
        auto tmsg = waitForResponse(insp1, 2u, IdeMsgType::VarTileResp);
        auto tr = decode_var_tile_resp(tmsg.reply.bytes());
        ASSERT_TRUE(tr.is_ok());
        EXPECT_DOUBLE_EQ(readTileElem<keel::f64>(tr.value(), 0u, 0u), 10.0);

        MutateVarRequest mreq;
        mreq.kind = MutateKind::SetCellExpr;
        mreq.root = InspectRoot::workspaceVar("A");
        mreq.row = 0u;
        mreq.col = 0u;
        mreq.new_name = keel::String::from("999");
        ASSERT_TRUE(insp1.send(encode_mutate_var_req(3u, mreq).value()).is_ok());
        auto mmsg = waitForResponse(insp1, 3u, IdeMsgType::MutateVarResp);
        ASSERT_TRUE(decode_mutate_var_resp(mmsg.reply.bytes()).value().ok);

        // Primary receives broadcast snapshot with updated A
        auto prx = primary.recv_timeout(5000ULL);
        ASSERT_TRUE(prx.is_ok());
        EXPECT_EQ(static_cast<IdeMsgType>(prx.value().msg_type), IdeMsgType::WorkspaceSnapResp);
        auto pws = decode_workspace_snap(prx.value().bytes());
        ASSERT_TRUE(pws.is_ok());
        const auto* va_p = findVar(pws.value(), "A");
        ASSERT_NE(va_p, nullptr);
        EXPECT_DOUBLE_EQ(va_p->stats.max_val, 999.0);

        // Inspector #2 also receives broadcast snapshot with updated A
        auto rx2 = insp2.recv_timeout(5000ULL);
        ASSERT_TRUE(rx2.is_ok());
        EXPECT_EQ(static_cast<IdeMsgType>(rx2.value().msg_type), IdeMsgType::WorkspaceSnapResp);
        auto ws2 = decode_workspace_snap(rx2.value().bytes());
        ASSERT_TRUE(ws2.is_ok());
        const auto* va_2 = findVar(ws2.value(), "A");
        ASSERT_NE(va_2, nullptr);
        EXPECT_DOUBLE_EQ(va_2->stats.max_val, 999.0);
    }

    // 4b. SetCwdReq from Inspector #1 & `cd ..` EvalReq from Primary broadcast CwdResp(0u) to ALL clients
    {
        auto tmp_res = keel::fs_create_temp_dir("nk_iw_cwd_bcast_");
        ASSERT_TRUE(tmp_res.is_ok());
        const keel::String parent_dir = keel::path_normalize(tmp_res.value());
        const keel::String child_dir = keel::path_normalize(keel::path_join(parent_dir.as_ref(), "sub"));
        ASSERT_TRUE(keel::fs_create_dirs(child_dir.as_ref()).is_ok());

        // Capture original cwd
        ASSERT_TRUE(primary.send(keel::to_underlying(IdeMsgType::GetCwdReq), p_req).is_ok());
        auto orig_cwd_msg = waitForResponse(primary, p_req++, IdeMsgType::CwdResp);
        const keel::String orig_cwd = decode_cwd_resp(orig_cwd_msg.reply.bytes()).value().path.clone();

        auto waitForCwdBroadcast = [&](keel::ipc::IpcChannel& ch) -> keel::Optional<CwdResponse> {
            const keel::u64 deadline_ns = keel::monotonic_ns() + 5000ULL * 1000000ULL;
            for (;;) {
                const keel::u64 now = keel::monotonic_ns();
                if (now >= deadline_ns) return keel::kNullOpt;
                const keel::u64 rem_ms = keel::max<keel::u64>(1ULL, (deadline_ns - now) / 1000000ULL);
                auto rx = ch.recv_timeout(rem_ms);
                if (!rx.is_ok()) return keel::kNullOpt;
                if (static_cast<IdeMsgType>(rx.value().msg_type) == IdeMsgType::CwdResp && rx.value().request_id == 0u) {
                    auto cr = decode_cwd_resp(rx.value().bytes());
                    if (cr.is_ok()) return keel::move(cr.value());
                    return keel::kNullOpt;
                }
            }
        };

        // Inspector #1 sends SetCwdReq(child_dir) -> reply on insp1, broadcast CwdResp(0u) on primary & insp2
        ASSERT_TRUE(insp1.send(encode_set_cwd_req(10u, child_dir.as_ref()).value()).is_ok());
        auto set_msg = waitForResponse(insp1, 10u, IdeMsgType::CwdResp);
        auto set_resp = decode_cwd_resp(set_msg.reply.bytes());
        ASSERT_TRUE(set_resp.is_ok());
        EXPECT_TRUE(set_resp.value().ok);
        EXPECT_TRUE(keel::fs_same_file(set_resp.value().path.as_ref(), child_dir.as_ref()));

        auto p_bcast1 = waitForCwdBroadcast(primary);
        ASSERT_TRUE(p_bcast1.has_value());
        EXPECT_TRUE(p_bcast1->ok);
        EXPECT_TRUE(keel::fs_same_file(p_bcast1->path.as_ref(), child_dir.as_ref()));

        auto i2_bcast1 = waitForCwdBroadcast(insp2);
        ASSERT_TRUE(i2_bcast1.has_value());
        EXPECT_TRUE(i2_bcast1->ok);
        EXPECT_TRUE(keel::fs_same_file(i2_bcast1->path.as_ref(), child_dir.as_ref()));

        // Primary evaluates `cd ..` -> broadcast CwdResp(0u) on primary, insp1, and insp2 with parent_dir
        EvalRequest cd_req;
        cd_req.code = keel::String::from("cd ..");
        ASSERT_TRUE(primary.send(encode_eval_req(p_req, cd_req).value()).is_ok());
        auto cd_msg = waitForResponse(primary, p_req++, IdeMsgType::EvalResp);
        ASSERT_TRUE(decode_eval_resp(cd_msg.reply.bytes()).value().ok);
        ASSERT_TRUE(cd_msg.cwd.has_value());
        EXPECT_TRUE(keel::fs_same_file(cd_msg.cwd->path.as_ref(), parent_dir.as_ref()));

        auto i1_bcast2 = waitForCwdBroadcast(insp1);
        ASSERT_TRUE(i1_bcast2.has_value());
        EXPECT_TRUE(keel::fs_same_file(i1_bcast2->path.as_ref(), parent_dir.as_ref()));

        auto i2_bcast2 = waitForCwdBroadcast(insp2);
        ASSERT_TRUE(i2_bcast2.has_value());
        EXPECT_TRUE(keel::fs_same_file(i2_bcast2->path.as_ref(), parent_dir.as_ref()));

        // Restore original cwd and drain broadcasts before cleanup
        ASSERT_TRUE(primary.send(encode_set_cwd_req(p_req, orig_cwd.as_ref()).value()).is_ok());
        (void)waitForResponse(primary, p_req++, IdeMsgType::CwdResp);
        (void)waitForCwdBroadcast(insp1);
        (void)waitForCwdBroadcast(insp2);

        keel::discard(keel::fs_remove_all(parent_dir.as_ref()));
    }

    // 5. Secondary client sending ShutdownReq or disconnecting MUST NOT terminate the engine
    ASSERT_TRUE(insp1.send(keel::to_underlying(IdeMsgType::ShutdownReq), 4u).is_ok());
    (void)waitForResponse(insp1, 4u, IdeMsgType::PongResp);
    insp1.close();

    // Primary and Inspector #2 continue working normally
    ASSERT_TRUE(insp2.send(keel::to_underlying(IdeMsgType::GetWorkspaceReq), 2u).is_ok());
    auto ws_msg2 = waitForResponse(insp2, 2u, IdeMsgType::WorkspaceSnapResp);
    auto ws_dec2 = decode_workspace_snap(ws_msg2.reply.bytes());
    ASSERT_TRUE(ws_dec2.is_ok());
    EXPECT_NE(findVar(ws_dec2.value(), "A"), nullptr);

    // 6. Primary ShutdownReq cleanly stops the engine and closes remaining peers
    ASSERT_TRUE(primary.send(keel::to_underlying(IdeMsgType::ShutdownReq), p_req).is_ok());
    (void)waitForResponse(primary, p_req++, IdeMsgType::PongResp);
    thr.value().join();

    // Inspector #2 observes EOF promptly after engine shutdown
    auto eof_rx = insp2.recv_timeout(2000ULL);
    EXPECT_TRUE(eof_rx.is_err());
}

TEST(IdeSessionTest, FigureLodHitTestInteractAndExport)
{
    auto pair_res = keel::ipc::IpcChannel::create_pair({.magic = kIdeMagic});
    ASSERT_TRUE(pair_res.is_ok());
    keel::ipc::IpcChannel client = keel::move(pair_res.value().first);
    keel::ipc::IpcChannel server = keel::move(pair_res.value().second);

    IdeSession session(&numkit::test_support::installIdeTestModules);
    auto thr = keel::Thread::spawn([&]() {
        (void)session.runBlocking(server);
    }, "ide-fig-srv");
    ASSERT_TRUE(thr.is_ok());

    keel::u32 req_id = 1u;

    // 1. Plot a 5,000,000-point signal with two 1-sample needle spikes; verify FigureListResp push + M4 LOD spike preservation
    {
        EvalRequest ereq;
        ereq.code = keel::String::from(
            "N = 5000000; "
            "x_big = (1:N)'; "
            "y_big = sin(x_big * 0.0001); "
            "y_big(2500123) = 999.5; "
            "y_big(3100456) = -777.25; "
            "figure('Name', 'Signal Lab'); "
            "plot(x_big, y_big, 'DisplayName', 'ch1'); "
            "legend('show');"
        );
        ASSERT_TRUE(client.send(encode_eval_req(req_id, ereq).value()).is_ok());
        auto msg = waitForResponse(client, req_id++, IdeMsgType::EvalResp, 20000ULL);
        auto er = decode_eval_resp(msg.reply.bytes());
        ASSERT_TRUE(er.is_ok());
        ASSERT_TRUE(er.value().ok) << er.value().error_msg.c_str();
        ASSERT_TRUE(msg.figure_list.has_value());
        ASSERT_EQ(msg.figure_list->figures.size(), 1u);
        EXPECT_EQ(msg.figure_list->figures[0u].display_title, "Figure 1: Signal Lab");
    }

    keel::i32 fig_id = -1;
    keel::i32 ax_id = -1;
    keel::i32 series_id = -1;

    // 2. Query full overview (800 px wide) -> M4 decimated <= 8200 vertices, exact needle spikes preserved!
    {
        FigureViewRequest vreq;
        vreq.viewport_w_px = 1000u;
        vreq.viewport_h_px = 600u;
        ASSERT_TRUE(client.send(encode_figure_view_req(req_id, vreq).value()).is_ok());
        auto msg = waitForResponse(client, req_id++, IdeMsgType::FigureViewResp, 10000ULL);
        auto vr = decode_figure_view_resp(msg.reply.bytes());
        ASSERT_TRUE(vr.is_ok());
        ASSERT_TRUE(vr.value().ok) << vr.value().error_msg.c_str();
        fig_id = vr.value().fig_node_id;
        ASSERT_EQ(vr.value().axes.size(), 1u);
        const WireAxesData& ax = vr.value().axes[0u];
        ax_id = ax.node_id;
        EXPECT_TRUE(ax.legend_visible);
        ASSERT_EQ(ax.legend_entries.size(), 1u);
        EXPECT_EQ(ax.legend_entries[0u].label, "ch1");
        ASSERT_EQ(ax.series.size(), 1u);

        const WireSeriesData& s = ax.series[0u];
        series_id = s.node_id;
        EXPECT_EQ(s.raw_point_count, 5000000u);
        EXPECT_TRUE(s.decimated);
        EXPECT_LE(s.x.size(), 8500u);
        EXPECT_GT(s.x.size(), 1000u);

        keel::f64 y_min = 1e30;
        keel::f64 y_max = -1e30;
        for (keel::usize i = 0u; i < s.y.size(); ++i) {
            if (keel::is_finite(s.y[i])) {
                y_min = keel::min(y_min, s.y[i]);
                y_max = keel::max(y_max, s.y[i]);
            }
        }
        EXPECT_DOUBLE_EQ(y_max, 999.5);
        EXPECT_DOUBLE_EQ(y_min, -777.25);
    }

    // 3. Query zoomed-in window [2500100, 2500150] -> binary search returns exact undecimated slice!
    {
        FigureViewRequest vreq;
        vreq.fig_node_id = fig_id;
        WireAxesViewOverride ov;
        ov.axes_node_id = ax_id;
        ov.plot_width_px = 800u;
        ov.plot_height_px = 500u;
        ov.has_xlim = true;
        ov.x_lo = 2500100.0;
        ov.x_hi = 2500150.0;
        vreq.overrides.push_back(ov);

        ASSERT_TRUE(client.send(encode_figure_view_req(req_id, vreq).value()).is_ok());
        auto msg = waitForResponse(client, req_id++, IdeMsgType::FigureViewResp);
        auto vr = decode_figure_view_resp(msg.reply.bytes());
        ASSERT_TRUE(vr.is_ok());
        const WireSeriesData& s = vr.value().axes[0u].series[0u];
        EXPECT_TRUE(s.decimated);
        ASSERT_GE(s.x.size(), 50u);
        EXPECT_LE(s.x.size(), 160u);
        EXPECT_LE(s.x.front(), 2500080.0);
        EXPECT_GE(s.x.back(), 2500170.0);
    }

    // 4. Exact Hit-Test on 5,000,000-point curve finds sample #2500122 (MATLAB 1-based 2500123)
    {
        FigureHitTestRequest hreq;
        hreq.fig_node_id = fig_id;
        hreq.axes_node_id = ax_id;
        hreq.query_x = 2500123.2;
        hreq.query_y = 995.0;
        hreq.x_lo = 1.0;
        hreq.x_hi = 5000000.0;
        hreq.y_lo = -800.0;
        hreq.y_hi = 1000.0;
        ASSERT_TRUE(client.send(encode_figure_hit_test_req(req_id, hreq).value()).is_ok());
        auto msg = waitForResponse(client, req_id++, IdeMsgType::FigureHitTestResp);
        auto hr = decode_figure_hit_test_resp(msg.reply.bytes());
        ASSERT_TRUE(hr.is_ok());
        EXPECT_TRUE(hr.value().found);
        EXPECT_EQ(hr.value().point_index, 2500122u);
        EXPECT_DOUBLE_EQ(hr.value().exact_x, 2500123.0);
        EXPECT_DOUBLE_EQ(hr.value().exact_y, 999.5);
    }

    // 5. Interactive SetLimits, ToggleSeriesVisible, ResetView, and Export (SVG + PNG)
    {
        FigureInteractRequest ireq;
        ireq.kind = FigureInteractKind::SetLimits;
        ireq.fig_node_id = fig_id;
        ireq.axes_node_id = ax_id;
        ireq.has_xlim = true;
        ireq.x_lo = 100.0;
        ireq.x_hi = 500.0;
        ASSERT_TRUE(client.send(encode_figure_interact_req(req_id, ireq).value()).is_ok());
        auto imsg = waitForResponse(client, req_id++, IdeMsgType::FigureInteractResp);
        ASSERT_TRUE(decode_figure_interact_resp(imsg.reply.bytes()).value().ok);

        FigureInteractRequest treq;
        treq.kind = FigureInteractKind::ToggleSeriesVisible;
        treq.fig_node_id = fig_id;
        treq.axes_node_id = ax_id;
        treq.target_node_id = series_id;
        ASSERT_TRUE(client.send(encode_figure_interact_req(req_id, treq).value()).is_ok());
        (void)waitForResponse(client, req_id++, IdeMsgType::FigureInteractResp);

        // Toggle back visible and reset view
        ASSERT_TRUE(client.send(encode_figure_interact_req(req_id, treq).value()).is_ok());
        (void)waitForResponse(client, req_id++, IdeMsgType::FigureInteractResp);

        FigureInteractRequest rreq;
        rreq.kind = FigureInteractKind::ResetView;
        rreq.fig_node_id = fig_id;
        rreq.axes_node_id = ax_id;
        ASSERT_TRUE(client.send(encode_figure_interact_req(req_id, rreq).value()).is_ok());
        (void)waitForResponse(client, req_id++, IdeMsgType::FigureInteractResp);

        // Plot a crisp small curve and export to PNG and SVG bytes
        EvalRequest ereq2;
        ereq2.code = keel::String::from("figure(2); plot(1:20, (1:20).^2); title('Quad');");
        ASSERT_TRUE(client.send(encode_eval_req(req_id, ereq2).value()).is_ok());
        auto em2 = waitForResponse(client, req_id++, IdeMsgType::EvalResp);
        ASSERT_TRUE(em2.figure_list.has_value());
        ASSERT_EQ(em2.figure_list->figures.size(), 2u);
        const keel::i32 fig2_id = em2.figure_list->current_figure_id;

        FigureExportRequest xsvg;
        xsvg.fig_node_id = fig2_id;
        xsvg.format = FigureExportFormat::Svg;
        xsvg.width_px = 640u;
        xsvg.height_px = 480u;
        xsvg.return_bytes = true;
        ASSERT_TRUE(client.send(encode_figure_export_req(req_id, xsvg).value()).is_ok());
        auto smsg = waitForResponse(client, req_id++, IdeMsgType::FigureExportResp);
        auto sr = decode_figure_export_resp(smsg.reply.bytes());
        ASSERT_TRUE(sr.is_ok());
        EXPECT_TRUE(sr.value().ok);
        EXPECT_GT(sr.value().bytes.size(), 100u);

        FigureExportRequest xpng;
        xpng.fig_node_id = fig2_id;
        xpng.format = FigureExportFormat::Png;
        xpng.width_px = 320u;
        xpng.height_px = 240u;
        xpng.return_bytes = true;
        ASSERT_TRUE(client.send(encode_figure_export_req(req_id, xpng).value()).is_ok());
        auto pmsg = waitForResponse(client, req_id++, IdeMsgType::FigureExportResp);
        auto pr = decode_figure_export_resp(pmsg.reply.bytes());
        ASSERT_TRUE(pr.is_ok());
        ASSERT_TRUE(pr.value().ok);
        ASSERT_GT(pr.value().bytes.size(), 8u);
        EXPECT_EQ(pr.value().bytes[0u], 0x89u);
        EXPECT_EQ(pr.value().bytes[1u], 'P');
        EXPECT_EQ(pr.value().bytes[2u], 'N');
        EXPECT_EQ(pr.value().bytes[3u], 'G');
    }

    ASSERT_TRUE(client.send(keel::to_underlying(IdeMsgType::ShutdownReq), req_id).is_ok());
    (void)waitForResponse(client, req_id++, IdeMsgType::PongResp);
    thr.value().join();
}

TEST(IdeSessionTest, EvalErrorPropagatesCrossFileStackTrace)
{
    auto tmp_res = keel::fs_create_temp_dir("nk_ide_err_stack_");
    ASSERT_TRUE(tmp_res.is_ok());
    const keel::String tmp_dir = tmp_res.value().clone();
    const keel::String callee_path = keel::path_join(tmp_dir.as_ref(), "ide_callee_err.m");
    const keel::String caller_path = keel::path_join(tmp_dir.as_ref(), "ide_caller_script.m");

    const char* callee_src =
        "function z = ide_callee_err(a)\n"
        "t = a * 2;\n"
        "z = ide_nonexistent_builtin_xyz(t);\n"
        "end\n";
    const char* caller_src =
        "x = 5;\n"
        "y = x + 1;\n"
        "w = ide_callee_err(y);\n";

    ASSERT_TRUE(keel::fs_write_text(callee_path.as_ref(), callee_src).is_ok());
    ASSERT_TRUE(keel::fs_write_text(caller_path.as_ref(), caller_src).is_ok());

    keel::ipc::ChannelOptions opts{};
    opts.magic = kIdeMagic;
    auto pair = keel::ipc::IpcChannel::create_pair(opts);
    ASSERT_TRUE(pair.is_ok());
    keel::ipc::IpcChannel client = keel::move(pair.value().first);
    keel::ipc::IpcChannel server_ch = keel::move(pair.value().second);

    IdeSession session(&numkit::test_support::installIdeTestModules);
    auto thr = keel::Thread::spawn([&]() { (void)session.runBlocking(server_ch); });
    ASSERT_TRUE(thr.is_ok());

    keel::u32 req_id = 1u;
    EvalRequest ereq;
    ereq.code = keel::String::from(caller_src);
    ereq.script_dir = tmp_dir.clone();
    ereq.script_file = caller_path.clone();
    ASSERT_TRUE(client.send(encode_eval_req(req_id, ereq).value()).is_ok());
    auto em = waitForResponse(client, req_id++, IdeMsgType::EvalResp);
    auto er = decode_eval_resp(em.reply.bytes());
    ASSERT_TRUE(er.is_ok());
    const EvalResponse& resp = er.value();
    EXPECT_FALSE(resp.ok);
    EXPECT_EQ(resp.error_id, "numkit:UndefinedFunction");
    EXPECT_EQ(resp.error_line, 3);
    EXPECT_EQ(keel::path_normalize(resp.error_file.as_ref()), keel::path_normalize(callee_path.as_ref()));
    ASSERT_GE(resp.error_stack.size(), 2u);
    EXPECT_EQ(resp.error_stack[0u].function_name, "ide_callee_err");
    EXPECT_EQ(resp.error_stack[0u].line, 3u);
    EXPECT_EQ(keel::path_normalize(resp.error_stack[0u].file.as_ref()), keel::path_normalize(callee_path.as_ref()));
    EXPECT_EQ(resp.error_stack[1u].function_name, "<script>");
    EXPECT_EQ(resp.error_stack[1u].line, 3u);
    EXPECT_EQ(keel::path_normalize(resp.error_stack[1u].file.as_ref()), keel::path_normalize(caller_path.as_ref()));

    ASSERT_TRUE(client.send(keel::to_underlying(IdeMsgType::ShutdownReq), req_id).is_ok());
    (void)waitForResponse(client, req_id++, IdeMsgType::PongResp);
    thr.value().join();
    (void)keel::fs_remove_all(tmp_dir.as_ref());
}

TEST(IdeSessionTest, ComplexAndSparseDisplayClassNames)
{
    keel::ipc::ChannelOptions opts{};
    opts.magic = kIdeMagic;
    auto pair = keel::ipc::IpcChannel::create_pair(opts);
    ASSERT_TRUE(pair.is_ok());

    keel::ipc::IpcChannel client = keel::move(pair.value().first);
    keel::ipc::IpcChannel server = keel::move(pair.value().second);

    IdeSession session(&numkit::test_support::installIdeTestModules);
    auto thr = keel::Thread::spawn([&]() {
        (void)session.runBlocking(server);
    }, "ide-class-names");
    ASSERT_TRUE(thr.is_ok());

    keel::u32 req_id = 1u;
    EvalRequest ereq;
    ereq.code = keel::String::from(
        "cd = 3 - 4i;\n"
        "cs = single(1 + 2i);\n"
        "sd = sparse([1, 2], [1, 2], [10, 20], 4, 4);\n"
        "sc = sparse([1, 2], [1, 2], [3 + 4i, -5i], 4, 4);\n"
        "sl = sparse(eye(3) > 0);\n"
        "st = struct('cplx', 2 - 5i, 'sp', sd);\n"
        "lang_cd = class(cd);\n"
        "lang_cs = class(cs);\n"
    );
    ASSERT_TRUE(client.send(encode_eval_req(req_id, ereq).value()).is_ok());
    auto msg = waitForResponse(client, req_id++, IdeMsgType::EvalResp);
    auto er = decode_eval_resp(msg.reply.bytes());
    ASSERT_TRUE(er.is_ok());
    EXPECT_TRUE(er.value().ok);
    ASSERT_TRUE(msg.workspace.has_value());

    const auto* v_cd = findVar(*msg.workspace, "cd");
    const auto* v_cs = findVar(*msg.workspace, "cs");
    const auto* v_sd = findVar(*msg.workspace, "sd");
    const auto* v_sc = findVar(*msg.workspace, "sc");
    const auto* v_sl = findVar(*msg.workspace, "sl");
    const auto* v_lang_cd = findVar(*msg.workspace, "lang_cd");
    const auto* v_lang_cs = findVar(*msg.workspace, "lang_cs");
    ASSERT_NE(v_cd, nullptr);
    ASSERT_NE(v_cs, nullptr);
    ASSERT_NE(v_sd, nullptr);
    ASSERT_NE(v_sc, nullptr);
    ASSERT_NE(v_sl, nullptr);
    ASSERT_NE(v_lang_cd, nullptr);
    ASSERT_NE(v_lang_cs, nullptr);

    EXPECT_EQ(v_cd->class_name, "complex double");
    EXPECT_EQ(v_cs->class_name, "complex single");
    EXPECT_EQ(v_sd->class_name, "sparse double");
    EXPECT_EQ(v_sc->class_name, "sparse complex double");
    EXPECT_EQ(v_sl->class_name, "sparse logical");
    EXPECT_EQ(v_sd->preview, "[4x4 sparse double] (2 nnz)");
    EXPECT_EQ(v_sc->preview, "[4x4 sparse complex double] (2 nnz)");
    EXPECT_EQ(v_sl->preview, "[3x3 sparse logical] (3 nnz)");
    // MATLAB language class() semantics must stay untouched!
    EXPECT_EQ(v_lang_cd->preview, "'double'");
    EXPECT_EQ(v_lang_cs->preview, "'single'");

    // VarTileResponse must carry matching formatted class_name
    VarTileRequest treq;
    treq.root = InspectRoot::workspaceVar("cd");
    treq.rows = 1u;
    treq.cols = 1u;
    ASSERT_TRUE(client.send(encode_var_tile_req(req_id, treq).value()).is_ok());
    auto tmsg = waitForResponse(client, req_id++, IdeMsgType::VarTileResp);
    auto tr = decode_var_tile_resp(tmsg.reply.bytes());
    ASSERT_TRUE(tr.is_ok());
    EXPECT_EQ(tr.value().class_name, "complex double");

    // InspectPath children for struct fields must carry formatted class_name
    InspectPathRequest ireq;
    ireq.root = InspectRoot::workspaceVar("st");
    ASSERT_TRUE(client.send(encode_inspect_path_req(req_id, ireq).value()).is_ok());
    auto imsg = waitForResponse(client, req_id++, IdeMsgType::InspectPathResp);
    auto ir = decode_inspect_path_resp(imsg.reply.bytes());
    ASSERT_TRUE(ir.is_ok());
    ASSERT_EQ(ir.value().children.size(), 2u);
    EXPECT_EQ(ir.value().children[0u].class_name, "complex double");
    EXPECT_EQ(ir.value().children[1u].class_name, "sparse double");

    ASSERT_TRUE(client.send(keel::to_underlying(IdeMsgType::ShutdownReq), req_id).is_ok());
    (void)waitForResponse(client, req_id++, IdeMsgType::PongResp);
    thr.value().join();
}

TEST(IdeSessionTest, ClcEmitsClearScreenInEvalAndDebug)
{
    keel::ipc::ChannelOptions opts{};
    opts.magic = kIdeMagic;
    auto pair = keel::ipc::IpcChannel::create_pair(opts);
    ASSERT_TRUE(pair.is_ok());

    keel::ipc::IpcChannel client = keel::move(pair.value().first);
    keel::ipc::IpcChannel server = keel::move(pair.value().second);

    IdeSession session(&numkit::test_support::installIdeTestModules);
    auto thr = keel::Thread::spawn([&]() {
        (void)session.runBlocking(server);
    }, "ide-clc-test");
    ASSERT_TRUE(thr.is_ok());

    keel::u32 req_id = 1u;

    // 1. Standalone `clc` emits a clear_screen StdoutChunkEvt
    {
        const keel::u32 id = req_id++;
        EvalRequest ereq;
        ereq.code = keel::String::from("clc");
        ASSERT_TRUE(client.send(encode_eval_req(id, ereq).value()).is_ok());
        auto msg = waitForResponse(client, id, IdeMsgType::EvalResp);
        auto er = decode_eval_resp(msg.reply.bytes());
        ASSERT_TRUE(er.is_ok());
        EXPECT_TRUE(er.value().ok);
        ASSERT_EQ(msg.stdouts.size(), 1u);
        EXPECT_TRUE(msg.stdouts[0u].clear_screen);
        EXPECT_TRUE(msg.stdouts[0u].text.empty());
        EXPECT_EQ(msg.stdouts[0u].eval_request_id, id);
    }

    // 2. Chronological stream order: `disp('old'); clc; disp('new')`
    {
        const keel::u32 id = req_id++;
        EvalRequest ereq;
        ereq.code = keel::String::from("disp('old'); clc; disp('new');");
        ASSERT_TRUE(client.send(encode_eval_req(id, ereq).value()).is_ok());
        auto msg = waitForResponse(client, id, IdeMsgType::EvalResp);
        auto er = decode_eval_resp(msg.reply.bytes());
        ASSERT_TRUE(er.is_ok());
        EXPECT_TRUE(er.value().ok);

        keel::usize old_idx = keel::kInvalidIndex;
        keel::usize clr_idx = keel::kInvalidIndex;
        keel::usize new_idx = keel::kInvalidIndex;
        for (keel::usize i = 0u; i < msg.stdouts.size(); ++i) {
            if (msg.stdouts[i].clear_screen) {
                clr_idx = i;
            } else if (msg.stdouts[i].text.as_ref().find("old") != keel::kInvalidIndex) {
                old_idx = i;
            } else if (msg.stdouts[i].text.as_ref().find("new") != keel::kInvalidIndex) {
                new_idx = i;
            }
        }
        ASSERT_NE(old_idx, keel::kInvalidIndex);
        ASSERT_NE(clr_idx, keel::kInvalidIndex);
        ASSERT_NE(new_idx, keel::kInvalidIndex);
        EXPECT_LT(old_idx, clr_idx);
        EXPECT_LT(clr_idx, new_idx);
    }

    // 3. `home` alias also clears screen
    {
        const keel::u32 id = req_id++;
        EvalRequest ereq;
        ereq.code = keel::String::from("home");
        ASSERT_TRUE(client.send(encode_eval_req(id, ereq).value()).is_ok());
        auto msg = waitForResponse(client, id, IdeMsgType::EvalResp);
        auto er = decode_eval_resp(msg.reply.bytes());
        ASSERT_TRUE(er.is_ok());
        EXPECT_TRUE(er.value().ok);
        ASSERT_EQ(msg.stdouts.size(), 1u);
        EXPECT_TRUE(msg.stdouts[0u].clear_screen);
    }

    // 4. Silent `clc` emits nothing
    {
        const keel::u32 id = req_id++;
        EvalRequest ereq;
        ereq.code = keel::String::from("clc");
        ereq.silent = true;
        ASSERT_TRUE(client.send(encode_eval_req(id, ereq).value()).is_ok());
        auto msg = waitForResponse(client, id, IdeMsgType::EvalResp);
        auto er = decode_eval_resp(msg.reply.bytes());
        ASSERT_TRUE(er.is_ok());
        EXPECT_TRUE(er.value().ok);
        EXPECT_TRUE(msg.stdouts.empty());
    }

    // 4b. `evalc('disp(1); clc; disp(2);')` MUST NOT emit clear_screen or leak stdout
    {
        const keel::u32 id = req_id++;
        EvalRequest ereq;
        ereq.code = keel::String::from("evalc_cap = evalc('disp(11); clc; disp(22);');");
        ASSERT_TRUE(client.send(encode_eval_req(id, ereq).value()).is_ok());
        auto msg = waitForResponse(client, id, IdeMsgType::EvalResp);
        auto er = decode_eval_resp(msg.reply.bytes());
        ASSERT_TRUE(er.is_ok());
        EXPECT_TRUE(er.value().ok);
        EXPECT_TRUE(msg.stdouts.empty());
        ASSERT_TRUE(msg.workspace.has_value());
        const auto* cap = findVar(*msg.workspace, "evalc_cap");
        ASSERT_NE(cap, nullptr);
        EXPECT_NE(cap->preview.as_ref().find("11"), keel::kInvalidIndex);
        EXPECT_NE(cap->preview.as_ref().find("22"), keel::kInvalidIndex);
    }

    // 5. DebugSession: script `clc` before breakpoint, paused `K>>` `clc`, and suppressed watch `clc`
    {
        const char* dbg_script =
            "disp('before_dbg_clc');\n"
            "clc;\n"
            "disp('after_dbg_clc');\n"
            "x_dbg = 42;\n"
            "y_dbg = x_dbg + 1;\n";

        DebugStartRequest dreq;
        dreq.code = keel::String::from(dbg_script);
        dreq.breakpoints.push_back(4u);
        dreq.watches.push_back(keel::String::from("clc"));
        ASSERT_TRUE(client.send(encode_debug_start_req(req_id, dreq).value()).is_ok());
        auto msg = waitForResponse(client, req_id++, IdeMsgType::DebugStateResp);
        auto dr = decode_debug_state_resp(msg.reply.bytes());
        ASSERT_TRUE(dr.is_ok());
        EXPECT_TRUE(dr.value().paused);
        EXPECT_EQ(dr.value().line, 4u);

        // Live DebugSession streaming matches EvalReq: "before_dbg_clc" -> clear_screen -> "after_dbg_clc"
        keel::usize before_idx = keel::kInvalidIndex;
        keel::usize clr_idx = keel::kInvalidIndex;
        keel::usize after_idx = keel::kInvalidIndex;
        for (keel::usize i = 0u; i < msg.stdouts.size(); ++i) {
            if (msg.stdouts[i].text.as_ref().find("before_dbg_clc") != keel::kInvalidIndex) {
                before_idx = i;
            }
            if (msg.stdouts[i].clear_screen) {
                clr_idx = i;
            }
            if (msg.stdouts[i].text.as_ref().find("after_dbg_clc") != keel::kInvalidIndex) {
                after_idx = i;
            }
        }
        ASSERT_NE(before_idx, keel::kInvalidIndex);
        ASSERT_NE(clr_idx, keel::kInvalidIndex);
        ASSERT_NE(after_idx, keel::kInvalidIndex);
        EXPECT_LT(before_idx, clr_idx);
        EXPECT_LT(clr_idx, after_idx);

        // Paused K>> `disp('drop_k'); clc; disp('keep_k')` emits clear_screen then "keep_k"
        {
            const keel::u32 eid = req_id++;
            EvalRequest kreq;
            kreq.code = keel::String::from("disp('drop_k'); clc; disp('keep_k');");
            ASSERT_TRUE(client.send(encode_eval_req(eid, kreq).value()).is_ok());
            auto emsg = waitForResponse(client, eid, IdeMsgType::EvalResp);
            auto er = decode_eval_resp(emsg.reply.bytes());
            ASSERT_TRUE(er.is_ok());
            EXPECT_TRUE(er.value().ok);

            keel::usize k_clr = keel::kInvalidIndex;
            keel::usize k_keep = keel::kInvalidIndex;
            for (keel::usize i = 0u; i < emsg.stdouts.size(); ++i) {
                if (emsg.stdouts[i].clear_screen) k_clr = i;
                EXPECT_EQ(emsg.stdouts[i].text.as_ref().find("drop_k"), keel::kInvalidIndex);
                if (emsg.stdouts[i].text.as_ref().find("keep_k") != keel::kInvalidIndex) k_keep = i;
            }
            ASSERT_NE(k_clr, keel::kInvalidIndex);
            ASSERT_NE(k_keep, keel::kInvalidIndex);
            EXPECT_LT(k_clr, k_keep);
        }

        // StepOver line 4 -> line 5 with watch `"clc"` still active: MUST NOT emit clear_screen!
        {
            DebugStepRequest sreq;
            sreq.action = WireDebugAction::StepOver;
            sreq.watches.push_back(keel::String::from("clc"));
            ASSERT_TRUE(client.send(encode_debug_step_req(req_id, sreq).value()).is_ok());
            auto smsg = waitForResponse(client, req_id++, IdeMsgType::DebugStateResp);
            auto sdr = decode_debug_state_resp(smsg.reply.bytes());
            ASSERT_TRUE(sdr.is_ok());
            EXPECT_TRUE(sdr.value().paused);
            EXPECT_EQ(sdr.value().line, 5u);
            for (keel::usize i = 0u; i < smsg.stdouts.size(); ++i) {
                EXPECT_FALSE(smsg.stdouts[i].clear_screen);
            }
        }

        // Continue to completion
        {
            DebugStepRequest sreq;
            sreq.action = WireDebugAction::Continue;
            ASSERT_TRUE(client.send(encode_debug_step_req(req_id, sreq).value()).is_ok());
            auto cmsg = waitForResponse(client, req_id++, IdeMsgType::DebugStateResp);
            auto cdr = decode_debug_state_resp(cmsg.reply.bytes());
            ASSERT_TRUE(cdr.is_ok());
            EXPECT_FALSE(cdr.value().paused);
        }
    }

    ASSERT_TRUE(client.send(keel::to_underlying(IdeMsgType::ShutdownReq), req_id).is_ok());
    (void)waitForResponse(client, req_id++, IdeMsgType::PongResp);
    thr.value().join();
}

TEST(IdeSessionTest, RunFunctionAndClassdefFilesAndMinrhsError)
{
    keel::ipc::ChannelOptions opts{};
    opts.magic = kIdeMagic;
    auto pair = keel::ipc::IpcChannel::create_pair(opts);
    ASSERT_TRUE(pair.is_ok());

    keel::ipc::IpcChannel client = keel::move(pair.value().first);
    keel::ipc::IpcChannel server = keel::move(pair.value().second);

    IdeSession session(&numkit::test_support::installIdeTestModules);
    auto thr = keel::Thread::spawn([&]() {
        (void)session.runBlocking(server);
    }, "ide-fn-run-test");
    ASSERT_TRUE(thr.is_ok());

    keel::u32 req_id = 1u;

    // 1. Running a function file with required args (incl. leading `%{...%}` block comment and
    //    builtin-shadowing param name `sum`) invokes it with 0 args and fails with `numkit:minrhs`!
    {
        const keel::u32 id = req_id++;
        EvalRequest ereq;
        ereq.script_file = keel::String::from("sim_probe.m");
        ereq.code = keel::String::from(
            "%{\n"
            "  Block comment header\n"
            "%}\n"
            "function out = sim_probe(pa, sum, fmc_cfg)\n"
            "  x = 1;\n"
            "  out = sum + fmc_cfg;\n"
            "end\n"
        );
        ASSERT_TRUE(client.send(encode_eval_req(id, ereq).value()).is_ok());
        auto msg = waitForResponse(client, id, IdeMsgType::EvalResp);
        auto er = decode_eval_resp(msg.reply.bytes());
        ASSERT_TRUE(er.is_ok());
        EXPECT_FALSE(er.value().ok);
        EXPECT_EQ(er.value().error_id, "numkit:minrhs");
        EXPECT_EQ(er.value().error_msg, "Not enough input arguments.");
        EXPECT_EQ(er.value().error_line, 6);
    }

    // 2. Omitted reserved-name param (`i`) and nested-closure-captured param also throw `numkit:minrhs`
    {
        const keel::u32 id = req_id++;
        EvalRequest ereq;
        ereq.script_file = keel::String::from("res_param_probe.m");
        ereq.code = keel::String::from(
            "function y = res_param_probe(i)\n"
            "  y = i + 1;\n"
            "end\n"
        );
        ASSERT_TRUE(client.send(encode_eval_req(id, ereq).value()).is_ok());
        auto msg = waitForResponse(client, id, IdeMsgType::EvalResp);
        auto er = decode_eval_resp(msg.reply.bytes());
        ASSERT_TRUE(er.is_ok());
        EXPECT_FALSE(er.value().ok);
        EXPECT_EQ(er.value().error_id, "numkit:minrhs");
        EXPECT_EQ(er.value().error_msg, "Not enough input arguments.");
    }
    {
        const keel::u32 id = req_id++;
        EvalRequest ereq;
        ereq.script_file = keel::String::from("uv_param_probe.m");
        ereq.code = keel::String::from(
            "function y = uv_param_probe(x)\n"
            "  y = inner();\n"
            "  function r = inner()\n"
            "    r = x + 1;\n"
            "  end\n"
            "end\n"
        );
        ASSERT_TRUE(client.send(encode_eval_req(id, ereq).value()).is_ok());
        auto msg = waitForResponse(client, id, IdeMsgType::EvalResp);
        auto er = decode_eval_resp(msg.reply.bytes());
        ASSERT_TRUE(er.is_ok());
        EXPECT_FALSE(er.value().ok);
        EXPECT_EQ(er.value().error_id, "numkit:minrhs");
        EXPECT_EQ(er.value().error_msg, "Not enough input arguments.");
    }

    // 2b. Nested function parameter shadowing outer local MUST throw `numkit:minrhs` (not steal outer var!)
    {
        const keel::u32 id = req_id++;
        EvalRequest ereq;
        ereq.script_file = keel::String::from("nested_shadow_probe.m");
        ereq.code = keel::String::from(
            "function y = nested_shadow_probe()\n"
            "  a = 99;\n"
            "  y = inner();\n"
            "  function r = inner(a)\n"
            "    r = a + 1;\n"
            "  end\n"
            "end\n"
        );
        ASSERT_TRUE(client.send(encode_eval_req(id, ereq).value()).is_ok());
        auto msg = waitForResponse(client, id, IdeMsgType::EvalResp);
        auto er = decode_eval_resp(msg.reply.bytes());
        ASSERT_TRUE(er.is_ok());
        EXPECT_FALSE(er.value().ok);
        EXPECT_EQ(er.value().error_id, "numkit:minrhs");
        EXPECT_EQ(er.value().error_msg, "Not enough input arguments.");
    }

    // 2c. 0-output function with `...` continuation + trailing text comment executes cleanly
    {
        const keel::u32 id = req_id++;
        EvalRequest ereq;
        ereq.script_file = keel::String::from("zero_out_probe.m");
        ereq.code = keel::String::from(
            "function ... no return value\n"
            "  zero_out_probe()\n"
            "  disp('zero_out_executed');\n"
            "end\n"
        );
        ASSERT_TRUE(client.send(encode_eval_req(id, ereq).value()).is_ok());
        auto msg = waitForResponse(client, id, IdeMsgType::EvalResp);
        auto er = decode_eval_resp(msg.reply.bytes());
        ASSERT_TRUE(er.is_ok());
        EXPECT_TRUE(er.value().ok) << er.value().error_msg.c_str();
        bool saw_out = false;
        for (keel::usize i = 0u; i < msg.stdouts.size(); ++i) {
            if (msg.stdouts[i].text.as_ref().find("zero_out_executed") != keel::kInvalidIndex) {
                saw_out = true;
            }
        }
        EXPECT_TRUE(saw_out);
    }

    // 3. Running a 0-arg / default-arg function file executes it and displays/sets `ans`
    {
        const keel::u32 id = req_id++;
        EvalRequest ereq;
        ereq.script_file = keel::String::from("default_arg_probe.m");
        ereq.code = keel::String::from(
            "function y = default_arg_probe(x)\n"
            "  if nargin < 1\n"
            "    x = 7;\n"
            "  end\n"
            "  y = x * 6;\n"
            "end\n"
        );
        ASSERT_TRUE(client.send(encode_eval_req(id, ereq).value()).is_ok());
        auto msg = waitForResponse(client, id, IdeMsgType::EvalResp);
        auto er = decode_eval_resp(msg.reply.bytes());
        ASSERT_TRUE(er.is_ok());
        EXPECT_TRUE(er.value().ok) << er.value().error_msg.c_str();
        ASSERT_TRUE(msg.workspace.has_value());
        const auto* ans = findVar(*msg.workspace, "ans");
        ASSERT_NE(ans, nullptr);
        EXPECT_EQ(ans->preview, "42");
    }

    // 4. Running a classdef file invokes its 0-arg constructor and assigns `ans`
    {
        const keel::u32 id = req_id++;
        EvalRequest ereq;
        ereq.script_file = keel::String::from("CtorProbeClass.m");
        ereq.code = keel::String::from(
            "classdef (Sealed) CtorProbeClass\n"
            "  properties\n"
            "    v = 99;\n"
            "  end\n"
            "end\n"
        );
        ASSERT_TRUE(client.send(encode_eval_req(id, ereq).value()).is_ok());
        auto msg = waitForResponse(client, id, IdeMsgType::EvalResp);
        auto er = decode_eval_resp(msg.reply.bytes());
        ASSERT_TRUE(er.is_ok());
        EXPECT_TRUE(er.value().ok) << er.value().error_msg.c_str();
        ASSERT_TRUE(msg.workspace.has_value());
        const auto* ans = findVar(*msg.workspace, "ans");
        ASSERT_NE(ans, nullptr);
        EXPECT_EQ(ans->class_name, "CtorProbeClass");
    }

    // 5. Script with local function at the bottom still executes as a script
    {
        const keel::u32 id = req_id++;
        EvalRequest ereq;
        ereq.script_file = keel::String::from("script_with_local.m");
        ereq.code = keel::String::from(
            "s_local_ok = helper_add(3, 4);\n"
            "function r = helper_add(a, b)\n"
            "  r = a + b;\n"
            "end\n"
        );
        ASSERT_TRUE(client.send(encode_eval_req(id, ereq).value()).is_ok());
        auto msg = waitForResponse(client, id, IdeMsgType::EvalResp);
        auto er = decode_eval_resp(msg.reply.bytes());
        ASSERT_TRUE(er.is_ok());
        EXPECT_TRUE(er.value().ok) << er.value().error_msg.c_str();
        ASSERT_TRUE(msg.workspace.has_value());
        const auto* sv = findVar(*msg.workspace, "s_local_ok");
        ASSERT_NE(sv, nullptr);
        EXPECT_EQ(sv->preview, "7");
    }

    // 6. DebugStart on a function file enters the function and hits a breakpoint inside it!
    {
        DebugStartRequest dreq;
        dreq.script_file = keel::String::from("dbg_fn_probe.m");
        dreq.code = keel::String::from(
            "function out = dbg_fn_probe()\n"
            "  a_in_fn = 10;\n"
            "  out = a_in_fn + 5;\n"
            "end\n"
        );
        dreq.breakpoints.push_back(3u);
        ASSERT_TRUE(client.send(encode_debug_start_req(req_id, dreq).value()).is_ok());
        auto msg = waitForResponse(client, req_id++, IdeMsgType::DebugStateResp);
        auto dr = decode_debug_state_resp(msg.reply.bytes());
        ASSERT_TRUE(dr.is_ok());
        EXPECT_TRUE(dr.value().paused);
        EXPECT_EQ(dr.value().line, 3u);
        EXPECT_EQ(dr.value().function_name, "dbg_fn_probe");
        ASSERT_TRUE(msg.workspace.has_value());
        const auto* av = findVar(*msg.workspace, "a_in_fn");
        ASSERT_NE(av, nullptr);
        EXPECT_EQ(av->preview, "10");

        DebugStepRequest cont;
        cont.action = WireDebugAction::Continue;
        ASSERT_TRUE(client.send(encode_debug_step_req(req_id, cont).value()).is_ok());
        auto cmsg = waitForResponse(client, req_id++, IdeMsgType::DebugStateResp);
        auto cdr = decode_debug_state_resp(cmsg.reply.bytes());
        ASSERT_TRUE(cdr.is_ok());
        EXPECT_FALSE(cdr.value().paused);
    }

    ASSERT_TRUE(client.send(keel::to_underlying(IdeMsgType::ShutdownReq), req_id).is_ok());
    (void)waitForResponse(client, req_id++, IdeMsgType::PongResp);
    thr.value().join();
}

TEST(IdeSessionTest, ResolveSymbolDefinitionAndNonBlockingLookup)
{
    auto tmp_res = keel::fs_create_temp_dir("nk_def_test_");
    ASSERT_TRUE(tmp_res.is_ok());
    const keel::String root = keel::path_normalize(tmp_res.value().as_ref());
    const keel::String pkg_dir = keel::path_join(root.as_ref(), "+my_pkg");
    ASSERT_TRUE(keel::fs_create_dirs(pkg_dir.as_ref()).is_ok());

    const keel::String ext_path = keel::path_normalize(keel::path_join(root.as_ref(), "ext_gain.m"));
    ASSERT_TRUE(keel::fs_write_text(ext_path.as_ref(),
        "% Header comment line 1\n"
        "% Header comment line 2\n"
        "function y = ext_gain(x)\n"
        "    y = x * 2;\n"
        "end\n"
    ).is_ok());

    const keel::String pkg_fn_path = keel::path_normalize(keel::path_join(pkg_dir.as_ref(), "helper_ns.m"));
    ASSERT_TRUE(keel::fs_write_text(pkg_fn_path.as_ref(),
        "function out = helper_ns(v)\n"
        "    out = v + 10;\n"
        "end\n"
    ).is_ok());

    const keel::String cls_path = keel::path_normalize(keel::path_join(root.as_ref(), "MyFilter.m"));
    ASSERT_TRUE(keel::fs_write_text(cls_path.as_ref(),
        "classdef MyFilter\n"
        "    properties\n"
        "        gain = 1.5;\n"
        "    end\n"
        "    methods\n"
        "        function obj = MyFilter(g)\n"
        "            obj.gain = g;\n"
        "        end\n"
        "        function y = step(obj, u)\n"
        "            y = u * obj.gain;\n"
        "        end\n"
        "    end\n"
        "end\n"
    ).is_ok());

    keel::ipc::ChannelOptions opts{};
    opts.magic = kIdeMagic;
    auto pair = keel::ipc::IpcChannel::create_pair(opts);
    ASSERT_TRUE(pair.is_ok());

    keel::ipc::IpcChannel client = keel::move(pair.value().first);
    keel::ipc::IpcChannel server = keel::move(pair.value().second);

    IdeSession session(&numkit::test_support::installIdeTestModules);
    session.engine().setCwd(root.as_ref());

    auto thr = keel::Thread::spawn([&]() {
        (void)session.runBlocking(server);
    }, "ide-def-worker");
    ASSERT_TRUE(thr.is_ok());

    keel::u32 req_id = 1u;

    const keel::String code_main = keel::String::from(
        "function total = main_fn(in_val)\n"
        "  scale = 3;\n"
        "  vec(1) = in_val;\n"
        "  [lo_v, hi_v] = split_pair(vec);\n"
        "  for k_idx = 1:2\n"
        "    total = local_add(scale, lo_v + k_idx) + ext_gain(hi_v);\n"
        "  end\n"
        "  ns_res = my_pkg.helper_ns(total);\n"
        "  flt = MyFilter(2);\n"
        "  out_m = flt.step(ns_res) + det([1 0; 0 1]); % in_val\n"
        "\n"
        "function s = local_add(a, b)\n"
        "  local_only = a + b;\n"
        "  s = local_only + scale;\n"
        "\n"
        "function [p1, p2] = split_pair(arr)\n"
        "  p1 = arr(1);\n"
        "  p2 = arr(1);\n"
    );

    auto askDef = [&](keel::StringRef buf, keel::u32 line, keel::u32 col, keel::StringRef sym,
                      keel::ArrayRef<WireOpenBuffer> dirty = {}) -> ResolveDefinitionResponse {
        ResolveDefinitionRequest dreq;
        dreq.code = keel::String::from(buf);
        dreq.script_file = keel::path_normalize(keel::path_join(root.as_ref(), "main_fn.m"));
        dreq.script_dir = root.clone();
        dreq.symbol = keel::String::from(sym);
        dreq.line = line;
        dreq.col = col;
        for (keel::usize i = 0u; i < dirty.size(); ++i) {
            dreq.dirty_buffers.push_back(dirty[i].clone());
        }
        EXPECT_TRUE(client.send(encode_resolve_definition_req(req_id, dreq).value()).is_ok());
        auto msg = waitForResponse(client, req_id++, IdeMsgType::ResolveDefinitionResp);
        auto dec = decode_resolve_definition_resp(msg.reply.bytes());
        EXPECT_TRUE(dec.is_ok());
        return dec.is_ok() ? keel::move(dec.value()) : ResolveDefinitionResponse{};
    };

    // 1. Parameter jump (`in_val` on line 3 -> param on line 1)
    {
        const auto r = askDef(code_main.as_ref(), 3u, 12u, "in_val");
        EXPECT_EQ(r.kind, DefinitionTargetKind::Location);
        EXPECT_TRUE(r.target_file.empty());
        EXPECT_EQ(r.target_line, 1u);
        EXPECT_EQ(r.target_col, 26u);
    }

    // 2. Local variable assignment (`scale` on line 6 -> line 2) and isolated end-less subfunction (`scale` on line 14 -> NotFound!)
    {
        const auto r1 = askDef(code_main.as_ref(), 6u, 24u, "scale");
        EXPECT_EQ(r1.kind, DefinitionTargetKind::Location);
        EXPECT_TRUE(r1.target_file.empty());
        EXPECT_EQ(r1.target_line, 2u);
        EXPECT_EQ(r1.target_col, 3u);

        const auto r2 = askDef(code_main.as_ref(), 14u, 21u, "scale");
        EXPECT_EQ(r2.kind, DefinitionTargetKind::NotFound);
    }

    // 3. MULTI_ASSIGN (`lo_v` on line 6 -> line 4) & `for` loop var (`k_idx` on line 6 -> line 5)
    {
        const auto r_lo = askDef(code_main.as_ref(), 6u, 32u, "lo_v");
        EXPECT_EQ(r_lo.kind, DefinitionTargetKind::Location);
        EXPECT_EQ(r_lo.target_line, 4u);

        const auto r_k = askDef(code_main.as_ref(), 6u, 39u, "k_idx");
        EXPECT_EQ(r_k.kind, DefinitionTargetKind::Location);
        EXPECT_EQ(r_k.target_line, 5u);
    }

    // 4. Local subfunction (`local_add` on line 6 -> line 12, col 14; `split_pair` on line 4 -> line 16, col 21)
    {
        const auto r_loc = askDef(code_main.as_ref(), 6u, 15u, "local_add");
        EXPECT_EQ(r_loc.kind, DefinitionTargetKind::Location);
        EXPECT_TRUE(r_loc.target_file.empty());
        EXPECT_EQ(r_loc.target_line, 12u);
        EXPECT_EQ(r_loc.target_col, 14u);

        const auto r_sp = askDef(code_main.as_ref(), 4u, 19u, "split_pair");
        EXPECT_EQ(r_sp.kind, DefinitionTargetKind::Location);
        EXPECT_EQ(r_sp.target_line, 16u);
        EXPECT_EQ(r_sp.target_col, 21u);
    }

    // 5. External `.m` file (`ext_gain` on line 6 -> ext_gain.m line 3, col 14 past header comments)
    {
        const auto r_ext = askDef(code_main.as_ref(), 6u, 50u, "ext_gain");
        EXPECT_EQ(r_ext.kind, DefinitionTargetKind::Location);
        EXPECT_TRUE(keel::fs_same_file(r_ext.target_file.as_ref(), ext_path.as_ref()));
        EXPECT_EQ(r_ext.target_line, 3u);
        EXPECT_EQ(r_ext.target_col, 14u);
    }

    // 6. Dirty buffer override on external `.m` file
    {
        WireOpenBuffer dirty;
        dirty.file_path = ext_path.clone();
        dirty.code = keel::String::from(
            "% Line 1\n% Line 2\n% Line 3\n% Line 4\n"
            "function y = ext_gain(x)\n"
            "  y = x * 5;\n"
            "end\n"
        );
        const auto r_dirty = askDef(code_main.as_ref(), 6u, 50u, "ext_gain", keel::ArrayRef<WireOpenBuffer>(&dirty, 1u));
        EXPECT_EQ(r_dirty.kind, DefinitionTargetKind::Location);
        EXPECT_EQ(r_dirty.target_line, 5u);
    }

    // 7. Package function (`my_pkg.helper_ns` on line 8 -> +my_pkg/helper_ns.m line 1)
    {
        const auto r_pkg = askDef(code_main.as_ref(), 8u, 20u, "helper_ns");
        EXPECT_EQ(r_pkg.kind, DefinitionTargetKind::Location);
        EXPECT_TRUE(keel::fs_same_file(r_pkg.target_file.as_ref(), pkg_fn_path.as_ref()));
        EXPECT_EQ(r_pkg.target_line, 1u);
        EXPECT_EQ(r_pkg.target_col, 16u);
    }

    // 8. Constructor & method (`MyFilter` on line 9 -> MyFilter.m ctor line 6; `flt.step` on line 10 -> line 9)
    {
        const auto r_cls = askDef(code_main.as_ref(), 9u, 10u, "MyFilter");
        EXPECT_EQ(r_cls.kind, DefinitionTargetKind::Location);
        EXPECT_TRUE(keel::fs_same_file(r_cls.target_file.as_ref(), cls_path.as_ref()));
        EXPECT_EQ(r_cls.target_line, 6u);

        const auto r_mth = askDef(code_main.as_ref(), 10u, 16u, "step");
        EXPECT_EQ(r_mth.kind, DefinitionTargetKind::Location);
        EXPECT_TRUE(keel::fs_same_file(r_mth.target_file.as_ref(), cls_path.as_ref()));
        EXPECT_EQ(r_mth.target_line, 9u);
    }

    // 9. `obj.gain` inside classdef method resolves to property in MyFilter.m (line 3)
    {
        const auto cls_read = keel::fs_read_text(cls_path.as_ref());
        ASSERT_TRUE(cls_read.is_ok());
        ResolveDefinitionRequest dreq;
        dreq.code = cls_read.value().clone();
        dreq.script_file = cls_path.clone();
        dreq.script_dir = root.clone();
        dreq.symbol = keel::String::from("gain");
        dreq.line = 10u;
        dreq.col = 25u;
        ASSERT_TRUE(client.send(encode_resolve_definition_req(req_id, dreq).value()).is_ok());
        auto msg = waitForResponse(client, req_id++, IdeMsgType::ResolveDefinitionResp);
        auto dec = decode_resolve_definition_resp(msg.reply.bytes());
        ASSERT_TRUE(dec.is_ok());
        EXPECT_EQ(dec.value().kind, DefinitionTargetKind::Location);
        EXPECT_EQ(dec.value().target_line, 3u);
    }

    // 10. Built-in function (`det` on line 10 -> Builtin) & comment identifier -> NotFound
    {
        const auto r_bi = askDef(code_main.as_ref(), 10u, 31u, "det");
        EXPECT_EQ(r_bi.kind, DefinitionTargetKind::Builtin);
        EXPECT_EQ(r_bi.symbol_display, "det");

        const auto r_cmt = askDef(code_main.as_ref(), 10u, 52u, "in_val");
        EXPECT_EQ(r_cmt.kind, DefinitionTargetKind::NotFound);
    }

    // 11. Struct fields, superclass @Base calls, branch constructor inference, & call before shadowing assign
    {
        const keel::String base_path = keel::path_normalize(keel::path_join(root.as_ref(), "BaseProc.m"));
        ASSERT_TRUE(keel::fs_write_text(base_path.as_ref(),
            "classdef BaseProc\n"
            "    properties\n"
            "        bias = 0;\n"
            "    end\n"
            "    methods\n"
            "        function obj = BaseProc(b)\n"
            "            obj.bias = b;\n"
            "        end\n"
            "        function y = step(obj, x)\n"
            "            y = x + obj.bias;\n"
            "        end\n"
            "    end\n"
            "end\n"
        ).is_ok());

        const keel::String sub_path = keel::path_normalize(keel::path_join(root.as_ref(), "SubProc.m"));
        const keel::String sub_code = keel::String::from(
            "classdef SubProc < BaseProc\n"
            "    methods\n"
            "        function obj = SubProc(b)\n"
            "            obj = obj@BaseProc(b);\n"
            "        end\n"
            "        function y = run(obj, x)\n"
            "            y = step@BaseProc(obj, x);\n"
            "        end\n"
            "    end\n"
            "end\n"
        );
        ASSERT_TRUE(keel::fs_write_text(sub_path.as_ref(), sub_code.as_ref()).is_ok());

        const keel::String helper_calc_path = keel::path_normalize(keel::path_join(root.as_ref(), "helper_calc.m"));
        ASSERT_TRUE(keel::fs_write_text(helper_calc_path.as_ref(),
            "function out = helper_calc(v)\n"
            "    out = v + 1;\n"
            "end\n"
        ).is_ok());

        // 11a. Struct field assignments `cfg.fs` and `cfg(1).gain`
        const keel::String struct_code = keel::String::from(
            "cfg.fs = 48000;\n"
            "cfg(1).gain = 3;\n"
            "y = cfg.fs + cfg(2).gain;\n"
        );
        const auto r_fs = askDef(struct_code.as_ref(), 3u, 9u, "fs");
        EXPECT_EQ(r_fs.kind, DefinitionTargetKind::Location);
        EXPECT_EQ(r_fs.target_line, 1u);
        EXPECT_EQ(r_fs.target_col, 5u);

        const auto r_gn = askDef(struct_code.as_ref(), 3u, 21u, "gain");
        EXPECT_EQ(r_gn.kind, DefinitionTargetKind::Location);
        EXPECT_EQ(r_gn.target_line, 2u);
        EXPECT_EQ(r_gn.target_col, 8u);

        // 11b. Superclass `obj@BaseProc` -> BaseProc ctor (line 6); `step@BaseProc` -> BaseProc.step (line 9)
        {
            ResolveDefinitionRequest dreq;
            dreq.code = sub_code.clone();
            dreq.script_file = sub_path.clone();
            dreq.script_dir = root.clone();
            dreq.symbol = keel::String::from("obj");
            dreq.line = 4u;
            dreq.col = 19u;
            ASSERT_TRUE(client.send(encode_resolve_definition_req(req_id, dreq).value()).is_ok());
            auto msg = waitForResponse(client, req_id++, IdeMsgType::ResolveDefinitionResp);
            auto dec = decode_resolve_definition_resp(msg.reply.bytes());
            ASSERT_TRUE(dec.is_ok());
            EXPECT_EQ(dec.value().kind, DefinitionTargetKind::Location);
            EXPECT_TRUE(keel::fs_same_file(dec.value().target_file.as_ref(), base_path.as_ref()));
            EXPECT_EQ(dec.value().target_line, 6u);
        }
        {
            ResolveDefinitionRequest dreq;
            dreq.code = sub_code.clone();
            dreq.script_file = sub_path.clone();
            dreq.script_dir = root.clone();
            dreq.symbol = keel::String::from("step");
            dreq.line = 7u;
            dreq.col = 17u;
            ASSERT_TRUE(client.send(encode_resolve_definition_req(req_id, dreq).value()).is_ok());
            auto msg = waitForResponse(client, req_id++, IdeMsgType::ResolveDefinitionResp);
            auto dec = decode_resolve_definition_resp(msg.reply.bytes());
            ASSERT_TRUE(dec.is_ok());
            EXPECT_EQ(dec.value().kind, DefinitionTargetKind::Location);
            EXPECT_TRUE(keel::fs_same_file(dec.value().target_file.as_ref(), base_path.as_ref()));
            EXPECT_EQ(dec.value().target_line, 9u);
        }

        // 11c. Branch constructor inference: `if true; flt = MyFilter(4); end; z = flt.step(5);`
        const keel::String branch_code = keel::String::from(
            "if true\n"
            "    flt = MyFilter(4);\n"
            "end\n"
            "z = flt.step(5);\n"
        );
        const auto r_br = askDef(branch_code.as_ref(), 4u, 9u, "step");
        EXPECT_EQ(r_br.kind, DefinitionTargetKind::Location);
        EXPECT_TRUE(keel::fs_same_file(r_br.target_file.as_ref(), cls_path.as_ref()));
        EXPECT_EQ(r_br.target_line, 9u);

        // 11d. Call before later shadowing assignment in script jumps to helper_calc.m!
        const keel::String shadow_code = keel::String::from(
            "r = helper_calc(5);\n"
            "helper_calc = 99;\n"
        );
        const auto r_sh = askDef(shadow_code.as_ref(), 1u, 6u, "helper_calc");
        EXPECT_EQ(r_sh.kind, DefinitionTargetKind::Location);
        EXPECT_TRUE(keel::fs_same_file(r_sh.target_file.as_ref(), helper_calc_path.as_ref()));
        EXPECT_EQ(r_sh.target_line, 1u);
    }

    // 12. Static addpath/genpath AST evaluation, cross-tab addpath, CWD subtree fallback, & SearchPathReq IPC
    {
        auto ext_proj_res = keel::fs_create_temp_dir("nk_ide_subproj_");
        ASSERT_TRUE(ext_proj_res.is_ok());
        const keel::String ext_proj = keel::path_normalize(ext_proj_res.value().as_ref());
        const keel::String proc_dir = keel::path_normalize(keel::path_join(ext_proj.as_ref(), "processing"));
        const keel::String chan_dir = keel::path_normalize(keel::path_join(ext_proj.as_ref(), "channel"));
        const keel::String util_dir = keel::path_normalize(keel::path_join(ext_proj.as_ref(), "utils"));
        ASSERT_TRUE(keel::fs_create_dirs(proc_dir.as_ref()).is_ok());
        ASSERT_TRUE(keel::fs_create_dirs(chan_dir.as_ref()).is_ok());
        ASSERT_TRUE(keel::fs_create_dirs(util_dir.as_ref()).is_ok());

        const keel::String sim_cfg_path = keel::path_normalize(keel::path_join(ext_proj.as_ref(), "sim_config.m"));
        ASSERT_TRUE(keel::fs_write_text(sim_cfg_path.as_ref(),
            "function cfg = sim_config()\n"
            "    cfg.W = 8;\n"
            "end\n"
        ).is_ok());

        const keel::String med_path = keel::path_normalize(keel::path_join(proc_dir.as_ref(), "median_compressor.m"));
        ASSERT_TRUE(keel::fs_write_text(med_path.as_ref(),
            "% MEDIAN_COMPRESSOR header\n"
            "function y = median_compressor(x, W, dim)\n"
            "    y = x;\n"
            "end\n"
        ).is_ok());

        const keel::String alpha_path = keel::path_normalize(keel::path_join(util_dir.as_ref(), "alpha_effective.m"));
        ASSERT_TRUE(keel::fs_write_text(alpha_path.as_ref(),
            "function a = alpha_effective(f)\n"
            "    a = f * 0.01;\n"
            "end\n"
        ).is_ok());

        // Decoy built-in shadow inside un-added subfolder `processing/det.m` MUST NOT shadow built-in `det`!
        const keel::String fake_det_path = keel::path_normalize(keel::path_join(proc_dir.as_ref(), "det.m"));
        ASSERT_TRUE(keel::fs_write_text(fake_det_path.as_ref(),
            "function out = det(x)\n"
            "    out = x;\n"
            "end\n"
        ).is_ok());

        const keel::String roc_path = keel::path_normalize(keel::path_join(ext_proj.as_ref(), "test_roc_quick.m"));
        const keel::String roc_code = keel::String::from(
            "sim_root = fileparts(mfilename('fullpath'));\n"
            "if isempty(sim_root), sim_root = pwd; end\n"
            "addpath(genpath(sim_root));\n"
            "y = median_compressor(x, 5, 1);\n"
        );
        ASSERT_TRUE(keel::fs_write_text(roc_path.as_ref(), roc_code.as_ref()).is_ok());

        const keel::String img_src_path = keel::path_normalize(keel::path_join(chan_dir.as_ref(), "image_source_method.m"));
        const keel::String img_src_code = keel::String::from(
            "function TL = image_source_method(f)\n"
            "    c = sim_config();\n"
            "    TL = alpha_effective(f) * c.W;\n"
            "end\n"
        );
        ASSERT_TRUE(keel::fs_write_text(img_src_path.as_ref(), img_src_code.as_ref()).is_ok());

        // 12a. Active file outside CWD with `sim_root = fileparts(mfilename('fullpath')); addpath(genpath(sim_root));`
        //      resolves `median_compressor` in `processing/median_compressor.m` BEFORE running the script!
        {
            ResolveDefinitionRequest dreq;
            dreq.code = roc_code.clone();
            dreq.script_file = roc_path.clone();
            dreq.script_dir = ext_proj.clone();
            dreq.symbol = keel::String::from("median_compressor");
            dreq.line = 4u;
            dreq.col = 8u;
            ASSERT_TRUE(client.send(encode_resolve_definition_req(req_id, dreq).value()).is_ok());
            auto msg = waitForResponse(client, req_id++, IdeMsgType::ResolveDefinitionResp);
            auto dec = decode_resolve_definition_resp(msg.reply.bytes());
            ASSERT_TRUE(dec.is_ok());
            EXPECT_EQ(dec.value().kind, DefinitionTargetKind::Location);
            EXPECT_TRUE(keel::fs_same_file(dec.value().target_file.as_ref(), med_path.as_ref()));
            EXPECT_EQ(dec.value().target_line, 2u);
        }

        // 12b. Cross-tab static addpath: active buffer `channel/image_source_method.m` + clean open buffer `test_roc_quick.m`
        {
            WireOpenBuffer open_roc;
            open_roc.file_path = roc_path.clone();
            open_roc.title = keel::String::from("test_roc_quick.m");
            open_roc.code = roc_code.clone();
            open_roc.is_dirty = false;

            ResolveDefinitionRequest dreq;
            dreq.code = img_src_code.clone();
            dreq.script_file = img_src_path.clone();
            dreq.script_dir = chan_dir.clone();
            dreq.symbol = keel::String::from("alpha_effective");
            dreq.line = 3u;
            dreq.col = 12u;
            dreq.dirty_buffers.push_back(open_roc.clone());
            ASSERT_TRUE(client.send(encode_resolve_definition_req(req_id, dreq).value()).is_ok());
            auto msg = waitForResponse(client, req_id++, IdeMsgType::ResolveDefinitionResp);
            auto dec = decode_resolve_definition_resp(msg.reply.bytes());
            ASSERT_TRUE(dec.is_ok());
            EXPECT_EQ(dec.value().kind, DefinitionTargetKind::Location);
            EXPECT_TRUE(keel::fs_same_file(dec.value().target_file.as_ref(), alpha_path.as_ref()));

            dreq.symbol = keel::String::from("sim_config");
            dreq.line = 2u;
            dreq.col = 12u;
            ASSERT_TRUE(client.send(encode_resolve_definition_req(req_id, dreq).value()).is_ok());
            auto msg2 = waitForResponse(client, req_id++, IdeMsgType::ResolveDefinitionResp);
            auto dec2 = decode_resolve_definition_resp(msg2.reply.bytes());
            ASSERT_TRUE(dec2.is_ok());
            EXPECT_EQ(dec2.value().kind, DefinitionTargetKind::Location);
            EXPECT_TRUE(keel::fs_same_file(dec2.value().target_file.as_ref(), sim_cfg_path.as_ref()));
        }

        // 12c. Cached CWD subtree fallback (no addpath anywhere, CWD set to ext_proj)
        //      resolves `alpha_effective` in `utils/` while built-in `det` STILL resolves to Builtin over `processing/det.m`!
        {
            ASSERT_TRUE(client.send(encode_set_cwd_req(req_id, ext_proj.as_ref()).value()).is_ok());
            (void)waitForResponse(client, req_id++, IdeMsgType::CwdResp);

            ResolveDefinitionRequest dreq;
            dreq.code = keel::String::from("a = alpha_effective(100); b = det([1 0; 0 1]);\n");
            dreq.script_file = img_src_path.clone();
            dreq.script_dir = chan_dir.clone();
            dreq.symbol = keel::String::from("alpha_effective");
            dreq.line = 1u;
            dreq.col = 8u;
            ASSERT_TRUE(client.send(encode_resolve_definition_req(req_id, dreq).value()).is_ok());
            auto msg = waitForResponse(client, req_id++, IdeMsgType::ResolveDefinitionResp);
            auto dec = decode_resolve_definition_resp(msg.reply.bytes());
            ASSERT_TRUE(dec.is_ok());
            EXPECT_EQ(dec.value().kind, DefinitionTargetKind::Location);
            EXPECT_TRUE(keel::fs_same_file(dec.value().target_file.as_ref(), alpha_path.as_ref()));

            dreq.symbol = keel::String::from("det");
            dreq.line = 1u;
            dreq.col = 32u;
            ASSERT_TRUE(client.send(encode_resolve_definition_req(req_id, dreq).value()).is_ok());
            auto msg_bi = waitForResponse(client, req_id++, IdeMsgType::ResolveDefinitionResp);
            auto dec_bi = decode_resolve_definition_resp(msg_bi.reply.bytes());
            ASSERT_TRUE(dec_bi.is_ok());
            EXPECT_EQ(dec_bi.value().kind, DefinitionTargetKind::Builtin);
        }

        // 12d. ModifySearchPathReq (AddWithSubfolders -> GetSearchPathReq -> RemoveWithSubfolders)
        {
            ModifySearchPathRequest mreq;
            mreq.op = SearchPathOp::AddWithSubfolders;
            mreq.paths.push_back(ext_proj.clone());
            ASSERT_TRUE(client.send(encode_modify_search_path_req(req_id, mreq).value()).is_ok());
            auto sp_msg = waitForResponse(client, req_id++, IdeMsgType::SearchPathResp);
            auto sp_dec = decode_search_path_resp(sp_msg.reply.bytes());
            ASSERT_TRUE(sp_dec.is_ok());
            EXPECT_TRUE(sp_dec.value().ok);
            bool has_proc = false;
            for (keel::usize pi = 0u; pi < sp_dec.value().paths.size(); ++pi) {
                if (keel::fs_same_file(proc_dir.as_ref(), sp_dec.value().paths[pi].as_ref())) {
                    has_proc = true;
                }
            }
            EXPECT_TRUE(has_proc);

            ModifySearchPathRequest rreq;
            rreq.op = SearchPathOp::RemoveWithSubfolders;
            rreq.paths.push_back(ext_proj.clone());
            ASSERT_TRUE(client.send(encode_modify_search_path_req(req_id, rreq).value()).is_ok());
            auto rm_msg = waitForResponse(client, req_id++, IdeMsgType::SearchPathResp);
            auto rm_dec = decode_search_path_resp(rm_msg.reply.bytes());
            ASSERT_TRUE(rm_dec.is_ok());
            EXPECT_TRUE(rm_dec.value().ok);
            bool still_has_ext = false;
            for (keel::usize pi = 0u; pi < rm_dec.value().paths.size(); ++pi) {
                const keel::StringRef p = rm_dec.value().paths[pi].as_ref();
                if (keel::fs_same_file(ext_proj.as_ref(), p) || keel::fs_same_file(proc_dir.as_ref(), p)) {
                    still_has_ext = true;
                }
            }
            EXPECT_FALSE(still_has_ext);
        }

        // 12e. Function-file entry point (`function run_suite()`, static `for d = {'extra_pkg'}`, `addpath`)
        {
            const keel::String extra_dir = keel::path_normalize(keel::path_join(ext_proj.as_ref(), "extra_pkg"));
            ASSERT_TRUE(keel::fs_create_dirs(extra_dir.as_ref()).is_ok());
            const keel::String extra_fn = keel::path_normalize(keel::path_join(extra_dir.as_ref(), "extra_helper.m"));
            ASSERT_TRUE(keel::fs_write_text(extra_fn.as_ref(),
                "function v = extra_helper(a)\n"
                "    v = a + 7;\n"
                "end\n"
            ).is_ok());

            const keel::String suite_path = keel::path_normalize(keel::path_join(ext_proj.as_ref(), "run_suite.m"));
            const keel::String suite_code = keel::String::from(
                "function y = run_suite(x)\n"
                "    root_d = fileparts(mfilename('fullpath'));\n"
                "    for sub = {'processing', 'extra_pkg'}\n"
                "        addpath(fullfile(root_d, sub{1}));\n"
                "    end\n"
                "    y = median_compressor(x) + extra_helper(x);\n"
                "end\n"
            );

            // Ensure CWD is unrelated (`root`), so only function-scoped static AST evaluation can resolve!
            ASSERT_TRUE(client.send(encode_set_cwd_req(req_id, root.as_ref()).value()).is_ok());
            (void)waitForResponse(client, req_id++, IdeMsgType::CwdResp);

            ResolveDefinitionRequest dreq;
            dreq.code = suite_code.clone();
            dreq.script_file = suite_path.clone();
            dreq.script_dir = ext_proj.clone();
            dreq.symbol = keel::String::from("extra_helper");
            dreq.line = 6u;
            dreq.col = 34u;
            ASSERT_TRUE(client.send(encode_resolve_definition_req(req_id, dreq).value()).is_ok());
            auto msg_ex = waitForResponse(client, req_id++, IdeMsgType::ResolveDefinitionResp);
            auto dec_ex = decode_resolve_definition_resp(msg_ex.reply.bytes());
            ASSERT_TRUE(dec_ex.is_ok());
            EXPECT_EQ(dec_ex.value().kind, DefinitionTargetKind::Location);
            EXPECT_TRUE(keel::fs_same_file(dec_ex.value().target_file.as_ref(), extra_fn.as_ref()));
        }

        // 12f. Creating a new subfolder while CWD is unchanged invalidates mtime cache on next F12
        {
            ASSERT_TRUE(client.send(encode_set_cwd_req(req_id, ext_proj.as_ref()).value()).is_ok());
            (void)waitForResponse(client, req_id++, IdeMsgType::CwdResp);

            // Warm cache for ext_proj
            ResolveDefinitionRequest warm_req;
            warm_req.code = keel::String::from("z = alpha_effective(1);\n");
            warm_req.script_file = sim_cfg_path.clone();
            warm_req.script_dir = ext_proj.clone();
            warm_req.symbol = keel::String::from("alpha_effective");
            warm_req.line = 1u;
            warm_req.col = 6u;
            ASSERT_TRUE(client.send(encode_resolve_definition_req(req_id, warm_req).value()).is_ok());
            (void)waitForResponse(client, req_id++, IdeMsgType::ResolveDefinitionResp);

            const keel::String fresh_dir = keel::path_normalize(keel::path_join(ext_proj.as_ref(), "newly_created"));
            ASSERT_TRUE(keel::fs_create_dirs(fresh_dir.as_ref()).is_ok());
            const keel::String fresh_fn = keel::path_normalize(keel::path_join(fresh_dir.as_ref(), "fresh_helper.m"));
            ASSERT_TRUE(keel::fs_write_text(fresh_fn.as_ref(),
                "function z = fresh_helper(x)\n"
                "    z = x * 3;\n"
                "end\n"
            ).is_ok());

            ResolveDefinitionRequest dreq;
            dreq.code = keel::String::from("z = fresh_helper(2);\n");
            dreq.script_file = sim_cfg_path.clone();
            dreq.script_dir = ext_proj.clone();
            dreq.symbol = keel::String::from("fresh_helper");
            dreq.line = 1u;
            dreq.col = 6u;
            ASSERT_TRUE(client.send(encode_resolve_definition_req(req_id, dreq).value()).is_ok());
            auto msg_fr = waitForResponse(client, req_id++, IdeMsgType::ResolveDefinitionResp);
            auto dec_fr = decode_resolve_definition_resp(msg_fr.reply.bytes());
            ASSERT_TRUE(dec_fr.is_ok());
            EXPECT_EQ(dec_fr.value().kind, DefinitionTargetKind::Location);
            EXPECT_TRUE(keel::fs_same_file(dec_fr.value().target_file.as_ref(), fresh_fn.as_ref()));

            // Also verify settled non-racy cache invalidates when a nested subfolder is created
            // (root directory mtime stays unchanged while child directory mtime advances).
            keel::sleep_ms(65u);
            ASSERT_TRUE(client.send(encode_resolve_definition_req(req_id, warm_req).value()).is_ok());
            keel::discard(waitForResponse(client, req_id++, IdeMsgType::ResolveDefinitionResp));

            const keel::String nested_dir = keel::path_normalize(keel::path_join(proc_dir.as_ref(), "nested_created"));
            ASSERT_TRUE(keel::fs_create_dirs(nested_dir.as_ref()).is_ok());
            const keel::String nested_fn = keel::path_normalize(keel::path_join(nested_dir.as_ref(), "nested_fresh_helper.m"));
            ASSERT_TRUE(keel::fs_write_text(nested_fn.as_ref(),
                "function z = nested_fresh_helper(x)\n"
                "    z = x + 9;\n"
                "end\n"
            ).is_ok());

            ResolveDefinitionRequest nreq;
            nreq.code = keel::String::from("z = nested_fresh_helper(2);\n");
            nreq.script_file = sim_cfg_path.clone();
            nreq.script_dir = ext_proj.clone();
            nreq.symbol = keel::String::from("nested_fresh_helper");
            nreq.line = 1u;
            nreq.col = 6u;
            ASSERT_TRUE(client.send(encode_resolve_definition_req(req_id, nreq).value()).is_ok());
            auto msg_nf = waitForResponse(client, req_id++, IdeMsgType::ResolveDefinitionResp);
            auto dec_nf = decode_resolve_definition_resp(msg_nf.reply.bytes());
            ASSERT_TRUE(dec_nf.is_ok());
            EXPECT_EQ(dec_nf.value().kind, DefinitionTargetKind::Location);
            EXPECT_TRUE(keel::fs_same_file(dec_nf.value().target_file.as_ref(), nested_fn.as_ref()));
        }

        // 12g. Debugger-paused EvalReq calling `addpath(...)` pushes SearchPathResp and refreshes resolver snapshot
        {
            ASSERT_TRUE(client.send(encode_set_cwd_req(req_id, root.as_ref()).value()).is_ok());
            (void)waitForResponse(client, req_id++, IdeMsgType::CwdResp);

            const keel::String dbg_sub = keel::path_normalize(keel::path_join(ext_proj.as_ref(), "dbg_extra"));
            ASSERT_TRUE(keel::fs_create_dirs(dbg_sub.as_ref()).is_ok());
            const keel::String dbg_fn = keel::path_normalize(keel::path_join(dbg_sub.as_ref(), "dbg_added_fn.m"));
            ASSERT_TRUE(keel::fs_write_text(dbg_fn.as_ref(),
                "function y = dbg_added_fn(x)\n"
                "    y = x + 100;\n"
                "end\n"
            ).is_ok());

            DebugStartRequest dsreq;
            dsreq.script_file = keel::path_normalize(keel::path_join(root.as_ref(), "dbg_sp_pause.m"));
            dsreq.script_dir = root.clone();
            dsreq.code = keel::String::from("a = 1;\nb = a + 2;\n");
            dsreq.breakpoints.push_back(2u);
            ASSERT_TRUE(client.send(encode_debug_start_req(req_id, dsreq).value()).is_ok());
            (void)waitForResponse(client, req_id++, IdeMsgType::DebugStateResp);

            EvalRequest ereq;
            ereq.code = keel::format("addpath('{}')", dbg_sub);
            ASSERT_TRUE(client.send(encode_eval_req(req_id, ereq).value()).is_ok());
            auto eval_msg = waitForResponse(client, req_id++, IdeMsgType::EvalResp);
            auto eval_dec = decode_eval_resp(eval_msg.reply.bytes());
            ASSERT_TRUE(eval_dec.is_ok());
            EXPECT_TRUE(eval_dec.value().ok) << eval_dec.value().error_msg.c_str();
            ASSERT_TRUE(eval_msg.search_path.has_value());
            bool saw_dbg_sub = false;
            for (keel::usize pi = 0u; pi < eval_msg.search_path->paths.size(); ++pi) {
                if (keel::fs_same_file(dbg_sub.as_ref(), eval_msg.search_path->paths[pi].as_ref())) {
                    saw_dbg_sub = true;
                }
            }
            EXPECT_TRUE(saw_dbg_sub);

            ResolveDefinitionRequest dreq;
            dreq.code = keel::String::from("res = dbg_added_fn(5);\n");
            dreq.script_file = dsreq.script_file.clone();
            dreq.script_dir = root.clone();
            dreq.symbol = keel::String::from("dbg_added_fn");
            dreq.line = 1u;
            dreq.col = 8u;
            ASSERT_TRUE(client.send(encode_resolve_definition_req(req_id, dreq).value()).is_ok());
            auto def_msg = waitForResponse(client, req_id++, IdeMsgType::ResolveDefinitionResp);
            auto def_dec = decode_resolve_definition_resp(def_msg.reply.bytes());
            ASSERT_TRUE(def_dec.is_ok());
            EXPECT_EQ(def_dec.value().kind, DefinitionTargetKind::Location);
            EXPECT_TRUE(keel::fs_same_file(def_dec.value().target_file.as_ref(), dbg_fn.as_ref()));

            DebugStepRequest stop_req;
            stop_req.action = WireDebugAction::Stop;
            ASSERT_TRUE(client.send(encode_debug_step_req(req_id, stop_req).value()).is_ok());
            (void)waitForResponse(client, req_id++, IdeMsgType::DebugStateResp);
        }

        // Restore CWD to original `root` before test cleanup
        ASSERT_TRUE(client.send(encode_set_cwd_req(req_id, root.as_ref()).value()).is_ok());
        (void)waitForResponse(client, req_id++, IdeMsgType::CwdResp);
        keel::discard(keel::fs_remove_all(ext_proj.as_ref()));
    }

    // 13. Non-blocking ResolveDefinitionReq while long EvalReq is actively running on worker thread!
    {
        EvalRequest loop_req;
        loop_req.code = keel::String::from("busy_cnt = 0; while true; busy_cnt = busy_cnt + 1; end");
        const keel::u32 eval_id = req_id++;
        ASSERT_TRUE(client.send(encode_eval_req(eval_id, loop_req).value()).is_ok());
        keel::sleep_ms(30u);

        ResolveDefinitionRequest dreq;
        dreq.code = keel::String::from("x = det([1 2; 3 4]);\n");
        dreq.symbol = keel::String::from("det");
        dreq.line = 1u;
        dreq.col = 5u;
        const keel::u32 def_id = req_id++;
        ASSERT_TRUE(client.send(encode_resolve_definition_req(def_id, dreq).value()).is_ok());
        auto def_msg = waitForResponse(client, def_id, IdeMsgType::ResolveDefinitionResp, 1000ULL);
        auto def_dec = decode_resolve_definition_resp(def_msg.reply.bytes());
        ASSERT_TRUE(def_dec.is_ok());
        EXPECT_EQ(def_dec.value().kind, DefinitionTargetKind::Builtin);

        ASSERT_TRUE(client.send(keel::to_underlying(IdeMsgType::CancelReq), req_id).is_ok());
        (void)waitForResponse(client, req_id++, IdeMsgType::PongResp);
        (void)waitForResponse(client, eval_id, IdeMsgType::EvalResp);
    }

    ASSERT_TRUE(client.send(keel::to_underlying(IdeMsgType::ShutdownReq), req_id).is_ok());
    (void)waitForResponse(client, req_id++, IdeMsgType::PongResp);
    thr.value().join();
    keel::discard(keel::fs_remove_all(root.as_ref()));
}

TEST(IdeSessionTest, OptInEngineTelemetryLiveCpuRamAndIdleSettle)
{
    keel::ipc::ChannelOptions opts{};
    opts.magic = kIdeMagic;
    auto pair = keel::ipc::IpcChannel::create_pair(opts);
    ASSERT_TRUE(pair.is_ok());

    keel::ipc::IpcChannel client = keel::move(pair.value().first);
    keel::ipc::IpcChannel server = keel::move(pair.value().second);

    IdeSession session(&numkit::test_support::installIdeTestModules);
    auto thr = keel::Thread::spawn([&]() {
        (void)session.runBlocking(server);
    }, "ide-test-telemetry");
    ASSERT_TRUE(thr.is_ok());

    keel::u32 req_id = 1u;

    // 1. Unsubscribed client receives ZERO telemetry frames during eval
    {
        EvalRequest ereq;
        ereq.code = keel::String::from("t_unsub = svd(magic(40));");
        ASSERT_TRUE(client.send(encode_eval_req(req_id, ereq).value()).is_ok());
        CollectedMessages msg = waitForResponse(client, req_id++, IdeMsgType::EvalResp);
        EXPECT_TRUE(msg.telemetries.empty());
    }

    // 2. Subscribing sends an immediate initial telemetry event with live RAM and 0.0% CPU
    {
        ASSERT_TRUE(client.send(encode_set_telemetry_req(req_id++, true).value()).is_ok());
        auto rx = client.recv_timeout(2000ULL);
        ASSERT_TRUE(rx.is_ok());
        ASSERT_EQ(static_cast<IdeMsgType>(rx.value().msg_type), IdeMsgType::EngineTelemetryEvt);
        auto init_evt = decode_engine_telemetry_evt(rx.value().bytes());
        ASSERT_TRUE(init_evt.is_ok());
        EXPECT_EQ(init_evt.value().cpu_percent, 0.0f);
        EXPECT_GT(init_evt.value().ram_bytes, 0ULL);
        EXPECT_FALSE(init_evt.value().has_gpu);
        EXPECT_EQ(init_evt.value().gpu_percent, 0.0f);
    }

    // 3. Running ~450 ms CPU-heavy eval emits live nonzero CPU telemetry, then settles to 0.0%
    {
        EvalRequest heavy;
        heavy.code = keel::String::from(
            "tic_t = tic; while toc(tic_t) < 0.45; [~, ~, ~] = svd(magic(90)); end"
        );
        ASSERT_TRUE(client.send(encode_eval_req(req_id, heavy).value()).is_ok());
        CollectedMessages msg = waitForResponse(client, req_id++, IdeMsgType::EvalResp, 10000ULL);
        auto er = decode_eval_resp(msg.reply.bytes());
        ASSERT_TRUE(er.is_ok());
        EXPECT_TRUE(er.value().ok) << er.value().error_msg.c_str();

        bool saw_nonzero_cpu = false;
        for (keel::usize i = 0u; i < msg.telemetries.size(); ++i) {
            EXPECT_GT(msg.telemetries[i].ram_bytes, 0ULL);
            EXPECT_FALSE(msg.telemetries[i].has_gpu);
            if (msg.telemetries[i].cpu_percent > 0.0f) {
                saw_nonzero_cpu = true;
            }
        }
        EXPECT_TRUE(saw_nonzero_cpu);

        // Wait for the 300 ms idle-settle telemetry event with cpu_percent == 0.0f
        bool saw_settled_zero = false;
        const keel::u64 deadline_ns = keel::monotonic_ns() + 2500ULL * 1000000ULL;
        while (keel::monotonic_ns() < deadline_ns) {
            const keel::u64 rem_ms = keel::max<keel::u64>(
                1ULL,
                (deadline_ns - keel::monotonic_ns()) / 1000000ULL
            );
            auto rx = client.recv_timeout(rem_ms);
            if (!rx.is_ok()) {
                break;
            }
            if (static_cast<IdeMsgType>(rx.value().msg_type) == IdeMsgType::EngineTelemetryEvt) {
                auto evt = decode_engine_telemetry_evt(rx.value().bytes());
                ASSERT_TRUE(evt.is_ok());
                if (evt.value().cpu_percent == 0.0f && evt.value().ram_bytes > 0ULL) {
                    saw_settled_zero = true;
                    break;
                }
            }
        }
        EXPECT_TRUE(saw_settled_zero);
    }

    // 4. Unsubscribing stops further telemetry events
    {
        ASSERT_TRUE(client.send(encode_set_telemetry_req(req_id++, false).value()).is_ok());
        EvalRequest ereq;
        ereq.code = keel::String::from("t_after_unsub = 1 + 1;");
        ASSERT_TRUE(client.send(encode_eval_req(req_id, ereq).value()).is_ok());
        CollectedMessages msg = waitForResponse(client, req_id++, IdeMsgType::EvalResp);
        EXPECT_TRUE(msg.telemetries.empty());
    }

    // 5. Mid-eval non-blocking SetTelemetryReq(true) arrives & emits telemetry BEFORE EvalResp completes
    {
        EvalRequest mid_heavy;
        mid_heavy.code = keel::String::from(
            "tic_mid = tic; while toc(tic_mid) < 0.45; [~, ~, ~] = svd(magic(90)); end"
        );
        const keel::u32 mid_eval_id = req_id++;
        ASSERT_TRUE(client.send(encode_eval_req(mid_eval_id, mid_heavy).value()).is_ok());
        keel::sleep_ms(40ULL);
        ASSERT_TRUE(client.send(encode_set_telemetry_req(req_id++, true).value()).is_ok());
        CollectedMessages msg = waitForResponse(client, mid_eval_id, IdeMsgType::EvalResp, 10000ULL);
        auto er = decode_eval_resp(msg.reply.bytes());
        ASSERT_TRUE(er.is_ok());
        EXPECT_TRUE(er.value().ok) << er.value().error_msg.c_str();
        EXPECT_FALSE(msg.telemetries.empty());
        bool saw_ram = false;
        for (keel::usize i = 0u; i < msg.telemetries.size(); ++i) {
            if (msg.telemetries[i].ram_bytes > 0ULL) {
                saw_ram = true;
            }
        }
        EXPECT_TRUE(saw_ram);
    }

    // 6. Paused debug eval emits telemetry with live RAM, and DebugStep(Stop) refreshes telemetry cleanly
    {
        DebugStartRequest dreq;
        dreq.code = keel::String::from("dbg_a = 1;\ndbg_b = dbg_a + 2;\n");
        dreq.step_first_line = true;
        ASSERT_TRUE(client.send(encode_debug_start_req(req_id, dreq).value()).is_ok());
        auto dbg_msg = waitForResponse(client, req_id++, IdeMsgType::DebugStateResp);
        auto ds = decode_debug_state_resp(dbg_msg.reply.bytes());
        ASSERT_TRUE(ds.is_ok());
        ASSERT_TRUE(ds.value().paused);

        EvalRequest dbg_eval;
        dbg_eval.code = keel::String::from("dbg_big = ones(1200, 1200);");
        dbg_eval.silent = false;
        dbg_eval.emit_workspace_snap = false;
        ASSERT_TRUE(client.send(encode_eval_req(req_id, dbg_eval).value()).is_ok());
        CollectedMessages eval_msg = waitForResponse(client, req_id++, IdeMsgType::EvalResp, 10000ULL);
        auto er = decode_eval_resp(eval_msg.reply.bytes());
        ASSERT_TRUE(er.is_ok());
        EXPECT_TRUE(er.value().ok) << er.value().error_msg.c_str();
        EXPECT_FALSE(eval_msg.telemetries.empty());
        bool saw_dbg_ram = false;
        for (keel::usize i = 0u; i < eval_msg.telemetries.size(); ++i) {
            if (eval_msg.telemetries[i].ram_bytes > 0ULL) {
                saw_dbg_ram = true;
            }
        }
        EXPECT_TRUE(saw_dbg_ram);

        DebugStepRequest stop_req;
        stop_req.action = WireDebugAction::Stop;
        ASSERT_TRUE(client.send(encode_debug_step_req(req_id, stop_req).value()).is_ok());
        auto stop_msg = waitForResponse(client, req_id++, IdeMsgType::DebugStateResp);
        auto stop_ds = decode_debug_state_resp(stop_msg.reply.bytes());
        ASSERT_TRUE(stop_ds.is_ok());
        EXPECT_FALSE(stop_ds.value().paused);
    }

    ASSERT_TRUE(client.send(keel::to_underlying(IdeMsgType::ShutdownReq), req_id).is_ok());
    (void)waitForResponse(client, req_id++, IdeMsgType::PongResp);
    thr.value().join();
}

TEST(IdeSessionTest, CurvilinearSurfaceNodeBudgetAndConstantLineAlignment)
{
    keel::ipc::ChannelOptions opts{};
    opts.magic = kIdeMagic;
    auto pair = keel::ipc::IpcChannel::create_pair(opts);
    ASSERT_TRUE(pair.is_ok());

    keel::ipc::IpcChannel client = keel::move(pair.value().first);
    keel::ipc::IpcChannel server = keel::move(pair.value().second);

    IdeSession session(&numkit::test_support::installIdeTestModules);
    auto thr = keel::Thread::spawn([&]() {
        (void)session.runBlocking(server);
    }, "ide-test-surface");
    ASSERT_TRUE(thr.is_ok());

    keel::u32 req_id = 1u;
    keel::i32 fig_id = -1;
    keel::i32 ax_id = -1;
    keel::i32 surf_id = -1;
    keel::i32 line_id = -1;
    {
        EvalRequest req;
        req.code = keel::String::from(
            "f = figure('Visible', 'off');\n"
            "[A, R] = meshgrid(linspace(-0.5, 0.5, 65), linspace(1, 100, 700));\n"
            "X = R .* sin(A); Y = R .* cos(A); C = -30 * ones(size(X)); C(350, 32) = 0;\n"
            "pcolor(X, Y, C); shading interp; hold on;\n"
            "plot([0, 0], [10, 90], 'w-.', 'DisplayName', 'Ray');\n"
            "yline(40, 'w--', 'Bottom', 'LabelHorizontalAlignment', 'left');\n"
            "yline(80, 'w:', 'Double');\n"
        );
        ASSERT_TRUE(client.send(encode_eval_req(req_id, req).value()).is_ok());
        auto msg = waitForResponse(client, req_id++, IdeMsgType::EvalResp, 15000ULL);
        auto er = decode_eval_resp(msg.reply.bytes());
        ASSERT_TRUE(er.is_ok());
        EXPECT_TRUE(er.value().ok) << er.value().error_msg.c_str();
        if (msg.figure_list.has_value() && !msg.figure_list->figures.empty()) {
            fig_id = msg.figure_list->figures[0u].node_id;
        }
    }

    {
        FigureViewRequest freq;
        freq.fig_node_id = fig_id;
        freq.viewport_w_px = 640u;
        freq.viewport_h_px = 480u;
        ASSERT_TRUE(client.send(encode_figure_view_req(req_id, freq).value()).is_ok());
        auto view_msg = waitForResponse(client, req_id++, IdeMsgType::FigureViewResp, 15000ULL);
        auto fv = decode_figure_view_resp(view_msg.reply.bytes());
        ASSERT_TRUE(fv.is_ok());
        ASSERT_EQ(fv.value().axes.size(), 1u);
        ax_id = fv.value().axes[0u].node_id;

        bool saw_surf = false;
        bool saw_left = false;
        bool saw_right = false;
        for (keel::usize i = 0u; i < fv.value().axes[0u].series.size(); ++i) {
            const auto& s = fv.value().axes[0u].series[i];
            if (s.kind == WireChartKind::Surface) {
                saw_surf = true;
                surf_id = s.node_id;
                EXPECT_EQ(s.grid_rows, 700u);
                EXPECT_EQ(s.grid_cols, 65u);
                EXPECT_FALSE(s.decimated);
                EXPECT_EQ(s.face_mode, WireColorMode::Interp);
                EXPECT_EQ(s.edge_mode, WireColorMode::None);
                EXPECT_DOUBLE_EQ(s.c_min, -30.0);
                EXPECT_DOUBLE_EQ(s.c_max, 0.0);
            } else if (s.kind == WireChartKind::Line && s.label == "Ray") {
                line_id = s.node_id;
            } else if (s.kind == WireChartKind::ConstantLine && s.label == "Bottom") {
                saw_left = true;
                EXPECT_EQ(s.halign, 0u);
            } else if (s.kind == WireChartKind::ConstantLine && s.label == "Double") {
                saw_right = true;
                EXPECT_EQ(s.halign, 2u);
            }
        }
        EXPECT_TRUE(saw_surf);
        EXPECT_TRUE(saw_left);
        EXPECT_TRUE(saw_right);
        EXPECT_GT(surf_id, 0);
        EXPECT_GT(line_id, 0);
    }

    // Hit-test inside the curvilinear fan returns interpolated CData (has_c=true, has_z=false)
    {
        FigureHitTestRequest hreq;
        hreq.fig_node_id = fig_id;
        hreq.axes_node_id = ax_id;
        hreq.query_x = -20.0;
        hreq.query_y = 50.0;
        hreq.x_lo = -50.0; hreq.x_hi = 50.0;
        hreq.y_lo = 0.0; hreq.y_hi = 100.0;
        ASSERT_TRUE(client.send(encode_figure_hit_test_req(req_id, hreq).value()).is_ok());
        auto hmsg = waitForResponse(client, req_id++, IdeMsgType::FigureHitTestResp, 15000ULL);
        auto hr = decode_figure_hit_test_resp(hmsg.reply.bytes());
        ASSERT_TRUE(hr.is_ok());
        EXPECT_TRUE(hr.value().found);
        EXPECT_EQ(hr.value().series_node_id, surf_id);
        EXPECT_TRUE(hr.value().has_c);
        EXPECT_FALSE(hr.value().has_z);
        EXPECT_NEAR(hr.value().exact_c, -30.0, 1e-6);
    }

    // Hit-test outside the curvilinear fan returns found=false (no 8% snap to fan border)
    {
        FigureHitTestRequest hreq;
        hreq.fig_node_id = fig_id;
        hreq.axes_node_id = ax_id;
        hreq.query_x = -45.0;
        hreq.query_y = 10.0;
        hreq.x_lo = -50.0; hreq.x_hi = 50.0;
        hreq.y_lo = 0.0; hreq.y_hi = 100.0;
        ASSERT_TRUE(client.send(encode_figure_hit_test_req(req_id, hreq).value()).is_ok());
        auto hmsg = waitForResponse(client, req_id++, IdeMsgType::FigureHitTestResp, 15000ULL);
        auto hr = decode_figure_hit_test_resp(hmsg.reply.bytes());
        ASSERT_TRUE(hr.is_ok());
        EXPECT_FALSE(hr.value().found);
    }

    // Hit-test on foreground overlay Line endpoint returns Line node, not Surface
    {
        FigureHitTestRequest hreq;
        hreq.fig_node_id = fig_id;
        hreq.axes_node_id = ax_id;
        hreq.query_x = 0.2;
        hreq.query_y = 10.2;
        hreq.x_lo = -50.0; hreq.x_hi = 50.0;
        hreq.y_lo = 0.0; hreq.y_hi = 100.0;
        ASSERT_TRUE(client.send(encode_figure_hit_test_req(req_id, hreq).value()).is_ok());
        auto hmsg = waitForResponse(client, req_id++, IdeMsgType::FigureHitTestResp, 15000ULL);
        auto hr = decode_figure_hit_test_resp(hmsg.reply.bytes());
        ASSERT_TRUE(hr.is_ok());
        EXPECT_TRUE(hr.value().found);
        EXPECT_EQ(hr.value().series_node_id, line_id);
    }

    ASSERT_TRUE(client.send(keel::to_underlying(IdeMsgType::ShutdownReq), req_id).is_ok());
    (void)waitForResponse(client, req_id++, IdeMsgType::PongResp);
    thr.value().join();
}

TEST(IdeSessionTest, FileBreakpointsDoNotCrossTriggerAndCancelInterruptsDebugContinue) {
    auto tmp_base = keel::fs_temp_dir();
    ASSERT_TRUE(tmp_base.is_ok());
    const keel::String dir = keel::path_join(
        tmp_base.value().as_ref(),
        keel::format("nk_worker_dbg_{}", keel::monotonic_ns()).as_ref()
    );
    ASSERT_TRUE(keel::fs_create_dirs(dir.as_ref()).is_ok());

    const keel::String place_path = keel::path_join(dir.as_ref(), "place_elements.m");
    const keel::StringRef place_src =
        "function y = place_elements(x)\n"
        "% line 2\n"
        "a1 = x + 1;\n"
        "a2 = a1 + 1;\n"
        "a3 = a2 + 1;\n"
        "a4 = a3 + 1;\n"
        "a5 = a4 + 1;\n"
        "a6 = a5 + 1;\n"
        "a7 = a6 + 1;\n"
        "a8 = a7 + 1;\n"
        "a9 = a8 + 1;\n"
        "a10 = a9 + 1;\n"
        "y = a10 + 1;\n"
        "end\n";
    ASSERT_TRUE(keel::fs_write_text(place_path.as_ref(), place_src).is_ok());

    const keel::String main_path = keel::path_join(dir.as_ref(), "main_sscan.m");
    const keel::StringRef main_src =
        "% 1\n% 2\n% 3\n% 4\n% 5\n% 6\n% 7\n% 8\n% 9\n% 10\n% 11\n% 12\n"
        "res = place_elements(5);\n"
        "done_val = res + 1;\n";
    ASSERT_TRUE(keel::fs_write_text(main_path.as_ref(), main_src).is_ok());

    keel::ipc::ChannelOptions opts{};
    opts.magic = kIdeMagic;
    auto pair = keel::ipc::IpcChannel::create_pair(opts);
    ASSERT_TRUE(pair.is_ok());
    keel::ipc::IpcChannel server = keel::move(pair.value().first);
    keel::ipc::IpcChannel client = keel::move(pair.value().second);

    IdeSession session(&numkit::test_support::installIdeTestModules);
    auto thr = keel::Thread::spawn([&]() {
        keel::discard(session.runBlocking(server));
    }, "ide-dbg-test");
    ASSERT_TRUE(thr.is_ok());

    keel::u32 req_id = 1u;
    {
        auto f = encode_set_cwd_req(req_id, dir.as_ref());
        ASSERT_TRUE(f.is_ok() && client.send(f.value()).is_ok());
        (void)waitForResponse(client, req_id++, IdeMsgType::CwdResp);
    }

    // 1) SyncBreakpointsReq with main_sscan.m:13 -> pauses only in main_sscan.m:13,
    //    and Continue runs past place_elements.m:13 to completion.
    {
        SyncBreakpointsRequest sb;
        sb.stop_on_error = false;
        sb.breakpoints.push_back(WireBreakpoint{main_path.clone(), 13u, {}});
        auto sf = encode_sync_breakpoints_req(req_id++, sb);
        ASSERT_TRUE(sf.is_ok() && client.send(sf.value()).is_ok());

        DebugStartRequest dreq;
        dreq.code = keel::String::from(main_src);
        dreq.script_dir = dir.clone();
        dreq.script_file = main_path.clone();
        dreq.file_breakpoints.push_back(WireBreakpoint{main_path.clone(), 13u, {}});
        auto df = encode_debug_start_req(req_id, dreq);
        ASSERT_TRUE(df.is_ok() && client.send(df.value()).is_ok());
        auto msg = waitForResponse(client, req_id++, IdeMsgType::DebugStateResp, 10000ULL);
        auto dr = decode_debug_state_resp(msg.reply.bytes());
        ASSERT_TRUE(dr.is_ok());
        EXPECT_TRUE(dr.value().paused);
        EXPECT_EQ(dr.value().line, 13u);
        ASSERT_FALSE(dr.value().frames.empty());
        EXPECT_EQ(dr.value().frames[0u].file, main_path);

        DebugStepRequest step;
        step.action = WireDebugAction::Continue;
        step.file_breakpoints.push_back(WireBreakpoint{main_path.clone(), 13u, {}});
        auto stf = encode_debug_step_req(req_id, step);
        ASSERT_TRUE(stf.is_ok() && client.send(stf.value()).is_ok());
        auto smsg = waitForResponse(client, req_id++, IdeMsgType::DebugStateResp, 10000ULL);
        auto sdr = decode_debug_state_resp(smsg.reply.bytes());
        ASSERT_TRUE(sdr.is_ok());
        EXPECT_FALSE(sdr.value().paused);
        EXPECT_FALSE(sdr.value().cancelled);
        EXPECT_TRUE(sdr.value().error_msg.empty());
    }

    // 2) Terminal EvalReq("main_sscan") automatically hits the synced file breakpoint.
    {
        EvalRequest ereq;
        ereq.code = keel::String::from("main_sscan");
        ereq.silent = false;
        ereq.emit_workspace_snap = true;
        auto ef = encode_eval_req(req_id, ereq);
        ASSERT_TRUE(ef.is_ok() && client.send(ef.value()).is_ok());

        bool saw_dbg_pause = false;
        bool saw_eval_resp = false;
        const keel::u64 deadline_ns = keel::monotonic_ns() + 10000ULL * 1000000ULL;
        while ((!saw_dbg_pause || !saw_eval_resp) && keel::monotonic_ns() < deadline_ns) {
            auto rx = client.recv_timeout(2000ULL);
            ASSERT_TRUE(rx.is_ok());
            const IdeMsgType mt = static_cast<IdeMsgType>(rx.value().msg_type);
            if (mt == IdeMsgType::DebugStateResp) {
                auto dr = decode_debug_state_resp(rx.value().bytes());
                ASSERT_TRUE(dr.is_ok());
                if (dr.value().paused && dr.value().line == 13u) {
                    saw_dbg_pause = true;
                }
            } else if (mt == IdeMsgType::EvalResp && rx.value().request_id == req_id) {
                auto er = decode_eval_resp(rx.value().bytes());
                ASSERT_TRUE(er.is_ok());
                EXPECT_TRUE(er.value().ok) << er.value().error_msg.c_str();
                saw_eval_resp = true;
                if (!er.value().ok) {
                    break;
                }
            }
        }
        if (saw_dbg_pause) {
            DebugStepRequest stop_req;
            stop_req.action = WireDebugAction::Stop;
            auto stf = encode_debug_step_req(++req_id, stop_req);
            ASSERT_TRUE(stf.is_ok() && client.send(stf.value()).is_ok());
            (void)waitForResponse(client, req_id++, IdeMsgType::DebugStateResp, 5000ULL);
        } else {
            ++req_id;
        }
        EXPECT_TRUE(saw_dbg_pause);
        EXPECT_TRUE(saw_eval_resp);
    }

    // 3) CancelReq interrupts a running DebugStepReq(Continue) even with stop_on_error=true,
    //    returning cancelled=true with empty error_msg (no error-pause).
    {
        SyncBreakpointsRequest sb;
        sb.stop_on_error = true;
        auto sf = encode_sync_breakpoints_req(req_id++, sb);
        ASSERT_TRUE(sf.is_ok() && client.send(sf.value()).is_ok());

        DebugStartRequest dreq;
        dreq.code = keel::String::from("x = 0;\nwhile true\n  x = x + 1;\nend\n");
        dreq.stop_on_error = true;
        dreq.step_first_line = true;
        auto df = encode_debug_start_req(req_id, dreq);
        ASSERT_TRUE(df.is_ok() && client.send(df.value()).is_ok());
        auto pmsg = waitForResponse(client, req_id++, IdeMsgType::DebugStateResp, 10000ULL);
        auto pdr = decode_debug_state_resp(pmsg.reply.bytes());
        ASSERT_TRUE(pdr.is_ok());
        EXPECT_TRUE(pdr.value().paused);

        const keel::u32 cont_req_id = req_id++;
        DebugStepRequest cont;
        cont.action = WireDebugAction::Continue;
        cont.stop_on_error = true;
        auto cf = encode_debug_step_req(cont_req_id, cont);
        ASSERT_TRUE(cf.is_ok() && client.send(cf.value()).is_ok());

        keel::sleep_ms(80ULL);
        const keel::u32 cancel_id = req_id++;
        ASSERT_TRUE(client.send(keel::to_underlying(IdeMsgType::CancelReq), cancel_id).is_ok());

        bool saw_cancel_pong = false;
        bool saw_cont_done = false;
        const keel::u64 deadline_ns = keel::monotonic_ns() + 10000ULL * 1000000ULL;
        while ((!saw_cancel_pong || !saw_cont_done) && keel::monotonic_ns() < deadline_ns) {
            auto rx = client.recv_timeout(2000ULL);
            ASSERT_TRUE(rx.is_ok());
            const IdeMsgType mt = static_cast<IdeMsgType>(rx.value().msg_type);
            if (mt == IdeMsgType::PongResp && rx.value().request_id == cancel_id) {
                saw_cancel_pong = true;
            } else if (mt == IdeMsgType::DebugStateResp && rx.value().request_id == cont_req_id) {
                auto cdr = decode_debug_state_resp(rx.value().bytes());
                ASSERT_TRUE(cdr.is_ok());
                EXPECT_FALSE(cdr.value().paused);
                EXPECT_TRUE(cdr.value().cancelled);
                EXPECT_TRUE(cdr.value().error_msg.empty());
                saw_cont_done = true;
            }
        }
        EXPECT_TRUE(saw_cancel_pong);
        EXPECT_TRUE(saw_cont_done);
    }

    // 4) Run Section (first_line > 1 + context_code with trailing local function) pauses at exact 1-based line.
    {
        const keel::String sec_file = keel::path_join(dir.as_ref(), "sec_worker.m");
        const keel::StringRef full_src =
            "%% Sec 1\n"                     // 1
            "s0 = 1;\n"                      // 2
            "%% Sec 2\n"                     // 3
            "v = loc_double(6);\n"           // 4
            "w = v + 2;\n"                   // 5
            "function y = loc_double(x)\n"   // 6
            "y = x * 2;\n"                   // 7
            "end\n";                         // 8
        const keel::StringRef sec2_src =
            "%% Sec 2\n"                     // 3
            "v = loc_double(6);\n"           // 4
            "w = v + 2;\n";                  // 5
        ASSERT_TRUE(keel::fs_write_text(sec_file.as_ref(), full_src).is_ok());

        SyncBreakpointsRequest sb;
        sb.breakpoints.push_back(WireBreakpoint{sec_file.clone(), 5u, {}});
        sb.stop_on_error = false;
        auto sf = encode_sync_breakpoints_req(req_id++, sb);
        ASSERT_TRUE(sf.is_ok() && client.send(sf.value()).is_ok());

        DebugStartRequest dreq;
        dreq.code = keel::String::from(sec2_src);
        dreq.first_line = 3u;
        dreq.context_code = keel::String::from(full_src);
        dreq.script_dir = dir.clone();
        dreq.script_file = sec_file.clone();
        dreq.file_breakpoints.push_back(WireBreakpoint{sec_file.clone(), 5u, {}});
        auto df = encode_debug_start_req(req_id, dreq);
        ASSERT_TRUE(df.is_ok() && client.send(df.value()).is_ok());

        auto pmsg = waitForResponse(client, req_id++, IdeMsgType::DebugStateResp, 10000ULL);
        auto pdr = decode_debug_state_resp(pmsg.reply.bytes());
        ASSERT_TRUE(pdr.is_ok());
        EXPECT_TRUE(pdr.value().paused);
        EXPECT_EQ(pdr.value().line, 5u);

        DebugStepRequest cont;
        cont.action = WireDebugAction::Continue;
        auto cf = encode_debug_step_req(req_id, cont);
        ASSERT_TRUE(cf.is_ok() && client.send(cf.value()).is_ok());
        auto cmsg = waitForResponse(client, req_id++, IdeMsgType::DebugStateResp, 10000ULL);
        auto cdr = decode_debug_state_resp(cmsg.reply.bytes());
        ASSERT_TRUE(cdr.is_ok());
        EXPECT_FALSE(cdr.value().paused);
        EXPECT_TRUE(cdr.value().error_msg.empty()) << cdr.value().error_msg.c_str();
    }

    ASSERT_TRUE(client.send(keel::to_underlying(IdeMsgType::ShutdownReq), req_id).is_ok());
    (void)waitForResponse(client, req_id++, IdeMsgType::PongResp);
    thr.value().join();
    keel::discard(keel::fs_remove_all(dir.as_ref()));
}

TEST(IdeSessionTest, LiveDrawnowStreamingAndMidEvalInteractivity) {
    auto pair_res = keel::ipc::IpcChannel::create_pair({.magic = kIdeMagic});
    ASSERT_TRUE(pair_res.is_ok());
    keel::ipc::IpcChannel client = keel::move(pair_res.value().first);
    keel::ipc::IpcChannel server = keel::move(pair_res.value().second);

    IdeSession session(&numkit::test_support::installIdeTestModules);
    auto thr = keel::Thread::spawn([&]() {
        (void)session.runBlocking(server);
    }, "nk-live-fig-test");
    ASSERT_TRUE(thr.is_ok());

    keel::u32 req_id = 1u;

    // Invalid drawnow modifier errors cleanly without breaking the session.
    {
        EvalRequest bad;
        bad.code = keel::String::from("drawnow('bogus_option');");
        auto bf = encode_eval_req(req_id, bad);
        ASSERT_TRUE(bf.is_ok() && client.send(bf.value()).is_ok());
        auto bmsg = waitForResponse(client, req_id++, IdeMsgType::EvalResp, 5000ULL);
        auto bresp = decode_eval_resp(bmsg.reply.bytes());
        ASSERT_TRUE(bresp.is_ok());
        EXPECT_FALSE(bresp.value().ok);
        EXPECT_EQ(bresp.value().error_id, "numkit:drawnow:InvalidOption");
    }

    // Start a live animation loop that creates a figure, updates CData, calls drawnow & pause.
    EvalRequest live;
    live.code = keel::String::from(
        "f = figure('Name', 'LiveTest');\n"
        "M = zeros(4, 4);\n"
        "h = imagesc(M);\n"
        "drawnow;\n"
        "for k = 1:25\n"
        "    M(1, 1) = k;\n"
        "    set(h, 'CData', M);\n"
        "    drawnow('limitrate');\n"
        "    pause(0.025);\n"
        "end\n"
        "drawnow('nocallbacks');\n"
    );
    auto lf = encode_eval_req(req_id, live);
    ASSERT_TRUE(lf.is_ok() && client.send(lf.value()).is_ok());
    const keel::u32 live_eval_id = req_id++;

    bool saw_pushed_list = false;
    bool saw_pushed_view = false;
    bool saw_eval_done = false;
    bool sent_mid_interact = false;
    bool saw_mid_interact_resp = false;
    keel::i32 fig_id = -1;
    keel::u32 interact_req_id = 0u;
    keel::u64 ack_seq = 0u;
    keel::f64 max_seen_cmax = -1.0;

    const keel::u64 deadline = keel::monotonic_ns() + 10000000000ULL;
    while ((!saw_eval_done || !saw_mid_interact_resp) && keel::monotonic_ns() < deadline) {
        auto rx = client.try_recv();
        ASSERT_TRUE(rx.is_ok());
        if (!rx.value().has_value()) {
            keel::sleep_ms(2u);
            continue;
        }
        const keel::ipc::Frame& fr = rx.value().value();
        const IdeMsgType mt = static_cast<IdeMsgType>(fr.msg_type);
        if (mt == IdeMsgType::FigureListResp && fr.request_id == 0u) {
            auto fl = decode_figure_list_resp(fr.bytes());
            ASSERT_TRUE(fl.is_ok());
            if (!fl.value().figures.empty()) {
                saw_pushed_list = true;
                fig_id = fl.value().current_figure_id;
            }
        } else if (mt == IdeMsgType::FigureViewResp && fr.request_id == 0u) {
            auto vr = decode_figure_view_resp(fr.bytes());
            ASSERT_TRUE(vr.is_ok());
            if (vr.value().ok && !vr.value().axes.empty() && !vr.value().axes[0].series.empty()) {
                saw_pushed_view = true;
                const auto& ser = vr.value().axes[0].series[0];
                if (!ser.image_pixels.empty()) {
                    max_seen_cmax = keel::max(max_seen_cmax, ser.c_max);
                }
                auto ack = encode_figure_frame_ack_req(req_id++, ++ack_seq);
                if (ack.is_ok()) keel::discard(client.send(ack.value()));
            }
            if (!sent_mid_interact && !saw_eval_done && fig_id > 0) {
                FigureInteractRequest ireq;
                ireq.kind = FigureInteractKind::ActivateFigure;
                ireq.fig_node_id = fig_id;
                interact_req_id = req_id++;
                auto irf = encode_figure_interact_req(interact_req_id, ireq);
                ASSERT_TRUE(irf.is_ok() && client.send(irf.value()).is_ok());
                sent_mid_interact = true;
            }
        } else if (mt == IdeMsgType::FigureInteractResp && fr.request_id == interact_req_id) {
            auto ir = decode_figure_interact_resp(fr.bytes());
            ASSERT_TRUE(ir.is_ok());
            EXPECT_TRUE(ir.value().ok);
            saw_mid_interact_resp = true;
        } else if (mt == IdeMsgType::EvalResp && fr.request_id == live_eval_id) {
            auto er = decode_eval_resp(fr.bytes());
            ASSERT_TRUE(er.is_ok());
            EXPECT_TRUE(er.value().ok) << er.value().error_msg.c_str();
            saw_eval_done = true;
            if (!sent_mid_interact) {
                saw_mid_interact_resp = true;
            }
        }
    }

    EXPECT_TRUE(saw_pushed_list);
    EXPECT_TRUE(saw_pushed_view);
    EXPECT_TRUE(saw_eval_done);
    EXPECT_TRUE(sent_mid_interact);
    EXPECT_TRUE(saw_mid_interact_resp);
    EXPECT_DOUBLE_EQ(max_seen_cmax, 25.0);

    ASSERT_TRUE(client.send(keel::to_underlying(IdeMsgType::ShutdownReq), req_id).is_ok());
    (void)waitForResponse(client, req_id++, IdeMsgType::PongResp);
    thr.value().join();
}

TEST(IdeSessionTest, DebugSessionLiveStdoutAndCoherentBackpressure) {
    auto pair_res = keel::ipc::IpcChannel::create_pair({.magic = kIdeMagic});
    ASSERT_TRUE(pair_res.is_ok());
    keel::ipc::IpcChannel client = keel::move(pair_res.value().first);
    keel::ipc::IpcChannel server = keel::move(pair_res.value().second);

    IdeSession session(&numkit::test_support::installIdeTestModules);
    auto thr = keel::Thread::spawn([&]() {
        (void)session.runBlocking(server);
    }, "nk-dbg-live-test");
    ASSERT_TRUE(thr.is_ok());

    keel::u32 req_id = 1u;

    // 1. Enable Stop on Error so EvalReq executes inside DebugSession.
    {
        SyncBreakpointsRequest sb;
        sb.stop_on_error = true;
        auto sbf = encode_sync_breakpoints_req(req_id++, sb);
        ASSERT_TRUE(sbf.is_ok() && client.send(sbf.value()).is_ok());
    }
    // Synchronize via Ping/Pong so reader thread processes SyncBreakpointsReq before EvalReq.
    ASSERT_TRUE(client.send(keel::to_underlying(IdeMsgType::PingReq), req_id).is_ok());
    (void)waitForResponse(client, req_id++, IdeMsgType::PongResp);

    // Run live stdout + drawnow loop inside DebugSession.
    EvalRequest dbg_live;
    dbg_live.code = keel::String::from(
        "fprintf('LIVE_BANNER\\n');\n"
        "f = figure('Name', 'DbgLive');\n"
        "M = zeros(4, 4);\n"
        "h = imagesc(M);\n"
        "drawnow;\n"
        "for k = 1:8\n"
        "    M(1, 1) = k;\n"
        "    set(h, 'CData', M);\n"
        "    drawnow;\n"
        "    pause(0.025);\n"
        "end\n"
    );
    auto dlf = encode_eval_req(req_id, dbg_live);
    ASSERT_TRUE(dlf.is_ok() && client.send(dlf.value()).is_ok());
    const keel::u32 dbg_eval_id = req_id++;

    bool saw_stdout_before_done = false;
    bool saw_view_before_done = false;
    bool saw_eval_done = false;
    keel::u64 ack_seq = 0u;
    keel::f64 last_cmax = -1.0;

    const keel::u64 deadline1 = keel::monotonic_ns() + 10000000000ULL;
    while (!saw_eval_done && keel::monotonic_ns() < deadline1) {
        auto rx = client.try_recv();
        ASSERT_TRUE(rx.is_ok());
        if (!rx.value().has_value()) {
            keel::sleep_ms(2u);
            continue;
        }
        const keel::ipc::Frame& fr = rx.value().value();
        const IdeMsgType mt = static_cast<IdeMsgType>(fr.msg_type);
        if (mt == IdeMsgType::StdoutChunkEvt) {
            auto evt = decode_stdout_chunk(fr.bytes());
            if (evt.is_ok() && evt.value().text.as_ref().find("LIVE_BANNER") != keel::kInvalidIndex) {
                saw_stdout_before_done = true;
            }
        } else if (mt == IdeMsgType::FigureViewResp && fr.request_id == 0u) {
            auto vr = decode_figure_view_resp(fr.bytes());
            ASSERT_TRUE(vr.is_ok());
            if (vr.value().ok && !vr.value().axes.empty() && !vr.value().axes[0].series.empty()) {
                saw_view_before_done = true;
                last_cmax = vr.value().axes[0].series[0].c_max;
                auto ack = encode_figure_frame_ack_req(req_id++, ++ack_seq);
                if (ack.is_ok()) keel::discard(client.send(ack.value()));
            }
        } else if (mt == IdeMsgType::EvalResp && fr.request_id == dbg_eval_id) {
            auto er = decode_eval_resp(fr.bytes());
            ASSERT_TRUE(er.is_ok());
            EXPECT_TRUE(er.value().ok) << er.value().error_msg.c_str();
            saw_eval_done = true;
        }
    }

    EXPECT_TRUE(saw_stdout_before_done);
    EXPECT_TRUE(saw_view_before_done);
    EXPECT_TRUE(saw_eval_done);
    EXPECT_DOUBLE_EQ(last_cmax, 8.0);

    // 2. Coherent backpressure: disable Stop on Error, do NOT send ACKs during the loop.
    {
        SyncBreakpointsRequest sb;
        sb.stop_on_error = false;
        auto sbf = encode_sync_breakpoints_req(req_id++, sb);
        ASSERT_TRUE(sbf.is_ok() && client.send(sbf.value()).is_ok());
    }
    ASSERT_TRUE(client.send(keel::to_underlying(IdeMsgType::PingReq), req_id).is_ok());
    (void)waitForResponse(client, req_id++, IdeMsgType::PongResp);

    EvalRequest bp_eval;
    bp_eval.code = keel::String::from(
        "for k = 9:20\n"
        "    M(1, 1) = k;\n"
        "    set(h, 'CData', M);\n"
        "    drawnow;\n"
        "    pause(0.02);\n"
        "end\n"
    );
    auto bpf = encode_eval_req(req_id, bp_eval);
    ASSERT_TRUE(bpf.is_ok() && client.send(bpf.value()).is_ok());
    const keel::u32 bp_eval_id = req_id++;

    keel::u64 list_gen_mid = 0u;
    keel::u64 view_gen_mid = 0u;
    keel::u32 mid_list_pushes = 0u;
    keel::u32 mid_view_pushes = 0u;
    keel::f64 final_cmax = -1.0;
    bool bp_done = false;
    const keel::u64 deadline2 = keel::monotonic_ns() + 10000000000ULL;
    while (!bp_done && keel::monotonic_ns() < deadline2) {
        auto rx = client.try_recv();
        ASSERT_TRUE(rx.is_ok());
        if (!rx.value().has_value()) {
            keel::sleep_ms(2u);
            continue;
        }
        const keel::ipc::Frame& fr = rx.value().value();
        const IdeMsgType mt = static_cast<IdeMsgType>(fr.msg_type);
        if (mt == IdeMsgType::FigureListResp && fr.request_id == 0u) {
            auto fl = decode_figure_list_resp(fr.bytes());
            ASSERT_TRUE(fl.is_ok());
            list_gen_mid = fl.value().scene_generation;
            ++mid_list_pushes;
        } else if (mt == IdeMsgType::FigureViewResp && fr.request_id == 0u) {
            auto vr = decode_figure_view_resp(fr.bytes());
            ASSERT_TRUE(vr.is_ok());
            view_gen_mid = vr.value().scene_generation;
            ++mid_view_pushes;
            if (vr.value().ok && !vr.value().axes.empty() && !vr.value().axes[0].series.empty()) {
                final_cmax = vr.value().axes[0].series[0].c_max;
            }
        } else if (mt == IdeMsgType::EvalResp && fr.request_id == bp_eval_id) {
            auto er = decode_eval_resp(fr.bytes());
            ASSERT_TRUE(er.is_ok());
            EXPECT_TRUE(er.value().ok) << er.value().error_msg.c_str();
            bp_done = true;
        }
    }

    EXPECT_TRUE(bp_done);
    // Backpressure capped mid-eval pushes to <= 2 + 1 final guaranteed flush at eval end.
    EXPECT_LE(mid_view_pushes, 3u);
    // FigureListResp never outran FigureViewResp at the final coherent flush.
    EXPECT_EQ(list_gen_mid, view_gen_mid);
    EXPECT_GE(mid_list_pushes, 1u);
    EXPECT_DOUBLE_EQ(final_cmax, 20.0);

    // 3. No duplicate FigureListResp on consecutive push cycles & dead axes overrides pruned after clf.
    {
        ASSERT_TRUE(client.send(keel::to_underlying(IdeMsgType::GetFigureListReq), req_id).is_ok());
        auto fl_msg = waitForResponse(client, req_id++, IdeMsgType::FigureListResp);
        auto fl_dec = decode_figure_list_resp(fl_msg.reply.bytes());
        ASSERT_TRUE(fl_dec.is_ok() && !fl_dec.value().figures.empty());
        const keel::i32 fid = fl_dec.value().figures[0u].node_id;

        FigureViewRequest vreq;
        vreq.fig_node_id = fid;
        vreq.viewport_w_px = 800u;
        vreq.viewport_h_px = 600u;
        auto vf = encode_figure_view_req(req_id, vreq);
        ASSERT_TRUE(vf.is_ok() && client.send(vf.value()).is_ok());
        auto v_msg = waitForResponse(client, req_id++, IdeMsgType::FigureViewResp);
        auto v_dec = decode_figure_view_resp(v_msg.reply.bytes());
        ASSERT_TRUE(v_dec.is_ok() && !v_dec.value().axes.empty());
        const keel::i32 old_ax = v_dec.value().axes[0u].node_id;

        // Register a zoom override on old_ax.
        WireAxesViewOverride ov;
        ov.axes_node_id = old_ax;
        ov.has_xlim = true;
        ov.x_lo = 1.5;
        ov.x_hi = 2.5;
        vreq.overrides.push_back(ov);
        auto vf2 = encode_figure_view_req(req_id, vreq);
        ASSERT_TRUE(vf2.is_ok() && client.send(vf2.value()).is_ok());
        (void)waitForResponse(client, req_id++, IdeMsgType::FigureViewResp);

        // Run clf + re-plot -> stale old_ax override must be pruned and only one FigureListResp sent at eval end.
        EvalRequest clf_ev;
        clf_ev.code = keel::String::from("clf; plot(1:5, 1:5); drawnow;");
        auto clf_f = encode_eval_req(req_id, clf_ev);
        ASSERT_TRUE(clf_f.is_ok() && client.send(clf_f.value()).is_ok());
        const keel::u32 clf_eval_id = req_id++;

        keel::u32 list_pushes_for_gen = 0u;
        keel::u64 last_gen = 0u;
        bool clf_done = false;
        const keel::u64 dl = keel::monotonic_ns() + 10000000000ULL;
        while (!clf_done && keel::monotonic_ns() < dl) {
            auto rx = client.try_recv();
            ASSERT_TRUE(rx.is_ok());
            if (!rx.value().has_value()) {
                keel::sleep_ms(2u);
                continue;
            }
            const keel::ipc::Frame& fr = rx.value().value();
            const IdeMsgType mt = static_cast<IdeMsgType>(fr.msg_type);
            if (mt == IdeMsgType::FigureListResp && fr.request_id == 0u) {
                auto fl2 = decode_figure_list_resp(fr.bytes());
                ASSERT_TRUE(fl2.is_ok());
                if (fl2.value().scene_generation == last_gen) {
                    ++list_pushes_for_gen;
                } else {
                    last_gen = fl2.value().scene_generation;
                    list_pushes_for_gen = 1u;
                }
            } else if (mt == IdeMsgType::EvalResp && fr.request_id == clf_eval_id) {
                clf_done = true;
            }
        }
        EXPECT_TRUE(clf_done);
        EXPECT_LE(list_pushes_for_gen, 1u);
    }

    ASSERT_TRUE(client.send(keel::to_underlying(IdeMsgType::ShutdownReq), req_id).is_ok());
    (void)waitForResponse(client, req_id++, IdeMsgType::PongResp);
    thr.value().join();
}

TEST(IdeSessionTest, Hdf5StreamingInspectorGroupsJsonCompoundAndHyperslabTiles)
{
    auto tmp_dir_res = keel::fs_create_temp_dir("numkit_ide_h5_");
    ASSERT_TRUE(tmp_dir_res.is_ok());
    const keel::String tmp_dir = keel::path_normalize(tmp_dir_res.value());
    const keel::String h5_file = keel::path_normalize(keel::path_join(tmp_dir.as_ref(), "sample_nde.nde"));
    const InspectRoot h5_root = InspectRoot::dataFile(h5_file.as_ref());

    keel::ipc::ChannelOptions opts{};
    opts.magic = kIdeMagic;
    auto pair = keel::ipc::IpcChannel::create_pair(opts);
    ASSERT_TRUE(pair.is_ok());
    keel::ipc::IpcChannel client = keel::move(pair.value().first);
    keel::ipc::IpcChannel server = keel::move(pair.value().second);

    IdeSession session(&numkit::test_support::installIdeTestModules);
    auto thr = keel::Thread::spawn([&]() {
        (void)session.runBlocking(server);
    }, "ide-test-h5");
    ASSERT_TRUE(thr.is_ok());

    keel::u32 req_id = 1u;

    // Build a synthetic .nde/HDF5 file using engine builtins (JSON /Properties + 3D single /Public/Vol + attr)
    {
        EvalRequest mk;
        mk.code = keel::format(
            "fp = '{}'; "
            "h5create(fp, '/Properties', [1 1], 'Datatype', 'string'); "
            "h5write(fp, '/Properties', string('{{\"file\":{{\"formatVersion\":\"4.2.0\"}}}}')); "
            "vol = single(zeros(32, 20, 5)); "
            "for p = 1:5; for c = 1:20; for r = 1:32; vol(r, c, p) = single(r + 100*c + 10000*p); end; end; end; "
            "h5create(fp, '/Public/Vol', [32 20 5], 'Datatype', 'single'); "
            "h5write(fp, '/Public/Vol', vol); "
            "h5writeatt(fp, '/Public/Vol', 'unit', 'Percent'); "
            "clear vol;",
            h5_file
        );
        ASSERT_TRUE(client.send(encode_eval_req(req_id, mk).value()).is_ok());
        auto ev = waitForResponse(client, req_id++, IdeMsgType::EvalResp, 10000ULL);
        auto ed = decode_eval_resp(ev.reply.bytes());
        ASSERT_TRUE(ed.is_ok());
        ASSERT_TRUE(ed.value().ok) << ed.value().error_msg.c_str();
    }

    // 1. Root inspection exposes clean names with typed StepKind (ChildNode & DecodedView, zero magic prefixes)
    {
        InspectPathRequest ireq;
        ireq.root = h5_root.clone();
        ASSERT_TRUE(client.send(encode_inspect_path_req(req_id, ireq).value()).is_ok());
        auto msg = waitForResponse(client, req_id++, IdeMsgType::InspectPathResp);
        auto dec = decode_inspect_path_resp(msg.reply.bytes());
        ASSERT_TRUE(dec.is_ok());
        EXPECT_EQ(dec.value().node_kind, InspectNodeKind::StructScalar);
        EXPECT_TRUE(dec.value().read_only);
        EXPECT_TRUE(dec.value().can_import_to_workspace);
        EXPECT_TRUE(dec.value().children_can_import);
        EXPECT_EQ(dec.value().primary_column, InspectPrimaryColumn::Children);
        bool saw_public = false;
        bool saw_props_raw = false;
        bool saw_props_json = false;
        for (keel::usize i = 0u; i < dec.value().children.size(); ++i) {
            const WorkspaceVarEntry& ch = dec.value().children[i];
            if (ch.name == "Public" && ch.step_kind == StepKind::ChildNode) saw_public = true;
            if (ch.name == "Properties" && ch.step_kind == StepKind::ChildNode) saw_props_raw = true;
            if (ch.name == "Properties" && ch.step_kind == StepKind::DecodedView) saw_props_json = true;
        }
        EXPECT_TRUE(saw_public);
        EXPECT_TRUE(saw_props_raw);
        EXPECT_TRUE(saw_props_json);
    }

    // 2. Drill into DecodedView("Properties") -> Field("file") -> formatVersion
    {
        InspectPathRequest ireq;
        ireq.root = h5_root.clone();
        ireq.path.push_back(InspectStep{StepKind::DecodedView, 0u, keel::String::from("Properties")});
        ireq.path.push_back(InspectStep{StepKind::Field, 0u, keel::String::from("file")});
        ASSERT_TRUE(client.send(encode_inspect_path_req(req_id, ireq).value()).is_ok());
        auto msg = waitForResponse(client, req_id++, IdeMsgType::InspectPathResp);
        auto dec = decode_inspect_path_resp(msg.reply.bytes());
        ASSERT_TRUE(dec.is_ok());
        ASSERT_EQ(dec.value().node_kind, InspectNodeKind::StructScalar);
        ASSERT_EQ(dec.value().children.size(), 1u);
        EXPECT_EQ(dec.value().children[0u].name, "formatVersion");
        EXPECT_TRUE(dec.value().children[0u].preview.contains("4.2.0"));
    }

    // 3. Drill into ChildNode("Public") -> ChildNode("Vol") -> MatrixOrScalar [32 x 20 x 5] single
    {
        InspectPathRequest ireq;
        ireq.root = h5_root.clone();
        ireq.path.push_back(InspectStep{StepKind::ChildNode, 0u, keel::String::from("Public")});
        ireq.path.push_back(InspectStep{StepKind::ChildNode, 0u, keel::String::from("Vol")});
        ASSERT_TRUE(client.send(encode_inspect_path_req(req_id, ireq).value()).is_ok());
        auto msg = waitForResponse(client, req_id++, IdeMsgType::InspectPathResp);
        auto dec = decode_inspect_path_resp(msg.reply.bytes());
        ASSERT_TRUE(dec.is_ok());
        EXPECT_EQ(dec.value().node_kind, InspectNodeKind::MatrixOrScalar);
        EXPECT_EQ(dec.value().self_meta.dtype, WireDType::Float32);
        ASSERT_EQ(dec.value().self_meta.dims.size(), 3u);
        EXPECT_EQ(dec.value().self_meta.dims[0u], 32u);
        EXPECT_EQ(dec.value().self_meta.dims[1u], 20u);
        EXPECT_EQ(dec.value().self_meta.dims[2u], 5u);
    }

    // 4. Stream sub-tile on page 2 (1-based p=3) and verify exact values
    {
        VarTileRequest treq;
        treq.root = h5_root.clone();
        treq.path.push_back(InspectStep{StepKind::ChildNode, 0u, keel::String::from("Public")});
        treq.path.push_back(InspectStep{StepKind::ChildNode, 0u, keel::String::from("Vol")});
        treq.row0 = 10u;
        treq.col0 = 5u;
        treq.rows = 6u;
        treq.cols = 4u;
        treq.page = 2u;
        ASSERT_TRUE(client.send(encode_var_tile_req(req_id, treq).value()).is_ok());
        auto msg = waitForResponse(client, req_id++, IdeMsgType::VarTileResp);
        auto dec = decode_var_tile_resp(msg.reply.bytes());
        ASSERT_TRUE(dec.is_ok());
        const VarTileResponse& tr = dec.value();
        EXPECT_EQ(tr.dtype, WireDType::Float32);
        EXPECT_EQ(tr.tile_rows, 6u);
        EXPECT_EQ(tr.tile_cols, 4u);
        const keel::f32* fdata = reinterpret_cast<const keel::f32*>(tr.raw_bytes.data());
        ASSERT_EQ(tr.raw_bytes.size(), 24u * sizeof(keel::f32));
        for (keel::u32 c = 0u; c < 4u; ++c) {
            for (keel::u32 r = 0u; r < 6u; ++r) {
                const keel::f32 expected = keel::as<keel::f32>((10u + r + 1u) + 100u * (5u + c + 1u) + 10000u * 3u);
                EXPECT_FLOAT_EQ(fdata[c * 6u + r], expected);
            }
        }
    }

    // 5. Transposed slice (row_dim=2, col_dim=0, fixed dim 1 index = 3 -> 1-based c=4)
    {
        VarTileRequest treq;
        treq.root = h5_root.clone();
        treq.path.push_back(InspectStep{StepKind::ChildNode, 0u, keel::String::from("Public")});
        treq.path.push_back(InspectStep{StepKind::ChildNode, 0u, keel::String::from("Vol")});
        treq.slice.row_dim = 2u;
        treq.slice.col_dim = 0u;
        treq.slice.indices.push_back(0u);
        treq.slice.indices.push_back(3u);
        treq.slice.indices.push_back(0u);
        treq.row0 = 0u;
        treq.col0 = 0u;
        treq.rows = 5u;
        treq.cols = 3u;
        ASSERT_TRUE(client.send(encode_var_tile_req(req_id, treq).value()).is_ok());
        auto msg = waitForResponse(client, req_id++, IdeMsgType::VarTileResp);
        auto dec = decode_var_tile_resp(msg.reply.bytes());
        ASSERT_TRUE(dec.is_ok());
        const VarTileResponse& tr = dec.value();
        EXPECT_EQ(tr.tile_rows, 5u);
        EXPECT_EQ(tr.tile_cols, 3u);
        const keel::f32* fdata = reinterpret_cast<const keel::f32*>(tr.raw_bytes.data());
        for (keel::u32 c = 0u; c < 3u; ++c) {
            for (keel::u32 r = 0u; r < 5u; ++r) {
                const keel::f32 expected = keel::as<keel::f32>((c + 1u) + 100u * 4u + 10000u * (r + 1u));
                EXPECT_FLOAT_EQ(fdata[c * 5u + r], expected);
            }
        }
    }

    // 6. Stats on page 2 (1-based p=3 -> min = 30101, max = 32032)
    {
        VarStatsRequest sreq;
        sreq.root = h5_root.clone();
        sreq.path.push_back(InspectStep{StepKind::ChildNode, 0u, keel::String::from("Public")});
        sreq.path.push_back(InspectStep{StepKind::ChildNode, 0u, keel::String::from("Vol")});
        sreq.page = 2;
        sreq.scope = VarStatsScope::BasicOnly;
        ASSERT_TRUE(client.send(encode_var_stats_req(req_id, sreq).value()).is_ok());
        auto msg = waitForResponse(client, req_id++, IdeMsgType::VarStatsResp);
        auto dec = decode_var_stats_resp(msg.reply.bytes());
        ASSERT_TRUE(dec.is_ok());
        EXPECT_TRUE(dec.value().stats.has_basic);
        EXPECT_DOUBLE_EQ(dec.value().stats.min_val, 30101.0);
        EXPECT_DOUBLE_EQ(dec.value().stats.max_val, 32032.0);
    }

    // 7. Direct C++ ImportInspectedNodeReq imports dataset into Workspace without string-built eval
    {
        ImportInspectedNodeRequest imp;
        imp.root = h5_root.clone();
        imp.path.push_back(InspectStep{StepKind::ChildNode, 0u, keel::String::from("Public")});
        imp.path.push_back(InspectStep{StepKind::ChildNode, 0u, keel::String::from("Vol")});
        ASSERT_TRUE(client.send(encode_import_inspected_node_req(req_id, imp).value()).is_ok());
        auto msg = waitForResponse(client, req_id++, IdeMsgType::ImportInspectedNodeResp);
        auto dec = decode_import_inspected_node_resp(msg.reply.bytes());
        ASSERT_TRUE(dec.is_ok());
        EXPECT_TRUE(dec.value().ok) << dec.value().error_msg.c_str();
        ASSERT_EQ(dec.value().imported_vars.size(), 1u);
        EXPECT_EQ(dec.value().imported_vars[0u], "Vol");
        ASSERT_TRUE(msg.workspace.has_value());
        EXPECT_NE(findVar(*msg.workspace, "Vol"), nullptr);
    }

    // 8. Mutations on DataFile roots are rejected cleanly as read-only
    {
        MutateVarRequest mreq;
        mreq.kind = MutateKind::DeleteVar;
        mreq.root = h5_root.clone();
        ASSERT_TRUE(client.send(encode_mutate_var_req(req_id, mreq).value()).is_ok());
        auto msg = waitForResponse(client, req_id++, IdeMsgType::MutateVarResp);
        auto dec = decode_mutate_var_resp(msg.reply.bytes());
        ASSERT_TRUE(dec.is_ok());
        EXPECT_FALSE(dec.value().ok);
        EXPECT_TRUE(dec.value().error_msg.contains("read-only"));
    }

    // 9. Real compound ECA 4.3 .nde file check (when present locally)
    if (keel::fs_is_file("C:/Users/User/Data/NDT/ndeformat/Subsurface_ECA_18kHz-4.3.nde")) {
        const InspectRoot eca_root = InspectRoot::dataFile("C:/Users/User/Data/NDT/ndeformat/Subsurface_ECA_18kHz-4.3.nde");
        InspectPathRequest ireq;
        ireq.root = eca_root.clone();
        ireq.path.push_back(InspectStep{StepKind::ChildNode, 0u, keel::String::from("Public")});
        ireq.path.push_back(InspectStep{StepKind::ChildNode, 0u, keel::String::from("Groups")});
        ireq.path.push_back(InspectStep{StepKind::ChildNode, 0u, keel::String::from("0")});
        ireq.path.push_back(InspectStep{StepKind::ChildNode, 0u, keel::String::from("Datasets")});
        ireq.path.push_back(InspectStep{StepKind::ChildNode, 0u, keel::String::from("0-Impedance")});
        ASSERT_TRUE(client.send(encode_inspect_path_req(req_id, ireq).value()).is_ok());
        auto imsg = waitForResponse(client, req_id++, IdeMsgType::InspectPathResp);
        auto idec = decode_inspect_path_resp(imsg.reply.bytes());
        ASSERT_TRUE(idec.is_ok());
        EXPECT_EQ(idec.value().node_kind, InspectNodeKind::StructScalar);
        bool saw_r = false;
        bool saw_i = false;
        for (keel::usize ci = 0u; ci < idec.value().children.size(); ++ci) {
            if (idec.value().children[ci].name == "r") saw_r = true;
            if (idec.value().children[ci].name == "i") saw_i = true;
        }
        EXPECT_TRUE(saw_r);
        EXPECT_TRUE(saw_i);

        VarTileRequest treq;
        treq.root = eca_root.clone();
        for (keel::usize pi = 0u; pi < ireq.path.size(); ++pi) {
            treq.path.push_back(ireq.path[pi].clone());
        }
        treq.path.push_back(InspectStep{StepKind::Field, 0u, keel::String::from("r")});
        treq.rows = 16u;
        treq.cols = 8u;
        ASSERT_TRUE(client.send(encode_var_tile_req(req_id, treq).value()).is_ok());
        auto tmsg = waitForResponse(client, req_id++, IdeMsgType::VarTileResp);
        auto tdec = decode_var_tile_resp(tmsg.reply.bytes());
        ASSERT_TRUE(tdec.is_ok());
        EXPECT_EQ(tdec.value().dtype, WireDType::Int32);
        EXPECT_EQ(tdec.value().tile_rows, 16u);
        EXPECT_EQ(tdec.value().tile_cols, 8u);
    }

    // 10. Real 261 MB TFM raster .nde streaming tile check (when present locally)
    if (keel::fs_is_file("C:/Users/User/Data/NDT/ndeformat/CFRP_Plate_TFM-Raster_sk90-4.2.nde")) {
        const InspectRoot tfm_root = InspectRoot::dataFile("C:/Users/User/Data/NDT/ndeformat/CFRP_Plate_TFM-Raster_sk90-4.2.nde");
        VarTileRequest treq;
        treq.root = tfm_root.clone();
        treq.path.push_back(InspectStep{StepKind::ChildNode, 0u, keel::String::from("Public")});
        treq.path.push_back(InspectStep{StepKind::ChildNode, 0u, keel::String::from("Groups")});
        treq.path.push_back(InspectStep{StepKind::ChildNode, 0u, keel::String::from("1")});
        treq.path.push_back(InspectStep{StepKind::ChildNode, 0u, keel::String::from("Datasets")});
        treq.path.push_back(InspectStep{StepKind::ChildNode, 0u, keel::String::from("0-TfmValue")});
        treq.page = 5u;
        treq.rows = 16u;
        treq.cols = 16u;
        ASSERT_TRUE(client.send(encode_var_tile_req(req_id, treq).value()).is_ok());
        auto tmsg = waitForResponse(client, req_id++, IdeMsgType::VarTileResp);
        auto tdec = decode_var_tile_resp(tmsg.reply.bytes());
        ASSERT_TRUE(tdec.is_ok());
        EXPECT_EQ(tdec.value().dtype, WireDType::Float32);
        EXPECT_EQ(tdec.value().tile_rows, 16u);
        EXPECT_EQ(tdec.value().tile_cols, 16u);
    }

    ASSERT_TRUE(client.send(keel::to_underlying(IdeMsgType::ShutdownReq), req_id).is_ok());
    (void)waitForResponse(client, req_id++, IdeMsgType::PongResp);
    thr.value().join();
    keel::discard(keel::fs_remove_all(tmp_dir.as_ref()));
}

TEST(IdeSessionTest, UnifiedDataFormatsAndMatStreamingInspector)
{
    auto tmp_dir_res = keel::fs_create_temp_dir("numkit_ide_mat_");
    ASSERT_TRUE(tmp_dir_res.is_ok());
    const keel::String tmp_dir = keel::path_normalize(tmp_dir_res.value());
    const keel::String mat7_file = keel::path_normalize(keel::path_join(tmp_dir.as_ref(), "sample_v7.mat"));
    const keel::String mat73_file = keel::path_normalize(keel::path_join(tmp_dir.as_ref(), "sample_v73.mat"));

    keel::ipc::ChannelOptions opts{};
    opts.magic = kIdeMagic;
    auto pair = keel::ipc::IpcChannel::create_pair(opts);
    ASSERT_TRUE(pair.is_ok());
    keel::ipc::IpcChannel client = keel::move(pair.value().first);
    keel::ipc::IpcChannel server = keel::move(pair.value().second);

    IdeSession session(&numkit::test_support::installIdeTestModules);
    auto thr = keel::Thread::spawn([&]() {
        (void)session.runBlocking(server);
    }, "ide-test-mat");
    ASSERT_TRUE(thr.is_ok());

    keel::u32 req_id = 1u;

    // 1. GetDataFormatsReq exposes all Container & Signal formats dynamically
    {
        ASSERT_TRUE(client.send(encode_get_data_formats_req(req_id).value()).is_ok());
        auto msg = waitForResponse(client, req_id++, IdeMsgType::DataFormatsResp);
        auto dec = decode_data_formats_resp(msg.reply.bytes());
        ASSERT_TRUE(dec.is_ok());
        bool saw_mat = false;
        bool saw_nde = false;
        bool saw_wav = false;
        bool saw_flac = false;
        for (keel::usize i = 0u; i < dec.value().formats.size(); ++i) {
            const WireDataFormatInfo& f = dec.value().formats[i];
            if (f.extension == "mat" && f.category == WireDataFormatCategory::Container) saw_mat = true;
            if (f.extension == "nde" && f.category == WireDataFormatCategory::Container) saw_nde = true;
            if (f.extension == "wav" && f.category == WireDataFormatCategory::Signal) saw_wav = true;
            if (f.extension == "flac" && f.category == WireDataFormatCategory::Signal) saw_flac = true;
        }
        EXPECT_TRUE(saw_mat);
        EXPECT_TRUE(saw_nde);
        EXPECT_TRUE(saw_wav);
        EXPECT_TRUE(saw_flac);
    }

    // 2. Save MAT v7 and MAT v7.3 test files, then clear workspace
    {
        EvalRequest mk;
        mk.code = keel::format(
            "A = reshape(1:200, 20, 10); "
            "S = struct('gain', 3.5, 'label', 'sensor'); "
            "Big3D = reshape(single(1:6000), 30, 20, 10); "
            "save('{}', 'A', 'S'); "
            "save('{}', 'Big3D', 'S', '-v7.3'); "
            "clear A S Big3D;",
            mat7_file,
            mat73_file
        );
        ASSERT_TRUE(client.send(encode_eval_req(req_id, mk).value()).is_ok());
        auto ev = waitForResponse(client, req_id++, IdeMsgType::EvalResp, 10000ULL);
        ASSERT_TRUE(decode_eval_resp(ev.reply.bytes()).value().ok);
    }

    // 3. Root TOC inspection on MAT v7 & drill-in + selective single-variable import
    {
        const InspectRoot mat7_root = InspectRoot::dataFile(mat7_file.as_ref());
        InspectPathRequest ireq;
        ireq.root = mat7_root.clone();
        ASSERT_TRUE(client.send(encode_inspect_path_req(req_id, ireq).value()).is_ok());
        auto msg = waitForResponse(client, req_id++, IdeMsgType::InspectPathResp);
        auto dec = decode_inspect_path_resp(msg.reply.bytes());
        ASSERT_TRUE(dec.is_ok());
        EXPECT_EQ(dec.value().primary_column, InspectPrimaryColumn::Variables);
        EXPECT_TRUE(dec.value().read_only);
        EXPECT_TRUE(dec.value().can_import_to_workspace);
        EXPECT_TRUE(dec.value().children_can_import);
        ASSERT_EQ(dec.value().children.size(), 2u);

        // Selective tile fetch on A without loading S into Workspace
        VarTileRequest treq;
        treq.root = mat7_root.clone();
        treq.path.push_back(InspectStep{StepKind::Field, 0u, keel::String::from("A")});
        treq.row0 = 2u;
        treq.col0 = 3u;
        treq.rows = 4u;
        treq.cols = 2u;
        ASSERT_TRUE(client.send(encode_var_tile_req(req_id, treq).value()).is_ok());
        auto tmsg = waitForResponse(client, req_id++, IdeMsgType::VarTileResp);
        auto tdec = decode_var_tile_resp(tmsg.reply.bytes());
        ASSERT_TRUE(tdec.is_ok());
        // Column-major 20x10: (r=2, c=3) => 3*20 + 2 + 1 = 63
        EXPECT_DOUBLE_EQ(readTileElem<keel::f64>(tdec.value(), 0u, 0u), 63.0);

        // Selective import of single variable 'A' into Workspace (must NOT import 'S')
        ImportInspectedNodeRequest imp;
        imp.root = mat7_root.clone();
        imp.path.push_back(InspectStep{StepKind::Field, 0u, keel::String::from("A")});
        ASSERT_TRUE(client.send(encode_import_inspected_node_req(req_id, imp).value()).is_ok());
        auto imsg = waitForResponse(client, req_id++, IdeMsgType::ImportInspectedNodeResp);
        auto idec = decode_import_inspected_node_resp(imsg.reply.bytes());
        ASSERT_TRUE(idec.is_ok());
        EXPECT_TRUE(idec.value().ok);
        ASSERT_TRUE(imsg.workspace.has_value());
        EXPECT_NE(findVar(*imsg.workspace, "A"), nullptr);
        EXPECT_EQ(findVar(*imsg.workspace, "S"), nullptr);
    }

    // 4. Out-of-core HDF5 hyperslab tile on MAT v7.3 3D numeric array
    {
        const InspectRoot mat73_root = InspectRoot::dataFile(mat73_file.as_ref());
        VarTileRequest treq;
        treq.root = mat73_root.clone();
        treq.path.push_back(InspectStep{StepKind::Field, 0u, keel::String::from("Big3D")});
        treq.page = 1u; // 2nd slice (offset = 30*20 = 600)
        treq.row0 = 4u;
        treq.col0 = 2u;
        treq.rows = 3u;
        treq.cols = 3u;
        ASSERT_TRUE(client.send(encode_var_tile_req(req_id, treq).value()).is_ok());
        auto tmsg = waitForResponse(client, req_id++, IdeMsgType::VarTileResp);
        auto tdec = decode_var_tile_resp(tmsg.reply.bytes());
        ASSERT_TRUE(tdec.is_ok());
        EXPECT_EQ(tdec.value().dtype, WireDType::Float32);
        // Column-major 30x20x10: page=1 (600) + col=2 (60) + row=4 + 1 = 665
        EXPECT_FLOAT_EQ(readTileElem<keel::f32>(tdec.value(), 0u, 0u), 665.0f);
    }

    ASSERT_TRUE(client.send(keel::to_underlying(IdeMsgType::ShutdownReq), req_id).is_ok());
    (void)waitForResponse(client, req_id++, IdeMsgType::PongResp);
    thr.value().join();
    keel::discard(keel::fs_remove_all(tmp_dir.as_ref()));
}

TEST(IdeSessionTest, AudioSignalInspectorOverviewWindowSamplesAndImport)
{
    auto tmp_dir_res = keel::fs_create_temp_dir("numkit_ide_wav_");
    ASSERT_TRUE(tmp_dir_res.is_ok());
    const keel::String tmp_dir = keel::path_normalize(tmp_dir_res.value());
    const keel::String wav_file = keel::path_normalize(keel::path_join(tmp_dir.as_ref(), "chirp_stereo.wav"));

    // Write a deterministic 2-channel 16-bit PCM WAV file (48 kHz, 2048 frames)
    {
        constexpr keel::u32 kSampleRate = 48000u;
        constexpr keel::u16 kChannels = 2u;
        constexpr keel::u16 kBits = 16u;
        constexpr keel::u32 kFrames = 2048u;
        constexpr keel::u32 kDataBytes = kFrames * kChannels * (kBits / 8u);
        keel::Array<keel::u8> wav_bytes;
        wav_bytes.reserve(44u + kDataBytes);
        auto putStr4 = [&](const char s[4]) {
            for (keel::usize i = 0u; i < 4u; ++i) wav_bytes.push_back(keel::as<keel::u8>(s[i]));
        };
        auto putU16 = [&](keel::u16 v) {
            wav_bytes.push_back(keel::as<keel::u8>(v & 0xFFu));
            wav_bytes.push_back(keel::as<keel::u8>((v >> 8u) & 0xFFu));
        };
        auto putU32 = [&](keel::u32 v) {
            wav_bytes.push_back(keel::as<keel::u8>(v & 0xFFu));
            wav_bytes.push_back(keel::as<keel::u8>((v >> 8u) & 0xFFu));
            wav_bytes.push_back(keel::as<keel::u8>((v >> 16u) & 0xFFu));
            wav_bytes.push_back(keel::as<keel::u8>((v >> 24u) & 0xFFu));
        };
        putStr4("RIFF");
        putU32(36u + kDataBytes);
        putStr4("WAVE");
        putStr4("fmt ");
        putU32(16u);
        putU16(1u); // PCM
        putU16(kChannels);
        putU32(kSampleRate);
        putU32(kSampleRate * kChannels * (kBits / 8u));
        putU16(kChannels * (kBits / 8u));
        putU16(kBits);
        putStr4("data");
        putU32(kDataBytes);
        for (keel::u32 f = 0u; f < kFrames; ++f) {
            const keel::f64 t = keel::as<keel::f64>(f) / keel::as<keel::f64>(kSampleRate);
            const keel::i16 ch0 = keel::as<keel::i16>(16384.0 * keel::sin(2.0 * keel::kPi * 1000.0 * t));
            const keel::i16 ch1 = keel::as<keel::i16>(8192.0 * keel::cos(2.0 * keel::kPi * 4000.0 * t));
            putU16(keel::as<keel::u16>(ch0));
            putU16(keel::as<keel::u16>(ch1));
        }
        ASSERT_TRUE(keel::fs_write_file(wav_file.as_ref(), wav_bytes.as_ref()).is_ok());
    }

    keel::ipc::ChannelOptions opts{};
    opts.magic = kIdeMagic;
    auto pair = keel::ipc::IpcChannel::create_pair(opts);
    ASSERT_TRUE(pair.is_ok());
    keel::ipc::IpcChannel client = keel::move(pair.value().first);
    keel::ipc::IpcChannel server = keel::move(pair.value().second);

    IdeSession session(&numkit::test_support::installIdeTestModules);
    auto thr = keel::Thread::spawn([&]() {
        (void)session.runBlocking(server);
    }, "ide-test-wav");
    ASSERT_TRUE(thr.is_ok());

    keel::u32 req_id = 1u;
    const InspectRoot wav_root = InspectRoot::dataFile(wav_file.as_ref());

    // 1. Root InspectPath returns InspectNodeKind::Signal + per-channel overview envelope + Samples/Metadata children
    {
        InspectPathRequest ireq;
        ireq.root = wav_root.clone();
        ASSERT_TRUE(client.send(encode_inspect_path_req(req_id, ireq).value()).is_ok());
        auto msg = waitForResponse(client, req_id++, IdeMsgType::InspectPathResp);
        auto dec = decode_inspect_path_resp(msg.reply.bytes());
        ASSERT_TRUE(dec.is_ok());
        EXPECT_EQ(dec.value().node_kind, InspectNodeKind::Signal);
        EXPECT_DOUBLE_EQ(dec.value().signal_meta.sample_rate_hz, 48000.0);
        EXPECT_EQ(dec.value().signal_meta.channels, 2u);
        EXPECT_EQ(dec.value().signal_meta.total_frames, 2048u);
        EXPECT_GT(dec.value().signal_meta.overview_buckets_per_channel, 0u);
        EXPECT_EQ(
            dec.value().signal_meta.overview_buckets.size(),
            keel::as<keel::usize>(2u * dec.value().signal_meta.overview_buckets_per_channel)
        );
        if (!dec.value().signal_meta.overview_buckets.empty()) {
            bool saw_true_rms = false;
            for (keel::usize bi = 0u; bi < dec.value().signal_meta.overview_buckets.size(); ++bi) {
                const auto& b = dec.value().signal_meta.overview_buckets[bi];
                const keel::f32 peak = keel::max(keel::abs(b.min_val), keel::abs(b.max_val));
                EXPECT_GE(b.rms_val, 0.0f);
                EXPECT_LE(b.rms_val, peak + 1e-4f);
                if (b.rms_val > 0.05f) {
                    saw_true_rms = true;
                }
            }
            EXPECT_TRUE(saw_true_rms);
        }
        ASSERT_EQ(dec.value().children.size(), 2u);
        EXPECT_EQ(dec.value().children[0u].name, "Samples");
        EXPECT_EQ(dec.value().children[1u].name, "Metadata");
    }

    // 2. GetSignalWindowReq streams planar f32 samples for [start_frame, frame_count)
    {
        GetSignalWindowRequest wreq;
        wreq.root = wav_root.clone();
        wreq.start_frame = 100u;
        wreq.frame_count = 256u;
        wreq.channel = -1;
        ASSERT_TRUE(client.send(encode_get_signal_window_req(req_id, wreq).value()).is_ok());
        auto msg = waitForResponse(client, req_id++, IdeMsgType::GetSignalWindowResp);
        auto dec = decode_get_signal_window_resp(msg.reply.bytes());
        ASSERT_TRUE(dec.is_ok());
        EXPECT_EQ(dec.value().returned_channels, 2u);
        EXPECT_EQ(dec.value().frame_count, 256u);
        ASSERT_EQ(dec.value().planar_samples.size(), 512u);
        // Frame 100: Ch1 cosine at t = 100/48000 => ~8192/32768 * cos(2*pi*4000*100/48000)
        const keel::f64 t100 = 100.0 / 48000.0;
        EXPECT_NEAR(dec.value().planar_samples[0u], keel::as<keel::f32>(0.5 * keel::sin(2.0 * keel::kPi * 1000.0 * t100)), 1e-3f);
        EXPECT_NEAR(dec.value().planar_samples[256u], keel::as<keel::f32>(0.25 * keel::cos(2.0 * keel::kPi * 4000.0 * t100)), 1e-3f);
    }

    // 3. ImportInspectedNodeReq with channel + frame range imports `<stem>_ch2_sel` and `<stem>_ch2_sel_Fs`
    {
        ImportInspectedNodeRequest imp;
        imp.root = wav_root.clone();
        imp.channel = 1;
        imp.has_frame_range = true;
        imp.start_frame = 200u;
        imp.frame_count = 500u;
        ASSERT_TRUE(client.send(encode_import_inspected_node_req(req_id, imp).value()).is_ok());
        auto msg = waitForResponse(client, req_id++, IdeMsgType::ImportInspectedNodeResp);
        auto dec = decode_import_inspected_node_resp(msg.reply.bytes());
        ASSERT_TRUE(dec.is_ok());
        EXPECT_TRUE(dec.value().ok) << dec.value().error_msg.c_str();
        ASSERT_TRUE(msg.workspace.has_value());
        const auto* v_sig = findVar(*msg.workspace, "chirp_stereo_ch2_sel");
        const auto* v_fs = findVar(*msg.workspace, "chirp_stereo_ch2_sel_Fs");
        ASSERT_NE(v_sig, nullptr);
        ASSERT_NE(v_fs, nullptr);
        ASSERT_EQ(v_sig->dims.size(), 2u);
        EXPECT_EQ(v_sig->dims[0u], 500u);
        EXPECT_EQ(v_sig->dims[1u], 1u);
        EXPECT_EQ(v_fs->preview, "48000");
    }

    ASSERT_TRUE(client.send(keel::to_underlying(IdeMsgType::ShutdownReq), req_id).is_ok());
    (void)waitForResponse(client, req_id++, IdeMsgType::PongResp);
    thr.value().join();
    keel::discard(keel::fs_remove_all(tmp_dir.as_ref()));
}

TEST(IdeSessionTest, PolarScatterProjectsPointsSizesAndCData)
{
    keel::ipc::ChannelOptions opts{};
    opts.magic = kIdeMagic;
    auto pair = keel::ipc::IpcChannel::create_pair(opts);
    ASSERT_TRUE(pair.is_ok());
    keel::ipc::IpcChannel client = keel::move(pair.value().first);
    keel::ipc::IpcChannel server_ch = keel::move(pair.value().second);

    IdeSession session(&numkit::test_support::installIdeTestModules);
    auto thr = keel::Thread::spawn([&]() { (void)session.runBlocking(server_ch); });
    ASSERT_TRUE(thr.is_ok());

    keel::u32 req_id = 1u;
    EvalRequest ereq;
    ereq.code = keel::String::from(
        "polarscatter([0, pi/2, pi, 3*pi/2], [20, 40, 60, 80], [25, 36, 49, 64], [10, 20, 30, 40], "
        "'filled', 'MarkerEdgeColor', [0.15, 0.15, 0.15]); "
        "hold on; "
        "polarscatter([0.5, 1.5], [30, 70], 40, [0.85, 0.2, 0.1], 'filled', 'DisplayName', 'RedTargets'); "
        "hold off; "
        "rlim([0, 105]); "
        "legend('show');"
    );
    ASSERT_TRUE(client.send(encode_eval_req(req_id, ereq).value()).is_ok());
    auto em = waitForResponse(client, req_id++, IdeMsgType::EvalResp);
    auto er = decode_eval_resp(em.reply.bytes());
    ASSERT_TRUE(er.is_ok());
    ASSERT_TRUE(er.value().ok);
    ASSERT_TRUE(em.figure_list.has_value());
    ASSERT_FALSE(em.figure_list->figures.empty());
    const keel::i32 fig_id = em.figure_list->current_figure_id;

    FigureViewRequest vreq;
    vreq.fig_node_id = fig_id;
    ASSERT_TRUE(client.send(encode_figure_view_req(req_id, vreq).value()).is_ok());
    auto vmsg = waitForResponse(client, req_id++, IdeMsgType::FigureViewResp);
    auto vr = decode_figure_view_resp(vmsg.reply.bytes());
    ASSERT_TRUE(vr.is_ok());
    ASSERT_EQ(vr.value().axes.size(), 1u);
    const WireAxesData& ax = vr.value().axes[0u];
    EXPECT_TRUE(ax.polar);
    ASSERT_EQ(ax.series.size(), 2u);
    const WireSeriesData& s = ax.series[0u];
    EXPECT_EQ(s.kind, WireChartKind::Scatter);
    EXPECT_FALSE(s.is_3d);
    EXPECT_EQ(s.raw_point_count, 4u);
    EXPECT_EQ(s.x.size(), 4u);
    EXPECT_EQ(s.y.size(), 4u);
    EXPECT_EQ(s.sizes.size(), 4u);
    EXPECT_EQ(s.cdata.size(), 4u);
    EXPECT_EQ(s.cdata_cols, 1u);
    EXPECT_EQ(s.marker_edge_mode, WireColorMode::Fixed);

    const WireSeriesData& s2 = ax.series[1u];
    EXPECT_EQ(s2.kind, WireChartKind::Scatter);
    EXPECT_EQ(s2.line_style, WireLineStyle::None);
    EXPECT_GT(s2.color.r, 200u);
    EXPECT_LT(s2.color.g, 70u);
    EXPECT_LT(s2.color.b, 45u);
    ASSERT_EQ(ax.legend_entries.size(), 2u);
    const WireLegendEntry& le2 = ax.legend_entries[1u];
    EXPECT_EQ(le2.line_style, WireLineStyle::None);
    EXPECT_EQ(le2.face_mode, WireColorMode::Fixed);
    EXPECT_GT(le2.face_color.r, 200u);

    ASSERT_TRUE(client.send(keel::to_underlying(IdeMsgType::ShutdownReq), req_id).is_ok());
    (void)waitForResponse(client, req_id++, IdeMsgType::PongResp);
    thr.value().join();
}

TEST(IdeSessionTest, LogSpaceM4DecimationPreservesSingleBinSpurs)
{
    keel::ipc::ChannelOptions opts{};
    opts.magic = kIdeMagic;
    auto pair = keel::ipc::IpcChannel::create_pair(opts);
    ASSERT_TRUE(pair.is_ok());
    keel::ipc::IpcChannel client = keel::move(pair.value().first);
    keel::ipc::IpcChannel server_ch = keel::move(pair.value().second);

    IdeSession session(&numkit::test_support::installIdeTestModules);
    auto thr = keel::Thread::spawn([&]() { (void)session.runBlocking(server_ch); });
    ASSERT_TRUE(thr.is_ok());

    keel::u32 req_id = 1u;
    EvalRequest ereq;
    ereq.code = keel::String::from(
        "N = 200000; f_hz = linspace(1, 5e5, N); "
        "psd = -20 - 8 * log10(1 + f_hz / 400); "
        "df = f_hz(2) - f_hz(1); "
        "spurs = [50, 120, 4096, 345678]; "
        "amps = [26, 22, 30, 28]; "
        "for k = 1:length(spurs) "
        "  si = max(1, min(N, round((spurs(k) - f_hz(1)) / df) + 1)); "
        "  psd(si) = amps(k); "
        "end; "
        "semilogx(f_hz, psd); xlim([1 5e5]); ylim([-50 38]);"
    );
    ASSERT_TRUE(client.send(encode_eval_req(req_id, ereq).value()).is_ok());
    auto em = waitForResponse(client, req_id++, IdeMsgType::EvalResp, 15000ULL);
    auto er = decode_eval_resp(em.reply.bytes());
    ASSERT_TRUE(er.is_ok());
    ASSERT_TRUE(er.value().ok) << er.value().error_msg.c_str();
    ASSERT_TRUE(em.figure_list.has_value());
    ASSERT_FALSE(em.figure_list->figures.empty());
    const keel::i32 fig_id = em.figure_list->current_figure_id;

    FigureViewRequest vreq;
    vreq.fig_node_id = fig_id;
    vreq.viewport_w_px = 960u;
    vreq.viewport_h_px = 480u;
    ASSERT_TRUE(client.send(encode_figure_view_req(req_id, vreq).value()).is_ok());
    auto vmsg = waitForResponse(client, req_id++, IdeMsgType::FigureViewResp, 10000ULL);
    auto vr = decode_figure_view_resp(vmsg.reply.bytes());
    ASSERT_TRUE(vr.is_ok());
    ASSERT_EQ(vr.value().axes.size(), 1u);
    const WireAxesData& ax = vr.value().axes[0u];
    EXPECT_TRUE(ax.x_log);
    ASSERT_EQ(ax.series.size(), 1u);
    const WireSeriesData& s = ax.series[0u];
    EXPECT_TRUE(s.decimated);
    EXPECT_EQ(s.raw_point_count, 200000u);

    bool saw50 = false, saw120 = false, saw4k = false, saw345k = false;
    for (keel::usize i = 0u; i < s.y.size(); ++i) {
        if (keel::abs(s.y[i] - 26.0) < 1e-6) saw50 = true;
        if (keel::abs(s.y[i] - 22.0) < 1e-6) saw120 = true;
        if (keel::abs(s.y[i] - 30.0) < 1e-6) saw4k = true;
        if (keel::abs(s.y[i] - 28.0) < 1e-6) saw345k = true;
    }
    EXPECT_TRUE(saw50) << "50 Hz single-bin spur dropped";
    EXPECT_TRUE(saw120) << "120 Hz single-bin spur dropped";
    EXPECT_TRUE(saw4k) << "4096 Hz single-bin spur dropped";
    EXPECT_TRUE(saw345k) << "345678 Hz single-bin spur dropped";

    // Log-space O(log N) hit-test on exact 50 Hz and 345678 Hz spurs
    {
        FigureHitTestRequest hreq;
        hreq.fig_node_id = fig_id;
        hreq.axes_node_id = ax.node_id;
        hreq.query_x = 50.0;
        hreq.query_y = 26.0;
        hreq.x_lo = 1.0; hreq.x_hi = 5e5;
        hreq.y_lo = -50.0; hreq.y_hi = 38.0;
        hreq.x_log = true;
        ASSERT_TRUE(client.send(encode_figure_hit_test_req(req_id, hreq).value()).is_ok());
        auto hm = waitForResponse(client, req_id++, IdeMsgType::FigureHitTestResp, 5000ULL);
        auto hr = decode_figure_hit_test_resp(hm.reply.bytes());
        ASSERT_TRUE(hr.is_ok());
        EXPECT_TRUE(hr.value().found);
        EXPECT_NEAR(hr.value().exact_y, 26.0, 1e-6);

        hreq.query_x = 345678.0;
        hreq.query_y = 28.0;
        ASSERT_TRUE(client.send(encode_figure_hit_test_req(req_id, hreq).value()).is_ok());
        auto hm2 = waitForResponse(client, req_id++, IdeMsgType::FigureHitTestResp, 5000ULL);
        auto hr2 = decode_figure_hit_test_resp(hm2.reply.bytes());
        ASSERT_TRUE(hr2.is_ok());
        EXPECT_TRUE(hr2.value().found);
        EXPECT_NEAR(hr2.value().exact_y, 28.0, 1e-6);
    }

    ASSERT_TRUE(client.send(keel::to_underlying(IdeMsgType::ShutdownReq), req_id).is_ok());
    (void)waitForResponse(client, req_id++, IdeMsgType::PongResp);
    thr.value().join();
}

TEST(IdeSessionTest, GraphicsStress1MScriptEndToEnd)
{
    const keel::String script_path = keel::String::from(
        "C:/Users/User/Projects/numkit/bundle/examples/graphics_stress_1m.m");
    auto script_res = keel::fs_read_text(script_path.as_ref());
    ASSERT_TRUE(script_res.is_ok()) << "Missing graphics_stress_1m.m";

    keel::ipc::ChannelOptions opts{};
    opts.magic = kIdeMagic;
    auto pair = keel::ipc::IpcChannel::create_pair(opts);
    ASSERT_TRUE(pair.is_ok());
    keel::ipc::IpcChannel client = keel::move(pair.value().first);
    keel::ipc::IpcChannel server_ch = keel::move(pair.value().second);

    IdeSession session(&numkit::test_support::installIdeTestModules);
    auto thr = keel::Thread::spawn([&]() { (void)session.runBlocking(server_ch); });
    ASSERT_TRUE(thr.is_ok());

    keel::u32 req_id = 1u;
    EvalRequest ereq;
    ereq.code = keel::move(script_res.value());
    const keel::u64 t0_eval = keel::monotonic_ns();
    ASSERT_TRUE(client.send(encode_eval_req(req_id, ereq).value()).is_ok());
    auto em = waitForResponse(client, req_id++, IdeMsgType::EvalResp, 60000ULL);
    const keel::u64 eval_ms = (keel::monotonic_ns() - t0_eval) / 1000000ULL;
    auto er = decode_eval_resp(em.reply.bytes());
    ASSERT_TRUE(er.is_ok());
    ASSERT_TRUE(er.value().ok) << er.value().error_msg.c_str();

    keel::println("[STRESS-1M] Script eval total: {} ms", eval_ms);
    for (keel::usize i = 0u; i < em.stdouts.size(); ++i) {
        if (!em.stdouts[i].text.empty()) {
            keel::print("{}", em.stdouts[i].text);
        }
    }
    ASSERT_TRUE(em.figure_list.has_value());
    ASSERT_EQ(em.figure_list->figures.size(), 5u);

    for (keel::usize fi = 0u; fi < em.figure_list->figures.size(); ++fi) {
        FigureViewRequest vreq;
        vreq.fig_node_id = em.figure_list->figures[fi].node_id;
        vreq.viewport_w_px = 1280u;
        vreq.viewport_h_px = 720u;
        const keel::u64 t0_proj = keel::monotonic_ns();
        ASSERT_TRUE(client.send(encode_figure_view_req(req_id, vreq).value()).is_ok());
        auto vmsg = waitForResponse(client, req_id++, IdeMsgType::FigureViewResp, 15000ULL);
        const keel::u64 proj_ms = (keel::monotonic_ns() - t0_proj) / 1000000ULL;
        auto vr = decode_figure_view_resp(vmsg.reply.bytes());
        ASSERT_TRUE(vr.is_ok());
        EXPECT_TRUE(vr.value().ok);
        EXPECT_FALSE(vr.value().axes.empty());
        keel::usize total_wire_pts = 0u;
        for (keel::usize ai = 0u; ai < vr.value().axes.size(); ++ai) {
            const auto& ax = vr.value().axes[ai];
            for (keel::usize si = 0u; si < ax.series.size(); ++si) {
                total_wire_pts += ax.series[si].x.size() + ax.series[si].z.size() + ax.series[si].image_pixels.size();
            }
        }
        keel::println("[STRESS-1M] Fig {} ('{}'): axes={}, proj={} ms, wire_elems={}",
            fi + 1u, vr.value().name, vr.value().axes.size(), proj_ms, total_wire_pts);
        if (fi == 0u) {
            // Verify Fig 1 subplot 1 preserves +/-4.6 single-sample spikes
            ASSERT_FALSE(vr.value().axes.empty());
            ASSERT_FALSE(vr.value().axes[0u].series.empty());
            const auto& s1 = vr.value().axes[0u].series[0u];
            keel::usize pos_spikes = 0u, neg_spikes = 0u;
            for (keel::usize k = 0u; k < s1.y.size(); ++k) {
                if (keel::abs(s1.y[k] - 4.6) < 1e-6) ++pos_spikes;
                if (keel::abs(s1.y[k] + 4.6) < 1e-6) ++neg_spikes;
            }
            EXPECT_EQ(pos_spikes, 6u);
            EXPECT_EQ(neg_spikes, 6u);
        }
        if (fi == 1u) {
            // Verify Fig 2 1M scatter hit-test returns exact CData
            ASSERT_FALSE(vr.value().axes.empty());
            FigureHitTestRequest hreq;
            hreq.fig_node_id = vr.value().fig_node_id;
            hreq.axes_node_id = vr.value().axes[0u].node_id;
            hreq.query_x = 0.0;
            hreq.query_y = 0.0;
            hreq.x_lo = -4.8; hreq.x_hi = 4.8;
            hreq.y_lo = -4.8; hreq.y_hi = 4.8;
            ASSERT_TRUE(client.send(encode_figure_hit_test_req(req_id, hreq).value()).is_ok());
            auto hm = waitForResponse(client, req_id++, IdeMsgType::FigureHitTestResp, 5000ULL);
            auto hr = decode_figure_hit_test_resp(hm.reply.bytes());
            ASSERT_TRUE(hr.is_ok());
            EXPECT_TRUE(hr.value().found);
            EXPECT_TRUE(hr.value().has_c);
        }
        if (fi == 2u) {
            // Verify Fig 3 pcolor has EdgeColor='none' and O(log R + log C) hit-test returns exact C
            ASSERT_GE(vr.value().axes.size(), 2u);
            ASSERT_FALSE(vr.value().axes[1u].series.empty());
            EXPECT_EQ(vr.value().axes[1u].series[0u].edge_mode, WireColorMode::None);
            FigureHitTestRequest hreq;
            hreq.fig_node_id = vr.value().fig_node_id;
            hreq.axes_node_id = vr.value().axes[1u].node_id;
            hreq.query_x = 0.5;
            hreq.query_y = -0.5;
            hreq.x_lo = -3.0; hreq.x_hi = 3.0;
            hreq.y_lo = -3.0; hreq.y_hi = 3.0;
            const keel::u64 t0_ht = keel::monotonic_ns();
            ASSERT_TRUE(client.send(encode_figure_hit_test_req(req_id, hreq).value()).is_ok());
            auto hm = waitForResponse(client, req_id++, IdeMsgType::FigureHitTestResp, 5000ULL);
            const keel::u64 ht_ms = (keel::monotonic_ns() - t0_ht) / 1000000ULL;
            auto hr = decode_figure_hit_test_resp(hm.reply.bytes());
            ASSERT_TRUE(hr.is_ok());
            EXPECT_TRUE(hr.value().found);
            EXPECT_TRUE(hr.value().has_c);
            keel::println("[STRESS-1M] Fig 3 600x600 pcolor hit-test: {} ms (c={:.4f})", ht_ms, hr.value().exact_c);
        }
        if (fi == 4u) {
            // Verify Fig 5 semilogx preserves all 4 single-bin spurs
            ASSERT_FALSE(vr.value().axes.empty());
            ASSERT_FALSE(vr.value().axes[0u].series.empty());
            const auto& s5 = vr.value().axes[0u].series[0u];
            bool saw50 = false, saw120 = false, saw4k = false, saw345k = false;
            for (keel::usize k = 0u; k < s5.y.size(); ++k) {
                if (keel::abs(s5.y[k] - 26.0) < 1e-6) saw50 = true;
                if (keel::abs(s5.y[k] - 22.0) < 1e-6) saw120 = true;
                if (keel::abs(s5.y[k] - 30.0) < 1e-6) saw4k = true;
                if (keel::abs(s5.y[k] - 28.0) < 1e-6) saw345k = true;
            }
            EXPECT_TRUE(saw50) << "Fig 5 50 Hz spur dropped";
            EXPECT_TRUE(saw120) << "Fig 5 120 Hz spur dropped";
            EXPECT_TRUE(saw4k) << "Fig 5 4096 Hz spur dropped";
            EXPECT_TRUE(saw345k) << "Fig 5 345678 Hz spur dropped";
        }
    }

    ASSERT_TRUE(client.send(keel::to_underlying(IdeMsgType::ShutdownReq), req_id).is_ok());
    (void)waitForResponse(client, req_id++, IdeMsgType::PongResp);
    thr.value().join();
}

TEST(IdeSessionTest, LinkedLinePrefetchAndGrid2DCacheInvalidation)
{
    keel::ipc::ChannelOptions opts{};
    opts.magic = kIdeMagic;
    auto pair = keel::ipc::IpcChannel::create_pair(opts);
    ASSERT_TRUE(pair.is_ok());
    keel::ipc::IpcChannel client = keel::move(pair.value().first);
    keel::ipc::IpcChannel server_ch = keel::move(pair.value().second);

    IdeSession session(&numkit::test_support::installIdeTestModules);
    auto thr = keel::Thread::spawn([&]() { (void)session.runBlocking(server_ch); });
    ASSERT_TRUE(thr.is_ok());

    keel::u32 req_id = 1u;
    EvalRequest ereq;
    ereq.code = keel::String::from(
        "t = linspace(0, 10, 100000);\n"
        "y = sin(2*pi*t);\n"
        "figure('Name', 'CacheTest');\n"
        "ax1 = subplot(2,1,1); plot(ax1, t, y); xlim(ax1, [0, 10]);\n"
        "xg = linspace(0, 10, 600);\n"
        "yg = linspace(0, 10, 600);\n"
        "Z = zeros(600, 600) + 1.0;\n"
        "ax2 = subplot(2,1,2); hS = pcolor(ax2, xg, yg, Z); shading(ax2, 'flat');\n"
        "linkaxes([ax1, ax2], 'x');\n"
    );
    ASSERT_TRUE(client.send(encode_eval_req(req_id, ereq).value()).is_ok());
    auto em = waitForResponse(client, req_id++, IdeMsgType::EvalResp, 30000ULL);
    auto er = decode_eval_resp(em.reply.bytes());
    ASSERT_TRUE(er.is_ok());
    ASSERT_TRUE(er.value().ok) << er.value().error_msg.c_str();
    ASSERT_TRUE(em.figure_list.has_value());
    ASSERT_EQ(em.figure_list->figures.size(), 1u);

    const keel::i32 fig_id = em.figure_list->figures[0u].node_id;

    // Fetch zoomed [xlo, xhi] view
    auto fetchView = [&](keel::f64 xlo, keel::f64 xhi) -> FigureViewResponse {
        FigureViewRequest vreq;
        vreq.fig_node_id = fig_id;
        vreq.viewport_w_px = 1280u;
        vreq.viewport_h_px = 720u;
        EXPECT_TRUE(client.send(encode_figure_view_req(req_id, vreq).value()).is_ok());
        auto vm = waitForResponse(client, req_id++, IdeMsgType::FigureViewResp, 15000ULL);
        auto vr = decode_figure_view_resp(vm.reply.bytes());
        EXPECT_TRUE(vr.is_ok() && vr.value().ok);
        FigureViewResponse base = keel::move(vr.value());
        if (base.axes.size() >= 2u) {
            FigureViewRequest zreq;
            zreq.fig_node_id = fig_id;
            zreq.viewport_w_px = 1280u;
            zreq.viewport_h_px = 720u;
            WireAxesViewOverride ov1;
            ov1.axes_node_id = base.axes[0u].node_id;
            ov1.plot_width_px = 1000u;
            ov1.has_xlim = true; ov1.x_lo = xlo; ov1.x_hi = xhi;
            WireAxesViewOverride ov2;
            ov2.axes_node_id = base.axes[1u].node_id;
            ov2.plot_width_px = 1000u;
            ov2.has_xlim = true; ov2.x_lo = xlo; ov2.x_hi = xhi;
            zreq.overrides.push_back(ov1);
            zreq.overrides.push_back(ov2);
            EXPECT_TRUE(client.send(encode_figure_view_req(req_id, zreq).value()).is_ok());
            auto zm = waitForResponse(client, req_id++, IdeMsgType::FigureViewResp, 15000ULL);
            auto zr = decode_figure_view_resp(zm.reply.bytes());
            EXPECT_TRUE(zr.is_ok() && zr.value().ok);
            return keel::move(zr.value());
        }
        return base;
    };

    const FigureViewResponse v1 = fetchView(3.10, 4.10);
    ASSERT_GE(v1.axes.size(), 2u);
    ASSERT_FALSE(v1.axes[0u].series.empty());
    ASSERT_FALSE(v1.axes[1u].series.empty());
    // 1D Line must include +/-50% prefetch margin on both sides of [3.10, 4.10]
    const auto& line1 = v1.axes[0u].series[0u];
    ASSERT_GE(line1.x.size(), 2u);
    EXPECT_LE(line1.x.front(), 2.65);
    EXPECT_GE(line1.x.back(), 4.60);
    EXPECT_TRUE(line1.decimated);

    // Deep zoom (< 1000 samples) must still report decimated=true
    const FigureViewResponse vDeep = fetchView(3.50, 3.51);
    ASSERT_GE(vDeep.axes.size(), 2u);
    ASSERT_FALSE(vDeep.axes[0u].series.empty());
    EXPECT_TRUE(vDeep.axes[0u].series[0u].decimated);

    // Repeated intra-tile pan returns consistent 2D Surface tile values (from cache)
    const FigureViewResponse v2 = fetchView(3.35, 4.35);
    ASSERT_GE(v2.axes.size(), 2u);
    ASSERT_FALSE(v2.axes[1u].series.empty());
    EXPECT_EQ(v2.axes[1u].series[0u].cdata.size(), v1.axes[1u].series[0u].cdata.size());
    ASSERT_FALSE(v2.axes[1u].series[0u].cdata.empty());
    EXPECT_NEAR(v2.axes[1u].series[0u].cdata[0u], 1.0, 1e-9);

    // Mutate CData via set(hS, 'CData', ...) -> 2D cache must invalidate and return 5.0
    EvalRequest mreq;
    mreq.code = keel::String::from("set(hS, 'CData', zeros(600, 600) + 5.0);");
    ASSERT_TRUE(client.send(encode_eval_req(req_id, mreq).value()).is_ok());
    auto mm = waitForResponse(client, req_id++, IdeMsgType::EvalResp, 15000ULL);
    auto mr = decode_eval_resp(mm.reply.bytes());
    ASSERT_TRUE(mr.is_ok() && mr.value().ok);

    const FigureViewResponse v3 = fetchView(3.35, 4.35);
    ASSERT_GE(v3.axes.size(), 2u);
    ASSERT_FALSE(v3.axes[1u].series.empty());
    ASSERT_FALSE(v3.axes[1u].series[0u].cdata.empty());
    EXPECT_NEAR(v3.axes[1u].series[0u].cdata[0u], 5.0, 1e-9);

    // close all + GetFigureListReq cleanly prunes cached 2D surface tiles when zero figures remain
    EvalRequest creq;
    creq.code = keel::String::from("close all;");
    ASSERT_TRUE(client.send(encode_eval_req(req_id, creq).value()).is_ok());
    auto cm = waitForResponse(client, req_id++, IdeMsgType::EvalResp, 15000ULL);
    auto cr = decode_eval_resp(cm.reply.bytes());
    ASSERT_TRUE(cr.is_ok() && cr.value().ok);
    ASSERT_TRUE(cm.figure_list.has_value());
    EXPECT_TRUE(cm.figure_list->figures.empty());

    ASSERT_TRUE(client.send(keel::to_underlying(IdeMsgType::GetFigureListReq), req_id).is_ok());
    auto fl_msg = waitForResponse(client, req_id++, IdeMsgType::FigureListResp);
    auto fl_dec = decode_figure_list_resp(fl_msg.reply.bytes());
    ASSERT_TRUE(fl_dec.is_ok());
    EXPECT_TRUE(fl_dec.value().figures.empty());

    ASSERT_TRUE(client.send(keel::to_underlying(IdeMsgType::ShutdownReq), req_id).is_ok());
    (void)waitForResponse(client, req_id++, IdeMsgType::PongResp);
    thr.value().join();
}

TEST(IdeSessionTest, SingleThreadProcessFrameOutOfBandInterruptAndFigureAck)
{
    keel::ipc::ChannelOptions opts{};
    opts.magic = kIdeMagic;
    auto pair = keel::ipc::IpcChannel::create_pair(opts);
    ASSERT_TRUE(pair.is_ok());

    keel::ipc::IpcChannel client = keel::move(pair.value().first);
    keel::ipc::IpcChannel server = keel::move(pair.value().second);

    IdeSession session(&numkit::test_support::installIdeTestModules);
    auto thr = keel::Thread::spawn([&]() {
        for (;;) {
            auto rx = server.recv();
            if (rx.is_err()) {
                break;
            }
            if (!session.processFrame(rx.value(), server)) {
                break;
            }
        }
    }, "ide-single-thread-worker");
    ASSERT_TRUE(thr.is_ok());

    keel::u32 req_id = 1u;

    const keel::u32 eval_id = req_id++;
    EvalRequest ereq;
    ereq.code = keel::String::from(
        "h = figure; p = plot(1:10); drawnow; "
        "k_iter = 0; "
        "while ishandle(h); "
        "  k_iter = k_iter + 1; "
        "  pause(0.005); "
        "  set(p, 'YData', (1:10) + k_iter); "
        "  drawnow; "
        "end"
    );
    ereq.emit_workspace_snap = true;
    ASSERT_TRUE(client.send(encode_eval_req(eval_id, ereq).value()).is_ok());

    keel::sleep_ms(40u);

    const keel::u32 ack_id = req_id++;
    ASSERT_TRUE(client.send(encode_figure_frame_ack_req(ack_id, 1u).value()).is_ok());

    client.signal_interrupt();
    const keel::u32 cancel_id = req_id++;
    ASSERT_TRUE(client.send(keel::to_underlying(IdeMsgType::CancelReq), cancel_id).is_ok());

    bool saw_eval_resp = false;
    bool saw_error_resp = false;
    bool saw_cancel_pong = false;
    EvalResponse eval_resp;
    keel::Optional<WorkspaceSnapResponse> last_ws;

    const keel::u64 deadline = keel::monotonic_ns() + 5000ULL * 1000000ULL;
    while (!(saw_eval_resp && saw_cancel_pong) && keel::monotonic_ns() < deadline) {
        auto rx = client.recv_timeout(200ULL);
        if (rx.is_err()) {
            continue;
        }
        const keel::ipc::Frame& f = rx.value();
        const IdeMsgType mt = static_cast<IdeMsgType>(f.msg_type);
        if (mt == IdeMsgType::EvalResp && f.request_id == eval_id) {
            auto er = decode_eval_resp(f.bytes());
            ASSERT_TRUE(er.is_ok());
            eval_resp = keel::move(er.value());
            saw_eval_resp = true;
        } else if (mt == IdeMsgType::PongResp && f.request_id == cancel_id) {
            saw_cancel_pong = true;
        } else if (mt == IdeMsgType::WorkspaceSnapResp) {
            auto ws = decode_workspace_snap(f.bytes());
            if (ws.is_ok()) {
                last_ws = keel::move(ws.value());
            }
        } else if (mt == IdeMsgType::ErrorResp) {
            saw_error_resp = true;
        }
    }

    EXPECT_TRUE(saw_eval_resp);
    EXPECT_TRUE(saw_cancel_pong);
    EXPECT_FALSE(saw_error_resp);
    EXPECT_FALSE(eval_resp.ok);
    EXPECT_TRUE(eval_resp.cancelled);
    ASSERT_TRUE(last_ws.has_value());
    EXPECT_NE(findVar(*last_ws, "k_iter"), nullptr);

    // Ensure queued CancelReq did not poison the next evaluation.
    const keel::u32 next_id = req_id++;
    EvalRequest next_req;
    next_req.code = keel::String::from("after_stop = 77;");
    next_req.emit_workspace_snap = true;
    ASSERT_TRUE(client.send(encode_eval_req(next_id, next_req).value()).is_ok());
    auto next_msg = waitForResponse(client, next_id, IdeMsgType::EvalResp, 5000ULL);
    auto next_er = decode_eval_resp(next_msg.reply.bytes());
    ASSERT_TRUE(next_er.is_ok());
    EXPECT_TRUE(next_er.value().ok);
    EXPECT_FALSE(next_er.value().cancelled);
    ASSERT_TRUE(next_msg.workspace.has_value());
    const auto* av = findVar(*next_msg.workspace, "after_stop");
    ASSERT_NE(av, nullptr);
    EXPECT_EQ(av->preview, "77");

    ASSERT_TRUE(client.send(keel::to_underlying(IdeMsgType::ShutdownReq), req_id).is_ok());
    (void)waitForResponse(client, req_id++, IdeMsgType::PongResp);
    thr.value().join();
}

TEST(IdeSessionTest, UiFigureProjectionAndLiveWidgetEvents)
{
    keel::ipc::ChannelOptions opts{};
    opts.magic = kIdeMagic;
    auto pair = keel::ipc::IpcChannel::create_pair(opts);
    ASSERT_TRUE(pair.is_ok());
    auto [client, server] = keel::move(pair.value());

    IdeSession session(&numkit::test_support::installIdeTestModules);

    auto thr = keel::Thread::spawn([&]() {
        (void)session.runBlocking(server);
    }, "ide-uifig-worker");
    ASSERT_TRUE(thr.is_ok());

    keel::u32 req_id = 1u;

    EvalRequest ereq;
    ereq.code = keel::String::from(
        "fig = uifigure(Name='TestApp', Position=[50 50 700 480]);\n"
        "gl = uigridlayout(fig, [2 2]);\n"
        "lbl = uilabel(gl, Text='Count: 0');\n"
        "clicks = 0;\n"
        "btn = uibutton(gl, Text='Step', ButtonPushedFcn=@(s,e) evalin('base', "
        "    'clicks = clicks + 1; lbl.Text = sprintf(''Count: %d'', clicks); plot(ax, 1:5, (1:5)*clicks);'));\n"
        "ax = uiaxes(gl);\n"
        "ax.Layout.Row = 2; ax.Layout.Column = [1 2];\n"
        "plot(ax, 1:5, 1:5);\n"
    );
    ereq.emit_workspace_snap = true;
    const keel::u32 eval_id = req_id++;
    ASSERT_TRUE(client.send(encode_eval_req(eval_id, ereq).value()).is_ok());
    auto emsg = waitForResponse(client, eval_id, IdeMsgType::EvalResp, 5000ULL);
    ASSERT_TRUE(decode_eval_resp(emsg.reply.bytes()).value().ok);

    const keel::u32 list_id = req_id++;
    ASSERT_TRUE(client.send(keel::to_underlying(IdeMsgType::GetFigureListReq), list_id).is_ok());
    auto lmsg = waitForResponse(client, list_id, IdeMsgType::FigureListResp, 5000ULL);
    auto flist = decode_figure_list_resp(lmsg.reply.bytes());
    ASSERT_TRUE(flist.is_ok());
    ASSERT_EQ(flist.value().figures.size(), 1u);
    EXPECT_EQ(flist.value().figures[0].axes_count, 1u);
    const keel::i32 fig_node_id = flist.value().figures[0].node_id;

    FigureViewRequest vreq;
    vreq.fig_node_id = fig_node_id;
    vreq.viewport_w_px = 700u;
    vreq.viewport_h_px = 480u;
    const keel::u32 view_id = req_id++;
    ASSERT_TRUE(client.send(encode_figure_view_req(view_id, vreq).value()).is_ok());
    auto vmsg = waitForResponse(client, view_id, IdeMsgType::FigureViewResp, 5000ULL);
    auto fview = decode_figure_view_resp(vmsg.reply.bytes());
    ASSERT_TRUE(fview.is_ok());
    EXPECT_TRUE(fview.value().is_ui_figure);
    ASSERT_EQ(fview.value().axes.size(), 1u);
    ASSERT_GE(fview.value().ui_nodes.size(), 4u);

    keel::i32 btn_node_id = -1;
    for (keel::usize i = 0u; i < fview.value().ui_nodes.size(); ++i) {
        if (fview.value().ui_nodes[i].kind == 6u && fview.value().ui_nodes[i].text == "Step") {
            btn_node_id = fview.value().ui_nodes[i].node_id;
        }
    }
    ASSERT_GT(btn_node_id, 0);

    WireUiWidgetEvent wev;
    wev.kind = 0u;
    wev.fig_node_id = fig_node_id;
    wev.node_id = btn_node_id;
    ASSERT_TRUE(client.send(encode_ui_widget_event_req(req_id++, wev).value()).is_ok());

    const keel::u32 view2_id = req_id++;
    ASSERT_TRUE(client.send(encode_figure_view_req(view2_id, vreq).value()).is_ok());
    auto vmsg2 = waitForResponse(client, view2_id, IdeMsgType::FigureViewResp, 5000ULL);
    auto fview2 = decode_figure_view_resp(vmsg2.reply.bytes());
    ASSERT_TRUE(fview2.is_ok());
    bool saw_updated_label = false;
    for (keel::usize i = 0u; i < fview2.value().ui_nodes.size(); ++i) {
        if (fview2.value().ui_nodes[i].text == "Count: 1") {
            saw_updated_label = true;
        }
    }
    EXPECT_TRUE(saw_updated_label);

    ASSERT_TRUE(client.send(keel::to_underlying(IdeMsgType::ShutdownReq), req_id).is_ok());
    (void)waitForResponse(client, req_id++, IdeMsgType::PongResp);
    thr.value().join();
}

TEST(IdeSessionTest, UiHtmlEventsPerspectiveGouraudEditorAndFileDialogHooks)
{
    auto tmp_base = keel::fs_temp_dir();
    ASSERT_TRUE(tmp_base.is_ok());
    const keel::String dir = keel::path_normalize(keel::path_join(
        tmp_base.value().as_ref(),
        keel::format("nk_uihtml_ipc_{}", keel::monotonic_ns()).as_ref()
    ));
    ASSERT_TRUE(keel::fs_create_dirs(dir.as_ref()).is_ok());

    const keel::String html_file = keel::path_normalize(keel::path_join(dir.as_ref(), "panel.html"));
    ASSERT_TRUE(keel::fs_write_text(html_file.as_ref(), "<!doctype html><html><body>Panel</body></html>").is_ok());
    const keel::String edit_file = keel::path_normalize(keel::path_join(dir.as_ref(), "tree_hook.m"));
    ASSERT_TRUE(keel::fs_write_text(edit_file.as_ref(), "function y = tree_hook(x)\ny = x + 1;\nend\n").is_ok());

    keel::ipc::ChannelOptions opts{};
    opts.magic = kIdeMagic;
    auto pair = keel::ipc::IpcChannel::create_pair(opts);
    ASSERT_TRUE(pair.is_ok());
    auto [client, server] = keel::move(pair.value());

    IdeSession session(&numkit::test_support::installIdeTestModules);
    auto thr = keel::Thread::spawn([&]() {
        (void)session.runBlocking(server);
    }, "ide-uihtml-hooks-worker");
    ASSERT_TRUE(thr.is_ok());

    keel::u32 req_id = 1u;
    ASSERT_TRUE(client.send(encode_set_cwd_req(req_id, dir.as_ref()).value()).is_ok());
    (void)waitForResponse(client, req_id++, IdeMsgType::CwdResp);

    // 1. uihtml (HTMLSource resolution, Data, sendEventToHTMLSource), 3D Projection='perspective' + FaceLighting='gouraud',
    //    and WindowButton*Fcn + CurrentPoint callbacks
    {
        EvalRequest ereq;
        ereq.code = keel::String::from(
            "last_ev_name = ''; last_ev_val = 0; last_data_tag = ''; drag_pts = [];\n"
            "fig = uifigure(Name='Html3DApp', Position=[40 40 900 540], "
            "    WindowButtonDownFcn=@(s,e) evalin('base', 'drag_pts(end+1,:) = fig.CurrentPoint;'), "
            "    WindowButtonMotionFcn=@(s,e) evalin('base', 'drag_pts(end+1,:) = fig.CurrentPoint;'), "
            "    WindowButtonUpFcn=@(s,e) evalin('base', 'drag_pts(end+1,:) = fig.CurrentPoint;'));\n"
            "gl = uigridlayout(fig, [1 2], ColumnWidth={280, '1x'});\n"
            "h = uihtml(gl, HTMLSource='panel.html', Data=struct('gain', 3), "
            "    HTMLEventReceivedFcn=@(s,e) evalin('base', "
            "        sprintf('last_ev_name = ''%s''; last_ev_val = %g;', e.HTMLEventName, e.HTMLEventData.v)), "
            "    DataChangedFcn=@(s,e) evalin('base', sprintf('last_data_tag = ''%s'';', s.Data.tag)));\n"
            "sendEventToHTMLSource(h, 'SyncState', struct('step', 7));\n"
            "ax = uiaxes(gl);\n"
            "ax.Projection = 'perspective';\n"
            "[X, Y, Z] = sphere(20);\n"
            "surface(ax, X, Y, Z, 'FaceColor', [0.2 0.6 0.3], 'EdgeColor', 'none', 'FaceLighting', 'gouraud');\n"
            "light(ax, 'Position', [1 1 2]);\n"
            "view(ax, 3);\n"
        );
        const keel::u32 eval_id = req_id++;
        ASSERT_TRUE(client.send(encode_eval_req(eval_id, ereq).value()).is_ok());
        auto emsg = waitForResponse(client, eval_id, IdeMsgType::EvalResp, 8000ULL);
        auto er = decode_eval_resp(emsg.reply.bytes());
        ASSERT_TRUE(er.is_ok());
        ASSERT_TRUE(er.value().ok) << er.value().error_msg.c_str();
        ASSERT_TRUE(emsg.figure_list.has_value());
        ASSERT_EQ(emsg.figure_list->figures.size(), 1u);
        const keel::i32 fig_id = emsg.figure_list->figures[0u].node_id;

        FigureViewRequest vreq;
        vreq.fig_node_id = fig_id;
        vreq.viewport_w_px = 900u;
        vreq.viewport_h_px = 540u;
        const keel::u32 vid = req_id++;
        ASSERT_TRUE(client.send(encode_figure_view_req(vid, vreq).value()).is_ok());
        auto vmsg = waitForResponse(client, vid, IdeMsgType::FigureViewResp, 8000ULL);
        auto fv = decode_figure_view_resp(vmsg.reply.bytes());
        ASSERT_TRUE(fv.is_ok());
        EXPECT_TRUE(fv.value().is_ui_figure);
        EXPECT_TRUE(fv.value().has_window_mouse_callbacks);
        ASSERT_EQ(fv.value().axes.size(), 1u);
        EXPECT_TRUE(fv.value().axes[0u].perspective);
        ASSERT_FALSE(fv.value().axes[0u].series.empty());
        EXPECT_TRUE(fv.value().axes[0u].series[0u].face_lighting_gouraud);

        keel::i32 html_node_id = -1;
        for (keel::usize i = 0u; i < fv.value().ui_nodes.size(); ++i) {
            const WireUiNodeData& un = fv.value().ui_nodes[i];
            if (un.kind == 25u) {
                html_node_id = un.node_id;
                EXPECT_TRUE(keel::fs_same_file(un.html_source.as_ref(), html_file.as_ref()));
                EXPECT_NE(un.html_data_json.as_ref().find("\"gain\":3"), keel::kInvalidIndex);
                ASSERT_EQ(un.html_events.size(), 1u);
                EXPECT_EQ(un.html_events[0u].name, "SyncState");
                EXPECT_NE(un.html_events[0u].data_json.as_ref().find("\"step\":7"), keel::kInvalidIndex);
            }
        }
        ASSERT_GT(html_node_id, 0);

        // Dispatch HtmlEvent (kind=20), HtmlDataChanged (kind=21), and FigureMouseDown/Move/Up (kind=22..24)
        WireUiWidgetEvent ev_html;
        ev_html.kind = 20u;
        ev_html.fig_node_id = fig_id;
        ev_html.node_id = html_node_id;
        ev_html.text_val = keel::String::from("SetTier");
        ev_html.json_val = keel::String::from("{\"v\":42}");
        ASSERT_TRUE(client.send(encode_ui_widget_event_req(req_id++, ev_html).value()).is_ok());

        WireUiWidgetEvent ev_data;
        ev_data.kind = 21u;
        ev_data.fig_node_id = fig_id;
        ev_data.node_id = html_node_id;
        ev_data.json_val = keel::String::from("{\"tag\":\"updated\"}");
        ASSERT_TRUE(client.send(encode_ui_widget_event_req(req_id++, ev_data).value()).is_ok());

        for (keel::u8 mk = 22u; mk <= 24u; ++mk) {
            WireUiWidgetEvent mev;
            mev.kind = mk;
            mev.fig_node_id = fig_id;
            mev.node_id = fig_id;
            mev.scalar_val = 420.0 + keel::as<keel::f64>(mk);
            mev.scalar_val2 = 250.0;
            ASSERT_TRUE(client.send(encode_ui_widget_event_req(req_id++, mev).value()).is_ok());
        }

        EvalRequest chk;
        chk.code = keel::String::from(
            "ok_all = strcmp(last_ev_name, 'SetTier') && (last_ev_val == 42) && "
            "strcmp(last_data_tag, 'updated') && isequal(size(drag_pts), [3 2]) && (drag_pts(1,1) == 442);"
        );
        chk.emit_workspace_snap = true;
        const keel::u32 chk_id = req_id++;
        ASSERT_TRUE(client.send(encode_eval_req(chk_id, chk).value()).is_ok());
        auto cmsg = waitForResponse(client, chk_id, IdeMsgType::EvalResp, 5000ULL);
        ASSERT_TRUE(decode_eval_resp(cmsg.reply.bytes()).value().ok);
        ASSERT_TRUE(cmsg.workspace.has_value());
        const auto* okv = findVar(*cmsg.workspace, "ok_all");
        ASSERT_NE(okv, nullptr);
        EXPECT_EQ(okv->preview, "true");
    }

    // 2. edit('tree_hook.m') pushes OpenEditorFileEvt with the resolved file path
    {
        EvalRequest ed_req;
        ed_req.code = keel::String::from("edit('tree_hook.m');");
        const keel::u32 ed_id = req_id++;
        ASSERT_TRUE(client.send(encode_eval_req(ed_id, ed_req).value()).is_ok());
        auto ed_msg = waitForResponse(client, ed_id, IdeMsgType::EvalResp, 5000ULL);
        ASSERT_TRUE(decode_eval_resp(ed_msg.reply.bytes()).value().ok);
        ASSERT_EQ(ed_msg.opened_files.size(), 1u);
        EXPECT_TRUE(keel::fs_same_file(ed_msg.opened_files[0u].file_path.as_ref(), edit_file.as_ref()));
    }

    // 3. uiputfile emits HostFileDialogEvt mid-eval and resumes upon HostFileDialogRespReq
    {
        EvalRequest dlg_req;
        dlg_req.code = keel::String::from("[chosen_f, chosen_p, chosen_idx] = uiputfile('*.png', 'Export PNG', 'tree.png');");
        dlg_req.emit_workspace_snap = true;
        const keel::u32 dlg_eval_id = req_id++;
        ASSERT_TRUE(client.send(encode_eval_req(dlg_eval_id, dlg_req).value()).is_ok());

        const keel::String chosen_full = keel::path_normalize(keel::path_join(dir.as_ref(), "picked_tree.png"));
        bool answered_dlg = false;
        bool got_eval_done = false;
        keel::Optional<WorkspaceSnapResponse> snap;
        const keel::u64 deadline_ns = keel::monotonic_ns() + 8000ULL * 1000000ULL;
        while (!got_eval_done && keel::monotonic_ns() < deadline_ns) {
            auto rx = client.recv_timeout(2000ULL);
            ASSERT_TRUE(rx.is_ok());
            const IdeMsgType mt = static_cast<IdeMsgType>(rx.value().msg_type);
            if (mt == IdeMsgType::HostFileDialogEvt) {
                auto devt = decode_host_file_dialog_evt(rx.value().bytes());
                ASSERT_TRUE(devt.is_ok());
                EXPECT_EQ(devt.value().mode, 1u);
                EXPECT_EQ(devt.value().title, "Export PNG");
                HostFileDialogResponse dresp;
                dresp.dialog_token = devt.value().dialog_token;
                dresp.accepted = true;
                dresp.filter_index1 = 1;
                dresp.paths.push_back(chosen_full.clone());
                ASSERT_TRUE(client.send(encode_host_file_dialog_resp_req(req_id++, dresp).value()).is_ok());
                answered_dlg = true;
            } else if (mt == IdeMsgType::WorkspaceSnapResp && rx.value().request_id == 0u) {
                auto ws = decode_workspace_snap(rx.value().bytes());
                ASSERT_TRUE(ws.is_ok());
                snap = keel::move(ws.value());
            } else if (mt == IdeMsgType::EvalResp && rx.value().request_id == dlg_eval_id) {
                auto er = decode_eval_resp(rx.value().bytes());
                ASSERT_TRUE(er.is_ok());
                EXPECT_TRUE(er.value().ok) << er.value().error_msg.c_str();
                got_eval_done = true;
            }
        }
        EXPECT_TRUE(answered_dlg);
        EXPECT_TRUE(got_eval_done);
        ASSERT_TRUE(snap.has_value());
        const auto* fv_var = findVar(*snap, "chosen_f");
        ASSERT_NE(fv_var, nullptr);
        EXPECT_NE(fv_var->preview.as_ref().find("picked_tree.png"), keel::kInvalidIndex);
    }

    // 4. Running a function file directly via EvalReq (with backslash paths) then clearing & resolving via `which`
    {
        const keel::String my_tree_file = keel::path_normalize(keel::path_join(dir.as_ref(), "myTreeSim.m"));
        const keel::String zmas_file = keel::path_normalize(keel::path_join(dir.as_ref(), "zmasSim.m"));
        const char* my_tree_src =
            "function y = myTreeSim(p)\n"
            "y = p.Height * 10;\n"
            "end\n";
        const char* zmas_src =
            "appDir = fileparts(mfilename('fullpath'));\n"
            "workFile = fullfile(appDir, 'myTreeSim.m');\n"
            "clear('myTreeSim');\n"
            "found = which('myTreeSim');\n"
            "path_match_ok = strcmpi(found, workFile);\n"
            "tree_val = myTreeSim(struct('Height', 5.5));\n";
        ASSERT_TRUE(keel::fs_write_text(my_tree_file.as_ref(), my_tree_src).is_ok());
        ASSERT_TRUE(keel::fs_write_text(zmas_file.as_ref(), zmas_src).is_ok());

        auto toBackslash = [](keel::StringRef s) -> keel::String {
            keel::String out;
            out.reserve(s.size());
            for (keel::usize i = 0u; i < s.size(); ++i) {
                out.push_back(s[i] == '/' ? '\\' : s[i]);
            }
            return out;
        };

        // Simulate user pressing Run on myTreeSim.m first (fails at runtime on `p.Height`, registers userFunc)
        EvalRequest run_fn_req;
        run_fn_req.code = keel::String::from(my_tree_src);
        run_fn_req.script_dir = toBackslash(dir.as_ref());
        run_fn_req.script_file = toBackslash(my_tree_file.as_ref());
        const keel::u32 r1_id = req_id++;
        ASSERT_TRUE(client.send(encode_eval_req(r1_id, run_fn_req).value()).is_ok());
        (void)waitForResponse(client, r1_id, IdeMsgType::EvalResp, 5000ULL);

        // Now run zmasSim.m with backslash script_dir/script_file -> clear + which + strcmpi must succeed!
        EvalRequest run_app_req;
        run_app_req.code = keel::String::from(zmas_src);
        run_app_req.script_dir = toBackslash(dir.as_ref());
        run_app_req.script_file = toBackslash(zmas_file.as_ref());
        run_app_req.emit_workspace_snap = true;
        const keel::u32 r2_id = req_id++;
        ASSERT_TRUE(client.send(encode_eval_req(r2_id, run_app_req).value()).is_ok());
        auto r2_msg = waitForResponse(client, r2_id, IdeMsgType::EvalResp, 5000ULL);
        auto r2_er = decode_eval_resp(r2_msg.reply.bytes());
        ASSERT_TRUE(r2_er.is_ok());
        EXPECT_TRUE(r2_er.value().ok) << r2_er.value().error_msg.c_str();
        ASSERT_TRUE(r2_msg.workspace.has_value());
        const auto* ok_var = findVar(*r2_msg.workspace, "path_match_ok");
        ASSERT_NE(ok_var, nullptr);
        EXPECT_EQ(ok_var->preview, "true");
        const auto* val_var = findVar(*r2_msg.workspace, "tree_val");
        ASSERT_NE(val_var, nullptr);
        EXPECT_EQ(val_var->preview, "55");
    }

    ASSERT_TRUE(client.send(keel::to_underlying(IdeMsgType::ShutdownReq), req_id).is_ok());
    (void)waitForResponse(client, req_id++, IdeMsgType::PongResp);
    thr.value().join();
    keel::discard(keel::fs_remove_all(dir.as_ref()));
}
