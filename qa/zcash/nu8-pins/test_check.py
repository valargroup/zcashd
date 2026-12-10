#!/usr/bin/env python3
"""Tests for check.py: each kind of pin drift must fail the audit."""
import unittest

from check import audit, load

COMMON = "git+https://github.com/zakura-core/common.git?rev={0}#{0}"
REGISTRY = "registry+https://github.com/rust-lang/crates.io-index"


def lock(commit="aaaa", zpq="0.4.0-rc.2", extra=""):
    """A Cargo.lock with one Common crate that depends on zpq-blake2-160 and blake2b_simd."""
    return load("""
version = 4

[[package]]
name = "zakura-transparent"
version = "7.0.0-alpha.5"
source = "{common}"
dependencies = ["zpq-blake2-160", "blake2b_simd", "blake2s_simd", "secp256k1-sys 0.14.1"]

[[package]]
name = "zpq-blake2-160"
version = "{zpq}"
source = "{registry}"
checksum = "z-{zpq}"

[[package]]
name = "blake2b_simd"
version = "1.0.4"
source = "{registry}"
checksum = "b"

[[package]]
name = "blake2s_simd"
version = "1.0.4"
source = "{registry}"
checksum = "s"

[[package]]
name = "secp256k1-sys"
version = "0.14.1"
source = "{registry}"
checksum = "k14"
{extra}""".format(common=COMMON.format(commit), registry=REGISTRY, zpq=zpq, extra=extra))


class CheckTest(unittest.TestCase):
    def test_identical_locks_pass(self):
        self.assertEqual(audit(lock(), lock()), [])

    def test_another_common_commit_fails(self):
        self.assertTrue(audit(lock(commit="bbbb"), lock()))

    def test_another_bonsai_version_fails(self):
        self.assertTrue(audit(lock(zpq="0.4.0-rc.1"), lock()))

    def test_a_dependency_outside_common_does_not_count(self):
        own = """
[[package]]
name = "librustzcash"
version = "0.2.0"
dependencies = ["secp256k1-sys 0.10.1"]

[[package]]
name = "secp256k1-sys"
version = "0.10.1"
source = "{}"
checksum = "k10"
""".format(REGISTRY)
        self.assertEqual(audit(lock(extra=own), lock()), [])


if __name__ == "__main__":
    unittest.main()
