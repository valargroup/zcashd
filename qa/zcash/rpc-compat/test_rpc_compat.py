#!/usr/bin/env python3
"""Tests for schema.py and compare.py."""
from decimal import Decimal
import json
import os
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from compare import compare, compare_schemas, compare_values, load, main  # noqa: E402
from schema import dumps, extract  # noqa: E402


def record(rid, method, result=None, error=None, phase="pre", like=None):
    out = {"id": f"{phase}/{rid}", "phase": phase, "method": method, "args": [], "params": []}
    if error is not None:
        out["error"] = error
    else:
        out["result"] = result
    if like:
        out["like"] = f"{phase}/{like}"
    return out


def run(*records):
    return {"records": list(records)}


BLOCK = {"hash": "ab" * 32, "height": 5, "valuePools": [{"id": "sapling", "chainValue": Decimal("1.5")}],
         "tx": ["cd" * 32]}


class ExtractTest(unittest.TestCase):
    def test_paths_types_and_order(self):
        schema = extract({"b": 1, "a": [{"x": "s"}, {"x": None, "y": Decimal("0.1")}], "c": True})
        self.assertEqual(schema["$"]["orders"], [["b", "a", "c"]])
        self.assertEqual(schema["$.b"]["types"], ["int"])
        self.assertEqual(schema["$.a"]["types"], ["array"])
        self.assertEqual(schema["$.a[]"]["orders"], [["x"], ["x", "y"]])
        self.assertEqual(schema["$.a[].x"]["types"], ["null", "string"])
        self.assertEqual(schema["$.a[].y"]["types"], ["number"])
        self.assertEqual(schema["$.c"]["types"], ["bool"])
        self.assertEqual((schema["$.a[].x"]["parent"], schema["$.a[].x"]["key"]), ("$.a[]", "x"))

    def test_int_and_decimal_are_different_types(self):
        self.assertNotEqual(extract(1)["$"]["types"], extract(Decimal("1.0"))["$"]["types"])

    def test_map_keys_collapse(self):
        schema = extract({"aa" * 32: {"fee": Decimal("0.1")}, "bb" * 32: {"fee": Decimal("0.2")}},
                         "getrawmempool")
        self.assertIn("$.*.fee", schema)
        self.assertEqual(schema["$"]["orders"], [])

    def test_keys_with_dots_are_quoted(self):
        schema = extract({"NU6.1": 1})
        self.assertIn('$."NU6.1"', schema)
        self.assertEqual(schema['$."NU6.1"']["key"], "NU6.1")

    def test_dumps_keeps_decimal_digits(self):
        text = dumps({"amount": Decimal("1.00000000"), "n": 3})
        self.assertEqual(text, '{"amount": 1.00000000, "n": 3}')
        self.assertEqual(json.loads(text, parse_float=Decimal)["amount"], Decimal("1.00000000"))


class SchemaCompareTest(unittest.TestCase):
    def check(self, base, new):
        return compare_schemas(extract(base), extract(new))

    def test_identical_is_clean(self):
        self.assertEqual(self.check(BLOCK, BLOCK), ([], [], []))

    def test_new_key_is_listed_not_failed(self):
        failures, added, _ = self.check({"a": 1}, {"a": 1, "b": 2})
        self.assertEqual((failures, added), ([], ["$.b"]))

    def test_removed_key_fails(self):
        failures, _, _ = self.check({"a": 1, "b": 2}, {"a": 1})
        self.assertEqual(failures, ["$: key 'b' removed"])

    def test_renamed_key_fails_and_names_the_candidate(self):
        failures, added, _ = self.check({"a": 1, "b": 2}, {"a": 1, "bb": 2})
        self.assertEqual(len(failures), 1)
        self.assertIn("renamed? new keys here: bb", failures[0])
        self.assertEqual(added, ["$.bb"])

    def test_removed_nested_key_is_reported_once(self):
        failures, _, _ = self.check({"a": {"x": {"y": 1}}}, {"a": {}})
        self.assertEqual(failures, ["$.a: key 'x' removed"])

    def test_changed_type_fails(self):
        for base, new in ((1, "1"), (1, Decimal("1")), ({"a": 1}, [1]), (True, 1), (1, None)):
            failures, _, _ = self.check({"k": base}, {"k": new})
            self.assertEqual(len(failures), 1, (base, new))
            self.assertIn("$.k: type", failures[0])

    def test_reordered_keys_fail(self):
        failures, _, _ = self.check({"a": 1, "b": 2, "c": 3}, {"b": 2, "a": 1, "c": 3})
        self.assertEqual(failures, ["$: key 'b' now comes before 'a'"])

    def test_new_key_in_the_middle_keeps_order(self):
        self.assertEqual(self.check({"a": 1, "c": 3}, {"a": 1, "b": 2, "c": 3})[0], [])

    def test_order_inside_array_elements(self):
        failures, _, _ = self.check([{"a": 1, "b": 2}], [{"b": 2, "a": 1}])
        self.assertEqual(failures, ["$[]: key 'b' now comes before 'a'"])

    def test_empty_array_is_a_note(self):
        failures, added, notes = self.check({"v": [{"a": 1}]}, {"v": []})
        self.assertEqual((failures, added), ([], []))
        self.assertEqual(notes, ["$.v[]: not observed in the candidate"])


