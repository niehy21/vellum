#include "import_markup.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <optional>
#include <utility>

#include "../doc/utf8.hpp"

namespace vellum::convert::detail {
namespace {

using View = std::string_view;
using Link = std::shared_ptr<const std::string>;

bool space(char c) {
  return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
}

View trim(View s) {
  while (!s.empty() && space(s.front())) s.remove_prefix(1);
  while (!s.empty() && space(s.back())) s.remove_suffix(1);
  return s;
}

std::string lower(View s) {
  std::string result(s);
  for (auto& c : result) {
    if (c >= 'A' && c <= 'Z')
      c = static_cast<char>(c + ('a' - 'A'));
  }
  return result;
}

std::uint32_t number(View s, int base, std::uint32_t fallback) {
  std::uint32_t value = 0;
  const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), value, base);
  return ec == std::errc{} && end == s.data() + s.size() ? value : fallback;
}

std::string entities(View s) {
  std::string result;
  while (!s.empty()) {
    if (s.front() == '&') {
      const auto end = s.substr(0, 32).find(';');
      if (end != View::npos) {
        auto key = s.substr(1, end - 1);
        std::uint32_t cp = 0;
        if (key.starts_with('#')) {
          key.remove_prefix(1);
          const bool hex = key.starts_with('x') || key.starts_with('X');
          cp = number(key.substr(hex ? 1 : 0), hex ? 16 : 10, 0xfffd);
          if ((cp < 32 && cp != 9 && cp != 10 && cp != 13) || cp > 0x10ffff ||
              (cp >= 0xd800 && cp <= 0xdfff))
            cp = 0xfffd;
        } else {
          static constexpr std::pair<View, std::uint32_t> named[] = {
              {"amp", '&'},    {"lt", '<'},     {"gt", '>'},      {"quot", '"'},   {"apos", '\''},
              {"nbsp", 160},   {"copy", 169},   {"reg", 174},     {"trade", 8482}, {"euro", 8364},
              {"mdash", 8212}, {"ndash", 8211}, {"hellip", 8230}, {"bull", 8226},  {"lsquo", 8216},
              {"rsquo", 8217}, {"ldquo", 8220}, {"rdquo", 8221}};
          for (auto [name, scalar] : named) {
            if (name == key)
              cp = scalar;
          }
        }
        if (cp) {
          doc::detail::append_utf8(result, cp);
          s.remove_prefix(end + 1);
          continue;
        }
      }
    }
    result += s.front();
    s.remove_prefix(1);
  }
  return result;
}

// PDF URI actions carry ASCII bytes. Keep non-web schemes and executable
// targets as plain visible text. Never load any resource during conversion.
Link web_link(std::string_view target) {
  target = trim(target);
  const auto prefix = lower(target.substr(0, 8));
  if (!(prefix.starts_with("https://") || prefix.starts_with("http://") ||
        prefix.starts_with("mailto:") || prefix.starts_with("tel:")))
    return {};
  auto uri = std::make_shared<std::string>();
  for (char c : target) {
    const auto ch = static_cast<unsigned char>(c);
    if (ch < 32 || ch == 127)
      return {};
    if (ch >= 128 || c == ' ') {
      *uri += '%';
      *uri += "0123456789ABCDEF"[ch >> 4];
      *uri += "0123456789ABCDEF"[ch & 15];
    } else {
      *uri += c;
    }
  }
  return uri;
}

// The two syntaxes share whitespace, resource limits and block boundaries.
// Collapse ordinary whitespace across inline tags, never across table cells.
class Builder {
public:
  explicit Builder(const SecurityLimits& limits)
      : budget_(limits.max_container_elements),
        bytes_(limits.max_decompressed_bytes),
        depth(limits.max_nesting_depth) {}

  bool full() const { return failed_; }
  bool active(Kind kind) const { return open_ && blocks_.back().kind == kind; }

  void close() {
    open_ = false;
    pending_ = false;
  }

  void start(Kind kind, unsigned level = 0, bool table_start = false) {
    close();
    if (!consume())
      return;
    blocks_.push_back({kind, level, false, table_start});
    open_ = true;
    if (kind != Kind::Row && kind != Kind::Rule)
      cell(false);
    if (kind == Kind::Rule)
      close();
  }

