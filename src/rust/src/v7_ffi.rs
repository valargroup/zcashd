//! The bridge surface for v7 transactions (ZIP 248 v7, NU8).
//!
//! `bridge.rs` declares these functions in the cxx namespace `v7`, beside the Sapling and
//! Orchard types they share: cxx cannot use one Rust type across two bridges
//! (dtolnay/cxx#496). A function that no lane has filled in yet is a stub that returns an
//! error (`impl-plan.md` "Bridge surface owners"):
//!
//! - `codec-1`: `parse`, `Tx::write`, `Tx::box_clone`, `Tx::shape`, and the bundle
//!   accessors.
//! - `rules-1`: `Tx::check_rules`.
//! - `rpc-1`: `Tx::rpc_fields`.
//! - `digests-1`: `precompute` and the per-signature shielded checks.
//! - `scripts-1`: `Precomputed::verify_legacy_input`, `Precomputed::verify_pq_input`, and
//!   `pq_sigops`.
//!
//! Common #871 signs every PQ spend under the fixed context `ZcashT`, so `precompute` and
//! `verify_pq_input` take no network.
//!
//! Every function runs under the bridge panic guard (decision D-16). A lane that fills one
//! in keeps the guard.

use std::convert::TryFrom;
use std::io::{self, Read, Write};
use std::mem;
use std::sync::Arc;

use transparent::pq::ParameterSet;
use zcash_encoding::Vector;
use zcash_primitives::transaction::{
    v7::{BundleId, TransactionRuleError},
    Transaction, TxVersion,
};
use zcash_protocol::{
    consensus::BranchId,
    constants::{V7_TX_VERSION, V7_VERSION_GROUP_ID},
};

use crate::{
    bridge::ffi::{
        LockboxDeposit, MinerSignal, PqInput, PqInputScript, PqOutput, RuleCode, V7RpcFields,
        V7Shape, ValuePool as OrchardValuePool, ValuePoolDeltaEntry,
    },
    ffi_guard::guard_result,
    orchard_bundle::Bundle as OrchardBundle,
    orchard_ffi::BatchValidator as OrchardBatchValidator,
    sapling::{BatchValidator as SaplingBatchValidator, Bundle as SaplingBundle},
    streams::CppStream,
};

/// The header of every v7 transaction: `fOverwintered` set and version 7.
pub(crate) const V7_HEADER: u32 = (1 << 31) | V7_TX_VERSION;

/// A v7 transaction that Common parsed.
///
/// A parsed transaction never changes, so copies share it.
pub(crate) struct Tx(Arc<Transaction>);

/// The signature digests and prepared PQ inputs of one v7 transaction.
pub(crate) struct Precomputed(());

/// Returns the error of an entry point that no lane has filled in yet.
fn stub<T>(entry: &'static str) -> Result<T, String> {
    guard_result(entry, || {
        Err(format!(
            "{} is not implemented: v7 transactions are not supported yet",
            entry
        ))
    })
}

/// Parses a v7 transaction whose header C++ has already read.
///
/// C++ calls this after it has read the 4-byte header and the 4-byte version group ID,
/// and only for the v7 pair. Common's `Transaction::read` reads the whole transaction,
/// so this puts both fields back in front of the rest of the stream. The branch
/// argument of `Transaction::read` applies only to v1 to v4; a v7 transaction states its
/// own branch, which decoding checks.
pub(crate) fn v7_parse(header: u32, stream: &mut CppStream<'_>) -> Result<Box<Tx>, String> {
    guard_result("v7::parse", || {
        parse_after_header(header, stream).map(Box::new)
    })
}

/// Parses a v7 transaction from `rest`, the bytes that follow its header and version group
/// ID.
pub(crate) fn parse_after_header<R: Read>(header: u32, rest: R) -> Result<Tx, String> {
    if header != V7_HEADER {
        return Err(format!("{:#010x} is not the v7 transaction header", header));
    }
    let mut prefix = [0; 8];
    prefix[..4].copy_from_slice(&header.to_le_bytes());
    prefix[4..].copy_from_slice(&V7_VERSION_GROUP_ID.to_le_bytes());
    let tx = Transaction::read((&prefix[..]).chain(rest), BranchId::Nu8)
        .map_err(|e| format!("Failed to parse v7 transaction: {}", e))?;
    if tx.version() != TxVersion::V7 {
        return Err("Failed to parse v7 transaction: not a v7 transaction".into());
    }
    Ok(Tx(Arc::new(tx)))
}

