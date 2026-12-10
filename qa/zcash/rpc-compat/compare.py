#!/usr/bin/env python3
"""Compare two recordings of the RPC compatibility driver.

The baseline recording comes from the current release and the candidate recording from
the branch binary. The comparison fails when the candidate

- leaves out a call the baseline answered, or fails a call the baseline answered,
- removes or renames a key, or gives an existing key a type the baseline never gave it,
- reorders two existing keys of an object,
- or, before NU8, returns a different value where the value is deterministic.

New keys and new calls are allowed and listed. A candidate call with a `like` field
names a baseline call with the same response shape, such as a v7 transaction's
`getrawtransaction` and a v6 one's; it must keep that call's keys, types, and order.
"""
import argparse
from decimal import Decimal
import json
import re
import sys

from schema import dumps, extract, is_map, step

# Keys whose values change from run to run: hashes, times, keys, and anything derived
# from wallet randomness or the wall clock. Masked wherever they appear.
VOLATILE_KEYS = {
    # Block and transaction identity, which covers the block time and the wallet's
    # random keys and proofs.
    "hash", "blockhash", "txid", "authdigest", "previousblockhash", "nextblockhash",
    "merkleroot", "blockcommitments", "authdataroot", "finalsaplingroot", "finalorchardroot",
    "chainhistoryroot", "bestblockhash", "nonce", "solution", "hex", "size", "descendantsize", "anchor",
    "nullifier", "rk", "cv", "cmu", "cmx", "ephemeralKey", "encCiphertext",
    "outCiphertext", "proof", "spendAuthSig", "bindingSig", "proofsOrchard",
    # Times.
    "time", "mediantime", "blocktime", "timereceived", "creation_time", "execution_secs",
    # Disk use, which depends on transaction sizes.
    "size_on_disk",
    # The wallet ends a transaction's expiry below the next scheduled upgrade, and the
    # baseline schedules no NU8.
    "expiryheight",
    # Positions that the wallet's transaction builder shuffles, and Sapling diversifier
    # indices, whose validity depends on the random wallet key.
    "outindex", "output", "outputPrev", "spend", "action", "actionPrev", "diversifier_index",
}

# Keys that change from run to run only in one method's response. `z_shieldcoinbase`
# shields a coinbase output that the wallet picks at random, so the confirmations of the
# coinbase outputs it leaves vary.
METHOD_VOLATILE_KEYS = {
    "listunspent": {"confirmations"},
}

# Candidate failures that NU8 consensus requires, by record ID, with the reason. They are
# listed apart and do not fail the comparison.
EXPECTED_FAILURES = {
    "post/z_shieldcoinbase": "ZIP 219 forbids new Sapling deposits from NU8 (im-wallet-1, case-153)",
    "post/z_getoperationresult/z_shieldcoinbase": "follows post/z_shieldcoinbase",
}

# Methods whose values describe the host and the peer connection, not the chain. Their
# schema is still compared.
SCHEMA_ONLY = {"getnetworkinfo", "getpeerinfo", "getmempoolinfo", "getwalletinfo"}

HEX = re.compile(r"[0-9a-f]{16,}")
BASE58 = re.compile(r"\bt[123mMR][1-9A-HJ-NP-Za-km-z]{30,}\b")
BECH32 = re.compile(r"\b[a-z]+1[02-9ac-hj-np-z]{20,}\b")
OPID = re.compile(r"\bopid-[0-9a-f-]+\b")


def mask_string(text):
    text = OPID.sub("<opid>", text)
    text = HEX.sub("<hex>", text)
    text = BASE58.sub("<address>", text)
    return BECH32.sub("<address>", text)


def canonical(value, method="", path="$", schema=None):
    """The masked form of a value. With `schema`, each object keeps only the keys that
    the schema lists at its path, so keys the candidate added do not count."""
    if isinstance(value, dict):
        volatile = VOLATILE_KEYS | METHOD_VOLATILE_KEYS.get(method, set())
        if is_map(method, path):
            # A map's keys are data, such as txids: compare its values as a multiset.
            return sorted((canonical(child, method, path + ".*", schema)
                           for child in value.values()), key=dump)
        allowed = None
        if schema is not None and path in schema:
            allowed = {k for order in schema[path]["orders"] for k in order}
        return {key: canonical(child, method, f"{path}.{step(key)}", schema)
                for key, child in value.items()
                if key not in volatile and (allowed is None or key in allowed)}
    if isinstance(value, list):
        return sorted((canonical(child, method, path + "[]", schema) for child in value), key=dump)
    if isinstance(value, str):
        return mask_string(value)
    if isinstance(value, Decimal):
        # 1.50000000 and 1.5 are the same amount.
        return Decimal(format(value.normalize(), "f"))
    return value


