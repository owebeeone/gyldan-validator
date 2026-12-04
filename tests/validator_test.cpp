#include "gyldan/validator/validator.h"

#include <bit>
#include <fstream>
#include <iostream>
#include <limits>

#include <nlohmann/json.hpp>

namespace {
using namespace gyldan::validator;
using Json = nlohmann::json;

void require(bool found, std::string_view message) {
    if (!found) {
        throw std::runtime_error(std::string(message));
    }
}

Value fixture_value(const Json &node) {
    const auto kind = node.at("type").get<std::string>();
    if (kind == "null") {
        return Null{};
    }
    const auto &data = node.at("data");
    if (kind == "text") {
        return data.get<std::string>();
    }
    if (kind == "bytes") {
        return data.get<Bytes>();
    }
    if (kind == "boolean") {
        return data.get<bool>();
    }
    if (kind == "reference") {
        return Reference{data.is_null() ? std::nullopt : std::optional(data.get<std::string>())};
    }
    if (kind == "integer") {
        return static_cast<std::int64_t>(std::stoll(data.get<std::string>()));
    }
    if (kind == "bigint") {
        return BigInteger{data.get<std::string>()};
    }
    if (kind == "real") {
        return std::bit_cast<double>(
            static_cast<std::uint64_t>(std::stoull(data.get<std::string>(), nullptr, 16)));
    }
    throw std::runtime_error("unknown fixture value");
}

std::string_view outcome(Result result) {
    if (result == Result::pass) {
        return "pass";
    }
    return result == Result::fail ? "fail" : "indeterminate";
}

std::string_view error_name(ErrorCode code) {
    switch (code) {
    case ErrorCode::malformed_json:
        return "malformed_json";
    case ErrorCode::invalid_rule:
        return "invalid_rule";
    case ErrorCode::invalid_literal:
        return "invalid_literal";
    case ErrorCode::invalid_pattern:
        return "invalid_pattern";
    case ErrorCode::limit_exceeded:
        return "limit_exceeded";
    case ErrorCode::unknown_field:
        return "unknown_field";
    case ErrorCode::incompatible_types:
        return "incompatible_types";
    }
    throw std::runtime_error("unknown fixture error");
}

void conformance(const Json &fixtures) {
    for (const auto &test : fixtures.at("evaluate")) {
        const auto label = test.at("name").get<std::string>();
        const auto &json = test.at("rule");
        const auto rule = Rule::from_json(json.dump());
        require(rule.to_json() == json.dump(), label + ": stable JSON round trip");
        const auto &fields = test.at("fields");
        const auto find = [&](std::string_view id) -> std::optional<Value> {
            const auto member = fields.find(id);
            return member == fields.end() ? std::nullopt : std::optional(fixture_value(*member));
        };
        const auto self = fixture_value(test.at("self"));
        require(outcome(rule.evaluate(self, find)) == test.at("expect").get<std::string>(), label);
    }
    for (const auto &test : fixtures.at("reject")) {
        const auto label = test.at("name").get<std::string>();
        bool refused = false;
        try {
            static_cast<void>(Rule::from_json(test.at("wire").get<std::string>()));
        } catch (const InvalidRule &error) {
            require(error_name(error.code()) == test.at("expect").get<std::string>(), label);
            refused = true;
        }
        require(refused, label + ": codec accepted invalid rule");
    }
}

void codec_boundaries() {
    std::string text;
    for (char control = 0; control < ' '; ++control) {
        text += control;
    }
    text += "\"\\/\x7f\xc3\xa9\xf0\x9f\x98\x80";
    const auto rule = Rule::compare(Comparison::eq, Self{}, Value{text});
    const Json expected = {
        {"left", {{"kind", "$self"}}},
        {"op", "eq"},
        {"right", {{"kind", "literal"}, {"type", "text"}, {"data", text}}},
    };
    require(rule.to_json() == expected.dump(), "escaping and UTF-8 match the wire format");
    require(Rule::from_json(rule.to_json()).evaluate(text) == Result::pass,
            "escaped text survives parsing");

    const auto rejected = [](std::string_view text, ErrorCode expected) {
        try {
            static_cast<void>(Rule::from_json(text));
        } catch (const InvalidRule &error) {
            return error.code() == expected;
        }
        return false;
    };
    require(rejected(R"({"op":"all_of","\u006fp":"any_of","rules":[]})", ErrorCode::malformed_json),
            "escaped duplicate keys are rejected");
    require(rejected(R"({"unknown":)" + std::string(100000, '9') + "}", ErrorCode::malformed_json),
            "raw number in an unknown member is rejected");
    require(rejected(std::string(140, '[') + std::string(140, ']'), ErrorCode::limit_exceeded),
            "JSON nesting limit");
    require(rejected(std::string(1024 * 1024 + 1, ' '), ErrorCode::limit_exceeded),
            "JSON byte limit");
}

void typed_api() {
    const Field source{"fb7a6a85-d03f-4535-a069-1ddcf13786f5"};
    const auto order = Rule::compare(Comparison::ge, Self{}, source);
    require(order.fields() == std::vector{source.property_id}, "field dependencies");
    order.check_types(Domain::number, [&](std::string_view id) -> std::optional<Domain> {
        return id == source.property_id ? std::optional(Domain::integer) : std::nullopt;
    });
    require(order.evaluate(std::int64_t{4}, [](auto) { return Value{std::int64_t{7}}; }) ==
                Result::fail,
            "field callback was used");
    const auto invalid = Rule::any_of({Rule::all_of({}), Rule::is_identifier(Self{})});
    bool rejected = false;
    try {
        invalid.check_types(Domain::number);
    } catch (const InvalidRule &error) {
        rejected = error.code() == ErrorCode::incompatible_types;
    }
    require(rejected, "installation checks all children");
    const auto byte_count = Rule::byte_length(Self{}, 0, 2);
    byte_count.check_types(Domain::bytes);
    require(byte_count.evaluate(Bytes{0, 255}) == Result::pass, "byte length includes both bounds");
    rejected = false;
    try {
        Rule::matches_regex(Self{}, ".*").check_types(Domain::bytes);
    } catch (const InvalidRule &error) {
        rejected = error.code() == ErrorCode::incompatible_types;
    }
    require(rejected, "regex is unavailable for bytes");
    auto deep = Rule::all_of({});
    for (int i = 0; i < 63; ++i) {
        deep = Rule::negate(std::move(deep));
    }
    require(Rule::from_json(deep.to_json()).evaluate(Null{}) == Result::fail, "maximum depth");
    rejected = false;
    try {
        static_cast<void>(Rule::negate(std::move(deep)));
    } catch (const InvalidRule &error) {
        rejected = error.code() == ErrorCode::limit_exceeded;
    }
    require(rejected, "builder depth limit");
    rejected = false;
    try {
        const auto leaf = Rule::matches_regex(Self{}, "a");
        static_cast<void>(Rule::all_of(std::vector<Rule>(65, leaf)));
    } catch (const InvalidRule &error) {
        rejected = error.code() == ErrorCode::limit_exceeded;
    }
    require(rejected, "regex count limit");
    rejected = false;
    try {
        static_cast<void>(Rule::matches_regex(Self{}, std::string(4097, 'a')));
    } catch (const InvalidRule &error) {
        rejected = error.code() == ErrorCode::limit_exceeded;
    }
    require(rejected, "regex pattern byte limit");
}

} // namespace

int main(int argc, const char **argv) {
    try {
        require(argc == 2, "provide conformance fixtures");
        std::ifstream input(argv[1], std::ios::binary);
        require(input.good(), "open conformance fixtures");
        conformance(Json::parse(input));
        codec_boundaries();
        typed_api();
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
