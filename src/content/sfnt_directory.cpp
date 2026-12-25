#include "sfnt_directory.hpp"

#include "../core/sfnt_cmap.hpp"
#include "vellum/core/byte_reader.hpp"

namespace vellum::content {
namespace {
using core::sfnt::Bytes;
using core::sfnt::u16;
using core::sfnt::u32;
}  // namespace

Result<SfntTables> sfnt_directory(Bytes bytes, const SecurityLimits& limits,
                                  std::size_t face_index) {
  std::size_t base = 0;
  if (ByteReader(bytes).starts_with("ttcf")) {
    if (bytes.size() < 16 || (u32(bytes, 4) != 0x10000 && u32(bytes, 4) != 0x20000) ||
        !u32(bytes, 8) || u32(bytes, 8) > (bytes.size() - 12) / 4) {
      return Error{ErrorCode::InvalidHeader, 0, "Invalid TrueType collection"};
    }
    if (u32(bytes, 8) > limits.max_container_elements) {
      return Error{ErrorCode::ContainerLimitExceeded, 8, "Too many faces in collection"};
    }
    if (face_index >= u32(bytes, 8)) {
      return Error{ErrorCode::InvalidHeader, 8, "TrueType face index out of range"};
    }
    base = u32(bytes, 12 + face_index * 4);
  } else if (face_index != 0) {
    return Error{ErrorCode::InvalidHeader, 0, "TrueType face index out of range"};
  }
  if (base > bytes.size() || bytes.size() - base < 12) {
    return Error{ErrorCode::UnexpectedEof, base, "Truncated SFNT header"};
  }
  const auto header = bytes.subspan(base);
  if (u32(header, 0) != 0x10000 && !ByteReader(header).starts_with("true") &&
      !ByteReader(header).starts_with("OTTO")) {
    return Error{ErrorCode::InvalidHeader, base, "Unknown SFNT signature"};
  }
  const std::size_t count = u16(header, 4);
  if (count > limits.max_container_elements) {
    return Error{ErrorCode::ContainerLimitExceeded, base, "Too many SFNT tables"};
  }
  if (count > (header.size() - 12) / 16) {
    return Error{ErrorCode::UnexpectedEof, base, "Truncated SFNT directory"};
  }
  SfntTables tables;
  for (std::size_t i = 0; i < count; ++i) {
    const auto pos = 12 + i * 16;
    const std::string_view tag(reinterpret_cast<const char*>(header.data() + pos), 4);
    // TTC table offsets are relative to the collection, even for shared tables.
    auto table = ByteReader(bytes).slice(u32(header, pos + 8), u32(header, pos + 12));
    if (!table) {
      return Error{ErrorCode::UnexpectedEof, base + pos, "SFNT table exceeds font data"};
    }
    if (!tables.emplace(tag, *table).second) {
      return Error{ErrorCode::SyntaxError, base + pos, "Duplicate SFNT table"};
    }
  }
  return tables;
}

}  // namespace vellum::content
