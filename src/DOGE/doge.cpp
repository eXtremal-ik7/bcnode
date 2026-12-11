// Copyright (c) 2020 Ivan K.
// Copyright (c) 2020 The BCNode developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "doge.h"
#include "validation.h"
#include "BTC/policy.h"
#include "BTC/scriptVerify.h"
#include "libpow/scrypt.h"
#include "common/serializeUtils.h"
#include "common/utils.h"
#include <random>

// boost::uniform_int<>(1, range) drawn from boost::mt19937, which std::mt19937 repeats: the 32 bits
// of the engine cut into buckets of `range` values, a draw past the last whole bucket thrown away
static uint32_t drawRandomReward(uint32_t seed, uint32_t range)
{
  std::mt19937 engine(seed);
  const uint32_t span = range - 1;
  uint32_t bucket = 0xFFFFFFFFu / (span + 1);
  if (0xFFFFFFFFu % (span + 1) == span)
    bucket++;
  for (;;) {
    const uint32_t value = static_cast<uint32_t>(engine()) / bucket;
    if (value <= span)
      return value + 1;
  }
}

int64_t DOGE::CSubsidy::of(const Common::BlockIndex &index, const Common::ChainParams &chainParams)
{
  constexpr int64_t Coin = 100000000;
  const uint32_t height = index.Height;
  if (!height)
    return BTC::genesisCoinbaseValue(chainParams);

  const uint32_t interval = chainParams.SubsidyHalvingInterval;
  if (chainParams.networkId != Common::NetworkIdRegtest && height < 145000) {
    // The seed: hex digits 7 to 13 of the previous hash as Core prints it, highest byte first
    const uint8_t *hash = index.Header.HashPrevBlock.begin();
    const uint32_t seed = (static_cast<uint32_t>(hash[28] & 0x0F) << 24) | (static_cast<uint32_t>(hash[27]) << 16) |
                          (static_cast<uint32_t>(hash[26]) << 8) | hash[25];
    const uint32_t maxReward = (1000000u >> (height / interval)) - 1;
    return (1 + static_cast<int64_t>(drawRandomReward(seed, maxReward))) * Coin;
  }
  if (height < 6 * interval)
    return (500000 * Coin) >> (height / interval);
  return 10000 * Coin;
}