impl Tx {
    /// The transaction that Common parsed.
    pub(crate) fn inner(&self) -> &Transaction {
        &self.0
    }

    /// Writes the transaction after its header and version group ID, which C++ writes,
    /// so that it is the inverse of [`v7_parse`].
    pub(crate) fn write(&self, stream: &mut CppStream<'_>) -> Result<(), String> {
        guard_result("v7::Tx::write", || self.write_after_header(stream))
    }

    pub(crate) fn write_after_header<W: Write>(&self, mut writer: W) -> Result<(), String> {
        let mut bytes = Vec::new();
        self.0
            .write(&mut bytes)
            .map_err(|e| format!("Failed to write v7 transaction: {}", e))?;
        // Common writes the header and version group ID first, as it read them.
        let body = bytes
            .get(8..)
            .ok_or_else(|| "Failed to write v7 transaction: missing header".to_string())?;
        writer
            .write_all(body)
            .map_err(|e| format!("Failed to write v7 transaction: {}", e))
    }

    pub(crate) fn box_clone(&self) -> Result<Box<Tx>, String> {
        guard_result("v7::Tx::box_clone", || {
            Ok::<_, String>(Box::new(Tx(self.0.clone())))
        })
    }

    /// Returns an estimate of the dynamically-allocated Rust heap memory used by this
    /// parsed v7 transaction (the `Box<Tx>`, `Arc<Transaction>`, and the heap buffers
    /// inside its transparent, PQ, shielded, and coinbase bundles).
    ///
    /// Infallible memory-usage estimate mirroring `sapling::Bundle::recursive_dynamic_usage`
    /// and `orchard_bundle::Bundle::recursive_dynamic_usage`.
    pub(crate) fn recursive_dynamic_usage(&self) -> usize {
        let tx = self.inner();
        let mut usage = mem::size_of::<Self>()
            .saturating_add(2 * mem::size_of::<usize>())
            .saturating_add(mem::size_of::<Transaction>());

        if let Some(bundle) = tx.transparent_bundle() {
            usage = usage.saturating_add(bundle.vin.capacity().saturating_mul(mem::size_of::<
                transparent::bundle::TxIn<transparent::bundle::Authorized>,
            >()));
            for input in &bundle.vin {
                usage = usage.saturating_add(input.script_sig().0 .0.capacity());
            }
            usage = usage.saturating_add(
                bundle
                    .vout
                    .capacity()
                    .saturating_mul(mem::size_of::<transparent::bundle::TxOut>()),
            );
            for output in &bundle.vout {
                usage = usage.saturating_add(output.script_pubkey().0 .0.capacity());
            }
        }

        if let Some(pq) = tx.pq_parts() {
            usage = usage.saturating_add(mem::size_of_val(pq.inputs()));
            for input in pq.inputs() {
                usage = usage.saturating_add(input.script_sig().0 .0.capacity());
            }
            usage = usage.saturating_add(mem::size_of_val(pq.outputs()));
        }

        if let Some(bundle) = tx.sapling_bundle() {
            usage = usage.saturating_add(crate::sapling::bundle_heap_usage(bundle));
        }
        if let Some(bundle) = tx.orchard_bundle() {
            usage = usage.saturating_add(crate::orchard_bundle::bundle_heap_usage(bundle));
        }
        if let Some(bundle) = tx.ironwood_bundle() {
            usage = usage.saturating_add(crate::orchard_bundle::bundle_heap_usage(bundle));
        }

        if let Some(cb) = tx.coinbase_bundle() {
            usage = usage.saturating_add(mem::size_of_val(cb.lockbox_deposits()));
            usage = usage.saturating_add(cb.coinbase_data().len());
            if let Some(poll) = cb.miner_poll() {
                usage = usage.saturating_add(mem::size_of_val(poll.signals()));
            }
        }

        usage
    }

    /// Returns the fields that C++ copies into `V7Data`.
    pub(crate) fn shape(&self) -> Result<V7Shape, String> {
        guard_result("v7::Tx::shape", || self.shape_inner())
    }

