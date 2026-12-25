#include "studio_controller.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <limits>
#include <system_error>
#include <utility>

#include "../../../src/common/files.hpp"
#include "case_fold.hpp"
#include "vellum/convert/convert.hpp"
#include "vellum/crypto/primitives.hpp"
#include "vellum/doc/assembly.hpp"
#include "vellum/doc/json_codec.hpp"
#include "vellum/render/rasterizer.hpp"
#include "vellum/render/svg_backend.hpp"

namespace vellum::studio {
namespace fs = std::filesystem;
namespace {

Error closed() {
  return {ErrorCode::NotFound, 0, "Open a PDF first"};
}
Error bad_page() {
  return {ErrorCode::NotFound, 0, "Page index out of range"};
}
Error staged() {
  return {ErrorCode::SyntaxError, 0, "Apply or clear the pending redactions first"};
}

Result<doc::Document> open_pdf(std::vector<std::byte> bytes, const std::string& password) {
  ParseOptions options;
  options.password = password;
  return doc::Document::open_copy(std::move(bytes), std::move(options));
}

std::vector<cos::CosRef> page_order(const std::vector<doc::PageInfo>& pages) {
  std::vector<cos::CosRef> refs;
  refs.reserve(pages.size());
  for (const auto& page : pages) {
    refs.push_back(page.ref);
  }
  return refs;
}

void append_search_text(std::string& out, std::string_view text, bool case_sensitive) {
  const auto offset = out.size();
  if (case_sensitive) {
    out += text;
  } else {
    detail::append_folded(out, text);
  }
  for (auto i = offset; i < out.size(); ++i) {
    if (out[i] == '\t' || out[i] == '\n' || out[i] == '\r') {
      out[i] = ' ';
    }
  }
}

// Offsets always refer to the original UTF-8 bytes (including ligatures and
// /ActualText replacements). Never split a multibyte character at a snippet edge.
std::string snippet(const std::string& text, std::size_t start, std::size_t end) {
  auto first = start - std::min(start, std::size_t{14});
  auto last = std::min(text.size(), std::min(end, start + 96) + 32);
  auto continuation = [&](std::size_t pos) {
    return pos < text.size() && (static_cast<unsigned char>(text[pos]) & 0xc0U) == 0x80U;
  };
  while (continuation(first)) {
    ++first;
  }
  while (continuation(last)) {
    ++last;
  }
  return (first ? "..." : "") + text.substr(first, last - first) +
         (last < text.size() ? "..." : "");
}

}  // namespace

StudioController::~StudioController() {
  crypto::secure_zero(std::as_writable_bytes(std::span(password_)));
}

Result<void> StudioController::open_file(const Path& path, std::string password) {
  needs_password_ = false;
  auto data = files::read_file_bytes(files::utf8(path));
  if (!data) {
    return data.error();
  }
  const auto source = path;  // May refer to file_path().
  auto result =
      open_bytes(std::move(data.value()), files::utf8(source.filename()), std::move(password));
  if (result) {
    path_ = source;
  }
  return result;
}

Result<void> StudioController::open_bytes(std::vector<std::byte> bytes, std::string display_name,
                                          std::string password) {
  needs_password_ = false;
  auto opened = open_pdf(std::move(bytes), password);
  if (!opened) {
    needs_password_ = opened.error().code == ErrorCode::AuthenticationFailed;
    return opened.error();
  }
  auto pages = doc::list_pages(opened.value());
  if (!pages) {
    return pages.error();
  }
  close();
  document_ = std::move(opened.value());
  pages_ = std::move(pages.value());
  name_ = std::move(display_name);
  if (document_->is_encrypted()) {
    password_ = std::move(password);
  }
  return {};
}

void StudioController::close() {
  invalidate(false);
  document_.reset();
  path_.clear();
  name_.clear();
  crypto::secure_zero(std::as_writable_bytes(std::span(password_)));
  password_.clear();
  needs_password_ = clean_rewrite_ = false;
  current_ = 0;
  pages_.clear();
}

void StudioController::invalidate(bool modified, bool keep_snapshots) {
  // Closing or rebasing on a saved file also discards pre-redaction revisions.
  if (!keep_snapshots) {
    reset_history();
    layer_overrides_.clear();
  }
  ++revision_;
  resources_.clear();
  modified_ = modified;
  last_render_ms_ = 0;
  display_lists_.clear();
  images_.clear();
  thumbnails_.clear();
  text_.clear();
  matches_.clear();
  match_ = 0;
}

void StudioController::commit_edit(doc::Document&& draft, bool is_redaction) {
  // Allocate the history entry before swapping the live document into it.
  push_undo(Snapshot{std::make_unique<doc::Document>(std::move(draft)), pages_, modified_,
                     clean_rewrite_, current_, std::nullopt, is_redaction});
  auto& previous = std::get<Snapshot>(undo_.back());
  std::swap(*document_, *previous.document);
  if (is_redaction) {
    previous.pending = std::move(pending_);
    pending_.clear();
    clean_rewrite_ = true;
  }
  invalidate(true, true);
}

Result<std::vector<doc::LayerInfo>> StudioController::layers() const {
  if (!document_)
    return closed();
  auto result = doc::list_layers(*document_);
  if (result) {
    for (auto& layer : result.value()) {
      auto at = layer_overrides_.find(layer.ref);
      if (at != layer_overrides_.end())
        layer.visible = at->second;
    }
  }
  return result;
}

Result<void> StudioController::set_layer_visibility(cos::CosRef ref, bool visible) {
  auto items = layers();
  if (!items)
    return items.error();
  auto at = std::ranges::find(items.value(), ref, &doc::LayerInfo::ref);
  if (at == items.value().end() || at->is_label)
    return Error{ErrorCode::NotFound, 0, "Unknown layer"};
  if (at->locked)
    return Error{ErrorCode::SyntaxError, 0, "Layer is locked"};
  if (at->visible != visible) {
    layer_overrides_[ref] = visible;
    invalidate(modified_, true);
  }
  return {};
}

void StudioController::reset_layer_visibility() {
  if (!layer_overrides_.empty()) {
    layer_overrides_.clear();
    invalidate(modified_, true);
  }
}

Result<void> StudioController::add_watermark(const doc::WatermarkOptions& options) {
  if (!document_)
    return closed();
  return edit_document([&](auto& draft) { return doc::add_watermark(draft, options); });
}

Result<void> StudioController::add_header_footer(doc::HeaderFooterOptions options) {
  if (!document_)
    return closed();
  if (options.filename.empty())
    options.filename = name_;
  return edit_document([&](auto& draft) { return doc::add_header_footer(draft, options); });
}

Result<void> StudioController::add_bates(const doc::BatesOptions& options) {
  if (!document_)
    return closed();
  return edit_document([&](auto& draft) { return doc::add_bates(draft, options); });
}

Result<doc::OptimizeResult> StudioController::optimize(const doc::OptimizeOptions& options) const {
  if (!document_)
    return closed();
  if (!pending_.empty())
    return staged();
  auto safe = options;
  if (clean_rewrite_)
    safe.garbage_collect = true;
  return doc::optimize_document(*document_, safe);
}

Result<void> StudioController::save_optimized_copy(const Path& path,
                                                   const doc::OptimizeResult& output) const {
  if (!document_)
    return closed();
  return export_bytes(path, output.bytes);
}

Result<doc::Document> StudioController::signing_document() const {
  if (!document_)
    return closed();
  if (!pending_.empty())
    return staged();
  if (!clean_rewrite_ && !document_->original_bytes().empty())
    return *document_;
  auto rewritten = doc::Writer::write(*document_, {.garbage_collect = true});
  if (!rewritten)
    return rewritten.error();
  return open_pdf(std::move(rewritten.value()), password_);
}

Result<void> StudioController::save_signed_copy(const Path& path,
                                                std::span<const std::byte> bytes) const {
  if (!document_)
    return closed();
  return export_bytes(path, bytes);
}

bool StudioController::go_to_page(std::size_t index) {
  if (index >= page_count()) {
    return false;
  }
  current_ = index;
  return true;
}

bool StudioController::jump_to_page(std::string_view number) {
  if (!page_count() || number.empty()) {
    return false;
  }
  const bool negative = number.front() == '-';
  if (negative || number.front() == '+') {
    number.remove_prefix(1);
  }
  std::size_t page = 0;
  const auto end = number.data() + number.size();
  const auto [last, error] = std::from_chars(number.data(), end, page);
  if (last != end || error == std::errc::invalid_argument) {
    return false;
  }
  if (error == std::errc::result_out_of_range) {
    page = page_count();
  }
  return go_to_page(negative ? 0 : std::clamp(page, std::size_t{1}, page_count()) - 1);
}

content::Rect StudioController::page_bounds(std::size_t index) const {
  if (index >= page_count()) {
    return {};
  }
  const auto& page = pages_[index];
  const auto box = page.crop_box.value_or(page.media_box);
  double w = box.x1 - box.x0, h = box.y1 - box.y0;
  if (page.rotate == 90 || page.rotate == 270) {
    std::swap(w, h);
  }
  return {0, 0, w, h};
}

void StudioController::set_zoom(double factor) {
  zoom_ = std::isfinite(factor) ? std::clamp(factor, 0.25, 8.0) : 1.0;
  zoom_mode_ = ZoomMode::Custom;
}

void StudioController::set_dpi(int dpi) {
  dpi_auto_ = false;
  dpi_ = std::clamp(dpi, 72, 600);
}

ViewportDpi StudioController::viewport_dpi(double zoom, double fit_zoom, double ui_scale,
                                           double fb_scale) const {
  return viewport_dpi(current_, zoom, fit_zoom, ui_scale, fb_scale);
}

ViewportDpi StudioController::viewport_dpi(std::size_t page, double zoom, double fit_zoom,
                                           double ui_scale, double fb_scale) const {
  if (!dpi_auto_) {
    return {dpi_, 0};
  }
  const auto physical = [=](double factor) {
    const double target = std::ceil(72.0 * factor * ui_scale * fb_scale);
    return static_cast<int>(std::clamp(std::isnan(target) ? 72.0 : target, 0.0, 960.0));
  };
  int base = std::clamp(physical(fit_zoom), 150, 240);
  // Oversized sheets can exceed the full-page budget even at 150 DPI.
  // Keep a smaller overview and reserve high resolution for the visible area.
  const auto sheet = page_bounds(page);
  const render::RasterOptions limits;
  while (base > 1) {
    const double w = std::ceil(sheet.width() * base / 72);
    const double h = std::ceil(sheet.height() * base / 72);
    if (w <= limits.max_dimension && h <= limits.max_dimension &&
        w * h <= static_cast<double>(limits.max_pixels)) {
      break;
    }
    base /= 2;
  }
  // At fit-page on such sheets, even the minimum 72 DPI tile could span
  // the entire sheet. Request one only if the display can show the detail.
  const int demand = physical(zoom);
  return {base, demand > base + 8 ? std::max(72, demand) : 0};
}

Result<StudioController::PageList> StudioController::page_list(std::size_t index, bool preview) {
  if (index >= page_count()) {
    return bad_page();
  }
  auto hit = std::ranges::find(display_lists_, index, &CachedList::index);
  if (hit != display_lists_.end()) {
    if (!preview) {
      display_lists_.splice(display_lists_.begin(), display_lists_, hit);
    }
    return hit->list;
  }
  auto built = render::build_display_list(*document_, index, display_options(), &resources_);
  if (!built) {
    return built.error();
  }
  auto list = std::make_shared<const render::DisplayList>(std::move(built.value()));
  // Scrolling thumbnails can use free space, but cannot evict any viewport
  // list, even one we just navigated away from and might immediately revisit.
  if (preview) {
    if (display_lists_.size() < list_capacity) {
      display_lists_.push_back({index, list});
    }
  } else {
    display_lists_.push_front({index, list});
    if (display_lists_.size() > list_capacity) {
      display_lists_.pop_back();
    }
  }
  return list;
}

Result<StudioController::Tile> StudioController::render_page_region(std::size_t index, int dpi,
                                                                    content::Rect region_pt) {
  const auto start = std::chrono::steady_clock::now();
  auto list = display_list(index);
  if (!list) {
    return list.error();
  }
  auto tile = render::rasterize_region(*list.value(), dpi, region_pt, {}, document_->limits());
  if (!tile) {
    return tile.error();
  }
  const auto elapsed = std::chrono::steady_clock::now() - start;
  last_render_ms_ = std::chrono::duration<double, std::milli>(elapsed).count();
  auto& result = tile.value();
  return Tile{std::make_shared<const render::Pixmap>(std::move(result.pixmap)), result.covered_pt,
              result.dpi};
}

StudioController::Image StudioController::cached(std::size_t index, int dpi, bool thumbnail) {
  auto& cache = thumbnail ? thumbnails_ : images_;
  auto found = std::ranges::find_if(
      cache, [&](const Raster& entry) { return entry.index == index && entry.dpi == dpi; });
  if (found == cache.end()) {
    return {};
  }
  cache.splice(cache.begin(), cache, found);
  return cache.front().image;
}

Result<StudioController::Image> StudioController::visible_thumbnail(std::size_t index,
                                                                    ThumbnailFrame& frame) {
  if (auto hit = cached_thumbnail(index)) {
    return hit;
  }
  if (!frame.can_render) {
    frame.pending = true;
    return Image{};
  }
  frame.can_render = false;
  return render_thumbnail(index);
}

Result<StudioController::Image> StudioController::render(std::size_t index, int dpi,
                                                         bool thumbnail) {
  if (index >= page_count()) {
    return bad_page();
  }
  if (auto hit = cached(index, dpi, thumbnail)) {
    return hit;
  }

  const auto start = std::chrono::steady_clock::now();
  render::RasterOptions opts;
  opts.dpi = dpi;
  if (thumbnail) {
    auto bounds = page_bounds(index);
    if (bounds.empty()) {
      return bad_page();
    }
    opts.dpi = 72.0 * std::min(160.0 / bounds.width(), 1024.0 / bounds.height());
    opts.max_pixels = 161 * 1025;
  }
  auto list = page_list(index, thumbnail && index != current_);
  if (!list) {
    return list.error();
  }
  auto pixmap = render::rasterize(*list.value(), opts, document_->limits());
  if (!pixmap) {
    return pixmap.error();
  }
  if (!thumbnail) {
    const auto elapsed = std::chrono::steady_clock::now() - start;
    last_render_ms_ = std::chrono::duration<double, std::milli>(elapsed).count();
  }
  auto image = std::make_shared<const render::Pixmap>(std::move(pixmap.value()));
  auto& cache = thumbnail ? thumbnails_ : images_;
  cache.push_front({index, dpi, image});
  // Bound memory as well as entry count, even on unusually large sheets.
  std::size_t remaining = document_->limits().max_decompressed_bytes;
  const auto capacity = thumbnail ? thumbnail_capacity : page_capacity;
  std::size_t count = 0;
  for (auto it = cache.begin(); it != cache.end(); ++it) {
    if (++count > capacity || it->image->rgba.size() > remaining) {
      cache.erase(it, cache.end());
      break;
    }
    remaining -= it->image->rgba.size();
  }
  return image;
}

Result<const content::PageText*> StudioController::page_text(std::size_t index) {
  if (index >= page_count()) {
    return bad_page();
  }
  auto hit =
      std::ranges::find_if(text_, [index](const Text& t) { return t.page.page_index == index; });
  if (hit != text_.end()) {
    text_.splice(text_.begin(), text_, hit);
  } else {
    auto page = content::TextExtractor{}.extract_page(
        *document_, index, {.include_free_text = true, .layer_overrides = layer_overrides_},
        &resources_.font_cache(*document_));
    if (!page) {
      return page.error();
    }
    text_.push_front({std::move(page.value()), {}});
    if (text_.size() > 16) {
      text_.pop_back();
    }
  }
  return &text_.front().page;
}

Result<const content::PageLayout*> StudioController::page_layout(std::size_t index) {
  auto page = page_text(index);
  if (!page) {
    return page.error();
  }
  auto& layout = text_.front().layout;
  if (!layout) {
    layout = content::analyze_layout(*page.value());
  }
  return &*layout;
}

Result<std::span<const SearchMatch>> StudioController::search(std::string_view query,
                                                              bool case_sensitive) {
  if (!document_) {
    return closed();
  }
  std::string needle;
  append_search_text(needle, query, case_sensitive);
  matches_.clear();
  match_ = 0;
  if (needle.empty()) {
    return std::span<const SearchMatch>{};
  }
  struct GlyphRange {
    // Folding may change byte lengths. Geometry uses folded offsets, snippets
    // use the original text, including the original spelling of each glyph.
    std::size_t start, end, original;
    const content::TextWord* word;
    const content::TextGlyph* glyph;
  };
  std::vector<SearchMatch> found;
  std::size_t budget = document_->limits().max_decompressed_bytes;
  for (std::size_t i = 0; i < page_count(); ++i) {
    auto layout = page_layout(i);
    if (!layout) {
      return layout.error();
    }
    std::string text, haystack;
    std::vector<GlyphRange> ranges;
    for (const auto& block : layout.value()->blocks) {
      for (const auto& line : block.lines) {
        for (const auto& word : line.words) {
          if (!text.empty()) {
            text += ' ';
            haystack += ' ';
          }
          for (const auto& glyph : word.glyphs) {
            auto start = haystack.size();
            append_search_text(haystack, glyph.utf8, case_sensitive);
            ranges.push_back({start, haystack.size(), text.size(), &word, &glyph});
            text += glyph.utf8;
          }
        }
      }
    }
    auto glyph = ranges.begin();
    for (auto pos = haystack.find(needle); pos != std::string::npos;
         pos = haystack.find(needle, pos + needle.size())) {
      auto end = pos + needle.size();
      while (glyph != ranges.end() && glyph->end <= pos) {
        ++glyph;
      }
      SearchMatch match{i, {}, {}};
      std::size_t last = 0;
      const content::TextWord* previous = nullptr;
      for (auto it = glyph; it != ranges.end() && it->start < end; ++it) {
        last = it->original + it->glyph->utf8.size();
        if (it->word != previous) {
          match.highlight_rects.push_back(it->glyph->bbox);
          previous = it->word;
        } else {
          auto& rect = match.highlight_rects.back();
          rect = rect.union_with(it->glyph->bbox);
        }
      }
      if (match.highlight_rects.empty()) {
        continue;
      }
      match.snippet = snippet(text, glyph->original, last);
      const auto bytes = sizeof(SearchMatch) + match.snippet.size() +
                         sizeof(content::Rect) * match.highlight_rects.size();
      if (bytes > budget || found.size() >= document_->limits().max_container_elements) {
        return Error{ErrorCode::ContainerLimitExceeded, 0,
                     "Too many matches. Try a longer phrase."};
      }
      budget -= bytes;
      found.push_back(std::move(match));
    }
  }
  matches_ = std::move(found);
  go_to_match(0);
  return std::span<const SearchMatch>(matches_);
}

bool StudioController::go_to_match(std::size_t index) {
  if (index >= matches_.size()) {
    return false;
  }
  match_ = index;
  ++match_revision_;
  return go_to_page(matches_[index].page_index);
}

bool StudioController::next_match() {
  return !matches_.empty() && go_to_match((match_ + 1) % matches_.size());
}

bool StudioController::prev_match() {
  return !matches_.empty() && go_to_match(match_ == 0 ? matches_.size() - 1 : match_ - 1);
}

std::string StudioController::select_text_in_rect(std::size_t index, content::Rect area,
                                                  std::vector<content::Rect>* highlights) {
  if (highlights) {
    highlights->clear();
  }
  auto layout = page_layout(index);
  if (!layout) {
    return {};
  }
  std::string text;
  for (const auto& block : layout.value()->blocks) {
    for (const auto& line : block.lines) {
      bool first = true;
      for (const auto& word : line.words) {
        if (!area.intersects(word.bbox)) {
          continue;
        }
        content::Rect selected;
        bool started = false;
        for (const auto& glyph : word.glyphs) {
          if (!area.intersects(glyph.bbox)) {
            continue;
          }
          if (!started && !text.empty()) {
            text += first ? '\n' : ' ';
          }
          first = false;
          started = true;
          text += glyph.utf8;
          selected = selected.union_with(glyph.bbox);
        }
        if (started && highlights) {
          highlights->push_back(selected);
        }
      }
    }
  }
  return text;
}

bool StudioController::is_redaction_entry(const History& item) {
  if (std::holds_alternative<PendingSnapshot>(item)) {
    return true;
  }
  const auto& state = std::get<Snapshot>(item);
  return state.is_redaction;
}

void StudioController::push_undo(History entry) {
  constexpr std::size_t max_snapshots = 32;
  constexpr std::size_t max_history = 128;
  undo_.push_back(std::move(entry));
  redo_.clear();
  while (undo_.size() > max_history) {
    undo_.erase(undo_.begin());
  }
  auto snapshots = static_cast<std::size_t>(std::ranges::count_if(
      undo_, [](const History& item) { return std::holds_alternative<Snapshot>(item); }));
  while (snapshots > max_snapshots && !undo_.empty()) {
    if (std::holds_alternative<Snapshot>(undo_.front())) {
      --snapshots;
    }
    undo_.erase(undo_.begin());
  }
}

void StudioController::reset_history() {
  pending_.clear();
  undo_.clear();
  redo_.clear();
}

Result<void> StudioController::add_pending_redaction(content::RedactionRegion region) {
  if (region.page_index >= page_count()) {
    return bad_page();
  }
  const auto& box = region.area;
  if (box.empty() || !std::isfinite(box.width()) || !std::isfinite(box.height()) ||
      (!region.area_in_pdf_coords && !box.intersects(page_bounds(region.page_index)))) {
    return Error{ErrorCode::SyntaxError, 0, "Invalid redaction rectangle"};
  }
  const auto page = region.page_index;
  push_undo(PendingSnapshot{pending_, page});
  pending_.push_back(std::move(region));
  return {};
}

bool StudioController::remove_pending_redaction(std::size_t index) {
  if (index >= pending_.size()) {
    return false;
  }
  const auto page = pending_[index].page_index;
  push_undo(PendingSnapshot{pending_, page});
  pending_.erase(pending_.begin() + static_cast<std::ptrdiff_t>(index));
  return true;
}

bool StudioController::step_history(bool forward) {
  auto& from = forward ? redo_ : undo_;
  auto& to = forward ? undo_ : redo_;
  if (from.empty())
    return false;
  // Grow the destination stack before changing the live revision.
  to.push_back(std::move(from.back()));
  from.pop_back();
  auto& item = to.back();
  const auto clamp_page = [&](std::size_t page) {
    return page_count() ? std::min(page, page_count() - 1) : std::size_t{0};
  };
  if (auto* state = std::get_if<Snapshot>(&item)) {
    std::swap(*document_, *state->document);
    std::swap(pages_, state->pages);
    std::swap(current_, state->page);
    std::swap(modified_, state->modified);
    std::swap(clean_rewrite_, state->clean_rewrite);
    if (state->pending) {
      std::swap(pending_, *state->pending);
    }
    invalidate(modified_, true);
  } else {
    auto& pending_state = std::get<PendingSnapshot>(item);
    std::swap(pending_, pending_state.pending);
    current_ = clamp_page(pending_state.page);
  }
  return true;
}

bool StudioController::undo() {
  return step_history(false);
}
bool StudioController::redo() {
  return step_history(true);
}
bool StudioController::undo_redaction() {
  return can_undo() && is_redaction_entry(undo_.back()) && undo();
}
bool StudioController::redo_redaction() {
  return can_redo() && is_redaction_entry(redo_.back()) && redo();
}

void StudioController::clear_pending_redactions() {
  if (pending_.empty()) {
    return;
  }
  const auto page = pending_.back().page_index;
  push_undo(PendingSnapshot{pending_, page});
  pending_.clear();
}

Result<content::RedactionSummary> StudioController::apply_pending_redactions() {
  if (!document_) {
    return closed();
  }
  if (pending_.empty()) {
    return content::RedactionSummary{};
  }
  auto draft = *document_;
  auto status = content::Redactor::redact(draft, pending_);
  if (status) {
    commit_edit(std::move(draft), true);
  }
  return status;
}

Result<void> StudioController::rotate_current_page(int delta_deg) {
  if (!document_ || current_ >= page_count()) {
    return bad_page();
  }
  if (!pending_.empty()) {
    return staged();
  }
  auto status = edit_document(
      [&](doc::Document& draft) { return doc::rotate_page(draft, current_, delta_deg, true); });
  if (status) {
    auto& angle = pages_[current_].rotate;
    angle = (angle + delta_deg % 360 + 360) % 360;
  }
  return status;
}

Result<void> StudioController::coalesce_current_page() {
  if (!document_) {
    return closed();
  }
  return edit_document(
      [&](doc::Document& draft) { return doc::coalesce_page_contents(draft, current_); });
}

Result<void> StudioController::set_crop_box(std::size_t page, doc::PageBox box) {
  // Staged rectangles are expressed in the old crop's visual coordinates.
  if (!pending_.empty()) {
    return staged();
  }
  auto status = edit_document(
      [&](doc::Document& draft) { return doc::set_page_box(draft, page, "CropBox", box); });
  if (status) {
    pages_[page].crop_box = box;
  }
  return status;
}

Result<void> StudioController::insert_blank_page(std::size_t insert_at, doc::PageBox media_box) {
  if (!document_) {
    return closed();
  }
  if (!pending_.empty()) {
    return staged();
  }
  auto draft = *document_;
  if (auto inserted = doc::insert_blank_page(draft, insert_at, media_box); !inserted) {
    return inserted.error();
  }
  return commit_page_tree(std::move(draft), insert_at);
}

Result<void> StudioController::rebuild(doc::Document draft, const std::vector<cos::CosRef>& order,
                                       std::size_t current) {
  auto status = doc::rebuild_page_tree(draft, order);
  if (!status) {
    return status;
  }
  return commit_page_tree(std::move(draft), current);
}

Result<void> StudioController::commit_page_tree(doc::Document draft, std::size_t current) {
  auto pages = doc::list_pages(draft);
  if (!pages) {
    return pages.error();
  }
  commit_edit(std::move(draft));
  pages_ = std::move(pages.value());
  current_ = pages_.empty() ? 0 : std::min(current, page_count() - 1);
  return {};
}

Result<void> StudioController::delete_page(std::size_t index) {
  if (index >= page_count()) {
    return bad_page();
  }
  if (!pending_.empty()) {
    return staged();
  }
  auto order = page_order(pages_);
  order.erase(order.begin() + static_cast<std::ptrdiff_t>(index));
  return rebuild(*document_, order, current_ > index ? current_ - 1 : current_);
}

Result<void> StudioController::move_page(std::size_t from, std::size_t to) {
  if (from >= page_count() || to >= page_count()) {
    return bad_page();
  }
  if (!pending_.empty()) {
    return staged();
  }
  if (from == to) {
    return {};
  }
  auto order = page_order(pages_);
  auto ref = order[from];
  order.erase(order.begin() + static_cast<std::ptrdiff_t>(from));
  order.insert(order.begin() + static_cast<std::ptrdiff_t>(to), ref);
  auto current = std::ranges::find(order, pages_[current_].ref);
  return rebuild(*document_, order, static_cast<std::size_t>(current - order.begin()));
}

Result<void> StudioController::merge_file(const Path& path, std::string_view range_spec,
                                          std::string password) {
  if (!document_) {
    return closed();
  }
  if (!pending_.empty()) {
    return staged();
  }
  StudioController source;
  if (auto status = source.open_file(path, std::move(password)); !status) {
    return status;
  }
  auto range = doc::parse_page_range(range_spec.empty() ? "1-z" : range_spec, source.page_count());
  if (!range) {
    return range.error();
  }
  // Select and remap only the incoming pages. Keep the primary catalog, forms,
  // embedded files, original xref and authenticated encryption handler intact.
  auto subset = doc::assemble_pages({{source.document(), std::move(range.value())}});
  if (!subset) {
    return subset.error();
  }
  auto pages = doc::list_pages(subset.value());
  if (!pages) {
    return pages.error();
  }
  auto draft = *document_;
  doc::ForeignObjectCopier copy(subset.value(), draft);
  auto order = page_order(pages_);
  for (const auto& page : pages.value()) {
    auto ref = copy.copy(page.ref);
    if (!ref) {
      return ref.error();
    }
    order.push_back(ref.value());
  }
  return rebuild(std::move(draft), order, current_);
}

Result<void> StudioController::split_to_directory(const Path& dir, std::size_t group_size) const {
  if (!document_) {
    return closed();
  }
  if (!pending_.empty()) {
    return staged();
  }
  auto parts = doc::split_pages(*document_, group_size);
  if (!parts) {
    return parts.error();
  }
  std::error_code ec;
  fs::create_directories(dir, ec);
  if (ec) {
    return Error{ErrorCode::IoError, 0, "Cannot create split directory: " + ec.message()};
  }
  auto output = [&](std::size_t i) { return dir / ("part-" + std::to_string(i + 1) + ".pdf"); };
  for (std::size_t i = 0; i < parts.value().size(); ++i) {
    if (fs::exists(output(i), ec) || ec) {
      return Error{ErrorCode::IoError, 0,
                   "Choose an empty directory. Cannot create " + files::utf8(output(i))};
    }
  }
  for (std::size_t i = 0; i < parts.value().size(); ++i) {
    auto& part = parts.value()[i];
    if (document_->is_encrypted()) {
      auto secure = *document_;
      doc::ForeignObjectCopier copy(part, secure);
      auto root = part.trailer().get("Root");
      if (!root) {
        return Error{ErrorCode::SyntaxError, 0, "Missing catalog after split"};
      }
      auto catalog = copy.copy_object(*root);
      if (!catalog) {
        return catalog.error();
      }
      secure.set_trailer_entry("Root", std::move(catalog.value()));
      part = std::move(secure);
    }
    auto bytes = doc::Writer::write(part);
    if (!bytes) {
      return bytes.error();
    }
    if (auto status = files::save(output(i), bytes.value(), true); !status) {
      return status;
    }
  }
  return {};
}

Result<std::vector<doc::FormFieldInfo>> StudioController::fields() const {
  if (!document_) {
    return closed();
  }
  auto fields = doc::list_form_fields(*document_);
  if (!fields) {
    return fields.error();
  }
  // Radio buttons frequently specify export names only in the normal appearance dictionary.
  for (auto& field : fields.value()) {
    if (field.type != doc::FieldType::Radio || !field.options.empty()) {
      continue;
    }
    for (auto ref : field.widget_refs) {
      auto object = document_->resolve_object(ref);
      if (!object) {
        return object.error();
      }
      const auto* widget = object.value().as_dict();
      auto state = widget ? widget->get_name("AS") : std::nullopt;
      std::string name =
          state && *state != "Off" ? std::string(*state) : std::to_string(field.options.size());
      for (auto key : {"AP", "N"}) {
        const auto* dict = object.value().as_dict();
        auto* entry = dict ? dict->get(key) : nullptr;
        object = entry ? document_->dereference(*entry) : cos::CosObject{};
        if (!object) {
          return object.error();
        }
      }
      if (auto* normal = object.value().as_dict()) {
        for (const auto& item : normal->entries) {
          if (!item.key.empty() && item.key != "Off") {
            name = item.key;
            break;
          }
        }
      }
      field.options.push_back(std::move(name));
    }
  }
  return fields;
}

Result<void> StudioController::set_field(std::string_view name, const std::string& value) {
  if (!document_) {
    return closed();
  }
  return edit_document(
      [&](doc::Document& draft) { return doc::set_form_field_value(draft, name, value); });
}

Result<void> StudioController::set_fields(const std::map<std::string, std::string>& values) {
  if (!document_) {
    return closed();
  }
  if (values.empty()) {
    return {};
  }
  return edit_document([&](doc::Document& draft) -> Result<void> {
    for (const auto& [key, value] : values) {
      if (auto status = doc::set_form_field_value(draft, key, value); !status) {
        return status;
      }
    }
    return {};
  });
}

Result<std::size_t> StudioController::flatten_forms() {
  if (!document_) {
    return closed();
  }
  return edit_document(doc::flatten_forms);
}

Result<doc::DocumentMetadata> StudioController::metadata() const {
  if (!document_) {
    return closed();
  }
  return doc::read_metadata(*document_);
}

Result<void> StudioController::set_metadata(const doc::DocumentMetadata& info, bool sync_xmp) {
  if (!document_) {
    return closed();
  }
  return edit_document(
      [&](doc::Document& draft) { return doc::write_metadata(draft, info, sync_xmp); });
}

Result<std::string> StudioController::xmp_metadata() const {
  if (!document_) {
    return closed();
  }
  return doc::read_xmp_metadata(*document_);
}

Result<void> StudioController::set_xmp_metadata(std::string_view xml) {
  if (!document_) {
    return closed();
  }
  return edit_document([&](doc::Document& draft) { return doc::write_xmp_metadata(draft, xml); });
}

Result<std::vector<doc::OutlineItem>> StudioController::outlines() const {
  if (!document_) {
    return closed();
  }
  auto items = doc::read_outlines(*document_);
  if (!items) {
    return items.error();
  }
  auto convert = [&](auto&& self, std::vector<doc::OutlineItem>& level) -> void {
    for (auto& item : level) {
      visual_destination(item.destination);
      self(self, item.children);
    }
  };
  convert(convert, items.value());
  return items;
}

Result<std::vector<doc::AttachmentInfo>> StudioController::attachments() const {
  if (!document_) {
    return closed();
  }
  return doc::list_attachments(*document_);
}

Result<void> StudioController::add_attachment_file(const Path& path, std::string key,
                                                   std::string_view mime_type) {
  if (!document_) {
    return closed();
  }
  auto data = files::read_file_bytes(files::utf8(path), document_->limits().max_decompressed_bytes);
  if (!data) {
    return data.error();
  }
  auto filename = files::utf8(path.filename());
  if (key.empty()) {
    key = filename;
  }
  return edit_document([&](doc::Document& draft) {
    return doc::add_attachment(draft, std::move(key), std::move(filename), data.value(), mime_type);
  });
}

Result<void> StudioController::extract_attachment_file(std::string_view key,
                                                       const Path& path) const {
  if (!document_) {
    return closed();
  }
  auto bytes = doc::read_attachment(*document_, key);
  if (!bytes) {
    return bytes.error();
  }
  return export_bytes(path, bytes.value());
}

Result<void> StudioController::remove_attachment(std::string_view key) {
  if (!document_) {
    return closed();
  }
  return edit_document([&](doc::Document& draft) -> Result<void> {
    auto removed = doc::remove_attachment(draft, key);
    if (!removed) {
      return removed.error();
    }
    if (!removed.value()) {
      return Error{ErrorCode::NotFound, 0, "Attachment not found"};
    }
    return {};
  });
}

Result<doc::CheckReport> StudioController::run_check() const {
  if (!document_) {
    return closed();
  }
  return doc::Checker::check(*document_);
}

Result<doc::LinearizationReport> StudioController::run_linearization_check() const {
  if (!document_) {
    return closed();
  }
  return doc::Linearizer::inspect(*document_);
}

Result<std::string> StudioController::inspect_object_json(std::uint32_t number) const {
  if (!document_) {
    return closed();
  }
  cos::CosRef ref{number, 0};
  const auto& entries = document_->xref().entries;
  if (auto it = entries.find(number);
      it != entries.end() && it->second.type == doc::XRefEntryType::InUse) {
    if (!std::in_range<std::uint16_t>(it->second.field2)) {
      return Error{ErrorCode::SyntaxError, 0, "Invalid object generation"};
    }
    ref.gen_num = static_cast<std::uint16_t>(it->second.field2);
  }
  auto object = document_->resolve_object(ref);
  if (!object) {
    return object.error();
  }
  return object.value().to_json(2);
}

Result<void> StudioController::export_bytes(const Path& path,
                                            std::span<const std::byte> data) const {
  if (!pending_.empty()) {
    return staged();
  }
  std::error_code ec;
  if (!path_.empty() && fs::equivalent(path_, path, ec)) {
    return Error{ErrorCode::IoError, 0, "Choose an output other than the open PDF"};
  }
  return files::save(path, data, true);
}

Result<void> StudioController::export_page_svg(std::size_t index, const Path& path) const {
  if (index >= page_count()) {
    return bad_page();
  }
  auto list = render::build_display_list(*document_, index, display_options(), &resources_);
  if (!list)
    return list.error();
  auto svg = render::render_svg(list.value());
  if (!svg) {
    return svg.error();
  }
  return export_bytes(path, std::as_bytes(std::span(svg.value())));
}

Result<void> StudioController::export_page_png(std::size_t index, int dpi, const Path& path) const {
  if (index >= page_count()) {
    return bad_page();
  }
  render::RasterOptions opts;
  opts.dpi = dpi;
  auto list = render::build_display_list(*document_, index, display_options(), &resources_);
  if (!list)
    return list.error();
  auto raster = render::rasterize(list.value(), opts, document_->limits());
  if (!raster)
    return raster.error();
  auto png = render::encode_png(raster.value());
  if (!png) {
    return png.error();
  }
  return export_bytes(path, png.value());
}

Result<void> StudioController::create_pdf(Input format, std::span<const Path> paths, bool fit) {
  if (paths.empty() || (format != Input::Images && paths.size() != 1))
    return Error{ErrorCode::SyntaxError, 0, "Invalid conversion input"};
  std::vector<std::vector<std::byte>> buffers;
  auto budget = SecurityLimits{}.max_decompressed_bytes;
  for (const auto& path : paths) {
    auto data = files::read_file_bytes(files::utf8(path), budget);
    if (!data)
      return data.error();
    budget -= data.value().size();
    buffers.push_back(std::move(data.value()));
  }
  auto text = std::string_view(reinterpret_cast<const char*>(buffers[0].data()), buffers[0].size());
  auto result = format == Input::Images     ? convert::images_to_pdf(buffers, {.fit_to_page = fit})
                : format == Input::Markdown ? convert::markdown_to_pdf(text)
                                            : convert::html_to_pdf(text);
  if (!result)
    return result.error();
  auto bytes = doc::Writer::write(result.value(),
                                  {.stream_compression = doc::StreamCompressionMode::Compress});
  if (!bytes)
    return bytes.error();
  auto opened = open_bytes(std::move(bytes.value()), files::utf8(paths[0].stem()) + ".pdf");
  if (opened)
    modified_ = true;
  return opened;
}

Result<void> StudioController::export_document(Output format, const Path& path) const {
  if (!document_)
    return closed();
  if (!pending_.empty())
    return staged();
  auto write = [&](const auto& result) -> Result<void> {
    if (!result)
      return result.error();
    return export_bytes(path, std::as_bytes(std::span(result.value())));
  };
  if (format == Output::Html)
    return write(convert::export_pdf_to_html(*document_));
  if (format == Output::Docx)
    return write(convert::export_pdf_to_docx(*document_));
  return write(convert::export_pdf_to_xlsx(*document_));
}

Result<doc::PdfAReport> StudioController::export_pdfa2b(const Path& path) const {
  if (!document_)
    return closed();
  if (!pending_.empty())
    return staged();
  auto copy = *document_;
  auto report = doc::convert_to_pdfa2b(copy);
  if (!report)
    return report.error();
  if (report.value().compliant) {
    auto result = export_bytes(path, copy.original_bytes());
    if (!result)
      return result.error();
  }
  return report;
}

Result<doc::StructureTree> StudioController::structure_tree() const {
  if (!document_)
    return closed();
  return doc::read_structure_tree(*document_);
}

Result<void> StudioController::auto_tag() {
  if (!document_)
    return closed();
  if (!pending_.empty())
    return staged();
  return edit_document(doc::auto_tag_document);
}

Result<void> StudioController::set_language(std::string_view language) {
  if (!document_)
    return closed();
  return edit_document([&](auto& d) { return doc::set_document_language(d, language); });
}

Result<void> StudioController::set_alt(cos::CosRef ref, std::string_view description) {
  if (!document_)
    return closed();
  return edit_document([&](auto& d) { return doc::set_structure_alt(d, ref, description); });
}

Result<void> StudioController::set_alt_at(std::size_t index, std::string_view description) {
  if (!document_)
    return closed();
  return edit_document([&](auto& d) { return doc::set_structure_alt_at(d, index, description); });
}

Result<void> StudioController::add_ocr(std::span<const content::OcrPageResult> pages) {
  if (!document_)
    return closed();
  if (!pending_.empty())
    return staged();
  if (pages.empty())
    return {};
  return edit_document([&](auto& d) -> Result<void> {
    for (const auto& page : pages) {
      auto result = content::inject_ocr_text_layer(d, page.page_index, page.words);
      if (!result)
        return result;
    }
    return {};
  });
}

Result<void> StudioController::export_json(const Path& path) const {
  if (!document_) {
    return closed();
  }
  auto json = doc::export_document_json(*document_);
  if (!json) {
    return json.error();
  }
  return export_bytes(path, std::as_bytes(std::span(json.value())));
}

Result<void> StudioController::save_to_file(const Path& path, doc::WriteOptions options,
                                            bool incremental) {
  if (!document_) {
    return closed();
  }
  if (!pending_.empty()) {
    return staged();
  }
  if (clean_rewrite_) {
    if (incremental) {
      return Error{ErrorCode::SyntaxError, 0, "Redactions require a full rewrite"};
    }
    options.garbage_collect = true;
  }
  auto bytes = incremental ? doc::Writer::write_incremental(*document_, options)
                           : doc::Writer::write(*document_, options);
  if (!bytes) {
    return bytes.error();
  }

  // Validate the replacement before touching the filesystem. Rebase even a
  // Save As, so the next incremental write uses the new security policy and xref.
  std::string password = options.decrypt ? "" : password_;
  if (options.encrypt) {
    password = options.encrypt->owner_password.empty() ? options.encrypt->user_password
                                                       : options.encrypt->owner_password;
  }
  auto reopened = open_pdf(std::move(bytes.value()), password);
  if (!reopened) {
    return reopened.error();
  }
  auto pages = doc::list_pages(reopened.value());
  if (!pages) {
    return pages.error();
  }
  auto saved = files::save(path, reopened.value().original_bytes(), true);
  if (!saved) {
    return saved;
  }
  path_ = path;
  name_ = files::utf8(path.filename());
  document_ = std::move(reopened.value());
  pages_ = std::move(pages.value());
  crypto::secure_zero(std::as_writable_bytes(std::span(password_)));
  password_ = std::move(password);
  clean_rewrite_ = needs_password_ = false;
  invalidate(false);
  return {};
}

}  // namespace vellum::studio
