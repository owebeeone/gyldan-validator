"""Build, serialize and evaluate Gyldan validator expressions."""

from dataclasses import dataclass
from enum import Enum
import json
import math
import operator
import re
import struct

from ._primitives import PatternError, Regex, identifier


__all__ = [
    "BigInteger", "Domain", "InvalidRule", "MISSING", "Reference", "Result", "Rule",
    "field", "literal", "value",
]

_MAX_BYTES = 1024 * 1024
_MAX_NODES = 4096
_MAX_DEPTH = 64
_MAX_PATTERNS = 64
_MAX_JSON_DEPTH = _MAX_DEPTH * 2 + 4
_OPS = {
    "eq": operator.eq, "ne": operator.ne, "lt": operator.lt,
    "le": operator.le, "gt": operator.gt, "ge": operator.ge,
}
_UUID = re.compile(r"[0-9a-f]{8}(?:-[0-9a-f]{4}){3}-[0-9a-f]{12}")
_DECIMAL = re.compile(r"0|-?[1-9][0-9]*")
_REAL_BITS = re.compile(r"[0-9a-f]{16}")


class Domain(Enum):
    TEXT = "text"
    INTEGER = "integer"
    BIGINT = "bigint"
    REAL = "real"
    NUMBER = "number"
    BOOLEAN = "boolean"
    NULL = "null"
    REFERENCE = "reference"
    ANY = "any"
    BYTES = "bytes"


class Result(Enum):
    FAIL = "fail"
    PASS = "pass"
    INDETERMINATE = "indeterminate"


class InvalidRule(ValueError):
    def __init__(self, code, explanation):
        self.code = code
        super().__init__(explanation)


def _invalid(explanation):
    raise InvalidRule("invalid_rule", explanation)


def _invalid_literal():
    raise InvalidRule("invalid_literal", "invalid typed literal")


def _limit():
    raise InvalidRule("limit_exceeded", "validator exceeds its size or depth limit")


def _valid_text(text):
    if type(text) is not str:
        return False
    try:
        text.encode("utf-8")
    except UnicodeEncodeError:
        return False
    return True


def _canonical_uuid(text):
    return type(text) is str and _UUID.fullmatch(text) is not None


def _decimal(text):
    return type(text) is str and _DECIMAL.fullmatch(text) is not None


@dataclass(frozen=True)
class BigInteger:
    decimal: str

    def __post_init__(self):
        if not _decimal(self.decimal):
            _invalid_literal()


@dataclass(frozen=True)
class Reference:
    target: object

    def __post_init__(self):
        if self.target is not None and not _canonical_uuid(self.target):
            _invalid_literal()


def _integer_decimal(number):
    # Avoid Python's configurable decimal conversion limit for BigInt.
    try:
        return str(number)
    except ValueError:
        magnitude = abs(number)
        parts = []
        while magnitude >= 10**9:
            magnitude, remainder = divmod(magnitude, 10**9)
            parts.append(f"{remainder:09d}")
        return ("-" if number < 0 else "") + str(magnitude) + "".join(reversed(parts))


def _typed_value(value, *, literal_operand=False):
    kind = type(value)
    if kind is bool:
        return value
    if kind is int:
        return value if -(1 << 63) <= value < (1 << 63) else BigInteger(_integer_decimal(value))
    if kind is float:
        if literal_operand and math.isnan(value):
            _invalid_literal()
        return value
    if kind is str and _valid_text(value):
        return value
    if value is None or kind in (BigInteger, Reference) or (kind is bytes and not literal_operand):
        return value
    _invalid_literal()