    fn shape_inner(&self) -> Result<V7Shape, String> {
        let tx = self.inner();
        let pq = tx.pq_parts();
        let pq_inputs = pq
            .map(|pq| {
                pq.inputs()
                    .iter()
                    .map(|input| PqInput {
                        prevout_hash: *input.prevout().hash(),
                        prevout_n: input.prevout().n(),
                        sequence: input.sequence(),
                    })
                    .collect()
            })
            .unwrap_or_default();
        let pq_outputs = pq
            .map(|pq| {
                pq.outputs()
                    .iter()
                    .map(|output| {
                        let mut script = [0; 34];
                        script[0] = output.format();
                        script[1] = output.scheme();
                        script[2..].copy_from_slice(output.commitment());
                        PqOutput {
                            value: i64::try_from(output.value().into_u64())
                                .expect("a PQ output value is at most MAX_MONEY"),
                            script,
                        }
                    })
                    .collect()
            })
            .unwrap_or_default();

        let deltas = tx
            .value_pool_deltas()
            .ok_or("Failed to read v7 transaction: not a v7 transaction")?;
        let delta = |bundle: BundleId| {
            deltas
                .iter()
                .find(|d| d.bundle == bundle)
                .map_or(0, |d| d.value.get())
        };

        let coinbase = tx.coinbase_bundle();
        Ok(V7Shape {
            consensus_branch_id: u32::from(tx.consensus_branch_id()),
            lock_time: tx.lock_time(),
            expiry_height: u32::from(tx.expiry_height()),
            is_coinbase: tx.is_coinbase(),
            pq_inputs,
            pq_outputs,
            transparent_delta: delta(BundleId::TRANSPARENT),
            coinbase_delta: delta(BundleId::COINBASE),
            sapling_delta: delta(BundleId::SAPLING),
            orchard_delta: delta(BundleId::ORCHARD),
            ironwood_delta: delta(BundleId::IRONWOOD),
            fee_delta: delta(BundleId::FEE),
            nsm_delta: delta(BundleId::NSM),
            block_height: coinbase.map_or(0, |c| u32::from(c.block_height())),
            block_subsidy: coinbase.map_or(0, |c| {
                i64::try_from(c.block_subsidy().into_u64())
                    .expect("a block subsidy is at most MAX_MONEY")
            }),
            lockbox_deposits: coinbase
                .map(|c| {
                    c.lockbox_deposits()
                        .iter()
                        .map(|d| LockboxDeposit {
                            lockbox_id: d.lockbox_id.id(),
                            value: i64::try_from(d.value.into_u64())
                                .expect("a deposit is at most MAX_MONEY"),
                        })
                        .collect()
                })
                .unwrap_or_default(),
        })
    }

    /// Returns the fields that the verbose transaction RPCs show beyond the shape.
    pub(crate) fn rpc_fields(&self) -> Result<V7RpcFields, String> {
        guard_result("v7::Tx::rpc_fields", || self.rpc_fields_inner())
    }

    fn rpc_fields_inner(&self) -> Result<V7RpcFields, String> {
        let tx = self.inner();
        let pq = tx.pq_parts();
        let pq_input_scripts = pq
            .map(|pq| {
                pq.inputs()
                    .iter()
                    .map(|input| PqInputScript {
                        script: input.script_sig().0 .0.clone(),
                    })
                    .collect()
            })
            .unwrap_or_default();
        // Zakura names each parameter set (`PqOutput::from_output`).
        let pq_output_parameter_sets = pq
            .map(|pq| {
                pq.outputs()
                    .iter()
                    .map(|output| match output.parameters() {
                        ParameterSet::Bonsai => "bonsai".to_string(),
                    })
                    .collect()
            })
            .unwrap_or_default();
        let value_pool_deltas = tx
            .value_pool_deltas()
            .ok_or("Failed to read v7 transaction: not a v7 transaction")?
            .iter()
            .map(|d| ValuePoolDeltaEntry {
                bundle_type: d.bundle.bundle_type.id(),
                bundle_variant: d.bundle.variant.id(),
                value: d.value.get(),
            })
            .collect();

        let coinbase = tx.coinbase_bundle();
        let poll = coinbase.and_then(|c| c.miner_poll());
        Ok(V7RpcFields {
            pq_input_scripts,
            pq_output_parameter_sets,
            value_pool_deltas,
            coinbase_data: coinbase
                .map(|c| c.coinbase_data().to_vec())
                .unwrap_or_default(),
            has_miner_poll: poll.is_some(),
            poll_digest: poll.map_or([0; 16], |p| *p.poll_digest()),
            miner_signals: poll
                .map(|p| {
                    p.signals()
                        .iter()
                        .map(|s| MinerSignal {
                            signal_code: s.signal_code,
                            level_of_support: s.level_of_support,
                        })
                        .collect()
                })
                .unwrap_or_default(),
        })
    }

