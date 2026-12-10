use std::convert::{TryFrom, TryInto};

use group::{ff::Field, Group, GroupEncoding};
use rand_10::{rng as thread_rng, RngExt};
use sapling::value::ValueCommitment;
use zcash_note_encryption::EphemeralKeyBytes;
use zcash_protocol::value::ZatBalance;

pub(crate) fn test_only_invalid_sapling_bundle(
    spends: usize,
    outputs: usize,
    value_balance: i64,
) -> Box<crate::sapling::Bundle> {
    let mut rng = thread_rng();

    fn gen_array<R: RngExt, const N: usize>(mut rng: R) -> [u8; N] {
        let mut tmp = [0; N];
        rng.fill(&mut tmp[..]);
        tmp
    }

    let spends = (0..spends)
        .map(|_| {
            let cv = ValueCommitment::from_bytes_not_small_order(
                &jubjub::ExtendedPoint::random(&mut rng).to_bytes(),
            )
            .unwrap();
            let anchor = jubjub::Base::random(&mut rng);
            let nullifier = sapling::Nullifier(rng.random());
            let rk = redjubjub::VerificationKey::try_from(
                jubjub::ExtendedPoint::random(&mut rng).to_bytes(),
            )
            .unwrap();
            let zkproof = gen_array(&mut rng);
            let spend_auth_sig = {
                let tmp = gen_array::<_, 64>(&mut rng);
                redjubjub::Signature::from(tmp)
            };

            sapling::bundle::SpendDescription::from_parts(
                cv,
                anchor,
                nullifier,
                rk,
                zkproof,
                spend_auth_sig,
            )
        })
        .collect();

    let outputs = (0..outputs)
        .map(|_| {
            let cv = ValueCommitment::from_bytes_not_small_order(
                &jubjub::ExtendedPoint::random(&mut rng).to_bytes(),
            )
            .unwrap();
            let cmu = sapling::note::ExtractedNoteCommitment::from_bytes(
                &jubjub::Base::random(&mut rng).to_bytes(),
            )
            .unwrap();
            let ephemeral_key =
                EphemeralKeyBytes(jubjub::ExtendedPoint::random(&mut rng).to_bytes());
            let enc_ciphertext = gen_array(&mut rng);
            let out_ciphertext = gen_array(&mut rng);
            let zkproof = gen_array(&mut rng);

            sapling::bundle::OutputDescription::from_parts(
                cv,
                cmu,
                ephemeral_key,
                enc_ciphertext,
                out_ciphertext,
                zkproof,
            )
        })
        .collect();

    let binding_sig = {
        let tmp = gen_array::<_, 64>(&mut rng);
        redjubjub::Signature::from(tmp)
    };

    let bundle = sapling::Bundle::from_parts(
        spends,
        outputs,
        ZatBalance::from_i64(value_balance).unwrap(),
        sapling::bundle::Authorized { binding_sig },
    );
    Box::new(crate::sapling::Bundle(bundle))
}

pub(crate) fn test_only_replace_sapling_nullifier(
    bundle: &mut crate::sapling::Bundle,
    spend_index: usize,
    nullifier: [u8; 32],
) {
    if let Some(bundle) = bundle.0.as_mut() {
        *bundle = sapling::Bundle::from_parts(
            bundle
                .shielded_spends()
                .iter()
                .enumerate()
                .map(|(i, spend)| {
                    if i == spend_index {
                        sapling::bundle::SpendDescription::from_parts(
                            spend.cv().clone(),
                            *spend.anchor(),
                            sapling::Nullifier(nullifier),
                            *spend.rk(),
                            *spend.zkproof(),
                            *spend.spend_auth_sig(),
                        )
                    } else {
                        spend.clone()
                    }
                })
                .collect(),
            bundle.shielded_outputs().to_vec(),
            *bundle.value_balance(),
            *bundle.authorization(),
        )
        .expect("Prior bundle was valid");
    }
}

pub(crate) fn test_only_replace_sapling_output_parts(
    bundle: &mut crate::sapling::Bundle,
    output_index: usize,
    cmu: [u8; 32],
    enc_ciphertext: [u8; 580],
    out_ciphertext: [u8; 80],
) {
    if let Some(bundle) = bundle.0.as_mut() {
        *bundle = sapling::Bundle::from_parts(
            bundle.shielded_spends().to_vec(),
            bundle
                .shielded_outputs()
                .iter()
                .enumerate()
                .map(|(i, output)| {
                    if i == output_index {
                        sapling::bundle::OutputDescription::from_parts(
                            output.cv().clone(),
                            sapling::note::ExtractedNoteCommitment::from_bytes(&cmu).unwrap(),
                            output.ephemeral_key().clone(),
                            enc_ciphertext,
                            out_ciphertext,
                            *output.zkproof(),
                        )
                    } else {
                        output.clone()
                    }
                })
                .collect(),
            *bundle.value_balance(),
            *bundle.authorization(),
        )
        .expect("Prior bundle was valid");
    }
}

