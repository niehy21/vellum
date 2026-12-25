#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace vellum::crypto::detail {

using Word = std::uint32_t;
using Wide = std::uint64_t;

// All products fit in a double limb: (B-1)^2 + (B-1) + (B-1) == B^2-1.
inline Word accumulate(Word* sum, const Word* a, Word b, std::size_t count) {
  Wide carry = 0;
  for (std::size_t j = 0; j < count; ++j) {
    const Wide z = static_cast<Wide>(a[j]) * b + sum[j] + carry;
    sum[j] = static_cast<Word>(z);
    carry = z >> 32;
  }
  return static_cast<Word>(carry);
}

inline Word subtract(Word* out, const Word* a, const Word* b, std::size_t count) {
  Wide borrow = 0;
  for (std::size_t i = 0; i < count; ++i) {
    const Wide diff = static_cast<Wide>(a[i]) - b[i] - borrow;
    out[i] = static_cast<Word>(diff);
    borrow = diff >> 63;
  }
  return static_cast<Word>(borrow);
}

inline void select_words(Word* out, const Word* a, const Word* b, Word bit, std::size_t count) {
  // Keep the mask opaque to optimizers that otherwise recognize a boolean
  // selection and can turn it back into a conditional load or branch.
  const volatile Word opaque = 0U - bit;
  const Word mask = opaque;
  for (std::size_t i = 0; i < count; ++i) {
    out[i] = (a[i] & mask) | (b[i] & ~mask);
  }
}

// Coarsely integrated operand scanning. At each step m cancels the low
// limb of t + a*b[i], so dividing by B is just a shift. The extra limb
// retains the carry when n is close to R = B^count.
inline void montgomery(Word* out, const Word* a, const Word* b, const Word* n, Word neg_inv,
                       std::size_t count, Word* t) {
  std::fill_n(t, count + 1, Word{});
  for (std::size_t i = 0; i < count; ++i) {
    const Wide high = static_cast<Wide>(t[count]) + accumulate(t, a, b[i], count);
    const Word m = t[0] * neg_inv;
    Wide carry = (static_cast<Wide>(n[0]) * m + t[0]) >> 32;
    for (std::size_t j = 1; j < count; ++j) {
      const Wide z = static_cast<Wide>(n[j]) * m + t[j] + carry;
      t[j - 1] = static_cast<Word>(z);
      carry = z >> 32;
    }
    t[count - 1] = static_cast<Word>(high + carry);
    t[count] = static_cast<Word>((high + carry) >> 32);
  }
  // t < 2*n. Restore t if the final subtraction borrowed past the high limb.
  const Word borrow = subtract(out, t, n, count);
  select_words(out, t, out, borrow & (1U ^ t[count]), count);
}

}  // namespace vellum::crypto::detail