    /// Returns the legacy inputs and outputs, encoded as zcashd encodes `vin` and `vout`:
    /// a `compactSize` count and the inputs, then a `compactSize` count and the outputs.
    /// The PQ inputs and outputs are not among them.
    pub(crate) fn legacy_transparent(&self) -> Result<Vec<u8>, String> {
        guard_result("v7::Tx::legacy_transparent", || {
            let mut bytes = Vec::new();
            write_legacy_transparent(self.inner(), &mut bytes)
                .map_err(|e| format!("Failed to write v7 legacy transparent fields: {}", e))?;
            Ok::<_, String>(bytes)
        })
    }

    pub(crate) fn sapling_bundle(&self) -> Result<Box<SaplingBundle>, String> {
        guard_result("v7::Tx::sapling_bundle", || {
            Ok::<_, String>(Box::new(SaplingBundle(
                self.inner().sapling_bundle().cloned(),
            )))
        })
    }

    pub(crate) fn orchard_bundle(&self) -> Result<Box<OrchardBundle>, String> {
        guard_result("v7::Tx::orchard_bundle", || {
            Ok::<_, String>(Box::new(OrchardBundle(
                self.inner().orchard_bundle().cloned(),
            )))
        })
    }

    pub(crate) fn ironwood_bundle(&self) -> Result<Box<OrchardBundle>, String> {
        guard_result("v7::Tx::ironwood_bundle", || {
            Ok::<_, String>(Box::new(OrchardBundle(
                self.inner().ironwood_bundle().cloned(),
            )))
        })
    }

    /// Runs Common's local v7 rules and returns the `RuleCode` of the first rule that the
    /// transaction breaks, or `RuleCode::Valid`.
    ///
    /// The rules run on the `Authorized` transaction that `Transaction::read` returned, so
    /// they include Common #870's PQ input script size, which other authorization states
    /// skip. They need neither the block nor the spent coins.
    pub(crate) fn check_rules(&self) -> Result<u32, String> {
        guard_result("v7::Tx::check_rules", || {
            let code = match self.inner().check_v7_transaction_rules() {
                Ok(()) => RuleCode::Valid,
                Err(error) => rule_code(error),
            };
            Ok::<_, String>(code.repr)
        })
    }
}

/// Returns the code of the rule that `error` reports.
fn rule_code(error: TransactionRuleError) -> RuleCode {
    use TransactionRuleError as E;
    match error {
        E::CoinbaseFeeNegative => RuleCode::CoinbaseFeeNegative,
        E::FeePositive => RuleCode::FeePositive,
        E::CoinbaseDeltaMismatch => RuleCode::CoinbaseDeltaMismatch,
        E::UnassignedLockbox(_) => RuleCode::UnassignedLockbox,
        E::CoinbaseExpiryMismatch => RuleCode::CoinbaseExpiryMismatch,
        E::CoinbaseOrchardActions => RuleCode::CoinbaseOrchardActions,
        E::CoinbaseSaplingOutputs => RuleCode::CoinbaseSaplingOutputs,
        E::NoSpendsOrOutputs(_) => RuleCode::NoSpendsOrOutputs,
        E::OrchardBalanceNegative => RuleCode::OrchardBalanceNegative,
        E::SaplingBalanceNegative => RuleCode::SaplingBalanceNegative,
        E::NsmDeltaPositive => RuleCode::NsmDeltaPositive,
        E::TooManyInputs => RuleCode::TooManyInputs,
        E::PqInputScriptTooLarge(_) => RuleCode::PqInputScriptTooLarge,
        E::NullPrevout => RuleCode::NullPrevout,
        E::DuplicatePrevout => RuleCode::DuplicatePrevout,
        E::TransparentOutputTotalTooLarge => RuleCode::TransparentOutputTotalTooLarge,
        E::TransparentDeltaMismatch => RuleCode::TransparentDeltaMismatch,
        E::NoInputs => RuleCode::NoInputs,
        E::NoOutputs => RuleCode::NoOutputs,
        E::Unbalanced => RuleCode::Unbalanced,
        // A rule that a later Common adds. Moving the Common pin enforces it, as in
        // Zakura (`zakura-consensus/src/transaction/zip248.rs` `rule_error`).
        _ => RuleCode::Other,
    }
}

