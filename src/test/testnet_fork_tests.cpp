// Copyright (c) 2026 The Zcash developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://www.opensource.org/licenses/mit-license.php .

#include "chainparams.h"
#include "consensus/upgrades.h"
#include "test/test_bitcoin.h"
#include "util/system.h"

#include <rust/bridge.h>

#include <boost/test/unit_test.hpp>

// -testnetmagic, Testnet -nuparams and -allowunshieldedcoinbase configure a private fork
// of Testnet, as Zakura's configured Testnet does (zakura-chain
// parameters/network/testnet.rs). The nu8pow2 network is one such fork.

namespace {

const std::string NU8_BRANCH_ID = "42e13092";
constexpr int NU8_HEIGHT = 4720144;

/** Selects Testnet with the given arguments, and restores the defaults afterwards. */
class TestnetForkSetup : public BasicTestingSetup
{
public:
    TestnetForkSetup() : BasicTestingSetup(CBaseChainParams::TESTNET) {}

    ~TestnetForkSetup()
    {
        mapArgs.clear();
        mapMultiArgs.clear();
        BOOST_CHECK(!ConfigureTestnetFromArgs().has_value());
    }

    std::optional<std::string> Configure(std::vector<std::string> args)
    {
        std::vector<const char*> argv{"zcashd", "-testnet"};
        for (const auto& arg : args) {
            argv.push_back(arg.c_str());
        }
        ParseParameters(argv.size(), argv.data());
        return ConfigureTestnetFromArgs();
    }
};

void CheckError(const std::optional<std::string>& error, const std::string& expected)
{
    BOOST_REQUIRE_MESSAGE(error.has_value(), "expected error: " + expected);
    BOOST_CHECK_MESSAGE(error->find(expected) != std::string::npos, *error);
}

} // namespace

BOOST_FIXTURE_TEST_SUITE(testnet_fork_tests, TestnetForkSetup)

BOOST_AUTO_TEST_CASE(options_refused_without_testnetmagic)
{
    CheckError(Configure({"-nuparams=" + NU8_BRANCH_ID + ":4720144"}), "-nuparams on Testnet requires -testnetmagic");
    CheckError(Configure({"-allowunshieldedcoinbase"}), "-allowunshieldedcoinbase requires -testnetmagic");
    CheckError(Configure({"-allowunshieldedcoinbase=0"}), "-allowunshieldedcoinbase requires -testnetmagic");

    // The public Testnet keeps its rules.
    BOOST_CHECK(!Configure({}).has_value());
    const auto& params = Params();
    const unsigned char publicMagic[4] = {0xfa, 0x1a, 0xf9, 0xbf};
    BOOST_CHECK(memcmp(params.MessageStart(), publicMagic, 4) == 0);
    BOOST_CHECK(params.GetConsensus().fCoinbaseMustBeShielded);
    BOOST_CHECK_EQUAL(params.GetConsensus().GetActivationHeight(Consensus::UPGRADE_NU8).value(), 4726000);
}

BOOST_AUTO_TEST_CASE(testnetmagic_applied)
{
    BOOST_REQUIRE(!Configure({"-testnetmagic=6e500003"}).has_value());
    const auto& params = Params();
    BOOST_CHECK_EQUAL(params.NetworkIDString(), "test");
    // Zakura's network_magic = [110, 80, 0, 3] for Nu8PowTestnet3.
    const unsigned char forkMagic[4] = {110, 80, 0, 3};
    BOOST_CHECK(memcmp(params.MessageStart(), forkMagic, 4) == 0);
    BOOST_CHECK_EQUAL(params.GetDefaultPort(), 18233);
    BOOST_CHECK_EQUAL(BaseParams().DataDir(), "testnet3");
    // The magic alone changes no consensus rule.
    BOOST_CHECK(params.GetConsensus().fCoinbaseMustBeShielded);
    BOOST_CHECK_EQUAL(params.GetConsensus().GetActivationHeight(Consensus::UPGRADE_NU8).value(), 4726000);

    // Zakura reserves the Mainnet and Regtest magics, and the magic must be 4 bytes.
    CheckError(Configure({"-testnetmagic=24e92764"}), "may not be the main network magic");
    CheckError(Configure({"-testnetmagic=aae83f5f"}), "may not be the regtest network magic");
    // zcashd also reserves the public Testnet magic, so the guard cannot be bypassed.
    CheckError(Configure({"-testnetmagic=fa1af9bf", "-allowunshieldedcoinbase"}), "may not be the test network magic");
    CheckError(Configure({"-testnetmagic=6e5000"}), "must be 8 hex digits");
    CheckError(Configure({"-testnetmagic=6e50000z"}), "must be 8 hex digits");
}

