# Receive PQ transparent mining rewards and pay workers

Follow the [Zakura mining guide][mining] to build and submit blocks.
Use **zcashd-compat** to receive the PQ transparent reward, shield it into
Ironwood at 100 confirmations and pay workers from Ironwood.
Mainnet and public Testnet require shielding before transparent payouts.

These examples use zcashd-compat v1.4.3. Start on Testnet
with a [synced wallet and node][setup]. Check that `getbestblockhash`
returns the same block hash on both.

## Choose the automatic wallet fee

Starting in v1.4.3, the wallet pays 400 zatoshis per logical action by
default, matching Zakura's relay minimum. To keep the v1.4.2 default, start
the wallet with `-marginalfee=1000` or set `marginalfee=1000` in
`zcash.conf` and restart. Both versions accept whole numbers from 400 to
1,000. An explicit RPC fee or a legacy `-paytxfee` rate still takes precedence.

Leave the fee argument at `null` in the examples below. Shielding one single-key
PQ reward into Ironwood takes 12 actions, so the wallet pays 4,800 zatoshis
by default. Check that the transaction confirms before spending the
proceeds. Lower fees can take longer to confirm when blocks are full.

### Opt in to lower fees for batches

Leave the discount off until the nodes relaying and mining your transactions
support it. Older nodes may reject a transaction paying the lower fee.

Start zcashd with `-pqconsolidationdiscount=1` or add
`pqconsolidationdiscount=1` to `zcash.conf` and restart. The command line
overrides the file. Use `=0` to disable the discount. Only explicit values
of `0` and `1` are accepted.

The setting applies to automatic wallet fees and local mempool policy.
It does not change the connected Zakura node's policy. When
you spend at least two PQ inputs, each transparent output (including change)
offsets one input. The wallet discounts half of the remaining proportion of
PQ input bytes. Legacy inputs and shielded actions keep their usual price.

For example, shielding 20 single-key PQ rewards into Ironwood with no
transparent change costs 80,000 zatoshis by default or 40,400 with the
discount. At `-marginalfee=1000` the discounted fee is 101,000 zatoshis.

## Create the pool addresses

Confirm the recovery phrase backup with `zcashd-wallet-tool` on a new wallet.
Back up `wallet.dat` before creating the first PQ key, which raises the
minimum wallet version. Unlock an encrypted wallet for key creation and signing.

Call `z_getnewaccount` twice with `[]`. This example uses account 4 for
rewards and 5 for payouts. Substitute the returned account numbers.
Call `z_getaddressforaccount` in this order with each JSON parameter array.

| Parameters | Use of the returned `address` |
| --- | --- |
| `[4, ["orchard"]]` | Issue Orchard first so the next address omits it. |
| `[4, ["pq"], 0, "high-volume"]` | Save as `<reward>`. Require `receiver_types` to equal `["pq"]`. |
| `[5, ["orchard"]]` | Save as `<payout>` for shielding into Ironwood and paying workers. |

Give Zakura only the public `<reward>` address for `mining.miner_address`.
Zakura normally pays a mixed Orchard and PQ address through Ironwood.
Record the account numbers and key mode for recovery. The first PQ key
fixes the mode. Reusing index 0 publicly links the rewards.

## Check and shield one reward

1. Call `gettransaction` with `["<coinbase txid>"]`. In `pqdetails` the
   reward's `category` changes from `immature` to `generate` at 100
   confirmations. Until then it stays out of the spendable balance.
2. At 100 confirmations call `z_listunspent` with
   `[1, 9999999, false, ["<reward>"]]`. Find the entry with `pool` equal to
   `pq`. Match its `txid` to the coinbase and its `outindex` and `amount`
   to the reward's `vout` and `amount` in `pqdetails`.
   Legacy `listunspent` omits PQ coins.
3. Call `z_shieldcoinbase` with `["<reward>", "<payout>", null, 1]`.
   The wallet calculates the fee and selects at most one mature reward.
   Save the returned `opid` and track it as described below.
4. Wait for the shielding transaction to confirm. Check `z_getbalanceforaccount`
   with `[5, 1]` for the credit after fees in `pools.ironwood.valueZat`.

## Automate shielding and payout wallet refills

If your pool software pays workers from a transparent wallet, you can use
[coinbase-sweeper](https://github.com/valargroup/coinbase-sweeper/releases)
v0.2.0 or later with zcashd-compat v1.4.1. Check the release version first.
v0.1.0 only handles legacy transparent rewards.

1. Set `shielded_address` to the Orchard-only `<payout>` above. Put the
   PQ-only `<reward>` in `sweep.coinbase_addresses`. Keep any old legacy
   address in the list until its last reward matures and clears. The
   `z_shieldcoinbase` wildcard selects legacy rewards only.
2. Set `refill.destination` to the legacy or PQ-only address your payout
   software spends from. Use `top_up` for a wallet-owned address. For a
   separate wallet, use `drain_above` and repeat the destination in
   `external_destination`.
3. Follow the [pool guide](https://github.com/valargroup/coinbase-sweeper/blob/main/docs/POOL_GUIDE.md)
   to check and dry-run both commands. Disable competing sweep and refill
   jobs before the first live cycle. Check both transaction IDs and wait
   for confirmation before enabling the services.

Your pool software still pays workers. If it pays directly from Ironwood,
run only `sweep` and use the batch example below.

## Pay a batch of workers

Pass this parameter array to `z_sendmany`. Replace the placeholders with
addresses on the same network. Amounts are in ZEC. The example pays one
PQ-only address and one legacy transparent address.

```json
[
  "<payout>",
  [
    {"address": "<worker PQ-only address>", "amount": 0.001},
    {"address": "<worker legacy address>", "amount": 0.002}
  ],
  1,
  null,
  "AllowRevealedRecipients"
]
```

This policy allows public recipient addresses and amounts. The wallet
returns the operation ID directly. Save it with the batch.

## Track both wallet operations

Call `z_getoperationstatus` with `[["<operation ID>"]]`. When the matching
entry reports `success`, save `result.txid`. Call `gettransaction` with
`["<txid>"]` and check confirmations before marking the payment complete.
For the example batch, check both payments using that response.

- Match the PQ worker's address in `pqdetails`. The wallet reports the
  outgoing `amount` as `-0.001` ZEC.
- Pass the wallet's `hex` field to `decoderawtransaction` as `["<hex>"]`.
  Find the legacy worker in `vout[].scriptPubKey.addresses` and check that
  output's `value` is `0.002` ZEC. This works without a transaction index.

If a call times out or the wallet restarts, check wallet history and Zakura's
mempool before retrying. A missing operation ID alone cannot tell you
whether the wallet sent the payment.

The [Regtest pool simulation](../qa/rpc-tests/README.md#nu8-mining-pool-simulation)
exercises maturity, shielding and payouts with two disposable wallets.
It replaces the miner output itself. Test the pool's actual block builder
separately using the Zakura guide.

[mining]: https://github.com/zakura-core/zakura/blob/main/docs/pq-transparent-mining.md
[setup]: https://github.com/zakura-core/zakura/blob/main/docs/zcashd-compat.md