@dataclass(frozen=True, eq=False)
class Operand:
    _kind: str
    _data: object = None

    def _compare(self, operation, other):
        return Rule(operation, (self, _operand(other)))

    def eq(self, other):
        return self._compare("eq", other)

    def ne(self, other):
        return self._compare("ne", other)

    def lt(self, other):
        return self._compare("lt", other)

    def le(self, other):
        return self._compare("le", other)

    def gt(self, other):
        return self._compare("gt", other)

    def ge(self, other):
        return self._compare("ge", other)

    __eq__ = eq
    __ne__ = ne
    __lt__ = lt
    __le__ = le
    __gt__ = gt
    __ge__ = ge
    __hash__ = None

    def is_identifier(self):
        return Rule("is_identifier", (self,))

    def matches_regex(self, pattern):
        if not _valid_text(pattern):
            raise InvalidRule("invalid_pattern", "regex pattern must be UTF-8 text")
        return Rule("matches_regex", (self, pattern, _compile_regex(pattern)), _patterns=1)

    def byte_length(self, *, min=None, max=None):
        """Require a byte count within the supplied inclusive bounds."""
        for bound in (min, max):
            if bound is not None and (type(bound) is not int or not 0 <= bound < 1 << 64):
                _invalid("byte length bounds must be unsigned 64-bit integers")
        if (min is None and max is None) or (min is not None and max is not None and min > max):
            _invalid("byte length requires one or two ordered bounds")
        return Rule("byte_length", (self, min, max))

    def in_(self, choices):
        return self._membership("in", choices)

    def not_in(self, choices):
        return self._membership("not_in", choices)

    def _membership(self, operation, choices):
        if not isinstance(choices, (tuple, list)):
            _invalid("membership choices must be a list or tuple")
        if len(choices) > _MAX_NODES:
            _limit()
        return Rule(operation, (self, tuple(_typed_value(x, literal_operand=True) for x in choices)))


value = Operand("$self")


def field(name):
    """Refer to a named scalar property. Bind names before serialization."""
    if not _valid_text(name) or not name:
        _invalid("field name must be nonempty UTF-8 text")
    return Operand("name", name)


def literal(data):
    """Build a typed literal operand. None means explicit model null."""
    return Operand("literal", _typed_value(data, literal_operand=True))


def _operand(other):
    return other if isinstance(other, Operand) else literal(other)


def _compile_regex(pattern):
    try:
        return Regex(pattern)
    except PatternError as error:
        raise InvalidRule("limit_exceeded" if error.limit else "invalid_pattern", str(error)) from error


@dataclass(frozen=True, eq=False)
class Rule:
    operation: str
    _parts: tuple
    _depth: int = 1
    _nodes: int = 1
    _patterns: int = 0

    @classmethod
    def all_of(cls, *rules):
        return cls._combine("all_of", rules)

    @classmethod
    def any_of(cls, *rules):
        return cls._combine("any_of", rules)

    @classmethod
    def negate(cls, rule):
        return cls._combine("not", (rule,))

    @classmethod
    def _combine(cls, operation, rules):
        if not all(isinstance(child, cls) for child in rules):
            _invalid("rule composition requires rule operands")
        depth = 1 + max((child._depth for child in rules), default=0)
        nodes = 1 + sum(child._nodes for child in rules)
        patterns = sum(child._patterns for child in rules)
        if depth > _MAX_DEPTH or nodes > _MAX_NODES or patterns > _MAX_PATTERNS:
            _limit()
        return cls(operation, rules, depth, nodes, patterns)

    def __bool__(self):
        raise TypeError("compose validator rules with &, | and ~")

    def __and__(self, other):
        return Rule.all_of(self, other)

    def __or__(self, other):
        return Rule.any_of(self, other)

    def __invert__(self):
        return Rule.negate(self)

    def _map_operands(self, function):
        parts = tuple(
            x._map_operands(function) if isinstance(x, Rule)
            else function(x) if isinstance(x, Operand)
            else x
            for x in self._parts
        )
        return Rule(self.operation, parts, self._depth, self._nodes, self._patterns)

    def bind(self, resolve_name):
        """Resolve field names to canonical property-definition UUID strings."""
        def resolve(operand):
            if operand._kind != "name":
                return operand
            identity = resolve_name(operand._data)
            if not _canonical_uuid(identity):
                raise InvalidRule("unknown_field", operand._data)
            return Operand("field", identity)

        return self._map_operands(resolve)

    def fields(self):
        """Return the explicit property-definition UUIDs it reads."""
        ids = set()

        def collect(operand):
            if operand._kind == "name":
                raise InvalidRule("unknown_field", operand._data)
            if operand._kind == "field":
                ids.add(operand._data)
            return operand

        self._map_operands(collect)
        return tuple(sorted(ids))

    def check_types(self, self_domain, field_domain=None):
        """Check all branches against schema types before installation."""
        _check_types(self, self_domain, field_domain)

    def evaluate(self, self_value, read_field=None):
        """Evaluate with the owner present. A callback returns MISSING for an absent field."""
        subject = _runtime_value(self_value)
        if subject is MISSING:
            return Result.INDETERMINATE
        return _evaluate(self, subject, read_field)

    def to_json(self):
        result = json.dumps(_dump_rule(self), ensure_ascii=False, separators=(",", ":"), sort_keys=True)
        if len(result.encode("utf-8")) > _MAX_BYTES:
            _limit()
        return result

    @classmethod
    def from_json(cls, document):
        if not _valid_text(document):
            raise InvalidRule("malformed_json", "validator JSON must be UTF-8 text")
        if len(document.encode("utf-8")) > _MAX_BYTES:
            _limit()
        _check_json_depth(document)
        try:
            tree = json.loads(document, object_pairs_hook=_unique,
                              parse_constant=_unexpected_number,
                              parse_float=_unexpected_number, parse_int=_unexpected_number)
        except RecursionError:
            _limit()
        except json.JSONDecodeError as error:
            raise InvalidRule("malformed_json", str(error)) from error
        _check_json(tree)
        return _parse_rule(tree, 1, _ParseBudget())


