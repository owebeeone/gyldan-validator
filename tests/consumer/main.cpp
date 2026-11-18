#include <gyldan/validator/validator.h>

int main() {
    using namespace gyldan::validator;
    return Rule::is_identifier(Self{}).evaluate(std::string("start")) == Result::pass ? 0 : 1;
}