/// Builds v7 transactions (ZIP 248) for tests from their parts, through Common's
/// `TransactionData::from_parts_v7_with_pq`, and returns their encoding.
///
/// Every value pool delta follows from the parts, as Common's builder derives it: the
/// transparent delta is the value of the spent legacy and PQ coins less the legacy and
/// PQ outputs, the fee delta is the negated fee, and the NSM delta is the negated ZIP 233
/// amount. A v7 coinbase transaction's coinbase delta is its subsidy less its deposits
/// and the ZIP 235 contribution, its fee delta is the fees it collects, and it expires
/// at its block height. `set_delta` overrides any of them, for invalid cases.
///
/// Scripts are given as bytes, so a test can spend coins whose scripts need no
/// signature. Shielded bundles have valid encodings and random contents: they parse,
/// but their proofs and signatures do not verify. Combine this with
/// `test_only_v7_mutate` for transactions that do not parse.
pub(crate) struct V7TestBuilder {
    consensus_branch_id: u32,
    expiry_height: u32,
    lock_time: u32,
    legacy_inputs: Vec<(transparent::bundle::OutPoint, Vec<u8>, u32, u64)>,
    legacy_outputs: Vec<(u64, Vec<u8>)>,
    pq_inputs: Vec<(transparent::bundle::OutPoint, Vec<u8>, u32, u64)>,
    pq_outputs: Vec<(u64, [u8; 32])>,
    fee: u64,
    zip233_amount: u64,
    sapling: Option<(usize, usize, i64)>,
    signed_sapling: Option<V7TestSignedSapling>,
    orchard: Option<(usize, i64)>,
    ironwood: Option<(usize, i64)>,
    ironwood_outputs: Option<(Vec<u64>, bool)>,
    coinbase: Option<V7TestCoinbase>,
    delta_overrides: Vec<(u32, i64)>,
    sapling_copy: Option<sapling::Bundle<sapling::bundle::Authorized, ZatBalance>>,
    ironwood_copy: Option<orchard::Bundle<orchard::bundle::Authorized, ZatBalance>>,
}

/// A Sapling bundle of outputs whose proofs and binding signature verify.
struct V7TestSignedSapling {
    outputs: usize,
    value: u64,
    /// The coins that the binding signature's digest describes, encoded as for
    /// `v7::precompute`.
    legacy_spent: Vec<u8>,
    pq_spent: Vec<u8>,
}

struct V7TestCoinbase {
    block_height: u32,
    block_subsidy: u64,
    deposits: Vec<(u32, u64)>,
    fees: u64,
    coinbase_data: Vec<u8>,
}

pub(crate) fn test_only_v7_builder() -> Box<V7TestBuilder> {
    Box::new(V7TestBuilder {
        consensus_branch_id: u32::from(zcash_protocol::consensus::BranchId::Nu8),
        expiry_height: 0,
        lock_time: 0,
        legacy_inputs: vec![],
        legacy_outputs: vec![],
        pq_inputs: vec![],
        pq_outputs: vec![],
        fee: 0,
        zip233_amount: 0,
        sapling: None,
        signed_sapling: None,
        orchard: None,
        ironwood: None,
        ironwood_outputs: None,
        coinbase: None,
        delta_overrides: vec![],
        sapling_copy: None,
        ironwood_copy: None,
    })
}

/// Returns the commitment of the single-key PQ script of the Bonsai test key `index`.
pub(crate) fn test_only_v7_pq_commitment(index: u32) -> [u8; 32] {
    use transparent::pq::{single_key, ParameterSet};
    let key = test_pq_signing_key(&test_only_v7_pq_seed(index), false)
        .expect("a test seed has the seed length");
    single_key::commitment(ParameterSet::Bonsai, &key.public_key())
        .expect("a Bonsai public key has the Bonsai length")
}

/// The seed of the Bonsai test key `index`: a 40-byte secret, then a 20-byte public seed.
pub(crate) fn test_only_v7_pq_seed(index: u32) -> [u8; 60] {
    use transparent::pq::bonsai::SEED_BYTES;
    let mut seed = [0x5a; SEED_BYTES];
    seed[..4].copy_from_slice(&index.to_le_bytes());
    // The public seed, the last 20 bytes, differs for each key.
    seed[SEED_BYTES - 4..].copy_from_slice(&index.to_le_bytes());
    seed
}

/// The Bonsai key of `seed`, in custody mode if `custody` is set and in regular mode
/// otherwise. Deriving a key builds part of its top tree, so each key is derived once.
fn test_pq_signing_key(
    seed: &[u8],
    custody: bool,
) -> Result<std::sync::Arc<transparent::pq::bonsai::SigningKey>, String> {
    use std::collections::HashMap;
    use std::sync::{Arc, Mutex, OnceLock};
    use transparent::pq::bonsai::{KeyMode, SigningKey, SEED_BYTES};

    type Keys = HashMap<(Vec<u8>, bool), Arc<SigningKey>>;
    static KEYS: OnceLock<Mutex<Keys>> = OnceLock::new();

    let seed: &[u8; SEED_BYTES] = seed
        .try_into()
        .map_err(|_| format!("a Bonsai seed has {} bytes", SEED_BYTES))?;
    let mut keys = KEYS
        .get_or_init(Default::default)
        .lock()
        .map_err(|_| "the test key cache is poisoned".to_string())?;
    Ok(keys
        .entry((seed.to_vec(), custody))
        .or_insert_with(|| {
            let mode = if custody {
                KeyMode::Custody
            } else {
                KeyMode::Regular
            };
            Arc::new(SigningKey::from_seed(mode, seed))
        })
        .clone())
}

