#ifndef WHISKDB_STORAGE_DURABILITY_HPP
#define WHISKDB_STORAGE_DURABILITY_HPP

#include "errors.hpp"

#include <cstdint>
#include <string_view>

namespace database {

/**
 * @brief Three durability modes only (all RAM-first, WAL + snapshots only).
 *
 * Strict    (sync):  physical WAL + fdatasync via non-blocking durability actor; replies wait for durable_lsn.
 * Relaxed   (async): physical WAL buffered write() to OS page cache; replies return immediately.
 * Ephemeral (ram):   pure in-memory; zero disk files, zero WAL, zero snapshots, instant boot.
 */
enum class DurabilityMode : uint8_t {
    Strict    = 0,
    Relaxed   = 1,
    Ephemeral = 2,
};

/// Parses strict|relaxed|ephemeral (case-insensitive) plus aliases sync|async|memory_only.
Result<DurabilityMode> ParseDurabilityMode(std::string_view s);

/// Canonical lowercase name: "strict" | "relaxed" | "ephemeral".
std::string_view ToString(DurabilityMode m) noexcept;

/// Physical WAL record type tags (serialized as 1 byte on disk).
enum class WalRecordType : uint8_t {
    TxDiff        = 1, // Physical row inserts/deletes/truncates + DDL ops
    ModulePublish = 2, // Persisted WASM module (name, version, sha256, bytes)
    ModuleDelete  = 3, // Deleted WASM module (name)
    Checkpoint    = 4, // Snapshot marker LSN
};

} // namespace database

namespace Database = database;

#endif // WHISKDB_STORAGE_DURABILITY_HPP