def _unexpected_number(_):
    raise InvalidRule("malformed_json", "validator JSON has no untyped numbers")


def _unique(pairs):
    result = {}
    for key, part in pairs:
        if not _valid_text(key):
            raise InvalidRule("malformed_json", "validator JSON contains an unpaired surrogate")
        if key in result:
            raise InvalidRule("malformed_json", "duplicate JSON object key")
        result[key] = part
    return result


def _check_json(tree):
    pending = [tree]
    while pending:
        node = pending.pop()
        if isinstance(node, dict):
            pending.extend(node.values())
        elif isinstance(node, list):
            pending.extend(node)
        elif isinstance(node, str) and not _valid_text(node):
            raise InvalidRule("malformed_json", "validator JSON contains an unpaired surrogate")


def _check_json_depth(document):
    # Keep the decoder bound independent of the program's recursion limit.
    depth = 0
    quoted = escaped = False
    for character in document:
        if escaped:
            escaped = False
        elif quoted:
            if character == "\\":
                escaped = True
            elif character == '"':
                quoted = False
        elif character == '"':
            quoted = True
        elif character in "[{":
            if depth > _MAX_JSON_DEPTH:
                _limit()
            depth += 1
        elif character in "]}":
            depth -= 1


_DOMAINS = {
    str: Domain.TEXT, int: Domain.INTEGER, BigInteger: Domain.BIGINT,
    float: Domain.REAL, bool: Domain.BOOLEAN, type(None): Domain.NULL,
    Reference: Domain.REFERENCE, bytes: Domain.BYTES,
}
_NUMERIC = frozenset((Domain.INTEGER, Domain.BIGINT, Domain.REAL, Domain.NUMBER))


def _domain_of(value):
    return _DOMAINS[type(value)]


def _compatible(left, right, ordered):
    if left is Domain.ANY or right is Domain.ANY:
        known = right if left is Domain.ANY else left
        return not ordered or known not in (Domain.NULL, Domain.REFERENCE, Domain.BYTES)
    if left in _NUMERIC and right in _NUMERIC:
        return True
    return left is right and (not ordered or left in (Domain.TEXT, Domain.BOOLEAN))


def _check_types(rule, self_domain, field_domain):
    def domain(operand):
        if operand._kind == "$self":
            return self_domain
        if operand._kind == "literal":
            return _domain_of(operand._data)
        known = field_domain(operand._data) if operand._kind == "field" and field_domain else None
        if not isinstance(known, Domain):
            raise InvalidRule("unknown_field", operand._data)
        return known

    def require(condition):
        if not condition:
            raise InvalidRule("incompatible_types", "incompatible validator operands")

    op, parts = rule.operation, rule._parts
    if op in _OPS:
        require(_compatible(domain(parts[0]), domain(parts[1]), op not in ("eq", "ne")))
    elif op in ("is_identifier", "matches_regex"):
        require(domain(parts[0]) in (Domain.TEXT, Domain.ANY))
    elif op == "byte_length":
        require(domain(parts[0]) in (Domain.BYTES, Domain.ANY))
    elif op in ("in", "not_in"):
        subject = domain(parts[0])
        for choice in parts[1]:
            require(_compatible(subject, _domain_of(choice), False))
    else:
        for child in parts:
            _check_types(child, self_domain, field_domain)


def _sign(left, right):
    return (left > right) - (left < right)


def _decimal_order(left, right):
    left_negative, right_negative = left.startswith("-"), right.startswith("-")
    if left_negative != right_negative:
        return -1 if left_negative else 1
    answer = _sign(len(left), len(right)) or _sign(left, right)
    return -answer if left_negative else answer


