# Schema validator syntax

Draft for alpha on `main`. The rule set and API spelling below are
proposed. Cross-field validation uses the final pending transaction view.

## Proposed Python expression API

A property definition may carry a validator. Python builds an immutable,
inspectable expression tree using the same composition style as Query.
A leaf tests the property's value or compares it with a literal or another
field on the same instance. Boolean nodes combine rules. The schema API
passes the tree to Gyldan as data, and Core defines its meaning. The Engine
and the Python test provider evaluate it in their own languages.

```python
from gyldan_core import PropertyType
from gyldan_validator import field, value

name_rule = value.is_identifier() & value.not_in(["reserved", "internal"])
code_rule = value.matches_regex(r"[A-Z]{3}-[0-9]{4}")
quantity_rule = (value >= 0) & (value != 99)
end_rule = value >= field("start")

# The concept already defines a numeric "start" property.
concept.define_property(
    "end", PropertyType.NUMBER, required=True, validator=end_rule
)
```

The `gyldan_validator` package exports these builders. The
`define_property` call illustrates future Core Python integration.

| Python expression | Rule tree |
| --- | --- |
| `value`, `field("start")`, `literal(5)` | The property's value, another scalar field on the same instance, or a typed literal operand. |
| `value == 5`, `value != 5`, `value < 5`, `value <= 5`, `value > 5`, `value >= 5` | Comparison leaves with operations `eq`, `ne`, `lt`, `le`, `gt`, and `ge`. An operand method such as `value.ge(5)` is equivalent. |
| `value.is_identifier()`, `value.matches_regex(pattern)` | Identifier and full-string regex leaves. |
| `value.byte_length(min=1, max=32)` | Require a byte value whose length is within the inclusive bounds. Supply either bound or both. |
| `value.in_([1, 2])`, `value.not_in([1, 2])` | Membership and exclusion leaves. These take a list or tuple of literals and capture its contents when built. |
| `left & right`, `left \| right`, `~rule` | All-of, any-of and negation, also available as `Rule.all_of(*rules)`, `Rule.any_of(*rules)` and `Rule.negate(rule)`. |

The left side of a comparison is an operand. Use `literal(5)` when a
literal needs to be on the left. The right side may be an operand or a
literal. Python uses `str`, `bool`, `int`, `float`, `BigInteger`,
`Reference` and `None`. Booleans and numbers remain distinct. An
`int` outside the signed 64-bit range becomes a BigInt. Use
`BigInteger` explicitly to keep a small integer in the BigInt kind.
Inside a rule, `None` denotes explicit model null. Supply `MISSING`
from the field callback for a field with no value. The absence of a
validator is expressed by
`validator=None`.

Parenthesize comparisons when composing them, as in
`(value >= 0) & (value <= 100)`. Rule objects raise `TypeError` if
Python tries to evaluate their truth value. Use `&`, `|` and `~` for
composition and membership methods for lists of values. Python
`and`, `or`, `not`, chained comparisons such as `0 <= value <= 100`,
and Python's `in` and `not in` syntax require truth values and cannot
construct these rules.

The schema API adds the optional keyword-only `validator` argument to
the existing `define_property` call. The call accepts a completed rule
tree and validates it as part of installing the property definition.

## Passing the tree to Gyldan

At the binding boundary, pass tagged nodes and typed literals. Resolve
explicit field names against the effective schema when installing the
rule. Persist the installed tree as UTF-8 JSON with the property definition
and carry the same JSON tree in logical schema journal records. Replay
binds explicit fields by their stored property-definition UUIDs. Each
provider may cache a compiled form.

Standalone Python callers bind the named operands with
`rule.bind(resolve_name)`. Native callers construct field operands with
an already-resolved UUID. Check all operands with `check_types` at
installation and use `fields` to enumerate cross-field dependencies.

[Existing Python Query composition](../../gyldan-core-py/dev-docs/OBJECT_LAYER_API.md)

### Stored JSON

