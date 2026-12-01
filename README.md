# gyldan-validator

C++23 and Python schema validation for GyldanDB. See the
[validator spec](dev-docs/VALIDATOR_SYNTAX.md) for the rule language and
JSON format. The target is alpha on `main`.

The standalone library owns the rule tree, JSON codec, and evaluation.
Callers resolve property names to UUIDs at installation and supply values
from a consistent pending view at evaluation. Engine integrates value-only
rules through ordinary Core property metadata. Its source build embeds
the validator as a static library. The standalone package defaults to
a shared library for C++ and Python consumers.

## Build and test

```console
cmake --workflow --preset debug
cmake --workflow --preset release
```

CMake builds `gyldan::validator`. The installed package is
`gyldan-validator`. C++ builds use `gyldan-json` from an existing target, the
workspace (or `GYLDAN_DEPENDENCY_ROOT`), or an installed CMake package.
CMake fetches pinned RE2 and utf8proc. The C++ conformance tests also use
nlohmann/json to read the fixtures and verify emitted JSON. The two evaluators
run the same conformance cases. Tests also build and run a separate installed
C++ consumer.
On Linux and macOS the `sanitize` workflow runs the C++ conformance suite
with AddressSanitizer and UndefinedBehaviorSanitizer. Debug and Release
include the Python and installed-consumer tests.

```cpp
#include <gyldan/validator/validator.h>

namespace v = gyldan::validator;

auto rule = v::Rule::compare(v::Comparison::ge, v::Self{},
                             v::Value{std::int64_t{0}});
rule.check_types(v::Domain::number);
const auto outcome = rule.evaluate(v::Value{std::int64_t{8}});
```

## Python

`python -m pip install .` builds and installs the `gyldan_validator`
package. It evaluates the rule tree in Python with a shared native library
for the pinned regex and Unicode primitives.

```python
from gyldan_validator import Domain, MISSING, field, value

start_id = "fb7a6a85-d03f-4535-a069-1ddcf13786f5"
rule = (value >= field("start")).bind({"start": start_id}.get)
rule.check_types(Domain.NUMBER, {start_id: Domain.INTEGER}.get)
outcome = rule.evaluate(8, lambda uuid: {start_id: 5}.get(uuid, MISSING))
stored_json = rule.to_json()
```
