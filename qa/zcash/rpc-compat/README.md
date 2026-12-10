# RPC backwards-compatibility check

Wallet RPC compatibility is why operators still run zcashd. RPC changes must be additive
(decision D-7): existing fields keep their names, types, and order, and new fields copy
Zakura's shapes. This directory checks that by running the same Regtest script with the
current release and with the branch binary, and comparing every response.

- `driver.py` starts stock zakurad and zcashd-compat as
  `qa/rpc-tests/wallet_ironwood_payouts.py` does: zakurad mines, and zcashd-compat follows
  it with one `-connect`. It builds a fixed chain with wallet activity: a Sapling deposit,
  a Sapling spend to transparent outputs, a transparent spend, and Ironwood deposits and
  spends after NU6.3 and after NU7. With NU8 it also funds and spends a PQ output with
  Zakura's `pqnet-smoke`, and repeats the wallet sends. Five blocks before the NU8 height
  (`pre`) and after it (`post`) the driver calls a fixed list of chain and wallet RPCs
  with fixed arguments and writes each response or error to a JSON recording.
- `schema.py` extracts the schema of a response: each key path, the JSON types at it,
  and the key order of the objects at it.
- `compare.py` compares a baseline recording with a candidate recording. It fails when
  the candidate leaves out or fails a call the baseline answered, removes or renames a
  key, gives a key a type the baseline never gave it, or reorders two existing keys.
  Before NU8 it also compares every deterministic value. New keys, new calls, and new
  `valuePools` entries are allowed and listed. Failures that NU8 consensus requires are
  listed apart (see "Known differences").
- `run.sh` records both binaries at once and compares the recordings.
- `test_rpc_compat.py` tests the extractor and the comparator.

## Running it

CI runs the check in the `nu7-differential` job against the v1.3.6 release, with the
zakurad v1.9.0-rc2 release. No Zakura release supports NU8 yet, so both runs stay on NU7
past the NU8 height. Once a Zakura release supports NU8, pass `--nu8-height 210` there.

The full local run needs a zakurad and a `pqnet-smoke` built from a Zakura commit with
NU8, such as `b613f680f9`:

```sh
cargo build --release --locked -p zakurad --bin zakurad
cargo build --release --locked -p zakura-utils --features pqnet-smoke --bin pqnet-smoke
```

Then, from the zcashd checkout:

```sh
./qa/zcash/rpc-compat/run.sh --baseline /path/to/zcashd-zakura-compat-v1.3.6-linux-x86_64 \
  --zcashd ./src/zcashd --zakurad /path/to/zakurad --workdir "$HOME/.tmp/rpc-compat" \
  --nu8-height 210 --pqnet-smoke /path/to/pqnet-smoke
python3 qa/zcash/rpc-compat/test_rpc_compat.py
```

The baseline always runs without NU8, because the release does not know NU8. Its `post`
snapshot is the same script on an NU7 chain, so `post` responses are compared by schema
only. A candidate call with a `like` field, such as `getrawtransaction` of a v7
transaction, has no baseline counterpart and is checked against the shape of the
baseline call it names.

## What counts as deterministic

Two runs of the same binary differ in block times, wallet keys, proofs, and the
positions the transaction builder shuffles. `compare.py` masks:

- the keys in `VOLATILE_KEYS` (hashes, times, sizes, shuffled positions, Sapling
  diversifier indices, and `expiryheight`, which the wallet ends below a scheduled NU8),
  and the keys in `METHOD_VOLATILE_KEYS` for one method,
- in every string, hex runs of 16 or more characters, Base58 and Bech32 addresses, and
  operation IDs,
- every value of `getnetworkinfo`, `getpeerinfo`, `getmempoolinfo`, and `getwalletinfo`,
  which describe the host and the connection.

Arrays compare as multisets, and an array of objects with a deterministic `id` compares
entry by entry. Two v1.3.6 runs of `run.sh` compare clean. When a new mask is needed,
run the baseline twice and compare the two recordings.

## Known differences

- From NU8, ZIP 219 forbids new Sapling deposits, so the `post` `z_shieldcoinbase` to a
  Sapling-only address fails. `EXPECTED_FAILURES` in `compare.py` lists it apart from
  the incompatibilities, with its reason; any other new failure still fails the check.

- zcashd-compat proves Orchard only with the NU6.3 circuit (Common #553), so its wallet
  builds no Orchard before NU6.3 (valargroup/zcashd 973e777f9). The script therefore makes
  no v5 Orchard deposit.
- A v7 coinbase has no transparent inputs, so its `vin` is empty, as in Zakura. Code that
  finds the coinbase by `vin[0].coinbase` must read the top-level `coinbase` object that
  Zakura adds for v7 instead (valargroup/zcashd#70 ports it). `compare.py` lists the
  empty `vin` as a note.
