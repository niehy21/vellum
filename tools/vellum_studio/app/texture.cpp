#include "texture.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

#include "studio_controller.hpp"
#include "vellum/render/rasterizer.hpp"

// ImGui's backend owns the GL dispatch table. This header can include windows.h.
#include "imgui_impl_opengl3_loader.h"

namespace vellum::studio {

GlTexture::GlTexture(const render::Pixmap& pixmap) {
  GLint limit = 0;
  glGetIntegerv(GL_MAX_TEXTURE_SIZE, &limit);
  if (!pixmap.width || !pixmap.height || std::cmp_greater(pixmap.width, limit) ||
      std::cmp_greater(pixmap.height, limit) ||
      pixmap.rgba.size() != std::uint64_t{pixmap.width} * pixmap.height * 4) {
    return;
  }

  GLint binding = 0, alignment = 0, row_length = 0, buffer = 0;
  glGetIntegerv(GL_TEXTURE_BINDING_2D, &binding);
  glGetIntegerv(GL_UNPACK_ALIGNMENT, &alignment);
  glGetIntegerv(GL_UNPACK_ROW_LENGTH, &row_length);
  glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &buffer);
  glGenTextures(1, &id_);
  if (!id_) {
    return;
  }
  glBindTexture(GL_TEXTURE_2D, id_);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
  glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
  glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
  constexpr GLint rgba8 = 0x8058;  // GL_RGBA8 is omitted from ImGui's trimmed loader.
  glTexImage2D(GL_TEXTURE_2D, 0, rgba8, static_cast<GLsizei>(pixmap.width),
               static_cast<GLsizei>(pixmap.height), 0, GL_RGBA, GL_UNSIGNED_BYTE,
               pixmap.rgba.data());
  const auto error = glGetError();
  glPixelStorei(GL_UNPACK_ROW_LENGTH, row_length);
  glPixelStorei(GL_UNPACK_ALIGNMENT, alignment);
  glBindBuffer(GL_PIXEL_UNPACK_BUFFER, static_cast<GLuint>(buffer));
  glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(binding));
  if (error != 0) {
    glDeleteTextures(1, &id_);
    id_ = 0;
  }
}

GlTexture::~GlTexture() {
  if (id_) {
    glDeleteTextures(1, &id_);
  }
}

int TextureCache::overview_dpi(content::Rect sheet, int dpi, std::size_t page_count) {
  const render::RasterOptions limits;
  const double pixels = static_cast<double>(page_budget / 4 / std::max<std::size_t>(1, page_count));
  while (dpi > 1) {
    const auto width = std::ceil(sheet.width() * dpi / 72);
    const auto height = std::ceil(sheet.height() * dpi / 72);
    if (width <= limits.max_dimension && height <= limits.max_dimension && width * height <= pixels)
      break;
    dpi /= 2;
  }
  return dpi;
}

void TextureCache::begin_frame(std::uint64_t revision, std::uint64_t tab_id) {
  // Only the active tab owns uploads. No GL allocation scales with the tab count.
  if (std::exchange(tab_id_, tab_id) != tab_id) {
    pages_.clear();
    thumbnails_.clear();
    tiles_.clear();
  }
  tiles_.remove_if([revision](const Tile& tile) { return tile.revision != revision; });
  for (auto& tile : tiles_) tile.in_use = false;
  for (auto* cache : {&pages_, &thumbnails_}) {
    cache->remove_if([revision](const Entry& entry) { return entry.revision != revision; });
    for (auto& entry : *cache) {
      entry.in_use = false;
    }
  }
}

const TextureCache::Tile* TextureCache::find_tile(std::uint64_t revision, std::size_t page, int dpi,
                                                  content::Rect visible) {
  // At a page edge, dividing a whole pixel by the raster scale can round
  // just below the original coordinate. Do not re-upload it every frame.
  constexpr double epsilon = 1e-8;
  for (auto it = tiles_.begin(); it != tiles_.end(); ++it) {
    const auto& area = it->covered_pt;
    if (it->revision == revision && it->page == page && it->dpi == dpi &&
        area.x0 <= visible.x0 + epsilon && area.x1 >= visible.x1 - epsilon &&
        area.y0 <= visible.y0 + epsilon && area.y1 >= visible.y1 - epsilon) {
      it->in_use = true;
      tiles_.splice(tiles_.begin(), tiles_, it);
      return &*it;
    }
  }
  return nullptr;
}

const TextureCache::Tile* TextureCache::upload_tile(std::uint64_t revision, std::size_t page,
                                                    int dpi, content::Rect covered,
                                                    const render::Pixmap& image) {
  constexpr std::size_t budget = 128U * 1024 * 1024;
  if (image.rgba.size() > budget)
    return nullptr;
  auto bytes = image.rgba.size();
  for (const auto& tile : tiles_) bytes += tile.bytes;
  while (tiles_.size() >= 16 || bytes > budget) {
    if (tiles_.back().in_use)
      return nullptr;
    bytes -= tiles_.back().bytes;
    tiles_.pop_back();
  }
  auto& tile = tiles_.emplace_front(revision, page, dpi, covered, image);
  if (!tile.texture.id()) {
    tiles_.pop_front();
    return nullptr;
  }
  return &tile;
}

TextureCache::View TextureCache::find(std::uint64_t revision, std::size_t page, int dpi,
                                      bool thumbnail) {
  auto& cache = thumbnail ? thumbnails_ : pages_;
  if (thumbnail) {
    dpi = 0;  // Thumbnails always use the same target width.
  }
  for (auto it = cache.begin(); it != cache.end(); ++it) {
    if (it->revision == revision && it->page == page && it->dpi == dpi) {
      cache.splice(cache.begin(), cache, it);
      it->in_use = true;
      return {it->texture.id(), it->width, it->height};
    }
  }
  return {};
}

TextureCache::View TextureCache::upload(std::uint64_t revision, std::size_t page, int dpi,
                                        bool thumbnail, const render::Pixmap& pixmap) {
  auto& cache = thumbnail ? thumbnails_ : pages_;
  std::size_t bytes = 0;
  for (const auto& entry : cache) {
    bytes += entry.bytes;
  }
  const auto capacity = thumbnail ? StudioController::thumbnail_capacity : 128U;
  const std::size_t budget = thumbnail ? 64U * 1024 * 1024 : page_budget;
  if (pixmap.rgba.size() > budget) {
    return {};
  }
  // ImDrawList borrows texture IDs until the end of this frame.
  while (cache.size() >= capacity || bytes > budget - pixmap.rgba.size()) {
    if (cache.back().in_use) {
      return {};
    }
    bytes -= cache.back().bytes;
    cache.pop_back();
  }
  auto& entry = cache.emplace_front(revision, page, thumbnail ? 0 : dpi, pixmap);
  if (!entry.texture.id()) {
    cache.pop_front();
    return {};
  }
  return {entry.texture.id(), entry.width, entry.height};
}

}  // namespace vellum::studio
