#pragma once

#include <memory>
#include <string_view>

namespace gyldan::validator::detail {

class Regex;

bool valid_utf8(std::string_view text);
bool identifier(std::string_view text);
std::shared_ptr<const Regex> compile_regex(std::string_view pattern);
bool full_match(const Regex &regex, std::string_view text);

} // namespace gyldan::validator::detail
