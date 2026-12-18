// Copyright (c) 2013-2015 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "clientversion.h"
#include "consensus/validation.h"
#include "main.h" // For CheckBlock
#include "chainparams.h"
#include "coins.h"
#include "consensus/merkle.h"
#include "key.h"
#include "script/standard.h"
#include "arith_uint256.h"

#include "pos.h"
#include "pow.h"
#include "primitives/block.h"
#include "rpc/protocol.h"
#include "rpc/register.h"
#include "rpc/server.h"
#include "test/test_bitcoin.h"
#include "txmempool.h"
#include "util.h"
#include "utiltime.h"
#include <univalue.h>

#include <cstdio>

#include <boost/filesystem/operations.hpp>
#include <boost/filesystem/path.hpp>
#include <boost/test/unit_test.hpp>


BOOST_FIXTURE_TEST_SUITE(CheckBlock_tests, BasicTestingSetup)

bool read_block(const std::string& filename, CBlock& block)
{
    namespace fs = boost::filesystem;
    fs::path testFile = fs::current_path() / "data" / filename;
#ifdef TEST_DATA_DIR
    if (!fs::exists(testFile))
    {
        testFile = fs::path(BOOST_PP_STRINGIZE(TEST_DATA_DIR)) / filename;
    }
#endif
    FILE* fp = fopen(testFile.string().c_str(), "rb");
    if (!fp) return false;

    fseek(fp, 8, SEEK_SET); // skip msgheader/size

    CAutoFile filein(fp, SER_DISK, CLIENT_VERSION);
    if (filein.IsNull()) return false;

    filein >> block;

    return true;
}

BOOST_AUTO_TEST_CASE(May15)
{
    // Putting a 1MB binary file in the git repository is not a great
    // idea, so this test is only run if you manually download
    // test/data/Mar12Fork.dat from
    // http://sourceforge.net/projects/bitcoin/files/Bitcoin/blockchain/Mar12Fork.dat/download
    unsigned int tMay15 = 1368576000;
    SetMockTime(tMay15); // Test as if it was right at May 15

    CBlock forkingBlock;
    if (read_block("Mar12Fork.dat", forkingBlock))
    {
        CValidationState state;

        // After May 15'th, big blocks are OK:
        forkingBlock.nTime = tMay15; // Invalidates PoW
        const CChainParams& chainparams = Params();
        BOOST_CHECK(CheckBlock(forkingBlock, state, chainparams.GetConsensus(), false, false));
    }

    SetMockTime(0);
}


BOOST_AUTO_TEST_CASE(fchecked_signature_bypass_attack_rejected)
{
    const CChainParams& chainparams = Params(CBaseChainParams::MAIN);
    CBlock block;
    block.nVersion = 7;
    block.nTime = 1500000000;
    block.nBits = 0x1e0ffff0;
    block.nNonce = 0;

    // PoS block requires: vtx[0] = coinbase with empty output, vtx[1] = coinstake
    CMutableTransaction coinbaseTx;
    coinbaseTx.nTime = block.nTime;
    coinbaseTx.vin.resize(1);
    coinbaseTx.vin[0].prevout.SetNull();
    coinbaseTx.vin[0].scriptSig = CScript() << 486604799 << CScriptNum(4);
    coinbaseTx.vout.resize(1);
    coinbaseTx.vout[0].SetEmpty();
    block.vtx.push_back(coinbaseTx);

    CMutableTransaction coinstakeTx;
    coinstakeTx.nTime = block.nTime;
    coinstakeTx.vin.resize(1);
    coinstakeTx.vin[0].prevout = COutPoint(uint256S("1234567890abcdef1234567890abcdef1234567890abcdef1234567890abcdef"), 0);
    coinstakeTx.vout.resize(2);
    coinstakeTx.vout[0].SetEmpty();
    CKey key;
    key.MakeNewKey(true);
    coinstakeTx.vout[1].scriptPubKey = GetScriptForDestination(key.GetPubKey().GetID());
    coinstakeTx.vout[1].nValue = 10 * COIN;
    block.vtx.push_back(coinstakeTx);

    // Compute valid merkle root so that merkle root check passes
    bool mutated = false;
    block.hashMerkleRoot = BlockMerkleRoot(block, &mutated);

    // Intentionally provide invalid / empty signature for PoS block
    block.vchBlockSig.clear();

    CValidationState state;

    // Step A: Call CheckBlock with fCheckSig = false
    bool res1 = CheckBlock(block, state, chainparams.GetConsensus(), true, true, false);
    BOOST_CHECK_MESSAGE(res1, "CheckBlock without sig check should pass initial checks");

    // CRITICAL SECURITY INVARIANT: fChecked MUST NOT be true because fCheckSig was false!
    BOOST_CHECK_MESSAGE(!block.fChecked, "block.fChecked MUST remain false when fCheckSig=false");

    // Step B: Now call CheckBlock with fCheckSig = true
    // If fChecked were true, it would erroneously return true without checking signature.
    // Since fChecked is false, it MUST evaluate CheckBlockSignature and reject the block!
    CValidationState state2;
    bool res2 = CheckBlock(block, state2, chainparams.GetConsensus(), false, true, true);
    BOOST_CHECK_MESSAGE(!res2, "CheckBlock with fCheckSig=true MUST reject invalid/missing signature");
    BOOST_CHECK_EQUAL(state2.GetRejectReason(), "bad-block-signature");
}