def dump(value):
    return dumps(value, sort_keys=True)


def compare_values(base, new, method="", base_schema=None, path="$"):
    """Returns (mismatches, added): where `new` differs from `base` in a deterministic
    value, and the array entries only `new` has.

    An array of objects with an `id`, such as `valuePools`, is compared entry by entry;
    an entry with a new `id` is an addition. Other arrays are compared as multisets.
    """
    if isinstance(base, dict) and isinstance(new, dict) and not is_map(method, path):
        volatile = VOLATILE_KEYS | METHOD_VOLATILE_KEYS.get(method, set())
        mismatches, added = [], []
        for key, child in base.items():
            if key not in volatile and key in new:
                m, a = compare_values(child, new[key], method, base_schema, f"{path}.{step(key)}")
                mismatches += m
                added += a
        return mismatches, added
    if by_id(base) and by_id(new):
        mismatches, added = [], []
        fresh = {entry["id"]: entry for entry in new}
        for entry in base:
            if entry["id"] not in fresh:
                mismatches.append(f"{path}: entry {entry['id']!r} missing")
                continue
            m, a = compare_values(entry, fresh[entry["id"]], method, base_schema, path + "[]")
            mismatches += m
            added += a
        known = {entry["id"] for entry in base}
        added += [f"{path}: new entry {entry['id']!r}" for entry in new if entry["id"] not in known]
        return mismatches, added
    left = canonical(base, method, path, base_schema)
    right = canonical(new, method, path, base_schema)
    if isinstance(left, list) and isinstance(right, list):
        if len(left) != len(right):
            return [f"{path}: {len(left)} elements, now {len(right)}"], []
        for a, b in zip(left, right):
            if a != b:
                return [f"{path}: element {dump(a)[:300]} is now {dump(b)[:300]}"], []
        return [], []
    if left != right or type(left) is not type(right):
        return [f"{path}: {dump(left)[:300]} is now {dump(right)[:300]}"], []
    return [], []


def by_id(value):
    """Whether a value is an array of objects that each carry a distinct, deterministic
    string `id`, such as a value pool name. An operation ID does not count."""
    if not isinstance(value, list) or not value:
        return False
    if not all(isinstance(entry, dict) and isinstance(entry.get("id"), str)
               and mask_string(entry["id"]) == entry["id"] for entry in value):
        return False
    return len({entry["id"] for entry in value}) == len(value)


def compare_schemas(base, new):
    """Returns (failures, added, notes) for two schemas from schema.extract."""
    failures, added, notes = [], [], []
    removed_by_parent = {}
    for path, entry in base.items():
        if path in new:
            continue
        up = entry["parent"]
        if up is None or up not in new:
            continue
        holder = "array" if entry["key"] is None else "object"
        if holder not in new[up]["types"]:
            continue  # The holder changed type, which is reported once below.
        if entry["key"] is None or entry["key"] == "*":
            notes.append(f"{path}: not observed in the candidate")
        else:
            removed_by_parent.setdefault(up, []).append(entry["key"])
    for path, entry in new.items():
        if path in base:
            continue
        up = entry["parent"]
        if up is None or up not in base:
            continue
        if entry["key"] is None or entry["key"] == "*":
            notes.append(f"{path}: not observed in the baseline")
        else:
            added.append(path)
    for up, keys in removed_by_parent.items():
        fresh = [new[p]["key"] for p in added if new[p]["parent"] == up]
        hint = f" (renamed? new keys here: {', '.join(fresh)})" if fresh else ""
        for key in keys:
            failures.append(f"{up}: key {key!r} removed{hint}")
    for path, entry in base.items():
        if path not in new:
            continue
        gained = sorted(set(new[path]["types"]) - set(entry["types"]))
        if gained:
            failures.append(f"{path}: type {'/'.join(entry['types'])} is now "
                            f"{'/'.join(new[path]['types'])}")
        before = set()
        for order in entry["orders"]:
            before.update((a, b) for i, a in enumerate(order) for b in order[i + 1:])
        swapped = set()
        for order in new[path]["orders"]:
            for i, a in enumerate(order):
                for b in order[i + 1:]:
                    if (b, a) in before and (a, b) not in before:
                        swapped.add((b, a))
        for a, b in sorted(swapped):
            failures.append(f"{path}: key {b!r} now comes before {a!r}")
    return failures, added, notes


