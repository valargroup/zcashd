// Copyright (c) 2026 The Zcash developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://www.opensource.org/licenses/mit-license.php .

#ifndef ZCASH_TEST_NU8_CHAIN_SETUP_H
#define ZCASH_TEST_NU8_CHAIN_SETUP_H

#include "arith_uint256.h"
#include "chainparams.h"
#include "consensus/upgrades.h"
#include "consensus/validation.h"
#include "crypto/equihash.h"
#include "keystore.h"
#include "main.h"
#include "miner.h"
#include "pow.h"
#include "script/sign.h"
#include "test/test_bitcoin.h"

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <boost/test/unit_test.hpp>

#ifdef ENABLE_MINING

/**
 * A regtest chain with every upgrade through NU7 at height 1 and NU8 at `nu8Height`,
 * mined with BlockAssembler. zcashd-compat has no mining RPCs, so each NU8 Boost suite
 * (`src/test/nu8_<topic>_tests.cpp`) mines its own chain with this fixture.
 */
struct Nu8ChainSetup : public TestingSetup {
    /** The default NU8 height: the coinbase of height 1 is mature from height 101. */
    static constexpr int DEFAULT_NU8_HEIGHT = 105;

    const int nu8Height;
    std::vector<int> originalHeights;
    CBasicKeyStore keystore;
    CScript coinbaseScript;
    /** The coinbase transaction of the block at each height, starting at height 1. */
    std::vector<CTransaction> coinbaseTxns;

    explicit Nu8ChainSetup(int nu8HeightIn = DEFAULT_NU8_HEIGHT) :
        TestingSetup(CBaseChainParams::REGTEST), nu8Height(nu8HeightIn)
    {
        for (int idx = Consensus::BASE_SPROUT; idx < Consensus::MAX_NETWORK_UPGRADES; idx++) {
            originalHeights.push_back(Params().GetConsensus().vUpgrades[idx].nActivationHeight);
        }
        for (int idx = Consensus::UPGRADE_OVERWINTER; idx <= Consensus::UPGRADE_NU7; idx++) {
            UpdateNetworkUpgradeParameters(Consensus::UpgradeIndex(idx), 1);
        }
        UpdateNetworkUpgradeParameters(Consensus::UPGRADE_NU8, nu8Height);

        const CKey coinbaseKey = CKey::TestOnlyRandomKey(true);
        keystore.AddKey(coinbaseKey);
        coinbaseScript = CScript() << ToByteVector(coinbaseKey.GetPubKey()) << OP_CHECKSIG;
    }

    ~Nu8ChainSetup() {
        for (int idx = Consensus::BASE_SPROUT + 1; idx < Consensus::MAX_NETWORK_UPGRADES; idx++) {
            UpdateNetworkUpgradeParameters(Consensus::UpgradeIndex(idx), originalHeights[idx]);
        }
    }

    /** A template for the next block, with the mempool's transactions, paying coinbaseScript. */
    std::unique_ptr<CBlockTemplate> Template() {
        boost::shared_ptr<CReserveScript> script(new CReserveScript());
        script->reserveScript = coinbaseScript;
        return std::unique_ptr<CBlockTemplate>(BlockAssembler(Params()).CreateNewBlock(script));
    }

    /** Solves the Equihash proof of work for `block`. */
    static void Solve(CBlock& block) {
        const auto& consensus = Params().GetConsensus();
        eh_HashState eh_state = EhInitialiseState(consensus.nEquihashN, consensus.nEquihashK);
        CEquihashInput I{block};
        CDataStream ss(SER_NETWORK, PROTOCOL_VERSION);
        ss << I;
        eh_state.Update((unsigned char*)&ss[0], ss.size());
        bool found = false;
        do {
            block.nNonce = ArithToUint256(UintToArith256(block.nNonce) + 1);
            eh_HashState curr_state(eh_state);
            curr_state.Update(block.nNonce.begin(), block.nNonce.size());
            std::function<bool(std::vector<unsigned char>)> validBlock =
                [&block, &consensus](std::vector<unsigned char> soln) {
                    block.nSolution = soln;
                    return CheckProofOfWork(block.GetHash(), block.nBits, consensus);
                };
            found = EhBasicSolveUncancellable(consensus.nEquihashN, consensus.nEquihashK, curr_state, validBlock);
        } while (!found);
    }

    /** The next block with the mempool's transactions, solved but not processed. */
    CBlock NextBlock() {
        auto tmpl = Template();
        CBlock block = tmpl->block;
        unsigned int extraNonce = 0;
        IncrementExtraNonce(tmpl.get(), chainActive.Tip(), extraNonce, Params().GetConsensus());
        block = tmpl->block;
        Solve(block);
        return block;
    }

    /** Mines the next block with the mempool's transactions, and requires it to become the tip. */
    CBlock MineBlock() {
        CBlock block = NextBlock();
        CValidationState state;
        ProcessNewBlock(state, Params(), NULL, &block, true, NULL);
        BOOST_REQUIRE(chainActive.Tip()->GetBlockHash() == block.GetHash());
        coinbaseTxns.push_back(block.vtx[0]);
        return block;
    }

    /** Mines blocks until the tip is at nHeight. */
    void MineTo(int nHeight) {
        while (chainActive.Height() < nHeight) {
            MineBlock();
        }
    }

    /**
     * A transaction for the next block that spends the coinbase output of the block at
     * `height` back to coinbaseScript, paying `fee`.
     */
    CMutableTransaction FeeTransaction(int height, CAmount fee) {
        const auto& consensus = Params().GetConsensus();
        const CTransaction& prev = coinbaseTxns.at(height - 1);
        const int nextHeight = chainActive.Height() + 1;

        CMutableTransaction mtx = CreateNewContextualCMutableTransaction(consensus, nextHeight, false);
        mtx.vin.emplace_back(COutPoint(prev.GetHash(), 0));
        mtx.vout.emplace_back(prev.vout[0].nValue - fee, coinbaseScript);
        const PrecomputedTransactionData txdata(mtx, {prev.vout[0]});
        BOOST_REQUIRE(SignSignature(
            keystore, prev.vout[0].scriptPubKey, mtx, txdata, 0, prev.vout[0].nValue, SIGHASH_ALL,
            CurrentEpochBranchId(nextHeight, consensus)));
        return mtx;
    }
};

#endif // ENABLE_MINING

#endif // ZCASH_TEST_NU8_CHAIN_SETUP_H