BOOST_AUTO_TEST_CASE(pow_coinstake_at_index_ge_2_rejected)
{
    const CChainParams& chainparams = Params(CBaseChainParams::MAIN);
    CBlock block;
    block.nVersion = 7;
    block.nTime = 1500000000;
    block.nBits = 0x1e0ffff0;
    block.nNonce = 12345;

    // vtx[0] = normal coinbase with reward (PoW block)
    CMutableTransaction coinbaseTx;
    coinbaseTx.nTime = block.nTime;
    coinbaseTx.vin.resize(1);
    coinbaseTx.vin[0].prevout.SetNull();
    coinbaseTx.vin[0].scriptSig = CScript() << 486604799 << CScriptNum(4);
    coinbaseTx.vout.resize(1);
    coinbaseTx.vout[0].nValue = 50 * COIN;
    coinbaseTx.vout[0].scriptPubKey = CScript() << OP_TRUE;
    block.vtx.push_back(coinbaseTx);

    // vtx[1] = normal standard transaction (NOT a coinstake!)
    CMutableTransaction normalTx;
    normalTx.nTime = block.nTime;
    normalTx.vin.resize(1);
    normalTx.vin[0].prevout = COutPoint(uint256S("1111111111111111111111111111111111111111111111111111111111111111"), 0);
    normalTx.vout.resize(1);
    normalTx.vout[0].nValue = 10 * COIN;
    normalTx.vout[0].scriptPubKey = CScript() << OP_TRUE;
    block.vtx.push_back(normalTx);

    // Because vtx[1] is NOT coinstake, block.IsProofOfStake() returns FALSE!
    BOOST_CHECK(!block.IsProofOfStake());

    // vtx[2] = malicious coinstake transaction injected into PoW block at index 2
    CMutableTransaction evilCoinstakeTx;
    evilCoinstakeTx.nTime = block.nTime;
    evilCoinstakeTx.vin.resize(1);
    evilCoinstakeTx.vin[0].prevout = COutPoint(uint256S("2222222222222222222222222222222222222222222222222222222222222222"), 0);
    evilCoinstakeTx.vout.resize(2);
    evilCoinstakeTx.vout[0].SetEmpty(); // IsCoinStake requires vout[0].IsEmpty() and vin not null
    evilCoinstakeTx.vout[1].nValue = 20 * COIN;
    evilCoinstakeTx.vout[1].scriptPubKey = CScript() << OP_TRUE;
    block.vtx.push_back(evilCoinstakeTx);

    BOOST_CHECK(block.vtx[2].IsCoinStake());

    bool mutated = false;
    block.hashMerkleRoot = BlockMerkleRoot(block, &mutated);

    CValidationState state;
    bool res = CheckBlock(block, state, chainparams.GetConsensus(), false, true, false);

    // CRITICAL SECURITY INVARIANT: Must reject coinstake at index >= 2 even in PoW blocks!
    BOOST_CHECK_MESSAGE(!res, "CheckBlock MUST reject coinstake at index >= 2 in PoW block");
    BOOST_CHECK_EQUAL(state.GetRejectReason(), "bad-cs-multiple");
}

