#!/usr/bin/env python3
"""Record zcashd-compat's RPC responses on a fixed Regtest chain built with stock zakurad.

The driver starts zakurad and zcashd-compat as `qa/rpc-tests/wallet_ironwood_payouts.py`
does: zakurad mines, and zcashd-compat follows it over the sidecar link with exactly one
`-connect`. It builds the same chain for every binary: a Sapling deposit before NU6.3, a Sapling
spend to transparent outputs, a transparent spend, Ironwood deposits and spends after
NU6.3 and after NU7. The chain holds no v5 Orchard bundle: zcashd-compat proves Orchard
only with the NU6.3 circuit, so its wallet builds no Orchard before NU6.3. With `--nu8-height` and a zakurad that supports NU8, the
chain activates NU8 and, with `--pqnet-smoke`, funds and spends a PQ output in v7
transactions. Without NU8 the chain stays on NU7 past the same height.

At two points, a few blocks before the NU8 height (`pre`) and after it (`post`), the
driver calls a fixed list of RPCs with fixed arguments and writes every response, or
error, to a JSON recording for `compare.py`.
"""
import argparse
from contextlib import ExitStack, contextmanager
from decimal import Decimal
import json
from pathlib import Path
import random
import socket
import subprocess
import sys
import tempfile
import time
from urllib.error import HTTPError
from urllib.request import Request, urlopen

from schema import dumps

UPGRADES = [
    ("Overwinter", "5ba81b19"), ("Sapling", "76b809bb"), ("Blossom", "2bb40e60"),
    ("Heartwood", "f5b9230b"), ("Canopy", "e9ff75a6"), ("NU5", "c2d6d0b4"),
    ("NU6", "c8e71055"), ("NU6.1", "4dec4df0"), ("NU6.2", "5437f330"),
    ("NU6.3", "37a5165b"), ("NU7", "77190ad9"), ("NU8", "42e13092"),
]
LOCKBOX = "t2RnBRiqrN1nW4ecZs1Fj3WWjNdnSs4kiX8"
# The Regtest P2SH address of the redeem script OP_TRUE. pqnet-smoke funds PQ outputs
# from outputs paid to it.
OP_TRUE = "t2SRyAR26tXTnZHfpa3jPqeyYmxCbAZxUnh"
NU63_HEIGHT = 110
NU7_HEIGHT = 120
# The OP_TRUE output this script creates at height 103 matures at 203.
DEFAULT_NU8_HEIGHT = 210
# Zakura Regtest blocks start in 2011. Wallet keys need an earlier birthday.
WALLET_BIRTH = 1296688000


class RpcError(Exception):
    def __init__(self, error):
        super().__init__(error.get("message"))
        self.error = error


def rpc(port, method, *params, auth=None):
    payload = dumps(dict(jsonrpc="1.0", id=1, method=method, params=params)).encode()
    headers = {"Content-Type": "application/json"}
    if auth:
        import base64
        headers["Authorization"] = "Basic " + base64.b64encode(auth.read_bytes().strip()).decode()
    request = Request(f"http://127.0.0.1:{port}", data=payload, headers=headers)
    try:
        response = urlopen(request, timeout=300)
    except HTTPError as error:
        if error.code == 401:
            raise
        response = error
    with response:
        reply = json.load(response, parse_float=Decimal)
    if reply.get("error"):
        raise RpcError(reply["error"])
    return reply["result"]


def wait_for(check, description, timeout=300):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        value = check()
        if value:
            return value
        time.sleep(0.25)
    raise AssertionError(f"Timed out waiting for {description}")


@contextmanager
def node_process(command, log):
    with log.open("ab") as output:
        proc = subprocess.Popen(command, stdout=output, stderr=subprocess.STDOUT)
        try:
            yield proc
        finally:
            if proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=60)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait()


def free_ports(count):
    """Returns `count` distinct ports that are free now.

    The ports come from below Linux's ephemeral range (32768 and up), so no outbound
    connection takes one before the node binds it. Picking at random keeps two drivers
    that run at once, as run.sh does, from choosing the same ports.
    """
    ports = []
    rng = random.SystemRandom()
    while len(ports) < count:
        port = rng.randrange(20000, 32000)
        if port in ports:
            continue
        with socket.socket() as sock:
            try:
                sock.bind(("127.0.0.1", port))
            except OSError:
                continue
        ports.append(port)
    return ports