BOOST_AUTO_TEST_CASE(nu8_at_custom_testnet_height)
{
    BOOST_REQUIRE(!Configure({"-testnetmagic=6e500003", "-nuparams=" + NU8_BRANCH_ID + ":4720144"}).has_value());
    const auto& params = Params();
    const auto& consensus = params.GetConsensus();

    BOOST_CHECK_EQUAL(consensus.GetActivationHeight(Consensus::UPGRADE_NU8).value(), NU8_HEIGHT);
    BOOST_CHECK(!consensus.NetworkUpgradeActive(NU8_HEIGHT - 1, Consensus::UPGRADE_NU8));
    BOOST_CHECK(consensus.NetworkUpgradeActive(NU8_HEIGHT, Consensus::UPGRADE_NU8));
    BOOST_CHECK_EQUAL(CurrentEpochBranchId(NU8_HEIGHT - 1, consensus), NetworkUpgradeInfo[Consensus::UPGRADE_NU7].nBranchId);
    BOOST_CHECK_EQUAL(CurrentEpochBranchId(NU8_HEIGHT, consensus), 0x42e13092);

    // The other upgrades keep the public Testnet heights (Zakura's inherit_activation_heights).
    const auto publicTestnetParams = CreateChainParamsWithNU7ForTesting(CBaseChainParams::TESTNET, 4465026);
    const CChainParams& publicTestnet = *publicTestnetParams;
    for (int i = Consensus::UPGRADE_OVERWINTER; i < Consensus::UPGRADE_NU8; i++) {
        BOOST_CHECK_EQUAL(
            consensus.vUpgrades[i].nActivationHeight,
            publicTestnet.GetConsensus().vUpgrades[i].nActivationHeight);
        BOOST_CHECK(consensus.vUpgrades[i].hashActivationBlock == publicTestnet.GetConsensus().vUpgrades[i].hashActivationBlock);
    }

    // The Rust side derives the same branch ids from the configured heights.
    auto rustNetwork = params.RustNetwork();
    for (int height : {NU8_HEIGHT - 1, NU8_HEIGHT}) {
        BOOST_CHECK_EQUAL(consensus::branch_id(*rustNetwork, height), CurrentEpochBranchId(height, consensus));
    }
}

BOOST_AUTO_TEST_CASE(testnet_nuparams_checks)
{
    const std::string magic = "-testnetmagic=6e500003";
    // The Regtest checks.
    CheckError(Configure({magic, "-nuparams=42e13092"}), "malformed");
    CheckError(Configure({magic, "-nuparams=42e13092:x"}), "Invalid nActivationHeight");
    CheckError(Configure({magic, "-nuparams=deadbeef:4720144"}), "Invalid network upgrade");
    // Zakura's checks: a positive height, upgrades in order, and no shared heights.
    CheckError(Configure({magic, "-nuparams=42e13092:0"}), "must be positive");
    CheckError(Configure({magic, "-nuparams=42e13092:-1"}), "must be positive");
    CheckError(Configure({magic, "-nuparams=42e13092:4465026"}), "must activate after");
    CheckError(Configure({magic, "-nuparams=42e13092:4000000"}), "must activate after");
    CheckError(Configure({magic, "-nuparams=" + HexInt(NetworkUpgradeInfo[Consensus::UPGRADE_ZFUTURE].nBranchId) + ":5000000"}),
        "cannot be scheduled on Testnet");

    // Moving NU6 past the end of a fixed funding stream is an error, not an abort.
    CheckError(Configure({magic, "-nuparams=" + HexInt(NetworkUpgradeInfo[Consensus::UPGRADE_NU6].nBranchId) + ":3400000"}),
        "unsupported upgrade schedule");

    // Moving NU7 with NU8 is allowed.
    BOOST_REQUIRE(!Configure({magic, "-nuparams=" + HexInt(NetworkUpgradeInfo[Consensus::UPGRADE_NU7].nBranchId) + ":4500001",
        "-nuparams=42e13092:4500002"}).has_value());
    BOOST_CHECK_EQUAL(Params().GetConsensus().GetActivationHeight(Consensus::UPGRADE_NU7).value(), 4500001);
    BOOST_CHECK_EQUAL(Params().GetConsensus().GetActivationHeight(Consensus::UPGRADE_NU8).value(), 4500002);
}

BOOST_AUTO_TEST_CASE(coinbase_shielding_off)
{
    BOOST_REQUIRE(!Configure({"-testnetmagic=6e500003", "-allowunshieldedcoinbase"}).has_value());
    BOOST_CHECK(!Params().GetConsensus().fCoinbaseMustBeShielded);

    BOOST_REQUIRE(!Configure({"-testnetmagic=6e500003", "-allowunshieldedcoinbase=0"}).has_value());
    BOOST_CHECK(Params().GetConsensus().fCoinbaseMustBeShielded);
}

BOOST_AUTO_TEST_SUITE_END()