BOOST_AUTO_TEST_CASE(checktxinputs_signed_overflow_prevention)
{
    const Consensus::Params& params = Params(CBaseChainParams::MAIN).GetConsensus();
    CCoinsView dummyView;
    CCoinsViewCache view(&dummyView);

    // Set up a parent transaction with an output of MAX_MONEY
    CMutableTransaction parentTx1;
    parentTx1.nTime = 1000000;
    parentTx1.vout.resize(1);
    parentTx1.vout[0].nValue = MAX_MONEY;
    parentTx1.vout[0].scriptPubKey = CScript() << OP_TRUE;
    uint256 hash1 = parentTx1.GetHash();
    view.ModifyCoins(hash1)->FromTx(parentTx1, 100);

    // Set up a second parent transaction with an output of 1 satoshi
    CMutableTransaction parentTx2;
    parentTx2.nTime = 1000000;
    parentTx2.vout.resize(1);
    parentTx2.vout[0].nValue = 1;
    parentTx2.vout[0].scriptPubKey = CScript() << OP_TRUE;
    uint256 hash2 = parentTx2.GetHash();
    view.ModifyCoins(hash2)->FromTx(parentTx2, 100);

    // Spending transaction references both inputs: total inputs = MAX_MONEY + 1
    CMutableTransaction spendingTx;
    spendingTx.nVersion = 1;
    spendingTx.nTime = 2000000;
    spendingTx.vin.resize(2);
    spendingTx.vin[0].prevout = COutPoint(hash1, 0);
    spendingTx.vin[1].prevout = COutPoint(hash2, 0);
    spendingTx.vout.resize(1);
    spendingTx.vout[0].nValue = 1000;
    spendingTx.vout[0].scriptPubKey = CScript() << OP_TRUE;

    CValidationState state;
    bool res = Consensus::CheckTxInputs(spendingTx, state, view, 101, params);

    // CRITICAL SECURITY INVARIANT: Total input value exceeding MAX_MONEY must be rejected without signed integer overflow
    BOOST_CHECK(!res);
    BOOST_CHECK_EQUAL(state.GetRejectReason(), "bad-txns-inputvalues-outofrange");

    // Case 2 (Claude Red Team finding): Input value exceeding MAX_MONEY or near INT64_MAX
    // must be rejected strictly BEFORE addition to eliminate signed integer overflow UB under GCC -O2
    CMutableTransaction parentTxOverflow;
    parentTxOverflow.nTime = 1000000;
    parentTxOverflow.vout.resize(1);
    parentTxOverflow.vout[0].nValue = std::numeric_limits<int64_t>::max() / 2; // strictly > MAX_MONEY
    parentTxOverflow.vout[0].scriptPubKey = CScript() << OP_TRUE;
    uint256 hashOverflow = parentTxOverflow.GetHash();
    view.ModifyCoins(hashOverflow)->FromTx(parentTxOverflow, 100);

    CMutableTransaction spendingTxOverflow;
    spendingTxOverflow.nVersion = 1;
    spendingTxOverflow.nTime = 2000000;
    spendingTxOverflow.vin.resize(1);
    spendingTxOverflow.vin[0].prevout = COutPoint(hashOverflow, 0);
    spendingTxOverflow.vout.resize(1);
    spendingTxOverflow.vout[0].nValue = 1000;
    spendingTxOverflow.vout[0].scriptPubKey = CScript() << OP_TRUE;

    CValidationState stateOverflow;
    bool resOverflow = Consensus::CheckTxInputs(spendingTxOverflow, stateOverflow, view, 101, params);
    BOOST_CHECK(!resOverflow);
    BOOST_CHECK_EQUAL(stateOverflow.GetRejectReason(), "bad-txns-inputvalues-outofrange");
}