/// The public key of the Bonsai key of `seed` (see [`test_pq_signing_key`]).
pub(crate) fn test_only_v7_pq_public_key(seed: &[u8], custody: bool) -> Result<[u8; 40], String> {
    crate::ffi_guard::guard_result("v7_test::pq_public_key", || {
        test_pq_signing_key(seed, custody).map(|key| key.public_key())
    })
}

/// Signs `message` under `context` with the Bonsai key of `seed`. A PQ spend signs its
/// input's digest under `test_only_v7_pq_signing_context`.
pub(crate) fn test_only_v7_pq_sign(
    seed: &[u8],
    custody: bool,
    message: &[u8],
    context: &[u8],
) -> Result<Vec<u8>, String> {
    crate::ffi_guard::guard_result("v7_test::pq_sign", || {
        test_pq_signing_key(seed, custody)?
            .sign(message, context)
            .map_err(|_| "Bonsai refused to sign".to_string())
    })
}

/// Whether `signature` is a Bonsai signature of `message` under `context` by
/// `public_key`.
pub(crate) fn test_only_v7_pq_verify(
    public_key: &[u8],
    message: &[u8],
    context: &[u8],
    signature: &[u8],
) -> bool {
    transparent::pq::bonsai::verify(public_key, message, context, signature).is_ok()
}

/// The context under which every PQ spend signs (Common #871).
pub(crate) fn test_only_v7_pq_signing_context() -> Vec<u8> {
    transparent::pq::output::SIGNING_CONTEXT.to_vec()
}

/// Signs `message` under the PQ spend context with the wallet key that ZIP 333 derives
/// from `seed` on `network` at the external scope, `account`, `index` and `mode`
/// (`wallet_pq_keys`). A test spends a wallet's PQ coin with it.
pub(crate) fn test_only_wallet_pq_sign(
    network: &str,
    seed: &[u8],
    account: u32,
    index: u32,
    mode: u8,
    message: &[u8],
) -> Result<Vec<u8>, String> {
    use crate::wallet_pq_keys::{network_type, signing_key, EXTERNAL_SCOPE};
    crate::ffi_guard::guard_result("v7_test::wallet_pq_sign", || {
        let network = network_type(network).map_err(|e| e.to_string())?;
        signing_key(network, seed, account, EXTERNAL_SCOPE, index, mode)
            .map_err(|e| e.to_string())?
            .sign(message, transparent::pq::output::SIGNING_CONTEXT)
            .map_err(|_| "Bonsai refused to sign".to_string())
    })
}

/// The format 0 commitment to the PQ script `body` ([ZIP 273] "PQ outputs").
///
/// [ZIP 273]: https://zips.z.cash/zip-0273
pub(crate) fn test_only_v7_pq_commitment_to(body: &[u8]) -> [u8; 32] {
    transparent::pq::output::commitment_to(body)
}

/// Returns the encoded v7 transaction `tx` with the `scriptSig` of its legacy input
/// `index`, or of its PQ input `index` if `pq` is set, replaced by `script_sig`. No
/// signature digest commits to a `scriptSig`, so a test signs a transaction and then
/// writes its signatures into it.
pub(crate) fn test_only_v7_set_script_sig(
    tx: &[u8],
    pq: bool,
    index: u32,
    script_sig: &[u8],
) -> Result<Vec<u8>, String> {
    crate::ffi_guard::guard_result("v7_test::set_script_sig", || {
        use transparent::{address::Script, bundle::TxIn};
        use zcash_primitives::transaction::Transaction;

        let tx = Transaction::read(tx, zcash_protocol::consensus::BranchId::Nu8)
            .map_err(|e| e.to_string())?;
        let index = usize::try_from(index).map_err(|e| e.to_string())?;
        let count = if pq {
            tx.pq_parts().map_or(0, |parts| parts.inputs().len())
        } else {
            tx.transparent_bundle().map_or(0, |bundle| bundle.vin.len())
        };
        if index >= count {
            return Err(format!("the transaction has {} such inputs", count));
        }
        let script = Script(zcash_script::script::Code(script_sig.to_vec()));
        let data = tx.into_data().map_bundles(
            |bundle| {
                bundle.map(|mut bundle| {
                    if !pq {
                        let input = &bundle.vin[index];
                        bundle.vin[index] = TxIn::from_parts(
                            input.prevout().clone(),
                            script.clone(),
                            input.sequence(),
                        );
                    }
                    bundle
                })
            },
            |sapling| sapling,
            |orchard| orchard,
            |parts| {
                parts.map(|parts| {
                    let mut position = 0;
                    parts.map_script_sigs(|old| {
                        let new = if pq && position == index {
                            script.clone()
                        } else {
                            old
                        };
                        position += 1;
                        new
                    })
                })
            },
        );
        let mut bytes = vec![];
        data.freeze()
            .and_then(|tx| tx.write(&mut bytes))
            .map_err(|e| e.to_string())?;
        Ok::<_, String>(bytes)
    })
}

/// The seed of Common's published Bonsai test key, `pq/test_vectors/bonsai_ledger.seed` at
/// Common `38ce631413`: a 40-byte secret, then the 20-byte public seed. The key is a
/// regular key, and its public key is `pq/test_vectors/bonsai_ledger.pk.hex`.
const KAT_SEED: &str = "c5d8ff92b1546b0e2dc0e7fa99bc53761528cfe2c6dbfc91b257680d2ec3e4f9\
                        9abf5075162bcce1c7dafd90b356690c2fc2e5f89bbe5174172acde0";