bool DOGE::Common::setupChainParams(ChainParams *params, const char *network)
{
  if (strcmp(network, "main") == 0) {
    // Setup for mainnet
    params->networkId = NetworkIdMain;
    params->magic = 0xC0C0C0C0;
    params->DefaultPort = 22556;
    params->DefaultRPCPort = 22555;
    params->SubsidyHalvingInterval = 100000;

    params->PublicKeyPrefix = {30};
    params->ScriptPrefix = {22};

    params->powLimit = UInt<256>::fromHex("00000fffffffffffffffffffffffffffffffffffffffffffffffffffffffffff");

    // Soft & hard forks
    params->BIP34Height = 1034383;
    // TODO: find it
    params->SegwitHeight = 0;
    params->BIP66Height = 1034383;
    params->BIP65Height = 3464751;

    {
      params->GenesisBlock.Header.Version = 1;
      params->GenesisBlock.Header.HashPrevBlock.setNull();
      params->GenesisBlock.Header.Time = 1386325540;
      params->GenesisBlock.Header.Bits = 0x1e0ffff0;
      params->GenesisBlock.Header.Nonce = 99943;

      Proto::CTransaction tx;
      tx.Version = 1;
      tx.LockTime = 0;

      tx.TxIn.resize(1);
      tx.TxIn[0].Sequence = -1;
      tx.TxIn[0].PreviousOutputHash.setNull();
      tx.TxIn[0].PreviousOutputIndex = -1;
      xmstream scriptSig;
      BTC::serialize(scriptSig, static_cast<uint8_t>(0x04));
      BTC::serialize(scriptSig, static_cast<uint32_t>(486604799));
      BTC::serialize(scriptSig, static_cast<uint8_t>(1));
      BTC::serialize(scriptSig, static_cast<uint8_t>(4));
      BTC::serialize(scriptSig, std::string("Nintondo"));
      xvectorFromStream(std::move(scriptSig), tx.TxIn[0].ScriptSig);

      const unsigned char genesisOutputScript[65] = {
          0x04, 0x01, 0x84, 0x71, 0x0f, 0xa6, 0x89, 0xad, 0x50, 0x23, 0x69, 0x0c, 0x80, 0xf3, 0xa4, 0x9c,
          0x8f, 0x13, 0xf8, 0xd4, 0x5b, 0x8c, 0x85, 0x7f, 0xbc, 0xbc, 0x8b, 0xc4, 0xa8, 0xe4, 0xd3, 0xeb,
          0x4b, 0x10, 0xf4, 0xd4, 0x60, 0x4f, 0xa0, 0x8d, 0xce, 0x60, 0x1a, 0xaf, 0x0f, 0x47, 0x02, 0x16,
          0xfe, 0x1b, 0x51, 0x85, 0x0b, 0x4a, 0xcf, 0x21, 0xb1, 0x79, 0xc4, 0x50, 0x70, 0xac, 0x7b, 0x03,
          0xa9
      };

      xmstream pkScript;
      tx.TxOut.resize(1);
      pkScript.write(static_cast<uint8_t>(sizeof(genesisOutputScript)));
      pkScript.write(genesisOutputScript, sizeof(genesisOutputScript));
      pkScript.write(static_cast<uint8_t>(0xAC)); // OP_CHECKSIG
      xvectorFromStream(std::move(pkScript), tx.TxOut[0].PkScript);
      tx.TxOut[0].Value = 88*100000000ULL;
      params->GenesisBlock.Vtx.emplace_back(std::move(tx));
      params->GenesisBlock.Header.HashMerkleRoot = BTC::calculateBlockMerkleRoot(params->GenesisBlock);
      genesis_block_hash_assert_eq<DOGE::X>(params->GenesisBlock.Header, "1a91e3dace36e2be3bf030a65679fe821aa1d6ef92e7c9902eb318182c355691");
    }

    // DNS seeds
    params->DNSSeeds.assign({
      "seed.multidoge.org",
      "seed2.multidoge.org"
    });

    // AuxPoW parameters
    params->StrictChainId = true;
  } else if (strcmp(network, "testnet") == 0) {
    // Setup for testnet
    params->networkId = NetworkIdTestnet;
    params->magic = 0xDCB7C1FC;
    params->DefaultPort = 44556;
    params->DefaultRPCPort = 44555;
    params->SubsidyHalvingInterval = 100000;

    params->PublicKeyPrefix = {113};
    params->ScriptPrefix = {196};

    params->powLimit = UInt<256>::fromHex("00000fffffffffffffffffffffffffffffffffffffffffffffffffffffffffff");

    // Soft & hard forks
    params->BIP34Height = 708658;
    // TODO: find it
    params->SegwitHeight = 0;
    params->BIP66Height = 708658;
    params->BIP65Height = 1854705;

    {
      params->GenesisBlock.Header.Version = 1;
      params->GenesisBlock.Header.HashPrevBlock.setNull();
      params->GenesisBlock.Header.Time = 1391503289;
      params->GenesisBlock.Header.Bits = 0x1e0ffff0;
      params->GenesisBlock.Header.Nonce = 997879;

      DOGE::Proto::CTransaction tx;
      tx.Version = 1;
      tx.LockTime = 0;

      xmstream scriptSig;
      tx.TxIn.resize(1);
      tx.TxIn[0].Sequence = -1;
      tx.TxIn[0].PreviousOutputHash.setNull();
      tx.TxIn[0].PreviousOutputIndex = -1;
      BTC::serialize(scriptSig, static_cast<uint8_t>(0x04));
      BTC::serialize(scriptSig, static_cast<uint32_t>(486604799));
      BTC::serialize(scriptSig, static_cast<uint8_t>(1));
      BTC::serialize(scriptSig, static_cast<uint8_t>(4));
      BTC::serialize(scriptSig, std::string("Nintondo"));
      xvectorFromStream(std::move(scriptSig), tx.TxIn[0].ScriptSig);

      const unsigned char genesisOutputScript[65] = {
          0x04, 0x01, 0x84, 0x71, 0x0f, 0xa6, 0x89, 0xad, 0x50, 0x23, 0x69, 0x0c, 0x80, 0xf3, 0xa4, 0x9c, 0x8f, 0x13, 0xf8, 0xd4, 0x5b, 0x8c, 0x85, 0x7f, 0xbc, 0xbc, 0x8b, 0xc4, 0xa8, 0xe4, 0xd3, 0xeb,
          0x4b, 0x10, 0xf4, 0xd4, 0x60, 0x4f, 0xa0, 0x8d, 0xce, 0x60, 0x1a, 0xaf, 0x0f, 0x47, 0x02, 0x16, 0xfe, 0x1b, 0x51, 0x85, 0x0b, 0x4a, 0xcf, 0x21, 0xb1, 0x79, 0xc4, 0x50, 0x70, 0xac, 0x7b, 0x03, 0xa9
      };

      xmstream pkScript;
      tx.TxOut.resize(1);
      pkScript.write(static_cast<uint8_t>(sizeof(genesisOutputScript)));
      pkScript.write(genesisOutputScript, sizeof(genesisOutputScript));
      pkScript.write(static_cast<uint8_t>(0xAC)); // OP_CHECKSIG
      xvectorFromStream(std::move(pkScript), tx.TxOut[0].PkScript);
      tx.TxOut[0].Value = 88*100000000ULL;
      params->GenesisBlock.Vtx.emplace_back(std::move(tx));
      params->GenesisBlock.Header.HashMerkleRoot = BTC::calculateBlockMerkleRoot(params->GenesisBlock);
      genesis_block_hash_assert_eq<DOGE::X>(params->GenesisBlock.Header, "bb0a78264637406b6360aad926284d544d7049f45189db5664f3c4d07350559e");
    }

    // DNS seeds
    params->DNSSeeds.assign({
      "testseed.jrn.me.uk",
    });

    // AuxPoW parameters
    params->StrictChainId = false;
  } else if (strcmp(network, "regtest") == 0) {
    params->networkId = NetworkIdRegtest;
    params->magic = 0xDAB5BFFA;
    params->SubsidyHalvingInterval = 150;

    params->powLimit = UInt<256>::fromHex("7fffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff");

    // Soft & hard forks
    params->BIP34Height = 500;
    params->SegwitHeight = std::numeric_limits<uint32_t>::max();
    params->BIP66Height = 1251;
    params->BIP65Height = 1351;

    {
      genesis_block_hash_assert_eq<DOGE::X>(params->GenesisBlock.Header, "530827f38f93b43ed12af0b3ad25a288dc02ed74d6d7857862df51fc56c416f9");
    }

    // AuxPoW parameters
    params->StrictChainId = true;
  } else {
    return false;
  }

  return true;
}

