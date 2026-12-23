#!/usr/bin/env python3
# Copyright (c) 2026 The Zcash developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or https://www.opensource.org/licenses/mit-license.php .

"""Fees and chained spends of PQ sends on a chain that zakurad mines.

Covers case-195 and case-196 with oracle W: zcashd-compat's wallet builds each send, and
zakurad accepts it into its mempool and mines it.

- A send with one PQ input, a P2PKH output and PQ change pays 400 per action
  by default and 1,000 with the old rate configured. The wallet accepts explicit
  fees up to 4 × 5,000 per action and refuses one zatoshi above that cap.
- Merging two PQ coins costs 20 actions by default and 15 with an explicit
  consolidation discount. Command-line settings override the configuration file.
- case-195: four PQ sends in a row, each spending the previous send's unconfirmed PQ
  change. zakurad admits a mempool group of at most 3 transactions, so sends 1 to 3
  accept and the wallet refuses the fourth.

The script reuses `wallet_pq_spend.py`'s pair of nodes and its funding.
"""
import argparse
from contextlib import ExitStack
from decimal import Decimal
from pathlib import Path
import subprocess
import tempfile

from wallet_pq_spend import (
    COIN,
    MARGINAL_FEE,
    PQ_INPUT_ACTIONS,
    Pair,
    assert_equal,
    fund,
    pq_address,
    setup,
    zats,
)

PREVIOUS_RATE = 1_000
EXPLICIT_FEE_CAP = 4 * 5_000 * PQ_INPUT_ACTIONS


def zec(zats):
    return Decimal(zats) / COIN


def check_invalid_option(pair, option, message):
    result = subprocess.run(
        [str(pair.args.zcashd), "-regtest", f"-datadir={pair.datadir}", "-listen=0",
         f"-connect=127.0.0.1:{pair.peer}", "-printtoconsole", option],
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=60)
    assert result.returncode != 0 and message in result.stdout, option


def check_invalid_options(pair):
    for rate in ("399", "1001", "400.5", "400zats"):
        check_invalid_option(pair, f"-marginalfee={rate}", "Invalid -marginalfee")
    for suffix in ("", "=", "=2", "=true", "=01"):
        check_invalid_option(pair, f"-pqconsolidationdiscount{suffix}", "Invalid -pqconsolidationdiscount")
    check_invalid_option(pair, "-nopqconsolidationdiscount=0", "Invalid -nopqconsolidationdiscount")
    config = pair.datadir / "zcash.conf"
    config.write_text("pqconsolidationdiscount=yes\n", encoding="utf-8")
    check_invalid_option(pair, "-disablewallet", "Invalid -pqconsolidationdiscount")
    config.write_text("", encoding="utf-8")


def check_consolidation(pair, source, destination):
    # The pinned Zakura peer predates the discount. At 1,000 per action it
    # can still relay and mine both prices. Each merge leaves one coin for
    # the next round, so only the first round needs two funding payments.
    config = pair.datadir / "zcash.conf"
    for setting, flags, actions in (
        ("", [], 20),
        ("pqconsolidationdiscount=1", [], 15),
        ("pqconsolidationdiscount=1", ["-pqconsolidationdiscount=0"], 20),
        ("pqconsolidationdiscount=0", ["-pqconsolidationdiscount=1"], 15),
    ):
        config.write_text(setting + "\n", encoding="utf-8")
        with ExitStack() as wallet:
            pair.follow(wallet, [f"-marginalfee={PREVIOUS_RATE}", *flags])
            for _ in range(2 - len(pair.pq_coins(destination))):
                pair.send(source, [{"address": destination, "amount": Decimal("0.01")}])
            merge = pair.wallet("z_mergetoaddress", [destination], destination, None, 0, 0, None, "NoPrivacy")
            assert_equal(merge["mergingPqCoins"], 2)
            txid = pair.confirm(merge["opid"])
            assert_equal(pair.fee(txid), actions * PREVIOUS_RATE)