/// Writes the legacy inputs and outputs of `tx` in zcashd's `vin` and `vout` encoding.
fn write_legacy_transparent<W: Write>(tx: &Transaction, mut writer: W) -> io::Result<()> {
    let (vin, vout) = tx
        .transparent_bundle()
        .map_or((&[][..], &[][..]), |b| (&b.vin[..], &b.vout[..]));
    Vector::write(&mut writer, vin, |w, input| input.write(w))?;
    Vector::write(&mut writer, vout, |w, output| output.write(w))
}

/// Computes the signature digests of `tx` from its spent legacy outputs and spent PQ
/// outputs, each serialized as a vector of outputs.
pub(crate) fn v7_precompute(
    _tx: &Tx,
    _legacy_spent: &[u8],
    _pq_spent: &[u8],
) -> Result<Box<Precomputed>, String> {
    stub("v7::precompute")
}

/// Counts the signature operations of the PQ inputs of `tx`.
pub(crate) fn v7_pq_sigops(_tx: &Tx, _pq_spent: &[u8]) -> Result<u32, String> {
    stub("v7::pq_sigops")
}

impl Precomputed {
    /// Verifies the legacy input at `index` and returns a script error code, 0 when it
    /// verifies.
    pub(crate) fn verify_legacy_input(
        &self,
        _index: u32,
        _script_sig: &[u8],
        _script_pubkey: &[u8],
        _lock_time: u32,
        _is_final: bool,
    ) -> Result<u32, String> {
        stub("v7::Precomputed::verify_legacy_input")
    }

    /// Verifies the PQ input at `index` and returns a script error code, 0 when it
    /// verifies.
    pub(crate) fn verify_pq_input(&self, _index: u32) -> Result<u32, String> {
        stub("v7::Precomputed::verify_pq_input")
    }
}

impl SaplingBatchValidator {
    /// Checks a v7 Sapling bundle against the per-signature digests in `precomputed`, and
    /// queues its authorization for validation.
    #[allow(clippy::boxed_local)]
    pub(crate) fn check_bundle_digests(
        &mut self,
        _bundle: Box<SaplingBundle>,
        _precomputed: &Precomputed,
    ) -> Result<bool, String> {
        stub("sapling::BatchValidator::check_bundle_digests")
    }
}

impl OrchardBatchValidator {
    /// Adds a v7 Orchard or Ironwood bundle to this batch, with the per-signature digests
    /// in `precomputed`.
    #[allow(clippy::boxed_local)]
    pub(crate) fn add_bundle_digests(
        &mut self,
        _bundle: Box<OrchardBundle>,
        _precomputed: &Precomputed,
        _pool: OrchardValuePool,
    ) -> Result<(), String> {
        stub("orchard::BatchValidator::add_bundle_digests")
    }
}

#[cfg(test)]
mod tests {
    use transparent::{
        address::Script,
        bundle::{Authorized, Bundle, OutPoint, TxIn, TxOut},
    };
    use zcash_primitives::transaction::{v7::V7Fields, TransactionData};
    use zcash_protocol::{
        consensus::{BlockHeight, BranchId},
        value::{ZatBalance, Zatoshis},
    };

    use super::{parse_after_header, rule_code, stub, Precomputed, Tx, V7_HEADER};
    use crate::{
        bridge::ffi::RuleCode,
        ffi_guard::{ArmedPanicGuard, PANIC_PREFIX},
        test_harness_ffi::test_only_v7_builder,
    };

    /// A v7 transaction with one legacy input and one legacy output, and its encoding.
    fn legacy_v7() -> (Tx, Vec<u8>) {
        let script = |bytes: &[u8]| {
            let mut encoded = vec![bytes.len() as u8];
            encoded.extend_from_slice(bytes);
            Script::read(&encoded[..]).unwrap()
        };
        let mut fields = V7Fields::default();
        fields.value_deltas.transparent = ZatBalance::from_i64(1000).unwrap();
        fields.value_deltas.fee = ZatBalance::from_i64(-1000).unwrap();
        let data = TransactionData::from_parts_v7(
            BranchId::Nu8,
            7,
            BlockHeight::from_u32(100),
            Some(Bundle {
                vin: vec![TxIn::from_parts(
                    OutPoint::new([1; 32], 2),
                    script(&[0x51]),
                    0,
                )],
                vout: vec![TxOut::new(
                    Zatoshis::from_u64(4000).unwrap(),
                    script(&[0x51]),
                )],
                authorization: Authorized,
            }),
            None,
            None,
            None,
            fields,
        )
        .unwrap();
        let tx = data.freeze().unwrap();
        let mut bytes = vec![];
        tx.write(&mut bytes).unwrap();
        let parsed = parse_after_header(V7_HEADER, &bytes[8..]).unwrap();
        (parsed, bytes)
    }