def _integer_order(integer, real):
    if math.isinf(real):
        return 1 if real < 0 else -1
    cut = int(real)
    return _decimal_order(integer, str(cut)) or _sign(cut, real)


def _number_order(left, right):
    if type(left) is float and math.isnan(left) or type(right) is float and math.isnan(right):
        return None
    if type(left) is not BigInteger and type(right) is not BigInteger:
        return _sign(left, right)
    if type(left) is BigInteger:
        if type(right) is float:
            return _integer_order(left.decimal, right)
        return _decimal_order(left.decimal, right.decimal if type(right) is BigInteger else str(right))
    return -_number_order(right, left)


def _result(okay):
    return Result.PASS if okay else Result.FAIL


def _invert(result):
    return result if result is Result.INDETERMINATE else _result(result is Result.FAIL)


def _compare(op, left, right):
    kind = _domain_of(left)
    if not _compatible(kind, _domain_of(right), op not in ("eq", "ne")):
        return Result.INDETERMINATE
    if kind in _NUMERIC:
        order = _number_order(left, right)
        return Result.INDETERMINATE if order is None else _result(_OPS[op](order, 0))
    return _result(_OPS[op](left, right))


MISSING = object()


def _runtime_value(value):
    if value is MISSING:
        return MISSING
    try:
        return _typed_value(value)
    except InvalidRule:
        return MISSING


def _evaluate(rule, self_value, read_field):
    def read(operand):
        if operand._kind == "$self":
            return self_value
        if operand._kind == "literal":
            return operand._data
        if operand._kind != "field":
            raise InvalidRule("unknown_field", operand._data)
        return _runtime_value(read_field(operand._data)) if read_field else MISSING

    op, parts = rule.operation, rule._parts
    if op in _OPS:
        left, right = read(parts[0]), read(parts[1])
        return Result.INDETERMINATE if left is MISSING or right is MISSING else _compare(op, left, right)
    if op in ("is_identifier", "matches_regex"):
        subject = read(parts[0])
        if type(subject) is not str:
            return Result.INDETERMINATE
        return _result(identifier(subject) if op == "is_identifier" else parts[2].full_match(subject))
    if op == "byte_length":
        operand, minimum, maximum = parts
        subject = read(operand)
        if type(subject) is not bytes:
            return Result.INDETERMINATE
        length = len(subject)
        return _result((minimum is None or minimum <= length) and
                       (maximum is None or length <= maximum))
    if op == "not":
        return _invert(_evaluate(parts[0], self_value, read_field))
    if op in ("in", "not_in"):
        subject = read(parts[0])
        if subject is MISSING or type(subject) is float and math.isnan(subject):
            return Result.INDETERMINATE
        states = (_compare("eq", subject, choice) for choice in parts[1])
        combined = _combine(states, False)
        return _invert(combined) if op == "not_in" else combined
    return _combine((_evaluate(child, self_value, read_field) for child in parts), op == "all_of")


def _combine(states, all_of):
    decisive = Result.FAIL if all_of else Result.PASS
    unknown = False
    for state in states:
        if state is decisive:
            return decisive
        unknown |= state is Result.INDETERMINATE
    return Result.INDETERMINATE if unknown else _result(all_of)


def _dump_literal(data):
    kind = _domain_of(data)
    out = {"kind": "literal", "type": kind.value}
    if kind is Domain.NULL:
        return out
    if kind is Domain.INTEGER:
        data = str(data)
    elif kind is Domain.BIGINT:
        data = data.decimal
    elif kind is Domain.REAL:
        data = struct.pack(">d", data).hex()
    elif kind is Domain.REFERENCE:
        data = data.target
    elif kind is Domain.BYTES:
        _invalid_literal()
    out["data"] = data
    return out


def _dump_operand(operand):
    if operand._kind == "$self":
        return {"kind": "$self"}
    if operand._kind == "field":
        return {"kind": "field", "property_id": operand._data}
    if operand._kind == "literal":
        return _dump_literal(operand._data)
    raise InvalidRule("unknown_field", operand._data)