class Report:
    def __init__(self):
        self.failures, self.expected, self.added, self.notes = [], [], [], []

    def ok(self):
        return not self.failures

    def fail(self, rid, text):
        if rid in EXPECTED_FAILURES:
            self.expected.append(f"{rid}: {text} [{EXPECTED_FAILURES[rid]}]")
        else:
            self.failures.append(f"{rid}: {text}")

    def text(self):
        lines = [f"{len(self.failures)} incompatibilities, {len(self.expected)} expected, "
                 f"{len(self.added)} additions, {len(self.notes)} notes"]
        for title, items in (("INCOMPATIBLE", self.failures), ("EXPECTED", self.expected),
                             ("ADDED", self.added), ("NOTE", self.notes)):
            lines += [f"{title}: {item}" for item in items]
        return "\n".join(lines)


def record_index(run):
    ids = {}
    for record in run["records"]:
        if record["id"] in ids:
            raise ValueError(f"duplicate record {record['id']}")
        ids[record["id"]] = record
    return ids


def compare(base_run, new_run, value_phases=("pre",)):
    """Compares two recordings and returns a Report."""
    report = Report()
    base, new = record_index(base_run), record_index(new_run)
    for rid, b in base.items():
        n = new.get(rid)
        if n is None:
            report.fail(rid, "call missing from the candidate")
            continue
        check_pair(report, rid, b, n, b["phase"] in value_phases)
    for rid, n in new.items():
        if rid in base:
            continue
        like = n.get("like")
        if like and like in base:
            report.added.append(f"{rid}: new call, checked against {like}")
            check_pair(report, rid, base[like], n, False)
        else:
            report.added.append(f"{rid}: new call")
    return report


def check_pair(report, rid, b, n, values):
    if "error" in n and "error" not in b:
        report.fail(rid, f"now fails: {n['error'].get('message')}")
        return
    if "error" in b:
        if "error" not in n:
            report.notes.append(f"{rid}: baseline failed ({b['error'].get('message')}), "
                                "candidate answers")
        elif b["error"].get("code") != n["error"].get("code"):
            report.notes.append(f"{rid}: error code {b['error'].get('code')} is now "
                                f"{n['error'].get('code')}")
        return
    if b["method"] == "z_getoperationresult" and operation_failed(n) and not operation_failed(b):
        report.fail(rid, f"operation now fails: {operation_failed(n)}")
        return
    base_schema = extract(b["result"], b["method"])
    new_schema = extract(n["result"], n["method"])
    failures, added, notes = compare_schemas(base_schema, new_schema)
    for item in failures:
        report.fail(rid, item)
    report.added += [f"{rid}: {item}" for item in added]
    report.notes += [f"{rid}: {item}" for item in notes]
    if values and b["method"] not in SCHEMA_ONLY:
        mismatches, entries = compare_values(b["result"], n["result"], b["method"], base_schema)
        for item in mismatches:
            report.fail(rid, f"value {item}")
        report.added += [f"{rid}: {item}" for item in entries]


def operation_failed(record):
    """The error message of a failed z_getoperationresult, or None."""
    for status in record.get("result") or []:
        if status.get("status") == "failed":
            return (status.get("error") or {}).get("message") or "failed"
    return None


def load(path):
    with open(path) as f:
        return json.load(f, parse_float=Decimal)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("baseline", help="recording from the release binary")
    parser.add_argument("candidate", help="recording from the branch binary")
    args = parser.parse_args(argv)
    report = compare(load(args.baseline), load(args.candidate))
    print(report.text())
    return 0 if report.ok() else 1


if __name__ == "__main__":
    sys.exit(main())
