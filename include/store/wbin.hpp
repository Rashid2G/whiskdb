#ifndef WHISKDB_STORE_WBIN_HPP
#define WHISKDB_STORE_WBIN_HPP

#include "errors.hpp"
#include "store/schema.hpp"
#include "store/types.hpp"

#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace database {

/**
 * @brief Zero-overhead little-endian binary writer for WBIN row and protocol payloads.
 */
class WbinWriter {
public:
    explicit WbinWriter(std::vector<uint8_t>& out) noexcept : out_(out) {}

    void WriteU8(uint8_t v) { out_.push_back(v); }
    void WriteBool(bool v) { out_.push_back(v ? 1 : 0); }

    void WriteU16(uint16_t v) { WritePod(v); }
    void WriteI32(int32_t v)  { WritePod(v); }
    void WriteU32(uint32_t v) { WritePod(v); }
    void WriteI64(int64_t v)  { WritePod(v); }
    void WriteU64(uint64_t v) { WritePod(v); }
    void WriteF32(float v)    { WritePod(v); }
    void WriteF64(double v)   { WritePod(v); }

    void WriteRaw(std::span<const uint8_t> data) {
        if (!data.empty()) {
            const size_t old = out_.size();
            out_.resize(old + data.size());
            std::memcpy(out_.data() + old, data.data(), data.size());
        }
    }

    void WriteBytes(std::span<const uint8_t> data) {
        WriteU32(static_cast<uint32_t>(data.size()));
        WriteRaw(data);
    }

    void WriteString(std::string_view s) {
        WriteU32(static_cast<uint32_t>(s.size()));
        if (!s.empty()) {
            const size_t old = out_.size();
            out_.resize(old + s.size());
            std::memcpy(out_.data() + old, s.data(), s.size());
        }
    }

private:
    template <typename T>
    void WritePod(T v) {
        const size_t old = out_.size();
        out_.resize(old + sizeof(T));
        std::memcpy(out_.data() + old, &v, sizeof(T));
    }

    std::vector<uint8_t>& out_;
};

/**
 * @brief Bounds-checked zero-copy little-endian binary reader for WBIN payloads.
 */
class WbinReader {
public:
    explicit WbinReader(std::span<const uint8_t> buf) noexcept : data_(buf.data()), size_(buf.size()) {}
    WbinReader(const uint8_t* data, size_t size) noexcept : data_(data), size_(size) {}

    size_t Offset() const noexcept { return pos_; }
    size_t Remaining() const noexcept { return size_ - pos_; }
    bool Eof() const noexcept { return pos_ == size_; }
    void SetOffset(size_t pos) noexcept { pos_ = pos; }

    bool ReadU8(uint8_t& v) noexcept { return ReadPod(v); }
    bool ReadBool(bool& v) noexcept {
        uint8_t b = 0;
        if (!ReadPod(b) || b > 1) return false;
        v = (b != 0);
        return true;
    }
    bool ReadU16(uint16_t& v) noexcept { return ReadPod(v); }
    bool ReadI32(int32_t& v) noexcept  { return ReadPod(v); }
    bool ReadU32(uint32_t& v) noexcept { return ReadPod(v); }
    bool ReadI64(int64_t& v) noexcept  { return ReadPod(v); }
    bool ReadU64(uint64_t& v) noexcept { return ReadPod(v); }
    bool ReadF32(float& v) noexcept    { return ReadPod(v); }
    bool ReadF64(double& v) noexcept   { return ReadPod(v); }

    bool ReadStringView(std::string_view& out) noexcept {
        uint32_t len = 0;
        if (!ReadU32(len) || len > Remaining()) return false;
        out = std::string_view(reinterpret_cast<const char*>(data_ + pos_), len);
        pos_ += len;
        return true;
    }

    bool ReadBytesSpan(std::span<const uint8_t>& out) noexcept {
        uint32_t len = 0;
        if (!ReadU32(len) || len > Remaining()) return false;
        out = std::span<const uint8_t>(data_ + pos_, len);
        pos_ += len;
        return true;
    }

    bool Skip(size_t n) noexcept {
        if (n > Remaining()) return false;
        pos_ += n;
        return true;
    }

private:
    template <typename T>
    bool ReadPod(T& v) noexcept {
        if (sizeof(T) > Remaining()) return false;
        std::memcpy(&v, data_ + pos_, sizeof(T));
        pos_ += sizeof(T);
        return true;
    }

    const uint8_t* data_{nullptr};
    size_t size_{0};
    size_t pos_{0};
};

/// Validates a single WBIN-encoded row against schema and returns its exact byte length.
Result<size_t> ValidateWbinRow(const TableSchema& schema, std::span<const uint8_t> buf) noexcept;

/// Decodes a WBIN key payload (matching column type) into a zero-copy KeyView.
Result<KeyView> DecodeWbinKey(ColumnType type, std::span<const uint8_t> key_bytes) noexcept;

/// Encodes a KeyView into WBIN bytes.
void EncodeWbinKey(const KeyView& key, std::vector<uint8_t>& out);

/// Extracts a column's KeyView directly from a validated WBIN row buffer (zero-alloc).
KeyView ExtractKeyFromWbin(const TableSchema& schema, ColId col, std::span<const uint8_t> row_bytes) noexcept;

/// Encodes/decodes cold-path Values vector to/from WBIN row bytes (for CLI / tests / formatting).
Result<std::vector<uint8_t>> EncodeRowValuesToWbin(const TableSchema& schema, std::span<const Value> values);
Result<std::vector<Value>> DecodeWbinRowToValues(const TableSchema& schema, std::span<const uint8_t> row_bytes);

} // namespace database

#endif // WHISKDB_STORE_WBIN_HPP
