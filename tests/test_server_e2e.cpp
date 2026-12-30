#include "client/whisk_client.hpp"
#include "engine.hpp"
#include "network/server.hpp"
#include "network/ws_codec.hpp"
#include "store/wbin.hpp"
#include "wasm_test_helper.hpp"

#include <asio.hpp>
#include <cassert>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

using namespace database;

namespace {

std::vector<uint8_t> EncodeDrone(uint64_t id, double x, double y) {
    std::vector<uint8_t> b;
    WbinWriter w(b);
    w.WriteU64(id);
    w.WriteF64(x);
    w.WriteF64(y);
    return b;
}

void TestTcpClientAndSubscriptions() {
    auto eng_res = Engine::Open(EngineOptions{.durability = DurabilityMode::Ephemeral});
    assert(eng_res.has_value());
    Server server("127.0.0.1", 0, **eng_res);
    assert(server.Start().has_value());
    const uint16_t port = server.Port();

    WhiskClient writer;
    WhiskClient subscriber;
    assert(writer.Connect("127.0.0.1", port).has_value());
    assert(subscriber.Connect("127.0.0.1", port).has_value());

    assert(writer.Ping().has_value());

    auto schema_res = writer.CreateTable("drones", {
        {"id", ColumnType::U64, false, true, false},
        {"x", ColumnType::F64, false, false, false},
        {"y", ColumnType::F64, false, false, false},
    });
    assert(schema_res.has_value());
    const TableId tid = schema_res->id;
    const IndexId pk_idx = *schema_res->primary_key_index;

    // Seed 2 drones before subscribing
    assert(writer.RowInsert(tid, EncodeDrone(1, 10.0, 20.0)).has_value());
    assert(writer.RowInsert(tid, EncodeDrone(2, 30.0, 40.0)).has_value());

    // Subscribe with initial atomic snapshot!
    auto sub_res = subscriber.SubscribeByName("drones", true);
    assert(sub_res.has_value() && sub_res->table_id == tid);

    auto snap_push = subscriber.ReadPush();
    assert(snap_push.has_value());
    assert(snap_push->event_type == PushEventType::TableSnapshot);
    assert(snap_push->table_id == tid);
    {
        WbinReader r(snap_push->payload);
        uint32_t cnt = 0;
        assert(r.ReadU32(cnt) && cnt == 2);
    }

    // Mutate drone 1 from writer -> subscriber must receive live TableDelta push!
    auto upd = writer.RowUpdate(tid, pk_idx, EncodeDrone(1, 99.0, 88.0));
    assert(upd.has_value() && *upd);

    auto delta_push = subscriber.ReadPush();
    assert(delta_push.has_value());
    assert(delta_push->event_type == PushEventType::TableDelta);
    assert(delta_push->table_id == tid);
    {
        WbinReader r(delta_push->payload);
        bool trunc = false;
        uint32_t ins_cnt = 0, del_cnt = 0;
        std::span<const uint8_t> ins_b, del_b;
        assert(r.ReadBool(trunc) && !trunc);
        assert(r.ReadU32(ins_cnt) && ins_cnt == 1);
        assert(r.ReadBytesSpan(ins_b) && ins_b.size() == 24);
        assert(r.ReadU32(del_cnt) && del_cnt == 1);
        assert(r.ReadBytesSpan(del_b) && del_b.size() == 24);
    }

    // Verify RowGet
    auto got = writer.RowGet(tid, 1);
    assert(got.has_value() && got->has_value() && (*got)->size() == 24);

    // Verify Stats
    auto st = writer.Stats();
    assert(st.has_value() && st->table_count == 1 && st->active_subscriptions == 1);

    subscriber.Close();
    writer.Close();
    server.Stop();
}

void TestBinaryWebSocketSamePort() {
    auto eng_res = Engine::Open(EngineOptions{.durability = DurabilityMode::Ephemeral});
    assert(eng_res.has_value());
    Server server("127.0.0.1", 0, **eng_res);
    assert(server.Start().has_value());
    const uint16_t port = server.Port();

    asio::io_context ioc;
    asio::ip::tcp::socket sock(ioc);
    sock.connect(asio::ip::tcp::endpoint(asio::ip::make_address("127.0.0.1"), port));

    // Send RFC 6455 Upgrade handshake on the EXACT same port
    const std::string hs =
        "GET / HTTP/1.1\r\n"
        "Host: 127.0.0.1\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
        "Sec-WebSocket-Version: 13\r\n\r\n";
    asio::write(sock, asio::buffer(hs));

    asio::streambuf resp_buf;
    asio::read_until(sock, resp_buf, "\r\n\r\n");
    std::string resp_str(asio::buffers_begin(resp_buf.data()), asio::buffers_end(resp_buf.data()));
    assert(resp_str.find("101 Switching Protocols") != std::string::npos);
    assert(resp_str.find("s3pPLMBiTxaQ9kYGzzhZRbK+xOo=") != std::string::npos); // RFC 6455 test vector!

    // Send a masked binary WebSocket frame carrying a Ping Request body
    Request ping_req{42, Opcode::Ping, {}};
    std::vector<uint8_t> body;
    Protocol::EncodeRequestBody(body, ping_req);

    std::vector<uint8_t> ws_msg;
    ws_msg.push_back(0x82); // FIN=1, binary opcode=2
    ws_msg.push_back(static_cast<uint8_t>(0x80 | body.size())); // MASK=1
    const uint8_t mask[4] = {0x12, 0x34, 0x56, 0x78};
    ws_msg.insert(ws_msg.end(), mask, mask + 4);
    for (size_t i = 0; i < body.size(); ++i) ws_msg.push_back(body[i] ^ mask[i & 3]);
    asio::write(sock, asio::buffer(ws_msg));

    // Read server's unmasked binary WS reply frame
    uint8_t reply_raw[128]{};
    const size_t n = sock.read_some(asio::buffer(reply_raw));
    auto dec = WsCodec::TryDecodeFrame(std::span<const uint8_t>(reply_raw, n));
    assert(dec.has_value() && dec->second.has_value());
    assert(dec->second->opcode == 0x02);
    auto ping_resp = Protocol::DecodeResponseBody(dec->second->payload);
    assert(ping_resp.has_value() && ping_resp->req_id == 42 && ping_resp->IsOk());
    assert(std::string(ping_resp->payload.begin(), ping_resp->payload.end()) == "PONG");

    sock.close();
    server.Stop();
}

void TestStrictDurabilityServerRestart() {
    const auto dir = std::filesystem::temp_directory_path() / "whiskdb_v2_strict_server_e2e";
    std::filesystem::remove_all(dir);

    TableId tid = 0;
    {
        auto eng = Engine::Open(EngineOptions{.data_dir = dir, .durability = DurabilityMode::Strict});
        assert(eng.has_value());
        Server srv("127.0.0.1", 0, **eng);
        assert(srv.Start().has_value());

        WhiskClient cli;
        assert(cli.Connect("127.0.0.1", srv.Port()).has_value());
        auto s = cli.CreateTable("t", {{"id", ColumnType::U64, false, true, false}, {"v", ColumnType::F64, false, false, false}});
        assert(s.has_value());
        tid = s->id;
        std::vector<uint8_t> row;
        { WbinWriter w(row); w.WriteU64(7); w.WriteF64(3.14159); }
        assert(cli.RowInsert(tid, row).has_value());
        cli.Close();
        srv.Stop();
    }

    // Reopen from WAL and verify data survived
    {
        auto eng2 = Engine::Open(EngineOptions{.data_dir = dir, .durability = DurabilityMode::Strict});
        assert(eng2.has_value());
        uint8_t buf[32]{};
        assert((*eng2)->Store().GetRowByPkU64(tid, 7, buf, sizeof(buf)) == 16);
    }

    std::filesystem::remove_all(dir);
}

std::vector<uint8_t> ReadRawTcpFrame(asio::ip::tcp::socket& sock) {
    uint8_t hdr[4]{};
    asio::read(sock, asio::buffer(hdr, 4));
    const uint32_t len = (static_cast<uint32_t>(hdr[0]) << 24) |
                         (static_cast<uint32_t>(hdr[1]) << 16) |
                         (static_cast<uint32_t>(hdr[2]) << 8) |
                         static_cast<uint32_t>(hdr[3]);
    std::vector<uint8_t> body(len);
    if (len > 0) {
        asio::read(sock, asio::buffer(body.data(), len));
    }
    return body;
}

void SendRawTcpFrame(asio::ip::tcp::socket& sock, const std::vector<uint8_t>& body) {
    const uint32_t len = static_cast<uint32_t>(body.size());
    uint8_t hdr[4]{
        static_cast<uint8_t>((len >> 24) & 0xff),
        static_cast<uint8_t>((len >> 16) & 0xff),
        static_cast<uint8_t>((len >> 8) & 0xff),
        static_cast<uint8_t>(len & 0xff),
    };
    asio::write(sock, asio::buffer(hdr, 4));
    if (len > 0) {
        asio::write(sock, asio::buffer(body.data(), len));
    }
}

std::vector<uint8_t> MakeMaskedWsFrame(bool fin, uint8_t opcode, std::span<const uint8_t> payload) {
    std::vector<uint8_t> out;
    out.push_back(static_cast<uint8_t>((fin ? 0x80 : 0x00) | (opcode & 0x0f)));
    if (payload.size() < 126) {
        out.push_back(static_cast<uint8_t>(0x80 | payload.size()));
    } else {
        out.push_back(0x80 | 126);
        out.push_back(static_cast<uint8_t>((payload.size() >> 8) & 0xff));
        out.push_back(static_cast<uint8_t>(payload.size() & 0xff));
    }
    const uint8_t mask[4] = {0x31, 0x41, 0x59, 0x26};
    out.insert(out.end(), mask, mask + 4);
    for (size_t i = 0; i < payload.size(); ++i) {
        out.push_back(payload[i] ^ mask[i & 3]);
    }
    return out;
}

void TestSubscribeOrderingLargeRowAndDropTableCleanup() {
    auto eng_res = Engine::Open(EngineOptions{.durability = DurabilityMode::Ephemeral});
    assert(eng_res.has_value());
    Server server("127.0.0.1", 0, **eng_res);
    assert(server.Start().has_value());
    const uint16_t port = server.Port();

    WhiskClient cli;
    assert(cli.Connect("127.0.0.1", port).has_value());
    auto s = cli.CreateTable("big_tbl", {
        {"id", ColumnType::U64, false, true, false},
        {"blob", ColumnType::String, false, false, false},
    });
    assert(s.has_value());
    const TableId tid = s->id;

    // 10 KiB row (>4 KiB fix)
    const std::string big_str(10 * 1024, 'M');
    std::vector<uint8_t> big_row;
    {
        WbinWriter w(big_row);
        w.WriteU64(1);
        w.WriteString(big_str);
    }
    assert(cli.RowInsert(tid, big_row).has_value());

    auto got = cli.RowGet(tid, 1);
    assert(got.has_value() && got->has_value());
    assert((*got)->size() == big_row.size());
    {
        WbinReader r(**got);
        uint64_t id = 0;
        std::string_view sv;
        assert(r.ReadU64(id) && r.ReadStringView(sv));
        assert(id == 1 && sv == big_str);
    }

    // Raw TCP Subscribe: Reply MUST arrive BEFORE TableSnapshot PushFrame
    asio::io_context ioc;
    asio::ip::tcp::socket raw_sock(ioc);
    raw_sock.connect(asio::ip::tcp::endpoint(asio::ip::make_address("127.0.0.1"), port));

    std::vector<uint8_t> sub_payload;
    {
        WbinWriter w(sub_payload);
        w.WriteU8(1); // send_initial_snapshot = true
        w.WriteU8(1); // by name
        w.WriteString("big_tbl");
    }
    Request sub_req{77, Opcode::Subscribe, std::move(sub_payload)};
    std::vector<uint8_t> req_body;
    Protocol::EncodeRequestBody(req_body, sub_req);
    SendRawTcpFrame(raw_sock, req_body);

    auto frame1 = ReadRawTcpFrame(raw_sock);
    auto resp = Protocol::DecodeResponseBody(frame1);
    assert(resp.has_value() && resp->req_id == 77 && resp->IsOk());

    auto frame2 = ReadRawTcpFrame(raw_sock);
    auto push = Protocol::DecodePushBody(frame2);
    assert(push.has_value() && push->event_type == PushEventType::TableSnapshot && push->table_id == tid);

    auto st1 = cli.Stats();
    assert(st1.has_value() && st1->active_subscriptions == 1);

    // DropTable clears active subscriptions
    assert(cli.DropTable(tid).has_value());
    auto st2 = cli.Stats();
    assert(st2.has_value() && st2->active_subscriptions == 0);

    raw_sock.close();
    cli.Close();
    server.Stop();
}

void TestFragmentedWebSocketWithInterleavedPing() {
    auto eng_res = Engine::Open(EngineOptions{.durability = DurabilityMode::Ephemeral});
    assert(eng_res.has_value());
    Server server("127.0.0.1", 0, **eng_res);
    assert(server.Start().has_value());

    asio::io_context ioc;
    asio::ip::tcp::socket sock(ioc);
    sock.connect(asio::ip::tcp::endpoint(asio::ip::make_address("127.0.0.1"), server.Port()));

    const std::string hs =
        "GET / HTTP/1.1\r\n"
        "Host: 127.0.0.1\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
        "Sec-WebSocket-Version: 13\r\n\r\n";
    asio::write(sock, asio::buffer(hs));

    asio::streambuf resp_buf;
    asio::read_until(sock, resp_buf, "\r\n\r\n");

    Request ping_req{123, Opcode::Ping, {}};
    std::vector<uint8_t> body;
    Protocol::EncodeRequestBody(body, ping_req);
    assert(body.size() >= 3);

    // Split into 3 fragments + interleaved WS Ping control frame
    const auto f1 = MakeMaskedWsFrame(false, 0x02, std::span<const uint8_t>(body.data(), 2));
    const std::vector<uint8_t> ping_data = {'h', 'i'};
    const auto f_ping = MakeMaskedWsFrame(true, 0x09, ping_data);
    const auto f2 = MakeMaskedWsFrame(false, 0x00, std::span<const uint8_t>(body.data() + 2, 2));
    const auto f3 = MakeMaskedWsFrame(true, 0x00, std::span<const uint8_t>(body.data() + 4, body.size() - 4));

    asio::write(sock, asio::buffer(f1));
    asio::write(sock, asio::buffer(f_ping));
    asio::write(sock, asio::buffer(f2));
    asio::write(sock, asio::buffer(f3));

    bool got_pong = false;
    bool got_resp = false;
    std::vector<uint8_t> rx_buf;
    while (!got_pong || !got_resp) {
        uint8_t tmp[256]{};
        const size_t n = sock.read_some(asio::buffer(tmp));
        rx_buf.insert(rx_buf.end(), tmp, tmp + n);

        while (!rx_buf.empty()) {
            auto dec = WsCodec::TryDecodeFrame(rx_buf);
            assert(dec.has_value());
            if (!dec->second.has_value()) break;
            const auto& frame = *dec->second;
            if (frame.opcode == 0x0A) {
                assert(frame.payload == ping_data);
                got_pong = true;
            } else if (frame.opcode == 0x02) {
                auto r = Protocol::DecodeResponseBody(frame.payload);
                assert(r.has_value() && r->req_id == 123 && r->IsOk());
                assert(std::string(r->payload.begin(), r->payload.end()) == "PONG");
                got_resp = true;
            }
            rx_buf.erase(rx_buf.begin(), rx_buf.begin() + static_cast<std::ptrdiff_t>(dec->first));
        }
    }

    sock.close();
    server.Stop();
}

void TestOffActorWasmSqlAlterAndStrictDelivery() {
    const auto dir = std::filesystem::temp_directory_path() / "whiskdb_v2_e2e_full";
    std::filesystem::remove_all(dir);

    const std::string wasm_src = R"CPP(
#include "whisk_guest.hpp"
WHISK_FUNC(add_u64) {
    whisk::Reader r(_args_ptr, _args_len);
    uint64_t a = 0, b = 0;
    if (!r.Read(a) || !r.Read(b)) return -1;
    return whisk::ok(a + b);
}
WHISK_EXPORT_META(
    whisk::fn_meta<uint64_t>("add_u64", whisk::args(whisk::arg<uint64_t>("a"), whisk::arg<uint64_t>("b")))
)
)CPP";
    auto wasm_res = test_util::CompileWasmFromSource(wasm_src, "e2e_add");
    assert(wasm_res.has_value());