  void cell(bool header) {
    if (!open_ || !consume())
      return;
    pending_ = false;
    blocks_.back().header |= header;
    blocks_.back().cells.emplace_back();
  }

  void append(View text, unsigned style = 0, const Link& uri = {}, bool literal = false) {
    if (failed_ || text.empty())
      return;
    const bool pre = active(Kind::Pre);
    if (!open_) {
      if (trim(text).empty() && !literal)
        return;
      start(Kind::Paragraph);
    }
    if (failed_)
      return;
    if (blocks_.back().cells.empty()) {
      if (trim(text).empty())
        return;
      cell(false);
      if (failed_)
        return;
    }
    auto& runs = blocks_.back().cells.back();
    for (char c : text) {
      if (!literal && !pre && space(c)) {
        pending_ = !runs.empty() && !runs.back().text.ends_with('\n');
        continue;
      }
      const bool separator = pending_ && c != '\n';
      const auto bytes = (c == '\t' ? 4U : 1U) + (separator ? 1U : 0U);
      if (bytes > bytes_) {
        failed_ = true;
        return;
      }
      bytes_ -= bytes;
      // A collapsed separator before a link belongs outside the annotation.
      const bool before = separator && uri && uri != runs.back().uri;
      if (before)
        runs.back().text += ' ';
      if (runs.empty() || runs.back().style != style || runs.back().uri != uri) {
        if (!consume())
          return;
        runs.push_back({{}, style, uri});
      }
      auto& out = runs.back().text;
      if (separator && !before)
        out += ' ';
      pending_ = false;
      if (c == '\t')
        out += "    ";
      else
        out += c == '\r' ? '\n' : c;
    }
  }

  void newline() { append("\n", 0, {}, true); }

  Result<std::vector<Block>> finish() {
    if (failed_)
      return Error{ErrorCode::ContainerLimitExceeded, 0, "Markup exceeds budget"};
    return std::move(blocks_);
  }

private:
  bool consume() {
    if (budget_ == 0)
      failed_ = true;
    if (failed_)
      return false;
    --budget_;
    return true;
  }
  std::size_t budget_, bytes_;
  std::vector<Block> blocks_;
  bool open_ = false, pending_ = false, failed_ = false;

public:
  const std::size_t depth;
};

bool escaped(View s, std::size_t i) {
  const auto start = i;
  while (i && s[i - 1] == '\\') --i;
  return (start - i) % 2 == 1;
}

std::size_t delimiter(View s, View key, std::size_t offset) {
  while (true) {
    const auto end = s.find(key, offset);
    if (end == View::npos || !escaped(s, end))
      return end;
    offset = end + key.size();
  }
}

struct Destination {
  View label;
  View target;
  std::size_t length;
};

