// Copyright (c) 2020 Ivan K.
// Copyright (c) 2020 The BCNode developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "ltc.h"
#include "BTC/policy.h"
#include "BTC/scriptVerify.h"
#include "libpow/scrypt.h"
#include "common/serializeUtils.h"
#include "common/utils.h"

#include <algorithm>

namespace LTC {
namespace Common {

bool setupChainParams(ChainParams *params, const char *network)
{
  if (strcmp(network, "main") == 0) {
    // Setup for mainnet
    params->networkId = NetworkIdMain;
    params->magic = 0xDBB6C0FB;
    params->DefaultPort = 9333;
    params->DefaultRPCPort = 9332;
    params->SubsidyHalvingInterval = 840000;

    params->PublicKeyPrefix = {48};
    params->ScriptPrefix = {50};
    params->Bech32Prefix = "ltc";

    params->powLimit = UInt<256>::fromHex("00000fffffffffffffffffffffffffffffffffffffffffffffffffffffffffff");

    // Soft & hard forks
    params->BIP34Height = 710000;
    params->SegwitHeight = 1201536;
    params->BIP16Height = 218579;
    params->BIP66Height = 811879;
    params->BIP65Height = 918684;
    params->CSVHeight = 1201536;
    // A versionbits deployment in Litecoin Core (bit 2 from 2161152, 6048 of 8064): locked in by
    // the window 2241792..2249855, active one window later. MWEB came a window after it
    params->TaprootHeight = 2257920;

    {
      params->GenesisBlock.Header.Version = 1;
      params->GenesisBlock.Header.HashPrevBlock.setNull();
      params->GenesisBlock.Header.Time = 1317972665;
      params->GenesisBlock.Header.Bits = 0x1e0ffff0;
      params->GenesisBlock.Header.Nonce = 2084524493;

      LTC::Proto::CTransaction tx;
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
      BTC::serialize(scriptSig, std::string("NY Times 05/Oct/2011 Steve Jobs, Apple’s Visionary, Dies at 56"));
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
      tx.TxOut[0].Value = 50*100000000ULL;
      params->GenesisBlock.Vtx.emplace_back(std::move(tx));
      params->GenesisBlock.Header.HashMerkleRoot = BTC::calculateBlockMerkleRoot(params->GenesisBlock);
      genesis_block_hash_assert_eq<LTC::X>(params->GenesisBlock.Header, "12a765e31ffd4059bada1e25190f6e98c99d9714d334efa41a195a7e7e04bfe2");
    }

    // DNS seeds
    params->DNSSeeds.assign({
      "seed-a.litecoin.loshan.co.uk",
      "dnsseed.thrasher.io",
      "dnsseed.litecointools.com",
      "dnsseed.litecoinpool.org",
      "dnsseed.koin-project.com"
    });
  } else if (strcmp(network, "testnet") == 0) {
    // Setup for testnet
    params->networkId = NetworkIdTestnet;
    params->magic = 0xF1C8D2FD;
    params->DefaultPort = 19335;
    params->DefaultRPCPort = 19332;
    params->SubsidyHalvingInterval = 840000;

    params->PublicKeyPrefix = {111};
    params->ScriptPrefix = {58};
    params->Bech32Prefix = "tltc";

    params->powLimit = UInt<256>::fromHex("00000fffffffffffffffffffffffffffffffffffffffffffffffffffffffffff");

    // Soft & hard forks
    params->BIP34Height = 76;
    params->SegwitHeight = 14667;
    params->BIP66Height = 76;
    params->BIP65Height = 76;
    params->CSVHeight = 6048;
    // Taproot: a versionbits deployment, its height on this network is not in Litecoin Core's
    // sources. Left off: a taproot spend passes unchecked

    {
      params->GenesisBlock.Header.Version = 1;
      params->GenesisBlock.Header.HashPrevBlock.setNull();
      params->GenesisBlock.Header.Time = 1486949366;
      params->GenesisBlock.Header.Bits = 0x1e0ffff0;
      params->GenesisBlock.Header.Nonce = 293345;

      LTC::Proto::CTransaction tx;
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
      BTC::serialize(scriptSig, std::string("NY Times 05/Oct/2011 Steve Jobs, Apple’s Visionary, Dies at 56"));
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
      tx.TxOut[0].Value = 50*100000000ULL;
      params->GenesisBlock.Vtx.emplace_back(std::move(tx));
      params->GenesisBlock.Header.HashMerkleRoot = BTC::calculateBlockMerkleRoot(params->GenesisBlock);
      genesis_block_hash_assert_eq<LTC::X>(params->GenesisBlock.Header, "4966625a4b2851d9fdee139e56211a0d88575f59ed816ff5e6a63deb4e3e29a0");
    }

    // DNS seeds
    params->DNSSeeds.assign({
      "testnet-seed.litecointools.com",
      "seed-b.litecoin.loshan.co.uk",
      "dnsseed-testnet.thrasher.io"
    });
  } else if (strcmp(network, "regtest") == 0) {
    params->networkId = NetworkIdRegtest;
    params->magic = 0xDAB5BFFA;
    params->SubsidyHalvingInterval = 150;

    params->PublicKeyPrefix = {111};
    params->ScriptPrefix = {58};
    params->Bech32Prefix = "rltc";

    params->powLimit = UInt<256>::fromHex("7fffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff");

    // Soft & hard forks
    params->BIP34Height = 500;
    params->SegwitHeight = std::numeric_limits<uint32_t>::max();
    params->BIP66Height = 1251;
    params->BIP65Height = 1351;
    params->CSVHeight = 432;
    params->TaprootHeight = 0;

    {
      genesis_block_hash_assert_eq<LTC::X>(params->GenesisBlock.Header, "530827f38f93b43ed12af0b3ad25a288dc02ed74d6d7857862df51fc56c416f9");
    }
  } else {
    return false;
  }

  return true;
}

static bool powMatch(const uint8_t hash[32], uint32_t nBits, const UInt<256> &powLimit)
{
  UInt<256> scryptHash;
  memcpy(scryptHash.data(), hash, 32);
  for (unsigned i = 0; i < 4; i++)
    scryptHash.data()[i] = readle(scryptHash.data()[i]);

  bool fNegative;
  bool fOverflow;
  UInt<256> bnTarget = uint256Compact(nBits, &fNegative, &fOverflow);

  // Check range
  if (fNegative || bnTarget.isZero() || fOverflow || bnTarget > powLimit)
      return false;

  // Check proof of work matches claimed amount
  if (scryptHash > bnTarget)
      return false;

  return true;
}

bool checkPow(const Proto::CBlockHeader &header, uint32_t nBits, CheckConsensusCtx&, const UInt<256> &powLimit)
{
  uint8_t hash[32];
  scrypt_1024_1_1_256(&header, hash);
  return powMatch(hash, nBits, powLimit);
}

void checkPowMulti(const Proto::CBlockHeader *const *headers,
                   const uint32_t *nBits,
                   size_t count,
                   const UInt<256> &powLimit,
                   bool *results)
{
  // Lane by lane until libpow has a multi-way scrypt
  for (size_t i = 0; i < count; i++) {
    uint8_t hash[32];
    scrypt_1024_1_1_256(headers[i], hash);
    results[i] = powMatch(hash, nBits[i], powLimit);
  }
}

void checkConsensusMulti(const Proto::CBlockHeader *const *headers,
                         size_t count,
                         CheckConsensusCtx&,
                         ChainParams &chainParams,
                         bool *results)
{
  for (size_t base = 0; base < count; base += SCRYPT_WAYS) {
    size_t num = std::min<size_t>(SCRYPT_WAYS, count - base);
    uint32_t nBits[SCRYPT_WAYS];
    for (size_t i = 0; i < num; i++)
      nBits[i] = headers[base + i]->Bits;
    checkPowMulti(headers + base, nBits, num, chainParams.powLimit, results + base);
  }
}

UInt<256> GetBlockProof(const Proto::CBlockHeader &header)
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

bool checkBlockStandalone(const LTC::Proto::CBlock &block,
                          LTC::Proto::CBlockValidationData &validation,
                          const LTC::Common::ChainParams &chainParams,
                          std::string &error)
{
  bool isValid = true;

  // Block validation
  // The extension block is outside the size limit, as it is outside Core's
  isValid &= BTC::validateBlockSize(block, LTC::Configuration::MaxBlockSize, error,
                                    LTC::Proto::CSerializeCtx(false, false));
  isValid &= BTC::validateMerkleRoot(block, validation.TxIds, error);
  isValid &= BTC::validateWitnessCommitment(block, validation.TxIds, validation.HasWitnessData, error);
  isValid &= BTC::validateBlockCoinbase(block, error);
  isValid &= BTC::validateBlockSigOps(block, LTC::Configuration::MaxBlockSigOps, error);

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
  isValid &= BTC::validateBlockTransactions(block, linkedOutputs, LTC::Configuration::MaxMoney, checkTx, fees, error);
  isValid &= BTC::validateCoinbaseAmount(block, LTC::Configuration::Subsidy::of(index, chainParams), fees, error);
  return isValid;
}

bool checkTransactionStandalone(const Proto::CTransaction &tx, const ChainParams&, std::string &error)
{
  bool isValid = true;
  isValid &= BTC::validateTxNotEmptyMweb(tx, error);
  isValid &= BTC::validateTxSize(BTC::Io<Proto::CTransaction>::getSerializedSize(tx, LTC::Proto::CSerializeCtx(false, false)),
                                 LTC::Configuration::MaxBlockSize,
                                 error);
  isValid &= BTC::validateTxOutputValues(tx, LTC::Configuration::MaxMoney, error);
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
  isValid &= BTC::validateTxInputValues(tx, prevouts, LTC::Configuration::MaxMoney, fee, error);
  isValid &= BTC::validateTxCoinbaseMaturity(tx, prevouts, context.Height, maturity, error);
  isValid &= BTC::validateTxPegoutMaturity(tx, prevouts, context.Height, LTC::MWeb::PegoutMaturity, error);
  isValid &= BTC::validateTxUnexpectedWitness(tx, context.Height, chainParams.SegwitHeight, error);
  isValid &= BTC::validateTxFinal(tx, context.Height, lockTimeCutoff(context, chainParams), error);
  if (context.Height >= chainParams.CSVHeight)
    isValid &= BTC::validateTxSequenceLocks(tx, prevouts, context, error);
  return isValid;
}

bool checkPolicyStandalone(const Proto::CTransaction &tx, const BTC::CTxCost &cost, std::string &error)
{
  bool isValid = true;
  isValid &= BTC::validateStandardVersion(tx, LTC::Configuration::MaxStandardTxVersion, error);
  isValid &= BTC::validateStandardWeight(cost, error);
  isValid &= BTC::validateStandardScriptSigs(tx, LTC::Configuration::MaxStandardScriptSigSize, error);
  isValid &= BTC::validateStandardOutputs(tx, LTC::Configuration::MaxOpReturnRelay, LTC::Configuration::HasWitness, error);
  isValid &= BTC::validateSingleDataOutput(tx, error);
  isValid &= BTC::validateNoDust(tx, LTC::Configuration::DustRelayTxFee, LTC::Configuration::FeeRoundsUp, error);
  isValid &= BTC::validateNonWitnessSize(cost, LTC::Configuration::MinStandardTxNonWitnessSize, error);
  isValid &= BTC::validateMwebPegins(tx, error);
  return isValid;
}

// A witness byte weighs one: no transaction is longer than its weight
size_t maxStandardTxSize()
{
  return BTC::Policy::MaxStandardTxWeight;
}

uint32_t blockScriptFlags(const BlockIndex &index, const ChainParams &chainParams)
{
  uint32_t flags = BTC::EScriptNone;
  if (index.Height >= chainParams.BIP16Height)
    flags |= BTC::EScriptP2SH;
  if (index.Height >= chainParams.BIP66Height)
    flags |= BTC::EScriptDerSig;
  if (index.Height >= chainParams.BIP65Height)
    flags |= BTC::EScriptCheckLockTimeVerify;
  if (index.Height >= chainParams.CSVHeight)
    flags |= BTC::EScriptCheckSequenceVerify;
  if (index.Height >= chainParams.TaprootHeight)
    flags |= BTC::EScriptTaproot;
  // BIP147 came with segwit
  if (index.Height >= chainParams.SegwitHeight)
    flags |= BTC::EScriptWitness | BTC::EScriptNullDummy;
  return flags;
}

// The MWEB part is in none of the digests; the HogEx spends witness programs of versions 8 and 9,
// the interpreter's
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

BTC::EScriptRefusal checkPolicyScripts(const Proto::CTransaction &tx,
                                       std::span<const Script::CUnspentOutputInfo* const> spent,
                                       std::string &error,
                                       BTC::CScriptCount &count)
{
  return BTC::verifyTransactionPolicy(tx, spent, LTC::Configuration::StandardScriptFlags, LTC::Configuration::MandatoryScriptFlags, error, count);
}

bool checkPolicyContextual(const Proto::CTransaction &tx,
                           const BTC::CPrevout *prevouts,
                           const BTC::CTxContext&,
                           const BTC::CTxCost &cost,
                           int64_t fee,
                           std::string &error)
{
  bool isValid = true;
  isValid &= BTC::validateStandardInputs(tx, prevouts, error);
  isValid &= BTC::validateStandardWitness(tx, prevouts, error);
  isValid &= BTC::validateStandardSigOps(cost, error);
  isValid &= BTC::validateMinRelayFee(fee, cost, LTC::Configuration::MinRelayTxFee, LTC::Configuration::FeeRoundsUp, error);
  return isValid;
}

}
}
