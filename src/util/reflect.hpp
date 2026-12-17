#pragma once

#include <boost/pfr.hpp>
#include <nlohmann/json.hpp>

#include <charconv>
#include <concepts>
#include <cstdint>
#include <expected>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "util/text.hpp"

namespace orgness::util {

template <typename T>
concept AggregateStruct =
    std::is_aggregate_v<std::remove_cvref_t<T>> &&
    !std::is_array_v<std::remove_cvref_t<T>>;

template <typename T>
struct IsOptional : std::false_type {};

template <typename U>
struct IsOptional<std::optional<U>> : std::true_type {};

template <typename T>
concept OptionalLike = IsOptional<std::remove_cvref_t<T>>::value;

template <typename T>
struct IsStdVector : std::false_type {};

template <typename U, typename Alloc>
struct IsStdVector<std::vector<U, Alloc>> : std::true_type {};

template <typename T>
concept VectorLike = IsStdVector<std::remove_cvref_t<T>>::value;

// C++23 overloaded lambda visitor for std::visit.
template <class... Ts>
struct Overloaded : Ts... {
  using Ts::operator()...;
};

// Maps snake_case aggregate field names to Org :UPPER_SNAKE_CASE: property keys.
[[nodiscard]] inline std::string FieldNameToOrgKey(std::string_view field_name) {
  return ToUpperAscii(field_name);
}

// Recursive structural equality for aggregates via Boost.PFR.
template <AggregateStruct T>
[[nodiscard]] constexpr bool StructEqual(const T& lhs, const T& rhs) noexcept;

namespace detail {

template <typename V>
[[nodiscard]] constexpr bool FieldEqual(const V& lhs, const V& rhs) noexcept {
  using Raw = std::remove_cvref_t<V>;
  if constexpr (OptionalLike<Raw>) {
    if (lhs.has_value() != rhs.has_value()) return false;
    return !lhs.has_value() || FieldEqual(*lhs, *rhs);
  } else if constexpr (VectorLike<Raw>) {
    if (lhs.size() != rhs.size()) return false;
    for (std::size_t i = 0; i < lhs.size(); ++i) {
      if (!FieldEqual(lhs[i], rhs[i])) return false;
    }
    return true;
  } else if constexpr (requires { { lhs == rhs } -> std::convertible_to<bool>; }) {
    return static_cast<bool>(lhs == rhs);
  } else if constexpr (AggregateStruct<Raw>) {
    return StructEqual(lhs, rhs);
  } else {
    static_assert(!sizeof(Raw), "Unsupported field type for util::StructEqual");
  }
}

}  // namespace detail

template <AggregateStruct T>
[[nodiscard]] constexpr bool StructEqual(const T& lhs, const T& rhs) noexcept {
  return [&]<std::size_t... I>(std::index_sequence<I...>) noexcept {
    return (detail::FieldEqual(boost::pfr::get<I>(lhs),
                               boost::pfr::get<I>(rhs)) &&
            ...);
  }(std::make_index_sequence<boost::pfr::tuple_size_v<T>>{});
}

// Safe JSON serialization for aggregates via Boost.PFR field-name reflection.
template <AggregateStruct T>
[[nodiscard]] nlohmann::json ToJson(const T& value);

template <AggregateStruct T>
[[nodiscard]] std::expected<T, std::string> FromJson(const nlohmann::json& j);

namespace detail {

template <typename V>
nlohmann::json ValueToJson(const V& v) {
  using Raw = std::remove_cvref_t<V>;
  if constexpr (OptionalLike<Raw>) {
    return v.has_value() ? ValueToJson(*v) : nlohmann::json(nullptr);
  } else if constexpr (VectorLike<Raw>) {
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& elem : v) {
      arr.push_back(ValueToJson(elem));
    }
    return arr;
  } else if constexpr (std::same_as<Raw, std::string>) {
    return SanitizeUtf8(v);
  } else if constexpr (std::same_as<Raw, bool> || std::integral<Raw> ||
                       std::floating_point<Raw>) {
    return v;
  } else if constexpr (AggregateStruct<Raw>) {
    return ToJson(v);
  } else {
    static_assert(!sizeof(Raw), "Unsupported field type for util::ToJson");
  }
}

template <typename V>
std::expected<void, std::string> ValueFromJson(const nlohmann::json& j,
                                               std::string_view field_name,
                                               V& out) {
  using Raw = std::remove_cvref_t<V>;
  if constexpr (OptionalLike<Raw>) {
    if (j.is_null()) {
      out.reset();
      return {};
    }
    typename Raw::value_type inner{};
    auto res = ValueFromJson(j, field_name, inner);
    if (!res) {
      return std::unexpected(res.error());
    }
    out = std::move(inner);
    return {};
  } else if constexpr (std::same_as<Raw, std::string>) {
    if (!j.is_string()) {
      return std::unexpected("field '" + std::string(field_name) +
                             "' must be a string");
    }
    out = j.get<std::string>();
    return {};
  } else if constexpr (std::same_as<Raw, bool>) {
    if (!j.is_boolean()) {
      return std::unexpected("field '" + std::string(field_name) +
                             "' must be a boolean");
    }
    out = j.get<bool>();
    return {};
  } else if constexpr (std::integral<Raw>) {
    if (!j.is_number_integer() && !j.is_number_unsigned()) {
      return std::unexpected("field '" + std::string(field_name) +
                             "' must be an integer");
    }
    if (j.is_number_unsigned()) {
      const auto v = j.get<std::uint64_t>();
      if (!std::in_range<Raw>(v)) {
        return std::unexpected("field '" + std::string(field_name) +
                               "' integer out of range");
      }
      out = static_cast<Raw>(v);
    } else {
      const auto v = j.get<std::int64_t>();
      if (!std::in_range<Raw>(v)) {
        return std::unexpected("field '" + std::string(field_name) +
                               "' integer out of range");
      }
      out = static_cast<Raw>(v);
    }
    return {};
  } else if constexpr (std::floating_point<Raw>) {
    if (!j.is_number()) {
      return std::unexpected("field '" + std::string(field_name) +
                             "' must be a number");
    }
    out = j.get<Raw>();
    return {};
  } else if constexpr (VectorLike<Raw>) {
    if (!j.is_array()) {
      return std::unexpected("field '" + std::string(field_name) +
                             "' must be an array");
    }
    Raw tmp;
    tmp.reserve(j.size());
    for (const auto& elem : j) {
      typename Raw::value_type item{};
      auto res = ValueFromJson(elem, field_name, item);
      if (!res) {
        return std::unexpected(res.error());
      }
      tmp.push_back(std::move(item));
    }
    out = std::move(tmp);
    return {};
  } else if constexpr (AggregateStruct<Raw>) {
    if (!j.is_object()) {
      return std::unexpected("field '" + std::string(field_name) +
                             "' must be an object");
    }
    auto parsed = FromJson<Raw>(j);
    if (!parsed) {
      return std::unexpected(parsed.error());
    }
    out = std::move(*parsed);
    return {};
  } else {
    static_assert(!sizeof(Raw), "Unsupported field type for util::FromJson");
  }
}

inline bool ParseOrgBool(std::string_view raw, bool& out) {
  const std::string_view t = TrimAllWs(raw);
  if (EqualsIgnoreCaseAscii(t, "t") || EqualsIgnoreCaseAscii(t, "true") ||
      t == "1" || EqualsIgnoreCaseAscii(t, "yes")) {
    out = true;
    return true;
  }
  if (EqualsIgnoreCaseAscii(t, "nil") || EqualsIgnoreCaseAscii(t, "false") ||
      t == "0" || EqualsIgnoreCaseAscii(t, "no")) {
    out = false;
    return true;
  }
  return false;
}

template <typename V>
bool ParseOrgPropValue(std::string_view raw, V& out) {
  using Raw = std::remove_cvref_t<V>;
  if constexpr (OptionalLike<Raw>) {
    typename Raw::value_type inner{};
    if (!ParseOrgPropValue(raw, inner)) {
      return false;
    }
    out = std::move(inner);
    return true;
  } else if constexpr (std::same_as<Raw, std::string>) {
    out = std::string(TrimWs(raw));
    return true;
  } else if constexpr (std::same_as<Raw, bool>) {
    return ParseOrgBool(raw, out);
  } else if constexpr (std::integral<Raw>) {
    const std::string_view t = TrimAllWs(raw);
    if (t.empty()) {
      return false;
    }
    Raw v{};
    const auto [ptr, ec] = std::from_chars(t.data(), t.data() + t.size(), v);
    if (ec != std::errc{} || ptr != t.data() + t.size()) {
      return false;
    }
    out = v;
    return true;
  } else {
    return false;
  }
}

template <typename V>
std::optional<std::string> FormatOrgPropValue(const V& v,
                                              bool skip_empty_strings,
                                              bool skip_false_bools) {
  using Raw = std::remove_cvref_t<V>;
  if constexpr (OptionalLike<Raw>) {
    if (!v.has_value()) {
      return std::nullopt;
    }
    return FormatOrgPropValue(*v, skip_empty_strings, skip_false_bools);
  } else if constexpr (std::same_as<Raw, std::string>) {
    if (skip_empty_strings && v.empty()) {
      return std::nullopt;
    }
    return v;
  } else if constexpr (std::same_as<Raw, bool>) {
    if (skip_false_bools && !v) {
      return std::nullopt;
    }
    return v ? std::string("t") : std::string("nil");
  } else if constexpr (std::integral<Raw>) {
    return std::to_string(v);
  } else {
    return std::nullopt;
  }
}

}  // namespace detail