class Recorder:
    """Calls zcashd-compat's RPCs and keeps every response under a fixed record ID."""

    def __init__(self, call):
        self.call = call
        self.records = []

    def __call__(self, rid, phase, method, *params, args=None, like=None, retry=None):
        record = {"id": f"{phase}/{rid}", "phase": phase, "method": method,
                  "args": args if args is not None else [str(p) for p in params],
                  "params": list(params)}
        if like:
            record["like"] = f"{phase}/{like}"
        try:
            if retry:
                record["result"] = wait_for(lambda: self.call(method, *params), retry, 360)
            else:
                record["result"] = self.call(method, *params)
        except RpcError as error:
            record["error"] = error.error
        self.records.append(record)
        return record.get("result")


def exercise(args, root):
    peer, node_port, wallet_port = free_ports(3)
    datadir = root / "wallet"
    datadir.mkdir()
    (datadir / "zcash.conf").touch()
    cookie = datadir / "regtest" / ".cookie"
    nu8 = args.nu8_height
    activation = {name: 1 for name, _ in UPGRADES}
    activation.update({"NU6.3": NU63_HEIGHT, "NU7": NU7_HEIGHT, "NU8": nu8})
    if not nu8:
        del activation["NU8"]
    branches = dict(UPGRADES)
    flags = [f"-nuparams={branches[name]}:{height}" for name, height in activation.items()]
    flags += [f"-onetimelockboxdisbursement=0:4dec4df0:0:{LOCKBOX}",
              "-regtestnsminitialbalance=1000000000"]
    horizon = nu8 or args.horizon

    def wallet(method, *params):
        return rpc(wallet_port, method, *params, auth=cookie)

    def zakura(method, *params):
        return rpc(node_port, method, *params)

    def ready(proc, call, log):
        def probe():
            if proc.poll() is not None:
                raise RuntimeError(f"Node exited with {proc.returncode}, see {log}")
            try:
                call("getblockcount")
                return True
            except (OSError, RpcError):
                return False
        wait_for(probe, f"RPC startup ({log})")

    def start_wallet(stack, extra):
        log = root / "wallet.log"
        cmd = [args.zcashd, "-regtest", f"-datadir={datadir}", f"-exportdir={root}",
               f"-rpcport={wallet_port}", f"-connect=127.0.0.1:{peer}", "-listen=0",
               "-walletrequirebackup=0", "-allowdeprecated=getnewaddress",
               "-maxtipage=3153600000", "-regtestwalletsetbestchaineveryblock",
               "-regtestshieldcoinbase", "-regtestacceptunvalidatedpow", "-txindex=1", *extra]
        proc = stack.enter_context(node_process(cmd, log))
        ready(proc, wallet, log)
        return proc

    with ExitStack() as initial:
        start_wallet(initial, ["-mocktime=%d" % WALLET_BIRTH])
        mining = wallet("getnewaddress")
        taddr2, taddr3 = wallet("getnewaddress"), wallet("getnewaddress")
        account = wallet("z_getnewaccount")["account"]
        ua_orchard = wallet("z_getaddressforaccount", account, ["orchard"])["address"]
        ua_sapling = wallet("z_getaddressforaccount", account, ["sapling"])["address"]
        ua_full = wallet("z_getaddressforaccount", account, ["p2pkh", "sapling", "orchard"])["address"]

    config = root / "zakurad.toml"
    heights = "\n".join(f'"{name}" = {height}' for name, height in activation.items())
    config.write_text(f'''[network]
network = "Regtest"
listen_addr = "127.0.0.1:{peer}"
p2p_stack = "legacy"
initial_testnet_peers = []
max_connections_per_ip = 10
cache_dir = false
[network.testnet_parameters]
initial_nsm_value_balance = 1000000000
lockbox_disbursements = [{{ address = "{LOCKBOX}", amount = 0 }}]
[network.testnet_parameters.activation_heights]
{heights}
[state]
ephemeral = true
[rpc]
listen_addr = "127.0.0.1:{node_port}"
enable_cookie_auth = false
[mining]
miner_address = "{mining}"
[mempool]
debug_enable_at_height = 0
''')

    def synced():
        return (wallet("getbestblockhash") == zakura("getbestblockhash")
                and wallet("getblockchaininfo")["fullyNotified"])

    def mine(count):
        if count > 0:
            zakura("generate", count)
        wait_for(synced, "wallet to follow mined blocks")

    def mine_to(height):
        mine(height - zakura("getblockcount"))

    def opresult(opid):
        return wait_for(lambda: wallet("z_getoperationresult", [opid]), f"operation {opid}", 360)[0]

    def confirm(opid):
        outcome = opresult(opid)
        if outcome["status"] != "success":
            raise AssertionError(f"wallet operation failed: {outcome.get('error')}")
        txid = outcome["result"]["txid"]
        wait_for(lambda: txid in zakura("getrawmempool"), f"Zakura to accept {txid}")
        mine(1)
        return txid

    def output_index(txid, address):
        tx = wallet("getrawtransaction", txid, 1)
        return next(v["n"] for v in tx["vout"] if address in v["scriptPubKey"].get("addresses", []))

    recorder = Recorder(wallet)
    run = {"zcashd": str(args.zcashd), "nu8_height": nu8, "horizon": horizon, "records": recorder.records}
    tx = {}

    def activity(rid, phase, method, *params):
        """Runs one wallet send, records it and its outcome, and mines it if it succeeds."""
        result = recorder(f"activity/{rid}", phase, method, *params)
        if result is None:
            return None
        opid = result["opid"] if isinstance(result, dict) else result
        outcome = recorder(f"activity/{rid}/result", phase, "z_getoperationresult", [opid],
                           args=[f"<opid:{rid}>"], retry=f"operation {opid}")
        if not outcome or outcome[0]["status"] != "success":
            return None
        txid = outcome[0]["result"]["txid"]
        wait_for(lambda: txid in zakura("getrawmempool"), f"Zakura to accept {txid}")
        mine(1)
        tx[rid] = txid
        return txid

    with ExitStack() as nodes:
        zlog = root / "zakura.log"
        ready(nodes.enter_context(node_process([args.zakurad, "-c", config, "start"], zlog)),
              zakura, zlog)
        start_wallet(nodes, flags)
        run["zcashd_version"] = wallet("getnetworkinfo")["subversion"]

        mine(101)
        tx["sapling_deposit"] = confirm(wallet("z_shieldcoinbase", mining, ua_sapling, None, 1)["opid"])
        tx["sapling"] = confirm(wallet("z_sendmany", ua_sapling, [
            {"address": taddr2, "amount": 1}, {"address": OP_TRUE, "amount": 1}],
            1, None, "AllowRevealedRecipients"))
        tx["transparent"] = confirm(wallet("z_sendmany", taddr2, [{"address": taddr3, "amount": 0.5}],
                                           1, None, "AllowFullyTransparent"))
        mine_to(NU63_HEIGHT)
        tx["ironwood_deposit"] = confirm(wallet("z_shieldcoinbase", mining, ua_orchard, None, 1)["opid"])
        tx["ironwood"] = confirm(wallet("z_sendmany", ua_orchard, [{"address": taddr2, "amount": 0.25}],
                                        1, None, "AllowRevealedRecipients"))
        mine_to(NU7_HEIGHT)
        tx["nu7_deposit"] = confirm(wallet("z_shieldcoinbase", mining, ua_full, None, 1)["opid"])
        mine(9)
        tx["nu7_ironwood"] = confirm(wallet("z_sendmany", ua_full, [{"address": taddr3, "amount": 0.25}],
                                            1, None, "AllowRevealedRecipients"))

        refs = dict(mining=mining, taddr2=taddr2, taddr3=taddr3, account=account,
                    ua_orchard=ua_orchard, ua_sapling=ua_sapling, ua_full=ua_full,
                    # The transparent spend took taddr2's only coin. Nothing spends from taddr3.
                    spent=(tx["sapling"], output_index(tx["sapling"], taddr2)),
                    unspent=(tx["transparent"], output_index(tx["transparent"], taddr3)))
        mine_to(horizon - 5)
        snapshot(recorder, "pre", wallet, zakura, mine, tx, refs)

        mine_to(horizon + 1)
        if nu8 and args.pqnet_smoke:
            smoke = subprocess.run([args.pqnet_smoke, "--rpc", f"http://127.0.0.1:{node_port}"],
                                   capture_output=True, text=True, timeout=600)
            (root / "pqnet-smoke.log").write_text(smoke.stdout + smoke.stderr)
            if smoke.returncode != 0:
                raise AssertionError(f"pqnet-smoke failed, see {root / 'pqnet-smoke.log'}")
            summary = json.loads(smoke.stdout.strip().splitlines()[-1])
            tx["pq_funding"], tx["pq_spend"] = summary["funding_txid"], summary["spend_txid"]
            refs["pq_address"] = summary["pq_address"]
            wait_for(synced, "wallet to follow the PQ transactions")
        activity("ironwood_deposit", "post", "z_shieldcoinbase", mining, ua_orchard, None, 1)
        activity("ironwood", "post", "z_sendmany", ua_orchard, [{"address": taddr2, "amount": 0.25}],
                 1, None, "AllowRevealedRecipients")
        activity("sapling", "post", "z_sendmany", ua_sapling, [{"address": taddr2, "amount": 0.25}],
                 1, None, "AllowRevealedRecipients")
        activity("transparent", "post", "z_sendmany", taddr2, [{"address": taddr3, "amount": 0.1}],
                 1, None, "AllowFullyTransparent")
        mine(2)
        snapshot(recorder, "post", wallet, zakura, mine, tx, refs)
    return run


