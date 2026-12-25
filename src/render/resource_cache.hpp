#pragma once

#include <list>
#include <map>
#include <optional>
#include <utility>

#include "icc_profile.hpp"
#include "vellum/render/display_list.hpp"

namespace vellum::render::detail {

class ResourceStore {
public:
  using FormBytes = content::IContentSink::FormBytes;
  ResourceStore(const doc::Document& document, std::size_t budget);

  Result<PdfColorSpace> color(const cos::CosObject& object, const cos::CosDict* resources);
  static Result<void> charge_color(const PdfColorSpace& space, std::size_t& bytes_left);
  Result<DrawImage> image(cos::CosRef ref, const cos::CosStream& stream,
                          const cos::CosDict* resources, RgbaColor fill);
  Result<FormBytes> form(cos::CosRef ref, const cos::CosStream& stream);
  Result<IccProfile> icc(cos::CosRef ref, const cos::CosStream& stream, std::size_t channels);

  const doc::Document& doc;
  content::FontCache fonts;
  ResourceCache::Stats stats;
  // An indirect space can itself name a local resource. Track those lookups
  // during resolution so neither it nor its pixels escape that resource scope.
  std::size_t name_lookups = 0;
  std::map<std::pair<cos::CosRef, std::size_t>, PdfColorSpace> colors;

private:
  struct Entry {
    cos::CosRef ref;
    std::size_t size;
    std::variant<DrawImage, FormBytes, IccProfile> value;
    // A local name can be reused only with the same /ColorSpace dictionary.
    std::optional<cos::CosObject> scope{};
  };
  std::list<Entry> lru_;
  std::size_t budget_;
  template <typename T>
  T* find(cos::CosRef ref, const cos::CosObject* scope = nullptr);
  bool reserve(std::size_t size);
};

}  // namespace vellum::render::detail
