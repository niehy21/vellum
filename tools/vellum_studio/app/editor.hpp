#pragma once

#include <array>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "studio_controller.hpp"
#include "ui_text.hpp"
#include "vellum/doc/font_embed.hpp"

namespace vellum::studio {

enum class Tool {
  Select,
  Pan,
  Comment,
  Highlight,
  Ink,
  TextBox,
  EditObject,
  Paragraph,
  Line,
  Arrow,
  Rectangle,
  Ellipse,
  Polygon,
  PolyLine,
  Callout,
  Stamp,
  Distance,
  Area,
  Link,
  Image,
  Crop,
  Redact
};
enum class SelectMode { Text, Object, Paragraph };
enum class Stamp { Approved, Confidential, Draft, Reviewed, Final, Custom };
inline constexpr std::array stamp_names{"Approved", "Confidential", "Draft",
                                        "Reviewed", "Final",        "Custom"};
inline constexpr std::array stamp_keys{"stamp.approved", "stamp.confidential", "stamp.draft",
                                       "stamp.reviewed", "stamp.final",        "stamp.custom"};

constexpr bool shape_tool(Tool tool) {
  return tool >= Tool::Line && tool <= Tool::Callout;
}
constexpr bool measure_tool(Tool tool) {
  return tool == Tool::Distance || tool == Tool::Area;
}
constexpr bool review_tool(Tool tool) {
  return shape_tool(tool) || measure_tool(tool) || tool == Tool::Stamp;
}

struct ShapeStyle {
  doc::LineEndings endings{};
  bool fill = false;
  std::array<float, 3> interior{0.84f, 0.93f, 1.f};
  float cloudy = 0;
  bool operator==(const ShapeStyle&) const = default;
};

std::string measurement_text(std::span<const doc::AnnotationPoint> points,
                             const doc::MeasureScale& scale, const UiText& ui);

doc::AnnotationPoint callout_edge(content::Rect box, doc::AnnotationPoint leader);

struct ReviewDraft {
  doc::AnnotationPath points;
  std::optional<content::Point> anchor;
  bool finished = false;
};
enum class Markup { Highlight, Underline, StrikeOut };

// A click or Escape suppresses reopening until the mouse leaves the button.
class HoverMenu {
public:
  bool update(content::Point mouse, content::Rect button, content::Rect menu, bool hovered,
              bool close);
  void dismiss() { state_ = State::Dismissed; }
  bool open() const { return state_ == State::Open; }

private:
  enum class State { Closed, Open, Dismissed };
  State state_ = State::Closed;
};

// A null result means that the background scan is still in progress.
const std::vector<doc::SystemFontInfo>* system_fonts();
void stamp_font_picker(doc::FontSpec& font, std::string& filter, const UiText& ui);
bool font_matches(std::string_view name, std::string_view filter);
bool font_matches(const doc::SystemFontInfo& face, std::string_view filter);
std::string link_page_label(std::size_t page, const UiText& ui);
bool link_matches(const doc::AnnotationInfo& link, std::string_view filter, const UiText& ui);
bool supported_url(std::string_view uri);

struct Element {
  enum Kind { Annotation, Text, Image, Paragraph };
  Kind kind;
  std::size_t id;
  bool operator==(const Element&) const = default;
};

struct EditorStyle {
  std::array<float, 3> color{};
  float opacity = 1;
  float width = 1;
  float size = 14;

  std::array<double, 3> rgb() const { return {color[0], color[1], color[2]}; }
};

struct LinkTarget {
  bool link_is_page = false;
  std::string uri;
  int dest_page = 1;        // One-based in the inspector.
  doc::Destination view{};  // Keep the original mode and null coordinates until edited.

  doc::Destination destination() const {
    auto result = view;
    result.page = static_cast<std::size_t>(dest_page) - 1;
    return result;
  }