BOOST_AUTO_TEST_CASE(checktxinputs_deterministic_block_time)
{
    const Consensus::Params& params = Params(CBaseChainParams::MAIN).GetConsensus();
    CCoinsView dummyView;
    CCoinsViewCache view(&dummyView);

    // Parent transaction at time T_parent = 1600000000
    CMutableTransaction parentTx;
    parentTx.nTime = 1600000000;
    parentTx.vout.resize(1);
    parentTx.vout[0].nValue = 50 * COIN;
    parentTx.vout[0].scriptPubKey = CScript() << OP_TRUE;
    uint256 parentHash = parentTx.GetHash();
    view.ModifyCoins(parentHash)->FromTx(parentTx, 100);

    // Spending v2 transaction with nTime = 0
    CMutableTransaction tx;
    tx.nVersion = CTransaction::MAX_STANDARD_VERSION;
    tx.nTime = 0; // unversioned time
    tx.vin.resize(1);
    tx.vin[0].prevout = COutPoint(parentHash, 0);
    tx.vout.resize(1);
    tx.vout[0].nValue = 49 * COIN;
    tx.vout[0].scriptPubKey = CScript() << OP_TRUE;

    // Case A: nBlockTime is earlier than parent tx time (1590000000 < 1600000000)
    // Must reject with bad-txns-time-earlier-than-input deterministically
    CValidationState stateA;
    int64_t nDeterministicBlockTimeA = 1590000000;
    bool resA = Consensus::CheckTxInputs(tx, stateA, view, 101, params, nDeterministicBlockTimeA);
    BOOST_CHECK(!resA);
    BOOST_CHECK_EQUAL(stateA.GetRejectReason(), "bad-txns-time-earlier-than-input");

    // Case B: nBlockTime is valid and after parent tx time (1610000000 >= 1600000000)
    CValidationState stateB;
    int64_t nDeterministicBlockTimeB = 1610000000;
    bool resB = Consensus::CheckTxInputs(tx, stateB, view, 101, params, nDeterministicBlockTimeB);
    BOOST_CHECK(resB);
}


BOOST_AUTO_TEST_CASE(contextual_check_block_null_parent_rejected)
{
    const CChainParams& chainparams = Params(CBaseChainParams::MAIN);

    // 1. Genesis block with null pindexPrev must be accepted
    CValidationState stateGenesis;
    bool resGenesis = ContextualCheckBlock(chainparams.GenesisBlock(), stateGenesis, NULL);
    BOOST_CHECK(resGenesis);

    // 2. Non-genesis block with null pindexPrev must fail closed with bad-prevblk
    CBlock dummyBlock;
    dummyBlock.nVersion = 7;
    dummyBlock.nTime = 1600000000;
    dummyBlock.nBits = 0x1e0fffff;
    dummyBlock.nNonce = 12345;
    CMutableTransaction coinbaseTx;
    coinbaseTx.nTime = dummyBlock.nTime;
    coinbaseTx.vin.resize(1);
    coinbaseTx.vin[0].prevout.SetNull();
    coinbaseTx.vin[0].scriptSig = CScript() << 100 << CScriptNum(4);
    coinbaseTx.vout.resize(1);
    coinbaseTx.vout[0].nValue = 50 * COIN;
    dummyBlock.vtx.push_back(coinbaseTx);

    CValidationState stateNonGenesis;
    bool resNonGenesis = ContextualCheckBlock(dummyBlock, stateNonGenesis, NULL);
    BOOST_CHECK(!resNonGenesis);
    BOOST_CHECK_EQUAL(stateNonGenesis.GetRejectReason(), "bad-prevblk");
}

