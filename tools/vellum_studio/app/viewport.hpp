#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "editor.hpp"
#include "page_layout.hpp"
#include "studio_controller.hpp"
#include "studio_render_worker.hpp"
#include "ui_text.hpp"
#include "vellum/content/geometry.hpp"

namespace vellum::studio {

class TextureCache;

class Viewport {
public:
  void draw(StudioController& controller, TextureCache& textures, Editor& editor, Status& status,
            const UiText& ui, StudioRenderWorker::Frame& frame);
  void zoom_by(StudioController& controller, double factor);
  double zoom() const { return zoom_; }
  content::Point view_origin() const { return view_origin_; }
  int effective_dpi() const { return effective_dpi_; }
  const std::string& selection() const { return selection_; }
  bool turning(const StudioController& controller) const;
  void page_repeat() { repeated_ = true; }
  void set_layout_mode(PageLayoutMode mode) { mode_ = mode; }
  PageLayoutMode layout_mode() const { return mode_; }
  void jump_to_current() { jump_ = true; }

private:
  struct Canvas;
  struct Sheet {
    int base_dpi = 0, tile_dpi = 0;
    content::Rect last_visible{};
    double last_motion = -1;
    bool tile_failed = false;
    Status error;
    std::optional<std::vector<std::pair<std::size_t, content::Rect>>> links;
  };
  struct Motion {
    content::Point from, to;
    double started;
  };
  enum class Drag { None, Pan, MiddlePan, Select, Redact, Ink, Markup, Box, Link, Move, Resize };
  void interact(StudioController& controller, const Canvas& canvas, Editor& editor, Status& status);
  void begin_drag(StudioController& controller, const Canvas& canvas, Editor& editor,
                  Status& status, content::Point point);
  void transform_drag(StudioController& controller, const Canvas& canvas, Editor& editor,
                      Status& status, content::Point point, bool release);
  void record_ink(StudioController& controller, const Canvas& canvas, Editor& editor,
                  Status& status, content::Point point, bool release);
  void mark_text(StudioController& controller, const Canvas& canvas, Editor& editor, Status& status,
                 content::Rect box, bool release);
  void draw_page(StudioRenderWorker::Frame& frame, TextureCache& textures, const Canvas& canvas,
                 content::Rect visible, ViewportDpi dpi, Status& status, const UiText& ui);
  void draw_tile(StudioRenderWorker::Frame& frame, TextureCache& textures, const Canvas& canvas,
                 content::Rect visible, int dpi, Status& status, Sheet& sheet);
  void overlays(StudioController& controller, const Canvas& canvas, Editor& editor);
  void clear_selection();
  void apply_destination(StudioController& model, const doc::Destination& dest, double width,
                         double height);

  std::uint64_t revision_ = 0, match_revision_ = 0;
  std::size_t page_ = 0;
  PageLayoutMode mode_ = PageLayoutMode::Continuous, previous_mode_ = mode_;
  PageLayout layout_;
  std::map<std::size_t, Sheet> sheets_;
  std::optional<Motion> motion_;
  int effective_dpi_ = 0;
  double zoom_ = 1, last_page_turn_ = -1;
  PageTurnDelay turn_delay_;
  bool repeated_ = false, jump_ = false, backwards_ = false;
  bool at_top_ = true, at_bottom_ = false;
  content::Point center_{};
  content::Point view_origin_{};

  Drag drag_ = Drag::None;
  content::Point start_{};
  content::Rect original_{};
  int handle_ = 0;
  std::vector<std::array<double, 2>> stroke_;
  std::vector<content::Rect> quads_;
  content::Rect marquee_{};
  std::string selection_;
  std::vector<content::Rect> highlights_;
};

}  // namespace vellum::studio