    #[test]
    fn parse_and_write_round_trip() {
        let (tx, bytes) = legacy_v7();
        let mut written = bytes[..8].to_vec();
        tx.write_after_header(&mut written).unwrap();
        assert_eq!(written, bytes);

        let shape = tx.shape().unwrap();
        assert_eq!(shape.consensus_branch_id, u32::from(BranchId::Nu8));
        assert_eq!(shape.lock_time, 7);
        assert_eq!(shape.expiry_height, 100);
        assert!(!shape.is_coinbase);
        assert_eq!(shape.transparent_delta, 1000);
        assert_eq!(shape.fee_delta, -1000);
        assert_eq!(shape.sapling_delta, 0);

        // One input and one output, each behind a compactSize count of 1.
        let legacy = tx.legacy_transparent().unwrap();
        assert_eq!(legacy[0], 1);
        assert_eq!(&legacy[1..33], &[1; 32]);
    }

    #[test]
    fn parse_rejects_other_headers_and_trailing_garbage_is_left_unread() {
        let (_, bytes) = legacy_v7();
        assert!(parse_after_header(0x8000_0006, &bytes[8..]).is_err());
        // A truncated transaction does not parse.
        assert!(parse_after_header(V7_HEADER, &bytes[8..bytes.len() - 1]).is_err());
        // The parser reads exactly the transaction, so bytes after it stay in the stream
        // for the caller.
        let mut extended = bytes[8..].to_vec();
        extended.push(0xff);
        let mut reader = &extended[..];
        parse_after_header(V7_HEADER, &mut reader).unwrap();
        assert_eq!(reader, &[0xff]);
    }

    #[test]
    fn check_rules_accepts_a_valid_transaction() {
        let (tx, _) = legacy_v7();
        assert_eq!(tx.check_rules().unwrap(), RuleCode::Valid.repr);
    }

    /// Each rule of `check_v7_transaction_rules` maps to its own code, so C++ can give
    /// each its own reject reason.
    #[test]
    fn every_rule_has_its_own_code() {
        use std::collections::BTreeSet;
        use zcash_primitives::transaction::v7::{BundleType, LockboxId, TransactionRuleError as E};

        let errors = [
            E::CoinbaseFeeNegative,
            E::FeePositive,
            E::CoinbaseDeltaMismatch,
            E::UnassignedLockbox(LockboxId::new(7).unwrap()),
            E::CoinbaseExpiryMismatch,
            E::CoinbaseOrchardActions,
            E::CoinbaseSaplingOutputs,
            E::NoSpendsOrOutputs(BundleType::ORCHARD),
            E::OrchardBalanceNegative,
            E::SaplingBalanceNegative,
            E::NsmDeltaPositive,
            E::TooManyInputs,
            E::PqInputScriptTooLarge(0),
            E::NullPrevout,
            E::DuplicatePrevout,
            E::TransparentOutputTotalTooLarge,
            E::TransparentDeltaMismatch,
            E::NoInputs,
            E::NoOutputs,
            E::Unbalanced,
        ];
        let codes: BTreeSet<u32> = errors.iter().map(|e| rule_code(*e).repr).collect();
        assert_eq!(codes.len(), errors.len());
        assert!(!codes.contains(&RuleCode::Valid.repr));
        assert!(!codes.contains(&RuleCode::Other.repr));
        // Both payloads of a variant share its code.
        assert_eq!(
            rule_code(E::NoSpendsOrOutputs(BundleType::IRONWOOD)).repr,
            RuleCode::NoSpendsOrOutputs.repr
        );
    }