template <AggregateStruct T>
[[nodiscard]] nlohmann::json ToJson(const T& value) {
  nlohmann::json obj = nlohmann::json::object();
  boost::pfr::for_each_field_with_name(
      value, [&](std::string_view name, const auto& field) {
        obj[std::string(name)] = detail::ValueToJson(field);
      });
  return obj;
}

// Never throws on null or mismatched JSON fields; missing/null fields keep
// aggregate default initializers (or reset std::optional).
template <AggregateStruct T>
[[nodiscard]] std::expected<T, std::string> FromJson(const nlohmann::json& j) {
  if (!j.is_object()) {
    return std::unexpected("expected JSON object");
  }
  T result{};
  std::optional<std::string> first_error;
  boost::pfr::for_each_field_with_name(
      result, [&](std::string_view name, auto& field) {
        if (first_error.has_value()) {
          return;
        }
        const std::string key(name);
        if (!j.contains(key)) {
          return;
        }
        const auto& elem = j.at(key);
        if (elem.is_null()) {
          if constexpr (OptionalLike<decltype(field)>) {
            field.reset();
          }
          return;
        }
        auto r = detail::ValueFromJson(elem, name, field);
        if (!r) {
          first_error = std::move(r.error());
        }
      });
  if (first_error.has_value()) {
    return std::unexpected(std::move(*first_error));
  }
  return result;
}