class ValueCompareTest(unittest.TestCase):
    def values(self, base, new, method=""):
        return compare_values(base, new, method, extract(base, method))

    def test_volatile_values_are_masked(self):
        other = dict(BLOCK, hash="ef" * 32, tx=["01" * 32])
        self.assertEqual(self.values(BLOCK, other), ([], []))

    def test_deterministic_value_must_match(self):
        mismatches, _ = self.values(BLOCK, dict(BLOCK, height=6))
        self.assertEqual(mismatches, ["$.height: 5 is now 6"])

    def test_addresses_in_strings_are_masked(self):
        a = {"asm": "OP_DUP OP_HASH160 " + "11" * 20 + " OP_EQUALVERIFY", "addr": "tmYPcgVaKVDT7mHHhABoR6q9ngvYuHMjKgC"}
        b = {"asm": "OP_DUP OP_HASH160 " + "22" * 20 + " OP_EQUALVERIFY", "addr": "tmVwRbujjNjsGgQkMdxp4ko2KKAMEDaaaaa"}
        self.assertEqual(self.values(a, b), ([], []))

    def test_arrays_compare_as_multisets(self):
        a = [{"amount": Decimal("1"), "txid": "aa" * 32}, {"amount": Decimal("2"), "txid": "bb" * 32}]
        b = [{"amount": Decimal("2"), "txid": "cc" * 32}, {"amount": Decimal("1"), "txid": "dd" * 32}]
        self.assertEqual(self.values(a, b), ([], []))
        mismatches, _ = self.values(a, b[:1])
        self.assertEqual(mismatches, ["$: 2 elements, now 1"])
        mismatches, _ = self.values(a, [b[0], dict(b[1], amount=Decimal("3"))])
        self.assertEqual(len(mismatches), 1)

    def test_added_keys_in_array_elements_do_not_change_values(self):
        a = [{"amount": Decimal("1")}]
        self.assertEqual(self.values(a, [{"amount": Decimal("1"), "new": 7}]), ([], []))

    def test_trailing_zeros_do_not_matter(self):
        self.assertEqual(self.values({"v": Decimal("1.50000000")}, {"v": Decimal("1.5")}), ([], []))

    def test_entries_with_ids_compare_by_id(self):
        base = [{"id": "sapling", "chainValue": Decimal("1")}, {"id": "orchard", "chainValue": Decimal("2")}]
        new = [{"id": "sapling", "chainValue": Decimal("1")}, {"id": "orchard", "chainValue": Decimal("2")},
               {"id": "fdldf", "chainValue": Decimal("0")}]
        self.assertEqual(self.values(base, new), ([], ["$: new entry 'fdldf'"]))
        mismatches, _ = self.values(base, new[1:])
        self.assertEqual(mismatches, ["$: entry 'sapling' missing"])
        mismatches, _ = self.values(base, [dict(base[0], chainValue=Decimal("9")), base[1]])
        self.assertEqual(mismatches, ["$[].chainValue: 1 is now 9"])

    def test_map_values_compare_as_a_multiset(self):
        a = {"aa" * 32: {"fee": Decimal("0.1")}, "bb" * 32: {"fee": Decimal("0.2")}}
        b = {"cc" * 32: {"fee": Decimal("0.2")}, "dd" * 32: {"fee": Decimal("0.1")}}
        self.assertEqual(self.values(a, b, "getrawmempool"), ([], []))
        mismatches, _ = self.values(a, {"cc" * 32: {"fee": Decimal("0.3")}, "dd" * 32: {"fee": Decimal("0.1")}},
                                    "getrawmempool")
        self.assertEqual(len(mismatches), 1)

    def test_method_volatile_keys(self):
        a = [{"confirmations": 5, "amount": Decimal("1")}]
        b = [{"confirmations": 6, "amount": Decimal("1")}]
        self.assertEqual(self.values(a, b, "listunspent"), ([], []))
        self.assertEqual(len(self.values(a, b, "listtransactions")[0]), 1)


