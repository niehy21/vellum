#include "vellum/i18n/i18n.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdlib>

#ifdef _WIN32
#include <windows.h>
#endif

namespace vellum::i18n {
namespace {

struct Entry {
  std::string_view key;
  std::string_view en;
  std::string_view zh;
  std::string_view ja;

  constexpr std::string_view translation(Locale locale) const {
    switch (locale) {
      case Locale::EnUs:
        return en;
      case Locale::ZhCn:
        return zh;
      case Locale::JaJp:
        return ja;
    }
    return {};
  }
};

// Keep translations together by feature. Build the lookup index at compile time
// so every translator can share the same read-only catalog.
constexpr Entry catalog[] = {
#include "cli.inc"
#include "conversions.inc"
#include "diagnostics.inc"
#include "document_tools.inc"
#include "inspector.inc"
#include "studio.inc"
};

constexpr auto index = [] {
  std::array<const Entry*, std::size(catalog)> entries{};
  for (std::size_t i = 0; i < entries.size(); ++i) entries[i] = &catalog[i];
  std::sort(entries.begin(), entries.end(),
            [](const Entry* a, const Entry* b) { return a->key < b->key; });
  return entries;
}();

constexpr auto keys = [] {
  std::array<std::string_view, index.size()> result{};
  for (std::size_t i = 0; i < result.size(); ++i) result[i] = index[i]->key;
  return result;
}();

const Entry* find(std::string_view key) noexcept {
  auto it = std::lower_bound(keys.begin(), keys.end(), key);
  if (it == keys.end() || *it != key)
    return nullptr;
  return index[static_cast<std::size_t>(it - keys.begin())];
}

#ifndef _WIN32
std::optional<Locale> posix_locale(const char* value) {
  if (!value)
    return {};
  const std::string_view name(value);
  return parse_locale(name.substr(0, name.find_first_of(".@")));
}
#endif

}  // namespace

std::span<const std::string_view> all_keys() noexcept {
  return keys;
}

bool has_translation(Locale locale, std::string_view key) noexcept {
  const auto* entry = find(key);
  return entry && !entry->translation(locale).empty();
}

std::string_view Translator::tr(std::string_view key) const noexcept {
  const auto* entry = find(key);
  return entry ? entry->translation(locale_) : key;
}

std::string Translator::tr_fmt(std::string_view key,
                               std::initializer_list<std::string_view> args) const {
  auto input = tr(key);
  std::string result;
  result.reserve(input.size());
  while (!input.empty()) {
    const auto next = input.find_first_of("{}");
    result.append(input.substr(0, next));
    if (next == input.npos)
      break;
    input.remove_prefix(next);
    const char brace = input.front();
    input.remove_prefix(1);
    if (input.starts_with(brace)) {
      input.remove_prefix(1);
    } else if (brace == '{') {
      std::size_t position = 0;
      const auto* end = input.data() + input.size();
      const auto [ptr, ec] = std::from_chars(input.data(), end, position);
      if (ec == std::errc{} && ptr != end && *ptr == '}' && position < args.size()) {
        result.append(args.begin()[position]);
        input.remove_prefix(static_cast<std::size_t>(ptr + 1 - input.data()));
        continue;
      }
    }
    result += brace;
  }
  return result;
}

std::string_view locale_code(Locale locale) noexcept {
  switch (locale) {
    case Locale::ZhCn:
      return "zh-CN";
    case Locale::JaJp:
      return "ja-JP";
    case Locale::EnUs:
      return "en-US";
  }
  return "en-US";
}

std::string_view locale_display_name(Locale locale) noexcept {
  switch (locale) {
    case Locale::ZhCn:
      return "简体中文";
    case Locale::JaJp:
      return "日本語";
    case Locale::EnUs:
      return "English";
  }
  return "English";
}

std::optional<Locale> parse_locale(std::string_view tag) noexcept {
  // Tags are ASCII. Avoid locale-sensitive case conversion and process-wide setlocale.
  char buffer[7];  // zh-Hans
  if (tag.size() > sizeof(buffer))
    return {};
  for (std::size_t i = 0; i < tag.size(); ++i) {
    const auto c = tag[i];
    buffer[i] = c == '_' ? '-' : c >= 'A' && c <= 'Z' ? static_cast<char>(c + 'a' - 'A') : c;
  }
  const std::string_view name(buffer, tag.size());
  if (name == "en" || name == "en-us")
    return Locale::EnUs;
  if (name == "zh" || name == "zh-cn" || name == "zh-hans")
    return Locale::ZhCn;
  if (name == "ja" || name == "ja-jp")
    return Locale::JaJp;
  return {};
}

Locale detect_system_locale() noexcept {
#ifdef _MSC_VER
  char* value = nullptr;
  if (_dupenv_s(&value, nullptr, "VELLUM_LANG") == 0 && value) {
    const auto locale = parse_locale(value);
    std::free(value);
    if (locale)
      return *locale;
  }
#else
  if (const auto* value = std::getenv("VELLUM_LANG")) {
    if (auto locale = parse_locale(value))
      return *locale;
  }
#endif
#ifdef _WIN32
  wchar_t name[LOCALE_NAME_MAX_LENGTH];
  const int length = GetUserDefaultLocaleName(name, LOCALE_NAME_MAX_LENGTH);
  if (length > 1) {
    char tag[LOCALE_NAME_MAX_LENGTH];
    for (int i = 0; i < length; ++i) tag[i] = static_cast<char>(name[i]);
    if (auto locale = parse_locale(tag))
      return *locale;
  }
#else
  const auto* all = std::getenv("LC_ALL");
  if (auto locale = posix_locale(all && *all ? all : std::getenv("LANG")))
    return *locale;
#endif
  return Locale::EnUs;
}

}  // namespace vellum::i18n