struct OrgPropWriteOptions {
  bool skip_empty_strings = true;
  bool skip_false_bools = true;
};

template <AggregateStruct T>
[[nodiscard]] std::vector<std::pair<std::string, std::string>> ToOrgProperties(
    const T& value,
    const OrgPropWriteOptions& opts = {}) {
  std::vector<std::pair<std::string, std::string>> out;
  boost::pfr::for_each_field_with_name(
      value, [&](std::string_view name, const auto& field) {
        if (auto formatted = detail::FormatOrgPropValue(
                field, opts.skip_empty_strings, opts.skip_false_bools)) {
          out.emplace_back(FieldNameToOrgKey(name), std::move(*formatted));
        }
      });
  return out;
}

template <AggregateStruct T>
[[nodiscard]] T FromOrgProperties(
    const std::vector<std::pair<std::string, std::string>>& props) {
  T result{};
  boost::pfr::for_each_field_with_name(
      result, [&](std::string_view name, auto& field) {
        const std::string want_key = FieldNameToOrgKey(name);
        for (const auto& [k, v] : props) {
          if (EqualsIgnoreCaseAscii(k, want_key)) {
            (void)detail::ParseOrgPropValue(v, field);
            break;
          }
        }
      });
  return result;
}

// Compact single-line debug formatter for any aggregate struct via Boost.PFR.
template <AggregateStruct T>
[[nodiscard]] std::string FormatAggregate(const T& value);

namespace detail {

template <typename V>
void FormatFieldValue(std::ostringstream& ss, const V& field) {
  using Raw = std::remove_cvref_t<V>;
  if constexpr (OptionalLike<Raw>) {
    if (!field.has_value()) {
      ss << "nullopt";
    } else {
      FormatFieldValue(ss, *field);
    }
  } else if constexpr (VectorLike<Raw>) {
    ss << '[';
    for (std::size_t i = 0; i < field.size(); ++i) {
      if (i > 0) ss << ", ";
      FormatFieldValue(ss, field[i]);
    }
    ss << ']';
  } else if constexpr (std::same_as<Raw, std::string>) {
    ss << '"' << field << '"';
  } else if constexpr (std::same_as<Raw, bool>) {
    ss << (field ? "true" : "false");
  } else if constexpr (std::integral<Raw> || std::floating_point<Raw>) {
    ss << field;
  } else if constexpr (AggregateStruct<Raw>) {
    ss << FormatAggregate(field);
  } else {
    ss << "<...>";
  }
}

}  // namespace detail

template <AggregateStruct T>
[[nodiscard]] std::string FormatAggregate(const T& value) {
  std::ostringstream ss;
  ss << "{";
  bool first = true;
  boost::pfr::for_each_field_with_name(
      value, [&](std::string_view name, const auto& field) {
        if (!first) {
          ss << ", ";
        }
        first = false;
        ss << name << "=";
        detail::FormatFieldValue(ss, field);
      });
  ss << "}";
  return ss.str();
}

}  // namespace orgness::util
