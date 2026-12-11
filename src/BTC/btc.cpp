// Copyright (c) 2020 Ivan K.
// Copyright (c) 2020 The BCNode developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "btc.h"
#include "validation.h"
#include "policy.h"
#include "scriptVerify.h"
#include "merkleTree.h"
#include "common/serializeUtils.h"
#include "common/utils.h"
#include <p2putils/xmstream.h>

namespace BTC {
namespace Common {

bool setupChainParams(ChainParams *params, const char *network)
{
  if (strcmp(network, "main") == 0) {
    // Setup for mainnet
    params->networkId = NetworkIdMain;
    params->magic = 0xD9B4BEF9;
    params->DefaultPort = 8333;
    params->DefaultRPCPort = 8332;

    params->PublicKeyPrefix = {0};
    params->ScriptPrefix = {5};
    params->SecretKeyPrefix = {128};
    params->Bech32Prefix = "bc";

    params->powLimit.setHex("00000000ffffffffffffffffffffffffffffffffffffffffffffffffffffffff");

    // Soft & hard forks
    params->BIP34Height = 227931;
    params->SegwitHeight = 481824;
    params->BIP66Height = 363725;
    params->BIP65Height = 388381;
    params->CSVHeight = 419328;
    // P2SH, segwit and taproot hold from genesis but for the one block that broke BIP16 and the
    // one that broke taproot before their activation
    params->ScriptFlagExceptions = {
      {Proto::BlockHashTy::fromHexLE("00000000000002dc756eebf4f49723ed8d30cc28a5f108eb94b1ba88ac4f9c22"), EScriptNone},
      {Proto::BlockHashTy::fromHexLE("0000000000000000000f14c35b2d841e986ab5441de8c585d5ffe55ea1e395ad"), EScriptP2SH | EScriptWitness}
    };

    // 91842 repeats the coinbase of 91812, 91880 that of 91722. Block hashes,
    // twins and txids read back from the chain itself (a scan of the first
    // 120000 blocks finds these two repeats and no others); the exempt blocks
    // are identical to Core's IsBIP30Repeat
    params->BIP30Repeats = {
      {91842, Proto::BlockHashTy::fromHexLE("00000000000a4d0a398161ffc163c503763b1f4360639393e0e4c8e300e0caec"),
       91812, Proto::BlockHashTy::fromHexLE("00000000000af0aed4792b1acee3d966af36cf5def14935db8de83d6f9306f2f"),
       Proto::TxHashTy::fromHexLE("d5d27987d2a3dfc724e359870c6644b40e497bdc0589a033220fe15429d88599")},
      {91880, Proto::BlockHashTy::fromHexLE("00000000000743f190a18c5577a3c2d2a1f610ae9601ac046a38084ccb7cd721"),
       91722, Proto::BlockHashTy::fromHexLE("00000000000271a2dc26e7667f8419f2e15416dc6955e5a6c6cdf3f2574dd08e"),
       Proto::TxHashTy::fromHexLE("e3bf3d07d4b0375638d5f1db5255fe07ba2c4cb067cd81b84ee974b6585fb468")}
    };

    {
      // Genesis block
      params->GenesisBlock.Header.Version = 1;
      params->GenesisBlock.Header.HashPrevBlock.setNull();
      params->GenesisBlock.Header.Time = 1231006505;
      params->GenesisBlock.Header.Bits = 0x1d00ffff;
      params->GenesisBlock.Header.Nonce = 2083236893;

      BTC::Proto::CTransaction tx;
      tx.Version = 1;
      tx.LockTime = 0;

      xmstream scriptSig;
      tx.TxIn.resize(1);
      tx.TxIn[0].Sequence = -1;
      tx.TxIn[0].PreviousOutputHash.setNull();
      tx.TxIn[0].PreviousOutputIndex = -1;
      serialize(scriptSig, static_cast<uint8_t>(0x04));
      serialize(scriptSig, static_cast<uint32_t>(486604799));
      serialize(scriptSig, static_cast<uint8_t>(1));
      serialize(scriptSig, static_cast<uint8_t>(4));
      serialize(scriptSig, std::string("The Times 03/Jan/2009 Chancellor on brink of second bailout for banks"));
      xvectorFromStream(std::move(scriptSig), tx.TxIn[0].ScriptSig);

      const unsigned char genesisOutputScript[] = {
        0x04, 0x67, 0x8a, 0xfd, 0xb0, 0xfe, 0x55, 0x48, 0x27, 0x19, 0x67, 0xf1, 0xa6, 0x71, 0x30, 0xb7,
        0x10, 0x5c, 0xd6, 0xa8, 0x28, 0xe0, 0x39, 0x09, 0xa6, 0x79, 0x62, 0xe0, 0xea, 0x1f, 0x61, 0xde,
        0xb6, 0x49, 0xf6, 0xbc, 0x3f, 0x4c, 0xef, 0x38, 0xc4, 0xf3, 0x55, 0x04, 0xe5, 0x1e, 0xc1, 0x12,
        0xde, 0x5c, 0x38, 0x4d, 0xf7, 0xba, 0x0b, 0x8d, 0x57, 0x8a, 0x4c, 0x70, 0x2b, 0x6b, 0xf1, 0x1d,
        0x5f
      };

      xmstream pkScript;
      tx.TxOut.resize(1);
      pkScript.write(static_cast<uint8_t>(sizeof(genesisOutputScript)));
      pkScript.write(genesisOutputScript, sizeof(genesisOutputScript));
      pkScript.write(static_cast<uint8_t>(0xAC)); // OP_CHECKSIG
      tx.TxOut[0].Value = 50*100000000ULL;
      xvectorFromStream(std::move(pkScript), tx.TxOut[0].PkScript);
      params->GenesisBlock.Vtx.emplace_back(std::move(tx));
      params->GenesisBlock.Header.HashMerkleRoot = calculateBlockMerkleRoot(params->GenesisBlock);
      genesis_block_hash_assert_eq<BTC::X>(params->GenesisBlock.Header, "0x000000000019d6689c085ae165831e934ff763ae46a2a6c172b3f1b60a8ce26f");
    }

    // DNS seeds
    params->DNSSeeds.assign({
      "seed.bitcoin.sipa.be",
      "dnsseed.bluematt.me",
      "dnsseed.bitcoin.dashjr.org",
      "seed.bitcoinstats.com",
      "seed.bitcoin.jonasschnelli.ch",
      "seed.btc.petertodd.org"
    });
  } else if (strcmp(network, "testnet") == 0) {
    // Setup for testnet
    params->networkId = NetworkIdTestnet;
    params->magic = 0x0709110B;
    params->DefaultPort = 18333;
    params->DefaultRPCPort = 18332;

    params->PublicKeyPrefix = {111};
    params->ScriptPrefix = {196};
    params->SecretKeyPrefix = {239};
    params->Bech32Prefix = "tb";

    params->powLimit.setHex("00000000ffffffffffffffffffffffffffffffffffffffffffffffffffffffff");

    // Soft & hard forks
    params->BIP34Height = 21111;
    params->SegwitHeight = 834624;
    params->BIP66Height = 330776;
    params->BIP65Height = 581885;
    params->CSVHeight = 770112;
    params->ScriptFlagExceptions = {
      {Proto::BlockHashTy::fromHexLE("00000000dd30457c001f4095d208cc1296b0eed002427aa599874af7a432b105"), EScriptNone}
    };

    {
      // Genesis block
      params->GenesisBlock.Header.Version = 1;
      params->GenesisBlock.Header.HashPrevBlock.setNull();
      params->GenesisBlock.Header.Time = 1296688602;
      params->GenesisBlock.Header.Bits = 0x1d00ffff;
      params->GenesisBlock.Header.Nonce = 414098458;

      BTC::Proto::CTransaction tx;
      tx.Version = 1;
      tx.LockTime = 0;

      xmstream scriptSig;
      tx.TxIn.resize(1);
      tx.TxIn[0].Sequence = -1;
      tx.TxIn[0].PreviousOutputHash.setNull();
      tx.TxIn[0].PreviousOutputIndex = -1;
      serialize(scriptSig, static_cast<uint8_t>(0x04));
      serialize(scriptSig, static_cast<uint32_t>(486604799));
      serialize(scriptSig, static_cast<uint8_t>(1));
      serialize(scriptSig, static_cast<uint8_t>(4));
      serialize(scriptSig, std::string("The Times 03/Jan/2009 Chancellor on brink of second bailout for banks"));
      xvectorFromStream(std::move(scriptSig), tx.TxIn[0].ScriptSig);

      const unsigned char genesisOutputScript[] = {
        0x04, 0x67, 0x8a, 0xfd, 0xb0, 0xfe, 0x55, 0x48, 0x27, 0x19, 0x67, 0xf1, 0xa6, 0x71, 0x30, 0xb7,
        0x10, 0x5c, 0xd6, 0xa8, 0x28, 0xe0, 0x39, 0x09, 0xa6, 0x79, 0x62, 0xe0, 0xea, 0x1f, 0x61, 0xde,
        0xb6, 0x49, 0xf6, 0xbc, 0x3f, 0x4c, 0xef, 0x38, 0xc4, 0xf3, 0x55, 0x04, 0xe5, 0x1e, 0xc1, 0x12,
        0xde, 0x5c, 0x38, 0x4d, 0xf7, 0xba, 0x0b, 0x8d, 0x57, 0x8a, 0x4c, 0x70, 0x2b, 0x6b, 0xf1, 0x1d,
        0x5f
      };

      tx.TxOut.resize(1);
      xmstream pkScript;
      pkScript.write(static_cast<uint8_t>(sizeof(genesisOutputScript)));
      pkScript.write(genesisOutputScript, sizeof(genesisOutputScript));
      pkScript.write(static_cast<uint8_t>(0xAC)); // OP_CHECKSIG
      xvectorFromStream(std::move(pkScript), tx.TxOut[0].PkScript);
      tx.TxOut[0].Value = 50*100000000ULL;
      params->GenesisBlock.Vtx.emplace_back(std::move(tx));
      params->GenesisBlock.Header.HashMerkleRoot = calculateBlockMerkleRoot(params->GenesisBlock);
      genesis_block_hash_assert_eq<BTC::X>(params->GenesisBlock.Header, "0x000000000933ea01ad0ee984209779baaec3ced90fa3f408719526f8d77f4943");
    }

    // DNS seeds
    params->DNSSeeds.assign({
      "testnet-seed.bitcoin.jonasschnelli.ch",
      "seed.tbtc.petertodd.org",
      "seed.testnet.bitcoin.sprovoost.nl",
      "testnet-seed.bluematt.me"
    });
  } else if (strcmp(network, "regtest") == 0) {
    // Setup for regtest network
    params->networkId = NetworkIdRegtest;
    params->magic = 0xDAB5BFFA;
    params->DefaultPort = 18444;
    params->DefaultRPCPort = 18443;
    params->SubsidyHalvingInterval = 150;

    params->PublicKeyPrefix = {111};
    params->ScriptPrefix = {196};
    params->SecretKeyPrefix = {239};
    params->Bech32Prefix = "bcrt";

    params->powLimit.setHex("7fffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff");

    // Soft & hard forks
    params->BIP34Height = 500;
    params->SegwitHeight = 0;
    params->BIP66Height = 1;
    params->BIP65Height = 1;
    params->CSVHeight = 1;

    {
      // Genesis block
      params->GenesisBlock.Header.Version = 1;
      params->GenesisBlock.Header.HashPrevBlock.setNull();
      params->GenesisBlock.Header.Time = 1296688602;
      params->GenesisBlock.Header.Bits = 0x207fffff;
      params->GenesisBlock.Header.Nonce = 2;

      BTC::Proto::CTransaction tx;
      tx.Version = 1;
      tx.LockTime = 0;
      tx.TxIn.resize(1);
      tx.TxIn[0].Sequence = -1;
      tx.TxIn[0].PreviousOutputHash.setNull();
      tx.TxIn[0].PreviousOutputIndex = -1;
      xmstream scriptSig;
      serialize(scriptSig, static_cast<uint8_t>(0x04));
      serialize(scriptSig, static_cast<uint32_t>(486604799));
      serialize(scriptSig, static_cast<uint8_t>(1));
      serialize(scriptSig, static_cast<uint8_t>(4));
      serialize(scriptSig, std::string("The Times 03/Jan/2009 Chancellor on brink of second bailout for banks"));
      xvectorFromStream(std::move(scriptSig), tx.TxIn[0].ScriptSig);

      const unsigned char genesisOutputScript[] = {
        0x04, 0x67, 0x8a, 0xfd, 0xb0, 0xfe, 0x55, 0x48, 0x27, 0x19, 0x67, 0xf1, 0xa6, 0x71, 0x30, 0xb7,
        0x10, 0x5c, 0xd6, 0xa8, 0x28, 0xe0, 0x39, 0x09, 0xa6, 0x79, 0x62, 0xe0, 0xea, 0x1f, 0x61, 0xde,
        0xb6, 0x49, 0xf6, 0xbc, 0x3f, 0x4c, 0xef, 0x38, 0xc4, 0xf3, 0x55, 0x04, 0xe5, 0x1e, 0xc1, 0x12,
        0xde, 0x5c, 0x38, 0x4d, 0xf7, 0xba, 0x0b, 0x8d, 0x57, 0x8a, 0x4c, 0x70, 0x2b, 0x6b, 0xf1, 0x1d,
        0x5f
      };

      tx.TxOut.resize(1);
      xmstream pkScript;
      pkScript.write(static_cast<uint8_t>(sizeof(genesisOutputScript)));
      pkScript.write(genesisOutputScript, sizeof(genesisOutputScript));
      pkScript.write(static_cast<uint8_t>(0xAC)); // OP_CHECKSIG
      xvectorFromStream(std::move(pkScript), tx.TxOut[0].PkScript);
      tx.TxOut[0].Value = 50*100000000ULL;
      params->GenesisBlock.Vtx.emplace_back(std::move(tx));
      params->GenesisBlock.Header.HashMerkleRoot = calculateBlockMerkleRoot(params->GenesisBlock);
      genesis_block_hash_assert_eq<BTC::X>(params->GenesisBlock.Header, "0x0f9188f13cb7b2c71f2a335e3a4fc328bf5beb436012afca590b1a11466e2206");
    }
  } else {
    return false;
  }

  return true;
}

UInt<256> GetBlockProof(const BTC::Proto::CBlockHeader &header, const ChainParams&)
{ 
  bool fNegative;
  bool fOverflow;
  UInt<256> bnTarget = uint256Compact(header.Bits, &fNegative, &fOverflow);
  if (fNegative || fOverflow || bnTarget.isZero())
      return UInt<256>::zero();
  // We need to compute 2**256 / (bnTarget+1), but we can't represent 2**256
  // as it's too large for an arith_uint256. However, as 2**256 is at least as large
  // as bnTarget+1, it is equal to ((2**256 - bnTarget - 1) / (bnTarget+1)) + 1,
  // or ~bnTarget / (bnTarget+1) + 1.
  return (~bnTarget / (bnTarget + 1u)) + 1u;
}


bool checkConsensus(const BTC::Proto::CBlockHeader &header, CheckConsensusCtx&, BTC::Common::ChainParams &chainParams)
{
  bool fNegative;
  bool fOverflow;
  UInt<256> bnTarget = uint256Compact(header.Bits, &fNegative, &fOverflow);

  // Check range
  if (fNegative || bnTarget.isZero() || fOverflow || bnTarget > chainParams.powLimit)
    return false;

  // Check proof of work matches claimed amount
  if (header.GetHashAsInteger() > bnTarget)
    return false;

  return true;
}

bool checkBlockStandalone(const Proto::CBlock &block, Proto::CBlockValidationData &validation, const ChainParams &chainParams, std::string &error)
{
  bool isValid = true;

  // Block validation
  isValid &= BTC::validateBlockSize(block, BTC::Configuration::MaxBlockSize, error);
  isValid &= BTC::validateMerkleRoot(block, validation.TxIds, error);
  isValid &= BTC::validateWitnessCommitment(block, validation.TxIds, validation.HasWitnessData, error);
  isValid &= BTC::validateBlockCoinbase(block, error);
  isValid &= BTC::validateBlockSigOps(block, BTC::Configuration::MaxBlockSigOps, error);

  // Transaction validation
  for (const auto &tx: block.Vtx)
    isValid &= checkTransactionStandalone(tx, chainParams, error);
  return isValid;
}

bool checkBlockContextual(const BlockIndex &index,
                          const Proto::CBlock &block,
                          Proto::CBlockValidationData &validation,
                          const Proto::CBlockLinkedOutputs&,
                          const ChainParams &chainParams,
                          std::string &error)
{
  fillChainContext(index, chainParams, validation);

  bool isValid = true;
  isValid &= BTC::validateBIP34(index.Height, block, chainParams.BIP34Height, error);
  isValid &= BTC::validateUnexpectedWitness(index.Height, validation.HasWitnessData, chainParams.SegwitHeight, error);
  return isValid;
}

// BIP113 came with CSV: locktime counted against the block's own time before
static int64_t lockTimeCutoff(const BTC::CTxContext &context, const ChainParams &chainParams)
{
  return context.Height >= chainParams.CSVHeight ? context.MedianTimePast : context.BlockTime;
}

bool checkBlockChainstate(const BlockIndex &index,
                          const Proto::CBlock &block,
                          const Proto::CBlockValidationData&,
                          const Proto::CBlockLinkedOutputs &linkedOutputs,
                          const std::function<const BlockIndex*(uint32_t)> &ancestorAt,
                          const ChainParams &chainParams,
                          std::string &error)
{
  const BTC::CTxContext context = BTC::blockTxContext(index, ancestorAt);
  auto checkTx = [&](const Proto::CTransaction &tx, const BTC::CPrevout *prevouts, int64_t &fee, std::string &txError) {
    return checkTransactionChainstate(tx, prevouts, context, chainParams, fee, txError);
  };

  int64_t fees = 0;
  bool isValid = true;
  isValid &= BTC::validateTxFinal(block.Vtx[0], index.Height, lockTimeCutoff(context, chainParams), error);
  isValid &= BTC::validateBlockTransactions(block, linkedOutputs, BTC::Configuration::MaxMoney, checkTx, fees, error);
  isValid &= BTC::validateCoinbaseAmount(block, BTC::Configuration::Subsidy::of(index, chainParams), fees, error);
  return isValid;
}

bool checkTransactionStandalone(const Proto::CTransaction &tx, const ChainParams&, std::string &error)
{
  bool isValid = true;
  isValid &= BTC::validateTxNotEmpty(tx, error);
  isValid &= BTC::validateTxSize(BTC::Io<Proto::CTransaction>::getSerializedSize(tx, false), BTC::Configuration::MaxBlockSize, error);
  isValid &= BTC::validateTxOutputValues(tx, BTC::Configuration::MaxMoney, error);
  isValid &= BTC::validateTxPrevoutNull(tx, error);
  isValid &= BTC::validateTxDuplicateInputs(tx, error);
  return isValid;
}

bool checkTransactionChainstate(const Proto::CTransaction &tx,
                                const BTC::CPrevout *prevouts,
                                const BTC::CTxContext &context,
                                const ChainParams &chainParams,
                                int64_t &fee,
                                std::string &error)
{
  auto maturity = [&chainParams](uint32_t height) { return coinbaseMaturity(chainParams, height); };
  bool isValid = true;
  isValid &= BTC::validateTxInputValues(tx, prevouts, BTC::Configuration::MaxMoney, fee, error);
  isValid &= BTC::validateTxCoinbaseMaturity(tx, prevouts, context.Height, maturity, error);
  isValid &= BTC::validateTxUnexpectedWitness(tx, context.Height, chainParams.SegwitHeight, error);
  isValid &= BTC::validateTxFinal(tx, context.Height, lockTimeCutoff(context, chainParams), error);
  if (context.Height >= chainParams.CSVHeight)
    isValid &= BTC::validateTxSequenceLocks(tx, prevouts, context, error);
  return isValid;
}

// Bitcoin Core 31's IsStandardTx: the data outputs share one budget; version 3 brings TRUC, which
// the mempool checks against its relatives
bool checkPolicyStandalone(const Proto::CTransaction &tx, const BTC::CTxCost &cost, std::string &error)
{
  bool isValid = true;
  isValid &= BTC::validateStandardVersion(tx, BTC::Configuration::MaxStandardTxVersion, error);
  isValid &= BTC::validateStandardWeight(cost, error);
  isValid &= BTC::validateStandardScriptSigs(tx, BTC::Configuration::MaxStandardScriptSigSize, error);
  isValid &= BTC::validateStandardOutputs(tx, SIZE_MAX, BTC::Configuration::HasWitness, error);
  isValid &= BTC::validateDataCarrier(tx, BTC::Configuration::MaxDataCarrierBytes, error);
  isValid &= BTC::validateNoDust(tx, BTC::Configuration::DustRelayTxFee, BTC::Configuration::FeeRoundsUp, error);
  isValid &= BTC::validateNonWitnessSize(cost, BTC::Configuration::MinStandardTxNonWitnessSize, error);
  return isValid;
}

// A witness byte weighs one: no transaction is longer than its weight
size_t maxStandardTxSize()
{
  return BTC::Policy::MaxStandardTxWeight;
}

uint32_t blockScriptFlags(const BlockIndex &index, const ChainParams &chainParams)
{
  // Core keeps P2SH, WITNESS and TAPROOT on from genesis, the exceptions aside
  uint32_t flags = EScriptP2SH | EScriptWitness | EScriptTaproot;
  if (!chainParams.ScriptFlagExceptions.empty()) {
    const Proto::BlockHashTy hash = index.Header.GetHash();
    for (const CScriptFlagException &exception: chainParams.ScriptFlagExceptions) {
      if (hash == exception.Hash)
        flags = exception.Flags;
    }
  }

  if (index.Height >= chainParams.BIP66Height)
    flags |= EScriptDerSig;
  if (index.Height >= chainParams.BIP65Height)
    flags |= EScriptCheckLockTimeVerify;
  if (index.Height >= chainParams.CSVHeight)
    flags |= EScriptCheckSequenceVerify;
  // BIP147 came with segwit
  if (index.Height >= chainParams.SegwitHeight)
    flags |= EScriptNullDummy;
  return flags;
}

bool checkBlockScripts(const BlockIndex &index,
                       const Proto::CBlock &block,
                       const Proto::CBlockLinkedOutputs &linkedOutputs,
                       const ChainParams &chainParams,
                       size_t firstTx,
                       size_t lastTx,
                       bool signatures,
                       CScriptCheckResult &result)
{
  return BTC::verifyBlockScripts(block, linkedOutputs, firstTx, lastTx, blockScriptFlags(index, chainParams),
                                 signatures ? BTC::ESigMode::Defer : BTC::ESigMode::Trust, result);
}

EScriptRefusal checkPolicyScripts(const Proto::CTransaction &tx,
                                  std::span<const Script::CUnspentOutputInfo* const> spent,
                                  std::string &error,
                                  CScriptCount &count)
{
  return BTC::verifyTransactionPolicy(tx, spent, BTC::Configuration::StandardScriptFlags, BTC::Configuration::MandatoryScriptFlags, error, count);
}

bool checkPolicyContextual(const Proto::CTransaction &tx,
                           const BTC::CPrevout *prevouts,
                           const BTC::CTxContext&,
                           const BTC::CTxCost &cost,
                           int64_t fee,
                           std::string &error)
{
  bool isValid = true;
  isValid &= BTC::validateLegacySigOps(tx, prevouts, BTC::Configuration::MaxTxLegacySigOps, error);
  isValid &= BTC::validateStandardInputs(tx, prevouts, error);
  isValid &= BTC::validateStandardWitness(tx, prevouts, error);
  isValid &= BTC::validateStandardSigOps(cost, error);
  isValid &= BTC::validateMinRelayFee(fee, cost, BTC::Configuration::MinRelayTxFee, BTC::Configuration::FeeRoundsUp, error);
  return isValid;
}

}
}