    {
        auto eng_res = Engine::Open(EngineOptions{.data_dir = dir, .durability = DurabilityMode::Strict});
        assert(eng_res.has_value());
        Server server("127.0.0.1", 0, **eng_res);
        assert(server.Start().has_value());

        WhiskClient writer;
        WhiskClient sub;
        assert(writer.Connect("127.0.0.1", server.Port()).has_value());
        assert(sub.Connect("127.0.0.1", server.Port()).has_value());

        // Off-actor WhiskPublish + WhiskMeta + WhiskCall
        auto pub = writer.PublishModule("adder", *wasm_res);
        assert(pub.has_value() && pub->name == "adder");

        auto meta = writer.GetModuleMeta("adder");
        assert(meta.has_value() && meta->size() == 1 && (*meta)[0].name == "add_u64");

        std::vector<uint8_t> call_args;
        { WbinWriter w(call_args); w.WriteU64(19); w.WriteU64(23); }
        auto call_out = writer.CallWhisk("adder", "add_u64", call_args);
        assert(call_out.has_value() && call_out->size() == 8);
        {
            WbinReader r(*call_out);
            uint64_t sum = 0;
            assert(r.ReadU64(sum) && sum == 42);
        }

        // SqlQuery + AlterTable + DropIndex over TCP
#ifndef WHISKDB_DISABLE_SQL
        assert(writer.ExecuteSql("CREATE TABLE kv (id U64 PRIMARY KEY, val I64 NOT NULL)").has_value());
#else
        assert(writer.CreateTable("kv", {
            {"id", ColumnType::U64, false, true, false},
            {"val", ColumnType::I64, false, false, false},
        }).has_value());
#endif
        auto schemas = writer.ListSchema();
        assert(schemas.has_value() && schemas->size() == 1);
        const TableId tid = (*schemas)[0].id;

        auto idx_id = writer.CreateIndex(tid, "idx_val", 1, IndexKind::BTree);
        assert(idx_id.has_value());

        auto altered = writer.AlterTableAddColumn(tid, {"note", ColumnType::String, false, false, false}, std::string("init"));
        assert(altered.has_value() && altered->columns.size() == 3);

        assert(writer.DropIndex(tid, *idx_id).has_value());

        // Strict mode subscriber delivery + confirmed read
        assert(sub.Subscribe(tid, true).has_value());
        auto snap = sub.ReadPush();
        assert(snap.has_value() && snap->event_type == PushEventType::TableSnapshot);

        std::vector<uint8_t> row;
        { WbinWriter w(row); w.WriteU64(10); w.WriteI64(500); w.WriteString("strict"); }
        assert(writer.RowInsert(tid, row).has_value());

        auto delta = sub.ReadPush();
        assert(delta.has_value() && delta->event_type == PushEventType::TableDelta);

        auto got = writer.RowGet(tid, 10);
        assert(got.has_value() && got->has_value());

        sub.Close();
        writer.Close();
        server.Stop();
    }

    std::filesystem::remove_all(dir);
}

} // namespace

int main() {
    TestTcpClientAndSubscriptions();
    TestBinaryWebSocketSamePort();
    TestStrictDurabilityServerRestart();
    TestSubscribeOrderingLargeRowAndDropTableCleanup();
    TestFragmentedWebSocketWithInterleavedPing();
    TestOffActorWasmSqlAlterAndStrictDelivery();
    std::cout << "All test_server_e2e tests passed!\n";
    return 0;
}
