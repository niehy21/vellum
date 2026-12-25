#pragma once

#include <optional>
#include <string>
#include <string_view>

#include "../../common/diagnostics.hpp"
#include "vellum/core/result.hpp"
#include "vellum/i18n/i18n.hpp"

namespace vellum::studio {

struct UiText : i18n::Translator {
  using Translator::Translator;

  // Widget keys and their translations are NUL-terminated literals.
  const char* text(std::string_view key) const { return tr(key).data(); }

  std::string label(std::string_view key) const {
    return std::string(tr(key)).append("###").append(key);
  }

  std::string diagnostic(std::string_view message) const { return diagnostic_text(*this, message); }

  std::string error(const Error& err) const { return diagnostic(err.message); }
};

// Retain the message and its data, so a language change also updates an existing
// status, modal or cached render error without repeating the operation.
class Status {
public:
  void clear() { *this = {}; }
  bool empty() const { return key_.empty() && !error_; }

  void set(std::string_view key, std::string_view argument = {}) {
    error_.reset();
    key_ = key;
    argument_ = argument;
  }

  void error(const Error& err) { error_ = err; }

  std::string render(const UiText& ui) const {
    if (error_)
      return ui.error(*error_);
    return ui.tr_fmt(key_, {argument_});
  }

private:
  std::string key_;
  std::string argument_;
  std::optional<Error> error_;
};

}  // namespace vellum::studio
