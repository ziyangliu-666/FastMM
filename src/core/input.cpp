#include "fastmm/core/input.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cctype>
#include <optional>
#include <string>

namespace fastmm {

namespace {

constexpr std::size_t kMaxFields = 64;

std::string_view trim(std::string_view s) noexcept {
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front())) != 0) s.remove_prefix(1);
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())) != 0) s.remove_suffix(1);
  return s;
}

bool plain(std::string_view s) noexcept {
  if (s.empty() || s.size() > 32) return false;
  return std::all_of(s.begin(), s.end(), [](char c) {
    return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_';
  });
}

std::optional<InputFieldType> field_type(std::string_view s) noexcept {
  for (const InputFieldType t : {InputFieldType::kPx,
                                 InputFieldType::kQty,
                                 InputFieldType::kRatio,
                                 InputFieldType::kNotional,
                                 InputFieldType::kI64,
                                 InputFieldType::kU64,
                                 InputFieldType::kF64,
                                 InputFieldType::kDur,
                                 InputFieldType::kI32,
                                 InputFieldType::kU32,
                                 InputFieldType::kBool}) {
    if (to_string(t) == s) return t;
  }
  return std::nullopt;
}

}  // namespace

std::string InputSchema::to_text() const {
  std::string out;
  for (const InputField& f : fields) {
    if (!out.empty()) out += ", ";
    out += f.name;
    out += ':';
    out += to_string(f.type);
  }
  return out;
}

Result<InputSchema, std::string> parse_input_schema(std::string_view text) {
  InputSchema s;
  s.text = std::string(text);
  std::size_t offset = 0;
  std::size_t align = 1;
  std::string_view rest = text;
  while (!trim(rest).empty()) {
    const std::size_t comma = rest.find(',');
    const std::string_view item = trim(rest.substr(0, comma));
    rest = comma == std::string_view::npos ? std::string_view{} : rest.substr(comma + 1);
    const std::size_t colon = item.find(':');
    if (colon == std::string_view::npos)
      return fail(fmt::format("schema: '{}' is not name:type", item));
    const std::string_view name = trim(item.substr(0, colon));
    const std::string_view type = trim(item.substr(colon + 1));
    if (!plain(name))
      return fail(
          fmt::format("schema: field name '{}' must be 1 to 32 letters, digits or '_'", name));
    if (s.find(name) != nullptr)
      return fail(fmt::format("schema: two fields are named '{}'", name));
    const std::optional<InputFieldType> t = field_type(type);
    if (!t)
      return fail(fmt::format(
          "schema: field '{}' has type '{}'; expected px, qty, ratio, notional, i64, u64, f64, "
          "dur, i32, u32 or bool",
          name,
          type));
    if (s.fields.size() == kMaxFields)
      return fail(fmt::format("schema: {} fields at most", kMaxFields));
    const std::size_t n = size_of(*t);
    offset = (offset + n - 1) / n * n;
    align = std::max(align, n);
    s.fields.push_back(InputField{std::string(name), *t, static_cast<std::uint16_t>(offset)});
    offset += n;
  }
  if (s.fields.empty()) return fail(std::string("schema: no field"));
  offset = (offset + align - 1) / align * align;
  if (offset > kMaxInputBytes)
    return fail(fmt::format("schema: a record of {} bytes; {} at most", offset, kMaxInputBytes));
  s.size = static_cast<std::uint16_t>(offset);
  return s;
}

std::string input_ring_path(std::string_view engine, std::string_view stream) {
  return fmt::format("/dev/shm/fastmm-{}.in.{}", engine, stream);
}

std::string output_ring_path(std::string_view engine, std::string_view stream) {
  return fmt::format("/dev/shm/fastmm-{}.out.{}", engine, stream);
}

}  // namespace fastmm