fn kat_signing_key() -> transparent::pq::bonsai::SigningKey {
    use std::convert::TryInto;
    use transparent::pq::bonsai::{KeyMode, SigningKey, SEED_BYTES};
    let seed: [u8; SEED_BYTES] = hex::decode(KAT_SEED)
        .expect("the seed is hex")
        .try_into()
        .expect("the seed has SEED_BYTES bytes");
    SigningKey::from_seed(KeyMode::Regular, &seed)
}

/// Returns the public key of the known-answer key (case-64).
pub(crate) fn test_only_kat_public_key() -> Vec<u8> {
    kat_signing_key().public_key().to_vec()
}

/// Signs `message` under `context` with the known-answer key, through Common's
/// `SigningKey::sign`, which is deterministic (case-64).
pub(crate) fn test_only_kat_sign(message: &[u8], context: &[u8]) -> Result<Vec<u8>, String> {
    crate::ffi_guard::guard_result("v7_test::kat_sign", || {
        kat_signing_key()
            .sign(message, context)
            .map_err(|_| "Bonsai signing failed".to_string())
    })
}

impl V7TestBuilder {
    pub(crate) fn set_header(&mut self, consensus_branch_id: u32, expiry_height: u32) {
        self.consensus_branch_id = consensus_branch_id;
        self.expiry_height = expiry_height;
    }

    pub(crate) fn set_lock_time(&mut self, lock_time: u32) {
        self.lock_time = lock_time;
    }

    pub(crate) fn add_legacy_input(
        &mut self,
        prevout_hash: [u8; 32],
        prevout_n: u32,
        script_sig: &[u8],
        sequence: u32,
        coin_value: u64,
    ) {
        self.legacy_inputs.push((
            transparent::bundle::OutPoint::new(prevout_hash, prevout_n),
            script_sig.to_vec(),
            sequence,
            coin_value,
        ));
    }

    pub(crate) fn add_legacy_output(&mut self, value: u64, script_pubkey: &[u8]) {
        self.legacy_outputs.push((value, script_pubkey.to_vec()));
    }

    pub(crate) fn add_pq_input(
        &mut self,
        prevout_hash: [u8; 32],
        prevout_n: u32,
        script_sig: &[u8],
        sequence: u32,
        coin_value: u64,
    ) {
        self.pq_inputs.push((
            transparent::bundle::OutPoint::new(prevout_hash, prevout_n),
            script_sig.to_vec(),
            sequence,
            coin_value,
        ));
    }

    /// Adds a Bonsai PQ output that commits to `commitment`.
    pub(crate) fn add_pq_output(&mut self, value: u64, commitment: [u8; 32]) {
        self.pq_outputs.push((value, commitment));
    }

    pub(crate) fn set_fee(&mut self, fee: u64) {
        self.fee = fee;
    }

    pub(crate) fn set_zip233_amount(&mut self, amount: u64) {
        self.zip233_amount = amount;
    }

    /// Adds a Sapling bundle with random contents, whose spends share one anchor.
    pub(crate) fn set_sapling(&mut self, spends: usize, outputs: usize, value_balance: i64) {
        self.sapling = Some((spends, outputs, value_balance));
    }

    /// Adds a Sapling bundle of `outputs` outputs of `value` each, padded as a wallet pads
    /// it, whose proofs and binding signature verify. The binding signature signs the
    /// ZIP 248 digest that the coins `legacy_spent` and `pq_spent` give, encoded as for
    /// `v7::precompute`. Building it needs the Sapling proving parameters.
    pub(crate) fn set_signed_sapling_outputs(
        &mut self,
        outputs: usize,
        value: u64,
        legacy_spent: &[u8],
        pq_spent: &[u8],
    ) {
        self.signed_sapling = Some(V7TestSignedSapling {
            outputs,
            value,
            legacy_spent: legacy_spent.to_vec(),
            pq_spent: pq_spent.to_vec(),
        });
    }

    /// Adds an Orchard bundle with random contents and `actions` actions.
    pub(crate) fn set_orchard(&mut self, actions: usize, value_balance: i64) {
        self.orchard = Some((actions, value_balance));
    }

    /// Adds an Ironwood bundle with random contents and `actions` actions, in place of any
    /// `set_ironwood_outputs` bundle.
    pub(crate) fn set_ironwood(&mut self, actions: usize, value_balance: i64) {
        self.ironwood = Some((actions, value_balance));
        self.ironwood_outputs = None;
    }

    /// Adds an Ironwood bundle that pays `values` to random addresses with spends disabled,
    /// as a coinbase transaction's bundle does, in place of any `set_ironwood` bundle. The
    /// all-zero outgoing viewing key recovers each output when `recoverable` (ZIP 213), and
    /// a random one does otherwise. The notes are real; the proof and signatures are not.
    /// `set_delta` cannot change this bundle's balance, and `build` fails if it tries.
    pub(crate) fn set_ironwood_outputs(&mut self, values: &[u64], recoverable: bool) {
        self.ironwood_outputs = Some((values.to_vec(), recoverable));
        self.ironwood = None;
    }

