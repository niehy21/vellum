#pragma once

#include <memory>
#include <span>

#include "jbig2_bitmap.hpp"

namespace vellum::codec::jbig2 {

using Symbols = std::vector<std::shared_ptr<const Bitmap>>;

struct Dictionary {
  Symbols exported;
  Contexts generic_stats, refinement_stats;
  bool retained = false;
};

struct References {
  std::vector<const Dictionary*> dictionaries;
  std::vector<const Huffman*> tables;
};

Dictionary decode_dictionary(Reader& in, Budget& budget, const References& refs);
Bitmap decode_text(Reader& in, Budget& budget, const References& refs, Coordinate w, Coordinate h);

}  // namespace vellum::codec::jbig2