The root is one rule object. An omitted validator has no rule tree. The
`end_rule` comparison is stored as follows, with an example UUID for the
`start` property definition.

```json
{
  "op": "ge",
  "left": { "kind": "$self" },
  "right": {
    "kind": "field",
    "property_id": "fb7a6a85-d03f-4535-a069-1ddcf13786f5"
  }
}
```

The reserved tag `$self` denotes the field whose definition owns the
validator. It is never looked up as a property name. The Python
`value` builder emits this operand, without a stored name or data payload.
Each explicit field operand carries a property-definition UUID in lowercase,
hyphenated form. The owning property and referenced fields read from the
same instance.

| Node | Required JSON members |
| --- | --- |
| Comparison | `op` equal to `eq`, `ne`, `lt`, `le`, `gt` or `ge`, plus operands `left` and `right`. |
| Identifier | `op: "is_identifier"`, plus `operand`. |
| Regex | `op: "matches_regex"`, plus `operand` and a string `pattern`. |
| Byte length | `op: "byte_length"`, plus `operand` and at least one of `min` or `max`. Each bound is a canonical unsigned 64-bit integer written as a decimal string. |
| Membership | `op: "in"` or `"not_in"`, plus `operand` and a `choices` array of literal operands. |
| Composition | `op: "all_of"` or `"any_of"`, plus an ordered `rules` array of rule objects. |
| Negation | `op: "not"`, plus a single child `rule`. |
| Owning field operand | `kind: "$self"`. |
| Explicit field operand | `kind: "field"`, plus `property_id`. |
| Literal operand | `kind: "literal"`, plus `type` and the `data` member where specified below. |

| Literal type | JSON representation of `data` |
| --- | --- |
| `text` | Unicode string, using standard JSON escaping. Preserve the text without normalization. |
| `integer` | Signed 64-bit integer as a decimal string. |
| `bigint` | Arbitrary-precision signed integer as a decimal string. |
| `real` | IEEE 754 binary64 bits as a string of exactly 16 lowercase hex digits, most significant digit first. Preserve signed zero. Infinity is representable. NaN is refused at install time. |
| `boolean` | JSON `true` or `false`. |
| `null` | Omit `data`. |
| `reference` | Canonical lowercase, hyphenated UUID, or JSON `null` for a reference with no target. |

Integer strings have no leading plus or leading zeros. Zero is `"0"`.
Rule and operand objects have only the members defined for their tag.
Readers reject duplicate keys, unknown tags, missing required members and
invalid literal payloads. Object member order and JSON whitespace carry
no meaning. Array order is preserved.

## First set of rules

| Rule | Meaning |
| --- | --- |
| `is_identifier(operand)` | For text. Check the identifier grammar below. |
| `matches_regex(operand, pattern)` | For text. Require a full-string match. Compile the pattern when installing the rule. |
| `byte_length(operand, min, max)` | For bytes. Count octets, including NUL and data outside UTF-8. Use `max=0` to require an empty value. |
| `eq`, `ne`, `lt`, `le`, `gt`, `ge` | Compare two operands. Ordering uses Query's comparison rules. |
| `in`, `not_in` | Compare an operand for equality against a finite list of typed literals. An empty list contains no values. |
| `all_of`, `any_of`, `not` | Compose rules. Empty all-of succeeds and empty any-of fails. |

Use exact numeric comparison across fixed-width integers, BigInt and
floats. Preserve integer precision at the float boundary. Compare text with
text by code point and boolean with boolean, with false before true. Keep
booleans separate from numbers. Equality and membership use Query's typed
equality for the remaining kinds. A string containing digits is still text.
To forbid a particular identifier, compare with its text literal.
To forbid identifier-shaped text, negate the identifier predicate.

Reject malformed rule trees, unsupported operations, invalid patterns and
statically incompatible operands when installing the schema, even in a
branch that could be short-circuited. At evaluation an absent operand, an
incompatible dynamic operand or an unordered numeric comparison yields
an indeterminate result. Negation preserves that result. A false child
settles all-of and a true child settles any-of. If no child settles a
composition and any child is indeterminate, so is the composition. Only a
true top-level result passes. Reject NaN literals at schema installation.