def snapshot(record, phase, wallet, zakura, mine, tx, refs):
    """Calls the fixed RPC list. `tx` names the chain's transactions; later entries win."""
    tip = wallet("getblockcount")
    record("getblockchaininfo", phase, "getblockchaininfo")

    blocks = {"genesis": wallet("getblockhash", 0), "tip": wallet("getblockhash", tip)}
    for name in ("ironwood", "pq_spend"):
        if name in tx:
            blocks[name] = wallet("getrawtransaction", tx[name], 1)["blockhash"]
    for name, block in blocks.items():
        like = "tip" if name == "pq_spend" else None
        for verbosity in (0, 1, 2):
            record(f"getblock/{name}/{verbosity}", phase, "getblock", block, verbosity,
                   args=[f"<block:{name}>", verbosity], like=like and f"getblock/{like}/{verbosity}")
        for verbose in (True, False):
            record(f"getblockheader/{name}/{verbose}", phase, "getblockheader", block, verbose,
                   args=[f"<block:{name}>", verbose], like=like and f"getblockheader/{like}/{verbose}")

    coinbase = wallet("getblock", blocks["tip"], 1)["tx"][0]
    txs = {"coinbase": coinbase}
    for name in ("sapling_deposit", "sapling", "transparent", "ironwood", "nu7_ironwood", "pq_funding", "pq_spend"):
        if name in tx:
            txs[name] = tx[name]
    for name, txid in txs.items():
        like = {"pq_funding": "transparent", "pq_spend": "transparent"}.get(name)
        hexed = record(f"getrawtransaction/{name}/0", phase, "getrawtransaction", txid, 0,
                       args=[f"<tx:{name}>", 0], like=like and f"getrawtransaction/{like}/0")
        record(f"getrawtransaction/{name}/1", phase, "getrawtransaction", txid, 1,
               args=[f"<tx:{name}>", 1], like=like and f"getrawtransaction/{like}/1")
        if hexed:
            record(f"decoderawtransaction/{name}", phase, "decoderawtransaction", hexed,
                   args=[f"<hex:{name}>"], like=like and f"decoderawtransaction/{like}")

    record("gettxout/unspent", phase, "gettxout", *refs["unspent"], args=["<tx:transparent>", "<n:taddr3>"])
    record("gettxout/spent", phase, "gettxout", *refs["spent"], args=["<tx:sapling>", "<n:taddr2>"])
    record("getblocksubsidy/tip", phase, "getblocksubsidy")
    for height in (1, NU63_HEIGHT, NU7_HEIGHT, DEFAULT_NU8_HEIGHT, DEFAULT_NU8_HEIGHT + 1000):
        record(f"getblocksubsidy/{height}", phase, "getblocksubsidy", height)
    record("getnetworkinfo", phase, "getnetworkinfo")
    record("getpeerinfo", phase, "getpeerinfo")

    record("getwalletinfo", phase, "getwalletinfo")
    record("getbalance", phase, "getbalance")
    record("getbalance/watchonly", phase, "getbalance", "*", 1, True)
    record("listunspent", phase, "listunspent")
    record("listtransactions", phase, "listtransactions", "*", 1000)
    for name in ("sapling_deposit", "sapling", "transparent", "ironwood_deposit", "ironwood", "nu7_ironwood"):
        record(f"gettransaction/{name}", phase, "gettransaction", tx[name], args=[f"<tx:{name}>"])
        record(f"z_viewtransaction/{name}", phase, "z_viewtransaction", tx[name], args=[f"<tx:{name}>"])
    account = refs["account"]
    record("z_getbalanceforaccount", phase, "z_getbalanceforaccount", account)
    record("z_getbalanceforaccount/minconf", phase, "z_getbalanceforaccount", account, 10)
    record("z_listunspent", phase, "z_listunspent")
    record("z_listaccounts", phase, "z_listaccounts")
    record("z_getaddressforaccount", phase, "z_getaddressforaccount", account, args=["<account>"])
    # Only about half of the diversifier indices give a Sapling receiver, and which ones
    # depends on the random key, so the fixed index asks for no Sapling receiver.
    record("z_getaddressforaccount/index", phase, "z_getaddressforaccount", account,
           ["p2pkh", "orchard"], 1000, args=["<account>", ["p2pkh", "orchard"], 1000])
    record("z_listunifiedreceivers", phase, "z_listunifiedreceivers", refs["ua_full"],
           args=["<ua_full>"])
    record("z_gettotalbalance", phase, "z_gettotalbalance")
    record("listaddresses", phase, "listaddresses")
    addresses = [(k, refs[k]) for k in ("mining", "ua_full", "ua_sapling", "ua_orchard")]
    addresses.append(("op_true", OP_TRUE))
    if "pq_address" in refs:
        addresses.append(("pq", refs["pq_address"]))
    for name, address in addresses:
        record(f"validateaddress/{name}", phase, "validateaddress", address, args=[f"<{name}>"])
        record(f"z_validateaddress/{name}", phase, "z_validateaddress", address, args=[f"<{name}>"])

    # Leave two wallet transactions in the mempool, then mine them.
    send = record("z_sendmany", phase, "z_sendmany", refs["ua_orchard"],
                  [{"address": refs["taddr3"], "amount": Decimal("0.01")}], 1, None,
                  "AllowRevealedRecipients", args=["<ua_orchard>", "<taddr3 0.01>", 1, None,
                                                   "AllowRevealedRecipients"])
    shield = record("z_shieldcoinbase", phase, "z_shieldcoinbase", refs["mining"], refs["ua_sapling"],
                    None, 1, args=["<mining>", "<ua_sapling>", None, 1])
    pending = []
    for rid, opid in (("z_sendmany", send), ("z_shieldcoinbase", shield and shield["opid"])):
        if not opid:
            continue
        outcome = record(f"z_getoperationresult/{rid}", phase, "z_getoperationresult", [opid],
                         args=[f"<opid:{rid}>"], retry=f"operation {opid}")
        if outcome and outcome[0]["status"] == "success":
            pending.append(outcome[0]["result"]["txid"])
    wait_for(lambda: set(pending) <= set(zakura("getrawmempool")), "Zakura to accept the snapshot sends")
    wait_for(lambda: set(pending) <= set(wallet("getrawmempool")), "wallet mempool")
    record("getmempoolinfo", phase, "getmempoolinfo")
    record("getrawmempool", phase, "getrawmempool")
    record("getrawmempool/verbose", phase, "getrawmempool", True)
    mine(1)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--zcashd", required=True, type=Path)
    parser.add_argument("--zakurad", required=True, type=Path)
    parser.add_argument("--out", required=True, type=Path, help="Write the recording here")
    parser.add_argument("--nu8-height", type=int, default=0,
                        help="Activate NU8 at this height (zakurad and zcashd must support it)")
    parser.add_argument("--horizon", type=int, default=DEFAULT_NU8_HEIGHT,
                        help="Without NU8, the height that stands in for the NU8 height")
    parser.add_argument("--pqnet-smoke", type=Path,
                        help="Zakura's pqnet-smoke, to fund and spend a PQ output after NU8")
    parser.add_argument("--workdir", type=Path, help="Keep logs and regtest data in this new directory")
    args = parser.parse_args(argv)
    if args.nu8_height and args.nu8_height < DEFAULT_NU8_HEIGHT:
        parser.error(f"--nu8-height must be at least {DEFAULT_NU8_HEIGHT}")
    if args.workdir:
        args.workdir.mkdir(parents=True, exist_ok=False)
        run = exercise(args, args.workdir.resolve())
    else:
        with tempfile.TemporaryDirectory(prefix="rpc-compat-") as root:
            run = exercise(args, Path(root))
    args.out.write_text(dumps(run, indent=1) + "\n")
    print(f"Wrote {len(run['records'])} responses to {args.out}")


if __name__ == "__main__":
    sys.exit(main())