BOOST_AUTO_TEST_CASE(connectblock_inflation_invariant_rejected)
{
    const CChainParams& chainparams = Params(CBaseChainParams::MAIN);
    CCoinsView dummyView;
    CCoinsViewCache view(&dummyView);

    // Parent transaction funding the input
    CMutableTransaction parentTx;
    parentTx.nTime = 1395000000;
    parentTx.vout.resize(1);
    parentTx.vout[0].nValue = 10 * COIN;
    parentTx.vout[0].scriptPubKey = CScript() << OP_TRUE;
    uint256 parentHash = parentTx.GetHash();
    view.ModifyCoins(parentHash)->FromTx(parentTx, 100);

    // Create a block attempting inflation
    CBlock block;
    block.nVersion = 7;
    block.nTime = 1395000000; // prior to ProtocolV3
    block.nBits = 0x1e0fffff;
    block.nNonce = 0;

    // vtx[0] = coinbase
    CMutableTransaction cb;
    cb.nTime = block.nTime;
    cb.vin.resize(1);
    cb.vin[0].prevout.SetNull();
    cb.vin[0].scriptSig = CScript() << 200 << CScriptNum(4);
    cb.vout.resize(1);
    cb.vout[0].SetEmpty();
    block.vtx.push_back(cb);

    // vtx[1] = coinstake attempting to mint 1000 COIN from 10 COIN (exceeds subsidy)
    CMutableTransaction cs;
    cs.nTime = block.nTime;
    cs.vin.resize(1);
    cs.vin[0].prevout = COutPoint(parentHash, 0);
    cs.vout.resize(2);
    cs.vout[0].SetEmpty();
    cs.vout[1].nValue = 1000 * COIN; // massive inflation
    cs.vout[1].scriptPubKey = CScript() << OP_TRUE;
    block.vtx.push_back(cs);

    uint256 hashPrev = uint256S("0x0000000000000000000000000000000000000000000000000000000000000001");
    block.hashPrevBlock = hashPrev;
    block.hashMerkleRoot = BlockMerkleRoot(block);
    view.SetBestBlock(hashPrev);

    CBlockIndex pindexPrev;
    pindexPrev.phashBlock = &hashPrev;
    pindexPrev.nHeight = 199;
    pindexPrev.nTime = block.nTime - 16;
    pindexPrev.pprev = NULL;

    uint256 hashBlock = block.GetHash();
    CBlockIndex pindex;
    pindex.phashBlock = &hashBlock;
    pindex.nHeight = 200;
    pindex.nTime = block.nTime;
    pindex.pprev = &pindexPrev;

    mapBlockIndex[hashPrev] = &pindexPrev;
    mapBlockIndex[hashBlock] = &pindex;

    CValidationState state;
    bool res = ConnectBlock(block, state, &pindex, view, chainparams, true);

    mapBlockIndex.erase(hashPrev);
    mapBlockIndex.erase(hashBlock);

    // Invariant: net emission exceeds subsidy -> MUST reject with bad-blk-inflation
    BOOST_CHECK(!res);
    BOOST_CHECK_EQUAL(state.GetRejectReason(), "bad-blk-inflation");
}


