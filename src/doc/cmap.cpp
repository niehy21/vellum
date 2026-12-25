#include "vellum/doc/cmap.hpp"

#include <algorithm>
#include <bitset>
#include <map>
#include <utility>

#include "utf8.hpp"
#include "vellum/cos/lexer.hpp"
#include "vellum/doc/encoding.hpp"

namespace vellum::doc {
namespace {

using cos::Token;
using cos::TokenKind;

// Keep the original length in the high bits, even when a code has leading zeroes.
constexpr std::uint64_t key(std::uint32_t code, std::size_t length) noexcept {
  return (static_cast<std::uint64_t>(length) << 32) | code;
}

std::uint32_t big_endian(std::string_view bytes) noexcept {
  std::uint32_t value = 0;
  for (char c : bytes) {
    value = (value << 8) | static_cast<unsigned char>(c);
  }
  return value;
}

struct CodeSpace {
  std::uint32_t low;
  std::uint32_t high;
  std::size_t length;

  // ISO 32000-2 §9.7.6.2 compares corresponding bytes independently.
  bool contains(std::uint32_t code) const noexcept {
    for (std::size_t n = 0; n < length; ++n) {
      const auto mask = 0xffU << (n * 8);
      if ((code & mask) < (low & mask) || (code & mask) > (high & mask)) {
        return false;
      }
    }
    return true;
  }

