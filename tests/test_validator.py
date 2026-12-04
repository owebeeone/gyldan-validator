import json
from pathlib import Path
import struct
import sys
import unittest

from gyldan_validator import BigInteger, Domain, InvalidRule, MISSING, Reference, Result, Rule
from gyldan_validator import field, literal, value


FIXTURES = json.loads(Path(sys.argv.pop()).read_text(encoding="utf-8"))
START = "fb7a6a85-d03f-4535-a069-1ddcf13786f5"


def fixture_value(node):
    kind = node["type"]
    data = node.get("data")
    if kind == "integer":
        return int(data)
    if kind == "bigint":
        return BigInteger(data)
    if kind == "reference":
        return Reference(data)
    if kind == "bytes":
        return bytes(data)
    if kind == "real":
        return struct.unpack(">d", bytes.fromhex(data))[0]
    return data


class ValidatorTest(unittest.TestCase):
    def test_shared_evaluation(self):
        for test in FIXTURES["evaluate"]:
            with self.subTest(test["name"]):
                rule = Rule.from_json(json.dumps(test["rule"]))
                self.assertEqual(json.loads(rule.to_json()), test["rule"])
                slots = {key: fixture_value(item) for key, item in test["fields"].items()}
                result = rule.evaluate(fixture_value(test["self"]), lambda key: slots.get(key, MISSING))
                self.assertEqual(result.value, test["expect"])

    def test_shared_rejections(self):
        for test in FIXTURES["reject"]:
            with self.subTest(test["name"]):
                with self.assertRaises(InvalidRule) as error:
                    Rule.from_json(test["wire"])
                self.assertEqual(error.exception.code, test["expect"])

    def test_builder_field_binding(self):
        unresolved = value >= field("start")
        with self.assertRaises(InvalidRule):
            unresolved.to_json()
        bound = unresolved.bind(lambda name: {"start": START}.get(name))
        self.assertEqual(bound.fields(), (START,))
        bound.check_types(Domain.NUMBER, lambda key: {START: Domain.INTEGER}.get(key))
        self.assertIs(bound.evaluate(7, lambda key: 5), Result.PASS)
        self.assertIs(bound.evaluate(3, lambda key: 5), Result.FAIL)
        self.assertIs(bound.evaluate(7, lambda key: MISSING), Result.INDETERMINATE)
        self.assertIn("$self", bound.to_json())
        self.assertNotIn("start", bound.to_json())

    def test_python_composition(self):
        with self.assertRaises(TypeError):
            bool(value >= 5)
        with self.assertRaises(TypeError):
            0 <= value <= 10
        with self.assertRaises(TypeError):
            value in [1, 2]
        self.assertIs(((literal(0) <= value) & (value <= 10)).evaluate(4), Result.PASS)
        self.assertIs((value.not_in([1, 2]) | (value == 1)).evaluate(2), Result.FAIL)

    def test_all_branches_checked_at_installation(self):
        rule = Rule.all_of() | value.is_identifier()
        with self.assertRaises(InvalidRule) as error:
            rule.check_types(Domain.NUMBER)
        self.assertEqual(error.exception.code, "incompatible_types")

    def test_byte_length_builder_types(self):
        rule = value.byte_length(min=0, max=2)
        rule.check_types(Domain.BYTES)
        for incompatible, domain in ((rule, Domain.TEXT), (value.matches_regex(".*"), Domain.BYTES)):
            with self.assertRaises(InvalidRule) as error:
                incompatible.check_types(domain)
            self.assertEqual(error.exception.code, "incompatible_types")
        for bounds in ({}, {"min": -1}, {"max": True}, {"min": 3, "max": 2}):
            with self.assertRaises(InvalidRule) as error:
                value.byte_length(**bounds)
            self.assertEqual(error.exception.code, "invalid_rule")

    def test_depth_limit(self):
        deep = Rule.all_of()
        for _ in range(63):
            deep = ~deep
        self.assertIs(Rule.from_json(deep.to_json()).evaluate(None), Result.FAIL)
        with self.assertRaises(InvalidRule) as error:
            ~deep
        self.assertEqual(error.exception.code, "limit_exceeded")

    def test_regex_limits(self):
        leaf = value.matches_regex("a")
        with self.assertRaises(InvalidRule) as error:
            Rule.all_of(*([leaf] * 65))
        self.assertEqual(error.exception.code, "limit_exceeded")
        with self.assertRaises(InvalidRule) as error:
            value.matches_regex("a" * 4097)
        self.assertEqual(error.exception.code, "limit_exceeded")


if __name__ == "__main__":
    unittest.main()
