#pragma once

#include <atomic>
#include <map>
#include <span>
#include <string_view>

#include "raster_window.hpp"

namespace vellum::render::detail {

Result<RgbaColor> shading_color(const ShadingColor& color, std::span<const double> inputs);

Result<std::vector<double>> shading_array(const doc::Document& doc, const cos::CosDict& dict,
                                          std::string_view key, std::size_t count);
Result<MeshShading> read_mesh(const doc::Document& doc, const cos::CosStream& stream, int type,
                              ShadingColor color, Matrix3x2 transform, std::size_t triangles,
                              std::size_t bytes);
std::size_t mesh_bytes(const MeshGeometry& mesh);
Result<void> reserve_samples(std::atomic_size_t& remaining, std::size_t count);

// Refinement runs once, before any worker reads the display list.
class MeshCache {
public:
  Result<void> prepare(const DrawShading& cmd, const MeshShading& mesh, double scale,
                       const SecurityLimits& limits, std::size_t& bytes_left,
                       std::size_t& triangles_left);
  Result<std::vector<RgbaColor>> sample(const DrawShading& cmd, const MeshShading& mesh,
                                        double scale, Window window,
                                        std::atomic_size_t& remaining) const;

private:
  std::map<const DrawShading*, MeshGeometry> refined_;
};

}  // namespace vellum::render::detail