  // Two different lengths are ambiguous when the shorter code can be a
  // prefix of the longer one. Compare the common leading byte intervals.
  bool overlaps(const CodeSpace& other) const noexcept {
    for (std::size_t n = 1; n <= std::min(length, other.length); ++n) {
      const auto a = (length - n) * 8;
      const auto b = (other.length - n) * 8;
      if (((high >> a) & 0xff) < ((other.low >> b) & 0xff) ||
          ((other.high >> b) & 0xff) < ((low >> a) & 0xff)) {
        return false;
      }
    }
    return true;
  }
};

bool surrogate(std::uint32_t cp) {
  return cp >= 0xd800 && cp <= 0xdfff;
}

std::optional<std::uint32_t> surrogate_pair(std::uint32_t high, std::uint32_t low) {
  if (high < 0xd800 || high > 0xdbff || low < 0xdc00 || low > 0xdfff) {
    return std::nullopt;
  }
  return 0x10000 + ((high - 0xd800) << 10) + low - 0xdc00;
}

// A sequential range increments only the final scalar of the UTF-16BE target.
struct Destination {
  std::string prefix;
  std::uint32_t last = 0;
};

Result<Destination> utf16_destination(const Token& token) {
  std::string_view bytes = token.text;
  if (token.kind != TokenKind::HexString || bytes.empty() || bytes.size() % 2) {
    return Error{ErrorCode::SyntaxError, token.offset, "Expected a UTF-16BE CMap destination"};
  }
  Destination target;
  while (!bytes.empty()) {
    auto cp = big_endian(bytes.substr(0, 2));
    bytes.remove_prefix(2);
    if (surrogate(cp)) {
      auto pair = surrogate_pair(cp, big_endian(bytes.substr(0, 2)));
      if (!pair) {
        return Error{ErrorCode::SyntaxError, token.offset, "Invalid UTF-16BE surrogate pair"};
      }
      bytes.remove_prefix(2);
      cp = *pair;
    }
    if (bytes.empty()) {
      target.last = cp;
    } else {
      detail::append_utf8(target.prefix, cp);
    }
  }
  return target;
}

enum class Kind { CodeSpace, Unicode, Cid, NotDef };
struct Block {
  std::string_view begin;
  std::string_view end;
  Kind kind;
  bool range;
};

constexpr Block blocks[] = {
    {"begincodespacerange", "endcodespacerange", Kind::CodeSpace, true},
    {"beginbfchar", "endbfchar", Kind::Unicode, false},
    {"beginbfrange", "endbfrange", Kind::Unicode, true},
    {"begincidchar", "endcidchar", Kind::Cid, false},
    {"begincidrange", "endcidrange", Kind::Cid, true},
    {"beginnotdefchar", "endnotdefchar", Kind::NotDef, false},
    {"beginnotdefrange", "endnotdefrange", Kind::NotDef, true},
};

}  // namespace

struct CMap::Data {
  std::vector<CodeSpace> spaces;
  std::map<std::uint64_t, std::string> unicode;
  std::map<std::uint64_t, std::uint32_t> cids;
  std::map<std::uint64_t, std::uint32_t> notdef;
  std::shared_ptr<const Data> base;
  bool identity = false;
  bool unicode_input = false;
  std::size_t depth = 0;
  // Aggregate costs, including the immutable chain of inherited mappings.
  std::size_t entries = 0;
  std::size_t output_bytes = 0;
  std::size_t tokens = 0;
};

Result<CMap> CMap::predefined(std::string_view name) {
  CMap map;
  map.vertical_ = name.ends_with("-V") || name == "V";
  if (name == "H" || name == "V") {
    name = "JIS";
  } else if (name.ends_with("-H") || name.ends_with("-V")) {
    name.remove_suffix(2);
  } else {
    return Error{ErrorCode::NotFound, 0, "Unknown predefined CMap"};
  }
  auto data = std::make_shared<Data>();
  auto& spaces = data->spaces;
  if (name == "Identity") {
    spaces = {{0, 0xffff, 2}};
    data->identity = true;
  } else if (name == "UniJIS-UCS2" || name == "UniJIS-UCS2-HW" || name == "UniGB-UCS2" ||
             name == "UniCNS-UCS2" || name == "UniKS-UCS2" || name == "UniJIS-UTF16" ||
             name == "UniJIS2004-UTF16" || name == "UniGB-UTF16" || name == "UniCNS-UTF16" ||
             name == "UniKS-UTF16") {
    spaces = {{0, 0xd7ff, 2}, {0xe000, 0xffff, 2}};
    if (name.ends_with("UTF16")) {
      spaces.push_back({0xd800dc00, 0xdbffdfff, 4});
    }
    data->unicode_input = true;
  } else if (name == "90ms-RKSJ" || name == "90msp-RKSJ" || name == "90pv-RKSJ" ||
             name == "Add-RKSJ" || name == "Ext-RKSJ") {
    spaces = {{0, 0x80, 1}, {0xa0, 0xdf, 1}, {0x8140, 0x9ffc, 2}, {0xe040, 0xfcfc, 2}};
  } else if (name == "GBK-EUC" || name == "GBKp-EUC" || name == "GBK2K") {
    spaces = {{0, 0x80, 1}, {0x8140, 0xfefe, 2}};
    if (name == "GBK2K") {
      spaces.push_back({0x81308130, 0xfe39fe39, 4});
    }
  } else if (name == "KSCms-UHC" || name == "KSCms-UHC-HW") {
    spaces = {{0, 0x80, 1}, {0x8141, 0xfefe, 2}};
  } else if (name == "B5pc" || name == "ETen-B5" || name == "ETenms-B5") {
    spaces = {{0, 0x80, 1}, {0xa140, 0xfefe, 2}};
    if (name == "B5pc") {
      spaces.push_back({0xfd, 0xff, 1});
      spaces[1].high = 0xfcfe;
    }
  } else if (name == "GB-EUC" || name == "GBpc-EUC" || name == "KSC-EUC" || name == "KSCpc-EUC" ||
             name == "CNS-EUC" || name == "EUC") {
    spaces = {{0, 0x80, 1}, {0xa1a1, 0xfefe, 2}};
    if (name == "EUC") {
      spaces.push_back({0x8ea0, 0x8edf, 2});
    } else if (name == "CNS-EUC") {
      spaces.push_back({0x8ea1a1a1, 0x8ea3fefe, 4});
    }
  } else if (name == "JIS") {
    spaces = {{0x2121, 0x7e7e, 2}};
  } else {
    return Error{ErrorCode::NotFound, 0, "Unknown predefined CMap"};
  }
  map.data_ = std::move(data);
  return map;
}

std::vector<CMapCodeSpace> CMap::code_spaces() const {
  std::vector<CMapCodeSpace> result;
  if (data_) {
    for (const auto& range : data_->spaces) result.push_back({range.low, range.high, range.length});
  }
  return result;
}

CMapCode CMap::read_code(std::string_view remaining) const noexcept {
  if (remaining.empty()) {
    return {};
  }
  std::size_t skip = 1;
  if (data_) {
    std::uint32_t value = 0;
    const auto& spaces = data_->spaces;
    if (!spaces.empty()) {
      skip = std::min(remaining.size(), spaces.front().length);
    }
    for (std::size_t i = 0; i < remaining.size() && i < 4; ++i) {
      value = (value << 8) | static_cast<unsigned char>(remaining[i]);
      for (const auto& space : spaces) {
        if (space.length == i + 1 && space.contains(value)) {
          return {value, i + 1, true};
        }
      }
      // Some embedded programs omit the codespace. Recognize explicit entries only.
      if (spaces.empty()) {
        const auto k = key(value, i + 1);
        for (auto* d = data_.get(); d; d = d->base.get()) {
          if (d->cids.contains(k) || d->unicode.contains(k) || d->notdef.contains(k)) {
            return {value, i + 1, true};
          }
        }
      }
    }
  }
  return {big_endian(remaining.substr(0, skip)), skip, false};
}

std::optional<std::uint32_t> CMap::lookup_cid(std::uint32_t code,
                                              std::size_t length) const noexcept {
  if (length < 1 || length > 4) {
    return std::nullopt;
  }
  std::optional<std::uint32_t> fallback;
  const auto k = key(code, length);
  for (auto* d = data_.get(); d; d = d->base.get()) {
    if (auto it = d->cids.find(k); it != d->cids.end()) {
      return it->second;
    }
    if (d->identity && length == 2 && code <= 0xffff) {
      return code;
    }
    if (!fallback) {
      if (auto it = d->notdef.find(k); it != d->notdef.end()) {
        fallback = it->second;
      }
    }
  }
  return fallback;
}

std::string CMap::lookup_unicode(std::uint32_t code, std::size_t length) const {
  if (length < 1 || length > 4) {
    return {};
  }
  const auto k = key(code, length);
  for (auto* d = data_.get(); d; d = d->base.get()) {
    if (auto it = d->unicode.find(k); it != d->unicode.end()) {
      return it->second;
    }
    if (d->unicode_input) {
      std::string result;
      if (length == 2 && code <= 0xffff && !surrogate(code)) {
        detail::append_utf8(result, code);
      } else if (length == 4 && d->spaces.back().length == 4) {
        if (auto cp = surrogate_pair(code >> 16, code & 0xffff)) {
          detail::append_utf8(result, *cp);
        }
      }
      return result;
    }
  }
  return {};
}

std::map<std::uint32_t, std::uint16_t> CMap::identity_codes() const {
  std::map<std::uint32_t, std::uint16_t> codes;
  std::bitset<65536> seen;
  for (auto* d = data_.get(); d; d = d->base.get()) {
    const auto end = d->unicode.upper_bound(key(0xffff, 2));
    for (auto it = d->unicode.lower_bound(key(0, 2)); it != end; ++it) {
      const auto cid = static_cast<std::uint16_t>(it->first);
      if (!seen.test(cid)) {
        seen.set(cid);
        std::string_view text = it->second;
        if (auto cp = detail::next_scalar(text); cp && text.empty()) {
          codes.try_emplace(cp.value(), cid);
        }
      }
    }
  }
  return codes;
}

// Consume just the declarative CMap operators. No PostScript code is executed.
class CMap::Parser {
public:
  Parser(std::span<const std::byte> bytes, ParseOptions opts, std::vector<Diagnostic>* diagnostics)
      : lexer_(ByteReader(bytes), std::move(opts), diagnostics),
        limits_(lexer_.options().limits),
        tokens_(limits_.max_content_ops),
        entries_(limits_.max_container_elements),
        output_bytes_(limits_.max_decompressed_bytes) {}

