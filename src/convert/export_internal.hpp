#pragma once

#include <cstddef>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "vellum/content/layout.hpp"
#include "vellum/render/display_list.hpp"

namespace vellum::convert::detail {

[[nodiscard]] Result<void> recover_tables(content::PageLayout& page,
                                          const render::DisplayList& display,
                                          const SecurityLimits& limits);

// The limit is checked before every append, including escaping and base64
// expansion. Never return the prefix accumulated before a budget error.
class Markup {
public:
  explicit Markup(std::size_t limit) : limit_(limit) {}
  void operator+=(std::string_view value);
  void text(std::string_view value, bool office = false);
  void base64(std::span<const std::byte> bytes);
  [[nodiscard]] Result<void> status() const;
  [[nodiscard]] const std::string& str() const { return data_; }
  [[nodiscard]] std::string take() && { return std::move(data_); }

private:
  std::size_t limit_;
  std::string data_;
  bool full_ = false;
};

// Adjacent glyphs with the same styling become one run. Source whitespace
// between words is implicit in the layout and has to be reconstructed.
using RunWriter = std::function<void(std::string_view text, bool bold, bool italic)>;
void write_runs(std::span<const content::TextLine> lines, const RunWriter& write);
void write_cell(const content::TextLine& line, const content::TextTableCell& cell,
                const RunWriter& write);

class LayoutWriter {
public:
  virtual ~LayoutWriter() = default;
  virtual void begin_page(std::size_t index) = 0;
  virtual Result<void> block(const content::TextBlock& text) = 0;
  virtual bool include_images() const { return true; }
  virtual Result<void> figure(std::span<const std::byte> png, content::Rect bounds) = 0;
  virtual Result<void> end_page() = 0;
};

[[nodiscard]] Result<void> write_pages(const doc::Document& document, LayoutWriter& writer);

}  // namespace vellum::convert::detail
