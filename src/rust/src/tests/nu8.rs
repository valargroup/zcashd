use std::convert::TryFrom;

use zcash_protocol::consensus::{BlockHeight, BranchId, NetworkUpgrade, Parameters};

use crate::params::network;

/// The ZIP 280 NU8 consensus branch id must be known to the Rust side, because every
/// v5, v6, and v7 transaction and every history node carries it once NU8 activates.
#[test]
fn nu8_branch_id_round_trips() {
    assert_eq!(BranchId::try_from(0x42e1_3092u32), Ok(BranchId::Nu8));
    assert_eq!(u32::from(BranchId::Nu8), 0x42e1_3092);

    // NU8 follows NU7, and the network parameters select it from its height on.
    let params = network("regtest", 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 10).unwrap();
    assert_eq!(
        params.activation_height(NetworkUpgrade::Nu8),
        Some(BlockHeight::from(10))
    );
    assert_eq!(
        BranchId::for_height(params.as_ref(), 9.into()),
        BranchId::Nu7
    );
    assert_eq!(
        BranchId::for_height(params.as_ref(), 10.into()),
        BranchId::Nu8
    );
}