  Result<CMap> run(std::shared_ptr<const CMap> base) {
    if (base && base->data_) {
      const auto& parent = *base->data_;
      if (parent.entries > entries_ || parent.tokens > tokens_) {
        return Error{ErrorCode::ContainerLimitExceeded, 0, "Inherited CMap exceeds limits"};
      }
      if (parent.output_bytes > output_bytes_) {
        return Error{ErrorCode::DecompressionLimitExceeded, 0,
                     "Inherited CMap exceeds output limit"};
      }
      entries_ -= parent.entries;
      tokens_ -= parent.tokens;
      output_bytes_ -= parent.output_bytes;
    }
    Token prev;
    std::optional<bool> vertical;
    bool usecmap = false;
    bool in_cmap = false;
    for (;;) {
      if (auto r = advance(); !r) {
        return r.error();
      }
      if (token_.kind == TokenKind::Eof) {
        break;
      }
      if (token_.kind == TokenKind::ArrayBegin || token_.kind == TokenKind::DictBegin ||
          keyword("{")) {
        if (auto r = skip_literal(); !r) {
          return r.error();
        }
      } else if (token_.kind == TokenKind::Name && token_.text == "WMode") {
        if (auto r = advance(); !r) {
          return r.error();
        }
        if (token_.kind != TokenKind::Integer || token_.int_value < 0 || token_.int_value > 1) {
          return syntax("Expected CMap /WMode 0 or 1");
        }
        vertical = token_.int_value == 1;
      } else if (keyword("usecmap")) {
        if (usecmap || prev.kind != TokenKind::Name) {
          return syntax("Expected one named CMap for usecmap");
        }
        usecmap = true;
        // A resolved /UseCMap dictionary entry can name an embedded custom base.
        if (!base) {
          auto found = CMap::predefined(prev.text);
          if (!found) {
            return Error{ErrorCode::NotFound, prev.offset, "Unknown usecmap base"};
          }
          base = std::make_shared<CMap>(std::move(found.value()));
        }
      } else if (keyword("begincmap") || keyword("endcmap")) {
        if (in_cmap == keyword("begincmap")) {
          return syntax("Unbalanced begincmap/endcmap");
        }
        in_cmap = !in_cmap;
      } else if (token_.kind == TokenKind::Keyword) {
        for (const auto& block : blocks) {
          if (token_.text == block.end) {
            return syntax("Unexpected CMap block terminator");
          }
          if (token_.text == block.begin) {
            if (auto r = parse_block(block, prev); !r) {
              return r.error();
            }
            break;
          }
        }
      }
      prev = std::move(token_);
    }
    if (in_cmap) {
      return syntax("Missing endcmap");
    }
    if (base && base->data_) {
      if (base->data_->depth >= std::min(limits_.max_indirect_hops, limits_.max_nesting_depth)) {
        return Error{ErrorCode::NestingDepthExceeded, 0, "CMap inheritance limit exceeded"};
      }
      data_->base = base->data_;
      data_->depth = data_->base->depth + 1;
      if (data_->spaces.empty()) {
        data_->spaces = data_->base->spaces;
      }
    }
    if (!data_->base && !vertical && data_->spaces.empty() && data_->unicode.empty() &&
        data_->cids.empty() && data_->notdef.empty()) {
      return syntax("Missing CMap definitions");
    }
    std::ranges::sort(data_->spaces, {}, &CodeSpace::length);
    data_->entries = limits_.max_container_elements - entries_;
    data_->tokens = limits_.max_content_ops - tokens_;
    data_->output_bytes = limits_.max_decompressed_bytes - output_bytes_;
    CMap result;
    result.data_ = std::move(data_);
    result.vertical_ = vertical.value_or(base && base->vertical_mode());
    return result;
  }

private:
  cos::Lexer lexer_;
  const SecurityLimits& limits_;
  std::size_t tokens_;
  std::size_t entries_;
  std::size_t output_bytes_;
  Token token_;
  std::vector<char> stack_;
  std::shared_ptr<Data> data_ = std::make_shared<Data>();

