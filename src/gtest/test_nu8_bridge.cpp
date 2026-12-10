#include <gtest/gtest.h>

#include "consensus/upgrades.h"
#include "consensus/validation.h"
#include "primitives/transaction.h"
#include "rust/history.h"
#include "streams.h"
#include "streams_rust.h"
#include "util/test.h"
#include "version.h"
#include "zcash/History.hpp"

#include <rust/bridge.h>
#include <rust/ffi_guard.h>

#include <array>
#include <functional>
#include <string>
#include <vector>

// case-181, decision D-16: every consensus and mempool entry point of the Rust bridge
// returns an error for a panic, instead of aborting the node.

namespace {

constexpr uint32_t NU8_BRANCH_ID = 0x42e13092;

/** Arms a panic at a Rust entry point for the lifetime of the object. */
class ArmedPanic
{
public:
    explicit ArmedPanic(const char* entry) { ffi_guard::test_only_arm_panic(entry); }
    ~ArmedPanic() { ffi_guard::test_only_disarm_panic(); }
};

/** Runs `call` with a panic armed at `entry`, and expects a Rust panic error. */
void ExpectPanicError(const char* entry, const std::function<void()>& call)
{
    ArmedPanic armed(entry);
    try {
        call();
        ADD_FAILURE() << entry << " returned without an error";
    } catch (const std::exception& e) {
        // Deserialization rethrows a bundle parse error as std::ios_base::failure, with
        // the Rust message inside.
        const std::string what = e.what();
        EXPECT_NE(what.find(std::string(RUST_PANIC_PREFIX) + entry), std::string::npos) << what;
    }
}

/** An empty v5 transaction that commits to the NU8 branch. */
CMutableTransaction EmptyV5()
{
    CMutableTransaction mtx;
    mtx.fOverwintered = true;
    mtx.nVersion = ZIP225_TX_VERSION;
    mtx.nVersionGroupId = ZIP225_VERSION_GROUP_ID;
    mtx.nConsensusBranchId = NU8_BRANCH_ID;
    return mtx;
}

/** An empty v4 transaction. */
CMutableTransaction EmptyV4()
{
    CMutableTransaction mtx;
    mtx.fOverwintered = true;
    mtx.nVersion = SAPLING_TX_VERSION;
    mtx.nVersionGroupId = SAPLING_VERSION_GROUP_ID;
    return mtx;
}

/** Deserializes `mtx` from its serialization. */
void Reparse(const CMutableTransaction& mtx)
{
    CDataStream ss(SER_NETWORK, PROTOCOL_VERSION);
    ss << mtx;
    CTransaction tx;
    ss >> tx;
}

} // namespace

TEST(NU8Bridge, PanicBecomesAStateError) {
    // The guard itself.
    try {
        ffi_guard::test_only_panic_in_guard();
        ADD_FAILURE() << "test_only_panic_in_guard returned";
    } catch (const rust::Error& e) {
        EXPECT_TRUE(IsRustPanic(e)) << e.what();
    }

    // History tree (`history.rs` dispatch).
    const HistoryNode node{};
    ExpectPanicError("mmr::hash_node", [&] { mmr::hash_node(NU8_BRANCH_ID, node); });
    ExpectPanicError("mmr::append", [&] {
        std::array<HistoryNode, 32> buf = {};
        mmr::append(NU8_BRANCH_ID, 1, {}, {}, node, {buf.data(), buf.size()});
    });
    ExpectPanicError("mmr::remove", [&] { mmr::remove(NU8_BRANCH_ID, 1, {}, {}, 0); });

    // Transaction digests, from every CTransaction construction.
    ExpectPanicError("zcash_transaction_digests", [&] { CTransaction tx(EmptyV5()); });

    // Sapling and Orchard bundle parsing, reached from transaction deserialization.
    const CMutableTransaction v5 = EmptyV5();
    const CMutableTransaction v4 = EmptyV4();
    ExpectPanicError("sapling::parse_v5_bundle", [&] { Reparse(v5); });
    ExpectPanicError("orchard_bundle::parse", [&] { Reparse(v5); });
    ExpectPanicError("sapling::parse_v4_components", [&] { Reparse(v4); });
    ExpectPanicError("sapling::parse_v4_spend", [&] { sapling::parse_v4_spend({}); });
    ExpectPanicError("sapling::parse_v4_output", [&] { sapling::parse_v4_output({}); });

    // The batch validators.
    ExpectPanicError("sapling::BatchValidator::check_bundle", [&] {
        sapling::init_batch_validator(false)->check_bundle(sapling::none_bundle(), {});
    });
    ExpectPanicError("sapling::BatchValidator::validate", [&] {
        sapling::init_batch_validator(false)->validate();
    });
    ExpectPanicError("orchard::BatchValidator::add_bundle", [&] {
        orchard::init_batch_validator(false, orchard::OrchardCircuitVersion::PostNu6_3)
            ->add_bundle(orchard_bundle::none(), {});
    });
    ExpectPanicError("orchard::BatchValidator::validate", [&] {
        orchard::init_batch_validator(false, orchard::OrchardCircuitVersion::PostNu6_3)->validate();
    });

    // v7::parse returns a plain error, and a panic error under the guard.
    // NU8Codec.V7EntriesRunUnderTheGuard covers the entries that take a v7::Tx, and the
    // Rust test v7_ffi::tests::stubs_run_under_the_guard covers the remaining stubs.
    auto parseV7 = [&] {
        RustDataStream empty(SER_NETWORK, PROTOCOL_VERSION);
        auto stream = ToRustStream(empty);
        v7::parse(0x80000007, *stream);
    };
    try {
        parseV7();
        ADD_FAILURE() << "v7::parse returned";
    } catch (const rust::Error& e) {
        EXPECT_FALSE(IsRustPanic(e)) << e.what();
    }
    ExpectPanicError("v7::parse", parseV7);

    // A caught panic becomes CValidationState::Error: nothing is marked invalid, and no
    // DoS score is added. Any other Rust error propagates.
    CValidationState state;
    EXPECT_FALSE(MapRustPanicToError("NU8Bridge", state, [] {
        ffi_guard::test_only_panic_in_guard();
        return true;
    }));
    EXPECT_TRUE(state.IsError());
    int dos = 0;
    EXPECT_FALSE(state.IsInvalid(dos));
    EXPECT_EQ(dos, 0);
    EXPECT_NE(state.GetRejectReason().find("Rust panic in test_only_panic_in_guard"), std::string::npos);

    CValidationState digestState;
    EXPECT_FALSE(MapRustPanicToError("NU8Bridge", digestState, [] {
        ArmedPanic armed("zcash_transaction_digests");
        CTransaction tx(EmptyV5());
        return true;
    }));
    EXPECT_TRUE(digestState.IsError());

    CValidationState otherState;
    EXPECT_THROW(MapRustPanicToError("NU8Bridge", otherState, [&] {
        parseV7();
        return true;
    }), rust::Error);
    EXPECT_FALSE(otherState.IsError());
}

