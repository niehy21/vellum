#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <list>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "vellum/content/layout.hpp"
#include "vellum/content/ocr.hpp"
#include "vellum/content/page_editor.hpp"
#include "vellum/content/redactor.hpp"
#include "vellum/doc/acroform.hpp"
#include "vellum/doc/annotations.hpp"
#include "vellum/doc/attachments.hpp"
#include "vellum/doc/layers.hpp"
#include "vellum/doc/linearize.hpp"
#include "vellum/doc/optimizer.hpp"
#include "vellum/doc/pages.hpp"
#include "vellum/doc/pdfa.hpp"
#include "vellum/doc/stamping.hpp"
#include "vellum/doc/structure_tree.hpp"
#include "vellum/render/display_list.hpp"

namespace vellum::studio {

enum class ZoomMode { Custom, FitWidth, FitPage };

struct ViewportDpi {
  int base;
  int tile;  // Zero when the full-page image is sufficient.
};

// Keep a partial edit only while the same zero-based page is active.
class PageInput {
public:
  std::string& value_for(std::size_t current) {
    if (page_ != current) {
      value_ = std::to_string(current + 1);
      page_ = current;
    }
    return value_;
  }
  void reset() { page_.reset(); }

private:
  std::optional<std::size_t> page_;
  std::string value_;
};

// Times are in seconds on the UI frame clock. An isolated turn has no delay.
class PageTurnDelay {
public:
  void turn(double now, double repeat_period = 0) {
    constexpr double interval = 0.045;
    // A held key can repeat more slowly than the tap threshold. Give the
    // next repeat time to arrive before starting a cold raster.
    const double delay = repeat_period > 0        ? repeat_period + 0.015
                         : now - last_ < interval ? interval
                                                  : 0;
    until_ = now + delay;
    last_ = now;
  }
  bool pending(double now, bool immediate) const { return !immediate && now < until_; }

private:
  double last_ = -1, until_ = -1;
};

struct SearchMatch {
  std::size_t page_index;
  std::vector<content::Rect> highlight_rects;
  std::string snippet;
};

class StudioController {
public:
  using Path = std::filesystem::path;
  using Image = std::shared_ptr<const render::Pixmap>;
  using PageList = std::shared_ptr<const render::DisplayList>;
  struct Tile {
    Image image;
    content::Rect covered_pt;
    int dpi;
  };
  static constexpr std::size_t page_capacity = 8, thumbnail_capacity = 32, list_capacity = 4;
  ~StudioController();

  // Failed opens leave the current document and its edits intact.
  Result<void> open_file(const Path& path, std::string password = {});
  Result<void> open_bytes(std::vector<std::byte> bytes, std::string display_name,
                          std::string password = {});
  void close();
  bool is_open() const { return document_.has_value(); }
  bool needs_password() const { return needs_password_; }
  bool is_modified() const { return modified_; }
  bool requires_full_gc_rewrite() const { return clean_rewrite_; }
  const Path& file_path() const { return path_; }
  const std::string& display_name() const { return name_; }
  const doc::Document* document() const { return document_ ? &*document_ : nullptr; }
  std::uint64_t revision() const { return revision_; }

  std::size_t page_count() const { return pages_.size(); }
  std::size_t current_page() const { return current_; }
  bool go_to_page(std::size_t index);
  /// Parse a one-based page number. Clamp out-of-range numbers and ignore invalid input.
  bool jump_to_page(std::string_view number);
  bool next_page() { return go_to_page(current_ + 1); }
  bool prev_page() { return current_ > 0 && go_to_page(current_ - 1); }
  content::Rect page_bounds(std::size_t index) const;

  ZoomMode zoom_mode() const { return zoom_mode_; }
  double zoom() const { return zoom_; }
  bool dpi_auto() const { return dpi_auto_; }
  int manual_dpi() const { return dpi_; }
  // Without a viewport (e.g. PNG export), Auto uses the normal page resolution.
  int dpi() const { return dpi_auto_ ? 150 : dpi_; }
  void set_zoom_mode(ZoomMode mode) { zoom_mode_ = mode; }
  void set_zoom(double factor);
  void set_dpi_auto(bool enabled = true) { dpi_auto_ = enabled; }
  void set_dpi(int dpi);
  ViewportDpi viewport_dpi(double zoom, double fit_zoom, double ui_scale, double fb_scale) const;
  ViewportDpi viewport_dpi(std::size_t page, double zoom, double fit_zoom, double ui_scale,
                           double fb_scale) const;
  double last_render_ms() const { return last_render_ms_; }
  Result<PageList> display_list(std::size_t index) { return page_list(index, false); }
  // Cache-only lookups never trigger a decode. A miss returns an empty pointer.
  Image cached_page(std::size_t index, int dpi) { return cached(index, dpi, false); }
  Image cached_thumbnail(std::size_t index) { return cached(index, 0, true); }
  Result<Image> render_page(std::size_t index) { return render_page_at_dpi(index, dpi()); }
  Result<Image> render_page_at_dpi(std::size_t index, int dpi) { return render(index, dpi, false); }
  Result<Image> render_thumbnail(std::size_t index) { return render(index, 0, true); }
  struct ThumbnailFrame {
    bool can_render = true;
    bool pending = false;
  };
  // One shared budget per sidebar frame. A successful empty pointer means
  // the preview was deferred and the UI should schedule another frame.
  Result<Image> visible_thumbnail(std::size_t index, ThumbnailFrame& frame);
  Result<Tile> render_page_region(std::size_t index, int dpi, content::Rect region_pt);