  Error syntax(std::string message) const {
    return {ErrorCode::SyntaxError, token_.offset, std::move(message)};
  }

  bool keyword(std::string_view name) const {
    return token_.kind == TokenKind::Keyword && token_.text == name;
  }

  Result<void> advance() {
    auto next = lexer_.next_token();
    if (!next) {
      return next.error();
    }
    token_ = std::move(next.value());
    if (token_.kind == TokenKind::Eof) {
      if (!stack_.empty()) {
        return syntax("Unterminated CMap container");
      }
      return {};
    }
    if (!tokens_) {
      return Error{ErrorCode::ContainerLimitExceeded, token_.offset, "CMap token limit exceeded"};
    }
    --tokens_;

    char open = 0;
    char close = 0;
    if (token_.kind == TokenKind::ArrayBegin) {
      open = ']';
    } else if (token_.kind == TokenKind::DictBegin) {
      open = '>';
    } else if (keyword("{")) {
      open = '}';
    } else if (keyword("begin")) {
      open = 'e';
    } else if (token_.kind == TokenKind::ArrayEnd) {
      close = ']';
    } else if (token_.kind == TokenKind::DictEnd) {
      close = '>';
    } else if (keyword("}")) {
      close = '}';
    } else if (keyword("end")) {
      close = 'e';
    }
    if (open) {
      if (stack_.size() >= limits_.max_nesting_depth) {
        return Error{ErrorCode::NestingDepthExceeded, token_.offset, "CMap nesting limit exceeded"};
      }
      stack_.push_back(open);
    } else if (close) {
      if (stack_.empty() || stack_.back() != close) {
        return syntax("Mismatched CMap container");
      }
      stack_.pop_back();
    }
    return {};
  }

