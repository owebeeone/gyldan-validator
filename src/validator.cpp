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

#include <nlohmann/json.hpp>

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

using Expression = std::variant<Compare, Identifier, Pattern, Membership, Combination, Negation>;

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
using Json = nlohmann::json;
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
                   [](auto) { return true; }},
        value);
}

void check_literal(const Value &value) {
    const auto *real = std::get_if<double>(&value);
    if (!valid_value(value) || (real && std::isnan(*real))) {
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
                               Domain::boolean, Domain::null,    Domain::reference};
    return kinds.at(value.index());
}

bool numeric(Domain type) {
    return type == Domain::integer || type == Domain::bigint || type == Domain::real ||
           type == Domain::number;
}

bool compatible(Domain left, Domain right, bool ordered) {
    if (left == Domain::any || right == Domain::any) {
        const auto known = left == Domain::any ? right : left;
        return !ordered || (known != Domain::null && known != Domain::reference);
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
    const auto require_text = [&](const Operand &operand) {
        const auto known = type(operand);
        if (known != Domain::text && known != Domain::any) {
            throw InvalidRule(ErrorCode::incompatible_types, "validator requires text");
        }
    };
    std::visit(Overloaded{[&](const Compare &rule) {
                              require_comparable(type(rule.left), type(rule.right),
                                                 ordering(rule.operation));
                          },
                          [&](const Identifier &rule) { require_text(rule.operand); },
                          [&](const Pattern &rule) { require_text(rule.operand); },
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

Json literal_json(const Value &value) {
    Json out = {{"kind", "literal"}};
    std::visit(
        Overloaded{
            [&](const std::string &text) { out.update({{"type", "text"}, {"data", text}}); },
            [&](std::int64_t number) {
                out.update({{"type", "integer"}, {"data", std::to_string(number)}});
            },
            [&](const BigInteger &big) { out.update({{"type", "bigint"}, {"data", big.decimal}}); },
            [&](double real) {
                constexpr std::string_view digits = "0123456789abcdef";
                auto bits = std::bit_cast<std::uint64_t>(real);
                std::string hex(16, '0');
                for (auto part = hex.rbegin(); part != hex.rend(); ++part) {
                    *part = digits[bits & 15];
                    bits >>= 4;
                }
                out.update({{"type", "real"}, {"data", std::move(hex)}});
            },
            [&](bool flag) { out.update({{"type", "boolean"}, {"data", flag}}); },
            [&](Null) { out["type"] = "null"; },
            [&](const Reference &ref) {
                out.update({{"type", "reference"},
                            {"data", ref.target ? Json(*ref.target) : Json(nullptr)}});
            }},
        value);
    return out;
}

Json operand_json(const Operand &operand) {
    return std::visit(Overloaded{[](Self) { return Json{{"kind", "$self"}}; },
                                 [](const Field &field) {
                                     return Json{{"kind", "field"},
                                                 {"property_id", field.property_id}};
                                 },
                                 [](const Value &value) { return literal_json(value); }},
                      operand);
}

Json rule_json(const Node &node) {
    return std::visit(Overloaded{[](const Compare &rule) {
                                     return Json{{"op", operation_name(rule.operation)},
                                                 {"left", operand_json(rule.left)},
                                                 {"right", operand_json(rule.right)}};
                                 },
                                 [](const Identifier &rule) {
                                     return Json{{"op", "is_identifier"},
                                                 {"operand", operand_json(rule.operand)}};
                                 },
                                 [](const Pattern &rule) {
                                     return Json{{"op", "matches_regex"},
                                                 {"operand", operand_json(rule.operand)},
                                                 {"pattern", rule.pattern}};
                                 },
                                 [](const Membership &rule) {
                                     auto choices = Json::array();
                                     for (const Value &choice : rule.choices) {
                                         choices.push_back(literal_json(choice));
                                     }
                                     return Json{{"op", rule.excluded ? "not_in" : "in"},
                                                 {"operand", operand_json(rule.operand)},
                                                 {"choices", std::move(choices)}};
                                 },
                                 [](const Combination &rule) {
                                     auto children = Json::array();
                                     for (const Rule &child : rule.children) {
                                         children.push_back(rule_json(Node::get(child)));
                                     }
                                     return Json{{"op", rule.all ? "all_of" : "any_of"},
                                                 {"rules", std::move(children)}};
                                 },
                                 [](const Negation &rule) {
                                     return Json{{"op", "not"},
                                                 {"rule", rule_json(Node::get(rule.child))}};
                                 }},
                      node.expression);
}

void require_members(const Json &object, std::initializer_list<std::string_view> keys) {
    if (!object.is_object() || object.size() != keys.size() ||
        !std::ranges::all_of(keys, [&](auto key) { return object.contains(key); })) {
        invalid("rule object has incorrect members");
    }
}

const std::string &text_at(const Json &object, std::string_view key) {
    if (!object.is_object() || !object.contains(key) || !object.at(std::string(key)).is_string()) {
        invalid("expected a string member: " + std::string(key));
    }
    return object.at(std::string(key)).get_ref<const std::string &>();
}

const Json &array_at(const Json &object, const char *key) {
    const auto &array = object.at(key);
    if (!array.is_array()) {
        invalid("expected a rule array");
    }
    if (array.size() > max_nodes) {
        limit();
    }
    return array;
}

Value parse_literal(const Json &object) {
    if (text_at(object, "kind") != "literal") {
        invalid("expected a literal operand");
    }
    const auto &type = text_at(object, "type");
    if (type == "null") {
        require_members(object, {"kind", "type"});
        return Null{};
    }
    require_members(object, {"kind", "type", "data"});
    const auto &data = object.at("data");
    if (type == "boolean" && data.is_boolean()) {
        return data.get<bool>();
    }
    if (type == "reference" && data.is_null()) {
        return Reference{std::nullopt};
    }
    if (!data.is_string()) {
        invalid_literal();
    }
    const auto &text = data.get_ref<const std::string &>();
    if (type == "text") {
        return text;
    }
    if (type == "reference" && canonical_uuid(text)) {
        return Reference{text};
    }
    if (type == "bigint" && decimal_integer(text)) {
        return BigInteger{text};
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

Operand parse_operand(const Json &object) {
    const auto &kind = text_at(object, "kind");
    if (kind == "$self") {
        require_members(object, {"kind"});
        return Self{};
    }
    if (kind == "field") {
        require_members(object, {"kind", "property_id"});
        return Field{text_at(object, "property_id")};
    }
    return parse_literal(object);
}

struct ParseBudget {
    std::size_t nodes = 0;
    std::size_t patterns = 0;
};

Rule parse_rule(const Json &object, std::size_t depth, ParseBudget &budget) {
    if (depth > max_depth || ++budget.nodes > max_nodes) {
        limit();
    }
    const auto &operation = text_at(object, "op");
    const auto comparison = std::ranges::find(comparison_names, operation);
    if (comparison != comparison_names.end()) {
        require_members(object, {"op", "left", "right"});
        return Rule::compare(static_cast<Comparison>(comparison - comparison_names.begin()),
                             parse_operand(object.at("left")), parse_operand(object.at("right")));
    }
    if (operation == "is_identifier") {
        require_members(object, {"op", "operand"});
        return Rule::is_identifier(parse_operand(object.at("operand")));
    }
    if (operation == "matches_regex") {
        require_members(object, {"op", "operand", "pattern"});
        if (++budget.patterns > max_patterns) {
            limit();
        }
        return Rule::matches_regex(parse_operand(object.at("operand")), text_at(object, "pattern"));
    }
    if (operation == "in" || operation == "not_in") {
        require_members(object, {"op", "operand", "choices"});
        std::vector<Value> choices;
        for (const auto &choice : array_at(object, "choices")) {
            choices.push_back(parse_literal(choice));
        }
        auto operand = parse_operand(object.at("operand"));
        return operation == "in" ? Rule::in(std::move(operand), std::move(choices))
                                 : Rule::not_in(std::move(operand), std::move(choices));
    }
    if (operation == "all_of" || operation == "any_of") {
        require_members(object, {"op", "rules"});
        std::vector<Rule> children;
        for (const auto &child : array_at(object, "rules")) {
            children.push_back(parse_rule(child, depth + 1, budget));
        }
        return operation == "all_of" ? Rule::all_of(std::move(children))
                                     : Rule::any_of(std::move(children));
    }
    if (operation == "not") {
        require_members(object, {"op", "rule"});
        return Rule::negate(parse_rule(object.at("rule"), depth + 1, budget));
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

InvalidRule::InvalidRule(ErrorCode code, std::string message)
    : std::runtime_error(std::move(message)), code_(code) {}

ErrorCode InvalidRule::code() const noexcept {
    return code_;
}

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

Rule Rule::from_json(std::string_view json) {
    if (json.size() > max_json_bytes) {
        limit();
    }
    if (json.starts_with("\xef\xbb\xbf") || json.find('\0') != std::string_view::npos ||
        !valid_utf8(json)) {
        throw InvalidRule(ErrorCode::malformed_json, "validator JSON must be UTF-8 without BOM");
    }
    std::vector<std::set<std::string>> object_keys;
    const auto inspect = [&](int depth, Json::parse_event_t event, Json &value) {
        if (depth > static_cast<int>(max_depth * 2 + 4)) {
            limit();
        }
        if (event == Json::parse_event_t::object_start) {
            object_keys.emplace_back();
        } else if (event == Json::parse_event_t::object_end) {
            object_keys.pop_back();
        } else if (event == Json::parse_event_t::key &&
                   !object_keys.back().insert(value.get_ref<const std::string &>()).second) {
            throw InvalidRule(ErrorCode::malformed_json, "duplicate JSON object key");
        } else if (event == Json::parse_event_t::value && value.is_number()) {
            throw InvalidRule(ErrorCode::malformed_json, "validator JSON has no untyped numbers");
        }
        return true;
    };
    try {
        auto tree = Json::parse(json.begin(), json.end(), inspect);
        ParseBudget budget;
        return parse_rule(tree, 1, budget);
    } catch (const Json::exception &error) {
        throw InvalidRule(ErrorCode::malformed_json, error.what());
    }
}

std::string Rule::to_json() const {
    auto json = rule_json(Node::get(*this)).dump();
    if (json.size() > max_json_bytes) {
        limit();
    }
    return json;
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
