#include "calculator.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <limits>
#include <numbers>
#include <string_view>
#include <utility>

#include "vellum/cos/lexer.hpp"

namespace vellum::render::detail {

enum class Calculator::Op {
  Number,
  True,
  False,
  Branch,
  Jump,
  Abs,
  Add,
  Atan,
  Ceiling,
  Cos,
  Cvi,
  Cvr,
  Div,
  Exp,
  Floor,
  Idiv,
  Ln,
  Log,
  Mod,
  Mul,
  Neg,
  Round,
  Sin,
  Sqrt,
  Sub,
  Truncate,
  And,
  Bitshift,
  Eq,
  Ge,
  Gt,
  Le,
  Lt,
  Ne,
  Not,
  Or,
  Xor,
  Copy,
  Dup,
  Exch,
  Index,
  Pop,
  Roll
};

Result<Calculator> Calculator::compile(std::span<const std::byte> source,
                                       const SecurityLimits& limits) {
  constexpr std::pair<std::string_view, Op> operators[] = {
      {"true", Op::True},
      {"false", Op::False},
      {"abs", Op::Abs},
      {"add", Op::Add},
      {"atan", Op::Atan},
      {"ceiling", Op::Ceiling},
      {"cos", Op::Cos},
      {"cvi", Op::Cvi},
      {"cvr", Op::Cvr},
      {"div", Op::Div},
      {"exp", Op::Exp},
      {"floor", Op::Floor},
      {"idiv", Op::Idiv},
      {"ln", Op::Ln},
      {"log", Op::Log},
      {"mod", Op::Mod},
      {"mul", Op::Mul},
      {"neg", Op::Neg},
      {"round", Op::Round},
      {"sin", Op::Sin},
      {"sqrt", Op::Sqrt},
      {"sub", Op::Sub},
      {"truncate", Op::Truncate},
      {"and", Op::And},
      {"bitshift", Op::Bitshift},
      {"eq", Op::Eq},
      {"ge", Op::Ge},
      {"gt", Op::Gt},
      {"le", Op::Le},
      {"lt", Op::Lt},
      {"ne", Op::Ne},
      {"not", Op::Not},
      {"or", Op::Or},
      {"xor", Op::Xor},
      {"copy", Op::Copy},
      {"dup", Op::Dup},
      {"exch", Op::Exch},
      {"index", Op::Index},
      {"pop", Op::Pop},
      {"roll", Op::Roll},
  };

  cos::Lexer lexer(ByteReader(source), {ParseMode::Strict, limits});
  auto malformed = [&] {
    return Error{ErrorCode::SyntaxError, lexer.reader().position(), "Invalid calculator program"};
  };
  auto first = lexer.next_token();
  if (!first || first.value().kind != cos::TokenKind::Keyword || first.value().text != "{") {
    return malformed();
  }

  Calculator result;
  auto& code = result.code_;
  std::vector<std::size_t> frames;
  const auto max_ops =
      std::min({limits.max_content_ops, limits.max_container_elements, std::size_t{65536}});
  for (;;) {
    auto token = lexer.next_token();
    if (!token) {
      return token.error();
    }
    const auto& t = token.value();
    if (t.kind == cos::TokenKind::Keyword && t.text == "}") {
      if (frames.empty()) {
        lexer.skip_whitespace_and_comments();
        if (!lexer.reader().at_eof()) {
          return malformed();
        }
        return result;
      }
      // Each procedure must be immediately followed by "if" or a second procedure
      // and "ifelse". Resolve all branch destinations here, including nested ones.
      const auto branch = frames.back();
      frames.pop_back();
      auto next = lexer.next_token();
      if (!next || next.value().kind != cos::TokenKind::Keyword) {
        return malformed();
      }
      const bool is_else = code[branch].op == Op::Jump;
      if (next.value().text == (is_else ? "ifelse" : "if")) {
        code[branch].target = code.size();
        continue;
      }
      if (is_else || next.value().text != "{") {
        return malformed();
      }
      code[branch].target = code.size() + 1;
    }
    if (code.size() >= max_ops) {
      return Error{ErrorCode::ContainerLimitExceeded, t.offset, "Calculator too large"};
    }
    if (t.kind == cos::TokenKind::Real) {
      code.push_back({Op::Number, t.real_value});
    } else if (t.kind == cos::TokenKind::Integer) {
      code.push_back({Op::Number, static_cast<double>(t.int_value)});
    } else if (t.kind != cos::TokenKind::Keyword) {
      return malformed();
    } else if (t.text == "{" || t.text == "}") {
      if (frames.size() >= limits.max_nesting_depth) {
        return Error{ErrorCode::NestingDepthExceeded, t.offset, "Calculator nesting too deep"};
      }
      frames.push_back(code.size());
      code.push_back({t.text == "{" ? Op::Branch : Op::Jump});
    } else {
      const auto it =
          std::ranges::find_if(operators, [&](const auto& op) { return op.first == t.text; });
      if (it == std::end(operators)) {
        return malformed();
      }
      code.push_back({it->second});
    }
  }
}

namespace {
struct Value {
  double n = 0;
  bool boolean = false;
  static Value logical(bool condition) { return {condition ? 1.0 : 0.0, true}; }
  bool integer() const {
    return !boolean && n >= std::numeric_limits<std::int32_t>::min() &&
           n <= std::numeric_limits<std::int32_t>::max() && n == std::trunc(n);
  }
  std::int32_t i() const { return static_cast<std::int32_t>(n); }
};
}  // namespace

Result<void> Calculator::evaluate(std::span<const double> inputs, std::span<double> outputs) const {
  constexpr double rad = std::numbers::pi / 180;
  std::array<Value, 100> stack;
  std::size_t size = 0;
  auto overflow = [] {
    return Error{ErrorCode::ContainerLimitExceeded, 0, "Calculator stack limit exceeded"};
  };
  auto invalid = [] {
    return Error{ErrorCode::SyntaxError, 0, "Invalid calculator operands or result"};
  };
  if (inputs.size() > stack.size()) {
    return overflow();
  }
  for (const auto value : inputs) {
    stack[size++] = {value};
  }

  for (std::size_t pc = 0; pc < code_.size();) {
    const auto& instruction = code_[pc++];
    const auto op = instruction.op;
    if (op == Op::Jump) {
      pc = instruction.target;
      continue;
    }
    if (op == Op::Number || op == Op::True || op == Op::False) {
      if (size == stack.size()) {
        return overflow();
      }
      stack[size++] = op == Op::Number ? Value{instruction.number} : Value::logical(op == Op::True);
      continue;
    }
    if (!size) {
      return invalid();
    }
    auto& top = stack[size - 1];
    const Value b = top;
    switch (op) {
      case Op::Pop:
        --size;
        continue;
      case Op::Branch:
        if (!b.boolean) {
          return invalid();
        }
        if (b.n == 0) {
          pc = instruction.target;
        }
        --size;
        continue;
      case Op::Dup:
        if (size == stack.size()) {
          return overflow();
        }
        stack[size++] = b;
        continue;
      case Op::Index:
      case Op::Copy: {
        if (!b.integer() || b.i() < 0) {
          return invalid();
        }
        const auto count = static_cast<std::size_t>(b.i());
        --size;
        if (op == Op::Index) {
          if (count >= size) {
            return invalid();
          }
          top = stack[size - count - 1];
          ++size;
        } else {
          if (count > size) {
            return invalid();
          }
          if (count > stack.size() - size) {
            return overflow();
          }
          std::copy_n(stack.data() + size - count, count, stack.data() + size);
          size += count;
        }
        continue;
      }
      case Op::Not:
        if (b.boolean) {
          top = Value::logical(b.n == 0);
        } else if (b.integer()) {
          top.n = ~b.i();
        } else {
          return invalid();
        }
        continue;
      default:
        break;
    }

    if (b.boolean && op != Op::Eq && op != Op::Ne && op != Op::Exch && op != Op::And &&
        op != Op::Or && op != Op::Xor) {
      return invalid();
    }
    switch (op) {
      case Op::Abs:
        top.n = std::abs(b.n);
        break;
      case Op::Ceiling:
        top.n = std::ceil(b.n);
        break;
      case Op::Cos:
        top.n = std::cos(b.n * rad);
        break;
      case Op::Cvi:
        top.n = std::trunc(b.n);
        if (!top.integer()) {
          return invalid();
        }
        break;
      case Op::Cvr:
        break;
      case Op::Floor:
        top.n = std::floor(b.n);
        break;
      case Op::Ln:
        top.n = std::log(b.n);
        break;
      case Op::Log:
        top.n = std::log10(b.n);
        break;
      case Op::Neg:
        top.n = -b.n;
        break;
      case Op::Round:
        top.n = std::floor(b.n + 0.5);
        break;
      case Op::Sin:
        top.n = std::sin(b.n * rad);
        break;
      case Op::Sqrt:
        top.n = std::sqrt(b.n);
        break;
      case Op::Truncate:
        top.n = std::trunc(b.n);
        break;
      default: {
        if (size < 2) {
          return invalid();
        }
        auto& a = stack[size - 2];
        if (op == Op::Exch) {
          std::swap(a, top);
          continue;
        }
        --size;
        if (op == Op::Eq || op == Op::Ne) {
          const bool equal = a.boolean == b.boolean && a.n == b.n;
          a = Value::logical(op == Op::Eq ? equal : !equal);
          continue;
        }
        if (op == Op::And || op == Op::Or || op == Op::Xor) {
          if (!(a.boolean && b.boolean) && !(a.integer() && b.integer())) {
            return invalid();
          }
          a.n = op == Op::And ? a.i() & b.i() : op == Op::Or ? a.i() | b.i() : a.i() ^ b.i();
          continue;
        }
        if (a.boolean) {
          return invalid();
        }
        switch (op) {
          case Op::Roll: {
            if (!a.integer() || !b.integer() || a.i() < 0) {
              return invalid();
            }
            const auto count = static_cast<std::size_t>(a.i());
            --size;
            if (count > size) {
              return invalid();
            }
            if (count) {
              const auto shift = static_cast<std::size_t>((b.i() % a.i() + a.i()) % a.i());
              auto* end = stack.data() + size;
              std::rotate(end - count, end - shift, end);
            }
            continue;
          }
          case Op::Add:
            a.n += b.n;
            break;
          case Op::Atan:
            if (a.n == 0 && b.n == 0) {
              return invalid();
            }
            a.n = std::atan2(a.n, b.n) / rad;
            if (a.n < 0) {
              a.n += 360;
            }
            break;
          case Op::Div:
            if (b.n == 0) {
              return invalid();
            }
            a.n /= b.n;
            break;
          case Op::Exp:
            a.n = std::pow(a.n, b.n);
            break;
          case Op::Idiv:
          case Op::Mod:
            if (!a.integer() || !b.integer() || b.n == 0) {
              return invalid();
            }
            a.n = op == Op::Mod ? std::fmod(a.n, b.n) : std::trunc(a.n / b.n);
            if (!a.integer()) {
              return invalid();
            }
            break;
          case Op::Mul:
            a.n *= b.n;
            break;
          case Op::Sub:
            a.n -= b.n;
            break;
          case Op::Bitshift: {
            if (!a.integer() || !b.integer()) {
              return invalid();
            }
            const auto x = static_cast<std::uint32_t>(a.i());
            const int n = b.i();
            const auto bits = n <= -32 || n >= 32 ? 0U : n < 0 ? x >> -n : x << n;
            a.n = std::bit_cast<std::int32_t>(bits);
            break;
          }
          case Op::Ge:
            a = Value::logical(a.n >= b.n);
            break;
          case Op::Gt:
            a = Value::logical(a.n > b.n);
            break;
          case Op::Le:
            a = Value::logical(a.n <= b.n);
            break;
          case Op::Lt:
            a = Value::logical(a.n < b.n);
            break;
          default:
            return invalid();
        }
      }
    }
    if (!std::isfinite(stack[size - 1].n)) {
      return invalid();
    }
  }
  if (size != outputs.size()) {
    return invalid();
  }
  for (std::size_t i = 0; i < size; ++i) {
    if (stack[i].boolean) {
      return invalid();
    }
    outputs[i] = stack[i].n;
  }
  return {};
}

}  // namespace vellum::render::detail