BOOST_AUTO_TEST_CASE(connectblock_fjustcheck_does_not_mutate_stakemodifier)
{
    SelectParams(CBaseChainParams::REGTEST);
    const CChainParams& chainparams = Params();

    CMutableTransaction cb;
    cb.nVersion = 1;
    cb.nTime = 1700000000;
    cb.vin.resize(1);
    cb.vin[0].prevout.SetNull();
    cb.vin[0].scriptSig = CScript() << 10 << CScriptNum(4);
    cb.vout.resize(1);
    cb.vout[0].nValue = 1 * COIN;
    cb.vout[0].scriptPubKey = CScript() << OP_TRUE;

    CBlock block;
    block.nVersion = 7;
    block.nTime = cb.nTime;
    block.nBits = chainparams.GenesisBlock().nBits;
    block.nNonce = 0;
    uint256 hashPrev = uint256S("0x00000000000000000000000000000000000000000000000000000000000000aa");
    block.hashPrevBlock = hashPrev;
    block.vtx.push_back(cb);
    bool mutated = false;
    block.hashMerkleRoot = BlockMerkleRoot(block, &mutated);
    BOOST_REQUIRE(!mutated);
    while (!CheckProofOfWork(block.GetPoWHash(), block.nBits, chainparams.GetConsensus())) {
        ++block.nNonce;
    }

    CCoinsView coinsDummy;
    CCoinsViewCache viewCheck(&coinsDummy);
    viewCheck.SetBestBlock(hashPrev);
    CCoinsViewCache viewCommit(&coinsDummy);
    viewCommit.SetBestBlock(hashPrev);

    CBlockIndex pindexPrev;
    pindexPrev.phashBlock = &hashPrev;
    pindexPrev.nHeight = 9;
    pindexPrev.nTime = block.nTime - 64;
    pindexPrev.nStakeModifier = uint256S("0x1111111111111111111111111111111111111111111111111111111111111111");
    pindexPrev.pprev = NULL;

    uint256 hashBlock = block.GetHash();
    const uint256 sentinelModifier = uint256S("0xdeadbeefdeadbeefdeadbeefdeadbeefdeadbeefdeadbeefdeadbeefdeadbeef");

    CBlockIndex pindex;
    pindex.phashBlock = &hashBlock;
    pindex.nHeight = 10;
    pindex.nTime = block.nTime;
    pindex.nBits = block.nBits;
    pindex.pprev = &pindexPrev;
    pindex.nStakeModifier = sentinelModifier;
    // Pre-mark undo + valid scripts so dirty tracking strictly depends on stake modifier update
    pindex.nUndoPos = 1;
    pindex.nStatus = BLOCK_HAVE_UNDO | BLOCK_VALID_SCRIPTS;

    const bool prevTxIndex = fTxIndex;
    fTxIndex = false;
    {
        LOCK(cs_main);
        mapBlockIndex[hashPrev] = &pindexPrev;
        mapBlockIndex[hashBlock] = &pindex;

        CValidationState stateCheck;
        bool resCheck = ConnectBlock(block, stateCheck, &pindex, viewCheck, chainparams, true);
        BOOST_CHECK_MESSAGE(resCheck, strprintf("ConnectBlock(fJustCheck=true) failed: %s", stateCheck.GetRejectReason()));
        BOOST_CHECK_MESSAGE(pindex.nStakeModifier == sentinelModifier,
                            "ConnectBlock(fJustCheck=true) MUST NOT mutate pindex->nStakeModifier");
        BOOST_CHECK_MESSAGE(!IsBlockIndexDirty(&pindex),
                            "ConnectBlock(fJustCheck=true) MUST NOT mark pindex dirty");

        CValidationState stateCommit;
        bool resCommit = ConnectBlock(block, stateCommit, &pindex, viewCommit, chainparams, false);
        BOOST_CHECK_MESSAGE(resCommit, strprintf("ConnectBlock(fJustCheck=false) failed: %s", stateCommit.GetRejectReason()));

        uint256 expectedModifier = ComputeStakeModifier(&pindexPrev, block.GetHash());
        BOOST_CHECK_MESSAGE(pindex.nStakeModifier == expectedModifier,
                            "ConnectBlock(fJustCheck=false) MUST compute and assign pindex->nStakeModifier");
        BOOST_CHECK(pindex.nStakeModifier != sentinelModifier);
        BOOST_CHECK_MESSAGE(IsBlockIndexDirty(&pindex),
                            "ConnectBlock(fJustCheck=false) MUST add pindex to setDirtyBlockIndex");

        mapBlockIndex.erase(hashPrev);
        mapBlockIndex.erase(hashBlock);
    }

    fTxIndex = prevTxIndex;
    UnloadBlockIndex();
    SelectParams(CBaseChainParams::MAIN);
}