    /// Makes the transaction a v7 coinbase transaction for the block at `block_height`,
    /// which collects `fees` and deposits `deposit_values[i]` into lockbox
    /// `deposit_ids[i]`.
    pub(crate) fn set_coinbase(
        &mut self,
        block_height: u32,
        block_subsidy: u64,
        deposit_ids: &[u32],
        deposit_values: &[u64],
        fees: u64,
        coinbase_data: &[u8],
    ) {
        self.coinbase = Some(V7TestCoinbase {
            block_height,
            block_subsidy,
            deposits: deposit_ids
                .iter()
                .copied()
                .zip(deposit_values.iter().copied())
                .collect(),
            fees,
            coinbase_data: coinbase_data.to_vec(),
        });
    }

    /// Uses the Sapling and Ironwood bundles of the encoded v5 or v6 transaction `tx`, so
    /// that a wallet can decrypt the outputs of the v7 transaction. Their value balances
    /// become the bundles' deltas. Their signatures do not verify in the v7 transaction.
    pub(crate) fn copy_shielded_bundles(&mut self, tx: &[u8]) -> Result<(), String> {
        crate::ffi_guard::guard_result("v7_test::copy_shielded_bundles", || {
            let tx = zcash_primitives::transaction::Transaction::read(
                tx,
                zcash_protocol::consensus::BranchId::Nu8,
            )
            .map_err(|e| e.to_string())?;
            self.sapling_copy = tx.sapling_bundle().cloned();
            self.ironwood_copy = tx.ironwood_bundle().cloned();
            self.sapling = None;
            self.ironwood = None;
            Ok::<(), String>(())
        })
    }

    /// Sets `mValuePoolDeltas[bundle_type]` to `value`, which 0 removes.
    pub(crate) fn set_delta(&mut self, bundle_type: u32, value: i64) {
        self.delta_overrides.push((bundle_type, value));
    }

    /// Returns the encoding of the transaction, or an error if Common refuses its parts.
    pub(crate) fn build(&self) -> Result<Vec<u8>, String> {
        crate::ffi_guard::guard_result("v7_test::build", || self.build_inner())
    }

    fn build_inner(&self) -> Result<Vec<u8>, String> {
        let tx = self.build_transaction()?;
        let mut bytes = vec![];
        tx.write(&mut bytes).map_err(|e| e.to_string())?;
        Ok(bytes)
    }