  Result<void> skip_literal() {
    const auto depth = stack_.size();
    while (stack_.size() >= depth) {
      if (auto r = advance(); !r) {
        return r;
      }
    }
    return {};
  }

  Result<void> parse_block(const Block& block, const Token& count) {
    if (count.kind != TokenKind::Integer || count.int_value < 0) {
      return syntax("Expected a nonnegative CMap record count");
    }
    if (static_cast<std::uint64_t>(count.int_value) > entries_) {
      return Error{ErrorCode::ContainerLimitExceeded, count.offset, "CMap record limit exceeded"};
    }
    if (count.int_value > 100 && lexer_.options().mode == ParseMode::Strict) {
      return syntax("A CMap block can contain at most 100 records");
    }
    for (std::int64_t i = 0; i < count.int_value; ++i) {
      if (auto r = parse_row(block); !r) {
        return r;
      }
    }
    if (auto r = advance(); !r) {
      return r;
    }
    if (!keyword(block.end)) {
      return syntax("Expected CMap block terminator");
    }
    return {};
  }

  Result<void> parse_row(const Block& block) {
    if (auto r = advance(); !r) {
      return r;
    }
    const auto length = token_.text.size();
    if (token_.kind != TokenKind::HexString || length < 1 || length > 4) {
      return syntax("CMap source code must contain one to four bytes");
    }
    const auto low = big_endian(token_.text);
    auto high = low;
    if (block.range) {
      if (auto r = advance(); !r) {
        return r;
      }
      if (token_.kind != TokenKind::HexString || token_.text.size() != length) {
        return syntax("Invalid CMap range endpoints");
      }
      high = big_endian(token_.text);
      if (high < low) {
        return syntax("Descending CMap range");
      }
    }
    if (block.kind == Kind::CodeSpace) {
      // Decoding checks each rectangular region. Bound that work independently
      // of the (much larger) number of code-to-glyph mappings.
      if (!entries_ || data_->spaces.size() >= 256) {
        return Error{ErrorCode::ContainerLimitExceeded, token_.offset, "Too many CMap codespaces"};
      }
      const CodeSpace space{low, high, length};
      if (!space.contains(low)) {
        return syntax("Descending CMap codespace byte");
      }
      for (const auto& previous : data_->spaces) {
        if (space.overlaps(previous)) {
          if (lexer_.options().mode == ParseMode::Strict) {
            return syntax("Overlapping CMap codespaces");
          }
          lexer_.emit_diagnostic(token_.offset,
                                 "Using shortest matching code in overlapping codespaces");
          break;
        }
      }
      --entries_;
      data_->spaces.push_back(space);
      return {};
    }
    // Widen before adding one so even 00000000..FFFFFFFF cannot wrap.
    const std::uint64_t size = static_cast<std::uint64_t>(high) - low + 1;
    if (size > entries_) {
      return Error{ErrorCode::ContainerLimitExceeded, token_.offset,
                   "CMap expansion limit exceeded"};
    }
    entries_ -= static_cast<std::size_t>(size);
    if (auto r = advance(); !r) {
      return r;
    }
    const auto first = key(low, length);
    if (block.kind == Kind::Unicode) {
      if (block.range && token_.kind == TokenKind::ArrayBegin) {
        for (std::uint64_t i = 0; i < size; ++i) {
          if (auto r = advance(); !r) {
            return r;
          }
          if (auto r = map_unicode(first + i, 1); !r) {
            return r;
          }
        }
        if (auto r = advance(); !r) {
          return r;
        }
        if (token_.kind != TokenKind::ArrayEnd) {
          return syntax("Expected end of bfrange destination array");
        }
        return {};
      }
      return map_unicode(first, size);
    }
    if (token_.kind != TokenKind::Integer || token_.int_value < 0 || token_.int_value > 65535) {
      return syntax("Invalid CMap CID");
    }
    const auto cid = static_cast<std::uint32_t>(token_.int_value);
    const bool constant = block.kind == Kind::NotDef;
    if (!constant && size > 65536U - cid) {
      return syntax("CMap CID range overflow");
    }
    auto& table = constant ? data_->notdef : data_->cids;
    for (std::uint64_t i = 0; i < size; ++i) {
      table[first + i] = constant ? cid : cid + static_cast<std::uint32_t>(i);
    }
    return {};
  }

