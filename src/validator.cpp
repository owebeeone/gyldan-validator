#include "gyldan/validator/validator.h"

#include "primitives.h"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cmath>
#include <compare>
#include <limits>
#include <set>
#include <utility>

#include <gyldan/json/json.h>

namespace gyldan::validator {
namespace detail {

struct Compare {
    Comparison operation;
    Operand left;
    Operand right;
};

struct Identifier {
    Operand operand;
};

struct Pattern {
    Operand operand;
    std::string pattern;
    std::shared_ptr<const Regex> regex;
};

struct ByteLength {
    Operand operand;
    std::optional<std::uint64_t> minimum;
    std::optional<std::uint64_t> maximum;
};

struct Membership {
    Operand operand;
    std::vector<Value> choices;
    bool excluded;
};

struct Combination {
    std::vector<Rule> children;
    bool all;
};

struct Negation {
    Rule child;
};

using Expression =
    std::variant<Compare, Identifier, Pattern, ByteLength, Membership, Combination, Negation>;

struct Node {
    Expression expression;
    std::size_t depth = 1;
    std::size_t nodes = 1;
    std::size_t patterns = 0;

    static const Node &get(const Rule &rule) {
        if (!rule.node_) {
            throw InvalidRule(ErrorCode::invalid_rule, "empty rule");
        }
        return *rule.node_;
    }
};

} // namespace detail

namespace {
using namespace detail;
using Order = std::strong_ordering;
constexpr std::size_t max_json_bytes = 1024 * 1024;
constexpr std::size_t max_nodes = 4096;
constexpr std::size_t max_depth = 64;
constexpr std::size_t max_patterns = 64;
static_assert(std::numeric_limits<double>::is_iec559 && std::numeric_limits<double>::digits == 53 &&
                  sizeof(double) == sizeof(std::uint64_t),
              "Validator literals require IEEE binary64");

template <class... Functions> struct Overloaded : Functions... {
    using Functions::operator()...;
};

[[noreturn]] void invalid(std::string message) {
    throw InvalidRule(ErrorCode::invalid_rule, std::move(message));
}

[[noreturn]] void invalid_literal() {
    throw InvalidRule(ErrorCode::invalid_literal, "invalid typed literal");
}

[[noreturn]] void limit() {
    throw InvalidRule(ErrorCode::limit_exceeded, "validator exceeds its size or depth limit");
}

bool lower_hex(char ch) {
    return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
}

bool canonical_uuid(std::string_view value) {
    if (value.size() != 36) {
        return false;
    }
    for (std::size_t index = 0; index < value.size(); ++index) {
        if (index == 8 || index == 13 || index == 18 || index == 23) {
            if (value[index] != '-') {
                return false;
            }
        } else if (!lower_hex(value[index])) {
            return false;
        }
    }
    return true;
}

bool decimal_integer(std::string_view decimal) {
    if (decimal == "0") {
        return true;
    }
    if (decimal.starts_with('-')) {
        decimal.remove_prefix(1);
    }
    return !decimal.empty() && decimal.front() != '0' &&
           std::ranges::all_of(decimal, [](char ch) { return ch >= '0' && ch <= '9'; });
}

bool valid_value(const Value &value) {
    return std::visit(
        Overloaded{[](const std::string &text) { return valid_utf8(text); },
                   [](const BigInteger &number) { return decimal_integer(number.decimal); },
                   [](const Reference &ref) { return !ref.target || canonical_uuid(*ref.target); },
                   [](const auto &) { return true; }},
        value);
}

void check_literal(const Value &value) {
    const auto *real = std::get_if<double>(&value);
    if (!valid_value(value) || (real && std::isnan(*real)) || std::holds_alternative<Bytes>(value)) {
        invalid_literal();
    }
}

void check_operand(const Operand &operand) {
    if (const auto *field = std::get_if<Field>(&operand);
        field && !canonical_uuid(field->property_id)) {
        invalid("field operand requires a canonical property UUID");
    }
    if (const auto *value = std::get_if<Value>(&operand)) {
        check_literal(*value);
    }
}

constexpr std::array<std::string_view, 6> comparison_names{"eq", "ne", "lt", "le", "gt", "ge"};

std::string_view operation_name(Comparison operation) {
    const auto index = static_cast<std::size_t>(operation);
    if (index >= comparison_names.size()) {
        invalid("unknown comparison");
    }
    return comparison_names[index];
}

void count_child(Node &parent, const Rule &child) {
    const auto &node = Node::get(child);
    parent.depth = std::max(parent.depth, node.depth + 1);
    parent.nodes += node.nodes;
    parent.patterns += node.patterns;
    if (parent.depth > max_depth || parent.nodes > max_nodes || parent.patterns > max_patterns) {
        limit();
    }
}

Domain domain(const Value &value) {
    constexpr std::array kinds{Domain::text,    Domain::integer, Domain::bigint,   Domain::real,
                               Domain::boolean, Domain::null,    Domain::reference, Domain::bytes};
    return kinds.at(value.index());
}

bool numeric(Domain type) {
    return type == Domain::integer || type == Domain::bigint || type == Domain::real ||
           type == Domain::number;
}

bool compatible(Domain left, Domain right, bool ordered) {
    if (left == Domain::any || right == Domain::any) {
        const auto known = left == Domain::any ? right : left;
        return !ordered ||
               (known != Domain::null && known != Domain::reference && known != Domain::bytes);
    }
    if (numeric(left) && numeric(right)) {
        return true;
    }
    return left == right && (!ordered || left == Domain::text || left == Domain::boolean);
}

void require_comparable(Domain left, Domain right, bool ordered) {
    if (!compatible(left, right, ordered)) {
        throw InvalidRule(ErrorCode::incompatible_types, "incompatible validator operands");
    }
}

bool ordering(Comparison operation) {
    return operation != Comparison::eq && operation != Comparison::ne;
}

Domain operand_domain(const Operand &operand, Domain self, const FieldDomain &fields) {
    return std::visit(
        Overloaded{[&](Self) { return self; },
                   [&](const Field &field) {
                       const auto result = fields ? fields(field.property_id) : std::nullopt;
                       if (!result) {
                           throw InvalidRule(ErrorCode::unknown_field, field.property_id);
                       }
                       return *result;
                   },
                   [](const Value &value) { return domain(value); }},
        operand);
}

Order reversed(Order order) {
    return order < 0 ? Order::greater : order > 0 ? Order::less : Order::equal;
}

Order compare_decimal(std::string_view left, std::string_view right) {
    const bool left_negative = left.starts_with('-');
    const bool right_negative = right.starts_with('-');
    if (left_negative != right_negative) {
        return left_negative ? Order::less : Order::greater;
    }
    const auto length = left.size() <=> right.size();
    const auto order = length == 0 ? left <=> right : length;
    return left_negative ? reversed(order) : order;
}

std::string_view integer_text(const Value &value, std::array<char, 32> &buffer) {
    if (const auto *big = std::get_if<BigInteger>(&value)) {
        return big->decimal;
    }
    const auto [end, error] =
        std::to_chars(buffer.data(), buffer.data() + buffer.size(), std::get<std::int64_t>(value));
    if (error != std::errc{}) {
        throw std::logic_error("integer text buffer");
    }
    return {buffer.data(), end};
}

Order compare_integer_real(std::string_view integer, double real) {
    if (std::isinf(real)) {
        return real < 0 ? Order::greater : Order::less;
    }
    const double integral = std::trunc(real);
    std::array<char, 320> buffer{};
    std::string_view integral_text = "0";
    if (integral != 0) {
        const auto [end, error] = std::to_chars(buffer.data(), buffer.data() + buffer.size(),
                                                integral, std::chars_format::fixed, 0);
        if (error != std::errc{}) {
            throw std::logic_error("binary64 integer text buffer");
        }
        integral_text = {buffer.data(), end};
    }
    const auto order = compare_decimal(integer, integral_text);
    if (order != 0) {
        return order;
    }
    return integral < real ? Order::less : integral > real ? Order::greater : Order::equal;
}

std::optional<Order> number_order(const Value &left, const Value &right) {
    const auto *lhs = std::get_if<double>(&left);
    const auto *rhs = std::get_if<double>(&right);
    if ((lhs && std::isnan(*lhs)) || (rhs && std::isnan(*rhs))) {
        return std::nullopt;
    }
    if (lhs && rhs) {
        return *lhs < *rhs ? Order::less : *lhs > *rhs ? Order::greater : Order::equal;
    }
    std::array<char, 32> a{};
    std::array<char, 32> b{};
    if (lhs) {
        return reversed(compare_integer_real(integer_text(right, b), *lhs));
    }
    if (rhs) {
        return compare_integer_real(integer_text(left, a), *rhs);
    }
    return compare_decimal(integer_text(left, a), integer_text(right, b));
}

Result result(bool success) {
    return success ? Result::pass : Result::fail;
}

Result invert(Result state) {
    return state == Result::indeterminate ? state : result(state == Result::fail);
}

bool compare_order(Comparison operation, Order order) {
    switch (operation) {
    case Comparison::eq:
        return order == 0;
    case Comparison::ne:
        return order != 0;
    case Comparison::lt:
        return order < 0;
    case Comparison::le:
        return order <= 0;
    case Comparison::gt:
        return order > 0;
    case Comparison::ge:
        return order >= 0;
    }
    invalid("unknown comparison");
}

Result compare_values(Comparison operation, const Value &left, const Value &right) {
    const auto type = domain(left);
    if (!compatible(type, domain(right), ordering(operation))) {
        return Result::indeterminate;
    }
    if (numeric(type)) {
        const auto order = number_order(left, right);
        return order ? result(compare_order(operation, *order)) : Result::indeterminate;
    }
    if (const auto *text = std::get_if<std::string>(&left)) {
        return result(compare_order(operation, *text <=> std::get<std::string>(right)));
    }
    if (const auto *flag = std::get_if<bool>(&left)) {
        return result(compare_order(operation, *flag <=> std::get<bool>(right)));
    }
    return result(operation == Comparison::eq ? left == right : left != right);
}

std::optional<Value> read_operand(const Operand &operand, const Value &self,
                                  const ReadField &read_field) {
    if (const auto *field = std::get_if<Field>(&operand)) {
        auto read = read_field ? read_field(field->property_id) : std::nullopt;
        return read && valid_value(*read) ? std::move(read) : std::nullopt;
    }
    if (const auto *value = std::get_if<Value>(&operand)) {
        return *value;
    }
    return self;
}

Result evaluate(const Node &node, const Value &self, const ReadField &read_field) {
    const auto read = [&](const Operand &operand) {
        return read_operand(operand, self, read_field);
    };
    return std::visit(
        Overloaded{
            [&](const Compare &comparison) {
                const auto lhs = read(comparison.left);
                const auto rhs = read(comparison.right);
                return lhs && rhs ? compare_values(comparison.operation, *lhs, *rhs)
                                  : Result::indeterminate;
            },
            [&](const Identifier &rule) {
                const auto value = read(rule.operand);
                const auto *text = value ? std::get_if<std::string>(&*value) : nullptr;
                return text ? result(identifier(*text)) : Result::indeterminate;
            },
            [&](const Pattern &rule) {
                const auto value = read(rule.operand);
                const auto *text = value ? std::get_if<std::string>(&*value) : nullptr;
                return text ? result(full_match(*rule.regex, *text)) : Result::indeterminate;
            },
            [&](const ByteLength &rule) {
                const auto check = [&](const Value &value) {
                    const auto *bytes = std::get_if<Bytes>(&value);
                    return bytes ? result((!rule.minimum || bytes->size() >= *rule.minimum) &&
                                          (!rule.maximum || bytes->size() <= *rule.maximum))
                                 : Result::indeterminate;
                };
                if (std::holds_alternative<Self>(rule.operand)) {
                    return check(self);
                }
                const auto value = read(rule.operand);
                return value ? check(*value) : Result::indeterminate;
            },
            [&](const Membership &rule) {
                const auto value = read(rule.operand);
                if (!value) {
                    return Result::indeterminate;
                }
                if (const auto *real = std::get_if<double>(&*value); real && std::isnan(*real)) {
                    return Result::indeterminate;
                }
                bool unknown = false;
                for (const auto &choice : rule.choices) {
                    const auto state = compare_values(Comparison::eq, *value, choice);
                    if (state == Result::pass) {
                        return result(!rule.excluded);
                    }
                    unknown = unknown || state == Result::indeterminate;
                }
                return unknown ? Result::indeterminate : result(rule.excluded);
            },
            [&](const Combination &rule) {
                const auto decisive = result(!rule.all);
                bool unknown = false;
                for (const Rule &child : rule.children) {
                    const auto state = child.evaluate(self, read_field);
                    if (state == decisive) {
                        return decisive;
                    }
                    unknown = unknown || state == Result::indeterminate;
                }
                return unknown ? Result::indeterminate : result(rule.all);
            },
            [&](const Negation &rule) { return invert(rule.child.evaluate(self, read_field)); }},
        node.expression);
}

void check_types(const Node &node, Domain self, const FieldDomain &fields) {
    const auto type = [&](const Operand &operand) { return operand_domain(operand, self, fields); };
    const auto require_domain = [&](const Operand &operand, Domain required, const char *detail) {
        const auto known = type(operand);
        if (known != required && known != Domain::any) {
            throw InvalidRule(ErrorCode::incompatible_types, detail);
        }
    };
    std::visit(Overloaded{[&](const Compare &rule) {
                              require_comparable(type(rule.left), type(rule.right),
                                                 ordering(rule.operation));
                          },
                          [&](const Identifier &rule) {
                              require_domain(rule.operand, Domain::text, "validator requires text");
                          },
                          [&](const Pattern &rule) {
                              require_domain(rule.operand, Domain::text, "validator requires text");
                          },
                          [&](const ByteLength &rule) {
                              require_domain(rule.operand, Domain::bytes, "validator requires bytes");
                          },
                          [&](const Membership &rule) {
                              const auto value = type(rule.operand);
                              for (const auto &choice : rule.choices) {
                                  require_comparable(value, domain(choice), false);
                              }
                          },
                          [&](const Combination &rule) {
                              for (const Rule &child : rule.children) {
                                  child.check_types(self, fields);
                              }
                          },
                          [&](const Negation &rule) { rule.child.check_types(self, fields); }},
               node.expression);
}

void collect_fields(const Node &node, std::set<std::string> &ids) {
    const auto add = [&](const Operand &operand) {
        if (const auto *field = std::get_if<Field>(&operand)) {
            ids.insert(field->property_id);
        }
    };
    std::visit(
        Overloaded{[&](const Compare &rule) {
                       add(rule.left);
                       add(rule.right);
                   },
                   [&](const auto &rule) { add(rule.operand); },
                   [&](const Combination &rule) {
                       for (const Rule &child : rule.children) {
                           collect_fields(Node::get(child), ids);
                       }
                   },
                   [&](const Negation &rule) { collect_fields(Node::get(rule.child), ids); }},
        node.expression);
}

void write_literal(std::string &out, const Value &value) {
    out += '{';
    const auto quoted_data = [&](std::string_view type, std::string_view text) {
        out += R"("data":)";
        out += json::quote_string(text);
        out += ',';
        return type;
    };
    const auto type = std::visit(
        Overloaded{
            [&](const std::string &text) { return quoted_data("text", text); },
            [&](std::int64_t number) { return quoted_data("integer", std::to_string(number)); },
            [&](const BigInteger &big) { return quoted_data("bigint", big.decimal); },
            [&](double real) {
                constexpr std::string_view digits = "0123456789abcdef";
                auto bits = std::bit_cast<std::uint64_t>(real);
                std::string hex(16, '0');
                for (auto part = hex.rbegin(); part != hex.rend(); ++part) {
                    *part = digits[bits & 15];
                    bits >>= 4;
                }
                return quoted_data("real", hex);
            },
            [&](bool flag) -> std::string_view {
                out += flag ? R"("data":true,)" : R"("data":false,)";
                return "boolean";
            },
            [](Null) -> std::string_view { return "null"; },
            [&](const Reference &ref) -> std::string_view {
                if (ref.target) {
                    return quoted_data("reference", *ref.target);
                }
                out += R"("data":null,)";
                return "reference";
            },
            [](const Bytes &) -> std::string_view { invalid_literal(); }},
        value);
    out += R"("kind":"literal","type":)";
    out += json::quote_string(type);
    out += '}';
}

void write_operand(std::string &out, const Operand &operand) {
    std::visit(Overloaded{[&](Self) { out += R"({"kind":"$self"})"; },
                          [&](const Field &field) {
                              out += R"({"kind":"field","property_id":)";
                              out += json::quote_string(field.property_id);
                              out += '}';
                          },
                          [&](const Value &value) { write_literal(out, value); }},
               operand);
}

template <class Item, class Write>
void write_array(std::string &out, const std::vector<Item> &items, Write write) {
    out += '[';
    std::string_view separator;
    for (const auto &item : items) {
        out += separator;
        write(out, item);
        separator = ",";
    }
    out += ']';
}

// Keep the established compact spelling and sorted object keys.
void write_rule(std::string &out, const Node &node) {
    out += '{';
    std::visit(
        Overloaded{[&](const Compare &rule) {
                       out += R"("left":)";
                       write_operand(out, rule.left);
                       out += R"(,"op":)";
                       out += json::quote_string(operation_name(rule.operation));
                       out += R"(,"right":)";
                       write_operand(out, rule.right);
                   },
                   [&](const Identifier &rule) {
                       out += R"("op":"is_identifier","operand":)";
                       write_operand(out, rule.operand);
                   },
                   [&](const Pattern &rule) {
                       out += R"("op":"matches_regex","operand":)";
                       write_operand(out, rule.operand);
                       out += R"(,"pattern":)";
                       out += json::quote_string(rule.pattern);
                   },
                   [&](const ByteLength &rule) {
                       if (rule.maximum) {
                           out += R"("max":)";
                           out += json::quote_string(std::to_string(*rule.maximum));
                           out += ',';
                       }
                       if (rule.minimum) {
                           out += R"("min":)";
                           out += json::quote_string(std::to_string(*rule.minimum));
                           out += ',';
                       }
                       out += R"("op":"byte_length","operand":)";
                       write_operand(out, rule.operand);
                   },
                   [&](const Membership &rule) {
                       out += R"("choices":)";
                       write_array(out, rule.choices, write_literal);
                       out += rule.excluded ? R"(,"op":"not_in","operand":)"
                                            : R"(,"op":"in","operand":)";
                       write_operand(out, rule.operand);
                   },
                   [&](const Combination &rule) {
                       out += rule.all ? R"("op":"all_of","rules":)" : R"("op":"any_of","rules":)";
                       write_array(out, rule.children, [](std::string &target, const Rule &child) {
                           write_rule(target, Node::get(child));
                       });
                   },
                   [&](const Negation &rule) {
                       out += R"("op":"not","rule":)";
                       write_rule(out, Node::get(rule.child));
                   }},
        node.expression);
    out += '}';
}

json::Object rule_object(json::Value value) {
    if (value.kind() != json::Kind::object) {
        invalid("expected a rule object");
    }
    return value.as_object();
}

void require_members(json::Object object, std::initializer_list<std::string_view> keys) {
    if (base::NumberAccess::raw(object.size()) != keys.size() ||
        !std::ranges::all_of(keys, [&](auto key) { return object.find(key).has_value(); })) {
        invalid("rule object has incorrect members");
    }
}

std::string_view text_at(json::Object object, std::string_view key) {
    const auto value = object.find(key);
    if (!value || value->kind() != json::Kind::string) {
        invalid("expected a string member: " + std::string(key));
    }
    return value->as_string();
}

json::Value member_at(json::Object object, std::string_view key) {
    const auto value = object.find(key);
    if (!value) {
        invalid("missing rule member: " + std::string(key));
    }
    return *value;
}

json::Array array_at(json::Object object, std::string_view key) {
    const auto value = member_at(object, key);
    if (value.kind() != json::Kind::array) {
        invalid("expected a rule array");
    }
    const auto array = value.as_array();
    if (base::NumberAccess::raw(array.size()) > max_nodes) {
        limit();
    }
    return array;
}

std::optional<std::uint64_t> byte_length_bound(json::Object object, std::string_view key) {
    if (!object.find(key)) {
        return {};
    }
    const auto text = text_at(object, key);
    std::uint64_t bound = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), bound);
    if (error != std::errc{} || end != text.data() + text.size() || !decimal_integer(text)) {
        invalid("invalid byte length bound");
    }
    return bound;
}