    /// Returns the transaction, which may break limits that parsing enforces.
    pub(crate) fn build_transaction(
        &self,
    ) -> Result<zcash_primitives::transaction::Transaction, String> {
        use transparent::{
            address::Script,
            bundle::{Authorized, Bundle, TxIn, TxOut},
            pq::ParameterSet,
        };
        use zcash_primitives::transaction::{
            components::orchard as orchard_serialization,
            v7::{CoinbaseBundle, LockboxDeposit, LockboxId, PqParts, PqTxIn, PqTxOut, V7Fields},
            TransactionData,
        };
        use zcash_protocol::{
            consensus::{BlockHeight, BranchId},
            value::Zatoshis,
        };

        let zats = |v: u64| Zatoshis::from_u64(v).map_err(|_| format!("{} is not an amount", v));
        let bal = |v: i64| ZatBalance::from_i64(v).map_err(|_| format!("{} is not a balance", v));
        let script = |bytes: &[u8]| {
            let mut encoded = vec![];
            zcash_encoding::Vector::write(&mut encoded, bytes, |w, b| {
                std::io::Write::write_all(w, &[*b])
            })
            .expect("writing to a Vec cannot fail");
            Script::read(&encoded[..]).expect("a length-prefixed script reads back")
        };

        let branch = BranchId::try_from(self.consensus_branch_id)
            .map_err(|_| format!("unknown branch ID {:#010x}", self.consensus_branch_id))?;

        let vin = self
            .legacy_inputs
            .iter()
            .map(|(prevout, sig, seq, _)| TxIn::from_parts(prevout.clone(), script(sig), *seq))
            .collect::<Vec<_>>();
        let vout = self
            .legacy_outputs
            .iter()
            .map(|(value, spk)| Ok(TxOut::new(zats(*value)?, script(spk))))
            .collect::<Result<Vec<_>, String>>()?;
        let transparent_bundle = Some(Bundle {
            vin,
            vout,
            authorization: Authorized,
        });
        let pq = PqParts::from_parts(
            self.pq_inputs
                .iter()
                .map(|(prevout, sig, seq, _)| {
                    PqTxIn::from_parts(prevout.clone(), script(sig), *seq)
                })
                .collect(),
            self.pq_outputs
                .iter()
                .map(|(value, commitment)| {
                    Ok(PqTxOut::new(
                        zats(*value)?,
                        ParameterSet::Bonsai,
                        *commitment,
                    ))
                })
                .collect::<Result<Vec<_>, String>>()?,
        );

        let spent: u64 = self
            .legacy_inputs
            .iter()
            .chain(self.pq_inputs.iter())
            .map(|i| i.3)
            .sum();
        let created: u64 = self
            .legacy_outputs
            .iter()
            .map(|o| o.0)
            .chain(self.pq_outputs.iter().map(|o| o.0))
            .sum();
        let mut fields = V7Fields::default();
        fields.value_deltas.transparent = bal(spent as i64 - created as i64)?;
        fields.value_deltas.nsm = bal(-(self.zip233_amount as i64))?;
        let mut expiry_height = self.expiry_height;
        if let Some(cb) = &self.coinbase {
            let deposits = cb
                .deposits
                .iter()
                .map(|(id, value)| {
                    Ok(LockboxDeposit {
                        lockbox_id: LockboxId::new(*id).ok_or("lockbox ID out of range")?,
                        value: zats(*value)?,
                    })
                })
                .collect::<Result<Vec<_>, String>>()?;
            let deposited: u64 = cb.deposits.iter().map(|d| d.1).sum();
            fields.coinbase_bundle = Some(
                CoinbaseBundle::new(
                    BlockHeight::from_u32(cb.block_height),
                    zats(cb.block_subsidy)?,
                    deposits,
                    cb.coinbase_data.clone(),
                    None,
                )
                .map_err(|e| e.to_string())?,
            );
            // ZIP 235 removes 60% of the collected fees, rounded down.
            let contribution = cb.fees * 6 / 10;
            fields.value_deltas.coinbase =
                bal(cb.block_subsidy as i64 - deposited as i64 - contribution as i64)?;
            fields.value_deltas.fee = bal(cb.fees as i64)?;
            expiry_height = cb.block_height;
        } else {
            fields.value_deltas.fee = bal(-(self.fee as i64))?;
        }

        // The shielded bundles carry their deltas as their value balances.
        let mut balances = [
            self.sapling.map(|s| s.2),
            self.orchard.map(|o| o.1),
            self.ironwood.map(|i| i.1),
        ];
        for (bundle_type, value) in &self.delta_overrides {
            match *bundle_type {
                0 => fields.value_deltas.transparent = bal(*value)?,
                1 => fields.value_deltas.coinbase = bal(*value)?,
                2..=4 => {
                    let balance = &mut balances[*bundle_type as usize - 2];
                    if balance.is_none() {
                        return Err(format!("bundle type {} has no bundle", bundle_type));
                    }
                    *balance = Some(*value);
                }
                5 => fields.value_deltas.fee = bal(*value)?,
                6 => fields.value_deltas.nsm = bal(*value)?,
                _ => {
                    return Err(format!(
                        "no value pool delta for bundle type {}",
                        bundle_type
                    ))
                }
            }
        }

        let mut rng = thread_rng();
        let sapling_bundle = self
            .sapling
            .zip(balances[0])
            .and_then(|((spends, outputs, _), value_balance)| {
                test_only_invalid_sapling_bundle(spends, outputs, value_balance).0
            })
            .map(share_first_anchor)
            .or_else(|| self.sapling_copy.clone());
        let orchard_version = |pool| {
            orchard_serialization::bundle_version_for_branch(branch, pool)
                .ok_or("the Orchard-protocol pool is not active in this branch")
        };
        let orchard_bundle = self
            .orchard
            .zip(balances[1])
            .map(|((actions, _), v)| {
                random_orchard_bundle(
                    &mut rng,
                    actions,
                    v,
                    orchard_version(orchard::ValuePool::Orchard)?,
                )
            })
            .transpose()?;
        let ironwood_bundle = match &self.ironwood_outputs {
            Some((values, recoverable)) => Some(ironwood_output_bundle(
                &mut rng,
                values,
                *recoverable,
                orchard_version(orchard::ValuePool::Ironwood)?,
            )?),
            None => self
                .ironwood
                .zip(balances[2])
                .map(|((actions, _), v)| {
                    random_orchard_bundle(
                        &mut rng,
                        actions,
                        v,
                        orchard_version(orchard::ValuePool::Ironwood)?,
                    )
                })
                .transpose()?
                .or_else(|| self.ironwood_copy.clone()),
        };

        let data = match &self.signed_sapling {
            None => TransactionData::from_parts_v7_with_pq(
                branch,
                self.lock_time,
                BlockHeight::from_u32(expiry_height),
                transparent_bundle,
                sapling_bundle,
                orchard_bundle,
                ironwood_bundle,
                fields,
                Some(pq),
            )
            .map_err(|e| e.to_string())?,
            Some(_) if self.sapling.is_some() => {
                return Err("set_sapling and set_signed_sapling_outputs conflict".into())
            }
            Some(signed) => signed.sign(
                branch,
                self.lock_time,
                BlockHeight::from_u32(expiry_height),
                transparent_bundle,
                orchard_bundle,
                ironwood_bundle,
                fields,
                pq,
            )?,
        };
        data.freeze().map_err(|e| e.to_string())
    }
}

