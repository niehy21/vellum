#pragma once

#include <cstddef>
#include <cstdint>
#include <list>

#include "vellum/content/geometry.hpp"
#include "vellum/render/png_encoder.hpp"

namespace vellum::studio {

/// Owns a single upload in the current GL context. Destroy before shutting down ImGui's backend.
class GlTexture {
public:
  explicit GlTexture(const render::Pixmap& pixmap);
  ~GlTexture();
  GlTexture(const GlTexture&) = delete;
  GlTexture& operator=(const GlTexture&) = delete;

  [[nodiscard]] std::uint64_t id() const noexcept { return id_; }

private:
  unsigned int id_ = 0;
};

class TextureCache {
public:
  // Divide the full-page cache among simultaneously visible sheets and the
  // lookahead. Large rasters still receive a high-resolution viewport tile.
  static int overview_dpi(content::Rect sheet, int dpi, std::size_t page_count);
  /// Call after submitting the previous frame, before recording new draw commands.
  void begin_frame(std::uint64_t revision, std::uint64_t tab_id = 0);
  struct View {
    std::uint64_t id = 0;
    std::uint32_t width = 0, height = 0;
    explicit operator bool() const { return id != 0; }
  };
  // GPU and CPU caches evict independently. Keep dimensions with the upload
  // so a texture hit never needs a CPU raster, even for fractional edge UVs.
  [[nodiscard]] View find(std::uint64_t revision, std::size_t page, int dpi, bool thumbnail);
  [[nodiscard]] View upload(std::uint64_t revision, std::size_t page, int dpi, bool thumbnail,
                            const render::Pixmap& pixmap);

  // Viewport tiles are separate from full-page uploads even at the same DPI.
  struct Tile {
    Tile(std::uint64_t version, std::size_t index, int resolution, content::Rect covered,
         const render::Pixmap& image)
        : revision(version),
          page(index),
          dpi(resolution),
          covered_pt(covered),
          bytes(image.rgba.size()),
          texture(image) {}

    std::uint64_t revision;
    std::size_t page;
    int dpi;
    content::Rect covered_pt;
    std::size_t bytes;
    bool in_use = true;
    GlTexture texture;
  };
  const Tile* find_tile(std::uint64_t revision, std::size_t page, int dpi, content::Rect visible);
  const Tile* upload_tile(std::uint64_t revision, std::size_t page, int dpi, content::Rect covered,
                          const render::Pixmap& image);

private:
  static constexpr std::size_t page_budget = 256U * 1024 * 1024;
  struct Entry {
    Entry(std::uint64_t version, std::size_t index, int resolution, const render::Pixmap& pixmap)
        : revision(version),
          page(index),
          dpi(resolution),
          bytes(pixmap.rgba.size()),
          width(pixmap.width),
          height(pixmap.height),
          texture(pixmap) {}

    std::uint64_t revision;
    std::size_t page;
    int dpi;
    std::size_t bytes;
    std::uint32_t width, height;
    bool in_use = true;
    GlTexture texture;
  };
  std::list<Entry> pages_, thumbnails_;
  std::list<Tile> tiles_;
  std::uint64_t tab_id_ = 0;
};

}  // namespace vellum::studio
