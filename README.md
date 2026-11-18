# gyldan-validator

C++23 schema validation for GyldanDB. The current deliverable is the
[draft validator spec](dev-docs/VALIDATOR_SYNTAX.md), targeting alpha on
`main`.

This library will own the rule tree, its JSON codec, and evaluation.
Core will expose rules in property definitions. Engine will resolve field
references during schema installation and supply pending field values
during evaluation. The library will accept those values through its
evaluation interface and stay independent of Core, Engine, and Shared.

The Core Python test provider can implement the same rule semantics in
Python. Both evaluators will use the same conformance cases.