impl V7TestSignedSapling {
    /// Returns the v7 transaction of the given parts with this Sapling bundle, signed as
    /// Common's builder signs it: the binding signature signs its own digest, which
    /// `V7SignatureHashes` computes from the unsigned transaction and the spent coins.
    #[allow(clippy::too_many_arguments)]
    fn sign(
        &self,
        branch: zcash_protocol::consensus::BranchId,
        lock_time: u32,
        expiry_height: zcash_protocol::consensus::BlockHeight,
        transparent_bundle: Option<transparent::bundle::Bundle<transparent::bundle::Authorized>>,
        orchard_bundle: Option<orchard::Bundle<orchard::bundle::Authorized, ZatBalance>>,
        ironwood_bundle: Option<orchard::Bundle<orchard::bundle::Authorized, ZatBalance>>,
        fields: zcash_primitives::transaction::v7::V7Fields,
        pq: zcash_primitives::transaction::v7::PqParts<transparent::bundle::Authorized>,
    ) -> Result<
        zcash_primitives::transaction::TransactionData<zcash_primitives::transaction::Authorized>,
        String,
    > {
        use rand_10::rngs::SysRng;
        use rand_core_10::UnwrapErr;
        use sapling::{
            builder::{Builder, BundleType, InProgress, Proven, Unsigned},
            note_encryption::Zip212Enforcement,
            value::NoteValue,
            zip32::ExtendedSpendingKey,
            Anchor,
        };
        use zcash_primitives::transaction::{
            sighash::V7SignatureHashes, v7::ShieldedBundleType, Authorization, Authorized,
            TransactionData,
        };

        use crate::{
            sapling::StaticTxProver,
            transaction_ffi::{MapTransparent, TransparentAuth},
            v7_ffi::{pq_coin, read_outputs},
        };

        /// A v7 transaction whose Sapling bundle is proven but unsigned, and whose legacy
        /// inputs carry their coins, as signing needs.
        struct SignableAuth;
        impl Authorization for SignableAuth {
            type TransparentAuth = TransparentAuth;
            type SaplingAuth = InProgress<Proven, Unsigned>;
            type OrchardAuth = orchard::bundle::Authorized;
        }

        /// Drops the coins that signing needed.
        struct DropCoins;
        impl transparent::bundle::MapAuth<TransparentAuth, transparent::bundle::Authorized> for DropCoins {
            fn map_script_sig(
                &self,
                s: transparent::address::Script,
            ) -> transparent::address::Script {
                s
            }
            fn map_authorization(&self, _: TransparentAuth) -> transparent::bundle::Authorized {
                transparent::bundle::Authorized
            }
        }

        let legacy_spent = read_outputs(&self.legacy_spent, "legacy_spent")?;
        let pq_spent = read_outputs(&self.pq_spent, "pq_spent")?
            .iter()
            .map(|out| pq_coin(out).ok_or("pq_spent holds a coin that is not a PQ coin"))
            .collect::<Result<Vec<_>, _>>()?;

        let rng = UnwrapErr(SysRng);
        let (_, address) = ExtendedSpendingKey::master(&[0; 32]).default_address();
        let mut builder = Builder::new(
            Zip212Enforcement::On,
            BundleType::DEFAULT,
            Anchor::empty_tree(),
        );
        for _ in 0..self.outputs {
            builder
                .add_output(
                    None,
                    address,
                    NoteValue::from_raw(self.value),
                    zcash_protocol::memo::MemoBytes::empty().into_bytes(),
                )
                .map_err(|e| e.to_string())?;
        }
        let prover = StaticTxProver;
        let unsigned = builder
            .build::<StaticTxProver, StaticTxProver, _, ZatBalance>(&[], rng)
            .map_err(|e| e.to_string())?
            .ok_or("the Sapling bundle has no outputs")?
            .0
            .create_proofs(&prover, &prover, rng, ());

        let unsigned_tx = TransactionData::<SignableAuth>::from_parts_v7_with_pq(
            branch,
            lock_time,
            expiry_height,
            transparent_bundle.map(|b| b.map_authorization(MapTransparent::new(legacy_spent))),
            Some(unsigned),
            orchard_bundle,
            ironwood_bundle,
            fields,
            Some(pq.map_script_sigs::<TransparentAuth>(|s| s)),
        )
        .map_err(|e| e.to_string())?;
        let digests = V7SignatureHashes::new(&unsigned_tx, &pq_spent)
            .and_then(|hashes| hashes.shielded_sighashes(ShieldedBundleType::Sapling))
            .and_then(|sighashes| sighashes.into_sapling_digests())
            .map_err(|e| e.to_string())?;
        unsigned_tx.try_map_bundles::<Authorized, String>(
            |t| Ok(t.map(|b| b.map_authorization(DropCoins))),
            |s| {
                s.map(|b| {
                    b.apply_signatures(rng, digests, &[])
                        .map_err(|e| e.to_string())
                })
                .transpose()
            },
            Ok,
            |p| Ok(p.map(|p| p.map_script_sigs::<transparent::bundle::Authorized>(|s| s))),
        )
    }
}

/// Gives every spend of `bundle` the anchor of its first spend, as v7 requires.
fn share_first_anchor(
    bundle: sapling::Bundle<sapling::bundle::Authorized, ZatBalance>,
) -> sapling::Bundle<sapling::bundle::Authorized, ZatBalance> {
    let Some(anchor) = bundle.shielded_spends().first().map(|s| *s.anchor()) else {
        return bundle;
    };
    sapling::Bundle::from_parts(
        bundle
            .shielded_spends()
            .iter()
            .map(|spend| {
                sapling::bundle::SpendDescription::from_parts(
                    spend.cv().clone(),
                    anchor,
                    *spend.nullifier(),
                    *spend.rk(),
                    *spend.zkproof(),
                    *spend.spend_auth_sig(),
                )
            })
            .collect(),
        bundle.shielded_outputs().to_vec(),
        *bundle.value_balance(),
        *bundle.authorization(),
    )
    .expect("the bundle had spends")
}

