#include "primitives.h"

#include "gyldan/validator/validator.h"
#include "xid_15_1.inc"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <limits>
#include <utility>

#include <re2/re2.h>
#include <utf8proc.h>

namespace gyldan::validator {

InvalidRule::InvalidRule(ErrorCode code, std::string message)
    : std::runtime_error(std::move(message)), code_(code) {}

ErrorCode InvalidRule::code() const noexcept {
    return code_;
}

} // namespace gyldan::validator

namespace gyldan::validator::detail {
namespace {

bool next_scalar(std::string_view &text, utf8proc_int32_t &scalar) {
    const auto length = static_cast<utf8proc_ssize_t>(std::min(text.size(), std::size_t{4}));
    const auto count =
        utf8proc_iterate(reinterpret_cast<const utf8proc_uint8_t *>(text.data()), length, &scalar);
    if (count <= 0) {
        return false;
    }
    text.remove_prefix(static_cast<std::size_t>(count));
    return true;
}

bool in_ranges(utf8proc_int32_t scalar, const auto &ranges) {
    const auto range =
        std::lower_bound(ranges.begin(), ranges.end(), scalar,
                         [](const auto &entry, auto value) { return entry.second < value; });
    return range != ranges.end() && range->first <= scalar;
}

bool contains_byte_matcher(std::string_view pattern) {
    for (std::size_t i = 0; i + 1 < pattern.size(); ++i) {
        if (pattern[i] == '\\') {
            const char token = pattern[++i];
            if (token == 'C') {
                return true;
            }
            if (token == 'Q') {
                const auto end = pattern.find("\\E", i + 1);
                if (end == std::string_view::npos) {
                    return false;
                }
                i = end + 1;
            }
        }
    }
    return false;
}

re2::RE2::Options regex_options() {
    re2::RE2::Options options;
    options.set_log_errors(false);
    options.set_max_mem(2 * 1024 * 1024);
    return options;
}

} // namespace

class Regex {
  public:
    explicit Regex(std::string_view pattern)
        : value(re2::StringPiece(pattern.data(), pattern.size()), regex_options()) {}

    re2::RE2 value;
};

bool valid_utf8(std::string_view text) {
    while (!text.empty()) {
        utf8proc_int32_t scalar = 0;
        if (!next_scalar(text, scalar)) {
            return false;
        }
    }
    return true;
}

bool identifier(std::string_view text) {
    constexpr std::array<std::string_view, 35> keywords{
        "False", "None",     "True",  "and",    "as",   "assert", "async",  "await",    "break",
        "class", "continue", "def",   "del",    "elif", "else",   "except", "finally",  "for",
        "from",  "global",   "if",    "import", "in",   "is",     "lambda", "nonlocal", "not",
        "or",    "pass",     "raise", "return", "try",  "while",  "with",   "yield"};
    if (text.empty() || std::binary_search(keywords.begin(), keywords.end(), text)) {
        return false;
    }
    auto cursor = text;
    utf8proc_int32_t scalar = 0;
    if (!next_scalar(cursor, scalar)) {
        return false;
    }
    if (scalar != '_' && !in_ranges(scalar, xid_start)) {
        return false;
    }
    while (!cursor.empty()) {
        if (!next_scalar(cursor, scalar) || !in_ranges(scalar, xid_continue)) {
            return false;
        }
    }
    if (text.size() > static_cast<std::size_t>(std::numeric_limits<utf8proc_ssize_t>::max())) {
        return false;
    }
    utf8proc_uint8_t *bytes = nullptr;
    constexpr auto options =
        static_cast<utf8proc_option_t>(UTF8PROC_STABLE | UTF8PROC_COMPAT | UTF8PROC_COMPOSE);
    const auto length = utf8proc_map(reinterpret_cast<const utf8proc_uint8_t *>(text.data()),
                                     static_cast<utf8proc_ssize_t>(text.size()), &bytes, options);
    const std::unique_ptr<utf8proc_uint8_t, decltype(&std::free)> owner(bytes, &std::free);
    if (length == UTF8PROC_ERROR_NOMEM) {
        throw std::bad_alloc();
    }
    return length >= 0 && text == std::string_view(reinterpret_cast<const char *>(bytes),
                                                   static_cast<std::size_t>(length));
}

std::shared_ptr<const Regex> compile_regex(std::string_view pattern) {
    if (pattern.size() > 4096) {
        throw InvalidRule(ErrorCode::limit_exceeded, "regex pattern exceeds 4096 bytes");
    }
    if (!valid_utf8(pattern) || contains_byte_matcher(pattern)) {
        throw InvalidRule(ErrorCode::invalid_pattern, "regex must be UTF-8 and cannot use \\C");
    }
    auto regex = std::make_shared<const Regex>(pattern);
    if (!regex->value.ok()) {
        const auto code = regex->value.error_code() == re2::RE2::ErrorPatternTooLarge
                              ? ErrorCode::limit_exceeded
                              : ErrorCode::invalid_pattern;
        throw InvalidRule(code, regex->value.error());
    }
    return regex;
}

bool full_match(const Regex &regex, std::string_view text) {
    return re2::RE2::FullMatch(re2::StringPiece(text.data(), text.size()), regex.value);
}

} // namespace gyldan::validator::detail

// The Python evaluator owns its AST and comparisons. These entry points give
// it the exact same regex and Unicode primitives as the C++ evaluator.
using gyldan::validator::detail::Regex;
using RegexHandle = std::shared_ptr<const Regex>;

extern "C" {

GYLDAN_VALIDATOR_API int gyldan_validator_identifier(const char *text, std::size_t size) noexcept {
    try {
        return gyldan::validator::detail::identifier({text, size}) ? 1 : 0;
    } catch (...) {
        return -1;
    }
}

GYLDAN_VALIDATOR_API void *gyldan_validator_regex_compile(const char *pattern, std::size_t size,
                                                          int *status) noexcept {
    using gyldan::validator::ErrorCode;
    using gyldan::validator::InvalidRule;
    try {
        auto value = gyldan::validator::detail::compile_regex({pattern, size});
        *status = 0;
        return new RegexHandle(std::move(value));
    } catch (const InvalidRule &error) {
        *status = error.code() == ErrorCode::limit_exceeded ? 2 : 1;
    } catch (...) {
        *status = -1;
    }
    return nullptr;
}

GYLDAN_VALIDATOR_API int gyldan_validator_regex_full_match(const void *regex, const char *text,
                                                           std::size_t size) noexcept {
    try {
        return gyldan::validator::detail::full_match(**static_cast<const RegexHandle *>(regex),
                                                     {text, size})
                   ? 1
                   : 0;
    } catch (...) {
        return -1;
    }
}

GYLDAN_VALIDATOR_API void gyldan_validator_regex_release(void *regex) noexcept {
    delete static_cast<RegexHandle *>(regex);
}

} // extern "C"