Value parse_literal(json::Object object) {
    if (text_at(object, "kind") != "literal") {
        invalid("expected a literal operand");
    }
    const auto type = text_at(object, "type");
    if (type == "null") {
        require_members(object, {"kind", "type"});
        return Null{};
    }
    require_members(object, {"kind", "type", "data"});
    const auto data = member_at(object, "data");
    if (type == "boolean" && data.kind() == json::Kind::boolean) {
        return data.as_bool();
    }
    if (type == "reference" && data.kind() == json::Kind::null) {
        return Reference{std::nullopt};
    }
    if (data.kind() != json::Kind::string) {
        invalid_literal();
    }
    const auto text = data.as_string();
    if (type == "text") {
        return std::string(text);
    }
    if (type == "reference" && canonical_uuid(text)) {
        return Reference{std::string(text)};
    }
    if (type == "bigint" && decimal_integer(text)) {
        return BigInteger{std::string(text)};
    }
    if (type == "integer" && decimal_integer(text)) {
        std::int64_t number = 0;
        const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), number);
        if (error == std::errc{} && end == text.data() + text.size()) {
            return number;
        }
    }
    if (type == "real" && text.size() == 16 && std::ranges::all_of(text, lower_hex)) {
        std::uint64_t bits = 0;
        const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), bits, 16);
        if (error == std::errc{} && end == text.data() + text.size()) {
            const auto real = std::bit_cast<double>(bits);
            if (!std::isnan(real)) {
                return real;
            }
        }
    }
    invalid_literal();
}

