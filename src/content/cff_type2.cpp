#include <algorithm>
#include <cmath>

#include "cff_internal.hpp"

namespace vellum::content::cff {
namespace {

// Adobe Technical Note #5177, Appendix B. Subroutines share the operand
// stack, path and hints. A seac component starts fresh but consumes the
// same instruction and output budgets as the parent.
struct Run {
  const Font& font;
  VectorOutline outline;
  std::size_t remaining;
  Type2Sink* sink;
  ErrorCode error = ErrorCode::SyntaxError;
};

class Type2 {
public:
  Type2(Run& run, std::uint16_t gid, Point origin = {}, bool component = false)
      : run_(run),
        glyph_(run.font.glyphs[gid]),
        local_(run.font.dictionaries[run.font.selectors[gid]].subrs),
        current_(origin),
        component_(component) {}

  bool draw() { return execute(glyph_, 0) && finished_; }

private:
  bool fail(ErrorCode code) {
    run_.error = code;
    return false;
  }

  bool push(double value) {
    if (count_ == stack_.size()) {
      return fail(ErrorCode::ContainerLimitExceeded);
    }
    // Reject infinities, NaNs and runaway arithmetic before any integer
    // conversion or path construction.
    if (!(value >= -2147483648.0 && value <= 2147483647.0)) {
      return false;
    }
    stack_[count_++] = value;
    return true;
  }

  bool pop_int(int& result) {
    if (!count_ || std::trunc(stack_[count_ - 1]) != stack_[count_ - 1]) {
      return false;
    }
    result = static_cast<int>(stack_[--count_]);
    return true;
  }

  bool arithmetic(unsigned op) {
    if (op == 0) {  // Obsolete dotsection.
      return true;
    }
    if (op == 23) {
      random_ = random_ * 1664525U + 1013904223U;
      return push((static_cast<double>(random_) + 1.0) / 4294967296.0);
    }
    if (!count_) {
      return false;
    }
    const auto top = stack_[count_ - 1];
    switch (op) {
      case 5:
        stack_[count_ - 1] = top == 0;
        return true;
      case 9:
        --count_;
        return push(std::abs(top));
      case 14:
        --count_;
        return push(-top);
      case 18:
        --count_;
        return true;
      case 20:
      case 21: {
        int slot = 0;
        if (!pop_int(slot) || slot < 0 || slot >= 32)
          return false;
        auto& value = transient_[static_cast<std::size_t>(slot)];
        if (op == 21)
          return push(value);
        if (!count_)
          return false;
        value = stack_[--count_];
        return true;
      }
      case 22: {  // s1 s2 v1 v2 ifelse
        if (count_ < 4)
          return false;
        count_ -= 4;
        return push(stack_[count_ + 2] <= top ? stack_[count_] : stack_[count_ + 1]);
      }
      case 26:
        --count_;
        return top >= 0 && push(std::sqrt(top));
      case 27:
        return push(top);
      case 28:
        if (count_ < 2)
          return false;
        std::swap(stack_[count_ - 1], stack_[count_ - 2]);
        return true;
      case 29: {
        int index = 0;
        if (!pop_int(index))
          return false;
        const auto i = static_cast<std::size_t>(std::max(index, 0));
        return i < count_ && push(stack_[count_ - 1 - i]);
      }
      case 30: {
        int shift = 0;
        int n = 0;
        if (!pop_int(shift) || !pop_int(n) || n <= 0 || n > static_cast<int>(count_)) {
          return false;
        }
        shift = (shift % n + n) % n;
        auto* end = stack_.data() + count_;
        std::rotate(end - n, end - shift, end);
        return true;
      }
    }
    if (count_ < 2)
      return false;
    count_ -= 2;
    const auto lhs = stack_[count_];
    switch (op) {
      case 3:
        return push(lhs != 0 && top != 0);
      case 4:
        return push(lhs != 0 || top != 0);
      case 10:
        return push(lhs + top);
      case 11:
        return push(lhs - top);
      case 12:
        return top != 0 && push(lhs / top);
      case 15:
        return push(lhs == top);
      case 24:
        return push(lhs * top);
      default:
        return false;
    }
  }

  Point advance(double dx, double dy) {
    current_.x += dx;
    current_.y += dy;
    return current_;
  }

  void close() {
    if (open_) {
      run_.outline.close();
      open_ = false;
    }
  }

  void cubic(double dx1, double dy1, double dx2, double dy2, double dx3, double dy3) {
    const auto c1 = advance(dx1, dy1);
    const auto c2 = advance(dx2, dy2);
    run_.outline.cubic_to(c1, c2, advance(dx3, dy3));
  }

