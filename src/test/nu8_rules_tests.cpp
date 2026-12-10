// Copyright (c) 2026 The Zcash developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://www.opensource.org/licenses/mit-license.php .

#include "test/nu8_chain_setup.h"

#include "zcash/address/sapling.hpp"

// The miner and ZIP 219: from NU8, a coinbase transaction has no Sapling outputs.

#ifdef ENABLE_MINING

namespace {

/** A regtest chain whose first block activates NU8. */
struct Nu8FromHeightOneSetup : public Nu8ChainSetup {
    Nu8FromHeightOneSetup() : Nu8ChainSetup(1) {}
};

} // namespace

BOOST_FIXTURE_TEST_SUITE(nu8_rules_tests, Nu8FromHeightOneSetup)

// ZIP 219: from NU8, the miner refuses a Sapling miner address with a clear error. A
// coinbase with a Sapling output would fail bad-cb-has-output-description.
BOOST_AUTO_TEST_CASE(miner_refuses_a_sapling_address_from_nu8)
{
    const MinerAddress sapling = libzcash::SaplingSpendingKey::random().default_address();
    BOOST_CHECK_EXCEPTION(
        BlockAssembler(Params()).CreateNewBlock(sapling),
        std::runtime_error,
        [](const std::runtime_error& e) {
            return std::string(e.what()).find("invalid from NU8") != std::string::npos;
        });

    // A transparent miner address still mines.
    MineBlock();
    BOOST_CHECK_EQUAL(chainActive.Height(), 1);
}

BOOST_AUTO_TEST_SUITE_END()

#endif // ENABLE_MINING