Use one documented regex dialect in both providers. The proposed first
dialect is RE2 syntax in UTF-8 mode, using full-match semantics,
case-sensitive by default, with the byte matcher `\C` excluded. A
provider evaluates the same pattern language with bounded resource use.
The standalone implementations use RE2 2022-06-01. The validator accepts
at most 4,096 UTF-8 bytes per pattern and gives its RE2 instance a 2 MiB
memory budget. A rule tree accepts at most 64 regex leaves, 64 rule levels,
4,096 rule nodes, and 1 MiB of UTF-8 JSON. A membership leaf accepts at
most 4,096 choices. Format failures and resource limit failures have
distinct error codes.
[Query comparison requirements](../../gyldan-query/dev-docs/REQUIREMENTS.md)
[RE2 syntax](https://github.com/google/re2/wiki/Syntax)

## Identifier rules for record names

Apply the same identifier validator through the built-in `name` property
definition that Core shares between concepts and properties. Concept-name
uniqueness continues to apply. The proposed profile uses Python 3.13
identifier characters and hard keywords, with Unicode data pinned to
15.1. Accept underscore or an XID start character first, followed by XID
continue characters. Permit soft keywords. Require the spelling to already
be in NFKC so a stored name has the same spelling Python uses for lookup.
Reject empty names, NULs, hard keywords and text outside that profile.
Use the same pinned tables and fixtures in both providers.

Native identification uses the checked-in XID ranges from Unicode 15.1
and utf8proc 2.9.0 for normalization. Python evaluates this profile with
its own Unicode database when that database is version 15.1.0 and uses
the native primitive on other runtimes.

This is a schema rule for names. Other string properties can store NUL
unless their own validators forbid it. This alpha change carries no
legacy name or migration path.
[Core built-in definitions](../../gyldan-core/dev-docs/REQUIREMENTS.md)
[Python identifier syntax](https://docs.python.org/3.13/reference/lexical_analysis.html#identifiers)
[Unicode 15.1 identifier properties](https://www.unicode.org/Public/15.1.0/ucd/DerivedCoreProperties.txt)

## Cross-field validation and publication

Scope field references to scalar fields on the same instance in the first
version. Derived concepts can reference inherited fields through their
effective schema. Field references read values, so two validators may read
each other's fields without recursively evaluating each other.

Check value-only rules when a value is assigned. Evaluate cross-field
rules at commit against the final pending instance, including staged
writes and the transaction's captured ancestry. Schedule affected rules
when their own field or any referenced field changes, including removal.
This lets callers write `start` and `end` in either order and prevents a
change to `start` alone from bypassing the rule on `end`. An absent owner
field skips its validator. If the owner is present and a referenced
field is absent, that operand is indeterminate. Explicit null is a value.
Apply value-only rules to declared defaults when installing them. A
cross-field rule needs an instance context, and a missing field stays
missing during ordinary validation.

Use the same checks for normal writes, merges and logical journal replay.
A failed commit-time rule refuses the entire publication. Report the
instance, owning property and failed rule through a named value error.
Schema changes that rebind an operand or tighten a validator need an
activation policy for existing instances. Specify that policy and
validation across parent advances in overlay handles before exposing
general cross-field validators as a supported API.

## Acceptance cases

- Compare Python test-provider and C++ results on identical typed trees,
  including rule trees read back from schema records and replay.
- Cover Unicode names, keywords, NULs and noncanonical spellings,
  malformed regexes, full versus partial matches, exact mixed numeric
  bounds, booleans, NaNs, negation and membership.
- Update both fields in either order, change only the referenced field,
  remove a referenced field, and reject an invalid merge atomically.
- Verify the Shared Python record API for valid concept and property names.
  Verify illegal names fail at write time through both native and Python
  callers, before any truncated record could be produced.
