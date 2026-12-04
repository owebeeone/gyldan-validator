#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#if defined(GYLDAN_VALIDATOR_STATIC)
#define GYLDAN_VALIDATOR_API
#elif defined(_WIN32)
#if defined(GYLDAN_VALIDATOR_BUILDING)
#define GYLDAN_VALIDATOR_API __declspec(dllexport)
#else
#define GYLDAN_VALIDATOR_API __declspec(dllimport)
#endif
#else
#define GYLDAN_VALIDATOR_API __attribute__((visibility("default")))
#endif

namespace gyldan::validator {

struct Null {
    friend bool operator==(Null, Null) noexcept = default;
};

struct BigInteger {
    std::string decimal;
    friend bool operator==(const BigInteger &, const BigInteger &) = default;
};

struct Reference {
    std::optional<std::string> target;
    friend bool operator==(const Reference &, const Reference &) = default;
};

using Bytes = std::vector<std::uint8_t>;
using Value = std::variant<std::string, std::int64_t, BigInteger, double, bool, Null, Reference,
                           Bytes>;

struct Self {};

struct Field {
    std::string property_id;
};

using Operand = std::variant<Self, Field, Value>;

enum class Comparison { eq, ne, lt, le, gt, ge };
enum class Result { fail, pass, indeterminate };
enum class Domain { text, integer, bigint, real, number, boolean, null, reference, any, bytes };
enum class ErrorCode {
    malformed_json,
    invalid_rule,
    invalid_literal,
    invalid_pattern,
    limit_exceeded,
    unknown_field,
    incompatible_types
};

class GYLDAN_VALIDATOR_API InvalidRule : public std::runtime_error {
  public:
    InvalidRule(ErrorCode code, std::string message);
    ErrorCode code() const noexcept;

  private:
    ErrorCode code_;
};

using ReadField = std::function<std::optional<Value>(std::string_view)>;
using FieldDomain = std::function<std::optional<Domain>(std::string_view)>;

namespace detail {
struct Node;
}

class GYLDAN_VALIDATOR_API Rule {
  public:
    static Rule compare(Comparison comparison, Operand left, Operand right);
    static Rule is_identifier(Operand operand);
    static Rule matches_regex(Operand operand, std::string pattern);
    static Rule byte_length(Operand operand, std::optional<std::uint64_t> minimum = {},
                            std::optional<std::uint64_t> maximum = {});
    static Rule in(Operand operand, std::vector<Value> choices);
    static Rule not_in(Operand operand, std::vector<Value> choices);
    static Rule all_of(std::vector<Rule> rules);
    static Rule any_of(std::vector<Rule> rules);
    static Rule negate(Rule rule);
    static Rule from_json(std::string_view json);

    std::string to_json() const;
    std::vector<std::string> fields() const;
    void check_types(Domain self, const FieldDomain &field_domain = {}) const;
    Result evaluate(const Value &self, const ReadField &read_field = {}) const;

  private:
    explicit Rule(std::shared_ptr<const detail::Node> node);
    std::shared_ptr<const detail::Node> node_;

    friend struct detail::Node;
};

} // namespace gyldan::validator
