//! The bridge surface for v7 transactions (ZIP 248 v7, NU8).
//!
//! `bridge.rs` declares these functions in the cxx namespace `v7`, beside the Sapling and
//! Orchard types they share: cxx cannot use one Rust type across two bridges
//! (dtolnay/cxx#496). Every function is a stub that returns an error until the lane that
//! owns it fills it in (`impl-plan.md` "Bridge surface owners"):
//!
//! - `codec-1`: `parse`, `Tx::write`, `Tx::box_clone`, `Tx::shape`, and the bundle
//!   accessors.
//! - `rules-1`: `Tx::check_rules`.
//! - `digests-1`: `precompute` and the per-signature shielded checks.
//! - `scripts-1`: `Precomputed::verify_legacy_input`, `Precomputed::verify_pq_input`, and
//!   `pq_sigops`.
//!
//! Common #871 signs every PQ spend under the fixed context `ZcashT`, so `precompute` and
//! `verify_pq_input` take no network.
//!
//! Every function runs under the bridge panic guard (decision D-16). A lane that fills one
//! in keeps the guard.

use crate::{
    bridge::ffi::{V7Shape, ValuePool as OrchardValuePool},
    ffi_guard::guard_result,
    orchard_bundle::Bundle as OrchardBundle,
    orchard_ffi::BatchValidator as OrchardBatchValidator,
    sapling::{BatchValidator as SaplingBatchValidator, Bundle as SaplingBundle},
    streams::CppStream,
};

/// A v7 transaction that Common parsed.
pub(crate) struct Tx(());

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
pub(crate) fn v7_parse(_header: u32, _stream: &mut CppStream<'_>) -> Result<Box<Tx>, String> {
    stub("v7::parse")
}

impl Tx {
    pub(crate) fn write(&self, _stream: &mut CppStream<'_>) -> Result<(), String> {
        stub("v7::Tx::write")
    }

    pub(crate) fn box_clone(&self) -> Result<Box<Tx>, String> {
        stub("v7::Tx::box_clone")
    }

    pub(crate) fn shape(&self) -> Result<V7Shape, String> {
        stub("v7::Tx::shape")
    }

    pub(crate) fn sapling_bundle(&self) -> Result<Box<SaplingBundle>, String> {
        stub("v7::Tx::sapling_bundle")
    }

    pub(crate) fn orchard_bundle(&self) -> Result<Box<OrchardBundle>, String> {
        stub("v7::Tx::orchard_bundle")
    }

    pub(crate) fn ironwood_bundle(&self) -> Result<Box<OrchardBundle>, String> {
        stub("v7::Tx::ironwood_bundle")
    }

    /// Runs Common's local v7 rules and returns a rule code, 0 when every rule holds.
    pub(crate) fn check_rules(&self) -> Result<u32, String> {
        stub("v7::Tx::check_rules")
    }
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
    use super::{stub, Precomputed, Tx};
    use crate::ffi_guard::{test_only_arm_panic, test_only_disarm_panic, PANIC_PREFIX};

    #[test]
    fn stubs_return_errors() {
        let tx = Tx(());
        assert!(tx
            .check_rules()
            .unwrap_err()
            .contains("v7::Tx::check_rules"));
        assert!(tx.shape().is_err());
        assert!(super::v7_precompute(&tx, &[], &[]).is_err());
        assert!(Precomputed(()).verify_pq_input(0).is_err());
    }

    #[test]
    fn stubs_run_under_the_guard() {
        test_only_arm_panic("v7::test_stub");
        let err = stub::<()>("v7::test_stub").unwrap_err();
        test_only_disarm_panic();
        assert!(err.starts_with(PANIC_PREFIX));
    }
}