bool word_char(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

// A single italic marker must not consume the opening or closing bold
// delimiter in "*text **nested** text*". A triple can close both at once.
std::size_t emphasis_end(View s, std::size_t n) {
  for (auto pos = n; pos < s.size();) {
    const auto i = s.find(s.front(), pos);
    if (i == View::npos)
      break;
    pos = std::min(s.find_first_not_of(s.front(), i), s.size());
    const auto count = pos - i;
    if (escaped(s, i) || space(s[i - 1]) || count < n || (n == 1 && count == 2))
      continue;
    if (s.front() == '_' && pos < s.size() && word_char(s[pos]) && word_char(s[i - 1]))
      continue;
    return pos - n;
  }
  return View::npos;
}

std::optional<Destination> markdown_link(View s) {
  const auto end = delimiter(s, "](", 1);
  if (end == View::npos)
    return {};
  auto p = end + 2;
  int depth = 1;
  for (; p < s.size(); ++p) {
    if (s[p] == '\\' && p + 1 < s.size())
      ++p;
    else if (s[p] == '(')
      ++depth;
    else if (s[p] == ')' && --depth == 0)
      break;
  }
  if (p == s.size())
    return {};
  auto target = trim(s.substr(end + 2, p - end - 2));
  if (target.starts_with('<') && target.find('>') != View::npos) {
    target = target.substr(1, target.find('>') - 1);
  } else {
    target = target.substr(0, target.find_first_of(" \t"));
  }
  return Destination{s.substr(1, end - 1), target, p + 1};
}

// Parse an inline range. Recursion is only through *matched* delimiters,
// with no backtracking into an already emitted run.
void inline_markdown(Builder& out, View s, unsigned style = 0, const Link& link = {},
                     std::size_t depth = 0) {
  if (depth >= std::min<std::size_t>(out.depth, 32)) {
    out.append(s, style, link);
    return;
  }
  bool links = !link, code = true;
  const auto* start = s.data();
  std::array<bool, 6> unmatched{};
  while (!s.empty() && !out.full()) {
    const auto pos = s.find_first_of("*_`[\\<");
    if (pos != 0) {
      out.append(entities(s.substr(0, pos)), style, link);
      if (pos == View::npos)
        break;
      s.remove_prefix(pos);
    }
    if (s.starts_with('\\') && s.size() > 1 &&
        View("\\`*_{}[]()<>#+-.!|~").find(s[1]) != View::npos) {
      out.append(s.substr(1, 1), style, link);
      s.remove_prefix(2);
      continue;
    }
    if (links && s.starts_with('[')) {
      if (auto parsed = markdown_link(s)) {
        inline_markdown(out, parsed->label, style, web_link(entities(parsed->target)), depth + 1);
        s.remove_prefix(parsed->length);
        continue;
      }
      links = false;
    }
    if (links && s.starts_with('<')) {
      const auto end = s.find_first_of("<> \t", 1);
      if (end != View::npos) {
        if (s[end] == '>') {
          const auto url = entities(s.substr(1, end - 1));
          if (auto uri = web_link(url)) {
            out.append(url, style, uri);
            s.remove_prefix(end + 1);
            continue;
          }
        }
      } else
        links = false;
    }
    if (s.starts_with('`') && code) {
      const auto n = std::min(s.size(), s.find_first_not_of('`'));
      const auto end = s.find(s.substr(0, n), n);
      if (end != View::npos) {
        out.append(s.substr(n, end - n), style | Code, link, true);
        s.remove_prefix(end + n);
        continue;
      }
      if (n == 1)
        code = false;
      out.append(s.substr(0, n), style, link);
      s.remove_prefix(n);
      continue;
    }
    if (s.starts_with('*') || s.starts_with('_')) {
      const auto n = std::min(s.size(), s.find_first_not_of(s.front()));
      const bool identifier = s.front() == '_' && s.data() != start && word_char(s.data()[-1]);
      const auto index = n - 1 + (s.front() == '_' ? 3U : 0U);
      if (n <= 3 && n < s.size() && !space(s[n]) && !identifier && !unmatched[index]) {
        const auto end = emphasis_end(s, n);
        if (end != View::npos) {
          const auto flags = n == 3 ? (Bold | Italic) : n == 2 ? Bold : Italic;
          inline_markdown(out, s.substr(n, end - n), style | flags, link, depth + 1);
          s.remove_prefix(end + n);
          continue;
        }
        unmatched[index] = true;
      }
      out.append(s.substr(0, n), style, link);
      s.remove_prefix(n);
      continue;
    }
    out.append(s.substr(0, 1), style, link);
    s.remove_prefix(1);
  }
}

View take_line(View& input) {
  const auto pos = input.find('\n');
  const auto line = input.substr(0, pos);
  input.remove_prefix(line.size() + (pos == View::npos ? 0U : 1U));
  return line;
}

std::vector<View> split_cells(View line, std::size_t limit) {
  std::vector<View> cells;
  if (line.starts_with('|'))
    line.remove_prefix(1);
  if (line.ends_with('|') && !escaped(line, line.size() - 1))
    line.remove_suffix(1);
  while (cells.size() <= limit) {
    const auto end = delimiter(line, "|", 0);
    cells.push_back(trim(line.substr(0, end)));
    if (end == View::npos)
      break;
    line.remove_prefix(end + 1);
  }
  return cells;
}

bool divider(View s) {
  if (s.starts_with(':'))
    s.remove_prefix(1);
  if (s.ends_with(':'))
    s.remove_suffix(1);
  return !s.empty() && s.find_first_not_of('-') == View::npos;
}

void markdown(Builder& out, View input, std::size_t limit) {
  std::size_t ordered = 0;
  bool hard_break = false;
  while (!input.empty() && !out.full()) {
    const auto raw = take_line(input);
    auto s = trim(raw);
    const auto indent =
        static_cast<unsigned>(std::min<std::size_t>(raw.find_first_not_of(" \t"), 16));
    if (s.empty()) {
      out.close();
      ordered = 0;
      continue;
    }
    if (s.starts_with("```") || s.starts_with("~~~")) {
      const auto fence = s.substr(0, s.find_first_not_of(s.front()));
      out.start(Kind::Pre);
      bool first = true;
      while (!input.empty() && !out.full()) {
        const auto line = take_line(input);
        auto stripped = trim(line);
        if (stripped.starts_with(fence) && stripped.find_first_not_of(fence.front()) == View::npos)
          break;
        if (!first)
          out.newline();
        first = false;
        out.append(line, Code, {}, true);
      }
      out.close();
      ordered = 0;
      continue;
    }
    const auto hashes = s.find_first_not_of('#');
    if (hashes > 0 && hashes <= 6 && space(s[hashes])) {
      s = trim(s.substr(hashes));
      const auto last = s.find_last_not_of('#');
      if (last != View::npos && space(s[last]))
        s = trim(s.substr(0, last));
      out.start(Kind::Heading, static_cast<unsigned>(hashes));
      inline_markdown(out, s, Bold);
      out.close();
      ordered = 0;
      continue;
    }
    if (s.find('|') != View::npos && !input.empty()) {
      auto tail = input;
      const auto sep = trim(take_line(tail));
      if (sep.find('|') != View::npos) {
        const auto cols = split_cells(sep, limit);
        if (cols.size() <= limit && std::ranges::all_of(cols, divider) &&
            split_cells(s, limit).size() == cols.size()) {
          input = tail;
          bool header = true;
          while (!out.full()) {
            out.start(Kind::Row, 0, header);
            for (const auto cell : split_cells(s, limit)) {
              out.cell(header);
              inline_markdown(out, cell, header ? static_cast<unsigned>(Bold) : 0U);
            }
            out.close();
            if (input.empty())
              break;
            tail = input;
            s = trim(take_line(tail));
            if (s.find('|') == View::npos)
              break;
            input = tail;
            header = false;
          }
          ordered = 0;
          continue;
        }
      }
    }
    if ((s.front() == '*' || s.front() == '-' || s.front() == '_') &&
        std::ranges::all_of(s, [&](char c) { return space(c) || c == s.front(); }) &&
        std::ranges::count(s, s.front()) >= 3) {
      out.start(Kind::Rule);
      ordered = 0;
      continue;
    }
    const auto digits = s.find_first_not_of("0123456789");
    const bool numbered = digits > 0 && digits <= 9 && digits + 1 < s.size() &&
                          (s[digits] == '.' || s[digits] == ')') && space(s[digits + 1]);
    const bool bullet = s.size() > 1 && (s[0] == '*' || s[0] == '+' || s[0] == '-') && space(s[1]);
    if (!numbered)
      ordered = 0;
    if (numbered || bullet) {
      out.start(Kind::ListItem, indent / 2);
      if (numbered && !ordered)
        ordered = number(s.substr(0, digits), 10, 1);
      out.append(numbered ? std::to_string(ordered++) + ". " : "\u2022 ");
      s = trim(s.substr(numbered ? digits + 1 : 1));
    } else if (out.active(Kind::Paragraph) || (indent && out.active(Kind::ListItem))) {
      if (hard_break)
        out.newline();
      else
        out.append(" ");
    } else
      out.start(Kind::Paragraph);
    hard_break = raw.ends_with("  ") || s.ends_with('\\');
    if (s.ends_with('\\') && !escaped(s, s.size() - 1))
      s.remove_suffix(1);
    inline_markdown(out, s);
  }
}

struct Tag {
  std::string name;
  bool closing = false;
  bool empty = false;
  Link href;
  std::uint32_t start = 1;
};

Result<Tag> read_tag(View& input) {
  char quote = 0;
  std::size_t end = 1;
  for (; end < input.size(); ++end) {
    const char c = input[end];
    if (quote) {
      if (c == quote)
        quote = 0;
    } else if (c == '"' || c == '\'')
      quote = c;
    else if (c == '>')
      break;
  }
  if (end == input.size())
    return Error{ErrorCode::UnexpectedEof, 0, "Unterminated HTML tag"};
  auto s = trim(input.substr(1, end - 1));
  input.remove_prefix(end + 1);
  Tag tag;
  if (s.starts_with('/')) {
    tag.closing = true;
    s = trim(s.substr(1));
  }
  if (s.ends_with('/')) {
    tag.empty = true;
    s = trim(s.substr(0, s.size() - 1));
  }
  constexpr View spaces = " \n\t\f\r";
  const auto name = s.substr(0, s.find_first_of(spaces));
  tag.name = lower(name);
  if (tag.name.empty())
    return Error{ErrorCode::SyntaxError, 0, "Empty HTML tag"};
  if (tag.name != "a" && tag.name != "ol")
    return tag;
  s = trim(s.substr(name.size()));
  while (!s.empty()) {
    auto key = s.substr(0, s.find_first_of("= \n\t\r\f"));
    s = trim(s.substr(key.size()));
    if (!s.starts_with('='))
      continue;
    s = trim(s.substr(1));
    if (s.empty())
      break;
    const bool quoted = s.front() == '"' || s.front() == '\'';
    const char delimiter_char = s.front();
    if (quoted)
      s.remove_prefix(1);
    const auto value = s.substr(0, quoted ? s.find(delimiter_char) : s.find_first_of(spaces));
    if (lower(key) == "href")
      tag.href = web_link(entities(value));
    if (lower(key) == "start")
      tag.start = number(value, 10, 1);
    s = trim(s.substr(std::min(s.size(), value.size() + (quoted ? 1U : 0U))));
  }
  return tag;
}

bool heading(View name) {
  return name.size() == 2 && name[0] == 'h' && name[1] >= '1' && name[1] <= '6';
}

bool boundary(View name) {
  return name == "p" || name == "div" || name == "section" || name == "article" ||
         name == "header" || name == "footer" || name == "main" || name == "pre" ||
         name == "table" || name == "ul" || name == "ol" || name == "li" || name == "tr" ||
         name == "blockquote" || heading(name);
}

struct Frame {
  std::string name;
  unsigned style;
  Link uri;
  std::uint64_t next;
};

Result<void> html(Builder& out, View input) {
  std::vector<Frame> stack;
  unsigned style = 0;
  Link uri;
  bool first_row = true;
  auto pop = [&] {
    auto& previous = stack.back();
    if (boundary(previous.name) && (!out.active(Kind::Row) || previous.name == "tr"))
      out.close();
    style = previous.style;
    uri = std::move(previous.uri);
    stack.pop_back();
  };
  while (!input.empty() && !out.full()) {
    if (!input.starts_with('<')) {
      auto text = input.substr(0, input.find('<'));
      input.remove_prefix(text.size());
      out.append(entities(text), style, uri);
      continue;
    }
    if (input.starts_with("<!--")) {
      const auto end = input.find("-->", 4);
      if (end == View::npos)
        return Error{ErrorCode::UnexpectedEof, 0, "Unterminated HTML comment"};
      input.remove_prefix(end + 3);
      continue;
    }
    auto tag = read_tag(input);
    if (!tag)
      return tag.error();
    const auto& name = tag.value().name;
    if (tag.value().closing) {
      const auto it = std::ranges::find(stack.rbegin(), stack.rend(), name, &Frame::name);
      if (it != stack.rend()) {
        const auto count = std::distance(stack.rbegin(), it) + 1;
        for (std::ptrdiff_t i = 0; i < count; ++i) pop();
      }
      continue;
    }
    if (name.starts_with('!') || name.starts_with('?') || name == "img" || name == "meta" ||
        name == "link" || name == "input" || name == "source" || name == "base" || name == "col" ||
        name == "wbr")
      continue;
    if (name == "br") {
      out.newline();
      continue;
    }
    if (name == "hr") {
      out.start(Kind::Rule);
      continue;
    }
    if (name == "script" || name == "style" || name == "title" || name == "head") {
      if (tag.value().empty)
        continue;
      // Skip raw script/style bodies without interpreting '<' as markup.
      while (true) {
        const auto end = input.find("</");
        if (end == View::npos)
          return Error{ErrorCode::UnexpectedEof, 0, "Missing HTML end tag"};
        input.remove_prefix(end + 2);
        if (lower(input.substr(0, name.size())) == name && input.size() > name.size() &&
            (input[name.size()] == '>' || space(input[name.size()]))) {
          const auto close = input.find('>');
          if (close == View::npos)
            return Error{ErrorCode::UnexpectedEof, 0, "Missing HTML end tag"};
          input.remove_prefix(close + 1);
          break;
        }
      }
      continue;
    }
    // Accept optional HTML end tags at the start of a following sibling.
    while (!stack.empty()) {
      const auto& prev = stack.back().name;
      if ((prev == "p" && boundary(name)) || (name == "li" && prev == "li") ||
          ((name == "td" || name == "th" || name == "tr") && (prev == "td" || prev == "th")) ||
          (name == "tr" && prev == "tr"))
        pop();
      else
        break;
    }
    if (stack.size() >= out.depth)
      return Error{ErrorCode::NestingDepthExceeded, 0, "HTML nesting limit exceeded"};
    stack.push_back({name, style, uri, tag.value().start});
    if (name == "b" || name == "strong" || name == "th" || heading(name))
      style |= Bold;
    if (name == "em" || name == "i")
      style |= Italic;
    if (name == "code" || name == "pre")
      style |= Code;
    if (name == "a")
      uri = tag.value().href;
    if (name == "table") {
      if (out.active(Kind::Row))
        return Error{ErrorCode::SyntaxError, 0, "Nested HTML tables"};
      out.close();
      first_row = true;
    } else if (name == "tr") {
      out.start(Kind::Row, 0, first_row);
      first_row = false;
    } else if (name == "td" || name == "th") {
      if (!out.active(Kind::Row))
        return Error{ErrorCode::SyntaxError, 0, "Table cell outside row"};
      out.cell(name == "th");
    } else if (name == "li") {
      unsigned depth = 0;
      Frame* list = nullptr;
      for (auto& f : stack) {
        if (f.name == "ul" || f.name == "ol") {
          list = &f;
          ++depth;
        }
      }
      if (!out.active(Kind::Row))
        out.start(Kind::ListItem, depth ? depth - 1 : 0);
      out.append(list && list->name == "ol" ? std::to_string(list->next++) + ". " : "\u2022 ",
                 style);
    } else if (boundary(name) && !out.active(Kind::Row)) {
      if (heading(name))
        out.start(Kind::Heading, static_cast<unsigned>(name[1] - '0'));
      else if (name == "pre") {
        out.start(Kind::Pre);
        if (input.starts_with('\n'))
          input.remove_prefix(1);
      } else if (name != "p" || !out.active(Kind::ListItem))
        out.close();
    }
    if (tag.value().empty)
      pop();
  }
  return {};
}

}  // namespace

Result<std::vector<Block>> parse_markup(View input, bool is_html, const SecurityLimits& limits) {
  if (input.size() > limits.max_string_bytes)
    return Error{ErrorCode::StringLimitExceeded, 0, "Markup source exceeds byte limit"};
  if (input.starts_with("\xef\xbb\xbf"))
    input.remove_prefix(3);
  auto remaining = input;
  while (!remaining.empty()) {
    const auto offset = input.size() - remaining.size();
    auto cp = doc::detail::next_scalar(remaining);
    if (!cp || (cp.value() < 32 && !space(input[offset])))
      return Error{ErrorCode::SyntaxError, offset, "Invalid UTF-8 or control character in markup"};
  }
  std::string normalized;
  if (input.find('\r') != View::npos) {
    while (!input.empty()) {
      const char c = input.front();
      input.remove_prefix(1);
      normalized += c == '\r' ? '\n' : c;
      if (c == '\r' && input.starts_with('\n'))
        input.remove_prefix(1);
    }
    input = normalized;
  }
  Builder builder(limits);
  if (is_html) {
    if (auto status = html(builder, input); !status)
      return status.error();
  } else
    markdown(builder, input, limits.max_container_elements);
  return builder.finish();
}

}  // namespace vellum::convert::detail