  bool flex(unsigned op) {
    if (!open_)
      return false;
    auto& a = stack_;
    switch (op) {
      case 34:  // hflex
        if (count_ != 7)
          return false;
        cubic(a[0], 0, a[1], a[2], a[3], 0);
        cubic(a[4], 0, a[5], -a[2], a[6], 0);
        break;
      case 35:  // flex, unhinted: always keep both cubics
        if (count_ != 13)
          return false;
        cubic(a[0], a[1], a[2], a[3], a[4], a[5]);
        cubic(a[6], a[7], a[8], a[9], a[10], a[11]);
        break;
      case 36:  // hflex1
        if (count_ != 9)
          return false;
        cubic(a[0], a[1], a[2], a[3], a[4], 0);
        cubic(a[5], 0, a[6], a[7], a[8], -(a[1] + a[3] + a[7]));
        break;
      case 37: {  // flex1
        if (count_ != 11)
          return false;
        const double dx = a[0] + a[2] + a[4] + a[6] + a[8];
        const double dy = a[1] + a[3] + a[5] + a[7] + a[9];
        const bool horizontal = std::abs(dx) > std::abs(dy);
        cubic(a[0], a[1], a[2], a[3], a[4], a[5]);
        cubic(a[6], a[7], a[8], a[9], horizontal ? a[10] : -dx, horizontal ? -dy : a[10]);
        break;
      }
      default:
        return false;
    }
    emit(0x0c00U + op, {stack_.data(), count_});
    count_ = 0;
    return true;
  }

  using Args = std::span<const double>;

  void emit(unsigned op, Args args, Bytes mask = {}) {
    if (run_.sink && !component_)
      run_.sink->emit(op, args, mask);
  }

  bool path(unsigned op, Args a) {
    if (op == 4 || op == 21 || op == 22) {
      if (a.size() != (op == 21 ? 2U : 1U))
        return false;
      close();
      run_.outline.move_to(advance(op == 4 ? 0 : a[0], op == 22 ? 0 : a.back()));
      open_ = true;
      return true;
    }
    if (!open_ || a.empty())
      return false;
    switch (op) {
      case 6:  // hlineto and vlineto alternate directions
      case 7: {
        bool horizontal = op == 6;
        for (double value : a) {
          run_.outline.line_to(horizontal ? advance(value, 0) : advance(0, value));
          horizontal = !horizontal;
        }
        return true;
      }
      case 5:     // rlineto
      case 25: {  // rlinecurve
        const std::size_t tail = op == 25 ? 6 : 0;
        if (a.size() < 2 + tail || a.size() % 2 != 0)
          return false;
        while (a.size() > tail) {
          run_.outline.line_to(advance(a[0], a[1]));
          a = a.subspan(2);
        }
        if (tail)
          cubic(a[0], a[1], a[2], a[3], a[4], a[5]);
        return true;
      }
      case 8:     // rrcurveto
      case 24: {  // rcurveline
        const std::size_t tail = op == 24 ? 2 : 0;
        if (a.size() < 6 + tail || a.size() % 6 != tail)
          return false;
        while (a.size() > tail) {
          cubic(a[0], a[1], a[2], a[3], a[4], a[5]);
          a = a.subspan(6);
        }
        if (tail)
          run_.outline.line_to(advance(a[0], a[1]));
        return true;
      }
      case 26:    // vvcurveto
      case 27: {  // hhcurveto
        if (a.size() < 4 || a.size() % 4 > 1)
          return false;
        double first = 0;
        if (a.size() % 4) {
          first = a[0];
          a = a.subspan(1);
        }
        while (!a.empty()) {
          if (op == 26) {
            cubic(first, a[0], a[1], a[2], 0, a[3]);
          } else {
            cubic(a[0], first, a[1], a[2], a[3], 0);
          }
          first = 0;
          a = a.subspan(4);
        }
        return true;
      }
      case 30:    // vhcurveto
      case 31: {  // hvcurveto
        if (a.size() < 4 || a.size() % 4 > 1)
          return false;
        bool horizontal = op == 31;
        while (a.size() >= 4) {
          const double extra = a.size() == 5 ? a[4] : 0;
          if (horizontal) {
            cubic(a[0], 0, a[1], a[2], extra, a[3]);
          } else {
            cubic(0, a[0], a[1], a[2], a[3], extra);
          }
          horizontal = !horizontal;
          a = a.subspan(4);
        }
        return true;
      }
      default:
        return false;
    }
  }

  bool part(double code, Point origin) {
    if (!run_.font.limits.max_nesting_depth)
      return fail(ErrorCode::NestingDepthExceeded);
    if (code < 0 || code > 255 || std::trunc(code) != code)
      return false;
    auto name = standard_glyph_name(static_cast<std::uint8_t>(code));
    auto gid = run_.font.name_to_gid(name);
    return gid && *gid && Type2(run_, *gid, origin, true).draw();
  }