// Lane rpc-1 (nu8-336, nu8-338): the entry points that the RPCs call run under the guard
// (D-16), and the PQ lookup strings round-trip through Common's `pq_lookup`.
TEST(NU8Bridge, RpcEntriesRunUnderTheGuard)
{
    auto builder = v7_test::new_builder();
    builder->set_header(NU8_BRANCH_ID, 0);
    const std::vector<uint8_t> opTrue{0x51};
    std::array<uint8_t, 32> prevout;
    prevout.fill(1);
    builder->add_legacy_input(prevout, 0, {opTrue.data(), opTrue.size()}, 0xffffffff, 1000);
    builder->add_pq_output(1000, v7_test::pq_commitment(0));
    const auto bytes = builder->build();
    CDataStream ss(
        reinterpret_cast<const char*>(bytes.data()),
        reinterpret_cast<const char*>(bytes.data() + bytes.size()),
        SER_NETWORK, PROTOCOL_VERSION);
    CTransaction tx;
    ss >> tx;
    ASSERT_TRUE(tx.IsV7());
    const auto fields = tx.GetV7().GetTx().rpc_fields();
    ASSERT_EQ(fields.pq_output_parameter_sets.size(), 1u);
    EXPECT_EQ(std::string(fields.pq_output_parameter_sets[0]), "bonsai");
    EXPECT_TRUE(fields.pq_input_scripts.empty());
    EXPECT_FALSE(fields.has_miner_poll);
    ExpectPanicError("v7::Tx::rpc_fields", [&] { tx.GetV7().GetTx().rpc_fields(); });

    std::array<uint8_t, 34> key{};
    key[1] = 1; // Bonsai
    const std::string encoded(insight::encode_pq_lookup("regtest", key));
    const auto parsed = insight::parse_pq_lookup("regtest", encoded);
    EXPECT_TRUE(parsed.is_pq_address);
    EXPECT_TRUE(parsed.has_lock);
    EXPECT_EQ(parsed.key, key);
    // A transparent address is not a PQ address, and the caller parses it as one.
    EXPECT_FALSE(insight::parse_pq_lookup("regtest", "tmYXBYJj1K7vhejSec5osXK2QsGa5MTisUQ").is_pq_address);
    // An undefined scheme names no coins.
    key[1] = 7;
    const auto unknown = insight::parse_pq_lookup("regtest", std::string(insight::encode_pq_lookup("regtest", key)));
    EXPECT_TRUE(unknown.is_pq_address);
    EXPECT_FALSE(unknown.has_lock);
    // Another network's PQ address is an error, not a transparent address.
    EXPECT_THROW(insight::parse_pq_lookup("main", encoded), rust::Error);

    ExpectPanicError("insight::parse_pq_lookup", [&] { insight::parse_pq_lookup("regtest", encoded); });
    ExpectPanicError("insight::encode_pq_lookup", [&] { insight::encode_pq_lookup("regtest", key); });
}