bool DOGE::Common::checkBlockStandalone(const Proto::CBlock &block,
                                        Proto::CBlockValidationData &validation,
                                        const ChainParams &chainParams,
                                        std::string &error)
{
  bool isValid = true;

  // Block validation
  isValid &= BTC::validateBlockSize(block, DOGE::Configuration::MaxBlockSize, error);
  isValid &= BTC::validateMerkleRoot(block, validation.TxIds, error);
  isValid &= BTC::validateWitnessCommitment(block, validation.TxIds, validation.HasWitnessData, error);
  isValid &= validateAuxPow(block, chainParams, error);
  isValid &= BTC::validateBlockCoinbase(block, error);
  isValid &= BTC::validateBlockSigOps(block, DOGE::Configuration::MaxBlockSigOps, error);

  // Transaction validation
  for (const auto &tx: block.Vtx)
    isValid &= checkTransactionStandalone(tx, chainParams, error);
  return isValid;
}

bool DOGE::Common::checkBlockContextual(const BlockIndex &index,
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

bool DOGE::Common::checkBlockChainstate(const BlockIndex &index,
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
  isValid &= BTC::validateTxFinal(block.Vtx[0], index.Height, context.BlockTime, error);
  isValid &= BTC::validateBlockTransactions(block, linkedOutputs, DOGE::Configuration::MaxMoney, checkTx, fees, error);
  isValid &= BTC::validateCoinbaseAmount(block, DOGE::Configuration::Subsidy::of(index, chainParams), fees, error);
  return isValid;
}

bool DOGE::Common::checkTransactionStandalone(const Proto::CTransaction &tx, const ChainParams&, std::string &error)
{
  bool isValid = true;
  isValid &= BTC::validateTxNotEmpty(tx, error);
  isValid &= BTC::validateTxSize(BTC::Io<Proto::CTransaction>::getSerializedSize(tx, false), DOGE::Configuration::MaxBlockSize, error);
  isValid &= BTC::validateTxOutputValues(tx, DOGE::Configuration::MaxMoney, error);
  isValid &= BTC::validateTxPrevoutNull(tx, error);
  isValid &= BTC::validateTxDuplicateInputs(tx, error);
  return isValid;
}

// CSV never activated: locktime counts against the block's own time, BIP68 and BIP113 are policy

bool DOGE::Common::checkTransactionChainstate(const Proto::CTransaction &tx,
                                              const BTC::CPrevout *prevouts,
                                              const BTC::CTxContext &context,
                                              const ChainParams &chainParams,
                                              int64_t &fee,
                                              std::string &error)
{
  auto maturity = [&chainParams](uint32_t height) { return coinbaseMaturity(chainParams, height); };
  bool isValid = true;
  isValid &= BTC::validateTxInputValues(tx, prevouts, DOGE::Configuration::MaxMoney, fee, error);
  isValid &= BTC::validateTxCoinbaseMaturity(tx, prevouts, context.Height, maturity, error);
  isValid &= BTC::validateTxUnexpectedWitness(tx, context.Height, chainParams.SegwitHeight, error);
  isValid &= BTC::validateTxFinal(tx, context.Height, context.BlockTime, error);
  return isValid;
}

bool DOGE::Common::checkPolicyStandalone(const Proto::CTransaction &tx, const BTC::CTxCost &cost, std::string &error)
{
  bool isValid = true;
  isValid &= BTC::validateStandardVersion(tx, DOGE::Configuration::MaxStandardTxVersion, error);
  isValid &= BTC::validateStandardWeight(cost, error);
  isValid &= BTC::validateStandardScriptSigs(tx, DOGE::Configuration::MaxStandardScriptSigSize, error);
  isValid &= BTC::validateStandardOutputs(tx, DOGE::Configuration::MaxOpReturnRelay, DOGE::Configuration::HasWitness, error);
  isValid &= BTC::validateSingleDataOutput(tx, error);
  isValid &= BTC::validateNoDust(tx, DOGE::Configuration::DustRelayTxFee, DOGE::Configuration::FeeRoundsUp, error);
  return isValid;
}

// No witness: every byte weighs four
size_t DOGE::Common::maxStandardTxSize()
{
  return BTC::Policy::MaxStandardTxWeight / BTC::Policy::WitnessScaleFactor;
}

uint32_t DOGE::Common::blockScriptFlags(const BlockIndex &index, const ChainParams &chainParams)
{
  uint32_t flags = BTC::EScriptP2SH;
  if (index.Height >= chainParams.BIP66Height)
    flags |= BTC::EScriptDerSig;
  if (index.Height >= chainParams.BIP65Height)
    flags |= BTC::EScriptCheckLockTimeVerify;
  return flags;
}

bool DOGE::Common::checkBlockScripts(const BlockIndex &index,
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

BTC::EScriptRefusal DOGE::Common::checkPolicyScripts(const Proto::CTransaction &tx,
                                                     std::span<const Script::CUnspentOutputInfo* const> spent,
                                                     std::string &error,
                                                     BTC::CScriptCount &count)
{
  return BTC::verifyTransactionPolicy(tx, spent, DOGE::Configuration::StandardScriptFlags, DOGE::Configuration::MandatoryScriptFlags, error, count);
}

// Core's STANDARD_LOCKTIME_VERIFY_FLAGS: BIP68 and BIP113 of the mempool only

bool DOGE::Common::checkPolicyContextual(const Proto::CTransaction &tx,
                                         const BTC::CPrevout *prevouts,
                                         const BTC::CTxContext &context,
                                         const BTC::CTxCost &cost,
                                         int64_t fee,
                                         std::string &error)
{
  bool isValid = true;
  isValid &= BTC::validateTxFinal(tx, context.Height, context.MedianTimePast, error);
  isValid &= BTC::validateTxSequenceLocks(tx, prevouts, context, error);
  isValid &= BTC::validateStandardInputs(tx, prevouts, error);
  isValid &= BTC::validateStandardWitness(tx, prevouts, error);
  isValid &= BTC::validateStandardSigOps(cost, error);
  isValid &= BTC::validateMinRelayFee(fee, cost, DOGE::Configuration::MinRelayTxFee, DOGE::Configuration::FeeRoundsUp, error);
  return isValid;
}

void serializeJsonInside(xmstream &stream, const DOGE::Proto::CBlockHeader &header)
{
  serializeJson(stream, "version", header.Version); stream.write(',');
  serializeJson(stream, "hashPrevBlock", header.HashPrevBlock); stream.write(',');
  serializeJson(stream, "hashMerkleRoot", header.HashMerkleRoot); stream.write(',');
  serializeJson(stream, "time", header.Time); stream.write(',');
  serializeJson(stream, "bits", header.Bits); stream.write(',');
  serializeJson(stream, "nonce", header.Nonce); stream.write(',');
  serializeJson(stream, "parentBlockCoinbaseTx", header.ParentBlockCoinbaseTx); stream.write(',');
  serializeJson(stream, "hashBlock", header.HashBlock); stream.write(',');
  serializeJson(stream, "merkleBranch", header.MerkleBranch); stream.write(',');
  serializeJson(stream, "index", header.Index); stream.write(',');
  serializeJson(stream, "chainMerkleBranch", header.ChainMerkleBranch); stream.write(',');
  serializeJson(stream, "chainIndex", header.ChainIndex); stream.write(',');
  stream.write("\"parentBlock\":{");
  serializeJsonInside(stream, header.ParentBlock);
  stream.write('}');
}

