#pragma once

#include <cstddef>
#include <span>
#include <vector>

#include "vellum/core/result.hpp"

namespace vellum::render::detail {

/// ISO 32000-2 7.10.5. Only forward control flow is representable.
class Calculator {
public:
  [[nodiscard]] static Result<Calculator> compile(std::span<const std::byte> source,
                                                  const SecurityLimits& limits);
  [[nodiscard]] Result<void> evaluate(std::span<const double> inputs,
                                      std::span<double> outputs) const;
  [[nodiscard]] std::size_t size() const noexcept { return code_.size(); }

private:
  enum class Op;
  struct Instruction {
    Op op;
    double number = 0;
    std::size_t target = 0;
  };
  std::vector<Instruction> code_;
};

}  // namespace vellum::render::detail