  Result<void> map_unicode(std::uint64_t first, std::uint64_t size) {
    // Limit both one repeated destination and all expanded UTF-8 data.
    if (token_.text.size() > 512) {
      return Error{ErrorCode::StringLimitExceeded, token_.offset, "CMap destination too long"};
    }
    const auto store = [&](std::uint64_t k, std::string value) -> Result<void> {
      if (value.empty()) {
        return syntax("Empty CMap destination");
      }
      if (value.size() > output_bytes_) {
        return Error{ErrorCode::DecompressionLimitExceeded, token_.offset,
                     "CMap output limit exceeded"};
      }
      output_bytes_ -= value.size();
      data_->unicode[k] = std::move(value);
      return {};
    };
    if (size == 1 && token_.kind == TokenKind::Name) {
      return store(first, glyph_name_to_utf8(token_.text));
    }
    auto parsed = utf16_destination(token_);
    if (!parsed) {
      return parsed.error();
    }
    const auto& target = parsed.value();
    if (size > 0x110000U - target.last) {
      return syntax("CMap Unicode range overflow");
    }
    for (std::uint64_t i = 0; i < size; ++i) {
      const auto scalar = target.last + static_cast<std::uint32_t>(i);
      if (surrogate(scalar)) {
        return syntax("CMap Unicode range includes a surrogate");
      }
      auto value = target.prefix;
      detail::append_utf8(value, scalar);
      if (auto r = store(first + i, std::move(value)); !r) {
        return r;
      }
    }
    return {};
  }
};

Result<CMap> CMap::parse(std::span<const std::byte> program, ParseOptions opts,
                         std::shared_ptr<const CMap> base, std::vector<Diagnostic>* diagnostics) {
  if (program.size() > opts.limits.max_decompressed_bytes) {
    return Error{ErrorCode::DecompressionLimitExceeded, 0, "CMap stream exceeds byte limit"};
  }
  return Parser(program, std::move(opts), diagnostics).run(std::move(base));
}

Result<CMap> CMap::parse(std::string_view program, ParseOptions opts,
                         std::shared_ptr<const CMap> base, std::vector<Diagnostic>* diagnostics) {
  return parse(std::as_bytes(std::span(program)), std::move(opts), std::move(base), diagnostics);
}

}  // namespace vellum::doc