  bool consume(unsigned op, ByteReader& in) {
    Args a(stack_.data(), count_);
    count_ = 0;
    // The width may only precede the first stack-clearing operator.
    if (!width_seen_) {
      if (a.size() % 2 != ((op == 4 || op == 22) ? 1U : 0U) && !a.empty()) {
        a = a.subspan(1);
      }
      width_seen_ = true;
    }
    switch (op) {
      case 1:
      case 3:
      case 18:
      case 23:
      case 19:
      case 20: {
        const bool mask = op == 19 || op == 20;
        if ((!mask && a.empty()) || a.size() % 2 != 0)
          return false;
        stems_ += a.size() / 2;
        if (stems_ > 96)
          return false;
        auto bits = in.read_slice(mask ? (stems_ + 7) / 8 : 0);
        if (!bits)
          return false;
        emit(op, a, *bits);
        return true;
      }
      case 14:
        close();
        finished_ = true;
        emit(op, a);
        return a.empty() ||
               (!component_ && a.size() == 4 && part(a[2], {}) && part(a[3], {a[0], a[1]}));
      default:
        if (!path(op, a))
          return false;
        emit(op, a);
        return true;
    }
  }

  bool call(const Index& subrs, std::size_t depth) {
    if (depth >= active_.size() || depth >= run_.font.limits.max_nesting_depth) {
      return fail(ErrorCode::NestingDepthExceeded);
    }
    int operand = 0;
    if (!pop_int(operand))
      return false;
    const std::int64_t bias = subrs.size() < 1240 ? 107 : subrs.size() < 33900 ? 1131 : 32768;
    const auto index = operand + bias;
    if (index < 0 || static_cast<std::size_t>(index) >= subrs.size())
      return false;
    const auto* subr = &subrs[static_cast<std::size_t>(index)];
    for (std::size_t i = 0; i < depth; ++i) {
      if (active_[i] == subr)
        return fail(ErrorCode::CycleDetected);
    }
    active_[depth] = subr;
    return execute(*subr, depth + 1);
  }

  bool execute(Bytes code, std::size_t depth) {
    if (code.size() > 65535)
      return fail(ErrorCode::StringLimitExceeded);
    ByteReader in(code);
    while (auto op = in.read_byte()) {
      if (!run_.remaining)
        return fail(ErrorCode::ContainerLimitExceeded);
      --run_.remaining;
      if (*op >= 32 || *op == 28) {
        auto value = number(in, *op, false);
        if (!value || !push(*value))
          return false;
      } else if (*op == 10 || *op == 29) {
        if (!call(*op == 10 ? local_ : run_.font.globals, depth))
          return false;
      } else if (*op == 11) {
        return depth != 0;
      } else if (*op == 12) {
        auto escaped = in.read_byte();
        if (!escaped || !(*escaped >= 34 ? flex(*escaped) : arithmetic(*escaped))) {
          return false;
        }
      } else if (!consume(*op, in)) {
        return false;
      }
      if (run_.outline.ops.size() > run_.font.limits.max_container_elements) {
        return fail(ErrorCode::ContainerLimitExceeded);
      }
      if (finished_)
        return true;  // endchar inside a subroutine ends its callers too.
    }
    return false;
  }

  Run& run_;
  Bytes glyph_;
  const Index& local_;
  Point current_;
  bool component_;
  bool width_seen_ = false;
  bool open_ = false;
  bool finished_ = false;
  std::size_t stems_ = 0;
  std::size_t count_ = 0;
  std::array<double, 48> stack_{};
  std::array<double, 32> transient_{};
  std::array<const Bytes*, 10> active_{};
  std::uint32_t random_ = 1;  // Repeatable outlines across raster tiles and SVG.
};

}  // namespace

Result<VectorOutline> Font::glyph_outline(std::uint32_t gid) const {
  auto budget = limits.max_content_ops;
  return interpret(gid, budget, nullptr);
}

Result<VectorOutline> Font::interpret(std::uint32_t gid, std::size_t& budget,
                                      Type2Sink* sink) const {
  if (gid >= glyphs.size()) {
    return Error{ErrorCode::NotFound, gid, "Unknown CFF glyph"};
  }
  const auto available = std::min<std::size_t>(budget, 65536);
  Run run{*this, {}, available, sink};
  if (!Type2(run, static_cast<std::uint16_t>(gid)).draw()) {
    return Error{run.error, gid, "Invalid or over-budget Type 2 CharString"};
  }
  budget -= available - run.remaining;
  return std::move(run.outline);
}

}  // namespace vellum::content::cff
