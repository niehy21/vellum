#pragma once

/**
 * @file vellum/content/interpreter.hpp
 * @ingroup vellum_content
 * @brief Stateful PDF content stream virtual machine and IContentSink callback interface.
 */

#include <cstddef>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "vellum/content/content_stream.hpp"
#include "vellum/content/graphics_state.hpp"

namespace vellum::doc {
struct ResolvedPage;
}

namespace vellum::content {

struct InterpretOptions {
  std::size_t max_content_ops = 5'000'000;  // Shared by the page and all invoked Forms.
  std::size_t max_form_depth = 32;
};

struct TextObject {
  bool in_text = false;
  Matrix3x2 text_matrix{};
  Matrix3x2 text_line_matrix{};
};

struct TransparencyGroup {
  bool isolated = false;
  bool knockout = false;
};

struct InterpreterState {
  GraphicsState graphics;
  TextObject text;
  std::vector<MarkedContentFrame> marked_content;
  const cos::CosDict* resources = nullptr;
  std::size_t page_index = 0;
  cos::CosRef page_ref{};
  std::optional<Rect> form_bbox;  // Current Form's clipping boundary in its local coordinates.
  std::optional<TransparencyGroup> form_group;

  /// Hidden content still updates graphics state, text position and clipping.
  [[nodiscard]] bool visible() const noexcept {
    return marked_content.empty() || marked_content.back().visible;
  }
};

/// Callback arguments and resources are borrowed for the duration of the call.
/// on_operator sees the updated state before specialized callbacks. Both Form
/// callbacks see the Form's scope. The begin callback sees the compositing
/// parameters before a transparency group resets them for its children.
/// EMC is reported before removing its frame.
class IContentSink {
public:
  using FormBytes = std::shared_ptr<const std::vector<std::byte>>;
  virtual ~IContentSink() = default;
  /// Display and extraction sinks resolve optional content. Structural sinks
  /// (e.g. redaction) must continue to visit every layer.
  virtual Result<bool> optional_content_visible(const cos::CosObject&) { return true; }
  /// A sink may reuse decoded bytes. Execution, recursion and byte limits still
  /// apply to every invocation, including cache hits.
  virtual Result<FormBytes> decode_form(const doc::Document&, cos::CosRef, const cos::CosStream&);
  virtual void on_operator(const ContentOp&, const InterpreterState&) {}
  /// The origin includes line moves and quote spacing. Glyph advances require font metrics.
  virtual void on_text_show(const ContentOp&, const InterpreterState&) {}
  /// Font-aware sinks can override this in place of on_text_show and return
  /// the total text-space advance. Only Tm changes, never the line matrix.
  virtual Result<Point> show_text(const ContentOp& op, const InterpreterState& state) {
    on_text_show(op, state);
    return Point{};
  }
  virtual void on_inline_image(const InlineImageData&, const InterpreterState&) {}
  virtual void on_xobject_image(std::string_view, cos::CosRef, const cos::CosStream&,
                                const InterpreterState&) {}
  virtual void on_begin_form_xobject(std::string_view, cos::CosRef, const cos::CosStream&,
                                     const InterpreterState&) {}
  virtual void on_end_form_xobject(std::string_view, cos::CosRef, const cos::CosStream&,
                                   const InterpreterState&) {}
  virtual void on_begin_marked_content(const MarkedContentFrame&, const InterpreterState&) {}
  virtual void on_end_marked_content(const MarkedContentFrame&, const InterpreterState&) {}
  virtual void on_marked_content_point(const MarkedContentFrame&, const InterpreterState&) {}
  virtual void on_path_op(const ContentOp&, const InterpreterState&) {}
  virtual void on_shading(std::string_view, const cos::CosObject&, const InterpreterState&) {}
};

class ContentInterpreter {
public:
  [[nodiscard]] static Result<void> interpret_page(const doc::Document& doc, std::size_t page_index,
                                                   IContentSink& sink, InterpretOptions opts = {});
  [[nodiscard]] static Result<void> interpret_resolved_page(const doc::Document& doc,
                                                            const doc::ResolvedPage& page,
                                                            IContentSink& sink,
                                                            InterpretOptions opts = {});
  [[nodiscard]] static Result<void> interpret_stream(const doc::Document& doc,
                                                     std::span<const std::byte> bytes,
                                                     const cos::CosDict& resources,
                                                     IContentSink& sink,
                                                     InterpretOptions opts = {});
  /// Execute a transparency Form in a fresh graphics state. Its /Matrix
  /// and /BBox are applied by the same interpreter as an ordinary Do.
  [[nodiscard]] static Result<void> interpret_form(const doc::Document& doc,
                                                   const cos::CosObject& form,
                                                   const cos::CosDict& resources,
                                                   IContentSink& sink, InterpretOptions opts = {});
  /// Execute an annotation Form in a fresh graphics state, fitting the
  /// transformed /BBox into its page-space /Rect (ISO 32000-1 §12.5.5).
  [[nodiscard]] static Result<void> interpret_appearance(const doc::Document& doc,
                                                         const cos::CosObject& appearance,
                                                         const cos::CosDict& page_resources,
                                                         Rect rect, double opacity,
                                                         IContentSink& sink,
                                                         InterpretOptions opts = {});
};

}  // namespace vellum::content
