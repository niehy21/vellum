#include "vellum/crypto/asn1.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <limits>
#include <ranges>

#include "../doc/utf8.hpp"
#include "vellum/crypto/primitives.hpp"

namespace vellum::crypto {
namespace {

using Byte = std::byte;
using U64 = std::uint64_t;

unsigned octet(Byte b) {
  return std::to_integer<unsigned>(b);
}

bool valid_utf8(DerView bytes) {
  while (!bytes.empty()) {
    const auto lead = octet(bytes.front());
    bytes = bytes.subspan(1);
    if (lead < 0x80) {
      continue;
    }
    if (lead < 0xc2 || lead > 0xf4) {
      return false;
    }
    const unsigned count = lead < 0xe0 ? 1 : lead < 0xf0 ? 2 : 3;
    if (bytes.size() < count) {
      return false;
    }
    const auto next = octet(bytes[0]);
    if ((lead == 0xe0 && next < 0xa0) || (lead == 0xed && next >= 0xa0) ||
        (lead == 0xf0 && next < 0x90) || (lead == 0xf4 && next >= 0x90)) {
      return false;  // Overlong sequences, surrogate halves, or beyond U+10FFFF.
    }
    for (auto b : bytes.first(count)) {
      if ((octet(b) & 0xc0U) != 0x80U) {
        return false;
      }
    }
    bytes = bytes.subspan(count);
  }
  return true;
}

bool valid_time(DerView bytes, bool generalized) {
  const std::size_t digits = generalized ? 14 : 12;
  if (bytes.size() <= digits || bytes.back() != Byte{'Z'}) {
    return false;
  }
  bytes = bytes.first(bytes.size() - 1);
  if (bytes.size() != digits && (!generalized || bytes.size() <= digits + 1 ||
                                 bytes[digits] != Byte{'.'} || bytes.back() == Byte{'0'})) {
    return false;
  }
  for (std::size_t i = 0; i < bytes.size(); ++i) {
    if (i != digits && (bytes[i] < Byte{'0'} || bytes[i] > Byte{'9'})) {
      return false;
    }
  }
  std::size_t pos = 0;
  const auto pair = [&]() {
    const unsigned result = 10 * (octet(bytes[pos]) - '0') + (octet(bytes[pos + 1]) - '0');
    pos += 2;
    return result;
  };
  const unsigned year = pair();
  const unsigned full = generalized ? year * 100 + pair() : year + (year < 50 ? 2000 : 1900);
  const std::chrono::month month{pair()};
  const std::chrono::day day{pair()};
  const auto date = std::chrono::year{static_cast<int>(full)} / month / day;
  const auto hour = pair();
  const auto minute = pair();
  const auto second = pair();
  return date.ok() && hour < 24 && minute < 60 && second < 60;
}

// The first two OID arcs are combined *before* base-128 encoding. Even this
// initial subidentifier may span more than one octet (e.g. 2.999.3).
bool next_arc(DerView& bytes, U64& arc) {
  arc = 0;
  if (bytes.empty() || bytes.front() == Byte{0x80}) {
    return false;
  }
  while (!bytes.empty()) {
    if (arc > (std::numeric_limits<U64>::max() >> 7U)) {
      return false;
    }
    const unsigned part = octet(bytes.front());
    bytes = bytes.subspan(1);
    arc = (arc << 7U) | (part & 0x7fU);
    if (part < 128) {
      return true;
    }
  }
  return false;
}

bool valid_value(std::uint8_t tag, DerView bytes) {
  switch (tag) {
    case 0x01:
      return bytes.size() == 1 && (bytes.front() == Byte{} || bytes.front() == Byte{0xff});
    case 0x02:
    case 0x0a:
      return !bytes.empty() &&
             (bytes.size() == 1 || !((bytes[0] == Byte{} && bytes[1] < Byte{0x80}) ||
                                     (bytes[0] == Byte{0xff} && bytes[1] >= Byte{0x80})));
    case 0x03:
      return !bytes.empty() && octet(bytes.front()) <= 7 &&
             (bytes.size() > 1 || bytes.front() == Byte{}) &&
             (octet(bytes.back()) & ((1U << octet(bytes.front())) - 1)) == 0;
    case 0x05:
      return bytes.empty();
    case 0x06: {
      U64 arc;
      do {
        if (!next_arc(bytes, arc)) {
          return false;
        }
      } while (!bytes.empty());
      return true;
    }
    case 0x0c:
      return valid_utf8(bytes);
    case 0x13:
      return std::ranges::all_of(bytes, [](Byte b) {
        constexpr std::string_view chars =
            "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789 '()+,-./:=?";
        return chars.find(static_cast<char>(b)) != chars.npos;
      });
    case 0x16:
      return std::ranges::all_of(bytes, [](Byte b) { return b < Byte{128}; });
    case 0x17:
    case 0x18:
      return valid_time(bytes, tag == 0x18);
    case 0x1e:
      if (bytes.size() % 2 != 0) {
        return false;
      }
      for (std::size_t i = 0; i < bytes.size(); i += 2) {
        if (bytes[i] >= Byte{0xd8} && bytes[i] <= Byte{0xdf}) {
          return false;
        }
      }
      return true;
    default:
      return true;
  }
}

struct Tlv {
  std::uint8_t tag;
  DerView value;
  std::size_t size;
};

Result<Tlv> parse_tlv(DerView bytes, std::size_t offset, const SecurityLimits& limits) {
  if (bytes.size() < 2) {
    return Error{ErrorCode::UnexpectedEof, offset, "Truncated DER header"};
  }
  const auto tag = std::to_integer<std::uint8_t>(bytes[0]);
  if ((tag & 0x1f) == 0x1f || tag == 0 || tag == 0x10 || tag == 0x11 ||
      (tag >= 0x20 && tag < 0x40 && tag != 0x30 && tag != 0x31)) {
    return Error{ErrorCode::SyntaxError, offset, "Invalid or unsupported DER tag"};
  }
  std::size_t header = 2;
  std::size_t size = octet(bytes[1]);
  if (size >= 128) {
    const auto count = size - 128;
    if (count == 0 || count > sizeof(std::size_t) || count > bytes.size() - header ||
        bytes[header] == Byte{}) {
      return Error{ErrorCode::SyntaxError, offset + 1, "Invalid DER length"};
    }
    size = 0;
    for (const auto b : bytes.subspan(header, count)) {
      size = (size << 8U) | octet(b);
    }
    header += count;
    if (size < 128) {
      return Error{ErrorCode::SyntaxError, offset + 1, "Non-canonical DER length"};
    }
  }
  if (size > bytes.size() - header) {
    return Error{ErrorCode::UnexpectedEof, offset, "Truncated DER value"};
  }
  if (size > limits.max_string_bytes) {
    return Error{ErrorCode::StringLimitExceeded, offset, "DER value exceeds size limit"};
  }
  return Tlv{tag, bytes.subspan(header, size), header + size};
}

// Validate the complete subtree even if the application skips an optional
// attribute. Keep offsets into the original input, never copy value bytes.
Result<void> validate_tree(const Tlv& root, std::size_t offset, const SecurityLimits& limits) {
  struct Frame {
    DerView rest;
    std::size_t count = 0;
  };
  std::vector<Frame> stack;
  std::size_t remaining = limits.max_object_count;
  Tlv node = root;
  for (;;) {
    if (remaining == 0) {
      return Error{ErrorCode::ContainerLimitExceeded, offset, "DER object limit exceeded"};
    }
    --remaining;
    if ((node.tag & 0x20) != 0) {
      if (stack.size() >= limits.max_nesting_depth) {
        return Error{ErrorCode::NestingDepthExceeded, offset, "DER nesting limit exceeded"};
      }
      stack.push_back({node.value});
      offset += node.size - node.value.size();
    } else {
      if (!valid_value(node.tag, node.value)) {
        return Error{ErrorCode::SyntaxError, offset, "Non-canonical DER value"};
      }
      offset += node.size;
    }
    while (!stack.empty() && stack.back().rest.empty()) {
      stack.pop_back();
    }
    if (stack.empty()) {
      return {};
    }
    auto& frame = stack.back();
    if (frame.count++ >= limits.max_container_elements) {
      return Error{ErrorCode::ContainerLimitExceeded, offset, "Too many DER elements"};
    }
    auto next = parse_tlv(frame.rest, offset, limits);
    if (!next) {
      return next.error();
    }
    node = next.value();
    frame.rest = frame.rest.subspan(node.size);
  }
}

}  // namespace

Result<DerValue> DerReader::read() {
  if (elements_ >= limits_.max_container_elements) {
    return Error{ErrorCode::ContainerLimitExceeded, offset_, "Too many DER elements"};
  }
  auto parsed = parse_tlv(input_, offset_, limits_);
  if (!parsed) {
    return parsed.error();
  }
  const auto& node = parsed.value();
  if (!validated_) {
    auto status = validate_tree(node, offset_, limits_);
    if (!status) {
      return status.error();
    }
  }
  DerValue result;
  result.tag = node.tag;
  result.value = node.value;
  result.encoded = input_.first(node.size);
  result.limits_ = limits_;
  result.value_offset_ = offset_ + node.size - node.value.size();
  input_ = input_.subspan(node.size);
  offset_ += node.size;
  ++elements_;
  return result;
}

Result<DerValue> DerReader::read(std::uint8_t expected_tag) {
  if (!empty() && expected_tag != peek_tag()) {
    return Error{ErrorCode::SyntaxError, offset_, "Unexpected DER tag"};
  }
  return read();
}

DerReader DerValue::reader() const {
  DerReader children(value, limits_);
  children.offset_ = value_offset_;
  children.validated_ = (tag & 0x20) != 0;
  return children;
}

Result<std::string> DerValue::oid() const {
  if (tag != 0x06) {
    return Error{ErrorCode::SyntaxError, value_offset_, "Expected DER OBJECT IDENTIFIER"};
  }
  return decode_oid(value, limits_);
}

Result<std::string> DerValue::text() const {
  if (tag == 0x1e) {
    std::string text;
    for (std::size_t i = 0; i + 1 < value.size(); i += 2) {
      doc::detail::append_utf8(text, (octet(value[i]) << 8U) | octet(value[i + 1]));
      if (text.size() > limits_.max_string_bytes) {
        return Error{ErrorCode::StringLimitExceeded, value_offset_, "Decoded BMPString too long"};
      }
    }
    return text;
  }
  if (tag != 0x0c && tag != 0x13 && tag != 0x16 && tag != 0x17 && tag != 0x18) {
    return Error{ErrorCode::SyntaxError, value_offset_, "Expected a DER text value"};
  }
  return std::string(reinterpret_cast<const char*>(value.data()), value.size());
}

Result<std::string> decode_oid(DerView value, SecurityLimits limits) {
  std::string result;
  const auto size = value.size();
  do {
    U64 arc;
    if (!next_arc(value, arc)) {
      return Error{ErrorCode::SyntaxError, size - value.size(), "Invalid DER OID arc"};
    }
    if (result.empty()) {
      const unsigned first = arc >= 80 ? 2 : arc >= 40 ? 1 : 0;
      result += static_cast<char>('0' + first);
      arc -= first * 40;
    }
    result += '.';
    result += std::to_string(arc);
    if (result.size() > limits.max_string_bytes) {
      return Error{ErrorCode::StringLimitExceeded, 0, "Decoded OID exceeds size limit"};
    }
  } while (!value.empty());
  return result;
}

Result<DerBytes> decode_pem_block(std::string_view text, std::string_view label,
                                  SecurityLimits limits) {
  if (text.size() > limits.max_string_bytes || label.size() > limits.max_string_bytes) {
    return Error{ErrorCode::StringLimitExceeded, 0, "PEM input exceeds size limit"};
  }
  if (label.empty() || label.find_first_of("\r\n") != label.npos) {
    return Error{ErrorCode::SyntaxError, 0, "Invalid PEM label"};
  }
  const auto begin = "-----BEGIN " + std::string(label) + "-----";
  const auto end = "-----END " + std::string(label) + "-----";
  const auto start = text.find(begin);
  if (start == text.npos) {
    return Error{ErrorCode::NotFound, 0, "PEM block not found"};
  }
  const auto pos = start + begin.size();
  const auto stop = text.find(end, pos);
  if (stop == text.npos) {
    return Error{ErrorCode::UnexpectedEof, pos, "Missing PEM end marker"};
  }
  constexpr std::string_view alphabet =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  DerBytes decoded;
  decoded.reserve((stop - pos) / 4 * 3);
  unsigned bits = 0, available = 0, padding = 0;
  for (std::size_t i = pos; i < stop; ++i) {
    const auto c = text[i];
    if (c == ' ' || c == '\r' || c == '\n' || c == '\t') {
      continue;
    }
    if (c == '=' && padding < 2) {
      ++padding;
      continue;
    }
    const auto digit = alphabet.find(c);
    if (digit == alphabet.npos || padding != 0) {
      secure_zero(decoded);
      return Error{ErrorCode::SyntaxError, i, "Invalid PEM base64"};
    }
    bits = (bits << 6U) | static_cast<unsigned>(digit);
    available += 6;
    if (available >= 8) {
      available -= 8;
      decoded.push_back(static_cast<Byte>((bits >> available) & 255U));
    }
  }
  if (decoded.empty() || available != padding * 2 || (bits & ((1U << available) - 1)) != 0) {
    secure_zero(decoded);
    return Error{ErrorCode::SyntaxError, stop, "Invalid PEM base64 padding"};
  }
  return decoded;
}

DerBytes der_tlv(std::uint8_t tag, DerView value) {
  DerBytes result;
  auto size = value.size();
  result.reserve(2 + sizeof(size) + size);
  result.push_back(static_cast<Byte>(tag));
  if (size < 128) {
    result.push_back(static_cast<Byte>(size));
  } else {
    std::array<Byte, sizeof(size)> length;
    auto pos = length.size();
    while (size != 0) {
      length[--pos] = static_cast<Byte>(size & 255U);
      size >>= 8U;
    }
    result.push_back(static_cast<Byte>(0x80U | (length.size() - pos)));
    for (; pos < length.size(); ++pos) {
      result.push_back(length[pos]);
    }
  }
  result.insert(result.end(), value.begin(), value.end());
  return result;
}

namespace {
DerBytes constructed(std::uint8_t tag, std::span<const DerView> children) {
  DerBytes content;
  for (auto child : children) {
    content.insert(content.end(), child.begin(), child.end());
  }
  return der_tlv(tag, content);
}
}  // namespace

DerBytes der_sequence(std::initializer_list<DerView> children) {
  return constructed(0x30, children);
}

DerBytes der_set(std::initializer_list<DerView> children) {
  std::vector<DerView> sorted(children);
  std::ranges::sort(sorted,
                    [](auto a, auto b) { return std::ranges::lexicographical_compare(a, b); });
  return constructed(0x31, sorted);
}

DerBytes der_integer(std::uint64_t value) {
  std::array<Byte, sizeof(value)> bytes{};
  for (auto& b : std::views::reverse(bytes)) {
    b = static_cast<Byte>(value & 255U);
    value >>= 8U;
  }
  return der_integer(bytes);
}

DerBytes der_integer(DerView bytes) {
  while (!bytes.empty() && bytes.front() == Byte{}) {
    bytes = bytes.subspan(1);
  }
  if (bytes.empty() || bytes.front() >= Byte{0x80}) {
    DerBytes positive{Byte{}};
    positive.insert(positive.end(), bytes.begin(), bytes.end());
    return der_tlv(0x02, positive);
  }
  return der_tlv(0x02, bytes);
}

DerBytes der_oid(std::string_view dotted) {
  DerBytes bytes;
  unsigned index = 0;
  U64 first = 0;
  for (;;) {
    const auto dot = dotted.find('.');
    const auto digits = dotted.substr(0, dot);
    if (digits.empty() || (digits.size() > 1 && digits.front() == '0')) {
      return {};
    }
    U64 arc;
    const auto* end = digits.data() + digits.size();
    const auto result = std::from_chars(digits.data(), end, arc);
    if (result.ec != std::errc{} || result.ptr != end) {
      return {};
    }
    if (index == 0) {
      if (arc > 2) {
        return {};
      }
      first = arc;
    } else {
      if (index == 1) {
        if ((first < 2 && arc >= 40) || arc > std::numeric_limits<U64>::max() - first * 40) {
          return {};
        }
        arc += first * 40;
      }
      const auto start = bytes.size();
      bytes.push_back(static_cast<Byte>(arc & 127U));
      while ((arc >>= 7U) != 0) {
        bytes.push_back(static_cast<Byte>((arc & 127U) | 128U));
      }
      std::ranges::reverse(std::span(bytes).subspan(start));
    }
    ++index;
    if (dot == dotted.npos) {
      break;
    }
    dotted.remove_prefix(dot + 1);
  }
  return index >= 2 ? der_tlv(0x06, bytes) : DerBytes{};
}

DerBytes der_null() {
  return der_tlv(0x05, {});
}

DerBytes der_bit_string(DerView octets) {
  DerBytes bytes{Byte{}};
  bytes.insert(bytes.end(), octets.begin(), octets.end());
  return der_tlv(0x03, bytes);
}

DerBytes der_octet_string(DerView octets) {
  return der_tlv(0x04, octets);
}

DerBytes der_context_explicit(std::uint8_t index, DerView encoded_child) {
  return der_context_implicit(index, encoded_child, true);
}

DerBytes der_context_implicit(std::uint8_t index, DerView value, bool constructed_tag) {
  if (index >= 31) {
    return {};
  }
  return der_tlv(static_cast<std::uint8_t>((constructed_tag ? 0xa0 : 0x80) | index), value);
}

}  // namespace vellum::crypto
