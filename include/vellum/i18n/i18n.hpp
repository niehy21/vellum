#pragma once

/**
 * @file vellum/i18n/i18n.hpp
 * @ingroup vellum_i18n
 * @brief Runtime internationalization catalog supporting en-US, zh-CN, and ja-JP for UI and CLI.
 */

#include <initializer_list>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace vellum::i18n {

enum class Locale { EnUs, ZhCn, JaJp };

[[nodiscard]] std::string_view locale_code(Locale locale) noexcept;
[[nodiscard]] std::string_view locale_display_name(Locale locale) noexcept;
[[nodiscard]] std::optional<Locale> parse_locale(std::string_view tag) noexcept;
[[nodiscard]] Locale detect_system_locale() noexcept;

[[nodiscard]] std::span<const std::string_view> all_keys() noexcept;
[[nodiscard]] bool has_translation(Locale locale, std::string_view key) noexcept;

struct Translator {
  constexpr Translator() = default;
  constexpr explicit Translator(Locale locale) : locale_(locale) {}

  [[nodiscard]] constexpr Locale locale() const noexcept { return locale_; }
  constexpr void set_locale(Locale locale) noexcept { locale_ = locale; }

  // Catalog strings have static storage. Unknown keys are returned as the original view.
  [[nodiscard]] std::string_view tr(std::string_view key) const noexcept;

  // {{ and }} escape braces. Missing or malformed placeholders are left intact.
  // Arguments are copied literally and are never interpreted as a format string.
  [[nodiscard]] std::string tr_fmt(std::string_view key,
                                   std::initializer_list<std::string_view> args) const;

private:
  Locale locale_ = Locale::EnUs;
};

}  // namespace vellum::i18n
