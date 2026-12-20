#ifndef WHISKDB_NETWORK_PROTOCOL_HPP
#define WHISKDB_NETWORK_PROTOCOL_HPP

#include "common/types.hpp"
#include "errors.hpp"
#include "network/framing.hpp"

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace database {

/**
 * @brief Lean WhiskDB v2 wire protocol opcodes (shared by Raw Binary TCP and Binary WebSocket).
 */
enum class Opcode : uint8_t {
    // Control & Schema
    Ping            = 0x01,
    Stats           = 0x02,
    ListSchema      = 0x03,
    CreateTable     = 0x04,
    DropTable       = 0x05,
    CreateIndex     = 0x06,
    Snapshot        = 0x07,
    SqlQuery        = 0x08,
    DropIndex       = 0x09,
    AlterTable      = 0x0A,
    Auth            = 0x0B,

    // Direct Zero-SQL Table CRUD (for Studio GUI & native clients)
    TableScan       = 0x10,
    RowGet          = 0x11,
    RowInsert       = 0x12,
    RowUpdate       = 0x13,
    RowDelete       = 0x14,
    RowsInsertBatch = 0x15,
    RowsUpdateBatch = 0x16,
    TableClear      = 0x17,

    // WASM Functions
    WhiskPublish    = 0x20,
    WhiskCall       = 0x21,
    WhiskList       = 0x22,
    WhiskDelete     = 0x23,
    WhiskMeta       = 0x24,
    WhiskLogs       = 0x25,
    WhiskGet        = 0x26,
    WhiskPut        = 0x27,
    WhiskRunLogs    = 0x28,

    // Real-Time Table Subscriptions
    Subscribe       = 0x30,
    Unsubscribe     = 0x31,
};

enum class PushEventType : uint8_t {
    TableDelta    = 0x01, // Commit diff for a subscribed table (inserts/deletes/truncate)
    TableSnapshot = 0x02, // Initial atomic snapshot sent right after Subscribe
};

constexpr bool IsValidOpcode(uint8_t raw) noexcept {
    switch (static_cast<Opcode>(raw)) {
        case Opcode::Ping:
        case Opcode::Stats:
        case Opcode::ListSchema:
        case Opcode::CreateTable:
        case Opcode::DropTable:
        case Opcode::CreateIndex:
        case Opcode::Snapshot:
        case Opcode::SqlQuery:
        case Opcode::DropIndex:
        case Opcode::AlterTable:
        case Opcode::Auth:
        case Opcode::TableScan:
        case Opcode::RowGet:
        case Opcode::RowInsert:
        case Opcode::RowUpdate:
        case Opcode::RowDelete:
        case Opcode::RowsInsertBatch:
        case Opcode::RowsUpdateBatch:
        case Opcode::TableClear:
        case Opcode::WhiskPublish:
        case Opcode::WhiskCall:
        case Opcode::WhiskList:
        case Opcode::WhiskDelete:
        case Opcode::WhiskMeta:
        case Opcode::WhiskLogs:
        case Opcode::WhiskGet:
        case Opcode::WhiskPut:
        case Opcode::WhiskRunLogs:
        case Opcode::Subscribe:
        case Opcode::Unsubscribe:
            return true;
    }
    return false;
}

constexpr std::string_view ToString(Opcode op) noexcept {
    switch (op) {
        case Opcode::Ping:            return "Ping";
        case Opcode::Stats:           return "Stats";
        case Opcode::ListSchema:      return "ListSchema";
        case Opcode::CreateTable:     return "CreateTable";
        case Opcode::DropTable:       return "DropTable";
        case Opcode::CreateIndex:     return "CreateIndex";
        case Opcode::Snapshot:        return "Snapshot";
        case Opcode::SqlQuery:        return "SqlQuery";
        case Opcode::DropIndex:       return "DropIndex";
        case Opcode::AlterTable:      return "AlterTable";
        case Opcode::Auth:            return "Auth";
        case Opcode::TableScan:       return "TableScan";
        case Opcode::RowGet:          return "RowGet";
        case Opcode::RowInsert:       return "RowInsert";
        case Opcode::RowUpdate:       return "RowUpdate";
        case Opcode::RowDelete:       return "RowDelete";
        case Opcode::RowsInsertBatch: return "RowsInsertBatch";
        case Opcode::RowsUpdateBatch: return "RowsUpdateBatch";
        case Opcode::TableClear:      return "TableClear";
        case Opcode::WhiskPublish:    return "WhiskPublish";
        case Opcode::WhiskCall:       return "WhiskCall";
        case Opcode::WhiskList:       return "WhiskList";
        case Opcode::WhiskDelete:     return "WhiskDelete";
        case Opcode::WhiskMeta:       return "WhiskMeta";
        case Opcode::WhiskLogs:       return "WhiskLogs";
        case Opcode::WhiskGet:        return "WhiskGet";
        case Opcode::WhiskPut:        return "WhiskPut";
        case Opcode::WhiskRunLogs:    return "WhiskRunLogs";
        case Opcode::Subscribe:       return "Subscribe";
        case Opcode::Unsubscribe:     return "Unsubscribe";
    }
    return "Unknown";
}

struct Request {
    uint32_t req_id{1}; // non-zero for client requests; 0 reserved for server pushes
    Opcode opcode{Opcode::Ping};
    std::vector<uint8_t> payload;
};

struct Response {
    uint32_t req_id{1};
    ErrorCode status{ErrorCode::Ok};
    uint32_t exec_us{0};
    uint8_t flags{0}; // bit 0 reserved for future compression (0 = raw WBIN)
    std::vector<uint8_t> payload;

    bool IsOk() const noexcept { return status == ErrorCode::Ok; }
};

struct PushFrame {
    PushEventType event_type{PushEventType::TableDelta};
    lsn_t lsn{0};
    uint32_t table_id{0};
    uint8_t flags{0};
    std::vector<uint8_t> payload;
};

/**
 * @brief WhiskDB v2 binary wire codec.
 *
 * All frames on TCP are prefixed by `[u32 BE body_len]`. Over Binary WebSocket, each WS binary
 * message carries the exact same `body` bytes (without the redundant 4-byte TCP length prefix).
 *
 * Request body:   [u32 BE req_id][u8 opcode][payload]
 * Reply body:     [u32 BE req_id != 0][u16 BE status][u32 BE exec_us][u8 flags][payload]
 * Push body:      [u32 BE req_id == 0][u8 event_type][u64 LE lsn][u32 LE table_id][u8 flags][payload]
 */
struct Protocol {
    static constexpr size_t kRequestHeaderSize  = 5;  // req_id(4) + opcode(1)
    static constexpr size_t kResponseHeaderSize = 11; // req_id(4) + status(2) + exec_us(4) + flags(1)
    static constexpr size_t kPushHeaderSize     = 18; // req_id=0(4) + event(1) + lsn(8) + table_id(4) + flags(1)

    static void EncodeRequestBody(std::vector<uint8_t>& out, const Request& req);
    static void EncodeRequestFrame(std::vector<uint8_t>& out, const Request& req);
    static Result<Request> DecodeRequestBody(std::span<const uint8_t> body);

    static void EncodeResponseBody(std::vector<uint8_t>& out, const Response& resp);
    static void EncodeResponseFrame(std::vector<uint8_t>& out, const Response& resp);
    static Result<Response> DecodeResponseBody(std::span<const uint8_t> body);

    static void EncodePushBody(std::vector<uint8_t>& out, const PushFrame& push);
    static void EncodePushFrame(std::vector<uint8_t>& out, const PushFrame& push);
    static Result<PushFrame> DecodePushBody(std::span<const uint8_t> body);

    /// Peeks `req_id` from a server-to-client body (0 => PushFrame, non-zero => Response).
    static bool IsPushBody(std::span<const uint8_t> body) noexcept;
};

} // namespace database

namespace Database = database;

#endif // WHISKDB_NETWORK_PROTOCOL_HPP