class RunCompareTest(unittest.TestCase):
    def test_identical_runs_pass(self):
        r = run(record("getblock", "getblock", BLOCK))
        report = compare(r, r)
        self.assertTrue(report.ok(), report.text())

    def test_missing_call_fails(self):
        report = compare(run(record("getblock", "getblock", BLOCK)), run())
        self.assertEqual(report.failures, ["pre/getblock: call missing from the candidate"])

    def test_new_call_is_listed(self):
        report = compare(run(), run(record("getblock", "getblock", BLOCK)))
        self.assertTrue(report.ok())
        self.assertEqual(report.added, ["pre/getblock: new call"])

    def test_call_that_now_errors_fails(self):
        report = compare(run(record("getblock", "getblock", BLOCK)),
                         run(record("getblock", "getblock", error={"code": -8, "message": "bad"})))
        self.assertEqual(report.failures, ["pre/getblock: now fails: bad"])

    def test_error_codes_are_notes(self):
        report = compare(run(record("x", "x", error={"code": -8, "message": "a"})),
                         run(record("x", "x", error={"code": -5, "message": "b"})))
        self.assertTrue(report.ok())
        self.assertEqual(report.notes, ["pre/x: error code -8 is now -5"])

    def test_failed_operation_fails(self):
        ok = [{"id": "opid-1", "status": "success", "result": {"txid": "aa" * 32}, "execution_secs": 1}]
        bad = [{"id": "opid-2", "status": "failed", "error": {"code": -4, "message": "no"}}]
        report = compare(run(record("op", "z_getoperationresult", ok)),
                         run(record("op", "z_getoperationresult", bad)))
        self.assertEqual(report.failures, ["pre/op: operation now fails: no"])

    def test_failures_nu8_requires_are_listed_apart(self):
        base = run(record("z_shieldcoinbase", "z_shieldcoinbase", {"opid": "opid-1"}, phase="post"))
        new = run(record("z_shieldcoinbase", "z_shieldcoinbase", phase="post",
                         error={"code": -8, "message": "ZIP 219"}))
        report = compare(base, new)
        self.assertTrue(report.ok(), report.text())
        self.assertEqual(len(report.expected), 1)
        # The same failure before NU8 is an incompatibility.
        pre = compare(run(record("z_shieldcoinbase", "z_shieldcoinbase", {"opid": "opid-1"})),
                      run(record("z_shieldcoinbase", "z_shieldcoinbase", error={"code": -8, "message": "x"})))
        self.assertFalse(pre.ok())

    def test_values_are_compared_only_before_nu8(self):
        base = run(record("getblock", "getblock", BLOCK), record("getblock", "getblock", BLOCK, phase="post"))
        new = run(record("getblock", "getblock", dict(BLOCK, height=9)),
                  record("getblock", "getblock", dict(BLOCK, height=9), phase="post"))
        report = compare(base, new)
        self.assertEqual(report.failures, ["pre/getblock: value $.height: 5 is now 9"])

    def test_schema_only_methods_skip_values(self):
        info = {"version": 1, "subversion": "/a/"}
        report = compare(run(record("n", "getnetworkinfo", info)),
                         run(record("n", "getnetworkinfo", {"version": 2, "subversion": "/b/"})))
        self.assertTrue(report.ok(), report.text())

    def test_like_checks_a_new_call_against_an_old_shape(self):
        tx = {"txid": "aa" * 32, "version": 6, "vin": [], "vout": []}
        base = run(record("tx/transparent", "getrawtransaction", tx, phase="post"))
        new = run(record("tx/transparent", "getrawtransaction", tx, phase="post"),
                  record("tx/pq", "getrawtransaction", {"txid": "bb" * 32, "version": 7, "vout": [],
                                                        "pqvin": []},
                         phase="post", like="tx/transparent"))
        report = compare(base, new)
        self.assertEqual(report.failures, ["post/tx/pq: $: key 'vin' removed (renamed? new keys here: pqvin)"])

    def test_duplicate_ids_are_refused(self):
        r = run(record("a", "x", 1), record("a", "x", 2))
        with self.assertRaises(ValueError):
            compare(r, r)

    def test_cli_exit_code(self):
        with tempfile.TemporaryDirectory() as root:
            base, new = os.path.join(root, "b.json"), os.path.join(root, "n.json")
            with open(base, "w") as f:
                f.write(dumps(run(record("getblock", "getblock", BLOCK))))
            with open(new, "w") as f:
                f.write(dumps(run(record("getblock", "getblock", dict(BLOCK, height=6)))))
            self.assertEqual(load(base)["records"][0]["result"]["valuePools"][0]["chainValue"], Decimal("1.5"))
            with open(os.devnull, "w") as quiet:
                stdout, sys.stdout = sys.stdout, quiet
                try:
                    self.assertEqual(main([base, base]), 0)
                    self.assertEqual(main([base, new]), 1)
                finally:
                    sys.stdout = stdout


if __name__ == "__main__":
    unittest.main()