  // Borrowed pointers are valid until cache eviction or a revision change.
  Result<const content::PageText*> page_text(std::size_t index);
  Result<const content::PageLayout*> page_layout(std::size_t index);
  Result<std::span<const SearchMatch>> search(std::string_view query, bool case_sensitive = false);
  const std::vector<SearchMatch>& matches() const { return matches_; }
  std::size_t match_index() const { return match_; }
  // Re-selecting the same match requests a fresh reveal after scrolling away.
  std::uint64_t match_revision() const { return match_revision_; }
  bool go_to_match(std::size_t index);
  bool next_match();
  bool prev_match();
  std::string select_text_in_rect(std::size_t index, content::Rect area,
                                  std::vector<content::Rect>* highlights = nullptr);

  // All editor coordinates are in points from the top left of the rotated crop
  // box. Link and outline views use the target page's axes (including FitH/V).
  Result<std::vector<doc::AnnotationInfo>> annotations(std::size_t page) const;
  Result<cos::CosRef> add_annotation(std::size_t page, doc::NewAnnotation annotation);
  Result<void> update_annotation(std::size_t page, std::size_t index, doc::AnnotationPatch patch);
  Result<void> delete_annotation(std::size_t page, std::size_t index);
  Result<std::vector<content::EditablePageObject>> page_objects(std::size_t page) const;
  Result<std::vector<content::EditableParagraph>> page_paragraphs(std::size_t page) const;
  Result<void> edit_page_paragraph(std::size_t page, std::size_t id, std::string_view text,
                                   std::optional<doc::FontSpec> font = {},
                                   std::optional<double> size = {},
                                   std::optional<std::array<double, 3>> color = {},
                                   std::optional<content::Rect> rect = {});
  Result<void> move_page_object(std::size_t page, std::size_t id, double dx, double dy);
  Result<void> resize_page_image(std::size_t page, std::size_t id, content::Rect rect);
  Result<void> replace_page_image_file(std::size_t page, std::size_t id, const Path& path);
  Result<std::size_t> insert_page_image(std::size_t page, content::Rect rect,
                                        std::span<const std::byte> bytes);
  Result<std::size_t> insert_page_image_file(std::size_t page, content::Rect rect,
                                             const Path& path);
  Result<void> edit_page_text(std::size_t page, std::size_t id, std::string_view text,
                              std::optional<double> size = {},
                              std::optional<std::array<double, 3>> color = {},
                              std::optional<content::Point> delta = {},
                              std::optional<doc::FontSpec> font = {});
  Result<void> delete_page_object(std::size_t page, std::size_t id);

  Result<std::vector<doc::LayerInfo>> layers() const;
  Result<void> set_layer_visibility(cos::CosRef ref, bool visible);
  void reset_layer_visibility();
  render::DisplayListOptions display_options() const {
    return {.layer_overrides = layer_overrides_};
  }
  Result<void> add_watermark(const doc::WatermarkOptions& options);
  Result<void> add_header_footer(doc::HeaderFooterOptions options);
  Result<void> add_bates(const doc::BatesOptions& options);
  Result<doc::OptimizeResult> optimize(const doc::OptimizeOptions& options) const;
  Result<void> save_optimized_copy(const Path& path, const doc::OptimizeResult& output) const;
  /// Signing snapshots include edits but never append to a revision containing redacted data.
  Result<doc::Document> signing_document() const;
  Result<std::array<double, 4>> to_pdf_rect(std::size_t page, content::Rect visual_rect) const;
  Result<void> save_signed_copy(const Path& path, std::span<const std::byte> bytes) const;

  bool undo();
  bool redo();
  bool can_undo() const { return !undo_.empty(); }
  bool can_redo() const { return !redo_.empty(); }

  Result<void> add_pending_redaction(content::RedactionRegion region);
  bool remove_pending_redaction(std::size_t index);
  bool undo_redaction();
  bool redo_redaction();
  void clear_pending_redactions();
  const std::vector<content::RedactionRegion>& pending_redactions() const { return pending_; }
  Result<content::RedactionSummary> apply_pending_redactions();

  Result<void> rotate_current_page(int delta_deg);
  Result<void> insert_blank_page(std::size_t insert_at, doc::PageBox media_box);
  Result<void> crop_page(std::size_t page, content::Rect visual_crop);
  Result<void> reset_page_crop(std::size_t page);
  Result<void> delete_page(std::size_t index);
  Result<void> move_page(std::size_t from, std::size_t to);
  Result<void> coalesce_current_page();
  Result<void> merge_file(const Path& path, std::string_view range_spec = {},
                          std::string password = {});
  Result<void> split_to_directory(const Path& dir, std::size_t group_size = 1) const;