def exercise(args, root):
    with ExitStack() as stack:
        pair = Pair(args, root, stack)
        with ExitStack() as initial:
            keys = setup(pair, initial)
        pair.start_zakura(keys["miner"])
        default_wallet = stack.enter_context(ExitStack())
        pair.follow(default_wallet)
        fund(pair, keys)
        a_pq, _, types = pq_address(pair, keys["a"])
        assert_equal(types, {"pq"})
        # One PQ coin, from the P2PKH coin (case-184). Every later send spends it or its
        # PQ change.
        pair.send(keys["taddr2"], [{"address": a_pq, "amount": 1}])
        to = [{"address": keys["taddr3"], "amount": Decimal("0.01")}]

        # With no flag, pay the relay floor. Explicit fees still use the original ceiling.
        txid = pair.send(a_pq, to)
        assert_equal(pair.fee(txid), PQ_INPUT_ACTIONS * MARGINAL_FEE)
        for fee in (PQ_INPUT_ACTIONS * PREVIOUS_RATE, EXPLICIT_FEE_CAP):
            txid = pair.send(a_pq, to, fee=zec(fee))
            assert_equal(pair.fee(txid), fee)
        pair.refused(a_pq, to, "times the conventional fee", fee=zec(EXPLICIT_FEE_CAP + 1))

        # case-195: three chained sends of unconfirmed PQ change enter the mempool together.
        chain = []
        for _ in range(3):
            txid = pair.operation(pair.wallet("z_sendmany", a_pq, to, 0, None, "NoPrivacy"))
            pair.accepted(txid)
            chain.append(txid)
        assert set(chain) <= set(pair.zakura("getrawmempool")), chain
        pair.refused(a_pq, to, "mempool group", minconf=0)
        pair.mine()
        for txid in chain:
            mined = pair.zakura("getrawtransaction", txid, 1)
            assert mined.get("confirmations", 0) >= 1, mined
        # After the block, the coin's change is confirmed and spends again.
        pair.send(a_pq, to)
        default_wallet.close()

        # Restart only the wallet. The same peer must relay and mine payments at either rate.
        check_invalid_options(pair)
        higher_rate_wallet = stack.enter_context(ExitStack())
        pair.follow(higher_rate_wallet, [f"-marginalfee={PREVIOUS_RATE}"])
        txid = pair.send(a_pq, to)
        assert_equal(pair.fee(txid), PQ_INPUT_ACTIONS * PREVIOUS_RATE)

        # A fee supplied by the caller still wins, up to the original absolute ceiling.
        for fee in (PQ_INPUT_ACTIONS * MARGINAL_FEE, EXPLICIT_FEE_CAP):
            txid = pair.send(a_pq, to, fee=zec(fee))
            assert_equal(pair.fee(txid), fee)
        pair.refused(a_pq, to, "times the conventional fee", fee=zec(EXPLICIT_FEE_CAP + 1))

        # An explicit 400 remains valid and applies to shielding as well.
        higher_rate_wallet.close()
        final_wallet = stack.enter_context(ExitStack())
        pair.follow(final_wallet, ["-marginalfee=400"])
        shield = pair.wallet("z_shieldcoinbase", keys["miner"], keys["a_orchard"], None, 1)
        txid = pair.confirm(shield["opid"])
        credited = -pair.tx(txid)["ironwood"]["valueBalanceZat"]
        assert_equal(zats(shield["shieldingValue"]) - credited, 3 * MARGINAL_FEE)
        destination, _, _ = pq_address(pair, keys["c"])
        final_wallet.close()
        check_consolidation(pair, a_pq, destination)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--zcashd", required=True, type=Path)
    parser.add_argument("--zakurad", required=True, type=Path, help="zakurad with NU8")
    parser.add_argument("--workdir", type=Path, help="Keep logs and regtest data in this new directory")
    args = parser.parse_args(argv)
    if args.workdir:
        args.workdir.mkdir(parents=True, exist_ok=False)
        exercise(args, args.workdir.resolve())
    else:
        with tempfile.TemporaryDirectory(prefix="nu8-fees-") as root:
            exercise(args, Path(root))
    print("zakurad accepted and mined every PQ send at each fee, and the wallet refused the rest.")


if __name__ == "__main__":
    main()
