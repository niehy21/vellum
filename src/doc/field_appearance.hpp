#pragma once

#include <array>
#include <map>
#include <span>

#include "vellum/doc/acroform.hpp"
#include "vellum/doc/font_embed.hpp"
#include "vellum/doc/pages.hpp"

namespace vellum::doc::detail {

// Shared by FreeText annotations and AcroForm widgets.
struct AppearanceStyle {
  std::string font = "Helv";
  double size = 0;  // PDF auto-size.
  std::string color = "0 g";
  std::optional<std::array<double, 3>> rgb{};
  std::int64_t alignment = 0;
  bool text_box = false;
  std::span<const EmbeddedFont> faces{};
  bool fit_label = false;
};

/// Reuse an appearance resource, including its embedded subset and /ToUnicode.
[[nodiscard]] Result<EmbeddedFont> read_appearance_font(const Document& doc,
                                                        const cos::CosObject& resource,
                                                        std::string_view name);
[[nodiscard]] std::optional<std::array<double, 3>> appearance_rgb(
    std::span<const double> components);
[[nodiscard]] Result<AppearanceStyle> read_appearance_style(const Document& doc,
                                                            const cos::CosDict& attrs,
                                                            const cos::CosDict& widget);
[[nodiscard]] Result<void> draw_annotation_text(const Document& doc, const AppearanceStyle& style,
                                                std::string_view value, double w, double h,
                                                cos::CosDict& resources, std::string& operators);
[[nodiscard]] Result<cos::CosObject> form_stream(const Document& doc, double w, double h,
                                                 cos::CosDict resources,
                                                 std::string_view operators);

[[nodiscard]] Result<PageBox> appearance_box(const Document& doc, const cos::CosDict& dict,
                                             std::string_view key);

// Widgets of one field share a display value and /DR. Reuse the subset for
// each /DA font until the end of this edit, never across documents or values.
using WidgetFonts = std::map<std::string, std::vector<EmbeddedFont>>;

/// Return a Form reference, button state dictionary, or null to defer to a
/// viewer when neither the original Type0 nor any installed face is usable.
[[nodiscard]] Result<cos::CosObject> make_appearance(Document& doc, const FormFieldInfo& field,
                                                     const cos::CosDict& attributes,
                                                     const cos::CosDict& widget,
                                                     std::string_view display,
                                                     std::string_view on_state, WidgetFonts& fonts);

}  // namespace vellum::doc::detail