Operand parse_operand(json::Value value) {
    const auto object = rule_object(value);
    const auto kind = text_at(object, "kind");
    if (kind == "$self") {
        require_members(object, {"kind"});
        return Self{};
    }
    if (kind == "field") {
        require_members(object, {"kind", "property_id"});
        return Field{std::string(text_at(object, "property_id"))};
    }
    return parse_literal(object);
}

struct ParseBudget {
    std::size_t nodes = 0;
    std::size_t patterns = 0;
};

Rule parse_rule(json::Value value, std::size_t depth, ParseBudget &budget) {
    if (depth > max_depth || ++budget.nodes > max_nodes) {
        limit();
    }
    const auto object = rule_object(value);
    const auto operation = text_at(object, "op");
    const auto comparison = std::ranges::find(comparison_names, operation);
    if (comparison != comparison_names.end()) {
        require_members(object, {"op", "left", "right"});
        return Rule::compare(static_cast<Comparison>(comparison - comparison_names.begin()),
                             parse_operand(member_at(object, "left")),
                             parse_operand(member_at(object, "right")));
    }
    if (operation == "is_identifier") {
        require_members(object, {"op", "operand"});
        return Rule::is_identifier(parse_operand(member_at(object, "operand")));
    }
    if (operation == "matches_regex") {
        require_members(object, {"op", "operand", "pattern"});
        if (++budget.patterns > max_patterns) {
            limit();
        }
        return Rule::matches_regex(parse_operand(member_at(object, "operand")),
                                   std::string(text_at(object, "pattern")));
    }
    if (operation == "byte_length") {
        const auto minimum = byte_length_bound(object, "min");
        const auto maximum = byte_length_bound(object, "max");
        const std::size_t members = 2 + minimum.has_value() + maximum.has_value();
        if (base::NumberAccess::raw(object.size()) != members) {
            invalid("rule object has incorrect members");
        }
        return Rule::byte_length(parse_operand(member_at(object, "operand")), minimum, maximum);
    }
    if (operation == "in" || operation == "not_in") {
        require_members(object, {"op", "operand", "choices"});
        std::vector<Value> choices;
        for (const auto choice : array_at(object, "choices")) {
            choices.push_back(parse_literal(rule_object(choice)));
        }
        auto operand = parse_operand(member_at(object, "operand"));
        return operation == "in" ? Rule::in(std::move(operand), std::move(choices))
                                 : Rule::not_in(std::move(operand), std::move(choices));
    }
    if (operation == "all_of" || operation == "any_of") {
        require_members(object, {"op", "rules"});
        std::vector<Rule> children;
        for (const auto child : array_at(object, "rules")) {
            children.push_back(parse_rule(child, depth + 1, budget));
        }
        return operation == "all_of" ? Rule::all_of(std::move(children))
                                     : Rule::any_of(std::move(children));
    }
    if (operation == "not") {
        require_members(object, {"op", "rule"});
        return Rule::negate(parse_rule(member_at(object, "rule"), depth + 1, budget));
    }
    invalid("unknown validator operation");
}

