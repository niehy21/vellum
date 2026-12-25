#include "vellum/render/diff.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <span>
#include <utility>

namespace vellum::render {
namespace {

using Word = const content::TextWord*;
using Words = std::span<const Word>;
using Index = std::ptrdiff_t;

std::vector<Word> words(const content::PageLayout& page) {
  std::vector<Word> result;
  for (const auto& block : page.blocks)
    for (const auto& line : block.lines)
      for (const auto& word : line.words) result.push_back(&word);
  return result;
}

Error work_limit() {
  return {ErrorCode::ContainerLimitExceeded, 0, "Text comparison work limit exceeded"};
}

// Myers' middle snake. The two frontiers measure progress from opposite
// corners. On an odd distance the reverse frontier is one iteration older.
Result<std::pair<Index, Index>> bisect(Words a, Words b, std::size_t& budget) {
  const auto n = std::ssize(a), m = std::ssize(b), delta = n - m;
  const auto limit = (n + m + 1) / 2;
  std::vector<Index> forward(static_cast<std::size_t>(2 * limit + 3), -1), reverse(forward);
  auto* f = forward.data() + limit + 1;
  auto* r = reverse.data() + limit + 1;
  f[1] = r[1] = 0;
  for (Index d = 0; d <= limit; ++d) {
    for (const bool back : {false, true}) {
      auto* v = back ? r : f;
      const auto* other = back ? f : r;
      for (Index k = std::max(-d, d - 2 * m); k <= std::min(d, 2 * n - d); k += 2) {
        if (!budget)
          return work_limit();
        --budget;
        auto x = k == -d || (k != d && v[k - 1] < v[k + 1]) ? v[k + 1] : v[k - 1] + 1;
        auto y = x - k;
        while (x < n && y < m) {
          if (!budget)
            return work_limit();
          --budget;
          if (a[static_cast<std::size_t>(back ? n - 1 - x : x)]->text !=
              b[static_cast<std::size_t>(back ? m - 1 - y : y)]->text)
            break;
          ++x;
          ++y;
        }
        v[k] = x;
        const Index radius = back ? d : d - 1;
        const Index opposite = delta - k;
        if (back == (delta % 2 == 0) && std::abs(opposite) <= radius && other[opposite] >= 0 &&
            x + other[opposite] >= n) {
          return back ? std::pair{n - x, m - y} : std::pair{x, y};
        }
      }
    }
  }
  return Error{ErrorCode::SyntaxError, 0, "No comparison path"};
}

Result<content::PageLayout> read_page(const doc::Document& doc, std::optional<std::size_t> page,
                                      double dpi, const DisplayListOptions& options,
                                      Pixmap& pixels) {
  if (!page)
    return content::PageLayout{};
  ResourceCache cache(doc);
  auto list = build_display_list(doc, *page, options, &cache);
  if (!list)
    return list.error();
  auto rendered = rasterize(list.value(), {.dpi = dpi}, doc.limits());
  if (!rendered)
    return rendered.error();
  pixels = std::move(rendered.value());
  content::ExtractOptions extract;
  extract.include_free_text = extract.include_form_fields = true;
  extract.layer_overrides = options.layer_overrides;
  extract.interpret.max_content_ops = options.max_content_ops;
  extract.interpret.max_form_depth = options.max_form_depth;
  auto text =
      content::TextExtractor{}.extract_page(doc, *page, std::move(extract), &cache.font_cache(doc));
  if (!text)
    return text.error();
  return content::analyze_layout(text.value());
}

bool valid(const Pixmap& image) {
  const auto count = std::uint64_t{image.width} * image.height;
  return (image.width == 0) == (image.height == 0) && image.rgba.size() % 4 == 0 &&
         image.rgba.size() / 4 == count;
}
int luminance(const std::uint8_t* pixel) {
  return (54 * pixel[0] + 183 * pixel[1] + 19 * pixel[2]) >> 8;
}

}  // namespace

Result<std::vector<DiffSpan>> diff_text(const content::PageLayout& before,
                                        const content::PageLayout& after, std::size_t max_work) {
  const auto left = words(before), right = words(after);
  if (left.size() > max_work || right.size() > max_work - left.size())
    return work_limit();
  std::vector<DiffSpan> result;
  struct Task {
    Words a, b;
  };
  std::vector<Task> tasks{{left, right}};
  while (!tasks.empty()) {
    auto [a, b] = tasks.back();
    tasks.pop_back();
    while (!a.empty() && !b.empty() && a.front()->text == b.front()->text) {
      result.push_back({DiffKind::Unchanged, a.front()->text, a.front()->bbox, b.front()->bbox});
      a = a.subspan(1);
      b = b.subspan(1);
    }
    std::size_t suffix = 0;
    while (suffix < std::min(a.size(), b.size()) &&
           a[a.size() - 1 - suffix]->text == b[b.size() - 1 - suffix]->text)
      ++suffix;
    if (suffix) {
      tasks.push_back({a.last(suffix), b.last(suffix)});
      a = a.first(a.size() - suffix);
      b = b.first(b.size() - suffix);
    }
    if (a.empty() || b.empty()) {
      for (auto w : a) result.push_back({DiffKind::Removed, w->text, w->bbox, {}});
      for (auto w : b) result.push_back({DiffKind::Added, w->text, {}, w->bbox});
      continue;
    }
    auto split = bisect(a, b, max_work);
    if (!split)
      return split.error();
    const auto [x, y] = split.value();
    if (x < 0 || y < 0 || x > std::ssize(a) || y > std::ssize(b) || (x == 0 && y == 0) ||
        (x == std::ssize(a) && y == std::ssize(b)))
      return Error{ErrorCode::SyntaxError, 0, "Invalid comparison path"};
    const auto i = static_cast<std::size_t>(x), j = static_cast<std::size_t>(y);
    tasks.push_back({a.subspan(i), b.subspan(j)});
    tasks.push_back({a.first(i), b.first(j)});
  }
  return result;
}

Result<VisualDiff> diff_pixels(const Pixmap& before, const Pixmap& after, std::size_t max_pixels) {
  const auto width = std::max(before.width, after.width);
  const auto height = std::max(before.height, after.height);
  if (!width || !height || !valid(before) || !valid(after))
    return Error{ErrorCode::SyntaxError, 0, "Invalid comparison image"};
  const auto count = std::uint64_t{width} * height;
  if (count > max_pixels || count > std::numeric_limits<std::size_t>::max() / 4)
    return Error{ErrorCode::ContainerLimitExceeded, 0, "Comparison image exceeds pixel limit"};
  VisualDiff out;
  out.image = {width, height, std::vector<std::uint8_t>(count * 4, 255)};
  auto* dest = out.image.rgba.data();
  for (std::uint32_t y = 0; y < height; ++y) {
    for (std::uint32_t x = 0; x < width; ++x, dest += 4) {
      auto pixel = [x, y](const Pixmap& p) -> const std::uint8_t* {
        return x < p.width && y < p.height ? &p.rgba[(std::size_t{y} * p.width + x) * 4] : nullptr;
      };
      auto* a = pixel(before);
      auto* b = pixel(after);
      if (!a && !b)
        continue;
      if (a && b && std::equal(a, a + 4, b)) {
        dest[0] = dest[1] = dest[2] = static_cast<std::uint8_t>(158 + luminance(a) * 97 / 255);
        continue;
      }
      ++out.changed_pixels;
      // Darker ink is an addition. Use RGB order to break equal-luma ties
      // consistently when the caller swaps the two pages.
      const bool removed = !b || (a && (luminance(a) < luminance(b) ||
                                        (luminance(a) == luminance(b) &&
                                         std::lexicographical_compare(a, a + 4, b, b + 4))));
      dest[0] = removed ? 224 : 0;
      dest[1] = removed ? 48 : 139;
      dest[2] = removed ? 65 : 157;
    }
  }
  out.changed_percent =
      100.0 * static_cast<double>(out.changed_pixels) / static_cast<double>(count);
  return out;
}

Result<PageDiff> compare_pages(const doc::Document& before, std::optional<std::size_t> left,
                               const doc::Document& after, std::optional<std::size_t> right,
                               double dpi, const DisplayListOptions& left_options,
                               const DisplayListOptions& right_options) {
  if ((!left && !right) || !std::isfinite(dpi) || dpi <= 0)
    return Error{ErrorCode::SyntaxError, 0, "Invalid comparison page or resolution"};
  PageDiff result;
  auto a = read_page(before, left, dpi, left_options, result.before);
  if (!a)
    return a.error();
  auto b = read_page(after, right, dpi, right_options, result.after);
  if (!b)
    return b.error();
  auto spans = diff_text(a.value(), b.value());
  if (!spans)
    return spans.error();
  auto visual = diff_pixels(
      result.before, result.after,
      std::min(before.limits().max_decompressed_bytes, after.limits().max_decompressed_bytes) / 4);
  if (!visual)
    return visual.error();
  result.spans = std::move(spans.value());
  result.visual = std::move(visual.value());
  return result;
}

}  // namespace vellum::render