BOOST_AUTO_TEST_CASE(futuredrift_rejects_without_dos_penalty)
{
    SelectParams(CBaseChainParams::MAIN);
    const CChainParams& chainparams = Params();
    const int64_t mockNow = 1700000000; // Protocol V2+ active, FutureDrift = mockNow + 15
    SetMockTime(mockNow);

    uint256 hashPrev = uint256S("0x00000000000000000000000000000000000000000000000000000000000000bb");
    CBlockIndex pindexPrev;
    pindexPrev.phashBlock = &hashPrev;
    pindexPrev.nHeight = 100; // Within PoW range so difficulty/PoS mask checks do not mask FutureDrift
    pindexPrev.nTime = mockNow - 64;
    pindexPrev.pprev = NULL;

    // Attack: 3 consecutive headers with nTime = mockNow + 20 (> FutureDrift +15s)
    for (int i = 0; i < 3; ++i) {
        CBlockHeader header;
        header.nVersion = 7;
        header.hashPrevBlock = hashPrev;
        header.nTime = static_cast<uint32_t>(mockNow + 20 + i);
        header.nBits = 0x1e0ffff0;
        header.nNonce = static_cast<uint32_t>(i);

        CValidationState state;
        bool ok = ContextualCheckBlockHeader(header, state, chainparams.GetConsensus(), &pindexPrev);
        BOOST_CHECK_MESSAGE(!ok, "Header beyond FutureDrift (+15s) MUST be rejected");
        BOOST_CHECK_EQUAL(state.GetRejectReason(), "time-too-new");
        BOOST_CHECK_EQUAL(state.GetRejectCode(), REJECT_INVALID);

        int nDoS = -1;
        BOOST_CHECK(state.IsInvalid(nDoS));
        BOOST_CHECK_EQUAL(nDoS, 0);
        BOOST_CHECK(mapBlockIndex.find(header.GetHash()) == mapBlockIndex.end());
    }

    // Boundary check: nTime == mockNow + 15 MUST still be accepted by FutureDrift
    CBlockHeader boundaryHeader;
    boundaryHeader.nVersion = 7;
    boundaryHeader.hashPrevBlock = hashPrev;
    boundaryHeader.nTime = static_cast<uint32_t>(mockNow + 15);
    boundaryHeader.nBits = 0x1e0ffff0;
    boundaryHeader.nNonce = 99;
    CValidationState boundaryState;
    BOOST_CHECK(ContextualCheckBlockHeader(boundaryHeader, boundaryState, chainparams.GetConsensus(), &pindexPrev));

    SetMockTime(0);
}