std::shared_ptr<const Node> membership(Operand operand, std::vector<Value> choices, bool excluded) {
    check_operand(operand);
    if (choices.size() > max_nodes) {
        limit();
    }
    for (const auto &choice : choices) {
        check_literal(choice);
    }
    return std::make_shared<const Node>(
        Node{Membership{std::move(operand), std::move(choices), excluded}});
}

std::shared_ptr<const Node> combination(std::vector<Rule> children, bool all) {
    Node node{Combination{std::move(children), all}};
    for (const auto &child : std::get<Combination>(node.expression).children) {
        count_child(node, child);
    }
    return std::make_shared<const Node>(std::move(node));
}

} // namespace

Rule::Rule(std::shared_ptr<const Node> node) : node_(std::move(node)) {}

Rule Rule::compare(Comparison comparison, Operand left, Operand right) {
    static_cast<void>(operation_name(comparison));
    check_operand(left);
    check_operand(right);
    return Rule(
        std::make_shared<const Node>(Node{Compare{comparison, std::move(left), std::move(right)}}));
}

Rule Rule::is_identifier(Operand operand) {
    check_operand(operand);
    return Rule(std::make_shared<const Node>(Node{Identifier{std::move(operand)}}));
}

Rule Rule::matches_regex(Operand operand, std::string pattern) {
    check_operand(operand);
    auto regex = compile_regex(pattern);
    return Rule(std::make_shared<const Node>(
        Node{.expression = Pattern{std::move(operand), std::move(pattern), std::move(regex)},
             .patterns = 1}));
}