    /// nu8-382 (Common #870): the rules check the PQ input script size of a parsed
    /// transaction, whose authorization is `Authorized`, without the spent coins.
    #[test]
    fn check_rules_limits_the_pq_input_script_size() {
        const MAX_INPUT_SCRIPT_BYTES: usize = 174_080;
        let code = |script_len: usize| {
            let mut builder = test_only_v7_builder();
            builder.add_legacy_input([1; 32], 0, &[0x51], 0xffff_ffff, 2000);
            builder.add_pq_input([2; 32], 0, &vec![0x51; script_len], 0xffff_ffff, 1000);
            builder.add_legacy_output(3000, &[0x51]);
            let bytes = builder.build().unwrap();
            parse_after_header(V7_HEADER, &bytes[8..])
                .unwrap()
                .check_rules()
                .unwrap()
        };
        assert_eq!(code(MAX_INPUT_SCRIPT_BYTES), RuleCode::Valid.repr);
        assert_eq!(
            code(MAX_INPUT_SCRIPT_BYTES + 1),
            RuleCode::PqInputScriptTooLarge.repr
        );
    }

    #[test]
    fn rpc_fields_reports_miner_poll() {
        let digest = [
            0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef, 0xfe, 0xdc, 0xba, 0x98, 0x76, 0x54,
            0x32, 0x10,
        ];
        let mut builder = test_only_v7_builder();
        builder.set_coinbase(106, 1000, &[], &[], 0, &[0xaa, 0xbb]);
        builder.set_miner_poll(digest, &[1, 7], &[2, 9]);
        builder.add_legacy_output(1000, &[0x51]);
        let bytes = builder.build().unwrap();
        let tx = parse_after_header(V7_HEADER, &bytes[8..]).unwrap();
        let fields = tx.rpc_fields().unwrap();
        assert_eq!(fields.coinbase_data, vec![0xaa, 0xbb]);
        assert!(fields.has_miner_poll);
        assert_eq!(fields.poll_digest, digest);
        assert_eq!(fields.miner_signals.len(), 2);
        assert_eq!(fields.miner_signals[0].signal_code, 1);
        assert_eq!(fields.miner_signals[0].level_of_support, 2);
        assert_eq!(fields.miner_signals[1].signal_code, 7);
        assert_eq!(fields.miner_signals[1].level_of_support, 9);
    }

    #[test]
    fn stubs_return_errors() {
        let (tx, _) = legacy_v7();
        assert!(super::v7_precompute(&tx, &[], &[]).is_err());
        assert!(Precomputed(()).verify_pq_input(0).is_err());
    }

    #[test]
    fn stubs_run_under_the_guard() {
        let _armed = ArmedPanicGuard::arm("v7::test_stub");
        let err = stub::<()>("v7::test_stub").unwrap_err();
        assert!(err.starts_with(PANIC_PREFIX));
    }

    #[test]
    fn recursive_dynamic_usage_tracks_pq_payload() {
        use transparent::pq::ParameterSet;
        use zcash_primitives::transaction::v7::{PqParts, PqTxIn, PqTxOut};

        let make_pq = |sig_len: usize| {
            let mut fields = V7Fields::default();
            fields.value_deltas.transparent = ZatBalance::from_i64(1000).unwrap();
            fields.value_deltas.fee = ZatBalance::from_i64(-1000).unwrap();
            let mut encoded_script = Vec::new();
            zcash_encoding::Vector::write(&mut encoded_script, &vec![0x51u8; sig_len], |w, b| {
                std::io::Write::write_all(w, &[*b])
            })
            .unwrap();
            let pq_script = Script::read(&encoded_script[..]).unwrap();
            let data = TransactionData::from_parts_v7_with_pq(
                BranchId::Nu8,
                0,
                BlockHeight::from_u32(100),
                None,
                None,
                None,
                None,
                fields,
                Some(PqParts::from_parts(
                    vec![PqTxIn::from_parts(OutPoint::new([2; 32], 0), pq_script, 0)],
                    vec![PqTxOut::new(
                        Zatoshis::from_u64(5000).unwrap(),
                        ParameterSet::from_scheme(1).unwrap(),
                        [3; 32],
                    )],
                )),
            )
            .unwrap();
            let tx = data.freeze().unwrap();
            let mut bytes = Vec::new();
            tx.write(&mut bytes).unwrap();
            let parsed = parse_after_header(V7_HEADER, &bytes[8..]).unwrap();
            (parsed, bytes.len())
        };

        let (small, small_wire) = make_pq(32);
        let (large, large_wire) = make_pq(16_384);
        assert!(small.recursive_dynamic_usage() >= small_wire);
        assert!(large.recursive_dynamic_usage() >= large_wire);
        assert!(large.recursive_dynamic_usage() - small.recursive_dynamic_usage() >= 16_384 - 32);
    }
}