BOOST_AUTO_TEST_CASE(mempool_check_accepts_deterministic_block_time)
{
    SelectParams(CBaseChainParams::MAIN);
    const CChainParams& chainparams = Params();
    const int64_t mockWallClock = 1700000000;
    const int64_t parentCoinTime = mockWallClock + 1000;
    const int64_t deterministicBlockTime = parentCoinTime + 1;
    SetMockTime(mockWallClock);

    CCoinsView coinsDummy;
    CCoinsViewCache view(&coinsDummy);

    uint256 parentHash = uint256S("0xaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
    {
        CCoinsModifier coins = view.ModifyCoins(parentHash);
        coins->nVersion = 1;
        coins->fCoinBase = false;
        coins->nHeight = 100;
        coins->nTime = static_cast<unsigned int>(parentCoinTime);
        coins->vout.resize(1);
        coins->vout[0].nValue = 10 * COIN;
        coins->vout[0].scriptPubKey = CScript() << OP_TRUE;
    }
    uint256 hashTip = uint256S("0x00000000000000000000000000000000000000000000000000000000000000cc");
    CBlockIndex pindexTip;
    pindexTip.phashBlock = &hashTip;
    pindexTip.nHeight = 100;
    pindexTip.nTime = static_cast<unsigned int>(parentCoinTime);
    pindexTip.pprev = NULL;
    view.SetBestBlock(hashTip);

    // Timeless v2 transaction relies on nBlockTime when nTime == 0
    CMutableTransaction tx;
    tx.nVersion = CTransaction::MAX_STANDARD_VERSION;
    tx.nTime = 0;
    tx.vin.resize(1);
    tx.vin[0].prevout = COutPoint(parentHash, 0);
    tx.vout.resize(1);
    tx.vout[0].nValue = 9 * COIN; // 1 COIN fee (well above GetMinFee)
    tx.vout[0].scriptPubKey = CScript() << OP_TRUE;

    // Without nBlockTime (0 -> wall clock < parentCoinTime), CheckTxInputs rejects
    CValidationState stateNoBlockTime;
    BOOST_CHECK(!Consensus::CheckTxInputs(tx, stateNoBlockTime, view, 101, chainparams.GetConsensus(), 0));
    BOOST_CHECK_EQUAL(stateNoBlockTime.GetRejectReason(), "bad-txns-time-earlier-than-input");

    // With deterministic nBlockTime >= parentCoinTime, CheckTxInputs and CTxMemPool::check pass
    CValidationState stateWithBlockTime;
    BOOST_CHECK(Consensus::CheckTxInputs(tx, stateWithBlockTime, view, 101, chainparams.GetConsensus(), deterministicBlockTime));

    CTxMemPool pool(CFeeRate(0));
    pool.setSanityCheck(1.0);
    TestMemPoolEntryHelper entry;
    pool.addUnchecked(tx.GetHash(), entry.Fee(1 * COIN).Time(deterministicBlockTime).Height(100).FromTx(tx, &pool));

    // Must use the provided deterministicBlockTime rather than wall clock (otherwise assert trips)
    {
        LOCK(cs_main);
        mapBlockIndex[hashTip] = &pindexTip;
        pool.check(&view, deterministicBlockTime);
        mapBlockIndex.erase(hashTip);
    }

    SetMockTime(0);
}

BOOST_AUTO_TEST_CASE(stake_estimate_64bit_no_overflow)
{
    const uint64_t networkWeight = 100000000000ULL;
    const uint64_t microStakeWeight = 1ULL;
    const uint64_t estimate = CalculateStakeEstimateSeconds(networkWeight, microStakeWeight);

    // 1.0455 * 64 * 100000000000 = 6691200000000 (> UINT32_MAX = 4294967295)
    BOOST_CHECK_GT(estimate, static_cast<uint64_t>(std::numeric_limits<uint32_t>::max()));
    BOOST_CHECK_EQUAL(estimate, 6691200000000ULL);

    // Zero-weight division guard (Fail-Closed)
    BOOST_CHECK_EQUAL(CalculateStakeEstimateSeconds(networkWeight, 0ULL), 0ULL);
    BOOST_CHECK_EQUAL(CalculateStakeEstimateSeconds(0ULL, microStakeWeight), 0ULL);

    // Saturation guard for extreme uint64_t input
    BOOST_CHECK_EQUAL(CalculateStakeEstimateSeconds(std::numeric_limits<uint64_t>::max(), 1ULL),
                      std::numeric_limits<uint64_t>::max());
}

BOOST_AUTO_TEST_CASE(checkkernel_malformed_inputs_rejected)
{
    RegisterMiningRPCCommands(tableRPC);
    BOOST_REQUIRE(tableRPC["checkkernel"] != NULL);
    rpcfn_type fn = tableRPC["checkkernel"]->actor;

    auto expectInvalidParam = [&](const UniValue& arrInputs, const std::string& label) {
        UniValue params(UniValue::VARR);
        params.push_back(arrInputs);
        bool caught = false;
        try {
            fn(params, false);
        } catch (const UniValue& err) {
            caught = true;
            const UniValue& code = find_value(err, "code");
            BOOST_CHECK_MESSAGE(code.isNum() && code.get_int() == RPC_INVALID_PARAMETER,
                                strprintf("%s: expected RPC_INVALID_PARAMETER (%d), got %s",
                                          label, RPC_INVALID_PARAMETER, err.write()));
        }
        BOOST_CHECK_MESSAGE(caught, strprintf("%s: expected JSONRPCError to be thrown", label));
    };

    // Attack 7a: malformed non-hex txid + negative vout
    {
        UniValue inputs(UniValue::VARR);
        UniValue item(UniValue::VOBJ);
        item.push_back(Pair("txid", "zzzz"));
        item.push_back(Pair("vout", -1));
        inputs.push_back(item);
        expectInvalidParam(inputs, "non-hex txid with negative vout");
    }

    // Attack 7b: short hex txid (< 64 hex chars)
    {
        UniValue inputs(UniValue::VARR);
        UniValue item(UniValue::VOBJ);
        item.push_back(Pair("txid", "abcdef"));
        item.push_back(Pair("vout", 0));
        inputs.push_back(item);
        expectInvalidParam(inputs, "short hex txid");
    }

    // Attack 7c: valid 64-hex txid with negative vout
    {
        UniValue inputs(UniValue::VARR);
        UniValue item(UniValue::VOBJ);
        item.push_back(Pair("txid", "0000000000000000000000000000000000000000000000000000000000000001"));
        item.push_back(Pair("vout", -1));
        inputs.push_back(item);
        expectInvalidParam(inputs, "negative vout");
    }
}

BOOST_AUTO_TEST_SUITE_END()