Rule Rule::byte_length(Operand operand, std::optional<std::uint64_t> minimum,
                       std::optional<std::uint64_t> maximum) {
    check_operand(operand);
    if ((!minimum && !maximum) || (minimum && maximum && *minimum > *maximum)) {
        invalid("byte length requires one or two ordered bounds");
    }
    return Rule(std::make_shared<const Node>(Node{ByteLength{std::move(operand), minimum, maximum}}));
}

Rule Rule::in(Operand operand, std::vector<Value> choices) {
    return Rule(membership(std::move(operand), std::move(choices), false));
}

Rule Rule::not_in(Operand operand, std::vector<Value> choices) {
    return Rule(membership(std::move(operand), std::move(choices), true));
}

Rule Rule::all_of(std::vector<Rule> rules) {
    return Rule(combination(std::move(rules), true));
}

Rule Rule::any_of(std::vector<Rule> rules) {
    return Rule(combination(std::move(rules), false));
}

Rule Rule::negate(Rule rule) {
    Node node{Negation{std::move(rule)}};
    count_child(node, std::get<Negation>(node.expression).child);
    return Rule(std::make_shared<const Node>(std::move(node)));
}

Rule Rule::from_json(std::string_view text) {
    if (text.size() > max_json_bytes) {
        limit();
    }
    try {
        const auto document = json::Document::parse(
            text, {.max_depth = json::NestingDepth::levels(max_depth * 2 + 4),
                   .allow_numbers = false});
        ParseBudget budget;
        return parse_rule(document.root(), 1, budget);
    } catch (const json::ParseError &error) {
        if (error.fault() == json::SyntaxFault::nesting_too_deep) {
            limit();
        }
        throw InvalidRule(ErrorCode::malformed_json, error.what());
    }
}

std::string Rule::to_json() const {
    std::string text;
    write_rule(text, Node::get(*this));
    if (text.size() > max_json_bytes) {
        limit();
    }
    return text;
}

std::vector<std::string> Rule::fields() const {
    std::set<std::string> ids;
    collect_fields(Node::get(*this), ids);
    return {ids.begin(), ids.end()};
}

void Rule::check_types(Domain self, const FieldDomain &field_domain) const {
    validator::check_types(Node::get(*this), self, field_domain);
}

Result Rule::evaluate(const Value &self, const ReadField &read_field) const {
    return valid_value(self) ? validator::evaluate(Node::get(*this), self, read_field)
                             : Result::indeterminate;
}

} // namespace gyldan::validator