  Result<std::vector<doc::FormFieldInfo>> fields() const;
  Result<void> set_field(std::string_view name, const std::string& value);
  Result<void> set_fields(const std::map<std::string, std::string>& values);
  Result<std::size_t> flatten_forms();
  Result<doc::DocumentMetadata> metadata() const;
  Result<void> set_metadata(const doc::DocumentMetadata& metadata, bool sync_xmp = true);
  Result<std::string> xmp_metadata() const;
  Result<void> set_xmp_metadata(std::string_view xml);
  Result<std::vector<doc::OutlineItem>> outlines() const;
  Result<std::vector<doc::AttachmentInfo>> attachments() const;
  Result<void> add_attachment_file(const Path& path, std::string key = {},
                                   std::string_view mime_type = {});
  Result<void> extract_attachment_file(std::string_view key, const Path& path) const;
  Result<void> remove_attachment(std::string_view key);

  Result<doc::CheckReport> run_check() const;
  Result<doc::LinearizationReport> run_linearization_check() const;
  Result<std::string> inspect_object_json(std::uint32_t number) const;
  Result<void> export_page_svg(std::size_t index, const Path& path) const;
  Result<void> export_page_png(std::size_t index, int dpi, const Path& path) const;
  Result<void> export_json(const Path& path) const;
  enum class Input { Images, Markdown, Html };
  enum class Output { Html, Docx, Xlsx };
  Result<void> create_pdf(Input format, std::span<const Path> paths, bool fit = true);
  Result<void> export_document(Output format, const Path& path) const;
  Result<doc::PdfAReport> export_pdfa2b(const Path& path) const;
  Result<doc::StructureTree> structure_tree() const;
  Result<void> auto_tag();
  Result<void> set_language(std::string_view language);
  Result<void> set_alt(cos::CosRef ref, std::string_view description);
  Result<void> set_alt_at(std::size_t index, std::string_view description);
  Result<void> add_ocr(std::span<const content::OcrPageResult> pages);
  Result<void> save_to_file(const Path& path, doc::WriteOptions options = {},
                            bool incremental = false);

private:
  friend class StudioRenderWorker;
  Result<PageList> page_list(std::size_t index, bool preview);
  void visual_destination(std::optional<doc::Destination>& destination) const;
  Image cached(std::size_t index, int dpi, bool thumbnail);
  void invalidate(bool modified, bool keep_snapshots = false);
  void commit_edit(doc::Document&& draft, bool is_redaction = false);
  // Callers have validated the document or page. Immutable input bytes and streams
  // are shared, but a failed change never reaches the live document or history.
  template <class F>
  auto edit_document(F change) {
    auto draft = *document_;
    auto result = change(draft);
    if (result)
      commit_edit(std::move(draft));
    return result;
  }
  template <class F>
  auto edit_page(std::size_t page, F change) -> decltype(change(std::declval<doc::Document&>()));
  Result<void> rebuild(doc::Document draft, const std::vector<cos::CosRef>& order,
                       std::size_t current);
  Result<void> commit_page_tree(doc::Document draft, std::size_t current);
  Result<void> set_crop_box(std::size_t page, doc::PageBox box);
  Result<Image> render(std::size_t index, int dpi, bool thumbnail);
  Result<void> export_bytes(const Path& path, std::span<const std::byte> data) const;

  std::optional<doc::Document> document_;
  mutable render::ResourceCache resources_;
  std::map<cos::CosRef, bool> layer_overrides_;
  Path path_;
  std::string name_, password_;
  bool needs_password_ = false, modified_ = false, clean_rewrite_ = false;
  std::uint64_t revision_ = 0;
  std::vector<doc::PageInfo> pages_;
  std::size_t current_ = 0;
  ZoomMode zoom_mode_ = ZoomMode::FitPage;
  double zoom_ = 1.0;
  bool dpi_auto_ = true;
  int dpi_ = 150;
  double last_render_ms_ = 0;
  struct CachedList {
    std::size_t index;
    PageList list;
  };
  std::list<CachedList> display_lists_;
  struct Raster {
    std::size_t index;
    int dpi;
    Image image;
  };
  std::list<Raster> images_, thumbnails_;
  struct Text {
    content::PageText page;
    std::optional<content::PageLayout> layout;
  };
  std::list<Text> text_;
  std::vector<SearchMatch> matches_;
  std::size_t match_ = 0;
  std::uint64_t match_revision_ = 0;

  struct PendingSnapshot {
    std::vector<content::RedactionRegion> pending;
    std::size_t page = 0;
  };
  std::vector<content::RedactionRegion> pending_;
  struct Snapshot {
    std::unique_ptr<doc::Document> document;
    std::vector<doc::PageInfo> pages;
    bool modified = false;
    bool clean_rewrite = false;
    std::size_t page = 0;
    std::optional<std::vector<content::RedactionRegion>> pending;
    bool is_redaction = false;
  };
  using History = std::variant<PendingSnapshot, Snapshot>;
  static bool is_redaction_entry(const History& item);
  void push_undo(History entry);
  void reset_history();
  bool step_history(bool forward);
  std::vector<History> undo_, redo_;
};

}  // namespace vellum::studio