  // Keep both drafts while switching modes, but only save the active one.
  bool operator==(const LinkTarget& other) const {
    return link_is_page == other.link_is_page &&
           (link_is_page ? destination() == other.destination() : uri == other.uri);
  }
};

// The canvas and inspector share one selection. Indices are valid for a
// single page revision. Refresh only the requested lists, once per revision.
class Editor {
public:
  Editor();
  Tool tool = Tool::Select;
  SelectMode select_mode = SelectMode::Text;
  Markup markup = Markup::Highlight;
  HoverMenu select_menu, markup_menu, shapes_menu, stamp_menu, measure_menu;
  Tool shape = Tool::Arrow, measure = Tool::Distance;
  Stamp stamp = Stamp::Approved;
  ReviewDraft review;
  doc::MeasureScale measure_scale{"mm", 1};
  ShapeStyle shapes;
  bool begin_stamp(const StudioController::Path& path, Status& status);
  void place_review(StudioController& model, Status& status, const UiText& ui,
                    content::Rect box = {});
  void review_overlay(StudioController& model, Status& status, const UiText& ui, float left,
                      float top, double zoom, bool hovered);
  bool menu_escape = false;
  bool show_panel = false, replace_requested = false;
  std::optional<content::Rect> reveal;
  std::optional<doc::Destination> navigation;
  std::optional<std::string> external_url;
  EditorStyle& style();
  std::string& draft_text() { return fields_.text; }
  LinkTarget& link_target() { return fields_.link; }
  std::optional<doc::FontSpec>& font_choice() {
    return (tool == Tool::TextBox || tool == Tool::Callout) && !selected_ ? text_font_
                                                                          : fields_.font;
  }
  std::string_view current_font() const;
  const char* markup_type() const;
  void activate(Tool next);
  void synchronize(const StudioController& model);
  std::span<const doc::AnnotationInfo> read_annotations(StudioController& model);
  std::optional<Element> hit(StudioController& model, content::Point point,
                             Status* status = nullptr, double slop = 3);
  void select(StudioController& model, Element item, bool focus = false);
  void deselect();
  std::span<const content::EditableParagraph> read_paragraphs(StudioController& model);
  std::optional<Element> selected() const { return selected_; }
  bool selected_link() const { return subtype_ == "Link"; }
  content::Rect bounds() const { return fields_.rect; }
  bool can_edit() const;
  bool dirty() const;
  bool finish_input(StudioController& model, Status& status);
  bool apply(StudioController& model, Status& status);
  bool go_to_link(StudioController& model, Status& status);
  bool navigate(StudioController& model, doc::Destination target);
  bool picking() const { return pick_.has_value(); }
  bool begin_pick();
  void finish_pick(StudioController& model, Status& status,
                   std::optional<content::Point> point = {});
  void add(StudioController& model, doc::NewAnnotation item, Status& status);
  void transform(StudioController& model, content::Rect rect, Status& status);
  void remove(StudioController& model, Element item, Status& status);
  void replace_image(StudioController& model, const StudioController::Path& path, Status& status);
  bool begin_image(const StudioController::Path& path, Status& status);
  bool place_image(StudioController& model, content::Rect rect, Status& status);
  void begin_crop(const StudioController& model, content::Rect rect = {});
  bool apply_crop(StudioController& model, Status& status, bool reset = false);
  bool placing() const { return tool == Tool::Image || tool == Tool::Crop; }
  bool placement_dragging() const { return placement_.anchor.has_value(); }
  void placement_overlay(StudioController& model, Status& status, float left, float top,
                         double scale, bool hovered);
  void placement_bar(StudioController& model, Status& status, const UiText& ui);
  void draw(StudioController& model, Status& status, const UiText& ui);

private:
  struct Fields {
    content::Rect rect;
    std::string text, author, stamp_name;
    LinkTarget link;
    EditorStyle style;
    ShapeStyle shape;
    doc::AnnotationPath points;
    std::optional<doc::MeasureScale> scale;
    std::optional<doc::FontSpec> font;
  };
  std::optional<doc::FontSpec> font_for_edit() const;
  void properties(StudioController& model, Status& status, const UiText& ui);
  void elements(StudioController& model, Status& status, const UiText& ui);
  void read_objects(StudioController& model);
  void refresh(StudioController& model, Element item);
  std::uint64_t revision_ = 0;
  std::size_t page_ = 0;
  std::optional<Result<std::vector<doc::AnnotationInfo>>> annotations_;
  std::optional<Result<std::vector<content::EditablePageObject>>> objects_;
  std::optional<std::vector<content::EditableParagraph>> paragraphs_;
  std::optional<Element> selected_;
  std::string subtype_;
  Fields fields_, original_;
  struct Pick {
    std::size_t page;
    Element link;
    Fields draft;
  };
  std::optional<Pick> pick_;
  struct Placement {
    std::vector<std::byte> image;
    double aspect = 1;
    content::Rect rect;
    std::optional<content::Point> anchor;
  } placement_;
  content::Rect image_at(content::Rect paper, content::Point click) const;
  std::optional<doc::FontSpec> text_font_ = doc::FontSpec{.name = "Helvetica"};
  std::optional<doc::FontSpec> subset_source_;
  content::Rect panel_;
  EditorStyle note_{{0.99f, 0.78f, 0.22f}}, marker_{{1, 0.82f, 0.08f}, 0.42f, 1.5f},
      pen_{{0.9f, 0.18f, 0.25f}, 1, 2.5f}, text_{{0.04f, 0.27f, 0.60f}, 1, 0, 14},
      shape_{{0.84f, 0.16f, 0.24f}, 1, 1.8f}, callout_{{0.04f, 0.27f, 0.60f}, 1, 1.2f, 13},
      measurement_{{0.08f, 0.32f, 0.76f}, 1, 1.4f}, link_{{0.16f, 0.47f, 0.93f}, 1, 0};
  std::array<EditorStyle, stamp_names.size()> stamps_;
  bool focus_text_ = false;
  std::string filter_, font_filter_;
};

}  // namespace vellum::studio
