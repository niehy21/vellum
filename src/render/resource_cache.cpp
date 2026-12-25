#include "resource_cache.hpp"

#include <algorithm>
#include <utility>

#include "image.hpp"
#include "vellum/doc/document.hpp"

namespace vellum::render {

ResourceCache::ResourceCache(std::size_t decoded_budget) : budget_(decoded_budget) {}
ResourceCache::ResourceCache(const doc::Document& doc, std::size_t decoded_budget)
    : ResourceCache(decoded_budget) {
  bind(doc);
}
ResourceCache::~ResourceCache() = default;

void ResourceCache::clear() {
  store_.reset();
}

ResourceCache::Stats ResourceCache::stats() const {
  return store_ ? store_->stats : Stats{};
}

content::FontCache& ResourceCache::font_cache(const doc::Document& doc) {
  return bind(doc).fonts;
}

detail::ResourceStore& ResourceCache::bind(const doc::Document& doc) {
  if (!store_ || &store_->doc != &doc) {
    store_ = std::make_unique<detail::ResourceStore>(doc, budget_);
  }
  return *store_;
}

namespace detail {

ResourceStore::ResourceStore(const doc::Document& document, std::size_t budget)
    : doc(document), fonts(doc), budget_(std::min(budget, doc.limits().max_decompressed_bytes)) {}

template <typename T>
T* ResourceStore::find(cos::CosRef ref, const cos::CosObject* scope) {
  const auto it = std::ranges::find_if(lru_, [&](const Entry& entry) {
    return entry.ref == ref && std::holds_alternative<T>(entry.value) &&
           (!entry.scope || (scope && entry.scope->storage() == scope->storage()));
  });
  if (it == lru_.end()) {
    return nullptr;
  }
  lru_.splice(lru_.begin(), lru_, it);
  return &std::get<T>(lru_.front().value);
}

bool ResourceStore::reserve(std::size_t size) {
  if (!budget_ || size > budget_) {
    return false;
  }
  while (lru_.size() >= 256 || stats.decoded_bytes > budget_ - size) {
    stats.decoded_bytes -= lru_.back().size;
    lru_.pop_back();
  }
  return true;
}

Result<ResourceStore::FormBytes> ResourceStore::form(cos::CosRef ref,
                                                     const cos::CosStream& stream) {
  if (ref.obj_num) {
    if (auto* entry = find<FormBytes>(ref)) {
      ++stats.form_hits;
      return *entry;
    }
  }
  auto decoded = doc.decode_stream(stream);
  if (!decoded) {
    return decoded.error();
  }
  auto bytes = std::make_shared<const std::vector<std::byte>>(std::move(decoded).value());
  if (ref.obj_num && reserve(bytes->capacity())) {
    lru_.push_front({ref, bytes->capacity(), bytes});
    stats.decoded_bytes += bytes->capacity();
  }
  return bytes;
}

Result<IccProfile> ResourceStore::icc(cos::CosRef ref, const cos::CosStream& stream,
                                      std::size_t channels) {
  if (ref.obj_num) {
    if (auto* entry = find<IccProfile>(ref)) {
      ++stats.icc_hits;
      return *entry;
    }
  }
  auto transform = IccProfile::parse(doc, stream, channels);
  if (transform && ref.obj_num && reserve(transform.value().bytes())) {
    const auto size = transform.value().bytes();
    lru_.push_front({ref, size, transform.value()});
    stats.decoded_bytes += size;
  }
  return transform;
}

Result<DrawImage> ResourceStore::image(cos::CosRef ref, const cos::CosStream& stream,
                                       const cos::CosDict* resources, RgbaColor fill) {
  // A stencil's pixels depend on the current fill. Cache only the intrinsic
  // pixels and sampling policy, before placement, pattern tint and opacity.
  const auto* mask = stream.dict.get("ImageMask");
  const bool reusable = ref.obj_num && budget_ && (!mask || mask->as_bool() == false);
  const auto* scope = resources ? resources->get("ColorSpace") : nullptr;
  if (reusable) {
    if (auto* entry = find<DrawImage>(ref, scope)) {
      ++stats.image_hits;
      return *entry;
    }
  }
  const auto before = name_lookups;
  auto result = decode_image(*this, stream, resources, fill);
  const bool local = before != name_lookups;
  if (result && reusable && (!local || (scope && (scope->is_ref() || scope->is_dict())))) {
    const auto size = result.value().image.rgba.size();
    if (reserve(size)) {
      lru_.push_front({ref, size, result.value(), local ? std::optional(*scope) : std::nullopt});
      stats.decoded_bytes += size;
    }
  }
  return result;
}

}  // namespace detail
}  // namespace vellum::render