/// An Orchard-protocol bundle of `version` whose fields have valid encodings and random
/// values, with spends and outputs enabled and cross-address transfers disabled.
fn random_orchard_bundle<R: RngExt>(
    rng: &mut R,
    actions: usize,
    value_balance: i64,
    version: orchard::bundle::BundleVersion,
) -> Result<orchard::Bundle<orchard::bundle::Authorized, ZatBalance>, String> {
    use group::ff::PrimeField;
    use orchard::{
        note::{ExtractedNoteCommitment, Nullifier, TransmittedNoteCiphertext},
        primitives::redpallas,
        value::ValueCommitment,
        Action, Anchor, Proof,
    };
    use pasta_curves::pallas;

    fn bytes<R: RngExt, const N: usize>(rng: &mut R) -> [u8; N] {
        let mut tmp = [0; N];
        rng.fill(&mut tmp[..]);
        tmp
    }
    let point = |rng: &mut R| pallas::Point::random(&mut *rng).to_bytes();
    let base = |rng: &mut R| pallas::Base::random(&mut *rng).to_repr();

    let actions = (0..actions)
        .map(|_| {
            Action::from_parts(
                Nullifier::from_bytes(&base(rng)).unwrap(),
                redpallas::VerificationKey::try_from(point(rng)).unwrap(),
                ExtractedNoteCommitment::from_bytes(&base(rng)).unwrap(),
                TransmittedNoteCiphertext {
                    epk_bytes: point(rng),
                    enc_ciphertext: bytes(rng),
                    out_ciphertext: bytes(rng),
                },
                ValueCommitment::from_bytes(&point(rng)).unwrap(),
                redpallas::Signature::from(bytes::<_, 64>(rng)),
            )
            .map_err(|e| format!("{:?}", e))
        })
        .collect::<Result<Vec<_>, String>>()?;
    let actions = nonempty::NonEmpty::from_vec(actions).ok_or("a bundle has an action")?;
    let n = actions.len();
    orchard::Bundle::try_from_parts(
        actions,
        orchard::bundle::Flags::from_byte(0b011, version).ok_or("flags")?,
        ZatBalance::from_i64(value_balance).map_err(|_| "value balance")?,
        Anchor::from_bytes(base(rng)).unwrap(),
        orchard::bundle::Authorized::from_parts(
            Proof::new(vec![0; Proof::expected_proof_size(n)]),
            redpallas::Signature::from(bytes::<_, 64>(rng)),
        ),
        version,
    )
    .map_err(|e| format!("{:?}", e))
}

/// An Ironwood bundle of `version` that pays `values` to random addresses, with outputs
/// and cross-address transfers enabled and spends disabled. Common's builder encrypts each
/// note, so the all-zero outgoing viewing key recovers it when `recoverable`; otherwise a
/// random key encrypts it. The proof is zeros and the signatures are random.
fn ironwood_output_bundle<R: RngExt>(
    rng: &mut R,
    values: &[u64],
    recoverable: bool,
    version: orchard::bundle::BundleVersion,
) -> Result<orchard::Bundle<orchard::bundle::Authorized, ZatBalance>, String> {
    use orchard::{
        builder::{Builder, BundleType},
        bundle::{Authorized, Flags},
        keys::{FullViewingKey, OutgoingViewingKey, Scope, SpendingKey},
        primitives::redpallas,
        value::NoteValue,
        Anchor, Proof,
    };

    fn bytes<R: RngExt, const N: usize>(rng: &mut R) -> [u8; N] {
        let mut tmp = [0; N];
        rng.fill(&mut tmp[..]);
        tmp
    }

    let flags = Flags::from_byte(0b110, version).ok_or("flags")?;
    let mut builder = Builder::new(BundleType::Coinbase, version, flags, Anchor::empty_tree())
        .map_err(|e| format!("{:?}", e))?;
    let ovk = OutgoingViewingKey::from(if recoverable { [0; 32] } else { bytes(rng) });
    for value in values {
        let sk = loop {
            if let Some(sk) = Option::<SpendingKey>::from(SpendingKey::from_bytes(bytes(rng))) {
                break sk;
            }
        };
        let recipient = FullViewingKey::from(&sk).address_at(0u32, Scope::External);
        builder
            .add_output(
                Some(ovk.clone()),
                recipient,
                NoteValue::from_raw(*value),
                [0; 512],
            )
            .map_err(|e| format!("{:?}", e))?;
    }
    let (bundle, _) = builder
        .build::<ZatBalance>(&mut *rng)
        .map_err(|e| format!("{:?}", e))?
        .ok_or("the bundle has no outputs")?;
    let n = bundle.actions().len();
    Ok(bundle.map_authorization(
        rng,
        |rng, _, _| redpallas::Signature::from(bytes::<_, 64>(rng)),
        |rng, _| {
            Authorized::from_parts(
                Proof::new(vec![0; Proof::expected_proof_size(n)]),
                redpallas::Signature::from(bytes::<_, 64>(rng)),
            )
        },
    ))
}

/// Replaces the one occurrence of `from` in the encoded transaction `tx` with `to`, for
/// encodings that Common never writes. Returns an error unless `from` occurs exactly once.
pub(crate) fn test_only_v7_mutate(tx: &[u8], from: &[u8], to: &[u8]) -> Result<Vec<u8>, String> {
    let at = |start: usize| {
        tx.get(start..)
            .and_then(|rest| rest.windows(from.len()).position(|w| w == from))
            .map(|i| start + i)
    };
    match (from.is_empty(), at(0)) {
        (false, Some(i)) if at(i + 1).is_none() => {
            let mut out = tx[..i].to_vec();
            out.extend_from_slice(to);
            out.extend_from_slice(&tx[i + from.len()..]);
            Ok(out)
        }
        (false, Some(_)) => Err("the pattern occurs more than once".into()),
        _ => Err("the pattern does not occur".into()),
    }
}
