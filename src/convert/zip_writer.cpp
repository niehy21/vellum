#include "zip_writer.hpp"

#include <algorithm>
#include <limits>
#include <utility>

#include "../codec/png_internal.hpp"
#include "../doc/utf8.hpp"
#include "vellum/codec/codec.hpp"

namespace vellum::convert::detail {
namespace {

using Bytes = std::vector<std::byte>;

void put16(Bytes& bytes, std::uint16_t value) {
  bytes.push_back(static_cast<std::byte>(value & 255));
  bytes.push_back(static_cast<std::byte>(value >> 8));
}

void put32(Bytes& bytes, std::uint32_t value) {
  put16(bytes, static_cast<std::uint16_t>(value));
  put16(bytes, static_cast<std::uint16_t>(value >> 16));
}

bool valid_path(std::string_view name) {
  if (name.size() > 65535 || name.find_first_of("\\:") != name.npos) {
    return false;
  }
  for (;;) {
    const auto slash = name.find('/');
    auto part = name.substr(0, slash);
    if (part.empty() || part == "." || part == "..") {
      return false;
    }
    while (!part.empty()) {
      const auto cp = doc::detail::next_scalar(part);
      if (!cp || cp.value() < 32) {
        return false;
      }
    }
    if (slash == name.npos) {
      return true;
    }
    name.remove_prefix(slash + 1);
  }
}

Error oversized() {
  return {ErrorCode::ContainerLimitExceeded, 0, "ZIP archive exceeds byte or ZIP32 limits"};
}

}  // namespace

ZipWriter::ZipWriter(std::size_t budget)
    : budget_(std::min<std::size_t>(budget, std::numeric_limits<std::uint32_t>::max() - 1)) {}

Result<void> ZipWriter::add(std::string_view name, std::span<const std::byte> contents,
                            Method method) {
  if (!valid_path(name) || names_.contains(name)) {
    return Error{ErrorCode::SyntaxError, 0, "Invalid or duplicate ZIP entry name"};
  }
  // All-ones fields indicate ZIP64, which this writer never emits.
  if (names_.size() >= 65534 || contents.size() > budget_ - unpacked_) {
    return oversized();
  }
  Bytes compressed;
  auto payload = contents;
  if (method == Method::Deflate) {
    auto result = codec::make_flate_codec()->encode(contents, nullptr);
    if (!result) {
      return result.error();
    }
    compressed = std::move(result).value();
    // The built-in codec writes RFC 1950 without a preset dictionary.
    // ZIP carries just the RFC 1951 blocks between CMF/FLG and Adler-32.
    if (compressed.size() < 8 || (std::to_integer<unsigned>(compressed[1]) & 32U)) {
      return Error{ErrorCode::CodecError, 0, "Invalid Flate wrapper for ZIP"};
    }
    payload = std::span(compressed).subspan(2, compressed.size() - 6);
  } else if (method != Method::Store) {
    return Error{ErrorCode::UnsupportedCodec, 0, "Unsupported ZIP compression method"};
  }
  if (30ULL + 46 + 22 + 2 * name.size() + data_.size() + directory_.size() + payload.size() >
      budget_) {
    return oversized();
  }
  const auto crc = codec::detail::png_crc(contents);  // IEEE CRC-32 as used by PNG and ZIP.
  const auto header = [&](Bytes& target) {
    put16(target, 20);        // Version needed, 2.0.
    put16(target, 1U << 11);  // UTF-8, no trailing data descriptor.
    put16(target, static_cast<std::uint16_t>(method));
    put16(target, 0);
    put16(target, 33);  // DOS 1980-01-01 00:00:00.
    put32(target, crc);
    put32(target, static_cast<std::uint32_t>(payload.size()));
    put32(target, static_cast<std::uint32_t>(contents.size()));
    put16(target, static_cast<std::uint16_t>(name.size()));
    put16(target, 0);  // No extra fields.
  };
  const auto filename = std::as_bytes(std::span(name));
  const auto offset = static_cast<std::uint32_t>(data_.size());
  put32(data_, 0x04034b50);
  header(data_);
  data_.insert(data_.end(), filename.begin(), filename.end());
  data_.insert(data_.end(), payload.begin(), payload.end());

  put32(directory_, 0x02014b50);
  put16(directory_, 20);  // Made by 2.0, DOS.
  header(directory_);
  put16(directory_, 0);  // Comment length.
  put16(directory_, 0);  // Disk number.
  put16(directory_, 0);  // Internal attributes.
  put32(directory_, 0);  // External attributes.
  put32(directory_, offset);
  directory_.insert(directory_.end(), filename.begin(), filename.end());
  unpacked_ += contents.size();
  names_.emplace(name);
  return {};
}

Result<Bytes> ZipWriter::finish() && {
  if (budget_ < 22) {
    return oversized();
  }
  const auto start = static_cast<std::uint32_t>(data_.size());
  data_.insert(data_.end(), directory_.begin(), directory_.end());
  put32(data_, 0x06054b50);
  put16(data_, 0);
  put16(data_, 0);
  put16(data_, static_cast<std::uint16_t>(names_.size()));
  put16(data_, static_cast<std::uint16_t>(names_.size()));
  put32(data_, static_cast<std::uint32_t>(directory_.size()));
  put32(data_, start);
  put16(data_, 0);
  return std::move(data_);
}

}  // namespace vellum::convert::detail