def _dump_rule(rule):
    op, parts = rule.operation, rule._parts
    out = {"op": op}
    if op in _OPS:
        out.update(left=_dump_operand(parts[0]), right=_dump_operand(parts[1]))
    elif op in ("is_identifier", "matches_regex", "in", "not_in"):
        out["operand"] = _dump_operand(parts[0])
        if op == "matches_regex":
            out["pattern"] = parts[1]
        elif op in ("in", "not_in"):
            out["choices"] = [_dump_literal(choice) for choice in parts[1]]
    elif op == "byte_length":
        operand, minimum, maximum = parts
        out["operand"] = _dump_operand(operand)
        if minimum is not None:
            out["min"] = str(minimum)
        if maximum is not None:
            out["max"] = str(maximum)
    elif op == "not":
        out["rule"] = _dump_rule(parts[0])
    else:
        out["rules"] = [_dump_rule(child) for child in parts]
    return out


def _members(node, *names):
    if type(node) is not dict or node.keys() != set(names):
        _invalid("rule object has incorrect members")


def _string(node, key):
    if type(node) is not dict or not _valid_text(node.get(key)):
        _invalid("expected a string member: " + key)
    return node[key]


def _array(node, key):
    parts = node[key]
    if type(parts) is not list:
        _invalid("expected a rule array")
    if len(parts) > _MAX_NODES:
        _limit()
    return parts


def _parse_literal(node):
    if _string(node, "kind") != "literal":
        _invalid("expected a literal operand")
    kind = _string(node, "type")
    if kind == "null":
        _members(node, "kind", "type")
        return None
    _members(node, "kind", "type", "data")
    data = node["data"]
    if kind == "boolean" and type(data) is bool:
        return data
    if kind == "reference" and (data is None or _canonical_uuid(data)):
        return Reference(data)
    if kind == "text" and _valid_text(data):
        return data
    if kind == "bigint" and _decimal(data):
        return BigInteger(data)
    if kind == "integer" and type(data) is str and len(data) <= 20 and _decimal(data):
        number = int(data)
        if -(1 << 63) <= number < (1 << 63):
            return number
    if kind == "real" and type(data) is str and _REAL_BITS.fullmatch(data):
        real = struct.unpack(">d", bytes.fromhex(data))[0]
        if not math.isnan(real):
            return real
    _invalid_literal()


def _parse_operand(node):
    kind = _string(node, "kind")
    if kind == "$self":
        _members(node, "kind")
        return value
    if kind == "field":
        _members(node, "kind", "property_id")
        identity = _string(node, "property_id")
        if not _canonical_uuid(identity):
            _invalid("field operand requires a canonical property UUID")
        return Operand("field", identity)
    return literal(_parse_literal(node))


def _parse_byte_length_bound(node, key):
    if key not in node:
        return None
    bound = _string(node, key)
    if len(bound) > 20 or not _decimal(bound) or bound.startswith("-"):
        _invalid("invalid byte length bound")
    return int(bound)


@dataclass
class _ParseBudget:
    nodes: int = 0
    patterns: int = 0


def _parse_rule(node, depth, budget):
    budget.nodes += 1
    if depth > _MAX_DEPTH or budget.nodes > _MAX_NODES:
        _limit()
    op = _string(node, "op")
    if op in _OPS:
        _members(node, "op", "left", "right")
        return _parse_operand(node["left"])._compare(op, _parse_operand(node["right"]))
    if op == "is_identifier":
        _members(node, "op", "operand")
        return _parse_operand(node["operand"]).is_identifier()
    if op == "matches_regex":
        _members(node, "op", "operand", "pattern")
        budget.patterns += 1
        if budget.patterns > _MAX_PATTERNS:
            _limit()
        return _parse_operand(node["operand"]).matches_regex(_string(node, "pattern"))
    if op == "byte_length":
        if "operand" not in node or node.keys() - {"op", "operand", "min", "max"}:
            _invalid("rule object has incorrect members")
        return _parse_operand(node["operand"]).byte_length(
            min=_parse_byte_length_bound(node, "min"), max=_parse_byte_length_bound(node, "max"),
        )
    if op in ("in", "not_in"):
        _members(node, "op", "operand", "choices")
        choices = [_parse_literal(choice) for choice in _array(node, "choices")]
        return _parse_operand(node["operand"])._membership(op, choices)
    if op in ("all_of", "any_of"):
        _members(node, "op", "rules")
        return Rule._combine(op, tuple(_parse_rule(item, depth + 1, budget) for item in _array(node, "rules")))
    if op == "not":
        _members(node, "op", "rule")
        return Rule.negate(_parse_rule(node["rule"], depth + 1, budget))
    _invalid("unknown validator operation")
